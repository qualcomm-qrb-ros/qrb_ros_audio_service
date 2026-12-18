# Changelog for package qrb_ros_audio_service

## 0.0.1 (2025-04-3)

- Initial version based on ROS2 Jazzy
- Contributors👉 Ronghui Zhu

## 1.0.0 (2025-8-28)

- Fix repeat not work on pipewire-pulse.
- Close file descriptors on stream close.
- Contributors👉 Ronghui Zhu

## 1.0.1 (2025-10-9)

- Fix ci compile error.
- Contributors👉 Ronghui Zhu

## 1.0.2 (2025-10-22)

- Fix 7.1 channel playback failure.
- Contributors👉 Ronghui Zhu

## 1.0.3 (2025-11-28)

- Update "Build from Source"
- Contributors👉 Yuchao Pan

## 1.0.4 (2026-6-10)

- Add log to print latency.
- Set pulseaudio record stream fragsize to 20 ms.
- Contributors👉 Ronghui Zhu

## 2.0.0 (2026-8-14)

- Merge qrb_ros_audio_common into qrb_ros_audio_service.
- Add alsa backend support.
- Contributors👉 Ronghui Zhu

## 2.0.1 (2026-8-27)

- Eliminate dangling pointer risk and improve capture latency measurement.
- Unify ALSA and PulseAudio backend capture period duration and increase it from 20ms to 80ms to reduce CPU overhead.
- Contributors👉 Ronghui Zhu

## 2.0.2 (2026-11-12)

- Add awe device into ALSA device list.
- Contributors👉 Ronghui Zhu

## 2.0.3 (2026-11-12)

- Fix clang-format brace initialization spacing.
- Contributors👉 Ronghui Zhu

## 2.0.4 (2026-12-18)

- Make the audio manager and the pulse environment thread safe, add a timeout to the pulse context initialization.
- Add per-stream listener, device, fragment, buffer and gain settings to the audio manager and the common lib.
- Add lifecycle nodes AudioCaptureNode and AudioPlaybackNode, one node for one audio channel.
- Add the header and the format to AudioData, the lifecycle nodes stream AudioData.
- Route the playback and record streams of the audio service through the lifecycle audio nodes, the audio service doesn't open the audio device.
- Load the audio service and the lifecycle audio nodes into one container with the intra process communication by audio_service.launch.py and audio_service.yaml.
- Remove the enable_latency_log parameter of the audio service.
- Contributors👉 Chengheng Tan