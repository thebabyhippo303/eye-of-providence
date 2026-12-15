# Copyright (c) 2026 The Nimbus Project.
# SPDX-License-Identifier: GPL-3.0-only
# Retail GX front end: the consuming Aurora render sink, the FIFO /
# display-list front end over the GX register shadow, and DOLT trace
# record I/O. Consumers (gxcore, the
# Sagas native transport) link the Nimbus:: aliases below.
find_package(Threads REQUIRED)

# This directory's headers live under include/nimbus/aurora_recomp;
# the recompiled core's C headers (nimbus/guest_memory.h,
# nimbus/gx_recomp.h) live in the base tree's include/.
set(NIMBUS_FRONTEND_INCLUDE ${CMAKE_CURRENT_SOURCE_DIR}/include)
set(NIMBUS_BASE_INCLUDE ${CMAKE_CURRENT_SOURCE_DIR}/../../include)

add_library(nimbus_aurora_render_sink STATIC
  src/render_sink.cpp          # ConsumingAuroraRenderSink: packets -> consumed draws
)
add_library(Nimbus::aurora_render_sink ALIAS nimbus_aurora_render_sink)
target_compile_features(nimbus_aurora_render_sink PUBLIC cxx_std_20)
target_include_directories(nimbus_aurora_render_sink PUBLIC
  $<BUILD_INTERFACE:${NIMBUS_FRONTEND_INCLUDE}>
  $<BUILD_INTERFACE:${NIMBUS_BASE_INCLUDE}>)
target_link_libraries(nimbus_aurora_render_sink PUBLIC Threads::Threads)

add_library(nimbus_retail_gx_frontend STATIC
  src/retail_gx_frontend.cpp   # FIFO frontend over the recompiled GX core
)
add_library(Nimbus::retail_gx_frontend ALIAS nimbus_retail_gx_frontend)
target_compile_features(nimbus_retail_gx_frontend PUBLIC cxx_std_20)
target_include_directories(nimbus_retail_gx_frontend PUBLIC
  $<BUILD_INTERFACE:${NIMBUS_FRONTEND_INCLUDE}>
  $<BUILD_INTERFACE:${NIMBUS_BASE_INCLUDE}>)
target_link_libraries(nimbus_retail_gx_frontend PUBLIC Nimbus::aurora_render_sink)
