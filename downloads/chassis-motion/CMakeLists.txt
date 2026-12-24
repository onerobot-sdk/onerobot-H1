cmake_minimum_required(VERSION 3.16)
project(h1_chassis_example LANGUAGES CXX)

find_package(ament_cmake REQUIRED)
find_package(rclcpp REQUIRED)
find_package(geometry_msgs REQUIRED)
find_package(rcl_interfaces REQUIRED)
find_package(std_srvs REQUIRED)

add_executable(h1_chassis chassis_motion.cpp)
target_compile_features(h1_chassis PRIVATE cxx_std_17)
ament_target_dependencies(h1_chassis rclcpp geometry_msgs rcl_interfaces std_srvs)
