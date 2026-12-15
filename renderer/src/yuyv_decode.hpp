// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// GX external frame-buffer (XFB) decode: packed YUYV 4:2:2 to packed
// RGBA8. Clean-room implementation of gap R-nimbus.yuyv_decode-0001
// from its spec card (floating-point BT.601, alpha 255) and the public
// YUYV byte order: each 4-byte group is Y0, U, Y1, V -- two luma samples
// sharing one U (Cb) and one V (Cr) sample. Output byte order per pixel
// is R, G, B, A.
#ifndef NIMBUS_GX_YUYV_DECODE_H
#define NIMBUS_GX_YUYV_DECODE_H

#include <cstddef>
#include <cstdint>
#include <limits>

namespace ngx {

namespace yuyv_detail {

// Clamp to [0, 255] and round to nearest.
inline uint8_t clamp_round_u8(float v) {
  if (!(v > 0.0f)) return 0;  // also catches negative zero
  if (v >= 255.0f) return 255;
  return static_cast<uint8_t>(v + 0.5f);
}

// Limited-range BT.601 inverse (Y in 16..235, U/V in 16..240 centred on
// 128) for a single pixel:
//   yy = 1.164 * (Y - 16)
//   R  = yy + 1.596 * (V - 128)
//   G  = yy - 0.813 * (V - 128) - 0.392 * (U - 128)
//   B  = yy + 2.017 * (U - 128)
// with each channel clamped to [0, 255] and rounded to nearest.
inline void yuv_to_rgba8(uint8_t y, uint8_t u, uint8_t v, uint8_t* out) {
  const float yy = 1.164f * static_cast<float>(static_cast<int>(y) - 16);
  const float du = static_cast<float>(static_cast<int>(u) - 128);
  const float dv = static_cast<float>(static_cast<int>(v) - 128);
  out[0] = clamp_round_u8(yy + 1.596f * dv);
  out[1] = clamp_round_u8(yy - 0.813f * dv - 0.392f * du);
  out[2] = clamp_round_u8(yy + 2.017f * du);
  out[3] = 255;
}

}  // namespace yuyv_detail

// Convert one Y0/U/Y1/V group into two RGBA8 pixels (8 bytes at out:
// R0,G0,B0,255, R1,G1,B1,255). A null out is a no-op.
inline void yuyv_pair_to_rgba8(uint8_t y0, uint8_t u, uint8_t y1, uint8_t v,
                               uint8_t* out) {
  if (!out) return;
  yuyv_detail::yuv_to_rgba8(y0, u, v, out);
  yuyv_detail::yuv_to_rgba8(y1, u, v, out + 4);
}

// Tight RGBA8 byte size for a width x height image: width*height*4.
// Returns 0 when that product does not fit in 32 bits (0 is otherwise
// only produced by a zero dimension).
inline uint32_t yuyv_rgba_byte_size(uint32_t width, uint32_t height) {
  const uint64_t pixels = static_cast<uint64_t>(width) * height;
  if (pixels > std::numeric_limits<uint32_t>::max() / 4u) return 0;
  return static_cast<uint32_t>(pixels * 4u);
}

// Decode a width x height YUYV image whose rows are src_stride bytes
// apart (src_stride >= width*2; any row padding past width*2 is skipped)
// into tight RGBA8 rows of width*4 bytes at rgba. Returns false, without
// writing, if a pointer is null, a dimension is zero, width is odd, the
// stride is too small, or a size overflows (the 32-bit byte-size helper
// above, or size_t row addressing).
inline bool yuyv_decode_rgba8(const uint8_t* yuyv, uint32_t width,
                              uint32_t height, uint32_t src_stride,
                              uint8_t* rgba) {
  if (!yuyv || !rgba) return false;
  if (width == 0 || height == 0) return false;
  if (width & 1u) return false;  // 4:2:2 chroma is shared per pixel pair
  if (static_cast<uint64_t>(src_stride) < static_cast<uint64_t>(width) * 2u)
    return false;
  if (yuyv_rgba_byte_size(width, height) == 0) return false;
  const uint64_t src_span =
      static_cast<uint64_t>(src_stride) * (height - 1u) +
      static_cast<uint64_t>(width) * 2u;
  const uint64_t dst_span = static_cast<uint64_t>(width) * height * 4u;
  if (src_span > std::numeric_limits<size_t>::max() ||
      dst_span > std::numeric_limits<size_t>::max())
    return false;

  for (uint32_t row = 0; row < height; ++row) {
    const uint8_t* src = yuyv + static_cast<size_t>(row) * src_stride;
    uint8_t* dst = rgba + static_cast<size_t>(row) * width * 4u;
    for (uint32_t x = 0; x < width; x += 2u) {
      const uint8_t* group = src + static_cast<size_t>(x) * 2u;
      yuyv_pair_to_rgba8(group[0], group[1], group[2], group[3],
                         dst + static_cast<size_t>(x) * 4u);
    }
  }
  return true;
}

}  // namespace ngx

#endif  // NIMBUS_GX_YUYV_DECODE_H
