// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#ifndef QRB_ROS_AUDIO_SERVICE__SAMPLE_FORMAT_HPP_
#define QRB_ROS_AUDIO_SERVICE__SAMPLE_FORMAT_HPP_

// clang-format off
#include <cstdint>
#include <string>

#include "qrb_ros_audio_service_msgs/msg/audio_data.hpp"
// clang-format on

namespace qrb_ros
{
namespace audio_service
{

// get the bits of a sample, the audio backends use the bits to select the format:
// 8 is U8, 16/24/32 are the little endian signed integers, 24 bit is in 3 bytes.
// 0 means the sample format isn't supported
inline uint8_t get_sample_bits(const std::string & sample_format)
{
  using AudioData = qrb_ros_audio_service_msgs::msg::AudioData;

  if (sample_format == AudioData::U8)
    return 8;
  if (sample_format == AudioData::S16LE)
    return 16;
  if (sample_format == AudioData::S24_3LE)
    return 24;
  if (sample_format == AudioData::S32LE)
    return 32;

  return 0;
}

#define AUDIO_MAX_SAMPLE_RATE 384000
#define AUDIO_MAX_CHANNELS 32

// check the format of a stream or an AudioData
inline bool is_valid_format(int64_t sample_rate,
    int64_t channels,
    const std::string & sample_format)
{
  return (sample_rate > 0) && (sample_rate <= AUDIO_MAX_SAMPLE_RATE) && (channels > 0) &&
         (channels <= AUDIO_MAX_CHANNELS) && (get_sample_bits(sample_format) != 0);
}

}  // namespace audio_service
}  // namespace qrb_ros

#endif  // QRB_ROS_AUDIO_SERVICE__SAMPLE_FORMAT_HPP_
