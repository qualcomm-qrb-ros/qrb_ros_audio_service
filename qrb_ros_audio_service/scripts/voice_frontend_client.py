#!/usr/bin/env python3
# Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
# SPDX-License-Identifier: BSD-3-Clause-Clear
"""Minimal ASR-side consumer; lifecycle owns the microphone, this client subscribes."""
import argparse
import wave

import rclpy
from rclpy.node import Node
from qrb_ros_audio_service_msgs.msg import AudioData, AudioVadState


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--namespace', default='/mic')
    parser.add_argument('--save-wav')
    args, ros_args = parser.parse_known_args()
    rclpy.init(args=ros_args)
    node = Node('voice_frontend_client')
    output = None
    audio_format = None
    counters = {'pcm': 0, 'vad': 0, 'speech': 0, 'flagged': 0}

    def on_audio(msg):
        nonlocal output, audio_format
        counters['pcm'] += 1
        counters['flagged'] += bool(msg.flags)
        if args.save_wav:
            current = (msg.sample_rate, msg.channels, msg.sample_format)
            if audio_format is None:
                audio_format = current
                output = wave.open(args.save_wav, 'wb')
                output.setnchannels(msg.channels)
                output.setframerate(msg.sample_rate)
                output.setsampwidth({'U8': 1, 'S16LE': 2, 'S24_3LE': 3, 'S32LE': 4}[msg.sample_format])
            if current != audio_format:
                raise RuntimeError('capture format changed; restart client with a new WAV path')
            output.writeframes(bytes(msg.data))

    def on_vad(msg):
        counters['vad'] += 1
        counters['speech'] += msg.is_speech
        # Pair with AudioData by sequence (or identical header.stamp).

    namespace = args.namespace.rstrip('/')
    pcm = node.create_subscription(AudioData, namespace + '/audio', on_audio, 100)
    vad = node.create_subscription(AudioVadState, namespace + '/audio_vad', on_vad, 100)
    try:
        rclpy.spin(node)
    except KeyboardInterrupt:
        pass
    finally:
        if output:
            output.close()
        print(counters)
        node.destroy_subscription(pcm)
        node.destroy_subscription(vad)
        node.destroy_node()
        if rclpy.ok():
            rclpy.shutdown()


if __name__ == '__main__':
    main()
