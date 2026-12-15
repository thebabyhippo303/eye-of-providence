// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Select visual profiles by exact identifier.
// A game without a row: no profile, today's picture in every look. Ridge Racer 2 (UCES00422):
// - every look but Classic: Tag Team's ki style OFF (a fighter effect on a racer's light and road layers; ruling 2026-11-09) and the
//    presented picture sampled bilinearly instead of nearest;
// - Enhanced: the "arcade-racer" post look, strength set v2. v1 / v3 and the two device fallbacks are named
//    sets for measurements only, chosen with the settings key look_strength (1, 2, 3) and look_lite (bit 0: lite bloom chain, bit 1: aniso 4x).
#include <cstring>
#if __has_include("gecore/ge_look_params.hpp")
#include "gecore/ge_look_params.hpp"
#define NIMBUS_GAME_LOOKS_PARAMS 1
#include "touch_hud_plan.hpp"   // LOOK2: TOUCH's HUD groups and plan
#endif

namespace nimbus::sagas {
struct GameLookRow {
  const char* id;
  bool ki_off;              // Remastered and Enhanced: no Tag Team ki styling
  bool linear_present;      // Remastered and Enhanced: bilinear present
  bool enhanced_look;       // Enhanced: the post look below
  float kmh_start, kmh_full; // speed blur: none below kmh_start, full strength at kmh_full
  float blur_full;          // Speed blur strength at kmh_full.
};
inline constexpr GameLookRow kGameLooks[] = {
  {"UCES00422", true, true, true, 120.f, 260.f, 0.225f},
};
inline const GameLookRow* game_look(const char* id) {
  if (!id) return nullptr;
  for (const auto& r : kGameLooks) if (!std::strcmp(r.id, id)) return &r;
  return nullptr;
}
#if defined(NIMBUS_GAME_LOOKS_PARAMS)   // the renderer side (psp_graphics.cpp, tools); the settings menu only needs the table above
// The Enhanced look parameters for strength set 1 (clean), 2 (arcade, the shipped one) or 3 (glossy); lite: bit 0 lite bloom, bit 1 aniso 4x.
// kmh: the player car's speed (0 when not driving); top_kmh: the car's own top speed from the race export (<= kmh_start: the row's kmh_full).
inline nimbus::gecore::GeLookParams game_look_params(const GameLookRow& r, int strength, int lite, float kmh, float top_kmh = 0.f) {
  nimbus::gecore::GeLookParams L; L.on = 1; L.aniso = (lite & 2) ? 4 : 8; L.bias_floor = -0.5f; L.bloom_levels = (lite & 1) ? 2 : 4;
  L.drop_feedback = true;   // Skip the nitrous feedback fans in the enhanced look
  switch (strength) {
    case 1: L.bloom = 0.20f; L.thr = 0.62f; L.sat = 1.06f; L.contrast = 0.08f; L.split = 0.30f; L.sharpen = 0.40f; break;
    case 3: L.bloom = 0.95f; L.thr = 0.38f; L.sat = 1.28f; L.contrast = 0.18f; L.split = 1.00f; L.sharpen = 0.50f; break;
    default: L.bloom = 0.50f; L.thr = 0.50f; L.sat = 1.20f; L.contrast = 0.22f; L.split = 0.60f; L.sharpen = 0.50f; break;
  }
  const float full = top_kmh > r.kmh_start + 1.f ? top_kmh : r.kmh_full;   // LOOK2: full strength at the car's own top speed (CAM: class tops ~221 / 241 / 262 / 302)
  const float f = (kmh - r.kmh_start) / (full - r.kmh_start);
  L.speed = (f <= 0.f ? 0.f : f >= 1.f ? 1.f : f) * r.blur_full; L.blur_in = 0.72f; L.blur_out = 1.0f;
  return L;
}
// LOOK2 (2.0): the touch HUD's renderer side (layout T1). Which HUD group (TOUCH's touchhud::Group) each texture of the game's race HUD
// art belongs to, by texture identity, measured on ten race captures (Survival and Arcade, bumper and chase view: the same addresses in all;
// RR2-LOOK.md section E). Each frame the touch layer's plan says per group keep / hide / move. A texture not listed is always kept.
// Use the indexed texel hashes from captured race HUD art to identify it after a load moves it.
inline constexpr nimbus::gecore::GeHudRule kRr2HudRules[] = {
  // course map and its car dots
  {0x09b95330, 128, 128, 112, 5, touchhud::kMap, 0, 0, 0xc365b81ec6b915e5ull}, {0x09c28870, 64, 128, 64, 5, touchhud::kMap, 0, 0, 0x4e2e0555e641aed4ull},
  // checkpoint timer digits; centre messages (countdown, GO!, ...)
  {0x09c133f0, 32, 256, 32, 5, touchhud::kTimer, 0, 0, 0x259faf6ad99a51bdull}, {0x09c22bf0, 256, 64, 192, 5, touchhud::kMsg, 0, 0, 0x0e9427500522ec3bull}, {0x09c25a30, 256, 64, 192, 5, touchhud::kMsg, 0, 0, 0xb852f6394a47b157ull},
  // position label, digits, slash
  {0x09c0cab0, 256, 32, 256, 5, touchhud::kPosition, 0, 0, 0xd4a68ec35ad9c048ull}, {0x09c0c270, 32, 32, 32, 5, touchhud::kPosition, 0, 0, 0xb18ced62af37fb33ull},
  {0x09c0a030, 32, 256, 32, 5, touchhud::kPosition, 0, 0, 0xc919f484d41e8163ull}, {0x09bf9570, 256, 512, 240, 5, touchhud::kPosition, 0, 0, 0xd92202167260c24cull},
  // LAP RECORD / TOTAL TIME labels; LAP TIME label; time digits and ' " marks: left = times, x >= 380 = lap time list
  {0x09c0fa30, 256, 32, 160, 5, touchhud::kTimes, 0, 0, 0x35fee02f14a9bebfull}, {0x09c10d70, 256, 32, 160, 5, touchhud::kTimes, 0, 0, 0xddbfe1502d6eaa19ull}, {0x09c0e6f0, 256, 32, 160, 5, touchhud::kLapTime, 0, 0, 0x1359d5f0a496d486ull},
  {0x09bee9f0, 16, 256, 32, 4, touchhud::kTimes, touchhud::kLapTime, 380, 0x65cd99404357a03dull}, {0x09bef670, 8, 16, 32, 4, touchhud::kTimes, touchhud::kLapTime, 380, 0x7114ae92a79dcdfaull},
  {0x09bef7f0, 8, 16, 32, 4, touchhud::kTimes, touchhud::kLapTime, 380, 0x17580a1e00a69946ull},
  // nitrous tanks and their fills
  {0x09bf7bb0, 128, 64, 96, 4, touchhud::kNitro, 0, 0, 0x50abd1c994a53369ull}, {0x09bf6db0, 64, 32, 64, 4, touchhud::kNitro, 0, 0, 0xab6b03eeffc419d1ull}, {0x09bf7130, 64, 32, 64, 4, touchhud::kNitro, 0, 0, 0xdfc3421214ff6086ull},
  {0x09bf74b0, 64, 32, 64, 4, touchhud::kNitro, 0, 0, 0x3adbdf6075c2abbcull}, {0x09bf7830, 64, 32, 64, 4, touchhud::kNitro, 0, 0, 0x7c7f0c7442d82ab6ull},
  // rev counter dial (two VRAM variants: chase, bumper), needle, gear, AT/MT, speed digits
  {0x041c1740, 128, 128, 128, 4, touchhud::kTach, 0, 0, 0x337c3bbc77380bc3ull}, {0x041e4540, 128, 128, 128, 4, touchhud::kTach, 0, 0, 0x337c3bbc77380bc3ull}, {0x09ba34f0, 8, 8, 32, 4, touchhud::kTach, 0, 0, 0xf623b2e9151e305bull},
  {0x09ba2a70, 16, 256, 32, 4, touchhud::kTach, 0, 0, 0xaaef6c91d72d005cull}, {0x09ba2a70, 16, 256, 32, 4, touchhud::kTach, 0, 0, 0xc15d9ac8893b2be3ull}, {0x09ba2970, 32, 8, 32, 4, touchhud::kTach, 0, 0, 0x535c07d2d470687dull}, {0x09ba27f0, 64, 8, 64, 4, touchhud::kTach, 0, 0, 0x449764b43b5ecaeaull},
  {0x09ba1d70, 16, 256, 32, 4, touchhud::kTach, 0, 0, 0xf44bb6526d6528aaull},
};
struct GameTouchHudRow { const char* id; const nimbus::gecore::GeHudRule* rules; unsigned nrules; };
inline constexpr GameTouchHudRow kGameTouchHud[] = {
  {"UCES00422", kRr2HudRules, sizeof kRr2HudRules / sizeof kRr2HudRules[0]},
};
inline const GameTouchHudRow* game_touch_hud(const char* id) {
  if (!id) return nullptr;
  for (const auto& r : kGameTouchHud) if (!std::strcmp(r.id, id)) return &r;
  return nullptr;
}
// The touch layer's plan (touchhud::Plan) as gecore parameters; inactive = off.
inline nimbus::gecore::GeTouchHudParams game_touch_hud_params(const GameTouchHudRow& r, const touchhud::Plan& p) {
  nimbus::gecore::GeTouchHudParams T; if (!p.active) return T;
  T.on = 1; T.rules = r.rules; T.nrules = r.nrules;
  for (int g = 0; g < touchhud::kGroups && unsigned(g) < nimbus::gecore::kGeHudGroups; g++) { T.mode[g] = p.mode[g]; T.scale[g] = p.scale[g]; T.dx[g] = p.dx[g]; T.dy[g] = p.dy[g]; }
  return T;
}
// The T1 plan with every native value proven (dev: replay --touch-hud and NIMBUS_TOUCH_HUD=1): map moved 0.45 to the top right, timer and
// messages kept, the rest hidden (TOUCH-LOG 03:25).
inline touchhud::Plan game_touch_hud_dev_plan() {
  touchhud::Plan p; p.active = 1; for (int g = 0; g < touchhud::kGroups; g++) p.mode[g] = touchhud::kHide;
  p.mode[touchhud::kTimer] = touchhud::kKeep; p.mode[touchhud::kMsg] = touchhud::kKeep; p.mode[touchhud::kSplit] = touchhud::kKeep;
  touchhud::move_to(p, touchhud::kMap, 0.45f, 475.f, 6.f, 1);
  return p;
}
#endif
// The menu text of the Enhanced look for a game with a profile (a few words saying what it includes for this game).
inline const char* game_look_enhanced_text(const GameLookRow&) { return "sharper textures, soft bloom, arcade colour, light speed blur"; }
}  // namespace nimbus::sagas
