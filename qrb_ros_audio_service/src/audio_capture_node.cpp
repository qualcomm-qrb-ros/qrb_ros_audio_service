// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

// clang-format off
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <string>

#include "qrb_ros_audio_service/audio_capture_node.hpp"
#include "qrb_audio_manager/audio_manager.hpp"
// clang-format on

using qrb::audio_manager::AudioManager;
using qrb::audio_manager::StreamType;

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
  this->declare_parameter<int>("sample_rate", 16000);
  this->declare_parameter<int>("channels", 1);
  this->declare_parameter<std::string>("sample_format", AudioData::S16LE);
  this->declare_parameter<int>("fragment_ms", 20);
  this->declare_parameter<double>("capture_gain", 8.0);

  add_read_only_parameters(
      {"sample_rate", "channels", "sample_format", "fragment_ms", "capture_gain"});
}

AudioCaptureNode::~AudioCaptureNode()
{
  finalize();
}

bool AudioCaptureNode::configure_channel()
{
  auto sample_rate = this->get_parameter("sample_rate").as_int();
  auto channels = this->get_parameter("channels").as_int();
  auto sample_format = this->get_parameter("sample_format").as_string();
  auto fragment_ms = this->get_parameter("fragment_ms").as_int();
  auto capture_gain = this->get_parameter("capture_gain").as_double();

  // the format of the capture node is fixed, the record streams of the audio service must match it
  if (!is_valid_format(sample_rate, channels, sample_format)) {
    RCLCPP_ERROR(this->get_logger(),
        "invalid format, sample_rate %ld, channels %ld, sample_format %s", sample_rate, channels,
        sample_format.c_str());
    return false;
  }

  if ((fragment_ms <= 0) || (fragment_ms > AUDIO_CAPTURE_MAX_FRAGMENT_MS)) {
    RCLCPP_ERROR(this->get_logger(), "invalid fragment_ms %ld", fragment_ms);
    return false;
  }

  if (capture_gain < 0) {
    RCLCPP_ERROR(this->get_logger(), "invalid capture_gain %f", capture_gain);
    return false;
  }

  sample_rate_ = static_cast<uint32_t>(sample_rate);
  channels_ = static_cast<uint8_t>(channels);
  sample_format_ = sample_format;
  sample_bits_ = get_sample_bits(sample_format);
  fragment_ms_ = static_cast<uint32_t>(fragment_ms);
  capture_gain_ = capture_gain;

  RCLCPP_INFO(this->get_logger(),
      "sample_rate %d, channels %d, sample_format %s, fragment_ms %d, capture_gain %f",
      sample_rate_, channels_, sample_format_.c_str(), fragment_ms_, capture_gain_);

  std::lock_guard<std::mutex> lock(data_mutex_);
  publisher_ = this->create_publisher<AudioData>(AUDIO_CAPTURE_TOPIC_NAME,
      rclcpp::QoS(rclcpp::KeepLast(AUDIO_CAPTURE_QUEUE_DEPTH)).reliable().durability_volatile());

  return true;
}

bool AudioCaptureNode::activate_channel()
{
  uint32_t stream_handle = 0;

  try {
    stream_handle = AudioManager::get_instance()->create_record_stream(sample_rate_, channels_,
        sample_bits_, "pcm", "", true, "", device_, fragment_ms_, static_cast<float>(capture_gain_),
        create_stream_listener());
  } catch (const std::exception & e) {
    RCLCPP_ERROR(this->get_logger(), "%s", e.what());
    return false;
  }
  add_stream_handle(stream_handle);

  {
    // the publisher is activated before the stream is started, the first audio frames aren't
    // dropped, it's deactivated by deactivate_channel() if the stream isn't started
    std::lock_guard<std::mutex> lock(data_mutex_);
    stream_handle_ = stream_handle;
    publisher_->on_activate();

    // the topic diagnostic exists only in the active state, no audio frame is published in others
    min_freq_ = 1000.0 / fragment_ms_;
    max_freq_ = min_freq_;
    topic_diagnostic_ = std::make_shared<diagnostic_updater::TopicDiagnostic>(
        publisher_->get_topic_name(), *updater_,
        diagnostic_updater::FrequencyStatusParam(
            &min_freq_, &max_freq_, AUDIO_CAPTURE_FREQ_TOLERANCE, AUDIO_CAPTURE_FREQ_WINDOW_SIZE),
        diagnostic_updater::TimeStampStatusParam(), this->get_clock());
  }

  if (!AudioManager::get_instance()->start_stream(stream_handle)) {
    RCLCPP_ERROR(this->get_logger(), "start stream 0x%x failed", stream_handle);
    return false;
  }

  RCLCPP_INFO(this->get_logger(), "capture stream 0x%x is started", stream_handle);

  return true;
}

void AudioCaptureNode::deactivate_channel()
{
  {
    std::lock_guard<std::mutex> lock(data_mutex_);
    if (publisher_)
      publisher_->on_deactivate();
  }

  release_stream_handles();

  std::lock_guard<std::mutex> lock(data_mutex_);
  // the updater holds the reference of the task, remove it before the task is destroyed
  if (topic_diagnostic_) {
    if (updater_)
      updater_->removeByName(topic_diagnostic_->getName());
    topic_diagnostic_.reset();
  }
  stream_handle_ = 0;
}

void AudioCaptureNode::cleanup_channel()
{
  std::lock_guard<std::mutex> lock(data_mutex_);
  publisher_.reset();
}

void AudioCaptureNode::on_stream_data(uint32_t stream_handle,
    std::shared_ptr<std::vector<uint8_t>> data_buf,
    uint64_t usec)
{
  if (!data_buf || data_buf->empty())
    return;

  bool log_enabled = latency_log_enabled_.load();
  std::chrono::steady_clock::time_point publish_start;
  if (log_enabled)
    publish_start = std::chrono::steady_clock::now();

  std::lock_guard<std::mutex> lock(data_mutex_);
  if ((stream_handle != stream_handle_) || !publisher_ || !publisher_->is_activated())
    return;

  auto msg = std::make_unique<AudioData>();
  int64_t frame_count = data_buf->size() / (channels_ * (sample_bits_ / 8));

  // the stamp is the capture time of the first sample, the latency of the backend isn't included
  auto stamp =
      this->now() - rclcpp::Duration::from_nanoseconds(frame_count * 1000000000 / sample_rate_);
  msg->header.stamp = stamp;
  msg->header.frame_id = frame_id_;
  msg->sample_rate = sample_rate_;
  msg->channels = channels_;
  msg->sample_format = sample_format_;
  msg->data = std::move(*data_buf);
  if (mute_.load())
    std::fill(msg->data.begin(), msg->data.end(), (sample_bits_ == 8) ? 0x80 : 0);

  publisher_->publish(std::move(msg));
  if (topic_diagnostic_)
    topic_diagnostic_->tick(stamp);

  if (log_enabled) {
    auto publish_end = std::chrono::steady_clock::now();
    uint64_t publish_usec =
        std::chrono::duration_cast<std::chrono::microseconds>(publish_end - publish_start).count();
    update_latency_stats(stream_handle, usec + publish_usec);
  }
}

}  // namespace audio_service
}  // namespace qrb_ros

#include "rclcpp_components/register_node_macro.hpp"
RCLCPP_COMPONENTS_REGISTER_NODE(qrb_ros::audio_service::AudioCaptureNode)
