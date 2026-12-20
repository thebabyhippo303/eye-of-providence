// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Input vocabulary per console (Nimbus 1.9, INPUT lane), used by the Controls page and the pad / touch paths. Everything here only decides which PHYSICAL
// input produces a game button; the host still receives the game's own button bits, so netplay and save states see nothing new. Header-only, no SDL or ImGui.
#include <cstdint>
#include "../../include/nimbus/dev_env.hpp"   // 2.2 NOPROF: dev / capture / profiling switches, NULL in a final release renderer
#include <cstring>
#include <cstdlib>
#include <cstdio>
#include <string>
namespace nimbus::sagas::input {
// NIMBUS_INPUT_LOG=1 (or a file input-log-on in NIMBUS_TMPDIR, Android test builds cannot set env): one stderr line per change of the game pad bits / graphics look (proof tool, off by default).
inline bool input_log() { static const bool on = [] { const char* e = NIMBUS_DEVENV("NIMBUS_INPUT_LOG"); if (e && e[0] == '1') return true; const char* t = std::getenv("NIMBUS_TMPDIR"); if (!t) return false; const std::string path = std::string(t) + "/input-log-on"; if (FILE* f = std::fopen(path.c_str(), "rb")) { std::fclose(f); return true; } return false; }(); return on; }
enum class System { GC, GBA, PSP, PS2 };
// 2.0 GS B0: the one exact-id table of the PSP and PS2 games. No code tests an id prefix ("ULUS", "SLUS"): a new game is one row here.
// kGameTagTeamLook: the PSP look controls only Tag Team renders (Ink outlines / Ink width / Shadows; other games hide them).
// kGamePspTouch: the PSP fighter touch profile (also the PS2 games' profile; the menu's face-button rows follow it). Ridge Racer 2 has the racing one.
// kGameChaseCam (2.0 GS, on CAM's Enhanced chase camera): the F1 Video page offers "Chase camera: 1 / 2 / 3" (key chase_cam) in the Enhanced look.
// kGameRaceTouch selects kRaceProfile in android_touch.hpp. A new racing title can opt in with one row.
// kGamePs2Triggers (2.1 GS): a PS2 game that plays with L2 and R2 (its own Controls screen): the touch profile's two macro slots 13 / 14 are named L2 / R2 and start visible
// (android_touch.hpp ps2Trigger; Super DBZ keeps its own literal test there, which the release gate pins). Budokai Tenkaichi 3 uses all four shoulder buttons.
// kGameDepthBlur (2.1): the game blurs distant scenery by itself (Budokai Tenkaichi 3's StgFog_Draw); Nimbus leaves that out, and
// the F1 Video page offers "Distance blur" (key ps2_depth_blur, default off) to draw it as the console does.
// the default is per platform: Android draws it (default on), desktop leaves it out (default off).
#ifdef __ANDROID__
#define NIMBUS_PS2_DEPTH_BLUR_DEFAULT 1
#else
#define NIMBUS_PS2_DEPTH_BLUR_DEFAULT 0
#endif
// 2.2 MENU (stale and dead code is removed): kGameNoSeries (16, the old menu's "DRAGON BALL Z" series line) and kGameMenuExact
// (1024, BT3's exact menu) are gone: the menu has no series line, and every game's menu lists only what its host and renderer read (settings_menu.hpp).
enum : unsigned { kGamePsp = 1u, kGamePs2 = 2u, kGameTagTeamLook = 4u, kGamePspTouch = 8u, kGameRaceTouch = 32u, kGameChaseCam = 64u, kGamePs2Triggers = 128u, kGameDepthBlur = 256u };
struct GameRow { const char* id; unsigned flags; };
inline constexpr GameRow kGameRows[] = {
 {"ULUS10537", kGamePsp | kGameTagTeamLook | kGamePspTouch}, {"ULUS10234", kGamePsp | kGamePspTouch}, {"ULUS10081", kGamePsp | kGamePspTouch},
 {"UCES00422", kGamePsp | kGameRaceTouch | kGameChaseCam},
 {"NPJH50107", kGamePsp | kGamePspTouch}, // 2.3: PSP fighter, Gundam vs. Gundam NEXT PLUS
 {"NPHG00087", kGamePsp | kGamePspTouch}, // 2.3: PSP fighter, Bleach: Heat the Soul 7
 {"SLUS21842", kGamePs2 | kGamePspTouch}, {"SLUS21442", kGamePs2 | kGamePspTouch},
 {"SLES55605", kGamePs2 | kGamePspTouch},   // 2.2: the base PS2 row of Infinite World and Super DBZ
 {"SLUS21678", kGamePs2 | kGamePspTouch | kGamePs2Triggers | kGameDepthBlur},
 {"SLPS25499", kGamePs2 | kGamePspTouch | kGamePs2Triggers}}; // YYH's in-game controller settings can bind actions to L2/R2.
inline unsigned game_flags(const char* id) {
 if (!id) return 0;
 for (const auto& r : kGameRows) if (!std::strcmp(id, r.id)) return r.flags;
 return 0;
}
// A host can select a console without supplying a game ID. Existing Nimbus
// identifiers keep their input layouts when present.
inline System system_of(const char* id) {
 if (id && (!std::strncmp(id, "AZJ", 3) || !std::strncmp(id, "BDB", 3))) return System::GBA;
 const unsigned f = game_flags(id);
 if (f & kGamePsp) return System::PSP;
 if (f & kGamePs2) return System::PS2;
 const char* console = std::getenv("EOP_CONSOLE");
 if (console) {
  if (!std::strcmp(console, "gba") || !std::strcmp(console, "GBA")) return System::GBA;
  if (!std::strcmp(console, "psp") || !std::strcmp(console, "PSP")) return System::PSP;
  if (!std::strcmp(console, "ps2") || !std::strcmp(console, "PS2")) return System::PS2;
 }
 return System::GC;
}
// Consoles with a real Select button: on these the Select controls belong to the game, never to Nimbus.
inline constexpr bool has_select(System s) { return s != System::GC; }

// A physical controller input for the rebinding tables: SDL gamepad button numbers 0..31, or one of these. Stored as a plain integer in settings.ini.
enum : int { kPadNone = -1, kPadLT = 100, kPadRT = 101, kPadRSLeft = 102, kPadRSRight = 103, kPadRSDown = 104, kPadRSUp = 105 };
inline const char* pad_source_axis_name(int p) {
 switch (p) { case kPadLT: return "Left trigger"; case kPadRT: return "Right trigger"; case kPadRSLeft: return "Right stick left"; case kPadRSRight: return "Right stick right"; case kPadRSDown: return "Right stick down"; case kPadRSUp: return "Right stick up"; default: return nullptr; }
}

// Bits of the 16-bit pad word the hosts read (live_io.h SagasLivePad.buttons). GC names are the PAD_* constants; GBA and PS2 read the same word (their Select = the Z bit).
enum : unsigned { kBitLeft = 0x1, kBitRight = 0x2, kBitDown = 0x4, kBitUp = 0x8, kBitZ = 0x10, kBitR = 0x20, kBitL = 0x40, kBitR3 = 0x80, kBitA = 0x100, kBitB = 0x200, kBitX = 0x400, kBitY = 0x800, kBitStart = 0x1000, kBitL2 = 0x2000, kBitR2 = 0x4000, kBitL3 = 0x8000 };

// Extra game inputs on top of the GameCube-shaped PAD rows (keyboard and controller, per game in settings.ini: extra:key:<id> = scancode name, extra:pad:<id> = pad source).
struct ExtraInput { const char* id; const char* label; std::uint16_t bit; int pad; const char* key; };
inline constexpr ExtraInput kExtrasPs2[] = {{"L2", "L2", kBitL2, kPadLT, "1"}, {"R2", "R2", kBitR2, kPadRT, "3"}, {"L3", "L3", kBitL3, 7, "4"}, {"R3", "R3", kBitR3, 8, "5"}, {"Select2", "Select (Back button)", kBitZ, 4, ""}};
inline constexpr ExtraInput kExtrasGba[] = {{"Select2", "Select (Back button)", kBitZ, 4, ""}};
inline const ExtraInput* extras(System s, int& n) {
 if (s == System::PS2) { n = int(sizeof kExtrasPs2 / sizeof kExtrasPs2[0]); return kExtrasPs2; }
 if (s == System::GBA) { n = int(sizeof kExtrasGba / sizeof kExtrasGba[0]); return kExtrasGba; }
 n = 0; return nullptr;
}

// Touch targets: what an on-screen button sends. `send` is in AndroidTouch's button-bit namespace (android_touch.hpp): the 16 pad bits plus, on the PSP profile, the face bits and macro bits above them.
enum : unsigned { kTouchCross = 0x20000u, kTouchCircle = 0x40000u, kTouchSquare = 0x80000u, kTouchTriangle = 0x100000u, kTouchPspSelect = 0x400000u, kTouchMacroBase = 0x1000000u, kTouchMacro8 = 0x200000u };
struct TouchTarget { const char* id; const char* label; unsigned send; };
inline constexpr unsigned touch_macro_bit(int k) { return k < 8 ? kTouchMacroBase << k : kTouchMacro8 << (k - 8); }
inline constexpr TouchTarget kTouchGc[] = {{"A", "A", kBitA}, {"B", "B", kBitB}, {"X", "X", kBitX}, {"Y", "Y", kBitY}, {"Z", "Z", kBitZ}, {"L", "L", kBitL}, {"R", "R", kBitR}, {"Start", "Start", kBitStart}, {"Up", "D-Up", kBitUp}, {"Down", "D-Down", kBitDown}, {"Left", "D-Left", kBitLeft}, {"Right", "D-Right", kBitRight}};
inline constexpr TouchTarget kTouchGba[] = {{"A", "A", kBitA}, {"B", "B", kBitB}, {"L", "L", kBitL}, {"R", "R", kBitR}, {"Start", "Start", kBitStart}, {"Select", "Select", kBitZ}, {"Up", "Up", kBitUp}, {"Down", "Down", kBitDown}, {"Left", "Left", kBitLeft}, {"Right", "Right", kBitRight}};
inline constexpr TouchTarget kTouchPsp[] = {{"Cross", "Cross", kTouchCross}, {"Circle", "Circle", kTouchCircle}, {"Square", "Square", kTouchSquare}, {"Triangle", "Triangle", kTouchTriangle}, {"L", "L", kBitL}, {"R", "R", kBitR}, {"Start", "Start", kBitStart}, {"Select", "Select", kTouchPspSelect}, {"Up", "D-Up", kBitUp}, {"Down", "D-Down", kBitDown}, {"Left", "D-Left", kBitLeft}, {"Right", "D-Right", kBitRight},
 {"DDS", "Dragon Dash (DDS)", touch_macro_bit(0)}, {"TPT", "Instant Transport (TPT)", touch_macro_bit(1)}, {"UAB", "Union Ability (UAB)", touch_macro_bit(2)}, {"QUP", "Quick Ascend (QUP)", touch_macro_bit(3)}, {"QDN", "Quick Descend (QDN)", touch_macro_bit(4)}, {"TNT", "Taunt (TNT)", touch_macro_bit(5)}, {"UP", "Hover Up (UP)", touch_macro_bit(6)}, {"DN", "Hover Down (DN)", touch_macro_bit(7)}, {"FUS", "Fusion (FUS)", touch_macro_bit(8)}};
inline constexpr TouchTarget kTouchPs2[] = {{"Cross", "Cross", kTouchCross}, {"Circle", "Circle", kTouchCircle}, {"Square", "Square", kTouchSquare}, {"Triangle", "Triangle", kTouchTriangle}, {"L1", "L1", kBitL}, {"R1", "R1", kBitR}, {"L2", "L2", touch_macro_bit(0)}, {"R2", "R2", touch_macro_bit(1)}, {"L3", "L3", kBitL3}, {"R3", "R3", kBitR3}, {"Start", "Start", kBitStart}, {"Select", "Select", kBitZ}, {"Up", "D-Up", kBitUp}, {"Down", "D-Down", kBitDown}, {"Left", "D-Left", kBitLeft}, {"Right", "D-Right", kBitRight}};
inline const TouchTarget* touch_targets(System s, int& n) {
 switch (s) {
  case System::GBA: n = int(sizeof kTouchGba / sizeof kTouchGba[0]); return kTouchGba;
  case System::PSP: n = int(sizeof kTouchPsp / sizeof kTouchPsp[0]); return kTouchPsp;
  case System::PS2: n = int(sizeof kTouchPs2 / sizeof kTouchPs2[0]); return kTouchPs2;
  default: n = int(sizeof kTouchGc / sizeof kTouchGc[0]); return kTouchGc;
 }
}
inline const TouchTarget* touch_target_named(System s, const char* id) {
 int n = 0; const TouchTarget* t = touch_targets(s, n);
 for (int i = 0; id && i < n; i++) if (!std::strcmp(t[i].id, id)) return &t[i];
 return nullptr;
}

// A multi-game launcher may share one renderer directory. Keep the 2.4
// slot numbers and target names. An older unscoped binding remains the
// fallback until the player changes or resets that button in this game.
class TouchBindings {
    System system;
    std::string scope;
    static std::string legacy(int i) { return "touchmap:" + std::to_string(i); }
public:
    TouchBindings(System s, const std::string& game) : system(s) {
        if (s != System::GC || game.size() < 6) return;
        const std::string id = game.substr(0, 6);
        if (id.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") == std::string::npos)
            scope = "gc_touchmap:" + id + ":";
    }

    template<class Map>
    const TouchTarget* get(const Map& values, int slot) const {
        if (!scope.empty()) {
            auto entry = values.find(scope + std::to_string(slot));
            if (entry != values.end()) return touch_target_named(system, entry->second.c_str());
        }
        auto old = values.find(legacy(slot));
        return old == values.end() ? nullptr : touch_target_named(system, old->second.c_str());
    }

    template<class Map>
    void set(Map& values, int slot, const char* target) const {
        const auto key = scope.empty() ? legacy(slot) : scope + std::to_string(slot);
        if (target) values[key] = target;
        else if (!scope.empty() && values.count(legacy(slot))) values[key] = "";
        else values.erase(key);
    }
};

// The per-console row label of a GameCube-shaped PAD button on the Controls page (settings keys keep the GC names, so old bindings stay valid), nullptr = this console has no such button: the row is hidden.
inline const char* pad_row_label(System s, unsigned bit, const char* gc_name) {
 if (s == System::GC) return gc_name;
 if (s == System::GBA) { switch (bit) { case kBitZ: return "Select"; case kBitX: case kBitY: return nullptr; default: return gc_name; } }
 if (s == System::PS2) { switch (bit) { case kBitA: return "Cross"; case kBitB: return "Circle"; case kBitX: return "Square"; case kBitY: return "Triangle"; case kBitZ: return "Select"; case kBitL: return "L1"; case kBitR: return "R1"; default: return gc_name; } }
 return gc_name;
}
}
