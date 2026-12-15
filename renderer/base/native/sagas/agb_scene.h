// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// Native GBA scene input. No CPU emulator types, framebuffer, or rasterizer.
#pragma once
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct NimbusAgbObject {
  int16_t x, y;
  uint16_t width, height, bounds_width, bounds_height;
  // Screen-to-texture matrix, signed 8.8. The GPU samples within source bounds.
  int16_t pa, pb, pc, pd;
  uint16_t tile_base, row_tiles;
  uint8_t index, priority, palette, colors256;
  uint8_t affine, flip_x, flip_y, mosaic;
  uint8_t mode; // 0 opaque/cutout, 1 blend target, 2 object-window mask
  uint8_t mapping_1d;
} NimbusAgbObject;
// Returns the required object count. Caller must reject count > capacity.
// SIZE_MAX means invalid input. OAM is an immutable little-endian 1024-byte snapshot.
// Ordering preserves object indices; compositing resolves OBJ priority, then OAM
// index as tie-break, before choosing BG blend targets.
size_t nimbus_agb_decode_objects(const uint8_t* oam, size_t oam_bytes,
    uint16_t display_control, NimbusAgbObject* out, size_t capacity);
// Returns a VRAM byte offset for a source tile. UINT32_MAX means outside the object
// or the addressable OBJ tile area. This is texture addressing, not pixel drawing.
uint32_t nimbus_agb_object_tile(const NimbusAgbObject* object, unsigned x, unsigned y);
#ifdef __cplusplus
}
#endif
