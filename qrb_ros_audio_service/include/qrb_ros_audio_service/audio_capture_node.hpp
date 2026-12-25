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
#include <string>
#include <vector>

#include "qrb_ros_audio_service/audio_node_base.hpp"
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
  void on_stream_data(uint32_t stream_handle,
      std::shared_ptr<std::vector<uint8_t>> data_buf,
      uint64_t usec) override;

private:
  uint32_t sample_rate_{0};
  uint8_t channels_{0};
  std::string sample_format_;
  // the bits of a sample, it is passed to the audio backends
  uint8_t sample_bits_{0};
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

}  // namespace audio_service
}  // namespace qrb_ros

#endif  // QRB_ROS_AUDIO_SERVICE__AUDIO_CAPTURE_NODE_HPP_
