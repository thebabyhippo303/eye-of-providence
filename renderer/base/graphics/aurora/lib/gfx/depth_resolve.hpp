// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <webgpu/webgpu_cpp.h>
namespace aurora::gfx {
// The closest covered sample supplies depth for screen-space reads. Single-sample
// inputs pass through; the returned view remains owned by the GPU resolve cache.
// Core devices return depth format; compatibility reads use R32Float.
wgpu::TextureView resolve_depth(const wgpu::CommandEncoder& cmd,const wgpu::TextureView& source,
                              wgpu::Extent3D size,uint32_t samples);
}
