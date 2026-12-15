# Copyright (c) 2026 The Nimbus Project.
# SPDX-License-Identifier: GPL-3.0-only
# Resolve Aurora's FetchContent dependencies from the local bootstrap installation.
# Explicit FETCHCONTENT_SOURCE_DIR_* overrides take precedence.
include_guard(GLOBAL)

option(NIMBUS_OFFLINE_DEPS "Use the vendored third_party/ copies for Aurora's FetchContent deps (no network)" ON)
if(NOT NIMBUS_OFFLINE_DEPS)
  message(STATUS "nimbus: offline deps disabled (NIMBUS_OFFLINE_DEPS=OFF); FetchContent may use the network")
  return()
endif()

# The parent project supplies this root.
set(_nimbus_tp "${NIMBUS_THIRD_PARTY_DIR}")

set(FETCHCONTENT_FULLY_DISCONNECTED ON)
set(FETCHCONTENT_QUIET ON)

set(_nimbus_offline_missing "")

# _nimbus_offline_dep(<FetchContent name, upper-cased> <dir under third_party/> <file that must exist in it>)
macro(_nimbus_offline_dep _name _dir _probe)
  if(DEFINED FETCHCONTENT_SOURCE_DIR_${_name})
    message(STATUS "nimbus: offline dep ${_name}: keeping FETCHCONTENT_SOURCE_DIR_${_name}=${FETCHCONTENT_SOURCE_DIR_${_name}}")
  elseif(EXISTS "${_nimbus_tp}/${_dir}/${_probe}")
    set(FETCHCONTENT_SOURCE_DIR_${_name} "${_nimbus_tp}/${_dir}")
  else()
    list(APPEND _nimbus_offline_missing "${_name} (${_nimbus_tp}/${_dir})")
  endif()
endmacro()

# Direct dependencies are pinned in dependencies.lock.json.
_nimbus_offline_dep(ABSEIL-CPP abseil-cpp-20240722.0                         CMakeLists.txt)
_nimbus_offline_dep(XXHASH     xxHash-0.8.3                                  cmake_unofficial/CMakeLists.txt)
_nimbus_offline_dep(FMT        fmt-12.1.0                                    CMakeLists.txt)
if(IS_DIRECTORY "${_nimbus_tp}/zlib-ng-2.3.3")
  _nimbus_offline_dep(ZLIB       zlib-ng-2.3.3                                 CMakeLists.txt) # GX
endif()
if(IS_DIRECTORY "${_nimbus_tp}/libpng-1.6.58")
  _nimbus_offline_dep(PNG        libpng-1.6.58                                 CMakeLists.txt) # GX
endif()
if(IS_DIRECTORY "${_nimbus_tp}/freetype-2.14.3")
  _nimbus_offline_dep(FREETYPE   freetype-2.14.3                               CMakeLists.txt) # GX
endif()
_nimbus_offline_dep(IMGUI      imgui-1.91.9b-docking                         imgui.cpp)      # GX
_nimbus_offline_dep(SQLITE3    sqlite-amalgamation-3510300                   sqlite3.c)      # GX
if(IS_DIRECTORY "${_nimbus_tp}/zstd-1.5.7")
  _nimbus_offline_dep(ZSTD       zstd-1.5.7                                    build/cmake/CMakeLists.txt) # GX + AURORA_CACHE_USE_ZSTD
endif()
_nimbus_offline_dep(TRACY      tracy-6789e7d6f9a65ec98926b602097a33a9676d2606 CMakeLists.txt)

# SDL3, provider=vendor (Linux without a system SDL3). FetchContent name "SDL". (The Windows-only sdl3_prebuilt
# package route is not vendored.)
_nimbus_offline_dep(SDL        SDL3-3.4.10                                   CMakeLists.txt)

# The bootstrap builds a patched static Dawn package from public sources.
if(CMAKE_SYSTEM_PROCESSOR)
  string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" _nimbus_arch)
else()
  string(TOLOWER "${CMAKE_HOST_SYSTEM_PROCESSOR}" _nimbus_arch)
endif()
if(_nimbus_arch MATCHES "^(amd64|x64)$")
  set(_nimbus_arch x86_64)
elseif(_nimbus_arch STREQUAL "arm64")
  set(_nimbus_arch aarch64)
endif()
# The renderer requires the dynamic render and blend state extensions.
# Only Linux x86-64 has a standalone bootstrap recipe.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND _nimbus_arch STREQUAL "x86_64")
  _nimbus_offline_dep(DAWN_PREBUILT dawn-prebuilt-v20260618.032059-nimbus2-linux-x86_64 lib/cmake/Dawn/DawnConfig.cmake)
  if(DEFINED AURORA_DAWN_VERSION AND NOT AURORA_DAWN_VERSION STREQUAL "v20260618.032059")
    message(WARNING "nimbus: AURORA_DAWN_VERSION=${AURORA_DAWN_VERSION} but the vendored Dawn prebuilt is v20260618.032059")
  endif()
elseif(WIN32 AND _nimbus_arch STREQUAL "x86_64")
  _nimbus_offline_dep(DAWN_PREBUILT dawn-prebuilt-v20260618.032059-nimbus2-windows-amd64 lib/cmake/Dawn/DawnConfig.cmake)
elseif(ANDROID AND _nimbus_arch STREQUAL "aarch64")
  _nimbus_offline_dep(DAWN_PREBUILT dawn-prebuilt-v20260618.032059-nimbus2-android-aarch64 lib/cmake/Dawn/DawnConfig.cmake)
else()
  list(APPEND _nimbus_offline_missing "DAWN_PREBUILT (no vendored nimbus2 Dawn for ${CMAKE_SYSTEM_NAME}-${_nimbus_arch})")
endif()

if(_nimbus_offline_missing)
  string(REPLACE ";" "\n  " _nimbus_offline_missing_text "${_nimbus_offline_missing}")
  message(WARNING "nimbus: offline deps missing from third_party/ (FetchContent is disconnected, so configure fails "
                  "if Aurora reaches one of these without a system package):\n  ${_nimbus_offline_missing_text}")
else()
  message(STATUS "nimbus: offline deps: all Aurora FetchContent deps point at ${_nimbus_tp}")
endif()

unset(_nimbus_offline_missing)
unset(_nimbus_offline_missing_text)
unset(_nimbus_arch)
unset(_nimbus_tp)
