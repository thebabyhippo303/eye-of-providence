// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <string_view>

namespace nimbus::sagas {
// The disc family is region independent. The shared renderer keeps each game's
// original shading; only Sagas needs the additional cel treatment in this trilogy.
constexpr bool game_has_native_cel(std::string_view id) noexcept {
  return id.size()==6 && (id.substr(0,3)=="GD7" || id.substr(0,3)=="GZ3");
}
// GBA games whose sprites are cel-shaded by the shared host, not by the GameCube added-cel pass.
// Table-driven (L9b): ULUS10537 (PSP) has a row so its host can adopt the cel profile later, with cel OFF by default.
// F20 (CLOSURE-B): configure_game_visuals() reads a 6-byte id from guest RAM and only runs on the GameCube attach paths (attach_ram / gx_attach); the PSP host never calls them (no GC RAM; its 9-character id travels in NphGfxOptions), so the ULUS10537 row below is never reached and the AGB cel menu stays off for PSP. Keep it that way: do not widen the 6-byte read.
struct HostCelRow{std::string_view id;bool cel_default_on;};
//  Tag Team's row removed. Since PLUMB 1.7 widened the id read to 9 characters for PSP ids, ULUS10537 WAS reached and the
// game ran its menu with the GBA flag (GBA cel cycle on the GFX button, GBA Speed text, GBA touch rows); no PSP path reads host_cel.
inline constexpr HostCelRow host_cel_rows[]={{"AZJE70",true},{"BDBE70",true}};
constexpr bool game_has_host_cel(std::string_view id) noexcept {
  for(const auto& r:host_cel_rows) if(r.id==id) return true;
  return false;
}
// Whether the cel pass is on before the player chooses a level (the two GBA games keep their shipped default; PSP: off).
constexpr bool game_host_cel_default_on(std::string_view id) noexcept {
  for(const auto& r:host_cel_rows) if(r.id==id) return r.cel_default_on;
  return false;
}
// Cel level profile for the AGB host-cel titles (settings key "cel_level"):
// 0 = off, 1..11 strength, default 3. The level selects the compose shader's
// OBJ colour-band count; fewer bands = stronger cel. The legacy boolean "cel"
// key migrates without changing the picture: 1 used 12 bands (level 3) and
// any value >= 2 used 8 bands (level 7).
inline constexpr int cel_level_default=3;
inline constexpr int cel_level_max=11;
constexpr int resolve_cel_level(bool has_level,int level,bool has_legacy,int legacy) noexcept {
  if(has_level) return level<0?0:(level>cel_level_max?cel_level_max:level);
  if(has_legacy) return legacy<=0?0:(legacy==1?cel_level_default:7);
  return cel_level_default;
}
// Band counts per level; keep in sync with the table in agb_native_layers_shader.h fs_compose.
constexpr float cel_bands(int level) noexcept {
  switch(level<0?0:(level>cel_level_max?cel_level_max:level)){
    case 1: return 16.f; case 2: return 14.f; case 3: return 12.f; case 4: return 11.f;
    case 5: return 10.f; case 6: return 9.f; case 7: return 8.f; case 8: return 7.f;
    case 9: return 6.f; case 10: return 5.f; case 11: return 4.f; default: return 0.f;
  }
}
} // namespace nimbus::sagas
