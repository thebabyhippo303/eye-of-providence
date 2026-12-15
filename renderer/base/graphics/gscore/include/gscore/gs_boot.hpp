// Copyright (c) 2026 The Nimbus Project. All rights reserved.
#pragma once
// The startup set and draw-state selection rules are defined together.
// Generic pipelines handle states that have no specialized row.
//
// A draw pass's state key (the K_* word gs_hw.cpp's key_of builds) is split into
//   - what a boot pipeline BAKES (StaticKey): depth attachment, program (fs_main / dual source / fs_rmw), shader variant and, only on
//     a device WITHOUT per-draw blend state, the blend state + colour write mask (an entry of a fixed table);
//   - everything else, set per draw on the render pass: depth compare and write, the stencil DATE test and its operation, and the
//     blend state + write mask where the device can (scissor, blend constant and stencil reference always were per draw).
// Every draw resolves to a boot pipeline BY RULE:
//   1. a draw with a sub-pass whose (program, blend, write mask) is not in the fixed table goes to the read-modify-write program
//      (the whole GS blend equation and FBMSK in the shader; one pipeline per depth class), exactly as the draws the blend unit
//      cannot express always did;
//   2. a sub-pass uses its most specific shader variant when the set holds it for that blend entry, else the base variant, which
//      rule 1 guarantees.
// Nothing here depends on which games or scenes were ever played; the table only decides which states take the faster
// fixed-function path. Pure constexpr: the boot builder, the draw path, the tools and the CPU sweep test all read this file.
#include <cstdint>
// STUTTER-FP-SKIP-BEGIN yyh-rows
#include "gs_yyh_rows.hpp"   // 2.4: Yu Yu Hakusho Forever's own rows (fingerprint key SLPS25499; tests/stutter_gate/fingerprint.py strips these splices)
// STUTTER-FP-SKIP-END yyh-rows

namespace nimbus::gscore {

// GS blend factor index of a fixed-function key (gs_hw.cpp to_factor()).
enum Fac : uint8_t { F_ZERO, F_ONE, F_SRCA, F_INV_SRCA, F_CONST, F_INV_CONST };

// The state key of one draw pass.
enum : uint32_t { K_RMW = 1u, K_DEPTH = 2u, K_ZCMP_SHIFT = 2, K_ZWRITE = 16u, K_WMASK_SHIFT = 5, K_BLEND = 1u << 9, K_SRC_SHIFT = 10, K_DST_SHIFT = 14, K_OP_SHIFT = 18,
                  K_STEN = 1u << 20, K_SOP_SHIFT = 21, K_SCMP_ALWAYS = 1u << 23, K_DS = 1u << 24 };   // sop 3 = replace (maintenance, compare Always); stencil DATE: test Equal DATM; pass op 0 keep, 1 increment, 2 decrement
// The key bits by group: a boot pipeline bakes K_STATIC (and K_BLENDSTATE without per-draw blend); the rest is per-draw state.
inline constexpr uint32_t K_DEPTHSTATE = (3u << K_ZCMP_SHIFT) | K_ZWRITE, K_STENCILSTATE = K_STEN | (3u << K_SOP_SHIFT) | K_SCMP_ALWAYS,
                          K_BLENDSTATE = (15u << K_WMASK_SHIFT) | K_BLEND | (15u << K_SRC_SHIFT) | (15u << K_DST_SHIFT) | (3u << K_OP_SHIFT), K_STATIC = K_RMW | K_DEPTH | K_DS;

enum class Program : uint8_t { Main = 0, Dual = 1, Rmw = 2 };

// Stencil handling for the alpha most significant bit used by destination alpha tests.
// Known profiles can select a rule. Generic sessions keep the stencil throughout the frame.

//   Keep        kept and maintained to the end of the frame: no refill, but every later alpha write also writes the stencil
//   Live        given up when no DATE draw follows on the same target record (1.9's rule); the next DATE draw refills it
//   LiveBuffer  given up when no DATE draw follows on the same colour buffer (FBP, FBW, PSM), whichever record reaches it
enum class StencilRule : uint8_t { Keep = 0, Live = 1, LiveBuffer = 2, Unset = 0xFF };
constexpr const char* stencil_rule_name(StencilRule r) { return r == StencilRule::Keep ? "keep" : r == StencilRule::Live ? "live" : r == StencilRule::LiveBuffer ? "live-buffer" : "unset"; }

// The shape word of a draw pass (what gs_hw.cpp's spec_of builds; the same bit positions as the shader's SPEC / SMASK overrides).
enum : uint32_t { S_TME = 1u, S_FST = 2u, S_FGE = 4u, S_IIP = 8u, S_LINEAR = 16u, S_TEXMODE_SHIFT = 8, S_TEXMODE = 15u << 8, S_AGATE = 1u << 16, S_MGATE = 1u << 17,
                  S_GATES = 3u << 16, S_LEAN = 1u << 25 };
// Shader variants: the uber shader with a few fields folded in (override SMASK = the folded fields, SPEC = their values). Fixed list.
//   Generic  nothing folded; the alpha-test and MSB gates (discard) are compiled in. Fits every pass. The only variant of fs_rmw.
//   NoGate   the gates folded OFF: no discard in the shader, so early depth / hidden-surface removal stay on. Fits a pass without gates.
//   Flat     untextured, no gates.            Tex      textured from a hardware-format texture (texmode 2), no gates.
//   TexGate  as Tex, with the gates.          Lean     the float path of the dominant category (textured, hardware-blended triangle;
//                                                      fs_main only: the dual-source entry point has no lean path).
// Generic and NoGate are the BASE variants: every fixed-table entry has both.
enum class Variant : uint16_t { Generic = 0, NoGate = 1, Flat = 2, Tex = 3, TexGate = 4, Lean = 5, Exact0 = 6 };
// The pass shape is a word of shader options (the
// texture and alpha functions, target format, fog, shading, filtering, effect flags,
// alpha-only work and other gates). Early specialization left several branches
// running per pixel, notably discard on opaque draws. On an RP5, one 3×
// offscreen replay took 22.9 ms with partial folding and 17.2 ms after
// specializing the full state. The earlier reference took 16.4 ms.
// The remaining difference reflected the stencil policy in gs_hw.cpp.
// An exact row folds S_ALL and is selected only when the complete shape word,
// program, depth class and blend entry match.
// Each row represents one startup pipeline for a specific combination.
// The table contains the most frequently used
// draws for the common profiles on each supported device class. Unlisted states
// continue to use their general pipelines.

inline constexpr uint32_t S_TFX = 3u << 18, S_TCC = 1u << 20, S_FMT = 3u << 21, S_XFF = 1u << 23, S_AONLY = 1u << 24;
inline constexpr uint32_t S_EXACT_FIELDS = 31u | S_TFX | S_TCC | S_FMT | S_XFF | S_AONLY;
inline constexpr uint32_t S_MODEL_FUSED = 1u << 27;
inline constexpr uint32_t S_NATIVE_TRI = 1u << 26;   // BT3-only triangle shader, selected only when its boot row exists
inline constexpr uint32_t S_ALL = S_EXACT_FIELDS | S_TEXMODE | S_GATES | S_LEAN | S_NATIVE_TRI | S_MODEL_FUSED;   // the whole shape word (what gs_hw.cpp's spec_of builds)
// spec: the pass's whole shape word. program: 0 fs_main, 1 dual source, 2 read-modify-write. blend: the row's entry in its program's
// fixed table (kMainBlends / kDualBlends; a device with per-draw blend builds ONE pipeline for the rows that differ only in it);
// kRowAnyBlend for the RMW program (it bakes no blend). classes: 1 devices with dual-source blending, 2 devices without, 3 both.
// Class bits 2 and 3 narrow a row to or exclude it from the SLUS21678 profile.
// Shared rows remain available to all profiles. Row set 0 uses shared states only.
// Row set 1 includes kRowBt3Only and excludes kRowNotBt3.
struct ExactUse { uint32_t spec; uint8_t program, has_depth, blend, classes; };
inline constexpr uint8_t kRowBt3Only = 4, kRowNotBt3 = 8;
// 2.2 (2026-11-15): kRowUn5Only rows are in SLES55605's set only (BootCaps.rowset 2, kGs21OwnRows); rowsets 0 and 1 never build them, so
// Infinite World's, Super DBZ's and BT3's sets stay exactly as they were. UN5's set = the shared rows (rowset 0's) + its own.
// kRowDynOnly entries require dynamic blend state. The other device classes
// blend state (BootCaps.dynamic_blend: the desktop class, Linux and Windows); the phones' sets (fixed blend tables) never build them.
inline constexpr uint8_t kRowDynOnly = 64;
inline constexpr uint8_t kRowUn5Only = 16, kRowUn5Also = 32;   // kRowUn5Also: a BT3-only row that UN5's set builds too (the same pass)
inline constexpr uint8_t kRowAnyBlend = 0xFF;
inline constexpr ExactUse kExact[] = {
    {0x00040213u, 0, 1, 0, 3 | kRowNotBt3},   // main | textured UV, hw texture, decal, vertex alpha, bilinear, flat | opaque, colour + alpha | rt+uploaded | IW 50.0% (iwk-f4000, nodual); bootE 40.0% (bootE, nodual)
    {0x00000010u, 0, 1, 5, 3},   // main | untextured (linear bit), flat | alpha only | untextured | IW 24.2% (fp-f11180, nodual)
    {0x00100219u, 0, 1, 0, 3 | kRowNotBt3},   // main | textured STQ, hw texture, modulate, tex alpha (TCC), bilinear, gouraud | opaque, colour + alpha | uploaded | IW 26.8% (iwk-f21000, nodual)
    {0x00100213u, 0, 1, 1, 2},   // main | textured UV, hw texture, modulate, tex alpha (TCC), bilinear, flat | alpha blend, colour only | rt+uploaded | IW 34.9% (iwk-f9700, slide); bootE 20.0% (bootE, slide)
    {0x01100213u, 0, 1, 5, 2 | kRowNotBt3},   // main | textured UV, hw texture, modulate, tex alpha (TCC), bilinear, flat, alpha-only pass | alpha only | uploaded | IW 34.9% (iwk-f9700, slide); bootE 20.0% (bootE, slide)
    {0x00000010u, 0, 1, 0, 3},   // main | untextured (linear bit), flat | opaque, colour + alpha | untextured | IW 24.2% (fp-f11180, nodual)   // 2.2 2026-11-16: BT3 takes this row too (2.2 harvest d51: adreno 4, mali 304)
    {0x00040213u, 0, 1, 1, 2 | kRowNotBt3},   // main | textured UV, hw texture, decal, vertex alpha, bilinear, flat | alpha blend, colour only | rt+uploaded | IW 50.0% (iwk-f4000, nodual); bootE 40.0% (bootE, nodual)
    {0x00000010u, 0, 1, 1, 2 | kRowNotBt3},   // main | untextured (linear bit), flat | alpha blend, colour only | untextured | IW 24.2% (fp-f11180, nodual)
    {0x00100213u, 1, 1, 0, 1},   // dual | textured UV, hw texture, modulate, tex alpha (TCC), bilinear, flat | alpha blend with the alpha written | uploaded | IW 54.3% (iwk-f8950, ref); bootE 33.3% (bootE, ref)
    {0x00100219u, 0, 1, 1, 2 | kRowNotBt3},   // main | textured STQ, hw texture, modulate, tex alpha (TCC), bilinear, gouraud | alpha blend, colour only | uploaded | IW 26.8% (iwk-f21000, nodual)
    {0x00110219u, 0, 1, 1, 2 | kRowNotBt3},   // main | textured STQ, hw texture, modulate, tex alpha (TCC), bilinear, gouraud, ALPHA-TEST GATE | alpha blend, colour only | uploaded | IW 14.2% (fp-f11560, ref); SDBZ 49.4% (sdk-f9000, slide)
    {0x01110219u, 0, 1, 5, 2 | kRowNotBt3},   // main | textured STQ, hw texture, modulate, tex alpha (TCC), bilinear, gouraud, ALPHA-TEST GATE, alpha-only pass | alpha only | uploaded | SDBZ 49.4% (sdk-f9000, slide)
    {0x00110219u, 1, 1, 0, 1 | kRowNotBt3},   // dual | textured STQ, hw texture, modulate, tex alpha (TCC), bilinear, gouraud, ALPHA-TEST GATE | alpha blend with the alpha written | uploaded | SDBZ 79.1% (sdk-f14000, ref)
    {0x00000018u, 0, 1, 0, 3 | kRowNotBt3},   // main | untextured (linear bit), gouraud | opaque, colour + alpha | untextured | IW 16.3% (fp-f11560, ref)
    {0x00110219u, 0, 1, 0, 3 | kRowNotBt3},   // main | textured STQ, hw texture, modulate, tex alpha (TCC), bilinear, gouraud, ALPHA-TEST GATE | opaque, colour + alpha | uploaded | IW 14.2% (fp-f11560, ref); SDBZ 49.4% (sdk-f9000, nodual)
    {0x00800010u, 0, 1, 2, 3 | kRowNotBt3},   // main | untextured (linear bit), flat, exact-blend term (xff) | additive | untextured | IW 19.3% (iwk-f15500, ref)
    {0x00100213u, 0, 1, 0, 3},   // main | textured UV, hw texture, modulate, tex alpha (TCC), bilinear, flat | opaque, colour + alpha | rt+uploaded | IW 34.9% (iwk-f9700, nodual); bootE 20.0% (bootE, nodual)
    {0x00040213u, 1, 1, 0, 1 | kRowNotBt3},   // dual | textured UV, hw texture, decal, vertex alpha, bilinear, flat | alpha blend with the alpha written | rt+uploaded | IW 28.0% (iwk-f1500, ref); bootE 33.3% (bootE, ref)
    {0x01040213u, 0, 1, 5, 2 | kRowNotBt3},   // main | textured UV, hw texture, decal, vertex alpha, bilinear, flat, alpha-only pass | alpha only | rt+uploaded | IW 25.0% (iwk-f4000, slide); bootE 20.0% (bootE, slide)
    {0x01100219u, 0, 1, 5, 2 | kRowNotBt3},   // main | textured STQ, hw texture, modulate, tex alpha (TCC), bilinear, gouraud, alpha-only pass | alpha only | uploaded | IW 12.0% (iwk-f12500, slide)
    {0x00120213u, 1, 1, 0, 1 | kRowNotBt3},   // dual | textured UV, hw texture, modulate, tex alpha (TCC), bilinear, flat, MSB GATE | alpha blend with the alpha written | uploaded | IW 47.3% (iw-charsel, ref)
    {0x00900219u, 0, 1, 2, 3 | kRowNotBt3},   // main | textured STQ, hw texture, modulate, tex alpha (TCC), bilinear, gouraud, exact-blend term (xff) | additive | uploaded | IW 40.8% (iwk-f14900, ref)
    {0x00000018u, 0, 1, 1, 2 | kRowNotBt3},   // main | untextured (linear bit), gouraud | alpha blend, colour only | untextured | IW 16.3% (fp-f11560, ref)
    {0x00130219u, 0, 1, 0, 1 | kRowNotBt3},   // main | textured STQ, hw texture, modulate, tex alpha (TCC), bilinear, gouraud, ALPHA-TEST GATE, MSB GATE | opaque, colour + alpha | uploaded | IW 18.3% (fp-f11440, ref)
    {0x00120219u, 1, 1, 0, 1 | kRowNotBt3},   // dual | textured STQ, hw texture, modulate, tex alpha (TCC), bilinear, gouraud, MSB GATE | alpha blend with the alpha written | uploaded | IW 10.9% (fp-f12300, ref)
    {0x00110209u, 1, 1, 0, 1 | kRowNotBt3},   // dual | textured STQ, hw texture, modulate, tex alpha (TCC), gouraud, ALPHA-TEST GATE | alpha blend with the alpha written | rt+uploaded | IW 14.6% (iwk-f21000, ref); SDBZ 2.1% (sdk-f17000, ref)
    {0x00100219u, 1, 1, 0, 1 | kRowNotBt3},   // dual | textured STQ, hw texture, modulate, tex alpha (TCC), bilinear, gouraud | alpha blend with the alpha written | uploaded | IW 12.9% (fp-f11900, ref)
    {0x00900213u, 0, 1, 2, 3 | kRowNotBt3},   // main | textured UV, hw texture, modulate, tex alpha (TCC), bilinear, flat, exact-blend term (xff) | additive | uploaded | IW 11.6% (iwk-f10900, ref)
    {0x00000010u, 1, 1, 0, 1},   // dual | untextured (linear bit), flat | alpha blend with the alpha written | untextured | IW 19.4% (fp-f11180, ref)   // 2.2 2026-11-16: BT3 takes this row too (2.2 harvest d51: desktop 4756)
    {0x01000010u, 0, 1, 5, 2 | kRowNotBt3},   // main | untextured (linear bit), flat, alpha-only pass | alpha only | untextured | IW 12.1% (fp-f11180, slide)
    {0x00120219u, 0, 1, 0, 1 | kRowNotBt3},   // main | textured STQ, hw texture, modulate, tex alpha (TCC), bilinear, gouraud, MSB GATE | opaque, colour + alpha | uploaded | IW 8.6% (fp-f11440, ref)
    {0x00900211u, 0, 1, 2, 3 | kRowNotBt3},   // main | textured STQ, hw texture, modulate, tex alpha (TCC), bilinear, flat, exact-blend term (xff) | additive | uploaded | IW 8.9% (iwk-f19500, ref)
    {0x00130219u, 1, 1, 0, 1 | kRowNotBt3},   // dual | textured STQ, hw texture, modulate, tex alpha (TCC), bilinear, gouraud, ALPHA-TEST GATE, MSB GATE | alpha blend with the alpha written | uploaded | SDBZ 24.0% (sdk-f20000, ref)
    {0x00900217u, 0, 1, 2, 3 | kRowNotBt3},   // main | textured UV, hw texture, modulate, tex alpha (TCC), bilinear, flat, fog, exact-blend term (xff) | additive | uploaded | IW 6.7% (iw-f20000, ref)
    {0x00800014u, 0, 1, 2, 3 | kRowNotBt3},   // main | untextured (linear bit), flat, fog, exact-blend term (xff) | additive | untextured | IW 5.9% (iw-f20000, ref)
    {0x00110213u, 0, 1, 1, 3 | kRowNotBt3},   // main | textured UV, hw texture, modulate, tex alpha (TCC), bilinear, flat, ALPHA-TEST GATE | alpha blend, colour only | uploaded | IW 3.3% (iw-charsel, nodual)
    {0x00110211u, 0, 1, 1, 3 | kRowNotBt3},   // main | textured STQ, hw texture, modulate, tex alpha (TCC), bilinear, flat, ALPHA-TEST GATE | alpha blend, colour only | uploaded | IW 2.2% (iwk-f14300, ref); SDBZ 35.0% (sd-f8000, slide)
    {0x01110211u, 0, 1, 5, 2 | kRowNotBt3},   // main | textured STQ, hw texture, modulate, tex alpha (TCC), bilinear, flat, ALPHA-TEST GATE, alpha-only pass | alpha only | uploaded | IW 0.1% (iwk-f13700, slide); SDBZ 35.0% (sd-f8000, slide)
    {0x00130211u, 1, 1, 0, 1 | kRowNotBt3},   // dual | textured STQ, hw texture, modulate, tex alpha (TCC), bilinear, flat, ALPHA-TEST GATE, MSB GATE | alpha blend with the alpha written | uploaded | SDBZ 59.7% (sdk-f8000, ref)
    {0x00130201u, 1, 1, 0, 1 | kRowNotBt3},   // dual | textured STQ, hw texture, modulate, tex alpha (TCC), flat, ALPHA-TEST GATE, MSB GATE | alpha blend with the alpha written | uploaded | SDBZ 14.0% (sdk-f2000, ref)
    {0x00900211u, 0, 1, 3, 3 | kRowNotBt3},   // main | textured STQ, hw texture, modulate, tex alpha (TCC), bilinear, flat, exact-blend term (xff) | subtractive | uploaded | IW 8.9% (iwk-f19500, ref)
    {0x00900209u, 0, 1, 3, 1 | kRowNotBt3},   // main | textured STQ, hw texture, modulate, tex alpha (TCC), gouraud, exact-blend term (xff) | subtractive | uploaded | IW 7.6% (iwk-f17100, ref)
    {0x00010010u, 0, 1, 1, 3 | kRowNotBt3},   // main | untextured (linear bit), flat, ALPHA-TEST GATE | alpha blend, colour only | untextured | IW 5.8% (iwk-f17900, ref); SDBZ 1.3% (sdk-f17000, slide)
    {0x01100211u, 0, 1, 5, 2 | kRowNotBt3},   // main | textured STQ, hw texture, modulate, tex alpha (TCC), bilinear, flat, alpha-only pass | alpha only | uploaded | IW 14.3% (fp-f13160, slide); SDBZ 0.4% (sdk-f9000, slide)
    {0x00100211u, 0, 1, 1, 2 | kRowNotBt3},   // main | textured STQ, hw texture, modulate, tex alpha (TCC), bilinear, flat | alpha blend, colour only | uploaded | IW 14.3% (fp-f13160, slide); SDBZ 0.4% (sdk-f9000, slide)
    {0x00100211u, 1, 1, 0, 1 | kRowNotBt3},   // dual | textured STQ, hw texture, modulate, tex alpha (TCC), bilinear, flat | alpha blend with the alpha written | uploaded | IW 20.3% (fp-f13160, ref); SDBZ 0.2% (sd-f8000, ref)
    {0x00130203u, 1, 1, 0, 1 | kRowNotBt3},   // dual | textured UV, hw texture, modulate, tex alpha (TCC), flat, ALPHA-TEST GATE, MSB GATE | alpha blend with the alpha written | uploaded | SDBZ 100.0% (sdk-f4000, ref)
    {0x00010000u, 0, 1, 1, 3 | kRowNotBt3},   // main | untextured, flat, ALPHA-TEST GATE | alpha blend, colour only | untextured | IW 19.3% (iwk-f15500, ref)
    {0x00140203u, 0, 1, 0, 3 | kRowNotBt3},   // main | textured UV, hw texture, decal, tex alpha (TCC), flat | opaque, colour + alpha | uploaded | IW 19.3% (iwk-f15500, ref)
    {0x01110201u, 0, 1, 5, 2 | kRowNotBt3},   // main | textured STQ, hw texture, modulate, tex alpha (TCC), flat, ALPHA-TEST GATE, alpha-only pass | alpha only | uploaded | SDBZ 25.0% (sdk-f2000, slide)
    {0x00110201u, 0, 1, 1, 2 | kRowNotBt3},   // main | textured STQ, hw texture, modulate, tex alpha (TCC), flat, ALPHA-TEST GATE | alpha blend, colour only | uploaded | SDBZ 25.0% (sdk-f2000, slide)
    {0x00110213u, 0, 1, 0, 3 | kRowNotBt3},   // main | textured UV, hw texture, modulate, tex alpha (TCC), bilinear, flat, ALPHA-TEST GATE | opaque, colour + alpha | uploaded | IW 3.3% (iw-charsel, slide)
    {0x00110211u, 1, 1, 0, 1 | kRowNotBt3},   // dual | textured STQ, hw texture, modulate, tex alpha (TCC), bilinear, flat, ALPHA-TEST GATE | alpha blend with the alpha written | uploaded | IW 0.1% (iwk-f13700, ref); SDBZ 46.5% (sdk-f2000, ref)
    {0x00120203u, 0, 1, 0, 1 | kRowNotBt3},   // main | textured UV, hw texture, modulate, tex alpha (TCC), flat, MSB GATE | opaque, colour + alpha | uploaded | IW 50.0% (iwk-f4000, ref)
    {0x00000018u, 1, 1, 0, 1 | kRowNotBt3},   // dual | untextured (linear bit), gouraud | alpha blend with the alpha written | untextured | IW 19.4% (fp-f11180, ref)
    {0x01000018u, 0, 1, 5, 2 | kRowNotBt3},   // main | untextured (linear bit), gouraud, alpha-only pass | alpha only | untextured | IW 12.1% (fp-f11180, slide)
    {0x00110203u, 0, 1, 1, 2 | kRowNotBt3},   // main | textured UV, hw texture, modulate, tex alpha (TCC), flat, ALPHA-TEST GATE | alpha blend, colour only | uploaded | SDBZ 50.0% (sdk-f4000, slide)
    {0x01110203u, 0, 1, 5, 2 | kRowNotBt3},   // main | textured UV, hw texture, modulate, tex alpha (TCC), flat, ALPHA-TEST GATE, alpha-only pass | alpha only | uploaded | SDBZ 50.0% (sdk-f4000, slide)
    {0x00100203u, 0, 1, 0, 2 | kRowNotBt3},   // main | textured UV, hw texture, modulate, tex alpha (TCC), flat | opaque, colour + alpha | uploaded | IW 25.0% (iwk-f4000, slide)
    {0x00110201u, 1, 1, 0, 1 | kRowNotBt3},   // dual | textured STQ, hw texture, modulate, tex alpha (TCC), flat, ALPHA-TEST GATE | alpha blend with the alpha written | uploaded | SDBZ 39.6% (sdk-f2000, ref)
    {0x00130213u, 0, 1, 0, 1},   // main | textured UV, hw texture, modulate, tex alpha (TCC), bilinear, flat, ALPHA-TEST GATE, MSB GATE | opaque, colour + alpha | uploaded | IW 6.1% (iwk-f10600, ref)
    {0x00100215u, 1, 1, 0, 1 | kRowNotBt3},   // dual | textured STQ, hw texture, modulate, tex alpha (TCC), bilinear, flat, fog | alpha blend with the alpha written | uploaded | IW 6.4% (iwk-f19500, ref)
    {0x01100215u, 0, 1, 5, 2 | kRowNotBt3},   // main | textured STQ, hw texture, modulate, tex alpha (TCC), bilinear, flat, fog, alpha-only pass | alpha only | uploaded | IW 5.0% (iwk-f19500, slide)
    {0x00100215u, 0, 1, 1, 2 | kRowNotBt3},   // main | textured STQ, hw texture, modulate, tex alpha (TCC), bilinear, flat, fog | alpha blend, colour only | uploaded | IW 5.0% (iwk-f19500, slide)
    {0x00000211u, 1, 1, 0, 1 | kRowNotBt3},   // dual | textured STQ, hw texture, modulate, vertex alpha, bilinear, flat | alpha blend with the alpha written | rt only | IW 4.2% (iwk-f19500, ref)
    {0x01000211u, 0, 1, 5, 2 | kRowNotBt3},   // main | textured STQ, hw texture, modulate, vertex alpha, bilinear, flat, alpha-only pass | alpha only | rt only | IW 3.3% (iwk-f19500, slide)
    {0x00000211u, 0, 1, 1, 2 | kRowNotBt3},   // main | textured STQ, hw texture, modulate, vertex alpha, bilinear, flat | alpha blend, colour only | rt only | IW 3.3% (iwk-f19500, slide)
    {0x0011021Bu, 0, 1, 1, 3 | kRowNotBt3},   // main | textured UV, hw texture, modulate, tex alpha (TCC), bilinear, gouraud, ALPHA-TEST GATE | alpha blend, colour only | uploaded | IW 0.4% (iwk-f18700, ref)
    {0x00910219u, 0, 1, 2, 3 | kRowNotBt3},   // main | textured STQ, hw texture, modulate, tex alpha (TCC), bilinear, gouraud, ALPHA-TEST GATE, exact-blend term (xff) | additive | uploaded | SDBZ 3.5% (sd-f16000, ref)
    {0x00110217u, 0, 1, 1, 3 | kRowNotBt3},   // main | textured UV, hw texture, modulate, tex alpha (TCC), bilinear, flat, fog, ALPHA-TEST GATE | alpha blend, colour only | uploaded | IW 0.7% (fp-f16300, ref)
    {0x00010010u, 1, 1, 0, 1 | kRowNotBt3},   // dual | untextured (linear bit), flat, ALPHA-TEST GATE | alpha blend with the alpha written | untextured | SDBZ 2.3% (sdk-f17000, ref)
    {0x01010010u, 0, 1, 5, 2 | kRowNotBt3},   // main | untextured (linear bit), flat, ALPHA-TEST GATE, alpha-only pass | alpha only | untextured | SDBZ 1.3% (sdk-f17000, slide)
    {0x00110209u, 0, 1, 1, 2 | kRowNotBt3},   // main | textured STQ, hw texture, modulate, tex alpha (TCC), gouraud, ALPHA-TEST GATE | alpha blend, colour only | uploaded | SDBZ 1.4% (sdk-f15000, slide)
    {0x01110209u, 0, 1, 5, 2 | kRowNotBt3},   // main | textured STQ, hw texture, modulate, tex alpha (TCC), gouraud, ALPHA-TEST GATE, alpha-only pass | alpha only | uploaded | SDBZ 1.4% (sdk-f15000, slide)
    {0x00110217u, 0, 1, 0, 2 | kRowNotBt3},   // main | textured UV, hw texture, modulate, tex alpha (TCC), bilinear, flat, fog, ALPHA-TEST GATE | opaque, colour + alpha | uploaded | IW 0.7% (fp-f16300, ref)
    {0x00120211u, 1, 1, 0, 1 | kRowNotBt3},   // dual | textured STQ, hw texture, modulate, tex alpha (TCC), bilinear, flat, MSB GATE | alpha blend with the alpha written | uploaded | SDBZ 1.3% (sdk-f9000, ref)
    {0x00130213u, 1, 1, 0, 1},   // dual | textured UV, hw texture, modulate, tex alpha (TCC), bilinear, flat, ALPHA-TEST GATE, MSB GATE | alpha blend with the alpha written | uploaded | IW 4.9% (fp-f11300, ref)
    {0x01110213u, 0, 1, 5, 2 | kRowNotBt3},   // main | textured UV, hw texture, modulate, tex alpha (TCC), bilinear, flat, ALPHA-TEST GATE, alpha-only pass | alpha only | uploaded | IW 1.6% (fp-f11300, slide)
    {0x00920213u, 0, 1, 2, 1 | kRowNotBt3},   // main | textured UV, hw texture, modulate, tex alpha (TCC), bilinear, flat, MSB GATE, exact-blend term (xff) | additive | uploaded | IW 1.5% (iwk-f9950, ref)
    {0x00930219u, 0, 1, 2, 1 | kRowNotBt3},   // main | textured STQ, hw texture, modulate, tex alpha (TCC), bilinear, gouraud, ALPHA-TEST GATE, MSB GATE, exact-blend term (xff) | additive | uploaded | SDBZ 1.6% (sdk-f13000, ref)
    {0x0010021Du, 1, 1, 0, 1 | kRowNotBt3},   // dual | textured STQ, hw texture, modulate, tex alpha (TCC), bilinear, gouraud, fog | alpha blend with the alpha written | uploaded | IW 0.4% (iwk-f19500, ref)
    {0x0110021Du, 0, 1, 5, 2 | kRowNotBt3},   // main | textured STQ, hw texture, modulate, tex alpha (TCC), bilinear, gouraud, fog, alpha-only pass | alpha only | uploaded | IW 0.3% (iwk-f19500, slide)
    {0x0010021Du, 0, 1, 1, 2 | kRowNotBt3},   // main | textured STQ, hw texture, modulate, tex alpha (TCC), bilinear, gouraud, fog | alpha blend, colour only | uploaded | IW 0.3% (iwk-f19500, slide)
    {0x00110213u, 1, 1, 0, 1 | kRowNotBt3},   // dual | textured UV, hw texture, modulate, tex alpha (TCC), bilinear, flat, ALPHA-TEST GATE | alpha blend with the alpha written | uploaded | IW 1.8% (fp-f11180, ref)
    {0x00100217u, 1, 1, 0, 1 | kRowNotBt3},   // dual | textured UV, hw texture, modulate, tex alpha (TCC), bilinear, flat, fog | alpha blend with the alpha written | uploaded | IW 0.3% (iw-charsel, ref)
    {0x01100217u, 0, 1, 5, 2 | kRowNotBt3},   // main | textured UV, hw texture, modulate, tex alpha (TCC), bilinear, flat, fog, alpha-only pass | alpha only | uploaded | IW 0.2% (iw-charsel, slide)
    {0x00100217u, 0, 1, 1, 2 | kRowNotBt3},   // main | textured UV, hw texture, modulate, tex alpha (TCC), bilinear, flat, fog | alpha blend, colour only | uploaded | IW 0.2% (iw-charsel, slide)
    {0x00130209u, 1, 1, 0, 1},   // dual | textured STQ, hw texture, modulate, tex alpha (TCC), gouraud, ALPHA-TEST GATE, MSB GATE | alpha blend with the alpha written | uploaded | SDBZ 1.0% (sdk-f15000, ref)
    {0x00130217u, 0, 1, 0, 1 | kRowNotBt3},   // main | textured UV, hw texture, modulate, tex alpha (TCC), bilinear, flat, fog, ALPHA-TEST GATE, MSB GATE | opaque, colour + alpha | uploaded | IW 0.4% (iwk-f10600, ref)
    {0x00110209u, 2, 1, kRowAnyBlend, 2},   // rmw | textured STQ, hw texture, modulate, tex alpha (TCC), gouraud, ALPHA-TEST GATE | IW 11.6% (iwk-f21000, slide)   // 2.2 2026-11-16: BT3 takes this row too (2.2 harvest d51: mali 5574)
    {0x01110209u, 2, 1, kRowAnyBlend, 2 | kRowNotBt3},   // rmw | textured STQ, hw texture, modulate, tex alpha (TCC), gouraud, ALPHA-TEST GATE, alpha-only pass | IW 11.6% (iwk-f21000, slide)
    {0x00100213u, 2, 1, kRowAnyBlend, 3},   // rmw | textured UV, hw texture, modulate, tex alpha (TCC), bilinear, flat | IW 5.9% (iw-f20000, ref)   // 2.2 2026-11-16: BT3 takes this row too (2.2 harvest d51: adreno 32, desktop 64)
    {0x00900209u, 2, 1, kRowAnyBlend, 2 | kRowNotBt3},   // rmw | textured STQ, hw texture, modulate, tex alpha (TCC), gouraud, exact-blend term (xff) | IW 7.0% (iwk-f17100, slide)
    {0x00040303u, 0, 1, 0, 3 | kRowNotBt3},   // HD twin: main | twin of 00040213 | textured UV, HD texture, decal, vertex alpha, flat | opaque, colour + alpha
    {0x00100309u, 0, 1, 0, 3 | kRowNotBt3},   // HD twin: main | twin of 00100219 | textured STQ, HD texture, modulate, tex alpha (TCC), gouraud | opaque, colour + alpha
    {0x00100303u, 0, 1, 1, 2 | kRowNotBt3},   // HD twin: main | twin of 00100213 | textured UV, HD texture, modulate, tex alpha (TCC), flat | alpha blend, colour only
    {0x01100303u, 0, 1, 5, 2 | kRowNotBt3},   // HD twin: main | twin of 01100213 | textured UV, HD texture, modulate, tex alpha (TCC), flat, alpha-only pass | alpha only
    {0x00040303u, 0, 1, 1, 2 | kRowNotBt3},   // HD twin: main | twin of 00040213 | textured UV, HD texture, decal, vertex alpha, flat | alpha blend, colour only
    {0x00100303u, 1, 1, 0, 1},   // HD twin: dual | twin of 00100213 | textured UV, HD texture, modulate, tex alpha (TCC), flat | alpha blend with the alpha written
    {0x00100309u, 0, 1, 1, 2 | kRowNotBt3},   // HD twin: main | twin of 00100219 | textured STQ, HD texture, modulate, tex alpha (TCC), gouraud | alpha blend, colour only
    {0x00110309u, 0, 1, 1, 2 | kRowNotBt3},   // HD twin: main | twin of 00110219, 00110209 | textured STQ, HD texture, modulate, tex alpha (TCC), gouraud, ALPHA-TEST GATE | alpha blend, colour only
    {0x01110309u, 0, 1, 5, 2 | kRowNotBt3},   // HD twin: main | twin of 01110219, 01110209 | textured STQ, HD texture, modulate, tex alpha (TCC), gouraud, ALPHA-TEST GATE, alpha-only pass | alpha only
    {0x00110309u, 1, 1, 0, 1 | kRowNotBt3},   // HD twin: dual | twin of 00110219, 00110209 | textured STQ, HD texture, modulate, tex alpha (TCC), gouraud, ALPHA-TEST GATE | alpha blend with the alpha written
    {0x00110309u, 0, 1, 0, 3 | kRowNotBt3},   // HD twin: main | twin of 00110219 | textured STQ, HD texture, modulate, tex alpha (TCC), gouraud, ALPHA-TEST GATE | opaque, colour + alpha
    {0x00100303u, 0, 1, 0, 3},   // HD twin: main | twin of 00100213, 00100203 | textured UV, HD texture, modulate, tex alpha (TCC), flat | opaque, colour + alpha
    {0x00040303u, 1, 1, 0, 1 | kRowNotBt3},   // HD twin: dual | twin of 00040213 | textured UV, HD texture, decal, vertex alpha, flat | alpha blend with the alpha written
    {0x01040303u, 0, 1, 5, 2 | kRowNotBt3},   // HD twin: main | twin of 01040213 | textured UV, HD texture, decal, vertex alpha, flat, alpha-only pass | alpha only
    {0x01100309u, 0, 1, 5, 2 | kRowNotBt3},   // HD twin: main | twin of 01100219 | textured STQ, HD texture, modulate, tex alpha (TCC), gouraud, alpha-only pass | alpha only
    {0x00120303u, 1, 1, 0, 1 | kRowNotBt3},   // HD twin: dual | twin of 00120213 | textured UV, HD texture, modulate, tex alpha (TCC), flat, MSB GATE | alpha blend with the alpha written
    {0x00900309u, 0, 1, 2, 3},   // HD twin: main | twin of 00900219 | textured STQ, HD texture, modulate, tex alpha (TCC), gouraud, exact-blend term (xff) | additive   // 2.2 2026-11-16: BT3 takes this row too (2.2 harvest d51: mali 69506)
    {0x00130309u, 0, 1, 0, 1},   // HD twin: main | twin of 00130219 | textured STQ, HD texture, modulate, tex alpha (TCC), gouraud, ALPHA-TEST GATE, MSB GATE | opaque, colour + alpha
    {0x00120309u, 1, 1, 0, 1 | kRowNotBt3},   // HD twin: dual | twin of 00120219 | textured STQ, HD texture, modulate, tex alpha (TCC), gouraud, MSB GATE | alpha blend with the alpha written
    {0x00100309u, 1, 1, 0, 1 | kRowNotBt3},   // HD twin: dual | twin of 00100219 | textured STQ, HD texture, modulate, tex alpha (TCC), gouraud | alpha blend with the alpha written
    {0x01110301u, 0, 1, 5, 2 | kRowNotBt3},   // HD twin: main | twin of 01110211, 01110201 | textured STQ, HD texture, modulate, tex alpha (TCC), flat, ALPHA-TEST GATE, alpha-only pass | alpha only
    {0x01100301u, 0, 1, 5, 2 | kRowNotBt3},   // HD twin: main | twin of 01100211 | textured STQ, HD texture, modulate, tex alpha (TCC), flat, alpha-only pass | alpha only
    {0x00100301u, 0, 1, 1, 2 | kRowNotBt3},   // HD twin: main | twin of 00100211 | textured STQ, HD texture, modulate, tex alpha (TCC), flat | alpha blend, colour only
    {0x01110303u, 0, 1, 5, 2 | kRowNotBt3},   // HD twin: main | twin of 01110203, 01110213 | textured UV, HD texture, modulate, tex alpha (TCC), flat, ALPHA-TEST GATE, alpha-only pass | alpha only
    {0x01100305u, 0, 1, 5, 2 | kRowNotBt3},   // HD twin: main | twin of 01100215 | textured STQ, HD texture, modulate, tex alpha (TCC), flat, fog, alpha-only pass | alpha only
    {0x00100305u, 0, 1, 1, 2 | kRowNotBt3},   // HD twin: main | twin of 00100215 | textured STQ, HD texture, modulate, tex alpha (TCC), flat, fog | alpha blend, colour only
    // 2.1 SLUS21678 rows (kRowBt3Only), harvested 2026-11-12 on the laptop over the recorded duel (bench duel1, 4x, 4x HD pack, background folding on, GSCORE_DBG_ROWS)
    {0x00970219u, 0, 1, 9, 1 | kRowBt3Only},   // BT3 | main depth 1 | texture mode 2, gates 3 | 2694507 passes in the duel1 fixed-blend harvest
    {0x00030018u, 0, 1, 0, 1 | kRowBt3Only | kRowUn5Also},   // BT3 | main depth 1 | texture mode 0, gates 3 | 552358 passes in the duel1 fixed-blend harvest
    {0x00130309u, 1, 1, 0, 1 | kRowBt3Only | kRowUn5Also},   // BT3 | dual depth 1 | texture mode 3, gates 3 | 551749 passes in the duel1 fixed-blend harvest
    {0x00130303u, 1, 1, 0, 1 | kRowBt3Only | kRowUn5Also},   // BT3 | dual depth 1 | texture mode 3, gates 3 | 200552 passes in the duel1 fixed-blend harvest
    {0x00930309u, 0, 1, 2, 1 | kRowBt3Only | kRowUn5Also},   // BT3 | main depth 1 | texture mode 3, gates 3 | 128640 passes in the duel1 fixed-blend harvest
    {0x00030213u, 0, 1, 0, 1 | kRowBt3Only},   // BT3 | main depth 1 | texture mode 2, gates 3 | 89568 passes in the duel1 fixed-blend harvest
    {0x00030010u, 1, 1, 0, 1 | kRowBt3Only},   // BT3 | dual depth 1 | texture mode 0, gates 3 | 59717 passes in the duel1 fixed-blend harvest
    {0x00930303u, 0, 1, 2, 1 | kRowBt3Only | kRowUn5Also},   // BT3 | main depth 1 | texture mode 3, gates 3 | 56585 passes in the duel1 fixed-blend harvest
    {0x00130213u, 2, 1, kRowAnyBlend, 1 | kRowBt3Only | kRowUn5Also},   // BT3 | rmw depth 1 | texture mode 2, gates 3 | 41274 passes in the duel1 fixed-blend harvest
    {0x00130303u, 0, 1, 5, 1 | kRowBt3Only},   // BT3 | main depth 1 | texture mode 3, gates 3 | 27763 passes in the duel1 fixed-blend harvest
    {0x00170403u, 0, 1, 5, 1 | kRowBt3Only},   // BT3 | main depth 1 | texture mode 4, gates 3 | 17014 passes in the duel1 fixed-blend harvest
    {0x00030213u, 1, 1, 0, 1 | kRowBt3Only | kRowUn5Also},   // BT3 | dual depth 1 | texture mode 2, gates 3 | 15467 passes in the duel1 fixed-blend harvest
    {0x00030010u, 0, 1, 5, 1 | kRowBt3Only},   // BT3 | main depth 1 | texture mode 0, gates 3 | 14467 passes in the duel1 fixed-blend harvest
    {0x00030010u, 0, 1, 0, 1 | kRowBt3Only | kRowUn5Also},   // BT3 | main depth 1 | texture mode 0, gates 3 | 13820 passes in the duel1 fixed-blend harvest
    {0x00830010u, 0, 1, 2, 1 | kRowBt3Only},   // BT3 | main depth 1 | texture mode 0, gates 3 | 13614 passes in the duel1 fixed-blend harvest
    {0x00830213u, 0, 1, 2, 1 | kRowBt3Only},   // BT3 | main depth 1 | texture mode 2, gates 3 | 7387 passes in the duel1 fixed-blend harvest
    {0x00030000u, 0, 1, 5, 1 | kRowBt3Only},   // BT3 | main depth 1 | texture mode 0, gates 3 | 7387 passes in the duel1 fixed-blend harvest
    {0x00130309u, 2, 1, kRowAnyBlend, 1 | kRowBt3Only},   // BT3 | rmw depth 1 | texture mode 3, gates 3 | 6750 passes in the duel1 fixed-blend harvest
    {0x00970403u, 0, 1, 2, 1 | kRowBt3Only},   // BT3 | main depth 1 | texture mode 4, gates 3 | 3818 passes in the duel1 fixed-blend harvest
    {0x00170603u, 0, 0, 5, 1 | kRowBt3Only},   // BT3 | main depth 0 | texture mode 6, gates 3 | 3818 passes in the duel1 fixed-blend harvest
    {0x00030213u, 2, 1, kRowAnyBlend, 1 | kRowBt3Only},   // BT3 | rmw depth 1 | texture mode 2, gates 3 | 3818 passes in the duel1 fixed-blend harvest
    {0x00070213u, 1, 1, 0, 1 | kRowBt3Only},   // BT3 | dual depth 1 | texture mode 2, gates 3 | 3818 passes in the duel1 fixed-blend harvest
    {0x00170203u, 0, 1, 5, 1 | kRowBt3Only},   // BT3 | main depth 1 | texture mode 2, gates 3 | 3569 passes in the duel1 fixed-blend harvest
    {0x00170403u, 1, 1, 0, 1 | kRowBt3Only},   // BT3 | dual depth 1 | texture mode 4, gates 3 | 3569 passes in the duel1 fixed-blend harvest
    {0x00430000u, 0, 1, 0, 1 | kRowBt3Only},   // BT3 | main depth 1 | texture mode 0, gates 3 | 3569 passes in the duel1 fixed-blend harvest
    {0x00130213u, 0, 1, 1, 1 | kRowBt3Only},   // BT3 | main depth 1 | texture mode 2, gates 3 | 1951 passes in the duel1 fixed-blend harvest
    {0x00930309u, 0, 1, 3, 1 | kRowBt3Only},   // BT3 | main depth 1 | texture mode 3, gates 3 | 972 passes in the duel1 fixed-blend harvest
    {0x0003021Bu, 1, 1, 0, 1 | kRowBt3Only},   // BT3 | dual depth 1 | texture mode 2, gates 3 | 476 passes in the duel1 fixed-blend harvest
    {0x00830000u, 0, 1, 8, 1 | kRowBt3Only},   // BT3 | main depth 1 | texture mode 0, gates 3 | 255 passes in the duel1 fixed-blend harvest
    {0x00130303u, 2, 1, kRowAnyBlend, 1 | kRowBt3Only},   // BT3 | rmw depth 1 | texture mode 3, gates 3 | 186 passes in the duel1 fixed-blend harvest
    {0x00070203u, 1, 1, 0, 1 | kRowBt3Only},   // BT3 | dual depth 1 | texture mode 2, gates 3 | 145 passes in the duel1 fixed-blend harvest
    {0x00130309u, 0, 1, 5, 1 | kRowBt3Only},   // BT3 | main depth 1 | texture mode 3, gates 3 | 112 passes in the duel1 fixed-blend harvest
    {0x00030000u, 0, 1, 10, 1 | kRowBt3Only},   // BT3 | main depth 1 | texture mode 0, gates 3 | 60 passes in the duel1 fixed-blend harvest
    {0x00030000u, 2, 1, kRowAnyBlend, 1 | kRowBt3Only},   // BT3 | rmw depth 1 | texture mode 0, gates 3 | 4 passes in the duel1 fixed-blend harvest

    // Native BT3 shaders for the actual linear-filtered model/stage stream.
    // Gates reflect the draws that need them; opaque shaders contain no discard.
    {0x04940219u, 0, 1, 9, 1 | kRowBt3Only},
    {0x04000018u, 0, 1, 0, 1 | kRowBt3Only | kRowUn5Also},
    {0x04000018u, 0, 1, 7, 1 | kRowBt3Only},
    // 2026-11-13 (RP5 harvest, duel1, 2x, pack on;: dips when a blast fills the screen, on the RP5 and the PC): 72.0% of 9.73 M passes were on a
    // row. The cap below (150 for this class) left room for three: this one, and the two no-depth rows 0x04000018 / 0x00000018 further down, which
    // this class draws too (now class 3): together 20.4% more.
    {0x04120219u, 1, 1, 0, 1 | kRowBt3Only},   // BT3 dual | dual depth 1 | native triangle | 1016434 passes, 10.5% of the RP5 duel1 harvest
    // 2026-11-13, the same fight with the HD pack ON (every harvest before it was pack off: texture_pack=0): a replaced texture is texture mode 3, so
    // every state above had a twin with no row: 41.0% of 9.73 M passes were on a row, the main model state alone (0x04110309) was 43.6% on the
    // general shader.: the pack on is where it dips, RP5 and laptop.
    {0x04110309u, 1, 1, 0, 1 | kRowBt3Only | kRowUn5Also},   // BT3 dual, HD pack on | dual depth 1 | native triangle | 4240825 passes, 43.6% of the RP5 pack-on harvest
    {0x04120309u, 1, 1, 0, 1 | kRowBt3Only},   // BT3 dual, HD pack on | dual depth 1 | native triangle | 1016434 passes, 10.5% of the RP5 pack-on harvest
    {0x04100303u, 1, 1, 0, 1 | kRowBt3Only | kRowUn5Also},   // BT3 dual, HD pack on | dual depth 1 | native triangle | 121343 passes, 1.2% of the RP5 pack-on harvest
    {0x04900309u, 0, 1, 2, 1 | kRowBt3Only | kRowUn5Also},   // BT3 dual, HD pack on | main depth 1 | native triangle | 108100 passes, 1.1% of the RP5 pack-on harvest
    {0x04100309u, 1, 1, 0, 1 | kRowBt3Only | kRowUn5Also},   // BT3 dual, HD pack on | dual depth 1 | native triangle | 88712 passes, 0.9% of the RP5 pack-on harvest
    {0x04120303u, 0, 1, 5, 1 | kRowBt3Only},   // BT3 dual, HD pack on | main depth 1 | native triangle | 47432 passes, 0.5% of the RP5 pack-on harvest
    {0x04120303u, 1, 1, 0, 1 | kRowBt3Only},   // BT3 dual, HD pack on | dual depth 1 | native triangle | 23068 passes, 0.2% of the RP5 pack-on harvest
    {0x04110303u, 0, 1, 5, 1 | kRowBt3Only},   // BT3 dual, HD pack on | main depth 1 | native triangle | 23012 passes, 0.2% of the RP5 pack-on harvest
    {0x00100309u, 2, 1, kRowAnyBlend, 3 | kRowBt3Only},   // BT3 dual, HD pack on | rmw depth 1 | generic | 6279 passes, 0.1% of the RP5 pack-on harvest   // 2.2 2026-11-16: also on the class that showed it (2.2 harvest d51: mali 565003)
    {0x04100303u, 0, 1, 5, 1 | kRowBt3Only},   // BT3 dual, HD pack on | main depth 1 | native triangle | 4681 passes, 0.0% of the RP5 pack-on harvest
    {0x04900309u, 0, 1, 3, 1 | kRowBt3Only | kRowUn5Also},   // BT3 dual, HD pack on | main depth 1 | native triangle | 857 passes, 0.0% of the RP5 pack-on harvest
    // The extra slots accommodate rarely seen states on this adapter class.
    {0x04100213u, 1, 1, 0, 1 | kRowBt3Only | kRowUn5Also},   // BT3 dual | dual depth 1 | native triangle | 121343 passes, 1.2% of the RP5 duel1 harvest
    {0x04120213u, 0, 1, 5, 1 | kRowBt3Only},   // BT3 dual | main depth 1 | native triangle | 47432 passes, 0.5% of the RP5 duel1 harvest
    {0x04120213u, 1, 1, 0, 1 | kRowBt3Only},   // BT3 dual | dual depth 1 | native triangle | 23068 passes, 0.2% of the RP5 duel1 harvest
    {0x04020010u, 0, 1, 5, 1 | kRowBt3Only},   // BT3 dual | main depth 1 | native triangle | 11332 passes, 0.1% of the RP5 duel1 harvest
    {0x00100213u, 1, 0, 0, 1 | kRowBt3Only | kRowUn5Also},   // BT3 dual | dual depth 0 | generic | 6297 passes, 0.1% of the RP5 duel1 harvest   /* 2.2: UN5 too (RP5 d41: n 96) */
    {0x00140703u, 1, 1, 0, 1 | kRowBt3Only},   // BT3 dual | dual depth 1 | generic | 3027 passes, 0.0% of the RP5 duel1 harvest
    {0x04100219u, 0, 1, 0, 1 | kRowBt3Only | kRowUn5Also},
    {0x04100219u, 0, 1, 4, 1 | kRowBt3Only},
    {0x04100319u, 0, 1, 0, 1 | kRowBt3Only},
    {0x04100319u, 0, 1, 4, 1 | kRowBt3Only},
    {0x04110219u, 1, 1, 0, 1 | kRowBt3Only | kRowUn5Also},
    {0x04130219u, 1, 1, 0, 1 | kRowBt3Only | kRowUn5Also},   // 2.2: UN5's laptop harvest wanted it (10268 passes)
    {0x0411021Bu, 1, 1, 0, 1 | kRowBt3Only},
    {0x04100219u, 1, 1, 0, 1 | kRowBt3Only | kRowUn5Also},
    {0x04110319u, 1, 1, 0, 1 | kRowBt3Only},
    {0x04130319u, 1, 1, 0, 1 | kRowBt3Only},
    {0x04100319u, 1, 1, 0, 1 | kRowBt3Only},
    {0x0C100219u, 0, 1, 0, 3 | kRowBt3Only},   // (2026-11-13: also class 2, 12.4% of the no-dual harvest)
    {0x0C100219u, 0, 1, 4, 1 | kRowBt3Only},
    {0x0C100319u, 0, 1, 0, 1 | kRowBt3Only},
    {0x0C100319u, 0, 1, 4, 1 | kRowBt3Only},
    {0x0C120219u, 0, 1, 0, 1 | kRowBt3Only},
    {0x0C120219u, 0, 1, 4, 1 | kRowBt3Only},
    {0x0C120319u, 0, 1, 0, 1 | kRowBt3Only},
    {0x0C120319u, 0, 1, 4, 1 | kRowBt3Only},
    {0x00000213u, 0, 1, 0, 1 | kRowBt3Only},
    {0x00000213u, 1, 1, 0, 1 | kRowBt3Only},
    {0x00100213u, 0, 1, 4, 1 | kRowBt3Only},
    // 2.1 2026-11-13 (RG Slide, Mali-G57): SLUS21678's rows on a device WITHOUT dual-source blending (class 2). Until now the game had none there
    // (its rows above are class 1: harvested with the gates compiled in, on a dual-source device), so every pass of a fight ran one of the six
    // generic variants and no pass took the game's native triangle shading. Harvested on the desktop over the recorded duel (bench duel1) as that
    // class with framebuffer fetch on (NIMBUS_GS_LEVERS_OFF=64, GSCORE_NO_DYNAMIC_BLEND=1, GSCORE_BT3_FETCH=1, GSCORE_DBG_ROWS: the
    // "WANT" lines are the compact-triangle passes that found no row). The RMW rows are the framebuffer-fetch program (gs_hw.cpp "FETCH":
    // bt3_fetch_pixel): the As alpha writes with FBA and the destination-alpha-test draws of the fixed-function path. No other game, and no
    // dual-source device, builds any of them.
    {0x04100219u, 2, 1, kRowAnyBlend, 2 | kRowBt3Only},   // BT3 no-dual | rmw (framebuffer fetch) depth 1 | native triangle | 1167092 passes, 27.1% of the duel1 harvest
    {0x04000018u, 0, 0, 0, 3 | kRowBt3Only},   // BT3 no-dual | main depth 0 | native triangle | 553949 passes, 12.9% of the duel1 harvest
    {0x00000018u, 0, 0, 0, 3 | kRowBt3Only},   // BT3 no-dual | main depth 0 | generic | 553949 passes, 12.9% of the duel1 harvest
    {0x08100219u, 0, 1, 0, 2 | kRowBt3Only},   // BT3 no-dual | main depth 1 | generic | 534955 passes, 12.4% of the duel1 harvest
    {0x04100213u, 0, 1, 11, 2 | kRowBt3Only},   // BT3 no-dual | main depth 1 | native triangle | 135541 passes, 3.1% of the duel1 harvest
    {0x04900219u, 0, 1, 2, 3 | kRowBt3Only | kRowUn5Also},   // BT3 no-dual | main depth 1 | native triangle | 120380 passes, 2.8% of the duel1 harvest
    {0x00000213u, 0, 0, 0, 3 | kRowBt3Only},   // BT3 no-dual | main depth 0 | generic | 103278 passes, 2.4% of the duel1 harvest
    {0x04100219u, 0, 1, 11, 2 | kRowBt3Only},   // BT3 no-dual | main depth 1 | native triangle | 96485 passes, 2.2% of the duel1 harvest
    {0x04100213u, 2, 1, kRowAnyBlend, 2 | kRowBt3Only},   // BT3 no-dual | rmw (framebuffer fetch) depth 1 | native triangle | 82830 passes, 1.9% of the duel1 harvest
    {0x00110219u, 0, 1, 11, 2 | kRowBt3Only},   // BT3 no-dual | main depth 1 | generic | 58453 passes, 1.4% of the duel1 harvest
    {0x04110219u, 0, 1, 11, 2 | kRowBt3Only},   // BT3 no-dual | main depth 1 | native triangle | 57875 passes, 1.3% of the duel1 harvest
    {0x04000010u, 0, 1, 5, 3 | kRowBt3Only},   // BT3 no-dual | main depth 1 | native triangle | 43264 passes, 1.0% of the duel1 harvest
    {0x0C100309u, 0, 1, 0, 3 | kRowBt3Only},   // BT3 no-dual | main depth 1 | native triangle | 28989 passes, 0.7% of the duel1 harvest
    {0x08100309u, 0, 1, 0, 2 | kRowBt3Only},   // BT3 no-dual | main depth 1 | generic | 28989 passes, 0.7% of the duel1 harvest
    {0x04110213u, 0, 1, 5, 3 | kRowBt3Only},   // BT3 no-dual | main depth 1 | native triangle | 27259 passes, 0.6% of the duel1 harvest
    {0x04000010u, 2, 1, kRowAnyBlend, 2 | kRowBt3Only},   // BT3 no-dual | rmw (framebuffer fetch) depth 1 | native triangle | 13372 passes, 0.3% of the duel1 harvest
    {0x04100219u, 0, 1, 5, 3 | kRowBt3Only},   // BT3 no-dual | main depth 1 | native triangle | 10134 passes, 0.2% of the duel1 harvest
    {0x00140703u, 0, 1, 5, 3 | kRowBt3Only},   // BT3 no-dual | main depth 1 | generic | 9282 passes, 0.2% of the duel1 harvest
    {0x00000213u, 0, 1, 2, 3 | kRowBt3Only},   // BT3 no-dual | main depth 1 | generic | 7311 passes, 0.2% of the duel1 harvest
    {0x00100213u, 0, 0, 11, 2 | kRowBt3Only},   // BT3 no-dual | main depth 0 | generic | 7311 passes, 0.2% of the duel1 harvest
    {0x00100219u, 2, 1, kRowAnyBlend, 3 | kRowBt3Only},   // BT3 no-dual | rmw (framebuffer fetch) depth 1 | generic | 6704 passes, 0.2% of the duel1 harvest
    {0x04100213u, 0, 1, 5, 3 | kRowBt3Only},   // BT3 no-dual | main depth 1 | native triangle | 5310 passes, 0.1% of the duel1 harvest
    {0x00100213u, 0, 1, 11, 2 | kRowBt3Only},   // BT3 no-dual | main depth 1 | generic | 5073 passes, 0.1% of the duel1 harvest
    {0x00100213u, 0, 0, 1, 3 | kRowBt3Only | kRowUn5Also},   /* 2.2: UN5 too (RG Slide d43: n 638) */   // BT3 no-dual | main depth 0 | generic | 3942 passes, 0.1% of the duel1 harvest
    {0x00100213u, 0, 0, 0, 3 | kRowBt3Only},   // BT3 no-dual | main depth 0 | generic | 3942 passes, 0.1% of the duel1 harvest
    {0x00100219u, 0, 1, 11, 2 | kRowBt3Only},   // BT3 no-dual | main depth 1 | generic | 3780 passes, 0.1% of the duel1 harvest
    {0x00000000u, 0, 1, 5, 3 | kRowBt3Only},   // BT3 no-dual | main depth 1 | generic | 3780 passes, 0.1% of the duel1 harvest
    {0x00940703u, 0, 1, 2, 3 | kRowBt3Only},   // BT3 no-dual | main depth 1 | generic | 3780 passes, 0.1% of the duel1 harvest
    {0x00140703u, 0, 1, 11, 2 | kRowBt3Only},   // BT3 no-dual | main depth 1 | generic | 3531 passes, 0.1% of the duel1 harvest
    {0x04100309u, 0, 1, 5, 3 | kRowBt3Only},   // BT3 no-dual | main depth 1 | native triangle | 2240 passes, 0.1% of the duel1 harvest
    {0x04900219u, 0, 1, 3, 3 | kRowBt3Only | kRowUn5Also},   // BT3 no-dual | main depth 1 | native triangle | 882 passes, 0.0% of the duel1 harvest
    // 2026-11-13 TILE (gs_hw.cpp): the game's full-target composites between its work-target passes now draw in colour-only passes on that
    // class, so their rows are the no-depth ones (second harvest, the same duel with distance blur on, the Android default: 98.0% of 4.32 M
    // passes on a row; these six are the full-target sprites among the rest).
    {0x00140703u, 0, 0, 5, 2 | kRowBt3Only},   // BT3 no-dual | main depth 0 | generic | 9282 passes of the second duel1 harvest
    {0x00000213u, 0, 0, 2, 2 | kRowBt3Only},   // BT3 no-dual | main depth 0 | generic | 7311 passes of the second duel1 harvest
    {0x00000010u, 0, 0, 5, 2 | kRowBt3Only},   // BT3 no-dual | main depth 0 | generic | 5257 passes of the second duel1 harvest
    {0x00040213u, 0, 0, 0, 3 | kRowBt3Only},   // BT3 no-dual | main depth 0 | generic | 3780 passes of the second duel1 harvest   // 2.2 2026-11-16: also on the class that showed it (2.2 harvest d51: adreno 1857)
    {0x00940703u, 0, 0, 2, 2 | kRowBt3Only},   // BT3 no-dual | main depth 0 | generic | 3780 passes of the second duel1 harvest
    {0x00140703u, 0, 0, 11, 2 | kRowBt3Only},   // BT3 no-dual | main depth 0 | generic | 3531 passes of the second duel1 harvest
    // 2026-11-15 (2.2 performance): SLES55605's own rows, dual-source class (the laptop's Arc). Harvest GSCORE_DBG_ROWS=900: 9.7% of
    // 773,710 fight passes were on a row; these 16 shapes are the rest (and the 17 shapes background folding built mid-fight). No-dual class: to harvest.
    {0x0013021du, 1, 1, 0, 1 | kRowUn5Only},   // UN5 dual | dual depth 1 | 355030 passes of the 3x fight harvest (frame-9000 state, 900 fields)
    {0x00830000u, 0, 1, 0, 1 | kRowUn5Only},   // UN5 dual | main depth 1 | 216737 passes of the 3x fight harvest (frame-9000 state, 900 fields)
    {0x00930211u, 0, 1, 0, 1 | kRowUn5Only},   // UN5 dual | main depth 1 | 97492 passes of the 3x fight harvest (frame-9000 state, 900 fields)
    {0x00930213u, 0, 1, 0, 1 | kRowUn5Only},   // UN5 dual | main depth 1 | 2509 passes of the 3x fight harvest (frame-9000 state, 900 fields)
    {0x00030012u, 1, 1, 0, 1 | kRowUn5Only},   // UN5 dual | dual depth 1 | 458 passes of the 3x fight harvest (frame-9000 state, 900 fields)
    {0x00030000u, 0, 1, 0, 1 | kRowUn5Only},   // UN5 dual | main depth 1 | 453 passes of the 3x fight harvest (frame-9000 state, 900 fields)
    {0x00030213u, 0, 0, 0, 1 | kRowUn5Only},   // UN5 dual | main depth 0 | 450 passes of the 3x fight harvest (frame-9000 state, 900 fields)
    {0x00330803u, 0, 1, 0, 1 | kRowUn5Only},   // UN5 dual | main depth 1 | 450 passes of the 3x fight harvest (frame-9000 state, 900 fields)
    {0x00830012u, 0, 1, 0, 1 | kRowUn5Only},   // UN5 dual | main depth 1 | 450 passes of the 3x fight harvest (frame-9000 state, 900 fields)
    {0x00830213u, 0, 1, 0, 1 | kRowUn5Only},   // UN5 dual | main depth 1 | 450 passes of the 3x fight harvest (frame-9000 state, 900 fields)
    {0x0093021du, 0, 1, 0, 1 | kRowUn5Only},   // UN5 dual | main depth 1 | 433 passes of the 3x fight harvest (frame-9000 state, 900 fields)
    {0x00030012u, 0, 0, 0, 1 | kRowUn5Only},   // UN5 dual | main depth 0 | 24 passes of the 3x fight harvest (frame-9000 state, 900 fields)
    {0x00130203u, 0, 1, 0, 1 | kRowUn5Only},   // UN5 dual | main depth 1 | 6 passes of the 3x fight harvest (frame-9000 state, 900 fields)
    {0x0011021du, 1, 1, 0, 1 | kRowUn5Only},   // UN5 dual-source class (RP5 harvest) | dual depth 1 | 212896 pack-on + 285574 pack-off passes of the RP5 fb2 fight harvest (dev build d4, 2026-11-15)
    {0x00800000u, 0, 1, 8, 3 | kRowUn5Only},   // UN5 dual-source class (RP5 harvest) | main depth 1 | 68279 pack-on + 68279 pack-off passes of the RP5 fb2 fight harvest (dev build d4, 2026-11-15)
    {0x00800000u, 0, 1, 9, 3 | kRowUn5Only},   // UN5 dual-source class (RP5 harvest) | main depth 1 | 59681 pack-on + 59681 pack-off passes of the RP5 fb2 fight harvest (dev build d4, 2026-11-15)
    {0x0011030du, 1, 1, 0, 1 | kRowUn5Only},   // UN5 dual-source class (RP5 harvest) | dual depth 1 | 72678 pack-on + 0 pack-off passes of the RP5 fb2 fight harvest (dev build d4, 2026-11-15)
    {0x00900301u, 0, 1, 3, 3 | kRowUn5Only},   // UN5 dual-source class (RP5 harvest) | main depth 1 | 51664 pack-on + 0 pack-off passes of the RP5 fb2 fight harvest (dev build d4, 2026-11-15)
    {0x00000213u, 0, 0, 4, 3 | kRowUn5Only},   // UN5 dual-source class (RP5 harvest) | main depth 0 | 4076 pack-on + 4076 pack-off passes of the RP5 fb2 fight harvest (dev build d4, 2026-11-15)
    {0x00910309u, 0, 1, 2, 3 | kRowUn5Only},   // UN5 dual-source class (RP5 harvest) | main depth 1 | 5462 pack-on + 0 pack-off passes of the RP5 fb2 fight harvest (dev build d4, 2026-11-15)
    {0x00010010u, 0, 1, 6, 3 | kRowUn5Only},   // UN5 dual-source class (RP5 harvest) | main depth 1 | 2324 pack-on + 2324 pack-off passes of the RP5 fb2 fight harvest (dev build d4, 2026-11-15)
    {0x00010213u, 1, 1, 0, 1 | kRowUn5Only},   // UN5 dual-source class (RP5 harvest) | dual depth 1 | 1363 pack-on + 1363 pack-off passes of the RP5 fb2 fight harvest (dev build d4, 2026-11-15)
    {0x00000012u, 1, 1, 0, 1 | kRowUn5Only},   // UN5 dual-source class (RP5 harvest) | dual depth 1 | 1253 pack-on + 1253 pack-off passes of the RP5 fb2 fight harvest (dev build d4, 2026-11-15)
    {0x00000000u, 0, 1, 0, 3 | kRowUn5Only},   // UN5 dual-source class (RP5 harvest) | main depth 1 | 318 pack-on + 318 pack-off passes of the RP5 fb2 fight harvest (dev build d4, 2026-11-15)
    {0x00010018u, 0, 1, 0, 3 | kRowUn5Only},   // UN5 dual-source class (RP5 harvest) | main depth 1 | 312 pack-on + 312 pack-off passes of the RP5 fb2 fight harvest (dev build d4, 2026-11-15)
    {0x00300803u, 0, 1, 4, 3 | kRowUn5Only},   // UN5 dual-source class (RP5 harvest) | main depth 1 | 267 pack-on + 267 pack-off passes of the RP5 fb2 fight harvest (dev build d4, 2026-11-15)
    {0x00810213u, 0, 1, 2, 3 | kRowUn5Only},   // UN5 dual-source class (RP5 harvest) | main depth 1 | 267 pack-on + 267 pack-off passes of the RP5 fb2 fight harvest (dev build d4, 2026-11-15)
    {0x00800012u, 0, 1, 3, 3 | kRowUn5Only},   // UN5 dual-source class (RP5 harvest) | main depth 1 | 267 pack-on + 267 pack-off passes of the RP5 fb2 fight harvest (dev build d4, 2026-11-15)
    // 2.2 work_nodepth22 (gs_hw.cpp): the work-target passes without a depth attachment draw these shapes with depth 0 (RP5 d37, 2026-11-15: off
    // the hot rows they cost 3 fps; n per 900-field fight in the [rows] off list)
    {0x00010213u, 1, 0, 0, 1 | kRowUn5Only},   // UN5 work target, no depth | dual depth 0 | n 534 (RP5 d37)
    {0x00300803u, 0, 0, 4, 3 | kRowUn5Only},   // UN5 work target, no depth | main depth 0 | n 267 (RP5 d37)
    {0x00800012u, 0, 0, 3, 3 | kRowUn5Only},   // UN5 work target, no depth | main depth 0 | n 267 (RP5 d37)
    // (RP5 harvest of dev build d41, 2026-11-16, pack on and off): the seven shapes still off the rows (1,227 of 534,910 passes)
    {0x00010213u, 0, 0, 0, 3 | kRowUn5Only},   // UN5 | main depth 0 blend 0 | n 801 (RP5 d41)
    {0x00010203u, 0, 0, 0, 3 | kRowUn5Only},   // UN5 | main depth 0 blend 0 | n 156 (RP5 d41)
    {0x00100303u, 1, 0, 0, 1 | kRowUn5Only},   // UN5 | dual depth 0 blend 0 | n 128 (RP5 d41)
    {0x00900303u, 0, 0, 2, 3 | kRowUn5Only},   // UN5 | main depth 0 blend 2 | n 30 (RP5 d41)
    {0x00810213u, 0, 0, 2, 3 | kRowUn5Only},   // UN5 | main depth 0 blend 2 | n 15 (RP5 d41)
    {0x00000012u, 2, 0, kRowAnyBlend, 3 | kRowUn5Only},   // UN5 | rmw depth 0 | n 1 (RP5 d41)
    // (three-device harvest of dev build d43, 2026-11-16): the shapes still off the rows
    {0x00900213u, 0, 0, 2, 3 | kRowUn5Only},   // UN5 | main depth 0 blend 2 | n 30 (RP5, Pixel), 118 (Slide)
    {0x01010213u, 0, 0, 5, 2 | kRowUn5Only},   // UN5 no-dual class (RG Slide d43) | main depth 0 blend 5 | n 534
    {0x01100213u, 0, 0, 5, 2 | kRowUn5Only},   // UN5 no-dual class (RG Slide d43) | main depth 0 blend 5 | n 638
    {0x00000012u, 0, 1, 0, 2 | kRowUn5Only},   // UN5 no-dual class (RG Slide d43) | main depth 1 blend 0 | n 8
    {0x00000010u, 0, 1, 4, 2 | kRowUn5Only},   // UN5 no-dual class (RG Slide d43) | main depth 1 blend 4 | n 19360
    {0x00100211u, 0, 1, 0, 2 | kRowUn5Only},   // UN5 no-dual class (RG Slide d43) | main depth 1 blend 0 | n 1216
    {0x0010021du, 0, 1, 0, 2 | kRowUn5Only},   // UN5 no-dual class (RG Slide d43) | main depth 1 blend 0 | n 94319
    {0x00010213u, 0, 0, 1, 2 | kRowUn5Only},   // UN5 no-dual class (RG Slide d43) | main depth 0 blend 1 | n 534
    // (the Slide's pack-ON record of the complete d43 harvest, 02:40: five more shapes, HD-texture twins)
    {0x00100303u, 0, 0, 1, 2 | kRowUn5Only},   // UN5 no-dual class (RG Slide d43, pack on) | main depth 0 blend 1
    {0x01100303u, 0, 0, 5, 2 | kRowUn5Only},   // UN5 no-dual class (RG Slide d43, pack on) | main depth 0 blend 5
    {0x0010030du, 0, 1, 0, 2 | kRowUn5Only},   // UN5 no-dual class (RG Slide d43, pack on) | main depth 1 blend 0
    {0x0010030du, 0, 1, 1, 2 | kRowUn5Only},   // UN5 no-dual class (RG Slide d43, pack on) | main depth 1 blend 1
    {0x0110030du, 0, 1, 5, 2 | kRowUn5Only},   // UN5 no-dual class (RG Slide d43, pack on) | main depth 1 blend 5
    // ---- 2.2 UN5, the DESKTOP class (per-draw blend; kRowDynOnly): the first harvest that ran the laptop with the phones (d47, 2026-11-16) showed its fight on
    // other gate forms than the phones': 29 compact-triangle shapes that found no row (the [rows] WANT lines), and 16 shapes off the rows (desktop-pack*.json).
    {0x04830000u, 0, 1, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | main depth 1 | native triangle wanted | 127950 passes
    {0x0413021du, 0, 1, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | main depth 1 | native triangle wanted | 94319 passes
    {0x04130213u, 1, 1, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | dual depth 1 | native triangle wanted | 71763 passes
    {0x04930211u, 0, 1, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | main depth 1 | native triangle wanted | 51693 passes
    {0x04930301u, 0, 1, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | main depth 1 | native triangle wanted | 51664 passes
    {0x0413030du, 0, 1, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | main depth 1 | native triangle wanted | 32706 passes
    {0x04030010u, 0, 1, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | main depth 1 | native triangle wanted | 19360 passes
    {0x04930219u, 0, 1, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | main depth 1 | native triangle wanted | 13801 passes
    {0x04130303u, 1, 1, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | dual depth 1 | native triangle wanted | 7487 passes
    {0x04930309u, 0, 1, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | main depth 1 | native triangle wanted | 5542 passes
    {0x0413030du, 1, 1, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | dual depth 1 | native triangle wanted | 3633 passes
    {0x04130219u, 0, 1, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | main depth 1 | native triangle wanted | 1883 passes
    {0x04130309u, 1, 1, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | dual depth 1 | native triangle wanted | 1823 passes
    {0x04130211u, 1, 1, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | dual depth 1 | native triangle wanted | 1706 passes
    {0x04030012u, 1, 1, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | dual depth 1 | native triangle wanted | 1506 passes
    {0x04130211u, 0, 1, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | main depth 1 | native triangle wanted | 1216 passes
    {0x04130309u, 0, 1, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | main depth 1 | native triangle wanted | 1087 passes
    {0x04930213u, 0, 1, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | main depth 1 | native triangle wanted | 618 passes
    {0x04130213u, 1, 0, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | dual depth 0 | native triangle wanted | 414 passes
    {0x0493021du, 0, 1, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | main depth 1 | native triangle wanted | 219 passes
    {0x0493030du, 0, 1, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | main depth 1 | native triangle wanted | 219 passes
    {0x04030018u, 0, 1, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | main depth 1 | native triangle wanted | 156 passes
    {0x04930213u, 0, 0, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | main depth 0 | native triangle wanted | 88 passes
    {0x0413021bu, 1, 1, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | dual depth 1 | native triangle wanted | 58 passes
    {0x0413030bu, 1, 1, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | dual depth 1 | native triangle wanted | 58 passes
    {0x04130303u, 1, 0, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | dual depth 0 | native triangle wanted | 22 passes
    {0x04030012u, 0, 1, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | main depth 1 | native triangle wanted | 8 passes
    {0x04030012u, 1, 0, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | dual depth 0 | native triangle wanted | 1 passes
    {0x0013021du, 0, 1, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | main depth 1 | off the rows | 623728 passes
    {0x0013030du, 0, 1, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | main depth 1 | off the rows | 130824 passes
    {0x00130211u, 0, 1, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | main depth 1 | off the rows | 9728 passes
    {0x00130213u, 1, 0, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | dual depth 0 | off the rows | 4504 passes
    {0x00030213u, 1, 0, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | dual depth 0 | off the rows | 4272 passes
    {0x00830012u, 0, 0, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | main depth 0 | off the rows | 2136 passes
    {0x00330803u, 0, 0, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | main depth 0 | off the rows | 2136 passes
    {0x00030203u, 0, 0, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | main depth 0 | off the rows | 1248 passes
    {0x00930213u, 0, 0, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | main depth 0 | off the rows | 824 passes
    {0x00130303u, 1, 0, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | dual depth 0 | off the rows | 600 passes
    {0x00830213u, 0, 0, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | main depth 0 | off the rows | 120 passes
    {0x00930303u, 0, 0, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | main depth 0 | off the rows | 120 passes
    {0x00030012u, 0, 1, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | main depth 1 | off the rows | 64 passes
    {0x00030012u, 2, 0, kRowAnyBlend, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | rmw depth 0 | off the rows | 6 passes
    {0x00030012u, 1, 0, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | dual depth 0 | off the rows | 2 passes
    {0x04130213u, 0, 1, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 desktop | main depth 1 | the draws that took the legacy lean path (gs_hw.cpp, 312 a fight)
    // ---- 2.2 UN5, RG Slide class, the player's "Fast bright blends" option on (d47 harvest: 2 shapes, 1 pass each)
    {0x01000012u, 0, 0, 5, 2 | kRowUn5Only},
    {0x00000012u, 0, 0, 1, 2 | kRowUn5Only},
    {0x00800000u, 0, 1, 3, 3 | kRowUn5Only},   // UN5 dual-source class (RP5 harvest) | main depth 1 | 262 pack-on + 262 pack-off passes of the RP5 fb2 fight harvest (dev build d4, 2026-11-15)
    {0x00000012u, 2, 1, kRowAnyBlend, 3 | kRowUn5Only},   // UN5 dual-source class (RP5 harvest) | rmw depth 1 | 262 pack-on + 262 pack-off passes of the RP5 fb2 fight harvest (dev build d4, 2026-11-15)
    {0x00900303u, 0, 1, 2, 3 | kRowUn5Only},   // UN5 dual-source class (RP5 harvest) | main depth 1 | 368 pack-on + 0 pack-off passes of the RP5 fb2 fight harvest (dev build d4, 2026-11-15)
    {0x00910219u, 0, 1, 3, 3 | kRowUn5Only},   // UN5 dual-source class (RP5 harvest) | main depth 1 | 131 pack-on + 211 pack-off passes of the RP5 fb2 fight harvest (dev build d4, 2026-11-15)
    {0x00010203u, 1, 1, 0, 1 | kRowUn5Only},   // UN5 dual-source class (RP5 harvest) | dual depth 1 | 156 pack-on + 156 pack-off passes of the RP5 fb2 fight harvest (dev build d4, 2026-11-15)
    {0x0091030du, 0, 1, 3, 3 | kRowUn5Only},   // UN5 dual-source class (RP5 harvest) | main depth 1 | 219 pack-on + 0 pack-off passes of the RP5 fb2 fight harvest (dev build d4, 2026-11-15)
    {0x0091021du, 0, 1, 3, 3 | kRowUn5Only},   // UN5 dual-source class (RP5 harvest) | main depth 1 | 0 pack-on + 219 pack-off passes of the RP5 fb2 fight harvest (dev build d4, 2026-11-15)
    {0x00910309u, 0, 1, 3, 3 | kRowUn5Only},   // UN5 dual-source class (RP5 harvest) | main depth 1 | 80 pack-on + 0 pack-off passes of the RP5 fb2 fight harvest (dev build d4, 2026-11-15)
    {0x0010030bu, 1, 1, 0, 1 | kRowUn5Only},   // UN5 dual-source class (RP5 harvest) | dual depth 1 | 58 pack-on + 0 pack-off passes of the RP5 fb2 fight harvest (dev build d4, 2026-11-15)
    {0x00910211u, 0, 1, 2, 3 | kRowUn5Only},   // UN5 dual-source class (RP5 harvest) | main depth 1 | 29 pack-on + 29 pack-off passes of the RP5 fb2 fight harvest (dev build d4, 2026-11-15)
    {0x0010021bu, 1, 1, 0, 1 | kRowUn5Only},   // UN5 dual-source class (RP5 harvest) | dual depth 1 | 0 pack-on + 58 pack-off passes of the RP5 fb2 fight harvest (dev build d4, 2026-11-15)
    {0x00110203u, 0, 1, 0, 3 | kRowUn5Only},   // UN5 dual-source class (RP5 harvest) | main depth 1 | 10 pack-on + 10 pack-off passes of the RP5 fb2 fight harvest (dev build d4, 2026-11-15)
    {0x00000000u, 0, 1, 4, 3 | kRowUn5Only},   // UN5 dual-source class (RP5 harvest) | main depth 1 | 5 pack-on + 5 pack-off passes of the RP5 fb2 fight harvest (dev build d4, 2026-11-15)
    {0x00000010u, 0, 1, 1, 1 | kRowUn5Only},   // UN5 dual-source class (RP5 harvest) | main depth 1 | 19394 pack-on + 19394 pack-off passes of the RP5 fb2 fight harvest (d5; its no-dual twin is a kRowNotBt3 class-2 row)
    {0x00110209u, 2, 1, kRowAnyBlend, 1 | kRowUn5Only},   // UN5 dual-source class (RP5 harvest) | rmw depth 1 | 104 pack-on + 104 pack-off passes of the RP5 fb2 fight harvest (d5; no-dual twin kRowNotBt3)
    {0x00070213u, 0, 1, 0, 1 | kRowUn5Only},   // UN5 dual-source class, per-draw blend (laptop harvest) | main depth 1 | 4248 pack-on + 4248 pack-off passes of the laptop (Arc) fb2 fight harvest, per-draw blend (2026-11-15)
    {0x0013030du, 1, 1, 0, 1 | kRowUn5Only},   // UN5 dual-source class, per-draw blend (laptop harvest) | dual depth 1 | 3534 pack-on + 0 pack-off passes of the laptop (Arc) fb2 fight harvest, per-draw blend (2026-11-15)
    {0x00030018u, 1, 1, 0, 1 | kRowUn5Only},   // UN5 dual-source class, per-draw blend (laptop harvest) | dual depth 1 | 744 pack-on + 744 pack-off passes of the laptop (Arc) fb2 fight harvest, per-draw blend (2026-11-15)
    {0x00030012u, 2, 1, kRowAnyBlend, 1 | kRowUn5Only},   // UN5 dual-source class, per-draw blend (laptop harvest) | rmw depth 1 | 262 pack-on + 262 pack-off passes of the laptop (Arc) fb2 fight harvest, per-draw blend (2026-11-15)
    {0x00030203u, 1, 1, 0, 1 | kRowUn5Only},   // UN5 dual-source class, per-draw blend (laptop harvest) | dual depth 1 | 156 pack-on + 156 pack-off passes of the laptop (Arc) fb2 fight harvest, per-draw blend (2026-11-15)
    {0x00130209u, 2, 1, kRowAnyBlend, 1 | kRowUn5Only},   // UN5 dual-source class, per-draw blend (laptop harvest) | rmw depth 1 | 104 pack-on + 104 pack-off passes of the laptop (Arc) fb2 fight harvest, per-draw blend (2026-11-15)
    {0x0013021bu, 1, 1, 0, 1 | kRowUn5Only},   // UN5 dual-source class, per-draw blend (laptop harvest) | dual depth 1 | 58 pack-on + 58 pack-off passes of the laptop (Arc) fb2 fight harvest, per-draw blend (2026-11-15)
    {0x0111021du, 0, 1, 5, 2 | kRowUn5Only},   // UN5 no-dual class (RG Slide harvest) | main depth 1 | 212896 pack-on + 285574 pack-off passes of the RG Slide (Mali, no dual source) fb2 fight harvest (dev build d6, 2026-11-15)
    {0x0011021du, 0, 1, 1, 2 | kRowUn5Only},   // UN5 no-dual class (RG Slide harvest) | main depth 1 | 212896 pack-on + 285574 pack-off passes of the RG Slide (Mali, no dual source) fb2 fight harvest (dev build d6, 2026-11-15)
    {0x0011030du, 0, 1, 1, 2 | kRowUn5Only},   // UN5 no-dual class (RG Slide harvest) | main depth 1 | 72678 pack-on + 0 pack-off passes of the RG Slide (Mali, no dual source) fb2 fight harvest (dev build d6, 2026-11-15)
    {0x0111030du, 0, 1, 5, 2 | kRowUn5Only},   // UN5 no-dual class (RG Slide harvest) | main depth 1 | 72678 pack-on + 0 pack-off passes of the RG Slide (Mali, no dual source) fb2 fight harvest (dev build d6, 2026-11-15)
    {0x00010213u, 0, 1, 1, 2 | kRowUn5Only},   // UN5 no-dual class (RG Slide harvest) | main depth 1 | 1363 pack-on + 1363 pack-off passes of the RG Slide (Mali, no dual source) fb2 fight harvest (dev build d6, 2026-11-15)
    {0x01010213u, 0, 1, 5, 2 | kRowUn5Only},   // UN5 no-dual class (RG Slide harvest) | main depth 1 | 1363 pack-on + 1363 pack-off passes of the RG Slide (Mali, no dual source) fb2 fight harvest (dev build d6, 2026-11-15)
    {0x00000012u, 0, 1, 1, 2 | kRowUn5Only},   // UN5 no-dual class (RG Slide harvest) | main depth 1 | 1253 pack-on + 1253 pack-off passes of the RG Slide (Mali, no dual source) fb2 fight harvest (dev build d6, 2026-11-15)
    {0x01000012u, 0, 1, 5, 2 | kRowUn5Only},   // UN5 no-dual class (RG Slide harvest) | main depth 1 | 1253 pack-on + 1253 pack-off passes of the RG Slide (Mali, no dual source) fb2 fight harvest (dev build d6, 2026-11-15)
    {0x01010203u, 0, 1, 5, 2 | kRowUn5Only},   // UN5 no-dual class (RG Slide harvest) | main depth 1 | 156 pack-on + 156 pack-off passes of the RG Slide (Mali, no dual source) fb2 fight harvest (dev build d6, 2026-11-15)
    {0x00010203u, 0, 1, 1, 2 | kRowUn5Only},   // UN5 no-dual class (RG Slide harvest) | main depth 1 | 156 pack-on + 156 pack-off passes of the RG Slide (Mali, no dual source) fb2 fight harvest (dev build d6, 2026-11-15)
    {0x0110030bu, 0, 1, 5, 2 | kRowUn5Only},   // UN5 no-dual class (RG Slide harvest) | main depth 1 | 58 pack-on + 0 pack-off passes of the RG Slide (Mali, no dual source) fb2 fight harvest (dev build d6, 2026-11-15)
    {0x0010030bu, 0, 1, 1, 2 | kRowUn5Only},   // UN5 no-dual class (RG Slide harvest) | main depth 1 | 58 pack-on + 0 pack-off passes of the RG Slide (Mali, no dual source) fb2 fight harvest (dev build d6, 2026-11-15)
    {0x0010021bu, 0, 1, 1, 2 | kRowUn5Only},   // UN5 no-dual class (RG Slide harvest) | main depth 1 | 0 pack-on + 58 pack-off passes of the RG Slide (Mali, no dual source) fb2 fight harvest (dev build d6, 2026-11-15)
    {0x0110021bu, 0, 1, 5, 2 | kRowUn5Only},   // UN5 no-dual class (RG Slide harvest) | main depth 1 | 0 pack-on + 58 pack-off passes of the RG Slide (Mali, no dual source) fb2 fight harvest (dev build d6, 2026-11-15)
    {0x00930301u, 0, 1, 0, 1 | kRowUn5Only},   // UN5 dual-source class, per-draw blend (laptop harvest, PC-2x pack ON) | main depth 1 | 51664 pack-on passes of the fb2 fight harvest (2026-11-15)
    {0x0093030du, 0, 1, 0, 1 | kRowUn5Only},   // UN5 dual-source class, per-draw blend (laptop harvest, PC-2x pack ON) | main depth 1 | 219 pack-on passes of the fb2 fight harvest (2026-11-15)
    {0x0013030bu, 1, 1, 0, 1 | kRowUn5Only},   // UN5 dual-source class, per-draw blend (laptop harvest, PC-2x pack ON) | dual depth 1 | 58 pack-on passes of the fb2 fight harvest (2026-11-15)
    {0x0411021du, 1, 1, 0, 1 | kRowUn5Only},   // UN5 compact-triangle row (kGs21NativeRows, 2026-11-15): the triangle twin of the RP5 fb2 fight row 0x0011021d (BT3's native triangle path: 48-byte vertex, float pixel)
    {0x0411030du, 1, 1, 0, 1 | kRowUn5Only},   // UN5 compact-triangle row (kGs21NativeRows, 2026-11-15): the triangle twin of the RP5 fb2 fight row 0x0011030d (BT3's native triangle path: 48-byte vertex, float pixel)
    {0x04800000u, 0, 1, 8, 1 | kRowUn5Only},   // UN5 compact-triangle row (kGs21NativeRows, 2026-11-15): the triangle twin of the RP5 fb2 fight row 0x00800000 (BT3's native triangle path: 48-byte vertex, float pixel)
    {0x04800000u, 0, 1, 9, 1 | kRowUn5Only},   // UN5 compact-triangle row (kGs21NativeRows, 2026-11-15): the triangle twin of the RP5 fb2 fight row 0x00800000 (BT3's native triangle path: 48-byte vertex, float pixel)
    {0x04800000u, 0, 1, 3, 1 | kRowUn5Only},   // UN5 compact-triangle row (kGs21NativeRows, 2026-11-15): the triangle twin of the RP5 fb2 fight row 0x00800000 (BT3's native triangle path: 48-byte vertex, float pixel)
    {0x04900301u, 0, 1, 3, 1 | kRowUn5Only},   // UN5 compact-triangle row (kGs21NativeRows, 2026-11-15): the triangle twin of the RP5 fb2 fight row 0x00900301 (BT3's native triangle path: 48-byte vertex, float pixel)
    {0x04000010u, 0, 1, 1, 1 | kRowUn5Only},   // UN5 compact-triangle row (kGs21NativeRows, 2026-11-15): the triangle twin of the RP5 fb2 fight row 0x00000010 (BT3's native triangle path: 48-byte vertex, float pixel)
    {0x04000010u, 0, 1, 0, 1 | kRowUn5Only},   // UN5 compact-triangle row (kGs21NativeRows, 2026-11-15): the triangle twin of the RP5 fb2 fight row 0x00000010 (BT3's native triangle path: 48-byte vertex, float pixel)
    {0x04010010u, 0, 1, 6, 1 | kRowUn5Only},   // UN5 compact-triangle row (kGs21NativeRows, 2026-11-15): the triangle twin of the RP5 fb2 fight row 0x00010010 (BT3's native triangle path: 48-byte vertex, float pixel)
    {0x04910219u, 0, 1, 2, 1 | kRowUn5Only},   // UN5 compact-triangle row (kGs21NativeRows, 2026-11-15): the triangle twin of the RP5 fb2 fight row 0x00910219 (BT3's native triangle path: 48-byte vertex, float pixel)
    {0x04910219u, 0, 1, 3, 1 | kRowUn5Only},   // UN5 compact-triangle row (kGs21NativeRows, 2026-11-15): the triangle twin of the RP5 fb2 fight row 0x00910219 (BT3's native triangle path: 48-byte vertex, float pixel)
    {0x04110211u, 1, 1, 0, 1 | kRowUn5Only},   // UN5 compact-triangle row (kGs21NativeRows, 2026-11-15): the triangle twin of the RP5 fb2 fight row 0x00110211 (BT3's native triangle path: 48-byte vertex, float pixel)
    {0x04910309u, 0, 1, 2, 1 | kRowUn5Only},   // UN5 compact-triangle row (kGs21NativeRows, 2026-11-15): the triangle twin of the RP5 fb2 fight row 0x00910309 (BT3's native triangle path: 48-byte vertex, float pixel)
    {0x04910309u, 0, 1, 3, 1 | kRowUn5Only},   // UN5 compact-triangle row (kGs21NativeRows, 2026-11-15): the triangle twin of the RP5 fb2 fight row 0x00910309 (BT3's native triangle path: 48-byte vertex, float pixel)
    {0x04000213u, 0, 0, 4, 1 | kRowUn5Only},   // UN5 compact-triangle row (kGs21NativeRows, 2026-11-15): the triangle twin of the RP5 fb2 fight row 0x00000213 (BT3's native triangle path: 48-byte vertex, float pixel)
    {0x04010213u, 1, 1, 0, 1 | kRowUn5Only},   // UN5 compact-triangle row (kGs21NativeRows, 2026-11-15): the triangle twin of the RP5 fb2 fight row 0x00010213 (BT3's native triangle path: 48-byte vertex, float pixel)
    {0x04000012u, 1, 1, 0, 1 | kRowUn5Only},   // UN5 compact-triangle row (kGs21NativeRows, 2026-11-15): the triangle twin of the RP5 fb2 fight row 0x00000012 (BT3's native triangle path: 48-byte vertex, float pixel)
    {0x04900213u, 0, 1, 2, 1 | kRowUn5Only},   // UN5 compact-triangle row (kGs21NativeRows, 2026-11-15): the triangle twin of the RP5 fb2 fight row 0x00900213 (BT3's native triangle path: 48-byte vertex, float pixel)
    {0x04000018u, 1, 1, 0, 1 | kRowUn5Only},   // UN5 compact-triangle row (kGs21NativeRows, 2026-11-15): the triangle twin of the RP5 fb2 fight row 0x00000018 (BT3's native triangle path: 48-byte vertex, float pixel)
    {0x04900303u, 0, 1, 2, 1 | kRowUn5Only},   // UN5 compact-triangle row (kGs21NativeRows, 2026-11-15): the triangle twin of the RP5 fb2 fight row 0x00900303 (BT3's native triangle path: 48-byte vertex, float pixel)
    {0x04000000u, 0, 1, 0, 1 | kRowUn5Only},   // UN5 compact-triangle row (kGs21NativeRows, 2026-11-15): the triangle twin of the RP5 fb2 fight row 0x00000000 (BT3's native triangle path: 48-byte vertex, float pixel)
    {0x04000000u, 0, 1, 4, 1 | kRowUn5Only},   // UN5 compact-triangle row (kGs21NativeRows, 2026-11-15): the triangle twin of the RP5 fb2 fight row 0x00000000 (BT3's native triangle path: 48-byte vertex, float pixel)
    {0x04810213u, 0, 1, 2, 1 | kRowUn5Only},   // UN5 compact-triangle row (kGs21NativeRows, 2026-11-15): the triangle twin of the RP5 fb2 fight row 0x00810213 (BT3's native triangle path: 48-byte vertex, float pixel)
    {0x04800012u, 0, 1, 3, 1 | kRowUn5Only},   // UN5 compact-triangle row (kGs21NativeRows, 2026-11-15): the triangle twin of the RP5 fb2 fight row 0x00800012 (BT3's native triangle path: 48-byte vertex, float pixel)
    {0x0491030du, 0, 1, 3, 1 | kRowUn5Only},   // UN5 compact-triangle row (kGs21NativeRows, 2026-11-15): the triangle twin of the RP5 fb2 fight row 0x0091030d (BT3's native triangle path: 48-byte vertex, float pixel)
    {0x0491021du, 0, 1, 3, 1 | kRowUn5Only},   // UN5 compact-triangle row (kGs21NativeRows, 2026-11-15): the triangle twin of the RP5 fb2 fight row 0x0091021d (BT3's native triangle path: 48-byte vertex, float pixel)
    {0x0410030bu, 1, 1, 0, 1 | kRowUn5Only},   // UN5 compact-triangle row (kGs21NativeRows, 2026-11-15): the triangle twin of the RP5 fb2 fight row 0x0010030b (BT3's native triangle path: 48-byte vertex, float pixel)
    {0x0410021bu, 1, 1, 0, 1 | kRowUn5Only},   // UN5 compact-triangle row (kGs21NativeRows, 2026-11-15): the triangle twin of the RP5 fb2 fight row 0x0010021b (BT3's native triangle path: 48-byte vertex, float pixel)
    {0x04910211u, 0, 1, 2, 1 | kRowUn5Only},   // UN5 compact-triangle row (kGs21NativeRows, 2026-11-15): the triangle twin of the RP5 fb2 fight row 0x00910211 (BT3's native triangle path: 48-byte vertex, float pixel)
    {0x04110203u, 0, 1, 0, 1 | kRowUn5Only},   // UN5 compact-triangle row (kGs21NativeRows, 2026-11-15): the triangle twin of the RP5 fb2 fight row 0x00110203 (BT3's native triangle path: 48-byte vertex, float pixel)
    {0x04010018u, 0, 1, 0, 1 | kRowUn5Only},   // UN5 compact-triangle row (kGs21NativeRows, 2026-11-15): the triangle twin of the RP5 fb2 fight row 0x00010018 (BT3's native triangle path: 48-byte vertex, float pixel)
    {0x04900211u, 0, 1, 3, 1 | kRowUn5Only},   // UN5 compact-triangle row (kGs21NativeRows): wanted by 51664 draws of the RP5 fb2 fight, pack off (d17)
    {0x0410021du, 1, 1, 0, 1 | kRowUn5Only},   // UN5 compact-triangle row without the alpha-test gate (2026-11-15: a test no fragment can fail is dropped: no discard, early depth)
    {0x0410030du, 1, 1, 0, 1 | kRowUn5Only},   // UN5 compact-triangle row without the alpha-test gate (2026-11-15: a test no fragment can fail is dropped: no discard, early depth)
    {0x04000010u, 0, 1, 6, 1 | kRowUn5Only},   // UN5 compact-triangle row without the alpha-test gate (2026-11-15: a test no fragment can fail is dropped: no discard, early depth)
    {0x04100211u, 1, 1, 0, 1 | kRowUn5Only},   // UN5 compact-triangle row without the alpha-test gate (2026-11-15: a test no fragment can fail is dropped: no discard, early depth)
    {0x04000213u, 1, 1, 0, 1 | kRowUn5Only},   // UN5 compact-triangle row without the alpha-test gate (2026-11-15: a test no fragment can fail is dropped: no discard, early depth)
    {0x04800213u, 0, 1, 2, 1 | kRowUn5Only},   // UN5 compact-triangle row without the alpha-test gate (2026-11-15: a test no fragment can fail is dropped: no discard, early depth)
    {0x0490030du, 0, 1, 3, 1 | kRowUn5Only},   // UN5 compact-triangle row without the alpha-test gate (2026-11-15: a test no fragment can fail is dropped: no discard, early depth)
    {0x0490021du, 0, 1, 3, 1 | kRowUn5Only},   // UN5 compact-triangle row without the alpha-test gate (2026-11-15: a test no fragment can fail is dropped: no discard, early depth)
    {0x04900211u, 0, 1, 2, 1 | kRowUn5Only},   // UN5 compact-triangle row without the alpha-test gate (2026-11-15: a test no fragment can fail is dropped: no discard, early depth)
    {0x04100203u, 0, 1, 0, 1 | kRowUn5Only},   // UN5 compact-triangle row without the alpha-test gate (2026-11-15: a test no fragment can fail is dropped: no discard, early depth)
    {0x04110309u, 0, 1, 0, 1 | kRowUn5Only},   // UN5 compact-triangle row, opaque (2026-11-15: a blend whose As is exactly 1.0 is drawn without blending)
    {0x04100303u, 0, 1, 0, 1 | kRowUn5Only},   // UN5 compact-triangle row, opaque (2026-11-15: a blend whose As is exactly 1.0 is drawn without blending)
    {0x04100309u, 0, 1, 0, 1 | kRowUn5Only},   // UN5 compact-triangle row, opaque (2026-11-15: a blend whose As is exactly 1.0 is drawn without blending)
    {0x04100213u, 0, 1, 0, 1 | kRowUn5Only},   // UN5 compact-triangle row, opaque (2026-11-15: a blend whose As is exactly 1.0 is drawn without blending)
    {0x04110219u, 0, 1, 0, 1 | kRowUn5Only},   // UN5 compact-triangle row, opaque (2026-11-15: a blend whose As is exactly 1.0 is drawn without blending)
    {0x0411021du, 0, 1, 0, 1 | kRowUn5Only},   // UN5 compact-triangle row, opaque (2026-11-15: a blend whose As is exactly 1.0 is drawn without blending)
    {0x0411030du, 0, 1, 0, 1 | kRowUn5Only},   // UN5 compact-triangle row, opaque (2026-11-15: a blend whose As is exactly 1.0 is drawn without blending)
    {0x04110211u, 0, 1, 0, 1 | kRowUn5Only},   // UN5 compact-triangle row, opaque (2026-11-15: a blend whose As is exactly 1.0 is drawn without blending)
    {0x04010213u, 0, 1, 0, 1 | kRowUn5Only},   // UN5 compact-triangle row, opaque (2026-11-15: a blend whose As is exactly 1.0 is drawn without blending)
    {0x04000012u, 0, 1, 0, 1 | kRowUn5Only},   // UN5 compact-triangle row, opaque (2026-11-15: a blend whose As is exactly 1.0 is drawn without blending)
    {0x0410030bu, 0, 1, 0, 1 | kRowUn5Only},   // UN5 compact-triangle row, opaque (2026-11-15: a blend whose As is exactly 1.0 is drawn without blending)
    {0x0410021bu, 0, 1, 0, 1 | kRowUn5Only},   // UN5 compact-triangle row, opaque (2026-11-15: a blend whose As is exactly 1.0 is drawn without blending)
    {0x0410021du, 0, 1, 0, 1 | kRowUn5Only},   // UN5 compact-triangle row, opaque (2026-11-15: a blend whose As is exactly 1.0 is drawn without blending)
    {0x0410030du, 0, 1, 0, 1 | kRowUn5Only},   // UN5 compact-triangle row, opaque (2026-11-15: a blend whose As is exactly 1.0 is drawn without blending)
    {0x04100211u, 0, 1, 0, 1 | kRowUn5Only},   // UN5 compact-triangle row, opaque (2026-11-15: a blend whose As is exactly 1.0 is drawn without blending)
    {0x04000213u, 0, 1, 0, 1 | kRowUn5Only},   // UN5 compact-triangle row, opaque (2026-11-15: a blend whose As is exactly 1.0 is drawn without blending)
    {0x04100213u, 1, 0, 0, 1 | kRowUn5Only},   // UN5 compact-triangle row wanted by the RP5 fb2 fight on d26 (2026-11-15)
    {0x04900213u, 0, 0, 2, 1 | kRowUn5Only},   // UN5 compact-triangle row wanted by the RP5 fb2 fight on d26 (2026-11-15)
    {0x04100303u, 1, 0, 0, 1 | kRowUn5Only},   // UN5 compact-triangle row wanted by the RP5 fb2 fight on d26 (2026-11-15)
    {0x04000012u, 1, 0, 0, 1 | kRowUn5Only},   // UN5 compact-triangle row wanted by the RP5 fb2 fight on d26 (2026-11-15)
    {0x0413021du, 1, 1, 0, 1 | kRowUn5Only},   // UN5 compact-triangle row wanted by the RP5 fb2 fight on d26 (2026-11-15)
    {0x04000010u, 0, 1, 4, 1 | kRowUn5Only},   // UN5 compact-triangle row wanted by the RP5 fb2 fight on d26 (2026-11-15)
    // ---- 2.2 SLUS21678, the FIRST harvest of this game under rule 3.7 on the RP5, the RG Slide, the laptop and the RTX 5070 (dev set d51, 2026-11-16, the
    // game's from-boot fight tools/ps2recomp/vu1sweep/bt3/harvest-fight.pad, its shipping packs): 36 pass shapes were off the rows (RP5 9, Slide 14 pack
    // off / 23 pack on = 42% of its passes, desktop 5). Eight were rows another game or class already had (marked "2.2 2026-11-16" above: BT3 takes them
    // too, or the row now covers the class that showed the pass; no other game's set changes). The rest are below, each on the class that showed it
    // (1 = dual-source devices: RP5 and the desktop class, 2 = the RG Slide; kRowDynOnly = the desktop class only). kRowBt3Only: no other game builds them.
    {0x00100303u, 0, 1, 11, 2 | kRowBt3Only},   // BT3 2.2 | main depth 1 | mali 159166 passes off the rows in harvest d51
    {0x00110309u, 0, 1, 11, 2 | kRowBt3Only},   // BT3 2.2 | main depth 1 | mali 56026 passes off the rows in harvest d51
    {0x00100309u, 0, 1, 11, 2 | kRowBt3Only},   // BT3 2.2 | main depth 1 | mali 43626 passes off the rows in harvest d51
    {0x00100303u, 2, 1, kRowAnyBlend, 3 | kRowBt3Only},   // BT3 2.2 | rmw depth 1 | desktop 64, mali 35289 passes off the rows in harvest d51
    {0x00110303u, 0, 1, 5, 2 | kRowBt3Only},   // BT3 2.2 | main depth 1 | mali 11582 passes off the rows in harvest d51
    {0x00100213u, 0, 1, 1, 1 | kRowBt3Only},   // BT3 2.2 | main depth 1 | adreno 6208 passes off the rows in harvest d51
    {0x00000000u, 0, 0, 5, 2 | kRowBt3Only},   // BT3 2.2 | main depth 0 | mali 3714 passes off the rows in harvest d51
    {0x00100303u, 0, 1, 5, 3 | kRowBt3Only | kRowUn5Also},   // BT3 2.2 | main depth 1 | mali 2786 passes off the rows in harvest d51 // 2.2 second harvest (d52): the RP5 too, pack on (45 passes); 2.4 (development build): UN5 adreno+mali pack on (9 passes)
    {0x00000010u, 0, 1, 11, 2 | kRowBt3Only},   // BT3 2.2 | main depth 1 | mali 2238 passes off the rows in harvest d51
    {0x00800000u, 0, 0, 0, 1 | kRowBt3Only | kRowDynOnly},   // BT3 2.2 | main depth 0 | desktop 1042 passes off the rows in harvest d51
    {0x00110213u, 2, 1, kRowAnyBlend, 3 | kRowBt3Only},   // BT3 2.2 | rmw depth 1 | adreno 238, desktop 476, mali 238 passes off the rows in harvest d51
    {0x00000000u, 2, 0, kRowAnyBlend, 3 | kRowBt3Only},   // BT3 2.2 | rmw depth 0 | adreno 260, mali 520 passes off the rows in harvest d51
    {0x00110303u, 2, 1, kRowAnyBlend, 3 | kRowBt3Only},   // BT3 2.2 | rmw depth 1 | desktop 476, mali 238 passes off the rows in harvest d51
    {0x00900309u, 0, 1, 3, 2 | kRowBt3Only},   // BT3 2.2 | main depth 1 | mali 515 passes off the rows in harvest d51
    {0x00040203u, 0, 0, 11, 2 | kRowBt3Only},   // BT3 2.2 | main depth 0 | mali 242 passes off the rows in harvest d51
    {0x00100303u, 0, 0, 11, 2 | kRowBt3Only},   // BT3 2.2 | main depth 0 | mali 158 passes off the rows in harvest d51
    {0x00040203u, 1, 1, 0, 1 | kRowBt3Only},   // BT3 2.2 | dual depth 1 | adreno 145 passes off the rows in harvest d51
    {0x00100213u, 2, 0, kRowAnyBlend, 2 | kRowBt3Only},   // BT3 2.2 | rmw depth 0 | mali 143 passes off the rows in harvest d51
    {0x00100303u, 2, 0, kRowAnyBlend, 2 | kRowBt3Only},   // BT3 2.2 | rmw depth 0 | mali 143 passes off the rows in harvest d51
    {0x00000010u, 0, 0, 11, 2 | kRowBt3Only},   // BT3 2.2 | main depth 0 | mali 140 passes off the rows in harvest d51
    {0x00100213u, 0, 1, 5, 3 | kRowBt3Only | kRowUn5Also},   // BT3 2.2 | main depth 1 | adreno 45, mali 45 passes off the rows in harvest d51; 2.4 (development build): UN5 adreno+mali (820 passes)
    {0x00000010u, 0, 0, 0, 2 | kRowBt3Only},   // BT3 2.2 | main depth 0 | mali 84 passes off the rows in harvest d51
    {0x00110213u, 0, 0, 5, 2 | kRowBt3Only},   // BT3 2.2 | main depth 0 | mali 51 passes off the rows in harvest d51
    {0x00110303u, 0, 0, 5, 2 | kRowBt3Only},   // BT3 2.2 | main depth 0 | mali 51 passes off the rows in harvest d51
    {0x00040203u, 0, 1, 11, 2 | kRowBt3Only},   // BT3 2.2 | main depth 1 | mali 48 passes off the rows in harvest d51
    {0x00100213u, 0, 0, 5, 2 | kRowBt3Only | kRowUn5Also},   // BT3 2.2 | main depth 0 | mali 18 passes off the rows in harvest d51; 2.4 (development build): UN5 mali (19 passes)
    {0x00100303u, 0, 0, 5, 2 | kRowBt3Only},   // BT3 2.2 | main depth 0 | mali 18 passes off the rows in harvest d51
    // Additional SLUS21678 and SLES55605 states observed on mobile and desktop GPUs.
    // These alpha-only blend-5 passes result from folding zero-alpha draws.
    {0x00120219u, 0, 1, 5, 1 | kRowBt3Only},   // BT3 2.4 | main depth 1 | adreno 712, desktop 712, win5070 712 passes off the rows, pack off (development build)
    {0x00120309u, 0, 1, 5, 1 | kRowBt3Only},   // BT3 2.4 | main depth 1 | adreno 712, desktop 712, win5070 712 passes off the rows, pack on (development build)
    {0x00130209u, 0, 1, 5, 1 | kRowBt3Only},   // BT3 2.4 | main depth 1 | adreno 19, desktop 19, win5070 19 passes off the rows (development build)
    {0x00000012u, 0, 1, 5, 3 | kRowUn5Only},   // UN5 2.4 | main depth 1 | adreno 1086, mali 1086 passes off the rows, perf 0/1/4/8/13 (development build)
    {0x00100213u, 0, 0, 5, 1 | kRowUn5Only},   // UN5 2.4 | main depth 0 | adreno 19 passes off the rows, perf 0/1/4/8/13 (development build; mali covered by kRowUn5Also above)
    {0x00100219u, 0, 1, 5, 3 | kRowUn5Only},   // UN5 2.4 | main depth 1 | adreno 36, mali 36 passes off the rows, perf 0/1/4/8/13 (development build)
    {0x00110211u, 0, 1, 5, 3 | kRowUn5Only},   // UN5 2.4 | main depth 1 | adreno 3328, mali 3328 passes off the rows, perf 0/1/4/8/13 (development build)
    {0x00110219u, 0, 1, 5, 3 | kRowUn5Only},   // UN5 2.4 | main depth 1 | adreno 8291, mali 8291 passes off the rows, perf 0/1/4/8/13 (development build)
    {0x00130213u, 0, 0, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 2.4 | main depth 0 | desktop 19 passes off the rows, perf 0/1/4/8/13 (Arc, development build)
    {0x00130303u, 0, 1, 0, 1 | kRowUn5Only | kRowDynOnly},   // UN5 2.4 | main depth 1 | desktop 9 passes off the rows, pack on, perf 0/1/4/8/13 (Arc, development build)
// STUTTER-FP-SKIP-BEGIN yyh-rows
    NIMBUS_GS_YYH_ROWS   // 2.4: rows past kExactSharedCount are rowset 3 only (gs_yyh_rows.hpp)
// STUTTER-FP-SKIP-END yyh-rows
};
inline constexpr unsigned kExactCount = sizeof(kExact) / sizeof(kExact[0]);
// STUTTER-FP-SKIP-BEGIN yyh-rows
inline constexpr unsigned kExactSharedCount = kExactCount - NIMBUS_GS_YYH_ROW_COUNT;   // 2.4: the rows before the YYH splice
// STUTTER-FP-SKIP-END yyh-rows
inline constexpr unsigned kVariantCount = 6 + kExactCount;
struct VariantDef { uint32_t smask, spec; };
constexpr VariantDef variant_def(Variant v) {
  if (uint16_t(v) >= uint16_t(Variant::Exact0) && uint16_t(v) < 6 + kExactCount) return {S_ALL, kExact[uint16_t(v) - 6].spec};   // a hot pass: its whole shape word
  switch (v) {
    case Variant::NoGate: return {S_GATES, 0u};
    case Variant::Flat: return {S_GATES | S_TME, 0u};
    case Variant::Tex: return {S_GATES | S_TME | S_TEXMODE, S_TME | (2u << S_TEXMODE_SHIFT)};
    case Variant::TexGate: return {S_TME | S_TEXMODE, S_TME | (2u << S_TEXMODE_SHIFT)};
    case Variant::Lean: return {S_GATES | S_TME | S_LEAN, S_TME | S_LEAN};
    default: return {0u, 0u};
  }
}
// Does variant v draw a pass of shape `spec` correctly? An exact variant draws its own shape and no other. Of the six: every folded
// field equals the pass's value; a gate that is compiled in is driven by the uniforms, so "gates on" fits a pass without gates too.
// The lean path is another arithmetic: only for lean passes.
constexpr bool variant_fits(Variant v, uint32_t spec) {
  if (uint16_t(v) >= uint16_t(Variant::Exact0)) return uint16_t(v) < 6 + kExactCount && (spec & S_ALL) == kExact[uint16_t(v) - 6].spec;
  const VariantDef d = variant_def(v);
  if (((spec ^ d.spec) & d.smask & ~S_GATES) != 0u) return false;
  if ((d.smask & S_GATES) && (spec & S_GATES) && !(spec & S_LEAN)) return false;   // gates folded off, but the pass needs one
  return v == Variant::Lean || !(spec & S_LEAN);
}
constexpr Variant base_variant(uint32_t spec) { return (spec & S_GATES) ? Variant::Generic : Variant::NoGate; }
// The most specific variant of a pass (of the six shaded ones; its hot-pass row, if it has one, is tried first by resolve_static).
constexpr Variant variant_of(uint32_t spec) {
  if (spec & S_LEAN) return Variant::Lean;
  const bool gates = (spec & S_GATES) != 0u;
  if (!(spec & S_TME)) return gates ? Variant::Generic : Variant::Flat;
  if (((spec & S_TEXMODE) >> S_TEXMODE_SHIFT) == 2u) return gates ? Variant::TexGate : Variant::Tex;
  return base_variant(spec);
}

// The blend part of a non-RMW key in canonical form (what the colour target state holds): equal tuples blend identically. The alpha
// channel is never blended (One / Zero), so a pass that writes no colour channel has no blend state.
struct BlendTuple {
  uint8_t enabled = 0;                          // colour blending on
  uint8_t op = 0, src = F_ONE, dst = F_ZERO;    // 0 add, 1 subtract, 2 reverse subtract; Fac (before the dual-source factor mapping)
  uint8_t mask = 15;                            // colour write mask
  constexpr bool operator==(const BlendTuple& o) const { return enabled == o.enabled && op == o.op && src == o.src && dst == o.dst && mask == o.mask; }
};
constexpr BlendTuple blend_tuple(uint32_t key) {
  BlendTuple t; t.mask = uint8_t((key >> K_WMASK_SHIFT) & 15u);
  if ((key & K_BLEND) && (t.mask & 7u)) { t.op = uint8_t((key >> K_OP_SHIFT) & 3u); t.src = uint8_t((key >> K_SRC_SHIFT) & 15u); t.dst = uint8_t((key >> K_DST_SHIFT) & 15u); }
  t.enabled = !(t.op == 0 && t.src == F_ONE && t.dst == F_ZERO);
  return t;
}

// What the device can do (GsHw reads it from the WebGPU device).
struct BootCaps {
  bool dynamic_blend = true;   // blend state and write mask are set per draw (Vulkan: VK_EXT_extended_dynamic_state3; GL: always)
  bool dual = true;            // dual-source blending (the single-pass alpha write)
  bool stencil = true;         // the depth targets carry a stencil (stencil DATE): the stencil fill pipeline exists
  uint8_t rowset = 0;          // 2.1: which hot-pass rows: 0 the shared rows (Infinite World, Super DBZ), 1 SLUS21678's own (kGs21Rows), 2 (2.2) the shared + SLES55605's (kGs21OwnRows)
};

// The fixed blend table of a device WITHOUT per-draw blend state. depth / nodepth: bit per Variant built for targets with / without
// a depth attachment (0 = the entry does not exist in that class). Everything else: the RMW program.
struct BlendEntry { BlendTuple t; uint32_t depth, nodepth; };
namespace boot_detail {
constexpr BlendTuple bt_off(uint8_t mask) { BlendTuple t; t.mask = mask; return t; }
constexpr BlendTuple bt(uint8_t op, uint8_t src, uint8_t dst, uint8_t mask) {
  return blend_tuple(K_BLEND | (uint32_t(op) << K_OP_SHIFT) | (uint32_t(src) << K_SRC_SHIFT) | (uint32_t(dst) << K_DST_SHIFT) | (uint32_t(mask) << K_WMASK_SHIFT));
}
constexpr uint32_t kBase = 0x03 /* Generic + NoGate */, kShaded = 0x1F /* + Flat, Tex, TexGate */, kAll = 0x3F /* + Lean */;
}  // namespace boot_detail
// (2.0 2026-11-11: the Lean-on-every-blended-entry change was reverted after the RP5 profile showed Lean used only on the dual entry.)
inline constexpr BlendEntry kMainBlends[] = {
    {boot_detail::bt_off(15), boot_detail::kShaded, boot_detail::kShaded},                           // opaque, colour + alpha
    {boot_detail::bt(0, F_SRCA, F_INV_SRCA, 7), boot_detail::kAll, boot_detail::kAll},              // alpha blend, colour only (the colour pass of a two-pass alpha write; CT24 / alpha-masked targets)
    {boot_detail::bt(0, F_ONE, F_ONE, 15), boot_detail::kShaded, boot_detail::kBase},               // additive (exact form: the shader computes the term)
    {boot_detail::bt(2, F_ONE, F_ONE, 15), boot_detail::kShaded, boot_detail::kBase},               // subtractive (exact form)
    {boot_detail::bt_off(7), boot_detail::kShaded, boot_detail::kBase},                              // opaque, colour only
    {boot_detail::bt_off(8), boot_detail::kShaded, boot_detail::kBase},                              // alpha only (the alpha pass of a two-pass alpha write; folded blends)
    {boot_detail::bt_off(0), boot_detail::kBase, 0},                                                 // depth only (alpha-fail "depth only", folded blends)
    {boot_detail::bt(0, F_CONST, F_INV_CONST, 15), boot_detail::kAll, boot_detail::kBase},          // blend by FIX
    {boot_detail::bt(0, F_ONE, F_ONE, 7), boot_detail::kBase, 0},                                   // additive, colour only
    {boot_detail::bt(2, F_ONE, F_ONE, 7), boot_detail::kBase, 0},                                   // subtractive, colour only
    {boot_detail::bt(0, F_CONST, F_INV_CONST, 7), boot_detail::kBase, 0},                           // blend by FIX, colour only
    // 2.1 2026-11-13 (RG Slide, Mali-G57: no dual-source blending; 42% of a Budokai Tenkaichi 3 fight's draws were drawn twice): alpha blend
    // with the alpha written in ONE pass without the second source. The shader outputs the As factor min(As,128)/128 as its alpha (as the
    // colour pass of the two-pass write does) and the alpha channel is blended Constant / Zero with the constant 128/255: stored alpha =
    // factor * 128/255 = As/255, exact while the stored alpha IS As (no FBA, a 32-bit target, As <= 128: plan_subs one_as, gs_hw.cpp).
    // Only in the set of SLUS21678 on a device without dual-source blending (in_boot_set); no other game ever forms this tuple in the main program.
    {boot_detail::bt(0, F_SRCA, F_INV_SRCA, 15), boot_detail::kShaded, boot_detail::kShaded},       // kOneAsBlend
};
inline constexpr uint8_t kOneAsBlend = 11;
// (HOTPASS: no Lean here. fs_main_ds has no lean path; the Lean pipeline of this entry was the generic shader with the texture bit folded,
// and it drew every "lean" dual-source pass, a third of a heavy fight's pixels on the RP5, for the pass's whole life.)
inline constexpr BlendEntry kDualBlends[] = {
    {boot_detail::bt(0, F_SRCA, F_INV_SRCA, 15), boot_detail::kShaded, boot_detail::kShaded},       // alpha blend with the alpha written, one pass
};
inline constexpr unsigned kMainBlendCount = sizeof(kMainBlends) / sizeof(kMainBlends[0]), kDualBlendCount = sizeof(kDualBlends) / sizeof(kDualBlends[0]);
constexpr int blend_index(Program p, const BlendTuple& t) {
  if (p == Program::Main) { for (unsigned i = 0; i < kMainBlendCount; i++) if (kMainBlends[i].t == t) return int(i); }
  else if (p == Program::Dual) { for (unsigned i = 0; i < kDualBlendCount; i++) if (kDualBlends[i].t == t) return int(i); }
  return -1;
}

// The hot-pass rows on a device. A row is for a device when its class bit says so; the row of a pass = the one with the pass's whole
// shape word, program, depth class and (where the pipeline bakes one) blend entry. -1: the pass has no row.
constexpr bool exact_row_for(unsigned i, const BootCaps& caps) {
  const uint8_t c = kExact[i].classes; if (((c >> (caps.dual ? 0 : 1)) & 1u) == 0u) return false;
  if ((c & kRowDynOnly) && !caps.dynamic_blend) return false;   // 2.2: a desktop-class row
// STUTTER-FP-SKIP-BEGIN yyh-rows
  if (i >= kExactSharedCount) return caps.rowset == 3;   // 2.4: SLPS25499's own rows
  if ((c & kRowUn5Only) && caps.rowset == 3) return true;   // 2.4: rowset 3 = the shared rows + the UN5 rows (its hot shapes overlap) + its own
// STUTTER-FP-SKIP-END yyh-rows
  if (c & kRowUn5Only) return caps.rowset == 2;   // 2.2
  if (caps.rowset == 2) return (c & kRowBt3Only) == 0u || (c & kRowUn5Also) != 0u;   // 2.2: the shared rows + the BT3 rows marked for it
  return caps.rowset == 1 ? (c & kRowNotBt3) == 0u : (c & kRowBt3Only) == 0u;
}
constexpr int exact_row(uint8_t program, uint8_t has_depth, uint8_t blend, uint32_t spec, const BootCaps& caps) {
  const bool any_blend = program == uint8_t(Program::Rmw) || caps.dynamic_blend;   // no blend baked: the first row of the pass stands for all its blend entries
  for (unsigned i = 0; i < kExactCount; i++) {
    const ExactUse& x = kExact[i];
    if (x.spec == (spec & S_ALL) && x.program == program && x.has_depth == has_depth && (any_blend || x.blend == blend) && exact_row_for(i, caps)) return int(i);
  }
  return -1;
}
constexpr bool exact_rows_valid() {
  for (unsigned i = 0; i < kExactCount; i++) {
    const ExactUse& x = kExact[i];
    if ((x.spec & ~S_ALL) != 0u || x.program > 2 || x.has_depth > 1 || (x.classes & 3u) == 0u || x.classes > 127u || (x.classes & 12u) == 12u || ((x.classes & kRowUn5Only) && (x.classes & (12u | kRowUn5Also))) || ((x.classes & kRowUn5Also) && !(x.classes & kRowBt3Only))) return false;   // 2.2: bit 16 kRowUn5Only alone of the game bits; bit 32 kRowUn5Also only on a BT3 row
    if (x.program == uint8_t(Program::Rmw)) { if (x.blend != kRowAnyBlend || (x.spec & S_LEAN)) return false; }
    else {
      const bool dual = x.program == uint8_t(Program::Dual);
      if (x.blend >= (dual ? kDualBlendCount : kMainBlendCount)) return false;
      const uint32_t have = dual ? (x.has_depth ? kDualBlends[x.blend].depth : kDualBlends[x.blend].nodepth) : (x.has_depth ? kMainBlends[x.blend].depth : kMainBlends[x.blend].nodepth);
      if ((have & 3u) != 3u) return false;        // the entry's base pipelines exist in that depth class: rule 1 lets the pass through
      if (dual && (x.classes & 3u) != 1u) return false;   // no dual-source program without dual-source blending
      if ((x.spec & S_LEAN) && (dual || !(x.spec & S_TME) || (x.spec & S_GATES) || !((have >> 5) & 1u))) return false;   // a lean pass: fs_main, textured, no gate, and its entry has the lean pipeline
    }
// STUTTER-FP-SKIP-BEGIN yyh-rows
    if (i >= kExactSharedCount) {   // 2.4: a YYH row may repeat a BT3-only row (rowset 3 never builds those); every row of rowset 3 stays unique
      for (unsigned j = 0; j < i; j++) if ((j >= kExactSharedCount || !(kExact[j].classes & kRowBt3Only)) && kExact[j].spec == x.spec && kExact[j].program == x.program && kExact[j].has_depth == x.has_depth && kExact[j].blend == x.blend && (kExact[j].classes & x.classes & 3u)) return false;
      continue;
    }
// STUTTER-FP-SKIP-END yyh-rows
    for (unsigned j = 0; j < i; j++) if (kExact[j].spec == x.spec && kExact[j].program == x.program && kExact[j].has_depth == x.has_depth && kExact[j].blend == x.blend && (kExact[j].classes & x.classes & 3u)) return false;   // one row per pass and device class (2.2: rows of the same pass for disjoint device classes, e.g. a shared no-dual-class row and a UN5 dual-source-class row, never meet on one device)
  }
  return true;
}
static_assert(exact_rows_valid(), "gscore hot-pass rows (kExact): a row is malformed, names a blend entry its depth class does not have, or is listed twice");

// What a boot pipeline bakes. blend == kDynamicBlend: the blend state is not baked (set per draw).
inline constexpr uint8_t kDynamicBlend = 0xFF;
struct StaticKey {
  uint8_t has_depth = 0, program = 0; uint16_t variant = 0; uint8_t blend = kDynamicBlend;   // The variant index needs 16 bits because six base variants plus the exact rows exceed 255.
  constexpr bool operator==(const StaticKey& o) const { return has_depth == o.has_depth && program == o.program && variant == o.variant && blend == o.blend; }
};
constexpr uint32_t static_key_id(const StaticKey& s) { return uint32_t(s.has_depth) | (uint32_t(s.program) << 1) | (uint32_t(s.variant) << 3) | (uint32_t(s.blend) << 19); }   // 1 + 2 + 16 + 8 bits (2.2: the variant was 8 bits, blend at 11)

// Does the boot set of a device with `caps` hold this pipeline? The single definition of the set: the boot builder enumerates
// every StaticKey for which this is true (for_each_boot_key), and resolve_static() only ever returns such keys.
constexpr bool in_boot_set(const StaticKey& s, const BootCaps& caps) {
  if (s.has_depth > 1 || s.program > 2 || s.variant >= kVariantCount) return false;
  const Program p = Program(s.program);
  if (p == Program::Dual && !caps.dual) return false;
  if (s.variant >= 6) {   // exact variants: a hot-pass row's pipeline, on the devices the row is for
    const unsigned i = s.variant - 6u; const ExactUse& x = kExact[i];
    if (x.program != s.program || x.has_depth != s.has_depth || !exact_row_for(i, caps)) return false;
    // no blend baked (the RMW program; a device with per-draw blend): the rows that differ only in the blend entry are ONE pipeline, the first row's
    if (p == Program::Rmw || caps.dynamic_blend) return s.blend == kDynamicBlend && exact_row(s.program, s.has_depth, kDynamicBlend, x.spec, caps) == int(i);
    return s.blend == x.blend;
  }
  if (p == Program::Rmw) return s.variant == 0 && s.blend == kDynamicBlend;   // one generic pipeline per depth class: blending and masking are in the shader
  if (p == Program::Dual && s.variant == uint8_t(Variant::Lean)) return false;   // fs_main_ds has no lean path (see kDualBlends)
  if (caps.dynamic_blend) return s.blend == kDynamicBlend;                    // every variant, both classes
  if (s.blend == kDynamicBlend) return false;
  if (s.blend >= (p == Program::Main ? kMainBlendCount : kDualBlendCount)) return false;
  if (p == Program::Main && s.blend == kOneAsBlend && !(caps.rowset == 1 && !caps.dual)) return false;   // 2.1: the one-pass As entry (see kMainBlends)
  const BlendEntry& e = p == Program::Main ? kMainBlends[s.blend] : kDualBlends[s.blend];
  return (((s.has_depth ? e.depth : e.nodepth) >> s.variant) & 1u) != 0u;
}
template <class F> constexpr void for_each_boot_key(const BootCaps& caps, F&& f) {
  for (uint8_t depth = 0; depth < 2; depth++) for (uint8_t prog = 0; prog < 3; prog++) for (uint16_t v = 0; v < kVariantCount; v++) {
    const bool baked = !caps.dynamic_blend && prog != uint8_t(Program::Rmw);
    if (v >= 6) {   // 2.2: a hot-pass row's variant holds at most ONE key (in_boot_set: its own blend entry, or kDynamicBlend when nothing is baked);
      // testing only that candidate gives the same keys in the same order and keeps the compile-time counts within the compiler's step limit as rows grow
      const ExactUse& x = kExact[v - 6u];
      if (x.program != prog || x.has_depth != depth) continue;
      const StaticKey s{depth, prog, v, uint8_t(baked ? x.blend : kDynamicBlend)};
      if (in_boot_set(s, caps)) f(s);
      continue;
    }
    const unsigned n = !baked ? 1u : prog == uint8_t(Program::Main) ? kMainBlendCount : kDualBlendCount;
    for (unsigned b = 0; b < n; b++) {
      const StaticKey s{depth, prog, v, uint8_t(baked ? b : kDynamicBlend)};
      if (in_boot_set(s, caps)) f(s);
    }
  }
}
constexpr unsigned boot_draw_pipelines(const BootCaps& caps) { unsigned n = 0; for_each_boot_key(caps, [&](const StaticKey&) { n++; }); return n; }
// Utility pipelines, built at boot as well: present, guest readback and (with a stencil) the stencil fill.
constexpr unsigned boot_utility_pipelines(const BootCaps& caps) { return 2u + (caps.stencil ? 1u : 0u); }
// Shader modules: draw, draw (dual source), present, stencil fill, readback.
constexpr unsigned boot_shader_modules(const BootCaps& caps) { return 3u + (caps.dual ? 1u : 0u) + (caps.stencil ? 1u : 0u); }

// Rule 1: can a sub-pass with this key be drawn without the RMW program on this device? (Its base-variant pipelines exist.)
constexpr bool pass_in_boot_set(uint32_t key, const BootCaps& caps) {
  if (key & K_RMW) return true;
  if ((key & K_DS) && !caps.dual) return false;
  if (caps.dynamic_blend) return true;
  const Program p = (key & K_DS) ? Program::Dual : Program::Main;
  const int b = blend_index(p, blend_tuple(key));
  if (b < 0) return false;
  const StaticKey s{uint8_t((key & K_DEPTH) ? 1 : 0), uint8_t(p), uint8_t(Variant::Generic), uint8_t(b)};
  StaticKey n = s; n.variant = uint8_t(Variant::NoGate);
  return in_boot_set(s, caps) && in_boot_set(n, caps);
}
// Is the lean pipeline of a pass with this key in the set? (The lean path is another arithmetic, so a pass is lean only when its
// lean pipeline exists: part of the lean condition in gs_hw.cpp.)
constexpr bool lean_in_boot_set(uint32_t key, const BootCaps& caps) {
  if (key & (K_RMW | K_DS)) return false;   // HOTPASS: never a dual-source pass (fs_main_ds has no lean path; a lean bit there only cost the pass its folded shader)
  const Program p = Program::Main;
  StaticKey s{uint8_t((key & K_DEPTH) ? 1 : 0), uint8_t(p), uint8_t(Variant::Lean), kDynamicBlend};
  if (!caps.dynamic_blend) { const int b = blend_index(p, blend_tuple(key)); if (b < 0) return false; s.blend = uint8_t(b); }
  return in_boot_set(s, caps);
}
// Rule 2: the boot pipeline of a pass (key, shape word). false = the set has none: never for a pass that pass_in_boot_set() accepted
// and whose S_LEAN bit obeyed lean_in_boot_set().
constexpr bool resolve_static(uint32_t key, uint32_t spec, const BootCaps& caps, StaticKey* out) {
  StaticKey s; s.has_depth = uint8_t((key & K_DEPTH) ? 1 : 0); s.program = uint8_t((key & K_RMW) ? Program::Rmw : (key & K_DS) ? Program::Dual : Program::Main);
  if (key & K_RMW) { const int r = exact_row(s.program, s.has_depth, kDynamicBlend, spec, caps); s.variant = uint16_t(r >= 0 ? 6 + r : 0); s.blend = kDynamicBlend; *out = s; return in_boot_set(s, caps); }
  if (!caps.dynamic_blend) { const int b = blend_index(Program(s.program), blend_tuple(key)); if (b < 0) return false; s.blend = uint8_t(b); }
  if (const int r = exact_row(s.program, s.has_depth, s.blend, spec, caps); r >= 0) { s.variant = uint16_t(6 + r); *out = s; return true; }   // the pass's hot-pass row
  s.variant = uint16_t(variant_of(spec));
  if (!in_boot_set(s, caps)) {
    if (spec & S_LEAN) return false;
    s.variant = uint16_t(base_variant(spec));
    if (!in_boot_set(s, caps)) return false;
  }
  *out = s; return true;
}

// The sub-passes of a draw (alpha-test split by AFAIL; the alpha write of an As-factor blend: one dual-source pass, or a colour pass
// + an alpha-only pass). The ONE place they are decided: gs_hw.cpp draws them, and checks them against the set first (rule 1).
struct Sub { uint32_t pass_sel; uint32_t wmask; bool zwrite; bool alpha_only; bool blend; bool ds = false; };
struct SubIn {
  bool rmw = false, blend = false, uses_as = false, has_dual = false;
  bool one_as = false;                    // 2.1: the one-pass As write without dual source is exact for this draw (kOneAsBlend)
  bool zwrite = false;                    // TEST.ZTE and not ZMSK
  uint32_t wmask = 15;                    // after FBMSK / target format / folded blends
  bool ate = false; uint32_t atst = 1, afail = 0;
};
struct SubPlan { Sub s[4] = {}; unsigned n = 0, dual = 0, two_pass = 0, one_as = 0; bool split = false; };
constexpr SubPlan plan_subs(const SubIn& in) {
  SubPlan p;
  auto add = [&](uint32_t sel, uint32_t wm, bool zw) {
    if (!in.rmw && in.blend && in.uses_as && (wm & 8u) && in.has_dual) { p.s[p.n++] = Sub{sel, wm, zw, false, true, true}; p.dual++; }   // one pass
    else if (!in.rmw && in.blend && in.uses_as && wm == 15u && in.one_as) { p.s[p.n++] = Sub{sel, wm, zw, false, true}; p.one_as++; }   // 2.1: one pass (kOneAsBlend)
    else if (!in.rmw && in.blend && in.uses_as && (wm & 8u)) { p.s[p.n++] = Sub{sel, wm & 7u, zw, false, true}; p.s[p.n++] = Sub{sel, 8u, false, true, false}; p.two_pass++; }
    else p.s[p.n++] = Sub{sel, wm, zw, false, in.blend && !in.rmw};
  };
  if (!in.ate || in.atst == 1) add(2, in.wmask, in.zwrite);
  else {
    if (in.atst != 0) add(0, in.wmask, in.zwrite);
    if (in.atst != 1 && in.afail != 0) {
      p.split = true;
      if (in.afail == 1) add(1, in.wmask, false);
      else if (in.afail == 2) add(1, 0u, in.zwrite);
      else add(1, in.wmask & 7u, false);
    }
  }
  return p;
}
// The static + blend part of a sub-pass's key (depth and stencil state are per draw on every device).
constexpr uint32_t sub_key(const Sub& sb, bool rmw, bool depth, uint32_t sf, uint32_t df, uint32_t op) {
  uint32_t key = (rmw ? K_RMW : 0u) | (depth ? K_DEPTH : 0u) | (sb.wmask << K_WMASK_SHIFT);
  if (sb.blend) key |= K_BLEND | (sf << K_SRC_SHIFT) | (df << K_DST_SHIFT) | (op << K_OP_SHIFT);
  if (sb.ds) key |= K_DS;
  return key;
}
// Rule 1 for a whole draw: every sub-pass that draws anything has its base pipelines.
constexpr bool subs_in_boot_set(const SubPlan& p, bool depth, uint32_t sf, uint32_t df, uint32_t op, const BootCaps& caps) {
  for (unsigned i = 0; i < p.n; i++) {
    if (!p.s[i].wmask && !p.s[i].zwrite) continue;
    if (!pass_in_boot_set(sub_key(p.s[i], false, depth, sf, df, op), caps)) return false;
  }
  return true;
}

// Counts of the reference device class (per-draw blend, dual source, stencil): what gs_precompile.hpp declares.
inline constexpr BootCaps kReferenceCaps{true, true, true};
static_assert(boot_draw_pipelines(kReferenceCaps) == 90, "gscore boot set: reference class draw pipelines (24 by rule + the hot-pass rows of dual-source devices, one per shape / program / depth class)");
static_assert(boot_draw_pipelines(BootCaps{false, true, true}) + boot_utility_pipelines(BootCaps{false, true, true}) <= 150, "gscore boot set: the fixed blend table must stay within the plan's cap");
// 2.1: SLUS21678's set (its rows, + its two native effect pipelines: outline, depth tone) within the same cap on every class
static_assert(boot_draw_pipelines(BootCaps{false, true, true, 1}) + boot_utility_pipelines(BootCaps{false, true, true, 1}) + 3u <= 250, "gscore boot set: SLUS21678's fixed blend set must stay within the plan's cap");   // Include all profiled blend rows with and without replacement textures.
static_assert(boot_draw_pipelines(BootCaps{false, false, true, 1}) + boot_utility_pipelines(BootCaps{false, false, true, 1}) + 3u <= 250, "gscore boot set: SLUS21678's fixed blend set (no dual source) must stay within the plan's cap");   // The fixed blend budget also applies to devices without a second blend source.
static_assert(boot_draw_pipelines(BootCaps{true, true, true, 1}) + boot_utility_pipelines(BootCaps{true, true, true, 1}) + 3u <= 150, "gscore boot set: SLUS21678's reference set must stay within the plan's cap");
static_assert(variant_fits(Variant::Generic, 0u) && variant_fits(Variant::Generic, S_GATES | S_TME) && !variant_fits(Variant::NoGate, S_AGATE) && !variant_fits(Variant::Flat, S_TME) &&
              variant_fits(Variant::Tex, S_TME | (2u << S_TEXMODE_SHIFT)) && !variant_fits(Variant::Tex, S_TME | (3u << S_TEXMODE_SHIFT)) && !variant_fits(Variant::Generic, S_LEAN | S_TME),
              "gscore shader variants");

}  // namespace nimbus::gscore
