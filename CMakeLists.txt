cmake_minimum_required(VERSION 3.21)
project(TsEditSender VERSION 0.1.0 LANGUAGES C CXX DESCRIPTION "Editor and RTP/UDP sender for MPEG transport streams")

option(TSE_BUILD_APP "Build the Qt program (off: only the library and tstool)" ON)
option(TSE_BUILD_TESTS "Build the tests" ON)
option(TSE_WITH_FFMPEG "Show pictures of the key frames in the editor when FFmpeg is available" ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
list(PREPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")
include(GNUInstallDirs)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}/bin")

if(MSVC)
  add_compile_options(/W4 /utf-8 /permissive- /Zc:__cplusplus /MP)
  add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
else()
  add_compile_options(-Wall -Wextra)
endif()

find_package(Threads REQUIRED)

add_subdirectory(core)
add_subdirectory(tools)
if(TSE_BUILD_APP AND EXISTS "${PROJECT_SOURCE_DIR}/app/CMakeLists.txt")
  add_subdirectory(app)
endif()
if(TSE_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()
