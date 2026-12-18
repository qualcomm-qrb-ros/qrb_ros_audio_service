// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#ifndef QRB_ROS_AUDIO_SERVICE__AUDIO_NODE_BASE_HPP_
#define QRB_ROS_AUDIO_SERVICE__AUDIO_NODE_BASE_HPP_

// clang-format off
#include <diagnostic_updater/diagnostic_updater.hpp>
#include <lifecycle_msgs/msg/state.hpp>
#include <rclcpp/rclcpp.hpp>
#include <rclcpp_lifecycle/lifecycle_node.hpp>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "qrb_audio_manager/stream.hpp"
#include "qrb_ros_audio_service/audio_service.hpp"
#include "qrb_ros_audio_service/sample_format.hpp"
// clang-format on

namespace qrb_ros
{
namespace audio_service
{

using CallbackReturn = rclcpp_lifecycle::node_interfaces::LifecycleNodeInterface::CallbackReturn;

// The base class of the lifecycle audio nodes, one node controls one audio channel.
// The derived class implements the channel hooks, they are called in the lifecycle
// transitions and must be safe to call more than once.
class AudioNodeBase : public rclcpp_lifecycle::LifecycleNode
{
public:
  AudioNodeBase(const std::string & node_name,
      qrb::audio_manager::StreamType stream_type,
      const rclcpp::NodeOptions & options);
  virtual ~AudioNodeBase();

protected:
  CallbackReturn on_configure(const rclcpp_lifecycle::State & previous_state) override;
  CallbackReturn on_activate(const rclcpp_lifecycle::State & previous_state) override;
  CallbackReturn on_deactivate(const rclcpp_lifecycle::State & previous_state) override;
  CallbackReturn on_cleanup(const rclcpp_lifecycle::State & previous_state) override;
  CallbackReturn on_shutdown(const rclcpp_lifecycle::State & previous_state) override;
  CallbackReturn on_error(const rclcpp_lifecycle::State & previous_state) override;

  // read the parameters and create the endpoints
  virtual bool configure_channel() = 0;
  // open and start the audio stream
  virtual bool activate_channel() = 0;
  // stop and release the audio stream
  virtual void deactivate_channel() = 0;
  // release the endpoints
  virtual void cleanup_channel() = 0;

  // called in the audio backend thread
  virtual void on_stream_data(uint32_t stream_handle,
      std::shared_ptr<std::vector<uint8_t>> data_buf,
      uint64_t usec);
  // called in the audio backend thread
  virtual void on_stream_event(uint32_t stream_handle, qrb::audio_manager::StreamEventType event);
  // called for the parameter which can be changed, the derived class handles its parameters and
  // calls this one for the others, set the reason and return false to reject the change
  virtual bool update_parameter(const rclcpp::Parameter & param, std::string & reason);

  // the read only parameters can be changed only in the unconfigured state
  void add_read_only_parameters(const std::vector<std::string> & names);
  qrb::audio_manager::StreamListener create_stream_listener();
  void add_stream_handle(uint32_t stream_handle);
  bool has_stream_handle(uint32_t stream_handle);
  bool release_stream_handles();
  void update_latency_stats(uint32_t stream_handle, uint64_t latency_usec);
  // shut down the node if it isn't finalized, the destructor of the derived class must call it
  // because the channel hooks can't be called in the destructor of the base class
  void finalize();

  std::string device_;
  uint32_t sample_rate_{0};
  uint8_t channels_{0};
  std::string sample_format_;
  // the bits of a sample, it is passed to the audio backends
  uint8_t sample_bits_{0};
  std::string frame_id_;
  std::atomic<bool> mute_{false};
  std::atomic<bool> latency_log_enabled_{false};
  std::shared_ptr<diagnostic_updater::Updater> updater_{nullptr};

private:
  qrb::audio_manager::StreamType stream_type_;
  std::set<std::string> read_only_params_;
  std::vector<uint32_t> stream_handles_;
  std::mutex stream_handles_mutex_;
  std::unordered_map<uint32_t, LatencyStats> latency_stats_;
  std::mutex latency_stats_mutex_;
  rclcpp::TimerBase::SharedPtr latency_log_timer_{nullptr};
  rclcpp::TimerBase::SharedPtr autostart_timer_{nullptr};
  rclcpp::TimerBase::SharedPtr abort_timer_{nullptr};
  std::mutex abort_timer_mutex_;
  rclcpp::node_interfaces::OnSetParametersCallbackHandle::SharedPtr param_callback_handle_;
  rclcpp::PreShutdownCallbackHandle pre_shutdown_handle_;

  rcl_interfaces::msg::SetParametersResult on_set_parameters(
      const std::vector<rclcpp::Parameter> & params);
  bool read_parameters();
  void release_channel();
  void on_autostart_timer();
  void on_abort_timer(uint32_t stream_handle);
  void on_latency_log_timer();
  void on_pre_shutdown();
};

}  // namespace audio_service
}  // namespace qrb_ros

#endif  // QRB_ROS_AUDIO_SERVICE__AUDIO_NODE_BASE_HPP_
