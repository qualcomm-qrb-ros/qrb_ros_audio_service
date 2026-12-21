// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#ifndef QRB_AUDIO_COMMON_LIB__AUDIO_FILE_HPP_
#define QRB_AUDIO_COMMON_LIB__AUDIO_FILE_HPP_

#include <cstddef>
#include <cstdint>
#include <string>

namespace qrb
{
namespace audio_common_lib
{

// bits is 8 for unsigned 8 bit, 16/24/32 for the little endian signed integers,
// 24 bit is in 3 bytes. frames is only filled when a file is opened for reading
struct AudioFileFormat
{
  uint32_t rate = 0;
  uint8_t channels = 0;
  uint8_t bits = 0;
  int64_t frames = 0;
};

// read or write the raw little endian pcm data of an audio file, a written file is a wav file
class AudioFile
{
public:
  AudioFile() = default;
  ~AudioFile();
  AudioFile(const AudioFile &) = delete;
  AudioFile & operator=(const AudioFile &) = delete;

  // return 0 on success, the format of the file is filled
  int open_read(const std::string & path, AudioFileFormat & format);
  // return 0 on success, the file is created or truncated
  int open_write(const std::string & path, const AudioFileFormat & format);
  // return the read bytes, 0 at the end of the file, negative on error
  int64_t read(void * buf, size_t length);
  // return 0 when all the bytes are written
  int write(const void * buf, size_t length);
  // move to the first frame of the file
  int rewind();
  void close();
  bool is_open() const { return file_ != nullptr; }

private:
  void * file_ = nullptr;
};

}  // namespace audio_common_lib
}  // namespace qrb

#endif  // QRB_AUDIO_COMMON_LIB__AUDIO_FILE_HPP_
