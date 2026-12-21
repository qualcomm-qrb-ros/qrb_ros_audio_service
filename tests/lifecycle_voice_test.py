#!/usr/bin/env python3
# Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
# SPDX-License-Identifier: BSD-3-Clause-Clear
"""Hardware integration test; run in an isolated ROS_DOMAIN_ID with no audio nodes.

Starts/stops its own launch process. Uses the default microphone/speaker and writes
temporary WAV files. Requires this branch and the matching interface package.
"""
import os
import signal
import subprocess
import tempfile
import time
import wave
from pathlib import Path

import rclpy
from rclpy.node import Node
from rclpy.parameter import Parameter
from rcl_interfaces.srv import SetParameters
from lifecycle_msgs.srv import ChangeState
from qrb_ros_audio_service_msgs.msg import AudioData, AudioVadState, AudioStreamStatus
from qrb_ros_audio_service_msgs.srv import AudioRequest


def main():
    rclpy.init()
    node = Node('lifecycle_voice_test')
    pcm, vad, status, relay = [], [], [], []
    subscriptions = [
        node.create_subscription(AudioData, '/mic/audio', pcm.append, 1000),
        node.create_subscription(AudioVadState, '/mic/audio_vad', vad.append, 1000),
        node.create_subscription(AudioStreamStatus, '/mic/audio_stream_status', status.append, 100),
        node.create_subscription(AudioData, '/test_record', relay.append, 1000),
    ]

    def spin(seconds):
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            rclpy.spin_once(node, timeout_sec=0.02)

    def call(service_type, name, request):
        client = node.create_client(service_type, name)
        try:
            assert client.wait_for_service(timeout_sec=15), name
            future = client.call_async(request)
            rclpy.spin_until_future_complete(node, future, timeout_sec=20)
            assert future.done(), name + ' timed out'
            return future.result()
        finally:
            node.destroy_client(client)

    def transition(name, transition_id, expected=True):
        request = ChangeState.Request()
        request.transition.id = transition_id
        result = call(ChangeState, name + '/change_state', request)
        assert result.success == expected, (name, transition_id, result)

    def params(values, expected=True):
        request = SetParameters.Request()
        request.parameters = [Parameter(k, value=v).to_parameter_msg() for k, v in values.items()]
        result = call(SetParameters, '/mic/audio_capture/set_parameters', request)
        assert all(r.successful == expected for r in result.results), result

    def audio(command, handle=0, **kwargs):
        request = AudioRequest.Request(command=command, stream_handle=handle, **kwargs)
        request.audio_info.channels = 1
        request.audio_info.sample_rate = 16000
        request.audio_info.sample_format = 16
        return call(AudioRequest, '/audio_server', request)

    with tempfile.TemporaryDirectory(prefix='lifecycle-voice-') as temp:
        log_path = Path(temp) / 'launch.log'
        with log_path.open('w') as log:
            process = subprocess.Popen(
                ['ros2', 'launch', 'qrb_ros_audio_service', 'audio_service.launch.py', 'autostart:=false'],
                stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
            try:
                chain = os.environ.get('AUDIO_TEST_PROCESSORS', 'ns,vad').split(',')
                params({'processors': chain})
                for name in ['/mic/audio_capture', '/prompt/audio_playback', '/tts/audio_playback']:
                    transition(name, 1)
                    transition(name, 3)
                spin(5)
                assert len(pcm) > 50, ('no PCM', len(pcm))
                assert all(len(m.data) == 640 for m in pcm), {len(m.data) for m in pcm}
                assert all(m.sample_rate == 16000 and m.sample_format == 'S16LE' for m in pcm)
                paired = {m.sequence: m for m in vad}
                matches = [m for m in pcm if m.sequence in paired]
                assert len(matches) >= len(pcm) - 3, (len(pcm), len(vad), len(matches))
                assert all(m.header == paired[m.sequence].header for m in matches)
                stamps = [m.header.stamp.sec * 10**9 + m.header.stamp.nanosec for m in pcm]
                stamps = [stamp for stamp in stamps if stamp]
                assert len(stamps) > 20
                assert all(b >= a for a, b in zip(stamps, stamps[1:])), 'non-monotonic stamps'
                assert all(b.sequence == a.sequence + 1 for a, b in zip(pcm, pcm[1:]))
                processed = sum(not (m.flags & AudioData.FLAG_BYPASSED) for m in pcm[-100:])
                assert processed > 50, ('processing unexpectedly bypassed', processed)
                print('Initial capture:', len(pcm), 'chunks;', len(matches),
                      'PCM/VAD pairs;', processed, '/ 100 latest chunks processed')
                assert any(m.state == AudioStreamStatus.STATE_RUNNING for m in status)
                params({'sample_rate': 48000}, expected=False)
                assert audio('invalid').error_code == 'unknown_command'
                assert audio('start', 0xffffffff).error_code == 'invalid_handle'
                assert audio('create', type='record', pub_pcm=True, device='override').error_code == 'invalid_config'

                for timestamp in [False, True]:
                    out = str(Path(temp) / f'record-{timestamp}.wav')
                    result = audio('create', type='record', source=out, pub_pcm=True,
                                   topic_name='/test_record', need_timestamp=timestamp)
                    assert result.success, result
                    assert audio('start', result.stream_handle).success
                    relay.clear()
                    spin(1)
                    assert len(relay) > 10
                    assert all(bool(m.header.stamp.sec or m.header.stamp.nanosec) == timestamp for m in relay)
                    assert audio('stop', result.stream_handle).success
                    assert audio('release', result.stream_handle).success
                    with wave.open(out) as wav:
                        assert wav.getframerate() == 16000 and wav.getnchannels() == 1
                        assert wav.getnframes() > 1000
                silent = str(Path(temp) / 'silence.wav')
                with wave.open(silent, 'wb') as wav:
                    wav.setnchannels(1)
                    wav.setsampwidth(2)
                    wav.setframerate(16000)
                    wav.writeframes(bytes(16000))
                assert audio('play', type='playback', source=silent).success
                spin(1)

                for _ in range(10):
                    transition('/mic/audio_capture', 4)
                    spin(.15)  # drain already-delivered DDS samples
                    before = len(pcm)
                    spin(.2)
                    assert len(pcm) == before, 'PCM while inactive'
                    last_sequence = pcm[-1].sequence
                    transition('/mic/audio_capture', 3)
                    spin(.4)
                    assert len(pcm) > before
                    assert pcm[before].sequence > last_sequence
                transition('/mic/audio_capture', 4)
                transition('/mic/audio_capture', 2)
                params({'sample_rate': 48000, 'sample_format': 'S24_3LE'})
                transition('/mic/audio_capture', 1)
                transition('/mic/audio_capture', 3)
                spin(.2)
                pcm.clear()
                spin(1)
                assert len(pcm) > 10
                assert all(m.sample_rate == 48000 and m.sample_format == 'S24_3LE' for m in pcm)
                assert all(m.flags & AudioData.FLAG_BYPASSED for m in pcm)
                transition('/mic/audio_capture', 4)
                transition('/mic/audio_capture', 2)
                params({'fragment_ms': -1})
                transition('/mic/audio_capture', 1, expected=False)
                print('PASS: PCM/VAD/header/sequence/status, service timestamps/errors/WAV/playback, '
                      '10 lifecycle cycles, active parameter guard, 48k S24 bypass, invalid config')
            finally:
                os.killpg(process.pid, signal.SIGINT)
                try:
                    process.wait(timeout=12)
                except subprocess.TimeoutExpired:
                    os.killpg(process.pid, signal.SIGKILL)
                    process.wait()
                print(log_path.read_text()[-5000:])
    for subscription in subscriptions:
        node.destroy_subscription(subscription)
    node.destroy_node()
    rclpy.shutdown()


if __name__ == '__main__':
    main()
