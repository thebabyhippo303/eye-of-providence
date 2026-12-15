# Copyright (c) 2026 The Nimbus Project.
# SPDX-License-Identifier: GPL-3.0-only
# Explicit release audit only. Normal configuration and compilation work without a GPU.
# Verify that both runtime adapter selection paths still reject software adapters.
if(NOT DEFINED NIMBUS_RENDERER_ROOT)
  get_filename_component(NIMBUS_RENDERER_ROOT "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
endif()
set(_nca_bad "")
file(READ "${NIMBUS_RENDERER_ROOT}/native/sagas/live_graphics.cpp" _nca_lg)
string(FIND "${_nca_lg}" "info.adapterType!=wgpu::AdapterType::CPU;}" _nca_at)
if(_nca_at EQUAL -1)
  list(APPEND _nca_bad "native/sagas/live_graphics.cpp: the CPU adapter refusal is missing")
endif()
file(READ "${NIMBUS_RENDERER_ROOT}/graphics/aurora/lib/webgpu/gpu.cpp" _nca_gpu)
string(FIND "${_nca_gpu}" "if (g_adapterInfo.adapterType == wgpu::AdapterType::CPU && backend != wgpu::BackendType::Null) {" _nca_at)
if(_nca_at EQUAL -1)
  list(APPEND _nca_bad "graphics/aurora/lib/webgpu/gpu.cpp: the CPU adapter refusal is missing")
endif()
if(_nca_bad)
  list(JOIN _nca_bad "\n  " _nca_msg)
  message(FATAL_ERROR "The release GPU policy check failed.\n  ${_nca_msg}")
endif()
message(STATUS "Both runtime hardware adapter checks are present")
