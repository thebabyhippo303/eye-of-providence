// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Destination-dependent GX shaders and conservative bounds shared by the window
// and offscreen encoders. Neither path needs a readback to host memory.
#include <nimbus/gxcore/gxcore.hpp>
#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <string>
#include <string_view>

namespace nimbus::gxcore::pixels {
namespace core = nimbus::gxcore;

// The EFB stores the upper n bits. Select their nearest UNORM8 code
// explicitly so the last rounding step is the same on every host.
inline constexpr float clear_level(std::uint32_t channel, unsigned bits) {
  const unsigned maximum = (1u << bits) - 1u;
  const unsigned code = channel >> (8u - bits);
  return float((code * 255u + maximum / 2u) / maximum) / 255.f;
}


inline bool dualOutput(const core::PipelineKey& k, bool dual) {
  return dual && k.shader.tev_valid && k.shader.use_dst_alpha && !k.logic_op_enable;
}

// Fixed-function blend factors cannot implement bitwise AND, XOR,
// or the other binary truth tables exactly. These draws need the prior texel.
inline bool ordered(const core::PipelineKey& k, bool dual) {
  // These TEV operations are already exact in GXCore. Invert uses one
  // minus the destination color, the others only need the incoming pixel.
  if (k.logic_op_enable && k.shader.tev_valid && !k.shader.use_dst_alpha) {
    switch (static_cast<core::LogicOp>(k.logic_op_mode)) {
    case core::LogicOp::Clear:
    case core::LogicOp::Copy:
    case core::LogicOp::Invert:
    case core::LogicOp::CopyInverted:
    case core::LogicOp::Set: return false;
    default: break;
    }
  }
  return k.logic_op_enable || (k.shader.use_dst_alpha && !dualOutput(k,dual));
}

// The device-independent vertex and TEV calculation remain GXCore's. These are
// the exact fragment entry signatures emitted by wgsl.cpp and tev.cpp.
inline void replaceOne(std::string& program, std::string_view oldPart, std::string_view newPart) {
  const auto at = program.find(oldPart);
  if (at == std::string::npos || program.find(oldPart,at+oldPart.size()) != std::string::npos)
    throw std::runtime_error("GX: unexpected GXCore fragment output declaration");
  program.replace(at,oldPart.size(),newPart);
}

// WGSL gx_keep(v, f): the value EFB pixel format f keeps of an 8-bit result v (0..1): RGBA6_Z24 (1) the top 6 bits of
// each channel, RGB565_Z16 (2) the colour's top 5, 6 and 5 (gxcore's fragment result keeps the same, eop_gc_efb_format.hpp)
inline const char* keep_wgsl() {
  return "\nfn gx_level8(v: vec4f) -> vec4u { return vec4u(round(clamp(v, vec4f(0.0), vec4f(1.0)) * 255.0)); }\n"
         "fn gx_keep(v: vec4f, f: u32) -> vec4f {\n"
         "  let c = gx_level8(v);\n"
         "  if (f == 1u) { return round(vec4f(c >> vec4u(2u)) * (255.0 / 63.0)) / 255.0; }\n"
         "  if (f == 2u) { return vec4f(round(vec3f(c.rgb >> vec3u(3u, 2u, 3u)) * 255.0 / vec3f(31.0, 63.0, 31.0)) / 255.0, v.a); }\n"
         "  return v;\n"
         "}\n";
}

// (an EFB with no alpha plane, every format but RGBA6_Z24, reads its alpha as 1: see gx_raster::factor)
inline std::string rgbFactor(unsigned code, bool source, bool alphaPlane = true) {
  const char* f[] = {"vec3f(0.0)", "vec3f(1.0)", source ? "d.rgb" : "s.rgb",
                     source ? "(vec3f(1.0)-d.rgb)" : "(vec3f(1.0)-s.rgb)",
                     "vec3f(a)", "vec3f(1.0-a)", alphaPlane ? "vec3f(d.a)" : "vec3f(1.0)", alphaPlane ? "vec3f(1.0-d.a)" : "vec3f(0.0)"};
  return f[code & 7u];
}

inline std::string shader(const core::PipelineKey& k, bool dual, bool compact = false,
                          const core::WgslOptions& wgsl = {}, bool perSample = false) {
  auto code = k.shader;
  if (k.logic_op_enable && ordered(k,dual)) code.logic_op_shader = 0;  // no pre-inversion by the approximate path
  auto program = core::draw_shader_wgsl(code,compact,wgsl);
  if (dualOutput(k,dual)) {
    replaceOne(program, "@location(0) color: vec4f,", "@location(0) @blend_src(0) color: vec4f,");
    return "enable dual_source_blending;\n" + program;
  }
  if (!ordered(k,dual)) return program;
  const bool hasAlpha = code.tev_valid && code.use_dst_alpha;
  const bool hasDepth = code.tev_valid && code.per_pixel_depth;
  const bool structured = hasAlpha || hasDepth;
  if (structured) {
    if (hasAlpha)
      replaceOne(program, "@location(0) @blend_src(1) blend_src: vec4f,", "blend_src: vec4f,");
    replaceOne(program, "@fragment\nfn fs_main(in: VertexOut) -> FragOut",
                        "fn gx_source(in: VertexOut) -> FragOut");
  } else {
    replaceOne(program, "@fragment\nfn fs_main(in: VertexOut) -> @location(0) vec4f",
                        "fn gx_source(in: VertexOut) -> vec4f");
  }
  program += keep_wgsl();
  program += perSample ? "\n@group(0) @binding(0) var prior_color: texture_multisampled_2d<f32>;\n"
                       : "\n@group(0) @binding(0) var prior_color: texture_2d<f32>;\n";
  if (k.shader.use_dst_alpha && !hasAlpha)
    program += "@group(0) @binding(1) var<uniform> fixed_alpha: u32;\n";
  if (hasDepth)
    program += "struct GxResult { @location(0) color: vec4f, @builtin(frag_depth) depth: f32, };\n";
  program += perSample ? "@fragment\nfn fs_main(in: VertexOut, @builtin(sample_index) sample_id: u32) -> "
                       : "@fragment\nfn fs_main(in: VertexOut) -> ";
  program += hasDepth ? "GxResult {\n" : "@location(0) vec4f {\n";
  program += "  let raw = gx_source(in);\n";
  program += structured ? "  let s = raw.color;\n" : "  let s = raw;\n";
  program += perSample ? "  let d = textureLoad(prior_color,vec2i(in.pos.xy),i32(sample_id));\n"
                       : "  let d = textureLoad(prior_color,vec2i(in.pos.xy),0);\n";
  if (k.logic_op_enable) {
    static constexpr const char* truth[] = {
      "vec4u(0u)", "left & right", "left & (~right)", "left",
      "(~left) & right", "right", "left ^ right", "left | right",
      "~(left | right)", "~(left ^ right)", "~right", "left | (~right)",
      "~left", "(~left) | right", "~(left & right)", "vec4u(levels)"
    };
    // (the levels the EFB keeps: a logic op on them is the op on the 8-bit values with the low bits dropped after)
    const bool rgb565 = wgsl.efb_rgb565 && k.shader.efb_pixel_format == 2u;
    program += code.rgba6_format ? "  let levels = vec4u(63u);\n" : rgb565 ? "  let levels = vec4u(31u, 63u, 31u, 255u);\n" : "  let levels = vec4u(255u);\n";
    program += "  let left = vec4u(round(s*vec4f(levels)));\n"
               "  let right = vec4u(round(d*vec4f(levels)));\n"
               "  var outColor = vec4f((";
    program += truth[k.logic_op_mode & 15u];
    program += ") & levels) / vec4f(levels);\n";
    if (code.rgba6_format || rgb565) program += "  outColor = round(outColor * 255.0) / 255.0;\n";
  } else {
    program += hasAlpha ? "  let a = raw.blend_src.a;\n" : "  let a = s.a;\n";
    if (k.blend_subtract) {
      program += "  var outColor = vec4f(d.rgb - s.rgb,s.a);\n";
    } else if (k.blend_enable) {
      const bool alphaPlane = k.shader.efb_pixel_format == 1u;
      program += "  var outColor = vec4f(s.rgb * " + rgbFactor(k.src_factor,true,alphaPlane) +
                 " + d.rgb * " + rgbFactor(k.dst_factor,false,alphaPlane) + ",s.a);\n";
    } else {
      program += "  var outColor = s;\n";
    }
  }
  {   // a blend's result, kept in the EFB's bits (a logic op's already is)
    const unsigned f = k.shader.efb_pixel_format;
    if (!k.logic_op_enable && (f == 1u || (f == 2u && wgsl.efb_rgb565)))
      program += "  outColor = gx_keep(outColor, " + std::to_string(f) + "u);\n";
  }
  if (k.shader.use_dst_alpha) {
    program += hasAlpha ? "  outColor.a = s.a;\n" : "  outColor.a = round(f32(fixed_alpha >> 2u) * (255.0 / 63.0)) / 255.0;\n";
  }
  program += hasDepth ? "  return GxResult(outColor,raw.depth);\n}\n" : "  return outColor;\n}\n";
  return program;
}

// A snapshot can serve several adjacent triangles when none reads a pixel
// written by an earlier triangle in the same group. Stay in framebuffer pixels.
struct Region {
  unsigned x0,y0,x1,y1;
  bool empty() const { return x0>=x1 || y0>=y1; }
  bool overlaps(Region b) const { return x0<b.x1 && b.x0<x1 && y0<b.y1 && b.y0<y1; }
  void include(Region b) {
    x0=std::min(x0,b.x0); y0=std::min(y0,b.y0);
    x1=std::max(x1,b.x1); y1=std::max(y1,b.y1);
  }
};

// Only take the tight-bounds path for axis-aligned orthographic sprites with
// an identity model transform. Unknown and 3D draws use the entire scissor.
inline bool sprites(const core::DrawPlan& p, unsigned scale) {
  const auto& sh=p.pipeline.shader;
  if (!p.viewport_valid || sh.has_pos_mtx_idx || sh.dualtex_enabled || p.palette_slots ||
      !p.subdraws.empty() || p.vertex_stride < 16 || p.vertex_stride % sizeof(float) ||
      (!p.compact_vertices && p.vertex_stride != core::kVertexStrideBytes) ||
      p.gpu_decode || sh.litchan[0].matrix_palette) return false;
  const auto& v=p.viewport;
  if (!(v[0]>0 && v[1]<0 && v[0]*scale<=4096 && -v[1]*scale<=4096 &&
        std::fabs(v[3])<=4096 && std::fabs(v[4])<=4096)) return false;
  const auto& c=p.constants;
  for (unsigned row=0;row<3;++row)
    for (unsigned col=0;col<4;++col)
      if (c.posnormalmatrix[row][col]!=(row==col?1.f:0.f)) return false;
  const auto& m=c.projection;
  return m[3][0]==0 && m[3][1]==0 && m[3][2]==0 && m[3][3]==1 &&
         m[0][1]==0 && m[0][2]==0 && m[1][0]==0 && m[1][2]==0 &&
         m[2][0]==0 && m[2][1]==0 && std::fabs(m[0][3])<=4 && std::fabs(m[1][3])<=4;
}

inline Region spriteRegion(const core::DrawPlan& p, std::size_t at, unsigned scale,
                           Region clip, unsigned& count, bool multi = false) {
  const auto& m=p.constants.projection;
  const auto& v=p.viewport;
  double x0=clip.x1, y0=clip.y1, x1=clip.x0, y1=clip.y0;
  const float* pos[6]{};
  const unsigned n=(at+6<=p.indices.size()) ? 6 : 3;
  for (unsigned j=0;j<n;++j) {
    const std::size_t i=p.indices[at+j];
    // Both layouts keep XYZ at byte zero. Compact records have a smaller stride.
    const std::size_t stride=p.vertex_stride/sizeof(float);
    if (i>=p.vertex_count || stride<3 || (i+1)>p.vertices.size()/stride) return clip;
    pos[j]=p.vertices.data()+i*stride;
    if (j>=3) continue;
    const double u=double(pos[j][0])*m[0][0]+m[0][3];
    const double t=double(pos[j][1])*m[1][1]+m[1][3];
    if (!(std::fabs(u)<=4 && std::fabs(t)<=4 && std::isfinite(pos[j][2]))) return clip;
    const double x=(u*v[0]+v[3]-p.viewport_offset[0])*scale;
    const double y=(t*v[1]+v[4]-p.viewport_offset[1])*scale;
    x0=std::min(x0,x); y0=std::min(y0,y);
    x1=std::max(x1,x); y1=std::max(y1,y);
  }
  // Two triangles of a rectangle share a diagonal and cannot cover the same
  // sample. Check positions, including Z, rather than assuming index order.
  if (n==6 && pos[0][1]==pos[1][1] && pos[1][0]==pos[2][0] &&
      pos[0][0]==pos[3][0] && pos[0][1]==pos[3][1] &&
      pos[2][0]==pos[4][0] && pos[2][1]==pos[4][1] &&
      pos[5][0]==pos[0][0] && pos[5][1]==pos[2][1] &&
      pos[0][2]==pos[1][2] && pos[0][2]==pos[2][2] && pos[0][2]==pos[3][2] &&
      pos[0][2]==pos[4][2] && pos[0][2]==pos[5][2]) count=6;
  // Allow a quarter pixel for rounding. With MSAA any point within
  // the pixel can be sampled, including both sides of its center.
  const double pad = multi ? .75 : .25;
  auto lo=[pad](double x,unsigned l,unsigned h) {
    return unsigned(std::clamp(std::ceil(x-.5-pad),double(l),double(h)));
  };
  auto hi=[pad](double x,unsigned l,unsigned h) {
    return unsigned(std::clamp(std::floor(x-.5+pad)+1,double(l),double(h)));
  };
  return {lo(x0,clip.x0,clip.x1),lo(y0,clip.y0,clip.y1),
          hi(x1,clip.x0,clip.x1),hi(y1,clip.y0,clip.y1)};
}

// The console fills every pixel whose center a rectangle covers, so a 2D
// rectangle meant to fill the drawing area may start or end up to half a pixel
// inside its outermost pixels (RenderWare moves its 2D by half a pixel). With
// several samples a pixel, at a raised internal resolution or with MSAA, such an
// edge leaves a strip of those pixels unpainted. What was there before stays: as
// a thin line along the screen's border beside a picture or a fade, or inside a
// texture copied from a corner of the EFB that the game wiped first.
// rows receives the projection's x and y rows with which the rectangle's edges
// in the outermost pixels of the scissor area reach the area's border. Nothing
// lies beyond it that they could cover. Edges inside the area stay where they
// are: neighbours would overlap, blend twice or part. A picture stretches by
// less than half a pixel, and only if the edge misses a sample: gap is the
// distance from a pixel's border to its nearest sample, in console pixels.
// Vertices, texture coordinates, depth and shader stay as they are, so the
// rectangle must have one depth: a tilted one is a mesh's, and its next pass
// compares depths at the same positions. The projection may be a perspective
// one: some games draw their menus through a camera, at one distance. False if
// no edge moves.
inline bool whole_pixel_edges(const core::DrawPlan& p, double gap, float rows[2][4]) {
  const auto& k=p.pipeline;
  const auto& sh=k.shader;
  if (p.indices.size()!=6 || p.vertex_count<4 || p.vertex_count>6 || !p.viewport_valid || p.gpu_decode ||
      sh.has_pos_mtx_idx || sh.litchan[0].matrix_palette || p.palette_slots || !p.subdraws.empty() ||
      k.logic_op_enable || (p.scissor_valid && p.scissor_rect_count!=1)) return false;
  const auto& c=p.constants;
  const auto& m=c.projection;
  const auto& v=p.viewport;
  if (!(v[0]>0 && v[1]<0)) return false;
  const std::size_t stride=p.vertex_stride/sizeof(float);
  if (stride<3 || p.vertices.size()/stride<p.vertex_count) return false;

  // Each corner in console pixels, as the vertex shader and the viewport place it.
  double center[2], lo[2], hi[2], at[6][2], depth=0, distance=1;
  for (unsigned a=0;a<2;++a)
    center[a]=double(v[3+a])-p.viewport_offset[a]-(sh.dualtex_enabled ? double(c.pixelcentercorrection[a])*v[a] : 0.0);
  for (unsigned i=0;i<6;++i) {
    if (p.indices[i]>=p.vertex_count) return false;
    const float* o=p.vertices.data()+p.indices[i]*stride;
    double view[3];
    for (unsigned r=0;r<3;++r) {
      const auto& n=c.posnormalmatrix[r];
      view[r]=double(n[0])*o[0]+double(n[1])*o[1]+double(n[2])*o[2]+n[3];
    }
    const auto row=[&](unsigned r) { return m[r][0]*view[0]+m[r][1]*view[1]+m[r][2]*view[2]+m[r][3]; };
    const double w=row(3), z=row(2)/w;
    if (!(w>0)) return false;
    if (!i) depth=z, distance=w;
    else if (!(std::fabs(z-depth)<=1e-7 && std::fabs(w-distance)<=1e-6*distance)) return false;
    for (unsigned a=0;a<2;++a) {
      at[i][a]=center[a]+row(a)/w*v[a];
      if (!(std::fabs(at[i][a])<=4096)) return false;
      lo[a]=i ? std::min(lo[a],at[i][a]) : at[i][a];
      hi[a]=i ? std::max(hi[a],at[i][a]) : at[i][a];
    }
  }
  // A rectangle: every vertex on a corner, and the two triangles on opposite
  // sides of one diagonal, so the corners they leave out face each other.
  unsigned missing[2]{6u,6u};
  for (unsigned t=0;t<2;++t) {
    unsigned seen=0;
    for (unsigned i=t*3;i<t*3+3;++i) {
      unsigned corner=0;
      for (unsigned a=0;a<2;++a) {
        if (std::fabs(at[i][a]-hi[a])<=1.0/256) corner|=1u<<a;
        else if (std::fabs(at[i][a]-lo[a])>1.0/256) return false;
      }
      seen|=1u<<corner;
      missing[t]-=std::min(corner,missing[t]);
    }
    if (seen!=(15u^(1u<<missing[t]))) return false;
  }
  if ((missing[0]^missing[1])!=3u) return false;

  const auto& s=p.scissor_rects[0];
  const int area[2][2]={{p.scissor_valid ? s.x0 : 0, p.scissor_valid ? s.x1 : 640},
                        {p.scissor_valid ? s.y0 : 0, p.scissor_valid ? s.y1 : 528}};
  bool moved=false;
  for (unsigned a=0;a<2;++a) {
    // The first pixel it fills on the console, and the one after the last.
    const double first=std::ceil(lo[a]-.5), end=std::ceil(hi[a]-.5);
    if (!(end>first)) return false; // the console shows nothing of it
    // (A sample on the edge itself counts as missed.)
    const double miss=std::max(gap-1e-3,1.0/256);
    const bool out0=first==area[a][0] && lo[a]-first>miss, out1=end==area[a][1] && end-hi[a]>miss;
    const double x0=out0 ? first : lo[a], x1=out1 ? end : hi[a];
    moved|=out0 || out1;
    // x -> x0 + (x - lo) * scale in pixels, as a change of the projection row
    const double scale=(x1-x0)/(hi[a]-lo[a]), shift=(x0-center[a]+(center[a]-lo[a])*scale)/v[a];
    for (unsigned j=0;j<4;++j) rows[a][j]=float(m[a][j]*scale+m[3][j]*shift);
  }
  return moved;
}

// Whether a draw cuts a see-through pattern into itself with a screen-door mask: a stage repeats a map of at most 32x32
// texels, in both directions, over a coordinate whose scale (SU_SSIZE / SU_TSIZE) is at least four times as large, and
// the alpha test can drop pixels (Harvest Moon: A Wonderful Life, a building in front of the player).
inline bool screen_door(const core::DrawPlan& p) {
  const auto& sh=p.pipeline.shader;
  constexpr auto kAlways=std::uint8_t(core::CompareMode::Always);
  if (!sh.textured || !p.pipeline.color_update || (sh.alpha_comp0==kAlways && sh.alpha_comp1==kAlways)) return false;
  for (unsigned st=0;st<sh.num_tev_stages && st<core::kMaxTevStages;++st) {
    const auto& stage=sh.tev_stages[st];
    if (!stage.tevorders_enable || stage.tevorders_texcoord>=sh.num_tex_gens || stage.tevorders_texcoord>=core::kMaxTexGens) continue;
    const unsigned map=stage.tevorders_texmap&7u;
    const auto& tex=p.texmap_mask ? p.textures[map] : p.primary;
    const auto& sampler=p.texmap_mask ? p.samplers[map] : p.primary.sampler;
    const auto& coord=p.texcoords[stage.tevorders_texcoord];
    if (tex.valid && coord.valid && tex.width && tex.height && tex.width<=32u && tex.height<=32u && sampler.wrap_s==1u &&
        sampler.wrap_t==1u && coord.scale_s>=4u*tex.width && coord.scale_t>=4u*tex.height) return true;
  }
  return false;
}

// Maps to clamp instead of repeating them, one bit each, in s and in t.
struct ClampedMaps {
  std::uint8_t s{}, t{};
  explicit operator bool() const { return s || t; }
};

// A 2D piece that shows its map texel by texel, one console pixel each: on the console every sample is a texel's
// center, so filtering changes nothing. With several samples a pixel, those nearest the piece's edge lie past the
// center of the map's outermost texel, and a map set to repeat mixes in its opposite edge: a thin line down the side of
// a window frame or a tile. Where the map does not repeat inside the piece it can be clamped instead; the samples the
// console takes stay what they are. Counts for a draw of rectangles under an orthographic projection, all of them, and
// for a map only if every stage that reads it does so this way.
inline ClampedMaps whole_texel_edges(const core::DrawPlan& p) {
  const auto& sh=p.pipeline.shader;
  const auto& c=p.constants;
  const auto& m=c.projection;
  const std::size_t count=p.indices.size();
  if (!(m[3][0]==0 && m[3][1]==0 && m[3][2]==0 && m[3][3]==1) || count<6 || count>6*96 || count%6 || !sh.textured ||
      p.gpu_decode || !p.viewport_valid || sh.has_pos_mtx_idx || sh.has_tex_mtx_idx || sh.litchan[0].matrix_palette ||
      p.palette_slots || !p.subdraws.empty() || sh.n_indirect_stages_used) return {};
  const auto sampler=[&](unsigned map) -> const core::PlanSampler& { return p.texmap_mask ? p.samplers[map] : p.primary.sampler; };
  const auto repeats=[&](unsigned map) {
    const auto& s=sampler(map);
    return (s.host_address_u==1u || s.host_address_v==1u) && (s.host_mag || s.host_min);
  };
  const std::size_t stride=p.vertex_stride/sizeof(float);
  if (stride<3 || p.vertices.size()/stride<p.vertex_count) return {};
  const auto layout=core::compact_vertex_layout(sh);
  std::uint8_t readS=0xffu, readT=0xffu, read=0;  // the stages so far allow it; the maps they read
  for (unsigned st=0;st<sh.num_tev_stages && st<core::kMaxTevStages;++st) {
    const auto& stage=sh.tev_stages[st];
    if (!stage.tevorders_enable) continue;
    const unsigned map=stage.tevorders_texmap&7u, bit=1u<<map;
    const unsigned gen=stage.tevorders_texcoord<sh.num_tex_gens ? stage.tevorders_texcoord : 0u;
    read|=std::uint8_t(bit);
    if (!(readS&bit) && !(readT&bit)) continue;
    const auto refuse=[&] { readS&=std::uint8_t(~bit); readT&=std::uint8_t(~bit); };
    const auto& g=sh.tex_gens[gen];
    const auto& tex=p.texmap_mask ? p.textures[map] : p.primary;
    const auto& coord=p.texcoords[gen];
    const unsigned from=unsigned(g.sourcerow)-5u;   // the vertex's texture coordinate the generator reads
    if (!repeats(map) || gen>=core::kMaxTexGens || sh.num_tex_gens==0 || g.texgentype || g.projection || g.inputform ||
        from>=core::kMaxTexGens || !tex.valid || !coord.valid || coord.scale_s!=tex.width || coord.scale_t!=tex.height) { refuse(); continue; }
    const std::int32_t at=p.compact_vertices ? layout.uv[from] : std::int32_t(core::kVertexUvOffset+8u*from);
    if (at<0 || std::size_t(at)/4+2>stride) { refuse(); continue; }
    double post[3][4]={{1,0,0,0},{0,1,0,0},{0,0,1,0}};
    if (sh.dualtex_enabled) {
      if (g.postmtx_normalize) { refuse(); continue; }
      for (unsigned r=0;r<3;++r)
        for (unsigned k=0;k<4;++k) post[r][k]=c.posttransformmatrices[(g.postmtx_index+r)&63u][k];
    }
    // Pixel position and texel coordinate of a corner, each along x / s and along y / t.
    struct Corner { double pixel[2], texel[2]; bool ok; };
    const auto corner=[&](unsigned index) -> Corner {
      if (index>=p.vertex_count) return {{0,0},{0,0},false};
      const float* v=p.vertices.data()+std::size_t(index)*stride;
      const float* uv=v+at/4;
      double view[3], q[3], out[3];
      for (unsigned r=0;r<3;++r) {
        const auto& n=c.posnormalmatrix[r];
        view[r]=double(n[0])*v[0]+double(n[1])*v[1]+double(n[2])*v[2]+n[3];
      }
      for (unsigned r=0;r<2;++r) {
        const auto& row=c.texmatrices[3u*gen+r];
        q[r]=double(row[0])*uv[0]+double(row[1])*uv[1]+row[2]+row[3];
      }
      q[2]=1;
      for (unsigned r=0;r<3;++r) out[r]=post[r][0]*q[0]+post[r][1]*q[1]+post[r][2]*q[2]+post[r][3];
      Corner k{{0,0},{out[0]*coord.scale_s,out[1]*coord.scale_t},std::fabs(out[2]-1)<1e-6};
      for (unsigned a=0;a<2;++a) k.pixel[a]=(m[a][0]*view[0]+m[a][1]*view[1]+m[a][2]*view[2]+m[a][3])*p.viewport[a];
      return k;
    };
    const double size[2]={double(tex.width),double(tex.height)};
    bool whole[2]={true,true}, border[2]={false,false};   // texel by texel, inside the map; and up to the map's border
    for (std::size_t i=0;i<count && (whole[0] || whole[1]);i+=6) {
      const Corner first=corner(p.indices[i]);
      double turn[2]={0,0};   // +1 or -1: the map runs along the axis or against it
      for (unsigned j=0;j<6;++j) {
        const Corner k=j ? corner(p.indices[i+j]) : first;
        if (!k.ok) { whole[0]=whole[1]=false; break; }
        for (unsigned a=0;a<2;++a) {
          const double pixels=k.pixel[a]-first.pixel[a], texels=k.texel[a]-first.texel[a];
          if (turn[a]==0 && std::fabs(pixels)>.5) turn[a]=pixels*texels>0 ? 1 : -1;
          whole[a]=whole[a] && std::fabs(texels-turn[a]*pixels)<1./32 && k.texel[a]>-1./32 && k.texel[a]<size[a]+1./32;
          border[a]=border[a] || k.texel[a]<.5 || k.texel[a]>size[a]-.5;
        }
      }
    }
    if (!whole[0] || !border[0] || sampler(map).host_address_u!=1u) readS&=std::uint8_t(~bit);
    if (!whole[1] || !border[1] || sampler(map).host_address_v!=1u) readT&=std::uint8_t(~bit);
  }
  return {std::uint8_t(readS&read),std::uint8_t(readT&read)};
}

inline void clamp_maps(core::DrawPlan& p, ClampedMaps maps) {
  for (unsigned map=0;map<8;++map) {
    if (!((maps.s|maps.t)>>map&1u)) continue;
    auto& s=p.texmap_mask ? p.samplers[map] : p.primary.sampler;
    if (maps.s>>map&1u) s.host_address_u=0;
    if (maps.t>>map&1u) s.host_address_v=0;
  }
}

} // namespace nimbus::gxcore::pixels
