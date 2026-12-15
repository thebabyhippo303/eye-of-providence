// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstdint>
// Parameters for optional per-game post-processing in the handheld renderer.
// GeRenderOptions::look carries it; on == 0 is today's path (same pixels, same pipeline keys). The values come from the game table
// native/sagas/game_looks.hpp; nothing here is game-specific.
namespace nimbus::gecore {
struct GeLookParams {
  unsigned on = 0;                 // 0: off (today's path)
  float bloom = 0.f;               // bloom strength (0 = no bloom passes)
  float thr = 0.5f, knee = 0.25f;  // bloom threshold / soft knee, in approximately linear light
  float sharpen = 0.f;             // contrast-adaptive sharpening amount
  float sat = 1.f, contrast = 0.f, split = 0.f;   // grade: saturation (vibrance-style), gentle S contrast, cool-shadow / warm-highlight split
  float aa = 0.35f;                // light edge AA on strong luma edges (as the display blit's)
  float speed = 0.f;               // edge zoom-blur amount for this frame (0..1; the caller maps the car's speed to it)
  float blur_in = 0.72f, blur_out = 1.0f;          // blur only where the ellipse radius from the vanishing point is above blur_in (soft to blur_out)
  float dither = 1.f;              // final dither in 1/255 units
  float vp_y = 0.47f;              // vanishing point height (fraction of the picture)
  unsigned aniso = 0;              // anisotropic filtering for min+mag linear samplers (0/1 = off)
  float bias_floor = -100.f;       // floor for the game's TBIAS auto bias (value only; F_LOD_BIAS stays as the game set it)
  unsigned bloom_levels = 4;       // 4: 240x136 base, 4 levels (7 small passes); 2: lite fallback, 120x68 base (3 passes)
  bool keep_game_glow = true;      // draw the game's own glow composite (first draw of the closing 2D run)
  bool drop_feedback = false;      // LOOK3: skip full-frame 2D draws that sample the OTHER display buffer (the previous frame): Ridge Racer 2's nitrous
                                   //   zoom blur + grey lift; they exist only while nitrous burns, so normal driving is unchanged
};
inline bool same_look(const GeLookParams& a, const GeLookParams& b) {   // field by field (no padding bytes compared)
  return a.on == b.on && a.bloom == b.bloom && a.thr == b.thr && a.knee == b.knee && a.sharpen == b.sharpen && a.sat == b.sat && a.contrast == b.contrast &&
         a.split == b.split && a.aa == b.aa && a.speed == b.speed && a.blur_in == b.blur_in && a.blur_out == b.blur_out && a.dither == b.dither && a.vp_y == b.vp_y &&
         a.aniso == b.aniso && a.bias_floor == b.bias_floor && a.bloom_levels == b.bloom_levels && a.keep_game_glow == b.keep_game_glow && a.drop_feedback == b.drop_feedback;
}
// LOOK2 (2.0): touch HUD (renderer side). In a race frame the game's closing run of 2D draws (glow composite + HUD) is split per draw into the
// game's HUD groups by the texture each draw samples (identity: address, format, size, buffer width; ge_hud_sig); each group then follows the
// touch layer's plan for this frame: keep, hide (not drawn) or move (its 2D vertices x' = x*scale + dx, y' = y*scale + dy in PSP pixels).
// A draw whose texture is in no rule (the glow composite, anything unrecognised) is always KEPT in place: fail visible, never fail hidden.
// Rules come from the game table (native/sagas/game_looks.hpp), the plan from the touch layer; on == 0: nothing changes. Nothing reaches the game.
inline uint64_t ge_hud_sig(uint32_t addr, unsigned psm, unsigned w, unsigned h, unsigned bufw) {
  return (uint64_t(addr) << 32) | (uint64_t(psm & 7) << 29) | (uint64_t((w - 1) & 1023) << 19) | (uint64_t((h - 1) & 1023) << 9) | uint64_t((bufw >> 4) & 511);
}
// group: the HUD group of draws with this texture; alt_group / alt_x: a texture shared by two groups (time digits): a draw whose 2D centre is at
// x >= alt_x belongs to alt_group (alt_x 0 = not shared).
struct GeHudRule {
  uint32_t addr;
  uint16_t w, h, bufw;
  uint8_t psm, group, alt_group;
  uint16_t alt_x;
  uint64_t texels = 0;
};
inline constexpr unsigned kGeHudGroups = 16;
struct GeTouchHudParams {
  unsigned on = 0;
  const GeHudRule* rules = nullptr; unsigned nrules = 0;
  uint8_t mode[kGeHudGroups] = {};   // 0 keep, 1 hide, 2 move
  float scale[kGeHudGroups] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1}, dx[kGeHudGroups] = {}, dy[kGeHudGroups] = {};
};
inline bool same_touch_hud(const GeTouchHudParams& a, const GeTouchHudParams& b) {
  if (a.on != b.on || a.rules != b.rules || a.nrules != b.nrules) return false;
  for (unsigned g = 0; g < kGeHudGroups; g++) if (a.mode[g] != b.mode[g] || a.scale[g] != b.scale[g] || a.dx[g] != b.dx[g] || a.dy[g] != b.dy[g]) return false;
  return true;
}
}  // namespace nimbus::gecore
