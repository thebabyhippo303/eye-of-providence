// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// The blend-based style pass of the lighting / anime effects (2026-10-31: the looks must cost less at 5x): the ink
// outlines, the ki lights and the speed lines applied through the blend, inside the fighters' screen bounds and the lights'
// rectangles, instead of a copy of the whole EFB and a full-screen composite. Shaders in lfx_style_wgsl.hpp.
#pragma once
#include "../webgpu/gpu.hpp"
#include <cstdint>
#include <string>
#include <vector>

namespace aurora::gfx::gxcore::lfx_style {
struct Pipes {
  wgpu::BindGroupLayout sbgl, bbgl, lbgl;  // lbgl: the light-buffer pass (entries 0-3: the buffer is its attachment)
  wgpu::RenderPipeline ink, light2, lines, lightLo, lightApply;
  wgpu::Texture lightBuf; wgpu::TextureView lightView; wgpu::Sampler lightSampler;
  wgpu::ComputePipeline bounds;
  wgpu::Buffer boundsBuf;
  WGPUBuffer sbg_buffer = nullptr;
  WGPUTextureView sbg_depth = nullptr, sbg_mask = nullptr, bbg_mask = nullptr, sbg_light = nullptr;
  wgpu::BindGroup sbg, bbg, lbg;
  bool ready = false;
};
// Pipelines and the bounds buffer, once: the uniform and depth layout entries of the post pass (bindings 0 and 1),
// the shared post WGSL, the EFB format and sample count, the GLES compatibility rewrite (null when not needed).
void init(Pipes& p, const wgpu::BindGroupLayoutEntry& uniformEntry, const wgpu::BindGroupLayoutEntry& depthEntry,
          const char* commonWgsl, wgpu::TextureFormat format, uint32_t msaaSamples, void (*compat)(std::string&));
// The pass: bounds compute (when ink), then ink / light quads / lines into the EFB colour target. uniformOffset: the
// dynamic offset of this picture's PostUniform (uniformSize bytes) in uniformBuffer. maskW / maskH: the mask's size.
void encode(Pipes& p, const wgpu::CommandEncoder& cmd, const wgpu::Buffer& uniformBuffer, uint64_t uniformSize,
            uint32_t uniformOffset, const wgpu::TextureView& color, const wgpu::TextureView& resolve,
            const wgpu::TextureView& depth, const wgpu::TextureView& mask, wgpu::Extent3D size, uint32_t maskW,
            uint32_t maskH, bool ink, uint32_t lightCount, bool lines, uint32_t lightScale);
// Diagnostic: the composite variant the encoder needs was never prepared (printed up to four times).
void note_missing_variant(uint32_t comp, uint32_t mode, bool ready, const std::vector<uint32_t>& have);
}  // namespace aurora::gfx::gxcore::lfx_style
