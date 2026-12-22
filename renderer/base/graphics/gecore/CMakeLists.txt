# Copyright (c) 2026 The Nimbus Project.
# SPDX-License-Identifier: GPL-3.0-only
# PSP GE renderer path . Configured only with NIMBUS_ENABLE_PSP_GE=ON.
#   nimbus_ge_texlib   C: texture library + vertex layout + frame validation from the GE decoder lane (runtime/nimbus-psp-hle)
#   nimbus_gecore_cpu  register interpretation + vertex fetch (no GPU)
#   nimbus_gecore      WebGPU renderer + the standalone C API (psp_graphics.h, nimbus_psp_gfx_*)
#   gecore_replay      tool: .gecap -> decoder -> gecore -> PNG frames + digests (offscreen)
#   gecore_cpu_tests / gecore_gpu_tests (BUILD_TESTING or NIMBUS_GECORE_TESTS)
set(NIMBUS_PSP_HLE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../../runtime/nimbus-psp-hle" CACHE PATH "runtime/nimbus-psp-hle (GE decoder lane)")
set(NIMBUS_PSP_CPU_INCLUDE "${CMAKE_CURRENT_SOURCE_DIR}/../../../../runtime/nimbus-cpu-psp/include" CACHE PATH "runtime/nimbus-cpu-psp/include (portable_frame.h)")
get_filename_component(_gecap_tool_root "${CMAKE_CURRENT_SOURCE_DIR}/../../../.." ABSOLUTE)
set(NIMBUS_GECAP_DIR "${_gecap_tool_root}/tools/gecap" CACHE PATH "GE capture reader and writer")
option(NIMBUS_GECORE_TESTS "Build the gecore tests and the replay tool" ON)
set(GE_SRC ${NIMBUS_PSP_HLE_DIR}/src/ge)

add_library(nimbus_ge_texlib STATIC ${GE_SRC}/tex_decode.c ${GE_SRC}/tex_key.c ${GE_SRC}/ge_vtx.c ${GE_SRC}/ge_validate.c)
target_include_directories(nimbus_ge_texlib PUBLIC ${NIMBUS_PSP_HLE_DIR}/include ${GE_SRC} ${NIMBUS_PSP_CPU_INCLUDE})
set_target_properties(nimbus_ge_texlib PROPERTIES POSITION_INDEPENDENT_CODE ON C_STANDARD 11)

add_library(nimbus_gecore_cpu STATIC src/ge_regs.cpp src/ge_edges.cpp)
target_include_directories(nimbus_gecore_cpu PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(nimbus_gecore_cpu PUBLIC nimbus_ge_texlib)
target_compile_features(nimbus_gecore_cpu PUBLIC cxx_std_20)
set_target_properties(nimbus_gecore_cpu PROPERTIES POSITION_INDEPENDENT_CODE ON)

if(NOT TARGET dawn::webgpu_dawn)
  find_package(Threads REQUIRED)       # the prebuilt Dawn package links Threads::Threads
  find_package(Dawn CONFIG REQUIRED)   # standalone gecore build: Dawn_DIR = the prebuilt package's lib/cmake/Dawn
endif()
add_library(nimbus_gecore STATIC src/ge_renderer.cpp ${CMAKE_CURRENT_SOURCE_DIR}/../../native/sagas/psp_gfx_api.cpp)
target_include_directories(nimbus_gecore PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_include_directories(nimbus_gecore PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/../../native/sagas)
target_link_libraries(nimbus_gecore PUBLIC nimbus_gecore_cpu dawn::webgpu_dawn)
if(MINGW)
  target_link_libraries(nimbus_gecore PUBLIC pthread) # clock_gettime in standalone GE tools
endif()
set_target_properties(nimbus_gecore PROPERTIES POSITION_INDEPENDENT_CODE ON)

# HD-RUNTIME: PSP HD texture pack (discovery, KEYS_VERSION check, tiers, PNG load). libpng comes from Aurora's extern when present.
add_library(nimbus_psp_texpack STATIC ${CMAKE_CURRENT_SOURCE_DIR}/../../native/sagas/psp_texpack.cpp)
if(NOT TARGET PNG::PNG)
  find_package(PNG REQUIRED)
endif()
target_link_libraries(nimbus_psp_texpack PUBLIC nimbus_ge_texlib PNG::PNG)
# PACK-CACHE: zstd per cache entry (optional; Aurora's extern provides zstd::libzstd when AURORA_CACHE_USE_ZSTD=ON). Without it the cache is raw RGBA8 only.
if(TARGET zstd::libzstd)
  target_link_libraries(nimbus_psp_texpack PRIVATE zstd::libzstd)
  target_compile_definitions(nimbus_psp_texpack PRIVATE NIMBUS_TEXPACK_ZSTD=1)
endif()
target_compile_features(nimbus_psp_texpack PUBLIC cxx_std_20)
set_target_properties(nimbus_psp_texpack PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(nimbus_psp_texpack PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/../../native/sagas)

if(NIMBUS_GECORE_TESTS)
  find_package(Threads REQUIRED) # CPU-only frame-pool concurrency contract
  # The GE decoder and .gecap reader/writer (dev tools and tests only; never linked into the renderer module).
  add_library(nimbus_ge_decoder STATIC ${GE_SRC}/ge_decoder.c ${GE_SRC}/ge_ops.c
    ${NIMBUS_GECAP_DIR}/gecap_write.c ${NIMBUS_GECAP_DIR}/gecap_replay.c ${NIMBUS_GECAP_DIR}/png.c)
  target_include_directories(nimbus_ge_decoder PUBLIC ${NIMBUS_GECAP_DIR})
  target_link_libraries(nimbus_ge_decoder PUBLIC nimbus_ge_texlib Threads::Threads)
  if(MINGW)
    target_link_libraries(nimbus_ge_decoder PUBLIC pthread) # immutable-frame pool uses pthread mutexes
  endif()
  set_target_properties(nimbus_ge_decoder PROPERTIES C_STANDARD 11)

  add_executable(psp_pack_preload_tests ../../native/sagas/psp_pack_preload_tests.cpp)
  target_link_libraries(psp_pack_preload_tests PRIVATE nimbus_psp_texpack)
  target_compile_options(psp_pack_preload_tests PRIVATE -UNDEBUG)
  add_test(NAME psp_pack_preload_tests COMMAND psp_pack_preload_tests)
  add_executable(psp_predecode_pool_tests ../../native/sagas/psp_predecode_pool_tests.cpp)
  target_include_directories(psp_predecode_pool_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../include)
  target_link_libraries(psp_predecode_pool_tests PRIVATE nimbus_gecore_cpu dawn::webgpu_dawn Threads::Threads)
  target_compile_options(psp_predecode_pool_tests PRIVATE -UNDEBUG)
  add_test(NAME psp_predecode_pool_tests COMMAND psp_predecode_pool_tests)

  add_executable(gecore_cpu_tests tests/gecore_cpu_tests.cpp)
  target_link_libraries(gecore_cpu_tests PRIVATE nimbus_gecore_cpu nimbus_ge_decoder)
  target_compile_options(gecore_cpu_tests PRIVATE -UNDEBUG)
  add_test(NAME gecore_cpu_tests COMMAND gecore_cpu_tests)

  add_executable(gecore_gpu_tests tests/gecore_gpu_tests.cpp tests/gecore_scenes.cpp tests/gecore_gpu_util.cpp)
  target_include_directories(gecore_gpu_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests ${NIMBUS_PSP_HLE_DIR}/tests ${CMAKE_CURRENT_SOURCE_DIR}/../../native/sagas)
  target_link_libraries(gecore_gpu_tests PRIVATE nimbus_gecore nimbus_ge_decoder)
  target_compile_options(gecore_gpu_tests PRIVATE -UNDEBUG)

  # 2.0 GS B3: HD replacement whose key is smaller than its register on one axis keeps the game's repeat on the other axis
  add_executable(gecore_npot_tests tests/gecore_npot_tests.cpp tests/gecore_scenes.cpp tests/gecore_gpu_util.cpp)
  target_include_directories(gecore_npot_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests ${NIMBUS_PSP_HLE_DIR}/tests ${CMAKE_CURRENT_SOURCE_DIR}/../../native/sagas)
  target_link_libraries(gecore_npot_tests PRIVATE nimbus_gecore nimbus_ge_decoder)
  target_compile_options(gecore_npot_tests PRIVATE -UNDEBUG)

  add_executable(gecore_replay tools/gecore_replay.cpp tests/gecore_gpu_util.cpp)
  target_include_directories(gecore_replay PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
  target_link_libraries(gecore_replay PRIVATE nimbus_gecore nimbus_ge_decoder nimbus_psp_texpack)
endif()

if(NIMBUS_GECORE_TESTS)
  add_executable(gecore_perf tools/gecore_perf.cpp tests/gecore_gpu_util.cpp)   # lane RENDER-PERF timing bench (landed by GECORE-2)
  target_include_directories(gecore_perf PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
  target_link_libraries(gecore_perf PRIVATE nimbus_gecore nimbus_ge_decoder nimbus_psp_texpack)
  # Real GPU boot/lock proof: POSIX fork or native Windows hidden child.
    add_executable(gecore_boot tools/gecore_boot.cpp tests/gecore_gpu_util.cpp)
    target_include_directories(gecore_boot PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    target_link_libraries(gecore_boot PRIVATE nimbus_gecore nimbus_ge_decoder)
endif()
