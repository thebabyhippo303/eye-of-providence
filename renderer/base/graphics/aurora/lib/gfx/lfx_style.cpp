// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#include "../../../../include/nimbus/pipeline_events.hpp"  // 2.0 GS B1: every pipeline creation is counted (pipeline_events.hpp)
#include "lfx_style.hpp"
#include "lfx_style_wgsl.hpp"
#include "../webgpu/gpu_prof.hpp"
#include <array>
#include <cstdio>
#include <vector>

namespace aurora::gfx::gxcore::lfx_style {

void init(Pipes& p, const wgpu::BindGroupLayoutEntry& uniformEntry, const wgpu::BindGroupLayoutEntry& depthEntry,
          const char* commonWgsl, wgpu::TextureFormat format, uint32_t msaaSamples, void (*compat)(std::string&)) {
  // the style pass: uniform + depth + mask + bounds (read-only storage in both stages)
  const std::array sentries{
      uniformEntry, depthEntry,
      wgpu::BindGroupLayoutEntry{.binding = 2, .visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment,
                                 .texture = {.sampleType = wgpu::TextureSampleType::Float, .viewDimension = wgpu::TextureViewDimension::e2D}},
      wgpu::BindGroupLayoutEntry{.binding = 3, .visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment,
                                 .buffer = {.type = wgpu::BufferBindingType::ReadOnlyStorage, .minBindingSize = 16}},
      wgpu::BindGroupLayoutEntry{.binding = 4, .visibility = wgpu::ShaderStage::Fragment, .sampler = {.type = wgpu::SamplerBindingType::Filtering}},
      wgpu::BindGroupLayoutEntry{.binding = 5, .visibility = wgpu::ShaderStage::Fragment,
                                 .texture = {.sampleType = wgpu::TextureSampleType::Float, .viewDimension = wgpu::TextureViewDimension::e2D}},
  };
  const wgpu::BindGroupLayoutDescriptor sbgld{.label = "LFX style", .entryCount = sentries.size(), .entries = sentries.data()};
  p.sbgl = webgpu::g_device.CreateBindGroupLayout(&sbgld);
  const wgpu::PipelineLayoutDescriptor spld{.label = "LFX style", .bindGroupLayoutCount = 1, .bindGroupLayouts = &p.sbgl};
  const auto slayout = webgpu::g_device.CreatePipelineLayout(&spld);
  const wgpu::BindGroupLayoutDescriptor lbgld{.label = "LFX light buffer", .entryCount = 4, .entries = sentries.data()};
  p.lbgl = webgpu::g_device.CreateBindGroupLayout(&lbgld);
  const wgpu::PipelineLayoutDescriptor lpld{.label = "LFX light buffer", .bindGroupLayoutCount = 1, .bindGroupLayouts = &p.lbgl};
  const auto llayout = webgpu::g_device.CreatePipelineLayout(&lpld);
  std::string scode = std::string(commonWgsl) + kStyleWgsl;
  if (compat) compat(scode);  // (t820) GLES
  wgpu::ShaderSourceWGSL ssrc;
  ssrc.code = scode.c_str();
  const wgpu::ShaderModuleDescriptor smd{.nextInChain = &ssrc, .label = "LFX style"};
  const auto smod = nimbus::pipes::timed_module(nimbus::pipes::kPost, "lfx-style", [&] { return webgpu::g_device.CreateShaderModule(&smd); });
  const wgpu::BlendState mul{  // dst x src: darkening
      .color = {.operation = wgpu::BlendOperation::Add, .srcFactor = wgpu::BlendFactor::Dst, .dstFactor = wgpu::BlendFactor::Zero},
      .alpha = {.operation = wgpu::BlendOperation::Add, .srcFactor = wgpu::BlendFactor::Zero, .dstFactor = wgpu::BlendFactor::One},
  };
  const wgpu::BlendState add{  // dst + dst x src: light
      .color = {.operation = wgpu::BlendOperation::Add, .srcFactor = wgpu::BlendFactor::Dst, .dstFactor = wgpu::BlendFactor::One},
      .alpha = {.operation = wgpu::BlendOperation::Add, .srcFactor = wgpu::BlendFactor::Zero, .dstFactor = wgpu::BlendFactor::One},
  };
  const wgpu::BlendState sum{  // src + dst: the light buffer
      .color = {.operation = wgpu::BlendOperation::Add, .srcFactor = wgpu::BlendFactor::One, .dstFactor = wgpu::BlendFactor::One},
      .alpha = {.operation = wgpu::BlendOperation::Add, .srcFactor = wgpu::BlendFactor::Zero, .dstFactor = wgpu::BlendFactor::One},
  };
  const struct { const char* vs; const char* fs; const wgpu::BlendState* blend; const char* label; wgpu::RenderPipeline* out; wgpu::TextureFormat fmt; } kinds[] = {
      {"vs_ink", "fs_ink", &mul, "LFX ink", &p.ink, format},
      {"vs_light2", "fs_light2", &add, "LFX ki light quads", &p.light2, format},
      {"vs_view", "fs_lines", &mul, "LFX speed lines", &p.lines, format},
      {"vs_light2", "fs_light_lo", &sum, "LFX light buffer", &p.lightLo, wgpu::TextureFormat::RGBA16Float},
      {"vs_light_union", "fs_light_apply", &add, "LFX light apply", &p.lightApply, format}};
  for (const auto& k : kinds) {
    const wgpu::ColorTargetState target{.format = k.fmt, .blend = k.blend,
                                        .writeMask = wgpu::ColorWriteMask::Red | wgpu::ColorWriteMask::Green | wgpu::ColorWriteMask::Blue};
    const wgpu::FragmentState frag{.module = smod, .entryPoint = k.fs, .targetCount = 1, .targets = &target};
    const wgpu::RenderPipelineDescriptor pd{.label = k.label, .layout = k.out == &p.lightLo ? llayout : slayout, .vertex = {.module = smod, .entryPoint = k.vs},
                                            .primitive = {.topology = wgpu::PrimitiveTopology::TriangleStrip},
                                            .multisample = {.count = k.out == &p.lightLo ? 1u : msaaSamples}, .fragment = &frag};
    *k.out = nimbus::pipes::timed(nimbus::pipes::kPost, "lfx-style", nullptr, 0, [&] { return webgpu::g_device.CreateRenderPipeline(&pd); });
  }
  const wgpu::SamplerDescriptor sd{.label = "LFX light buffer", .addressModeU = wgpu::AddressMode::ClampToEdge, .addressModeV = wgpu::AddressMode::ClampToEdge,
                                   .addressModeW = wgpu::AddressMode::ClampToEdge, .magFilter = wgpu::FilterMode::Linear, .minFilter = wgpu::FilterMode::Linear};
  p.lightSampler = webgpu::g_device.CreateSampler(&sd);
  // the bounds compute: the mask in, four atomic maxima out
  const std::array bentries{
      wgpu::BindGroupLayoutEntry{.binding = 0, .visibility = wgpu::ShaderStage::Compute,
                                 .texture = {.sampleType = wgpu::TextureSampleType::Float, .viewDimension = wgpu::TextureViewDimension::e2D}},
      wgpu::BindGroupLayoutEntry{.binding = 1, .visibility = wgpu::ShaderStage::Compute,
                                 .buffer = {.type = wgpu::BufferBindingType::Storage, .minBindingSize = 16}},
  };
  const wgpu::BindGroupLayoutDescriptor bbgld{.label = "LFX fighter bounds", .entryCount = bentries.size(), .entries = bentries.data()};
  p.bbgl = webgpu::g_device.CreateBindGroupLayout(&bbgld);
  const wgpu::PipelineLayoutDescriptor bpld{.label = "LFX fighter bounds", .bindGroupLayoutCount = 1, .bindGroupLayouts = &p.bbgl};
  const auto blayout = webgpu::g_device.CreatePipelineLayout(&bpld);
  wgpu::ShaderSourceWGSL bsrc;
  bsrc.code = kBoundsWgsl;
  const wgpu::ShaderModuleDescriptor bmd{.nextInChain = &bsrc, .label = "LFX fighter bounds"};
  const auto bmod = nimbus::pipes::timed_module(nimbus::pipes::kPost, "lfx-style", [&] { return webgpu::g_device.CreateShaderModule(&bmd); });
  const wgpu::ComputePipelineDescriptor cpd{.label = "LFX fighter bounds", .layout = blayout, .compute = {.module = bmod, .entryPoint = "cs_bounds"}};
  p.bounds = nimbus::pipes::timed(nimbus::pipes::kPost, "lfx-bounds", nullptr, 0, [&] { return webgpu::g_device.CreateComputePipeline(&cpd); });
  const wgpu::BufferDescriptor bd{.label = "LFX fighter bounds", .usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst, .size = 16};
  p.boundsBuf = webgpu::g_device.CreateBuffer(&bd);
  p.ready = p.ink && p.light2 && p.lines && p.bounds && p.boundsBuf && p.lightLo && p.lightApply && p.lightSampler;
}

void encode(Pipes& p, const wgpu::CommandEncoder& cmd, const wgpu::Buffer& uniformBuffer, uint64_t uniformSize,
            uint32_t uniformOffset, const wgpu::TextureView& color, const wgpu::TextureView& resolve,
            const wgpu::TextureView& depth, const wgpu::TextureView& mask, wgpu::Extent3D size, uint32_t maskW,
            uint32_t maskH, bool ink, uint32_t lightCount, bool lines, uint32_t lightScale) {
  if (!p.ready) return;
  // the light buffer: the mask's size over lightScale (RGBA16F, the lights' energies summed)
  const uint32_t lw = std::max(1u, (maskW + lightScale - 1u) / lightScale), lh = std::max(1u, (maskH + lightScale - 1u) / lightScale);
  if (!p.lightBuf || p.lightBuf.GetWidth() != lw || p.lightBuf.GetHeight() != lh) {
    const wgpu::TextureDescriptor td{.label = "LFX light buffer", .usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding,
                                     .dimension = wgpu::TextureDimension::e2D, .size = {lw, lh, 1}, .format = wgpu::TextureFormat::RGBA16Float};
    p.lightBuf = webgpu::g_device.CreateTexture(&td); p.lightView = p.lightBuf.CreateView();
  }
  if (p.sbg_buffer != uniformBuffer.Get() || p.sbg_depth != depth.Get() || p.sbg_mask != mask.Get() || p.sbg_light != p.lightView.Get()) {
    const std::array entries{
        wgpu::BindGroupEntry{.binding = 0, .buffer = uniformBuffer, .size = uniformSize},
        wgpu::BindGroupEntry{.binding = 1, .textureView = depth},
        wgpu::BindGroupEntry{.binding = 2, .textureView = mask},
        wgpu::BindGroupEntry{.binding = 3, .buffer = p.boundsBuf, .size = 16},
        wgpu::BindGroupEntry{.binding = 4, .sampler = p.lightSampler},
        wgpu::BindGroupEntry{.binding = 5, .textureView = p.lightView},
    };
    const wgpu::BindGroupDescriptor bgd{.label = "LFX style", .layout = p.sbgl, .entryCount = entries.size(), .entries = entries.data()};
    p.sbg = webgpu::g_device.CreateBindGroup(&bgd);
    const wgpu::BindGroupDescriptor lbgd{.label = "LFX light buffer", .layout = p.lbgl, .entryCount = 4, .entries = entries.data()};
    p.lbg = webgpu::g_device.CreateBindGroup(&lbgd);
    p.sbg_buffer = uniformBuffer.Get(); p.sbg_depth = depth.Get(); p.sbg_mask = mask.Get(); p.sbg_light = p.lightView.Get();
  }
  if (lightCount != 0u) {  // the lights into the buffer first (their own pass, no MSAA, cleared)
    const wgpu::RenderPassColorAttachment att{.view = p.lightView, .loadOp = wgpu::LoadOp::Clear, .storeOp = wgpu::StoreOp::Store, .clearValue = {0, 0, 0, 0}};
    const wgpu::RenderPassDescriptor rpd{.label = "LFX light buffer", .colorAttachmentCount = 1, .colorAttachments = &att,
                                         .timestampWrites = webgpu::gpu_prof::pass_writes("LFX light buffer")};
    auto pass = cmd.BeginRenderPass(&rpd);
    pass.SetViewport(0.f, 0.f, float(lw), float(lh), 0.f, 1.f);
    pass.SetBindGroup(0, p.lbg, 1, &uniformOffset);
    pass.SetPipeline(p.lightLo);
    pass.Draw(4, lightCount, 0, 0);
    pass.End();
  }
  cmd.ClearBuffer(p.boundsBuf, 0, 16);
  if (ink) {
    if (p.bbg_mask != mask.Get()) {
      const std::array entries{wgpu::BindGroupEntry{.binding = 0, .textureView = mask},
                               wgpu::BindGroupEntry{.binding = 1, .buffer = p.boundsBuf, .size = 16}};
      const wgpu::BindGroupDescriptor bgd{.label = "LFX fighter bounds", .layout = p.bbgl, .entryCount = entries.size(), .entries = entries.data()};
      p.bbg = webgpu::g_device.CreateBindGroup(&bgd);
      p.bbg_mask = mask.Get();
    }
    const wgpu::ComputePassDescriptor cpd{.label = "LFX fighter bounds", .timestampWrites = webgpu::gpu_prof::pass_writes("LFX fighter bounds")};
    auto cpass = cmd.BeginComputePass(&cpd);
    cpass.SetPipeline(p.bounds);
    cpass.SetBindGroup(0, p.bbg);
    cpass.DispatchWorkgroups((maskW / 4u + 7u) / 8u, (maskH / 4u + 7u) / 8u);
    cpass.End();
  }
  const wgpu::RenderPassColorAttachment att{.view = color, .resolveTarget = resolve, .loadOp = wgpu::LoadOp::Load, .storeOp = wgpu::StoreOp::Store};
  const wgpu::RenderPassDescriptor rpd{.label = "LFX style", .colorAttachmentCount = 1, .colorAttachments = &att,
                                       .timestampWrites = webgpu::gpu_prof::pass_writes("LFX style")};
  auto pass = cmd.BeginRenderPass(&rpd);
  pass.SetViewport(0.f, 0.f, float(size.width), float(size.height), 0.f, 1.f);
  pass.SetBindGroup(0, p.sbg, 1, &uniformOffset);
  if (ink) { pass.SetPipeline(p.ink); pass.Draw(4, 1, 0, 0); }
  if (lightCount != 0u) { pass.SetPipeline(p.lightApply); pass.Draw(4, 1, 0, 0); }
  if (lines) { pass.SetPipeline(p.lines); pass.Draw(4, 1, 0, 0); }
  pass.End();
}

void note_missing_variant(uint32_t comp, uint32_t mode, bool ready, const std::vector<uint32_t>& have) {
  static unsigned shown = 0;
  if (shown++ >= 4u) return;
  std::fprintf(stderr, "[lfx] composite variant 0x%x missing at encode (mode 0x%x, style ready %d, variants:", comp, mode, int(ready));
  for (uint32_t k : have) std::fprintf(stderr, " 0x%x", k);
  std::fprintf(stderr, ")\n");
}

}  // namespace aurora::gfx::gxcore::lfx_style
