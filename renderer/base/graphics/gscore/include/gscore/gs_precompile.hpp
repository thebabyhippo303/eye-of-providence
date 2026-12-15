// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Startup builder and reference counts for the optional profile checks.
#include <cstddef>
#include <string_view>

#include "gs_boot.hpp"   // StencilRule

namespace nimbus::gscore::precompile {
inline constexpr bool kBootSetImplemented = true;    // plan step 4 landed 2026-11-10: gscore/gs_boot.hpp is the set's single definition
// The two counts are those of the REFERENCE device class (per-draw blend state, dual-source blending, a stencil): 26 draw pipelines
// (2 depth classes x (6 variants x fs_main + 6 x dual source + 1 fs_rmw)) + present + guest readback + stencil fill; shader modules:
// draw, draw (dual source), present, stencil fill, readback. A device without per-draw blend builds the fixed blend table instead
// (80 + 3 with dual source); boot_counts() gives the counts of the device the front end runs on. gs_hw.cpp static_asserts both
// values against gs_boot.hpp.
inline constexpr std::size_t kBootPipelines = 93;     // pipelines build_boot_set() creates; checked against the boot log ("[pipes] LOCKED")
inline constexpr std::size_t kBootShaderModules = 5;  // shader modules build_boot_set() creates
// Known profiles select their measured stencil policy. A generic frame keeps
// the stencil for its full lifetime, independent of a title ID.
// Measured on the RP5 (Adreno 650, 3x, offscreen replays of fight captures, every shader folded; GPU ms a frame, keep / live /
// live-buffer). Infinite World fights 17.19 / 16.42 / 15.85, 14.72 / 13.45 / 12.88, 13.19 / 12.44 /
// 12.41, 13.48 / 12.17 / 12.20, character select 24.36 / 19.06 / 19.05; Super DBZ fights 11.62 / 12.11 / 12.13, 11.81 / 11.91 / 11.82,
// 11.51 / 11.46 / 11.45.
// Optional renderer behaviors are selected per title. Infinite World and Super DBZ have none and
// draw exactly as in 2.0. kGs21Merge: the merge circuit (PMODE EN1 + EN2, MMOD 1, SLBG 0: circuit 2 under circuit 1 by ALP; SLUS21678 shows
// one buffer through both circuits one line apart, ALP 0x7F; 2.0 presents circuit 1). kGs21AnyScale: a display buffer that exists only at
// another scale is presented from it (nearest; 2.0: black). kGs21Shuffle: a draw through a 16-bit view of a 32-bit buffer, proven to pair
// halves of the same pixels, is drawn as a half move (gs_hw.cpp try_shuffle). kGs21IndexRead: PSMT8H / T4HL / T4HH over a CT32 colour target
// of the same buffer through the GPU CLUT (texmode 4). kGs21WriteSplit: an upload addressed past a target's height into the buffer that follows
// it in memory is written there (2.0: dropped).
// (Their own table, kGameGs21 below: the rows of kGameChoices keep the form the build gate reads.)
enum : uint32_t { kGs21None = 0, kGs21Merge = 1, kGs21AnyScale = 2, kGs21Shuffle = 4, kGs21IndexRead = 8, kGs21WriteSplit = 16, kGs21ReadInside = 32, kGs21KeyColours = 64,
                  kGs21AlphaOnly = 128, kGs21FixCopy = 256, kGs21SubmitThread = 512, kGs21Outline = 1024, kGs21Rows = 2048, kGs21Fog = 4096, kGs21NoDeadDepth = 8192, kGs21Blur = 16384,
                  kGs21DepthAlias = 32768, kGs21RtwContent = 65536, kGs21OwnRows = 131072, kGs21NativeRows = 262144, kGs22NativeGlow = 524288,
                  kGs24YyhRows = 1048576 };   // 2.4: the game's own rows of gs_yyh_rows.hpp (BootCaps.rowset 3: the shared rows + the UN5 rows + its own)
// kGs22NativeGlow combines the native glow passes behind an optional setting.
// The original glow chain (three bilinear copies from 512 to 256 to 128 to 64, then compositing from 64 to 256
// in offset layers blended at the vertex alpha: five render passes) as TWO native passes (fs_un5_glow): the frame straight into the 64-wide page through
// the box the three copies add up to, then the 64-wide page straight into the 256-wide one through the taps and weights the two layered copies add up to,
// worked out from the game's own sprites each frame. Not pixel-exact (each of the game's passes rounds to 8 bits, and nested bilinear reads are folded
// into one). The pipeline is part of the boot set; it is drawn only while the player's "Native glow" option is on (GsRenderOptions::perf_options bit 1).
// kGs21OwnRows (2026-11-15, 2.2 UN5 performance): the game's own hot-pass rows (gs_boot.hpp kRowUn5Only, BootCaps.rowset 2) are built at
// boot and background folding is off (as BT3's kGs21Rows does for its rows): its hot shapes draw folded from the first frame, nothing compiles in play.
// kGs21RtwContent (2026-11-15, 2.2 UN5 performance): BT3's kept target writes (gs_hw.cpp RtwKeep) matched by the upload's CONTENT and
// destination instead of its id, and kept from the first write. SLES55605 re-sends the same small uploads (its HUD palettes) onto its live
// 256x256 glow buffer under a new id each time, ~168 a frame; each was a queue write + a submit (13.9 ms of a 24 ms frame at 3x).
// kGs21DepthAlias (2026-11-14, 2.2 UN5 shadow volumes): GS memory is one, so a Z buffer is also a picture and a picture can be a Z buffer.
// SLES55605 reads the scene depth (ZBUF bp 7680) as a PSMZ24 TEXTURE into a 256x256 PSMZ24 COLOUR target (bp 15360), then binds 15360 as
// the ZBUF of its shadow-volume count (ZTST GREATER). Here colour and depth targets are separate textures, so (a) a depth target named as a
// Z-format texture is read at texel coordinates (texmode 8: the stored Z word as GS bytes, f5.z its range) and (b) a depth target bound for a
// draw takes its colour twin's words (same bp / fbw / Z psm) when the twin was drawn after it (fs_depth_from_colour, one boot pipeline).
// Without it the volumes test against an empty depth and every side is counted: the diagonal rays across UN5's fights.
// kGs21Blur combines the glow
// blur (a run of full-target bilinear copies between its two 64-wide work pages, eleven a chain, two chains a frame: one render pass each) as
// ONE native pass (fs_bt3_blur): the same taps and weights the run adds up to, computed in float and stored once, so not pixel-exact (each
// of the game's passes rounds to 8 bits). The pipeline is part of the boot set on every device; the pass is drawn where the tile pass cuts
// are on (gs_hw.cpp TILE: devices without dual-source blending) or with GSCORE_BT3_NATIVE_BLUR=1; =0: never.
// kGs21NoDeadDepth (2026-11-12, review 2 P6): a draw whose depth test is ALWAYS with depth writes masked gets no depth attachment of its own
// (SLUS21678's post chain: TEST 0x30000 + ZMSK on 256/128/64-wide work pages, each of which had its own depth target attached and cleared).
// kGs21Fog computes the depth tone
// (StgFog_Draw: depth table into the frame's alpha, then the half-size copy blended back by that alpha) as ONE native pass (fs_fog): the table
// read from its palette, weight clamped to 1, hardware blending, no read-modify-write. The pass's pipeline is part of the boot set.
// kGs21Rows selects dedicated hot-pass rows through BootCaps.rowset 1, kRowBt3Only and kRowNotBt3.
// kGs21Outline handles the outline construction
// (ObjOutline_Draw: the id page read through the outline palette into a 16-bit work page three times, the work page read back into the frame's
// alpha, then Cd - 0x64 * Ad) is replaced by ONE native pass (fs_outline): edges of the object ids, darkened by hardware reverse subtraction.
// kGs21SubmitThread (GS lane, SUBMIT brief, 2026-11-12): the renderer thread records its Dawn encoder and queue calls and ONE submit thread replays
// them, in the same order, and submits (gs_hw.cpp SubCmd; the live renderer's submit thread is aurora's render worker, as for the GameCube games).
// Same commands, same order, same pictures; only the thread that makes the Dawn calls changes. 2.0 (and every game without it): all on the renderer thread.
// kGs21KeyColours: an indexed texture's HD pack key names its palette by the COLOURS only (the CLUT hash of the key string is taken with every
// alpha byte zero), the replacement takes the alpha of the original texel, and the renderer's own HD cache stays keyed by the full palette.
// SLUS21678 rewrites the palette alpha of a model per object at run time (BtlObjMdl_InitAlphaSlots): TEX lane key rule B.
// kGs21AlphaOnly: a blended draw that writes no colour channel of a CT32 target is drawn without blending (the GS blends RGB only and writes
// As to alpha, so Ad, As or FIX over 0x80, COLCLAMP and PABE cannot change it); 2.0: the read-modify-write program. SLUS21678's post chain
// writes depth and glow weights into alpha behind FBMSK 0x00FFFFFF, about five full-screen passes a fight frame.
// kGs21FixCopy: ((A - B) * FIX >> 7) + D with FIX 0x80, A = Cs and B the same term as D (Cd or 0) is Cs for every input, whatever COLCLAMP and PABE
// say: the draw is drawn unblended (2.0: with COLCLAMP off, the read-modify-write program). SLUS21678's shadow silhouettes (program 2b into the
// shadow page, ALPHA 0x64 FIX 0x80, COLCLAMP off): 2.9 ms of a 3x fight frame in four read-modify-write batches (GS-LOG G20).
// the behaviours that need the 2.1 shader texts (gs_hw_wgsl.hpp kGsWgslRender21 / kGsWgslPresent21): a game with none of them is drawn with
// the existing shader text, layouts and bind groups when constructing the renderer.
inline constexpr uint32_t kGs21Shader = uint32_t(kGs21Merge | kGs21AnyScale | kGs21Shuffle | kGs21IndexRead | kGs21Outline | kGs21Fog | kGs21DepthAlias);
// 2.1: boot pipelines a game's native effects add (each one pipeline): counted by Ps2Graphics::boot_counts and in gs_boot.hpp's cap checks
// the player's performance options of a game, as bits of GsRenderOptions::perf_options. Default 0 = the exact picture.
// 1 native glow (kGs22NativeGlow) | 4 over-bright blends by hardware (clamped at 1.0) | 8 the low alpha test dropped where it only cuts near-zero alpha.
// Bit 2 is reserved. Alternating glow and shadow updates caused visible flicker on Android.
enum : uint32_t { kPerfNativeGlow = 1, kPerfFastBright = 4, kPerfFastCutout = 8 };
constexpr uint32_t perf_options_available(uint32_t g21) { return (g21 & kGs21NativeRows) ? (uint32_t(kPerfFastBright | kPerfFastCutout) | ((g21 & kGs22NativeGlow) ? uint32_t(kPerfNativeGlow) : 0u)) : 0u; }
constexpr unsigned native_effect_pipelines(uint32_t g21) { return ((g21 & kGs21Outline) ? 1u : 0u) + ((g21 & kGs21Fog) ? 1u : 0u) + ((g21 & kGs21Blur) ? 1u : 0u) + ((g21 & kGs21DepthAlias) ? 1u : 0u) + ((g21 & kGs22NativeGlow) ? 1u : 0u); }
struct GameChoice { std::string_view id; StencilRule stencil; };
inline constexpr GameChoice kGameChoices[] = {
    {"SLUS21842", StencilRule::LiveBuffer},   // Dragon Ball Z: Infinite World
    {"SLUS21442", StencilRule::Keep},   // Super Dragon Ball Z
    {"SLUS21678", StencilRule::LiveBuffer},   // Dragon Ball Z: Budokai Tenkaichi 3
    {"SLES55605", StencilRule::LiveBuffer},   // Naruto Shippuden: Ultimate Ninja 5 (Europe)
    {"SLPS25499", StencilRule::LiveBuffer},   // Yu Yu Hakusho Forever (Japan)
};
constexpr const GameChoice* game_choice(std::string_view id) { for (const GameChoice& g : kGameChoices) if (g.id == id) return &g; return nullptr; }
constexpr StencilRule stencil_for(std::string_view id) {
  const auto* choice = game_choice(id);
  return choice ? choice->stencil : StencilRule::Keep;
}
struct Gs21Choice { std::string_view id; uint32_t gs21; };
// STUTTER-FP-BEGIN gscore-gs21
// Changing a row changes the program inventory that the fingerprint describes.
inline constexpr Gs21Choice kGameGs21[] = {
    {"SLUS21678", uint32_t(kGs21Merge | kGs21AnyScale | kGs21Shuffle | kGs21IndexRead | kGs21WriteSplit | kGs21ReadInside | kGs21KeyColours | kGs21AlphaOnly | kGs21FixCopy | kGs21SubmitThread | kGs21Outline | kGs21Rows | kGs21Fog | kGs21Blur)},   // Dragon Ball Z: Budokai Tenkaichi 3 (kGs21NoDeadDepth measured slower: 2026-11-12 matched runs 37.9 vs 40.3 at 4x)
    {"SLES55605", uint32_t(kGs21Merge | kGs21AnyScale | kGs21KeyColours | kGs21DepthAlias | kGs21RtwContent | kGs21OwnRows | kGs21NativeRows | kGs22NativeGlow)},   // 2.2 Ultimate Ninja 5: the behaviours its own frames called for (w002: merge circuit, display at another scale) + TEX key rule B
    {"SLPS25499", uint32_t(kGs21Merge | kGs21AnyScale | kGs21IndexRead | kGs21NativeRows | kGs24YyhRows)},   // YYH uses merge, scaling, indexed color, native geometry, early Z, and a separate row set.
};
// STUTTER-FP-END gscore-gs21
constexpr uint32_t game_gs21(std::string_view id) { for (const Gs21Choice& g : kGameGs21) if (g.id == id) return g.gs21; return kGs21None; }

// Creates the whole set on the creation pool. front_end: a nimbus::sagas::Ps2BootArgs (native/sagas/ps2_graphics.hpp): the PS2 front
// end and the game id (its row above). Defined in native/sagas/ps2_graphics.cpp.
void build_boot_set(void* front_end);
// What build_boot_set() creates on the device the front end runs on.
void boot_counts(void* front_end, std::size_t* pipelines, std::size_t* shader_modules);
}  // namespace nimbus::gscore::precompile
