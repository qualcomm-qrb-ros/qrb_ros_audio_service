// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

// clang-format off
#include <chrono>
#include <cstdint>
#include <map>
#include <string>

#include "qrb_ros_audio_service/audio_playback_node.hpp"
#include "qrb_audio_manager/audio_manager.hpp"
// clang-format on

using diagnostic_msgs::msg::DiagnosticStatus;
using qrb::audio_manager::AudioManager;
using qrb::audio_manager::StreamEventType;
using qrb::audio_manager::StreamType;

#define AUDIO_PLAYBACK_NODE_NAME "audio_playback"
#define AUDIO_PLAYBACK_TOPIC_NAME "audio"
#define AUDIO_PLAYBACK_DIAGNOSTIC_NAME "playback status"
#define AUDIO_PLAYBACK_QUEUE_DEPTH 10
#define AUDIO_PLAYBACK_MAX_BUFFER_MS 2000
#define AUDIO_PLAYBACK_MAX_VOLUME 100
#define AUDIO_PLAYBACK_START_TIMEOUT_MS 2000
#define AUDIO_PLAYBACK_LOG_THROTTLE_MS 5000

namespace qrb_ros
{
namespace audio_service
{

// clang-format off
static const std::map<PlaybackState, std::string> playback_state_name {
  { PlaybackState::IDLE, "idle" },
  { PlaybackState::STARTING, "starting" },
  { PlaybackState::STARTED, "started" },
  { PlaybackState::STOPPED, "stopped" },
  { PlaybackState::ABORTED, "aborted" }
};
// clang-format on

AudioPlaybackNode::AudioPlaybackNode(const rclcpp::NodeOptions & options)
  : AudioNodeBase(AUDIO_PLAYBACK_NODE_NAME, StreamType::PLAYBACK, options)
{
  this->declare_parameter<int>("buffer_ms", 300);
  this->declare_parameter<int>("volume", 80);

  add_read_only_parameters({"buffer_ms"});

  // the audio frames are written in the own callback group, the lifecycle services aren't blocked
  callback_group_ = this->create_callback_group(rclcpp::CallbackGroupType::MutuallyExclusive);
}

AudioPlaybackNode::~AudioPlaybackNode()
{
  finalize();
}

bool AudioPlaybackNode::configure_channel()
{
  auto buffer_ms = this->get_parameter("buffer_ms").as_int();
  auto volume = this->get_parameter("volume").as_int();

  if ((buffer_ms <= 0) || (buffer_ms > AUDIO_PLAYBACK_MAX_BUFFER_MS)) {
    RCLCPP_ERROR(this->get_logger(), "invalid buffer_ms %ld", buffer_ms);
    return false;
  }

  if ((volume <= 0) || (volume > AUDIO_PLAYBACK_MAX_VOLUME)) {
    RCLCPP_ERROR(this->get_logger(), "invalid volume %ld", volume);
    return false;
  }

  buffer_ms_ = static_cast<uint32_t>(buffer_ms);
  volume_ = static_cast<uint8_t>(volume);
  underrun_count_ = 0;
  dropped_count_ = 0;

  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    stream_state_ = PlaybackState::IDLE;
  }

  RCLCPP_INFO(this->get_logger(), "buffer_ms %d, volume %d", buffer_ms_, volume_.load());

  // the updater holds the reference of the task, it's removed in the cleanup
  updater_->add(AUDIO_PLAYBACK_DIAGNOSTIC_NAME, this, &AudioPlaybackNode::produce_diagnostics);

  return true;
}

bool AudioPlaybackNode::activate_channel()
{
  uint32_t stream_handle = 0;

  try {
    // the stream is created in the pcm mode because the subscription name isn't empty
    stream_handle = AudioManager::get_instance()->create_playback_stream("", sample_rate_,
        channels_, sample_bits_, "pcm", volume_.load(), "normal", 0, AUDIO_PLAYBACK_TOPIC_NAME,
        device_, buffer_ms_, create_stream_listener());
  } catch (const std::exception & e) {
    RCLCPP_ERROR(this->get_logger(), "%s", e.what());
    return false;
  }
  add_stream_handle(stream_handle);

  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    stream_handle_ = stream_handle;
    stream_state_ = PlaybackState::STARTING;
  }

  if (!AudioManager::get_instance()->start_stream(stream_handle)) {
    RCLCPP_ERROR(this->get_logger(), "start stream 0x%x failed", stream_handle);
    return false;
  }

  // the audio frames written before the stream is started are dropped, and it can't be muted
  if (!wait_stream_started(AUDIO_PLAYBACK_START_TIMEOUT_MS)) {
    RCLCPP_ERROR(this->get_logger(), "stream 0x%x isn't started", stream_handle);
    return false;
  }

  if (mute_.load() && !AudioManager::get_instance()->mute_stream(stream_handle, true)) {
    RCLCPP_ERROR(this->get_logger(), "mute stream 0x%x failed", stream_handle);
    return false;
  }

  // the subscription exists only in the active state, no audio frame is received in others
  std::lock_guard<std::mutex> lock(write_mutex_);
  active_ = true;
  rclcpp::SubscriptionOptions options;
  options.callback_group = callback_group_;
  subscription_ = this->create_subscription<AudioData>(
      AUDIO_PLAYBACK_TOPIC_NAME,
      rclcpp::QoS(rclcpp::KeepLast(AUDIO_PLAYBACK_QUEUE_DEPTH)).reliable().durability_volatile(),
      [this](const AudioData::SharedPtr msg) { on_audio_frame(msg); }, options);

  RCLCPP_INFO(this->get_logger(), "playback stream 0x%x is started", stream_handle);

  return true;
}

void AudioPlaybackNode::deactivate_channel()
{
  active_ = false;

  {
    // wait for the audio frame in writing, no audio frame is written after it
    std::lock_guard<std::mutex> lock(write_mutex_);
    subscription_.reset();
  }

  // the audio frames which aren't played are dropped
  release_stream_handles();

  std::lock_guard<std::mutex> lock(state_mutex_);
  stream_handle_ = 0;
  if (stream_state_ != PlaybackState::ABORTED)
    stream_state_ = PlaybackState::IDLE;
}

void AudioPlaybackNode::cleanup_channel()
{
  if (updater_)
    updater_->removeByName(AUDIO_PLAYBACK_DIAGNOSTIC_NAME);
}

void AudioPlaybackNode::on_stream_event(uint32_t stream_handle, StreamEventType event)
{
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (stream_handle == stream_handle_.load()) {
      switch (event) {
        case StreamEventType::START:
          stream_state_ = PlaybackState::STARTED;
          break;
        case StreamEventType::STOP:
          if (stream_state_ != PlaybackState::ABORTED)
            stream_state_ = PlaybackState::STOPPED;
          break;
        case StreamEventType::ABORT:
          stream_state_ = PlaybackState::ABORTED;
          break;
        case StreamEventType::UNDERFLOW:
          underrun_count_++;
          break;
        default:
          break;
      }
    }
  }
  state_cv_.notify_all();

  AudioNodeBase::on_stream_event(stream_handle, event);
}

bool AudioPlaybackNode::update_parameter(const rclcpp::Parameter & param, std::string & reason)
{
  if (param.get_name() == "volume") {
    auto volume = param.as_int();
    if ((volume <= 0) || (volume > AUDIO_PLAYBACK_MAX_VOLUME)) {
      reason = "invalid volume " + std::to_string(volume);
      return false;
    }

    // the volume is applied when the stream is created if the node isn't active
    if (active_.load() && !AudioManager::get_instance()->set_stream_volume(
                              stream_handle_.load(), static_cast<uint8_t>(volume))) {
      reason = "set stream volume " + std::to_string(volume) + " failed";
      return false;
    }

    volume_ = static_cast<uint8_t>(volume);
    RCLCPP_INFO(this->get_logger(), "volume set to %ld", volume);
    return true;
  }

  // the mute is applied when the stream is started if the node isn't active
  if ((param.get_name() == "mute") && active_.load() && (param.as_bool() != mute_.load())) {
    if (!AudioManager::get_instance()->mute_stream(stream_handle_.load(), param.as_bool())) {
      reason = std::string("set stream mute ") + (param.as_bool() ? "true" : "false") + " failed";
      return false;
    }
  }

  return AudioNodeBase::update_parameter(param, reason);
}

bool AudioPlaybackNode::wait_stream_started(uint32_t timeout_ms)
{
  std::unique_lock<std::mutex> lock(state_mutex_);
  state_cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
      [this] { return stream_state_ != PlaybackState::STARTING; });

  return stream_state_ == PlaybackState::STARTED;
}

void AudioPlaybackNode::on_audio_frame(const AudioData::SharedPtr msg)
{
  std::lock_guard<std::mutex> lock(write_mutex_);
  if (!active_.load() || msg->data.empty())
    return;

  if ((msg->sample_rate != sample_rate_) || (msg->channels != channels_) ||
      (msg->sample_format != sample_format_) ||
      (msg->data.size() % (channels_ * (sample_bits_ / 8)) != 0)) {
    dropped_count_++;
    RCLCPP_WARN_THROTTLE(this->get_logger(), *this->get_clock(), AUDIO_PLAYBACK_LOG_THROTTLE_MS,
        "drop the audio frame, sample_rate %d, channels %d, sample_format %s, size %zu",
        msg->sample_rate, msg->channels, msg->sample_format.c_str(), msg->data.size());
    return;
  }

  bool log_enabled = latency_log_enabled_.load();
  std::chrono::steady_clock::time_point write_start;
  if (log_enabled)
    write_start = std::chrono::steady_clock::now();

  auto stream_handle = stream_handle_.load();
  if (!AudioManager::get_instance()->write_stream(
          stream_handle, msg->data.data(), msg->data.size())) {
    RCLCPP_WARN_THROTTLE(this->get_logger(), *this->get_clock(), AUDIO_PLAYBACK_LOG_THROTTLE_MS,
        "write stream 0x%x failed", stream_handle);
    return;
  }

  if (log_enabled) {
    auto write_end = std::chrono::steady_clock::now();
    uint64_t write_usec =
        std::chrono::duration_cast<std::chrono::microseconds>(write_end - write_start).count();
    update_latency_stats(stream_handle, write_usec);
  }
}

void AudioPlaybackNode::produce_diagnostics(diagnostic_updater::DiagnosticStatusWrapper & stat)
{
  PlaybackState state;

  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    state = stream_state_;
  }

  if (state == PlaybackState::ABORTED)
    stat.summary(DiagnosticStatus::ERROR, "stream aborted");
  else if (!active_.load())
    stat.summary(DiagnosticStatus::OK, "inactive");
  else if (state == PlaybackState::STARTED)
    stat.summary(DiagnosticStatus::OK, "active");
  else
    stat.summary(DiagnosticStatus::WARN, "stream " + playback_state_name.at(state));

  stat.add("stream state", playback_state_name.at(state));
  stat.add("volume", static_cast<int>(volume_.load()));
  stat.add("mute", mute_.load() ? "true" : "false");
  stat.add("underrun count", underrun_count_.load());
  stat.add("dropped frames", dropped_count_.load());
}

}  // namespace audio_service
}  // namespace qrb_ros

#include "rclcpp_components/register_node_macro.hpp"
RCLCPP_COMPONENTS_REGISTER_NODE(qrb_ros::audio_service::AudioPlaybackNode)
