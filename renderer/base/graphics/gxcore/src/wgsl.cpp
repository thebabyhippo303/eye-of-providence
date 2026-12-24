// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
//
// WGSL module generation for one GX draw state: the vertex stage (matrix
// palette included), the uniform and texture declarations both stages
// share, and the fragment entry, which is either the integer TEV body
// from tev.cpp or a plain colour/texture pass. The same ShaderKey always
// yields the same module text.
//
// Exactness: the module must compute exactly what the reference renderer's
// module computes, so every floating-point expression keeps its operands,
// operations and evaluation order (the pixels depend on them); only names and
// layout of the text are ours.

#include "gxcore_internal.hpp"

#include "nimbus/gxcore/palette_slot.hpp"
#include "nimbus/gxcore/shader.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <bit>
#include <string>
#include <string_view>

namespace nimbus::gxcore {
namespace {

// ---- Text helpers -------------------------------------------------------------------------------------------------

std::string str(std::uint32_t v) { return std::to_string(v); }

// One line at `depth` indents of four spaces.
void put(std::string& code, int depth, std::string_view text) {
  code.append(static_cast<std::size_t>(depth) * 4u, ' ').append(text).push_back('\n');
}
// A struct member ("name: type,"), one indent deep.
void member(std::string& code, std::string_view name, std::string_view type) {
  code.append("    ").append(name).append(": ").append(type).append(",\n");
}
std::string call2(std::string_view fn, std::string_view a, std::string_view b) {
  std::string s(fn);
  return s.append("(").append(a).append(", ").append(b).append(")");
}
std::string dot(std::string_view a, std::string_view b) { return call2("dot", a, b); }
// vec3f(...) / vec4f(...) of the given component expressions.
std::string vec(std::string_view type, std::initializer_list<std::string_view> parts) {
  std::string s(type);
  s += '(';
  bool first = true;
  for (std::string_view p : parts) {
    if (!first) s += ", ";
    s += p;
    first = false;
  }
  return s + ')';
}
std::string row(std::string_view array, std::string_view index) {
  return std::string(array) + "[" + std::string(index) + "]";
}
// The normal-matrix rows (posnormalmatrix 3..5) applied to a model-space vector, as three dot products.
std::string by_normal_rows(std::string_view v) {
  return vec("vec3f", {dot("vsc.posnormalmatrix[3].xyz", v), dot("vsc.posnormalmatrix[4].xyz", v),
                       dot("vsc.posnormalmatrix[5].xyz", v)});
}

// ---- What a key needs -----------------------------------------------------------------------------------------------

struct VertexNeeds {
  bool tev = false, lit = false;
  bool color1_gen = false, emboss = false, regular = false;  // texgen kinds present
  bool posttransform = false;  // dual-texture post matrices (regular texgens only)
  bool corrected = false;      // clip position with the pixel-centre and viewport depth correction
  bool lights = false;         // the lights array is read (lit, or an emboss light direction)
  bool nbt = false;            // binormal / tangent inputs (emboss)
  bool color1 = false;         // the color1 varying exists
  std::uint32_t uv_base = 1;   // location of uv0
  bool chan_lit[2] = {false, false};
  bool full_uniform = false;   // lights + materials declared
  bool cached = false;         // the cached normal / tangent / binormal rows declared
  bool palette2 = false;       // per-vertex PNMTXIDX into the matrix palette slots
};

VertexNeeds needs_of(const ShaderKey& key) {
  VertexNeeds n;
  n.tev = key.tev_valid != 0u;
  n.lit = key.lit_valid != 0u;
  const std::uint32_t gens = key.num_tex_gens < kMaxTexGens ? key.num_tex_gens : kMaxTexGens;
  for (std::uint32_t i = 0; i < gens; ++i) {
    switch (key.tex_gens[i].texgentype) {
      case static_cast<std::uint8_t>(TexGenType::Color1): n.color1_gen = true; break;
      case static_cast<std::uint8_t>(TexGenType::EmbossMap): n.emboss = true; break;
      case static_cast<std::uint8_t>(TexGenType::Regular): n.regular = true; break;
      default: break;
    }
  }
  n.posttransform = n.regular && key.dualtex_enabled != 0u;
  n.corrected = key.dualtex_enabled != 0u;  // the register alone: see clip_position
  n.lights = n.lit || n.emboss;
  n.nbt = n.emboss;
  n.color1 = n.tev || n.color1_gen;
  n.uv_base = n.color1 ? 2u : 1u;
  n.chan_lit[0] = channel_lit_path(key, 0u);
  n.chan_lit[1] = n.color1 && channel_lit_path(key, 1u);
  const bool any_lit = n.chan_lit[0] || n.chan_lit[1];
  n.full_uniform = n.lights || any_lit || n.posttransform || normal_texgen(key);
  const bool cached_normal = ((any_lit && n.lit) || normal_texgen(key)) && key.has_vertex_normal == 0u;
  const bool cached_nbt = n.emboss && (key.has_vertex_tangent == 0u || key.has_vertex_binormal == 0u);
  n.cached = cached_normal || cached_nbt || n.posttransform;
  n.palette2 = key.litchan[0].matrix_palette == 2 && key.has_pos_mtx_idx != 0;
  return n;
}

// ---- Declarations ---------------------------------------------------------------------------------------------------

void declare_light_struct(std::string& out) {
  out += "struct GpuLight {\n";
  member(out, "color", "vec4i");
  for (const char* m : {"cosatt", "distatt", "pos", "dir"})
    member(out, m, "vec4f");
  out += "};\n";
}

void declare_light_members(std::string& out) {
  member(out, "lights", "array<GpuLight, 8>");
  member(out, "materials", "array<vec4i, 4>");
}

// The pixel constants in C order. A member is declared when it or a later one is read: the indirect block
// (scales, matrices, texture sizes) for indirect texturing, the z-slope pair for per-pixel depth or z-freeze, the
// z-texture bias for a z texture.
void declare_pixel_uniforms(std::string& out, const ShaderKey& key) {
  bool indirect = key.n_indirect_stages_used != 0u || key.num_ind_stages != 0u;
  for (std::uint32_t s = 0; s < key.num_tev_stages && s < kMaxTevStages && !indirect; ++s) {
    const TevStageKey& st = key.tev_stages[s];
    indirect = (st.ind_active | st.ind_addprev | st.ind_sw | st.ind_tw) != 0u;
  }
  const bool haze = (key.litchan[2].cel & 0x20u) != 0u;  // world FX painted haze: the two rows after zbias
  const bool ztex = key.ztex_op != 0u || haze;
  const bool zslope = ztex || key.per_pixel_depth != 0u || key.zfreeze != 0u;
  if (haze) indirect = true;
  out += "struct PixelShaderConstants {\n";
  member(out, "colors", "array<vec4i, 4>");
  member(out, "kcolors", "array<vec4i, 4>");
  for (const char* m : {"alpha_ref", "fogcolor", "fogi"})
    member(out, m, "vec4i");
  member(out, "fogf", "vec4f");
  member(out, "fogrange", "array<vec4f, 3>");
  // texdims: the indirect stages, the z slope, and every textured stage (gx_tc_scaled reads the coordinate scales)
  if (indirect || zslope || (key.textured != 0u && key.num_tex_gens > 0u)) {
    member(out, "indtexscale", "array<vec4i, 2>");
    member(out, "indtexmtx", "array<vec4i, 6>");
    member(out, "texdims", "array<vec4f, 8>");
  }
  if (zslope) {
    member(out, "zslope", "vec4f");
    member(out, "efbscale", "vec4f");
  }
  if (ztex)
    member(out, "zbias", "array<vec4i, 2>");
  if (haze) {
    member(out, "haze", "vec4f");
    member(out, "hazecol", "vec4f");
  }
  out += "};\n@group(2) @binding(0) var<uniform> psc: PixelShaderConstants;\n";
}

// Texture bindings: a single map in use binds as tex0 / samp0 at 0 / 1 whichever map it is; several bind map t at
// 2t / 2t + 1.
void declare_textures(std::string& out, const ShaderKey& key, bool tev) {
  if (key.textured == 0u)
    return;
  const std::string group = "@group(" + str(tev ? 3u : 2u) + ") @binding(";
  const auto bind = [&](std::uint32_t map, std::uint32_t slot) {
    out += group + str(slot) + ") var tex" + str(map) + ": texture_2d<f32>;\n";
    out += group + str(slot + 1u) + ") var samp" + str(map) + ": sampler;\n";
  };
  const std::uint32_t maps = used_texmap_mask(key);
  if (texmap_popcount(maps) <= 1u) {  // one map: map 0's bindings
    bind(0u, 0u);
    return;
  }
  for (std::uint32_t rest = maps & 0xFFu; rest != 0u; rest &= rest - 1u) {
    const auto t = static_cast<std::uint32_t>(std::countr_zero(rest));
    bind(t, 2u * t);
  }
}

// ---- Vertex body ----------------------------------------------------------------------------------------------------

// p0..p2 from matrix memory at row posidx (the vertex's PNMTXIDX or the palette slot's base row).
void matrix_rows(std::string& out) {
  for (int r = 0; r < 3; ++r)
    put(out, 1, "let p" + std::to_string(r) + " = vsc.transformmatrices[posidx" + (r ? " + " + std::to_string(r) : "") + "];");
}

// Clip position. With XF 0x1012 off z is only negated (GX [-w, 0] to the host's reversed depth); with it on, as the SDK
// sets it at start-up, the pixel-centre correction applies (z = w * pcc.w - z * pcc.z, xy sign-flipped by pcc and
// offset by w * pcc.xy). The choice must not depend on the rest of the key: games draw a mesh in several passes, one
// untextured and one textured, and compare their depths, so all of them need the same position.
void clip_position(std::string& out, const VertexNeeds& n) {
  put(out, 1, "let mpos = vec4f(in.rawpos, 1.0);");
  put(out, 1, "let viewpos = " + vec("vec4f", {dot("p0", "mpos"), dot("p1", "mpos"), dot("p2", "mpos"), "1.0"}) + ";");
  std::string clip = "var clip = vec4f(";
  for (int r = 0; r < 4; ++r)
    clip += (r ? ", " : "") + dot("vsc.projection[" + std::to_string(r) + "]", "viewpos");
  put(out, 1, clip + ");");
  if (!n.corrected) {
    put(out, 1, "clip.z = -clip.z;");
  } else {
    const std::string pcc = "vsc.pixelcentercorrection";
    // Native clipping precedes viewport depth mapping. A valid far-boundary
    // vertex must survive the SDK's one-unit 24-bit viewport overflow.
    put(out, 1, "let native_z = clip.z;");
    put(out, 1, "clip.z = clip.w * " + pcc + ".w - clip.z * " + pcc + ".z;");
    put(out, 1, "let depth_roundoff = abs(clip.w) * (2.0 / 16777215.0);");
    put(out, 1, "if (native_z >= -clip.w && native_z <= 0.0 && clip.z >= -depth_roundoff && clip.z <= clip.w + depth_roundoff) { clip.z = clamp(clip.z, 0.0, clip.w); }");
    // Zero (no viewport recorded) keeps the axis; sign() would collapse it.
    put(out, 1, "let pccsign = select(vec2f(1.0), vec2f(-1.0), " + pcc + ".xy * vec2f(1.0, -1.0) < vec2f(0.0));");
    put(out, 1, "clip = vec4f(clip.xy * pccsign, clip.z, clip.w);");
    put(out, 1, "clip = vec4f(clip.xy - clip.w * " + pcc + ".xy, clip.z, clip.w);");
  }
  put(out, 1, "o.pos = clip;");
}

// One regular texgen: the source row, the static or per-vertex matrix, the dual-texture post matrix, the q == 0 rule.
void regular_texgen(std::string& out, const ShaderKey& key, std::uint32_t i) {
  const TexGenKey& g = key.tex_gens[i];
  const std::string n = str(i);
  std::string rows[3];
  if (key.has_tex_mtx_idx != 0u && ((key.tex_mtx_idx_mask >> i) & 1u) != 0u) {
    // byte i of the per-vertex index pair (texgens 0-3 in x, 4-7 in y) is the matrix row
    const std::string idx = "tmi" + n;
    put(out, 2, "let " + idx + " = (in.texmtxidx." + (i < 4u ? "x" : "y") + " >> (8u * " + str(i % 4u) +
                    "u)) & 0xFFu;");
    for (std::uint32_t r = 0; r < 3u; ++r) {
      rows[r] = "tmr" + n + str(r);
      put(out, 2, "let " + rows[r] + " = vsc.transformmatrices[" + idx + (r ? " + " + str(r) + "u" : "") + "];");
    }
  } else {
    for (std::uint32_t r = 0; r < 3u; ++r)
      rows[r] = "vsc.texmatrices[" + str(3u * i + r) + "]";
  }
  const std::string third = g.projection != 0u ? dot("src", rows[2]) : "1.0";
  put(out, 2, "var uv = " + vec("vec3f", {dot("src", rows[0]), dot("src", rows[1]), third}) + ";");
  if (key.dualtex_enabled != 0u) {
    std::string post[3];
    for (std::uint32_t r = 0; r < 3u; ++r) {
      post[r] = "ptr" + n + str(r);
      put(out, 2, "let " + post[r] + " = vsc.posttransformmatrices[" + str((g.postmtx_index + r) & 0x3fu) + "u];");
    }
    if (g.postmtx_normalize != 0u)
      put(out, 2, "uv = normalize(uv);");
    std::string parts[3];
    for (int r = 0; r < 3; ++r)
      parts[r] = dot(post[r] + ".xyz", "uv") + " + " + post[r] + ".w";
    put(out, 2, "uv = " + vec("vec3f", {parts[0], parts[1], parts[2]}) + ";");
  }
  // GX q == 0 rule: s, t become clamp(st / 2, -1, 1), q stays
  const std::string half_st = "clamp(uv.xy * 0.5, vec2f(-1.0), vec2f(1.0))";
  put(out, 2, "if (uv.z == 0.0) {");
  put(out, 3, "uv = vec3f(" + half_st + ", uv.z);");
  put(out, 2, "}");
  put(out, 2, "o.uv" + n + " = uv;");
}

// One texgen block. Types other than regular and the two colour types run the emboss form (as the reference does).
void texgen(std::string& out, const ShaderKey& key, std::uint32_t i) {
  const TexGenKey& g = key.tex_gens[i];
  const std::string n = str(i);
  put(out, 1, "{");
  put(out, 2, "var src = vec4f(0.0, 0.0, 1.0, 1.0);");
  if (g.sourcerow == static_cast<std::uint8_t>(TexSourceRow::Geom)) {
    put(out, 2, "src = vec4f(in.rawpos, 1.0);");
  } else if (g.sourcerow == static_cast<std::uint8_t>(TexSourceRow::Normal)) {
    const char* normal = key.has_vertex_normal ? "in.rawnormal" : "vsc.cached_normal.xyz";
    put(out, 2, std::string("src = vec4f(") + normal + ", 1.0);");
  } else {
    const std::uint32_t t = static_cast<std::uint32_t>(g.sourcerow) - static_cast<std::uint32_t>(TexSourceRow::Tex0);
    if (t < kMaxTexGens && ((key.uv_mask >> t) & 1u) != 0u) {
      const std::string raw = "in.rawtex" + str(t);
      put(out, 2, "src = vec4f(" + raw + ".x, " + raw + ".y, 1.0, 1.0);");
    }
  }
  if (g.inputform == 0u)  // AB11: the third input component is 1
    put(out, 2, "src.z = 1.0;");
  switch (g.texgentype) {
    case static_cast<std::uint8_t>(TexGenType::Regular):
      regular_texgen(out, key, i);
      break;
    case static_cast<std::uint8_t>(TexGenType::Color0):
    case static_cast<std::uint8_t>(TexGenType::Color1): {
      const std::string c = g.texgentype == static_cast<std::uint8_t>(TexGenType::Color0) ? "o.color0" : "o.color1";
      put(out, 2, "o.uv" + n + " = vec3f(" + c + ".x, " + c + ".y, 1.0);");
      break;
    }
    default: {
      // Emboss: the light direction (view space) projected on the view-space tangent and binormal, added to the
      // source texgen's coordinate.
      put(out, 2, "let embt" + n + " = " +
                      by_normal_rows(key.has_vertex_tangent != 0u ? "in.rawtangent" : "vsc.cached_tangent.xyz") + ";");
      put(out, 2, "let embb" + n + " = " +
                      by_normal_rows(key.has_vertex_binormal != 0u ? "in.rawbinormal" : "vsc.cached_binormal.xyz") +
                      ";");
      put(out, 2, "let embl" + n + " = normalize(vsc.lights[" + str(g.embosslightshift) + "u].pos.xyz - viewpos.xyz);");
      put(out, 2, "o.uv" + n + " = o.uv" + str(g.embosssourceshift) + " + vec3f(" + dot("embl" + n, "embt" + n) +
                      ", " + dot("embl" + n, "embb" + n) + ", 0.0);");
      break;
    }
  }
  put(out, 1, "}");
}

}  // namespace

void vertex_uniform_reads(const ShaderKey& key, std::uint32_t* end, std::uint32_t* skip_begin, std::uint32_t* skip_end) {
  // the members draw_shader_wgsl_body declares, in the C block's order (each later group implies the earlier ones:
  // cached rows need lights + materials, the post matrices need the cached rows)
  const VertexNeeds n = needs_of(key);
  constexpr std::uint32_t kAll = sizeof(VertexShaderConstants);
  constexpr std::uint32_t kThroughTransform = offsetof(VertexShaderConstants, lights);
  constexpr std::uint32_t kThroughMaterials = offsetof(VertexShaderConstants, cached_normal);
  constexpr std::uint32_t kThroughCached = offsetof(VertexShaderConstants, posttransformmatrices);
  std::uint32_t e = kThroughTransform;
  if (n.palette2 || n.posttransform) e = kAll;
  else if (n.cached) e = kThroughCached;
  else if (n.full_uniform) e = kThroughMaterials;
  *end = e;
  // transformmatrices: read by the palette rows (mode 1), per-vertex PNMTXIDX rows and per-vertex texture matrix rows
  const bool transform_read = key.litchan[0].matrix_palette != 0u || key.has_pos_mtx_idx != 0u || key.has_tex_mtx_idx != 0u;
  *skip_begin = transform_read ? 0u : static_cast<std::uint32_t>(offsetof(VertexShaderConstants, transformmatrices));
  *skip_end = transform_read ? 0u : kThroughTransform;
}
}  // namespace nimbus::gxcore


namespace nimbus::gxcore {
// Run this after texture sampling so derivatives are uniform. A masked
// fragment must leave both color and depth at their old values.
void emit_field_mask(std::string& out, const WgslOptions& options) {
  if (options.field_mask == 3u) return;
  const unsigned skip = options.field_mask == 1u ? 0u : 1u;
  const unsigned scale = options.efb_scale ? options.efb_scale : 1u;
  out += "    if (((u32(in.pos.y) / " + std::to_string(scale) + "u) & 1u) == " +
         std::to_string(skip) + "u) { discard; }\n";
}

static std::atomic<std::uint32_t> g_max_inter_stage_locations{16};  // (t820)
void set_max_inter_stage_locations(std::uint32_t n) { g_max_inter_stage_locations = n; }
std::string draw_shader_wgsl(const ShaderKey& key) { return draw_shader_wgsl(key, false); }

static std::string draw_shader_wgsl_body(const ShaderKey& key, bool compact_vertices, std::uint8_t mask_role, bool surface_output,
                                         const WgslOptions& options);
std::string draw_shader_wgsl(const ShaderKey& key, bool compact_vertices) { return draw_shader_wgsl(key, compact_vertices, 0); }
std::string draw_shader_wgsl(const ShaderKey& key, bool compact_vertices, std::uint8_t mask_role, bool surface_output) {
  return draw_shader_wgsl(key, compact_vertices, mask_role, surface_output, WgslOptions{});
}
std::string draw_shader_wgsl(const ShaderKey& key, bool compact_vertices, const WgslOptions& options) {
  return draw_shader_wgsl(key, compact_vertices, 0, false, options);
}
std::string draw_shader_wgsl(const ShaderKey& key, bool compact_vertices, std::uint8_t mask_role, bool surface_output,
                                         const WgslOptions& options) {
  ShaderKey resolved=key;
  if (resolved.litchan[0].cel && !(resolved.litchan[3].cel & 0x80u))
    resolved.litchan[3].cel &= std::uint8_t(~0x77u);
  std::string module = draw_shader_wgsl_body(resolved, compact_vertices, mask_role, surface_output, options);
  if (key.litchan[0].matrix_palette == 2 && key.has_pos_mtx_idx != 0) {
    // palette mode 2: the normal matrix is the slot's (nm0..nm2, defined at the top of vs_main)
    const std::size_t body = module.find("fn vs_main(");
    for (int r = 0; r < 3 && body != std::string::npos; ++r) {
      const std::string from = "vsc.posnormalmatrix[" + std::to_string(3 + r) + "]", to = "nm" + std::to_string(r);
      for (std::size_t at = module.find(from, body); at != std::string::npos; at = module.find(from, at + to.size()))
        module.replace(at, from.size(), to);
    }
  }
  return module;
}
static std::string draw_shader_wgsl_body(const ShaderKey& key, bool compact_vertices, std::uint8_t mask_role, bool surface_output,
                                         const WgslOptions& options) {
  const VertexNeeds n = needs_of(key);
  const std::uint32_t num_gens = key.num_tex_gens < kMaxTexGens ? key.num_tex_gens : kMaxTexGens;
  const char* const color_interp = key.flat_shading != 0u ? " @interpolate(flat)" : "";
  const bool needs_uniform_full = n.full_uniform, uses_cached = n.cached, emit_posttransform = n.posttransform;
  const bool chan0_lit = n.chan_lit[0];
  const std::uint32_t uv_loc_base = n.uv_base;

  std::string out = "// gxcore shader module (generated per draw state)\n";
  out.reserve(4096);
  // Matrix palette for per-vertex-PNMTXIDX draws (litchan[0].matrix_palette == 2): each palette slot is a full
  // 64-row XF matrix snapshot appended after VertexShaderConstants in the same uniform block (bound through the large
  // uniform bind group). Every optional middle/tail field is DECLARED so the palette starts at sizeof(C struct); what
  // the shader computes is unchanged (only declarations follow palette2).
  const bool palette2 = key.litchan[0].matrix_palette == 2 && key.has_pos_mtx_idx != 0;
  if (needs_uniform_full || palette2)
    declare_light_struct(out);
  out += "struct VertexShaderConstants {\n";
  member(out, "posnormalmatrix", "array<vec4f, 6>");
  member(out, "projection", "array<vec4f, 4>");
  member(out, "pixelcentercorrection", "vec4f");
  member(out, "viewport_size", "vec4f");
  member(out, "texmatrices", "array<vec4f, " + str(3u * kMaxTexGens) + ">");
  member(out, "transformmatrices", "array<vec4f, 64>");
  // lights + materials (lit, emboss, register material or post-transform draws); then each later member when it or
  // one after it is read, so the WGSL offsets stay those of the C block
  if (needs_uniform_full || palette2)
    declare_light_members(out);
  if (uses_cached || palette2)
    for (const char* m : {"cached_normal", "cached_tangent", "cached_binormal"})
      member(out, m, "vec4f");
  if (emit_posttransform || palette2)
    member(out, "posttransformmatrices", "array<vec4f, 64>");
  if (palette2)
    emitf(out, "    palette: array<vec4f, %u>,\n", kMatrixPaletteBigSlots * kMatrixPaletteRowsPerSlot);
  out += "};\n@group(1) @binding(0) var<uniform> vsc: VertexShaderConstants;\n";
  if (n.tev)
    declare_pixel_uniforms(out, key);
  declare_textures(out, key, n.tev);
  // Vertex input: the fixed record declares every slot, the compact one what the format carries.
  out += "struct VertexIn {\n";
  member(out, "@location(0) rawpos", "vec3f");
  member(out, "@location(1) posmtx", "u32");
  if (!compact_vertices) {
    member(out, "@location(2) rawcolor0", "vec4f");
    member(out, "@location(3) rawcolor1", "vec4f");
    for (std::uint32_t t = 0; t < kMaxTexGens; ++t)
      member(out, "@location(" + str(4u + t) + ") rawtex" + str(t), "vec2f");
  } else {
    // Compact layout (compact_vertex_layout): only attributes the format
    // carries are bound; every read of a color/texcoord is already gated on
    // has_color0/1 / uv_mask, so the absent ones are never referenced.
    const char* const colors[2] = {"@location(2) rawcolor0", "@location(3) rawcolor1"};
    if (key.has_color0 != 0)
      member(out, colors[0], "vec4f");
    if (key.has_color1 != 0)
      member(out, colors[1], "vec4f");
    for (std::uint32_t t = 0; t < kMaxTexGens; ++t)
      if ((key.uv_mask & (1u << t)) != 0u)
        emitf(out, "    @location(%u) rawtex%u: vec2f,\n", 4u + t, t);
  }
  // normal (lit or emboss), texture matrix indices, emboss binormal / tangent: each when the format carries it
  if (key.has_vertex_normal != 0u && (n.lit || n.nbt || normal_texgen(key)))
    member(out, "@location(12) rawnormal", "vec3f");
  if (key.has_tex_mtx_idx != 0u)
    member(out, "@location(13) texmtxidx", "vec2u");
  if (n.nbt && key.has_vertex_binormal != 0u)
    member(out, "@location(14) rawbinormal", "vec3f");
  if (n.nbt && key.has_vertex_tangent != 0u)
    member(out, "@location(15) rawtangent", "vec3f");
  out += "};\nstruct VertexOut {\n";
  member(out, "@builtin(position) pos", "vec4f");
  member(out, std::string("@location(0)") + color_interp + " color0", "vec4f");
  if (n.color1)
    member(out, std::string("@location(1)") + color_interp + " color1", "vec4f");
  for (std::uint32_t i = 0; i < num_gens; ++i)
    member(out, "@location(" + str(uv_loc_base + i) + ") uv" + str(i), "vec3f");
  // Cel shading (litchan[0].cel 1..8): the channel-0 light accumulator and material reach the fragment, which bands
  // the light per pixel (tev.cpp). Locations 14/15 are above every uv slot (uv_loc_base + 7 <= 9).
  const bool cel_bands = chan0_lit && key.litchan[0].cel != 0u && key.litchan[0].cel != 9u;
  const auto locations = options.max_inter_stage_locations ? options.max_inter_stage_locations
                                                           : g_max_inter_stage_locations.load(std::memory_order_relaxed);
  const bool pack_loc = locations < 16u;  // (t820) Mali GLES: 15 locations
  std::uint32_t next_loc = uv_loc_base + key.num_tex_gens;
  if (cel_bands) {
    // Four packed locations; even eight texture coordinates fit in Mali's 15.
    emitf(out, "    @location(%u)%s cel_mat: vec4f,\n"
               "    @location(%u)%s cel_normal: vec3f,\n"
               "    @location(%u)%s cel_key: vec3f,\n"
               "    @location(%u)%s cel_view: vec3f,\n",
          next_loc, color_interp, next_loc+1u, color_interp, next_loc+2u, color_interp, next_loc+3u, color_interp);
    next_loc += 4u;
  }
  // World FX (litchan[3].cel: painted sky / clouds / water, tagged by the renderer; tev.cpp): the model-space position
  // (sky direction, water bands), the view-space position and world up in view space (water rim). Locations 11-13
  // are free (uv slots end at 9, cel uses 14/15).
  // The painted haze (litchan[2].cel 0x20) reads the view-space position: cel_view when the cel bands carry it, else wfx_vpos.
  const bool haze_vary = (key.litchan[2].cel & 0x20u) != 0u && !cel_bands;
  const bool wfx_vary = ((mask_role & 0x7fu)==7u) || ((key.litchan[3].cel & 0x80u) == 0u && (key.litchan[3].cel & 0x07u) != 0u) || haze_vary;
  if (wfx_vary)
    { const std::uint32_t l = pack_loc ? next_loc : 11u;
      emitf(out, "    @location(%u) wfx_up: vec3f,\n    @location(%u) wfx_mpos: vec3f,\n    @location(%u) wfx_vpos: vec3f,\n", l, l + 1u, l + 2u); }
  out += "};\n\n";
  for (std::uint32_t chan = 0; chan < 2u; ++chan)
    if (n.chan_lit[chan])
      lighting_fn(out, key, chan);
  const bool palette = key.litchan[0].matrix_palette != 0;
  const std::uint32_t slot_loc = palette_slot_location(key);  // shader.hpp: the slot as a per-instance attribute
  if (palette && slot_loc != kPaletteSlotNone)
    emitf(out, "@vertex\nfn vs_main(in: VertexIn, @location(%u) palette_slot: u32) -> VertexOut {\n"
               "    var o: VertexOut;\n", slot_loc);
  else if (palette)
    emit(out, "@vertex\nfn vs_main(in: VertexIn, @builtin(instance_index) palette_slot: u32) -> VertexOut {\n"
              "    var o: VertexOut;\n");
  else
    out += "@vertex\nfn vs_main(in: VertexIn) -> VertexOut {\n    var o: VertexOut;\n";
  // The three position rows p0..p2: the slot's rows of the palette (mode 2 also the slot's normal rows), the
  // palette slot's rows of matrix memory, the per-vertex PNMTXIDX rows, or the current matrix.
  if (palette2) {  // per-vertex PNMTXIDX into the slot's own 64-row XF snapshot
    emitf(out, "    let pslot = i32(palette_slot) * %u;\n"
               "    let posidx = i32(in.posmtx) + pslot;\n"
               "    let p0 = vsc.palette[posidx];\n"
               "    let p1 = vsc.palette[posidx + 1];\n"
               "    let p2 = vsc.palette[posidx + 2];\n"
               "    let nm0 = vsc.palette[pslot + 64];\n"
               "    let nm1 = vsc.palette[pslot + 65];\n"
               "    let nm2 = vsc.palette[pslot + 66];\n", kMatrixPaletteRowsPerSlot);
  } else if (palette) {  // matrix-palette multi-draw: the slot's rows, same math as the posnormalmatrix path below
    emit(out, "    let posidx = i32(palette_slot) * 3;\n"
         );
    matrix_rows(out);
  } else if (key.has_pos_mtx_idx != 0u) {
    put(out, 1, "let posidx = i32(in.posmtx);");
    matrix_rows(out);
  } else {
    for (int r = 0; r < 3; ++r)
      put(out, 1, "let p" + std::to_string(r) + " = vsc.posnormalmatrix[" + std::to_string(r) + "];");
  }
  clip_position(out, n);

  // Vertex colours: channel 0 takes colour 0, else colour 1; channel 1 takes colour 1 only when both are present;
  // a missing source reads white. A lit channel (lights or register material) runs its lighting function.
  const char* const white = "vec4f(1.0)";
  const char* const src0 = key.has_color0 != 0u ? "in.rawcolor0" : key.has_color1 != 0u ? "in.rawcolor1" : white;
  const char* const src1 = key.has_color0 != 0u && key.has_color1 != 0u ? "in.rawcolor1" : white;
  if (n.chan_lit[0] || n.chan_lit[1]) {
    if (n.lit) {
      const char* const nrm = key.has_vertex_normal != 0u ? "in.rawnormal" : "vsc.cached_normal.xyz";
      put(out, 1, "let _normal = normalize(" + by_normal_rows(nrm) + ");");
    } else {
      // register materials only: without lights the lighting functions never read the normal
      put(out, 1, "let _normal = vec3f(0.0, 0.0, 1.0);");
    }
  }
  if (cel_bands)
    emit(out, "    cel_key = vec3f(0.0);\n");
  const auto channel = [&](std::uint32_t c, const char* src) {
    const std::string dst = "o.color" + str(c);
    if (n.chan_lit[c])
      put(out, 1, dst + " = calc_lighting_chn" + str(c) + "(" + src + ", viewpos.xyz, _normal);");
    else
      put(out, 1, dst + " = " + src + ";");
  };
  channel(0u, src0);
  if (cel_bands)
    emit(out, "    o.cel_mat = cel_m;\n    o.cel_normal = _normal;\n    o.cel_key = cel_key;\n    o.cel_view = viewpos.xyz;\n");
  if (n.color1)
    channel(1u, src1);
  // channels past the XF colour count read as zero
  if (key.num_color_chans == 0u)
    put(out, 1, "o.color0 = vec4f(0.0);");
  if (n.color1 && key.num_color_chans <= 1u)
    put(out, 1, "o.color1 = vec4f(0.0);");
  for (std::uint32_t i = 0; i < num_gens; ++i)
    texgen(out, key, i);
  if (n.tev) {
    // A zero interpolated flag indicates that contributing vertices use
    // an affine projection and exact binary grid values. Fractional endpoint
    // offsets invalidate the correction even if the interpolant is very close.
    for (std::uint32_t i = 0; i < num_gens; ++i) {
      if (!can_tag_uv(key, i)) continue;
      const std::string uv = "o.uv" + str(i);
      put(out, 1, "{ let ticks = " + uv + ".xy * 128.0; " + uv +
                  ".z = select(1.0, 0.0, o.pos.w == 1.0 && all(round(ticks) == ticks)); }");
    }
  }
  if (n.tev && use_byte_colors(key)) {
    put(out, 1, "o.color0 = round(o.color0 * 255.0);");
    put(out, 1, "o.color1 = round(o.color1 * 255.0);");
  }
  if (wfx_vary)
    emit(out, "    o.wfx_up = vec3f(p0.y, p1.y, p2.y);\n    o.wfx_mpos = in.rawpos;\n    o.wfx_vpos = viewpos.xyz;\n");
  out += "    return o;\n}\n\n";

  if (n.tev) {  // the TEV fragment stage
    tev_fragment(out, key, mask_role, surface_output, options);
    return std::string(std::move(out));
  }
  // Plain path: the interpolated colour, or the map 0 sample of texgen 0's coordinate when textured.
  out += "@fragment\nfn fs_main(in: VertexOut) -> @location(0) vec4f {\n";
  put(out, 1, "var col = in.color0;");
  if (key.textured != 0u) {
    put(out, 1, "let uv = " + texgen_st(key, key.num_tex_gens > 0 ? 0u : kMaxTexGens, "in.uv0", options, false) + ";");
    put(out, 1, "col = textureSample(tex0, samp0, uv);");
  }
  emit_field_mask(out, options);
  out += "    return col;\n}\n";
  return std::string(std::move(out));
}

}  // namespace nimbus::gxcore
