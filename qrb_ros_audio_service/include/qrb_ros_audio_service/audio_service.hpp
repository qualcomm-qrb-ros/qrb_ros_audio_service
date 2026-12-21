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
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "lifecycle_msgs/srv/change_state.hpp"
#include "lifecycle_msgs/srv/get_state.hpp"
#include "qrb_ros_audio_service_msgs/msg/audio_data.hpp"
#include "qrb_ros_audio_service_msgs/srv/audio_request.hpp"
// clang-format on

using AudioService = qrb_ros_audio_service_msgs::srv::AudioRequest;
using AudioData = qrb_ros_audio_service_msgs::msg::AudioData;

namespace qrb_ros
{
namespace audio_service
{

// the latency statistics of the audio nodes
struct LatencyStats
{
  uint64_t count = 0;
  uint64_t sum_usec = 0;
  uint64_t max_usec = 0;
  uint64_t min_usec = UINT64_MAX;
};

// the format of the audio data
struct AudioFormat
{
  uint32_t sample_rate = 0;
  uint8_t channels = 0;
  std::string sample_format;
};

// the node which plays or records the audio data of the streams
struct AudioNodeClient
{
  std::string name;
  std::string topic_name;
  rclcpp::Client<lifecycle_msgs::srv::GetState>::SharedPtr get_state_client;
  rclcpp::Client<lifecycle_msgs::srv::ChangeState>::SharedPtr change_state_client;
  std::shared_ptr<rclcpp::AsyncParametersClient> parameters_client;
};

// a playback node which the playback streams are routed to, the stream publishes the audio data
// to the topic of the node
struct PlaybackSlot
{
  AudioNodeClient node;
  rclcpp::Publisher<AudioData>::SharedPtr publisher;
};

enum class StreamState
{
  CREATED,
  STARTED,
  STOPPED,
};

// the stream doesn't open the audio device, it publishes the audio data to the playback node
// or subscribes the audio data from the capture node
struct ServiceStream
{
  uint32_t handle = 0;
  bool is_playback = true;
  bool one_touch = false;
  AudioFormat format;
  // 0 means the volume of the playback node isn't changed
  uint8_t volume = 0;
  int8_t repeat = 0;
  std::string source;
  std::atomic<bool> mute{false};
  // the index of the playback node which the playback stream is routed to
  size_t playback_slot = 0;
  rclcpp::Publisher<AudioData>::SharedPtr playback_publisher;

  std::mutex mutex;
  StreamState state = StreamState::CREATED;
  bool finished = false;

  // the file stream of the audio manager which plays or records the file, the file playback
  // stream is opened again to play the file from the beginning after it is started, the record
  // file is removed when the record stream is released without being started
  std::mutex file_mutex;
  std::atomic<uint32_t> file_handle{0};
  bool file_started = false;

  // the topic which the audio data of the playback stream is subscribed from
  rclcpp::Subscription<AudioData>::SharedPtr playback_subscription;
  // the subscription of the capture node and the topic which the record data is published to
  rclcpp::Subscription<AudioData>::SharedPtr capture_subscription;
  rclcpp::Publisher<AudioData>::SharedPtr record_publisher;
};

class AudioServer : public rclcpp::Node
{
public:
  explicit AudioServer(const rclcpp::NodeOptions & options);
  ~AudioServer() override;

private:
  rclcpp::CallbackGroup::SharedPtr callback_group_{nullptr};
  rclcpp::CallbackGroup::SharedPtr client_callback_group_{nullptr};
  rclcpp::CallbackGroup::SharedPtr data_callback_group_{nullptr};
  rclcpp::Service<AudioService>::SharedPtr server_{nullptr};

  // a playback stream is routed to an idle playback node, it's rejected when all are busy
  std::vector<PlaybackSlot> playback_slots_;
  // the capture node is dedicated to the record streams, the service changes its lifecycle and
  // format for the record request
  AudioNodeClient capture_node_;
  uint32_t frame_ms_ = 20;
  uint32_t node_timeout_ms_ = 3000;

  std::map<uint32_t, std::shared_ptr<ServiceStream>> streams_;
  std::mutex streams_mutex_;
  // a playback node plays one stream, the creations of the playback streams are serialized
  std::mutex playback_create_mutex_;
  // the record streams share the capture node, the creations of the record streams are
  // serialized
  std::mutex record_create_mutex_;
  rclcpp::TimerBase::SharedPtr release_timer_;

  void service_callback(const std::shared_ptr<rmw_request_id_t> request_header,
      const std::shared_ptr<AudioService::Request> request,
      std::shared_ptr<AudioService::Response> response);

  void init_node_client(AudioNodeClient & node, const std::string & name);
  // check the node is active
  bool check_node(AudioNodeClient & node);
  bool get_node_state(AudioNodeClient & node, uint8_t & state);
  bool change_node_state(AudioNodeClient & node, uint8_t transition);
  bool get_node_format(AudioNodeClient & node, AudioFormat & format);
  bool set_node_format(AudioNodeClient & node, const AudioFormat & format);
  // make the capture node active in the format, it's reconfigured if no record stream uses it
  bool prepare_capture_node(const AudioFormat & format);
  // find an idle and active playback node, return false when all are busy
  bool route_playback_stream(ServiceStream & stream);
  bool set_playback_volume(ServiceStream & stream, uint8_t volume);

  uint32_t create_playback_stream(const std::shared_ptr<AudioService::Request> & request,
      bool one_touch);
  uint32_t create_record_stream(const std::shared_ptr<AudioService::Request> & request);
  // called with file_mutex of the stream locked
  bool open_playback_file(std::shared_ptr<ServiceStream> stream);
  bool start_playback_file(std::shared_ptr<ServiceStream> stream);
  bool open_record_file(ServiceStream & stream);
  void close_file_stream(ServiceStream & stream);

  bool start_stream(uint32_t stream_handle);
  bool stop_stream(uint32_t stream_handle);
  bool mute_stream(uint32_t stream_handle, bool mute);
  bool release_stream(uint32_t stream_handle);

  void close_stream(ServiceStream & stream);
  // called in the thread of the file stream, the APIs of the file stream can't be called
  void on_file_data(std::shared_ptr<ServiceStream> stream,
      const std::shared_ptr<std::vector<uint8_t>> & data);
  void on_file_eos(std::shared_ptr<ServiceStream> stream);
  void on_playback_data(std::shared_ptr<ServiceStream> stream, const AudioData::SharedPtr msg);
  void on_capture_data(std::shared_ptr<ServiceStream> stream, const AudioData::SharedPtr msg);
  void on_release_timer();

  std::shared_ptr<ServiceStream> find_stream(uint32_t stream_handle);
  uint32_t generate_handle();
};

}  // namespace audio_service
}  // namespace qrb_ros

#endif  // QRB_ROS_AUDIO_SERVICE__AUDIO_SERVICE_HPP_
