// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
//
// Draw-state types of the GX core, shared by the planner (plan.cpp), the WGSL generators (wgsl*.cpp, tev.cpp,
// lighting.cpp), the EFB unit (efb.cpp) and the GPU side (aurora gxcore_draw): register-field enums, the per-unit
// records a plan carries, the shader and pipeline keys, the vertex and pixel uniform blocks, the fixed vertex
// layout, DrawPlan and EfbCopyCommand. Plain data plus a few inline helpers over the C++ standard library: no GPU
// API and no render-sink header, so tests and tools can include it on its own.
//
// Keys are hashed and compared as raw bytes (pipeline cache, persisted pipeline seed), so every key struct is made
// of single bytes with no padding hole; the static_asserts pin the sizes and the offsets other code relies on. The
// uniform blocks mirror the WGSL structs wgsl.cpp declares (rows of vec4) and, like the fixed vertex layout, may
// only grow at the tail.
//
// Writing style: members are value-initialised with braces and grouped by type, enumerators that count up from
// zero are left implicit. Neither changes a layout, a value or a byte the keys hash.
#pragma once
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace nimbus::gxcore {

// N slots of T: the plain array T[N] (same type, layout and indexing), named for what it holds.
template <class T, std::size_t N>
using Slots = T[N];
// One uniform row: four 32-bit lanes, the vec4<i32> / vec4<f32> of the WGSL struct it mirrors.
using Int4 = std::int32_t[4];
using Float4 = float[4];

// ---- Register-field enums ------------------------------------------------------------------------------------------
// Each enum names the values of one raw GX register field. The numbers are the hardware encodings, so a field read
// from a register converts with a plain static_cast; the register and bits each one decodes are noted with it.
// Unless a value is written out, the enumerators run 0, 1, 2, ... in the order listed.

// GEN_MODE (BP 0x00) bits 14-15, in BP order. The SDK's GX_CULL_FRONT / GX_CULL_BACK constants are swapped relative
// to this field; the planner reads the register value.
enum class CullMode : std::uint8_t { None, Back, Front, All };

// Compare functions as PE ZMODE (BP 0x40) bits 1-3 and the alpha compare (BP 0xF3) encode them (0 Never .. 7 Always).
enum class CompareMode : std::uint8_t { Never, Less, Equal, LEqual, Greater, NEqual, GEqual, Always };

// PE CMODE0 (BP 0x41) blend factors: source bits 8-10, destination bits 5-7. Codes 2-3 read the other side's colour.
enum class SrcBlendFactor : std::uint8_t { Zero, One, DstClr, InvDstClr, SrcAlpha, InvSrcAlpha, DstAlpha, InvDstAlpha };
enum class DstBlendFactor : std::uint8_t { Zero, One, SrcClr, InvSrcClr, SrcAlpha, InvSrcAlpha, DstAlpha, InvDstAlpha };

// PE CMODE0 bits 12-15: the sixteen logic ops in hardware order (Clear 0 .. Set 15).
enum class LogicOp : std::uint8_t { Clear, And, AndReverse, Copy, AndInverted, NoOp, Xor, Or,
                                     Nor, Equiv, Invert, OrReverse, CopyInverted, OrInverted, Nand, Set };

// XF texgen info (0x1040 + n): the kind of generation (bits 4-6) and its input row (bits 7-11).
enum class TexGenType : std::uint8_t { Regular, EmbossMap, Color0, Color1 };
// Rows 0-4 are geometry, normal, colours, binormal T and binormal B; raw texcoords 0-7 are rows 5-12.
enum class TexSourceRow : std::uint8_t { Geom, Normal, Colors, BinormalT, BinormalB, Tex0, Tex1, Tex2, Tex3, Tex4, Tex5,
                                          Tex6, Tex7 };

// XF channel control (0x100E-0x1011): material / ambient source (bits 0 / 6), diffuse function (bits 7-8) and
// attenuation function (bits 9-10).
enum class MatSource : std::uint8_t { Register, Vertex };
enum class DiffuseFunc : std::uint8_t { None, Sign, Clamp };
enum class AttenuationFunc : std::uint8_t { None, Spec, Dir, Spot };

// Fog (BP 0xF1): the select at bits 21-23 (codes 1 and 3 are unused, so Exp .. BackwardsExpSq are 4 .. 7) and the
// projection at bit 20.
enum class FogType : std::uint8_t { Off = 0x0, Linear = 0x2, Exp = 0x4, ExpSq, BackwardsExp, BackwardsExpSq };
enum class FogProjection : std::uint8_t { Perspective, Orthographic };

// Texture mode (TX_SETMODE0): wrap per axis (code 3 behaves as Clamp), mag / min filter, mip mode, LOD computation,
// maximum anisotropy.
enum class WrapMode : std::uint8_t { Clamp, Repeat, Mirror };
enum class FilterMode : std::uint8_t { Near, Linear };
enum class MipMode : std::uint8_t { None, Point, Linear };
enum class LODType : std::uint8_t { Edge, Diagonal };
enum class MaxAniso : std::uint8_t { One, Two, Four };

// PE control (BP 0x43): EFB pixel format (bits 0-2) and depth format (bits 3-5).
enum class PixelFormat : std::uint8_t { RGB8_Z24, RGBA6_Z24, RGB565_Z16, Z24, Y8, U8, V8, YUV420 };
enum class DepthFormat : std::uint8_t { ZLinear, ZNear, ZMid, ZFar, ZInvLinear, ZInvNear, ZInvMid, ZInvFar };

// Where a draw's depth test runs (derived by the planner, not a register field): off, before the TEV, after it,
// or before it although the alpha test can still discard.
enum class EmulatedZ : std::uint8_t { Disabled, Early, Late, ForcedEarly };

// Z texture (BP 0xF5): texel format (bits 0-1) and operation (bits 2-3).
enum class ZTexFormat : std::uint8_t { U8, U16, U24 };
enum class ZTexOp : std::uint8_t { Disabled, Add, Replace };

// EFB copy gamma (copy execute BP 0x52 bits 7-8); the reserved code 3 behaves as 2.2.
enum class GammaCorrection : std::uint8_t { Gamma1_0, Gamma1_7, Gamma2_2, Invalid2_2 };

// Indirect TEV command (BP 0x10 + stage): offset format (bits 2-3), bias select (4-6), bump alpha (7-8), matrix
// index (9-10), matrix id (11-12), S and T wrap (13-15, 16-18).
enum class IndTexFormat : std::uint8_t { ITF_8, ITF_5, ITF_4, ITF_3 };
enum class IndTexBias : std::uint8_t { None, S, T, ST, U, SU, TU, STU };
enum class IndMtxIndex : std::uint8_t { Off, Matrix0, Matrix1, Matrix2 };
// Indirect: the selected static matrix; S / T: the dynamic matrix built from the texcoord's S or T.
enum class IndMtxId : std::uint8_t { Indirect, S, T };
enum class IndTexBumpAlpha : std::uint8_t { Off, S, T, U };
enum class IndTexWrap : std::uint8_t { ITW_OFF, ITW_256, ITW_128, ITW_64, ITW_32, ITW_16, ITW_0 };

// ---- Per-unit records of a plan ---------------------------------------------------------------------------------

// One texture coordinate's setup-unit scale (SU_SSIZE 0x30 + 2n, SU_TSIZE 0x31 + 2n). A scale is the stored field
// plus one. valid: either register was written; with neither, both scales stay 1 and every flag 0.
// line_offset: S register bit 18, lines offset this coordinate across their width; point_offset: bit 19, points
// offset it across their size.
struct PlanTexCoord {
  bool valid{};
  std::uint16_t scale_s{1}, scale_t{1};
  std::uint8_t range_bias_s{}, range_bias_t{}, cylindric_wrap_s{}, cylindric_wrap_t{};
  std::uint8_t line_offset{}, point_offset{};
};
static_assert(sizeof(PlanTexCoord) == 12u, "PlanTexCoord: 12 bytes");

// The sampler of one texture map: the raw TX_SETMODE0 / TX_SETMODE1 fields, then their host (WebGPU) form. A mode
// register never written reads as zero (clamp, nearest, no mips). valid: either mode register was written.
//
// Raw fields: wrap_s / wrap_t WrapMode (MODE0 bits 0-1 / 2-3); mag_filter FilterMode (bit 4), min_filter FilterMode
// (bit 7), mipmap_filter MipMode (bits 5-6); diag_lod LODType (bit 8); max_aniso MaxAniso (bits 19-20); lod_clamp
// (bit 21); lod_bias_raw MODE0 bits 9-16, signed, 1/32 LOD steps; min_lod_raw / max_lod_raw MODE1 bits 0-7 / 8-15,
// 1/16 LOD steps.
// Host form: host_address_u / _v 0 clamp-to-edge, 1 repeat, 2 mirror-repeat; host_mag / host_min 0 nearest,
// 1 linear; host_mip 0 nearest, 1 linear, 2 none. pad0 is explicit and zeroed: plans compare and hash samplers as
// bytes. host_aniso_forced_trilinear: anisotropy above 1 made all three filters linear (WebGPU rule). mip_count: 1
// without mipmapping, else the max LOD rounded up to whole levels.
struct PlanSampler {
  bool valid{};
  std::uint8_t wrap_s{}, wrap_t{};
  std::uint8_t mag_filter{}, min_filter{}, mipmap_filter{};
  std::uint8_t diag_lod{}, max_aniso{}, lod_clamp{};
  std::int8_t lod_bias_raw{};
  std::uint8_t min_lod_raw{}, max_lod_raw{};
  std::uint8_t host_address_u{}, host_address_v{}, host_mag{}, host_min{}, host_mip{2};
  std::uint8_t pad0[3]{};
  float host_lod_min{}, host_lod_max{}, host_lod_bias{};
  std::uint16_t host_max_anisotropy{1};
  std::uint8_t host_aniso_forced_trilinear{}, pad1{};
  std::uint32_t mip_count{1};
};
static_assert(sizeof(PlanSampler) == 40u, "PlanSampler: 40 bytes");
static_assert(offsetof(PlanSampler, host_lod_min) == 20u, "PlanSampler: host floats at 20");

// The TMEM record of one texture map after the draw's binds: the even bank's cache region from TX_SETIMAGE1, the
// odd bank's from TX_SETIMAGE2. valid: either image register was written; cache_manually_managed: TX_SETIMAGE1
// bit 21, the game preloads the region itself. *_line: first 32-byte TMEM line of the region; *_base: its byte
// address (line * 32); *_cache_w / _h: cache width / height codes (image register bits 15-17 / 18-20); *_size: bank
// bytes once a texture is bound, 0 before. state: 0 invalid, 1 bound but not (fully) cached, 2 cached;
// self_overlap: the even region overlaps the odd one.
struct PlanTmemUnit {
  bool valid{}, cache_manually_managed{};
  std::uint32_t even_line{}, odd_line{};
  std::uint32_t even_base{}, odd_base{};
  std::uint32_t even_cache_w{}, even_cache_h{}, odd_cache_w{}, odd_cache_h{};
  std::uint32_t even_size{}, odd_size{};
  std::uint8_t state{}, self_overlap{};
};
static_assert(sizeof(PlanTmemUnit) == 48u, "PlanTmemUnit: 48 bytes");

// ---- Shader key -------------------------------------------------------------------------------------------------
// kMaxTexGens: texgens, texture coordinates and texture maps. kMaxTevStages: GEN_MODE bits 10-13 hold the stage
// count minus one.
inline constexpr std::uint32_t kMaxTexGens{8}, kMaxTevStages{16};

// One TEV stage as the shader sees it: its register fields with the konst, swap table and order indirections
// already resolved. Bytes only, no padding hole.
struct TevStageKey {
  // Colour combiner (TEV_COLOR_ENV, BP 0xC0 + 2n): inputs a-d 0-15; bias 0 zero, 1 +half, 2 -half, 3 compare; op
  // add / subtract (with bias 3 the compare GT / EQ); scale x1, x2, x4, x0.5 (with bias 3 the compare mode); dest
  // 0 PREV, 1-3 REG0-REG2.
  std::uint8_t cc_a{}, cc_b{}, cc_c{}, cc_d{};
  std::uint8_t cc_bias{}, cc_op{}, cc_clamp{}, cc_scale{}, cc_dest{};
  // Alpha combiner (TEV_ALPHA_ENV, BP 0xC1 + 2n): the same fields, inputs 0-7.
  std::uint8_t ac_a{}, ac_b{}, ac_c{}, ac_d{};
  std::uint8_t ac_bias{}, ac_op{}, ac_clamp{}, ac_scale{}, ac_dest{};
  // Konst colour / alpha selectors (TEV_KSEL), 0-31.
  std::uint8_t ksel_kc{}, ksel_ka{};
  // The stage's swap tables, looked up: for R, G, B, A, the source channel (0-3) of the rasterised / texture colour.
  std::uint8_t ras_swap[4]{}, tex_swap[4]{};
  // TEV order (RAS1_TREF); tevorders_enable: the stage samples its texture map.
  std::uint8_t tevorders_texcoord{}, tevorders_texmap{}, tevorders_colorchan{}, tevorders_enable{};
  // Indirect command (BP 0x10 + n): ind_bt the indirect stage (0-3) whose result the stage uses; ind_fmt
  // IndTexFormat; ind_bias IndTexBias; ind_bs IndTexBumpAlpha; ind_matrix_index IndMtxIndex; ind_matrix_id IndMtxId;
  // ind_sw / ind_tw IndTexWrap of S / T; ind_utclod LOD from the unmodified texcoord; ind_addprev add the previous
  // stage's texcoord offset; ind_active bump alpha on or a matrix selected.
  std::uint8_t ind_bt{}, ind_fmt{}, ind_bias{}, ind_bs{};
  std::uint8_t ind_matrix_index{}, ind_matrix_id{};
  std::uint8_t ind_sw{}, ind_tw{}, ind_utclod{}, ind_addprev{}, ind_active{};
  std::uint8_t pad0{};
};
static_assert(sizeof(TevStageKey) == 44u, "TevStageKey: 44 bytes");
static_assert(std::has_unique_object_representations_v<TevStageKey>, "TevStageKey: no padding");

// One texgen: XF texgen info (0x1040 + n) and dual-tex post-matrix info (0x1050 + n). enabled: below the draw's
// texgen count; texgentype TexGenType; sourcerow TexSourceRow; inputform 0 AB11 (third input component 1), 1 ABC1;
// projection 0 ST (two matrix rows), 1 STQ (three); embosssourceshift: emboss, the texgen whose coordinate it offsets
// (info bits 12-14); embosslightshift: emboss, the light it bumps toward (info bits 15-17); postmtx_index: first row
// in post-transform matrix memory (6 bits); postmtx_normalize: normalise before the post matrix (dual-tex on,
// regular texgens only).
struct TexGenKey {
  std::uint8_t enabled{}, texgentype{}, sourcerow{};
  std::uint8_t inputform{}, projection{};
  std::uint8_t embosssourceshift{}, embosslightshift{};
  std::uint8_t postmtx_index{}, postmtx_normalize{};
};
static_assert(sizeof(TexGenKey) == 9u, "TexGenKey: 9 bytes");
static_assert(std::has_unique_object_representations_v<TexGenKey>, "TexGenKey: no padding");

// One lighting channel: litchan[0] colour 0, [1] colour 1, [2] alpha 0, [3] alpha 1 (XF 0x100E-0x1011). In the
// control word: material source bit 0, lighting on bit 1, lights 0-3 bits 2-5, ambient source bit 6, diffuse
// function bits 7-8, attenuation function bits 9-10, lights 4-7 bits 11-14.
// enablelighting 0: no lighting, the material colour passes through. matsource / ambsource MatSource; diffusefunc
// DiffuseFunc; attnfunc AttenuationFunc; light_mask bit i: light i contributes (0 unless lighting is on).
struct LightChanKey {
  std::uint8_t enablelighting{};
  std::uint8_t matsource{}, ambsource{};
  std::uint8_t diffusefunc{}, attnfunc{};
  std::uint8_t light_mask{};
  // A padding byte, so the key size and the pipeline cache format are unchanged (0 = as before), used in two channels:
  // litchan[0].cel: cel-shading mode of a tagged "character" draw (NIMBUS_CEL, plan.cpp);
  // litchan[1].cel: anime FX byte of a tagged effect draw (NIMBUS_AFX; bits 0x3f mode, 0x40 class B alpha FX,
  // 0x80 One/One additive). Never both on one draw (cel needs z-update, FX needs it off). 0 in litchan[2..3].
  std::uint8_t cel = 0;
  // ShaderKey::litchan[0].matrix_palette only (0 in every other channel): matrix-palette multi-draw. The position
  // rows come from transformmatrices[instance_index * 3] (the batch's palette slot) instead of posnormalmatrix.
  // A padding byte, so the key size and the pipeline cache format are unchanged (0 = as before).
  std::uint8_t matrix_palette = 0;
};
static_assert(sizeof(LightChanKey) == 8u, "LightChanKey: 8 bytes");
static_assert(std::has_unique_object_representations_v<LightChanKey>, "LightChanKey: no padding");

// Matrix-palette multi-draw, slots per batch. matrix_palette == 1 (no PNMTXIDX): each slot's position rows sit in
// VertexShaderConstants::transformmatrices.
inline constexpr std::uint32_t kMatrixPaletteSlots = 21; // transformmatrices rows 0..62, 3 per slot
// matrix_palette == 2 (per-vertex PNMTXIDX draws): slots of 64 rows appended after VertexShaderConstants
inline constexpr std::uint32_t kMatrixPaletteBigSlots = 16;
// rows per slot: 64 XF matrix rows, 3 normal-matrix rows (posnormalmatrix[3..5] of that draw), 1 pad
inline constexpr std::uint32_t kMatrixPaletteRowsPerSlot = 68;

// Everything that changes the WGSL generated for a draw, and nothing else. Bytes only, no padding hole, a size that
// is a multiple of 4: the pipeline cache hashes and compares keys as bytes.
struct ShaderKey final {
  // Vertex format and texgens: num_tex_gens the XF texgen count (at most kMaxTexGens); has_pos_mtx_idx the format
  // carries PNMTXIDX, has_tex_mtx_idx a TEXnMTXIDX; uv_mask bit t: raw texcoord t present; textured: a resolved
  // texture is bound (the non-TEV path samples map 0 with coord 0).
  std::uint8_t num_tex_gens{}, has_pos_mtx_idx{}, has_tex_mtx_idx{};
  std::uint8_t has_color0{}, has_color1{}, uv_mask{}, textured{};
  // TEV: tev_valid, the TEV registers were written (else the plain colour / texture path); num_tev_stages 1-16.
  std::uint8_t tev_valid{}, num_tev_stages{};
  // Alpha test (BP 0xF3): two CompareMode compares (7 = Always: every pixel passes) and the op combining them
  // (0 and, 1 or, 2 xor, 3 xnor).
  std::uint8_t alpha_comp0{7}, alpha_comp1{7}, alpha_logic{};
  // Lighting: lit_valid, a channel has lighting on; num_color_chans XF 0x1009, 0-2.
  std::uint8_t lit_valid{}, num_color_chans{};
  // Fog (generated in TEV-path shaders only): fog_fsel FogType, fog_proj FogProjection, fog_range range adjustment.
  std::uint8_t fog_fsel{}, fog_proj{}, fog_range{};
  // tex_mtx_idx_mask bit n: texgen n takes its matrix rows from the per-vertex TEXnMTXIDX. chan_captured_mask bit j:
  // channel control j (litchan[j]) was written.
  std::uint8_t tex_mtx_idx_mask{}, chan_captured_mask{};
  // Per-vertex N / B / T present. A lit or emboss draw whose format lacks one reads the cached uniform value
  // instead (a zero vector would turn into NaN). dualtex_enabled: XF 0x1012 bit 0, regular texgens go through the
  // post-transform matrices.
  std::uint8_t has_vertex_normal{}, has_vertex_binormal{}, has_vertex_tangent{};
  std::uint8_t dualtex_enabled{};
  // Indirect texturing: num_ind_stages the GEN_MODE count (0-4); n_indirect_stages_used bit i: indirect stage i is
  // read by an active TEV stage.
  std::uint8_t num_ind_stages{}, n_indirect_stages_used{};
  // Depth and EFB: zfreeze GEN_MODE bit 19, depth from the cached reference plane; rgba6_format the EFB is
  // RGBA6_Z24; dither on (RGBA6 only); per_pixel_depth the fragment shader writes depth; ztest EmulatedZ;
  // efb_pixel_format PixelFormat; ztex_op ZTexOp.
  std::uint8_t zfreeze{}, rgba6_format{}, dither{}, per_pixel_depth{};
  std::uint8_t ztest{}, efb_pixel_format{}, ztex_op{};
  // flat_shading: GEN_MODE bit 8. GX takes a flat triangle's colour from its last vertex, WebGPU from its first: the
  // planner rotates the indices of every triangle. use_dst_alpha: constant destination alpha (enabled, alpha updates
  // on and RGBA6). logic_op_shader: the fragment shader helps the blend emulate the logic op; logic_op_mode LogicOp.
  std::uint8_t flat_shading{}, use_dst_alpha{};
  std::uint8_t logic_op_shader{}, logic_op_mode{};
  // RAS1_IREF (BP 0x27): texture map and coordinate of each indirect stage.
  Slots<std::uint8_t, 4> ind_texmap{}, ind_texcoord{};
  // Colour channels 0 and 1, then alpha channels 0 and 1; the texgens; the TEV stages.
  Slots<LightChanKey, 4> litchan{};
  Slots<TexGenKey, kMaxTexGens> tex_gens{};
  Slots<TevStageKey, kMaxTevStages> tev_stages{};
};
static_assert(sizeof(ShaderKey) == 852u, "ShaderKey size");

bool normal_texgen(const ShaderKey& key);

static_assert(sizeof(ShaderKey) % 4u == 0u && std::has_unique_object_representations_v<ShaderKey>,
              "ShaderKey: whole words, no padding");
static_assert(offsetof(ShaderKey, ind_texmap) == 36u, "ShaderKey: ind_texmap at 36");
static_assert(offsetof(ShaderKey, litchan) == 44u, "ShaderKey: litchan at 44");
static_assert(offsetof(ShaderKey, tex_gens) == 76u, "ShaderKey: tex_gens at 76");
static_assert(offsetof(ShaderKey, tev_stages) == 148u, "ShaderKey: tev_stages at 148");

// A ShaderKey plus the render pipeline's fixed-function state. cull_mode CullMode; depth_test ZMODE bit 0,
// depth_func CompareMode (ZMODE bits 1-3), depth_update ZMODE bit 4; blend_enable CMODE0 bit 0, blend_subtract
// CMODE0 bit 11; src_factor SrcBlendFactor (CMODE0 bits 8-10), dst_factor DstBlendFactor (bits 5-7); color_update
// CMODE0 bit 3, alpha_update bit 4. Logic op: on only when blending is off, the logic op is on and it is not NoOp;
// the blend members above then carry the blend that emulates it (logic_op_mode LogicOp).
struct PipelineKey final {
  ShaderKey shader = {};
  std::uint8_t cull_mode{};
  std::uint8_t depth_test{}, depth_func{}, depth_update{};
  std::uint8_t blend_enable{}, blend_subtract{}, src_factor{}, dst_factor{};
  std::uint8_t color_update{}, alpha_update{};
  std::uint8_t logic_op_enable{}, logic_op_mode{};
};
static_assert(sizeof(PipelineKey) == 864u, "PipelineKey: 864 bytes");
static_assert(std::has_unique_object_representations_v<PipelineKey>, "PipelineKey: bytes only, no padding hole");

// ---- Uniform blocks ---------------------------------------------------------------------------------------------
// One XF light, laid out as the WGSL GpuLight struct: color RGBA 0-255; cosatt the angle attenuation A0-A2 (raw XF
// floats); distatt the distance attenuation K0-K2; then position and direction.
struct GpuLight final {
  Int4 color{};
  Float4 cosatt{}, distatt{}, pos{}, dir{};
};
static_assert(sizeof(GpuLight) == 80u, "GpuLight: five vec4 rows");

// The vertex uniform block (bind group 1), vec4 rows in WGSL order. Append only: the GPU side uploads sizeof()
// bytes, and a palette batch's rows follow them directly.
//   posnormalmatrix   rows 0-2 current position matrix, 3-5 its normal matrix
//   pixelcentercorrection  xy NDC shift; z depth scale, w depth bias (declared by every vertex shader)
//   viewport_size     xy: full viewport width and height
//   texmatrices       three rows per texgen
//   transformmatrices XF matrix memory: position matrices in rows 0-29, texture matrices in 30-62; read through
//                     per-vertex indices
//   materials         ambient 0, ambient 1, material 0, material 1 (RGBA 0-255)
//   cached_*          model-space N / T / B of the last vertex that carried them (w unused), for formats without them
//   posttransformmatrices  dual-tex post-transform matrix memory
struct VertexShaderConstants final {
  float posnormalmatrix[6][4]{}, projection[4][4]{};
  Float4 pixelcentercorrection{0.f, 0.f, 1.f}, viewport_size{};
  float texmatrices[kMaxTexGens * 3][4]{}, transformmatrices[64][4]{};
  GpuLight lights[8] = {};
  std::int32_t materials[4][4] = {};
  Float4 cached_normal{}, cached_tangent{}, cached_binormal{};
  Slots<Float4, 64> posttransformmatrices{};
};
static_assert(sizeof(VertexShaderConstants) == 3376u, "VertexShaderConstants: 211 rows");
static_assert(offsetof(VertexShaderConstants, transformmatrices) == 576u, "VertexShaderConstants layout");
static_assert(offsetof(VertexShaderConstants, lights) == 1600u, "VertexShaderConstants layout");
static_assert(offsetof(VertexShaderConstants, materials) == 2240u, "VertexShaderConstants layout");
static_assert(offsetof(VertexShaderConstants, cached_normal) == 2304u, "VertexShaderConstants layout");
static_assert(offsetof(VertexShaderConstants, posttransformmatrices) == 2352u, "VertexShaderConstants layout");
static_assert(offsetof(VertexShaderConstants, pixelcentercorrection) == 160u, "VertexShaderConstants layout");

// The pixel uniform block (bind group 2, TEV path), vec4 rows in WGSL order. Append only.
//   colors       TEV registers, signed 11 bits: [0] seeds PREV, [1-3] REG0-REG2
//   kcolors      konst colours K0-K3, 0-255
//   alpha_ref    alpha compare refs 0 and 1, a spare, the constant destination alpha
//   fogi         x: nearest-only texture unit mask, y: B magnitude, w: B shift;  fogf: A, C, range centre, range width
//   fogrange     the ten range-adjustment K factors
//   indtexscale  indirect texcoord scales (RAS1_SS0 / SS1)
//   indtexmtx    indirect matrices 0-2, two rows each; w = 17 minus the scale exponent
//   texdims      texture width, height, texcoord scale s, t
//   zslope       z-freeze plane: x slope, y slope, z at the origin, 0
//   zbias        z texture: [0] per-format texel weights; [1] far z, z range, -, 24-bit bias
//   haze         world FX painted haze (litchan[2].cel 0x20): view distance start, end, bands, strength
//   hazecol      haze colour rgb, 1 / render target height (the lighter top of the screen)
struct PixelShaderConstants final {
  Slots<Int4, 4> colors{}, kcolors{};    // TEV registers, konst colours
  Int4 alpha_ref{}, fogcolor{}, fogi{};  // alpha compare refs; fog colour and integer parameters
  Float4 fogf{};
  Slots<Float4, 3> fogrange{};
  Slots<Int4, 2> indtexscale{};          // indirect scales and matrices
  Slots<Int4, 6> indtexmtx{};
  Slots<Float4, 8> texdims{};            // texture sizes and texcoord scales
  Float4 zslope{}, efbscale{1.f, 1.f};   // depth: the z-freeze plane, the EFB scale, the z texture
  Slots<Int4, 2> zbias{};
  Float4 haze{}, hazecol{};              // world FX painted haze (renderer-tagged draws): start, end, bands, strength; colour, 1/height
};
static_assert(sizeof(PixelShaderConstants) == 37u * 16u, "PixelShaderConstants: 37 rows");
static_assert(offsetof(PixelShaderConstants, indtexscale) == 240u, "PixelShaderConstants layout");
static_assert(offsetof(PixelShaderConstants, texdims) == 368u, "PixelShaderConstants layout");
static_assert(offsetof(PixelShaderConstants, zslope) == 496u, "PixelShaderConstants layout");
static_assert(offsetof(PixelShaderConstants, zbias) == 528u, "PixelShaderConstants layout");

// ---- Fixed vertex layout ----------------------------------------------------------------------------------------
// What the CPU decoders write per vertex: floats, except that the matrix index words hold u32 bits. Shader
// locations: 0 position, 1 position matrix row, 2-3 colours, 4-11 raw texcoords, 12 normal, 13 texture matrix rows
// (vec2u, one byte per texgen: texgens 0-3 in the first word, 4-7 in the second), 14 binormal, 15 tangent.
// Append only. Each offset is the previous one plus the previous attribute's bytes: vec3 position, one matrix row
// word, two vec4 colours, kMaxTexGens vec2 texcoords (texcoord t at + 8 * t), vec3 normal, vec2u matrix rows, vec3
// binormal, vec3 tangent; the stride ends after the tangent.
inline constexpr std::uint32_t kVertexPosOffset{0};
inline constexpr std::uint32_t kVertexPosMtxOffset{kVertexPosOffset + 12u};
inline constexpr std::uint32_t kVertexColor0Offset{kVertexPosMtxOffset + 4u};
inline constexpr std::uint32_t kVertexColor1Offset{kVertexColor0Offset + 16u};
inline constexpr std::uint32_t kVertexUvOffset{kVertexColor1Offset + 16u};
inline constexpr std::uint32_t kVertexNormalOffset{kVertexUvOffset + kMaxTexGens * 8u};
inline constexpr std::uint32_t kVertexTexMtxIdxOffset{kVertexNormalOffset + 12u};
inline constexpr std::uint32_t kVertexBinormalOffset{kVertexTexMtxIdxOffset + 8u};
inline constexpr std::uint32_t kVertexTangentOffset{kVertexBinormalOffset + 12u};
inline constexpr std::uint32_t kVertexStrideBytes{kVertexTangentOffset + 12u};
inline constexpr std::uint32_t kVertexFloats{kVertexStrideBytes / 4u};
static_assert(kVertexPosMtxOffset == 12u && kVertexColor0Offset == 16u && kVertexColor1Offset == 32u &&
                  kVertexUvOffset == 48u,
              "fixed vertex layout: head");
static_assert(kVertexNormalOffset == 112u && kVertexFloats == 39u && kVertexStrideBytes % 4u == 0u,
              "fixed vertex layout: 39 floats");

// Compact vertex layout: the same attributes at the same @locations, but only
// those the pipeline's shader declares, with colors as unorm8x4 (every GX color
// format expands to 8 bits per channel, so this is lossless). pos/posmtx keep
// offsets 0/12 so CPU consumers of position (z-slope) read either layout. Draws
// opt in per plan (DrawPlan::compact_vertices); offsets are -1 when absent.
struct CompactVertexLayout {
  std::uint32_t stride = 16;
  std::int32_t color0 = -1;
  std::int32_t color1 = -1;
  std::int32_t uv[kMaxTexGens]{-1, -1, -1, -1, -1, -1, -1, -1};
  std::int32_t normal = -1;
  std::int32_t texmtxidx = -1;
  std::int32_t binormal = -1;
  std::int32_t tangent = -1;
};
CompactVertexLayout compact_vertex_layout(const ShaderKey& key);
// Repack one fixed-layout vertex (kVertexFloats) into `layout`.
void pack_compact_vertex(const float* fixed, const CompactVertexLayout& layout,
                         std::uint8_t* out);

// ---- Texture maps in use ----------------------------------------------------------------------------------------
// The WGSL text, the plan's texture records and the GPU bindings all take the maps a draw reads from these two
// helpers, so they never disagree.
inline std::uint32_t texmap_popcount(std::uint32_t v) { return static_cast<std::uint32_t>(std::popcount(v)); }

// Bit t: texture map t is sampled. 0 for an untextured key; map 0 alone without TEV. With TEV: the map of every
// enabled stage among the first num_tev_stages, plus the map of each indirect stage flagged in
// n_indirect_stages_used; a textured TEV draw that names no map still gets map 0. At most one bit set means the
// single-map binding applies.
inline std::uint32_t used_texmap_mask(const ShaderKey& key) {
  if (!key.textured || !key.tev_valid)
    return key.textured ? 1u : 0u;
  std::uint32_t maps = 0u;
  // The indirect stages' maps (an OR, so the order of the two loops does not matter).
  for (std::uint32_t ind = 0u; ind != 4u; ++ind) {
    if (key.n_indirect_stages_used & (1u << ind))
      maps |= 1u << (key.ind_texmap[ind] & 7u);
  }
  // The enabled TEV stages' maps, the stage count capped at kMaxTevStages.
  const std::uint32_t live = key.num_tev_stages > kMaxTevStages ? kMaxTevStages : key.num_tev_stages;
  for (const TevStageKey* st = key.tev_stages; st != key.tev_stages + live; ++st) {
    if (st->tevorders_enable)
      maps |= 1u << (st->tevorders_texmap & 7u);
  }
  return maps == 0u ? 1u : maps;
}

// The one texmap -> binding rule shared by the WGSL generator, the pipeline's texture bind group layout and the
// draw's texture bind group: with one used texmap (whichever it is) it binds at 0 (texture) / 1 (sampler), as the
// WGSL's single-texmap path declares it; with more, texmap t binds at 2t / 2t+1. (A lone texmap other than 0 used to
// get a 2t/2t+1 layout against the WGSL's 0/1 and failed pipeline creation: Budokai 2, texmap1 only.)
inline std::uint32_t texture_layout_mask(std::uint32_t used_mask) {
  return texmap_popcount(used_mask) <= 1u ? 1u : used_mask;
}
inline std::uint32_t texmap_texture_binding(std::uint32_t used_mask, std::uint32_t t) {
  return texmap_popcount(used_mask) <= 1u ? 0u : 2u * t;
}

// ---- Plan records -----------------------------------------------------------------------------------------------
// One scissor rectangle in EFB pixels, half-open (x0, y0 inside, x1, y1 outside), the SDK's 342 origin bias already
// removed. x_off / y_off: the shift of the wrap-lattice tile it was cut from (a scissor box that wraps, or that its
// offset splits, gives several rectangles).
struct PlanScissorRect final {
  int x0{}, y0{}, x1{}, y1{};
  int x_off{}, y_off{};
};
static_assert(sizeof(PlanScissorRect) == 24u, "PlanScissorRect: six ints");

// The texture bound to one TEV texture map, for draws that read two or more different maps (e.g. movie frames with
// Y, U and V on maps 0-2, combined by the TEV); single-map draws use DrawPlan's flat tex_* fields. The data
// pointers are borrowed: the guest address resolver keeps ownership. address: guest address; size: bytes; format:
// GX texture format; data: host copy of the texels, available: bytes readable at data. The tlut_* fields are the
// palette of a colour-indexed format (tlut_format 0 IA8, 1 RGB565, 2 RGB5A3). sampler: this map's sampler (the
// same as DrawPlan::samplers[map]).
struct PlanTexture final {
  bool valid{};
  std::uint32_t address{}, size{}, format{};
  std::uint32_t width{}, height{};
  const void* data{};
  std::uint32_t available{};
  std::uint64_t host_serial{};  // not 0: the bytes are lent (ConsumedTexture), so a capture copies them at once
  bool has_tlut{};
  std::uint32_t tlut_address{}, tlut_format{}, tlut_entries{};
  const void* tlut_data{};
  std::uint32_t tlut_available{};
  // Hash of the texel bytes when the producer already knows it (0: unknown;
  // the uploader hashes the bytes itself).
  std::uint64_t content_hash{};
  PlanSampler sampler = {};
};

// A vector whose resize(n) leaves new elements uninitialized (resize(n, value) still fills): the decode thread writes
// every byte of the vertices it appends, so zero-filling them first was a wasted pass (decode_deferred_vertices).
template <class T, class A = std::allocator<T>>
struct DefaultInitAllocator : A {
  using A::A;
  DefaultInitAllocator() = default;
  template <class U> DefaultInitAllocator(const DefaultInitAllocator<U, typename std::allocator_traits<A>::template rebind_alloc<U>>& o) noexcept : A(o) {}
  template <class U> struct rebind {
    using other = DefaultInitAllocator<U, typename std::allocator_traits<A>::template rebind_alloc<U>>;
  };
  template <class U> void construct(U* p) noexcept(std::is_nothrow_default_constructible_v<U>) {
    ::new (static_cast<void*>(p)) U;
  }
  template <class U, class... Args> void construct(U* p, Args&&... args) {
    std::allocator_traits<A>::construct(static_cast<A&>(*this), p, std::forward<Args>(args)...);
  }
};
using PlanVertices = std::vector<float, DefaultInitAllocator<float>>;
// The plan's triangle-list indices: resize(n) does not zero either (every index is written right after; zeroing them
// first was 3% of the decode thread).
using PlanIndices = std::vector<std::uint16_t, DefaultInitAllocator<std::uint16_t>>;

// One planned draw: everything the GPU side needs, decoded from the GX state without any GPU API. ok false: the draw
// is skipped, skip_reason says why, nothing to submit.
struct DrawPlan final {
  bool ok{};
  bool culled{};  // intentional zero coverage, distinct from a failed plan
  std::uint8_t field_mask = 3u;  // BP 0x44. Bit 1 enables even EFB rows and bit 0 enables odd rows.
  const char* skip_reason{};
  PipelineKey pipeline = {};
  VertexShaderConstants constants = {};
  PixelShaderConstants pixel_constants{};
  PlanVertices vertices; // kVertexFloats per vertex, or compact (below); resize(n) does not zero (use resize(n, 0.f))
  // When set, `vertices` holds vertex_stride-byte CompactVertexLayout records
  // for pipeline.shader; otherwise the fixed kVertexStrideBytes layout.
  bool compact_vertices = false;
  std::uint32_t vertex_stride = kVertexStrideBytes;
  PlanIndices indices{};  // a triangle list into vertices
  std::uint32_t vertex_count{};
  // XF viewport (0x101A-0x101F: wd, ht, zRange, xOrig, yOrig, farZ), when captured.
  bool viewport_valid{};
  bool vertex_depth_range = false; // VS remap requires a unit GPU viewport range
  float viewport[6] = {};
  // Scissor offset (BP 0x59) in EFB pixels: the XF viewport origin carries it
  // (SDK default 342), so the EFB viewport is xOrig - wd - offset.
  float viewport_offset[2]{342.f, 342.f};
  // The draw's texture: map 0, or the one map it reads (the source of truth unless texmap_mask is set): primary.valid
  // when the draw is textured; its data / tlut_data are borrowed from the resolver; content_hash is the texel hash when
  // the producer knows it (0: the uploader hashes); has_tlut false: not colour-indexed, or no palette was found (the
  // decoder then uses its fallback); its sampler is that map's. The palette's guest address doubles as its cache key.
  PlanTexture primary{};
  // Bit t: textures[t] is read by an enabled stage. Set only when two or more maps are read; otherwise it stays 0
  // and the flat tex_* fields describe the draw's texture.
  std::uint32_t texmap_mask{};
  Slots<PlanTexture, 8> textures{};
  // Per texture map: its sampler (the flat texture's is primary.sampler) and TMEM record; per texcoord: the setup
  // unit's scales (to texdims z/w) and line / point offset enables.
  Slots<PlanSampler, 8> samplers{};
  Slots<PlanTmemUnit, 8> tmem{};
  Slots<PlanTexCoord, kMaxTexGens> texcoords{};
  // Scissor (BP 0x20 / 0x21, offset 0x59): valid when both box registers were written. At most 8 rectangles; the
  // GPU side submits the draw once per rectangle.
  bool scissor_valid{};
  std::uint8_t scissor_rect_count{};
  Slots<PlanScissorRect, 8> scissor_rects{};
  // PE control (BP 0x43): efb_pixel_format PixelFormat, efb_z_format DepthFormat, early_ztest PE control bit 6.
  bool pe_control_valid{};
  std::uint8_t efb_pixel_format{}, efb_z_format{}, early_ztest{};
  // The z-freeze reference plane this draw reads: z = zslope_f0 + zslope_dfdx * x + zslope_dfdy * y.
  bool zslope_valid{};
  float zslope_dfdx{}, zslope_dfdy{}, zslope_f0{};
  // Matrix-palette multi-draw (pipeline.shader.litchan[0].matrix_palette): index ranges of plan.indices drawn with
  // firstInstance = slot (filled by the submission side at finish). Empty for every other plan.
  struct SubDraw { std::uint32_t index_first = 0, index_count = 0, slot = 0; };
  std::vector<SubDraw> subdraws;
  std::uint32_t palette_slots = 0;  // slots in use (transformmatrices rows 0..3*palette_slots-1); 0 = no palette
  // matrix_palette == 2: 64 rows (vec4) per slot, uploaded right after `constants` (large uniform bind group)
  std::vector<float> palette_rows;
  // GPU vertex decode (nimbus/gxcore/gpu_decode.hpp): set when some of `vertices` are left for the GPU to write. Those
  // vertex ranges of `vertices` are then unwritten on the CPU side; the submission side uploads the batch instead.
  std::shared_ptr<struct GpuDecodeBatch> gpu_decode;
};

// ---- EFB copies -------------------------------------------------------------------------------------------------
// One EFB copy (the GXCopyTex / GXCopyDisp equivalent) as the sink reports it: resolve an EFB rectangle into the
// texture at a guest address, then clear if asked. Plain data, no render-sink types. Fields may only be appended.
struct EfbCopyCommand final {
  // dest_address: the guest destination, which identifies the copy texture. format: the GX texture format, with
  // 0x10 set for a depth copy and 0x20 for a channel pick; 0xF is a display (XFB) copy, which produces no texture
  // (only its clear matters). src_x .. height: the source rectangle in EFB pixels.
  std::uint32_t dest_address{}, byte_size{}, format{};
  std::uint32_t src_x{}, src_y{}, width{}, height{};
  // clear: clear the EFB after the copy, to colour clear_r .. clear_a (0-255, BP 0x4F / 0x50) and the raw 24-bit
  // depth clear_z (BP 0x51).
  bool clear{};
  std::uint32_t clear_r{}, clear_g{}, clear_b{}, clear_a{};
  std::uint32_t clear_z{};
  // PE write enables at copy time: a clear touches only the planes enabled here.
  bool color_update{true}, alpha_update{true}, depth_update{true};
  // Copy execute (BP 0x52). is_intensity: intensity format and auto conversion both on; gamma GammaCorrection;
  // gamma_rcp 1 / gamma.
  bool half_scale{}, clamp_top{}, clamp_bottom{};
  bool is_intensity{}, copy_to_xfb{};
  std::uint8_t gamma{};
  float gamma_rcp{1.f};
  bool apply_gamma{};
  // Vertical filter (BP 0x53 / 0x54): the seven raw taps (0-63, normally summing to 64), and the weights they reduce
  // to for the line above, the line itself and the line below. all_filter_coefs_needed: the lines above / below
  // contribute; filter_can_overflow: the weighted sum can pass 8 bits.
  Slots<std::uint8_t, 7> filter_w{};
  Slots<std::uint32_t, 3> filter_row{};
  bool all_filter_coefs_needed{}, filter_can_overflow{};
  // dest_stride_bytes: destination row pitch (BP 0x4D * 32), 0 tight (width * 2). xfb_height: display copy height
  // after vertical scaling, 0 height.
  std::uint32_t dest_stride_bytes{}, xfb_height{};
  // Copy execute bits 12-13 (GX_SetDispCopyFrame2Field): 0 every line, 2 the even lines only, 3 the odd lines only
  // (1 is not defined).
  std::uint8_t frame_to_field{};
  // The EFB's pixel format at the copy (PE control bits 0-2): 0 RGB8_Z24 and 2 RGB565_Z16 have no alpha plane (a copy
  // reads alpha 255), 1 RGBA6_Z24 keeps 6 bits of each channel, 3 Z24.
  std::uint8_t efb_pixel_format{};
  // The EFB's depth format at the copy (PE control bits 3-5): an RGB565_Z16 EFB's 16-bit depth code (EOP).
  std::uint8_t efb_z_format{};
};
static_assert(sizeof(EfbCopyCommand) == 104u, "EfbCopyCommand: 104 bytes");

// Pipeline key of the copy post-process (efb_copy_filter_wgsl). efb_has_alpha: the EFB format keeps alpha
// (RGBA6); reversed_depth: host depth is stored as 1 - z.
struct EfbCopyFilterKey final {
  bool is_depth_copy{}, is_intensity{}, scale_by_half{};
  bool all_copy_filter_coefs_needed{}, copy_filter_can_overflow{};
  bool apply_gamma{};
  bool efb_has_alpha{true}, reversed_depth{true};
};
static_assert(sizeof(EfbCopyFilterKey) == 8u, "EfbCopyFilterKey: eight flags");

// Uniforms of the copy post-process, laid out as the WGSL CopyFilterUniform that efb_copy_filter_wgsl
// declares (efb.cpp): filter_coefficients are coef_prev / coef_cur / coef_next, the weights of the line above, the
// line, the line below, then door_step (screen_door_step: 0, or the picture has a screen-door mask to blend); clamp_tb (texcoord clamp at the top and the bottom of the source) is a vec2f,
// so it sits on an 8-byte boundary; pixel_height is one source line in texcoord units. The WGSL struct rounds up to
// 56 bytes.
struct EfbCopyFilterUniforms final {
  float src_offset[2]{}, src_size[2]{};
  std::uint32_t filter_coefficients[3]{};
  std::uint32_t door_step{};
  float gamma_rcp{1.f};
  alignas(8) float clamp_tb[2]{};
  float pixel_height{};
};
static_assert(offsetof(EfbCopyFilterUniforms, src_size) == 8u && offsetof(EfbCopyFilterUniforms, filter_coefficients) == 16u,
              "EfbCopyFilterUniforms: WGSL CopyFilterUniform layout");
static_assert(offsetof(EfbCopyFilterUniforms, door_step) == 28u && offsetof(EfbCopyFilterUniforms, gamma_rcp) == 32u,
              "EfbCopyFilterUniforms: WGSL CopyFilterUniform layout");
static_assert(offsetof(EfbCopyFilterUniforms, clamp_tb) == 40u && offsetof(EfbCopyFilterUniforms, pixel_height) == 48u,
              "EfbCopyFilterUniforms: WGSL CopyFilterUniform layout");
static_assert(sizeof(EfbCopyFilterUniforms) == 56u, "EfbCopyFilterUniforms: 56 bytes, as the WGSL struct");

// ---- WGSL -------------------------------------------------------------------------------------------------------
// The WGSL module of a draw state (vs_main and fs_main) for the fixed vertex layout; the same key always gives the
// same bytes. GX clip z ([-w, 0]) is mapped to the host's reversed depth. Bind groups: 0 static, 1 the vertex
// constants (dynamic offset); then a TEV key takes 2 the pixel constants and 3 its texture / sampler pairs, any
// other key 2 its texture / sampler pairs.
std::string draw_shader_wgsl(const ShaderKey& key);
// compact_vertices: VertexIn declares only compact_vertex_layout inputs.
std::string draw_shader_wgsl(const ShaderKey& key, bool compact_vertices);
// Renderer-only mask variant; role 0 preserves the ordinary shader.
std::string draw_shader_wgsl(const ShaderKey& key, bool compact_vertices, std::uint8_t mask_role, bool surface_output = false);
// Generator choices a caller may make; the defaults give exactly the module the overloads above give (the window
// uses those). texgen_q_divide: a texture coordinate's s, t are divided by q wherever q can differ from 1 (an STQ
// texgen, or any texgen through the dual-texture post matrix) and q is not 0; at q == 0 they are used as they are
// (Dolphin's PixelShaderGen). Off: only STQ texgens divide, by max(q, 1e-6).
struct WgslOptions {
  bool texgen_q_divide = false;
  // Read the current stage's indirect result. A lone texture is bound at unit zero.
  bool indirect_bump_same_stage = false;
  bool indirect_texdims_by_unit = true;
  // TEV IND_CMD bit 19 (lb_utclod) does not drop the offset: the stage samples at the indirectly modified coordinate,
  // with the LOD from the unmodified one (libogc: "use unmodified texture coordinates for LOD computation"), through
  // textureSampleGrad. The window generator samples at the unmodified coordinate; Dolphin ignores the bit.
  bool indirect_utclod_lod_only = false;
  // Keep the color channels of a 565 target at their configured precision.
  bool efb_rgb565 = false;
  std::uint8_t field_mask = 3u;
  std::uint8_t efb_scale = 1u;
  std::uint32_t max_inter_stage_locations = 0;  // zero selects the window device limit
};
std::string draw_shader_wgsl(const ShaderKey& key, bool compact_vertices, const WgslOptions& options);
std::string draw_shader_wgsl(const ShaderKey& key, bool compact_vertices, std::uint8_t mask_role,
                             bool surface_output, const WgslOptions& options);
// The part of VertexShaderConstants the key's vertex shader can read: bytes [0, *end) except [*skip_begin, *skip_end)
// (the transform matrix rows when no palette, PNMTXIDX or texture-matrix index reads them; an empty skip otherwise).
// Its uniform struct declares only the members up to *end, so the bytes past it are never read either.
void vertex_uniform_reads(const ShaderKey& key, std::uint32_t* end, std::uint32_t* skip_begin, std::uint32_t* skip_end);
// (t820) the device's maxInterStageShaderVariables: below 16, cel / world-FX varyings follow the uv slots.
void set_max_inter_stage_locations(std::uint32_t n);

// Convert a finished fixed-layout plan to its compact layout in place.
void compact_plan_vertices(DrawPlan& plan);

// ---- EFB copy unit (efb.cpp) ------------------------------------------------------------------------------------
// Decoders the sink calls; none has side effects. A register flagged as never written decodes as its default.
// Array arguments are spelled as pointers: taps are 7 bytes, line weights 3 words, pixels 4 RGBA bytes.

// BP 0x53 / 0x54 into the seven filter taps.
void copy_filter_taps(std::uint32_t taps_0_3, bool taps_0_3_written, std::uint32_t taps_4_6, bool taps_4_6_written,
                      std::uint8_t* taps);
// Copy execute (BP 0x52) into the copy-execute fields of *out.
void decode_copy_execute(std::uint32_t upe, bool upe_valid, EfbCopyCommand* out);
// 1 / gamma of a copy-execute gamma code (GammaCorrection value; the reserved code as 2.2).
float gamma_rcp_from_enum(std::uint32_t gamma_code);
inline float gamma_rcp_from_enum(GammaCorrection code) {
  const std::uint32_t raw = static_cast<std::underlying_type_t<GammaCorrection>>(code);
  return gamma_rcp_from_enum(raw);
}

// Taps to line weights: the line above (taps 0-1), the line (2-4), the line below (5-6); then the two flags a copy
// derives from the weights.
void collapse_copy_filter_rows(const std::uint8_t* taps, std::uint32_t* rows_out);
bool copy_filter_can_overflow(const std::uint32_t* rows);
bool all_copy_filter_coefs_needed(const std::uint32_t* rows);

// The copy post-process module (7-tap vertical filter, gamma, intensity / YUV), separate from the draw modules.
// Group 0: binding 0 sampler, 1 source texture, 2 uniforms.
std::string efb_copy_filter_wgsl(const EfbCopyFilterKey& key);
// One EFB pixel in source texels for EfbCopyFilterUniforms::door_step: x in the high half, y in the low half, 8.8 fixed
// point. 0 (off) at one texel per pixel, where the copy's own weights already blend the mask as the hardware does.
std::uint32_t screen_door_step(float texels_x, float texels_y);

}  // namespace nimbus::gxcore
