// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
//
// Integer TEV fragment stage. Combiners emit WGSL that stays in signed
// 32-bit lanes (vec3i / i32, 0-255 colours). Shift counts are unsigned and
// the same width as the value (vec3u or u32). A register write rebuilds the
// whole vec4i: WGSL will not assign a multi-lane swizzle.
//
// Locals of the fragment body:
//   prev, c0, c1, c2      the TEV registers (start: the colour constants)
//   ras, rawtex, tex      the stage's rasterised colour, raw and swapped texel
//   konst                 the stage's konstant colour
//   comb_a .. comb_d      the stage's four combiner inputs
// Colour inputs 0-15: prev, prev.aaa, c0, c0.aaa, c1, c1.aaa, c2, c2.aaa,
// tex, tex.aaa, ras, ras.aaa, 255, 128, konst, 0. Alpha inputs 0-7: prev, c0,
// c1, c2, tex, ras, konst, 0.
//
// Exactness: the module must compute what the reference renderer's module
// computes. Every float expression (texture coordinates, fixed-point
// conversions, depth, fog, output scaling) keeps the reference's operands and
// order; the integer combiner keeps its exact form as well.

#include "gxcore_internal.hpp"
#include "../../../include/nimbus/dev_env.hpp"   // 2.2 NOPROF: dev / capture / profiling switches, NULL in a final release renderer

#include <algorithm>
#include <array>
#include <bit>
#include <cstdlib>
#include <string>
#include <string_view>

namespace nimbus::gxcore {

std::string texgen_st(const ShaderKey& key, std::uint32_t i, const std::string& uv, const WgslOptions& options, bool paren) {
  const bool stq = i < kMaxTexGens && key.tex_gens[i].projection != 0u;
  // (an ST texgen with no post matrix has q == 1; no texgen at all reads texcoord 0 as it is)
  if (!options.texgen_q_divide || i >= kMaxTexGens || (!stq && key.dualtex_enabled == 0u)) {
    if (!stq) return uv + ".xy";
    const std::string quotient = uv + ".xy / max(" + uv + ".z, 1e-6)";
    return paren ? "(" + quotient + ")" : quotient;
  }
  return "select(" + uv + ".xy / " + uv + ".z, " + uv + ".xy, " + uv + ".z == 0.0)";
}

namespace {

// Konst fractions 8/8 down to 1/8 of full scale: 255 down in steps of 32, and from one half (128, not the 127.5
// round) down in steps of 32.
constexpr std::array<std::int32_t, 8> kKonstFraction = [] {
  std::array<std::int32_t, 8> v{};
  for (int i = 0; i < 8; ++i) v[i] = i < 4 ? 255 - 32 * i : 128 - 32 * (i - 4);
  return v;
}();
constexpr const char* kTevReg[4] = {"prev", "c0", "c1", "c2"};
constexpr char kLane[4] = {'r', 'g', 'b', 'a'};

// One line of the fragment body (one indent).
void line(std::string& code, std::string_view text) { code.append("    ").append(text).push_back('\n'); }

std::string num(std::uint32_t v) { return std::to_string(v); }

// The same integer three times, as a vec3i constructor ("vec3i(v,v,v)").
std::string splat3(int v) {
  const std::string s = std::to_string(v);
  return "vec3i(" + s + "," + s + "," + s + ")";
}
std::string splat4(int v) {
  const std::string s = std::to_string(v);
  return "vec4i(" + s + "," + s + "," + s + "," + s + ")";
}

// Four lane selectors as a swizzle.
std::string swizzle(const std::uint8_t* sel) {
  std::string s(4, 'r');
  for (int i = 0; i < 4; ++i)
    s[static_cast<std::size_t>(i)] = kLane[sel[i] & 3u];
  return s;
}

// Konst colour selector (0-31): 0-7 the fractions above, 8-11 zero, 12-15 a whole kcolor register, 16-31 one lane
// (r, g, b, a by groups of four) of register sel & 3 broadcast to the three colour lanes.
std::string konst_color(unsigned sel) {
  if (sel < 8u) return splat3(kKonstFraction[sel]);
  if (sel < 12u) return splat3(0);
  const std::string reg = "psc.kcolors[" + num(sel & 3u) + "].";
  if (sel < 16u) return reg + "rgb";
  return reg + std::string(3, kLane[(sel - 16u) >> 2]);
}
std::string konst_alpha(unsigned sel) {
  if (sel < 8u) return std::to_string(kKonstFraction[sel]);
  if (sel < 16u) return "0";
  return "psc.kcolors[" + num(sel & 3u) + "]." + kLane[(sel - 16u) >> 2];
}

std::string color_input(unsigned sel) {
  if (sel < 12u) {
    static constexpr const char* kSrc[6] = {"prev", "c0", "c1", "c2", "tex", "ras"};
    return std::string(kSrc[sel >> 1]) + ((sel & 1u) != 0u ? ".aaa" : ".rgb");
  }
  if (sel == 12u) return splat3(255);
  if (sel == 13u) return splat3(128);
  if (sel == 14u) return "konst.rgb";
  return splat3(0);
}
std::string alpha_input(unsigned sel) {
  static constexpr const char* kSrc[7] = {"prev", "c0", "c1", "c2", "tex", "ras", "konst"};
  return sel < 7u ? std::string(kSrc[sel]) + ".a" : std::string("0");
}

bool reads_color(const TevStageKey& st, std::uint8_t sel) {
  return st.cc_a == sel || st.cc_b == sel || st.cc_c == sel || st.cc_d == sel;
}
bool reads_alpha(const TevStageKey& st, std::uint8_t sel) {
  return st.ac_a == sel || st.ac_b == sel || st.ac_c == sel || st.ac_d == sel;
}

// " << n" / " >> n" for a colour lane set (vec3u count) or a single lane (u32 count).
std::string shifted(bool rgb, const char* op, unsigned n) {
  std::string s = std::string(" ") + op + " ";
  return rgb ? s + "vec3u(" + num(n) + "u)" : s + num(n) + "u";
}
std::string paren(std::string_view inner) { return "(" + std::string(inner) + ")"; }

// The GX regular combiner on the colour lanes (rgb) or the alpha lane:
//   lerp = (a << 8) + (b - a) * (c + (c >> 7))         c + c/128 lets 255 weigh as 256
//   x2 / x4: the lerp and (d + bias) shift up by 1 / 2, the lerp takes its round (+128, +127 when subtracting)
//   /2: no round, the result shifts down by 1 at the end
//   result = (d + bias) +/- (lerp >> 8)
std::string combine_stage_math(bool rgb, unsigned bias, unsigned op, unsigned scale) {
  const auto input = [rgb](char which) {
    std::string v = "comb_";
    v += which;
    v += rgb ? ".rgb" : ".a";
    return v;
  };
  const bool half = scale == 3u;
  const unsigned up = scale == 1u ? 1u : scale == 2u ? 2u : 0u;
  const bool subtract = op == 1u;
  std::string lerp = "(" + paren(input('a') + shifted(rgb, "<<", 8)) + " + " +
                     paren(input('b') + " - " + input('a')) + " * " +
                     paren(input('c') + " + " + paren(input('c') + shifted(rgb, ">>", 7))) + ")";
  if (!half) {
    const std::string round = subtract ? " + 127" : " + 128";
    lerp = up != 0u ? paren(paren(lerp + shifted(rgb, "<<", up)) + round) : paren(lerp + round);
  }
  lerp = paren(lerp + shifted(rgb, ">>", 8));
  std::string base = input('d');
  if (bias == 1u) base += " + 128";
  else if (bias == 2u) base += " - 128";
  base = paren(base);
  if (!half && up != 0u)
    base = paren(base + shifted(rgb, "<<", up));
  std::string sum = paren(base + (subtract ? " - " : " + ") + lerp);
  return half ? paren(sum + shifted(rgb, ">>", 1)) : sum;
}

// The compare combiner (bias 3): d + (a OP b ? c : 0), OP greater (op 0) or equal (op 1), comparing the red lane, the
// red-green pair or the red-green-blue triple as one number (scale 0-2), or each lane alone (scale 3: per colour lane,
// or the alpha lane).
std::string compare_combine(bool rgb, std::uint8_t op, std::uint8_t mode) {
  const char* const cmp = op == 1u ? " == " : " > ";
  const std::string d = rgb ? "comb_d.rgb" : "comb_d.a";
  const auto packed = [](char which, unsigned lanes) {
    const std::string v = std::string("comb_") + which;
    std::string s = v + ".r";
    if (lanes > 1u) s += " + " + v + ".g*256";
    if (lanes > 2u) s += " + " + v + ".b*65536";
    return lanes > 1u ? paren(s) : s;
  };
  std::string test;
  if (mode < 3u) {
    test = paren(packed('a', mode + 1u) + cmp + packed('b', mode + 1u));
  } else if (rgb) {
    // per lane: the test as a 0 / 1 mask built from sign()
    if (op == 1u)
      return paren(d + " + (" + splat3(1) + " - sign(abs(comb_a.rgb - comb_b.rgb))) * comb_c.rgb");
    return paren(d + " + max(sign(comb_a.rgb - comb_b.rgb), " + splat3(0) + ") * comb_c.rgb");
  } else {
    test = paren(std::string("comb_a.a") + cmp + "comb_b.a");
  }
  return paren(d + " + select(" + (rgb ? splat3(0) : std::string("0")) + ", " + (rgb ? "comb_c.rgb" : "comb_c.a") +
               ", " + test + ")");
}

// Alpha test term: prev.a against a reference by compare code 0-7 (never, <, ==, <=, >, !=, >=, always).
std::string alpha_test_term(std::uint8_t code, const char* ref) {
  static constexpr const char* kOp[8] = {nullptr, " < ", " == ", " <= ", " > ", " != ", " >= ", nullptr};
  if (code == 0u) return "(false)";
  if (code >= 7u) return "(true)";
  return std::string("(prev.a") + kOp[code] + ref + ")";
}

// Whether any indirect state is live: a used indirect stage, or a stage with an indirect flag.
// An indirect lookup samples a texture map; with no resolved texture (key.textured is 0) the WGSL has no tex0
// binding to sample and no texture map is uploaded, so indirect state left on an untextured draw is inert.
bool indirect_live(const ShaderKey& key) {
  if (key.textured == 0u || key.num_tex_gens == 0u)
    return false;
  if (key.n_indirect_stages_used != 0u)
    return true;
  for (std::uint32_t s = 0; s < key.num_tev_stages && s < kMaxTevStages; ++s) {
    const TevStageKey& st = key.tev_stages[s];
    if ((st.ind_active | st.ind_addprev | st.ind_sw | st.ind_tw) != 0u)
      return true;
  }
  return false;
}


// The textureSample of one map at `coord`, scaled to 0..255 integers, into rawtex (inside its own block).
std::string sample_block(std::string_view coord, std::uint32_t unit) {
  const std::string u = num(unit);
  return "{ let uv = " + std::string(coord) + "; rawtex = vec4i(round(textureSample(tex" + u + ", samp" + u +
         ", uv) * 255.0)); }";
}
// As sample_block, with the LOD from another coordinate (its screen-space derivatives).
std::string sample_grad_block(std::string_view coord, std::string_view lod_coord, std::uint32_t unit) {
  const std::string u = num(unit);
  return "{ let uv = " + std::string(coord) + "; let uv_lod = " + std::string(lod_coord) +
         "; let uv_dx = dpdx(uv_lod); let uv_dy = dpdy(uv_lod); rawtex = vec4i(round(textureSampleGrad(tex" + u + ", samp" + u +
         ", uv, uv_dx, uv_dy) * 255.0)); }";
}

// Indirect setup: the fixed-point (S17.7) texel coordinates of every texgen and the indirect samples.
void emit_indirect_setup(std::string& out, const ShaderKey& key, bool multi_map, const WgslOptions& options) {
  line(out, "var tc_acc = vec3i(0, 0, 0);");
  line(out, "var tc_wrap = vec2i(0, 0);");
  line(out, "var bump_a = 0;");
  if (key.num_tex_gens == 0u)
    line(out, "let fix0 = vec2i(0, 0);");
  for (std::uint32_t i = 0; i < key.num_tex_gens && i < kMaxTexGens; ++i) {
    const std::string n = num(i), uv = "in.uv" + num(i);
    const std::string st = texgen_st(key, i, uv, options, true);
    const std::string fixed = st + " * psc.texdims[" + n + "].zw * 128.0";
    if (can_tag_uv(key, i))
      line(out, "let fix" + n + " = vec2i(gx_snap_fixed(" + fixed + ", psc.texdims[" + n +
                "].zw, 128.0, " + uv + ".z));");
    else
      line(out, "let fix" + n + " = vec2i(" + fixed + ");");
  }
  const std::uint32_t live_ind = key.n_indirect_stages_used & ((1u << key.num_ind_stages) - 1u);
  for (std::uint32_t rest = live_ind; rest != 0u; rest &= rest - 1u) {
    const auto i = static_cast<std::uint32_t>(std::countr_zero(rest));
    const std::uint32_t coord = key.ind_texcoord[i] < key.num_tex_gens ? key.ind_texcoord[i] : 0u;
    const std::uint32_t map = key.ind_texmap[i] & 7u;
    const std::uint32_t unit = multi_map ? map : 0u;
    const std::string scale = "psc.indtexscale[" + num(i / 2u) + "].";
    const char* const s_lane = (i & 1u) != 0u ? "z" : "x";
    const char* const t_lane = (i & 1u) != 0u ? "w" : "y";
    const std::string n = num(i);
    line(out, "var ind" + n + " = vec3i(0, 0, 0);");
    line(out, "{");
    line(out, "  let ind_at = fix" + num(coord) + " >> vec2u(u32(" + scale + s_lane + "), u32(" + scale + t_lane + "));");
    line(out, "  let ind_tc = gx_integer_at(ind_at, psc.texdims[" +
              num(options.indirect_texdims_by_unit ? unit : map) + "].xy, " + num(unit) +
              "u, textureDimensions(tex" + num(unit) + ", 0));");
    line(out, "  let ind_smp = vec4i(round(textureSample(tex" + num(unit) + ", samp" + num(unit) + ", ind_tc) * 255.0));");
    line(out, "  ind" + n + " = ind_smp.abg;");
    line(out, "}");
  }
}

// One stage's indirect operation: bump alpha, the offset through the indirect matrix, the wrapped regular coordinate
// and the running coordinate (s24 wrap).
void emit_indirect_stage(std::string& out, const ShaderKey& key, const TevStageKey& st, std::uint32_t stage,
                         std::uint32_t coord) {
  const std::string n = num(stage), fix = "fix" + num(coord), ind = "ind" + num(st.ind_bt);
  const std::string ofs = "ofs" + n, mov = "mov" + n;
  const bool stage_ok = st.ind_bt < key.num_ind_stages && ((key.n_indirect_stages_used >> st.ind_bt) & 1u) != 0u;
  const unsigned fmt = st.ind_fmt & 3u;
  if (stage_ok && st.ind_bs != 0u) {
    // the bump alpha keeps the top 5 bits of the selected offset lane (8/5/4/3-bit offsets shift up 0/5/4/3)
    static constexpr const char* kBumpLane[4] = {"", "x", "y", "z"};
    static constexpr unsigned kBumpUp[4] = {0u, 5u, 4u, 3u};
    line(out, "bump_a = (" + ind + "." + kBumpLane[st.ind_bs & 3u] + " << " + num(kBumpUp[fmt]) + "u) & 248;");
  }
  if (stage_ok && st.ind_matrix_index != 0u) {
    static constexpr unsigned kOffsetDown[4] = {0u, 3u, 4u, 5u};
    line(out, "var " + ofs + " = " + ind + " >> vec3u(" + num(kOffsetDown[fmt]) + "u);");
    // bias: -128 for 8-bit offsets, +1 for the narrower ones, on the lanes the bias select names (S, T, U bits)
    const std::string add = fmt == 0u ? "-128" : "1";
    std::string adds;
    for (unsigned lane = 0; lane < 3u; ++lane)
      if (((st.ind_bias >> lane) & 1u) != 0u)
        adds += (adds.empty() ? "" : " ") + ofs + "." + "xyz"[lane] + " += " + add + ";";
    if (!adds.empty())
      line(out, adds);
    const std::uint32_t m = 2u * (static_cast<std::uint32_t>(st.ind_matrix_index) - 1u);
    const std::string row0 = "psc.indtexmtx[" + num(m) + "]", row1 = "psc.indtexmtx[" + num(m + 1u) + "]";
    if (st.ind_matrix_id == static_cast<std::uint8_t>(IndMtxId::Indirect)) {
      // S0.10 matrix times the offset, >> 3 to S17.7
      const auto mul = [&](const std::string& r) {
        return "(" + r + ".x * " + ofs + ".x + " + r + ".y * " + ofs + ".y + " + r + ".z * " + ofs + ".z) >> 3";
      };
      line(out, "var " + mov + " = vec2i(" + mul(row0) + ", " + mul(row1) + ");");
    } else if (st.ind_matrix_id == static_cast<std::uint8_t>(IndMtxId::S) ||
               st.ind_matrix_id == static_cast<std::uint8_t>(IndMtxId::T)) {
      const char* const lane = st.ind_matrix_id == static_cast<std::uint8_t>(IndMtxId::S) ? ".x" : ".y";
      line(out, "var " + mov + " = (" + fix + " * " + ofs + lane + ") >> vec2u(8u);");
    } else {
      line(out, "var " + mov + " = vec2i(0, 0);");
    }
    // the matrix exponent (.w): a right shift when >= 0, else a left shift
    line(out, "if (" + row0 + ".w >= 0) { " + mov + " = " + mov + " >> vec2u(u32(" + row0 + ".w)); } else { " + mov +
                  " = " + mov + " << vec2u(u32(-" + row0 + ".w)); }");
  } else {
    line(out, "var " + mov + " = vec2i(0, 0);");
  }
  // wrap of the regular coordinate: off, 256..16 texels (as S17.7 masks), or 0
  const auto wrap = [&](char axis, std::uint8_t mode) {
    const std::string dst = std::string("tc_wrap.") + axis, src = fix + "." + axis;
    if (mode == static_cast<std::uint8_t>(IndTexWrap::ITW_OFF))
      line(out, dst + " = " + src + ";");
    else if (mode >= static_cast<std::uint8_t>(IndTexWrap::ITW_0))
      line(out, dst + " = 0;");
    else
      line(out, dst + " = " + src + " & ((" + num(256u >> (mode - 1u)) + " << 7) - 1);");
  };
  wrap('x', st.ind_sw);
  wrap('y', st.ind_tw);
  line(out, std::string("tc_acc = vec3i(") + (st.ind_addprev != 0u ? "tc_acc.xy + " : "") + "tc_wrap + " + mov +
                ", tc_acc.z);");
  line(out, "tc_acc = vec3i((tc_acc.xy << vec2u(8u)) >> vec2u(8u), tc_acc.z);");
}

// One TEV stage: rasterised colour, indirect op, texture sample, konst, the four inputs, colour and alpha combine.
void emit_stage(std::string& out, const ShaderKey& key, std::uint32_t stage, bool ind, bool multi_map, const WgslOptions& options) {
  const TevStageKey& st = key.tev_stages[stage];
  out += "    // TEV stage " + num(stage) + "\n";
  // The hardware runs a stage's indirect op (its bump alpha) before the stage picks its rasterised colour (WgslOptions).
  const std::uint32_t coord = st.tevorders_texcoord < key.num_tex_gens ? st.tevorders_texcoord : 0u;
  const bool ind_first = ind && options.indirect_bump_same_stage;
  if (ind_first) {
    out += "    // indirect op\n";
    emit_indirect_stage(out, key, st, stage, coord);
  }
  if (reads_color(st, 10u) || reads_color(st, 11u) || reads_alpha(st, 5u)) {
    std::string src = splat4(0);
    if (st.tevorders_colorchan == 0u)
      src = "col0i";
    else if (st.tevorders_colorchan == 1u)
      src = "col1i";
    else if (ind && (st.tevorders_colorchan == 5u || st.tevorders_colorchan == 6u)) {
      const std::string b = st.tevorders_colorchan == 5u ? "bump_a" : "bump_a | (bump_a >> 5)";
      src = "vec4i(" + b + ", " + b + ", " + b + ", " + b + ")";
    }
    line(out, "ras = " + src + "." + swizzle(st.ras_swap) + ";");
  }
  if (ind && !ind_first) {
    out += "    // indirect op\n";
    emit_indirect_stage(out, key, st, stage, coord);
  }
  if (st.tevorders_enable != 0u && key.num_tex_gens > 0u && key.textured != 0u) {
    const std::uint32_t map = st.tevorders_texmap & 7u;
    const std::uint32_t unit = multi_map ? map : 0u;
    std::string at, lod_at;
    if (ind) {
      // the S17.7 coordinate (the unmodified one with utclod, unless indirect_utclod_lod_only) over the map size
      const bool lod_only = st.ind_utclod != 0u && options.indirect_utclod_lod_only;
      const std::string fixed = st.ind_utclod != 0u && !lod_only ? "fix" + num(coord) : std::string("tc_acc.xy");
      const std::string dims = "(psc.texdims[" + num(options.indirect_texdims_by_unit ? unit : map) + "].xy * 128.0)";
      at = "gx_integer_at(" + fixed + ", psc.texdims[" + num(options.indirect_texdims_by_unit ? unit : map) +
           "].xy, " + num(unit) + "u, textureDimensions(tex" + num(unit) + ", 0))";
      if (lod_only) lod_at = "vec2f(fix" + num(coord) + ") / " + dims;   // utclod: the LOD from the unmodified coordinate
    } else {
      const std::string uv = "in.uv" + num(coord);
      at = texgen_st(key, coord, uv, options, false);
      // texel units are the coordinate's scale (SU_SSIZE / SU_TSIZE), which is the map's size unless the game set it by
      // hand: a 16x16 screen-door mask over a projected 640x448 coordinate repeats every 16 pixels (Harvest Moon: A
      // Wonderful Life's see-through fade)
      at = "gx_tc_scaled(" + at + ", psc.texdims[" + num(coord) + "], psc.texdims[" +
           num(options.indirect_texdims_by_unit ? unit : map) + "].xy)";
      if (can_tag_uv(key, coord))
        at = "gx_sample_at(" + at + ", vec2f(textureDimensions(tex" + num(unit) + ", 0)), " + uv + ".z, " + num(unit) + "u)";
    }
    line(out, lod_at.empty() ? sample_block(at, unit) : sample_grad_block(at, lod_at, unit));
    line(out, "tex = rawtex." + swizzle(st.tex_swap) + ";");
  } else {
    line(out, "tex = " + splat4(key.num_tex_gens == 0u ? 0 : 255) + ";");
  }
  if (reads_color(st, 14u) || reads_alpha(st, 6u))
    line(out, "konst = vec4i(" + konst_color(st.ksel_kc) + ", " + konst_alpha(st.ksel_ka) + ");");
  // a, b, c in 0..255; d keeps the full signed range
  const std::uint8_t csel[4] = {st.cc_a, st.cc_b, st.cc_c, st.cc_d};
  const std::uint8_t asel[4] = {st.ac_a, st.ac_b, st.ac_c, st.ac_d};
  for (int k = 0; k < 4; ++k) {
    std::string v = "comb_" + std::string(1, static_cast<char>('a' + k)) + " = vec4i(" + color_input(csel[k]) + ", " +
                    alpha_input(asel[k]) + ")";
    if (k < 3)
      v += " & " + splat4(255);
    line(out, v + ";");
  }
  const std::string rgb = st.cc_bias == 3u ? compare_combine(true, st.cc_op, st.cc_scale)
                                           : combine_stage_math(true, st.cc_bias, st.cc_op, st.cc_scale);
  const bool cc8 = st.cc_clamp != 0u;
  const char* const cdst = kTevReg[st.cc_dest & 3u];
  line(out, std::string(cdst) + " = vec4i(clamp(" + rgb + ", " + splat3(cc8 ? 0 : -1024) + ", " +
                splat3(cc8 ? 255 : 1023) + "), " + cdst + ".a);");
  const std::string alpha = st.ac_bias == 3u ? compare_combine(false, st.ac_op, st.ac_scale)
                                             : combine_stage_math(false, st.ac_bias, st.ac_op, st.ac_scale);
  const bool ac8 = st.ac_clamp != 0u;
  const char* const adst = kTevReg[st.ac_dest & 3u];
  line(out, std::string(adst) + " = vec4i(" + adst + ".rgb, clamp(" + alpha + ", " + (ac8 ? "0" : "-1024") + ", " +
                (ac8 ? "255" : "1023") + "));");
}

// The screen depth zcoord (24-bit, 0 near) for per-pixel depth or a z texture, and the z texture itself.
void emit_depth(std::string& out, const ShaderKey& key) {
  const bool per_pixel = key.per_pixel_depth != 0u;
  const bool ztex = key.ztex_op != 0u && (per_pixel || key.fog_fsel != 0u);
  if (!per_pixel && !ztex)
    return;
  if (key.zfreeze != 0u) {
    out += "    // z-freeze: depth from the reference plane\n";
    line(out, "let zpix = in.pos.xy * psc.efbscale.xy;");
    line(out, "var zcoord = i32(psc.zslope.z + psc.zslope.x * zpix.x + psc.zslope.y * zpix.y);");
  } else {
    line(out, "var zcoord = i32((1.0 - in.pos.z) * 16777216.0);");
  }
  line(out, "zcoord = clamp(zcoord, 0, 16777215);");
  if (!ztex)
    return;
  // z texture: the bias-weighted texel lanes plus the offset, added to or replacing the depth, 24 bits kept
  const auto zbias = [](int row, char lane) { return "psc.zbias[" + std::to_string(row) + "]." + lane; };
  std::string sum;
  for (const char lane : {'x', 'y', 'z', 'w'})
    sum += zbias(0, lane) + " * rawtex." + lane + " + ";
  sum += zbias(1, 'w');
  if (static_cast<ZTexOp>(key.ztex_op) == ZTexOp::Add)
    sum += " + zcoord";
  out += "    // z texture\n";
  line(out, "zcoord = (" + sum + ") & 0xFFFFFF;");
}

// Dither (Bayer 2x2) and the logic-op help that makes the blend emulation exact.
void emit_dither_logic(std::string& out, const ShaderKey& key) {
  if (key.dither) {
    out += "    // dither (Bayer 2x2)\n";
    const auto pix = [](char axis) { return std::string("i32(in.pos.") + axis + ")"; };
    line(out, "let dpos = vec2i(" + pix('x') + ", " + pix('y') + ") & vec2i(1);");
    // the 6-bit colour loses its top bits' copy (x - x/64), plus the 2x2 Bayer value 0 2 / 3 1
    const std::string bayer = "(dpos.x ^ dpos.y) * 2 + dpos.y";
    const std::string reduced = "(prev.rgb - (prev.rgb >> vec3u(6u)))";
    line(out, "prev = vec4i(" + reduced + " + vec3i(" + bayer + "), prev.a);");
  }
  if (key.logic_op_shader == 0u)
    return;
  // CLEAR writes 0; SET and INVERT 255 (for INVERT the blend inverts the destination); COPY_INVERTED 255 - colour.
  const auto op = static_cast<LogicOp>(key.logic_op_mode);
  const char* const help = op == LogicOp::Clear                         ? "prev = vec4i(0, 0, 0, 0);"
                           : op == LogicOp::Set || op == LogicOp::Invert ? "prev = vec4i(255, 255, 255, 255);"
                           : op == LogicOp::CopyInverted                ? "prev = vec4i(255) - prev;"
                                                                        : nullptr;
  if (help != nullptr)
    line(out, help);
}

// The fragment result: prev scaled to 0..1 (RGBA6: the top 6 bits over 63; with WgslOptions::efb_rgb565, RGB565: the
// top 5, 6 and 5 bits over 31, 63 and 31), the destination-alpha blend source and the depth when the entry returns a
// FragOut.
void emit_result(std::string& out, const ShaderKey& key, bool surface_output, const WgslOptions& options) {
  const bool rgba6 = key.rgba6_format != 0u;
  const bool rgb565 = options.efb_rgb565 && key.efb_pixel_format == static_cast<std::uint8_t>(PixelFormat::RGB565_Z16);
  const bool dst_alpha = key.use_dst_alpha != 0u;
  const bool depth = key.per_pixel_depth != 0u;
  // Quantize the selected five- or six-bit level to a byte before the
  // attachment conversion. A value such as 32/63 must store as 130.
  const std::string rgb6 = "round(vec3f(prev.rgb >> vec3u(2u)) * (255.0 / 63.0)) / 255.0";
  const std::string rgb565_color = "vec4f(round(vec3f(prev.rgb >> vec3u(3u, 2u, 3u)) * 255.0 / vec3f(31.0, 63.0, 31.0)) / 255.0, f32(prev.a) / 255.0)";
  if (!depth && !dst_alpha && !surface_output) {
    line(out, rgba6 ? "return vec4f(" + rgb6 + ", round(f32(prev.a >> 2u) * (255.0 / 63.0)) / 255.0);"
              : rgb565 ? "return " + rgb565_color + ";" : std::string("return vec4f(prev) / 255.0;"));
    out += "}\n";
    return;
  }
  std::string color;
  if (rgba6)
    color = "vec4f(" + rgb6 + ", " + (dst_alpha ? "round(f32(psc.alpha_ref.w >> 2u) * (255.0 / 63.0)) / 255.0" : "round(f32(prev.a >> 2u) * (255.0 / 63.0)) / 255.0") + ")";
  else if (rgb565)   // (no alpha plane, so no destination alpha)
    color = rgb565_color;
  else if (dst_alpha)
    color = "vec4f(vec3f(prev.rgb)" + std::string(" / 255.0") + ", f32(psc.alpha_ref.w)" + std::string(" / 255.0") + ")";
  else
    color = "vec4f(prev) / 255.0";
  line(out, "let ocol = " + color + ";");
  if (dst_alpha)
    line(out, "let oblend = vec4f(0.0, 0.0, 0.0, f32(prev.a) / 255.0);");
  if (depth) {
    out += "    // reversed depth: near 1, far 0\n";
    line(out, "let odepth = 1.0 - f32(zcoord) / 16777216.0;");
  }
  line(out, std::string("return FragOut(ocol") + (dst_alpha ? ", oblend" : "") + (surface_output ? ", reflection_surface" : "") + (depth ? ", odepth" : "") + ");");
  out.append("}\n");
}

}  // namespace

void tev_fragment(std::string& out, const ShaderKey& key, std::uint8_t mask_role, bool surface_output,
                  const WgslOptions& options) {
  const bool mask_opaque = (mask_role & 0x80u) != 0u;
  mask_role &= 0x7fu;
  const std::uint32_t used_maps = used_texmap_mask(key);
  const bool multi_map = texmap_popcount(used_maps) > 1u;
  const bool byte_colors = use_byte_colors(key);
  // At a half-byte tie a one-ULP interpolation difference can flip all
  // lower bits of a packed color. Use round-to-even within one binary32
  // increment at 128 (1/65536 of a byte step). Never quantize lit inputs.
  if (byte_colors) emit(out, R"(
fn gx_raster_word(value: vec4f) -> vec4i {
  let halfway = floor(value) + vec4f(0.5);
  let nearest = select(value, halfway, abs(value - halfway) <= vec4f(1.0 / 65536.0));
  return vec4i(round(nearest));
}
)");
  const bool ind = indirect_live(key);
  bool tagged = false;
  for (std::uint32_t t = 0; t < key.num_tex_gens && t < kMaxTexGens; ++t)
    tagged |= can_tag_uv(key, t);
  // An exact endpoint can arrive just below an integer after interpolation.
  // Only correct affine grid inputs and keep the limit below one fixed step.
  if (tagged) emit(out, R"(
fn gx_snap_fixed(value: vec2f, size: vec2f, units: f32, off_grid: f32) -> vec2f {
  let exact = round(value);
  let relative = max(abs(value), size * units) * (1.0 / 4194304.0);
  let limit = min(relative, vec2f(units / 4096.0));
  return select(value, exact, vec2<bool>(off_grid == 0.0) & (abs(value - exact) <= limit));
}
)");
  // For a single-level point sampler, choose the desired texel first and
  // pass its center to the native sampler. Addressing still belongs to it.
  // This avoids normalizing an integer edge k as k/N and rounding below
  // that same edge in the sampling unit on non-power-of-two textures.
  if (ind) emit(out, R"(
fn gx_integer_at(fixed: vec2i, dims: vec2f, unit: u32, actual: vec2u) -> vec2f {
  let size = max(dims, vec2f(1.0));
  let uv = vec2f(fixed) / (size * 128.0);
  if ((u32(psc.fogi.x) & (1u << unit)) == 0u) { return uv; }
  if (all(vec2u(size) == actual)) {
    return (vec2f(fixed >> vec2u(7u)) + vec2f(0.5)) / size;
  }
  // An EFB copy or replacement may have more samples than IMAGE0 reports.
  // Keep the low seven bits until the physical column and row are known.
  // Separate whole repeats to bound the integer product for signed coordinates.
  if (any(actual > vec2u(32768u)) || any(size > vec2f(1024.0))) { return uv; }
  let span = vec2i(size) << vec2u(7u);
  let rem = fixed % span;
  let negative = rem < vec2i(0);
  let whole = fixed / span - select(vec2i(0), vec2i(1), negative);
  let local = vec2u(select(rem, rem + span, negative));
  let texel = (local * actual) / vec2u(span);
  return vec2f(whole) + (vec2f(texel) + vec2f(0.5)) / vec2f(actual);
}
)");
  if (key.textured != 0u && key.num_tex_gens > 0u && !ind) emit(out, R"(
fn gx_tc_scaled(st: vec2f, coord: vec4f, size: vec2f) -> vec2f {
  if (coord.z > 1.0 && coord.w > 1.0 && size.x >= 1.0 && size.y >= 1.0) { return st * (coord.zw / size); }
  return st;
}
)");
  if (tagged && !ind) emit(out, R"(
fn gx_sample_at(uv: vec2f, dims: vec2f, off_grid: f32, unit: u32) -> vec2f {
  let fixed = gx_snap_fixed(uv * dims, dims, 1.0, off_grid);
  let centered = (floor(fixed) + vec2f(0.5)) / dims;
  return select(uv, centered, (u32(psc.fogi.x) & (1u << unit)) != 0u);
}
)");
  // World FX (litchan[3].cel, WORLD_FX_STATUS.md): value noise for clouds and water.
  const std::uint32_t wfx = key.litchan[3].cel;
  if ((wfx & 0x80u) == 0u && (wfx & 0x06u) != 0u)
    emit(out, "fn wfx_hash(p: vec2f) -> f32 { return fract(sin(dot(p, vec2f(127.1, 311.7))) * 43758.5453); }\n"
              "fn wfx_noise(p: vec2f) -> f32 {\n"
              "  let i = floor(p); let f = fract(p); let u = f * f * (3.0 - 2.0 * f);\n"
              "  return mix(mix(wfx_hash(i), wfx_hash(i + vec2f(1.0, 0.0)), u.x),\n"
              "             mix(wfx_hash(i + vec2f(0.0, 1.0)), wfx_hash(i + vec2f(1.0, 1.0)), u.x), u.y);\n"
              "}\n"
              "fn wfx_fbm(p: vec2f) -> f32 {\n"
              "  return 0.55 * wfx_noise(p) + 0.30 * wfx_noise(p * 2.03 + vec2f(7.1, 1.7)) +\n"
              "         0.15 * wfx_noise(p * 4.01 + vec2f(3.3, 9.2));\n"
              "}\n");
  // The entry returns the bare colour, or a FragOut when a second output is needed: the destination-alpha blend
  // source (location 0, blend_src 1) or the frag_depth builtin.
  const bool dst_alpha = key.use_dst_alpha != 0u;
  if (key.per_pixel_depth != 0u || dst_alpha || surface_output) {
    out += "struct FragOut {\n";
    line(out, "@location(0) color: vec4f,");
    if (dst_alpha)
      line(out, "@location(0) @blend_src(1) blend_src: vec4f,");
    if (surface_output) line(out, "@location(1) surface: vec4f,");
    if (key.per_pixel_depth != 0u)
      line(out, "@builtin(frag_depth) depth: f32,");
    out += "};\n@fragment\nfn fs_main(in: VertexOut) -> FragOut {\n";
  } else {
    out += "@fragment\nfn fs_main(in: VertexOut) -> @location(0) vec4f {\n";
  }
  if (surface_output) line(out, "var reflection_surface = vec4f(0.0);");
  // Registers start from the colour constants; the stage scratch values from zero.
  for (std::uint32_t r = 0; r < 4u; ++r)
    line(out, std::string("var ") + kTevReg[r] + " = psc.colors[" + num(r) + "];");
  for (const char* scratch : {"ras", "rawtex", "tex", "konst", "comb_a", "comb_b", "comb_c", "comb_d"})
    line(out, std::string("var ") + scratch + " = " + splat4(0) + ";");
  if (key.litchan[0].cel != 0u && key.litchan[0].cel != 9u && channel_lit_path(key, 0u)) {
    // Cel shading: the game's lighting is saturated (ambient + diffuse clamp to ~1 on fighters), so the bands come
    // from the unclamped per-pixel Lambert term cel_light (sum of attn * max(0, N.L) * light luma): the lit colour is
    // kept where it is >= t2, and darkened to mid / lo below t2 / t1, with soft edges one pixel wide. Arrival measurements
    // (NIMBUS_CEL=8 view): the term is 0..0.5 on fighters, median 0.18.
    // NIMBUS_CEL_BANDS="t1,t2,lo,mid,flat" tunes it. flat=1 (default): the lit tone is the flat material colour (the
    // game's light saturates there anyway), the anime look; flat=0 keeps the game's smooth lighting under the steps.
    static float flat = 1.0f;
    static const std::string bands = [] {
      float t1 = 0.16f, t2 = 0.16f, lo = 0.62f, mid = 0.62f;  // two-tone (one step); a 3-band look: 0.06,0.20,0.62,0.80
      if (const char* e = NIMBUS_DEVENV("NIMBUS_CEL_BANDS")) std::sscanf(e, "%f,%f,%f,%f,%f", &t1, &t2, &lo, &mid, &flat);
      char b[512];
      std::snprintf(b, sizeof b,
                    "    let cel_n = in.cel_normal * inverseSqrt(max(dot(in.cel_normal, in.cel_normal), 1e-8));\n"
                    "    let cel_y = max(dot(cel_n, in.cel_key), 0.0);\n"
                    "    let cel_w = clamp(fwidth(cel_y) * 0.75, 0.008, 0.035);\n"
                    "    let cel_q = mix(mix(%.4f, %.4f, smoothstep(%.4f - cel_w, %.4f + cel_w, cel_y)), 1.0, "
                    "smoothstep(%.4f - cel_w, %.4f + cel_w, cel_y));\n",
                    lo, mid, t1, t1, t2, t2);
      return std::string(b);
    }();
    emit(out, bands.c_str());
    emit(out, "    let cel_tone = mix(vec3f(0.86, 0.89, 1.0), vec3f(1.0), smoothstep(0.72, 0.98, cel_q));\n"
              "    let cel_v = -in.cel_view * inverseSqrt(max(dot(in.cel_view, in.cel_view), 1e-8));\n"
              "    let cel_rim = pow(1.0 - clamp(dot(cel_n, cel_v), 0.0, 1.0), 4.0) * 0.075 * smoothstep(0.08, 0.25, cel_y);\n");
    emit(out, flat != 0.0f
                  ? "    let col0i = vec4i(vec4f(round(clamp(in.cel_mat.rgb * (cel_tone * cel_q + vec3f(cel_rim)), vec3f(0.0), vec3f(1.0)) * 255.0), round(in.color0.a * 255.0)));\n"
                  : "    let col0i = vec4i(vec4f(round(clamp(in.color0.rgb * (cel_tone * cel_q + vec3f(cel_rim)), vec3f(0.0), vec3f(1.0)) * 255.0), round(in.color0.a * 255.0)));\n");
  } else {
    line(out, byte_colors ? "let col0i = gx_raster_word(in.color0);" : "let col0i = vec4i(round(in.color0 * 255.0));");
  }
  line(out, byte_colors ? "let col1i = gx_raster_word(in.color1);" : "let col1i = vec4i(round(in.color1 * 255.0));");
  if (ind)
    emit_indirect_setup(out, key, multi_map, options);
  for (std::uint32_t s = 0; s < key.num_tev_stages && s < kMaxTevStages; ++s)
    emit_stage(out, key, s, ind, multi_map, options);
  // The last stage's destination registers are what reach the framebuffer.
  if (key.num_tev_stages != 0u) {
    const std::uint32_t last_index = key.num_tev_stages < kMaxTevStages ? key.num_tev_stages - 1u : kMaxTevStages - 1u;
    const TevStageKey& last = key.tev_stages[last_index];
    if (last.cc_dest != 0u)
      line(out, std::string("prev = vec4i(") + kTevReg[last.cc_dest & 3u] + ".rgb, prev.a);");
    if (last.ac_dest != 0u)
      line(out, std::string("prev = vec4i(prev.rgb, ") + kTevReg[last.ac_dest & 3u] + ".a);");
  }
  // Alpha test: two compares joined by and / or / xor / xnor; a failing pixel is discarded (before any depth write).
  static constexpr const char* kJoin[4] = {" && ", " || ", " != ", " == "};
  line(out, "if (!( " + alpha_test_term(key.alpha_comp0, "psc.alpha_ref.x") + kJoin[key.alpha_logic & 3u] +
                alpha_test_term(key.alpha_comp1, "psc.alpha_ref.y") + " )) { discard; }");
  emit_depth(out, key);
  fog_wgsl(out, key);
  // World FX painted haze (litchan[2].cel 0x20, renderer-tagged perspective draws): flat bands of the haze colour by
  // view distance, a lighter top of the screen; the composite's F_HAZE term moved into the draws (2026-10-31).
  if ((key.litchan[2].cel & 0x20u) != 0u) {
    const bool cel_view = key.litchan[0].cel != 0u && key.litchan[0].cel != 9u && channel_lit_path(key, 0u);
    emitf(out,
          "    let haze_f = clamp((length(in.%s) - psc.haze.x) / (psc.haze.y - psc.haze.x), 0.0, 1.0) * psc.haze.z;\n"
          "    let haze_w = clamp(fwidth(haze_f), 0.01, 0.5);\n"
          "    let haze_q = (floor(haze_f) + smoothstep(0.5 - haze_w, 0.5 + haze_w, fract(haze_f))) / psc.haze.z;\n"
          "    let haze_c = mix(psc.hazecol.rgb, mix(psc.hazecol.rgb, vec3f(1.0), 0.3), 1.0 - in.pos.y * psc.hazecol.w);\n"
          "    prev = vec4i(vec3i(round(mix(vec3f(prev.rgb), haze_c * 255.0, haze_q * psc.haze.w))), prev.a);\n",
          cel_view ? "cel_view" : "wfx_vpos");
  }
  emit_dither_logic(out, key);
  // NIMBUS_CEL=9: debug tint of the draws the cel-shading heuristic tags (plan.cpp), to check the tagged set.
  if (key.litchan[0].cel == 9u)
    emit(out, "    prev = vec4i(vec3i(vec3f(prev.rgb) * 0.4 + vec3f(153.0, 0.0, 153.0)), prev.a);\n");
  // Anime FX glow (litchan[1].cel mode 1..8, plan.cpp): posterize effect draws into a hard rim of the effect's own
  // (saturated) hue and a near-white core, cutting the soft haze below the rim threshold, so ki, beams and auras of
  // every colour (yellow, blue, purple, green, pink...) keep their colour with anime-style hard edges. The brightness
  // the blend adds is e = max(rgb) * alpha. NIMBUS_AFX_GLOW="t1,t2,sat,core_white,rim_alpha".
  if (const std::uint32_t fx = key.litchan[1].cel; (fx & 0x0fu) != 0u && (fx & 0x0fu) != 9u && !((fx & 0x0fu) == 3u && (fx & 0x40u) == 0u)) {
    // Posterize WITHOUT boosting (user feedback 2026-10-23: boosting turned faint sprite floors into solid squares and
    // cut faint auras away): brightness/coverage is quantized into L levels with soft one-pixel edges; anything fainter
    // than half a level is left exactly as the game draws it (faint auras and wisps stay), and only the top level of a
    // glow goes toward white. NIMBUS_AFX_GLOW="levels,sat,core_white,core_from" (4,1.30,0.55,0.80).
    static const std::string glow = [] {
      float levels = 4.0f, sat = 1.12f, core_white = 0.34f, core_from = 0.90f;
      if (const char* e = NIMBUS_DEVENV("NIMBUS_AFX_GLOW")) std::sscanf(e, "%f,%f,%f,%f", &levels, &sat, &core_white, &core_from);
      char b[1400];
      std::snprintf(b, sizeof b,
                    "    let fx_c = vec3f(prev.rgb);\n"
                    "    let fx_m = max(max(fx_c.r, fx_c.g), max(fx_c.b, 1.0));\n"
                    "    let fx_e = (fx_m / 255.0) * fx_alpha;\n"
                    "    let fx_w = max(fwidth(fx_e) * %.4f, 0.002);\n"
                    "    let fx_k = fx_e * %.4f;\n"
                    "    let fx_q = (floor(fx_k) + smoothstep(0.5 - fx_w * %.4f, 0.5 + fx_w * %.4f, fract(fx_k))) / %.4f;\n"
                    "    let fx_eq = select(fx_q, fx_e, fx_e < %.4f);\n"
                    "    let fx_y = dot(fx_c, vec3f(0.299, 0.587, 0.114));\n"
                    "    let fx_hue = clamp(mix(vec3f(fx_y), fx_c, %.4f) * (255.0 / fx_m), vec3f(0.0), vec3f(255.0));\n"
                    "    let fx_rgb = mix(fx_hue, vec3f(255.0), %.4f * smoothstep(%.4f - fx_w, %.4f + fx_w, fx_e));\n"
                    "    let fx_cov = clamp(fx_eq, 0.0, 1.0);\n",
                    levels, levels, levels, levels, levels, 0.5f / levels, sat, core_white, core_from, core_from);
      return std::string(b);
    }();
    // Class B (alpha-blended FX: smoke, dust, auras): keeps the texture's colour and brightness, quantizes its
    // coverage (alpha) into L levels the same way. NIMBUS_AFX_SMOKE="levels,sat" (4,1.15).
    static const std::string smoke = [] {
      float levels = 3.0f, sat = 1.02f;
      if (const char* e = NIMBUS_DEVENV("NIMBUS_AFX_SMOKE")) std::sscanf(e, "%f,%f", &levels, &sat);
      char b[900];
      std::snprintf(b, sizeof b,
                    "    let fx_c = vec3f(prev.rgb);\n"
                    "    let fx_e = f32(prev.a) / 255.0;\n"
                    "    let fx_w = max(fwidth(fx_e) * %.4f, 0.002);\n"
                    "    let fx_k = fx_e * %.4f;\n"
                    "    let fx_q = (floor(fx_k) + smoothstep(0.5 - fx_w * %.4f, 0.5 + fx_w * %.4f, fract(fx_k))) / %.4f;\n"
                    "    let fx_cov = select(fx_q, fx_e, fx_e < %.4f);\n"
                    "    let fx_y = dot(fx_c, vec3f(0.299, 0.587, 0.114));\n"
                    "    let fx_rgb = clamp(mix(vec3f(fx_y), fx_c, %.4f), vec3f(0.0), vec3f(255.0));\n",
                    levels, levels, levels, levels, levels, 0.5f / levels, sat);
      return std::string(b);
    }();
    // One/One ignores alpha: its brightness is the colour alone.
    if ((fx & 0x40u) == 0u)
      emit(out, (fx & 0x80u) != 0u ? "    let fx_alpha = 1.0;\n" : "    let fx_alpha = f32(prev.a) / 255.0;\n");
    emit(out, (fx & 0x40u) != 0u ? smoke.c_str() : glow.c_str());
    const auto role = fx & 0x0fu;
    if (role == 2u) { // aura: coloured envelope, bounded opacity, no white sheet
      if (fx & 0x40u)
        emit(out, "    let style_rgb = mix(fx_c, fx_rgb, 0.38);\n    let style_cov = min(mix(fx_e, fx_cov, 0.35), 0.64);\n");
      else
        emit(out, "    let style_rgb = fx_hue;\n    let style_cov = 0.65 * mix(fx_e, fx_cov, 0.35) / (1.0 + 0.7 * fx_e);\n");
    } else if (role == 3u) { // matte alpha smoke; additive dust retains the original shader output
      emit(out, "    let style_rgb = fx_c;\n    let style_cov = mix(fx_e, fx_cov, 0.45);\n");
    } else if (role == 4u) { // tails retain falloff; additive colour already has its energy in coverage
      emit(out, (fx & 0x40u) ? "    let style_rgb = mix(fx_c, fx_rgb, 0.65);\n" : "    let style_rgb = mix(fx_hue, fx_rgb, 0.35);\n");
      emit(out, "    let style_cov = mix(fx_e, fx_cov, smoothstep(0.12, 0.45, fx_e));\n");
    } else if (role == 5u && !(fx & 0x40u)) {
      emit(out, "    let style_rgb = mix(fx_hue, vec3f(255.0), 0.55 * smoothstep(0.75, 1.0, fx_e));\n    let style_cov = fx_cov;\n");
    } else {
      emit(out, "    let style_rgb = fx_rgb;\n    let style_cov = fx_cov;\n");
    }
    // One/One adds rgb without alpha: carry the coverage in the colour; otherwise in alpha.
    emit(out, (fx & 0x80u) != 0u ? "    prev = vec4i(vec3i(round(style_rgb * style_cov)), 255);\n"
                                 : "    prev = vec4i(vec3i(round(style_rgb)), i32(round(255.0 * style_cov)));\n");
  }
  // NIMBUS_AFX=9: debug tint of tagged effect draws, class A (additive) cyan, class B (alpha FX) yellow.
  if ((key.litchan[1].cel & 0x0fu) == 9u)
    emit(out, (key.litchan[1].cel & 0x40u) != 0u
                  ? "    prev = vec4i(vec3i(vec3f(prev.rgb) * 0.3 + vec3f(178.0, 178.0, 0.0)), max(prev.a, 160));\n"
                  : "    prev = vec4i(vec3i(vec3f(prev.rgb) * 0.3 + vec3f(0.0, 178.0, 178.0)), max(prev.a, 160));\n");
  // Lighting FX (litchan[2].cel, set on a copy of the key at submit by the renderer, LIGHTING_FX_STATUS.md).
  // Low nibble = shadow receiver mode. A receiver multiplies the EFB colour by the game's projected shadow map
  // (white = lit, the caster tone = full shadow; bilinear over a 64x64 map, so the edge is a wide blur).
  // 1: hard-edged shadow: shadow coverage f = darkening / (255 - darkest channel of the caster tone), thresholded
  //    with a soft edge one pixel wide, then the caster tone (ShadowMgr's shadow colour) or white. The tone comes in
  //    psc.alpha_ref.z (0xRRGGBB, unused by the game's shaders), measured from the caster draws at the shadow-map
  //    copy. NIMBUS_LFX_SHADOW_EDGE="t,strength" (0.5,1): t = coverage threshold, strength scales the darkening.
  // 9: debug tint of the receivers (green).
  if (const std::uint32_t sh = key.litchan[2].cel & 0x0fu; sh == 1u) {
    static const std::string hard = [] {
      float t = 0.5f, strength = 1.0f;
      if (const char* e = NIMBUS_DEVENV("NIMBUS_LFX_SHADOW_EDGE")) std::sscanf(e, "%f,%f", &t, &strength);
      char b[900];
      std::snprintf(b, sizeof b,
                    "    let lfx_tone = vec3f(f32((psc.alpha_ref.z >> 16u) & 255), f32((psc.alpha_ref.z >> 8u) & 255), "
                    "f32(psc.alpha_ref.z & 255));\n"
                    "    let lfx_v = vec3f(prev.rgb);\n"
                    "    let lfx_d = max(255.0 - min(lfx_tone.r, min(lfx_tone.g, lfx_tone.b)), 1.0);\n"
                    "    let lfx_f = clamp((255.0 - min(lfx_v.r, min(lfx_v.g, lfx_v.b))) / lfx_d, 0.0, 1.0);\n"
                    "    let lfx_w = max(fwidth(lfx_f), 0.01);\n"
                    "    let lfx_s = smoothstep(%.4f - lfx_w, %.4f + lfx_w, lfx_f) * %.4f;\n"
                    "    prev = vec4i(vec3i(round(clamp(mix(vec3f(255.0), lfx_tone, lfx_s), vec3f(0.0), "
                    "vec3f(255.0)))), prev.a);\n",
                    t, t, strength);
      return std::string(b);
    }();
    emit(out, hard.c_str());
  } else if (sh == 9u) {
    emit(out, "    prev = vec4i(vec3i(vec3f(prev.rgb) * vec3f(0.35, 1.0, 0.35)), prev.a);\n");
  }
  // World FX draw-local branches (litchan[3].cel; tagged at submit by the renderer, gxcore_draw.cpp lfx::wfx_tag).
  // psc.alpha_ref.z = the sky's mean colour (0xRRGGBB), psc.fogcolor.w = scene time in milliseconds (30 frames per second,
  // in-between pictures at the half step): both fields are unused by the game's shaders on these draws.
  if ((wfx & 0x80u) != 0u) {  // NIMBUS_WFX=9 debug tint: sky blue, water cyan, fogged orange
    emit(out, (wfx & 0x01u) ? "    prev = vec4i(vec3i(vec3f(prev.rgb) * 0.3 + vec3f(40.0, 60.0, 178.0)), prev.a);\n"
              : (wfx & 0x04u) ? "    prev = vec4i(vec3i(vec3f(prev.rgb) * 0.3 + vec3f(0.0, 178.0, 178.0)), prev.a);\n"
                              : "    prev = vec4i(vec3i(vec3f(prev.rgb) * 0.3 + vec3f(178.0, 110.0, 0.0)), prev.a);\n");
  } else if ((wfx & 0x03u) != 0u) {
    // Sky (0x01): a painted 3-colour gradient by elevation (model-space direction of the dome vertex) from the dome's
    // mean colour: a light horizon, the colour itself, a deeper saturated zenith. NIMBUS_WFX_SKY_PARAMS=
    // "keep,horizon_white,zenith_sat,zenith_dark" (0.15,0.55,1.4,0.78): keep = how much of the original texture stays.
    // Clouds (0x02, layers = 1 + bits 4-5): flat 2-tone procedural clouds scrolling with the scene time, faded at the
    // horizon. NIMBUS_WFX_CLOUD_PARAMS="cover,scale,speed,alpha" (0.52,1.6,0.025,0.9).
    static const std::string sky = [] {
      float keep = 0.35f, hw = 0.35f, zs = 1.12f, zd = 0.84f;
      if (const char* e = NIMBUS_DEVENV("NIMBUS_WFX_SKY_PARAMS")) std::sscanf(e, "%f,%f,%f,%f", &keep, &hw, &zs, &zd);
      char b[1400];
      std::snprintf(b, sizeof b,
                    "    let wfx_dir = normalize(in.wfx_mpos);\n"
                    "    let wfx_el = wfx_dir.y;\n"
                    "    let wfx_orig = vec3f(prev.rgb) / 255.0;\n"
                    "    let wfx_base = vec3f(f32((psc.alpha_ref.z >> 16u) & 255), f32((psc.alpha_ref.z >> 8u) & 255), "
                    "f32(psc.alpha_ref.z & 255)) / 255.0;\n"
                    "    let wfx_l = dot(wfx_base, vec3f(0.299, 0.587, 0.114));\n"
                    "    let wfx_zen = clamp(mix(vec3f(wfx_l), wfx_base, %.4f) * %.4f, vec3f(0.0), vec3f(1.0));\n"
                    "    let wfx_hor = mix(wfx_base, vec3f(1.0), %.4f);\n"
                    "    var wfx_sky = mix(wfx_hor, wfx_base, smoothstep(0.0, 0.3, wfx_el));\n"
                    "    wfx_sky = mix(wfx_sky, wfx_zen, smoothstep(0.3, 0.8, wfx_el));\n"
                    "    var wfx_rgb = mix(wfx_sky, wfx_orig, %.4f);\n",
                    zs, zd, hw, keep);
      return std::string(b);
    }();
    if (wfx & 0x01u) {
      emit(out, sky.c_str());
    } else {
      emit(out, "    let wfx_dir = normalize(in.wfx_mpos);\n    let wfx_el = wfx_dir.y;\n"
                "    var wfx_rgb = vec3f(prev.rgb) / 255.0;\n");
    }
    if (wfx & 0x02u) {
      static const std::string cloud_params = [] {
        float cover = 0.54f, scale = 1.6f, speed = 0.018f, alpha = 0.75f;
        if (const char* e = NIMBUS_DEVENV("NIMBUS_WFX_CLOUD_PARAMS")) std::sscanf(e, "%f,%f,%f,%f", &cover, &scale, &speed, &alpha);
        char b[200];
        std::snprintf(b, sizeof b, "    let wfx_cp = vec4f(%.4f, %.4f, %.4f, %.4f);\n", cover, scale, speed, alpha);
        return std::string(b);
      }();
      emit(out, cloud_params.c_str());
      emit(out, "    let wfx_t = f32(psc.fogcolor.w) * 0.001;\n"
                "    let wfx_cuv = wfx_dir.xz / max(wfx_dir.y + 0.15, 0.05);\n"
                "    let wfx_fade = smoothstep(0.02, 0.2, wfx_el);\n");
      const unsigned layers = 1u + ((wfx >> 4) & 3u);
      for (unsigned i = 0; i < layers; ++i) {
        char b[1400];  // longer than emitf's buffer
        std::snprintf(b, sizeof b,
              "    {\n"
              "      let uv = wfx_cuv * wfx_cp.y * %.3f + vec2f(wfx_t * wfx_cp.z * %.3f, wfx_t * wfx_cp.z * %.3f) + "
              "vec2f(%.1f, %.1f);\n"
              "      let n = wfx_fbm(uv);\n"
              "      let nl = wfx_fbm(uv + vec2f(0.06, 0.09));\n"
              "      let w = clamp(fwidth(n), 0.004, 0.08);\n"
              "      let body = smoothstep(wfx_cp.x - w, wfx_cp.x + w, n);\n"
              "      let lit = smoothstep(wfx_cp.x + 0.07 - w, wfx_cp.x + 0.07 + w, nl);\n"
              "      let tone = mix(mix(wfx_rgb, clamp(wfx_rgb * 0.65 + vec3f(0.15, 0.16, 0.20), vec3f(0.0), vec3f(1.0)), 0.55), vec3f(1.0), lit);\n"
              "      wfx_rgb = mix(wfx_rgb, tone, body * wfx_fade * wfx_cp.w * %.3f);\n"
              "    }\n",
              1.0 + 0.7 * i, 1.0 + 0.5 * i, 0.4 + 0.3 * i, 13.0 * i, 7.0 * i, 1.0 - 0.25 * i);
        emit(out, b);
      }
    }
    emit(out, "    prev = vec4i(vec3i(round(clamp(wfx_rgb, vec3f(0.0), vec3f(1.0)) * 255.0)), prev.a);\n");
  } else if ((wfx & 0x40u) != 0u) {
    // Flattened sky layer (0x40: the dome layers after the first, e.g. the game's clouds and distant mountains):
    // two flat tones by brightness and a hard coverage edge, like a painted background.
    emit(out, "    let wfx_c = vec3f(prev.rgb) / 255.0;\n"
              "    let wfx_y = dot(wfx_c, vec3f(0.299, 0.587, 0.114));\n"
              "    let wfx_w = clamp(fwidth(wfx_y), 0.004, 0.1);\n"
              "    let wfx_hi = smoothstep(0.62 - wfx_w, 0.62 + wfx_w, wfx_y);\n"
              "    let wfx_rgb = mix(wfx_c * 0.88, min(wfx_c * 1.1 + 0.04, vec3f(1.0)), wfx_hi);\n"
              "    let wfx_a = f32(prev.a) / 255.0;\n"
              "    let wfx_aw = clamp(fwidth(wfx_a), 0.004, 0.2);\n"
              "    let wfx_ah = smoothstep(0.35 - wfx_aw, 0.35 + wfx_aw, wfx_a);\n"
              "    prev = vec4i(vec3i(round(wfx_rgb * 255.0)), i32(round(wfx_ah * 255.0)));\n");
  } else if ((wfx & 0x04u) != 0u) {
    // Water (0x04): posterized to 3 levels, flat white highlight bands scrolling with the scene time and broken up
    // by noise, a fresnel rim against world up. NIMBUS_WFX_WATER_PARAMS="band_scale,speed,band_width,rim" in model
    // units (0.35,0.6,0.07,0.35).
    static const std::string water = [] {
      float bs = 0.25f, sp = 0.4f, bw = 0.055f, rim = 0.22f;
      if (const char* e = NIMBUS_DEVENV("NIMBUS_WFX_WATER_PARAMS")) std::sscanf(e, "%f,%f,%f,%f", &bs, &sp, &bw, &rim);
      char b[1600];
      std::snprintf(b, sizeof b,
                    "    let wfx_t = f32(psc.fogcolor.w) * 0.001;\n"
                    "    let wfx_p = in.wfx_mpos.xz;\n"
                    "    let wfx_n = wfx_noise(wfx_p * %.4f * 0.4 + vec2f(wfx_t * 0.05, 0.0));\n"
                    "    let wfx_s = fract(dot(wfx_p, vec2f(0.8, 0.6)) * %.4f + wfx_t * %.4f * 0.25 + wfx_n * 1.5);\n"
                    "    let wfx_w = clamp(fwidth(wfx_s), 0.005, 0.2);\n"
                    "    let wfx_band = (1.0 - smoothstep(%.4f - wfx_w, %.4f + wfx_w, wfx_s)) * step(0.45, wfx_n);\n"
                    "    let wfx_v = normalize(-in.wfx_vpos);\n"
                    "    let wfx_rim = smoothstep(0.6, 0.95, 1.0 - abs(dot(normalize(in.wfx_up), wfx_v)));\n"
                    "    let wfx_source = vec3f(prev.rgb) / 255.0;\n"
                    "    let wfx_luma = max(dot(wfx_source, vec3f(0.299, 0.587, 0.114)), 0.001);\n"
                    "    let wfx_c = wfx_source * mix(1.0, floor(wfx_luma * 4.0 + 0.5) / (4.0 * wfx_luma), 0.35);\n"
                    "    let wfx_rgb = mix(mix(vec3f(prev.rgb) / 255.0, wfx_c, 0.6), vec3f(1.0), wfx_band * 0.45) + "
                    "wfx_rim * %.4f * vec3f(0.55, 0.7, 0.85);\n"
                    "    prev = vec4i(vec3i(round(clamp(wfx_rgb, vec3f(0.0), vec3f(1.0)) * 255.0)), "
                    "max(prev.a, i32(round(wfx_band * 128.0))));\n",
                    bs, bs, sp, bw, bw, rim);
      return std::string(b);
    }();
    emit(out, water.c_str());
  }
  // 0x10: debug tint of the ki-light source draws (additive effects, NIMBUS_LFX_KILIGHT=9): magenta.
  if ((key.litchan[2].cel & 0x10u) != 0u)
    emit(out, "    prev = vec4i(vec3i(vec3f(prev.rgb) * 0.3 + vec3f(178.0, 0.0, 178.0)), max(prev.a, 160));\n");
  // NIMBUS_CEL=8: show the per-pixel light luma (before banding) as grey, to tune NIMBUS_CEL_BANDS.
  if ((key.litchan[0].cel & 0x0fu) == 8u && channel_lit_path(key, 0u))
    emit(out, "    prev = vec4i(vec3i(i32(round(clamp(cel_y, 0.0, 1.0) * 255.0))), prev.a);\n");
  if (mask_role != 0u) {
    emit(out, mask_opaque ? "    let style_a = 1.0;\n" : "    let style_a = clamp(f32(prev.a) / 255.0, 0.0, 1.0);\n");
    if (mask_role == 7u) {
      emit(out, "    if(style_a<=0.02 || psc.alpha_ref.z<=0){discard;}\n");
      emit(out, "    let water_cross = cross(dpdx(in.wfx_vpos), dpdy(in.wfx_vpos));\n"
                "    let water_len = dot(water_cross,water_cross);\n"
                "    var water_normal = select(normalize(in.wfx_up),water_cross*inverseSqrt(max(water_len,1e-16)),water_len>1e-12);\n"
                "    water_normal=select(water_normal,-water_normal,dot(water_normal,in.wfx_vpos)>0.0);\n");
      if (surface_output)
        emit(out, key.per_pixel_depth ? "    reflection_surface=vec4f(water_normal,1.0-f32(zcoord)/16777216.0);\n" : "    reflection_surface=vec4f(water_normal,in.pos.z);\n");
      emit(out, "    prev=vec4i(0,0,0,i32(round(clamp(f32(psc.alpha_ref.z)/255.0,0.0,1.0)*style_a*255.0)));\n");
    } else
    if (mask_role == 1u) emit(out, "    prev = vec4i(i32(round(style_a * 255.0)), 0, 0, 0);\n");
    else {
      emit(out, "    let style_b = clamp(f32(max(prev.r, max(prev.g, prev.b))) / 255.0, 0.0, 1.0);\n");
      const bool additive_one = (key.litchan[1].cel & 0x80u) != 0u;
      emit(out, additive_one ? "    let style_coverage = style_b;\n" : "    let style_coverage = style_a * style_b;\n");
      emit(out, mask_role == 4u ? (additive_one ? "    prev = vec4i(0, 0, i32(round(style_b * 255.0)), 0);\n" : "    prev = vec4i(0, 0, i32(round(style_a * 255.0)), 0);\n")
                               : "    prev = vec4i(0, i32(round(style_coverage * 255.0)), 0, 0);\n");
    } // Transparent effect coverage, separated from fighter coverage.
  } // A mask variant retains the original texture sampling and alpha rejection.
  emit_field_mask(out, options);
  emit_result(out, key, surface_output, options);
}

// ---------------------------------------------------------------------------
// CPU reference of the TEV arithmetic (the oracle for unit tests).
// ---------------------------------------------------------------------------

namespace {

using u8 = std::uint8_t;
using u32 = std::uint32_t;
using s32 = std::int32_t;

// Scale code -> left shift of the sum (x1, x2, x4; the /2 code shifts at the end instead).
u32 scale_shift(u8 scale) { return scale >= 3u ? 0u : scale; }

// Bias code -> the value added to d (0, +128, -128; code 3 is the compare op).
s32 bias_value(u8 bias) {
  if (bias == 1u) return 128;
  if (bias == 2u) return -128;
  return 0;
}

// Output clamp: 0..255 when the stage clamps, else the signed 11-bit register range.
s32 tev_clamp(s32 value, bool clamp8) {
  if (!clamp8)
    return std::clamp(value, -1024, 1023);
  return std::clamp(value, 0, 255);
}

// The non-compare combine of one lane. A subtraction rounds with 127 instead of 128; the alpha combiner negates
// before dropping the fraction (alpha_rounding), the colour combiner after it.
s32 tev_regular(u8 in_a, u8 in_b, u8 in_c, s32 in_d, u8 bias_code, u8 op_code, u8 scale_code, bool alpha_rounding) {
  const bool subtract = op_code != 0u;
  const u32 shift = scale_shift(scale_code);
  const s32 weight = in_c + (in_c >> 7);  // 255 weighs as 256
  const s32 mixed = in_a * (256 - weight) + in_b * weight;
  s32 term = static_cast<s32>(static_cast<u32>(mixed) << shift);
  if (scale_code != 3u)
    term += subtract ? 127 : 128;
  if (!subtract)
    term >>= 8;
  else if (alpha_rounding)
    term = -term >> 8;
  else
    term = -(term >> 8);
  const s32 sum = static_cast<s32>(static_cast<u32>(in_d + bias_value(bias_code)) << shift) + term;
  return scale_code == 3u ? sum >> 1 : sum;
}

// GT, or EQ when the op bit is set.
bool tev_compare(u32 lhs, u32 rhs, u8 op_code) { return op_code != 0u ? lhs == rhs : lhs > rhs; }

// The first `bytes` channels as one little-endian number: R (1), G:R (2) or B:G:R (3).
u32 packed_channels(const u8* rgb, unsigned bytes) {
  u32 value = 0;
  for (unsigned at = bytes; at-- > 0u;)
    value = (value << 8) | rgb[at];
  return value;
}

// Compare result added onto d, before the output clamp.
s32 compare_select(s32 in_d, bool pass, u8 in_c) { return pass ? in_d + in_c : in_d; }

// One lane of a KONST selector: the fixed fractions (0-7); a whole konst colour, lane by lane (12-15, colour
// selectors only); one konst component broadcast (16-31: colour sel & 3, component (sel - 16) / 4); else 0.
s32 konst_component(unsigned sel, unsigned lane, bool colour_sel, const s32 (*kcolors)[4]) {
  if (sel < 8u)
    return kKonstFraction[sel];
  if (sel >= 16u)
    return kcolors[sel & 3u][(sel - 16u) >> 2];
  return colour_sel && sel >= 12u ? kcolors[sel - 12u][lane] : 0;
}

}  // namespace

}  // namespace nimbus::gxcore
