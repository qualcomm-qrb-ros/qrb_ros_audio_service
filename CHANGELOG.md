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

## 3.0.0 (2026-12-23)

### Breaking Changes

- The APIs of the audio manager and the common lib are changed, the stream is created with a per-stream listener, the device and the buffer settings, the global stream callback is removed. The applications built with 2.x must be rebuilt and updated.
- The header and the format fields are added to AudioData.
- The audio service doesn't open the audio device, its streams are routed through the lifecycle audio nodes, a playback stream is routed to an idle playback node whose auto_route is true, it's rejected when all of them are busy.
- The enable_latency_log parameter of the audio service is removed.
- The volume 0 of AudioRequest means the volume isn't set, the volume parameter of the playback node is used, it isn't changed to 80.

### Changes

- Make the audio manager and the pulse environment thread safe, add a timeout to the pulse context initialization.
- Add lifecycle nodes AudioCaptureNode and AudioPlaybackNode, one node for one audio channel.
- AudioPlaybackNode plays the audio data in its own format, the stream is reopened when the format is changed after the old data is played, and closed when it's idle. It drains the stream when no data is received for 2 frames, the short audio data which is less than buffer_ms is played as the WAV file played by the audio manager.
- AudioCaptureNode records in the format set by its parameters, they can be changed in the unconfigured state. The publisher is activated before the stream is started, the first audio frames aren't dropped.
- The record streams of the audio service use the dedicated capture node /rec/audio_capture, the service reconfigures it to the format of the record request when no record stream exists, a record request in another format is rejected while a record stream exists.
- Add the file streams to the audio manager, they play or record a WAV file without the audio device, the playback file stream sends the data in real time and sends EOS at the end, the audio service publishes the data to the playback node and writes the record data by write_stream, it doesn't depend on libsndfile.
- Load the audio service and the lifecycle audio nodes into one container with the intra process communication by audio_service.launch.py and audio_service.yaml.
- Contributors👉 Chengheng Tan