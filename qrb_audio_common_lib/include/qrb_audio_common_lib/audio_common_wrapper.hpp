// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#ifndef QRB_AUDIO_COMMON_LIB__AUDIO_COMMON_WRAPPER_HPP_
#define QRB_AUDIO_COMMON_LIB__AUDIO_COMMON_WRAPPER_HPP_

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace qrb
{
namespace audio_common_lib
{

enum class StreamType
{
  Invalid,
  Playback,
  Capture,
};

enum class StreamEvent
{
  StreamStart,
  StreamStoped,
  StreamAbort,
  StreamTimestamp,
  StreamData,
  StreamEos,
  StreamUnderflow,
  StreamOverflow,
  StreamDrained,
};

struct StreamEventData
{
  std::shared_ptr<std::vector<uint8_t>> data_buf;
  uint64_t usec = 0;
};

struct AudioStreamInfo
{
  uint8_t format = 16;
  uint32_t rate = 16000;
  uint8_t channels = 2;
  StreamType type = StreamType::Invalid;
  std::string file_path = "";
  uint8_t volume = 0;
  std::string device = "";
  bool need_timestamp = false;
  bool pcm_mode = false;
  int32_t repeat = 0;
  // 0 means using the default value of the backend
  uint32_t fragment_ms = 0;
  uint32_t buffer_ms = 0;
  float gain = 0;
  // the file of file_path is read or written without the audio device, see audio_stream_get_info()
  bool file_mode = false;
};

using stream_event_callback_func = std::function<void(StreamEvent, StreamEventData, void *)>;

enum class AudioBackend
{
  INVALID = -1,
  ALSA = 0,
  PULSEAUDIO,
};

AudioBackend detect_audio_backend();
int audio_backend_prepare(uint32_t timeout_ms);
// empty name means the default device and returns true, call audio_backend_prepare() first
bool audio_device_exists(StreamType type, const std::string & name);

uint32_t audio_stream_open(const AudioStreamInfo & stream_info,
    stream_event_callback_func event_callback);
int audio_stream_start(uint32_t stream_handle);
int audio_stream_mute(uint32_t stream_handle, bool mute);
// volume range is (0, 100], only playback streams support it
int audio_stream_set_volume(uint32_t stream_handle, uint8_t volume);
int audio_stream_stop(uint32_t stream_handle);
int audio_stream_close(uint32_t stream_handle);
int audio_stream_write(uint32_t stream_handle, const void * buf, size_t length);
// play the written data of the pcm mode playback stream even if it isn't prebuffered,
// StreamDrained is sent when it's played, only the pulse backend supports it
int audio_stream_drain(uint32_t stream_handle);
// only the file mode streams support it, the format of the file is filled for the playback streams
int audio_stream_get_info(uint32_t stream_handle, AudioStreamInfo & stream_info);

}  // namespace audio_common_lib
}  // namespace qrb

#endif  // QRB_AUDIO_COMMON_LIB__AUDIO_COMMON_WRAPPER_HPP_
