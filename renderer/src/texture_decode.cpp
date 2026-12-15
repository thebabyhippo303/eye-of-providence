// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#include "texture_decode.hpp"

namespace ngx {
namespace {

// Bit-replication expansion to 8 bits (n=3: (n<<5)|(n<<2)|(n>>1), the
// general form (n << (8-w)) | (n >> (2w-8)) for w >= 4).
constexpr uint32_t expand(uint32_t n, uint32_t w) {
  return w == 3 ? (n << 5) | (n << 2) | (n >> 1)
                : (n << (8 - w)) | (n >> (2 * w - 8));
}
// Packs channels low byte first: r, g, b, a.
constexpr uint32_t rgba(uint32_t r, uint32_t g, uint32_t b, uint32_t a) {
  const uint32_t hi = (a << 8 | b) << 16;
  return hi | (g << 8 | r);
}
uint16_t be16(const uint8_t* p) { return static_cast<uint16_t>((p[0] << 8) | p[1]); }
void put_px(uint8_t* dst, uint32_t width, uint32_t x, uint32_t y, uint32_t px) {
  uint8_t* d = dst + (size_t(y) * width + x) * 4;
  d[0] = uint8_t(px);
  d[1] = uint8_t(px >> 8);
  d[2] = uint8_t(px >> 16);
  d[3] = uint8_t(px >> 24);
}

uint32_t expand_rgb565(uint16_t v) {
  return rgba(expand((v >> 11) & 31, 5), expand((v >> 5) & 63, 6),
              expand(v & 31, 5), 255);
}

// CMPR intermediate colours on already-expanded 8-bit channels: the 5/8-3/8
// blend approximates the one-third steps, with truncating shifts.
uint32_t blend38(uint32_t a, uint32_t b) {  // (3a + 5b) >> 3 per channel
  const uint32_t r = (3 * (a & 255) + 5 * (b & 255)) >> 3;
  const uint32_t g = (3 * ((a >> 8) & 255) + 5 * ((b >> 8) & 255)) >> 3;
  const uint32_t bl = (3 * ((a >> 16) & 255) + 5 * ((b >> 16) & 255)) >> 3;
  return rgba(r, g, bl, 255);
}
uint32_t blend_half(uint32_t a, uint32_t b) {
  return rgba(((a & 255) + (b & 255)) >> 1, (((a >> 8) & 255) + ((b >> 8) & 255)) >> 1,
              (((a >> 16) & 255) + ((b >> 16) & 255)) >> 1, 255);
}

}  // namespace

uint32_t expand_texel16(uint32_t format, uint16_t v) {
  switch (format) {
    case kTexIA8:  // stored alpha byte first, then intensity
      return rgba(v & 255, v & 255, v & 255, v >> 8);
    case kTexRGB565:
      return expand_rgb565(v);
    case kTexRGB5A3:
      if (v & 0x8000)
        return rgba(expand((v >> 10) & 31, 5), expand((v >> 5) & 31, 5),
                    expand(v & 31, 5), 255);
      return rgba(expand((v >> 8) & 15, 4), expand((v >> 4) & 15, 4),
                  expand(v & 15, 4), expand((v >> 12) & 7, 3));
    default:
      return 0;
  }
}

TexInfo tex_info(uint32_t format) {
  switch (format) {
    case kTexI4: case kTexC4: return {8, 8, 32};
    case kTexI8: case kTexIA4: case kTexC8: return {8, 4, 32};
    case kTexIA8: case kTexRGB565: case kTexRGB5A3: case kTexC14X2: return {4, 4, 32};
    case kTexRGBA8: return {4, 4, 64};
    case kTexCMPR: return {8, 8, 32};
    default: return {0, 0, 0};
  }
}

size_t tex_data_size(uint32_t format, uint32_t width, uint32_t height) {
  const TexInfo t = tex_info(format);
  if (!t.tile_w) return 0;
  return size_t((width + t.tile_w - 1) / t.tile_w) *
         ((height + t.tile_h - 1) / t.tile_h) * t.bytes_per_tile;
}

namespace {

uint32_t tlut_pixel(const uint8_t* tlut, uint32_t fmt, uint32_t entries, uint32_t idx) {
  if (!tlut || idx >= entries) return 0;
  const uint32_t tex_fmt = fmt == kTlutIA8 ? kTexIA8
                           : fmt == kTlutRGB565 ? kTexRGB565
                                                : kTexRGB5A3;
  return expand_texel16(tex_fmt, be16(tlut + idx * 2));
}

bool decode_rgba8_tiles(uint32_t w, uint32_t h, const uint8_t* src, uint8_t* dst) {
  for (uint32_t ty = 0; ty < h; ty += 4)
    for (uint32_t tx = 0; tx < w; tx += 4) {
      const uint8_t* tile = src + tex_data_size(kTexRGBA8, tx, 4) +
                            size_t(ty / 4) * tex_data_size(kTexRGBA8, w, 4);
      for (uint32_t y = 0; y < 4 && ty + y < h; ++y)
        for (uint32_t x = 0; x < 4 && tx + x < w; ++x) {
          const uint8_t* ar = tile + y * 8 + x * 2;
          const uint8_t* gb = tile + 32 + y * 8 + x * 2;
          put_px(dst, w, tx + x, ty + y, rgba(ar[1], gb[0], gb[1], ar[0]));
        }
    }
  return true;
}

bool decode_cmpr(uint32_t w, uint32_t h, const uint8_t* src, uint8_t* dst) {
  const uint32_t macros_x = (w + 7) / 8;
  for (uint32_t my = 0; my < h; my += 8)
    for (uint32_t mx = 0; mx < w; mx += 8) {
      const uint8_t* macro = src + (size_t(my / 8) * macros_x + mx / 8) * 32;
      for (uint32_t sub = 0; sub < 4; ++sub) {
        const uint8_t* blk = macro + sub * 8;
        const uint16_t c1v = be16(blk), c2v = be16(blk + 2);
        uint32_t table[4];
        table[0] = expand_rgb565(c1v);
        table[1] = expand_rgb565(c2v);
        if (c1v > c2v) {
          table[2] = blend38(table[1], table[0]);
          table[3] = blend38(table[0], table[1]);
        } else {
          table[2] = blend_half(table[0], table[1]);
          table[3] = table[2] & 0x00FFFFFFu;  // midway RGB, alpha 0
        }
        const uint32_t ox = mx + (sub & 1) * 4, oy = my + (sub >> 1) * 4;
        for (uint32_t y = 0; y < 4 && oy + y < h; ++y) {
          uint32_t rowbits = blk[4 + y];
          for (uint32_t x = 0; x < 4 && ox + x < w; ++x) {
            put_px(dst, w, ox + x, oy + y, table[(rowbits >> 6) & 3]);
            rowbits <<= 2;
          }
        }
      }
    }
  return true;
}

}  // namespace

namespace {

// The bytes a decode reads: every tile up to the last one, of which only the rows inside the image count (the rows
// below the image in the last tile row are never read). RGBA8 (two planes per tile) and CMPR (four sub-blocks) read
// their last tile whole.
size_t bytes_read(uint32_t format, uint32_t width, uint32_t height) {
  const TexInfo t = tex_info(format);
  if (!t.tile_w || width == 0 || height == 0) return 0;
  if (format == kTexRGBA8 || format == kTexCMPR) return tex_data_size(format, width, height);
  const size_t tiles = tex_data_size(format, width, height) / t.bytes_per_tile;
  const uint32_t rows_in_last = height - (height - 1) / t.tile_h * t.tile_h;
  return (tiles - 1) * t.bytes_per_tile + size_t(rows_in_last) * (t.bytes_per_tile / t.tile_h);
}

}  // namespace

bool decode_texture_rgba8(uint32_t format, uint32_t width, uint32_t height,
                          const uint8_t* src, size_t src_size,
                          const uint8_t* tlut, uint32_t tlut_format,
                          uint32_t tlut_entries, uint8_t* dst) {
  const TexInfo t = tex_info(format);
  if (!t.tile_w || !src || !dst || src_size < bytes_read(format, width, height))
    return false;
  if (format == kTexRGBA8) return decode_rgba8_tiles(width, height, src, dst);
  if (format == kTexCMPR) return decode_cmpr(width, height, src, dst);

  const uint32_t tiles_x = (width + t.tile_w - 1) / t.tile_w;
  for (uint32_t ty = 0; ty < height; ty += t.tile_h)
    for (uint32_t tx = 0; tx < width; tx += t.tile_w) {
      const uint8_t* tile = src + (size_t(ty / t.tile_h) * tiles_x + tx / t.tile_w) * 32;
      for (uint32_t y = 0; y < t.tile_h && ty + y < height; ++y)
        for (uint32_t x = 0; x < t.tile_w && tx + x < width; ++x) {
          uint32_t px = 0;
          switch (format) {
            case kTexI4: {
              const uint32_t b = tile[y * 4 + x / 2];
              const uint32_t i = expand((x & 1) ? b & 15 : b >> 4, 4);
              px = rgba(i, i, i, i);
              break;
            }
            case kTexI8: {
              const uint32_t i = tile[y * 8 + x];
              px = rgba(i, i, i, i);
              break;
            }
            case kTexIA4: {
              const uint32_t b = tile[y * 8 + x];
              const uint32_t i = expand(b & 15, 4);
              px = rgba(i, i, i, expand(b >> 4, 4));
              break;
            }
            case kTexIA8: case kTexRGB565: case kTexRGB5A3:
              px = expand_texel16(format, be16(tile + (y * 4 + x) * 2));
              break;
            case kTexC4: {
              const uint32_t b = tile[y * 4 + x / 2];
              px = tlut_pixel(tlut, tlut_format, tlut_entries,
                              (x & 1) ? b & 15 : b >> 4);
              break;
            }
            case kTexC8:
              px = tlut_pixel(tlut, tlut_format, tlut_entries, tile[y * 8 + x]);
              break;
            case kTexC14X2:
              px = tlut_pixel(tlut, tlut_format, tlut_entries,
                              be16(tile + (y * 4 + x) * 2) & 0x3FFFu);
              break;
            default:
              return false;
          }
          put_px(dst, width, tx + x, ty + y, px);
        }
    }
  return true;
}

}  // namespace ngx
