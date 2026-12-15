// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NIMBUS_GX_YUYV_ENCODE_H
#define NIMBUS_GX_YUYV_ENCODE_H

// RGB -> 4:2:2 YUYV for display copies written to guest RAM: each pixel pair becomes Y0 U Y1 V, limited-range BT.601
// luma per pixel and the pair's averaged chroma.

#include <stdbool.h>
#include <stdint.h>

typedef int8_t s8;
typedef uint8_t u8;
typedef uint32_t u32;

#ifdef __cplusplus
extern "C" {
#endif

// XFB line count of an EFB copy of `rows` lines under the raw BP y-scale `scale9` (9 bits, 256 = 1.0; `invert`: the
// scale divides instead of multiplying); at most 1024.
u32 nimbus_xfb_height_from_yscale(u32 rows, u32 scale9, bool invert);

// The w x h rectangle at (left, top) of an image_w x image_h RGBA8 image, its h rows resampled (nearest, rounding
// down) to out_h output rows `pitch` bytes apart in `out`. w must be even and at least 2; false (nothing written) on
// any bad argument.
bool nimbus_yuyv_encode_rgba8_rect_yscale(const u8* pixels, u32 image_w, u32 image_h, u32 left, u32 top, u32 w,
                                          u32 h, u32 out_h, u8* out, u32 pitch);

#ifdef __cplusplus
}
#endif

#endif  // NIMBUS_GX_YUYV_ENCODE_H
