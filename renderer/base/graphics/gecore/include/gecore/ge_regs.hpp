// Copyright (c) 2026 The Nimbus Project. All rights reserved.
#pragma once
// GE register file interpretation (lane GECORE, ADR-2 decision 3). Pure C++: no GPU types, unit-testable without a device.
// Reads NimbusGeState::reg[] (last command word per opcode) and turns it into the pipeline key and the per-draw uniform
// block the WebGPU path consumes. Bit layouts come from pspsdk pspgu.h (BSD) and YAPSPD chapter 11; the semantics that are
// convention or unverified are listed in NOTES-GECORE.md ("Unverified semantics").
#include <cstddef>
#include <cstdint>
#include <vector>
#include "portable_frame.h"

namespace nimbus::gecore {

// GE opcodes used by the renderer (names from the decoder's opcode table, ge_ops.c).
enum GeOp : unsigned {
  OP_VTYPE = 0x12, OP_LTE = 0x17, OP_LTE0 = 0x18, OP_CPE = 0x1C, OP_BCE = 0x1D, OP_TME = 0x1E, OP_FGE = 0x1F, OP_DTE = 0x20,
  OP_ABE = 0x21, OP_ATE = 0x22, OP_ZTE = 0x23, OP_STE = 0x24, OP_AAE = 0x25, OP_CTE = 0x27, OP_LOE = 0x28,
  OP_XSCALE = 0x42, OP_YSCALE = 0x43, OP_ZSCALE = 0x44, OP_XPOS = 0x45, OP_YPOS = 0x46, OP_ZPOS = 0x47,
  OP_USCALE = 0x48, OP_VSCALE = 0x49, OP_UOFFSET = 0x4A, OP_VOFFSET = 0x4B, OP_OFFSETX = 0x4C, OP_OFFSETY = 0x4D,
  OP_SHADE = 0x50, OP_RNORM = 0x51, OP_CMAT = 0x53, OP_EMC = 0x54, OP_AMC = 0x55, OP_DMC = 0x56, OP_SMC = 0x57, OP_AMA = 0x58,
  OP_SPOW = 0x5B, OP_ALC = 0x5C, OP_ALA = 0x5D, OP_LMODE = 0x5E, OP_LT0 = 0x5F, OP_LXP0 = 0x63, OP_LXD0 = 0x6F, OP_LCA0 = 0x7B,
  OP_LKS0 = 0x87, OP_LKO0 = 0x8B, OP_ALC0 = 0x8F, OP_FFACE = 0x9B,
  OP_TMAP = 0xC0, OP_TEMM = 0xC1, OP_TMODE = 0xC2, OP_TPSM = 0xC3, OP_TFLT = 0xC6, OP_TWRAP = 0xC7, OP_TBIAS = 0xC8,
  OP_TFUNC = 0xC9, OP_TEC = 0xCA, OP_FFAR = 0xCD, OP_FDIST = 0xCE, OP_FCOL = 0xCF, OP_PSM = 0xD2, OP_CLEAR = 0xD3,
  OP_SCISSOR1 = 0xD4, OP_SCISSOR2 = 0xD5, OP_NEARZ = 0xD6, OP_FARZ = 0xD7, OP_CTST = 0xD8, OP_CREF = 0xD9, OP_CMSK = 0xDA,
  OP_ATST = 0xDB, OP_STST = 0xDC, OP_SOP = 0xDD, OP_ZTST = 0xDE, OP_ALPHA = 0xDF, OP_SFIX = 0xE0, OP_DFIX = 0xE1,
  OP_LOP = 0xE6, OP_ZMSK = 0xE7, OP_PMSKC = 0xE8, OP_PMSKA = 0xE9, OP_REGION1 = 0x15, OP_REGION2 = 0x16,
  OP_DTH0 = 0xE2, OP_DTH1 = 0xE3, OP_DTH2 = 0xE4, OP_DTH3 = 0xE5, OP_TSLOPE = 0xD0, OP_PCE = 0x26,
  OP_PSUB = 0x36, OP_PPRIM = 0x37, OP_PFACE = 0x38
};

inline uint32_t ge_arg(const NimbusGeState& s, unsigned op) { return s.reg[op & 0xFF] & 0xFFFFFFu; }
float ge_float24(uint32_t arg24);                       // GE float: binary32 with the low 8 mantissa bits dropped
inline float ge_f(const NimbusGeState& s, unsigned op) { return ge_float24(ge_arg(s, op)); }
float ge_bits_float(uint32_t bits);                     // NimbusGeState matrices: binary32 bit patterns

// Canonical vertex the CPU-side fetch produces for every VTYPE (all formats, morph blended, index resolved). 68 bytes.
struct GeVertex {
  float pos[3];        // through: raw pixels / raw u16 z; else model space
  float uv[2];         // through: texels; else normalised per format scale (u8 /128, u16 /32768, float raw)
  uint32_t color;      // ABGR8888 (R in the low byte); material ambient when the vertex has none (flag in uniforms)
  float nrm[3];
  float w[8];          // skinning weights (0 when absent); through: the marks of mark_piece_edges() (0 when there are none)
};
static_assert(sizeof(GeVertex) == 68, "GeVertex layout");

enum class Topology : uint8_t { Triangles = 0, Lines = 1, Points = 2 };

// Pipeline state (everything WebGPU fixes at pipeline creation). Packed; hashed by value.
struct PipelineKey {
  uint8_t topology = 0;        // Topology
  uint8_t cull = 0;            // 0 none, 1 cull clockwise (fb space), 2 cull counter-clockwise
  uint8_t blend = 0;           // 1 = blending enabled
  uint8_t blend_op = 0;        // WebGPU op: 0 add, 1 subtract, 2 reverse subtract, 3 min, 4 max
  uint8_t src = 0, dst = 0;    // WebGPU factor indices (BlendFactorIndex)
  uint8_t write_mask = 15;     // WebGPU ColorWriteMask bits (R1 G2 B4 A8)
  uint8_t depth_test = 0;      // compare (CompareIndex) when depth testing, 0 = always
  uint8_t depth_write = 0;
  uint8_t stencil = 0;         // 1 stencil test/ops active
  uint8_t stencil_func = 0;    // CompareIndex
  uint8_t sfail = 0, zfail = 0, zpass = 0;   // StencilOpIndex
  uint8_t stencil_read = 0xFF, stencil_write = 0xFF;
  uint8_t has_depth = 0;       // target carries a depth/stencil attachment
  uint8_t alpha_op = 0;        // AlphaMode: what the colour target's alpha (= the PSP stencil bits) receives
  uint8_t rmw = 0;             // 1 = read-modify-write pipeline (fs_rmw, blending/logic/masks in the shader, no fixed blend)
  uint8_t dual = 0;            // 2.0 GS P6: 1 = one dual-source pass writes the colour (blended by src1 alpha) AND the stencil-op alpha (no alpha pass)
  bool operator==(const PipelineKey& o) const;
};
static_assert(sizeof(PipelineKey) == 20, "PipelineKey packing");
uint64_t pipeline_key_hash(const PipelineKey&);

// WebGPU enum mirrors (indices so this header stays GPU-free; ge_renderer.cpp maps them).
enum BlendFactorIndex : uint8_t { BF_ZERO, BF_ONE, BF_SRC, BF_ONE_MINUS_SRC, BF_SRC_ALPHA, BF_ONE_MINUS_SRC_ALPHA, BF_DST, BF_ONE_MINUS_DST,
  BF_DST_ALPHA, BF_ONE_MINUS_DST_ALPHA, BF_CONSTANT, BF_ONE_MINUS_CONSTANT };
enum CompareIndex : uint8_t { CMP_NEVER, CMP_ALWAYS, CMP_EQUAL, CMP_NOT_EQUAL, CMP_LESS, CMP_LESS_EQUAL, CMP_GREATER, CMP_GREATER_EQUAL };
enum StencilOpIndex : uint8_t { SO_KEEP, SO_ZERO, SO_REPLACE, SO_INVERT, SO_INCR, SO_DECR };
// Alpha channel of the colour target. On the PSP the alpha bits ARE the stencil bits: a draw with the stencil test on writes the
// stencil-op result there (zpass op; fragments that fail a test write no colour), a draw with it off writes the fragment alpha.
// The separate WebGPU stencil buffer is kept for the stencil TEST; NOTES-GECORE.md "Stencil = alpha".
enum AlphaMode : uint8_t { AM_SRC = 0, AM_KEEP, AM_ZERO, AM_SET /* shader outputs a constant (ref / increment step) */, AM_INVERT, AM_INCR, AM_DECR,
  AM_HALF /* shader alpha is min(2a,1) (doubled destination factor): stored alpha = 0.5 * that via the blend constant; exact for a <= 128/255 */ };

// Shader flags (GeUniforms::flags[0]).
enum : uint32_t {
  F_THROUGH = 1u << 0, F_HAS_COLOR = 1u << 1, F_HAS_NORMAL = 1u << 2, F_TEXTURED = 1u << 3, F_LIGHTING = 1u << 4, F_FOG = 1u << 5,
  F_ALPHA_TEST = 1u << 6, F_COLOR_TEST = 1u << 7, F_TFUNC_RGBA = 1u << 8, F_COLOR_DOUBLE = 1u << 9, F_SEP_SPECULAR = 1u << 10,
  F_RTT = 1u << 11, F_CLEAR = 1u << 12, F_OUT_ZERO = 1u << 13, F_OUT_ONE = 1u << 14, F_OUT_INVERT = 1u << 15,
  F_PREMUL_SFIX = 1u << 16, F_TMAP_PROJ = 1u << 17, F_TMAP_ENV = 1u << 18, F_FLAT = 1u << 19, F_SKIN = 1u << 20,
  F_DEPTH_RANGE = 1u << 21, F_PREMUL_2A = 1u << 22 /* rgb *= 2a */, F_PREMUL_1MA = 1u << 23 /* rgb *= 1-a */,
  F_OUT_ALPHA_2A = 1u << 24 /* output alpha = min(2a,1) (doubled destination factor) */, F_UV_ROUND = 1u << 25,
  F_ALPHA_SET = 1u << 26 /* output alpha = extra.z (stencil ref / step) */, F_QUANT = 1u << 27 /* quantise the output to rmw2.y's 16-bit format */,
  F_DITHER = 1u << 28 /* add the DTH matrix before quantising */, F_LOD_BIAS = 1u << 29 /* TBIAS auto: bias extra.x */, F_LOD_CONST = 1u << 30 /* TBIAS const: lod extra.x */, F_PREMUL_A = 1u << 31 /* rgb *= a */
};
// RMW word 0 (GeUniforms::rmw[0]) bits. RMW_KEEP_SHIFT: 4 bits, one per colour channel (R G B A) the draw must leave as it is
// (the complement of the key's write mask). The RMW program writes every channel and puts the destination value back for these,
// so its pipeline has no write-mask state (AOT precompile: one RMW pipeline per static class).
enum : uint32_t { RMW_BLEND = 1u << 16, RMW_LOGIC = 1u << 17, RMW_KEEP_SHIFT = 20 };

// General and specialized startup pipeline counts.
// No pipeline is created after boot. A draw's PipelineKey is split into
//   - what a boot pipeline BAKES (StaticKey): topology class, depth attachment, program (fs_main / dual source / fs_rmw), shader
//     variant and, only on a device WITHOUT per-draw blend state, the blend state (an entry of a fixed table);
//   - everything else, set per draw on the render pass: cull, depth, stencil, and blend + write mask where the device can.
// Every draw resolves to a boot pipeline BY RULE: interpret_draw() sends a draw whose blend state is not in the fixed table to the
// read-modify-write program (all blending in the shader), and resolve_static() maps the key to its boot pipeline. Nothing here
// depends on which games or scenes were ever played; the table only decides which states take the faster fixed-function path.
enum class Program : uint8_t { Main = 0, Dual = 1, Rmw = 2 };
// Shader variants: the uber shader with the texture flag and texture function folded in (override FMASK / FVAL / TFN). Fixed list;
// a draw uses the most specific one that matches (variant_of), the generic one otherwise. F_CLEAR is never folded (see ge_renderer.cpp).
enum class Variant : uint8_t { Generic = 0, Untextured = 1, Modulate = 2, Replace = 3, Add = 4 };
inline constexpr unsigned kVariantCount = 5;
struct VariantDef { uint32_t fmask, fval, tfn; };
constexpr VariantDef variant_def(Variant v) {
  switch (v) {
    case Variant::Untextured: return {F_TEXTURED, 0u, 8u};
    case Variant::Modulate: return {F_TEXTURED, F_TEXTURED, 0u};
    case Variant::Replace: return {F_TEXTURED, F_TEXTURED, 3u};
    case Variant::Add: return {F_TEXTURED, F_TEXTURED, 4u};
    default: return {0u, 0u, 8u};
  }
}
constexpr Variant variant_of(uint32_t flags, uint32_t tfunc) {
  if (!(flags & F_TEXTURED)) return Variant::Untextured;   // clear-mode draws too (never textured)
  switch (tfunc & 7u) { case 0: return Variant::Modulate; case 3: return Variant::Replace; case 4: return Variant::Add; default: return Variant::Generic; }
}

// The blend part of a non-RMW key in canonical form (what the colour target state holds): equal tuples blend identically.
struct BlendTuple {
  uint8_t enabled = 0;                            // blending on (a colour or alpha component other than "replace")
  uint8_t op = 0, src = BF_ONE, dst = BF_ZERO;    // colour: WebGPU op index, BlendFactorIndex (before the dual-source factor mapping)
  uint8_t alpha = AM_SRC;                         // AlphaMode of the alpha component (AM_SET is stored as AM_SRC: both replace)
  uint8_t mask = 15;                              // colour write mask
  constexpr bool operator==(const BlendTuple& o) const { return enabled == o.enabled && op == o.op && src == o.src && dst == o.dst && alpha == o.alpha && mask == o.mask; }
};
constexpr BlendTuple blend_tuple(const PipelineKey& k) {
  BlendTuple t; t.mask = k.write_mask;
  if (k.blend && (k.write_mask & 7)) { t.op = k.blend_op; t.src = k.src; t.dst = k.dst; }
  if (k.write_mask & 8) t.alpha = k.alpha_op == AM_SET ? uint8_t(AM_SRC) : k.alpha_op;
  t.enabled = !(t.op == 0 && t.src == BF_ONE && t.dst == BF_ZERO && t.alpha == AM_SRC);
  return t;
}

// What the device can do (GeRenderer reads it from the WebGPU device).
struct BootCaps {
  bool dynamic_blend = true;   // blend state and write mask are set per draw (Vulkan: VK_EXT_extended_dynamic_state3; GL: always)
  bool dual = false;           // dual-source blending
};

// The fixed blend table of a device WITHOUT per-draw blend state. `variants`: bit per Variant built for the triangle + depth class
// (bit 0, the generic variant, always). The first kUniversalBlends entries of the Main table are built for the line and point classes
// too (generic variant), the first kNoDepthBlends for targets without a depth attachment. Everything else: the RMW program.
struct BlendEntry { BlendTuple t; uint8_t variants; };
namespace boot_detail {
constexpr BlendTuple bt_off(uint8_t mask) { BlendTuple t; t.mask = mask; return t; }
constexpr BlendTuple bt(uint8_t op, uint8_t src, uint8_t dst, uint8_t alpha, uint8_t mask) {
  PipelineKey k; k.blend = 1; k.blend_op = op; k.src = src; k.dst = dst; k.alpha_op = alpha; k.write_mask = mask; return blend_tuple(k);
}
constexpr uint8_t kAll = 0x1F, kGen = 1, kUnt = 2, kMod = 4, kRep = 8, kAdd = 16;
}  // namespace boot_detail
inline constexpr unsigned kUniversalBlends = 7, kNoDepthBlends = 6;   // the first six hold every clear mask (15, 7, 8, 0): a clear always has a pipeline
inline constexpr BlendEntry kMainBlends[] = {
    // universal (every class; all five variants on the triangle + depth class)
    {boot_detail::bt_off(15), boot_detail::kAll},                                                        // opaque, colour + alpha
    {boot_detail::bt(0, BF_SRC_ALPHA, BF_ONE_MINUS_SRC_ALPHA, AM_SRC, 7), boot_detail::kAll},           // alpha blend
    {boot_detail::bt_off(7), boot_detail::kAll},                                                         // opaque, colour only (stencil bits kept)
    {boot_detail::bt(0, BF_SRC_ALPHA, BF_ONE, AM_SRC, 7), boot_detail::kAll},                           // additive by alpha
    {boot_detail::bt_off(8), boot_detail::kAll},                                                         // alpha (= stencil bits) only
    {boot_detail::bt_off(0), boot_detail::kAll},                                                         // depth / stencil only
    {boot_detail::bt(0, BF_ONE, BF_ONE, AM_SRC, 7), boot_detail::kAll},                                 // additive
    // triangle + depth class only
    {boot_detail::bt(0, BF_ZERO, BF_SRC_ALPHA, AM_SRC, 7), boot_detail::kGen | boot_detail::kUnt},      // darken by alpha
    {boot_detail::bt(2, BF_ONE, BF_ONE, AM_SRC, 7), boot_detail::kGen | boot_detail::kUnt | boot_detail::kMod},          // subtractive
    {boot_detail::bt(0, BF_ONE, BF_CONSTANT, AM_SRC, 7), boot_detail::kGen | boot_detail::kMod},
    {boot_detail::bt(0, BF_DST, BF_ONE, AM_SRC, 7), boot_detail::kGen | boot_detail::kMod},
    {boot_detail::bt(0, BF_SRC_ALPHA, BF_ZERO, AM_SRC, 7), boot_detail::kGen | boot_detail::kMod},
    {boot_detail::bt(2, BF_SRC_ALPHA, BF_ONE, AM_SRC, 7), boot_detail::kGen | boot_detail::kMod},       // subtractive by alpha
    {boot_detail::bt(0, BF_ONE, BF_ONE_MINUS_SRC_ALPHA, AM_SRC, 7), boot_detail::kAll},                 // premultiplied alpha
    {boot_detail::bt(0, BF_DST, BF_ZERO, AM_SRC, 7), boot_detail::kGen | boot_detail::kMod | boot_detail::kRep},         // multiply
    {boot_detail::bt(0, BF_ONE, BF_ZERO, AM_INVERT, 8), boot_detail::kGen | boot_detail::kUnt},         // stencil-op alpha passes
    {boot_detail::bt(0, BF_ONE, BF_ZERO, AM_INCR, 8), boot_detail::kGen | boot_detail::kUnt | boot_detail::kRep},
    {boot_detail::bt(0, BF_ONE, BF_ZERO, AM_DECR, 8), boot_detail::kGen | boot_detail::kUnt},
    {boot_detail::bt(0, BF_ONE, BF_ONE, AM_SRC, 15), boot_detail::kGen | boot_detail::kAdd},            // additive + stencil value
};
inline constexpr BlendEntry kDualBlends[] = {
    {boot_detail::bt(0, BF_SRC_ALPHA, BF_ONE_MINUS_SRC_ALPHA, AM_SRC, 15), boot_detail::kAll},          // alpha blend + stencil value (SET)
    {boot_detail::bt(0, BF_SRC_ALPHA, BF_ONE_MINUS_SRC_ALPHA, AM_INVERT, 15), boot_detail::kGen | boot_detail::kUnt | boot_detail::kMod},
    {boot_detail::bt(0, BF_SRC_ALPHA, BF_ONE, AM_SRC, 15), boot_detail::kGen | boot_detail::kMod},
    {boot_detail::bt(0, BF_SRC_ALPHA, BF_ONE_MINUS_SRC_ALPHA, AM_INCR, 15), boot_detail::kGen | boot_detail::kMod},
    {boot_detail::bt(0, BF_SRC_ALPHA, BF_ONE_MINUS_SRC_ALPHA, AM_DECR, 15), boot_detail::kGen | boot_detail::kMod},
    {boot_detail::bt(0, BF_ONE, BF_ZERO, AM_INCR, 8), boot_detail::kGen | boot_detail::kRep},           // (points) stencil increment only
    {boot_detail::bt_off(8), boot_detail::kGen | boot_detail::kUnt},
};
inline constexpr unsigned kMainBlendCount = sizeof(kMainBlends) / sizeof(kMainBlends[0]), kDualBlendCount = sizeof(kDualBlends) / sizeof(kDualBlends[0]);
constexpr int blend_index(Program p, const BlendTuple& t) {
  if (p == Program::Main) { for (unsigned i = 0; i < kMainBlendCount; i++) if (kMainBlends[i].t == t) return int(i); }
  else if (p == Program::Dual) { for (unsigned i = 0; i < kDualBlendCount; i++) if (kDualBlends[i].t == t) return int(i); }
  return -1;
}

// What a boot pipeline bakes. blend == kDynamicBlend: the blend state is not baked (set per draw).
inline constexpr uint8_t kDynamicBlend = 0xFF;
struct StaticKey {
  uint8_t topology = 0, has_depth = 0, program = 0, variant = 0, blend = kDynamicBlend;   // variant: 0..4 the five shader variants, 5.. a fast row (kRows)
  constexpr bool operator==(const StaticKey& o) const { return topology == o.topology && has_depth == o.has_depth && program == o.program && variant == o.variant && blend == o.blend; }
};
// 2.2 (ROWS-37): the variant takes 8 bits (the five variants + the fast rows), the blend entry moved from bit 8 to bit 13
constexpr uint32_t static_key_id(const StaticKey& s) { return uint32_t(s.topology) | (uint32_t(s.has_depth) << 2) | (uint32_t(s.program) << 3) | (uint32_t(s.variant) << 5) | (uint32_t(s.blend) << 13); }

// ---- fast rows (2.2 GS ROWS-37: the PS2 fast-row mechanism ported into the PSP path) -------------------
// The PS2 core's hot-pass rows (graphics/gscore/include/gscore/gs_boot.hpp kExact), made the PSP way. A draw's SHAPE is its flag word without
// F_CLEAR and its texture function (row_tfn: 8 for an untextured or clear draw), exactly what 1.9 folded into every draw's pipeline
// (RENDER-PERF, round 2; F_CLEAR stays dynamic: folding it moved 52 sub-pixels of one PSP pixel
// on Adreno 650). 2.0's boot set kept only the five variants above (F_TEXTURED + TFN folded), so every draw evaluated the other flag bits per
// pixel in the uber shader. A ROW is one shape of one static class folded COMPLETELY (override FMASK = kRowFoldMask, FVAL = the shape, TFN),
// built at boot as ONE pipeline; a draw takes it only when its whole shape, topology, depth class, program and (where the pipeline bakes one)
// blend entry are the row's, and only when the five-variant rule already gives the draw a pipeline (so a row never changes which program or
// how many passes a draw has: ge_regs.cpp plan_draw / interpret_draw decide with the rule alone). A shape that is not listed draws with its
// variant as before: no pipeline is ever created after boot. The rows are the shapes of real fights and races of the four PSP games per
// device class, with and without HD packs. GECORE_DBG_ROWS reports the observed draw states.
// classes: 1 devices with dual-source blending, 2 devices without, 3 both. blend: the row's entry in its program's fixed table (devices
// without per-draw blend state); kRowAnyBlend for the RMW program (it bakes no blend) and for a row of devices WITH per-draw blend only (a
// fs_main / dual-source shape whose blend state no table entry holds: such a draw is a read-modify-write draw on a table device).
inline constexpr uint32_t kRowFoldMask = ~uint32_t(F_CLEAR);
constexpr uint8_t row_tfn(uint32_t flags, uint32_t tfunc) { return (!(flags & F_TEXTURED) || (flags & F_CLEAR)) ? uint8_t(8) : uint8_t(tfunc & 7u); }
struct RowUse { uint32_t flags; uint8_t tfn, topology, has_depth, program, blend, classes; };
inline constexpr uint8_t kRowAnyBlend = 0xFF;
inline constexpr RowUse kRows[] = {
    {0x0400077au, 0, 0, 1, 0, 0, 3},   // main | UCES00422 29.3%
    {0x00000149u, 0, 0, 1, 0, 1, 3},   // main | UCES00422 12.4%
    {0x2000057cu, 0, 0, 1, 0, 1, 3},   // main | UCES00422 12.3%
    {0x2042086cu, 0, 0, 1, 0, 6, 3},   // main | UCES00422 11.5%
    {0x0140034au, 0, 0, 1, 0, 13, 3},   // main | ULUS10537 106.3%
    {0x20000d7cu, 0, 0, 1, 0, 1, 3},   // main | UCES00422 8.2%
    {0x0000077au, 0, 0, 1, 0, 1, 3},   // main | UCES00422 8.2%
    {0x00000108u, 0, 0, 1, 0, 2, 3},   // main | ULUS10081 73.9%, ULUS10234 80.4%
    {0x0000077au, 0, 0, 1, 1, 0, 1},   // dual | UCES00422 8.1%
    {0x0400077au, 0, 0, 1, 0, 4, 2},   // main | UCES00422 8.1%
    {0x0000014bu, 0, 0, 1, 0, 1, 3},   // main | UCES00422 5.6%, ULUS10537 26.9%
    {0x0000077au, 0, 0, 1, 0, 2, 3},   // main | UCES00422 7.5%
    {0x00080000u, 8, 0, 1, 0, 2, 3},   // main | ULUS10081 66.7%, ULUS10234 68.5%
    {0x0000075au, 0, 0, 1, 0, 2, 3},   // main | UCES00422 7.0%
    {0x0000055cu, 0, 0, 1, 0, 1, 3},   // main | UCES00422 6.7%
    {0x0000094bu, 0, 0, 1, 0, 1, 3},   // main | UCES00422 3.8%, ULUS10537 2.4%
    {0x00000060u, 8, 0, 1, 1, 1, 1},   // dual | UCES00422 3.7%
    {0x00000060u, 8, 0, 1, 0, 1, 2},   // main | UCES00422 3.7%
    {0x04000060u, 8, 0, 1, 0, 15, 2},   // main | UCES00422 3.7%
    {0x20000168u, 0, 0, 1, 0, 1, 3},   // main | UCES00422 3.4%
    {0x2000077au, 0, 0, 1, 0, 1, 3},   // main | UCES00422 3.2%
    {0x2000077au, 0, 0, 1, 1, 0, 1},   // dual | UCES00422 3.0%
    {0x2400077au, 0, 0, 1, 0, 4, 2},   // main | UCES00422 3.0%
    {0x0000075au, 0, 0, 1, 0, 1, 3},   // main | UCES00422 2.9%
    {0x20000968u, 0, 0, 1, 0, 1, 3},   // main | UCES00422 2.9%
    {0x0042004cu, 0, 0, 1, 0, 6, 3},   // main | UCES00422 2.8%
    {0x08100000u, 8, 0, 1, 2, kRowAnyBlend, 3},   // rmw | ULUS10537 29.2%
    {0x2400077au, 0, 0, 1, 0, 0, 3},   // main | UCES00422 2.5%
    {0x0000057cu, 0, 0, 1, 0, 1, 3},   // main | UCES00422 2.4%
    {0x0042086cu, 0, 0, 1, 0, 6, 3},   // main | UCES00422 2.4%
    {0x0140030au, 0, 0, 1, 0, 13, 3},   // main | ULUS10537 26.5%
    {0x00000d5cu, 0, 0, 1, 0, 1, 3},   // main | UCES00422 2.2%
    {0x0000075au, 0, 0, 1, 0, 10, 3},   // main | UCES00422 2.1%
    {0x00000d7cu, 0, 0, 1, 0, 1, 3},   // main | UCES00422 1.7%
    {0x04100108u, 4, 0, 1, 0, 0, 3},   // main | ULUS10537 15.8%
    {0x00000128u, 0, 0, 1, 0, 2, 3},   // main | ULUS10081 10.2%, ULUS10234 7.2%
    {0x00080020u, 8, 0, 1, 0, 2, 3},   // main | ULUS10081 10.2%, ULUS10234 7.2%
    {0x00000f7au, 0, 0, 1, 1, 0, 1},   // dual | UCES00422 0.8%
    {0x00000f7au, 0, 0, 1, 0, 1, 2},   // main | UCES00422 0.8%
    {0x04000f7au, 0, 0, 1, 0, 4, 2},   // main | UCES00422 0.8%
    {0x00000949u, 0, 0, 1, 0, 1, 3},   // main | UCES00422 0.8%
    {0x0000010au, 0, 0, 1, 0, 2, 3},   // main | ULUS10081 6.4%, ULUS10234 7.9%
    {0x00000003u, 8, 0, 1, 0, 1, 3},   // main | ULUS10081 6.3%, ULUS10234 5.7%
    {0x00000168u, 0, 0, 1, 0, 1, 3},   // main | UCES00422 0.6%
    {0x00000968u, 0, 0, 1, 0, 1, 3},   // main | UCES00422 0.6%
    {0x20000909u, 0, 0, 1, 0, 2, 3},   // main | UCES00422 0.5%
    {0x0000010au, 0, 0, 1, 0, 1, 3},   // main | ULUS10081 4.6%, ULUS10234 4.3%
    {0x00000041u, 8, 0, 1, 0, 1, 3},   // main | UCES00422 0.5%
    {0x20400168u, 0, 0, 1, 0, 6, 3},   // main | UCES00422 0.5%
    {0x20000168u, 0, 0, 1, 0, 3, 3},   // main | UCES00422 0.4%
    {0x00080109u, 0, 0, 1, 0, 1, 3},   // main | ULUS10081 2.9%, ULUS10234 4.2%
    {0x40000108u, 0, 0, 1, 0, 2, 3},   // main | ULUS10081 5.0%
    {0x20400968u, 0, 0, 1, 0, 6, 3},   // main | UCES00422 0.3%
    {0x20010909u, 0, 0, 1, 0, 9, 3},   // main | UCES00422 0.3%
    {0x0000014au, 0, 0, 1, 0, 2, 3},   // main | ULUS10081 3.0%, ULUS10234 2.3%
    {0x2000077eu, 0, 0, 1, 0, 2, 3},   // main | UCES00422 0.3%
    {0x2000077eu, 0, 0, 1, 0, 1, 3},   // main | UCES00422 0.2%
    {0x00080909u, 0, 0, 1, 0, 1, 3},   // main | ULUS10081 2.0%, ULUS10234 2.6%
    {0x00000001u, 8, 0, 1, 0, 5, 3},   // main | UCES00422 0.2%
    {0x00000001u, 8, 0, 1, 0, 0, 3},   // main | UCES00422 0.2%
    {0x00000109u, 0, 0, 1, 0, 1, 3},   // main | ULUS10081 1.9%, ULUS10234 1.9%
    {0x00000043u, 8, 0, 1, 0, 1, 3},   // main | UCES00422 0.0%, ULUS10537 2.1%
    {0x00000909u, 0, 0, 1, 0, 2, 3},   // main | UCES00422 0.2%
    {0x00000909u, 0, 0, 1, 0, 1, 3},   // main | ULUS10081 1.8%, ULUS10234 1.6%
    {0x20000968u, 0, 0, 1, 0, 3, 3},   // main | UCES00422 0.2%
    {0x00000002u, 8, 0, 1, 0, 2, 3},   // main | ULUS10081 1.4%, ULUS10234 1.4%
    {0x0008010au, 0, 0, 1, 0, 1, 3},   // main | ULUS10081 1.5%, ULUS10234 0.9%
    {0x0000034bu, 0, 0, 1, 0, 1, 3},   // main | ULUS10537 1.6%
    {0x2000016au, 0, 0, 1, 0, 1, 3},   // main | UCES00422 0.1%
    {0x2000075au, 0, 0, 1, 0, 3, 3},   // main | UCES00422 0.1%
    {0x00000001u, 8, 0, 1, 0, 4, 3},   // main | UCES00422 0.1%
    {0x00000148u, 0, 0, 1, 0, 3, 3},   // main | UCES00422 0.1%
    {0x00400148u, 0, 0, 1, 0, 6, 3},   // main | UCES00422 0.1%
    {0x00010909u, 0, 0, 1, 0, 9, 3},   // main | UCES00422 0.1%
    {0x00080003u, 8, 0, 1, 0, 0, 3},   // main | ULUS10081 0.7%, ULUS10234 1.5%, ULUS10537 0.0%
    {0x00000042u, 8, 0, 1, 0, 3, 3},   // main | UCES00422 0.1%
    {0x00000001u, 8, 0, 1, 0, 8, 3},   // main | UCES00422 0.1%
    {0x01000003u, 8, 0, 1, 0, 7, 3},   // main | UCES00422 0.1%
    {0x00400168u, 0, 0, 1, 0, 6, 3},   // main | UCES00422 0.1%
    {0x00000042u, 8, 1, 1, 0, 3, 3},   // main | UCES00422 0.1%
    {0x20000149u, 0, 0, 1, 0, 1, 3},   // main | UCES00422 0.1%
    {0x04100108u, 4, 2, 1, 0, 0, 3},   // main | ULUS10537 1.0%
    {0x20000989u, 0, 0, 1, 0, 6, 3},   // main | UCES00422 0.1%
    {0x0000010bu, 0, 0, 1, 0, 1, 3},   // main | ULUS10537 0.8%
    {0x00400968u, 0, 0, 1, 0, 6, 3},   // main | UCES00422 0.1%
    {0x00000168u, 0, 0, 1, 0, 3, 3},   // main | UCES00422 0.1%
    {0x00000003u, 8, 0, 1, 0, 0, 3},   // main | ULUS10081 0.2%, ULUS10234 0.2%, ULUS10537 0.4%
    {0x40080109u, 0, 0, 1, 0, 2, 3},   // main | ULUS10081 0.4%, ULUS10234 0.8%
    {0x2000077au, 0, 0, 1, 0, 3, 3},   // main | UCES00422 0.1%
    {0x00400109u, 0, 0, 1, 0, 6, 3},   // main | UCES00422 0.0%
    {0x00020148u, 0, 0, 1, 0, 1, 3},   // main | ULUS10537 0.5%
    {0x0040030au, 0, 0, 1, 0, 6, 3},   // main | ULUS10537 0.5%
    {0x00000968u, 0, 0, 1, 0, 3, 3},   // main | UCES00422 0.0%
    {0x0000016au, 0, 0, 1, 0, 1, 3},   // main | UCES00422 0.0%
    {0x00000148u, 0, 0, 1, 0, 1, 3},   // main | UCES00422 0.0%
    {0x00000989u, 0, 0, 1, 0, 6, 3},   // main | UCES00422 0.0%
    {0x00080001u, 8, 0, 1, 0, 1, 3},   // main | ULUS10081 0.2%, ULUS10234 0.3%
    {0x20400109u, 0, 0, 1, 0, 6, 3},   // main | UCES00422 0.0%
    {0x0000010au, 0, 0, 1, 0, 3, 3},   // main | ULUS10081 0.1%, ULUS10234 0.1%
    {0x04000040u, 8, 0, 1, 0, 4, 3},   // main | UCES00422 0.0%
    {0x00080109u, 4, 0, 1, 0, 1, 3},   // main | ULUS10081 0.1%, ULUS10234 0.2%
    {0x0008010au, 0, 0, 1, 0, 3, 3},   // main | ULUS10081 0.1%, ULUS10234 0.1%
    {0x00080109u, 0, 0, 1, 0, 2, 3},   // main | ULUS10081 0.1%, ULUS10234 0.1%
    {0x00080909u, 0, 0, 1, 0, 2, 3},   // main | ULUS10081 0.1%, ULUS10234 0.1%
    {0x00000001u, 8, 0, 1, 0, 1, 3},   // main | ULUS10081 0.1%, ULUS10234 0.1%
    {0x00000001u, 8, 2, 1, 0, 0, 3},   // main | UCES00422 0.0%
    {0x04000001u, 8, 0, 1, 0, 4, 3},   // main | UCES00422 0.0%
    {0x00000109u, 0, 0, 1, 0, 3, 3},   // main | ULUS10081 0.1%, ULUS10234 0.1%
    {0x00000b4bu, 0, 0, 1, 0, 1, 3},   // main | ULUS10537 0.1%
    {0x00000003u, 8, 0, 1, 0, 4, 3},   // main | ULUS10537 0.1%
    {0x00400909u, 3, 0, 1, 0, 2, 3},   // main | UCES00422 0.0%
    {0x08000003u, 8, 0, 1, 0, 2, 3},   // main | ULUS10537 0.0%
    {0x0140030bu, 0, 0, 1, 0, 13, 3},   // main | ULUS10537 0.0%
    {0x00080001u, 8, 1, 1, 0, 1, 3},   // main | ULUS10081 0.0%, ULUS10234 0.0%
    {0x00000309u, 0, 0, 1, 0, 1, 3},   // main | ULUS10537 0.0%
    {0x08000109u, 3, 0, 1, 2, kRowAnyBlend, 3},   // rmw | ULUS10537 0.0%
    {0x0008014au, 0, 0, 1, 0, 1, 3},   // main | ULUS10081 0.0%
    {0x00000909u, 3, 0, 1, 0, 14, 3},   // main | ULUS10537 0.0%
    {0x20400909u, 3, 0, 1, 0, 2, 3},   // main | UCES00422 0.0%
    {0x00000949u, 3, 2, 1, 1, 5, 1},   // dual | UCES00422 0.0%
    {0x00000949u, 3, 2, 1, 2, kRowAnyBlend, 2},   // rmw | UCES00422 0.0%
    {0x00000949u, 3, 2, 1, 0, kRowAnyBlend, 2},   // main | UCES00422 0.0%
    {0x04000949u, 3, 2, 1, 0, kRowAnyBlend, 2},   // main | UCES00422 0.0%
    {0x00080909u, 4, 0, 1, 0, 1, 3},   // main | ULUS10234 0.1%
    {0x0008010au, 0, 0, 1, 0, 12, 3},   // main | ULUS10081 0.0%, ULUS10234 0.0%
    {0x000003cbu, 0, 0, 1, 1, 6, 1},   // dual | ULUS10537 0.0%
    {0x000003cbu, 0, 0, 1, 0, 5, 2},   // main | ULUS10537 0.0%
    {0x040003cbu, 0, 0, 1, 0, 4, 2},   // main | ULUS10537 0.0%
    {0x0000030bu, 0, 0, 1, 0, 1, 3},   // main | ULUS10537 0.0%
    {0x00000bcbu, 0, 0, 1, 1, 6, 1},   // dual | ULUS10537 0.0%
    {0x00000bcbu, 0, 0, 1, 0, 5, 2},   // main | ULUS10537 0.0%
    {0x04000bcbu, 0, 0, 1, 0, 4, 2},   // main | ULUS10537 0.0%
    {0x00000009u, 0, 0, 1, 0, 1, 3},   // main | ULUS10537 0.0%
    {0x00000109u, 3, 0, 1, 0, 14, 3},   // main | ULUS10537 0.0%
    {0x08000109u, 3, 0, 1, 0, 2, 3},   // main | ULUS10537 0.0%
    {0x20000949u, 3, 2, 1, 1, 5, 1},   // dual | UCES00422 0.0%
    {0x20000949u, 3, 2, 1, 2, kRowAnyBlend, 2},   // rmw | UCES00422 0.0%
    {0x20000949u, 3, 2, 1, 0, kRowAnyBlend, 2},   // main | UCES00422 0.0%
    {0x24000949u, 3, 2, 1, 0, kRowAnyBlend, 2},   // main | UCES00422 0.0%
    {0x0000000bu, 0, 0, 1, 0, 1, 3},   // main | ULUS10537 0.0%
    {0x08000001u, 8, 0, 1, 2, kRowAnyBlend, 3},   // rmw | ULUS10537 0.0%
    {0x00080109u, 0, 0, 1, 0, 3, 3},   // main | ULUS10081 0.0%, ULUS10234 0.0%
    {0x0040030bu, 0, 0, 1, 0, 6, 3},   // main | ULUS10537 0.0%
    {0x00080909u, 0, 0, 1, 0, 3, 3},   // main | ULUS10081 0.0%, ULUS10234 0.0%
    {0x00080001u, 8, 0, 1, 0, 2, 3},   // main | ULUS10081 0.0%, ULUS10234 0.0%
    {0x01400003u, 8, 0, 1, 0, 13, 3},   // main | ULUS10537 0.0%
    {0x00000109u, 4, 0, 1, 0, 1, 3},   // main | ULUS10234 0.0%
    {0x00000909u, 4, 0, 1, 0, 1, 3},   // main | ULUS10234 0.0%
    {0x20000148u, 0, 0, 1, 0, 3, 3},   // main | UCES00422 0.0%
    {0x00000009u, 0, 0, 1, 0, 2, 3},   // main | ULUS10537 0.0%
    {0x0000014bu, 0, 0, 1, 0, 3, 3},   // main | ULUS10537 0.0%
    {0x0140080bu, 0, 0, 1, 0, 13, 3},   // main | ULUS10537 0.0%
    {0x0000010au, 0, 0, 1, 0, 12, 3},   // main | ULUS10081 0.0%, ULUS10234 0.0%
    {0x0000030bu, 0, 0, 1, 2, kRowAnyBlend, 3},   // rmw | ULUS10537 0.0%
    {0x0000075au, 0, 0, 1, 0, 3, 3},   // main | UCES00422 0.0%
    {0x0000077au, 0, 0, 1, 0, 3, 3},   // main | UCES00422 0.0%
};
inline constexpr unsigned kRowCount = sizeof(kRows) / sizeof(kRows[0]);
static_assert(kVariantCount + kRowCount <= 255, "gecore fast rows: the variant byte holds the five variants and the rows");
constexpr VariantDef any_variant_def(uint8_t v) {   // the five variants, or a row (its whole shape folded)
  if (v >= kVariantCount && v < kVariantCount + kRowCount) return {kRowFoldMask, kRows[v - kVariantCount].flags, kRows[v - kVariantCount].tfn};
  return variant_def(Variant(v));
}
// Is row i for a device with caps? (its class bit; a per-draw-blend-only row never on a table device)
constexpr bool row_for(unsigned i, const BootCaps& caps) {
  const RowUse& x = kRows[i];
  if (((x.classes >> (caps.dual ? 0 : 1)) & 1u) == 0u) return false;
  return caps.dynamic_blend || x.program == uint8_t(Program::Rmw) || x.blend != kRowAnyBlend;
}
// The row of a draw (static class + shape) on this device, -1 = none. Where no blend is baked (the RMW program; a device with per-draw blend)
// the FIRST row of the shape stands for all its blend entries (one pipeline).
constexpr int row_of(uint8_t topology, uint8_t has_depth, uint8_t program, uint8_t blend, uint32_t fl, uint8_t tf, const BootCaps& caps) {
  const bool any_blend = program == uint8_t(Program::Rmw) || caps.dynamic_blend;
  for (unsigned i = 0; i < kRowCount; i++) {
    const RowUse& x = kRows[i];
    if (x.flags == fl && x.tfn == tf && x.topology == topology && x.has_depth == has_depth && x.program == program && (any_blend || x.blend == blend) && row_for(i, caps)) return int(i);
  }
  return -1;
}

// Does the boot set of a device with `caps` hold this pipeline? The single definition of the set: the boot builder enumerates
// every StaticKey for which this is true (for_each_boot_key), and resolve_static() only ever returns such keys.
constexpr bool in_boot_set(const StaticKey& s, const BootCaps& caps);
constexpr bool row_in_boot_set(const StaticKey& s, const BootCaps& caps) {   // s.variant >= kVariantCount: a row's pipeline
  const unsigned i = unsigned(s.variant) - kVariantCount; const RowUse& x = kRows[i];
  if (x.topology != s.topology || x.has_depth != s.has_depth || x.program != s.program || !row_for(i, caps)) return false;
  if (x.program == uint8_t(Program::Rmw) || caps.dynamic_blend) return s.blend == kDynamicBlend && row_of(x.topology, x.has_depth, x.program, kDynamicBlend, x.flags, x.tfn, caps) == int(i);
  return s.blend == x.blend;
}
constexpr bool in_boot_set(const StaticKey& s, const BootCaps& caps) {
  if (s.topology > 2 || s.has_depth > 1 || s.program > 2 || s.variant >= kVariantCount + kRowCount) return false;
  if (s.variant >= kVariantCount) return row_in_boot_set(s, caps);
  const bool full = s.topology == uint8_t(Topology::Triangles) && s.has_depth;   // the class nearly every draw is in: all variants
  const Program p = Program(s.program);
  if (p == Program::Rmw) return s.variant == 0 && s.blend == kDynamicBlend;       // one per class: blending is in the shader
  if (p == Program::Dual && !caps.dual) return false;
  if (caps.dynamic_blend) return s.blend == kDynamicBlend && (full || s.variant == 0);
  if (s.blend == kDynamicBlend) return false;
  const unsigned n = p == Program::Main ? kMainBlendCount : kDualBlendCount;
  if (s.blend >= n) return false;
  const uint8_t variants = p == Program::Main ? kMainBlends[s.blend].variants : kDualBlends[s.blend].variants;
  if (full) return (variants >> s.variant) & 1u;
  if (s.variant != 0) return false;
  if (p == Program::Dual) return s.has_depth && s.topology == uint8_t(Topology::Points);   // dual source outside the full class: points with depth
  return s.blend < (s.has_depth ? kUniversalBlends : kNoDepthBlends);
}
template <class F> constexpr void for_each_boot_key(const BootCaps& caps, F&& f) {
  for (uint8_t topo = 0; topo < 3; topo++) for (uint8_t depth = 0; depth < 2; depth++) for (uint8_t prog = 0; prog < 3; prog++) {
    for (uint8_t v = 0; v < kVariantCount; v++) {
      const unsigned n = caps.dynamic_blend || prog == uint8_t(Program::Rmw) ? 1u : prog == uint8_t(Program::Main) ? kMainBlendCount : kDualBlendCount;
      for (unsigned b = 0; b < n; b++) {
        const StaticKey s{topo, depth, prog, v, uint8_t(caps.dynamic_blend || prog == uint8_t(Program::Rmw) ? kDynamicBlend : b)};
        if (in_boot_set(s, caps)) f(s);
      }
    }
    for (unsigned i = 0; i < kRowCount; i++) {   // ROWS-37: a row's variant holds at most ONE key (its own blend entry, or kDynamicBlend where nothing is baked)
      const RowUse& x = kRows[i];
      if (x.topology != topo || x.has_depth != depth || x.program != prog) continue;
      const StaticKey s{topo, depth, prog, uint8_t(kVariantCount + i), uint8_t(caps.dynamic_blend || prog == uint8_t(Program::Rmw) ? kDynamicBlend : x.blend)};
      if (in_boot_set(s, caps)) f(s);
    }
  }
}
constexpr unsigned boot_draw_pipelines(const BootCaps& caps) { unsigned n = 0; for_each_boot_key(caps, [&](const StaticKey&) { n++; }); return n; }

// The boot pipeline of a draw (key, flags word, texture function). false = the device's boot set has none for it: interpret_draw()
// never returns such a key when it was given the same caps, except a dual-source key (the renderer then draws two passes).
// ROWS-37: the rule decides first (a draw it cannot place has no pipeline, row or not); then the draw's fast row, when its shape has one.
constexpr bool resolve_static(const PipelineKey& k, uint32_t flags, uint32_t tfunc, const BootCaps& caps, StaticKey* out) {
  StaticKey s; s.topology = k.topology; s.has_depth = k.has_depth; s.program = uint8_t(k.rmw ? Program::Rmw : k.dual ? Program::Dual : Program::Main);
  if (k.rmw) { s.variant = 0; s.blend = kDynamicBlend; if (!in_boot_set(s, caps)) return false; }
  else {
    if (!caps.dynamic_blend) { const int b = blend_index(Program(s.program), blend_tuple(k)); if (b < 0) return false; s.blend = uint8_t(b); }
    s.variant = uint8_t(variant_of(flags, tfunc));
    if (!in_boot_set(s, caps)) { s.variant = 0; if (!in_boot_set(s, caps)) return false; }
  }
  if (const int r = row_of(s.topology, s.has_depth, s.program, s.blend, flags & kRowFoldMask, row_tfn(flags, tfunc), caps); r >= 0) s.variant = uint8_t(kVariantCount + unsigned(r));
  *out = s; return true;
}
// The rows are well formed: a known shape (F_CLEAR never folded; TFN 8 exactly for an untextured shape), a real class, a dual-source row only
// for dual-source devices, a blend entry the row's static class has in the fixed table of every class it is for (so the rule reaches the row),
// kRowAnyBlend for every RMW row, and no row listed twice for one device class.
constexpr bool rows_valid() {
  for (unsigned i = 0; i < kRowCount; i++) {
    const RowUse& x = kRows[i];
    if ((x.flags & F_CLEAR) || x.topology > 2 || x.has_depth > 1 || x.program > 2 || (x.classes & 3u) == 0u || x.classes > 3u) return false;
    if ((x.tfn == 8) != !(x.flags & F_TEXTURED) || (x.tfn > 4 && x.tfn != 8)) return false;
    if (x.program == uint8_t(Program::Dual) && x.classes != 1u) return false;
    if (x.program == uint8_t(Program::Rmw) && x.blend != kRowAnyBlend) return false;
    if (x.program != uint8_t(Program::Rmw) && x.blend != kRowAnyBlend) {
      if (x.blend >= (x.program == uint8_t(Program::Main) ? kMainBlendCount : kDualBlendCount)) return false;
      for (uint8_t c = 0; c < 2; c++) if ((x.classes >> c) & 1u) { const BootCaps t{false, c == 0}; if (!in_boot_set(StaticKey{x.topology, x.has_depth, x.program, 0, x.blend}, t)) return false; }
    }
    for (unsigned j = 0; j < i; j++) { const RowUse& y = kRows[j];
      if (y.flags == x.flags && y.tfn == x.tfn && y.topology == x.topology && y.has_depth == x.has_depth && y.program == x.program && y.blend == x.blend && (y.classes & x.classes)) return false; }
  }
  return true;
}
static_assert(rows_valid(), "gecore fast rows (kRows, ge_rows.inc): a row is malformed, names a blend entry its class does not have, or is listed twice");

// Per-draw uniform block; layout == the WGSL struct U in ge_shader.hpp (all vec4/mat4, no implicit padding). 1536 bytes.
struct alignas(16) GeUniforms {
  float world[16], view[16], proj[16], texm[16];     // column-major mat4 (4x3 GE matrices expanded)
  float bones[8][16];
  float vp_scale[4], vp_center[4];                   // XSCALE..ZSCALE, XPOS..ZPOS
  float target[4];                                   // OFFSETX/16, OFFSETY/16, 2/W, 2/H (logical target size)
  float uvparam[4];                                  // USCALE VSCALE UOFFSET VOFFSET
  float texinfo[4];                                  // level-0 w, h, 1/w, 1/h (of the ORIGINAL texture, replacement or not)
  float rtrect[4];                                   // render-to-texture: uv origin (x,y) and scale (z,w) in the bound texture
  float mat_amb[4], mat_dif[4], mat_spe[4], mat_emi[4], amb_light[4];
  float lpos[4][4], ldir[4][4], latt[4][4], lspot[4][4], lamb[4][4], ldif[4][4], lspe[4][4];
  float fog[4];                                      // FFAR, FDIST
  float fog_color[4], env[4], fix[4];                // FCOL, TEC, SFIX (premultiplied source factor)
  float misc[4];                                     // SPOW, NEARZ, FARZ, unused
  uint32_t atest[4];                                 // func, ref, mask
  uint32_t ctest[4];                                 // func, ref rgb, mask rgb
  uint32_t flags[4];                                 // F_*, bone count, TFUNC func, TMAP proj source
  uint32_t lights[4];                                // per light: enabled | type << 4 | computation << 8
  uint32_t envmap[4];                                // TEMM light indices for env mapping (s, t), LTE, CMAT
  uint32_t rmw[4];                                   // sf | df<<4 | op<<8 | logic<<12 | RMW_*; SFIX; DFIX; PMSKC (1 = protected bit)
  uint32_t rmw2[4];                                  // PMSKA; target psm; DTH rows 0-1 (4 x 4-bit signed per row); DTH rows 2-3
  uint32_t extra[4];                                 // lod bias/const (f32 bits); target scale; alpha value for F_ALPHA_SET (f32 bits); unused
};
static_assert(sizeof(GeUniforms) == 1600, "GeUniforms layout");

// What a draw needs beyond its key/uniforms.
struct DrawFixed {
  uint32_t stencil_ref = 0;
  float blend_constant[4] = {0, 0, 0, 0};
  int32_t scissor[4] = {0, 0, 0, 0};     // x0, y0, x1, y1 exclusive, logical target pixels (clamped later)
  bool skip = false;                     // nothing can be written (e.g. empty scissor, logic NOOP)
  // Read-modify-write: the draw reads the destination from a snapshot of the target. `rmw_disjoint`: the new value of a pixel
  // depends on destination bits the draw itself writes (blend, logic op), so overlapping primitives must not share a snapshot.
  // `rmw_share`: a pixel-mask-only draw; consecutive draws with the same key may share one snapshot (they never read what they write).
  bool rmw = false, rmw_disjoint = false; uint64_t rmw_share = 0;
  bool writes_alpha_src = false;         // clear-mode draw wrote the stencil bits from the vertex alpha: the stencil buffer is now stale
  bool reads_stencil = false;            // the stencil test reads the stencil buffer (func not ALWAYS/NEVER)
  bool alpha_pass = false;               // write the stencil-op alpha in a second, alpha-only pass (colour factors read source alpha)
  bool alpha_half = false;               // key.alpha_op == AM_HALF: the renderer checks the draw's alpha bound (<= 128) or uses alpha_pass
};
// How a non-RMW draw is drawn (AOT precompile: the ONE place this is decided; interpret_draw() checks the same plan against the
// boot set, the renderer records it): one pass, or a colour pass + an alpha-only pass, or one dual-source pass.
struct DrawPlan {
  PipelineKey colour;            // the (first) pass
  bool alpha_pass = false;       // a second, alpha-only pass with `alpha`
  PipelineKey alpha;
  bool alpha_set = true;         // the alpha pass writes the stencil-op value (F_ALPHA_SET); false: the fragment alpha
  bool half_blend = false;       // AM_HALF in one pass: blend constant alpha 0.5
  bool half_fallback = false;    // AM_HALF not exact for this draw (alpha above 128): alpha pass instead
  bool dual = false;             // dual-source pass
};
struct DrawFixed;
void plan_draw(const PipelineKey& key, const DrawFixed& fx, uint32_t flags, bool alpha_above_128, const BootCaps& caps, DrawPlan* out);
// Upper bound of the fragment alpha (0..255) of a draw: vertex/material alpha max, texture alpha max, texture function.
unsigned alpha_bound(const NimbusGeState& s, const NimbusGeDraw& d, unsigned vertex_alpha_max, unsigned texture_alpha_max);
// The second pass of a draw with DrawFixed::alpha_pass: same geometry, alpha channel only, F_ALPHA_SET.
void alpha_pass_key(const PipelineKey& draw, PipelineKey* out);
// What interpret_draw needs to know about the render target.
struct TargetDesc {
  bool has_depth = false; unsigned w = 512, h = 272;
  unsigned psm = 3;                      // 0 5650, 1 5551, 2 4444, 3 8888
  bool exact = false;                    // bits of this target are consumed (CLUT/format reinterpretation): quantise, RMW blends
  unsigned scale = 1;                    // internal scale of this target (dither cell size)
  // AOT precompile: the device's caps. Without per-draw blend state, a draw whose blend state (or the blend state of the alpha pass /
  // dual-source pass it would need) is not in the fixed table comes back as a read-modify-write draw.
  BootCaps caps;
};

// Diagnostics the renderer reports (never hides): approximations it had to make.
// Fields that are now exact (GECORE-2) stay as counters of the EVENT (how often the feature was used) where noted; the "approx"
// meaning of each counter is in NOTES-GECORE.md "Unsupported / counted".
struct ApproxCounters {
  uint64_t blend_abs = 0,          // ABS blends drawn (exact through RMW; counted for visibility)
           blend_double = 0,       // 2*dstA factors etc. (exact through RMW now; counted)
           blend_two_fix = 0, logic_op = 0 /* logic ops drawn through RMW (exact) */, pixel_mask_partial = 0 /* partial masks (exact, RMW) */,
           texture_missing = 0, rtt_format = 0 /* reinterpreting target reads (exact pass) */, transfer_no_bytes = 0, patches = 0,
           unsupported_records = 0, dither = 0 /* DTE on a target that is not quantised (no effect drawn) */, antialias = 0, clip_planes = 0 /* CPE=0 draws */,
           rmw_overlap = 0,        // RMW draws whose primitives overlapped more than the split limit (last group shares a snapshot)
           stencil_fail_ops = 0,   // sfail/zfail ops other than KEEP: stencil buffer right, alpha (= PSP stencil bits) not updated
           stencil_small_incr = 0, // INCR/DECR on a 4-bit/1-bit stencil (16-bit target): WebGPU clamps at 255
           rtt_partial = 0,        // reinterpreted texels outside every live target: stale guest bytes used
           rtt_levels = 0,         // mip levels > 0 of a reinterpreted texture: dropped
           blend_16bit = 0,        // blended draws into a 16-bit target that is not bit-consumed: 8-bit precision kept (no quantisation)
           lod_slope = 0,          // TBIAS slope mode: treated as auto
           aa_lines = 0,           // AAE lines/points: drawn aliased
           depth_clamp = 0,        // NEARZ/FARZ narrower than the full range: fragments outside discarded (convention)
           clut_in_target = 0,     // a reinterpreted texture's CLUT lies in a drawn target region: guest CLUT bytes may be stale
           rmw_no_pipeline = 0;    // AOT precompile: draws sent to the RMW program because the device's boot set has no pipeline for their blend state (exact; slower)
};

// Interpret one draw: key + uniform block + fixed state. tex_w/tex_h: the original level-0 size (0 untextured).
void interpret_draw(const NimbusGeState& s, const NimbusGeDraw& d, Topology topo, const TargetDesc& target, unsigned tex_w,
                    unsigned tex_h, PipelineKey* key, GeUniforms* u, DrawFixed* fx, ApproxCounters* approx);
inline void interpret_draw(const NimbusGeState& s, const NimbusGeDraw& d, Topology topo, bool target_has_depth, unsigned target_w,
                           unsigned target_h, unsigned tex_w, unsigned tex_h, PipelineKey* key, GeUniforms* u, DrawFixed* fx,
                           ApproxCounters* approx) {
  TargetDesc t; t.has_depth = target_has_depth; t.w = target_w; t.h = target_h;
  interpret_draw(s, d, topo, t, tex_w, tex_h, key, u, fx, approx);
}
// Bits per channel of a target format (r, g, b, a) and the native pixel <-> RGBA8 conversions the renderer, the shaders and the
// tests share (truncation to the format, bit replication back: the 8-bit value a 16-bit target stores is always on that lattice).
void psm_bits(unsigned psm, unsigned bits[4]);
uint32_t psm_pack(unsigned psm, const uint8_t rgba[4]);       // RGBA8 -> native pixel (truncating)
void psm_unpack(unsigned psm, uint32_t px, uint8_t rgba[4]);   // native pixel -> RGBA8 (bit replication)
// Screen-space bounding box of each primitive of a fetched draw (in logical target pixels), for read-modify-write splitting.
// Returns false when a primitive cannot be bounded (crosses w <= 0): the caller treats it as covering the whole target.
bool prim_bounds(const NimbusGeState& s, const NimbusGeDraw& d, const GeVertex* verts, const uint32_t* idx, size_t nidx, unsigned per_prim,
                 size_t base_vertex, std::vector<int32_t>* boxes /* 4 per primitive */);
// Scissor/region of a state in logical target pixels (x0, y0, x1, y1 exclusive), clamped to the target; unwritten = whole target.
void state_scissor(const NimbusGeState& s, unsigned target_w, unsigned target_h, int32_t out[4]);
// A clear-mode pass (NGE_CLEAR or a draw with NimbusGeDraw::clear): what the CLEAR flags write.
void interpret_clear(unsigned clear_flags, bool target_has_depth, PipelineKey* key);

// Vertex fetch: decode `count` vertices of a draw (VTYPE layout, morph blended with the state's weights, index resolved)
// into list topology. Returns false on a malformed draw. Triangles: strips/fans become lists; flat shading rotates each
// triangle so the GE provoking vertex (last) comes first (WebGPU flat interpolation uses the first). Sprites become two
// triangles per pair (corner uv/colour of the second vertex, as the GE does). Lines/points stay lines/points.
struct FetchStats { uint64_t vertices_in = 0, vertices_out = 0, indices_out = 0; };
bool fetch_draw(const NimbusGeFrameHeader* frame, const NimbusGeDraw& d, const NimbusGeState& s, std::size_t base_vertex,
                void* out_vertices /* std::vector<GeVertex>* */, void* out_indices /* std::vector<uint32_t>* */, Topology* topo,
                FetchStats* stats);

// 2D pictures cut out of a texture (ge_edges.cpp): writes into GeVertex::w of each rectangle which part of the texture it shows (u0 v0 u1 v1,
// texels) and how far inside that part the finer samples of 2x and up must stay (the same four sides, texels, 0 where the picture goes on).
// `draws`: the frame's textured through-mode triangle draws, in order; their w must be zero. Indices are absolute.
struct PieceDraw { uint32_t first_vertex, vertex_count, first_index, index_count, texture, target; };
void mark_piece_edges(const PieceDraw* draws, std::size_t count, std::vector<GeVertex>& vertices, const std::vector<uint32_t>& indices);

// Effective palette etc. are the texture library's job (tex_decode.c); see ge_renderer.cpp.
}  // namespace nimbus::gecore
