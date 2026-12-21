// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#ifndef QRB_AUDIO_MANAGER__STREAM_HPP_
#define QRB_AUDIO_MANAGER__STREAM_HPP_

#include <cstdint>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "qrb_audio_manager/am_log.hpp"

namespace qrb
{
namespace audio_manager
{

// Invalid domain
#define DOMAIN_ID_INVALID -1

// Audio common domain
#define DOMAIN_ID_AUDIO_COMMON 0

// MAX domain
#define DOMAIN_ID_MAX 1

enum class StreamType
{
  RECORD = 0,
  PLAYBACK
};

enum class StreamState
{
  INVALID_STATE = -1,
  INIT,
  OPENED,
  STARTED,
  STOPPED,
  CLOSED
};

enum class StreamCommand
{
  OPEN = 0,
  START,
  STOP,
  CLOSE,
  MUTE,
  EOS,
  VOLUME
};

enum class StreamEventType
{
  START = 0,
  STOP,
  EOS,
  ABORT,
  UNDERFLOW,
  OVERFLOW,
  DRAINED
};

using stream_data_cb_t =
    std::function<void(uint32_t, std::shared_ptr<std::vector<uint8_t>>, uint64_t)>;

using stream_event_cb_t = std::function<void(uint32_t, StreamEventType)>;

// The callbacks are called in the audio backend thread,
// don't call the stream APIs of AudioManager in the callbacks directly
struct StreamListener
{
  stream_data_cb_t on_data{nullptr};
  stream_event_cb_t on_event{nullptr};
};

struct StreamConfigs
{
  uint32_t stream_handle{0};
  StreamType type;
  uint8_t channels;
  uint32_t sample_rate;
  uint8_t sample_format;
  std::string coding_format;
  uint32_t bitrate;
  StreamState state{StreamState::INVALID_STATE};
  std::string source;
  std::string play_mode;
  int8_t repeat{0};
  uint8_t volume{50};
  bool mute{false};
  bool pub_pcm{false};
  std::string pub_name;
  std::string subs_name;
  std::string device;
  uint32_t fragment_ms{0};
  uint32_t buffer_ms{0};
  float gain{0};
  StreamListener listener;
  // the file of source is read or written without the audio device
  bool file_mode{false};
};

struct DomainConfigs
{
  int domain_id{DOMAIN_ID_INVALID};
  bool use_async{false};
  std::function<bool(const void * const, StreamCommand, uint32_t &)> cb{nullptr};
  uint32_t handle{0};
};

extern std::map<StreamType, std::string> audio_stream_type_name;

extern std::map<StreamCommand, std::string> audio_stream_cmd_name;

class Stream
{
public:
  virtual bool open();
  virtual bool start();
  virtual bool stop();
  virtual bool close();
  // release the audio common stream in any state, the stream can't be used after it
  virtual bool force_close();
  const StreamConfigs & get_stream_configs() { return stream_configs_; };
  StreamState get_state();
  // the stream uses the file without the audio device, call it before open()
  void set_file_mode(uint32_t fragment_ms);
  bool get_domain_async_mode(uint8_t domain_id);
  uint32_t get_domain_handle(uint8_t domain_id);
  void set_domain_handle(uint8_t domain_id, uint32_t handle);
  static void register_callback(int domain_id,
      std::function<bool(const void * const, StreamCommand, uint32_t &)> cb,
      bool use_async);

protected:
  Stream() {};
  Stream(uint32_t stream_handle,
      uint32_t sample_rate,
      uint8_t channels,
      uint8_t sample_format,
      std::string coding_format);
  StreamConfigs stream_configs_;
  std::mutex mutex_;
  std::function<bool(const void * const, StreamCommand, uint32_t &)> get_domain_cb(
      uint8_t domain_id);

private:
  uint32_t domain_handle_[DOMAIN_ID_MAX]{0};
  static DomainConfigs domain_configs_[DOMAIN_ID_MAX];
};

class RecordStream : public Stream
{
public:
  RecordStream(uint32_t stream_handle,
      uint32_t sample_rate,
      uint8_t channels,
      uint8_t sample_format,
      std::string coding_format,
      std::string source,
      bool pub_pcm,
      std::string pub_name,
      std::string device,
      uint32_t fragment_ms,
      float gain,
      StreamListener listener);
};

class PlaybackStream : public Stream
{
public:
  PlaybackStream(uint32_t stream_handle,
      std::string source,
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
      StreamListener listener);
  bool set_mute(bool mute);
  bool set_volume(uint8_t volume);
};

}  // namespace audio_manager
}  // namespace qrb

#endif  // QRB_AUDIO_MANAGER__STREAM_HPP_