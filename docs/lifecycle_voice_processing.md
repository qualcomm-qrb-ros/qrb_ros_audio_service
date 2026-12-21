# Voice processing on lifecycle capture channels

This ports the capture core and NS/VAD/AEC features from
[dustyheart/qrb_ros_audio_service#1](https://github.com/dustyheart/qrb_ros_audio_service/pull/1)
onto the lifecycle nodes in
[qrb_ros_audio_service#68](https://github.com/qualcomm-qrb-ros/qrb_ros_audio_service/pull/68).
Build against the companion `qrb_ros_audio_service_msgs` 3.0.0 changes, which
retain the header and PCM format fields from interfaces PR #83.

## Ownership and configuration

Each `AudioCaptureNode` owns one capture backend and one bounded processing
worker. `configure` validates the channel parameters and processor configuration;
`activate` opens the microphone, optional echo reference, and starts processing;
`deactivate` stops publishing, closes the devices and joins the worker;
`cleanup` releases publishers. Re-activation builds a fresh pipeline and reference
buffer. Playback remains in the separate lifecycle playback nodes.

The Pulse mainloop only enqueues capture chunks. The worker reframes into 10 ms
blocks for WebRTC and reconstructs the original chunk sizes before publication.
A processor that cannot handle the format is bypassed; PCM continues with
`FLAG_BYPASSED`. Queue overflow marks `FLAG_DROPPED` on the next accepted chunk.

Set configuration parameters while **unconfigured**, then configure/activate:

```bash
ros2 lifecycle set /mic/audio_capture deactivate
ros2 lifecycle set /mic/audio_capture cleanup
ros2 param set /mic/audio_capture processors '[ns, vad]'
ros2 param set /mic/audio_capture sample_rate 16000
ros2 param set /mic/audio_capture sample_format S16LE
ros2 lifecycle set /mic/audio_capture configure
ros2 lifecycle set /mic/audio_capture activate
```

| Parameter | Default | Meaning |
|---|---|---|
| `device` | empty | Capture source, inherited from lifecycle base |
| `sample_rate`, `channels`, `sample_format` | 16000, 1, S16LE | PCM format; U8/S16LE/S24_3LE/S32LE |
| `fragment_ms` | 20 | Published chunk duration, 1–1000 ms |
| `capture_gain` | 8.0 | Existing backend capture gain |
| `processors` | `[]` | Ordered chain; `aec`, `ns`, `vad` or raw with empty list |
| `ns_level` | moderate | low/moderate/high/very_high |
| `vad_likelihood` | very_low | very_low/low/moderate/high |
| `vad_hangover_ms` | 300 | 0–2000 ms |
| `aec_reference_device` | @DEFAULT_MONITOR@ | Speaker sink monitor |
| `aec_reference_lead_ms` | 5 | 0–100 ms |
| `aec_reference_resync_ms` | 40 | 0–1000 ms; 0 disables drift resync |

Processor specs may override defaults, e.g. `ns:level=high`. AEC must precede NS
and VAD. Adjacent AEC+NS share one APM. Echo-reference failure does not stop PCM:
AEC is bypassed until usable reference data returns. The reference uses unity
capture gain independently of the microphone gain. `publish_raw` remains reserved
and is rejected when true; an empty processing chain selects raw capture.

## Topics and timestamps

For `/mic/audio_capture`:

- `/mic/audio`: `AudioData`, with PCM format, header, sequence and flags.
- `/mic/audio_vad`: `AudioVadState`, one decision per PCM chunk when VAD is
  configured. Header and sequence match the PCM message. Unsupported-format VAD
  produces `is_speech=false`; inspect the PCM bypass flag before using it.
- `/mic/audio_stream_status`: reliable `AudioStreamStatus`, including starting,
  running, inactive, a 1 Hz heartbeat, five-second no-data timeout/recovery,
  backend failure, queue loss and processor failure/bypass events.

Lifecycle topics use `stream_handle=0`; the namespace identifies the channel.
The published sequence starts at zero on configure and survives deactivate/activate.
Status counters reset on activate. `dropped_frames` counts known queue loss;
backend timing discontinuities carry a flag but do not invent a lost-frame count.

Capture timestamps use the original sliding-fit estimator, Pulse latency metadata,
and processing-delay compensation. A fixed monotonic/ROS clock pair is sampled
per activation, avoiding per-message mapping jitter. A stamp can be zero until
the backend has valid timing information. With simulated ROS time the mapping
advances at real audio-clock speed from that sampled time; it does not track a
paused or jumping simulation clock. ALSA uses read completion and PCM delay as
timing inputs; the hardware validation below used PipeWire/PulseAudio.

The existing `audio_server` service still routes record/playback requests through
the lifecycle nodes. Record relays opt into timestamps with `need_timestamp`, and
maintain their own handle and sequence from create through stop/start. Device and
fragment overrides in `AudioRequest` are rejected with `invalid_config`: these
belong to the shared lifecycle node's parameters. VAD/status are consumed directly
from the lifecycle channel topics. The service returns structured errors for
unknown commands, invalid handles/configuration and failed operations; unclassified
create/play failures use `internal_error` with details in the server log.

The message layouts are **not wire compatible** with earlier packages. Rebuild
the server and every client against the same 3.0.0 interfaces.

## Build and example

The delivery default uses Ubuntu's `libwebrtc-audio-processing-dev` (0.3.1) for
NS/VAD. `-DQRB_AUDIO_ENABLE_WEBRTC=OFF` builds the raw capture path without WebRTC.
AEC3 is an explicit opt-in: build with `-DQRB_AUDIO_WEBRTC_IMPL=v1` and
`-DQRB_AUDIO_WEBRTC1_PREFIX=<webrtc-1.x-install-prefix>`. The optional
`webrtc_audio_processing_vendor` package is excluded by `COLCON_IGNORE`, as in the
source feature branch. Only one WebRTC implementation is linked into a build.

```bash
colcon build --packages-up-to qrb_ros_audio_service --cmake-args -DBUILD_TESTING=ON
source install/setup.bash
ros2 launch qrb_ros_audio_service voice_frontend.launch.py
# Separate terminal with the same overlay:
ros2 run qrb_ros_audio_service voice_frontend_client.py --save-wav /tmp/voice.wav
```

The example enables `[ns, vad]`. Supply a modified `params_file` to change the
format, device, or chain; use `[aec, ns, vad]` only in a 1.x build. The client is
a subscriber: stopping it leaves the lifecycle channel running for other clients.

## Validation

Run the offline core tests and the explicit hardware integration test:

```bash
ctest --test-dir build/qrb_audio_common_lib --output-on-failure
ROS_DOMAIN_ID=91 python3 src/qrb_ros_audio_service/tests/lifecycle_voice_test.py
# For a 1.x build:
AUDIO_TEST_PROCESSORS=aec,ns,vad ROS_DOMAIN_ID=91 \
  python3 src/qrb_ros_audio_service/tests/lifecycle_voice_test.py
```

The hardware script starts its own launch process, exercises microphone capture
and silent playback, uses temporary WAV files, and stops its own process group.
Use an unused ROS domain. It checks PCM/VAD pairing, timestamps and sequences,
service recording/playback/errors, inactive publication suppression, ten lifecycle
cycles, active parameter rejection, 48 kHz S24 processor bypass and invalid config.

This port was built and tested on Ubuntu 24.04 / ROS 2 Jazzy / aarch64 with
PipeWire: system WebRTC core tests 9/9 and WebRTC 1.3 core tests 10/10, plus the
lifecycle integration script with both chains. These are fresh port checks;
the original PR's acoustic measurements and long-duration tests are not claimed
as validation of this branch. Acoustic AEC quality, physical device removal and
long-duration multi-channel operation still need dedicated hardware validation.
