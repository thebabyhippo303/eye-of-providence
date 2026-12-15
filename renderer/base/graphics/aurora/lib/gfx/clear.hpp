#pragma once

#include "common.hpp"

#include <webgpu/webgpu_cpp.h>

namespace aurora::gfx::clear {
struct DrawData {
  PipelineRef pipeline;
  wgpu::Color color;
  float depth = 0.f;
  // Render-target pixels the clear covers: an EFB copy's source rectangle (GX clears only the copied rectangle);
  // width or height 0: the whole target.
  ClipRect rect{};
  bool invalidatesStyle=true; // RGB/depth clears retire prior visible geometry; alpha-only clears do not.
};

constexpr uint32_t ClearPipelineConfigVersion = 2;
struct PipelineConfig {
  uint32_t version = ClearPipelineConfigVersion;
  uint32_t msaaSamples = 1;
  bool clearColor = true;
  bool clearAlpha = true;
  bool clearDepth = true;
  uint8_t _pad = 0;
};
static_assert(std::has_unique_object_representations_v<PipelineConfig>);

wgpu::RenderPipeline create_pipeline(const PipelineConfig& config);
bool render(const DrawData& data, const wgpu::RenderPassEncoder& pass, const wgpu::Extent3D& targetSize,ClipRect* executedRect=nullptr);
} // namespace aurora::gfx::clear
