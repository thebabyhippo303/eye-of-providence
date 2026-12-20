// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// Check input contracts on two viewport sizes, 1920 × 1080 and 1280 × 960.
// Expected controller events are defined independently of the production mapping.
// The following cases run for each reference profile.
//   A  NO CONTROLLER CONNECTED (a phone; touch only): the on-screen stick (if the game's default layout shows one) pushed to 90 % in 8 directions: the touch layer's stick values have the right
//      sign and size; for PSP games the pad the host receives (psp::Engine::next_field, the same object the renderer hands the host) carries the
//      analogue values and the "stick navigates menus" request; then the HOST's own menu step (host-n6/nimbushost_psp_nav.h, the code the PSP host
//      runs outside fights) must turn a cardinal push into that D-pad direction and a diagonal into one of its two directions, for every PSP game
//      whose menus ignore the nub (a row in the host's table). Ridge Racer 2's menus read the nub themselves (TOUCH-LOG 2026-11-10 01:1x, runs
//      o-nub / m-nubup / c-nubr): for it the analogue values must reach full deflection on the pushed axis.
//   B  the on-screen D-pad, four arms: the matching direction (PSP: in the host's pad).
//   C  every face / shoulder / START / SELECT button of the default layout: the game button it must send (PSP: in the host's pad).
//   R  racing profile (a game with kGameRaceTouch): while driving the steering sends X only, proportional to the thumb's slide (half the full-lock
//      slide -> about half lock), and nothing for a vertical slide; with "driving" unknown, X only; in menus (A above) both axes (the menus read the nub).
//   D  the Nimbus menu open: touch sends nothing.  E  touch hidden because a physical pad is connected: touch sends nothing, and for PSP games
//      the physical pad (psp_input.hpp desktop_feed, as psp_poll calls it) still moves the nub, the D-pad and Cross.
//   L  (2.2 TOUCH) a game's own layouts (touch_layouts.hpp; Naruto Ultimate Ninja 5 first, then Infinite World and BT3): a game whose kUses row says
//      ownLayout HAS its own layout (and a layout needs such a row), and every layout of every game with a row, on phone (20.2:9, 20:9, 19.5:9, 21:9),
//      handheld (RP5 16:9, RG Slide 4:3) and tablet (16:10, 4:3) shapes: every pad function and chord of its kUses row comes from shown controls (U);
//      no two shown controls' hit areas overlap (android_touch.hpp's own areas); every shown control lies in the safe area (3 % H from each edge,
//      rounded corners of radius 10 % H, on phones a camera cut-out band at both short edges); each control sends what its row says; the D-pad uses
//      the layout's diagonal threshold; a second finger on a held button re-presses it; the table is sound (unique slots and keys, exact-id lookup
//      only, no symbol byte where the Controls page shows a name). Counted in the game's own entry.
//   U  (2.2 TOUCH parity pass) every game: ONE table (kUses) of the pad functions and chords the game uses; all of them must come out of the HOST's
//      pad from the touch controls the game shows by default (phone, RP5, RG Slide; racing: menus and driving, gearbox switch off and on); a game
//      of kGames or of input_map.hpp's kGameRows without a row fails (record USES, not a game entry).
//   F  (2.2 MENU) the fast-forward pill of every game on the eight shapes of L: shown where fast-forward is allowed (racing: menus only), clear of
//      every other shown control, sends nothing, held until the finger lifts or slides away, dead where fast-forward is off, saved-layout safe.
// Record: JSON "nimbus.touchgate.v1" (path = argv[1], default stdout) with per-game checks and failures; exit 1 on any failure.
// Build/run: renderer/base/tests/touch_gate/run_touch_gate.sh (SAGAS_DIR selects the header directory under test, default the tree).
#include <SDL3/SDL_events.h>
#include <imgui.h>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <cmath>
#include <string>
#include <vector>
#include <map>
#include <utility>
#include "android_touch.hpp"
extern "C" {
#include "nimbushost_psp_nav.h"
#if __has_include("nimbus_psp_race_info.h")
#include "nimbus_psp_race_info.h"
#endif
}
#include <cstddef>
using T = nimbus::sagas::AndroidTouch;
namespace psp = nimbus::sagas::psp;
namespace input = nimbus::sagas::input;

struct GameRow { const char* id; const char* name; };
static const GameRow kGames[] = {
  {"GD7E70", "Budokai (GC)"}, {"GZ3E70", "Budokai 2 (GC)"}, {"GZEE70", "Sagas (GC)"}, {"AZJE70", "Supersonic Warriors (GBA)"}, {"BDBE70", "Taiketsu (GBA)"},
  {"ULUS10537", "Tenkaichi Tag Team (PSP)"}, {"ULUS10234", "Shin Budokai Another Road (PSP)"}, {"ULUS10081", "Shin Budokai (PSP)"}, {"UCES00422", "Ridge Racer 2 (PSP)"},
  {"SLUS21842", "Infinite World (PS2)"}, {"SLUS21442", "Super Dragon Ball Z (PS2)"}, {"SLUS21678", "Budokai Tenkaichi 3 (PS2)"},
  {"SLES55605", "Naruto Shippuden Ultimate Ninja 5 (PS2)"}, {"NPJH50107", "Gundam vs Gundam NEXT PLUS (PSP)"}, {"NPHG00087", "Bleach Heat the Soul 7 (PSP)"},
  {"SLPS25499", "Yu Yu Hakusho Forever (PS2)"}};
// Whose menus read the nub themselves (no host stick->D-pad step needed): seen in the game, TOUCH-LOG.
static bool menus_read_nub(const char* id) { return !std::strcmp(id, "UCES00422"); }

struct Game { std::string id, name; int profile = -1; int checks = 0; std::vector<std::string> fail; };
static int g_layout_fail = 0, g_layout_checks = 0;
static Game* G = nullptr;
static void check(bool ok, const char* fmt, ...) {
  G->checks++;
  if (ok) return;
  char b[400]; va_list a; va_start(a, fmt); std::vsnprintf(b, sizeof b, fmt, a); va_end(a); G->fail.push_back(b);
}
static void ev(T& t, SDL_EventType ty, SDL_FingerID id, float x, float y, bool menu = false) {
  SDL_TouchFingerEvent e{}; e.type = ty; e.fingerID = id; e.x = x; e.y = y; t.event(e, menu);
}
static bool is_psp_sys(const char* id) { return input::system_of(id) == input::System::PSP; }
// Headers with and without the 2.0 racing profile both compile (the gate also runs on older copies).
template <class X> static auto feeds_psp_i(X& t, int) -> decltype(t.psp_bits()) { return t.psp_bits(); }
template <class X> static bool feeds_psp_i(X& t, long) { return t.is_psp(); }
static bool feeds_psp(T& t) { return feeds_psp_i(t, 0); }
template <class X> static auto set_driving_i(X& t, int v, int) -> decltype(t.driving = v, void()) { t.driving = v; }
template <class X> static void set_driving_i(X&, int, long) {}
static void set_driving(T& t, int v) { set_driving_i(t, v, 0); }
template <class X> static auto is_race_i(X& t, int) -> decltype(t.is_race()) { return t.is_race(); }
template <class X> static bool is_race_i(X&, long) { return false; }
static bool is_race(T& t) { return is_race_i(t, 0); }
template <class X> static auto set_hud_i(X& t, bool v, int) -> decltype(t.hudVariant = v, bool()) { t.hudVariant = v; t.apply_defaults(); return true; }
template <class X> static bool set_hud_i(X&, bool, long) { return false; }
static bool set_hud(T& t, bool v) { return set_hud_i(t, v, 0); }
// The pad the PSP host receives for this sample: the engine's field pad (touch = source 0). The request flag is set as psp_poll sets it (setting
// psp_stick_nav, default 1).
static psp::Pad host_pad(T& t) { t.pspin.set_nav(true); return t.pspin.next_field(); }
// The host's menu step over a few fields (not in a fight), as nph_nav_apply runs it: returns the union of D-pad bits pressed in fields 0..3.
static uint32_t host_nav(const char* id, const psp::Pad& p) {
  const NphNavRow* row = nph_nav_row(id);
  if (!row || !(p.flags & NPH_PAD_FLAG_NAV)) return 0;
  NphNav s{}; uint32_t got = 0;
  for (int f = 0; f < 4; f++) got |= nph_nav_step(&s, p.lx, p.ly, p.buttons);
  return got;
}
static const char* dname(int dx, int dy) {
  static char b[16]; std::snprintf(b, sizeof b, "%s%s", dy > 0 ? "up" : dy < 0 ? "down" : "", dx > 0 ? "right" : dx < 0 ? "left" : ""); return b;
}

// The touch HUD plan (renderer side): keep everything unless touch shown + Touch HUD + a race on screen; a value not proven = that element's game
// art MOVED (never hidden); all proven = hidden (drawn natively). Only for headers that have the touch HUD.
#if __has_include("touch_hud_plan.hpp")
// rpm_max (CAM's addition to the struct) and the dial's maximum: present only in headers that consume them; absent = the row fails.
template <class R> static auto set_rpm_max_i(R& r, float v, int) -> decltype(r.rpm_max = v, void()) { r.rpm_max = v; }
template <class R> static void set_rpm_max_i(R&, float, long) {}
template <class R> static void set_rpm_max(R& r, float v) { set_rpm_max_i(r, v, 0); }
template <class X> static auto dial_max_i(X& t, int) -> decltype(t.dial_max()) { return t.dial_max(); }
template <class X> static float dial_max_i(X&, long) { return -1.f; }
template <class X> static float dial_max(X& t) { return dial_max_i(t, 0); }
template <class R> static auto rpm_max_off_i(int) -> decltype(&R::rpm_max, std::size_t()) { static const R r{}; return std::size_t(reinterpret_cast<const char*>(&r.rpm_max) - reinterpret_cast<const char*>(&r)); }
template <class R> static std::size_t rpm_max_off_i(long) { return std::size_t(-1); }
template <class X> static auto hud_plan_rows_i(X& t, ImVec2 size, float W, float H, int) -> decltype(t.hud_plan(size), void()) {
  namespace th = nimbus::sagas::touchhud;
  t.race = {}; check(!t.hud_plan(size).active, "%gx%g touch HUD: active without race values", W, H);
  t.race.valid = th::kState | th::kKmh; t.race.state = th::kInRace | th::kDriving; t.race.kmh = 123;
  th::Plan p = t.hud_plan(size);
  check(p.active && p.mode[th::kTach] == th::kMove && p.mode[th::kNitro] == th::kMove && p.mode[th::kPosition] == th::kMove && p.mode[th::kMap] == th::kMove && p.mode[th::kMsg] == th::kKeep && p.mode[th::kTimer] == th::kKeep,
        "%gx%g touch HUD: speed only -> tach / nitro / position must be MOVED, messages + timer kept", W, H);
  t.race.valid = 0x1fffu; p = t.hud_plan(size);
  check(p.mode[th::kTach] == th::kHide && p.mode[th::kNitro] == th::kHide && p.mode[th::kPosition] == th::kHide && p.mode[th::kTimes] == th::kHide && p.mode[th::kLapTime] == th::kHide && p.mode[th::kMsg] == th::kKeep,
        "%gx%g touch HUD: all values proven -> those groups hidden (drawn natively)", W, H);
  // CAM's values as the host c8 fills them tonight (valid 0x13ef: no nitrous, checkpoint, countdown, top speed yet; CAM-LOG 04:46)
  t.race = {}; t.race.size = 96; t.race.version = 1; t.race.valid = 0x13efu; t.race.state = th::kInRace | th::kDriving; t.race.kmh = 177; t.race.rpm = 6900; t.race.rpm_red = 7500;
  set_rpm_max(t.race, 9000.f); t.race.gear = 5; t.race.position = 9; t.race.cars = 12; t.race.lap = 1; t.race.laps = 3; t.race.lap_ms = 18460; t.race.total_ms = 18460; t.race.record_ms = 64398;
  p = t.hud_plan(size);
  check(p.active && p.mode[th::kTach] == th::kHide && p.mode[th::kPosition] == th::kHide && p.mode[th::kTimes] == th::kHide && p.mode[th::kLapTime] == th::kHide,
        "%gx%g touch HUD, CAM values (0x13ef): dial and info drawn natively -> tach / position / times / lap time hidden", W, H);
  check(p.mode[th::kNitro] == th::kMove && p.mode[th::kMap] == th::kMove && p.mode[th::kMsg] == th::kKeep && p.mode[th::kTimer] == th::kKeep,
        "%gx%g touch HUD, CAM values (0x13ef): nitrous not valid -> the game's tanks MOVED onto NITRO; map moved; timer + messages kept", W, H);
  check(dial_max(t) == 9000.f, "%gx%g touch HUD: the dial's maximum must be the host's rpm_max (9000), got %.0f", W, H, dial_max(t));
  t.race.valid |= th::kNitroV; t.race.nitro_full = 2; t.race.nitro_fill = .5f; p = t.hud_plan(size);
  check(p.mode[th::kNitro] == th::kHide, "%gx%g touch HUD: nitrous valid -> the tanks hidden (lights drawn natively)", W, H);
  t.configure(true, true, true); check(!t.hud_plan(size).active, "%gx%g touch HUD: a pad connected (touch hidden) must give the game's HUD", W, H); t.configure(true, true, false);
  t.hudVariant = false; check(!t.hud_plan(size).active, "%gx%g touch HUD: setting off must give the game's HUD", W, H); t.hudVariant = true;
  t.race = {}; }
#endif
template <class X> static void hud_plan_rows_i(X&, ImVec2, float, float, long) {}
template <class X> static void hud_plan_rows(X& t, ImVec2 size, float W, float H) { hud_plan_rows_i(t, size, W, H, 0); }
// The renderer's mirror of the host's race values must have CAM's exact layout (the export copies bytes).
static void race_layout_rows() {
#if __has_include("touch_hud_plan.hpp") && __has_include("nimbus_psp_race_info.h")
  using M = nimbus::sagas::touchhud::RaceInfo; Game g; g.id = "LAYOUT"; g.name = "race values layout"; G = &g;
  check(sizeof(M) == sizeof(NimbusPspRaceInfo), "mirror size %zu vs host %zu", sizeof(M), sizeof(NimbusPspRaceInfo));
#define OFF(f) check(offsetof(M, f) == offsetof(NimbusPspRaceInfo, f), "field " #f " at %zu in the mirror, %zu in the host struct", offsetof(M, f), offsetof(NimbusPspRaceInfo, f))
  OFF(size); OFF(version); OFF(valid); OFF(state); OFF(kmh); OFF(top_kmh); OFF(rpm); OFF(rpm_red); OFF(gear); OFF(nitro_full); OFF(nitro_fill); OFF(position); OFF(cars);
  OFF(lap); OFF(laps); OFF(lap_ms); OFF(total_ms); OFF(record_ms); OFF(checkpoint_s); OFF(countdown);
#undef OFF
  check(rpm_max_off_i<M>(0) == offsetof(NimbusPspRaceInfo, rpm_max), "field rpm_max: missing in the mirror or at another offset (%zu vs %zu)", rpm_max_off_i<M>(0), offsetof(NimbusPspRaceInfo, rpm_max));
  std::printf("%-10s %-34s           checks %4d  failed %zu\n", "LAYOUT", "race values (host struct vs mirror)", g.checks, g.fail.size());
  for (const auto& f : g.fail) std::printf("   FAIL %s\n", f.c_str());
  g_layout_fail = int(g.fail.size()); g_layout_checks = g.checks;
#endif
}
// ---- O (2.0 FIN, found on the RP5 2026-11-10: in layout A with the shift buttons on, SHIFT DOWN lay half under BRAKE): in the racing profile no two
// controls that are SHOWN together may overlap, in both layout variants (A and the touch HUD's T1), with the shift buttons off and on, while
// driving (race set), in menus (menu set) and with the game state unknown (both sets). Footprint = the drawn shape (round: r; pills and the
// steering track: the shape's rectangle; T1: GAS is the rev dial, drawn to 1.30 r; the steering knob stands 1.24 x above the track). The T1 info
// block (hbX..) counts as a rectangle. Only for headers that have the racing profile and the shift switch.
struct Foot { float x, y, hx, hy; bool round; };
static float foot_gap(const Foot& a, const Foot& b) {   // > 0: apart by that many pixels; <= 0: they overlap
  if (a.round && b.round) return std::hypot(a.x - b.x, a.y - b.y) - a.hx - b.hx;
  if (!a.round && !b.round) return std::max(std::abs(a.x - b.x) - a.hx - b.hx, std::abs(a.y - b.y) - a.hy - b.hy);
  const Foot& c = a.round ? a : b; const Foot& r = a.round ? b : a;
  const float dx = std::max(std::abs(c.x - r.x) - r.hx, 0.f), dy = std::max(std::abs(c.y - r.y) - r.hy, 0.f);
  return std::hypot(dx, dy) - c.hx;
}
template <class X> static auto overlap_rows_i(X& t, ImVec2 size, float W, float H, int) -> decltype(t.raceShift = true, t.hudVariant = true, t.hbW, t.race_shown(0), void()) {
  if (!t.is_race()) return;
  const bool shift0 = t.raceShift;
  for (int hv = 0; hv < 2; hv++) for (int sh = 0; sh < 2; sh++) for (int drv : {1, 0, -1}) {
    t.hudVariant = hv != 0; t.apply_defaults(); t.raceShift = sh != 0; t.driving = drv; t.lastSize = {0, 0}; t.layout_for(size);
    std::vector<std::pair<int, Foot>> fs;
    for (int i = 0; i < X::kSlots; i++) {
      if (!t.in_play(i) || !t.shown(i)) continue;
      const auto& c = t.controls[i]; const ImVec2 a = X::shape(c); const float r = c.r * H, k = (hv && i == 2) ? 1.30f : 1.f;
      Foot f{c.x * W, c.y * H, r * a.x * k, r * a.y * k, a.x == a.y};
      if (i == X::kStick) f.hy = r * a.y * 1.24f;
      fs.push_back({i, f});
    }
    if (hv && t.hbW > 0 && t.hbH > 0) fs.push_back({-1, Foot{(t.hbX + .5f * t.hbW) * W, (t.hbY + .5f * t.hbH) * H, .5f * t.hbW * W, .5f * t.hbH * H, false}});
    for (size_t p = 0; p < fs.size(); p++) for (size_t q = p + 1; q < fs.size(); q++) {
      const float g = foot_gap(fs[p].second, fs[q].second);
      auto nm = [&](int i) { return i < 0 ? "info block" : (t.controls[i].name && t.controls[i].name[0]) ? t.controls[i].name : i == X::kDPad ? "D-pad" : i == X::kBall ? "menu button" : "?"; };
      check(g >= 0.f, "%gx%g racing layout %s, shift %s, driving %d: %s (slot %d) and %s (slot %d) overlap by %.0f px", W, H, hv ? "T1" : "A", sh ? "on" : "off", drv,
            nm(fs[p].first), fs[p].first, nm(fs[q].first), fs[q].first, -g);
    }
  }
  t.raceShift = shift0; t.driving = 0;
}
template <class X> static void overlap_rows_i(X&, ImVec2, float, float, long) {}
template <class X> static void overlap_rows(X& t, ImVec2 size, float W, float H) { overlap_rows_i(t, size, W, H, 0); }
// The following table lists required controls by game.
// Cross-check each supported input profile against this list.
// Every function of the
// row must come out of the HOST's pad from the touch controls the game shows (its default layout on a phone, the RP5 and the RG Slide; a game with
// its own layouts: every layout on the eight screens of section L; Ridge Racer 2: in menus and while driving, manual gearbox switch off and on), and
// every chord (inputs held together) from at most two shown controls held at once (two thumbs; kThree: three fingers, for a menu code or a move the
// game's layout keeps on an optional button), with no other button in it.
// The host's pad per console: GameCube = the GameCube-shaped word (input_map.hpp:64; live_graphics.cpp:691 takes its 16-bit cut), main stick and
// C-stick; GBA = keys_from_pad (host-n6/nimbushost-agb-native.c:54-61); PSP = psp::Engine::next_field (psp_input.hpp; macros included: four fields);
// PS2 = ps2gfx_live_pad_port's DualShock mapping (host-n6/nimbushost_ps2_gfx.c:76-97, with its rule at :88 that L2 drops L1 and R2 drops R1) of the
// word NIMBUS_PS2_TOUCH_BITS makes (ps2_word), main stick = left analog, the C-stick slot = right analog.
enum : unsigned { fUp = 1u << 0, fDown = 1u << 1, fLeft = 1u << 2, fRight = 1u << 3, fLsU = 1u << 4, fLsD = 1u << 5, fLsL = 1u << 6, fLsR = 1u << 7,
  fRsU = 1u << 8, fRsD = 1u << 9, fRsL = 1u << 10, fRsR = 1u << 11, fA = 1u << 12, fB = 1u << 13, fX = 1u << 14, fY = 1u << 15, fL = 1u << 16, fR = 1u << 17,
  fL2 = 1u << 18, fR2 = 1u << 19, fL3 = 1u << 20, fR3 = 1u << 21, fZ = 1u << 22, fStart = 1u << 23, fSelect = 1u << 24, kThree = 1u << 31,
  fDpad = fUp | fDown | fLeft | fRight, fLs = fLsU | fLsD | fLsL | fLsR, fRs = fRsU | fRsD | fRsL | fRsR };
static std::string fn_names(unsigned m, input::System sy) {
  const bool ps = sy == input::System::PSP || sy == input::System::PS2, ps2 = sy == input::System::PS2;
  const char* n[25] = {"D-pad up", "D-pad down", "D-pad left", "D-pad right", ps2 ? "left stick up" : ps ? "nub up" : "stick up", ps2 ? "left stick down" : ps ? "nub down" : "stick down",
    ps2 ? "left stick left" : ps ? "nub left" : "stick left", ps2 ? "left stick right" : ps ? "nub right" : "stick right", ps2 ? "right stick up" : "C-stick up", ps2 ? "right stick down" : "C-stick down",
    ps2 ? "right stick left" : "C-stick left", ps2 ? "right stick right" : "C-stick right", ps ? "Cross" : "A", ps ? "Circle" : "B", ps ? "Square" : "X", ps ? "Triangle" : "Y", ps2 ? "L1" : "L", ps2 ? "R1" : "R",
    "L2", "R2", "L3", "R3", "Z", "START", "SELECT"};
  std::string o; for (int b = 0; b < 25; b++) if (m >> b & 1u) { if (!o.empty()) o += " + "; o += n[b]; } return o.empty() ? "-" : o; }
struct Uses { const char* game; unsigned fns; unsigned chords[12]; bool ownLayout; };
static const Uses kUses[] = {
  // Budokai, GameCube (TOUCH-CONTROLS.md:23, 39-42: the GameCube manual, GameFAQs): stick or D-pad, A punch, B guard, X ki blast, Y kick, R punch + kick, L + R transform, START
  {"GD7E70", fDpad | fLs | fA | fB | fX | fY | fL | fR | fStart, {fL | fR}, false},
  // Budokai 2, GameCube (TOUCH-CONTROLS.md:24, 42-43): the same scheme
  {"GZ3E70", fDpad | fLs | fA | fB | fX | fY | fL | fR | fStart, {fL | fR}, false},
  // Sagas, GameCube (TOUCH-CONTROLS.md:25, 43-46): stick moves, D-pad menus, A jump, B punch, Y kick, X blast (held while moving), L lock-on, Z teleport, R + A power up, START; C-stick unused
  {"GZEE70", fDpad | fLs | fA | fB | fX | fY | fL | fR | fZ | fStart, {fR | fA, fX | fLsR}, false},
  // Supersonic Warriors, GBA (TOUCH-CONTROLS.md:26, 46-49): D-pad, A heavy, B light, L teleport with a direction, R held charge, R + A, R + B, A + B, START, SELECT
  {"AZJE70", fDpad | fA | fB | fL | fR | fStart | fSelect, {fR | fA, fR | fB, fA | fB, fL | fRight, fL | fLeft}, false},
  // Taiketsu, GBA (TOUCH-CONTROLS.md:27, 49-51): 8-way D-pad (diagonal holds), B / A light, L / R heavy, L + R charge, START, SELECT; SELECT + L + B is an unlock code (three fingers)
  {"BDBE70", fDpad | fA | fB | fL | fR | fStart | fSelect, {fL | fR, fDown | fRight, fDown | fLeft, kThree | fSelect | fL | fB}, false},
  // Tenkaichi Tag Team, PSP (the game's Battle Guide): nub, D-pad, L, the four faces,
  // START, SELECT; Circle + Triangle (TPT), L + Cross (DDS), L + SELECT fusion; union ability (L + nub down + Circle) and Potara (L + nub up + SELECT)
  // Hidden buttons do not participate in the Tag Team layout.
  {"ULUS10537", fDpad | fLs | fA | fB | fX | fY | fL | fStart | fSelect, {fB | fY, fL | fA, fL | fSelect, kThree | fL | fB | fLsD, kThree | fL | fSelect | fLsU}, false},
  // Shin Budokai - Another Road, PSP (16:48 S3): stick or D-pad, Square rush, Triangle smash, Circle blast (+ a direction: specials, Down
  // transform, Up ultimate), Cross guard, L gather ki, R aura burn, START
  {"ULUS10234", fDpad | fLs | fA | fB | fX | fY | fL | fR | fStart, {fB | fDown, fB | fUp, fB | fLeft, fB | fRight}, false},
  {"ULUS10081", fDpad | fLs | fA | fB | fX | fY | fL | fR | fStart, {fB | fDown, fB | fUp, fB | fLeft, fB | fRight}, false},   // Shin Budokai, PSP: the same scheme (S3)
  // Ridge Racer 2, PSP (54, 205-208; the 2.0 racing profile): nub (steering; the menus read it), Cross gas / OK, Square
  // brake, Triangle back / shift up, Circle shift down (manual gearbox), L view, R nitro, START, SELECT; gas + steering, gas + nitro (+ steering)
  {"UCES00422", fLs | fA | fB | fX | fY | fL | fR | fStart | fSelect, {fA | fLsR, fA | fLsL, fA | fR, kThree | fA | fR | fLsR}, false},
  // Infinite World, PS2 (S5): D-pad or left stick, Square punch, Triangle kick, Circle ki, Cross guard, L1 charge, R1 dash, L2 attack through, R2 heavy,
  // START, SELECT; punch + guard and ki + guard throws, guard + L1 aura guard, Down / Up + ki transform / ultimate, forward / back + guard counter
  {"SLUS21842", fDpad | fLs | fA | fB | fX | fY | fL | fR | fL2 | fR2 | fStart | fSelect, {fX | fA, fB | fA, fA | fL, fB | fDown, fB | fUp, fA | fLeft, fA | fRight}, true},
  // Super Dragon Ball Z, PS2 (S6, its manual): D-pad or left stick, Cross block, Circle jump, Square light, Triangle heavy, Square + Triangle throw,
  // R1 / R2 dash attacks, L1 throw, L2 dash, START
  {"SLUS21442", fDpad | fLs | fA | fB | fX | fY | fL | fR | fL2 | fR2 | fStart, {fX | fY}, false},
  // Budokai Tenkaichi 3, PS2 (S7, the decompilation): left stick and D-pad, the four faces, L1 lock-on, L2 charge, R1 / R2 ascend / descend, R3
  // transform (+ a direction), L3 + R3 member switch, right stick left / right, SELECT, START; L2 + Triangle (+ Up / Down) Blast 2 / Ultimate, L2 +
  // Circle (+ Up) Blast 1, L2 + Cross
  {"SLUS21678", fDpad | fLs | fRsL | fRsR | fA | fB | fX | fY | fL | fR | fL2 | fR2 | fR3 | fStart | fSelect,
   {fL3 | fR3, fL2 | fY, fL2 | fY | fUp, fL2 | fY | fDown, fL2 | fB, fL2 | fB | fUp, fL2 | fA, fR3 | fLeft, fR3 | fUp, fR3 | fRight, fR3 | fDown}, true},
  // Naruto Shippuden UN5, PS2: every button but L3, both sticks, the D-pad; guard (L2) + Left / Right dodge, Back + Circle throw,
  // Up / Down + Cross side jump, both sticks spun together (the Turn contest), L2 + stick dash (Master Mode)
  {"SLES55605", fDpad | fLs | fRs | fA | fB | fX | fY | fL | fR | fL2 | fR2 | fR3 | fStart | fSelect,
   {fL2 | fLeft, fL2 | fRight, fB | fLeft, fB | fRight, fA | fUp, fA | fDown, fLsR | fRsR, fL2 | fLsU}, true},
  // Gundam vs. Gundam NEXT PLUS, PSP: same shared fighter touch profile as the other non-racing PSP games (kGamePspTouch).
  // No move-list survey is in the tree yet, so this row claims only the buttons that profile shows, and no chords.
  {"NPJH50107", fDpad | fLs | fA | fB | fX | fY | fL | fR | fStart, {}, false},
  {"NPHG00087", fDpad | fLs | fA | fB | fX | fY | fL | fR | fStart, {}, false},
  // YYH: controller settings (操作設定) default to Square weak, Triangle strong, Cross guard, Circle special, L1 transform, R1 sidestep.
  // Both L2 and R2 are assignable in that screen; SELECT resets and START confirms. The move and chord survey is still open.
  {"SLPS25499", fDpad | fLs | fA | fB | fX | fY | fL | fR | fL2 | fR2 | fStart | fSelect, {}, false}};
static const Uses* uses_of(const char* id) { for (const auto& u : kUses) if (!std::strcmp(u.game, id)) return &u; return nullptr; }
#if __has_include("touch_layouts.hpp")
static bool has_own_layout(const char* id) { return nimbus::sagas::touchlayout::for_game(id) != nullptr; }
#else
static bool has_own_layout(const char*) { return false; }
#endif
// The touch layer's word as a PS2 game receives it: ps2_graphics_hooks.hpp NIMBUS_PS2_TOUCH_BITS, then the 16-bit cut of live_graphics.cpp:691.
static unsigned ps2_word(unsigned b) {
  if (b & 0x20000u) b |= 0x100u; if (b & 0x40000u) b |= 0x200u; if (b & 0x80000u) b |= 0x400u; if (b & 0x100000u) b |= 0x800u;
  if (b & 0x1000000u) b |= 0x2000u; if (b & 0x2000000u) b |= 0x4000u; return b & 0xFFFFu; }
static unsigned stick_fns(int x, int y, unsigned u, unsigned d, unsigned l, unsigned r) { unsigned f = 0; if (x >= 90) f |= r; if (x <= -90) f |= l; if (y >= 90) f |= u; if (y <= -90) f |= d; return f; }
static unsigned host_fns(T& t, input::System sy) {   // what the host's pad holds now, as pad functions of the game's console
  unsigned f = 0;
  if (sy == input::System::PSP) {   // the PSP games and the racing profile feed psp::Engine; the PS2 games share its profile but not its pad
    std::uint32_t b = 0; psp::Pad p0{};
    for (int k = 0; k < 4; k++) { const psp::Pad p = host_pad(t); b |= p.buttons; if (!k) p0 = p; }
    const std::pair<std::uint32_t, unsigned> m[] = {{psp::CROSS, fA}, {psp::CIRCLE, fB}, {psp::SQUARE, fX}, {psp::TRIANGLE, fY}, {psp::LTRIGGER, fL}, {psp::RTRIGGER, fR},
      {psp::START, fStart}, {psp::SELECT, fSelect}, {psp::UP, fUp}, {psp::DOWN, fDown}, {psp::LEFT, fLeft}, {psp::RIGHT, fRight}};
    for (const auto& q : m) if (b & q.first) f |= q.second;
    return f | stick_fns(int(p0.lx) - 128, 128 - int(p0.ly), fLsU, fLsD, fLsL, fLsR); }
  const unsigned w = sy == input::System::PS2 ? ps2_word(t.buttons) : (t.buttons & 0xFFFFu);
  if (sy == input::System::GBA) {   // keys_from_pad
    if (w & 0x100u) f |= fA; if (w & 0x200u) f |= fB; if (w & 0x10u) f |= fSelect; if (w & 0x1000u) f |= fStart; if (w & 0x20u) f |= fR; if (w & 0x40u) f |= fL;
    if ((w & 2u) || t.sx > 40) f |= fRight; if ((w & 1u) || t.sx < -40) f |= fLeft; if ((w & 8u) || t.sy > 40) f |= fUp; if ((w & 4u) || t.sy < -40) f |= fDown; return f; }
  if (w & 8u) f |= fUp; if (w & 4u) f |= fDown; if (w & 1u) f |= fLeft; if (w & 2u) f |= fRight;
  if (w & 0x100u) f |= fA; if (w & 0x200u) f |= fB; if (w & 0x400u) f |= fX; if (w & 0x800u) f |= fY; if (w & 0x1000u) f |= fStart;
  if (sy == input::System::PS2) {   // ps2gfx_live_pad_port
    if (w & 0x10u) f |= fSelect; if (w & 0x2000u) f |= fL2; if (w & 0x4000u) f |= fR2; if (w & 0x8000u) f |= fL3; if (w & 0x80u) f |= fR3;
    if ((w & 0x40u) && !(w & 0x2000u)) f |= fL; if ((w & 0x20u) && !(w & 0x4000u)) f |= fR;
  } else { if (w & 0x10u) f |= fZ; if (w & 0x40u) f |= fL; if (w & 0x20u) f |= fR; }
  return f | stick_fns(t.sx, t.sy, fLsU, fLsD, fLsL, fLsR) | stick_fns(t.cx, t.cy, fRsU, fRsD, fRsL, fRsR); }
// A finger on a control: a button at its centre; the D-pad at .70 r on one of its eight directions; a stick pushed to .95 r in one of four.
struct Src { int slot, mode; };
static void put(T& t, const Src& s, SDL_FingerID id, float W, float H) {
  const auto& c = t.controls[s.slot];
  if (s.slot == T::kDPad) { static const float d[9][2] = {{0, 0}, {0, 1}, {0, -1}, {-1, 0}, {1, 0}, {-.7071f, .7071f}, {.7071f, .7071f}, {-.7071f, -.7071f}, {.7071f, -.7071f}};
    ev(t, SDL_EVENT_FINGER_DOWN, id, c.x + d[s.mode][0] * .70f * c.r * H / W, c.y - d[s.mode][1] * .70f * c.r); return; }
  if (s.slot == T::kStick || s.slot == T::kCStick) { static const float d[5][2] = {{0, 0}, {0, 1}, {0, -1}, {-1, 0}, {1, 0}};
    ev(t, SDL_EVENT_FINGER_DOWN, id, c.x, c.y); ev(t, SDL_EVENT_FINGER_MOTION, id, c.x + d[s.mode][0] * .95f * c.r * H / W, c.y - d[s.mode][1] * .95f * c.r); return; }
  ev(t, SDL_EVENT_FINGER_DOWN, id, c.x, c.y); }
static unsigned hold(T& t, const Src* s, int n, input::System sy, float W, float H) {   // those fingers down together: the host's functions
  t.clear(); for (int k = 0; k < n; k++) put(t, s[k], SDL_FingerID(60 + k), W, H);
  t.sample(false); const unsigned f = host_fns(t, sy);
  for (int k = 0; k < n; k++) ev(t, SDL_EVENT_FINGER_UP, SDL_FingerID(60 + k), .5f, .5f);
  t.sample(false); t.clear(); return f; }
struct Reach { unsigned fns = 0, chordOk = 0; };   // chordOk bit k: chord k of the row came out
static void reach(T& t, const Uses& u, input::System sy, float W, float H, Reach& r) {
  std::vector<Src> src; std::vector<unsigned> one;
  for (int i = 0; i < T::kSlots; i++) {
    if (i == T::kBall || i == T::kGfx || !t.in_play(i) || !t.shown(i)) continue;
    const int modes = i == T::kDPad ? 8 : (i == T::kStick || i == T::kCStick) ? 4 : 0;
    for (int m = modes ? 1 : 0; m <= modes; m++) { const Src s{i, m}; src.push_back(s); one.push_back(hold(t, &s, 1, sy, W, H)); r.fns |= one.back(); } }
  for (int k = 0; k < 12 && u.chords[k]; k++) {
    if (r.chordOk >> k & 1u) continue;
    const unsigned want = u.chords[k] & ~kThree; const bool three = (u.chords[k] & kThree) != 0;
    auto clean = [&](unsigned f) { return (f & want) == want && !(f & ~want & ~(fLs | fRs)); };
    std::vector<size_t> cand; for (size_t j = 0; j < src.size(); j++) if ((one[j] & want) && !(one[j] & ~want & ~(fLs | fRs))) cand.push_back(j);
    bool ok = false;
    for (size_t a = 0; !ok && a < cand.size(); a++) ok = clean(one[cand[a]]);
    for (size_t a = 0; !ok && a < cand.size(); a++) for (size_t b = a + 1; !ok && b < cand.size(); b++) {
      if (src[cand[a]].slot == src[cand[b]].slot || ((one[cand[a]] | one[cand[b]]) & want) != want) continue;
      const Src s2[2] = {src[cand[a]], src[cand[b]]}; ok = clean(hold(t, s2, 2, sy, W, H)); }
    for (size_t a = 0; !ok && three && a < cand.size(); a++) for (size_t b = a + 1; !ok && b < cand.size(); b++) for (size_t c = b + 1; !ok && c < cand.size(); c++) {
      const Src& p = src[cand[a]]; const Src& q = src[cand[b]]; const Src& x = src[cand[c]];
      if (p.slot == q.slot || p.slot == x.slot || q.slot == x.slot || ((one[cand[a]] | one[cand[b]] | one[cand[c]]) & want) != want) continue;
      const Src s3[3] = {p, q, x}; ok = clean(hold(t, s3, 3, sy, W, H)); }
    if (ok) r.chordOk |= 1u << k; } }
static void uses_check(const Uses& u, input::System sy, const Reach& r, const char* where) {
  check((r.fns & u.fns) == u.fns, "%s: not reachable on touch: %s", where, fn_names(u.fns & ~r.fns, sy).c_str());
  for (int k = 0; k < 12 && u.chords[k]; k++) check((r.chordOk >> k & 1u) != 0, "%s: %s held together does not come out of %s shown controls", where, fn_names(u.chords[k] & ~kThree, sy).c_str(), (u.chords[k] & kThree) ? "three" : "two"); }
template <class X> static auto set_shift_i(X& t, bool v, int) -> decltype(t.raceShift = v, void()) { t.raceShift = v; }
template <class X> static void set_shift_i(X&, bool, long) {}
// The games without their own layouts: the default touch layout (section L does the games with layouts).
static void uses_rows(const GameRow& gr) {
  const Uses* u = uses_of(gr.id);
  check(u != nullptr, "%s has no row in the touch gate's kUses (the pad functions the game uses, from its controls research): every game must have one", gr.id);
  if (!u || has_own_layout(gr.id)) return;
  const input::System sy = input::system_of(gr.id);
  struct Screen { float W, H; const char* what; };
  static const Screen kS[] = {{2424, 1080, "Pixel 9a 20.2:9"}, {1920, 1080, "RP5 16:9"}, {1280, 960, "RG Slide 4:3"}};
  for (const Screen& sc : kS) {
    ImGui::GetIO().DisplaySize = {sc.W, sc.H}; T t; t.set_profile_for_game(gr.id); t.configure(true, true, false); t.lastSize = {0, 0}; t.layout_for({sc.W, sc.H});
    Reach r;
    if (is_race(t)) { for (int sh = 0; sh < 2; sh++) for (int drv : {0, 1}) { set_shift_i(t, sh != 0, 0); set_driving(t, drv); t.lastSize = {0, 0}; t.layout_for({sc.W, sc.H}); reach(t, *u, sy, sc.W, sc.H, r); }
      set_shift_i(t, false, 0); set_driving(t, 0); }
    else reach(t, *u, sy, sc.W, sc.H, r);
    char where[96]; std::snprintf(where, sizeof where, "%s default touch layout, %s", gr.id, sc.what); uses_check(*u, sy, r, where); }
  ImGui::GetIO().DisplaySize = {1920, 1080}; }
// The table itself: every game of kGames and of input_map.hpp's game table has a row, and every row is a game of kGames (its own record, as LAYOUT).
static int g_uses_fail = 0, g_uses_checks = 0;
static void uses_table_rows() {
  Game g; g.id = "USES"; g.name = "kUses table (all games)"; G = &g;
  for (const auto& gr : kGames) check(uses_of(gr.id) != nullptr, "%s: no kUses row", gr.id);
  for (const auto& r : input::kGameRows) { bool in = false; for (const auto& gr : kGames) in = in || !std::strcmp(gr.id, r.id);
    check(uses_of(r.id) != nullptr && in, "%s (input_map.hpp kGameRows): no kUses row or not in the gate's kGames: a new game needs both", r.id); }
  for (const auto& u : kUses) { bool in = false; for (const auto& gr : kGames) in = in || !std::strcmp(gr.id, u.game); check(in, "kUses row %s is not a game of kGames", u.game);
    check(u.fns != 0 && !(u.fns & kThree), "kUses row %s: no functions", u.game); }
  std::printf("%-10s %-34s           checks %4d  failed %zu\n", "USES", "used-functions table (15 games)", g.checks, g.fail.size());
  for (const auto& f : g.fail) std::printf("   FAIL %s\n", f.c_str());
  g_uses_fail = int(g.fail.size()); g_uses_checks = g.checks; }
// ---- L (2.2 TOUCH): per-game layouts (touch_layouts.hpp).
#if __has_include("touch_layouts.hpp")
namespace tl = nimbus::sagas::touchlayout;
struct Area { bool box; float x, y, hx, hy; };   // pixels: a circle (hx = radius) or a box (half sizes), exactly as android_touch.hpp's norm_dist / claim
template <class X> static auto ff_bit_i(int) -> decltype(X::kFFBit, 0u) { return X::kFFBit; }   // 2.2 MENU: the FAST-FORWARD pill's identity bit (0: a header without it)
template <class X> static unsigned ff_bit_i(long) { return 0u; }
template <class X> static auto ff_slot_i(int) -> decltype(X::kFF, 0) { return X::kFF; }
template <class X> static int ff_slot_i(long) { return -1; }
template <class X> static Area hit_area(const X& t, int i, float W, float H) {
  const auto& c = t.controls[i]; const float r = c.r * H, x = c.x * W, y = c.y * H;
  if (i == X::kDPad) return {false, x, y, 1.2f * r, 1.2f * r};                    // claim(): norm_dist < 1.2 (bit 0: no slop)
  const ImVec2 a = X::shape(c); const float slop = c.bit ? 1.12f : 1.f; const unsigned b = c.bit;
  const bool box = b == 0x1000u || b == X::kSelectBit || b == X::kGfxBit || (ff_bit_i<X>(0) && b == ff_bit_i<X>(0)) || b == 0x40u || b == 0x20u || b == 0x400u || b == 0x800u || b == X::kSteerBit;
  return {box, x, y, r * a.x * slop, r * a.y * slop}; }
static float area_gap(const Area& a, const Area& b) {   // > 0: apart by that many pixels; <= 0: overlap
  if (!a.box && !b.box) return std::hypot(a.x - b.x, a.y - b.y) - a.hx - b.hx;
  if (a.box && b.box) return std::max(std::abs(a.x - b.x) - a.hx - b.hx, std::abs(a.y - b.y) - a.hy - b.hy);
  const Area& c = a.box ? b : a; const Area& r = a.box ? a : b;
  const float dx = std::max(std::abs(c.x - r.x) - r.hx, 0.f), dy = std::max(std::abs(c.y - r.y) - r.hy, 0.f); return std::hypot(dx, dy) - c.hx; }
static std::vector<ImVec2> area_outline(const Area& a) {
  std::vector<ImVec2> p;
  if (!a.box) { for (int k = 0; k < 64; k++) p.push_back({a.x + std::cos(6.2831853f * k / 64) * a.hx, a.y + std::sin(6.2831853f * k / 64) * a.hx}); return p; }
  for (int k = 0; k <= 16; k++) { const float f = k / 16.f; p.push_back({a.x - a.hx + 2 * a.hx * f, a.y - a.hy}); p.push_back({a.x - a.hx + 2 * a.hx * f, a.y + a.hy}); p.push_back({a.x - a.hx, a.y - a.hy + 2 * a.hy * f}); p.push_back({a.x + a.hx, a.y - a.hy + 2 * a.hy * f}); }
  return p; }
static const char* safe_fault(const Area& a, float W, float H) {   // nullptr = inside the safe area
  const float m = .03f * H, rho = .10f * H;
  for (const ImVec2& q : area_outline(a)) {
    if (q.x < m || q.y < m || q.x > W - m || q.y > H - m) return "closer than 3 % of the height to an edge";
    for (int cx = 0; cx < 2; cx++) for (int cy = 0; cy < 2; cy++) {
      const float ax = cx ? W - rho : rho, ay = cy ? H - rho : rho;
      if ((cx ? q.x > ax : q.x < ax) && (cy ? q.y > ay : q.y < ay) && std::hypot(q.x - ax, q.y - ay) > rho) return "in a rounded display corner (radius 10 % H)"; }
    if (W / H >= 1.9f && q.y > .38f * H && q.y < .62f * H && (q.x < .10f * H || q.x > W - .10f * H)) return "in the camera cut-out band of a phone (middle 24 % of a short edge, 10 % H deep)";
  }
  return nullptr; }
static void ev_t(T& t, SDL_EventType ty, SDL_FingerID id, float x, float y, double sec) {
  SDL_TouchFingerEvent e{}; e.type = ty; e.fingerID = id; e.x = x; e.y = y; e.timestamp = Uint64(sec * 1e9); t.event(e, false); }
static bool has_ctl(const char* c) { for (; c && *c; c++) if ((unsigned char)*c < 32) return true; return false; }   // a caption's symbol bytes (1-4)
template <class X> static auto layout_rows_i(const GameRow& gr, int) -> decltype(std::declval<X&>().set_layout_variant(0), std::declval<X&>().lay(), void()) {
  const Uses* use = uses_of(gr.id); const bool must = use && use->ownLayout;
  const tl::GameLayouts* gl = tl::for_game(gr.id);
  if (!gl && !must) { X o; o.set_profile_for_game(gr.id); check(o.lay() == nullptr && o.dpadDiag == 0.f && o.repressSec == 0.f, "%s: no layout row, so the shared touch behaviour", gr.id); return; }
  // the table itself (checked under each game that has or needs a layout)
  int keys = 0; std::vector<std::string> seen;
  for (const auto& g : tl::kGameLayouts) {
    check(tl::for_game(g.game) == &g && g.count > 0 && g.variants, "layout table: %s has no usable row", g.game);
    for (int v = 0; v < g.count; v++) { const tl::Layout* L = g.variants[v]; check(L && L->key && L->key[0] && L->name && L->name[0] && L->theme && L->count > 0, "layout table: %s variant %d incomplete", g.game, v); if (!L) continue;
      for (const auto& s : seen) check(s != L->key, "layout table: key '%s' used twice (saved layouts would mix)", L->key);
      seen.push_back(L->key); keys++;
      check(L->dpad[1] > 0.f && L->dpad[1] < L->dpad[0] && L->dpad[0] < 1.f && L->dpad[3] > 0.f && L->dpad[3] < 1.f && L->dpad[4] >= 0.f && L->dpad[4] < 1.f && L->pictureAspect > 0.f && L->repressSec >= 0.f && L->repressSec < .2f, "layout %s: feel values out of range", L->key);
      unsigned used = 0;
      for (int k = 0; k < L->count; k++) { const auto& s = L->slots[k]; const bool ok = s.slot >= 0 && s.slot < X::kSlots && s.slot != X::kBall && s.slot != X::kGfx && s.slot != ff_slot_i<X>(0);
        check(ok && !(used >> s.slot & 1u), "layout %s: row %d slot %d out of range, the menu button / GFX, or used twice", L->key, k, int(s.slot)); if (ok) used |= 1u << s.slot;
        check(!has_ctl(s.label) && ((s.label && s.label[0]) || !has_ctl(s.caption)), "layout %s: row %d: a symbol byte in a label, or in the caption a slot without a label is named by (the Controls page shows that name)", L->key, k); } } }
  check(keys > 0, "layout table: empty");
  for (const char* g : {"SLES5560", "SLES556050", "SLUS55605", "sles55605", "", "SLES55606", "SLUS2184", "SLUS218420", "SLUS2167", "SLUS216780"}) check(tl::for_game(g) == nullptr, "layout lookup: look-alike id '%s' must get no layout", g);
  if (must) check(gl != nullptr, "%s must have its own touch layout (touch_layouts.hpp kGameLayouts; its kUses row says so)", gr.id);
  else check(false, "%s has its own touch layout but its kUses row does not say so (ownLayout): the layout must be designed from the game's used functions", gr.id);
  if (!gl) return;
  const input::System sy = input::system_of(gr.id);
  struct Screen { float W, H; const char* what; };
  static const Screen kScreens[] = {{2424, 1080, "Pixel 9a 20.2:9"}, {2400, 1080, "20:9 phone"}, {2340, 1080, "19.5:9 phone"}, {2520, 1080, "21:9 phone"},
                                     {1920, 1080, "RP5 16:9"}, {1280, 960, "RG Slide 4:3"}, {2560, 1600, "16:10 tablet"}, {2048, 1536, "4:3 tablet"}};
  for (int v = 0; v < gl->count; v++) {
    const tl::Layout* L = gl->variants[v];
    for (const Screen& sc : kScreens) {
      const float W = sc.W, H = sc.H; ImGui::GetIO().DisplaySize = {W, H}; const ImVec2 size{W, H};
      X t; t.set_profile_for_game(gr.id); t.set_layout_variant(v); t.configure(true, true, false); t.lastSize = {0, 0}; t.layout_for(size);
      check(t.lay() == L && t.layVariant == v, "%s %s: variant %d not selected", gr.id, sc.what, v);
      std::vector<int> shownIds; for (int i = 0; i < X::kSlots; i++) if (t.in_play(i) && t.shown(i)) shownIds.push_back(i);
      // (2) overlaps and (3) safe area
      for (size_t p = 0; p < shownIds.size(); p++) {
        const Area ap = hit_area(t, shownIds[p], W, H);
        if (const char* f = safe_fault(ap, W, H)) check(false, "%s %s %s: %s (slot %d) %s", gr.id, L->key, sc.what, t.controls[shownIds[p]].name, shownIds[p], f);
        for (size_t q = p + 1; q < shownIds.size(); q++) { const float g = area_gap(ap, hit_area(t, shownIds[q], W, H));
          check(g >= 0.f, "%s %s %s: hit areas of slot %d (%s) and slot %d (%s) overlap by %.1f px", gr.id, L->key, sc.what, shownIds[p], t.controls[shownIds[p]].name, shownIds[q], t.controls[shownIds[q]].name, -g); } }
      // (1) every used function and chord (section U's table) and (4) each control sends what its row says
      if (use) { Reach r; reach(t, *use, sy, W, H, r); char where[120]; std::snprintf(where, sizeof where, "%s %s %s", gr.id, L->key, sc.what); uses_check(*use, sy, r, where); }
      for (int i : shownIds) {
        if (i == X::kBall || i == X::kGfx || i == X::kDPad || i < 2) continue;
        const auto& c = t.controls[i]; int row = -1; for (int k = 0; k < L->count; k++) if (L->slots[k].slot == i) row = k;
        t.clear(); ev(t, SDL_EVENT_FINGER_DOWN, 32, c.x, c.y); t.sample(false); const unsigned b = t.buttons;
        if (row >= 0 && L->slots[row].send) check((b & L->slots[row].send) == L->slots[row].send, "%s %s %s: slot %d (%s) sends 0x%x, its row says 0x%x", gr.id, L->key, sc.what, i, c.name, b, L->slots[row].send);
        ev(t, SDL_EVENT_FINGER_UP, 32, c.x, c.y); t.sample(false); }
      // (5) the D-pad's cardinal bias is the layout's: a thumb at .8 r, 24 and 30 degrees above the right axis (both axes past the .28 engage, so the
      //     shared pad gives right+up at both); with the bias, right+up only when tan(angle) >= the layout's ratio (.50: 24 deg right, 30 deg right+up)
      if (t.shown(X::kDPad)) { const auto& c = t.controls[X::kDPad];
        for (float deg : {24.f, 30.f}) { const float a = deg * 3.14159265f / 180.f;
          t.clear(); ev(t, SDL_EVENT_FINGER_DOWN, 33, c.x + std::cos(a) * .8f * c.r * H / W, c.y - std::sin(a) * .8f * c.r); t.sample(false);
          const unsigned want = (L->dpad[4] <= 0.f || std::tan(a) >= L->dpad[4]) ? 0xAu : 0x2u;
          check((t.buttons & 0xFu) == want, "%s %s %s: D-pad %.0f degrees above right gives 0x%x, the layout's cardinal bias %.2f wants 0x%x", gr.id, L->key, sc.what, deg, t.buttons & 0xFu, L->dpad[4], want);
          ev(t, SDL_EVENT_FINGER_UP, 33, c.x, c.y); } }
      // (6) re-press: a second finger on a held button releases it for repressSec, then it is pressed again; one finger is unchanged
      if (L->repressSec > 0.f) for (int i : shownIds) if (i >= 2 && i <= 5) {
        const auto& c = t.controls[i]; t.clear(); const double t0 = 100.0;
        ev_t(t, SDL_EVENT_FINGER_DOWN, 40, c.x, c.y, t0); t.sample(false); const bool one = (t.buttons & t.send[i]) != 0;
        ev_t(t, SDL_EVENT_FINGER_DOWN, 41, c.x + .2f * c.r * H / W, c.y, t0 + .100); const bool gap0 = (t.buttons & t.send[i]) == 0;
        ev_t(t, SDL_EVENT_FINGER_MOTION, 41, c.x + .2f * c.r * H / W, c.y, t0 + .100 + .5 * L->repressSec); const bool gap1 = (t.buttons & t.send[i]) == 0;
        ev_t(t, SDL_EVENT_FINGER_MOTION, 41, c.x + .2f * c.r * H / W, c.y, t0 + .100 + 1.5 * L->repressSec); const bool again = (t.buttons & t.send[i]) != 0;
        check(one && gap0 && gap1 && again, "%s %s %s: second finger on slot %d: pressed %d, gap %d %d, pressed again %d", gr.id, L->key, sc.what, i, one, gap0, gap1, again);
        ev_t(t, SDL_EVENT_FINGER_UP, 40, c.x, c.y, t0 + 1); ev_t(t, SDL_EVENT_FINGER_UP, 41, c.x, c.y, t0 + 1); break; }
      // (8) the layout's own saved-layout key and a serialise / parse round trip
      check(t.layout_key_tag() && !std::strcmp(t.layout_key_tag(), L->key), "%s %s %s: key tag", gr.id, L->key, sc.what);
      { const std::string s0 = t.serialize(); X u; u.set_profile_for_game(gr.id); u.set_layout_variant(v); check(u.parse(s0) && u.serialize() == s0, "%s %s %s: saved layout round trip", gr.id, L->key, sc.what); }
    }
  }
  ImGui::GetIO().DisplaySize = {1920, 1080};
  // every other game: no layout, the old D-pad numbers, no re-press
  for (const GameRow& o : kGames) if (std::strcmp(o.id, gr.id) && !tl::for_game(o.id)) { X x; x.set_profile_for_game(o.id);
    check(!x.lay() && x.dpadK[0] == .28f && x.dpadK[1] == .22f && x.dpadK[2] == .16f && x.dpadK[3] == .40f && x.dpadDiag == 0.f && x.repressSec == 0.f, "%s: must keep the shared touch behaviour (no layout)", o.id); }
}
#endif
template <class X> static void layout_rows_i(const GameRow& gr, long) {   // headers without per-game layouts: a game that must have one fails
  if (const Uses* u = uses_of(gr.id)) if (u->ownLayout) check(false, "%s must have its own touch layout, and these headers have no per-game layouts (touch_layouts.hpp)", gr.id); }
static void layout_rows(const GameRow& gr) { layout_rows_i<T>(gr, 0); }
// ---- F (2.2 MENU, 2026-11-15: pad and touch fast-forward): the FAST-FORWARD pill (android_touch.hpp kFF) of every game, on the eight screen
// shapes of section L: shown where fast-forward is allowed (racing: in the menus only, both layout variants), its hit area clear of every other shown
// control (racing: and of the touch HUD's info block) and on the screen; a press sends NOTHING to the game (touch bits, the PSP host pad) and holds
// ff_down() until the finger lifts or slides away; dead while fast-forward is not allowed; alive with a pad connected (as GFX); a saved layout keeps
// its place, and one saved before it existed loads with the pill in its default place. Headers without the pill skip the section.
#if __has_include("touch_layouts.hpp")
template <class X> static auto ff_rows_i(const GameRow& gr, int) -> decltype(X::kFF, std::declval<X&>().ff_down(), std::declval<X&>().ffEnabled = true, void()) {
  struct Screen { float W, H; const char* what; };
  static const Screen kScreens[] = {{2424, 1080, "Pixel 9a 20.2:9"}, {2400, 1080, "20:9 phone"}, {2340, 1080, "19.5:9 phone"}, {2520, 1080, "21:9 phone"},
                                     {1920, 1080, "RP5 16:9"}, {1280, 960, "RG Slide 4:3"}, {2560, 1600, "16:10 tablet"}, {2048, 1536, "4:3 tablet"}};
  for (const Screen& sc : kScreens) {
    const float W = sc.W, H = sc.H; ImGui::GetIO().DisplaySize = {W, H}; const ImVec2 size{W, H};
    for (int hv = 0; hv < 2; hv++) {
      X t; t.set_profile_for_game(gr.id); t.configure(true, true, false);
      const bool race = t.is_race(); if (hv && !race) break;
      if (race) { t.hudVariant = hv != 0; t.apply_defaults(); }
      t.lastSize = {0, 0}; t.layout_for(size);
      for (int drv : {0, -1}) {
        if (!race && drv) break;
        if (race) t.driving = drv;
        const char* var = race ? (hv ? " touch HUD" : " layout A") : "";
        check(t.in_play(X::kFF) && t.shown(X::kFF) && t.ff_live(), "%s %s%s driving %d: the fast-forward pill is not shown", gr.id, sc.what, var, drv);
        const Area f = hit_area(t, X::kFF, W, H);
        check(f.x - f.hx >= 0.f && f.y - f.hy >= 0.f && f.x + f.hx <= W && f.y + f.hy <= H, "%s %s%s: the fast-forward pill leaves the screen", gr.id, sc.what, var);
        for (int i = 0; i < X::kSlots; i++) {
          if (i == X::kFF || !t.in_play(i) || !t.shown(i)) continue;
          const float g = area_gap(f, hit_area(t, i, W, H));
          check(g >= 0.f, "%s %s%s driving %d: the fast-forward pill and slot %d (%s) overlap by %.1f px", gr.id, sc.what, var, drv, i, t.controls[i].name, -g); }
        if (race && hv && t.hbW > 0.f && t.hbH > 0.f) { const Area b{true, (t.hbX + .5f * t.hbW) * W, (t.hbY + .5f * t.hbH) * H, .5f * t.hbW * W, .5f * t.hbH * H};
          check(area_gap(f, b) >= 0.f, "%s %s%s: the fast-forward pill lies on the touch HUD's info block", gr.id, sc.what, var); }
      }
      if (race) { t.driving = 1; check(!t.shown(X::kFF), "%s %s: the fast-forward pill shows while driving (it is for the menus)", gr.id, sc.what); }
    }
  }
  const float W = 1920.f, H = 1080.f; ImGui::GetIO().DisplaySize = {W, H}; const ImVec2 size{W, H};
  X t; t.set_profile_for_game(gr.id); t.configure(true, true, false); t.lastSize = {0, 0}; t.layout_for(size); if (t.is_race()) t.driving = 0;
  const auto& c = t.controls[X::kFF]; const float away = c.x + 4.f * c.r * H / W;
  t.clear(); ev(t, SDL_EVENT_FINGER_DOWN, 50, c.x, c.y); t.sample(false);
  check(t.ff_down() && t.buttons == 0, "%s: a press on the fast-forward pill: ff_down %d, touch bits 0x%x (it must send nothing)", gr.id, int(t.ff_down()), t.buttons);
  if (is_psp_sys(gr.id)) { const psp::Pad p = host_pad(t); check(!p.buttons, "%s: a press on the fast-forward pill reaches the PSP host pad (0x%x)", gr.id, p.buttons); }
  ev(t, SDL_EVENT_FINGER_MOTION, 50, away, c.y); t.sample(false); check(!t.ff_down(), "%s: fast-forward still held after the finger slid away", gr.id);
  ev(t, SDL_EVENT_FINGER_UP, 50, away, c.y); t.sample(false);
  t.clear(); ev(t, SDL_EVENT_FINGER_DOWN, 51, c.x, c.y); ev(t, SDL_EVENT_FINGER_UP, 51, c.x, c.y); t.sample(false); check(!t.ff_down(), "%s: fast-forward still held after the finger lifted", gr.id);
  t.ffEnabled = false; t.clear(); ev(t, SDL_EVENT_FINGER_DOWN, 52, c.x, c.y); t.sample(false);
  check(!t.ff_down(), "%s: the fast-forward pill answers where fast-forward is not allowed", gr.id); ev(t, SDL_EVENT_FINGER_UP, 52, c.x, c.y); t.ffEnabled = true;
  t.configure(true, true, true); t.clear(); ev(t, SDL_EVENT_FINGER_DOWN, 53, c.x, c.y); t.sample(false);
  check(t.ff_down(), "%s: with a pad connected the fast-forward pill must stay (as GFX)", gr.id); ev(t, SDL_EVENT_FINGER_UP, 53, c.x, c.y); t.configure(true, true, false);
  const std::string s0 = t.serialize(); { X u; u.set_profile_for_game(gr.id); check(u.parse(s0) && u.serialize() == s0, "%s: saved layout round trip with the fast-forward pill", gr.id); }
  X::diffNoFF = true; std::string old; { X o; o.set_profile_for_game(gr.id); o.lastSize = {0, 0}; o.layout_for(size); old = o.serialize(); } X::diffNoFF = false;
  { X n; n.set_profile_for_game(gr.id); n.lastSize = {0, 0}; n.layout_for(size); const auto d = n.controls[X::kFF];
    check(n.parse(old) && n.controls[X::kFF].x == d.x && n.controls[X::kFF].y == d.y && n.controls[X::kFF].r == d.r && n.controls[X::kFF].visible, "%s: a layout saved before the fast-forward pill must load with it in its default place", gr.id); }
}
#endif
template <class X> static void ff_rows_i(const GameRow&, long) {}
static void ff_rows(const GameRow& gr) { ff_rows_i<T>(gr, 0); }
static void run_game(const GameRow& gr, float W, float H) {
  ImGui::GetIO().DisplaySize = {W, H};
  const ImVec2 size{W, H};
  T t; t.set_profile_for_game(gr.id); t.configure(true, true, false); t.layout_for(size);
  G->profile = t.profile;
  const bool pspSys = is_psp_sys(gr.id);
  check(!pspSys || feeds_psp(t), "%gx%g: a PSP game must get a profile that feeds the PSP pad (profile %d)", W, H, t.profile);
  set_driving(t, 0);   // A-D: "not driving" (menus) where the profile knows the game state; profiles without it ignore this
  // ---- A: the stick ----
  if (t.shown(T::kStick)) {
    const auto& c = t.controls[T::kStick];
    for (int dx = -1; dx <= 1; dx++) for (int dy = -1; dy <= 1; dy++) {
      if (!dx && !dy) continue;
      const float n = std::sqrt(float(dx * dx + dy * dy)), k = .90f * c.r * H;
      const float x = c.x + (dx / n) * k / W, y = c.y - (dy / n) * k / H;
      t.clear(); ev(t, SDL_EVENT_FINGER_DOWN, 7, c.x, c.y); ev(t, SDL_EVENT_FINGER_MOTION, 7, x, y); t.sample(false);
      const bool card = !dx || !dy;
      const int sx = t.sx, sy = t.sy;
      if (card) check((dx ? sx * dx : sy * dy) >= 100 && std::abs(dx ? sy : sx) <= 10, "%gx%g stick %s: touch values sx %d sy %d", W, H, dname(dx, dy), sx, sy);
      else check(sx * dx >= 60 && sy * dy >= 60, "%gx%g stick %s: touch values sx %d sy %d", W, H, dname(dx, dy), sx, sy);
      if (pspSys) {
        const psp::Pad p = host_pad(t);
        check(p.lx == psp::axis_x(sx) && p.ly == psp::axis_y(sy), "%gx%g stick %s: host pad nub %u,%u for touch %d,%d", W, H, dname(dx, dy), p.lx, p.ly, sx, sy);
        check((p.flags & NPH_PAD_FLAG_NAV) != 0, "%gx%g stick %s: the host pad lacks the stick-navigates-menus request (flags 0x%x)", W, H, dname(dx, dy), p.flags);
        if (menus_read_nub(gr.id)) {
          if (card) check(dx ? (dx > 0 ? p.lx >= 235 : p.lx <= 20) : (dy > 0 ? p.ly <= 20 : p.ly >= 235), "%gx%g stick %s: nub %u,%u does not reach full deflection (this game's menus read the nub)", W, H, dname(dx, dy), p.lx, p.ly);
        } else {
          const uint32_t want = dx > 0 ? 0x20u : dx < 0 ? 0x80u : 0, wantv = dy > 0 ? 0x10u : dy < 0 ? 0x40u : 0, got = host_nav(gr.id, p);
          check(nph_nav_row(gr.id) != nullptr, "%gx%g: no host menu row for a PSP game whose menus ignore the nub", W, H);
          if (card) check(got == (want | wantv), "%gx%g stick %s: host menu step gives D-pad 0x%02x, want 0x%02x", W, H, dname(dx, dy), got, want | wantv);
          else check(got && (got & ~(want | wantv)) == 0, "%gx%g stick %s: host menu step gives D-pad 0x%02x, want one of 0x%02x", W, H, dname(dx, dy), got, want | wantv);
        }
      }
      ev(t, SDL_EVENT_FINGER_UP, 7, x, y); t.sample(false);
      check(t.sx == 0 && t.sy == 0 && t.buttons == 0, "%gx%g stick %s: not neutral after the finger lifts", W, H, dname(dx, dy));
    }
  }
  // ---- B: the D-pad ----
  if (t.shown(T::kDPad)) {
    const auto& c = t.controls[T::kDPad];
    const int dirs[4][2] = {{0, 1}, {0, -1}, {-1, 0}, {1, 0}};
    for (const auto& d : dirs) {
      const float x = c.x + d[0] * .70f * c.r * H / W, y = c.y - d[1] * .70f * c.r;
      t.clear(); ev(t, SDL_EVENT_FINGER_DOWN, 8, x, y); t.sample(false);
      const unsigned want = d[0] < 0 ? 1u : d[0] > 0 ? 2u : d[1] < 0 ? 4u : 8u;
      check((t.buttons & 0xfu) == want, "%gx%g D-pad %s: touch bits 0x%x want 0x%x", W, H, dname(d[0], d[1]), t.buttons & 0xfu, want);
      if (pspSys) { const psp::Pad p = host_pad(t); check((p.buttons & 0xF0u) == psp::dir_to_dpad(want), "%gx%g D-pad %s: host pad 0x%x", W, H, dname(d[0], d[1]), p.buttons); }
      ev(t, SDL_EVENT_FINGER_UP, 8, x, y); t.sample(false);
    }
  }
  // ---- C: buttons of the default layout ----
  for (int i = 2; i < t.count(); i++) {
    if (i == T::kDPad || i == T::kBall || !t.shown(i)) continue;
    const auto& c = t.controls[i];
    t.clear(); ev(t, SDL_EVENT_FINGER_DOWN, 9, c.x, c.y); t.sample(false);
    const unsigned send = t.send[i];
    if (i == T::kSelect && !send) { ev(t, SDL_EVENT_FINGER_UP, 9, c.x, c.y); t.consume_action(); continue; }   // GameCube SELECT = graphics, sends nothing
    if (i >= T::kCount) { ev(t, SDL_EVENT_FINGER_UP, 9, c.x, c.y); t.sample(false); continue; }               // macro buttons: the engine's own tests (psp_controls_test)
    check((t.buttons & send) == send && send, "%gx%g button %d (%s): touch bits 0x%x lack 0x%x", W, H, i, c.name, t.buttons, send);
    if (pspSys) {
      const psp::Pad p = host_pad(t);
      uint32_t want = 0;
      if (send == T::kPspFaceBit[0]) want = psp::CROSS; else if (send == T::kPspFaceBit[1]) want = psp::CIRCLE; else if (send == T::kPspFaceBit[2]) want = psp::SQUARE;
      else if (send == T::kPspFaceBit[3]) want = psp::TRIANGLE; else if (send == 0x40u) want = psp::LTRIGGER; else if (send == 0x20u) want = psp::RTRIGGER;
      else if (send == 0x1000u) want = psp::START; else if (send == T::kPspSelectBit) want = psp::SELECT;
      check(want && (p.buttons & want) == want, "%gx%g button %d (%s): host pad 0x%x lacks 0x%x", W, H, i, c.name, p.buttons, want);
    }
    ev(t, SDL_EVENT_FINGER_UP, 9, c.x, c.y); t.sample(false);
  }
  // ---- R: racing steering while driving / unknown, in both layout variants (the touch HUD's T1 geometry when the header has it) ----
  for (int hv = 0; hv < 2; hv++) {
  if (hv && (!is_race(t) || !set_hud(t, true))) break;
  if (hv) { t.lastSize = {0, 0}; t.layout_for(size); set_driving(t, 1);
    struct B { int slot; std::uint32_t want; const char* what; };
    for (const B& b : {B{2, psp::CROSS, "GAS"}, B{4, psp::SQUARE, "BRAKE"}, B{8, psp::RTRIGGER, "NITRO"}}) {
      const auto& c = t.controls[b.slot]; t.clear(); ev(t, SDL_EVENT_FINGER_DOWN, 20, c.x, c.y); t.sample(false); const psp::Pad p = host_pad(t);
      check((p.buttons & b.want) == b.want, "%gx%g touch HUD layout: %s sends 0x%x (want 0x%x)", W, H, b.what, p.buttons, b.want); ev(t, SDL_EVENT_FINGER_UP, 20, c.x, c.y); t.sample(false); }
    hud_plan_rows(t, size, W, H); }
  if (is_race(t) && t.shown(T::kStick)) {
    const auto& c = t.controls[T::kStick];
    for (int drv : {1, -1}) {
      set_driving(t, drv);
      struct P { float fx, fy; int lo, hi, sylo, syhi; const char* what; };
      const P ps[] = {{1.f, 0.f, 120, 127, 0, 0, "full lock right"}, {-.5f, 0.f, -66, -50, 0, 0, "half lock left"}, {0.f, -1.f, 0, 0, 0, 0, "vertical slide"}, {.25f, 0.f, 14, 30, 0, 0, "quarter right"}};
      for (const auto& q : ps) {
        const float full = 0.62f * c.r * H;   // the full-lock slide (kSteerRange of the half-length)
        const float x = c.x + q.fx * full / W, y = c.y + q.fy * full / H;
        t.clear(); ev(t, SDL_EVENT_FINGER_DOWN, 12, c.x, c.y); ev(t, SDL_EVENT_FINGER_MOTION, 12, x, y); t.sample(false);
        check(t.sx >= q.lo && t.sx <= q.hi && t.sy >= q.sylo && t.sy <= q.syhi, "%gx%g racing driving=%d %s: sx %d sy %d (want sx %d..%d, sy 0)", W, H, drv, q.what, t.sx, t.sy, q.lo, q.hi);
        const psp::Pad p = host_pad(t);
        check(p.lx == psp::axis_x(t.sx) && p.ly == 128, "%gx%g racing driving=%d %s: host nub %u,%u", W, H, drv, q.what, p.lx, p.ly);
        ev(t, SDL_EVENT_FINGER_UP, 12, x, y); t.sample(false);
      }
      // the thumb may land anywhere in the steering zone: a landing left of the slider still steers from where it landed
      const float lx = std::max(.02f, c.x - c.r * H / W * .8f), ly = std::min(.98f, c.y + .02f);
      t.clear(); ev(t, SDL_EVENT_FINGER_DOWN, 13, lx, ly); ev(t, SDL_EVENT_FINGER_MOTION, 13, lx + .62f * c.r * H / W, ly); t.sample(false);
      check(t.sx >= 120, "%gx%g racing driving=%d: a thumb landing left of the slider, slid one full-lock distance right: sx %d", W, H, drv, t.sx);
      ev(t, SDL_EVENT_FINGER_UP, 13, lx, ly); t.sample(false);
    }
    set_driving(t, 0);
  }
  }
  overlap_rows(t, size, W, H);   // ---- O: no two shown racing controls overlap ----
  if (is_race(t)) set_hud(t, false);
  // ---- D: the Nimbus menu open: nothing reaches the game ----
  if (t.shown(T::kStick)) {
    const auto& c = t.controls[T::kStick];
    t.clear(); ev(t, SDL_EVENT_FINGER_DOWN, 10, c.x, c.y, true); ev(t, SDL_EVENT_FINGER_MOTION, 10, c.x + .5f * c.r * H / W, c.y, true); t.sample(true);
    check(t.sx == 0 && t.sy == 0 && t.buttons == 0, "%gx%g menu open: touch still sends (sx %d)", W, H, t.sx);
    if (pspSys) { const psp::Pad p = host_pad(t); check(p.lx == 128 && p.ly == 128 && !p.buttons, "%gx%g menu open: host pad not neutral", W, H); }
    ev(t, SDL_EVENT_FINGER_UP, 10, c.x, c.y, true);
  }
  // ---- E: a physical pad connected, touch hidden ----
  t.clear(); t.configure(true, true, true);
  check(!t.enabled, "%gx%g: touch must hide while a pad is connected (setting default)", W, H);
  { const auto& c = t.controls[T::kStick]; ev(t, SDL_EVENT_FINGER_DOWN, 11, c.x, c.y); ev(t, SDL_EVENT_FINGER_MOTION, 11, c.x + .5f * c.r * H / W, c.y); t.sample(false);
    check(t.sx == 0 && t.buttons == 0, "%gx%g touch hidden: still sends", W, H); ev(t, SDL_EVENT_FINGER_UP, 11, c.x, c.y); }
  if (pspSys) {
    psp::DesktopState st; int axis[6] = {0, -32767, 0, 0, 0, 0};   // left stick full up
    psp::desktop_feed(t.pspin, st, 0, axis, nullptr); psp::Pad p = host_pad(t);
    check(p.ly <= 1 && p.lx == 128, "%gx%g physical stick up: host nub %u,%u", W, H, p.lx, p.ly);
    if (!menus_read_nub(gr.id)) check(host_nav(gr.id, p) == 0x10u, "%gx%g physical stick up: host menu step 0x%02x want 0x10", W, H, host_nav(gr.id, p));
    int still[6] = {0, 0, 0, 0, 0, 0};
    psp::desktop_feed(t.pspin, st, (1u << 11) | (1u << 0), still, nullptr); p = host_pad(t);   // D-pad up + south (Cross)
    check((p.buttons & (psp::UP | psp::CROSS)) == (psp::UP | psp::CROSS), "%gx%g physical D-pad up + Cross: host pad 0x%x", W, H, p.buttons);
    psp::desktop_feed(t.pspin, st, 0, still, nullptr);
  }
}

#if __has_include("gamecube_touch.hpp")
// Check the GameCube wire word independently of the names the UI displays.
// The same targets must be playable even for a disc with no game table row.
static void check_gamecube(const char* id) {
  if (input::system_of(id) != input::System::GC) return;
  T t;
  t.set_profile_for_game(id);
  t.configure(true, true, false);
  static constexpr unsigned bits[] = {0x100,0x200,0x400,0x800,0x10,0x40,0x20,0x1000};
  static constexpr ImVec2 screens[] = {{1280,960},{1920,1080},{2560,1600},{2048,1536},
                                       {2340,1080},{2400,1080},{2424,1080},{2520,1080}};
  check(t.gamecube() && t.autoLayout && !t.select_for_game(), "%s: expected GameCube defaults",id);
  for (auto size:screens) {
    ImGui::GetIO().DisplaySize=size;
    t.layout_for(size);
    for (int i=0;i<T::kSlots;++i) {
      if (i<=T::kBall) check(t.shown(i), "%s: missing slot %d",id,i);
      if (!t.in_play(i) || !t.shown(i)) continue;
      const auto a=hit_area(t,i,size.x,size.y);
      const char* issue=safe_fault(a,size.x,size.y);
      check(!issue,"%s %.0fx%.0f: slot %d %s",id,size.x,size.y,i,issue?issue:"");
      bool floating=false;
      check(t.claim(t.controls[i].x,t.controls[i].y,size,floating)==i,
            "%s %.0fx%.0f: slot %d not hittable at center",id,size.x,size.y,i);
      for (int j=0;j<i;++j) {
        if (!t.in_play(j) || !t.shown(j)) continue;
        const float gap=area_gap(a,hit_area(t,j,size.x,size.y));
        check(gap>0,"%s %.0fx%.0f: slots %d and %d overlap (gap %.2f)",id,size.x,size.y,i,j,gap);
      }
    }
    auto finger=[&](int i,SDL_EventType type,float x=0.f,float y=0.f){
      const auto& c=t.controls[i];
      ev(t,type,100+i,c.x+x*c.r*size.y/size.x,c.y-y*c.r);
      t.sample(false);
    };
    for (int slot=2;slot<=9;++slot) {
      finger(slot,SDL_EVENT_FINGER_DOWN);
      check(t.buttons==bits[slot-2],"%s: slot %d sent %#x",id,slot,t.buttons);
      finger(slot,SDL_EVENT_FINGER_CANCELED);
      check(t.buttons==0,"%s: slot %d stuck after interruption",id,slot);
    }
    finger(0,SDL_EVENT_FINGER_DOWN);
    finger(1,SDL_EVENT_FINGER_DOWN);
    finger(0,SDL_EVENT_FINGER_MOTION,.8f,.6f);
    finger(1,SDL_EVENT_FINGER_MOTION,-.6f,-.8f);
    finger(7,SDL_EVENT_FINGER_DOWN);
    finger(8,SDL_EVENT_FINGER_DOWN);
    check(t.buttons==0x60 && t.sx==102 && t.sy==76 && t.cx==-76 && t.cy==-102,
          "%s: independent sticks or L+R chord",id);
    finger(7,SDL_EVENT_FINGER_UP);
    finger(2,SDL_EVENT_FINGER_DOWN);
    check(t.buttons==0x120 && t.sx==102 && t.cy==-102,"%s: R+A while moving",id);
    finger(2,SDL_EVENT_FINGER_UP);
    finger(8,SDL_EVENT_FINGER_UP);
    finger(4,SDL_EVENT_FINGER_DOWN);
    check(t.buttons==0x400 && t.sx==102 && t.cx==-76,"%s: hold X with both sticks",id);
    t.clear();
    check(!(t.buttons||t.sx||t.sy||t.cx||t.cy),"%s: contacts survived reset",id);
  }
  std::map<std::string,std::string> prefs{{"touchmap:2","B"}};
  const input::TouchBindings active(input::System::GC,id), other(input::System::GC,"OTHER1");
  check(active.get(prefs,2) && active.get(prefs,2)->send==0x200,"%s: legacy binding lost",id);
  active.set(prefs,2,"Z");
  auto* target=active.get(prefs,2);
  check(target && target->send==0x10 && other.get(prefs,2) && other.get(prefs,2)->send==0x200,
        "%s: shared-folder override leaked between games",id);
  if(target) {
    t.map_send(2,target->send,target->label);
    const auto& c=t.controls[2];
    ev(t,SDL_EVENT_FINGER_DOWN,81,c.x,c.y);
    t.sample(false);
    check(t.buttons==0x10 && std::strcmp(t.sendLabel[2],"Z")==0,"%s: displayed map and pad disagree",id);
    t.clear();
  }
  active.set(prefs,2,nullptr);
  check(!active.get(prefs,2) && other.get(prefs,2),"%s: inherited binding after reset",id);
  t.reset_send();
  t.begin_edit();
  t.selected=2;
  t.toggle_selected_visible();
  t.end_edit(false);
  check(t.shown(2) && t.autoLayout,"%s: cancel did not restore the default layout",id);
  t.begin_edit();
  t.selected=1;
  t.toggle_selected_visible();
  t.end_edit(true);
  const std::string layout=t.serialize();
  T restored; restored.set_profile_for_game(id);
  check(restored.parse(layout) && !restored.shown(1),"%s: hidden C-stick did not survive reload",id);
  restored.autoLayout=false;
  restored.layout_for({1280,960});
  check(restored.serialize()==layout,"%s: saved positions changed after rotation",id);
  restored.begin_edit();restored.reset_profile_defaults();restored.end_edit(true);
  check(restored.autoLayout && restored.shown(1) && restored.layoutErasePending,
        "%s: reset did not request deletion of the saved layout",id);
}
#endif

int main(int argc, char** argv) {
  ImGui::CreateContext(); ImGuiIO& io = ImGui::GetIO(); io.DeltaTime = 1.f / 60; unsigned char* px; int w, h; io.Fonts->GetTexDataAsRGBA32(&px, &w, &h);
  std::vector<Game> games; int fails = 0, checks = 0;
  for (const auto& gr : kGames) {
    games.push_back({gr.id, gr.name}); G = &games.back();
    run_game(gr, 1920.f, 1080.f); run_game(gr, 1280.f, 960.f); layout_rows(gr); uses_rows(gr);   // L: the game's own layouts (2.2); U: every used function (2.2)
#if __has_include("gamecube_touch.hpp")
    check_gamecube(gr.id);
    if (&gr == kGames) check_gamecube("GDEMO1");
#endif
    ff_rows(gr);   // F: the fast-forward pill (2.2 MENU)
    fails += int(G->fail.size()); checks += G->checks;
    std::printf("%-10s %-34s profile %d  checks %4d  failed %zu\n", gr.id, gr.name, G->profile, G->checks, G->fail.size());
    for (size_t k = 0; k < G->fail.size() && k < 6; k++) std::printf("   FAIL %s\n", G->fail[k].c_str());
  }
  race_layout_rows(); fails += g_layout_fail; checks += g_layout_checks;
  uses_table_rows(); fails += g_uses_fail; checks += g_uses_checks;
  std::string j = "{\"format\":\"nimbus.touchgate.v1\",\"sagas_dir\":\"" SAGAS_DIR_STR "\",\"checks\":" + std::to_string(checks) + ",\"failed\":" + std::to_string(fails) + ",\"pass\":" + (fails ? "false" : "true") + ",\"games\":[";
  for (size_t i = 0; i < games.size(); i++) {
    const auto& g = games[i];
    j += std::string(i ? "," : "") + "{\"id\":\"" + g.id + "\",\"profile\":" + std::to_string(g.profile) + ",\"checks\":" + std::to_string(g.checks) + ",\"failed\":" + std::to_string(g.fail.size()) + ",\"failures\":[";
    for (size_t k = 0; k < g.fail.size(); k++) { std::string f = g.fail[k]; for (auto& ch : f) if (ch == '"' || ch == '\\') ch = '\''; j += std::string(k ? "," : "") + "\"" + f + "\""; }
    j += "]}";
  }
  j += "]}\n";
  if (argc > 1) { FILE* f = std::fopen(argv[1], "w"); if (!f) { std::perror(argv[1]); return 2; } std::fputs(j.c_str(), f); std::fclose(f); } else std::fputs(j.c_str(), stdout);
  std::printf("touch_gate: %d checks, %d failed -> %s\n", checks, fails, fails ? "FAIL" : "PASS");
  return fails ? 1 : 0;
}
