// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#ifndef QRB_AUDIO_COMMON_LIB__CORE__PIPEWIRE_PULSE_BACKEND_HPP_
#define QRB_AUDIO_COMMON_LIB__CORE__PIPEWIRE_PULSE_BACKEND_HPP_

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

#include "qrb_audio_common_lib/core/audio_capture_backend.hpp"
#include "qrb_audio_common_lib/core/capture_timestamp.hpp"

namespace qrb
{
namespace audio_common_lib
{
namespace core
{

// Capture adapter over the common wrapper selected by detect_audio_backend().
// Call detect_audio_backend() before configure(); the lifecycle base does so
// through AudioManager initialization. Reuses the selected PulseAudio or ALSA
// backend, including the lifecycle branch's device checks, gain and locking.
// The historical class name is retained for the processing-core API.
// Timestamps are CLOCK_MONOTONIC usec; the ROS node maps them to its clock.
class PipeWirePulseBackend : public IAudioCaptureBackend
{
public:
  ~PipeWirePulseBackend() override;

  Result configure(const AudioStreamConfig & config) override;
  Result start(FrameCallback callback) override;
  Result stop() override;
  AudioBackendStatus status() const override { return status_; }

  // Validates against the selected backend after audio_backend_prepare().
  static Result check_capture_device(const std::string & device);

private:
  AudioStreamConfig config_;
  FrameCallback callback_;
  uint32_t stream_handle_ = 0;
  std::atomic<AudioBackendStatus> status_{AudioBackendStatus::kUnconnected};
  uint64_t sequence_ = 0;
  // Only touched on the PulseAudio mainloop thread (data callback) after
  // start(); recreated by start() so each run gets a fresh timeline.
  std::unique_ptr<CaptureTimestamper> timestamper_;
  bool ts_debug_ = false;
};

}  // namespace core
}  // namespace audio_common_lib
}  // namespace qrb

#endif  // QRB_AUDIO_COMMON_LIB__CORE__PIPEWIRE_PULSE_BACKEND_HPP_
