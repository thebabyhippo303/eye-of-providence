// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <vector>
namespace nimbus::gecore {
// Reviewed visual bindings, independent of guest RAM/state. Coordinates are PSP
// texels/pixels. A rule covers one complete contiguous run, never a partial word.
struct GeTextGlyph {
  std::array<float,4> uv{}, box{}; // u0,v0,u1,v1 and x0,y0,x1,y1
  float z=0; uint32_t color=0, color_mask=0xffffffffu;
  uint64_t ink_hash=0; unsigned ink_w=0,ink_h=0; // optional trimmed4bit coverage identity
  bool preserve=false; // reviewed non-text decoration, still qualified by the whole-run match
};
enum class GeTextRuleKind : unsigned { GlyphRun=0, Sprite=1, TriangleStrip=2 };
struct GeTextRunRule {
  GeTextRuleKind kind=GeTextRuleKind::GlyphRun;
  bool ink_identity=false; uint32_t ink_rgb=0; // reviewed constant RGB, alpha has16 exact levels
  std::array<float,4> source_uv{}; // exact word rectangle in canonical source texels
  std::string id, source_key, asset_key;
  std::array<float,4> box{}; // replacement x,y,width,height
  unsigned target_w=0,target_h=0;
  unsigned source_w=0,source_h=0,source_psm=0; bool source_swizzle=false;
  std::vector<GeTextGlyph> glyphs;
};
struct GeTextRunRules { std::vector<GeTextRunRule> rules; };
}
