cmake_minimum_required(VERSION 3.8)
project(qrb_ros_audio_service VERSION 2.0.4)

if(NOT CMAKE_CXX_STANDARD)
  set(CMAKE_CXX_STANDARD 17)
endif()

if(CMAKE_COMPILER_IS_GNUCXX OR CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  add_compile_options(-Wall -Wextra -Wpedantic)
endif()

# find dependencies
find_package(ament_cmake_auto REQUIRED)
ament_auto_find_build_dependencies()
find_package(PkgConfig REQUIRED)
pkg_check_modules(SNDFILE REQUIRED sndfile)

# add targets
ament_auto_add_library(${PROJECT_NAME} SHARED
  src/audio_service.cpp
  src/audio_node_base.cpp
  src/audio_capture_node.cpp
  src/audio_playback_node.cpp
)

rclcpp_components_register_nodes(${PROJECT_NAME}
  "qrb_ros::audio_service::AudioServer"
  "qrb_ros::audio_service::AudioCaptureNode"
  "qrb_ros::audio_service::AudioPlaybackNode"
)

target_include_directories(${PROJECT_NAME} PRIVATE ${SNDFILE_INCLUDE_DIRS})
target_link_libraries(${PROJECT_NAME} qrb_audio_manager qrb_audio_common_lib ${SNDFILE_LIBRARIES})

if(BUILD_TESTING)
  find_package(ament_lint_auto REQUIRED)
  # the following line skips the linter which checks for copyrights
  # comment the line when a copyright and license is added to all source files
  set(ament_cmake_copyright_FOUND TRUE)
  # the following line skips cpplint (only works in a git repo)
  # comment the line when this package is in a git repo and when
  # a copyright and license is added to all source files
  set(ament_cmake_cpplint_FOUND TRUE)
  ament_lint_auto_find_test_dependencies()
endif()

install(PROGRAMS scripts/voice_frontend_client.py DESTINATION lib/${PROJECT_NAME})

ament_auto_package(INSTALL_TO_SHARE launch config)
