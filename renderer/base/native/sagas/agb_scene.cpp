// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#include "agb_scene.h"
// Attribute layout: GBATEK, LCD OBJ / OAM attributes and rotation parameters.
static uint16_t read16(const uint8_t* p) { return uint16_t(p[0] | (uint16_t(p[1]) << 8)); }
static int16_t signed16(const uint8_t* p) {
  const uint16_t v = read16(p);
  return int16_t(v < 0x8000 ? int(v) : int(v) - 0x10000);
}
size_t nimbus_agb_decode_objects(const uint8_t* oam, size_t bytes,
    uint16_t control, NimbusAgbObject* out, size_t capacity) {
  if (!oam || bytes < 1024 || (!out && capacity)) return SIZE_MAX;
  if (!(control & 0x1000) || (control & 0x80)) return 0;
  static const uint8_t widths[3][4] = {{8,16,32,64},{16,32,32,64},{8,8,16,32}};
  static const uint8_t heights[3][4] = {{8,16,32,64},{8,8,16,32},{16,32,32,64}};
  size_t count = 0;
  for (unsigned i = 0; i < 128; ++i) {
    const uint16_t a = read16(oam + i*8), b = read16(oam + i*8+2), c = read16(oam + i*8+4);
    const unsigned shape = a >> 14, size = b >> 14, mode = (a >> 10) & 3;
    const bool affine = (a & 0x100) != 0;
    if (shape == 3 || mode == 3 || (!affine && (a & 0x200))) continue;
    NimbusAgbObject obj = {};
    obj.width = widths[shape][size]; obj.height = heights[shape][size];
    const unsigned factor = affine && (a & 0x200) ? 2 : 1;
    obj.bounds_width = obj.width * factor; obj.bounds_height = obj.height * factor;
    int x = b & 511, y = a & 255;
    if (x >= 256) x -= 512;
    // Wrapped tall objects appear at the top, not simultaneously at the bottom.
    if (y >= 160 || y + obj.bounds_height > 256) y -= 256;
    if (x >= 240 || y >= 160 || x + obj.bounds_width <= 0 || y + obj.bounds_height <= 0) continue;
    obj.x = int16_t(x); obj.y = int16_t(y);
    obj.index = uint8_t(i); obj.priority = uint8_t((c >> 10) & 3);
    obj.palette = uint8_t(c >> 12); obj.colors256 = uint8_t((a >> 13) & 1);
    obj.mode = uint8_t(mode); obj.mosaic = uint8_t((a >> 12) & 1);
    obj.mapping_1d = uint8_t((control >> 6) & 1); obj.tile_base = c & 1023;
    if (obj.colors256 && !obj.mapping_1d) obj.tile_base &= ~1u;
    obj.row_tiles = obj.mapping_1d ? (obj.width / 8) * (obj.colors256 ? 2 : 1) : 32;
    obj.affine = uint8_t(affine); obj.pa = obj.pd = 256;
    if (affine) {
      const uint8_t* matrix = oam + ((b >> 9) & 31) * 32;
      obj.pa = signed16(matrix+6); obj.pb = signed16(matrix+14);
      obj.pc = signed16(matrix+22); obj.pd = signed16(matrix+30);
    } else {
      obj.flip_x = uint8_t((b >> 12) & 1); obj.flip_y = uint8_t((b >> 13) & 1);
    }
    if (count < capacity) out[count] = obj;
    ++count;
  }
  return count;
}
uint32_t nimbus_agb_object_tile(const NimbusAgbObject* obj, unsigned x, unsigned y) {
  if (!obj || x >= obj->width / 8 || y >= obj->height / 8) return UINT32_MAX;
  const unsigned step = obj->colors256 ? 2 : 1;
  unsigned tile = obj->tile_base + x * step + y * obj->row_tiles;
  if (!obj->mapping_1d) tile = ((obj->tile_base + x * step) & 31) | ((obj->tile_base + y * 32) & ~31u);
  if (tile + step > 1024) return UINT32_MAX;
  return 0x10000u + tile * 32;
}
