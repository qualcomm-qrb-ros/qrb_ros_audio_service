// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#define LOG_TAG "AudioManager"

// clang-format off
#include <dirent.h>
#include <sys/types.h>

#include <random>
#include <sstream>
#include <string>

#include "qrb_audio_common_lib/audio_common_wrapper.hpp"
#include "qrb_audio_manager/audio_manager.hpp"
#include "qrb_audio_manager/stream.hpp"
// clang-format on

#define BUILDIN_SOUNDS_PATH "/opt/qcom/qirp-sdk/usr/share/qrb-audio-manager/sounds"

uint32_t am_log_lvl = (AM_ERROR | AM_INFO | AM_DEBUG);

namespace qrb
{
namespace audio_manager
{

// clang-format off
std::map<std::string, AudioManagerCommand> audio_manager_cmd_name {
  { "play", AudioManagerCommand::PLAY },
  { "create", AudioManagerCommand::CREATE },
  { "start", AudioManagerCommand::START },
  { "stop", AudioManagerCommand::STOP },
  { "release", AudioManagerCommand::RELEASE },
  { "mute", AudioManagerCommand::MUTE },
  { "get-buildin-sound", AudioManagerCommand::GETBUILDINSOUND }
};

std::map<std::string, AudioManagerPlayMode> audio_manager_play_mode {
  { "normal", AudioManagerPlayMode::NORMAL },
  { "one-touch", AudioManagerPlayMode::ONE_TOUCH }
};
// clang-format on

AudioManager * AudioManager::instance_ = nullptr;
stream_data_cb_t AudioManager::stream_data_cb_ = nullptr;

static stream_data_cb_t g_stream_data_cb = nullptr;

static bool audio_common_stream_cb(const void * const payload,
    StreamCommand cmd,
    uint32_t & ac_handle)
{
  using namespace qrb::audio_common_lib;
  const StreamConfigs * configs = static_cast<const StreamConfigs *>(payload);
  uint32_t am_handle = configs->stream_handle;

  switch (cmd) {
    case StreamCommand::OPEN: {
      AudioStreamInfo info;
      info.rate = configs->sample_rate;
      info.channels = configs->channels;
      info.format = configs->sample_format;
      info.volume = configs->volume;
      info.repeat = configs->repeat;
      info.device = configs->device;
      info.fragment_ms = configs->fragment_ms;
      info.buffer_ms = configs->buffer_ms;
      info.gain = configs->gain;
      info.file_mode = configs->file_mode;

      if (configs->type == StreamType::PLAYBACK) {
        info.type = qrb::audio_common_lib::StreamType::Playback;
        info.file_path = configs->source;
        if (!configs->subs_name.empty())
          info.pcm_mode = true;
      } else {
        info.type = qrb::audio_common_lib::StreamType::Capture;
        info.file_path = configs->source;
        if (configs->pub_pcm || !configs->pub_name.empty() || configs->listener.on_data)
          info.pcm_mode = true;
      }

      auto listener = configs->listener;
      auto event_cb = [am_handle, listener](
                          StreamEvent event, StreamEventData data, void * userdata) {
        uint32_t handle = static_cast<uint32_t>(reinterpret_cast<intptr_t>(userdata));
        std::string cmd_str;
        bool result = true;
        StreamEventType event_type = StreamEventType::START;
        switch (event) {
          case StreamEvent::StreamStart:
            cmd_str = audio_stream_cmd_name[StreamCommand::START];
            event_type = StreamEventType::START;
            break;
          case StreamEvent::StreamStoped:
            cmd_str = audio_stream_cmd_name[StreamCommand::STOP];
            event_type = StreamEventType::STOP;
            break;
          case StreamEvent::StreamAbort:
            cmd_str = audio_stream_cmd_name[StreamCommand::STOP];
            result = false;
            event_type = StreamEventType::ABORT;
            break;
          case StreamEvent::StreamEos:
            cmd_str = audio_stream_cmd_name[StreamCommand::EOS];
            event_type = StreamEventType::EOS;
            break;
          case StreamEvent::StreamData:
            if (listener.on_data) {
              listener.on_data(am_handle, data.data_buf, data.usec);
            } else if (g_stream_data_cb) {
              g_stream_data_cb(am_handle, data.data_buf, data.usec);
            }
            return;
          case StreamEvent::StreamUnderflow:
            if (listener.on_event)
              listener.on_event(am_handle, StreamEventType::UNDERFLOW);
            return;
          case StreamEvent::StreamOverflow:
            if (listener.on_event)
              listener.on_event(am_handle, StreamEventType::OVERFLOW);
            return;
          case StreamEvent::StreamDrained:
            if (listener.on_event)
              listener.on_event(am_handle, StreamEventType::DRAINED);
            return;
          default:
            return;
        }
        AudioManager::on_task_completed(DOMAIN_ID_AUDIO_COMMON, am_handle, handle, cmd_str, result);
        // called after on_task_completed() to avoid holding the lock of AudioManager
        if (listener.on_event)
          listener.on_event(am_handle, event_type);
      };

      ac_handle = audio_stream_open(info, event_cb);
      return ac_handle != 0;
    }
    case StreamCommand::START:
      return audio_stream_start(ac_handle) == 0;
    case StreamCommand::STOP:
      return audio_stream_stop(ac_handle) == 0;
    case StreamCommand::CLOSE:
      return audio_stream_close(ac_handle) == 0;
    case StreamCommand::MUTE:
      return audio_stream_mute(ac_handle, configs->mute) == 0;
    case StreamCommand::VOLUME:
      return audio_stream_set_volume(ac_handle, configs->volume) == 0;
    default:
      return false;
  }
}

AudioManager * AudioManager::get_instance()
{
  static std::once_flag init_flag;

  std::call_once(init_flag, [] {
    instance_ = new AudioManager();
    instance_->load_buildin_sounds(BUILDIN_SOUNDS_PATH);
    qrb::audio_common_lib::detect_audio_backend();
    Stream::register_callback(DOMAIN_ID_AUDIO_COMMON, audio_common_stream_cb, false);
  });
  return instance_;
}

int AudioManager::prepare_backend(uint32_t timeout_ms)
{
  return qrb::audio_common_lib::audio_backend_prepare(timeout_ms);
}

bool AudioManager::device_exists(StreamType type, const std::string & name)
{
  auto ac_type = (type == StreamType::RECORD) ? qrb::audio_common_lib::StreamType::Capture :
                                                qrb::audio_common_lib::StreamType::Playback;
  return qrb::audio_common_lib::audio_device_exists(ac_type, name);
}

void AudioManager::set_stream_data_callback(stream_data_cb_t cb)
{
  stream_data_cb_ = cb;
  g_stream_data_cb = cb;
}

bool AudioManager::write_stream(uint32_t stream_handle, const void * data, size_t size)
{
  using namespace qrb::audio_common_lib;
  auto stream = find_stream(stream_handle);
  if (!stream)
    return false;

  uint32_t ac_handle = stream->get_domain_handle(DOMAIN_ID_AUDIO_COMMON);
  return audio_stream_write(ac_handle, data, size) >= 0;
}

bool AudioManager::drain_stream(uint32_t stream_handle)
{
  using namespace qrb::audio_common_lib;
  auto stream = find_stream(stream_handle);
  if (!stream)
    return false;

  uint32_t ac_handle = stream->get_domain_handle(DOMAIN_ID_AUDIO_COMMON);
  return audio_stream_drain(ac_handle) >= 0;
}

uint32_t AudioManager::create_playback_stream(std::string source,
    uint32_t sample_rate,
    uint8_t channels,
    uint8_t sample_format,
    std::string coding_format,
    uint8_t volume,
    std::string play_mode,
    int8_t repeat,
    std::string subs_name)
{
  return create_playback_stream(source, sample_rate, channels, sample_format, coding_format, volume,
      play_mode, repeat, subs_name, "", 0, StreamListener());
}

uint32_t AudioManager::create_playback_stream(std::string source,
    uint32_t sample_rate,
    uint8_t channels,
    uint8_t sample_format,
    std::string coding_format,
    uint8_t volume,
    std::string play_mode,
    int8_t repeat,
    std::string subs_name,
    std::string device,
    uint32_t buffer_ms,
    StreamListener listener)
{
  auto stream_handle = generate_key();
  {
    std::lock_guard<std::mutex> lock(streams_mutex_);
    while (streams_.find(stream_handle) != streams_.end()) {
      stream_handle = generate_key();
    }
  }

  auto it = buildin_sounds_.find(source);
  if (it != buildin_sounds_.end())
    source = it->second;

  std::shared_ptr<Stream> stream_ptr =
      std::make_shared<PlaybackStream>(stream_handle, source, sample_rate, channels, sample_format,
          coding_format, volume, play_mode, repeat, subs_name, device, buffer_ms, listener);

  if (!stream_ptr->open()) {
    stream_ptr = nullptr;
    throw std::runtime_error("create playback stream failed");
  }

  {
    std::lock_guard<std::mutex> lock(streams_mutex_);
    streams_[stream_handle] = stream_ptr;
  }

  AM_LOGI(LOG_TAG, "create playback stream, handle 0x"
                       << (std::ostringstream() << std::hex << stream_handle).str() << " success");

  try {
    if (!stream_ptr->get_domain_async_mode(DOMAIN_ID_AUDIO_COMMON)) {
      on_task_completed(DOMAIN_ID_AUDIO_COMMON, stream_handle,
          stream_ptr->get_domain_handle(DOMAIN_ID_AUDIO_COMMON),
          audio_stream_cmd_name[StreamCommand::OPEN], true);
    }
  } catch (const std::exception & e) {
    AM_LOGE(LOG_TAG, "caught exception: " << e.what());
  }

  return stream_handle;
}

uint32_t AudioManager::create_record_stream(uint32_t sample_rate,
    uint8_t channels,
    uint8_t sample_format,
    std::string coding_format,
    std::string source,
    bool pub_pcm,
    std::string pub_name)
{
  return create_record_stream(sample_rate, channels, sample_format, coding_format, source, pub_pcm,
      pub_name, "", 0, 0, StreamListener());
}

uint32_t AudioManager::create_record_stream(uint32_t sample_rate,
    uint8_t channels,
    uint8_t sample_format,
    std::string coding_format,
    std::string source,
    bool pub_pcm,
    std::string pub_name,
    std::string device,
    uint32_t fragment_ms,
    float gain,
    StreamListener listener)
{
  auto stream_handle = generate_key();
  {
    std::lock_guard<std::mutex> lock(streams_mutex_);
    while (streams_.find(stream_handle) != streams_.end()) {
      stream_handle = generate_key();
    }
  }

  std::shared_ptr<Stream> stream_ptr =
      std::make_shared<RecordStream>(stream_handle, sample_rate, channels, sample_format,
          coding_format, source, pub_pcm, pub_name, device, fragment_ms, gain, listener);

  if (!stream_ptr->open()) {
    stream_ptr = nullptr;
    throw std::runtime_error("create record stream failed");
  }

  {
    std::lock_guard<std::mutex> lock(streams_mutex_);
    streams_[stream_handle] = stream_ptr;
  }

  AM_LOGI(LOG_TAG, "create record stream, handle 0x" +
                       (std::ostringstream() << std::hex << stream_handle).str() + " success");

  return stream_handle;
}

uint32_t AudioManager::create_file_playback_stream(std::string source,
    int8_t repeat,
    uint32_t fragment_ms,
    StreamListener listener,
    uint32_t & sample_rate,
    uint8_t & channels,
    uint8_t & sample_format)
{
  auto it = buildin_sounds_.find(source);
  if (it != buildin_sounds_.end())
    source = it->second;

  // the one touch playback is handled by the user, the stream is stopped by the user after EOS
  std::shared_ptr<Stream> stream_ptr;
  auto stream_handle = add_stream([&](uint32_t handle) {
    stream_ptr = std::make_shared<PlaybackStream>(
        handle, source, 0, 0, 0, "", 0, "normal", repeat, "", "", 0, listener);
    stream_ptr->set_file_mode(fragment_ms);
    return stream_ptr;
  });
  if (stream_handle == 0)
    throw std::runtime_error("create file playback stream failed");

  qrb::audio_common_lib::AudioStreamInfo info;
  if (qrb::audio_common_lib::audio_stream_get_info(
          stream_ptr->get_domain_handle(DOMAIN_ID_AUDIO_COMMON), info) != 0) {
    release_stream(stream_handle);
    throw std::runtime_error("get the format of " + source + " failed");
  }
  sample_rate = info.rate;
  channels = info.channels;
  sample_format = info.format;

  AM_LOGI(LOG_TAG, "create file playback stream, handle 0x"
                       << (std::ostringstream() << std::hex << stream_handle).str() << ", source "
                       << source << " success");

  return stream_handle;
}

uint32_t AudioManager::create_file_record_stream(std::string source,
    uint32_t sample_rate,
    uint8_t channels,
    uint8_t sample_format)
{
  auto stream_handle = add_stream([&](uint32_t handle) {
    std::shared_ptr<Stream> stream_ptr = std::make_shared<RecordStream>(handle, sample_rate,
        channels, sample_format, "wav", source, false, "", "", 0, 0, StreamListener());
    stream_ptr->set_file_mode(0);
    return stream_ptr;
  });
  if (stream_handle == 0)
    throw std::runtime_error("create file record stream failed");

  AM_LOGI(LOG_TAG, "create file record stream, handle 0x"
                       << (std::ostringstream() << std::hex << stream_handle).str() << ", source "
                       << source << " success");

  return stream_handle;
}

bool AudioManager::start_stream(uint32_t stream_handle)
{
  auto ret = false;

  auto stream = find_stream(stream_handle);
  if (stream) {
    AM_LOGD(LOG_TAG,
        "start stream handle 0x" << (std::ostringstream() << std::hex << stream_handle).str());
    ret = stream->start();
  }

  if (!ret) {
    if (stream)
      stream->force_close();
    std::lock_guard<std::mutex> lock(streams_mutex_);
    streams_.erase(stream_handle);
    AM_LOGE(LOG_TAG,
        "erase stream, handle 0x" << (std::ostringstream() << std::hex << stream_handle).str());
  }

  return ret;
}

bool AudioManager::stop_stream(uint32_t stream_handle)
{
  auto ret = false;

  auto stream = find_stream(stream_handle);
  if (stream) {
    AM_LOGD(LOG_TAG,
        "stop stream handle 0x" << (std::ostringstream() << std::hex << stream_handle).str());
    ret = stream->stop();

    try {
      if (ret && !stream->get_domain_async_mode(DOMAIN_ID_AUDIO_COMMON))
        on_task_completed(DOMAIN_ID_AUDIO_COMMON, stream_handle,
            stream->get_domain_handle(DOMAIN_ID_AUDIO_COMMON),
            audio_stream_cmd_name[StreamCommand::STOP], ret);
    } catch (const std::exception & e) {
      AM_LOGE(LOG_TAG, "caught exception: " << e.what());
    }

    if (!ret) {
      stream->force_close();
      std::lock_guard<std::mutex> lock(streams_mutex_);
      streams_.erase(stream_handle);
      AM_LOGE(LOG_TAG,
          "erase stream, handle 0x" << (std::ostringstream() << std::hex << stream_handle).str());
    }
  }

  return ret;
}

bool AudioManager::release_stream(uint32_t stream_handle)
{
  auto ret = false;

  auto stream = find_stream(stream_handle);
  if (stream) {
    AM_LOGD(LOG_TAG,
        "release stream handle 0x" << (std::ostringstream() << std::hex << stream_handle).str());
    ret = stream->close();
  }

  std::lock_guard<std::mutex> lock(streams_mutex_);
  streams_.erase(stream_handle);

  return ret;
}

bool AudioManager::release_streams(const std::vector<uint32_t> & stream_handles)
{
  auto ret = true;

  for (auto stream_handle : stream_handles) {
    auto stream = find_stream(stream_handle);
    if (!stream)
      continue;

    if ((stream->get_state() == StreamState::STARTED) && !stop_stream(stream_handle)) {
      ret = false;
      continue;
    }

    if (!release_stream(stream_handle))
      ret = false;
  }

  return ret;
}

bool AudioManager::mute_stream(uint32_t stream_handle, bool mute)
{
  auto ret = false;

  auto stream = find_stream(stream_handle);
  if (stream && (stream->get_stream_configs().type == StreamType::PLAYBACK) &&
      (stream->get_stream_configs().mute) != mute) {
    AM_LOGD(LOG_TAG,
        "mute stream handle 0x" << (std::ostringstream() << std::hex << stream_handle).str());
    auto playback_stream = std::static_pointer_cast<PlaybackStream>(stream);
    ret = playback_stream->set_mute(mute);
  }

  return ret;
}

bool AudioManager::set_stream_volume(uint32_t stream_handle, uint8_t volume)
{
  auto ret = false;

  auto stream = find_stream(stream_handle);
  if (stream && (stream->get_stream_configs().type == StreamType::PLAYBACK)) {
    AM_LOGD(LOG_TAG, "set stream handle 0x"
                         << (std::ostringstream() << std::hex << stream_handle).str() << " volume "
                         << static_cast<int>(volume));
    auto playback_stream = std::static_pointer_cast<PlaybackStream>(stream);
    ret = playback_stream->set_volume(volume);
  }

  return ret;
}

std::shared_ptr<Stream> AudioManager::find_stream(uint32_t stream_handle)
{
  std::lock_guard<std::mutex> lock(streams_mutex_);
  auto stream = streams_.find(stream_handle);
  auto stream_handle_str = (std::ostringstream() << std::hex << stream_handle).str();

  if (stream != streams_.end()) {
    AM_LOGV(LOG_TAG, "find stream handle 0x" << stream_handle_str);
    return stream->second;
  }

  return nullptr;
}

uint32_t AudioManager::add_stream(std::function<std::shared_ptr<Stream>(uint32_t)> make_stream)
{
  auto stream_handle = generate_key();
  {
    std::lock_guard<std::mutex> lock(streams_mutex_);
    while (streams_.find(stream_handle) != streams_.end()) {
      stream_handle = generate_key();
    }
  }

  auto stream = make_stream(stream_handle);
  if (!stream->open())
    return 0;

  std::lock_guard<std::mutex> lock(streams_mutex_);
  streams_[stream_handle] = stream;
  return stream_handle;
}

uint32_t AudioManager::generate_key()
{
  std::random_device rd;
  std::mt19937 gen(rd());
  std::uniform_int_distribution<uint32_t> dist(1, UINT32_MAX);

  return dist(gen);
}

void AudioManager::worker_thread(MessageQueue & queue)
{
  struct as_message msg;

  while (queue.pop(msg)) {
    auto stream_handle = msg.stream_handle;
    auto stream_handle_str = (std::ostringstream() << std::hex << stream_handle).str();

    auto cmd = msg.command;
    auto cmd_str = audio_stream_cmd_name[static_cast<StreamCommand>(cmd)];

    AM_LOGI(LOG_TAG, "worker thread received message, stream handle 0x" << stream_handle_str
                                                                        << ", command " << cmd_str);

    auto stream = find_stream(stream_handle);
    if (!stream) {
      AM_LOGE(LOG_TAG, "invalid stream handle 0x" << stream_handle_str);
      continue;
    }

    switch (static_cast<StreamCommand>(cmd)) {
      case StreamCommand::START:
        start_stream(stream_handle);
        break;
      case StreamCommand::STOP:
        stop_stream(stream_handle);
        break;
      case StreamCommand::CLOSE:
        release_stream(stream_handle);
        break;
      default:
        AM_LOGE(LOG_TAG, "unsupport command " << cmd_str);
        break;
    }
  }
}

void AudioManager::on_task_completed(int domain,
    uint32_t stream_handle,
    uint32_t audio_domain_handle,
    std::string cmd,
    bool result)
{
  std::shared_ptr<Stream> stream = nullptr;

  auto stream_handle_str = (std::ostringstream() << std::hex << stream_handle).str();
  auto audio_domain_handle_str = (std::ostringstream() << std::hex << audio_domain_handle).str();

  AM_LOGI(LOG_TAG, "domain " << domain << ", command " << cmd << ", result " << result
                             << ", stream_handle 0x" << stream_handle_str
                             << ", audio_domain_handle 0x" << audio_domain_handle_str);

  std::lock_guard<std::mutex> lock(instance_->streams_mutex_);
  switch (domain) {
    case DOMAIN_ID_AUDIO_COMMON:
      if (audio_stream_cmd_name[StreamCommand::OPEN] == cmd) {
        for (const auto & kv : instance_->streams_) {
          if (kv.first == stream_handle) {
            stream = kv.second;
            break;
          }
        }

        if (!stream) {
          AM_LOGE(LOG_TAG, "invalid stream handle 0x" << stream_handle_str);
          return;
        }
        if (!stream->get_domain_handle(DOMAIN_ID_AUDIO_COMMON)) {
          stream->set_domain_handle(DOMAIN_ID_AUDIO_COMMON, audio_domain_handle);
          AM_LOGI(LOG_TAG, "set audio common handle 0x" << audio_domain_handle_str
                                                        << " for stream handle 0x"
                                                        << stream_handle_str);
        }
      }

      if (!stream) {
        for (const auto & kv : instance_->streams_) {
          if (kv.second->get_domain_handle(DOMAIN_ID_AUDIO_COMMON) == audio_domain_handle) {
            stream_handle = kv.first;
            stream_handle_str = (std::ostringstream() << std::hex << stream_handle).str();
            stream = kv.second;
            AM_LOGV(LOG_TAG, "found stream, handle is 0x" << stream_handle_str);
            break;
          }
        }
      }

      if (!result) {
        if (!stream) {
          AM_LOGE(LOG_TAG, "invalid audio common handle 0x" << audio_domain_handle_str);
          return;
        }

        // called in the audio backend thread, the stream is released in the worker thread
        struct as_message msg;
        msg.stream_handle = stream_handle;
        msg.command = StreamCommand::STOP;

        AM_LOGE(LOG_TAG, "stream aborted, handle 0x" << stream_handle_str);
        instance_->queue_.push(msg);
        return;
      }

      if (stream && (stream->get_stream_configs().play_mode == "one-touch")) {
        struct as_message msg;
        msg.stream_handle = stream_handle;

        if (audio_stream_cmd_name[StreamCommand::OPEN] == cmd)
          msg.command = StreamCommand::START;
        else if (audio_stream_cmd_name[StreamCommand::EOS] == cmd)
          msg.command = StreamCommand::STOP;
        else if (audio_stream_cmd_name[StreamCommand::STOP] == cmd)
          msg.command = StreamCommand::CLOSE;
        else
          break;

        AM_LOGI(LOG_TAG, "handle one touch playback for stream handle 0x"
                             << stream_handle_str << " next command is "
                             << audio_stream_cmd_name[msg.command]);

        instance_->queue_.push(msg);
      }
      break;
    default:
      AM_LOGE(LOG_TAG, "unsupport domain " << domain);
      break;
  }
}

const std::map<std::string, std::string> & AudioManager::get_buildin_sounds()
{
  return buildin_sounds_;
}

void AudioManager::clean()
{
  std::lock_guard<std::mutex> lock(streams_mutex_);
  streams_.clear();
}

void AudioManager::load_buildin_sounds(const std::string & path)
{
  DIR * dirp = opendir(path.c_str());
  if (dirp == nullptr) {
    return;
  }

  struct dirent * dp;
  while ((dp = readdir(dirp)) != nullptr) {
    std::string filename(dp->d_name);

    if (filename == "." || filename == "..") {
      continue;
    }

    size_t last_dot = filename.find_last_of(".");
    if (last_dot != std::string::npos) {
      filename = filename.substr(0, last_dot);
    }

    std::string filepath = path + "/" + dp->d_name;
    buildin_sounds_[filename] = filepath;
  }

  closedir(dirp);
}

}  // namespace audio_manager
}  // namespace qrb
