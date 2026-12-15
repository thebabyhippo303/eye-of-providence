// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Offscreen GX raster state. The planner supplies the effective blend factors,
// write masks, and scissor rectangles, just as it does for the windowed path.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <nimbus/gxcore/gxcore.hpp>
#include <webgpu/webgpu_cpp.h>

namespace eop::gx_raster {
namespace core = nimbus::gxcore;
inline constexpr unsigned efbWidth = 640, efbHeight = 528;

// GX depth is near zero. The generated vertex and TEV shaders output reversed
// depth, with the far plane at zero. Reflect all ordered comparisons with it.
inline wgpu::CompareFunction compare(unsigned code) {
  using C = wgpu::CompareFunction;
  static constexpr C reverse[] = {C::Never, C::Greater, C::Equal, C::GreaterEqual,
                                  C::Less, C::NotEqual, C::LessEqual, C::Always};
  return reverse[code & 7u];
}

// Codes 2 and 3 refer to the opposite color, so source and destination differ. An EFB with no alpha plane (every
// pixel format but RGBA6_Z24) reads its alpha as 1: destination alpha is one, its inverse zero (Dolphin's
// BlendingState::Generate, RemoveDstAlphaUsage). The texture under it has an alpha channel, holding whatever draws wrote.
inline wgpu::BlendFactor factor(unsigned code, bool source, bool dual, bool alphaPlane = true) {
  using B = wgpu::BlendFactor;
  const B factors[] = {B::Zero, B::One, source ? B::Dst : B::Src,
                       source ? B::OneMinusDst : B::OneMinusSrc,
                       dual ? B::Src1Alpha : B::SrcAlpha,
                       dual ? B::OneMinusSrc1Alpha : B::OneMinusSrcAlpha,
                       alphaPlane ? B::DstAlpha : B::One, alphaPlane ? B::OneMinusDstAlpha : B::Zero};
  return factors[code & 7u];
}

// blend and depth live in the caller until CreateRenderPipeline returns.
inline void configure(const core::PipelineKey& key, bool dualSourceEnabled,
                      wgpu::ColorTargetState& target, wgpu::BlendState& blend,
                      wgpu::DepthStencilState& depth, wgpu::RenderPipelineDescriptor& rp) {
  using Mask = wgpu::ColorWriteMask;
  using Cull = wgpu::CullMode;
  static constexpr Cull modes[] = {Cull::None, Cull::Back, Cull::Front, Cull::None};
  rp.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
  rp.primitive.frontFace = wgpu::FrontFace::CW;
  rp.primitive.cullMode = modes[key.cull_mode & 3u];
  depth.format = wgpu::TextureFormat::Depth32Float;
  depth.depthWriteEnabled = key.depth_test && key.depth_update;
  depth.depthCompare = key.depth_test ? compare(key.depth_func) : wgpu::CompareFunction::Always;
  rp.depthStencil = &depth;
  target.writeMask = (key.color_update ? (Mask::Red | Mask::Green | Mask::Blue) : Mask::None) |
                     (key.alpha_update ? Mask::Alpha : Mask::None);
  const bool dual = dualSourceEnabled && key.shader.use_dst_alpha;
  wgpu::BlendComponent mix{};
  mix.operation = key.blend_subtract ? wgpu::BlendOperation::ReverseSubtract : wgpu::BlendOperation::Add;
  mix.srcFactor = wgpu::BlendFactor::One;
  mix.dstFactor = key.blend_subtract ? wgpu::BlendFactor::One : wgpu::BlendFactor::Zero;
  if (!key.blend_subtract && key.blend_enable) {
    const bool alphaPlane = key.shader.efb_pixel_format == 1u;   // (RGBA6_Z24)
    mix.srcFactor = factor(key.src_factor, true, dual, alphaPlane);
    mix.dstFactor = factor(key.dst_factor, false, dual, alphaPlane);
  }
  blend.color = mix;
  blend.alpha = mix;
  target.blend = key.blend_enable || key.blend_subtract || dual ? &blend : nullptr;
}

// Set every draw's viewport, even when the default is requested. A console
// value outside the host depth range was already folded into the shader.
inline void draw(wgpu::RenderPassEncoder& pass, const core::DrawPlan& plan, unsigned scale,
                 std::uint32_t firstIndex=0, std::uint32_t indexCount=0) {
  if (plan.indices.empty() || (plan.pipeline.cull_mode & 3u) == 3u) return;
  if (plan.viewport_valid) {
    const float* v = plan.viewport;
    const float w = std::fabs(2.f * v[0]), h = std::fabs(2.f * v[1]);
    if (!(w > 0.f && h > 0.f)) return;
    const float x = v[3] - plan.viewport_offset[0] - w / 2.f;
    const float y = v[4] - plan.viewport_offset[1] - h / 2.f;
    constexpr float maxZ = 16777215.f;
    const float nearZ = plan.vertex_depth_range ? 0.f : std::clamp((v[5] - v[2]) / maxZ, 0.f, 1.f);
    const float farZ = plan.vertex_depth_range ? 1.f : std::clamp(v[5] / maxZ, 0.f, 1.f);
    pass.SetViewport(x * scale, y * scale, w * scale, h * scale,
                     1.f - std::max(nearZ, farZ), 1.f - std::min(nearZ, farZ));
  } else {
    pass.SetViewport(0, 0, efbWidth * scale, efbHeight * scale, 0, 1);
  }
  auto issue = [&](unsigned x, unsigned y, unsigned w, unsigned h) {
    pass.SetScissorRect(x * scale, y * scale, w * scale, h * scale);
    if (plan.subdraws.empty()) {
      pass.DrawIndexed(indexCount ? indexCount : static_cast<std::uint32_t>(plan.indices.size()), 1, firstIndex);
    } else {
      for (const auto& sub : plan.subdraws)
        pass.DrawIndexed(sub.index_count, 1, sub.index_first, 0, sub.slot);
    }
  };
  if (!plan.scissor_valid) {
    issue(0, 0, efbWidth, efbHeight);
    return;
  }
  // A wrapped GX box can intersect the EFB in several disjoint regions.
  // An explicitly empty box draws nothing, unlike an absent scissor.
  for (unsigned i = 0; i < std::min<unsigned>(plan.scissor_rect_count, 8u); ++i) {
    const auto& r = plan.scissor_rects[i];
    const int x0 = std::clamp(r.x0, 0, int(efbWidth)), x1 = std::clamp(r.x1, 0, int(efbWidth));
    const int y0 = std::clamp(r.y0, 0, int(efbHeight)), y1 = std::clamp(r.y1, 0, int(efbHeight));
    if (x1 > x0 && y1 > y0) issue(x0, y0, x1 - x0, y1 - y0);
  }
}
} // namespace eop::gx_raster
