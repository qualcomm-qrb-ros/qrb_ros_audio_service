// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#ifndef QRB_ROS_AUDIO_SERVICE__AUDIO_SERVICE_HPP_
#define QRB_ROS_AUDIO_SERVICE__AUDIO_SERVICE_HPP_

// clang-format off
#include <rclcpp/rclcpp.hpp>
#include <rmw/types.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "qrb_ros_audio_service_msgs/msg/audio_data.hpp"
#include "qrb_ros_audio_service_msgs/srv/audio_request.hpp"
// clang-format on

using AudioService = qrb_ros_audio_service_msgs::srv::AudioRequest;
using AudioData = qrb_ros_audio_service_msgs::msg::AudioData;

namespace qrb_ros
{
namespace audio_service
{

struct LatencyStats
{
  uint64_t count = 0;
  uint64_t sum_usec = 0;
  uint64_t max_usec = 0;
  uint64_t min_usec = UINT64_MAX;
};

class AudioServer : public rclcpp::Node
{
public:
  explicit AudioServer(const rclcpp::NodeOptions & options);

private:
  rclcpp::CallbackGroup::SharedPtr callback_group_{nullptr};
  rclcpp::Service<AudioService>::SharedPtr server_{nullptr};

  std::unordered_map<uint32_t, rclcpp::Publisher<AudioData>::SharedPtr> capture_pubs_;
  std::unordered_map<uint32_t, rclcpp::Subscription<AudioData>::SharedPtr> playback_subs_;

  // the streams created by this node, other nodes in the same process share the audio manager
  std::vector<uint32_t> stream_handles_;
  std::mutex stream_handles_mutex_;

  std::unordered_map<uint32_t, LatencyStats> capture_latency_stats_;
  std::unordered_map<uint32_t, LatencyStats> playback_latency_stats_;
  std::mutex latency_stats_mutex_;
  rclcpp::TimerBase::SharedPtr latency_log_timer_;
  std::atomic<bool> latency_log_enabled_{false};
  rclcpp::node_interfaces::OnSetParametersCallbackHandle::SharedPtr param_callback_handle_;

  void service_callback(const std::shared_ptr<rmw_request_id_t> request_header,
      const std::shared_ptr<AudioService::Request> request,
      std::shared_ptr<AudioService::Response> response);
  void shutdown_callback();
  void on_stream_data(uint32_t am_handle,
      std::shared_ptr<std::vector<uint8_t>> data_buf,
      uint64_t usec);
  void on_audio_data(uint32_t am_handle,
      const qrb_ros_audio_service_msgs::msg::AudioData::SharedPtr msg);
  void create_pcm_topic(uint32_t stream_handle, const std::string & topic_name, bool is_capture);
  void delete_pcm_topic(uint32_t stream_handle);
  void add_stream_handle(uint32_t stream_handle);
  void remove_stream_handle(uint32_t stream_handle);
  void update_latency_stats(std::unordered_map<uint32_t, LatencyStats> & stats_map,
      uint32_t handle,
      uint64_t latency_usec);
  void on_latency_log_timer();
};

}  // namespace audio_service
}  // namespace qrb_ros

#endif  // QRB_ROS_AUDIO_SERVICE__AUDIO_SERVICE_HPP_