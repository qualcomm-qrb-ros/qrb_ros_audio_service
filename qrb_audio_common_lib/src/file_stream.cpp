// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "qrb_audio_common_lib/file_stream.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <memory>
#include <vector>

#include "qrb_audio_common_lib/audio_log.hpp"

// the data is sent ahead of the real time, the user doesn't underflow by the jitter
#define FILE_STREAM_LEAD_MS 100
#define FILE_STREAM_DEFAULT_FRAGMENT_MS 20

namespace qrb
{
namespace audio_common_lib
{

FileStream::~FileStream()
{
  join_playback();
}

uint32_t FileStream::audio_stream_open(const AudioStreamInfo & stream_info,
    stream_event_callback_func event_callback)
{
  auto stream = new FileStream();
  if (stream->open(stream_info) != 0) {
    delete stream;
    return 0;
  }

  stream->event_cb = event_callback;
  stream->repeat_count = stream_info.repeat;
  return IAudioStream::register_stream(stream);
}

int FileStream::open(const AudioStreamInfo & stream_info)
{
  info_ = stream_info;
  if (info_.fragment_ms == 0)
    info_.fragment_ms = FILE_STREAM_DEFAULT_FRAGMENT_MS;

  AudioFileFormat format;
  if (info_.type == StreamType::Playback) {
    auto ret = file_.open_read(info_.file_path, format);
    if (ret != 0)
      return ret;

    // the raw data of the file is sent
    info_.rate = format.rate;
    info_.channels = format.channels;
    info_.format = format.bits;
    LOGI("open %s, rate %u, channels %u, bits %u, frames %ld", info_.file_path.c_str(), info_.rate,
        info_.channels, info_.format, static_cast<long>(format.frames));
    return 0;
  } else if (info_.type == StreamType::Capture) {
    // the raw data of write_data() is written
    format.rate = info_.rate;
    format.channels = info_.channels;
    format.bits = info_.format;
    return file_.open_write(info_.file_path, format);
  }

  LOGE("invalid stream type %d", static_cast<int>(info_.type));
  return -EINVAL;
}

int FileStream::start_stream()
{
  if (info_.type != StreamType::Playback)
    return 0;

  join_playback();

  // the file is played from the beginning
  {
    std::lock_guard<std::mutex> lock(file_mutex_);
    if (file_.rewind() != 0) {
      LOGE("seek %s failed", info_.file_path.c_str());
      return -EIO;
    }
  }

  {
    std::lock_guard<std::mutex> lock(mutex_);
    stop_requested_ = false;
  }
  playback_thread_ = std::thread(&FileStream::playback_loop, this);
  return 0;
}

int FileStream::stop_stream()
{
  join_playback();
  return 0;
}

int FileStream::close_stream()
{
  join_playback();

  std::lock_guard<std::mutex> lock(file_mutex_);
  file_.close();
  return 0;
}

int FileStream::mute_stream(bool mute)
{
  (void)mute;
  return -ENOTSUP;
}

int FileStream::write_data(const void * buf, size_t size)
{
  if (info_.type != StreamType::Capture)
    return -ENOTSUP;

  std::lock_guard<std::mutex> lock(file_mutex_);
  return file_.write(buf, size);
}

int FileStream::get_stream_info(AudioStreamInfo & info)
{
  info = info_;
  return 0;
}

void FileStream::join_playback()
{
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stop_requested_ = true;
  }
  cv_.notify_all();

  if (playback_thread_.joinable())
    playback_thread_.join();
}

void FileStream::playback_loop()
{
  uint32_t frame_count = std::max<uint32_t>(info_.rate * info_.fragment_ms / 1000, 1);
  size_t frame_bytes = info_.channels * ((info_.format + 7) / 8);
  int32_t repeat = repeat_count;
  uint64_t sent_frames = 0;
  auto start_time = std::chrono::steady_clock::now();
  StreamEventData dummy;

  while (true) {
    auto buf = std::make_shared<std::vector<uint8_t>>(frame_count * frame_bytes);

    int64_t bytes;
    {
      std::lock_guard<std::mutex> lock(file_mutex_);
      bytes = file_.read(buf->data(), buf->size());
    }
    if (bytes < 0) {
      LOGE("read %s failed", info_.file_path.c_str());
      break;
    }
    bytes -= bytes % frame_bytes;

    // the file is played again from the beginning, -1 means repeating until it is stopped
    if (bytes == 0) {
      if (repeat == 0)
        break;
      if (repeat > 0)
        repeat--;

      std::lock_guard<std::mutex> lock(file_mutex_);
      if (file_.rewind() != 0) {
        LOGE("seek %s failed", info_.file_path.c_str());
        break;
      }
      continue;
    }

    buf->resize(bytes);
    StreamEventData data;
    data.data_buf = buf;
    data.usec = sent_frames * 1000000 / info_.rate;
    sent_frames += bytes / frame_bytes;
    event_cb(StreamEvent::StreamData, data, (void *)(intptr_t)handle_);

    // the data is sent in real time, the user doesn't buffer the whole file
    auto time = start_time + std::chrono::microseconds(sent_frames * 1000000 / info_.rate) -
                std::chrono::milliseconds(FILE_STREAM_LEAD_MS);
    std::unique_lock<std::mutex> lock(mutex_);
    if (cv_.wait_until(lock, time, [this] { return stop_requested_; }))
      return;
  }

  LOGI("%s is played", info_.file_path.c_str());
  event_cb(StreamEvent::StreamEos, dummy, (void *)(intptr_t)handle_);
}

}  // namespace audio_common_lib
}  // namespace qrb
