# Copyright (c) 2026 The Nimbus Project.
# SPDX-License-Identifier: GPL-3.0-only
cmake_minimum_required(VERSION 3.25)
project(nimbus LANGUAGES C CXX)

# Keep the platform compiler's protection defaults. Disabling these is an explicit opt-out.
option(NIMBUS_HARDENING "Keep the toolchain's hardening defaults" ON)
option(EOP_NIMBUS_PROFILES "Enable the optional Nimbus startup registry and pipeline locks" OFF)
if(NOT NIMBUS_HARDENING AND NOT MSVC)
  include(CheckCCompilerFlag)
  foreach(flag -fno-stack-protector -fno-stack-clash-protection)
    string(MAKE_C_IDENTIFIER "NIMBUS_HAS${flag}" var)
    check_c_compiler_flag(${flag} ${var})
    if(${var})
      add_compile_options(${flag})
    endif()
  endforeach()
  if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|amd64|i.86")
    check_c_compiler_flag(-fcf-protection=none NIMBUS_HAS_CF_NONE)
    if(NIMBUS_HAS_CF_NONE)
      add_compile_options(-fcf-protection=none)
    endif()
  endif()
  add_compile_options(-U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0)
endif()
# Release builds (2026-10-27): ThinLTO, PGO and BOLT-ready relocations, with clang (-DCMAKE_C_COMPILER=clang-20
# -DCMAKE_CXX_COMPILER=clang++-20). NIMBUS_PGO: gen (instrumented), csgen (context-sensitive round on NIMBUS_PGO_PROFILE),
# use (optimized with NIMBUS_PGO_PROFILE). No -march here: the renderer stays baseline x86-64 (its AVX2 code is only in
# libraries that check the CPU first), so it runs on CPUs without AVX2.
set(NIMBUS_PGO "" CACHE STRING "PGO phase: gen, csgen or use (empty: none)")
set(NIMBUS_PGO_PROFILE "" CACHE FILEPATH "merged .profdata for NIMBUS_PGO csgen / use")
option(NIMBUS_THINLTO "ThinLTO (clang + lld)" OFF)
option(NIMBUS_EMIT_RELOCS "Keep relocations in the linked libraries (BOLT)" OFF)
if(NIMBUS_THINLTO)
  add_compile_options($<$<COMPILE_LANGUAGE:C,CXX>:-flto=thin>)
  add_link_options(-flto=thin -fuse-ld=lld)
endif()
if(NIMBUS_PGO STREQUAL "gen")
  add_compile_options($<$<COMPILE_LANGUAGE:C,CXX>:-fprofile-generate>)
  add_link_options(-fprofile-generate)
elseif(NIMBUS_PGO STREQUAL "csgen")
  add_compile_options($<$<COMPILE_LANGUAGE:C,CXX>:-fprofile-use=${NIMBUS_PGO_PROFILE}> $<$<COMPILE_LANGUAGE:C,CXX>:-fcs-profile-generate>)
  add_link_options(-fprofile-use=${NIMBUS_PGO_PROFILE} -fcs-profile-generate)
elseif(NIMBUS_PGO STREQUAL "use")
  add_compile_options($<$<COMPILE_LANGUAGE:C,CXX>:-fprofile-use=${NIMBUS_PGO_PROFILE}>)
  add_link_options(-fprofile-use=${NIMBUS_PGO_PROFILE})
elseif(NIMBUS_PGO)
  message(FATAL_ERROR "NIMBUS_PGO must be gen, csgen or use")
endif()
if(NIMBUS_EMIT_RELOCS)
  add_link_options(LINKER:--emit-relocs)
endif()
# 2.2 NOPROF (capture and GPU / CPU profiling disabled in final release consumer builds): the final-release define
# reaches EVERY renderer target (aurora, frontend, gxcore, gecore, gscore, native/sagas and what they build), not only sagas_live_graphics, so each
# capture / profiling path and dev switch is compiled out of a final renderer (include/nimbus/dev_env.hpp: NIMBUS_DEVENV is NULL; #ifndef
# NIMBUS_FINAL_RELEASE around the always-on timers and stats lines). Set ON only by the release chain (build_renderer22.sh, build_win_renderer22.sh,
# build_android22.sh); dev and test builds (OFF, the default) keep every facility. native/sagas/CMakeLists.txt declares the same option (one cache entry).
option(NIMBUS_FINAL_RELEASE "Final release renderer: no build identity lines in the performance overlay; no capture / profiling paths" OFF)
if(NIMBUS_FINAL_RELEASE)
  add_compile_definitions(NIMBUS_FINAL_RELEASE=1)
endif()
# Renderer components.
option(NIMBUS_ENABLE_AURORA "Build the Aurora SDK layer and its WebGPU renderer (Dawn, SDL3)" ON)
option(NIMBUS_ENABLE_AURORA_RECOMP "Build the recompiled-GX packet/sink layer: C core, retail GX front end, GX core" ON)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
include(CTest)  # BUILD_TESTING, enable_testing()
# The optional release checks read the sample records and the runtime GPU policy.
# Neither is a prerequisite of the library or the default build.
find_package(Python3 COMPONENTS Interpreter REQUIRED)
add_custom_target(nimbus_precompile_gate
  COMMAND "${Python3_EXECUTABLE}" -IB "${CMAKE_CURRENT_SOURCE_DIR}/tests/precompile_gate/verify_precompile.py" "${CMAKE_CURRENT_SOURCE_DIR}"
  COMMENT "Checking the optional Nimbus profile records"
  VERBATIM)
add_custom_target(nimbus_no_cpu_adapter
  COMMAND "${CMAKE_COMMAND}" "-DNIMBUS_RENDERER_ROOT=${CMAKE_CURRENT_SOURCE_DIR}" -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/NoCpuAdapter.cmake"
  COMMENT "Checking the hardware adapter policy for releases"
  VERBATIM)
add_custom_target(eop_release_checks DEPENDS nimbus_precompile_gate nimbus_no_cpu_adapter)

# 2.0 GS stutter regression gate, level a2: every pipeline-creation call goes through the counter.
if(BUILD_TESTING)
  find_package(Python3 COMPONENTS Interpreter)
  if(Python3_Interpreter_FOUND)
    add_test(NAME stutter_gate_pipeline_sites COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/stutter_gate/pipeline_sites.py ${CMAKE_CURRENT_SOURCE_DIR})
  endif()
  # 2.0 TOUCH touch input gate: every game's touch stick / D-pad / buttons -> the pad the host receives, incl. the PSP host's
  # menu step; record nimbus.touchgate.v1 (tests/touch_gate/touch_gate.cpp). Needs only g++ and the vendored ImGui / SDL3 headers.
  find_program(NIMBUS_BASH bash)
  if(NIMBUS_BASH)
    add_test(NAME touch_input_gate COMMAND ${NIMBUS_BASH} ${CMAKE_CURRENT_SOURCE_DIR}/tests/touch_gate/run_touch_gate.sh ${CMAKE_CURRENT_BINARY_DIR}/touchgate.json)
    # 2.0 GS: the Android touch layer against the pinned shipped 1.9 header (platform/android/tests/ref/android_touch.1.9.hpp,
    # sha256 checked by the script): every pre-existing profile's layout, hit tests and play-time vertex stream unchanged.
    add_test(NAME netplay_privacy COMMAND ${NIMBUS_BASH} ${CMAKE_CURRENT_SOURCE_DIR}/tests/netplay_privacy/run_mask_test.sh)   # 2.0 GS: no address on the Network page
    # AOT: after nimbus::pipes::lock every pipeline / shader-module creation aborts before it starts.
    add_test(NAME aot_lock_abort COMMAND ${NIMBUS_BASH} ${CMAKE_CURRENT_SOURCE_DIR}/tests/precompile_gate/run_lock_test.sh ${CMAKE_CURRENT_BINARY_DIR}/aot-lock-test)
    if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/../../platform/android/tests/run_android_touch_diff.sh)
      add_test(NAME android_touch_diff COMMAND ${NIMBUS_BASH} ${CMAKE_CURRENT_SOURCE_DIR}/../../platform/android/tests/run_android_touch_diff.sh)
    endif()
  endif()
endif()

# Use the dependency root selected by the parent project.
get_filename_component(_nimbus_tool_root "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(NIMBUS_THIRD_PARTY_DIR "${_nimbus_tool_root}/third_party/renderer" CACHE PATH "Vendored third-party sources")
if(NOT DEFINED FETCHCONTENT_SOURCE_DIR_XXHASH AND EXISTS "${NIMBUS_THIRD_PARTY_DIR}/xxHash-0.8.3/cmake_unofficial")
  set(FETCHCONTENT_SOURCE_DIR_XXHASH "${NIMBUS_THIRD_PARTY_DIR}/xxHash-0.8.3")
endif()
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/nimbus_offline_deps.cmake")
if(EOP_NIMBUS_PROFILES)
  if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/profiles/nimbus_profiles.hpp")
    message(FATAL_ERROR "EOP_NIMBUS_PROFILES requires profiles/nimbus_profiles.hpp. Leave this option OFF to use the standalone renderer.")
  endif()
  # AOT first launch: the boot-set fingerprint of this build (every console's key fingerprint + the Dawn library) as a generated header.
  # The renderer writes it into the first-open marker and compares it, so another renderer or Dawn build runs the first-open pass again.
  set(NIMBUS_GENERATED_DIR ${CMAKE_CURRENT_BINARY_DIR}/nimbus-generated)
  set(_nimbus_fp_dawn)
  if(FETCHCONTENT_SOURCE_DIR_DAWN_PREBUILT)
    set(_nimbus_fp_dawn --dawn-dir ${FETCHCONTENT_SOURCE_DIR_DAWN_PREBUILT})
  endif()
  add_custom_target(nimbus_boot_fingerprint
    COMMAND "${Python3_EXECUTABLE}" -IB ${CMAKE_CURRENT_SOURCE_DIR}/tests/precompile_gate/verify_precompile.py ${CMAKE_CURRENT_SOURCE_DIR} --emit-header ${NIMBUS_GENERATED_DIR}/nimbus_boot_fingerprint.h ${_nimbus_fp_dawn}
    BYPRODUCTS ${NIMBUS_GENERATED_DIR}/nimbus_boot_fingerprint.h
    COMMENT "AOT first launch: boot-set fingerprint header"
    VERBATIM)
endif()
if(NOT DEFINED AURORA_DAWN_PROVIDER)
  set(AURORA_DAWN_PROVIDER package CACHE STRING "How Aurora gets Dawn (the vendored prebuilt: package)")
endif()

# The clean tree's src/ (ours): the ngx decoders and helpers base/ builds on (texture decode, DVD queue, YUYV decode,
# guest RAM). Subdirectories read the same cache entry.
set(NIMBUS_CLEAN_SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../src" CACHE PATH "The clean tree's src/ directory")

if(NIMBUS_ENABLE_AURORA_RECOMP)
  # C core: the recompiled GX state machine and trace (gx_recomp), guest address resolution (guest_memory) and the
  # YUYV codecs, all C11, headers under include/nimbus (alias of include/nimbus).
  add_library(nimbus STATIC
    src/gx_recomp.c
    src/guest_memory.c
    src/yuyv_encode.c
  )
  add_library(Nimbus::core ALIAS nimbus)
  if(BUILD_TESTING)
    add_executable(nimbus_bp_address_tests src/bp_address_tests.c)
    target_link_libraries(nimbus_bp_address_tests PRIVATE Nimbus::core)
    target_compile_options(nimbus_bp_address_tests PRIVATE -UNDEBUG)
    add_test(NAME nimbus_bp_address_tests COMMAND nimbus_bp_address_tests)
  endif()
  target_include_directories(nimbus PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
  # CPUState / u8..u64 come from the nimbus-cpu headers when the C core uses them (NIMBUS_CPU_INCLUDE_DIR overrides).
  set(NIMBUS_CPU_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../runtime/nimbus-cpu-r2/include" CACHE PATH "nimbus-cpu headers")
  if(EXISTS "${NIMBUS_CPU_INCLUDE_DIR}")
    target_include_directories(nimbus PUBLIC $<BUILD_INTERFACE:${NIMBUS_CPU_INCLUDE_DIR}>)
  endif()

  add_subdirectory(graphics/frontend)
  # The consuming sink, the GX front end and replay call the C core (nimbus_gx_recomp_*, nimbus_guest_address_resolver_*);
  # everything below them reaches it through the sink.
  target_link_libraries(nimbus_aurora_render_sink PUBLIC Nimbus::core)
  add_subdirectory(graphics/gxcore)
endif()

if(NIMBUS_ENABLE_AURORA)
  add_subdirectory(graphics/aurora)
  # Nimbus::aurora: every Aurora SDK library this configuration builds (aurora::gx is linked on its own by users).
  add_library(nimbus_aurora INTERFACE)
  add_library(Nimbus::aurora ALIAS nimbus_aurora)
  foreach(part core vi pad)
    if(TARGET aurora::${part})
      target_link_libraries(nimbus_aurora INTERFACE aurora::${part})
    endif()
  endforeach()
endif()

# PSP GE renderer path : graphics/gecore + its replay tool and tests, and the
# psp_graphics glue in sagas_live_graphics. Required: the renderer gate in native/sagas fails a build without it.
option(NIMBUS_ENABLE_PSP_GE "Build the PSP GE renderer path (graphics/gecore, psp_graphics glue, gecore tools/tests)" ON)
if(NIMBUS_ENABLE_PSP_GE)
  add_subdirectory(graphics/gecore)
endif()

# PS2 GS renderer path (lane GS, Nimbus 1.8): graphics/gscore + tools/tests and the ps2_graphics glue in sagas_live_graphics.
# Required: the renderer gate in native/sagas fails a build without it.
option(NIMBUS_ENABLE_PS2_GS "Build the PS2 GS renderer path (graphics/gscore, ps2_graphics glue, gscore tools/tests)" ON)
if(NIMBUS_ENABLE_PS2_GS)
  add_subdirectory(graphics/gscore)
  if(TARGET aurora_core)   # gpu_cache.cpp: never prune the Dawn cache in a PS2 game (block compiled only with the PS2 path)
    target_compile_definitions(aurora_core PRIVATE NIMBUS_PS2_GS=1)
  endif()
  if(TARGET nimbus_psp_texpack)   # GS 1.8 run 4: PspTexPack::set_clut_fallback (PS2 builds only)
    target_compile_definitions(nimbus_psp_texpack PRIVATE NIMBUS_PS2_GS=1)
  endif()
endif()

# The Sagas packet layer hashes texels with xxHash (BSD-2). Aurora's extern/ fetches it when Aurora is built; without
# Aurora (the sagas-native-validation preset) fetch the same pinned release here.
if(NIMBUS_ENABLE_SAGAS_PACKETS AND NOT TARGET xxhash)
  include(FetchContent)
  FetchContent_Declare(xxhash
    URL https://github.com/Cyan4973/xxHash/archive/refs/tags/v0.8.3.tar.gz
    URL_HASH SHA256=aae608dfe8213dfd05d909a57718ef82f30722c392344583d3f39050c7f29a80
    SOURCE_SUBDIR cmake_unofficial
    DOWNLOAD_EXTRACT_TIMESTAMP FALSE
    EXCLUDE_FROM_ALL
  )
  set(XXHASH_BUILD_XXHSUM OFF CACHE INTERNAL "Build the xxhsum binary")
  FetchContent_MakeAvailable(xxhash)
endif()

# Isolated Sagas native transport. Requires the packet/sink layer, not Aurora GPU.
option(NIMBUS_ENABLE_SAGAS_PACKETS "Build ordered native Sagas state/draw transport" OFF)
if(NIMBUS_ENABLE_SAGAS_PACKETS)
 if(NOT NIMBUS_ENABLE_AURORA_RECOMP)
  message(FATAL_ERROR "Sagas packets require NIMBUS_ENABLE_AURORA_RECOMP")
 endif()
 add_subdirectory(native/sagas)
endif()

# Standalone test scripts need the same ImGui and SDL sources used by this build.
if(BUILD_TESTING AND NIMBUS_BASH)
  set_tests_properties(touch_input_gate netplay_privacy PROPERTIES ENVIRONMENT "EOP_VENDOR=${NIMBUS_THIRD_PARTY_DIR}")
endif()
