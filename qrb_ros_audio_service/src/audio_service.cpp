// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

// clang-format off
#include <lifecycle_msgs/msg/state.hpp>
#include <algorithm>
#include <chrono>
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
using lifecycle_msgs::srv::GetState;
using qrb::audio_manager::audio_manager_cmd_name;
using qrb::audio_manager::AudioManager;
using qrb::audio_manager::AudioManagerCommand;

#define AUDIO_SERVER_NAME_NODE_NAME "audio_service"
#define AUDIO_SERVER_NAME "audio_server"
#define AUDIO_SERVER_NODE_TOPIC_NAME "audio"
#define AUDIO_SERVER_RECORD_TOPIC_NAME "qrb_audiodata"
#define AUDIO_SERVER_QUEUE_DEPTH 10
#define AUDIO_SERVER_DEFAULT_VOLUME 80
#define AUDIO_SERVER_MAX_VOLUME 100
#define AUDIO_SERVER_MAX_FRAME_MS 1000
#define AUDIO_SERVER_MAX_NODE_TIMEOUT_MS 60000
#define AUDIO_SERVER_LOG_THROTTLE_MS 5000
// the data published ahead of the real time, the playback node doesn't underflow by the jitter
#define AUDIO_SERVER_PLAYBACK_LEAD_MS 100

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
  auto playback_node =
      this->declare_parameter<std::string>("playback_node", "/prompt/audio_playback");
  auto capture_node = this->declare_parameter<std::string>("capture_node", "/mic/audio_capture");
  auto frame_ms = this->declare_parameter<int>("frame_ms", 20);
  auto node_timeout_ms = this->declare_parameter<int>("node_timeout_ms", 3000);

  if (playback_node.empty() || capture_node.empty())
    throw std::invalid_argument("playback_node or capture_node is empty");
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

  init_node_client(playback_node_, playback_node);
  init_node_client(capture_node_, capture_node);

  playback_publisher_ = this->create_publisher<AudioData>(playback_node_.topic_name,
      rclcpp::QoS(rclcpp::KeepLast(AUDIO_SERVER_QUEUE_DEPTH)).reliable().durability_volatile());

  server_ = this->create_service<AudioService>(AUDIO_SERVER_NAME,
      std::bind(&AudioServer::service_callback, this, _1, _2, _3), rclcpp::ServicesQoS(),
      callback_group_);

  // the one touch streams are released after they are played
  release_timer_ = this->create_wall_timer(std::chrono::seconds(1),
      std::bind(&AudioServer::on_release_timer, this), data_callback_group_);

  RCLCPP_INFO(this->get_logger(),
      "playback_node %s, playback topic %s, capture_node %s, capture topic %s, frame_ms %d",
      playback_node_.name.c_str(), playback_node_.topic_name.c_str(), capture_node_.name.c_str(),
      capture_node_.topic_name.c_str(), frame_ms_);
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
  node.parameters_client = std::make_shared<rclcpp::AsyncParametersClient>(
      this->get_node_base_interface(), this->get_node_topics_interface(),
      this->get_node_graph_interface(), this->get_node_services_interface(), name,
      rclcpp::ParametersQoS(), client_callback_group_);
}

bool AudioServer::check_node(AudioNodeClient & node, const AudioFormat & format)
{
  auto timeout = std::chrono::milliseconds(node_timeout_ms_);

  // the lifecycle of the audio nodes isn't changed by the service
  if (!node.get_state_client->wait_for_service(timeout)) {
    RCLCPP_ERROR(this->get_logger(), "service %s isn't available",
        node.get_state_client->get_service_name());
    return false;
  }

  auto state_future =
      node.get_state_client->async_send_request(std::make_shared<GetState::Request>());
  if (state_future.wait_for(timeout) != std::future_status::ready) {
    node.get_state_client->remove_pending_request(state_future);
    RCLCPP_ERROR(this->get_logger(), "get the state of %s timeout", node.name.c_str());
    return false;
  }

  auto state = state_future.get()->current_state;
  if (state.id != State::PRIMARY_STATE_ACTIVE) {
    RCLCPP_ERROR(
        this->get_logger(), "%s isn't active, state %s", node.name.c_str(), state.label.c_str());
    return false;
  }

  if (!node.parameters_client->wait_for_service(timeout)) {
    RCLCPP_ERROR(
        this->get_logger(), "parameter services of %s aren't available", node.name.c_str());
    return false;
  }

  auto params_future =
      node.parameters_client->get_parameters({"sample_rate", "channels", "sample_format"});
  if (params_future.wait_for(timeout) != std::future_status::ready) {
    RCLCPP_ERROR(this->get_logger(), "get the parameters of %s timeout", node.name.c_str());
    return false;
  }

  auto params = params_future.get();
  if ((params.size() != 3) || (params[0].get_type() != rclcpp::ParameterType::PARAMETER_INTEGER) ||
      (params[1].get_type() != rclcpp::ParameterType::PARAMETER_INTEGER) ||
      (params[2].get_type() != rclcpp::ParameterType::PARAMETER_STRING)) {
    RCLCPP_ERROR(this->get_logger(), "%s isn't an audio node", node.name.c_str());
    return false;
  }

  // the format isn't converted, the audio nodes drop the data which doesn't match their format
  if ((params[0].as_int() != format.sample_rate) || (params[1].as_int() != format.channels) ||
      (params[2].as_string() != format.sample_format)) {
    RCLCPP_ERROR(this->get_logger(),
        "%s uses sample_rate %ld, channels %ld, sample_format %s, it doesn't match the stream "
        "sample_rate %d, channels %d, sample_format %s",
        node.name.c_str(), params[0].as_int(), params[1].as_int(), params[2].as_string().c_str(),
        format.sample_rate, format.channels, format.sample_format.c_str());
    return false;
  }

  return true;
}

bool AudioServer::set_playback_volume(uint8_t volume)
{
  auto timeout = std::chrono::milliseconds(node_timeout_ms_);

  auto future = playback_node_.parameters_client->set_parameters(
      {rclcpp::Parameter("volume", static_cast<int>(volume))});
  if (future.wait_for(timeout) != std::future_status::ready) {
    RCLCPP_ERROR(this->get_logger(), "set the volume of %s timeout", playback_node_.name.c_str());
    return false;
  }

  auto results = future.get();
  if (results.empty() || !results[0].successful) {
    RCLCPP_ERROR(this->get_logger(), "set the volume of %s to %d failed, %s",
        playback_node_.name.c_str(), volume, results.empty() ? "" : results[0].reason.c_str());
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

bool AudioServer::open_playback_file(ServiceStream & stream)
{
  SF_INFO info = {};

  stream.snd_file = sf_open(stream.source.c_str(), SFM_READ, &info);
  if (stream.snd_file == nullptr) {
    RCLCPP_ERROR(
        this->get_logger(), "open %s failed, %s", stream.source.c_str(), sf_strerror(nullptr));
    return false;
  }

  // the raw data of the file is published, it must be the little endian pcm data
  std::string sample_format;
  switch (info.format & SF_FORMAT_SUBMASK) {
    case SF_FORMAT_PCM_U8:
      sample_format = AudioData::U8;
      break;
    case SF_FORMAT_PCM_16:
      sample_format = AudioData::S16LE;
      break;
    case SF_FORMAT_PCM_24:
      sample_format = AudioData::S24_3LE;
      break;
    case SF_FORMAT_PCM_32:
      sample_format = AudioData::S32LE;
      break;
    default:
      break;
  }

  if (sample_format.empty() ||
      sf_command(stream.snd_file, SFC_RAW_DATA_NEEDS_ENDSWAP, nullptr, 0)) {
    RCLCPP_ERROR(this->get_logger(), "format 0x%x of %s is not supported", info.format,
        stream.source.c_str());
    return false;
  }

  if ((info.samplerate <= 0) || (info.channels <= 0) || (info.channels > UINT8_MAX) ||
      (info.frames <= 0)) {
    RCLCPP_ERROR(this->get_logger(), "%s has no audio data, sample_rate %d, channels %d",
        stream.source.c_str(), info.samplerate, info.channels);
    return false;
  }

  stream.format.sample_rate = static_cast<uint32_t>(info.samplerate);
  stream.format.channels = static_cast<uint8_t>(info.channels);
  stream.format.sample_format = sample_format;

  RCLCPP_INFO(this->get_logger(),
      "open %s, sample_rate %d, channels %d, sample_format %s, frames %ld", stream.source.c_str(),
      stream.format.sample_rate, stream.format.channels, sample_format.c_str(), info.frames);

  return true;
}

bool AudioServer::open_record_file(ServiceStream & stream)
{
  SF_INFO info = {};
  info.samplerate = static_cast<int>(stream.format.sample_rate);
  info.channels = stream.format.channels;

  auto sample_bits = get_sample_bits(stream.format.sample_format);
  switch (sample_bits) {
    case 8:
      info.format = SF_FORMAT_WAV | SF_FORMAT_PCM_U8;
      break;
    case 16:
      info.format = SF_FORMAT_WAV | SF_FORMAT_PCM_16;
      break;
    case 24:
      info.format = SF_FORMAT_WAV | SF_FORMAT_PCM_24;
      break;
    default:
      info.format = SF_FORMAT_WAV | SF_FORMAT_PCM_32;
      break;
  }

  stream.snd_file = sf_open(stream.source.c_str(), SFM_WRITE, &info);
  if (stream.snd_file == nullptr) {
    RCLCPP_ERROR(
        this->get_logger(), "open %s failed, %s", stream.source.c_str(), sf_strerror(nullptr));
    return false;
  }

  // the raw data of the capture node is written, it is the little endian pcm data
  if (sf_command(stream.snd_file, SFC_RAW_DATA_NEEDS_ENDSWAP, nullptr, 0)) {
    RCLCPP_ERROR(this->get_logger(), "the raw data can't be written to %s", stream.source.c_str());
    return false;
  }

  return true;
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

  // the playback node plays one stream, the new stream is rejected
  {
    std::lock_guard<std::mutex> lock(streams_mutex_);
    for (const auto & kv : streams_) {
      auto & stream = kv.second;
      if (!stream->is_playback)
        continue;
      std::lock_guard<std::mutex> stream_lock(stream->mutex);
      if (!(stream->one_touch && stream->finished)) {
        RCLCPP_ERROR(this->get_logger(), "playback stream 0x%x exists", kv.first);
        return 0;
      }
    }
  }

  auto stream = std::make_shared<ServiceStream>();
  stream->is_playback = true;
  stream->one_touch = one_touch;
  stream->volume = (request->volume == 0) ? AUDIO_SERVER_DEFAULT_VOLUME : request->volume;
  stream->repeat = request->repeat;
  stream->source = source;

  if (!source.empty()) {
    // the build in sound is played by its name
    const auto & sounds = AudioManager::get_instance()->get_buildin_sounds();
    auto it = sounds.find(source);
    if (it != sounds.end())
      stream->source = it->second;

    if (!open_playback_file(*stream)) {
      close_stream(*stream);
      return 0;
    }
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

  if (!check_node(playback_node_, stream->format)) {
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

  RCLCPP_INFO(this->get_logger(), "create playback stream 0x%x success", stream->handle);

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
  stream->need_timestamp = request->need_timestamp;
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

  if (!check_node(capture_node_, stream->format))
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

  // the worker of the last playback is finished
  stop_worker(*stream);

  if (stream->is_playback) {
    if (!set_playback_volume(stream->volume))
      return false;

    std::lock_guard<std::mutex> lock(stream->mutex);
    stream->stop_requested = false;
    stream->finished = false;
    stream->state = StreamState::STARTED;
    if (stream->snd_file) {
      // the file is played from the beginning when the stream is started again
      if (sf_seek(stream->snd_file, 0, SEEK_SET) < 0) {
        RCLCPP_ERROR(this->get_logger(), "seek %s failed", stream->source.c_str());
        stream->state = StreamState::STOPPED;
        return false;
      }
      stream->worker_thread = std::thread(&AudioServer::playback_file_loop, this, stream);
    }
  } else {
    std::lock_guard<std::mutex> lock(stream->mutex);
    stream->state = StreamState::STARTED;
    stream->have_capture_sequence = false;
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

  stop_worker(*stream);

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

  stop_worker(*stream);
  close_stream(*stream);

  RCLCPP_INFO(this->get_logger(), "stream 0x%x is released", stream_handle);

  return true;
}

void AudioServer::stop_worker(ServiceStream & stream)
{
  {
    std::lock_guard<std::mutex> lock(stream.mutex);
    stream.stop_requested = true;
  }
  stream.cv.notify_all();

  if (stream.worker_thread.joinable())
    stream.worker_thread.join();
}

void AudioServer::close_stream(ServiceStream & stream)
{
  std::lock_guard<std::mutex> lock(stream.mutex);
  stream.state = StreamState::STOPPED;
  stream.playback_subscription.reset();
  stream.capture_subscription.reset();
  stream.record_publisher.reset();

  if (stream.snd_file) {
    sf_close(stream.snd_file);
    stream.snd_file = nullptr;
  }
}

void AudioServer::playback_file_loop(std::shared_ptr<ServiceStream> stream)
{
  auto sample_rate = stream->format.sample_rate;
  uint32_t frame_count = std::max<uint32_t>(sample_rate * frame_ms_ / 1000, 1);
  size_t frame_bytes =
      stream->format.channels * (get_sample_bits(stream->format.sample_format) / 8);
  int64_t played_count = 0;
  uint64_t published_frames = 0;
  auto start_time = std::chrono::steady_clock::now();
  bool result = true;

  RCLCPP_INFO(this->get_logger(), "play %s, stream 0x%x", stream->source.c_str(), stream->handle);

  while (true) {
    auto msg = std::make_unique<AudioData>();
    msg->data.resize(frame_count * frame_bytes);

    // the file is only accessed by this thread when the stream is started
    auto bytes = sf_read_raw(stream->snd_file, msg->data.data(), msg->data.size());
    if (bytes < 0) {
      RCLCPP_ERROR(this->get_logger(), "read %s failed", stream->source.c_str());
      result = false;
      break;
    }
    bytes -= bytes % frame_bytes;

    // the file is played again from the beginning, -1 means repeating until it is stopped
    if (bytes == 0) {
      if ((stream->repeat >= 0) && (played_count >= stream->repeat))
        break;

      played_count++;
      if (sf_seek(stream->snd_file, 0, SEEK_SET) < 0) {
        RCLCPP_ERROR(this->get_logger(), "seek %s failed", stream->source.c_str());
        result = false;
        break;
      }
      continue;
    }

    msg->data.resize(bytes);
    if (stream->mute.load())
      fill_silence(msg->data, stream->format.sample_format);
    msg->header.stamp = this->now();
    msg->header.frame_id = this->get_name();
    msg->stream_handle = stream->handle;
    msg->sample_rate = sample_rate;
    msg->channels = stream->format.channels;
    msg->sample_format = stream->format.sample_format;
    published_frames += bytes / frame_bytes;

    // the message isn't copied if the playback node is in the same process with the intra
    // process communication enabled
    playback_publisher_->publish(std::move(msg));

    // the data is published in real time, the playback node doesn't buffer the whole file
    auto time = start_time + std::chrono::microseconds(published_frames * 1000000 / sample_rate) -
                std::chrono::milliseconds(AUDIO_SERVER_PLAYBACK_LEAD_MS);
    std::unique_lock<std::mutex> lock(stream->mutex);
    if (stream->cv.wait_until(lock, time, [&stream] { return stream->stop_requested; })) {
      RCLCPP_INFO(this->get_logger(), "stream 0x%x is stopped while playing", stream->handle);
      return;
    }
  }

  if (result)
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
  out->sequence = stream->sequence++;
  if (stream->have_capture_sequence && msg->sequence != stream->capture_sequence + 1)
    out->flags |= AudioData::FLAG_DROPPED;
  stream->capture_sequence = msg->sequence;
  stream->have_capture_sequence = true;
  if (!stream->need_timestamp)
    out->header.stamp = builtin_interfaces::msg::Time{};
  out->sample_rate = stream->format.sample_rate;
  out->channels = stream->format.channels;
  out->sample_format = stream->format.sample_format;

  playback_publisher_->publish(std::move(out));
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
  out->sequence = stream->sequence++;
  if (!stream->need_timestamp)
    out->header.stamp = builtin_interfaces::msg::Time{};
  if (stream->mute.load())
    fill_silence(out->data, stream->format.sample_format);

  if (stream->snd_file && (sf_write_raw(stream->snd_file, out->data.data(), out->data.size()) !=
                              static_cast<sf_count_t>(out->data.size())))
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
    response->error_code = "unknown_command";
    response->error_message = "unsupported command: " + command;
    return;
  }

  if (command == "create" && type != "record" && type != "playback")
  {
    response->error_code = "invalid_config";
    response->error_message = "type must be record or playback";
    return;
  }
  if (command == "create" && (type == "record" || request->source.empty()) &&
      (request->audio_info.sample_rate == 0 || request->audio_info.sample_rate > 384000 ||
       request->audio_info.channels == 0 || request->audio_info.channels > 32 ||
       get_sample_format(request->audio_info.sample_format).empty()))
  {
    response->error_code = "invalid_config";
    response->error_message = "invalid audio_info format";
    return;
  }
  if ((command == "create" || command == "play") &&
      (!request->device.empty() || request->fragment_duration_ms != 0))
  {
    response->error_code = "invalid_config";
    response->error_message = "configure device and fragment_ms on the lifecycle node";
    return;
  }
  if ((command == "start" || command == "stop" || command == "release" || command == "mute") &&
      !find_stream(stream_handle))
  {
    response->error_code = "invalid_handle";
    response->error_message = "unknown stream handle";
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
  if (!ret) {
    response->error_code = (command == "create" || command == "play") ? "internal_error" :
                                                                       "stream_state_conflict";
    response->error_message = "operation failed; check target lifecycle state, format and server log";
  }
}

}  // namespace audio_service
}  // namespace qrb_ros

#include "rclcpp_components/register_node_macro.hpp"
RCLCPP_COMPONENTS_REGISTER_NODE(qrb_ros::audio_service::AudioServer)
