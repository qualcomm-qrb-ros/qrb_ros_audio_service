// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

// clang-format off
#include <lifecycle_msgs/msg/state.hpp>
#include <lifecycle_msgs/msg/transition.hpp>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <future>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "qrb_ros_audio_service/audio_service.hpp"
#include "qrb_ros_audio_service/sample_format.hpp"
#include "qrb_audio_manager/audio_manager.hpp"
// clang-format on

using namespace std::placeholders;

using lifecycle_msgs::msg::State;
using lifecycle_msgs::msg::Transition;
using lifecycle_msgs::srv::ChangeState;
using lifecycle_msgs::srv::GetState;
using qrb::audio_manager::audio_manager_cmd_name;
using qrb::audio_manager::AudioManager;
using qrb::audio_manager::AudioManagerCommand;

#define AUDIO_SERVER_NAME_NODE_NAME "audio_service"
#define AUDIO_SERVER_NAME "audio_server"
#define AUDIO_SERVER_NODE_TOPIC_NAME "audio"
#define AUDIO_SERVER_RECORD_TOPIC_NAME "qrb_audiodata"
#define AUDIO_SERVER_QUEUE_DEPTH 10
#define AUDIO_SERVER_MAX_VOLUME 100
#define AUDIO_SERVER_MAX_FRAME_MS 1000
#define AUDIO_SERVER_MAX_NODE_TIMEOUT_MS 60000
#define AUDIO_SERVER_LOG_THROTTLE_MS 5000

namespace qrb_ros
{
namespace audio_service
{

// the sample format of the request is the bits of a sample
static std::string get_sample_format(uint8_t sample_bits)
{
  switch (sample_bits) {
    case 8:
      return AudioData::U8;
    case 16:
      return AudioData::S16LE;
    case 24:
      return AudioData::S24_3LE;
    case 32:
      return AudioData::S32LE;
    default:
      return "";
  }
}

static bool is_same_format(const AudioFormat & a, const AudioFormat & b)
{
  return (a.sample_rate == b.sample_rate) && (a.channels == b.channels) &&
         (a.sample_format == b.sample_format);
}

static void fill_silence(std::vector<uint8_t> & data, const std::string & sample_format)
{
  std::fill(data.begin(), data.end(), (sample_format == AudioData::U8) ? 0x80 : 0);
}

AudioServer::AudioServer(const rclcpp::NodeOptions & options)
  : Node(AUDIO_SERVER_NAME_NODE_NAME, options)
{
  // filled by audio_service.launch.py with the playback nodes whose auto_route is true
  auto playback_nodes = this->declare_parameter<std::vector<std::string>>(
      "playback_nodes", std::vector<std::string>());
  auto capture_node = this->declare_parameter<std::string>("capture_node", "/rec/audio_capture");
  auto frame_ms = this->declare_parameter<int>("frame_ms", 20);
  auto node_timeout_ms = this->declare_parameter<int>("node_timeout_ms", 3000);

  if (capture_node.empty())
    throw std::invalid_argument("capture_node is empty");
  for (size_t i = 0; i < playback_nodes.size(); i++) {
    if (playback_nodes[i].empty())
      throw std::invalid_argument("playback_nodes has an empty name");
    for (size_t j = 0; j < i; j++) {
      if (playback_nodes[i] == playback_nodes[j])
        throw std::invalid_argument("playback node " + playback_nodes[i] + " is duplicated");
    }
  }
  if ((frame_ms <= 0) || (frame_ms > AUDIO_SERVER_MAX_FRAME_MS))
    throw std::invalid_argument("invalid frame_ms " + std::to_string(frame_ms));
  if ((node_timeout_ms <= 0) || (node_timeout_ms > AUDIO_SERVER_MAX_NODE_TIMEOUT_MS))
    throw std::invalid_argument("invalid node_timeout_ms " + std::to_string(node_timeout_ms));
  frame_ms_ = static_cast<uint32_t>(frame_ms);
  node_timeout_ms_ = static_cast<uint32_t>(node_timeout_ms);

  // the service waits for the responses of the audio nodes, they are received in other threads
  callback_group_ = this->create_callback_group(rclcpp::CallbackGroupType::Reentrant);
  client_callback_group_ =
      this->create_callback_group(rclcpp::CallbackGroupType::MutuallyExclusive);
  data_callback_group_ = this->create_callback_group(rclcpp::CallbackGroupType::MutuallyExclusive);

  playback_slots_.resize(playback_nodes.size());
  for (size_t i = 0; i < playback_nodes.size(); i++) {
    auto & slot = playback_slots_[i];
    init_node_client(slot.node, playback_nodes[i]);
    slot.publisher = this->create_publisher<AudioData>(slot.node.topic_name,
        rclcpp::QoS(rclcpp::KeepLast(AUDIO_SERVER_QUEUE_DEPTH)).reliable().durability_volatile());
    RCLCPP_INFO(this->get_logger(), "playback node %s, topic %s", slot.node.name.c_str(),
        slot.node.topic_name.c_str());
  }
  if (playback_slots_.empty())
    RCLCPP_WARN(this->get_logger(), "no playback node, the playback streams are rejected");

  init_node_client(capture_node_, capture_node);

  server_ = this->create_service<AudioService>(AUDIO_SERVER_NAME,
      std::bind(&AudioServer::service_callback, this, _1, _2, _3), rclcpp::ServicesQoS(),
      callback_group_);

  // the one touch streams are released after they are played
  release_timer_ = this->create_wall_timer(std::chrono::seconds(1),
      std::bind(&AudioServer::on_release_timer, this), data_callback_group_);

  RCLCPP_INFO(this->get_logger(), "capture_node %s, capture topic %s, frame_ms %d",
      capture_node_.name.c_str(), capture_node_.topic_name.c_str(), frame_ms_);
}

AudioServer::~AudioServer()
{
  std::vector<uint32_t> handles;
  {
    std::lock_guard<std::mutex> lock(streams_mutex_);
    for (const auto & kv : streams_)
      handles.push_back(kv.first);
  }

  for (auto handle : handles)
    release_stream(handle);
}

void AudioServer::init_node_client(AudioNodeClient & node, const std::string & name)
{
  node.name = name;

  // the topic is in the namespace of the node, e.g. /mic/audio for /mic/audio_capture
  auto pos = name.find_last_of('/');
  node.topic_name = (pos == std::string::npos) ?
                        std::string(AUDIO_SERVER_NODE_TOPIC_NAME) :
                        name.substr(0, pos + 1) + AUDIO_SERVER_NODE_TOPIC_NAME;

  node.get_state_client = this->create_client<GetState>(
      name + "/get_state", rclcpp::ServicesQoS(), client_callback_group_);
  node.change_state_client = this->create_client<ChangeState>(
      name + "/change_state", rclcpp::ServicesQoS(), client_callback_group_);
  node.parameters_client = std::make_shared<rclcpp::AsyncParametersClient>(
      this->get_node_base_interface(), this->get_node_topics_interface(),
      this->get_node_graph_interface(), this->get_node_services_interface(), name,
      rclcpp::ParametersQoS(), client_callback_group_);
}

bool AudioServer::get_node_state(AudioNodeClient & node, uint8_t & state)
{
  auto timeout = std::chrono::milliseconds(node_timeout_ms_);

  if (!node.get_state_client->wait_for_service(timeout)) {
    RCLCPP_ERROR(this->get_logger(), "service %s isn't available",
        node.get_state_client->get_service_name());
    return false;
  }

  auto future = node.get_state_client->async_send_request(std::make_shared<GetState::Request>());
  if (future.wait_for(timeout) != std::future_status::ready) {
    node.get_state_client->remove_pending_request(future);
    RCLCPP_ERROR(this->get_logger(), "get the state of %s timeout", node.name.c_str());
    return false;
  }

  state = future.get()->current_state.id;
  return true;
}

bool AudioServer::change_node_state(AudioNodeClient & node, uint8_t transition)
{
  auto timeout = std::chrono::milliseconds(node_timeout_ms_);

  if (!node.change_state_client->wait_for_service(timeout)) {
    RCLCPP_ERROR(this->get_logger(), "service %s isn't available",
        node.change_state_client->get_service_name());
    return false;
  }

  auto request = std::make_shared<ChangeState::Request>();
  request->transition.id = transition;
  auto future = node.change_state_client->async_send_request(request);
  if (future.wait_for(timeout) != std::future_status::ready) {
    node.change_state_client->remove_pending_request(future);
    RCLCPP_ERROR(this->get_logger(), "transition %d of %s timeout", transition, node.name.c_str());
    return false;
  }

  if (!future.get()->success) {
    RCLCPP_ERROR(this->get_logger(), "transition %d of %s failed", transition, node.name.c_str());
    return false;
  }

  return true;
}

bool AudioServer::check_node(AudioNodeClient & node)
{
  uint8_t state = 0;
  if (!get_node_state(node, state))
    return false;

  if (state != State::PRIMARY_STATE_ACTIVE) {
    RCLCPP_ERROR(this->get_logger(), "%s isn't active, state %d", node.name.c_str(), state);
    return false;
  }

  return true;
}

bool AudioServer::get_node_format(AudioNodeClient & node, AudioFormat & format)
{
  auto timeout = std::chrono::milliseconds(node_timeout_ms_);

  if (!node.parameters_client->wait_for_service(timeout)) {
    RCLCPP_ERROR(
        this->get_logger(), "parameter services of %s aren't available", node.name.c_str());
    return false;
  }

  auto future =
      node.parameters_client->get_parameters({"sample_rate", "channels", "sample_format"});
  if (future.wait_for(timeout) != std::future_status::ready) {
    RCLCPP_ERROR(this->get_logger(), "get the parameters of %s timeout", node.name.c_str());
    return false;
  }

  auto params = future.get();
  if ((params.size() != 3) || (params[0].get_type() != rclcpp::ParameterType::PARAMETER_INTEGER) ||
      (params[1].get_type() != rclcpp::ParameterType::PARAMETER_INTEGER) ||
      (params[2].get_type() != rclcpp::ParameterType::PARAMETER_STRING)) {
    RCLCPP_ERROR(this->get_logger(), "%s isn't an audio capture node", node.name.c_str());
    return false;
  }

  format.sample_rate = static_cast<uint32_t>(params[0].as_int());
  format.channels = static_cast<uint8_t>(params[1].as_int());
  format.sample_format = params[2].as_string();
  return true;
}

bool AudioServer::set_node_format(AudioNodeClient & node, const AudioFormat & format)
{
  auto timeout = std::chrono::milliseconds(node_timeout_ms_);

  auto future = node.parameters_client->set_parameters(
      {rclcpp::Parameter("sample_rate", static_cast<int>(format.sample_rate)),
          rclcpp::Parameter("channels", static_cast<int>(format.channels)),
          rclcpp::Parameter("sample_format", format.sample_format)});
  if (future.wait_for(timeout) != std::future_status::ready) {
    RCLCPP_ERROR(this->get_logger(), "set the format of %s timeout", node.name.c_str());
    return false;
  }

  for (const auto & result : future.get()) {
    if (!result.successful) {
      RCLCPP_ERROR(this->get_logger(), "set the format of %s failed, %s", node.name.c_str(),
          result.reason.c_str());
      return false;
    }
  }

  return true;
}

bool AudioServer::prepare_capture_node(const AudioFormat & format)
{
  // the record data isn't converted, the record streams which exist fix the format of the node
  bool in_use = false;
  {
    std::lock_guard<std::mutex> lock(streams_mutex_);
    for (const auto & kv : streams_) {
      if (kv.second->is_playback)
        continue;
      if (!is_same_format(kv.second->format, format)) {
        RCLCPP_ERROR(this->get_logger(),
            "record stream 0x%x uses sample_rate %d, channels %d, sample_format %s, release it "
            "to record in another format",
            kv.first, kv.second->format.sample_rate, kv.second->format.channels,
            kv.second->format.sample_format.c_str());
        return false;
      }
      in_use = true;
    }
  }

  uint8_t state = 0;
  if (!get_node_state(capture_node_, state))
    return false;

  AudioFormat node_format;
  if (state == State::PRIMARY_STATE_ACTIVE) {
    if (!get_node_format(capture_node_, node_format))
      return false;
    if (is_same_format(node_format, format))
      return true;
  }

  // the node isn't changed when it's used by other record streams
  if (in_use) {
    RCLCPP_ERROR(this->get_logger(), "%s is used by other record streams, state %d",
        capture_node_.name.c_str(), state);
    return false;
  }

  RCLCPP_INFO(this->get_logger(),
      "reconfigure %s, state %d, sample_rate %d, channels %d, sample_format %s",
      capture_node_.name.c_str(), state, format.sample_rate, format.channels,
      format.sample_format.c_str());
  auto start_time = std::chrono::steady_clock::now();

  // the format parameters can only be set in the unconfigured state
  if (state == State::PRIMARY_STATE_ACTIVE) {
    if (!change_node_state(capture_node_, Transition::TRANSITION_DEACTIVATE))
      return false;
    state = State::PRIMARY_STATE_INACTIVE;
  }
  if (state == State::PRIMARY_STATE_INACTIVE) {
    if (!change_node_state(capture_node_, Transition::TRANSITION_CLEANUP))
      return false;
    state = State::PRIMARY_STATE_UNCONFIGURED;
  }
  if (state != State::PRIMARY_STATE_UNCONFIGURED) {
    RCLCPP_ERROR(this->get_logger(), "%s can't be reconfigured, state %d",
        capture_node_.name.c_str(), state);
    return false;
  }

  if (!set_node_format(capture_node_, format) ||
      !change_node_state(capture_node_, Transition::TRANSITION_CONFIGURE) ||
      !change_node_state(capture_node_, Transition::TRANSITION_ACTIVATE))
    return false;

  auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - start_time);
  RCLCPP_INFO(this->get_logger(), "%s is active, reconfigured in %ld ms",
      capture_node_.name.c_str(), static_cast<long>(elapsed.count()));

  return true;
}

bool AudioServer::route_playback_stream(ServiceStream & stream)
{
  if (playback_slots_.empty()) {
    RCLCPP_ERROR(this->get_logger(), "no playback node");
    return false;
  }

  // the node is busy if a stream is routed to it, except the one touch stream which is played
  std::vector<bool> busy(playback_slots_.size(), false);
  {
    std::lock_guard<std::mutex> lock(streams_mutex_);
    for (const auto & kv : streams_) {
      auto & other = kv.second;
      if (!other->is_playback)
        continue;
      std::lock_guard<std::mutex> stream_lock(other->mutex);
      if (!(other->one_touch && other->finished))
        busy[other->playback_slot] = true;
    }
  }

  bool has_idle = false;
  for (size_t i = 0; i < playback_slots_.size(); i++) {
    if (busy[i])
      continue;
    has_idle = true;
    // the inactive node is skipped
    if (!check_node(playback_slots_[i].node))
      continue;
    stream.playback_slot = i;
    stream.playback_publisher = playback_slots_[i].publisher;
    return true;
  }

  if (has_idle)
    RCLCPP_ERROR(this->get_logger(), "no active playback node is idle");
  else
    RCLCPP_ERROR(this->get_logger(), "all %zu playback nodes are busy", playback_slots_.size());
  return false;
}

bool AudioServer::set_playback_volume(ServiceStream & stream, uint8_t volume)
{
  auto timeout = std::chrono::milliseconds(node_timeout_ms_);
  auto & playback_node = playback_slots_[stream.playback_slot].node;

  auto future = playback_node.parameters_client->set_parameters(
      {rclcpp::Parameter("volume", static_cast<int>(volume))});
  if (future.wait_for(timeout) != std::future_status::ready) {
    RCLCPP_ERROR(this->get_logger(), "set the volume of %s timeout", playback_node.name.c_str());
    return false;
  }

  auto results = future.get();
  if (results.empty() || !results[0].successful) {
    RCLCPP_ERROR(this->get_logger(), "set the volume of %s to %d failed, %s",
        playback_node.name.c_str(), volume, results.empty() ? "" : results[0].reason.c_str());
    return false;
  }

  return true;
}

uint32_t AudioServer::generate_handle()
{
  static std::mt19937 gen(std::random_device{}());
  std::uniform_int_distribution<uint32_t> dist(1, UINT32_MAX);

  std::lock_guard<std::mutex> lock(streams_mutex_);
  auto handle = dist(gen);
  while (streams_.find(handle) != streams_.end())
    handle = dist(gen);

  return handle;
}

std::shared_ptr<ServiceStream> AudioServer::find_stream(uint32_t stream_handle)
{
  std::lock_guard<std::mutex> lock(streams_mutex_);
  auto it = streams_.find(stream_handle);
  if (it == streams_.end()) {
    RCLCPP_ERROR(this->get_logger(), "invalid stream handle 0x%x", stream_handle);
    return nullptr;
  }

  return it->second;
}

bool AudioServer::open_playback_file(std::shared_ptr<ServiceStream> stream)
{
  std::weak_ptr<ServiceStream> weak_stream = stream;
  qrb::audio_manager::StreamListener listener;
  listener.on_data = [this, weak_stream](
                         uint32_t, std::shared_ptr<std::vector<uint8_t>> data, uint64_t) {
    auto stream = weak_stream.lock();
    if (stream && data)
      on_file_data(stream, data);
  };
  listener.on_event = [this, weak_stream](uint32_t, qrb::audio_manager::StreamEventType event) {
    auto stream = weak_stream.lock();
    if (stream && (event == qrb::audio_manager::StreamEventType::EOS))
      on_file_eos(stream);
  };

  // the audio manager reads the file in real time, the playback node doesn't buffer the whole
  // file, the build in sound is played by its name
  uint32_t sample_rate = 0;
  uint8_t channels = 0;
  uint8_t sample_bits = 0;
  try {
    stream->file_handle = AudioManager::get_instance()->create_file_playback_stream(
        stream->source, stream->repeat, frame_ms_, listener, sample_rate, channels, sample_bits);
  } catch (const std::exception & e) {
    RCLCPP_ERROR(this->get_logger(), "open %s failed, %s", stream->source.c_str(), e.what());
    return false;
  }
  stream->file_started = false;

  // the raw data of the file is published
  stream->format.sample_rate = sample_rate;
  stream->format.channels = channels;
  stream->format.sample_format = get_sample_format(sample_bits);
  if (!is_valid_format(
          stream->format.sample_rate, stream->format.channels, stream->format.sample_format)) {
    RCLCPP_ERROR(this->get_logger(), "%s isn't supported, sample_rate %d, channels %d",
        stream->source.c_str(), stream->format.sample_rate, stream->format.channels);
    AudioManager::get_instance()->release_stream(stream->file_handle);
    stream->file_handle = 0;
    return false;
  }

  RCLCPP_INFO(this->get_logger(), "open %s, sample_rate %d, channels %d, sample_format %s",
      stream->source.c_str(), stream->format.sample_rate, stream->format.channels,
      stream->format.sample_format.c_str());

  return true;
}

bool AudioServer::start_playback_file(std::shared_ptr<ServiceStream> stream)
{
  std::lock_guard<std::mutex> lock(stream->file_mutex);

  // the file stream which is played can't be started again, it's opened again
  if (stream->file_started) {
    AudioManager::get_instance()->release_streams({stream->file_handle});
    stream->file_handle = 0;
  }
  if ((stream->file_handle == 0) && !open_playback_file(stream))
    return false;

  // the file stream is released by the audio manager when it fails to start
  stream->file_started = true;
  if (!AudioManager::get_instance()->start_stream(stream->file_handle)) {
    RCLCPP_ERROR(this->get_logger(), "play %s failed", stream->source.c_str());
    stream->file_handle = 0;
    return false;
  }

  RCLCPP_INFO(this->get_logger(), "play %s, stream 0x%x", stream->source.c_str(), stream->handle);

  return true;
}

bool AudioServer::open_record_file(ServiceStream & stream)
{
  // the raw data of the capture node is written
  try {
    stream.file_handle = AudioManager::get_instance()->create_file_record_stream(stream.source,
        stream.format.sample_rate, stream.format.channels,
        get_sample_bits(stream.format.sample_format));
  } catch (const std::exception & e) {
    RCLCPP_ERROR(this->get_logger(), "open %s failed, %s", stream.source.c_str(), e.what());
    return false;
  }

  return true;
}

void AudioServer::close_file_stream(ServiceStream & stream)
{
  std::lock_guard<std::mutex> lock(stream.file_mutex);
  if (stream.file_handle == 0)
    return;

  // the file stream is stopped if it's started, its thread is finished
  AudioManager::get_instance()->release_streams({stream.file_handle});
  stream.file_handle = 0;
  // the record file of the stream which is never started is empty, it's removed
  if (!stream.is_playback && !stream.file_started && (std::remove(stream.source.c_str()) != 0))
    RCLCPP_WARN(this->get_logger(), "remove %s failed", stream.source.c_str());
  stream.file_started = false;
}

uint32_t AudioServer::create_playback_stream(const std::shared_ptr<AudioService::Request> & request,
    bool one_touch)
{
  auto & source = request->source;
  auto & topic_name = request->topic_name;

  RCLCPP_INFO(this->get_logger(),
      "create playback stream, source %s, volume %d, play_mode %s, repeat %d, topic_name %s",
      source.c_str(), request->volume, one_touch ? "one-touch" : "normal", request->repeat,
      topic_name.c_str());

  if (!source.empty() && !topic_name.empty()) {
    RCLCPP_ERROR(this->get_logger(), "either source or topic_name can exist, but not both");
    return 0;
  }
  if (source.empty() && topic_name.empty()) {
    RCLCPP_ERROR(this->get_logger(), "source or topic_name is required");
    return 0;
  }
  if (request->volume > AUDIO_SERVER_MAX_VOLUME) {
    RCLCPP_ERROR(this->get_logger(), "invalid volume %d", request->volume);
    return 0;
  }
  if (request->repeat < -1) {
    RCLCPP_ERROR(this->get_logger(), "invalid repeat %d", request->repeat);
    return 0;
  }

  std::lock_guard<std::mutex> create_lock(playback_create_mutex_);

  auto stream = std::make_shared<ServiceStream>();
  stream->is_playback = true;
  stream->one_touch = one_touch;
  // 0 means the volume isn't set, the volume of the playback node is used
  stream->volume = request->volume;
  stream->repeat = request->repeat;
  stream->source = source;

  if (!source.empty()) {
    std::lock_guard<std::mutex> lock(stream->file_mutex);
    if (!open_playback_file(stream))
      return 0;
  } else {
    stream->format.sample_rate = request->audio_info.sample_rate;
    stream->format.channels = request->audio_info.channels;
    stream->format.sample_format = get_sample_format(request->audio_info.sample_format);
    if ((stream->format.sample_rate == 0) || (stream->format.channels == 0) ||
        stream->format.sample_format.empty()) {
      RCLCPP_ERROR(this->get_logger(),
          "invalid audio_info, sample_rate %d, channels %d, "
          "sample_format %d",
          request->audio_info.sample_rate, request->audio_info.channels,
          request->audio_info.sample_format);
      return 0;
    }
  }

  // a playback node plays one stream, the new stream is rejected when all the nodes are busy
  if (!route_playback_stream(*stream)) {
    close_stream(*stream);
    return 0;
  }

  stream->handle = generate_handle();

  if (!topic_name.empty()) {
    std::weak_ptr<ServiceStream> weak_stream = stream;
    rclcpp::SubscriptionOptions options;
    options.callback_group = data_callback_group_;
    stream->playback_subscription = this->create_subscription<AudioData>(
        topic_name, AUDIO_SERVER_QUEUE_DEPTH,
        [this, weak_stream](const AudioData::SharedPtr msg) {
          auto stream = weak_stream.lock();
          if (stream)
            on_playback_data(stream, msg);
        },
        options);
  }

  {
    std::lock_guard<std::mutex> lock(streams_mutex_);
    streams_[stream->handle] = stream;
  }

  RCLCPP_INFO(this->get_logger(), "create playback stream 0x%x success, playback node %s",
      stream->handle, playback_slots_[stream->playback_slot].node.name.c_str());

  // the one touch stream is started after it is created
  if (one_touch && !start_stream(stream->handle)) {
    release_stream(stream->handle);
    return 0;
  }

  return stream->handle;
}

uint32_t AudioServer::create_record_stream(const std::shared_ptr<AudioService::Request> & request)
{
  auto & source = request->source;
  auto topic_name = request->topic_name;

  RCLCPP_INFO(this->get_logger(),
      "create record stream, source %s, channels %d, sample_rate %d, sample_format %d, "
      "pub_pcm %s, topic_name %s",
      source.c_str(), request->audio_info.channels, request->audio_info.sample_rate,
      request->audio_info.sample_format, request->pub_pcm ? "true" : "false", topic_name.c_str());

  bool publish = request->pub_pcm || !topic_name.empty();
  if (source.empty() && !publish) {
    RCLCPP_ERROR(this->get_logger(), "source, pub_pcm or topic_name is required");
    return 0;
  }

  auto stream = std::make_shared<ServiceStream>();
  stream->is_playback = false;
  stream->source = source;
  stream->format.sample_rate = request->audio_info.sample_rate;
  stream->format.channels = request->audio_info.channels;
  stream->format.sample_format = get_sample_format(request->audio_info.sample_format);
  if ((stream->format.sample_rate == 0) || (stream->format.channels == 0) ||
      stream->format.sample_format.empty()) {
    RCLCPP_ERROR(this->get_logger(),
        "invalid audio_info, sample_rate %d, channels %d, sample_format %d",
        request->audio_info.sample_rate, request->audio_info.channels,
        request->audio_info.sample_format);
    return 0;
  }

  std::lock_guard<std::mutex> create_lock(record_create_mutex_);
  if (!prepare_capture_node(stream->format))
    return 0;

  if (!source.empty() && !open_record_file(*stream)) {
    close_stream(*stream);
    return 0;
  }

  if (publish) {
    if (topic_name.empty())
      topic_name = AUDIO_SERVER_RECORD_TOPIC_NAME;
    stream->record_publisher =
        this->create_publisher<AudioData>(topic_name, AUDIO_SERVER_QUEUE_DEPTH);
  }

  stream->handle = generate_handle();
  {
    std::lock_guard<std::mutex> lock(streams_mutex_);
    streams_[stream->handle] = stream;
  }

  RCLCPP_INFO(this->get_logger(), "create record stream 0x%x success", stream->handle);

  return stream->handle;
}

bool AudioServer::start_stream(uint32_t stream_handle)
{
  auto stream = find_stream(stream_handle);
  if (!stream)
    return false;

  {
    std::lock_guard<std::mutex> lock(stream->mutex);
    if (stream->state == StreamState::STARTED) {
      RCLCPP_ERROR(this->get_logger(), "stream 0x%x is started", stream_handle);
      return false;
    }
  }

  if (stream->is_playback) {
    if ((stream->volume != 0) && !set_playback_volume(*stream, stream->volume))
      return false;

    {
      std::lock_guard<std::mutex> lock(stream->mutex);
      stream->finished = false;
      stream->state = StreamState::STARTED;
    }
    // the file is played from the beginning when the stream is started again
    if (!stream->source.empty() && !start_playback_file(stream)) {
      std::lock_guard<std::mutex> lock(stream->mutex);
      stream->state = StreamState::STOPPED;
      return false;
    }
  } else {
    {
      // the record file isn't removed when the stream is released
      std::lock_guard<std::mutex> lock(stream->file_mutex);
      stream->file_started = true;
    }
    std::lock_guard<std::mutex> lock(stream->mutex);
    stream->state = StreamState::STARTED;
    if (!stream->capture_subscription) {
      std::weak_ptr<ServiceStream> weak_stream = stream;
      rclcpp::SubscriptionOptions options;
      options.callback_group = data_callback_group_;
      stream->capture_subscription = this->create_subscription<AudioData>(
          capture_node_.topic_name,
          rclcpp::QoS(rclcpp::KeepLast(AUDIO_SERVER_QUEUE_DEPTH)).reliable().durability_volatile(),
          [this, weak_stream](const AudioData::SharedPtr msg) {
            auto stream = weak_stream.lock();
            if (stream)
              on_capture_data(stream, msg);
          },
          options);
    }
  }

  RCLCPP_INFO(this->get_logger(), "stream 0x%x is started", stream_handle);

  return true;
}

bool AudioServer::stop_stream(uint32_t stream_handle)
{
  auto stream = find_stream(stream_handle);
  if (!stream)
    return false;

  // the record file is kept until the stream is released
  if (stream->is_playback)
    close_file_stream(*stream);

  std::lock_guard<std::mutex> lock(stream->mutex);
  stream->state = StreamState::STOPPED;
  // no audio data is recorded after the stream is stopped
  stream->capture_subscription.reset();
  // the one touch stream is released after it is stopped
  if (stream->one_touch)
    stream->finished = true;

  RCLCPP_INFO(this->get_logger(), "stream 0x%x is stopped", stream_handle);

  return true;
}

bool AudioServer::mute_stream(uint32_t stream_handle, bool mute)
{
  auto stream = find_stream(stream_handle);
  if (!stream)
    return false;

  // the audio data of the stream is replaced by the silence, the audio nodes aren't muted
  stream->mute = mute;
  RCLCPP_INFO(this->get_logger(), "stream 0x%x mute %s", stream_handle, mute ? "true" : "false");

  return true;
}

bool AudioServer::release_stream(uint32_t stream_handle)
{
  std::shared_ptr<ServiceStream> stream;
  {
    std::lock_guard<std::mutex> lock(streams_mutex_);
    auto it = streams_.find(stream_handle);
    if (it == streams_.end()) {
      RCLCPP_ERROR(this->get_logger(), "invalid stream handle 0x%x", stream_handle);
      return false;
    }
    stream = it->second;
    streams_.erase(it);
  }

  close_stream(*stream);

  RCLCPP_INFO(this->get_logger(), "stream 0x%x is released", stream_handle);

  return true;
}

void AudioServer::close_stream(ServiceStream & stream)
{
  {
    std::lock_guard<std::mutex> lock(stream.mutex);
    stream.state = StreamState::STOPPED;
    stream.playback_subscription.reset();
    stream.capture_subscription.reset();
    stream.record_publisher.reset();
  }

  // the stream mutex isn't locked, it's locked by the callbacks of the file stream
  close_file_stream(stream);
}

void AudioServer::on_file_data(std::shared_ptr<ServiceStream> stream,
    const std::shared_ptr<std::vector<uint8_t>> & data)
{
  auto msg = std::make_unique<AudioData>();
  msg->data = *data;
  if (stream->mute.load())
    fill_silence(msg->data, stream->format.sample_format);
  msg->header.stamp = this->now();
  msg->header.frame_id = this->get_name();
  msg->stream_handle = stream->handle;
  msg->sample_rate = stream->format.sample_rate;
  msg->channels = stream->format.channels;
  msg->sample_format = stream->format.sample_format;

  // the message isn't copied if the playback node is in the same process with the intra
  // process communication enabled
  stream->playback_publisher->publish(std::move(msg));
}

void AudioServer::on_file_eos(std::shared_ptr<ServiceStream> stream)
{
  RCLCPP_INFO(
      this->get_logger(), "%s is played, stream 0x%x", stream->source.c_str(), stream->handle);

  std::lock_guard<std::mutex> lock(stream->mutex);
  stream->state = StreamState::STOPPED;
  stream->finished = true;
}

void AudioServer::on_playback_data(std::shared_ptr<ServiceStream> stream,
    const AudioData::SharedPtr msg)
{
  std::lock_guard<std::mutex> lock(stream->mutex);
  if ((stream->state != StreamState::STARTED) || msg->data.empty())
    return;

  // the format of the stream is used if the data has no format
  if (!msg->sample_format.empty()) {
    AudioFormat format{msg->sample_rate, msg->channels, msg->sample_format};
    if (!is_same_format(format, stream->format)) {
      RCLCPP_WARN_THROTTLE(this->get_logger(), *this->get_clock(), AUDIO_SERVER_LOG_THROTTLE_MS,
          "drop the audio data of stream 0x%x, sample_rate %d, channels %d, sample_format %s",
          stream->handle, msg->sample_rate, msg->channels, msg->sample_format.c_str());
      return;
    }
  }

  auto out = std::make_unique<AudioData>(*msg);
  if (stream->mute.load())
    fill_silence(out->data, stream->format.sample_format);
  if ((out->header.stamp.sec == 0) && (out->header.stamp.nanosec == 0))
    out->header.stamp = this->now();
  if (out->header.frame_id.empty())
    out->header.frame_id = this->get_name();
  out->stream_handle = stream->handle;
  out->sample_rate = stream->format.sample_rate;
  out->channels = stream->format.channels;
  out->sample_format = stream->format.sample_format;

  stream->playback_publisher->publish(std::move(out));
}

void AudioServer::on_capture_data(std::shared_ptr<ServiceStream> stream,
    const AudioData::SharedPtr msg)
{
  std::lock_guard<std::mutex> lock(stream->mutex);
  if ((stream->state != StreamState::STARTED) || msg->data.empty())
    return;

  AudioFormat format{msg->sample_rate, msg->channels, msg->sample_format};
  if (!is_same_format(format, stream->format)) {
    RCLCPP_WARN_THROTTLE(this->get_logger(), *this->get_clock(), AUDIO_SERVER_LOG_THROTTLE_MS,
        "drop the audio data for stream 0x%x, sample_rate %d, channels %d, sample_format %s",
        stream->handle, msg->sample_rate, msg->channels, msg->sample_format.c_str());
    return;
  }

  auto out = std::make_unique<AudioData>(*msg);
  out->stream_handle = stream->handle;
  if (stream->mute.load())
    fill_silence(out->data, stream->format.sample_format);

  auto file_handle = stream->file_handle.load();
  if ((file_handle != 0) &&
      !AudioManager::get_instance()->write_stream(file_handle, out->data.data(), out->data.size()))
    RCLCPP_WARN_THROTTLE(this->get_logger(), *this->get_clock(), AUDIO_SERVER_LOG_THROTTLE_MS,
        "write %s failed", stream->source.c_str());

  if (stream->record_publisher)
    stream->record_publisher->publish(std::move(out));
}

void AudioServer::on_release_timer()
{
  std::vector<uint32_t> handles;
  {
    std::lock_guard<std::mutex> lock(streams_mutex_);
    for (const auto & kv : streams_) {
      std::lock_guard<std::mutex> stream_lock(kv.second->mutex);
      if (kv.second->one_touch && kv.second->finished)
        handles.push_back(kv.first);
    }
  }

  for (auto handle : handles)
    release_stream(handle);
}

void AudioServer::service_callback(const std::shared_ptr<rmw_request_id_t> request_header,
    const std::shared_ptr<AudioService::Request> request,
    std::shared_ptr<AudioService::Response> response)
{
  (void)request_header;

  auto command = request->command;
  auto type = request->type;
  auto stream_handle = request->stream_handle;

  RCLCPP_INFO(this->get_logger(), "received service call, command %s, type %s, stream_handle 0x%x",
      command.c_str(), type.c_str(), stream_handle);

  auto ret = false;

  auto it = audio_manager_cmd_name.find(command);
  if (it == audio_manager_cmd_name.end()) {
    RCLCPP_ERROR(this->get_logger(), "unsupported command: %s", command.c_str());
    response->success = false;
    return;
  }

  switch (it->second) {
    case AudioManagerCommand::PLAY:
      response->stream_handle = create_playback_stream(request, true);
      ret = (response->stream_handle != 0);
      break;
    case AudioManagerCommand::CREATE:
      if (type == "playback") {
        response->stream_handle = create_playback_stream(request, false);
      } else if (type == "record") {
        response->stream_handle = create_record_stream(request);
      } else {
        RCLCPP_ERROR(this->get_logger(), "unsupported type: %s", type.c_str());
      }
      ret = (response->stream_handle != 0);
      break;
    case AudioManagerCommand::START:
      ret = start_stream(stream_handle);
      break;
    case AudioManagerCommand::MUTE:
      ret = mute_stream(stream_handle, request->mute);
      break;
    case AudioManagerCommand::STOP:
      ret = stop_stream(stream_handle);
      break;
    case AudioManagerCommand::RELEASE:
      ret = release_stream(stream_handle);
      break;
    case AudioManagerCommand::GETBUILDINSOUND:
      for (const auto & pair : AudioManager::get_instance()->get_buildin_sounds())
        response->buildin_sound_name.push_back(pair.first);
      ret = !response->buildin_sound_name.empty();
      break;
    default:
      RCLCPP_ERROR(this->get_logger(), "unsupported command: %s", command.c_str());
      break;
  }

  response->success = ret;
}

}  // namespace audio_service
}  // namespace qrb_ros

#include "rclcpp_components/register_node_macro.hpp"
RCLCPP_COMPONENTS_REGISTER_NODE(qrb_ros::audio_service::AudioServer)
