// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Eye of Providence, GameCube: what the EFB keeps in each pixel format (PE control, BP 0x43 bits 0-2), and its contents
// when a frame changes the format. The EFB is an RGBA8 texture whatever the format; each format keeps only its bits:
//   - RGB8_Z24: 8 bits a colour, no alpha plane. RGBA6_Z24: the top 6 bits of each colour and of alpha (gxcore's fragment
//     result). RGB565_Z16: the top 5, 6 and 5 bits, no alpha plane (WgslOptions::efb_rgb565). Stored as levels over 63,
//     or 31 / 63 / 31, as gxcore stores RGBA6.
//   - A draw through the GPU's blend unit (a blend, a subtraction, a logic op made by blending) leaves 8-bit results; in a
//     format of fewer bits, requantize() keeps their top bits again, over the draw's region, before anything reads them.
//     (A draw whose blending the shader makes, gx_pixels::ordered, keeps them in the shader: keep_wgsl.)
//   - When the format changes between two things that use the EFB, reinterpret() reads its bits in the new format:
//     RGB8 <-> RGBA6 repacks the 24 bits (Dolphin's FramebufferShaderGen RGB8ToRGBA6 / RGBA6ToRGB8). A change to or from
//     RGB565 keeps the colours (Dolphin copies them as they are) and RGB565 keeps their top bits. Depth is not
//     reinterpreted (nor in Dolphin). Other formats (Z24, the YUV ones) are left as they are.
// Measured against Dolphin: the RGBA6 quantisation, the RGB8 <-> RGBA6 repacking, a missing alpha plane read as 1 in
// blending (eop_gc_raster.hpp, eop_gc_pixels.hpp). Inferred from the formats (Dolphin keeps 8 bits): RGB565's 5/6/5,
// the top bits kept again after the blend unit, and RGB565 on entering it. Not modelled: RGB565_Z16's anti-aliasing (three
// samples a pixel, the sample pattern BP 0x01-0x04 and the copy filter's taps that combine them): its EFB is one sample a
// pixel here, and dithering is RGBA6's only, as in Dolphin.
#include "eop_gc_pixels.hpp"

#include <array>
#include <map>
#include <string>
#include <vector>

namespace eop::gx_efb {
namespace core = nimbus::gxcore;

enum : std::uint8_t { kRGB8 = 0, kRGBA6 = 1, kRGB565 = 2 };
inline bool has_alpha(std::uint8_t format) { return format == kRGBA6; }
inline bool quantizes(std::uint8_t format) { return format == kRGBA6 || format == kRGB565; }
inline bool colour_format(std::uint8_t format) { return format <= kRGB565; }

// A draw that needs requantize(): its colour or alpha goes through the GPU's blend unit in a format of fewer bits
inline bool blends_unit(const core::DrawPlan& p, bool dual) {
  const core::PipelineKey& k = p.pipeline;
  return quantizes(k.shader.efb_pixel_format) && !gx_pixels::ordered(k, dual) && (k.color_update || k.alpha_update) &&
         (k.blend_enable || k.blend_subtract || k.logic_op_enable);
}

// A draw that reads the EFB where it writes: a blend, a subtraction, a logic op, or a destination read in the shader
inline bool reads_destination(const core::DrawPlan& p, bool dual) {
  const core::PipelineKey& k = p.pipeline;
  return k.blend_enable || k.blend_subtract || k.logic_op_enable || gx_pixels::ordered(k, dual);
}

// Where a draw can write, in target pixels: its sprites' bounds (gx_pixels::sprites), else its scissor
inline gx_pixels::Region draw_region(const core::DrawPlan& p, unsigned scale) {
  const gx_pixels::Region clip = gx_pixels::clipRegion(p, scale);
  if (clip.empty() || !gx_pixels::sprites(p, scale)) return clip;
  gx_pixels::Region all{};
  bool any = false;
  for (std::size_t i = 0; i + 2 < p.indices.size();) {
    unsigned n = 3;
    const gx_pixels::Region r = gx_pixels::spriteRegion(p, i, scale, clip, n);
    if (!r.empty()) {
      if (!any) all = r;
      else all.include(r);
      any = true;
    }
    i += n;
  }
  return all;
}

class Formats {
 public:
  explicit Formats(const wgpu::Device& device) : device_(device) {}

  // The region draws through the blend unit (blends_unit) wrote, its top bits again: the caller keeps it until something
  // reads it (reads_destination there, a copy, a format change). `snapshot` is a texture of the EFB's size and format
  // with TextureBinding | CopyDst. The pass is ended before and begun again after by the caller.
  void requantize(wgpu::CommandEncoder& enc, const wgpu::Texture& efb, const wgpu::Texture& snapshot, gx_pixels::Region r,
                  std::uint8_t format, std::vector<wgpu::Buffer>& keep) {
    if (r.empty() || !quantizes(format)) return;
    copy(enc, efb, snapshot, r);
    run(enc, efb, snapshot, r, pipeline(kKeep, format), {format, 0, 0, 0}, keep);
  }

  // The whole EFB's colour read in format `to` (written in `from`)
  void reinterpret(wgpu::CommandEncoder& enc, const wgpu::Texture& efb, const wgpu::Texture& snapshot, std::uint8_t from,
                   std::uint8_t to, std::vector<wgpu::Buffer>& keep) {
    if (from == to || !colour_format(from) || !colour_format(to)) return;
    const gx_pixels::Region all{0, 0, efb.GetWidth(), efb.GetHeight()};
    copy(enc, efb, snapshot, all);
    run(enc, efb, snapshot, all, pipeline(kReinterpret, 0), {from, to, 0, 0}, keep);
  }

 private:
  enum Kind { kKeep, kReinterpret };

  static void copy(wgpu::CommandEncoder& enc, const wgpu::Texture& efb, const wgpu::Texture& snapshot, gx_pixels::Region r) {
    wgpu::TexelCopyTextureInfo src{.texture = efb, .origin = {r.x0, r.y0, 0}}, dst{.texture = snapshot, .origin = {r.x0, r.y0, 0}};
    const wgpu::Extent3D extent{r.x1 - r.x0, r.y1 - r.y0, 1};
    enc.CopyTextureToTexture(&src, &dst, &extent);
  }

  void run(wgpu::CommandEncoder& enc, const wgpu::Texture& efb, const wgpu::Texture& snapshot, gx_pixels::Region r,
           const wgpu::RenderPipeline& p, const std::array<std::uint32_t, 4>& args, std::vector<wgpu::Buffer>& keep) {
    wgpu::BufferDescriptor bd{.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst, .size = 16};
    const wgpu::Buffer ub = device_.CreateBuffer(&bd);
    device_.GetQueue().WriteBuffer(ub, 0, args.data(), 16);
    keep.push_back(ub);
    wgpu::BindGroupEntry e[2] = {{.binding = 0, .textureView = snapshot.CreateView()}, {.binding = 1, .buffer = ub, .size = 16}};
    wgpu::BindGroupDescriptor gd{.layout = p.GetBindGroupLayout(0), .entryCount = 2, .entries = e};
    wgpu::RenderPassColorAttachment ca{};
    ca.view = efb.CreateView();
    ca.loadOp = wgpu::LoadOp::Load;
    ca.storeOp = wgpu::StoreOp::Store;
    wgpu::RenderPassDescriptor rpd{.colorAttachmentCount = 1, .colorAttachments = &ca};
    wgpu::RenderPassEncoder pass = enc.BeginRenderPass(&rpd);
    pass.SetPipeline(p);
    pass.SetBindGroup(0, device_.CreateBindGroup(&gd));
    pass.SetScissorRect(r.x0, r.y0, r.x1 - r.x0, r.y1 - r.y0);
    pass.Draw(3);
    pass.End();
  }

  const wgpu::RenderPipeline& pipeline(Kind kind, std::uint8_t) {
    wgpu::RenderPipeline& p = pipelines_[kind];
    if (p) return p;
    std::string wgsl = std::string(gx_pixels::keep_wgsl()) + R"(
@group(0) @binding(0) var snapshot: texture_2d<f32>;
struct Args { a: u32, b: u32, c: u32, d: u32 };
@group(0) @binding(1) var<uniform> args: Args;
@vertex fn vs(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {
  let p = vec2f(f32((i << 1u) & 2u), f32(i & 2u));
  return vec4f(p * vec2f(2.0, -2.0) + vec2f(-1.0, 1.0), 0.0, 1.0);
}
)";
    if (kind == kKeep) {
      wgsl += R"(
@fragment fn fs(@builtin(position) at: vec4f) -> @location(0) vec4f { return gx_keep(textureLoad(snapshot, vec2i(at.xy), 0), args.a); }
)";
    } else {
      wgsl += R"(
// the 24 bits an RGB8 or RGBA6 EFB pixel holds
fn gx_bits(v: vec4f, f: u32) -> u32 {
  if (f == 1u) {
    let q = vec4u(round(clamp(v, vec4f(0.0), vec4f(1.0)) * 63.0));
    return (q.r << 18u) | (q.g << 12u) | (q.b << 6u) | q.a;
  }
  let c = gx_level8(v);
  return (c.r << 16u) | (c.g << 8u) | c.b;
}
fn gx_read(b: u32, f: u32) -> vec4f {
  if (f == 1u) { let codes = vec4u(b >> 18u, b >> 12u, b >> 6u, b) & vec4u(63u);
    return round(vec4f(codes) * (255.0 / 63.0)) / 255.0; }
  return gx_keep(vec4f(f32((b >> 16u) & 255u), f32((b >> 8u) & 255u), f32(b & 255u), 255.0) / 255.0, f);
}
@fragment fn fs(@builtin(position) at: vec4f) -> @location(0) vec4f {
  let v = textureLoad(snapshot, vec2i(at.xy), 0);
  if (args.a == 2u || args.b == 2u) { return gx_keep(v, args.b); }   // to or from RGB565: the colour as it is (Dolphin), in the new format's bits
  return gx_read(gx_bits(v, args.a), args.b);
}
)";
    }
    wgpu::ShaderSourceWGSL src;
    src.code = wgsl.c_str();
    wgpu::ShaderModuleDescriptor md{.nextInChain = &src, .label = kind == kKeep ? "eop gc efb keep" : "eop gc efb reinterpret"};
    const wgpu::ShaderModule m = device_.CreateShaderModule(&md);
    wgpu::ColorTargetState target{.format = wgpu::TextureFormat::RGBA8Unorm};
    wgpu::FragmentState fragment{.module = m, .entryPoint = "fs", .targetCount = 1, .targets = &target};
    wgpu::RenderPipelineDescriptor rp{};
    rp.label = md.label;
    rp.vertex.module = m;
    rp.vertex.entryPoint = "vs";
    rp.fragment = &fragment;
    p = device_.CreateRenderPipeline(&rp);
    return p;
  }

  wgpu::Device device_;
  std::map<int, wgpu::RenderPipeline> pipelines_;
};

}  // namespace eop::gx_efb
