// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#ifndef QRB_AUDIO_COMMON_LIB__FILE_STREAM_HPP_
#define QRB_AUDIO_COMMON_LIB__FILE_STREAM_HPP_

#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

#include "qrb_audio_common_lib/audio_file.hpp"
#include "qrb_audio_common_lib/audio_stream.hpp"

namespace qrb
{
namespace audio_common_lib
{

// the stream reads or writes the raw pcm data of an audio file without the audio device,
// the playback stream reads the file in real time and sends the data by StreamData, it sends
// StreamEos when the file is played. the data of the capture stream is written by write_data()
class FileStream : public IAudioStream
{
public:
  ~FileStream() override;

  static uint32_t audio_stream_open(const AudioStreamInfo & stream_info,
      stream_event_callback_func event_callback);

  int start_stream() override;
  int stop_stream() override;
  int close_stream() override;
  // the data is sent to the user, the user mutes it
  int mute_stream(bool mute) override;
  int write_data(const void * buf, size_t size) override;
  int get_stream_info(AudioStreamInfo & info) override;

private:
  FileStream() = default;
  int open(const AudioStreamInfo & stream_info);
  void playback_loop();
  void join_playback();

  AudioStreamInfo info_;
  AudioFile file_;
  std::mutex file_mutex_;
  std::thread playback_thread_;
  std::mutex mutex_;
  std::condition_variable cv_;
  bool stop_requested_ = false;
};

}  // namespace audio_common_lib
}  // namespace qrb

#endif  // QRB_AUDIO_COMMON_LIB__FILE_STREAM_HPP_
