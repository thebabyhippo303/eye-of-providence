// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// GX pixel operations. Read the destination only for operations that need it.
// The normal fast path keeps GXCore's shading and fixed-function blend state.
#include "eop_gc_raster.hpp"
#include <nimbus/gxcore/pixel_ops.hpp>

namespace eop::gx_pixels {
namespace core = nimbus::gxcore;

using core::pixels::dualOutput;
using core::pixels::keep_wgsl;
using core::pixels::ordered;
using core::pixels::Region;
using core::pixels::replaceOne;
using core::pixels::shader;
using core::pixels::spriteRegion;
using core::pixels::sprites;

inline void blendOutput(const core::PipelineKey& k, bool dual, wgpu::ColorTargetState& target,
                        wgpu::BlendState& blend) {
  if (ordered(k,dual)) target.blend = nullptr;
  if (dualOutput(k,dual)) {
    // RGB still uses the incoming alpha, but the independent alpha write
    // replaces the destination with the constant programmed by GX_SetDstAlpha.
    blend.alpha.operation = wgpu::BlendOperation::Add;
    blend.alpha.srcFactor = wgpu::BlendFactor::One;
    blend.alpha.dstFactor = wgpu::BlendFactor::Zero;
  }
}

inline wgpu::Texture scratch(const wgpu::Device& device, const wgpu::Texture& efb) {
  wgpu::TextureDescriptor d{};
  d.label = "GX pixel operation destination";
  d.format = efb.GetFormat();
  d.size = {efb.GetWidth(),efb.GetHeight(),1};
  d.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst;
  return device.CreateTexture(&d);
}

inline Region clipRegion(const core::DrawPlan& p, unsigned scale) {
  constexpr int w=gx_raster::efbWidth, h=gx_raster::efbHeight;
  if (!p.scissor_valid) return {0,0,w*scale,h*scale};
  Region result{w*scale,h*scale,0,0};
  for (unsigned i=0; i<std::min<unsigned>(8,p.scissor_rect_count); ++i) {
    const auto& r=p.scissor_rects[i];
    Region rect{unsigned(std::clamp(r.x0,0,w))*scale, unsigned(std::clamp(r.y0,0,h))*scale,
                unsigned(std::clamp(r.x1,0,w))*scale, unsigned(std::clamp(r.y1,0,h))*scale};
    if (!rect.empty()) result.include(rect);
  }
  return result;
}

// WebGPU does not expose a fixed-function logic-op stage. Preserve order even
// inside one indexed draw: a later primitive can read what an earlier one wrote.
// Reuse the same GPU-side texture and bind groups. No host pixel readback.
template<typename Bind>
inline void drawOrdered(wgpu::CommandEncoder& enc, wgpu::RenderPassEncoder& pass,
                        const wgpu::Texture& color, const wgpu::Texture& depth,
                        const wgpu::Texture& previous, const core::DrawPlan& plan,
                        unsigned scale, Bind bind) {
  wgpu::TexelCopyTextureInfo src{.texture=color}, dst{.texture=previous};
  const Region clip=clipRegion(plan,scale);
  if (clip.empty()) return;
  const bool tight=sprites(plan,scale);
  wgpu::RenderPassColorAttachment ca{};
  ca.view = color.CreateView();
  ca.loadOp = wgpu::LoadOp::Load;
  ca.storeOp = wgpu::StoreOp::Store;
  wgpu::RenderPassDepthStencilAttachment da{};
  da.view = depth.CreateView();
  da.depthLoadOp = wgpu::LoadOp::Load;
  da.depthStoreOp = wgpu::StoreOp::Store;
  wgpu::RenderPassDescriptor pd{.colorAttachmentCount=1,.colorAttachments=&ca,.depthStencilAttachment=&da};
  std::uint32_t first=0, count=0;
  Region batch{};
  auto flush=[&] {
    if (!count) return;
    pass.End();
    src.origin = dst.origin = wgpu::Origin3D{batch.x0,batch.y0,0};
    wgpu::Extent3D extent{batch.x1-batch.x0,batch.y1-batch.y0,1};
    enc.CopyTextureToTexture(&src,&dst,&extent);
    pass=enc.BeginRenderPass(&pd);
    bind();
    gx_raster::draw(pass,plan,scale,first,count);
    count=0;
  };
  for (std::size_t i=0; i+2<plan.indices.size();) {
    unsigned n=3;
    const Region area=tight?spriteRegion(plan,i,scale,clip,n):clip;
    if (area.empty()) {
      flush();  // index ranges passed to DrawIndexed must be contiguous
    } else {
      if (count && batch.overlaps(area)) flush();
      if (!count) { first=static_cast<std::uint32_t>(i); batch=area; }
      else batch.include(area);
      count+=n;
    }
    i+=n;
  }
  flush();
}
} // namespace eop::gx_pixels
