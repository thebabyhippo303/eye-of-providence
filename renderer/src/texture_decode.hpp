// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// GX texture decode to RGBA8 (AUDIT D7: the one piece with a direct MIT
// equivalent). Format constants, tile geometry and channel expansion are
// GX hardware facts; the expansion and CMPR interpolation conventions
// follow the readable MIT aurora decoder in base/ so texels match the
// frame digest (handout B2). Gate A on the mini decides the rest.
#pragma once

#include <cstddef>
#include <cstdint>

namespace ngx {

// GXTexFmt / GXCITexFmt values (public SDK enum).
enum TexFmt : uint32_t {
  kTexI4 = 0x0, kTexI8 = 0x1, kTexIA4 = 0x2, kTexIA8 = 0x3,
  kTexRGB565 = 0x4, kTexRGB5A3 = 0x5, kTexRGBA8 = 0x6,
  kTexC4 = 0x8, kTexC8 = 0x9, kTexC14X2 = 0xA, kTexCMPR = 0xE,
};

// GXTlutFmt values by SDK declaration order.
enum TlutFmt : uint32_t { kTlutIA8 = 0, kTlutRGB565 = 1, kTlutRGB5A3 = 2 };

struct TexInfo {
  uint32_t tile_w, tile_h, bytes_per_tile;
};

TexInfo tex_info(uint32_t format);
size_t tex_data_size(uint32_t format, uint32_t width, uint32_t height);

// Expand one big-endian 16-bit texel (IA8/RGB565/RGB5A3/TLUT entry) to
// packed RGBA8 as r | g<<8 | b<<16 | a<<24.
uint32_t expand_texel16(uint32_t format, uint16_t be_texel);

// Decode one mip level to tight RGBA8 rows. Palette formats take a TLUT
// (big-endian u16 entries); an out-of-range index yields transparent
// black. Returns false on unknown format or short inputs.
bool decode_texture_rgba8(uint32_t format, uint32_t width, uint32_t height,
                          const uint8_t* src, size_t src_size,
                          const uint8_t* tlut, uint32_t tlut_format,
                          uint32_t tlut_entries, uint8_t* dst);

}  // namespace ngx
