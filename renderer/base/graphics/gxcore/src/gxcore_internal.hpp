// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Private header of the GX core: helpers shared by more than one core translation unit. Only the core's .cpp files
// include it; it is not installed and has no ABI promise. Outside code uses the public headers (gxcore.hpp,
// shader.hpp, counters.hpp). Every function declared here is defined in exactly one unit; the expected homes
// (from the gap cards) are:
//   tev.cpp        tev_fragment, the TEV / konst / swap / indirect CPU models
//   wgsl_pixel.cpp fog_wgsl
//   lighting.cpp   lighting_fn, channel_lit_path
//   texture.cpp    sampler decode and software sampling helpers, the TMEM model (incl. the overlaps methods)
//   raster.cpp     logic op, scissor, z slope and screen mapping, projection / viewport packing, line and point
//                  size, CPU line/point expansion
//   efb.cpp        PE control, EFB quantisation and dither, depth placement, z texture, fog / alpha packing
//   clipper.cpp    the clipper CPU model
// bits, emit and emitf are defined inline here. Parameter names below are descriptive only; the definitions may
// name their parameters as they like (types and order are the contract).
#include "nimbus/gxcore/gxcore.hpp"
#include "nimbus/gxcore/shader.hpp"

#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace nimbus::gxcore {

namespace ar = ::nimbus::aurora_recomp;

// ---- Bit fields ---------------------------------------------------------------------------------------------------
// The `width`-bit field of `word` whose lowest bit is `lsb` (lsb < 32).
inline constexpr std::uint32_t bits(std::uint32_t word, std::uint32_t width, std::uint32_t lsb) {
  return width >= 32u ? word >> lsb : (word >> lsb) & ((1u << width) - 1u);
}

// ---- WGSL text ----------------------------------------------------------------------------------------------------
inline void emit(std::string& code, const char* text) { code += text; }

// printf-style append. Formats into a 512-byte buffer; longer text is formatted a second time straight into `code`.
#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 2, 3)))
#endif
inline void emitf(std::string& code, const char* format, ...) {
  va_list first, second;  // the second pass, for text past the stack buffer
  va_start(first, format);
  va_copy(second, first);
  char stack_text[512];
  const int length = std::vsnprintf(stack_text, sizeof stack_text, format, first);
  va_end(first);
  if (length > 0) {
    const auto n = static_cast<std::size_t>(length);
    if (n < sizeof stack_text) {
      code.append(stack_text, n);
    } else {
      const std::size_t start = code.size();
      code.resize(start + n + 1u);  // room for vsnprintf's terminator, cut off again below
      std::vsnprintf(code.data() + start, n + 1u, format, second);
      code.resize(start + n);
    }
  }
  va_end(second);
}

// ---- Shader emitters shared across units --------------------------------------------------------------------------
// The TEV fragment body: stages, final register, alpha test, depth, z texture, fog hook, dither, logic-op help.
void tev_fragment(std::string& code, const ShaderKey& shader, std::uint8_t mask_role = 0, bool surface_output = false,
                  const WgslOptions& options = {});
// Texgen i's s, t from the interpolated coordinate `uv` (a vec3f expression), as WgslOptions asks; with the default
// options, the window's text (`paren`: the STQ quotient in parentheses, as the indirect setup writes it).
void emit_field_mask(std::string& out, const WgslOptions& options);
// Only regular ST coordinates without a post matrix have a spare third lane.
// All texgens must finish before the vertex stage can reuse that lane.
inline bool can_tag_uv(const ShaderKey& key, std::uint32_t i) {
  return key.textured && !key.dualtex_enabled && i < key.num_tex_gens && i < kMaxTexGens &&
         key.tex_gens[i].texgentype == static_cast<std::uint8_t>(TexGenType::Regular) &&
         key.tex_gens[i].projection == 0u;
}

std::string texgen_st(const ShaderKey& key, std::uint32_t i, const std::string& uv, const WgslOptions& options, bool paren);
// GX fog applied to PREV.rgb after the alpha test.
void fog_wgsl(std::string& code, const ShaderKey& shader);
// The lighting function of color channel `channel`.
void lighting_fn(std::string& code, const ShaderKey& shader, std::uint32_t channel);
// Whether `channel` takes the lit path (lighting enabled and handled), i.e. its WGSL calls the lighting function.
bool channel_lit_path(const ShaderKey& shader, unsigned channel);

// With direct, unlit colors, interpolate in the byte domain. The vertex
// stage must leave the normalized colors intact until after texgen.
inline bool use_byte_colors(const ShaderKey& key) {
  if (key.litchan[0].cel) return false;
  for (unsigned i = 0; i < 4; ++i)
    if (key.litchan[i].enablelighting) return false;
  return true;
}

// ---- Texture units (texture.cpp) ----------------------------------------------------------------------------------
// The sampler of TX_SETMODE0 / TX_SETMODE1 (pass 0 for a word never written: clamp, nearest, no mips); `written`:
// either word was.
PlanSampler sampler_from_modes(std::uint32_t mode0, std::uint32_t mode1, bool written);

// TMEM: 1 MiB in 32-byte lines, an even and an odd bank of 512 KiB.
inline constexpr std::uint32_t kTmemLineSize{32u};
inline constexpr std::uint32_t kTmemSize{1u << 20};

// One texture map's TMEM inputs: its TX_SETIMAGE1 / TX_SETIMAGE2 words (0 when unwritten) and the size of the
// texture bound to it (0 x 0: none), with its mip and RGBA8 flags.
struct TmemMap {
  std::uint32_t image1{}, image2{};
  bool image1_written{}, image2_written{};
  std::uint32_t fit_w{}, fit_h{};
  bool mipmapped{}, rgba8{};
};
// The TMEM records (PlanTmemUnit) of the maps in `used` (bit t: map t); records of other maps are not touched.
void plan_tmem_residency(const TmemMap (&maps)[8], std::uint32_t used, PlanTmemUnit (&out)[8]);

// ---- Logic op -----------------------------------------------------------------------------------------------------
// Whether blending reproduces `op` exactly; whether the fragment shader must help (clear, set, invert, inverted
// copy); and the blend setup of `key` that approximates it.
bool logic_op_approx_is_exact(LogicOp op);
bool logic_op_approx_wants_shader_help(LogicOp op);
void blend_for_logic_op(LogicOp op, PipelineKey* key);

// ---- Scissor ------------------------------------------------------------------------------------------------------
struct ScissorSpan {
  int offset{}, start{}, end{};
};
// Up to `capacity` half-open EFB rectangles from the scissor top-left, bottom-right and offset BP words; 0 when the
// box is inverted on either axis.
std::uint32_t scissor_rects_from_bp(std::uint32_t top_left, std::uint32_t bottom_right, std::uint32_t offset_word,
                                    PlanScissorRect* rects, std::uint32_t capacity);

// ---- PE and depth -------------------------------------------------------------------------------------------------
// PE control (BP 0x43) decoded: pixel_format a PixelFormat value, z_format a DepthFormat value.
struct PeModeBits {
  bool valid{};
  std::uint8_t pixel_format{}, z_format{}, early_ztest{};
};
void decode_pe_control(std::uint32_t word, bool written, PeModeBits* pe);
// Where the depth test runs; alpha_unknown: whether the alpha test can discard is not known up front.
EmulatedZ compute_emulated_z(bool depth_enabled, bool early_bit, bool alpha_unknown, bool frozen);
// Whether depth is written per pixel (z-freeze, or a z texture applied late); ztex_op is a ZTexOp value.
bool compute_per_pixel_depth(bool depth_enabled, EmulatedZ placement, bool frozen, std::uint32_t ztex_op);
// Per-format weights (format: ZTexFormat value) that turn a raw z-texture texel into its depth contribution.
void pack_zbias_format(std::uint32_t format, std::int32_t weights[4]);

// ---- Pixel shader constants ---------------------------------------------------------------------------------------
// A BP fog parameter word (11-bit mantissa, 8-bit exponent, sign) as a float.
float pack_fog_param_float(std::uint32_t word);
// Fog A and C (fogf.xy), including the infinity-over-infinity case.
void pack_fog_a_c(std::uint32_t a_word, std::uint32_t c_word, float fogf_xy[2]);
// Fog range adjustment: center / width (fogf.zw; off: 0 / 1) and the 10-entry K table (3 x vec4).
void pack_fog_range(bool enabled, std::uint32_t center_word, const std::uint32_t k[5], float half_width,
                    float fogf_zw[2], float table[3][4]);
// Z bias viewport words: far z and z range (zbias1: four words).
void pack_zbias_viewport(float far_plane, float depth_range, std::int32_t* zbias1);
// Alpha compare references and the destination alpha constant (refs: four words).
void pack_alpha_ref(std::uint32_t alpha_func_word, bool alpha_func_written, std::uint32_t dst_alpha_word,
                    bool dst_alpha_written, std::int32_t* refs);

// ---- Z slope and screen mapping -----------------------------------------------------------------------------------
// Depth plane of a triangle given as three screen-space (x, y, z) points (nine floats); false when it has no area.
bool calculate_z_slope(const float* tri_xyz, float* slope_x, float* slope_y, float* origin);
// One object-space position to screen (x, y, z): through the current position matrix (current_matrix) or the
// three XF matrix rows from row_base, then the projection, the viewport and the offset.
void transform_to_screen(const float position[3], const VertexShaderConstants& vs, bool current_matrix,
                         std::uint32_t row_base, const float vp[6], float offset_x, float offset_y,
                         float screen[3]);

// ---- Vertex shader constants --------------------------------------------------------------------------------------
// Whether the vertex shader remaps depth itself (the GPU viewport then keeps a unit depth range).
bool use_vertex_depth_range(float depth_range, float far_plane, bool late_ztex);
// Projection rows (four vec4) from the XF projection type (0 perspective, 1 orthographic) and its 6 raw values.
void pack_projection_matrix(std::uint32_t kind, const float* values, float (*rows)[4]);
// Pixel-center correction (pcc, four floats) and viewport size (two floats) constants from the six viewport values.
void pack_viewport_constants(const float* vp, bool depth_in_shader, float* pcc,
                             float* viewport_xy);

// ---- Lines and points ---------------------------------------------------------------------------------------------
// The LP size word decoded. line_half_px / point_half_px: half the line width / point size in EFB pixels (size / 12);
// line_tex_off / point_tex_off: the texcoord offset across a line / point, 1/16 steps; line_tex_mask /
// point_tex_mask bit t: texcoord t takes the line / point offset; adjust_aspect: LP size bit 22.
struct LpSize {
  float line_half_px{}, point_half_px{};
  float line_tex_off{}, point_tex_off{};
  std::uint8_t line_tex_mask{}, point_tex_mask{};
  std::uint8_t adjust_aspect{};
};
// The line / point size (SU_LPSIZE, BP 0x22) and the per-texcoord offset enables, from the BP register file.
void decode_lp_size(const std::uint32_t* bp_values, const bool* bp_written, std::uint32_t texgens, LpSize* lp);
// One texcoord's SU scale words (S and T); with neither written: scale 1, every flag 0, valid false.
void decode_tex_coord(std::uint32_t s_word, bool s_written, std::uint32_t t_word, bool t_written,
                      PlanTexCoord* coord);
// A line, line-strip or point plan expanded on the CPU into a triangle list in the fixed vertex layout, from its
// constants, viewport, texgen count and texcoord scales: its vertices, vertex count and indices are replaced. use_pn:
// every vertex takes the current position matrix (no PNMTXIDX bytes). False when not a line or point kind.
bool expand_line_point_cpu(std::uint32_t primitive, const LpSize& lp, bool use_pn, DrawPlan& plan);

}  // namespace nimbus::gxcore
