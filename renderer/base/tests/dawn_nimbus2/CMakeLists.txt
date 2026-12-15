# Copyright (c) 2026 The Nimbus Project.
# SPDX-License-Identifier: GPL-3.0-only
# nimbus2 Dawn proof: the render state setters (AOT plan step 2). Standalone on purpose: it links the packaged Dawn only.
#   cmake -S . -B <build> -G Ninja -DCMAKE_BUILD_TYPE=Release -DDawn_DIR=<dawn package>/lib/cmake/Dawn && cmake --build <build>
#   <build>/dynamic_state_test vulkan|gl|gles
cmake_minimum_required(VERSION 3.20)
project(nimbus2_dawn_dynamic_state_test CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
find_package(Threads REQUIRED)
find_package(Dawn CONFIG REQUIRED)
add_executable(dynamic_state_test dynamic_state_test.cpp)
target_link_libraries(dynamic_state_test PRIVATE dawn::webgpu_dawn)
