// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#ifndef QRB_ROS_AUDIO_SERVICE__AUDIO_PLAYBACK_NODE_HPP_
#define QRB_ROS_AUDIO_SERVICE__AUDIO_PLAYBACK_NODE_HPP_

// clang-format off
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>

#include "qrb_ros_audio_service/audio_node_base.hpp"
#include "qrb_ros_audio_service_msgs/msg/audio_data.hpp"
// clang-format on

namespace qrb_ros
{
namespace audio_service
{

enum class PlaybackState
{
  IDLE = 0,
  STARTING,
  STARTED,
  STOPPED,
  ABORTED
};

// the format of the playback stream, it's the format of the audio frames
struct PlaybackFormat
{
  uint32_t sample_rate = 0;
  uint8_t channels = 0;
  std::string sample_format;
  uint8_t sample_bits = 0;

  bool operator==(const PlaybackFormat & other) const
  {
    return (sample_rate == other.sample_rate) && (channels == other.channels) &&
           (sample_format == other.sample_format);
  }
  bool operator!=(const PlaybackFormat & other) const { return !(*this == other); }
};

// The lifecycle node plays one audio channel, the audio frames are subscribed and played only
// when it's active. The stream is opened with the format of the audio frames, it's reopened when
// the format is changed and closed when no audio frame is received for idle_timeout_ms.
class AudioPlaybackNode : public AudioNodeBase
{
public:
  explicit AudioPlaybackNode(const rclcpp::NodeOptions & options);
  ~AudioPlaybackNode();

protected:
  bool configure_channel() override;
  bool activate_channel() override;
  void deactivate_channel() override;
  void cleanup_channel() override;
  void on_stream_event(uint32_t stream_handle, qrb::audio_manager::StreamEventType event) override;
  bool update_parameter(const rclcpp::Parameter & param, std::string & reason) override;

private:
  using Clock = std::chrono::steady_clock;

  uint32_t buffer_ms_{0};
  uint32_t idle_timeout_ms_{0};
  std::atomic<uint8_t> volume_{0};
  rclcpp::CallbackGroup::SharedPtr callback_group_{nullptr};

  // protect the stream and the members used in the subscription and the timer callbacks
  std::mutex write_mutex_;
  std::atomic<bool> active_{false};
  std::atomic<uint32_t> stream_handle_{0};
  rclcpp::Subscription<AudioData>::SharedPtr subscription_{nullptr};
  rclcpp::TimerBase::SharedPtr check_timer_{nullptr};
  PlaybackFormat stream_format_;
  Clock::time_point last_write_time_;
  // the time when the written data is played, it's estimated by the duration of the data
  Clock::time_point played_time_;
  // set by the underflow or the drain of the stream, all the written data is played
  std::atomic<bool> drained_{true};
  // the stream is drained when no frame is written for 2 frames, the data which isn't prebuffered
  // is played, it's cleared when a new frame is written
  std::atomic<bool> drain_requested_{false};
  // one drain is issued at a time, the pending drain is done when all the written data is played
  std::atomic<bool> drain_pending_{false};
  uint64_t frame_usec_{0};
  // the frames of the new format wait for the stream of the old format to be drained
  std::deque<AudioData::SharedPtr> pending_frames_;
  PlaybackFormat pending_format_;
  uint64_t pending_usec_{0};

  // protect the stream state updated in the audio backend thread, the stream APIs of audio
  // manager can't be called with it held
  std::mutex state_mutex_;
  std::condition_variable state_cv_;
  PlaybackState stream_state_{PlaybackState::IDLE};
  std::atomic<uint64_t> underrun_count_{0};
  std::atomic<uint64_t> dropped_count_{0};
  std::atomic<uint64_t> open_count_{0};

  bool open_stream(const PlaybackFormat & format);
  void close_stream();
  bool is_drained(Clock::time_point now);
  void drain_stream(Clock::time_point now);
  void write_frame(const AudioData::SharedPtr & msg);
  bool wait_stream_started(uint32_t timeout_ms);
  void on_audio_frame(const AudioData::SharedPtr msg);
  void on_check_timer();
  void produce_diagnostics(diagnostic_updater::DiagnosticStatusWrapper & stat);
};

}  // namespace audio_service
}  // namespace qrb_ros

#endif  // QRB_ROS_AUDIO_SERVICE__AUDIO_PLAYBACK_NODE_HPP_
