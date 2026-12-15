# Copyright (c) 2026 The Nimbus Project.
# SPDX-License-Identifier: GPL-3.0-only
# GX core: register capture, draw plans, WGSL generation and the CPU models behind them.
find_package(Threads REQUIRED)

add_library(nimbus_gxcore STATIC
  src/gxcore.cpp          # GxCoreSink: render packets -> plans and EFB copies
  src/state.cpp           # BP / CP register capture
  src/plan.cpp            # draw plan building, vertex decode
  src/wgsl.cpp            # WGSL: common parts and the vertex stage
  src/wgsl_vertex.cpp     # compact vertex layout
  src/wgsl_pixel.cpp      # WGSL: pixel stage, fog
  src/tev.cpp             # WGSL: TEV stages
  src/lighting.cpp        # WGSL: lighting channels
  src/texture.cpp         # samplers, TMEM model
  src/efb.cpp             # EFB formats, copies, depth placement
  src/raster.cpp          # raster setup: scissor, projection, viewport, lines / points
  src/gp_state_dump.cpp   # GP state JSONL dumps
)
add_library(Nimbus::gxcore ALIAS nimbus_gxcore)
# Texture decoding lives in the clean tree's src/ (the ngx decoder plus the nimbus::gxcore adapter).
set(NIMBUS_CLEAN_SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../src" CACHE PATH "The clean tree's src/ directory")
target_sources(nimbus_gxcore PRIVATE
  ${NIMBUS_CLEAN_SRC_DIR}/texture_decode.cpp         # ngx: texel formats, tiles, CMPR, palettes
  ${NIMBUS_CLEAN_SRC_DIR}/gxcore_texture_decode.cpp  # nimbus::gxcore decode_texture / decode_tlut / decode_ci
)
# Public: aurora's gxcore_draw.cpp calls ngx::decode_texture_rgba8 directly.
target_include_directories(nimbus_gxcore PUBLIC $<BUILD_INTERFACE:${NIMBUS_CLEAN_SRC_DIR}>)
target_compile_features(nimbus_gxcore PUBLIC cxx_std_20)
target_include_directories(nimbus_gxcore PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_link_libraries(nimbus_gxcore PUBLIC Nimbus::aurora_render_sink Threads::Threads)
