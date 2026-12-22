// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// GPU texture decode (tex_gpu_decode.hpp). decode() runs on the GPU thread at a texture-cache miss: the raw texels and
// the TLUT entries in use go into the frame's storage upload, the job's parameters into the uniform upload, and the
// job onto the current render pass. encode() runs on the render worker when that pass is encoded: one compute pass
// writes every job's RGBA8 rows into a scratch buffer, then each job's rows are copied into its texture.
#include "../../../../include/nimbus/pipeline_events.hpp"  // 2.0 GS B1: every pipeline creation is counted (pipeline_events.hpp)
#include "tex_gpu_decode.hpp"
#include <nimbus/gxcore/texture_decode_wgsl.hpp>

#include "../webgpu/gpu.hpp"
#include "../webgpu/gpu_prof.hpp"
#include "texture.hpp"
#include "texture_decode.hpp"  // ngx::tex_data_size (clean src/): the CPU decoder's size rule

#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>

namespace aurora::gfx::tex_gpu_decode {
namespace {
using webgpu::g_device;

// One invocation per texel. S holds the raw bytes (byte addresses), D the RGBA8 rows (r | g << 8 | b << 16 | a << 24
// per texel, as the CPU decoder's bytes read as a little-endian word).
constexpr auto& kShader = nimbus::gxcore::kTextureDecodeWgsl;

struct Params {
  uint32_t table, count, total, pad;
};

std::optional<std::once_flag> g_once{std::in_place};
wgpu::ComputePipeline g_pipeline;
wgpu::BindGroupLayout g_layout;
wgpu::BindGroup g_bindGroup;
WGPUBuffer g_bound[3]{};
wgpu::Buffer g_scratch;  // render worker only
uint64_t g_scratchSize = 0;

void create_pipeline() {
  const wgpu::ShaderSourceWGSL wgsl{{.code = kShader}};
  const wgpu::ShaderModuleDescriptor md{.nextInChain = &wgsl, .label = "GPU texture decode"};
  const auto module = nimbus::pipes::timed_module(nimbus::pipes::kPost, "tex-gpu-decode", [&] { return g_device.CreateShaderModule(&md); });
  const wgpu::BindGroupLayoutEntry entries[3] = {
      {.binding = 0, .visibility = wgpu::ShaderStage::Compute,
       .buffer = {.type = wgpu::BufferBindingType::Uniform, .hasDynamicOffset = true, .minBindingSize = sizeof(Params)}},
      {.binding = 1, .visibility = wgpu::ShaderStage::Compute,
       .buffer = {.type = wgpu::BufferBindingType::ReadOnlyStorage}},
      {.binding = 2, .visibility = wgpu::ShaderStage::Compute, .buffer = {.type = wgpu::BufferBindingType::Storage}},
  };
  const wgpu::BindGroupLayoutDescriptor ld{.label = "GPU texture decode", .entryCount = 3, .entries = entries};
  g_layout = g_device.CreateBindGroupLayout(&ld);
  const wgpu::PipelineLayoutDescriptor pd{.label = "GPU texture decode", .bindGroupLayoutCount = 1,
                                          .bindGroupLayouts = &g_layout};
  const auto pl = g_device.CreatePipelineLayout(&pd);
  const wgpu::ComputePipelineDescriptor cd{.label = "GPU texture decode", .layout = pl,
                                           .compute = {.module = module, .entryPoint = "main"}};
  g_pipeline = nimbus::pipes::timed(nimbus::pipes::kPost, "tex-gpu-decode", nullptr, 0, [&] { return g_device.CreateComputePipeline(&cd); });
}

const wgpu::BindGroup& bind_group() {
  const WGPUBuffer now[3] = {g_uniformBuffer.Get(), g_storageBuffer.Get(), g_scratch.Get()};
  if (!g_bindGroup || std::memcmp(now, g_bound, sizeof now) != 0) {
    const wgpu::BindGroupEntry entries[3] = {
        {.binding = 0, .buffer = g_uniformBuffer, .offset = 0, .size = sizeof(Params)},
        {.binding = 1, .buffer = g_storageBuffer, .offset = 0, .size = wgpu::kWholeSize},
        {.binding = 2, .buffer = g_scratch, .offset = 0, .size = wgpu::kWholeSize},
    };
    const wgpu::BindGroupDescriptor bd{.label = "GPU texture decode", .layout = g_layout, .entryCount = 3,
                                       .entries = entries};
    g_bindGroup = g_device.CreateBindGroup(&bd);
    std::memcpy(g_bound, now, sizeof now);
  }
  return g_bindGroup;
}

bool is_palette(uint32_t format) { return format == 8u || format == 9u || format == 10u; }
}  // namespace

bool enabled() {
  static const bool on = [] {
    const char* e = std::getenv("SAGAS_GPU_TEXDECODE");
    if (e != nullptr && *e != '\0') return e[0] == '1';
#if defined(__ANDROID__)
    return false;  // not measured on a handheld yet
#else
    return true;
#endif
  }();
  return on;
}

TextureHandle decode(uint32_t format, uint32_t width, uint32_t height, const uint8_t* src, uint32_t srcSize,
                     const uint8_t* tlut, uint32_t tlutFormat, uint32_t tlutEntries) {
  if (src == nullptr || width == 0u || height == 0u || width > 4096u || height > 4096u) return {};
  const size_t need = ngx::tex_data_size(format, width, height);  // 0: a format the decoder does not know
  if (need == 0u || srcSize < need) return {};
  if (is_palette(format) && (tlut == nullptr || tlutEntries == 0u)) return {};
  const uint32_t rowBytes = (width * 4u + 255u) & ~255u;
  uint32_t scratchOffset = 0;
  if (!reserve_tex_decode_scratch(rowBytes * height, &scratchOffset)) return {};
  const Range texels = push_storage(src, need);
  const Range palette = is_palette(format) ? push_storage(tlut, size_t(tlutEntries) * 2u) : Range{};
  TextureHandle handle = new_dynamic_texture_2d(width, height, 1, GX_TF_RGBA8_PC, "GXCore texture (GPU decode)");
  Job job{{texels.offset, palette.offset, format, width, height, tlutFormat, is_palette(format) ? tlutEntries : 0u,
           scratchOffset, rowBytes, 0u, 0u},
          scratchOffset, rowBytes, width, height, handle};
  add_tex_decode(job);
  return handle;
}

Batch make_batch(const std::vector<Job>& jobs) {
  if (jobs.empty()) return {};
  static thread_local std::vector<uint32_t> table;
  table.clear();
  uint32_t ordinal = 0;
  for (const Job& j : jobs) {
    table.push_back(ordinal);
    table.insert(table.end(), j.params, j.params + 11);
    ordinal += j.width * j.height;
  }
  const Range r = push_storage(reinterpret_cast<const uint8_t*>(table.data()), table.size() * 4u);
  const Params params{r.offset / 4u, static_cast<uint32_t>(jobs.size()), ordinal, 0u};
  const Range uniform = push_uniform(reinterpret_cast<const uint8_t*>(&params), sizeof params);
  const uint32_t groups = (ordinal + 63u) / 64u;
  Batch b;
  b.uniformOffset = uniform.offset;
  b.groupsX = groups <= 65535u ? groups : 65535u;
  b.groupsY = groups <= 65535u ? 1u : (groups + 65534u) / 65535u;
  return b;
}

void encode(const wgpu::CommandEncoder& cmd, const Batch& batch, const std::vector<Job>& jobs) {
  if (jobs.empty() || batch.groupsX == 0u) return;
  std::call_once(*g_once, create_pipeline);
  uint64_t need = 0;
  for (const Job& j : jobs) need = std::max<uint64_t>(need, uint64_t(j.scratchOffset) + uint64_t(j.rowBytes) * j.height);
  if (!g_scratch || g_scratchSize < need) {
    g_scratchSize = std::max<uint64_t>(need, std::max<uint64_t>(g_scratchSize * 2u, 8u << 20));
    const wgpu::BufferDescriptor bd{.label = "GPU texture decode scratch",
                                    .usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopySrc,
                                    .size = g_scratchSize};
    g_scratch = g_device.CreateBuffer(&bd);
  }
  const wgpu::ComputePassDescriptor cpd{.label = "GPU texture decode",
                                        .timestampWrites = webgpu::gpu_prof::pass_writes("GPU texture decode")};
  const auto pass = cmd.BeginComputePass(&cpd);
  pass.SetPipeline(g_pipeline);
  pass.SetBindGroup(0, bind_group(), 1, &batch.uniformOffset);
  pass.DispatchWorkgroups(batch.groupsX, batch.groupsY);
  pass.End();
  for (const Job& j : jobs) {
    const wgpu::TexelCopyBufferInfo from{
        .layout = {.offset = j.scratchOffset, .bytesPerRow = j.rowBytes, .rowsPerImage = j.height},
        .buffer = g_scratch};
    const wgpu::TexelCopyTextureInfo to{.texture = j.dst->texture, .mipLevel = 0};
    const wgpu::Extent3D size{.width = j.width, .height = j.height, .depthOrArrayLayers = 1};
    cmd.CopyBufferToTexture(&from, &to, &size);
  }
}


void release_device_resources() {
  g_bindGroup = {};
  for (auto& buffer : g_bound) buffer = nullptr;
  g_pipeline = {};
  g_layout = {};
  g_scratch = {};
  g_scratchSize = 0;
  g_once.emplace();
}

}  // namespace aurora::gfx::tex_gpu_decode
