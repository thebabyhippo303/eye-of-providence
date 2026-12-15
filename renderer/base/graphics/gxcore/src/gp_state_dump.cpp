// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// GP state dumps (gp_state_dump.hpp): every field of a DrawPlan / EfbCopyCommand that a GP state comparison needs,
// as one compact JSON object. Host pointers are never printed (they differ between runs); vertex and index
// bytes appear as FNV-1a hashes and counts. Non-finite floats are written as the strings "nan", "inf", "-inf".
#include "nimbus/gxcore/gp_state_dump.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <string>
#include <type_traits>

namespace nimbus::gxcore {
namespace {

// Minimal streaming JSON writer: objects and arrays nest, commas are inserted as values are added.
class JsonOut {
public:
  explicit JsonOut(std::string& out) : out_(out) {}

  void begin_object() { before_value(); out_ += '{'; push(); }
  void end_object() { pop(); out_ += '}'; }
  void begin_array() { before_value(); out_ += '['; push(); }
  void end_array() { pop(); out_ += ']'; }
  void begin_object(const char* k) { key(k); begin_object(); }
  void begin_array(const char* k) { key(k); begin_array(); }

  void key(const char* k) {
    separate();
    put_string(k);
    out_ += ':';
    after_key_ = true;
  }

  template <class T> void value(T v) {
    before_value();
    if constexpr (std::is_same_v<T, bool>) {
      out_ += v ? "true" : "false";
    } else if constexpr (std::is_floating_point_v<T>) {
      put_float(static_cast<double>(v));
    } else if constexpr (std::is_signed_v<T>) {
      put_formatted("%lld", static_cast<long long>(v));
    } else {
      put_formatted("%llu", static_cast<unsigned long long>(v));
    }
  }
  void value(const char* s) {
    before_value();
    if (s == nullptr)
      out_ += "null";
    else
      put_string(s);
  }

  template <class T> void field(const char* k, T v) { key(k); value(v); }
  void null_field(const char* k) { key(k); before_value(); out_ += "null"; }

  // A flat array of the first n elements of a (n capped at its length).
  template <class T, std::size_t N> void array(const char* k, const T (&a)[N], std::size_t n = N) {
    begin_array(k);
    for (std::size_t i = 0; i < n && i < N; ++i)
      value(a[i]);
    end_array();
  }
  // An array of the first n rows of a 2D array, each row an array.
  template <class T, std::size_t R, std::size_t C>
  void rows(const char* k, const T (&a)[R][C], std::size_t n = R) {
    begin_array(k);
    for (std::size_t r = 0; r < n && r < R; ++r) {
      begin_array();
      for (std::size_t c = 0; c < C; ++c)
        value(a[r][c]);
      end_array();
    }
    end_array();
  }

private:
  static constexpr int kMaxDepth = 16;

  void push() {
    if (depth_ < kMaxDepth)
      first_[depth_] = true;
    ++depth_;
  }
  void pop() {
    if (depth_ > 0)
      --depth_;
  }
  // A comma before every element of the current container except its first.
  void separate() {
    if (depth_ == 0 || depth_ > kMaxDepth)
      return;
    if (!first_[depth_ - 1])
      out_ += ',';
    first_[depth_ - 1] = false;
  }
  void before_value() {
    if (after_key_)
      after_key_ = false;
    else
      separate();
  }
  void put_formatted(const char* fmt, long long v) {
    char b[32];
    const int n = std::snprintf(b, sizeof b, fmt, v);
    if (n > 0)
      out_.append(b, static_cast<std::size_t>(n) < sizeof b ? static_cast<std::size_t>(n) : sizeof b - 1);
  }
  void put_formatted(const char* fmt, unsigned long long v) {
    char b[32];
    const int n = std::snprintf(b, sizeof b, fmt, v);
    if (n > 0)
      out_.append(b, static_cast<std::size_t>(n) < sizeof b ? static_cast<std::size_t>(n) : sizeof b - 1);
  }
  void put_float(double v) {
    if (std::isnan(v)) {
      out_ += "\"nan\"";
      return;
    }
    if (std::isinf(v)) {
      out_ += v < 0 ? "\"-inf\"" : "\"inf\"";
      return;
    }
    char b[40];
    // 9 significant digits round-trip every float exactly.
    const int n = std::snprintf(b, sizeof b, "%.9g", v);
    if (n > 0)
      out_.append(b, static_cast<std::size_t>(n) < sizeof b ? static_cast<std::size_t>(n) : sizeof b - 1);
  }
  void put_string(const char* s) {
    out_ += '"';
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(s); *p != 0u; ++p) {
      const unsigned char ch = *p;
      if (ch == '"' || ch == '\\') {
        out_ += '\\';
        out_ += static_cast<char>(ch);
      } else if (ch < 0x20u) {
        char b[16];
        std::snprintf(b, sizeof b, "\\u%04x", static_cast<unsigned>(ch));
        out_ += b;
      } else {
        out_ += static_cast<char>(ch);
      }
    }
    out_ += '"';
  }

  std::string& out_;
  bool first_[kMaxDepth]{};
  int depth_ = 0;
  bool after_key_ = false;
};

// FNV-1a, 64-bit (offset basis 0xCBF29CE484222325, prime 0x100000001B3).
std::uint64_t fnv1a(const void* data, std::size_t size) {
  std::uint64_t h = 0xCBF29CE484222325ull;
  for (const std::uint8_t* b = static_cast<const std::uint8_t*>(data), *end = b + size; b != end; ++b)
    h = (h ^ *b) * 0x100000001B3ull;
  return h;
}

void write_meta(JsonOut& j, const GpStateDumpMeta& meta, const char* default_kind) {
  j.field("schema", kGpStateSchemaVersion);
  j.field("event", meta.event_kind != nullptr ? meta.event_kind : default_kind);
  j.field("frame", meta.frame_index);
  j.field("draw", meta.draw_index);
  if (meta.has_primitive)
    j.field("primitive", static_cast<unsigned>(meta.primitive));
}

void write_sampler(JsonOut& j, const PlanSampler& s) {
  j.field("valid", s.valid);
  j.field("wrap_s", s.wrap_s);
  j.field("wrap_t", s.wrap_t);
  j.field("mag_filter", s.mag_filter);
  j.field("min_filter", s.min_filter);
  j.field("mipmap_filter", s.mipmap_filter);
  j.field("diag_lod", s.diag_lod);
  j.field("max_aniso", s.max_aniso);
  j.field("lod_clamp", s.lod_clamp);
  j.field("lod_bias_raw", s.lod_bias_raw);
  j.field("min_lod_raw", s.min_lod_raw);
  j.field("max_lod_raw", s.max_lod_raw);
  j.field("host_address_u", s.host_address_u);
  j.field("host_address_v", s.host_address_v);
  j.field("host_mag", s.host_mag);
  j.field("host_min", s.host_min);
  j.field("host_mip", s.host_mip);
  j.field("host_lod_min", s.host_lod_min);
  j.field("host_lod_max", s.host_lod_max);
  j.field("host_lod_bias", s.host_lod_bias);
  j.field("host_max_anisotropy", s.host_max_anisotropy);
  j.field("host_aniso_forced_trilinear", s.host_aniso_forced_trilinear);
  j.field("mip_count", s.mip_count);
}

void write_pipeline(JsonOut& j, const PipelineKey& p) {
  j.begin_object("pipeline");
  j.field("cull_mode", p.cull_mode);
  j.field("depth_test", p.depth_test);
  j.field("depth_func", p.depth_func);
  j.field("depth_update", p.depth_update);
  j.field("blend_enable", p.blend_enable);
  j.field("blend_subtract", p.blend_subtract);
  j.field("src_factor", p.src_factor);
  j.field("dst_factor", p.dst_factor);
  j.field("color_update", p.color_update);
  j.field("alpha_update", p.alpha_update);
  j.field("logic_op_enable", p.logic_op_enable);
  j.field("logic_op_mode", p.logic_op_mode);
  j.end_object();
}

void write_shader(JsonOut& j, const ShaderKey& k) {
  j.begin_object("shader");
  j.field("num_tex_gens", k.num_tex_gens);
  j.field("has_pos_mtx_idx", k.has_pos_mtx_idx);
  j.field("has_tex_mtx_idx", k.has_tex_mtx_idx);
  j.field("has_color0", k.has_color0);
  j.field("has_color1", k.has_color1);
  j.field("uv_mask", k.uv_mask);
  j.field("textured", k.textured);
  j.field("tev_valid", k.tev_valid);
  j.field("num_tev_stages", k.num_tev_stages);
  j.field("alpha_comp0", k.alpha_comp0);
  j.field("alpha_comp1", k.alpha_comp1);
  j.field("alpha_logic", k.alpha_logic);
  j.field("lit_valid", k.lit_valid);
  j.field("num_color_chans", k.num_color_chans);
  j.field("fog_fsel", k.fog_fsel);
  j.field("fog_proj", k.fog_proj);
  j.field("fog_range", k.fog_range);
  j.field("tex_mtx_idx_mask", k.tex_mtx_idx_mask);
  j.field("chan_captured_mask", k.chan_captured_mask);
  j.field("has_vertex_normal", k.has_vertex_normal);
  j.field("has_vertex_binormal", k.has_vertex_binormal);
  j.field("has_vertex_tangent", k.has_vertex_tangent);
  j.field("dualtex_enabled", k.dualtex_enabled);
  j.field("num_ind_stages", k.num_ind_stages);
  j.field("n_indirect_stages_used", k.n_indirect_stages_used);
  j.field("zfreeze", k.zfreeze);
  j.field("rgba6_format", k.rgba6_format);
  j.field("dither", k.dither);
  j.field("per_pixel_depth", k.per_pixel_depth);
  j.field("ztest", k.ztest);
  j.field("efb_pixel_format", k.efb_pixel_format);
  j.field("ztex_op", k.ztex_op);
  j.field("flat_shading", k.flat_shading);
  j.field("use_dst_alpha", k.use_dst_alpha);
  j.field("logic_op_shader", k.logic_op_shader);
  j.field("logic_op_mode", k.logic_op_mode);
  j.array("ind_texmap", k.ind_texmap);
  j.array("ind_texcoord", k.ind_texcoord);
  j.begin_array("litchan");
  for (const LightChanKey& c : k.litchan) {
    j.begin_object();
    j.field("enablelighting", c.enablelighting);
    j.field("matsource", c.matsource);
    j.field("ambsource", c.ambsource);
    j.field("diffusefunc", c.diffusefunc);
    j.field("attnfunc", c.attnfunc);
    j.field("light_mask", c.light_mask);
    j.field("cel", c.cel);
    j.field("matrix_palette", c.matrix_palette);
    j.end_object();
  }
  j.end_array();
  j.begin_array("tex_gens");
  for (std::size_t i = 0; i < std::size(k.tex_gens) && i < static_cast<std::size_t>(k.num_tex_gens); ++i) {
    const TexGenKey& t = k.tex_gens[i];
    j.begin_object();
    j.field("enabled", t.enabled);
    j.field("texgentype", t.texgentype);
    j.field("sourcerow", t.sourcerow);
    j.field("inputform", t.inputform);
    j.field("projection", t.projection);
    j.field("embosssourceshift", t.embosssourceshift);
    j.field("embosslightshift", t.embosslightshift);
    j.field("postmtx_index", t.postmtx_index);
    j.field("postmtx_normalize", t.postmtx_normalize);
    j.end_object();
  }
  j.end_array();
  j.begin_array("tev_stages");
  for (std::size_t i = 0; i < std::size(k.tev_stages) && i < static_cast<std::size_t>(k.num_tev_stages); ++i) {
    const TevStageKey& s = k.tev_stages[i];
    j.begin_object();
    const std::uint8_t cc[9] = {s.cc_a, s.cc_b, s.cc_c, s.cc_d, s.cc_bias, s.cc_op, s.cc_clamp, s.cc_scale, s.cc_dest};
    const std::uint8_t ac[9] = {s.ac_a, s.ac_b, s.ac_c, s.ac_d, s.ac_bias, s.ac_op, s.ac_clamp, s.ac_scale, s.ac_dest};
    j.array("color", cc);  // a, b, c, d, bias, op, clamp, scale, dest
    j.array("alpha", ac);
    j.field("ksel_kc", s.ksel_kc);
    j.field("ksel_ka", s.ksel_ka);
    j.array("ras_swap", s.ras_swap);
    j.array("tex_swap", s.tex_swap);
    j.field("texcoord", s.tevorders_texcoord);
    j.field("texmap", s.tevorders_texmap);
    j.field("colorchan", s.tevorders_colorchan);
    j.field("order_enable", s.tevorders_enable);
    j.begin_object("indirect");
    j.field("bt", s.ind_bt);
    j.field("fmt", s.ind_fmt);
    j.field("bias", s.ind_bias);
    j.field("bs", s.ind_bs);
    j.field("matrix_index", s.ind_matrix_index);
    j.field("matrix_id", s.ind_matrix_id);
    j.field("sw", s.ind_sw);
    j.field("tw", s.ind_tw);
    j.field("utclod", s.ind_utclod);
    j.field("addprev", s.ind_addprev);
    j.field("active", s.ind_active);
    j.end_object();
    j.end_object();
  }
  j.end_array();
  j.end_object();
}

void write_textures(JsonOut& j, const DrawPlan& p) {
  j.field("texmap_mask", p.texmap_mask);
  // The flat primary texture fields (the one used texmap, or texmap 0).
  j.begin_object("texture");
  j.field("valid", p.primary.valid);
  j.field("address", p.primary.address);
  j.field("size", p.primary.size);
  j.field("format", p.primary.format);
  j.field("width", p.primary.width);
  j.field("height", p.primary.height);
  j.field("has_data", p.primary.data != nullptr);
  j.field("available", p.primary.available);
  j.field("content_hash", p.primary.content_hash);
  j.field("has_tlut", p.primary.has_tlut);
  j.field("tlut_address", p.primary.tlut_address);
  j.field("tlut_format", p.primary.tlut_format);
  j.field("tlut_entries", p.primary.tlut_entries);
  j.field("tlut_available", p.primary.tlut_available);
  j.begin_object("sampler");
  write_sampler(j, p.primary.sampler);
  j.end_object();
  j.end_object();
  // Per texmap: the valid ones, with their own sampler.
  j.begin_array("textures");
  for (std::size_t t = 0; t < std::size(p.textures); ++t) {
    const PlanTexture& x = p.textures[t];
    if (!x.valid)
      continue;
    j.begin_object();
    j.field("map", static_cast<unsigned>(t));
    j.field("address", x.address);
    j.field("size", x.size);
    j.field("format", x.format);
    j.field("width", x.width);
    j.field("height", x.height);
    j.field("has_data", x.data != nullptr);
    j.field("available", x.available);
    j.field("has_tlut", x.has_tlut);
    j.field("tlut_address", x.tlut_address);
    j.field("tlut_format", x.tlut_format);
    j.field("tlut_entries", x.tlut_entries);
    j.field("tlut_available", x.tlut_available);
    j.field("content_hash", x.content_hash);
    j.begin_object("sampler");
    write_sampler(j, x.sampler);
    j.end_object();
    j.end_object();
  }
  j.end_array();
  j.begin_array("samplers");
  for (std::size_t t = 0; t < std::size(p.samplers); ++t) {
    if (!p.samplers[t].valid)
      continue;
    j.begin_object();
    j.field("map", static_cast<unsigned>(t));
    write_sampler(j, p.samplers[t]);
    j.end_object();
  }
  j.end_array();
  j.begin_array("tmem");
  for (std::size_t t = 0; t < std::size(p.tmem); ++t) {
    const PlanTmemUnit& u = p.tmem[t];
    if (!u.valid)
      continue;
    j.begin_object();
    j.field("map", static_cast<unsigned>(t));
    j.field("manual", u.cache_manually_managed);
    j.field("even_line", u.even_line);
    j.field("odd_line", u.odd_line);
    j.field("even_base", u.even_base);
    j.field("odd_base", u.odd_base);
    j.field("even_cache_w", u.even_cache_w);
    j.field("even_cache_h", u.even_cache_h);
    j.field("odd_cache_w", u.odd_cache_w);
    j.field("odd_cache_h", u.odd_cache_h);
    j.field("even_size", u.even_size);
    j.field("odd_size", u.odd_size);
    j.field("state", u.state);
    j.field("self_overlap", u.self_overlap);
    j.end_object();
  }
  j.end_array();
  j.begin_array("texcoords");
  for (std::size_t t = 0; t < std::size(p.texcoords); ++t) {
    const PlanTexCoord& c = p.texcoords[t];
    if (!c.valid)
      continue;
    j.begin_object();
    j.field("coord", static_cast<unsigned>(t));
    j.field("scale_s", c.scale_s);
    j.field("scale_t", c.scale_t);
    j.field("range_bias_s", c.range_bias_s);
    j.field("range_bias_t", c.range_bias_t);
    j.field("cylindric_wrap_s", c.cylindric_wrap_s);
    j.field("cylindric_wrap_t", c.cylindric_wrap_t);
    j.field("line_offset", c.line_offset);
    j.field("point_offset", c.point_offset);
    j.end_object();
  }
  j.end_array();
}

void write_pixel_constants(JsonOut& j, const PixelShaderConstants& c) {
  j.begin_object("pixel_constants");
  j.rows("colors", c.colors);
  j.rows("kcolors", c.kcolors);
  j.array("alpha_ref", c.alpha_ref);
  j.array("fogcolor", c.fogcolor);
  j.array("fogi", c.fogi);
  j.array("fogf", c.fogf);
  j.rows("fogrange", c.fogrange);
  j.rows("indtexscale", c.indtexscale);
  j.rows("indtexmtx", c.indtexmtx);
  j.rows("texdims", c.texdims);
  j.array("zslope", c.zslope);
  j.array("efbscale", c.efbscale);
  j.rows("zbias", c.zbias);
  j.end_object();
}

void write_vertex_constants(JsonOut& j, const DrawPlan& p) {
  const VertexShaderConstants& c = p.constants;
  const ShaderKey& k = p.pipeline.shader;
  j.begin_object("vertex_constants");
  j.rows("posnormalmatrix", c.posnormalmatrix);
  j.rows("projection", c.projection);
  // Texture matrix rows: 3 per texgen in use.
  j.rows("texmatrices", c.texmatrices, static_cast<std::size_t>(k.num_tex_gens) * 3u);
  // The XF matrix memory is read by draws with per-vertex matrix indices and by palette batches.
  if (k.has_pos_mtx_idx != 0u || k.has_tex_mtx_idx != 0u || p.palette_slots != 0u)
    j.rows("transformmatrices", c.transformmatrices);
  j.rows("materials", c.materials);
  if (k.lit_valid != 0u) {
    unsigned used = 0;
    for (const LightChanKey& ch : k.litchan)
      if (ch.enablelighting != 0u)
        used |= ch.light_mask;
    j.begin_array("lights");
    for (std::size_t i = 0; i < std::size(c.lights); ++i) {
      if ((used & (1u << i)) == 0u)
        continue;
      const GpuLight& l = c.lights[i];
      j.begin_object();
      j.field("light", static_cast<unsigned>(i));
      j.array("color", l.color);
      j.array("cosatt", l.cosatt);
      j.array("distatt", l.distatt);
      j.array("pos", l.pos);
      j.array("dir", l.dir);
      j.end_object();
    }
    j.end_array();
  }
  j.array("cached_normal", c.cached_normal);
  j.array("cached_tangent", c.cached_tangent);
  j.array("cached_binormal", c.cached_binormal);
  if (k.dualtex_enabled != 0u)
    j.rows("posttransformmatrices", c.posttransformmatrices);
  j.array("pixelcentercorrection", c.pixelcentercorrection);
  j.array("viewport_size", c.viewport_size);
  j.end_object();
}

void build_draw(std::string& s, const DrawPlan& p, const GpStateDumpMeta& meta) {
  JsonOut j(s);
  j.begin_object();
  write_meta(j, meta, "draw");
  j.field("ok", p.ok);
  if (p.skip_reason != nullptr)
    j.field("skip_reason", p.skip_reason);
  else
    j.null_field("skip_reason");
  j.field("vertex_count", p.vertex_count);
  j.field("index_count", static_cast<unsigned long long>(p.indices.size()));
  j.field("compact_vertices", p.compact_vertices);
  j.field("vertex_stride", p.vertex_stride);
  j.field("vertices_fnv", fnv1a(p.vertices.data(), p.vertices.size() * sizeof(float)));
  j.field("indices_fnv", fnv1a(p.indices.data(), p.indices.size() * sizeof(std::uint16_t)));
  write_pipeline(j, p.pipeline);
  write_shader(j, p.pipeline.shader);
  j.field("viewport_valid", p.viewport_valid);
  j.array("viewport", p.viewport);
  j.array("viewport_offset", p.viewport_offset);
  j.field("vertex_depth_range", p.vertex_depth_range);
  write_textures(j, p);
  j.begin_object("scissor");
  j.field("valid", p.scissor_valid);
  j.begin_array("rects");
  for (std::size_t i = 0; i < std::size(p.scissor_rects) && i < static_cast<std::size_t>(p.scissor_rect_count); ++i) {
    const PlanScissorRect& r = p.scissor_rects[i];
    j.begin_object();
    j.field("x0", r.x0);
    j.field("y0", r.y0);
    j.field("x1", r.x1);
    j.field("y1", r.y1);
    j.field("x_off", r.x_off);
    j.field("y_off", r.y_off);
    j.end_object();
  }
  j.end_array();
  j.end_object();
  j.begin_object("pe");
  j.field("valid", p.pe_control_valid);
  j.field("pixel_format", p.efb_pixel_format);
  j.field("z_format", p.efb_z_format);
  j.field("early_ztest", p.early_ztest);
  j.end_object();
  j.begin_object("zslope");
  j.field("valid", p.zslope_valid);
  j.field("dfdx", p.zslope_dfdx);
  j.field("dfdy", p.zslope_dfdy);
  j.field("f0", p.zslope_f0);
  j.end_object();
  write_pixel_constants(j, p.pixel_constants);
  write_vertex_constants(j, p);
  j.field("palette_slots", p.palette_slots);
  j.field("subdraws", static_cast<unsigned long long>(p.subdraws.size()));
  j.end_object();
}

void build_copy(std::string& s, const EfbCopyCommand& c, const GpStateDumpMeta& meta) {
  JsonOut j(s);
  j.begin_object();
  write_meta(j, meta, "copy");
  j.field("dest_address", c.dest_address);
  j.field("byte_size", c.byte_size);
  j.field("format", c.format);
  j.field("src_x", c.src_x);
  j.field("src_y", c.src_y);
  j.field("width", c.width);
  j.field("height", c.height);
  j.field("clear", c.clear);
  const std::uint32_t clear_rgba[4] = {c.clear_r, c.clear_g, c.clear_b, c.clear_a};
  j.array("clear_color", clear_rgba);
  j.field("clear_z", c.clear_z);
  j.field("color_update", c.color_update);
  j.field("alpha_update", c.alpha_update);
  j.field("depth_update", c.depth_update);
  j.field("half_scale", c.half_scale);
  j.field("clamp_top", c.clamp_top);
  j.field("clamp_bottom", c.clamp_bottom);
  j.field("is_intensity", c.is_intensity);
  j.field("copy_to_xfb", c.copy_to_xfb);
  j.field("gamma", c.gamma);
  j.field("gamma_rcp", c.gamma_rcp);
  j.field("apply_gamma", c.apply_gamma);
  j.array("filter_w", c.filter_w);
  j.array("filter_row", c.filter_row);
  j.field("all_filter_coefs_needed", c.all_filter_coefs_needed);
  j.field("filter_can_overflow", c.filter_can_overflow);
  j.field("dest_stride_bytes", c.dest_stride_bytes);
  j.field("xfb_height", c.xfb_height);
  j.field("frame_to_field", c.frame_to_field);
  j.field("efb_pixel_format", c.efb_pixel_format);
  j.end_object();
}

// One JSON object per line; nothing is written for an object that could not be built.
bool put_line(std::FILE* file, std::string text) {
  if (file == nullptr || text.empty()) return false;
  text.push_back('\n');
  return std::fwrite(text.data(), 1, text.size(), file) == text.size();
}

// The builders allocate; an allocation failure gives an empty object rather than an exception.
template <class Build>
std::string build_or_empty(std::size_t reserve, Build&& build) {
  try {
    std::string json;
    json.reserve(reserve);
    build(json);
    return json;
  } catch (...) {
    return {};
  }
}

}  // namespace

std::string plan_state_json(const DrawPlan& plan, const GpStateDumpMeta& meta) {
  return build_or_empty(8192, [&](std::string& json) { build_draw(json, plan, meta); });
}

std::string copy_state_json(const EfbCopyCommand& cmd, const GpStateDumpMeta& meta) {
  return build_or_empty(1024, [&](std::string& json) { build_copy(json, cmd, meta); });
}

bool dump_plan_line(std::FILE* out, const DrawPlan& plan, const GpStateDumpMeta& meta) {
  return out != nullptr && put_line(out, plan_state_json(plan, meta));
}

bool dump_copy_line(std::FILE* out, const EfbCopyCommand& cmd, const GpStateDumpMeta& meta) {
  return out != nullptr && put_line(out, copy_state_json(cmd, meta));
}

}  // namespace nimbus::gxcore
