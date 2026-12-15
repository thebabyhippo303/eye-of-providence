// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <algorithm>
#include <cstdint>
#include <vector>

namespace nimbus::gecore {
// Box-filtered mip chain appended to `buf` (level 0 already there, w x h RGBA8). RGB is alpha-weighted so hidden texels do not bleed; alpha is averaged plainly (range M is kept).
inline unsigned append_pack_mips(std::vector<uint8_t>* buf, uint32_t w, uint32_t h) {
  unsigned levels = 1; size_t prev_off = 0; uint32_t pw = w, ph = h;
  while (pw > 1 || ph > 1) {
    const uint32_t nw = std::max(1u, pw >> 1), nh = std::max(1u, ph >> 1);
    const size_t off = buf->size(); buf->resize(off + size_t(nw) * nh * 4);
    const uint8_t* s = buf->data() + prev_off; uint8_t* d = buf->data() + off;
    for (uint32_t y = 0; y < nh; y++) for (uint32_t x = 0; x < nw; x++) {
      const uint32_t x0 = std::min(x * 2, pw - 1), x1 = std::min(x * 2 + 1, pw - 1), y0 = std::min(y * 2, ph - 1), y1 = std::min(y * 2 + 1, ph - 1);
      const uint8_t* p[4] = {s + (size_t(y0) * pw + x0) * 4, s + (size_t(y0) * pw + x1) * 4, s + (size_t(y1) * pw + x0) * 4, s + (size_t(y1) * pw + x1) * 4};
      unsigned a = 0, r = 0, g = 0, b = 0, wsum = 0;
      for (int i = 0; i < 4; i++) { a += p[i][3]; r += p[i][0] * p[i][3]; g += p[i][1] * p[i][3]; b += p[i][2] * p[i][3]; wsum += p[i][3]; }
      uint8_t* o = d + (size_t(y) * nw + x) * 4;
      if (wsum) { o[0] = uint8_t((r + wsum / 2) / wsum); o[1] = uint8_t((g + wsum / 2) / wsum); o[2] = uint8_t((b + wsum / 2) / wsum); }
      else { unsigned rr = 0, gg = 0, bb = 0; for (int i = 0; i < 4; i++) { rr += p[i][0]; gg += p[i][1]; bb += p[i][2]; } o[0] = uint8_t((rr + 2) / 4); o[1] = uint8_t((gg + 2) / 4); o[2] = uint8_t((bb + 2) / 4); }
      o[3] = uint8_t((a + 2) / 4);
    }
    prev_off = off; pw = nw; ph = nh; levels++;
  }
  return levels;
}
} // namespace nimbus::gecore
