// SPDX-License-Identifier: GPL-3.0-only
// A picture stored as two TV fields of different moments (a 60-fields-a-second movie a game decodes into the XFB itself):
// VI shows its even and its odd rows one after the other, so on a TV nothing is wrong with it. Shown as one picture,
// everything that moves is fringed: row by row the two moments alternate. Fringed pixels of the odd rows are replaced
// by the mean of the even rows above and below, which is the even field's picture of that moment. The rest of the
// picture stays as it is, to the byte, and a picture without fringes is not touched at all.
// Seen in Finding Nemo's Pixar logo (HVQM4, 640x480). Its film clips and Cars' Bink movies hold whole pictures.
#ifndef EOP_XFB_FIELDS_HPP
#define EOP_XFB_FIELDS_HPP

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <vector>

namespace aurora::gfx {

// rgba: width x height RGBA8, rows packed. Returns the number of pixels replaced (0: the picture was left alone).
inline uint32_t weave_fringes_to_even_field(uint8_t* rgba, uint32_t width, uint32_t height) {
  constexpr int kStep = 12;              // a fringe stands out from the rows above and below by at least this much
  constexpr uint32_t kBlock = 32u;       // fringes come in patches: this many in a block and its neighbours,
  constexpr uint32_t kPatch = 30u;       // else they are the picture's own detail (the logo: 70 to 133, film clips: 0)
  constexpr uint32_t kReach = 3u;        // the edge around a patch belongs to it
  if (rgba == nullptr || width < 64u || height < 64u) return 0u;
  const size_t pitch = size_t(width) * 4u;
  const uint32_t cols = (width + kBlock - 1u) / kBlock, rows = (height + kBlock - 1u) / kBlock;
  static thread_local std::vector<int16_t> wave;      // how far a pixel stands out from the rows around it (0: it does not)
  static thread_local std::vector<uint8_t> mark;      // 1: a fringe
  static thread_local std::vector<uint32_t> patch;
  wave.assign(size_t(width) * height, 0);
  mark.assign(size_t(width) * height, 0u);
  uint32_t any = 0;
  for (uint32_t y = 3; y + 3u < height; y += 2u) {   // the odd rows; green carries most of the brightness
    const uint8_t* const c = rgba + pitch * y + 1u;
    const uint8_t *const b = c - pitch, *const d = c + pitch, *const a = b - pitch, *const e = d + pitch;
    int16_t* const w = wave.data() + size_t(width) * y;
    for (uint32_t x = 0; x < width; ++x) {
      const size_t i = size_t(x) * 4u;
      const int up = int(c[i]) - int(b[i]), down = int(c[i]) - int(d[i]);
      // the same way from both, and about equally (beside a hard line of the picture it is not)
      const int less = std::min(std::abs(up), std::abs(down)), more = std::max(std::abs(up), std::abs(down));
      const bool out = (up ^ down) >= 0 && less >= kStep && more <= 3 * less;
      const int v = int(a[i]) + 4 * int(c[i]) + int(e[i]) - 3 * (int(b[i]) + int(d[i]));
      if (out && std::abs(v) >= 6 * kStep) { w[x] = int16_t(v); ++any; }
    }
  }
  if (any < kPatch) return 0u;
  // A thin line of the picture stands out in one row only. A fringe goes on in the next odd row, a few pixels aside,
  // the same way and about as strongly.
  patch.assign(size_t(cols) * rows, 0u);
  for (uint32_t y = 3; y + 3u < height; y += 2u) {
    const int16_t* const w = wave.data() + size_t(width) * y;
    const int16_t *const above = w - size_t(width) * 2u, *const below = w + size_t(width) * 2u;
    const auto alike = [](int p, int q) { return p * q > 0 && std::abs(p) <= 3 * std::abs(q) && std::abs(q) <= 3 * std::abs(p); };
    for (uint32_t x = 0; x < width; ++x) {
      if (w[x] == 0) continue;
      const uint32_t x0 = x >= 2u ? x - 2u : 0u, x1 = std::min(width - 1u, x + 2u);
      bool goes_on = false;
      for (uint32_t k = x0; k <= x1 && !goes_on; ++k) goes_on = alike(w[x], above[k]) || alike(w[x], below[k]);
      if (goes_on) { mark[size_t(width) * y + x] = 1u; ++patch[size_t(y / kBlock) * cols + x / kBlock]; }
    }
  }
  const auto fringed_block = [&](uint32_t bx, uint32_t by) {
    uint32_t n = 0;
    for (uint32_t v = by ? by - 1u : 0u; v <= std::min(rows - 1u, by + 1u); ++v)
      for (uint32_t h = bx ? bx - 1u : 0u; h <= std::min(cols - 1u, bx + 1u); ++h) n += patch[size_t(v) * cols + h];
    return n >= kPatch;
  };
  uint32_t changed = 0;
  for (uint32_t by = 0; by < rows; ++by)
    for (uint32_t bx = 0; bx < cols; ++bx) {
      if (!fringed_block(bx, by)) continue;
      const uint32_t x_end = std::min(width, (bx + 1u) * kBlock), y_end = std::min(height - 3u, (by + 1u) * kBlock);
      for (uint32_t y = std::max(3u, by * kBlock) | 1u; y < y_end; y += 2u) {
        const uint8_t* const m = mark.data() + size_t(width) * y;
        const uint8_t *const above = m - size_t(width) * 2u, *const below = m + size_t(width) * 2u;
        uint8_t* const p = rgba + pitch * y;
        for (uint32_t x = bx * kBlock; x < x_end; ++x) {
          const uint32_t x0 = x >= kReach ? x - kReach : 0u, x1 = std::min(width - 1u, x + kReach);
          bool hit = false;
          for (uint32_t k = x0; k <= x1 && !hit; ++k) hit = (m[k] | above[k] | below[k]) != 0u;
          if (!hit) continue;
          uint8_t* const o = p + size_t(x) * 4u;
          for (int ch = 0; ch < 3; ++ch) o[ch] = uint8_t((uint32_t(o[ch - ptrdiff_t(pitch)]) + o[ch + ptrdiff_t(pitch)] + 1u) / 2u);
          ++changed;
        }
      }
    }
  return changed;
}

}  // namespace aurora::gfx

#endif  // EOP_XFB_FIELDS_HPP
