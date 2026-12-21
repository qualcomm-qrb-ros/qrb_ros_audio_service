// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

// clang-format off
#include <algorithm>
#include <chrono>
#include <cstdint>

#include "qrb_ros_audio_service/audio_node_base.hpp"
#include "qrb_audio_common_lib/audio_common_wrapper.hpp"
#include "qrb_audio_manager/audio_manager.hpp"
// clang-format on

using namespace std::placeholders;

using lifecycle_msgs::msg::State;
using qrb::audio_manager::AudioManager;
using qrb::audio_manager::StreamEventType;
using qrb::audio_manager::StreamListener;
using qrb::audio_manager::StreamType;

#define AUDIO_BACKEND_PREPARE_TIMEOUT_MS 5000
#define AUDIO_NODE_MAX_SAMPLE_RATE 384000
#define AUDIO_NODE_MAX_CHANNELS 32
#define AUDIO_NODE_EVENT_LOG_THROTTLE_MS 5000

namespace qrb_ros
{
namespace audio_service
{

AudioNodeBase::AudioNodeBase(const std::string & node_name,
    StreamType stream_type,
    const rclcpp::NodeOptions & options)
  : LifecycleNode(node_name, options), stream_type_(stream_type)
{
  auto autostart = this->declare_parameter<bool>("autostart", false);
  this->declare_parameter<std::string>("device", "");
  this->declare_parameter<int>("sample_rate", 16000);
  this->declare_parameter<int>("channels", 1);
  this->declare_parameter<std::string>("sample_format", AudioData::S16LE);
  mute_ = this->declare_parameter<bool>("mute", false);
  latency_log_enabled_ = this->declare_parameter<bool>("enable_latency_log", false);

  add_read_only_parameters({"autostart", "device", "sample_rate", "channels", "sample_format"});

  param_callback_handle_ =
      this->add_on_set_parameters_callback(std::bind(&AudioNodeBase::on_set_parameters, this, _1));

  latency_log_timer_ = this->create_wall_timer(
      std::chrono::seconds(1), std::bind(&AudioNodeBase::on_latency_log_timer, this));

  // the node isn't shut down when the context is shut down, release the audio streams before it
  pre_shutdown_handle_ = this->get_node_base_interface()->get_context()->add_pre_shutdown_callback(
      [this] { on_pre_shutdown(); });

  // the transitions can't be triggered in the constructor, the derived class isn't constructed
  if (autostart)
    autostart_timer_ = this->create_wall_timer(
        std::chrono::milliseconds(0), std::bind(&AudioNodeBase::on_autostart_timer, this));
}

AudioNodeBase::~AudioNodeBase()
{
  this->get_node_base_interface()->get_context()->remove_pre_shutdown_callback(
      pre_shutdown_handle_);
}

CallbackReturn AudioNodeBase::on_configure(const rclcpp_lifecycle::State & previous_state)
{
  RCLCPP_INFO(
      this->get_logger(), "on_configure, previous state %s", previous_state.label().c_str());

  if (!read_parameters())
    return CallbackReturn::FAILURE;

  AudioManager::get_instance();

  auto ret = qrb::audio_common_lib::audio_backend_prepare(AUDIO_BACKEND_PREPARE_TIMEOUT_MS);
  if (ret != 0) {
    RCLCPP_ERROR(this->get_logger(), "audio backend isn't ready, error %d", ret);
    return CallbackReturn::FAILURE;
  }

  auto type = (stream_type_ == StreamType::RECORD) ? qrb::audio_common_lib::StreamType::Capture :
                                                     qrb::audio_common_lib::StreamType::Playback;
  if (!qrb::audio_common_lib::audio_device_exists(type, device_)) {
    RCLCPP_ERROR(this->get_logger(), "device %s doesn't exist", device_.c_str());
    return CallbackReturn::FAILURE;
  }

  updater_ = std::make_shared<diagnostic_updater::Updater>(this);
  updater_->setHardwareID(this->get_fully_qualified_name());

  if (!configure_channel()) {
    cleanup_channel();
    updater_.reset();
    return CallbackReturn::FAILURE;
  }

  return CallbackReturn::SUCCESS;
}

CallbackReturn AudioNodeBase::on_activate(const rclcpp_lifecycle::State & previous_state)
{
  RCLCPP_INFO(this->get_logger(), "on_activate, previous state %s", previous_state.label().c_str());

  if (!activate_channel()) {
    deactivate_channel();
    return CallbackReturn::FAILURE;
  }

  return CallbackReturn::SUCCESS;
}

CallbackReturn AudioNodeBase::on_deactivate(const rclcpp_lifecycle::State & previous_state)
{
  RCLCPP_INFO(
      this->get_logger(), "on_deactivate, previous state %s", previous_state.label().c_str());

  deactivate_channel();

  return CallbackReturn::SUCCESS;
}

CallbackReturn AudioNodeBase::on_cleanup(const rclcpp_lifecycle::State & previous_state)
{
  RCLCPP_INFO(this->get_logger(), "on_cleanup, previous state %s", previous_state.label().c_str());

  cleanup_channel();
  updater_.reset();

  return CallbackReturn::SUCCESS;
}

CallbackReturn AudioNodeBase::on_shutdown(const rclcpp_lifecycle::State & previous_state)
{
  RCLCPP_INFO(this->get_logger(), "on_shutdown, previous state %s", previous_state.label().c_str());

  release_channel();

  return CallbackReturn::SUCCESS;
}

CallbackReturn AudioNodeBase::on_error(const rclcpp_lifecycle::State & previous_state)
{
  RCLCPP_ERROR(this->get_logger(), "on_error, previous state %s", previous_state.label().c_str());

  release_channel();

  return CallbackReturn::SUCCESS;
}

void AudioNodeBase::on_stream_data(uint32_t stream_handle,
    std::shared_ptr<std::vector<uint8_t>> data_buf,
    uint64_t usec)
{
  (void)stream_handle;
  (void)data_buf;
  (void)usec;
}

void AudioNodeBase::on_stream_event(uint32_t stream_handle, StreamEventType event)
{
  switch (event) {
    case StreamEventType::ABORT: {
      RCLCPP_ERROR(this->get_logger(), "stream 0x%x is aborted", stream_handle);
      // the stream APIs of audio manager can't be called in the audio backend thread
      std::lock_guard<std::mutex> lock(abort_timer_mutex_);
      if (!abort_timer_)
        abort_timer_ = this->create_wall_timer(
            std::chrono::milliseconds(0), [this, stream_handle] { on_abort_timer(stream_handle); });
      break;
    }
    case StreamEventType::UNDERFLOW:
      RCLCPP_WARN_THROTTLE(this->get_logger(), *this->get_clock(), AUDIO_NODE_EVENT_LOG_THROTTLE_MS,
          "stream 0x%x underflow", stream_handle);
      break;
    case StreamEventType::OVERFLOW:
      RCLCPP_WARN_THROTTLE(this->get_logger(), *this->get_clock(), AUDIO_NODE_EVENT_LOG_THROTTLE_MS,
          "stream 0x%x overflow", stream_handle);
      break;
    default:
      RCLCPP_DEBUG(
          this->get_logger(), "stream 0x%x event %d", stream_handle, static_cast<int>(event));
      break;
  }
}

void AudioNodeBase::add_read_only_parameters(const std::vector<std::string> & names)
{
  read_only_params_.insert(names.begin(), names.end());
}

StreamListener AudioNodeBase::create_stream_listener()
{
  StreamListener listener;
  listener.on_data = std::bind(&AudioNodeBase::on_stream_data, this, _1, _2, _3);
  listener.on_event = std::bind(&AudioNodeBase::on_stream_event, this, _1, _2);

  return listener;
}

void AudioNodeBase::add_stream_handle(uint32_t stream_handle)
{
  std::lock_guard<std::mutex> lock(stream_handles_mutex_);
  stream_handles_.push_back(stream_handle);
}

bool AudioNodeBase::has_stream_handle(uint32_t stream_handle)
{
  std::lock_guard<std::mutex> lock(stream_handles_mutex_);
  return std::find(stream_handles_.begin(), stream_handles_.end(), stream_handle) !=
         stream_handles_.end();
}

bool AudioNodeBase::release_stream_handles()
{
  std::vector<uint32_t> stream_handles;

  {
    std::lock_guard<std::mutex> lock(stream_handles_mutex_);
    stream_handles.swap(stream_handles_);
  }

  if (stream_handles.empty())
    return true;

  // the lock isn't held, the audio backend thread may call back to the node
  auto ret = AudioManager::get_instance()->release_streams(stream_handles);
  if (!ret)
    RCLCPP_ERROR(this->get_logger(), "release streams failed");

  return ret;
}

void AudioNodeBase::update_latency_stats(uint32_t stream_handle, uint64_t latency_usec)
{
  std::lock_guard<std::mutex> lock(latency_stats_mutex_);
  auto & stats = latency_stats_[stream_handle];
  stats.count++;
  stats.sum_usec += latency_usec;
  stats.max_usec = std::max(stats.max_usec, latency_usec);
  stats.min_usec = std::min(stats.min_usec, latency_usec);
}

void AudioNodeBase::finalize()
{
  if (this->get_current_state().id() == State::PRIMARY_STATE_FINALIZED)
    return;

  this->shutdown();
}

rcl_interfaces::msg::SetParametersResult AudioNodeBase::on_set_parameters(
    const std::vector<rclcpp::Parameter> & params)
{
  rcl_interfaces::msg::SetParametersResult result;
  result.successful = true;

  auto state_id = this->get_current_state().id();
  for (const auto & param : params) {
    if ((read_only_params_.count(param.get_name()) > 0) &&
        (state_id != State::PRIMARY_STATE_UNCONFIGURED)) {
      result.successful = false;
      result.reason =
          "parameter " + param.get_name() + " can be changed only in the unconfigured state";
      RCLCPP_ERROR(this->get_logger(), "%s", result.reason.c_str());
      return result;
    }
  }

  for (const auto & param : params) {
    if (!update_parameter(param, result.reason)) {
      result.successful = false;
      RCLCPP_ERROR(this->get_logger(), "%s", result.reason.c_str());
      return result;
    }
  }

  return result;
}

bool AudioNodeBase::update_parameter(const rclcpp::Parameter & param, std::string & reason)
{
  (void)reason;

  if (param.get_name() == "mute") {
    mute_ = param.as_bool();
    RCLCPP_INFO(this->get_logger(), "mute set to %s", mute_ ? "true" : "false");
  } else if (param.get_name() == "enable_latency_log") {
    latency_log_enabled_ = param.as_bool();
    RCLCPP_INFO(this->get_logger(), "enable_latency_log set to %s",
        latency_log_enabled_ ? "true" : "false");
  }

  return true;
}

bool AudioNodeBase::read_parameters()
{
  device_ = this->get_parameter("device").as_string();
  auto sample_rate = this->get_parameter("sample_rate").as_int();
  auto channels = this->get_parameter("channels").as_int();
  auto sample_format = this->get_parameter("sample_format").as_string();
  auto sample_bits = get_sample_bits(sample_format);

  if ((sample_rate <= 0) || (sample_rate > AUDIO_NODE_MAX_SAMPLE_RATE)) {
    RCLCPP_ERROR(this->get_logger(), "invalid sample_rate %ld", sample_rate);
    return false;
  }

  if ((channels <= 0) || (channels > AUDIO_NODE_MAX_CHANNELS)) {
    RCLCPP_ERROR(this->get_logger(), "invalid channels %ld", channels);
    return false;
  }

  if (sample_bits == 0) {
    RCLCPP_ERROR(this->get_logger(), "invalid sample_format %s", sample_format.c_str());
    return false;
  }

  sample_rate_ = static_cast<uint32_t>(sample_rate);
  channels_ = static_cast<uint8_t>(channels);
  sample_format_ = sample_format;
  sample_bits_ = sample_bits;

  // the channel name is the last part of the namespace, e.g. mic for /robot/mic
  std::string ns = this->get_namespace();
  frame_id_ = ns.substr(ns.find_last_of('/') + 1);
  if (frame_id_.empty())
    frame_id_ = this->get_name();

  RCLCPP_INFO(this->get_logger(),
      "device %s, sample_rate %d, channels %d, sample_format %s, frame_id %s", device_.c_str(),
      sample_rate_, channels_, sample_format_.c_str(), frame_id_.c_str());

  return true;
}

void AudioNodeBase::release_channel()
{
  deactivate_channel();
  cleanup_channel();
  updater_.reset();
}

void AudioNodeBase::on_autostart_timer()
{
  autostart_timer_->cancel();

  if (this->configure().id() != State::PRIMARY_STATE_INACTIVE)
    return;

  this->activate();
}

void AudioNodeBase::on_abort_timer(uint32_t stream_handle)
{
  {
    std::lock_guard<std::mutex> lock(abort_timer_mutex_);
    abort_timer_->cancel();
    abort_timer_.reset();
  }

  if (!has_stream_handle(stream_handle) ||
      (this->get_current_state().id() != State::PRIMARY_STATE_ACTIVE))
    return;

  RCLCPP_ERROR(
      this->get_logger(), "deactivate the node because stream 0x%x is aborted", stream_handle);
  this->deactivate();
}

void AudioNodeBase::on_latency_log_timer()
{
  if (!latency_log_enabled_.load())
    return;

  std::lock_guard<std::mutex> lock(latency_stats_mutex_);

  for (auto & [handle, stats] : latency_stats_) {
    if (stats.count == 0)
      continue;
    RCLCPP_INFO(this->get_logger(),
        "[latency][%s] handle=0x%x avg=%luus min=%luus max=%luus count=%lu",
        (stream_type_ == StreamType::RECORD) ? "capture" : "playback", handle,
        stats.sum_usec / stats.count, stats.min_usec, stats.max_usec, stats.count);
  }
  latency_stats_.clear();
}

void AudioNodeBase::on_pre_shutdown()
{
  if (this->get_current_state().id() == State::PRIMARY_STATE_FINALIZED)
    return;

  RCLCPP_INFO(this->get_logger(), "the context is shutting down, shut down the node");
  finalize();
}

}  // namespace audio_service
}  // namespace qrb_ros
