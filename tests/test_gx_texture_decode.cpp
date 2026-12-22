// SPDX-License-Identifier: GPL-3.0-only
// The compute texture decoder against the CPU decoder: every GX format, random texels and palettes, odd sizes, all
// jobs of a format in one dispatch as the renderer runs them. Every byte must match.
#include "nimbus/gxcore/texture_decode_wgsl.hpp"
#include "texture_decode.hpp"

#include <webgpu/webgpu_cpp.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <random>
#include <vector>

namespace {
struct Job { uint32_t format, w, h, tlut_format, tlut_entries; std::vector<uint8_t> texels, tlut; uint32_t scratch, row; };

wgpu::Device device(wgpu::Instance& in) {
  wgpu::Adapter ad;
  wgpu::RequestAdapterOptions o{};
  o.backendType = wgpu::BackendType::Vulkan;
  in.WaitAny(in.RequestAdapter(&o, wgpu::CallbackMode::WaitAnyOnly,
                               [&](wgpu::RequestAdapterStatus, wgpu::Adapter a, wgpu::StringView) { ad = std::move(a); }), UINT64_MAX);
  if (!ad) return {};
  wgpu::AdapterInfo info;
  ad.GetInfo(&info);
  std::printf("adapter: %.*s\n", int(info.device.length), info.device.data);
  wgpu::DeviceDescriptor d{};
  d.SetUncapturedErrorCallback([](const wgpu::Device&, wgpu::ErrorType, wgpu::StringView m) {
    std::fprintf(stderr, "device error: %.*s\n", int(m.length), m.data);
    std::exit(1);
  });
  wgpu::Device dev;
  in.WaitAny(ad.RequestDevice(&d, wgpu::CallbackMode::WaitAnyOnly,
                              [&](wgpu::RequestDeviceStatus, wgpu::Device x, wgpu::StringView) { dev = std::move(x); }), UINT64_MAX);
  return dev;
}
} // namespace

int main() {
  const wgpu::InstanceFeatureName features[] = {wgpu::InstanceFeatureName::TimedWaitAny};
  wgpu::InstanceDescriptor id{};
  id.requiredFeatureCount = 1;
  id.requiredFeatures = features;
  auto in = wgpu::CreateInstance(&id);
  auto dev = in ? device(in) : wgpu::Device{};
  if (!dev) { std::puts("no Vulkan device: skipped"); return 77; }
  const wgpu::ShaderSourceWGSL src{{.code = nimbus::gxcore::kTextureDecodeWgsl}};
  const wgpu::ShaderModuleDescriptor md{.nextInChain = &src};
  const wgpu::ComputePipelineDescriptor pd{.compute = {.module = dev.CreateShaderModule(&md), .entryPoint = "main"}};
  const auto pipe = dev.CreateComputePipeline(&pd);

  std::mt19937 rng(20261222);
  const auto bytes = [&](size_t n) { std::vector<uint8_t> v(n); for (auto& b : v) b = uint8_t(rng() >> 11); return v; };
  constexpr uint32_t formats[] = {0, 1, 2, 3, 4, 5, 6, 8, 9, 10, 14};
  constexpr uint32_t sizes[][2] = {{1, 1}, {4, 4}, {8, 8}, {7, 5}, {16, 9}, {33, 17}, {64, 64}, {100, 60}, {128, 32}, {256, 256}, {640, 480}};
  uint64_t checked = 0;
  for (const uint32_t f : formats) {
    std::vector<Job> jobs;
    uint32_t scratch = 0;
    for (const auto& s : sizes)
      for (uint32_t tf = 0; tf < (f == 8 || f == 9 || f == 10 ? 3u : 1u); ++tf) {
        Job j{f, s[0], s[1], tf, 0, bytes(ngx::tex_data_size(f, s[0], s[1])), {}, scratch, (s[0] * 4 + 255) & ~255u};
        if (f == 8 || f == 9 || f == 10) {   // short palettes too: an index past the end is transparent black
          const uint32_t full = f == 8 ? 16 : f == 9 ? 256 : 16384;
          j.tlut_entries = jobs.size() % 2 ? full : full / 2 + 3;
          j.tlut = bytes(size_t(j.tlut_entries) * 2);
        }
        scratch += j.row * j.h;
        jobs.push_back(std::move(j));
      }
    std::vector<uint8_t> store;
    std::vector<uint32_t> table;
    const auto put = [&](const std::vector<uint8_t>& v) { const auto at = uint32_t(store.size()); store.insert(store.end(), v.begin(), v.end()); store.resize((store.size() + 3) & ~size_t(3)); return at; };
    uint32_t total = 0;
    for (const Job& j : jobs) {
      const uint32_t t = put(j.texels), p = j.tlut.empty() ? 0 : put(j.tlut);
      for (uint32_t w : {total, t, p, j.format, j.w, j.h, j.tlut_format, j.tlut_entries, j.scratch, j.row, 0u, 0u}) table.push_back(w);
      total += j.w * j.h;
    }
    const uint32_t params[4] = {uint32_t(store.size() / 4), uint32_t(jobs.size()), total, 0};
    store.insert(store.end(), reinterpret_cast<uint8_t*>(table.data()), reinterpret_cast<uint8_t*>(table.data() + table.size()));
    const auto buffer = [&](uint64_t n, wgpu::BufferUsage u) { const wgpu::BufferDescriptor b{.usage = u, .size = n}; return dev.CreateBuffer(&b); };
    using U = wgpu::BufferUsage;
    const auto ub = buffer(16, U::Uniform | U::CopyDst), sb = buffer(store.size(), U::Storage | U::CopyDst),
               db = buffer(scratch, U::Storage | U::CopySrc), rb = buffer(scratch, U::MapRead | U::CopyDst);
    dev.GetQueue().WriteBuffer(ub, 0, params, 16);
    dev.GetQueue().WriteBuffer(sb, 0, store.data(), store.size());
    const wgpu::BindGroupEntry e[3] = {{.binding = 0, .buffer = ub}, {.binding = 1, .buffer = sb}, {.binding = 2, .buffer = db}};
    const wgpu::BindGroupDescriptor bd{.layout = pipe.GetBindGroupLayout(0), .entryCount = 3, .entries = e};
    const auto enc = dev.CreateCommandEncoder();
    const auto pass = enc.BeginComputePass();
    const uint32_t groups = (total + 63) / 64;
    pass.SetPipeline(pipe);
    pass.SetBindGroup(0, dev.CreateBindGroup(&bd));
    pass.DispatchWorkgroups(std::min(groups, 65535u), (groups + 65534) / 65535);
    pass.End();
    enc.CopyBufferToBuffer(db, 0, rb, 0, scratch);
    const auto cb = enc.Finish();
    dev.GetQueue().Submit(1, &cb);
    bool ok = false;
    in.WaitAny(rb.MapAsync(wgpu::MapMode::Read, 0, scratch, wgpu::CallbackMode::WaitAnyOnly,
                           [&](wgpu::MapAsyncStatus s, wgpu::StringView) { ok = s == wgpu::MapAsyncStatus::Success; }), UINT64_MAX);
    if (!ok) { std::fprintf(stderr, "read back failed\n"); return 1; }
    const auto* got = static_cast<const uint8_t*>(rb.GetConstMappedRange(0, scratch));
    for (const Job& j : jobs) {
      std::vector<uint8_t> want(size_t(j.w) * j.h * 4);
      if (!ngx::decode_texture_rgba8(f, j.w, j.h, j.texels.data(), uint32_t(j.texels.size()), j.tlut.empty() ? nullptr : j.tlut.data(),
                                     j.tlut_format, j.tlut_entries, want.data())) { std::fprintf(stderr, "CPU decoder refused format %u %ux%u\n", f, j.w, j.h); return 1; }
      for (uint32_t y = 0; y < j.h; ++y)
        for (uint32_t x = 0; x < j.w; ++x)
          if (std::memcmp(got + j.scratch + y * j.row + x * 4, want.data() + (size_t(y) * j.w + x) * 4, 4)) {
            const uint8_t *g = got + j.scratch + y * j.row + x * 4, *w = want.data() + (size_t(y) * j.w + x) * 4;
            std::fprintf(stderr, "format %u %ux%u palette %u/%u at %u,%u: GPU %02x%02x%02x%02x CPU %02x%02x%02x%02x\n", f, j.w, j.h, j.tlut_format,
                         j.tlut_entries, x, y, g[0], g[1], g[2], g[3], w[0], w[1], w[2], w[3]);
            return 1;
          }
      checked += uint64_t(j.w) * j.h;
    }
  }
  std::printf("texture decode: GPU and CPU agree on %llu texels in %zu formats\n", (unsigned long long)checked, std::size(formats));
  return 0;
}
