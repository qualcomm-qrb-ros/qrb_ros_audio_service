// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#ifndef QRB_ROS_AUDIO_SERVICE__AUDIO_PLAYBACK_NODE_HPP_
#define QRB_ROS_AUDIO_SERVICE__AUDIO_PLAYBACK_NODE_HPP_

// clang-format off
#include <atomic>
#include <condition_variable>
#include <cstdint>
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

// The lifecycle node plays one audio channel, the audio frames are subscribed and played only
// when it's active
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
  uint32_t buffer_ms_{0};
  std::atomic<uint8_t> volume_{0};
  rclcpp::CallbackGroup::SharedPtr callback_group_{nullptr};

  // protect the members used in the subscription callback
  std::mutex write_mutex_;
  std::atomic<bool> active_{false};
  std::atomic<uint32_t> stream_handle_{0};
  rclcpp::Subscription<AudioData>::SharedPtr subscription_{nullptr};

  // protect the stream state updated in the audio backend thread, the stream APIs of audio
  // manager can't be called with it held
  std::mutex state_mutex_;
  std::condition_variable state_cv_;
  PlaybackState stream_state_{PlaybackState::IDLE};
  std::atomic<uint64_t> underrun_count_{0};
  std::atomic<uint64_t> dropped_count_{0};

  bool wait_stream_started(uint32_t timeout_ms);
  void on_audio_frame(const AudioData::SharedPtr msg);
  void produce_diagnostics(diagnostic_updater::DiagnosticStatusWrapper & stat);
};

}  // namespace audio_service
}  // namespace qrb_ros

#endif  // QRB_ROS_AUDIO_SERVICE__AUDIO_PLAYBACK_NODE_HPP_
