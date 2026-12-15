// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// GPU texture decode for the offscreen GC path (GcOptions::gpu_texture_decode, off by default). The compute shader is
// the windowed renderer's (aurora gfx/tex_gpu_decode.cpp kShader, unchanged): one invocation per texel writes the RGBA8
// the CPU decoder (texture_decode.cpp) writes, from the raw GX texels and the TLUT entries in use. Here it runs on the
// context's own device with its own buffers, and every mip level is a job. The jobs are cut into batches whose RGBA8
// rows fit a scratch of at most 64 MiB; each batch is one compute pass, then the copies into its textures.
#include <algorithm>
#include <nimbus/gxcore/texture_decode_wgsl.hpp>
#include <cstdint>
#include <cstring>
#include <vector>

#include <webgpu/webgpu_cpp.h>

namespace eop::gx_texdecode {

constexpr auto& kShader = nimbus::gxcore::kTextureDecodeWgsl;

// One level to decode: whole-tile raw texels (ngx::tex_data_size bytes) and, for a palette format, its TLUT entries.
struct Job {
  const std::uint8_t* texels = nullptr;
  std::uint32_t texel_bytes = 0;
  const std::uint8_t* tlut = nullptr;   // (palette formats only)
  std::uint32_t tlut_entries = 0, tlut_format = 0;
  std::uint32_t format = 0, width = 0, height = 0;
  wgpu::Texture texture;
  std::uint32_t level = 0;
};

class Decoder {
 public:
  explicit Decoder(const wgpu::Device& device) : device_(device) {}

  // Records the decode of every job on `enc` (compute passes and copies, before any pass that samples the textures).
  // `keep` holds per-frame objects until the work is submitted. False when the device cannot take a job (a level wider
  // than the dispatch addresses, or one level's rows past the storage limit): the caller decodes on the CPU instead.
  // The storage, uniform and scratch buffers are the decoder's and grow as needed: a later frame's uploads are queued
  // after this frame's commands, so reusing them is safe.
  bool encode(const wgpu::CommandEncoder& enc, const std::vector<Job>& jobs, std::vector<wgpu::Buffer>& keep) {
    (void)keep;
    if (jobs.empty()) return true;
    wgpu::Limits limits{};
    device_.GetLimits(&limits);
    const std::uint64_t cap = std::min<std::uint64_t>(limits.maxStorageBufferBindingSize, 64ull << 20);
    const std::uint32_t align = std::max<std::uint32_t>(256u, limits.minStorageBufferOffsetAlignment);
    for (const Job& j : jobs)
      if (std::uint64_t(row_bytes(j.width)) * j.height > cap || j.width > 4096u || j.height > 4096u) return false;
    if (!pipeline_) make_pipeline();
    // the batches: consecutive jobs whose RGBA8 rows fit the scratch cap; S holds each batch's texels, TLUTs and job
    // table from an aligned offset (addresses relative to it)
    struct Batch { std::size_t first, end; std::uint32_t base, bytes, ordinal; std::uint64_t scratch; };
    std::vector<Batch> batches;
    std::vector<std::uint32_t> tables;   // every batch's table, in order
    s_.clear();
    std::uint64_t scratch_max = 0;
    for (std::size_t first = 0; first < jobs.size();) {
      Batch b{first, first, 0, 0, 0, 0};
      while (b.end < jobs.size() && b.scratch + std::uint64_t(row_bytes(jobs[b.end].width)) * jobs[b.end].height <= cap)
        b.scratch += std::uint64_t(row_bytes(jobs[b.end].width)) * jobs[b.end].height, ++b.end;
      s_.resize((s_.size() + align - 1u) / align * align);
      b.base = std::uint32_t(s_.size());
      const auto put = [&](const std::uint8_t* p, std::size_t n) {
        s_.resize((s_.size() + 3u) & ~std::size_t(3));
        const std::uint32_t at = std::uint32_t(s_.size()) - b.base;
        s_.insert(s_.end(), p, p + n);
        return at;
      };
      std::uint32_t scratch = 0;
      const std::size_t table_at = tables.size();
      for (std::size_t i = b.first; i < b.end; ++i) {
        const Job& j = jobs[i];
        const std::uint32_t texels = put(j.texels, j.texel_bytes);
        const std::uint32_t tlut = j.tlut ? put(j.tlut, std::size_t(j.tlut_entries) * 2u) : 0u;
        tables.insert(tables.end(), {b.ordinal, texels, tlut, j.format, j.width, j.height, j.tlut_format,
                                     j.tlut ? j.tlut_entries : 0u, scratch, row_bytes(j.width), 0u, 0u});
        b.ordinal += j.width * j.height;
        scratch += row_bytes(j.width) * j.height;
      }
      s_.resize((s_.size() + 3u) & ~std::size_t(3));
      const std::uint32_t table_word = std::uint32_t(s_.size() - b.base) / 4u;
      const auto* t = reinterpret_cast<const std::uint8_t*>(tables.data() + table_at);
      s_.insert(s_.end(), t, t + (tables.size() - table_at) * 4u);
      b.bytes = std::uint32_t(s_.size()) - b.base;
      if (b.bytes > limits.maxStorageBufferBindingSize) return false;
      params_.resize(batches.size() * 64u + 64u, 0u);   // (one 256-byte uniform slot per batch)
      params_[batches.size() * 64u + 0u] = table_word;
      params_[batches.size() * 64u + 1u] = std::uint32_t(b.end - b.first);
      params_[batches.size() * 64u + 2u] = b.ordinal;
      scratch_max = std::max(scratch_max, b.scratch);
      batches.push_back(b);
      first = b.end;
    }
    s_.resize(std::max<std::size_t>(16, (s_.size() + 3u) & ~std::size_t(3)));
    grow(s_buffer_, s_size_, s_.size(), wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst);
    grow(u_buffer_, u_size_, params_.size() * 4u, wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst);
    grow(d_buffer_, d_size_, std::max<std::uint64_t>(scratch_max, 256), wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopySrc);
    const wgpu::Queue queue = device_.GetQueue();
    queue.WriteBuffer(s_buffer_, 0, s_.data(), s_.size());
    queue.WriteBuffer(u_buffer_, 0, params_.data(), params_.size() * 4u);
    std::size_t row = 0;
    for (std::size_t n = 0; n < batches.size(); ++n) {
      const Batch& b = batches[n];
      const wgpu::BindGroupEntry be[3] = {{.binding = 0, .buffer = u_buffer_, .offset = n * 256u, .size = 16},
                                          {.binding = 1, .buffer = s_buffer_, .offset = b.base, .size = b.bytes},
                                          {.binding = 2, .buffer = d_buffer_, .offset = 0, .size = std::max<std::uint64_t>(b.scratch, 256)}};
      wgpu::BindGroupDescriptor bgd{.layout = layout_, .entryCount = 3, .entries = be};
      const std::uint32_t groups = (b.ordinal + 63u) / 64u;
      const wgpu::ComputePassEncoder pass = enc.BeginComputePass();
      pass.SetPipeline(pipeline_);
      pass.SetBindGroup(0, device_.CreateBindGroup(&bgd));
      pass.DispatchWorkgroups(groups <= 65535u ? groups : 65535u, groups <= 65535u ? 1u : (groups + 65534u) / 65535u);
      pass.End();
      for (std::size_t i = b.first; i < b.end; ++i, ++row) {
        const Job& j = jobs[i];
        wgpu::TexelCopyBufferInfo from{.layout = {.offset = tables[row * 12u + 8u], .bytesPerRow = tables[row * 12u + 9u], .rowsPerImage = j.height},
                                       .buffer = d_buffer_};
        wgpu::TexelCopyTextureInfo to{.texture = j.texture, .mipLevel = j.level};
        const wgpu::Extent3D size{j.width, j.height, 1};
        enc.CopyBufferToTexture(&from, &to, &size);
      }
    }
    return true;
  }

 private:
  static std::uint32_t row_bytes(std::uint32_t width) { return (width * 4u + 255u) & ~255u; }

  void grow(wgpu::Buffer& buffer, std::uint64_t& size, std::uint64_t need, wgpu::BufferUsage usage) {
    if (buffer && size >= need) return;
    size = std::max<std::uint64_t>(need, size * 2u);
    size = (size + 255u) & ~std::uint64_t(255);
    wgpu::BufferDescriptor bd{.usage = usage, .size = size};
    buffer = device_.CreateBuffer(&bd);
  }

  void make_pipeline() {
    wgpu::ShaderSourceWGSL src;
    src.code = kShader;
    wgpu::ShaderModuleDescriptor md{.nextInChain = &src, .label = "eop gc texture decode"};
    const wgpu::ShaderModule module = device_.CreateShaderModule(&md);
    wgpu::BindGroupLayoutEntry e[3]{};
    e[0].binding = 0;
    e[0].visibility = wgpu::ShaderStage::Compute;
    e[0].buffer.type = wgpu::BufferBindingType::Uniform;
    e[1].binding = 1;
    e[1].visibility = wgpu::ShaderStage::Compute;
    e[1].buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
    e[2].binding = 2;
    e[2].visibility = wgpu::ShaderStage::Compute;
    e[2].buffer.type = wgpu::BufferBindingType::Storage;
    wgpu::BindGroupLayoutDescriptor ld{.entryCount = 3, .entries = e};
    layout_ = device_.CreateBindGroupLayout(&ld);
    wgpu::PipelineLayoutDescriptor pd{.bindGroupLayoutCount = 1, .bindGroupLayouts = &layout_};
    wgpu::ComputePipelineDescriptor cd{.label = "eop gc texture decode", .layout = device_.CreatePipelineLayout(&pd)};
    cd.compute.module = module;
    cd.compute.entryPoint = "main";
    pipeline_ = device_.CreateComputePipeline(&cd);
  }

  wgpu::Device device_;
  wgpu::ComputePipeline pipeline_;
  wgpu::BindGroupLayout layout_;
  wgpu::Buffer s_buffer_, u_buffer_, d_buffer_;
  std::uint64_t s_size_ = 0, u_size_ = 0, d_size_ = 0;
  std::vector<std::uint8_t> s_;          // (kept: its capacity is reused frame to frame)
  std::vector<std::uint32_t> params_;
};

}  // namespace eop::gx_texdecode
