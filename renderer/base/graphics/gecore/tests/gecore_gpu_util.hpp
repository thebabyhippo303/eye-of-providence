// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Offscreen WebGPU device for the gecore tools/tests (Dawn, Vulkan by default: the machine's own GPU).
// GECORE_BACKEND=vulkan|gl|null, GECORE_ADAPTER=substring of the adapter name to pick.
#include <cstdint>
#include <string>
#include <vector>
#include <webgpu/webgpu_cpp.h>

struct GpuCtx {
  wgpu::Instance instance; wgpu::Adapter adapter; wgpu::Device device; wgpu::Queue queue;
  std::string adapter_name, driver, backend; unsigned errors = 0;
};
bool gpu_open(GpuCtx& ctx);
// The GPU group used to key golden image digests: "<backend>-<vendor/driver family>", e.g. "vulkan-radv".
std::string gpu_group(const GpuCtx& ctx);
int write_png(const std::string& path, const std::vector<uint8_t>& rgba, unsigned w, unsigned h);
