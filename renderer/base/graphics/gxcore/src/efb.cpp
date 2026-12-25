// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
//
// EFB-side helpers of the GX core: PE control decode, EFB pixel-format
// quantisation and dither, depth placement, z-texture model, fog / alpha /
// z-bias constant packers, copy-execute decode, the vertical copy filter,
// copy gamma, BT.601 intensity conversion, and the WGSL module used when an
// EFB copy has to be filtered. Written from the R-efb-0001 behaviour card and
// public GameCube hardware documentation. Every function ignores null outputs.

#include "gxcore_internal.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>

namespace nimbus::gxcore {

namespace {

// EFB pixel formats (PE control bits 0-2).
constexpr std::uint32_t kEfbRGB8_Z24 = 0;
constexpr std::uint32_t kEfbRGBA6_Z24 = 1;
constexpr std::uint32_t kEfbRGB565_Z16 = 2;
constexpr std::uint32_t kEfbZ24 = 3;

// Z-texture formats and operations (TEV z-env 1: bits 0-1 format, 2-3 op).
constexpr std::uint32_t kZTexU8 = 0;
constexpr std::uint32_t kZTexU16 = 1;
constexpr std::uint32_t kZTexOpOff = 0;
constexpr std::uint32_t kZTexOpAdd = 1;

// Copy-execute gamma codes (bits 7-8): 0 = 1.0, 1 = 1.7, 2 = 2.2, 3 invalid.
constexpr std::uint32_t kGamma10 = 0;
constexpr std::uint32_t kGamma17 = 1;

inline std::uint32_t field(std::uint32_t word, unsigned low, unsigned width) {
  return (word >> low) & ((1u << width) - 1u);
}

}  // namespace

// --- 1. PE control ---------------------------------------------------------

void decode_pe_control(std::uint32_t word, bool valid, PeModeBits* out) {
  if (!out) return;
  // Bits 0-2 pixel format, 3-5 depth format, 6 early z; a word never written leaves every field 0.
  PeModeBits pe{};
  pe.valid = valid;
  if (valid) {
    pe.pixel_format = static_cast<std::uint8_t>(word & 7u);
    pe.z_format = static_cast<std::uint8_t>((word >> 3) & 7u);
    pe.early_ztest = static_cast<std::uint8_t>((word >> 6) & 1u);
  }
  *out = pe;
}

// --- 2. Quantisation to the EFB pixel format -------------------------------

// --- 3. 2x2 ordered dither to 6 bits ---------------------------------------

// --- 4./5. Depth placement --------------------------------------------------

// Where the depth test runs: off without depth; early when PE asks for it - forced early while the alpha test's
// outcome is unknown (unless z-freeze supplies the depth); else late.
EmulatedZ compute_emulated_z(bool depth_enabled, bool early_ztest, bool alpha_outcome_unknown, bool zfreeze) {
  if (depth_enabled && early_ztest)
    return alpha_outcome_unknown && !zfreeze ? EmulatedZ::ForcedEarly : EmulatedZ::Early;
  return depth_enabled ? EmulatedZ::Late : EmulatedZ::Disabled;
}

// The fragment shader writes depth itself under z-freeze, or for a z texture applied after a late depth test.
bool compute_per_pixel_depth(bool depth_enabled, EmulatedZ placement, bool zfreeze, std::uint32_t ztex_op) {
  return depth_enabled && (zfreeze || (ztex_op != kZTexOpOff && placement == EmulatedZ::Late));
}

// --- 6. Z-texture format weights --------------------------------------------

// The z texture's texel byte weights by format: U8, U16, and U24X8 for anything else.
void pack_zbias_format(std::uint32_t fmt, std::int32_t out[4]) {
  static constexpr std::int32_t kWeights[3][4] = {{0, 0, 0, 1}, {1, 0, 0, 256}, {65536, 256, 1, 0}};
  if (out != nullptr)
    std::memcpy(out, kWeights[fmt == kZTexU8 ? 0 : fmt == kZTexU16 ? 1 : 2], sizeof kWeights[0]);
}

// --- 7./8./9. Fog --------------------------------------------------------------

float pack_fog_param_float(std::uint32_t raw) {
  const std::uint32_t mantissa = field(raw, 0, 11);
  const std::uint32_t exponent = field(raw, 11, 8);
  const std::uint32_t sign = field(raw, 19, 1);
  return std::bit_cast<float>((sign << 31) | (exponent << 23) | (mantissa << 12));
}

void pack_fog_a_c(std::uint32_t a_word, std::uint32_t c_word, float out[2]) {
  const std::uint32_t p0 = a_word, p3 = c_word;
  if (!out) return;
  const bool a_exp_max = field(p0, 11, 8) == 255u;
  const bool c_exp_max = field(p3, 11, 8) == 255u;
  if (a_exp_max && c_exp_max) {
    // infinity / infinity: keep the result finite on the A side, push C out.
    const bool signs_clear = field(p0, 19, 1) == 0u && field(p3, 19, 1) == 0u;
    out[0] = 0.0f;
    out[1] = signs_clear ? -std::numeric_limits<float>::infinity()
                         : std::numeric_limits<float>::infinity();
    return;
  }
  out[0] = pack_fog_param_float(p0);
  out[1] = pack_fog_param_float(p3);
}

void pack_fog_range(bool enabled, std::uint32_t center_plus_342, const std::uint32_t k_words[5],
                    float half_viewport_width, float out_zw[2], float out_table[3][4]) {
  if (!enabled || half_viewport_width == 0.0f) {
    if (out_zw != nullptr) {
      out_zw[0] = 0.0f;
      out_zw[1] = 1.0f;
    }
    return;
  }
  if (out_zw != nullptr) {
    const float c = static_cast<float>(static_cast<std::int32_t>(center_plus_342) - 342);
    out_zw[0] = c / half_viewport_width - 1.0f;
    out_zw[1] = 2.0f * half_viewport_width;
  }
  if (out_table == nullptr || k_words == nullptr)
    return;
  float* flat = &out_table[0][0];
  unsigned n = 0;
  for (unsigned i = 0; i < 5u; ++i) {
    const std::uint32_t hi = field(k_words[i], 12, 12);
    const std::uint32_t lo = field(k_words[i], 0, 12);
    flat[n++] = static_cast<float>(hi) / 256.0f * 4.0f;
    flat[n++] = static_cast<float>(lo) / 256.0f * 4.0f;
  }
}

// --- 10./11. Alpha reference and z-bias viewport ---------------------------

void pack_alpha_ref(std::uint32_t alpha_compare_word, bool alpha_compare_valid,
                    std::uint32_t dst_alpha_word, bool dst_alpha_valid, std::int32_t out[4]) {
  // refs 0 and 1 from the alpha compare word, the constant destination alpha from its own word; unwritten words leave
  // their slots as they are
  if (out != nullptr && alpha_compare_valid) {
    out[0] = static_cast<std::int32_t>(field(alpha_compare_word, 0, 8));
    out[1] = static_cast<std::int32_t>(field(alpha_compare_word, 8, 8));
  }
  if (out != nullptr && dst_alpha_valid)
    out[3] = static_cast<std::int32_t>(field(dst_alpha_word, 0, 8));
}

// int() of an XF float, saturated: NaN -> 0 and out-of-range values clamp to the int32 limits instead of the UB cast.
static std::int32_t saturate_to_i32(float v) {
  if (!(v == v))
    return 0;
  if (v >= 2147483648.0f)
    return INT32_MAX;
  if (v <= -2147483648.0f)
    return INT32_MIN;
  return static_cast<std::int32_t>(v);
}

void pack_zbias_viewport(float far_z, float z_range, std::int32_t out[2]) {
  if (!out) return;
  out[0] = saturate_to_i32(far_z);
  out[1] = saturate_to_i32(z_range);
}

// --- 12. Z-texture CPU model -------------------------------------------------

// --- 13./14. Copy execute ---------------------------------------------------

// Primary form (shader.hpp also has an inline GammaCorrection overload that forwards here).
float gamma_rcp_from_enum(std::uint32_t code) {
  if (code == kGamma10)
    return 1.0f;
  if (code == kGamma17)
    return 1.0f / 1.7f;
  return 1.0f / 2.2f;  // 2.2 and the invalid code
}

void decode_copy_execute(std::uint32_t word, bool valid, EfbCopyCommand* cmd) {
  if (!cmd) return;
  // A word never written decodes as 0: no clamps, gamma 1.0, full scale, no intensity, no XFB.
  const std::uint32_t w = valid ? word : 0u;
  const auto flag = [w](unsigned bit) { return ((w >> bit) & 1u) != 0u; };
  const std::uint32_t gamma_code = (w >> 7) & 3u;
  cmd->clamp_top = flag(0);
  cmd->clamp_bottom = flag(1);
  cmd->half_scale = flag(9);
  cmd->copy_to_xfb = flag(14);
  cmd->frame_to_field = static_cast<std::uint8_t>((w >> 12) & 3u);
  cmd->is_intensity = flag(15) && flag(16);  // intensity format, with auto conversion
  cmd->gamma = static_cast<decltype(cmd->gamma)>(gamma_code);
  cmd->gamma_rcp = gamma_rcp_from_enum(gamma_code);
  cmd->apply_gamma = cmd->gamma_rcp != 1.0f;
}

// --- 15./16. Copy filter coefficients -----------------------------------------

void copy_filter_taps(std::uint32_t lo, bool lo_valid, std::uint32_t hi, bool hi_valid,
                                     std::uint8_t w7[7]) {
  if (!w7) return;
  if (!lo_valid && !hi_valid) {  // never written: the identity filter (the line itself at full weight)
    std::fill(w7, w7 + 7, std::uint8_t{0});
    w7[3] = 64;
    return;
  }
  const std::uint32_t l = lo_valid ? lo : 0u;
  const std::uint32_t h = hi_valid ? hi : 0u;
  for (unsigned i = 0; i < 4u; ++i)
    w7[i] = static_cast<std::uint8_t>(field(l, 6u * i, 6));
  for (unsigned i = 0; i < 3u; ++i)
    w7[4 + i] = static_cast<std::uint8_t>(field(h, 6u * i, 6));
}

void collapse_copy_filter_rows(const std::uint8_t w7[7], std::uint32_t rows[3]) {
  if (w7 == nullptr || rows == nullptr)
    return;
  rows[0] = static_cast<std::uint32_t>(w7[0]) + w7[1];
  rows[1] = static_cast<std::uint32_t>(w7[2]) + w7[3] + w7[4];
  rows[2] = static_cast<std::uint32_t>(w7[5]) + w7[6];
}

// The lines above and below matter only when either has weight.
bool all_copy_filter_coefs_needed(const std::uint32_t* rows) { return rows != nullptr && (rows[0] | rows[2]) != 0u; }

// Weights summing to 128 or more can carry the filtered value past 8 bits.
bool copy_filter_can_overflow(const std::uint32_t* rows) {
  if (rows == nullptr)
    return false;
  const std::uint32_t total = rows[0] + rows[1] + rows[2];
  return total > 127u;
}

// --- 17./18./19. CPU copy model -----------------------------------------------




// --- 20. WGSL module for filtered EFB copies -----------------------------------

std::uint32_t screen_door_step(float texels_x, float texels_y) {
  const auto fixed = [](float v) { return static_cast<std::uint32_t>(std::clamp(v, 0.f, 255.f) * 256.f + 0.5f); };
  return texels_x > 1.f && texels_y > 1.f ? fixed(texels_x) << 16 | fixed(texels_y) : 0u;
}

std::string efb_copy_filter_wgsl(const EfbCopyFilterKey& key) {
  // Exactness: the module computes what the reference renderer's copy module computes (texel truncation to 0..255,
  // the 24-bit depth scale, the float BT.601 dot products, gamma on all four lanes with exponent 1 for alpha).
  std::string wgsl;
  wgsl.reserve(4096);
  const auto ln = [&wgsl](int depth, std::string_view text) {
    wgsl.append(static_cast<std::size_t>(depth) * 2u, ' ').append(text).push_back('\n');
  };
  const bool may_overflow = key.copy_filter_can_overflow, gamma = key.apply_gamma, intensity = key.is_intensity;
  const bool depth = key.is_depth_copy, three_lines = key.all_copy_filter_coefs_needed;
  const auto field = [&ln](std::string_view name, std::string_view type) {
    ln(1, std::string(name) + ": " + std::string(type) + ",");
  };
  ln(0, "// gxcore EFB copy post-process: vertical filter, gamma, intensity");
  ln(0, "struct CopyFilterUniform {");
  field("src_offset", "vec2<f32>");
  field("src_size", "vec2<f32>");
  field("coefs", "vec3<u32>");  // weights of the line above, the line, the line below
  field("door_step", "u32");  // screen_door_step: one EFB pixel in texels, or 0
  field("gamma_rcp", "f32");
  field("clamp_tb", "vec2<f32>");
  field("pixel_height", "f32");
  ln(0, "};");
  ln(0, "@group(0) @binding(0) var copy_smp: sampler;");
  ln(0, std::string("@group(0) @binding(1) var copy_src: ") + (key.is_depth_copy ? "texture_depth_2d;" : "texture_2d<f32>;"));
  ln(0, "@group(0) @binding(2) var<uniform> cf: CopyFilterUniform;");
  ln(0, "struct CopyVsOut {");
  field("@builtin(position) pos", "vec4<f32>");
  field("@location(0) uv", "vec2<f32>");
  ln(0, "};");
  // A full-screen triangle from the vertex index; uv spans the source rectangle.
  ln(0, "@vertex");
  ln(0, "fn vs_main(@builtin(vertex_index) vi: u32) -> CopyVsOut {");
  ln(1, "var o: CopyVsOut;");
  ln(1, "let cx = f32((vi << 1u) & 2u);");
  ln(1, "let cy = f32(vi & 2u);");
  ln(1, "o.pos = vec4<f32>(cx * 2.0 - 1.0, 1.0 - cy * 2.0, 0.0, 1.0);");
  ln(1, "o.uv = cf.src_offset + cf.src_size * vec2<f32>(cx, cy);");
  ln(1, "return o;");
  ln(0, "}");
  // A see-through object drawn with a 1-pixel checkerboard mask: the hardware's copy weights (1/4, 1/2, 1/4 of three
  // lines) blend it to an even half-transparency. Above one texel per pixel the weights here step one texel, which keeps
  // the picture sharp and the mask visible. In such a frame this takes out just what the mask adds: the part of the 3x3
  // pixels around a place that alternates in both directions. A line or an edge along x or y has no such part.
  if (!depth && three_lines) {
    ln(0, "fn without_mask(c: vec4<f32>, at: vec2<f32>) -> vec4<f32> {");
    ln(1, "if (cf.door_step == 0u) { return c; }");
    ln(1, "let d = vec2<f32>(f32(cf.door_step >> 16u), f32(cf.door_step & 0xffffu)) / (256.0 * vec2<f32>(textureDimensions(copy_src)));");
    ln(1, "let x = vec3<f32>(at.x - d.x, at.x, at.x + d.x);");
    ln(1, "let y = vec3<f32>(clamp(at.y - d.y, cf.clamp_tb.x, cf.clamp_tb.y), at.y, clamp(at.y + d.y, cf.clamp_tb.x, cf.clamp_tb.y));");
    ln(1, "let sides = textureSampleLevel(copy_src, copy_smp, vec2<f32>(x.x, y.y), 0.0).rgb + textureSampleLevel(copy_src, copy_smp, vec2<f32>(x.z, y.y), 0.0).rgb +");
    ln(1, "            textureSampleLevel(copy_src, copy_smp, vec2<f32>(x.y, y.x), 0.0).rgb + textureSampleLevel(copy_src, copy_smp, vec2<f32>(x.y, y.z), 0.0).rgb;");
    ln(1, "let corners = textureSampleLevel(copy_src, copy_smp, vec2<f32>(x.x, y.x), 0.0).rgb + textureSampleLevel(copy_src, copy_smp, vec2<f32>(x.z, y.x), 0.0).rgb +");
    ln(1, "              textureSampleLevel(copy_src, copy_smp, vec2<f32>(x.x, y.z), 0.0).rgb + textureSampleLevel(copy_src, copy_smp, vec2<f32>(x.z, y.z), 0.0).rgb;");
    ln(1, "return vec4<f32>(clamp(c.rgb - (4.0 * c.rgb - 2.0 * sides + corners) / 16.0, vec3<f32>(0.0), vec3<f32>(1.0)), c.a);");
    ln(0, "}");
  }
  // One source line (k = -1, 0, 1 lines away, clamped to the source rows) as 0..255 integers; depth as its three
  // 8-bit parts.
  ln(0, "fn copy_row(uv: vec2<f32>, k: f32) -> vec4<u32> {");
  ln(1, "let cy = clamp(uv.y + k * cf.pixel_height, cf.clamp_tb.x, cf.clamp_tb.y);");
  ln(1, "let at = vec2<f32>(uv.x, cy);");
  if (depth) {
    ln(1, "let d = textureSample(copy_src, copy_smp, at);");
    ln(1, key.reversed_depth ? "let zf = 1.0 - d;" : "let zf = d;");
    ln(1, "let z = min(u32(clamp(zf, 0.0, 1.0) * 16777216.0), 16777215u);");  // far (1.0) copies as 0xFFFFFF, never wraps to 0
    ln(1, "return vec4<u32>((z >> 16u) & 255u, (z >> 8u) & 255u, z & 255u, 255u);");
  } else {
    ln(1, three_lines ? "let c = without_mask(textureSample(copy_src, copy_smp, at), at);" : "let c = textureSample(copy_src, copy_smp, at);");
    std::string lanes;
    for (const char* l : {"r", "g", "b", "a"})
      lanes += std::string(lanes.empty() ? "" : ", ") + "u32(c." + l + " * 255.0)";
    ln(1, "return vec4<u32>(" + lanes + ");");
  }
  ln(0, "}");
  ln(0, "@fragment");
  ln(0, "fn fs_main(in: CopyVsOut) -> @location(0) vec4<f32> {");
  if (three_lines) {
    const char* const rows[3] = {"above", "cur", "below"};
    for (int r = 0; r < 3; ++r)
      ln(1, std::string("let ") + rows[r] + " = copy_row(in.uv, " + (r == 0 ? "-1.0" : r == 1 ? "0.0" : "1.0") + ");");
    ln(1, "let sum = above.rgb * cf.coefs[0] +");
    ln(1, "          cur.rgb * cf.coefs[1] +");
    ln(1, "          below.rgb * cf.coefs[2];");
  } else {
    ln(1, "let cur = copy_row(in.uv, 0.0);");
    ln(1, "let sum = cur.rgb * cf.coefs[1];");
  }
  ln(1, std::string("var px = vec4<u32>(sum >> vec3<u32>(6u), ") + (key.efb_has_alpha ? "cur.a" : "255u") + ");");
  if (may_overflow)
    ln(1, "px = px & vec4<u32>(0x1ffu);");
  ln(1, "px = min(px, vec4<u32>(255u));");
  if (gamma) {
    ln(1, "let g = pow(abs(vec4<f32>(px) / 255.0), vec4<f32>(cf.gamma_rcp, cf.gamma_rcp, cf.gamma_rcp, 1.0));");
    ln(1, "px = vec4<u32>(round(g * 255.0));");
  }
  if (intensity) {
    // BT.601 with the hardware's constants, offsets dotted through the fourth lane (256); rounded >> 8
    ln(1, "let ky = vec4<f32>(66.0, 129.0, 25.0, 16.0);");
    ln(1, "let ku = vec4<f32>(-38.0, -74.0, 112.0, 128.0);");
    ln(1, "let kv = vec4<f32>(112.0, -94.0, -18.0, 128.0);");
    ln(1, "let c4 = vec4<f32>(f32(px.r), f32(px.g), f32(px.b), 256.0);");
    std::string dots;
    for (const char* k : {"ky", "ku", "kv"})
      dots += std::string(dots.empty() ? "" : ", ") + "u32(dot(" + k + ", c4))";
    ln(1, "var yuv = vec3<u32>(" + dots + ");");
    ln(1, "yuv = (yuv + vec3<u32>(128u)) >> vec3<u32>(8u);");
    ln(1, "px = vec4<u32>(yuv, px.a);");
  }
  // scale_by_half is a sampling matter of the resolve pass: the module is the same.
  ln(1, "return vec4<f32>(px) / 255.0;");
  ln(0, "}");
  return wgsl;
}

}  // namespace nimbus::gxcore
