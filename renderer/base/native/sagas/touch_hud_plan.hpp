// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// 2.0 TOUCH: the Ridge Racer 2 "touch HUD" (in touch mode the game's own HUD is hidden and Nimbus draws one racing HUD
// laid out with the touch controls; with a controller the game's HUD shows as always). Shared between the touch layer (android_touch.hpp, which
// draws the native parts and decides the plan) and the PSP renderer (LOOK: hides / moves groups of the game's closing HUD run in gecore, never a
// guest write). Header-only, no ImGui / SDL.
#include <cstdint>
#include <cstring>
namespace nimbus::sagas::touchhud {
// The groups of the game's HUD run, by the screen rectangle (PSP 480x272 px) that contains the centre of a draw's rectangle, checked in this order
// measured on racing frames. The glow composite (the first draw in the run)
// is never in a group: it is always kept. A draw in no box is kept (and counted by the renderer).
enum Group : int { kMap = 0, kTimer, kPosition, kTimes, kNitro, kLapTime, kTach, kSplit, kMsg, kGroups };
struct Box { float x0, y0, x1, y1; };
inline constexpr Box kBoxes[kGroups] = {{374, 4, 479, 104}, {214, 37, 266, 65}, {8, 3, 152, 70}, {8, 73, 108, 135}, {5, 138, 113, 156},
                                        {392, 100, 476, 152}, {356, 152, 479, 272}, {8, 161, 153, 263}, {110, 60, 370, 210}};
inline int group_of(float cx, float cy) { for (int g = 0; g < kGroups; g++) if (cx >= kBoxes[g].x0 && cx <= kBoxes[g].x1 && cy >= kBoxes[g].y0 && cy <= kBoxes[g].y1) return g; return -1; }
enum Mode : std::uint8_t { kKeep = 0, kHide = 1, kMove = 2 };
// The plan for one frame: active = the touch HUD is on this frame (touch shown + Touch HUD setting + a race on screen); per group a mode and,
// for kMove, x' = x * scale + dx, y' = y * scale + dy in PSP px. Inactive = keep everything (the game's HUD exactly as the game draws it).
struct Plan { std::uint32_t version = 1, active = 0; std::uint8_t mode[kGroups] = {}; float dx[kGroups] = {}, dy[kGroups] = {}, scale[kGroups] = {1, 1, 1, 1, 1, 1, 1, 1, 1}; };
inline bool operator==(const Plan& a, const Plan& b) { return std::memcmp(&a, &b, sizeof a) == 0; }
// The plan packed into one int for the renderer's per-frame read (Live::psp_touch_hud, LOOK): bit 0 = active, then 2 bits per group in Group order
// (mode keep 0 / hide 1 / move 2). 0 = the game's HUD exactly. The move parameters are in the full Plan (Live::psp_touch_hud_plan, mutex).
inline int pack(const Plan& p) { int v = p.active ? 1 : 0; for (int g = 0; g < kGroups; g++) v |= int(p.mode[g] & 3u) << (1 + 2 * g); return p.active ? v : 0; }
inline int mode_of(int packed, int g) { return (packed & 1) ? (packed >> (1 + 2 * g)) & 3 : kKeep; }
// Move a group so its box lands with the given scale and its anchor corner at (ax, ay): anchor 0 = top-left, 1 = top-right.
inline void move_to(Plan& p, int g, float scale, float ax, float ay, int anchor) {
  const Box& b = kBoxes[g]; p.mode[g] = kMove; p.scale[g] = scale;
  const float sx = anchor == 1 ? b.x1 : b.x0; p.dx[g] = ax - sx * scale; p.dy[g] = ay - b.y0 * scale; }

// The renderer's copy of the host's race values (the layout of runtime/nimbus-cpu-psp/include/nimbus_psp_race_info.h as agreed with CAM; the
// export nimbus_psp_graphics_race_info copies min(size, sizeof) bytes in). A value is used only with its bit in `valid`.
enum : std::uint32_t { kKmh = 1u << 0, kRpm = 1u << 1, kGear = 1u << 2, kTrans = 1u << 3, kNitroV = 1u << 4, kPositionV = 1u << 5, kLapV = 1u << 6,
                       kLapMs = 1u << 7, kTotalMs = 1u << 8, kRecordMs = 1u << 9, kCheckpoint = 1u << 10, kCountdown = 1u << 11, kState = 1u << 12,
                       kTopKmh = 1u << 13 /* CAM: top_kmh is the player's own car's top speed */ };
enum : std::uint32_t { kInRace = 1u << 0, kDriving = 1u << 1, kPaused = 1u << 2, kFinished = 1u << 3, kMT = 1u << 4, kNitroOn = 1u << 5 };
struct RaceInfo {
  std::uint32_t size = 0, version = 0, valid = 0, state = 0;
  float kmh = 0, top_kmh = 0, rpm = 0, rpm_red = 0;
  std::int32_t gear = 0, nitro_full = 0; float nitro_fill = 0;
  std::int32_t position = 0, cars = 0, lap = 0, laps = 0, lap_ms = -1, total_ms = -1, record_ms = -1, checkpoint_s = -1, countdown = -1;
  float rpm_max = 0;                // CAM: the dial's maximum (rpm), valid with kRpm
  std::uint32_t reserved[3] = {};
};
static_assert(sizeof(RaceInfo) == 96, "RaceInfo must keep the NimbusPspRaceInfo layout");
}  // namespace nimbus::sagas::touchhud
