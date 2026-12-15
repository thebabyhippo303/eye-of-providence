# Copyright (c) 2026 The Nimbus Project.
# SPDX-License-Identifier: GPL-3.0-only
# a renderer that cannot run all four consoles is a failed build, whatever built it.
# cmake -DRENDERER=<built file> -P check_all_consoles.cmake
set(need "GameCube=sagas_gx_graphics_attach_ram" "GBA=nimbus_agb_graphics_scene3" "PSP=nimbus_psp_graphics_frame" "PS2=nimbus_ps2_graphics_frame")
foreach(row ${need})
  string(REPLACE "=" ";" row "${row}")
  list(GET row 0 console)
  list(GET row 1 sym)
  file(STRINGS "${RENDERER}" hit REGEX "^${sym}$" LIMIT_COUNT 1)
  if(NOT hit)
    if(NOT KEEP_ON_FAIL)
      file(REMOVE "${RENDERER}")
    endif()
    message(FATAL_ERROR "RENDERER GATE: ${RENDERER} has no ${console} support (no ${sym}); all four consoles are required")
  endif()
endforeach()
message(STATUS "renderer gate: GameCube, GBA, PSP and PS2 all present")
