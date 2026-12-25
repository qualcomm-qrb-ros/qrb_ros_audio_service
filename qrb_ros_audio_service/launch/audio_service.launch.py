# Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
# SPDX-License-Identifier: BSD-3-Clause-Clear

from launch import LaunchDescription
from launch.actions import DeclareLaunchArgument, OpaqueFunction
from launch.substitutions import LaunchConfiguration, PathJoinSubstitution
from launch_ros.actions import ComposableNodeContainer
from launch_ros.descriptions import ComposableNode
from launch_ros.substitutions import FindPackageShare
import yaml

# the plugin is selected by the node name, the channels are distinguished by the namespace
PLUGINS = {
    'audio_capture': 'qrb_ros::audio_service::AudioCaptureNode',
    'audio_playback': 'qrb_ros::audio_service::AudioPlaybackNode',
    'audio_service': 'qrb_ros::audio_service::AudioServer',
}

# the lifecycle nodes, the audio service isn't a lifecycle node
LIFECYCLE_NODES = ('audio_capture', 'audio_playback')


def make_nodes(context):
    params_file = LaunchConfiguration('params_file').perform(context)
    autostart = LaunchConfiguration('autostart').perform(context).lower() == 'true'
    with open(params_file) as f:
        configs = yaml.safe_load(f) or {}

    # the playback nodes with auto_route true, in the order of the yaml, the audio service routes
    # its playback streams to them
    playback_nodes = []
    for key, body in configs.items():
        params = (body or {}).get('ros__parameters', {})
        if key.strip('/').rsplit('/', 1)[-1] == 'audio_playback' and params.get('auto_route'):
            playback_nodes.append('/' + key.strip('/'))

    nodes = []
    for key, body in configs.items():
        # the key is the full name of the node: /<namespace>/<name> or /<name>
        names = key.strip('/').rsplit('/', 1)
        namespace, name = ('', names[0]) if len(names) == 1 else names
        if name not in PLUGINS:
            raise RuntimeError('invalid node %s in %s, the node name must be %s' % (
                key, params_file, '|'.join(PLUGINS)))
        parameters = [(body or {}).get('ros__parameters', {})]
        if name == 'audio_service':
            if 'playback_nodes' in parameters[0]:
                raise RuntimeError('don\'t set playback_nodes of %s in %s, set auto_route of the '
                                   'playback nodes' % (key, params_file))
            # an empty list has no parameter type, the default of the service is empty
            if playback_nodes:
                parameters.append({'playback_nodes': playback_nodes})
        # the node level autostart is used, the autostart of ComposableLifecycleNode in jazzy
        # joins the namespace and the node name without '/', the transitions can't find the node
        if name in LIFECYCLE_NODES:
            parameters.append({'autostart': autostart})
        nodes.append(ComposableNode(
            package='qrb_ros_audio_service',
            plugin=PLUGINS[name],
            name=name,
            namespace=namespace,
            parameters=parameters,
            # the PCM data isn't serialized between the nodes in the container
            extra_arguments=[{'use_intra_process_comms': True}],
        ))

    return [ComposableNodeContainer(
        output='screen',
        name='component_audio_service_container',
        namespace='',
        package='rclcpp_components',
        executable='component_container_mt',
        composable_node_descriptions=nodes,
    )]


def generate_launch_description():
    return LaunchDescription([
        DeclareLaunchArgument(
            'params_file',
            default_value=PathJoinSubstitution(
                [FindPackageShare('qrb_ros_audio_service'), 'config', 'audio_service.yaml']),
            description='yaml file of the audio nodes, the key is the full name of a node'),
        DeclareLaunchArgument(
            'autostart',
            default_value='true',
            description='configure and activate the capture and playback nodes after they are '
                        'loaded, the audio service uses the active nodes'),
        OpaqueFunction(function=make_nodes),
    ])
