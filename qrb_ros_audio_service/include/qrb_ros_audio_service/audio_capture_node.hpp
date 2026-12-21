// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#ifndef QRB_ROS_AUDIO_SERVICE__AUDIO_CAPTURE_NODE_HPP_
#define QRB_ROS_AUDIO_SERVICE__AUDIO_CAPTURE_NODE_HPP_

// clang-format off
#include <diagnostic_updater/publisher.hpp>
#include <rclcpp_lifecycle/lifecycle_publisher.hpp>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include "qrb_ros_audio_service/audio_node_base.hpp"
#include "qrb_audio_common_lib/core/processing_capture_backend.hpp"
#include "qrb_ros_audio_service_msgs/msg/audio_vad_state.hpp"
#include "qrb_ros_audio_service_msgs/msg/audio_stream_status.hpp"
#include "qrb_ros_audio_service_msgs/msg/audio_data.hpp"
// clang-format on

namespace qrb_ros
{
namespace audio_service
{

// The lifecycle node captures one audio channel and publishes the audio frames when it's active
class AudioCaptureNode : public AudioNodeBase
{
public:
  explicit AudioCaptureNode(const rclcpp::NodeOptions & options);
  ~AudioCaptureNode();

protected:
  bool configure_channel() override;
  bool activate_channel() override;
  void deactivate_channel() override;
  void cleanup_channel() override;
  void on_stream_data(uint32_t stream_handle, std::shared_ptr<std::vector<uint8_t>> data_buf,
                      uint64_t usec) override;

private:
  using AudioFrame = qrb::audio_common_lib::core::AudioFrame;
  using AudioVadState = qrb_ros_audio_service_msgs::msg::AudioVadState;
  using AudioStreamStatus = qrb_ros_audio_service_msgs::msg::AudioStreamStatus;
  void on_frame(const AudioFrame & frame);
  void publish_status(uint8_t state, uint8_t event, const std::string & error = "");
  std::unique_ptr<qrb::audio_common_lib::core::ProcessingCaptureBackend> backend_;
  qrb::audio_common_lib::core::AudioStreamConfig config_;
  rclcpp_lifecycle::LifecyclePublisher<AudioVadState>::SharedPtr vad_publisher_;
  rclcpp::Publisher<AudioStreamStatus>::SharedPtr status_publisher_;
  rclcpp::TimerBase::SharedPtr status_timer_;
  uint64_t sequence_{0};
  bool clock_base_valid_{false};
  int64_t clock_mono_ns_{0};
  int64_t clock_ros_ns_{0};
  uint64_t frames_transferred_{0};
  bool received_data_{false};
  bool processor_fault_reported_{false};
  bool timed_out_{false};
  bool publish_vad_{false};
  std::chrono::steady_clock::time_point last_data_;
  uint32_t fragment_ms_{0};
  double capture_gain_{0};
  // the expected frequency of the topic diagnostic
  double min_freq_{0};
  double max_freq_{0};

  // protect the members used in the audio backend thread
  std::mutex data_mutex_;
  uint32_t stream_handle_{0};
  rclcpp_lifecycle::LifecyclePublisher<AudioData>::SharedPtr publisher_{nullptr};
  std::shared_ptr<diagnostic_updater::TopicDiagnostic> topic_diagnostic_{nullptr};
};

} // namespace audio_service
} // namespace qrb_ros

#endif // QRB_ROS_AUDIO_SERVICE__AUDIO_CAPTURE_NODE_HPP_
