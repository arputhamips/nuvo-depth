cmake_minimum_required(VERSION 3.25)
project(nuvo_depth_quickstart LANGUAGES CXX)

find_package(nuvo_depth_client CONFIG REQUIRED)

add_executable(nuvo_depth_quickstart quickstart.cpp)
target_link_libraries(nuvo_depth_quickstart PRIVATE nuvo::client)
if(NOT MSVC)
  target_compile_options(nuvo_depth_quickstart PRIVATE -Wall -Wextra -Wpedantic)
endif()
