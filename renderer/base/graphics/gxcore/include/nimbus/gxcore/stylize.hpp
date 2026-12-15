// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "shader.hpp"

namespace nimbus::gxcore {
// The low nibble is the artistic role; upper bits retain the actual blend
// convention. Revision bit 0x20 gives the new shaders distinct cache keys.
void set_stylize_suppressed(bool on) noexcept;
void set_added_cel_allowed(bool allowed) noexcept;
bool added_cel_allowed() noexcept;
bool stylize_suppressed() noexcept;
std::uint8_t stylize_cel_mode() noexcept;
std::uint8_t stylize_afx_mode() noexcept;
enum class EffectRole : std::uint8_t {
  None = 0, Energy = 1, Aura = 2, Smoke = 3, Trail = 4, Spark = 5, Impact = 6, Debug = 9
};
inline constexpr std::uint8_t kStyleRevision = 0x20;
inline constexpr std::uint8_t kStyleAlpha = 0x40, kStyleAddOne = 0x80;
inline EffectRole effect_role(std::uint8_t tag) { return EffectRole(tag & 0x0fu); }
inline bool energy_role(EffectRole r) {
  return r == EffectRole::Energy || r == EffectRole::Aura || r == EffectRole::Trail || r == EffectRole::Spark || r == EffectRole::Impact;
}
inline bool directional_lighting(const ShaderKey& k) {
  // Captured channel state also includes unlit material/vertex colour setup.
  // Budokai writes it for sprites, so lit_valid alone does not imply lighting.
  if(!k.lit_valid)return false;
  for(unsigned i=0;i<std::min<unsigned>(k.num_color_chans,2u);i++)
    if((k.chan_captured_mask&(1u<<i)) &&
       ((k.litchan[i].enablelighting && k.litchan[i].light_mask) ||
        (k.litchan[i+2].enablelighting && k.litchan[i+2].light_mask)))return true;
  return false;
}
inline bool character_draw(const PipelineKey& p, bool perspective) {
  const auto& k = p.shader;
  return p.color_update && perspective && k.has_pos_mtx_idx && k.lit_valid && k.has_vertex_normal && !k.flat_shading &&
         p.depth_test && p.depth_update && (!p.blend_enable || (p.src_factor == 4 && p.dst_factor == 5));
}
inline EffectRole effect_draw(const PipelineKey& p, bool perspective) {
  const auto& k = p.shader;
  if (!p.color_update || !perspective || !k.num_tex_gens || directional_lighting(k) || !p.depth_test || p.depth_update || !p.blend_enable)
    return EffectRole::None;
  if ((p.src_factor == 4 || p.src_factor == 1) && p.dst_factor == 1) return EffectRole::Energy;
  if (p.src_factor == 4 && p.dst_factor == 5 && p.cull_mode == 0) return EffectRole::Smoke;
  return EffectRole::None;
}
inline std::uint8_t effect_tag(EffectRole role, const PipelineKey& p) {
  if (role == EffectRole::None) return 0;
  return std::uint8_t(role) | kStyleRevision | (p.dst_factor == 5 ? kStyleAlpha : 0) |
         (p.src_factor == 1 && p.dst_factor == 1 ? kStyleAddOne : 0);
}
} // namespace nimbus::gxcore
