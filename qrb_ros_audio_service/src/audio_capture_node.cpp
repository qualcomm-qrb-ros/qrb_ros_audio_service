// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

// clang-format off
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <string>
#include <cmath>
#include "qrb_audio_common_lib/core/pipewire_pulse_backend.hpp"
#include "qrb_audio_common_lib/core/processor_factory.hpp"

#include "qrb_ros_audio_service/audio_capture_node.hpp"
#include "qrb_audio_manager/audio_manager.hpp"
// clang-format on

using qrb::audio_manager::AudioManager;
using qrb::audio_manager::StreamType;
namespace core = qrb::audio_common_lib::core;

#define AUDIO_CAPTURE_NODE_NAME "audio_capture"
#define AUDIO_CAPTURE_TOPIC_NAME "audio"
#define AUDIO_CAPTURE_QUEUE_DEPTH 10
#define AUDIO_CAPTURE_MAX_FRAGMENT_MS 1000
#define AUDIO_CAPTURE_FREQ_TOLERANCE 0.1
#define AUDIO_CAPTURE_FREQ_WINDOW_SIZE 5

namespace qrb_ros
{
namespace audio_service
{

AudioCaptureNode::AudioCaptureNode(const rclcpp::NodeOptions & options)
    : AudioNodeBase(AUDIO_CAPTURE_NODE_NAME, StreamType::RECORD, options)
{
  this->declare_parameter<int>("fragment_ms", 20);
  this->declare_parameter<double>("capture_gain", 8.0);
  this->declare_parameter<std::vector<std::string>>("processors", std::vector<std::string>());
  this->declare_parameter<bool>("publish_raw", false);

  this->declare_parameter<std::string>("ns_level", "moderate");
  this->declare_parameter<std::string>("vad_likelihood", "very_low");
  this->declare_parameter<int>("vad_hangover_ms", 300);
  this->declare_parameter<std::string>("aec_reference_device", "@DEFAULT_MONITOR@");
  this->declare_parameter<int>("aec_reference_lead_ms", 5);
  this->declare_parameter<int>("aec_reference_resync_ms", 40);
  add_read_only_parameters({"fragment_ms", "capture_gain", "processors", "publish_raw", "ns_level",
                            "vad_likelihood", "vad_hangover_ms", "aec_reference_device",
                            "aec_reference_lead_ms", "aec_reference_resync_ms"});
  status_publisher_ =
      rclcpp::create_publisher<AudioStreamStatus>(this, "audio_stream_status", rclcpp::QoS(10));
  status_timer_ = this->create_wall_timer(
      std::chrono::seconds(1),
      [this]
      {
        std::unique_lock<std::mutex> lock(data_mutex_);
        if (!publisher_ || !publisher_->is_activated())
          return;
        if (backend_ && backend_->status() == core::AudioBackendStatus::kFailed)
        {
          publish_status(AudioStreamStatus::STATE_ERROR, AudioStreamStatus::EVENT_DEVICE_LOST,
                         "device_unavailable");
          lock.unlock();
          this->deactivate();
          return;
        }
        if (backend_ && !processor_fault_reported_)
        {
          for (const auto & processor : backend_->stats().processors)
          {
            if (processor.health == core::ProcessorHealth::kFailed ||
                processor.health == core::ProcessorHealth::kDegraded)
            {
              processor_fault_reported_ = true;
              publish_status(
                  AudioStreamStatus::STATE_RUNNING, AudioStreamStatus::EVENT_PROCESSOR_FAILED,
                  processor.health == core::ProcessorHealth::kFailed ? "processor_init_failed"
                                                                     : "processor_process_failed");
              break;
            }
          }
        }
        if (std::chrono::steady_clock::now() - last_data_ > std::chrono::seconds(5))
        {
          if (!timed_out_)
          {
            timed_out_ = true;
            publish_status(AudioStreamStatus::STATE_ERROR,
                           received_data_ ? AudioStreamStatus::EVENT_DEVICE_LOST
                                          : AudioStreamStatus::EVENT_START_TIMEOUT,
                           "backend_init_failed");
          }
        }
        else
        {
          publish_status(received_data_ ? AudioStreamStatus::STATE_RUNNING
                                        : AudioStreamStatus::STATE_STARTING,
                         AudioStreamStatus::EVENT_HEARTBEAT);
        }
      });
}

AudioCaptureNode::~AudioCaptureNode()
{
  finalize();
}

bool AudioCaptureNode::configure_channel()
{
  auto fragment_ms = this->get_parameter("fragment_ms").as_int();
  auto capture_gain = this->get_parameter("capture_gain").as_double();
  auto processors = this->get_parameter("processors").as_string_array();

  if ((fragment_ms <= 0) || (fragment_ms > AUDIO_CAPTURE_MAX_FRAGMENT_MS))
  {
    RCLCPP_ERROR(this->get_logger(), "invalid fragment_ms %ld", fragment_ms);
    return false;
  }

  if (!std::isfinite(capture_gain) || capture_gain < 0)
  {
    RCLCPP_ERROR(this->get_logger(), "invalid capture_gain %f", capture_gain);
    return false;
  }

  config_ = core::AudioStreamConfig{};
  config_.device = device_;
  config_.sample_rate = sample_rate_;
  config_.channels = channels_;
  config_.sample_format = sample_bits_;
  config_.fragment_duration_ms = fragment_ms;
  config_.capture_gain = static_cast<float>(capture_gain);
  config_.frame_duration_ms = 10;
  config_.need_timestamp = true;
  config_.reference_device = this->get_parameter("aec_reference_device").as_string();
  auto lead = this->get_parameter("aec_reference_lead_ms").as_int();
  auto resync = this->get_parameter("aec_reference_resync_ms").as_int();
  auto hangover = this->get_parameter("vad_hangover_ms").as_int();
  if (lead < 0 || lead > 100 || resync < 0 || resync > 1000 || hangover < 0 || hangover > 2000)
    return false;
  config_.reference_lead_ms = lead;
  config_.reference_resync_ms = resync;
  publish_vad_ = false;
  for (const auto & spec : processors)
  {
    core::ProcessorSlot slot;
    auto result = core::parse_processor_spec(spec, slot);
    if (!result.ok())
    {
      RCLCPP_ERROR(this->get_logger(), "%s", result.to_log_string().c_str());
      return false;
    }
    if (slot.name == "ns")
      slot.config.emplace("level", this->get_parameter("ns_level").as_string());
    if (slot.name == "vad")
    {
      publish_vad_ = true;
      slot.config.emplace("likelihood", this->get_parameter("vad_likelihood").as_string());
      slot.config.emplace("hangover_ms", std::to_string(hangover));
    }
    config_.processors.push_back(std::move(slot));
  }
  std::unique_ptr<core::ProcessingPipeline> pipeline;
  auto result = core::build_pipeline(config_.processors, pipeline);
  if (!result.ok())
  {
    RCLCPP_ERROR(this->get_logger(), "%s", result.to_log_string().c_str());
    return false;
  }
  if (this->get_parameter("publish_raw").as_bool())
  {
    RCLCPP_ERROR(this->get_logger(), "publish_raw is reserved; use a separate raw capture node");
    return false;
  }
  sequence_ = 0;

  fragment_ms_ = static_cast<uint32_t>(fragment_ms);
  capture_gain_ = capture_gain;

  RCLCPP_INFO(this->get_logger(), "fragment_ms %d, capture_gain %f", fragment_ms_, capture_gain_);

  std::lock_guard<std::mutex> lock(data_mutex_);
  publisher_ = this->create_publisher<AudioData>(
      AUDIO_CAPTURE_TOPIC_NAME,
      rclcpp::QoS(rclcpp::KeepLast(AUDIO_CAPTURE_QUEUE_DEPTH)).reliable().durability_volatile());

  if (publish_vad_)
    vad_publisher_ = this->create_publisher<AudioVadState>("audio_vad", 10);
  return true;
}

bool AudioCaptureNode::activate_channel()
{
  std::unique_ptr<core::ProcessingPipeline> pipeline;
  auto result = core::build_pipeline(config_.processors, pipeline);
  if (!result.ok())
    return false;
  backend_ = std::make_unique<core::ProcessingCaptureBackend>(
      std::make_unique<core::PipeWirePulseBackend>(), std::move(pipeline),
      core::ProcessingCaptureBackend::kDefaultQueueCapacity,
      std::make_unique<core::PipeWirePulseBackend>());
  result = backend_->configure(config_);
  if (!result.ok())
  {
    RCLCPP_ERROR(this->get_logger(), "%s", result.to_log_string().c_str());
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(data_mutex_);
    publisher_->on_activate();
    if (vad_publisher_)
      vad_publisher_->on_activate();
    frames_transferred_ = 0;
    clock_base_valid_ = false;
    processor_fault_reported_ = false;
    received_data_ = timed_out_ = false;
    last_data_ = std::chrono::steady_clock::now();
    publish_status(AudioStreamStatus::STATE_STARTING, AudioStreamStatus::EVENT_STATE_CHANGED);
  }
  result = backend_->start([this](const AudioFrame & frame) { on_frame(frame); });
  if (!result.ok())
  {
    RCLCPP_ERROR(this->get_logger(), "%s", result.to_log_string().c_str());
    return false;
  }
  std::lock_guard<std::mutex> lock(data_mutex_);

  // the topic diagnostic exists only in the active state, no audio frame is published in others
  min_freq_ = 1000.0 / fragment_ms_;
  max_freq_ = min_freq_;
  topic_diagnostic_ = std::make_shared<diagnostic_updater::TopicDiagnostic>(
      publisher_->get_topic_name(), *updater_,
      diagnostic_updater::FrequencyStatusParam(&min_freq_, &max_freq_, AUDIO_CAPTURE_FREQ_TOLERANCE,
                                               AUDIO_CAPTURE_FREQ_WINDOW_SIZE),
      diagnostic_updater::TimeStampStatusParam(), this->get_clock());

  RCLCPP_INFO(this->get_logger(), "capture processing started");

  return true;
}

void AudioCaptureNode::deactivate_channel()
{
  {
    std::lock_guard<std::mutex> lock(data_mutex_);
    if (publisher_)
      publisher_->on_deactivate();
    if (vad_publisher_)
      vad_publisher_->on_deactivate();
  }

  // Never join the processing worker while holding data_mutex_.
  if (backend_)
  {
    backend_->stop();
    backend_.reset();
  }

  std::lock_guard<std::mutex> lock(data_mutex_);
  // the updater holds the reference of the task, remove it before the task is destroyed
  if (topic_diagnostic_)
  {
    if (updater_)
      updater_->removeByName(topic_diagnostic_->getName());
    topic_diagnostic_.reset();
  }
  stream_handle_ = 0;
  publish_status(AudioStreamStatus::STATE_CREATED, AudioStreamStatus::EVENT_STATE_CHANGED);
}

void AudioCaptureNode::cleanup_channel()
{
  std::lock_guard<std::mutex> lock(data_mutex_);
  publisher_.reset();
  vad_publisher_.reset();
}

void AudioCaptureNode::on_stream_data(uint32_t, std::shared_ptr<std::vector<uint8_t>>, uint64_t)
{
  // Capture callbacks are delivered as AudioFrame by the processing worker.
}

void AudioCaptureNode::publish_status(uint8_t state, uint8_t event, const std::string & error)
{
  AudioStreamStatus msg;
  msg.header.stamp = this->now();
  msg.header.frame_id = frame_id_;
  msg.type = "record";
  msg.state = state;
  msg.event = event;
  msg.error_code = error;
  msg.device = device_;
  msg.frames_transferred = frames_transferred_;
  if (backend_)
  {
    auto stats = backend_->stats();
    msg.dropped_frames = stats.frames_dropped;
    msg.xrun_count = static_cast<uint32_t>(stats.chunks_dropped);
  }
  status_publisher_->publish(msg);
}

void AudioCaptureNode::on_frame(const AudioFrame & frame)
{
  if (!frame.data || frame.data->empty())
    return;
  const auto publish_start = std::chrono::steady_clock::now();
  std::lock_guard<std::mutex> lock(data_mutex_);
  if (!publisher_ || !publisher_->is_activated())
    return;
  auto msg = std::make_unique<AudioData>();
  if (frame.timestamp_usec)
  {
    if (!clock_base_valid_)
    {
      const int64_t before = static_cast<int64_t>(core::monotonic_now_usec()) * 1000;
      clock_ros_ns_ = this->now().nanoseconds();
      const int64_t after = static_cast<int64_t>(core::monotonic_now_usec()) * 1000;
      clock_mono_ns_ = before + (after - before) / 2;
      clock_base_valid_ = true;
    }
    int64_t ns = 0;
    int32_t seconds = 0;
    uint32_t nanoseconds = 0;
    if (core::map_monotonic_to_clock_ns(frame.timestamp_usec, clock_mono_ns_, clock_ros_ns_, &ns) &&
        core::split_time_ns(ns, &seconds, &nanoseconds))
    {
      msg->header.stamp.sec = seconds;
      msg->header.stamp.nanosec = nanoseconds;
    }
  }
  const auto stamp = rclcpp::Time(msg->header.stamp, this->get_clock()->get_clock_type());
  msg->header.frame_id = frame_id_;
  msg->sample_rate = sample_rate_;
  msg->channels = channels_;
  msg->sample_format = sample_format_;
  msg->sequence = sequence_++;
  msg->flags = frame.flags;
  msg->data = *frame.data;
  if (mute_.load())
  {
    std::fill(msg->data.begin(), msg->data.end(), sample_bits_ == 8 ? 0x80 : 0);
    msg->flags |= AudioData::FLAG_SILENCE;
  }
  if (vad_publisher_)
  {
    AudioVadState vad;
    vad.header = msg->header;
    vad.sequence = msg->sequence;
    vad.is_speech = !mute_.load() && frame.voice == core::VoiceActivity::kActive;
    vad_publisher_->publish(vad);
  }
  frames_transferred_ += frame.frame_count;
  last_data_ = std::chrono::steady_clock::now();
  if (!received_data_ || timed_out_)
    publish_status(AudioStreamStatus::STATE_RUNNING, timed_out_
                                                         ? AudioStreamStatus::EVENT_DATA_RESUMED
                                                         : AudioStreamStatus::EVENT_STATE_CHANGED);
  received_data_ = true;
  timed_out_ = false;
  if (msg->flags & AudioData::FLAG_DROPPED)
    publish_status(AudioStreamStatus::STATE_RUNNING, AudioStreamStatus::EVENT_OVERRUN);
  publisher_->publish(std::move(msg));
  if (topic_diagnostic_ && (stamp.nanoseconds() != 0))
    topic_diagnostic_->tick(stamp);
  if (latency_log_enabled_.load())
  {
    auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                       std::chrono::steady_clock::now() - publish_start)
                       .count();
    update_latency_stats(0, frame.read_duration_usec + elapsed);
  }
}

} // namespace audio_service
} // namespace qrb_ros

#include "rclcpp_components/register_node_macro.hpp"
RCLCPP_COMPONENTS_REGISTER_NODE(qrb_ros::audio_service::AudioCaptureNode)
