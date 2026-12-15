// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// The game-specific touch geometry is data.
// Rows in kGameLayouts keep the console touch profile (identity bits, input path,
// the layout editor, the saved-layout format, the Controls page's touch map) and takes from its row: which slots show, where they sit (from the
// display size and the shape of the game picture), what each sends, the labels, the colours and a few feel knobs (D-pad thresholds, a re-press when a
// second finger lands on a held button). A later game is one more row here and needs no new code. A game without a row runs exactly the code it ran
// before (the 1.9-pinned differential test and the touch gate prove it).
// Header-only, no SDL or ImGui; what a slot sends is in the vocabulary of input_map.hpp's touch targets.
// Units (as the PSP fighter's place_default): x in display HEIGHTS from the anchor edge (centre: from the middle, + to the right), y and r fractions
// of the display height.
#include <cstring>
#include "input_map.hpp"
namespace nimbus::sagas::touchlayout {
enum Anchor : signed char { kNone = -1, kLeft = 0, kRight = 1, kCentre = 2 };
// Colour roles of a theme: the layout painter in android_touch.hpp draws only with these (alpha comes from the touch opacity setting).
enum Col : unsigned char { kColGlass = 0, kColAccent, kColAccent2, kColText, kColCross, kColCircle, kColSquare, kColTriangle, kColGuard, kColItem, kColLink, kColSys, kColCount };
struct Theme { unsigned char rgb[kColCount][3]; };
struct Slot {
 signed char slot;              // android_touch.hpp slot: 0 stick, 1 right stick, 2-5 Cross Circle Square Triangle, 7 L1, 8 R1, 9 START, 10 D-pad, 12 SELECT, 13-21 extra
 Anchor anchor; float x, y, r;  // the default place
 unsigned send;                 // what it sends (android_touch.hpp's bit namespace); 0 = the slot's own default
 const char* label;             // big text; "" = the slot's own symbol (the PlayStation glyph on a face button, none on a stick or the D-pad)
 const char* caption;           // small text: the action, or the console button the label stands for
 Col col;                       // colour role
 Anchor barAnchor; float bx, by;// a second place, used when the game picture leaves side bars at least Layout::barMin display heights wide (phones)
};
struct Layout {
 const char* key;               // saved-layout key tag: settings.ini touch_layout_<key>_<first six of the id> (each layout keeps its own player edits)
 const char* name;              // the touch profile's name (Controls page) and the editor's LAYOUT pill
 const Slot* slots; int count;
 float pictureAspect;           // the shape of the game picture the bars are measured from
 float barMin;                  // side-bar width (display heights) from which slots use their bar place
 float dpad[5];                 // D-pad feel: [0] engage, [1] release (fractions of the radius), [2] / [3] the diagonal assist (a diagonal when the minor
                                //   axis > [2] and > [3] x the major), [4] the cardinal bias: a diagonal needs minor >= [4] x major (0 = off, the shared pad)
 float repressSec;              // a second finger landing on a button already held releases it this long, then presses it again (0 = off)
 bool faceGrid;                 // the PSP "locked grid" face-button diamond applies (false: this layout places the four face buttons itself)
 const Theme* theme;
};
struct GameLayouts { const char* game; const Layout* const* variants; int count; };

// ---- Naruto Shippuden: Ultimate Ninja 5 (SLES55605, PS2) ----
// What the game needs (its own EU text in PRG/TEXTENG.BIN, move lists; 2026-11-15 15:35): Circle attack (combos, mashed), Cross jump
// (double taps; Up/Down + Cross = side jump between the two planes), Square throw / item, Triangle chakra (ougi prep, combo enders), L2 / R2 guard
// (held, + Left/Right = dodge) and substitution (pressed at the instant of a hit; a player guide's tip: alternate L2 and R2), L1 item select, R1 linked
// attack, R3 awaken (Master Mode), both analog sticks (Master Mode moves with the left stick; the ougi "Turn" contest spins the left AND right
// sticks), the D-pad (every command is a cardinal direction: Up,Up / Down,Down + Circle, Back + Circle, hold Down = chakra, hold Up = taunt).
// The PS2 picture is 4:3 (host-n6/nimbushost_ps2_gfx.c:145): on a 20:9 phone everything fits in the black side bars.
inline constexpr unsigned kSendL2 = input::touch_macro_bit(0), kSendR2 = input::touch_macro_bit(1), kSendR3 = input::kBitR3;   // PS2 L2 / R2 / R3 (ps2_graphics_hooks.hpp NIMBUS_PS2_TOUCH_BITS; host-n6 0x80 = R3)
// The look: charcoal glass, the launcher's ki orange / gold (the game's own HUD frames are orange-gold), the PlayStation symbol colours of the PSP
// profile (android_touch.hpp face buttons), crimson guard, cyan item, gold link, steel for system buttons.
inline constexpr Theme kShinobiTheme{{{14, 12, 22}, {255, 146, 32}, {255, 206, 64}, {242, 245, 255}, {110, 150, 235}, {235, 80, 80}, {230, 130, 200}, {90, 215, 140},
                                      {235, 90, 60}, {76, 206, 255}, {255, 214, 96}, {176, 186, 214}}};
// A, NINJA ARC (the default): a big ATTACK (Circle) where the right thumb rests is the hub; CHAKRA (Triangle) above, THROW (Square) left, JUMP
// (Cross) down-left, GUARD (L2) down-right, each one hop from Circle and in the PlayStation relations; LINK, the right stick (TURN), AWAKEN and
// START above. Left thumb: the big D-pad (r .165 H), the stick and SUB (R2, so substitution can be drummed with both thumbs), ITEM (L1) above.
inline constexpr Slot kUn5Arc[] = {
 {10, kLeft, .305f, .695f, .165f, 0, "", "MOVE", kColAccent, kNone, 0.f, 0.f},
 {0, kLeft, .200f, .390f, .090f, 0, "", "STICK", kColAccent, kNone, 0.f, 0.f},
 {14, kLeft, .400f, .440f, .056f, kSendR2, "SUB", "R2", kColGuard, kNone, 0.f, 0.f},
 {7, kLeft, .255f, .225f, .048f, 0, "ITEM", "L1", kColItem, kNone, 0.f, 0.f},
 {12, kCentre, -.100f, .915f, .030f, 0, "SELECT", "", kColSys, kLeft, .335f, .079f},
 {2, kRight, .415f, .830f, .074f, 0, "", "JUMP", kColCross, kNone, 0.f, 0.f},
 {3, kRight, .270f, .680f, .090f, 0, "", "ATTACK", kColCircle, kNone, 0.f, 0.f},
 {4, kRight, .460f, .640f, .062f, 0, "", "THROW", kColSquare, kNone, 0.f, 0.f},
 {5, kRight, .300f, .485f, .062f, 0, "", "CHAKRA", kColTriangle, kNone, 0.f, 0.f},
 {13, kRight, .150f, .845f, .070f, kSendL2, "GUARD", "L2", kColGuard, kNone, 0.f, 0.f},
 {8, kRight, .330f, .330f, .048f, 0, "LINK", "R1", kColLink, kNone, 0.f, 0.f},
 {1, kRight, .165f, .265f, .080f, 0, "", "TURN", kColAccent, kNone, 0.f, 0.f},
 {15, kRight, .155f, .420f, .045f, kSendR3, "R3", "AWAKEN", kColSys, kNone, 0.f, 0.f},
 {9, kCentre, .100f, .915f, .030f, 0, "START", "", kColSys, kRight, .160f, .079f}};
// B, PLAYSTATION DIAMOND: the four face buttons in the standard diamond (equal, r .068 H, arm 1.18 x the diameter about R .315 / .700), GUARD above-left.
inline constexpr Slot kUn5Diamond[] = {
 {10, kLeft, .305f, .695f, .165f, 0, "", "MOVE", kColAccent, kNone, 0.f, 0.f},
 {0, kLeft, .200f, .390f, .090f, 0, "", "STICK", kColAccent, kNone, 0.f, 0.f},
 {7, kLeft, .255f, .225f, .048f, 0, "ITEM", "L1", kColItem, kNone, 0.f, 0.f},
 {14, kLeft, .400f, .440f, .056f, kSendR2, "SUB", "R2", kColGuard, kNone, 0.f, 0.f},
 {12, kCentre, -.100f, .915f, .030f, 0, "SELECT", "", kColSys, kLeft, .335f, .079f},
 {2, kRight, .315f, .86048f, .068f, 0, "", "JUMP", kColCross, kNone, 0.f, 0.f},
 {3, kRight, .15452f, .700f, .068f, 0, "", "ATTACK", kColCircle, kNone, 0.f, 0.f},
 {4, kRight, .47548f, .700f, .068f, 0, "", "THROW", kColSquare, kNone, 0.f, 0.f},
 {5, kRight, .315f, .53952f, .068f, 0, "", "CHAKRA", kColTriangle, kNone, 0.f, 0.f},
 {13, kRight, .470f, .375f, .060f, kSendL2, "GUARD", "L2", kColGuard, kNone, 0.f, 0.f},
 {8, kRight, .300f, .300f, .046f, 0, "LINK", "R1", kColLink, kNone, 0.f, 0.f},
 {1, kRight, .150f, .210f, .070f, 0, "", "TURN", kColAccent, kNone, 0.f, 0.f},
 {15, kRight, .120f, .330f, .036f, kSendR3, "R3", "AWAKEN", kColSys, kNone, 0.f, 0.f},
 {9, kCentre, .100f, .915f, .030f, 0, "START", "", kColSys, kRight, .160f, .079f}};
// C, CLAW: the arc of A for the right thumb, but GUARD and SUB sit at the TOP corners for the index fingers (four-finger grip: guard while attacking
// and moving), LINK takes A's guard spot.
inline constexpr Slot kUn5Claw[] = {
 {10, kLeft, .305f, .695f, .165f, 0, "", "MOVE", kColAccent, kNone, 0.f, 0.f},
 {0, kLeft, .420f, .420f, .075f, 0, "", "STICK", kColAccent, kNone, 0.f, 0.f},
 {14, kLeft, .340f, .225f, .068f, kSendR2, "SUB", "R2", kColGuard, kNone, 0.f, 0.f},
 {7, kLeft, .150f, .260f, .044f, 0, "ITEM", "L1", kColItem, kNone, 0.f, 0.f},
 {12, kCentre, -.100f, .915f, .030f, 0, "SELECT", "", kColSys, kLeft, .335f, .079f},
 {2, kRight, .415f, .830f, .074f, 0, "", "JUMP", kColCross, kNone, 0.f, 0.f},
 {3, kRight, .270f, .680f, .090f, 0, "", "ATTACK", kColCircle, kNone, 0.f, 0.f},
 {4, kRight, .460f, .640f, .062f, 0, "", "THROW", kColSquare, kNone, 0.f, 0.f},
 {5, kRight, .300f, .485f, .062f, 0, "", "CHAKRA", kColTriangle, kNone, 0.f, 0.f},
 {13, kRight, .340f, .225f, .068f, kSendL2, "GUARD", "L2", kColGuard, kNone, 0.f, 0.f},
 {8, kRight, .150f, .845f, .052f, 0, "LINK", "R1", kColLink, kNone, 0.f, 0.f},
 {1, kRight, .175f, .370f, .062f, 0, "", "TURN", kColAccent, kNone, 0.f, 0.f},
 {15, kRight, .105f, .230f, .042f, kSendR3, "R3", "AWAKEN", kColSys, kNone, 0.f, 0.f},
 {9, kCentre, .100f, .915f, .030f, 0, "START", "", kColSys, kRight, .160f, .079f}};
// Feel shared by the three: the shared D-pad engage / release (.28 / .22 r) and assist, plus a CARDINAL bias: a diagonal only when the minor axis is at
// least 50 % of the major (the 8-way sectors become 53 degrees cardinal, 37 diagonal; the shared pad turns a press near an arm's tip diagonal from 17
// degrees off the axis): every UN5 command is a cardinal direction. A second finger on a held button re-presses it after 40 ms
// (two-finger drumming counts in the mash contest; a single finger is unchanged).
inline constexpr Layout kUn5Layout0{"un5arc", "NINJA ARC", kUn5Arc, int(sizeof kUn5Arc / sizeof kUn5Arc[0]), 4.f / 3.f, .40f, {.28f, .22f, .16f, .40f, .50f}, .040f, false, &kShinobiTheme};
inline constexpr Layout kUn5Layout1{"un5dia", "PLAYSTATION DIAMOND", kUn5Diamond, int(sizeof kUn5Diamond / sizeof kUn5Diamond[0]), 4.f / 3.f, .40f, {.28f, .22f, .16f, .40f, .50f}, .040f, false, &kShinobiTheme};
inline constexpr Layout kUn5Layout2{"un5claw", "CLAW", kUn5Claw, int(sizeof kUn5Claw / sizeof kUn5Claw[0]), 4.f / 3.f, .40f, {.28f, .22f, .16f, .40f, .50f}, .040f, false, &kShinobiTheme};
inline constexpr const Layout* kUn5Layouts[] = {&kUn5Layout0, &kUn5Layout1, &kUn5Layout2};

// Control captions use bytes 1 through 4 for Cross, Circle, Square and Triangle.
// The layout painter draws those symbols. Chord targets send two simultaneous inputs.

inline constexpr unsigned kSendCross = input::kTouchCross, kSendCircle = input::kTouchCircle, kSendSquare = input::kTouchSquare, kSendTriangle = input::kTouchTriangle, kSendL3 = input::kBitL3;
// The Dragon Ball look of the DBZ games' own layouts: the launcher's navy glass and ki orange (TOUCH-CONTROLS.md "Visual language": navy #0a1640
// backings, orange #ffaa1e rims), gold, the PlayStation symbol colours, crimson guard, cyan, gold, steel.
inline constexpr Theme kKiTheme{{{10, 22, 64}, {255, 170, 30}, {255, 214, 64}, {242, 245, 255}, {110, 150, 235}, {235, 80, 80}, {230, 130, 200}, {90, 215, 140},
                                 {235, 90, 60}, {76, 206, 255}, {255, 214, 96}, {176, 186, 214}}};

// ---- Dragon Ball Z: Infinite World (SLUS21842, PS2) ----
// The original controller bindings follow the Budokai layout.
// Circle transform, Up + Circle ultimate), Cross guard (forward / back + guard = teleport counter; tapped in struggles); L1 charge (guard + L1 = aura
// guard), R1 aura dash, L2 Attack Through (ki burn), R2 heavy (= punch + kick), punch + guard and ki + guard throws; START; SELECT (Dragon Duel,
// Warrior's Training); D-pad or left stick, every command a direction + a button. No right stick, L3 or R3. The shared PS2 layout hid L2 / R2.
// BUDOKAI DIAMOND: the four face buttons in the PlayStation diamond (r .070, arm .150 about R .300 / .705); the chords sit on its corners, each between
// the two buttons it presses: HEAVY (R2, punch + kick) upper left, THROW (Square + Cross) lower left, KI THROW (Circle + Cross) lower right; DASH (R1)
// above. Left thumb: UN5's big D-pad (r .165) and stick, CHARGE (L1) one reach from the D-pad (aura guard = GUARD + CHARGE, two thumbs), L2 above.
inline constexpr Slot kIwDiamond[] = {
 {10, kLeft, .305f, .695f, .165f, 0, "", "MOVE", kColAccent, kNone, 0.f, 0.f},
 {0, kLeft, .200f, .390f, .090f, 0, "", "STICK", kColAccent, kNone, 0.f, 0.f},
 {7, kLeft, .400f, .440f, .048f, 0, "CHARGE", "L1", kColItem, kNone, 0.f, 0.f},
 {13, kLeft, .255f, .225f, .050f, kSendL2, "L2", "ATTACK THROUGH", kColGuard, kNone, 0.f, 0.f},
 {12, kCentre, -.100f, .915f, .030f, 0, "SELECT", "", kColSys, kLeft, .335f, .079f},
 {4, kRight, .450f, .705f, .070f, 0, "", "PUNCH", kColSquare, kNone, 0.f, 0.f},
 {5, kRight, .300f, .555f, .070f, 0, "", "KICK", kColTriangle, kNone, 0.f, 0.f},
 {3, kRight, .150f, .705f, .070f, 0, "", "KI", kColCircle, kNone, 0.f, 0.f},
 {2, kRight, .300f, .855f, .070f, 0, "", "GUARD", kColCross, kNone, 0.f, 0.f},
 {14, kRight, .450f, .555f, .050f, kSendR2, "HEAVY", "R2", kColLink, kNone, 0.f, 0.f},
 {15, kRight, .450f, .855f, .050f, kSendSquare | kSendCross, "THROW", "\x03+\x01", kColGuard, kNone, 0.f, 0.f},
 {16, kRight, .150f, .855f, .050f, kSendCircle | kSendCross, "KI THROW", "\x02+\x01", kColGuard, kNone, 0.f, 0.f},
 {8, kRight, .170f, .400f, .048f, 0, "DASH", "R1", kColLink, kNone, 0.f, 0.f},
 {9, kCentre, .100f, .915f, .030f, 0, "START", "", kColSys, kRight, .160f, .079f}};
// Feel as UN5: cardinal bias .50 (Budokai commands are cardinal directions + a button), the re-press for the struggles' Cross mashing.
inline constexpr Layout kIwLayout0{"iwdia", "BUDOKAI DIAMOND", kIwDiamond, int(sizeof kIwDiamond / sizeof kIwDiamond[0]), 4.f / 3.f, .40f, {.28f, .22f, .16f, .40f, .50f}, .040f, false, &kKiTheme};
inline constexpr const Layout* kIwLayouts[] = {&kIwLayout0};

// ---- Dragon Ball Z: Budokai Tenkaichi 3 (SLUS21678, PS2) ----
// The original controller bindings for this profile are
// left stick 3D movement (the D-pad is merged into it), Square rush, Triangle blast, Circle guard, Cross dash, L1 lock-on, L2 charge, R1 ascend, R2
// descend, R3 transform (tap + a direction = the form; held + a direction = fusion), L3 + R3 member switch, the right stick left / right, SELECT,
// START; L2 + Triangle (+ Up / Down) = the two Blast 2 and the Ultimate, L2 + Circle (+ Up) = the two Blast 1. The shared PS2 layout had no right
// stick, R3 or L3, and "L2 + a direction + a face button" needs three inputs with two thumbs.
// TENKAICHI DIAMOND: the left thumb gets the big stick (the mover) and the D-pad above it (menus, precise directions), CHARGE (L2) and LOCK (L1) above;
// the right thumb the diamond (r .066, arm .145 about R .305 / .700) with the chords on its corners: BLAST 2 (L2 + Triangle) and BLAST 1 (L2 + Circle)
// above, each next to its face button, so the stick picks Up / Down (Ultimate = BLAST 2 + Down) as on the pad; TRANSFORM (R3) and SWITCH (L3 + R3)
// below; ASCEND (R1) and DESCEND (R2) side by side above the diamond; the right stick top right.
inline constexpr Slot kBt3Diamond[] = {
 {0, kLeft, .305f, .695f, .140f, 0, "", "MOVE", kColAccent, kNone, 0.f, 0.f},
 {10, kLeft, .215f, .370f, .085f, 0, "", "D-PAD", kColAccent, kNone, 0.f, 0.f},
 {13, kLeft, .430f, .420f, .056f, kSendL2, "CHARGE", "L2", kColGuard, kNone, 0.f, 0.f},
 {7, kLeft, .330f, .200f, .046f, 0, "LOCK", "L1", kColItem, kNone, 0.f, 0.f},
 {12, kCentre, -.100f, .915f, .030f, 0, "SELECT", "", kColSys, kLeft, .335f, .079f},
 {4, kRight, .450f, .700f, .066f, 0, "", "RUSH", kColSquare, kNone, 0.f, 0.f},
 {5, kRight, .305f, .555f, .066f, 0, "", "BLAST", kColTriangle, kNone, 0.f, 0.f},
 {3, kRight, .160f, .700f, .066f, 0, "", "GUARD", kColCircle, kNone, 0.f, 0.f},
 {2, kRight, .305f, .845f, .066f, 0, "", "DASH", kColCross, kNone, 0.f, 0.f},
 {15, kRight, .450f, .555f, .050f, kSendL2 | kSendTriangle, "BLAST 2", "L2+\x04", kColLink, kNone, 0.f, 0.f},
 {16, kRight, .160f, .555f, .050f, kSendL2 | kSendCircle, "BLAST 1", "L2+\x02", kColLink, kNone, 0.f, 0.f},
 {17, kRight, .450f, .845f, .048f, kSendR3, "R3", "TRANSFORM", kColSys, kNone, 0.f, 0.f},
 {18, kRight, .160f, .845f, .048f, kSendL3 | kSendR3, "L3+R3", "SWITCH", kColSys, kNone, 0.f, 0.f},
 {8, kRight, .380f, .400f, .050f, 0, "ASCEND", "R1", kColItem, kNone, 0.f, 0.f},
 {14, kRight, .220f, .400f, .050f, kSendR2, "DESCEND", "R2", kColItem, kNone, 0.f, 0.f},
 {1, kRight, .150f, .230f, .065f, 0, "", "R-STICK", kColAccent, kNone, 0.f, 0.f},
 {9, kCentre, .100f, .915f, .030f, 0, "START", "", kColSys, kRight, .160f, .079f}};
// Feel: the cardinal bias .50 for the D-pad (menus; the stick moves), the re-press for the clashes' mashing.
inline constexpr Layout kBt3Layout0{"bt3dia", "TENKAICHI DIAMOND", kBt3Diamond, int(sizeof kBt3Diamond / sizeof kBt3Diamond[0]), 4.f / 3.f, .40f, {.28f, .22f, .16f, .40f, .50f}, .040f, false, &kKiTheme};
inline constexpr const Layout* kBt3Layouts[] = {&kBt3Layout0};

// The table: one row per game that has its own layouts (exact game id, as input_map.hpp kGameRows). The first variant is the default.
inline constexpr GameLayouts kGameLayouts[] = {{"SLES55605", kUn5Layouts, 3}, {"SLUS21842", kIwLayouts, 1}, {"SLUS21678", kBt3Layouts, 1}};
inline const GameLayouts* for_game(const char* id) {
 if (!id || !id[0]) return nullptr;
 for (const auto& g : kGameLayouts) if (!std::strcmp(id, g.game)) return &g;
 return nullptr;
}
}
