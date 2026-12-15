// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#include "nimbus/yuyv_encode.h"

#include <stddef.h>
#include <stdint.h>

static int limit(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

// BT.601 integer weights of one RGB pixel, rounded (+128) and >> 8.
static int weigh(const u8* px, int kr, int kg, int kb) { return (kr * px[0] + kg * px[1] + kb * px[2] + 128) >> 8; }

// One pixel pair as Y0 U Y1 V: luma (0-255 before its +16 offset) per pixel; chroma per pixel limited to a signed
// byte, then the pair's average around 128.
static void pack_pair(const u8* a, const u8* b, u8* out) {
    const int ya = limit(weigh(a, 66, 129, 25), 0, 255), yb = limit(weigh(b, 66, 129, 25), 0, 255);
    const int ua = limit(weigh(a, -38, -74, 112), -128, 127), ub = limit(weigh(b, -38, -74, 112), -128, 127);
    const int va = limit(weigh(a, 112, -94, -18), -128, 127), vb = limit(weigh(b, 112, -94, -18), -128, 127);
    out[0] = (u8)limit(16 + ya, 0, 255);
    out[1] = (u8)limit(128 + ((ua + ub) >> 1), 0, 255);
    out[2] = (u8)limit(16 + yb, 0, 255);
    out[3] = (u8)limit(128 + ((va + vb) >> 1), 0, 255);
}

u32 nimbus_xfb_height_from_yscale(u32 rows, u32 scale9, bool invert) {
    const u32 scale = scale9 & 0x1FFu;
    uint64_t out = rows;
    if (rows != 0u && scale != 0u && scale != 256u) {  // 0 and 256 copy the lines as they are
        out = invert ? out * scale / 256u : out * 256u / scale;
        if (out == 0u) out = 1u;
    }
    return (u32)(out < 1024u ? out : 1024u);
}

bool nimbus_yuyv_encode_rgba8_rect_yscale(const u8* pixels, u32 image_w, u32 image_h, u32 left, u32 top, u32 w,
                                          u32 h, u32 out_h, u8* out, u32 pitch) {
    const bool args_ok = pixels != NULL && out != NULL && image_w != 0u && image_h != 0u && w >= 2u && w % 2u == 0u &&
                         h != 0u && out_h != 0u && left <= image_w && w <= image_w - left && top <= image_h &&
                         h <= image_h - top && (uint64_t)pitch >= (uint64_t)w * 2u;
    if (!args_ok) return false;
    // Both byte ranges must be addressable (they always are with a 64-bit size_t).
    const uint64_t image_bytes = (uint64_t)image_w * image_h * 4u;
    const uint64_t out_bytes = (uint64_t)pitch * (out_h - 1u) + (uint64_t)w * 2u;
    if ((uint64_t)image_w * image_h > (uint64_t)SIZE_MAX / 4u || image_bytes > (uint64_t)SIZE_MAX ||
        out_bytes > (uint64_t)SIZE_MAX)
        return false;
    for (u32 row = 0u; row < out_h; ++row) {
        const uint64_t picked = (uint64_t)row * h / out_h;  // nearest source row, rounding down
        const u32 sy = top + (picked < h ? (u32)picked : h - 1u);
        const u8* src = pixels + ((size_t)sy * image_w + left) * 4u;
        u8* dst = out + (size_t)row * pitch;
        for (u32 x = 0u; x < w; x += 2u, src += 8, dst += 4) pack_pair(src, src + 4, dst);
    }
    return true;
}
