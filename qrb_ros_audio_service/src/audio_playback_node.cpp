// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

// clang-format off
#include <algorithm>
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
#define AUDIO_PLAYBACK_MAX_IDLE_TIMEOUT_MS 60000
#define AUDIO_PLAYBACK_MAX_PENDING_MS 2000
#define AUDIO_PLAYBACK_CHECK_PERIOD_MS 20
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

static std::string format_to_string(const PlaybackFormat & format)
{
  return std::to_string(format.sample_rate) + "Hz " + std::to_string(format.channels) + "ch " +
         format.sample_format;
}

// the duration of the audio data, the format must be valid
static uint64_t get_data_usec(const PlaybackFormat & format, size_t size)
{
  uint64_t frame_bytes = static_cast<uint64_t>(format.channels) * (format.sample_bits / 8);
  return static_cast<uint64_t>(size) / frame_bytes * 1000000 / format.sample_rate;
}

AudioPlaybackNode::AudioPlaybackNode(const rclcpp::NodeOptions & options)
  : AudioNodeBase(AUDIO_PLAYBACK_NODE_NAME, StreamType::PLAYBACK, options)
{
  this->declare_parameter<int>("buffer_ms", 300);
  this->declare_parameter<int>("idle_timeout_ms", 1000);
  this->declare_parameter<int>("volume", 80);
  // the audio service routes its playback streams to the node, read by audio_service.launch.py
  this->declare_parameter<bool>("auto_route", false);

  add_read_only_parameters({"buffer_ms", "idle_timeout_ms", "auto_route"});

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
  auto idle_timeout_ms = this->get_parameter("idle_timeout_ms").as_int();
  auto volume = this->get_parameter("volume").as_int();

  if ((buffer_ms <= 0) || (buffer_ms > AUDIO_PLAYBACK_MAX_BUFFER_MS)) {
    RCLCPP_ERROR(this->get_logger(), "invalid buffer_ms %ld", buffer_ms);
    return false;
  }

  if ((idle_timeout_ms <= 0) || (idle_timeout_ms > AUDIO_PLAYBACK_MAX_IDLE_TIMEOUT_MS)) {
    RCLCPP_ERROR(this->get_logger(), "invalid idle_timeout_ms %ld", idle_timeout_ms);
    return false;
  }

  if ((volume <= 0) || (volume > AUDIO_PLAYBACK_MAX_VOLUME)) {
    RCLCPP_ERROR(this->get_logger(), "invalid volume %ld", volume);
    return false;
  }

  buffer_ms_ = static_cast<uint32_t>(buffer_ms);
  idle_timeout_ms_ = static_cast<uint32_t>(idle_timeout_ms);
  volume_ = static_cast<uint8_t>(volume);
  underrun_count_ = 0;
  dropped_count_ = 0;
  open_count_ = 0;

  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    stream_state_ = PlaybackState::IDLE;
  }

  RCLCPP_INFO(this->get_logger(), "buffer_ms %d, idle_timeout_ms %d, volume %d", buffer_ms_,
      idle_timeout_ms_, volume_.load());

  // the updater holds the reference of the task, it's removed in the cleanup
  updater_->add(AUDIO_PLAYBACK_DIAGNOSTIC_NAME, this, &AudioPlaybackNode::produce_diagnostics);

  return true;
}

bool AudioPlaybackNode::activate_channel()
{
  // the stream is opened with the format of the first audio frame
  std::lock_guard<std::mutex> lock(write_mutex_);
  active_ = true;

  // the subscription exists only in the active state, no audio frame is received in others
  rclcpp::SubscriptionOptions options;
  options.callback_group = callback_group_;
  subscription_ = this->create_subscription<AudioData>(
      AUDIO_PLAYBACK_TOPIC_NAME,
      rclcpp::QoS(rclcpp::KeepLast(AUDIO_PLAYBACK_QUEUE_DEPTH)).reliable().durability_volatile(),
      [this](const AudioData::SharedPtr msg) { on_audio_frame(msg); }, options);

  // the timer is in the same callback group, it doesn't run with the audio frame callback
  check_timer_ = this->create_wall_timer(
      std::chrono::milliseconds(AUDIO_PLAYBACK_CHECK_PERIOD_MS), [this] { on_check_timer(); },
      callback_group_);

  RCLCPP_INFO(this->get_logger(), "playback channel is started");

  return true;
}

void AudioPlaybackNode::deactivate_channel()
{
  active_ = false;

  // wait for the audio frame in writing, no audio frame is written after it
  std::lock_guard<std::mutex> lock(write_mutex_);
  subscription_.reset();
  if (check_timer_) {
    check_timer_->cancel();
    check_timer_.reset();
  }

  // the audio frames which aren't played are dropped
  pending_frames_.clear();
  pending_usec_ = 0;
  close_stream();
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
          // the data written before is played, it's cleared when a new frame is written
          underrun_count_++;
          drained_ = true;
          break;
        case StreamEventType::DRAINED:
          // the drain of the data written before a new frame is ignored
          drain_pending_ = false;
          if (drain_requested_.load())
            drained_ = true;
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

    // the volume is applied when the stream is opened if no stream is opened
    std::lock_guard<std::mutex> lock(write_mutex_);
    auto stream_handle = stream_handle_.load();
    if ((stream_handle != 0) && !AudioManager::get_instance()->set_stream_volume(
                                    stream_handle, static_cast<uint8_t>(volume))) {
      reason = "set stream volume " + std::to_string(volume) + " failed";
      return false;
    }

    volume_ = static_cast<uint8_t>(volume);
    RCLCPP_INFO(this->get_logger(), "volume set to %ld", volume);
    return true;
  }

  if (param.get_name() == "mute") {
    // the mute is applied when the stream is opened if no stream is opened
    std::lock_guard<std::mutex> lock(write_mutex_);
    auto stream_handle = stream_handle_.load();
    if ((stream_handle != 0) && (param.as_bool() != mute_.load()) &&
        !AudioManager::get_instance()->mute_stream(stream_handle, param.as_bool())) {
      reason = std::string("set stream mute ") + (param.as_bool() ? "true" : "false") + " failed";
      return false;
    }

    return AudioNodeBase::update_parameter(param, reason);
  }

  return AudioNodeBase::update_parameter(param, reason);
}

bool AudioPlaybackNode::open_stream(const PlaybackFormat & format)
{
  uint32_t stream_handle = 0;

  try {
    // the stream is created in the pcm mode because the subscription name isn't empty
    stream_handle = AudioManager::get_instance()->create_playback_stream("", format.sample_rate,
        format.channels, format.sample_bits, "pcm", volume_.load(), "normal", 0,
        AUDIO_PLAYBACK_TOPIC_NAME, device_, buffer_ms_, create_stream_listener());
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
  stream_format_ = format;
  drained_ = true;
  drain_requested_ = false;
  drain_pending_ = false;
  frame_usec_ = 0;
  played_time_ = Clock::now();
  last_write_time_ = played_time_;

  if (!AudioManager::get_instance()->start_stream(stream_handle)) {
    RCLCPP_ERROR(this->get_logger(), "start stream 0x%x failed", stream_handle);
    close_stream();
    return false;
  }

  // the audio frames written before the stream is started are dropped, and it can't be muted
  if (!wait_stream_started(AUDIO_PLAYBACK_START_TIMEOUT_MS)) {
    RCLCPP_ERROR(this->get_logger(), "stream 0x%x isn't started", stream_handle);
    close_stream();
    return false;
  }

  if (mute_.load() && !AudioManager::get_instance()->mute_stream(stream_handle, true)) {
    RCLCPP_ERROR(this->get_logger(), "mute stream 0x%x failed", stream_handle);
    close_stream();
    return false;
  }

  open_count_++;
  RCLCPP_INFO(this->get_logger(), "playback stream 0x%x is opened, %s", stream_handle,
      format_to_string(format).c_str());

  return true;
}

void AudioPlaybackNode::close_stream()
{
  auto stream_handle = stream_handle_.load();
  if (stream_handle == 0)
    return;

  // the audio data which isn't played is dropped
  release_stream_handles();

  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    stream_handle_ = 0;
    if (stream_state_ != PlaybackState::ABORTED)
      stream_state_ = PlaybackState::IDLE;
  }
  stream_format_ = PlaybackFormat();

  RCLCPP_INFO(this->get_logger(), "playback stream 0x%x is closed", stream_handle);
}

bool AudioPlaybackNode::is_drained(Clock::time_point now)
{
  // the written data is played if the stream underflows or is drained, or the estimated time is
  // passed, the playback may start late by the prebuffer of the stream
  return drained_.load() || (now >= played_time_ + std::chrono::milliseconds(buffer_ms_));
}

void AudioPlaybackNode::drain_stream(Clock::time_point now)
{
  // the short audio data which is less than the prebuffer is played only when it's drained
  if (drained_.load() || drain_requested_.load() ||
      (now < last_write_time_ + std::chrono::microseconds(frame_usec_ * 2)))
    return;

  drain_requested_ = true;
  if (drain_pending_.load())
    return;

  auto stream_handle = stream_handle_.load();
  if (AudioManager::get_instance()->drain_stream(stream_handle))
    drain_pending_ = true;
  else
    RCLCPP_DEBUG(this->get_logger(), "drain stream 0x%x failed", stream_handle);
}

void AudioPlaybackNode::write_frame(const AudioData::SharedPtr & msg)
{
  bool log_enabled = latency_log_enabled_.load();
  auto write_start = Clock::now();

  auto stream_handle = stream_handle_.load();
  drained_ = false;
  drain_requested_ = false;
  if (!AudioManager::get_instance()->write_stream(
          stream_handle, msg->data.data(), msg->data.size())) {
    RCLCPP_WARN_THROTTLE(this->get_logger(), *this->get_clock(), AUDIO_PLAYBACK_LOG_THROTTLE_MS,
        "write stream 0x%x failed", stream_handle);
    return;
  }

  auto write_end = Clock::now();
  last_write_time_ = write_end;
  frame_usec_ = get_data_usec(stream_format_, msg->data.size());
  played_time_ = std::max(write_end, played_time_) + std::chrono::microseconds(frame_usec_);

  if (log_enabled) {
    uint64_t write_usec =
        std::chrono::duration_cast<std::chrono::microseconds>(write_end - write_start).count();
    update_latency_stats(stream_handle, write_usec);
  }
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
  if (!active_.load())
    return;

  PlaybackFormat format;
  format.sample_rate = msg->sample_rate;
  format.channels = msg->channels;
  format.sample_format = msg->sample_format;
  format.sample_bits = get_sample_bits(msg->sample_format);

  // the frame must be in a valid format and contain the whole audio frames
  if (msg->data.empty() || !is_valid_format(msg->sample_rate, msg->channels, msg->sample_format) ||
      (msg->data.size() % (format.channels * (format.sample_bits / 8)) != 0)) {
    dropped_count_++;
    RCLCPP_WARN_THROTTLE(this->get_logger(), *this->get_clock(), AUDIO_PLAYBACK_LOG_THROTTLE_MS,
        "drop the invalid audio frame, sample_rate %d, channels %d, sample_format %s, size %zu",
        msg->sample_rate, msg->channels, msg->sample_format.c_str(), msg->data.size());
    return;
  }

  if (stream_handle_.load() == 0) {
    if (!open_stream(format)) {
      dropped_count_++;
      return;
    }
    write_frame(msg);
    return;
  }

  if (pending_frames_.empty() && (format == stream_format_)) {
    write_frame(msg);
    return;
  }

  // the stream is reopened when the data of the old format is played, the frames of the new
  // format wait for it, the frames of the old format or another format are dropped
  if (pending_frames_.empty())
    pending_format_ = format;

  auto usec = get_data_usec(format, msg->data.size());
  if ((format != pending_format_) ||
      (pending_usec_ + usec > AUDIO_PLAYBACK_MAX_PENDING_MS * 1000ULL)) {
    dropped_count_++;
    RCLCPP_WARN_THROTTLE(this->get_logger(), *this->get_clock(), AUDIO_PLAYBACK_LOG_THROTTLE_MS,
        "drop the audio frame of %s, the stream of %s is draining",
        format_to_string(format).c_str(), format_to_string(stream_format_).c_str());
    return;
  }

  if (pending_frames_.empty())
    RCLCPP_INFO(this->get_logger(), "wait for the stream of %s to be drained, the new format %s",
        format_to_string(stream_format_).c_str(), format_to_string(format).c_str());

  pending_frames_.push_back(msg);
  pending_usec_ += usec;
}

void AudioPlaybackNode::on_check_timer()
{
  std::lock_guard<std::mutex> lock(write_mutex_);
  if (!active_.load() || (stream_handle_.load() == 0))
    return;

  auto now = Clock::now();
  drain_stream(now);
  if (!is_drained(now))
    return;

  if (pending_frames_.empty()) {
    // close the idle stream, it's reopened by the next audio frame
    if (now >= last_write_time_ + std::chrono::milliseconds(idle_timeout_ms_))
      close_stream();
    return;
  }

  // reopen the stream with the new format and write the waiting frames
  close_stream();
  std::deque<AudioData::SharedPtr> frames;
  frames.swap(pending_frames_);
  pending_usec_ = 0;

  if (!open_stream(pending_format_)) {
    dropped_count_ += frames.size();
    return;
  }

  for (const auto & frame : frames)
    write_frame(frame);
}

void AudioPlaybackNode::produce_diagnostics(diagnostic_updater::DiagnosticStatusWrapper & stat)
{
  PlaybackState state;
  uint32_t stream_handle;

  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    state = stream_state_;
    stream_handle = stream_handle_.load();
  }

  std::string format;
  size_t pending_frames;
  {
    std::lock_guard<std::mutex> lock(write_mutex_);
    format = (stream_handle != 0) ? format_to_string(stream_format_) : "none";
    pending_frames = pending_frames_.size();
  }

  if (state == PlaybackState::ABORTED)
    stat.summary(DiagnosticStatus::ERROR, "stream aborted");
  else if (!active_.load())
    stat.summary(DiagnosticStatus::OK, "inactive");
  else if (stream_handle == 0)
    stat.summary(DiagnosticStatus::OK, "active, idle");
  else if (state == PlaybackState::STARTED)
    stat.summary(DiagnosticStatus::OK, (pending_frames != 0) ? "active, draining" : "active");
  else
    stat.summary(DiagnosticStatus::WARN, "stream " + playback_state_name.at(state));

  stat.add("stream state", playback_state_name.at(state));
  stat.add("stream format", format);
  stat.add("pending frames", pending_frames);
  stat.add("open count", open_count_.load());
  stat.add("volume", static_cast<int>(volume_.load()));
  stat.add("mute", mute_.load() ? "true" : "false");
  stat.add("underrun count", underrun_count_.load());
  stat.add("dropped frames", dropped_count_.load());
}

}  // namespace audio_service
}  // namespace qrb_ros

#include "rclcpp_components/register_node_macro.hpp"
RCLCPP_COMPONENTS_REGISTER_NODE(qrb_ros::audio_service::AudioPlaybackNode)
