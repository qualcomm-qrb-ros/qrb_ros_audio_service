// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#ifndef QRB_ROS_AUDIO_SERVICE__AUDIO_SERVICE_HPP_
#define QRB_ROS_AUDIO_SERVICE__AUDIO_SERVICE_HPP_

// clang-format off
#include <rclcpp/rclcpp.hpp>
#include <rmw/types.h>
#include <sndfile.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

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
  std::shared_ptr<rclcpp::AsyncParametersClient> parameters_client;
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
  bool need_timestamp = false;
  uint64_t sequence = 0;
  uint64_t capture_sequence = 0;
  bool have_capture_sequence = false;
  AudioFormat format;
  uint8_t volume = 0;
  int8_t repeat = 0;
  std::string source;
  std::atomic<bool> mute{false};

  std::mutex mutex;
  std::condition_variable cv;
  StreamState state = StreamState::CREATED;
  bool stop_requested = false;
  bool finished = false;

  // the file played or recorded
  SNDFILE * snd_file = nullptr;
  std::thread worker_thread;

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

  AudioNodeClient playback_node_;
  AudioNodeClient capture_node_;
  rclcpp::Publisher<AudioData>::SharedPtr playback_publisher_;
  uint32_t frame_ms_ = 20;
  uint32_t node_timeout_ms_ = 3000;

  std::map<uint32_t, std::shared_ptr<ServiceStream>> streams_;
  std::mutex streams_mutex_;
  // the playback node plays one stream, the creations of the playback streams are serialized
  std::mutex playback_create_mutex_;
  rclcpp::TimerBase::SharedPtr release_timer_;

  void service_callback(const std::shared_ptr<rmw_request_id_t> request_header,
      const std::shared_ptr<AudioService::Request> request,
      std::shared_ptr<AudioService::Response> response);

  void init_node_client(AudioNodeClient & node, const std::string & name);
  bool check_node(AudioNodeClient & node, const AudioFormat & format);
  bool set_playback_volume(uint8_t volume);

  uint32_t create_playback_stream(const std::shared_ptr<AudioService::Request> & request,
      bool one_touch);
  uint32_t create_record_stream(const std::shared_ptr<AudioService::Request> & request);
  bool open_playback_file(ServiceStream & stream);
  bool open_record_file(ServiceStream & stream);

  bool start_stream(uint32_t stream_handle);
  bool stop_stream(uint32_t stream_handle);
  bool mute_stream(uint32_t stream_handle, bool mute);
  bool release_stream(uint32_t stream_handle);

  void stop_worker(ServiceStream & stream);
  void close_stream(ServiceStream & stream);
  void playback_file_loop(std::shared_ptr<ServiceStream> stream);
  void on_playback_data(std::shared_ptr<ServiceStream> stream, const AudioData::SharedPtr msg);
  void on_capture_data(std::shared_ptr<ServiceStream> stream, const AudioData::SharedPtr msg);
  void on_release_timer();

  std::shared_ptr<ServiceStream> find_stream(uint32_t stream_handle);
  uint32_t generate_handle();
};

}  // namespace audio_service
}  // namespace qrb_ros

#endif  // QRB_ROS_AUDIO_SERVICE__AUDIO_SERVICE_HPP_
