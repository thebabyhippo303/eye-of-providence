// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstdint>
namespace nimbus::gxcore {
// Display-copy source rectangle, game-agnostic with no per-game branch: the hardware copy source is BP 0x49
// (top-left) / 0x4A (width/height, X10Y10: each field is one less than the size, as Dolphin decodes it), and the
// core packet carries the same rectangle - but either side can under-report it (Budokai 1's title packets say
// 320x112 while its 0x49/0x4A regs still say 640x224). The source is the bounding box of both, clamped to the
// frame, so a short render resolves whole and a full one is untouched. Texture copies keep their packet rectangle.
struct CopySrcRect {
  std::uint32_t x{}, y{}, width{}, height{};
};
constexpr CopySrcRect display_copy_src(bool is_display, std::uint32_t pkt_x, std::uint32_t pkt_y,
                                       std::uint32_t pkt_w, std::uint32_t pkt_h, std::uint32_t reg_x,
                                       std::uint32_t reg_y, std::uint32_t reg_w, std::uint32_t reg_h,
                                       std::uint32_t fb_width, std::uint32_t fb_height) {
  if (!is_display) return {pkt_x, pkt_y, pkt_w, pkt_h};
  const std::uint32_t x0 = pkt_x < reg_x ? pkt_x : reg_x;
  const std::uint32_t y0 = pkt_y < reg_y ? pkt_y : reg_y;
  std::uint32_t x1 = pkt_x + pkt_w;
  const std::uint32_t reg_x1 = reg_x + reg_w;
  if (reg_x1 > x1) x1 = reg_x1;
  std::uint32_t y1 = pkt_y + pkt_h;
  const std::uint32_t reg_y1 = reg_y + reg_h;
  if (reg_y1 > y1) y1 = reg_y1;
  if (x1 > fb_width) x1 = fb_width;
  if (y1 > fb_height) y1 = fb_height;
  return {x0, y0, x1 > x0 ? x1 - x0 : 0u, y1 > y0 ? y1 - y0 : 0u};
}
}  // namespace nimbus::gxcore
