// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <string>
#include <vector>
namespace nimbus::gecore {
// Same floor-or-smallest tier rule used by the shipped PSP pack loader.
// tiers must be ascending; both the pack inventory and stock registry keep it so.
template<class Tiers> unsigned ge_pack_pick_tier(const Tiers& tiers,unsigned wanted) {
  if(tiers.empty())return 0;
  unsigned used=0;for(unsigned tier:tiers)if(tier<=wanted)used=tier;
  return used?used:*tiers.begin();
}
// "tex1_WxH_texels_clut_psm" -> "tex1_WxH_texels_psm" (palette-independent name); "" when the key has no CLUT part.
inline std::string ge_pack_strip_clut(const std::string& key) {
  std::vector<std::string> parts; size_t a = 0;
  for (;;) { size_t b = key.find('_', a); if (b == std::string::npos) { parts.push_back(key.substr(a)); break; } parts.push_back(key.substr(a, b - a)); a = b + 1; }
  if (parts.size() != 5) return std::string();
  return parts[0] + "_" + parts[1] + "_" + parts[2] + "_" + parts[4];
}

} // namespace nimbus::gecore
