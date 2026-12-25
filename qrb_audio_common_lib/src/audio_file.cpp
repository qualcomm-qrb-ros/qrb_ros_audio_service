// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "qrb_audio_common_lib/audio_file.hpp"

#include <sndfile.h>

#include <cerrno>
#include <cstdio>

#include "qrb_audio_common_lib/audio_log.hpp"

namespace qrb
{
namespace audio_common_lib
{

static uint8_t subformat_to_bits(int format)
{
  switch (format & SF_FORMAT_SUBMASK) {
    case SF_FORMAT_PCM_U8:
      return 8;
    case SF_FORMAT_PCM_16:
      return 16;
    case SF_FORMAT_PCM_24:
      return 24;
    case SF_FORMAT_PCM_32:
      return 32;
    default:
      return 0;
  }
}

static int bits_to_subformat(uint8_t bits)
{
  switch (bits) {
    case 8:
      return SF_FORMAT_PCM_U8;
    case 16:
      return SF_FORMAT_PCM_16;
    case 24:
      return SF_FORMAT_PCM_24;
    case 32:
      return SF_FORMAT_PCM_32;
    default:
      return 0;
  }
}

AudioFile::~AudioFile()
{
  close();
}

int AudioFile::open_read(const std::string & path, AudioFileFormat & format)
{
  close();

  SF_INFO info = {};
  auto file = sf_open(path.c_str(), SFM_READ, &info);
  if (file == nullptr) {
    LOGE("open %s failed, %s", path.c_str(), sf_strerror(nullptr));
    return -ENOENT;
  }
  file_ = file;

  // the raw data is read, it must be the little endian pcm data
  auto bits = subformat_to_bits(info.format);
  if ((bits == 0) || sf_command(file, SFC_RAW_DATA_NEEDS_ENDSWAP, nullptr, 0)) {
    LOGE("format 0x%x of %s is not supported", info.format, path.c_str());
    close();
    return -ENOTSUP;
  }

  if ((info.samplerate <= 0) || (info.channels <= 0) || (info.channels > UINT8_MAX) ||
      (info.frames <= 0)) {
    LOGE("%s has no audio data, sample_rate %d, channels %d", path.c_str(), info.samplerate,
        info.channels);
    close();
    return -EINVAL;
  }

  format.rate = static_cast<uint32_t>(info.samplerate);
  format.channels = static_cast<uint8_t>(info.channels);
  format.bits = bits;
  format.frames = info.frames;

  return 0;
}

int AudioFile::open_write(const std::string & path, const AudioFileFormat & format)
{
  close();

  auto subformat = bits_to_subformat(format.bits);
  if ((subformat == 0) || (format.rate == 0) || (format.channels == 0)) {
    LOGE("invalid format of %s, rate %u, channels %u, bits %u", path.c_str(), format.rate,
        format.channels, format.bits);
    return -EINVAL;
  }

  SF_INFO info = {};
  info.samplerate = static_cast<int>(format.rate);
  info.channels = format.channels;
  info.format = SF_FORMAT_WAV | subformat;

  auto file = sf_open(path.c_str(), SFM_WRITE, &info);
  if (file == nullptr) {
    LOGE("open %s failed, %s", path.c_str(), sf_strerror(nullptr));
    return -EIO;
  }
  file_ = file;

  // the raw little endian pcm data is written
  if (sf_command(file, SFC_RAW_DATA_NEEDS_ENDSWAP, nullptr, 0)) {
    LOGE("the raw data can't be written to %s", path.c_str());
    close();
    return -ENOTSUP;
  }

  return 0;
}

int64_t AudioFile::read(void * buf, size_t length)
{
  if (file_ == nullptr)
    return -EBADF;

  auto bytes = sf_read_raw(static_cast<SNDFILE *>(file_), buf, static_cast<sf_count_t>(length));
  return (bytes < 0) ? -EIO : bytes;
}

int AudioFile::write(const void * buf, size_t length)
{
  if (file_ == nullptr)
    return -EBADF;

  auto bytes = sf_write_raw(static_cast<SNDFILE *>(file_), buf, static_cast<sf_count_t>(length));
  return (bytes == static_cast<sf_count_t>(length)) ? 0 : -EIO;
}

int AudioFile::rewind()
{
  if (file_ == nullptr)
    return -EBADF;

  return (sf_seek(static_cast<SNDFILE *>(file_), 0, SEEK_SET) < 0) ? -EIO : 0;
}

void AudioFile::close()
{
  if (file_ != nullptr) {
    sf_close(static_cast<SNDFILE *>(file_));
    file_ = nullptr;
  }
}

}  // namespace audio_common_lib
}  // namespace qrb
