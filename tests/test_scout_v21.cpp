// Standalone Dawn WebGPU numerical parity & GPU speed verification for APIS Scout V2.1
#include "scout_v21_upscaler.hpp"

#include <webgpu/webgpu_cpp.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace {
wgpu::Device make_device(wgpu::Instance& in) {
  wgpu::Adapter ad;
  wgpu::RequestAdapterOptions o{};
  o.backendType = wgpu::BackendType::Vulkan;
  in.WaitAny(in.RequestAdapter(&o, wgpu::CallbackMode::WaitAnyOnly,
                               [&](wgpu::RequestAdapterStatus, wgpu::Adapter a, wgpu::StringView) { ad = std::move(a); }),
             UINT64_MAX);
  if (!ad) return {};
  wgpu::AdapterInfo info;
  ad.GetInfo(&info);
  std::printf("Adapter: %.*s (backend=%d)\n", int(info.device.length), info.device.data, int(info.backendType));
  wgpu::DeviceDescriptor d{};
  wgpu::FeatureName req_f16 = wgpu::FeatureName::ShaderF16;
  if (ad.HasFeature(wgpu::FeatureName::ShaderF16)) {
    d.requiredFeatureCount = 1;
    d.requiredFeatures = &req_f16;
    std::printf("Adapter supports ShaderF16: YES\n");
  } else {
    std::printf("Adapter supports ShaderF16: NO\n");
  }
  d.SetUncapturedErrorCallback([](const wgpu::Device&, wgpu::ErrorType t, wgpu::StringView m) {
    std::fprintf(stderr, "Dawn error (%d): %.*s\n", int(t), int(m.length), m.data);
    std::exit(1);
  });
  wgpu::Device dev;
  in.WaitAny(ad.RequestDevice(&d, wgpu::CallbackMode::WaitAnyOnly,
                              [&](wgpu::RequestDeviceStatus, wgpu::Device x, wgpu::StringView) { dev = std::move(x); }),
             UINT64_MAX);
  return dev;
}
}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    std::fprintf(stderr, "Usage: %s <scout_v21_final.bin> <scout_v21_golden.bin> [bench_iters]\n", argv[0]);
    return 2;
  }
  const char* weights_path = argv[1];
  const char* golden_path = argv[2];
  const int bench_iters = argc >= 4 ? std::atoi(argv[3]) : 20;

  const wgpu::InstanceFeatureName feats[] = {wgpu::InstanceFeatureName::TimedWaitAny};
  wgpu::InstanceDescriptor id{};
  id.requiredFeatureCount = 1;
  id.requiredFeatures = feats;
  auto in = wgpu::CreateInstance(&id);
  auto dev = in ? make_device(in) : wgpu::Device{};
  if (!dev) {
    std::puts("No Vulkan device available: skipped");
    return 77;
  }
  auto queue = dev.GetQueue();

  aurora::gfx::scout_v21::Upscaler up;
  std::string err;
  if (!up.init(dev, queue, weights_path, &err)) {
    std::fprintf(stderr, "Upscaler init failed: %s\n", err.c_str());
    return 1;
  }

  std::ifstream gf(golden_path, std::ios::binary | std::ios::ate);
  if (!gf.is_open()) {
    std::fprintf(stderr, "Cannot open golden pack: %s\n", golden_path);
    return 1;
  }
  std::vector<uint8_t> graw(size_t(gf.tellg()));
  gf.seekg(0);
  gf.read(reinterpret_cast<char*>(graw.data()), graw.size());
  if (graw.size() < 12 || std::memcmp(graw.data(), "SG21", 4) != 0) {
    std::fprintf(stderr, "Invalid golden magic\n");
    return 1;
  }
  uint32_t ver = 0, ncases = 0;
  std::memcpy(&ver, graw.data() + 4, 4);
  std::memcpy(&ncases, graw.data() + 8, 4);
  size_t pos = 12;

  int fails = 0;
  for (uint32_t ci = 0; ci < ncases; ++ci) {
    char name[65]{};
    std::memcpy(name, graw.data() + pos, 64);
    pos += 64;
    uint32_t m[6]{};
    std::memcpy(m, graw.data() + pos, 24);
    pos += 24;
    const uint32_t W = m[0], H = m[1], fmt = m[2], ak = m[3], bu = m[4], bv = m[5];
    const size_t in_bytes = size_t(W) * H * 4u;
    const size_t out_bytes = size_t(W * 4u) * (H * 4u) * 4u;
    const uint8_t* in_rgba = graw.data() + pos;
    pos += in_bytes;
    const uint8_t* ref_rgba = graw.data() + pos;
    pos += out_bytes;

    // Upload src texture
    wgpu::TextureDescriptor sd{};
    sd.size = {W, H, 1};
    sd.format = wgpu::TextureFormat::RGBA8Unorm;
    sd.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst;
    auto src_tex = dev.CreateTexture(&sd);
    {
      wgpu::TexelCopyTextureInfo dst{.texture = src_tex};
      wgpu::TexelCopyBufferLayout lay{.bytesPerRow = W * 4u, .rowsPerImage = H};
      wgpu::Extent3D ext{W, H, 1};
      queue.WriteTexture(&dst, in_rgba, in_bytes, &lay, &ext);
    }

    // Create 4x dst storage texture
    const uint32_t OW = W * 4u, OH = H * 4u;
    wgpu::TextureDescriptor dd{};
    dd.size = {OW, OH, 1};
    dd.format = wgpu::TextureFormat::RGBA8Unorm;
    dd.usage = wgpu::TextureUsage::StorageBinding | wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopySrc;
    auto dst_tex = dev.CreateTexture(&dd);

    auto src_view = src_tex.CreateView();
    auto dst_view = dst_tex.CreateView();

    aurora::gfx::scout_v21::UpscaleParams p{};
    p.width = W;
    p.height = H;
    p.format_id = fmt;
    p.alpha_kind_override = int32_t(ak);
    p.border_u = bu;
    p.border_v = bv;

    const uint32_t row_bytes = (OW * 4u + 255u) & ~255u;
    const uint64_t rb_size = uint64_t(row_bytes) * OH;
    wgpu::BufferDescriptor rbd{.usage = wgpu::BufferUsage::MapRead | wgpu::BufferUsage::CopyDst, .size = rb_size};
    auto rb = dev.CreateBuffer(&rbd);

    auto enc = dev.CreateCommandEncoder();
    if (!up.encode(enc, src_view, dst_view, p)) {
      std::fprintf(stderr, "encode() failed on %s\n", name);
      return 1;
    }
    {
      wgpu::TexelCopyTextureInfo from{.texture = dst_tex};
      wgpu::TexelCopyBufferInfo to{.layout = {.bytesPerRow = row_bytes, .rowsPerImage = OH}, .buffer = rb};
      wgpu::Extent3D ext{OW, OH, 1};
      enc.CopyTextureToBuffer(&from, &to, &ext);
    }
    auto cb = enc.Finish();
    queue.Submit(1, &cb);

    bool mapped = false;
    in.WaitAny(rb.MapAsync(wgpu::MapMode::Read, 0, rb_size, wgpu::CallbackMode::WaitAnyOnly,
                           [&](wgpu::MapAsyncStatus s, wgpu::StringView) { mapped = s == wgpu::MapAsyncStatus::Success; }),
               UINT64_MAX);
    if (!mapped) {
      std::fprintf(stderr, "Readback failed on %s\n", name);
      return 1;
    }
    const auto* got = static_cast<const uint8_t*>(rb.GetConstMappedRange(0, rb_size));
    int max_err = 0;
    double sum_err = 0.0;
    size_t over1 = 0;
    for (uint32_t y = 0; y < OH; ++y) {
      const uint8_t* gr = got + size_t(y) * row_bytes;
      const uint8_t* rr = ref_rgba + size_t(y) * OW * 4u;
      for (uint32_t x = 0; x < OW * 4u; ++x) {
        int d = std::abs(int(gr[x]) - int(rr[x]));
        max_err = std::max(max_err, d);
        sum_err += d;
        if (d > 1) ++over1;
      }
    }
    rb.Unmap();
    const double mae = sum_err / double(out_bytes);
    const bool ok = (std::strncmp(name, "flat_", 5) == 0) ? (max_err == 0) : (max_err <= 2 && mae < 0.15);

    // Quick GPU throughput benchmark (zero readback — pure in-VRAM GPU upscale latency!)
    double ms_avg = 0.0;
    if (bench_iters > 0) {
      // Warmup 2x
      for (int i = 0; i < 2; ++i) {
        auto e2 = dev.CreateCommandEncoder();
        up.encode(e2, src_view, dst_view, p);
        auto c2 = e2.Finish();
        queue.Submit(1, &c2);
      }
      bool done = false;
      in.WaitAny(queue.OnSubmittedWorkDone(wgpu::CallbackMode::WaitAnyOnly,
                                           [&](wgpu::QueueWorkDoneStatus, wgpu::StringView) { done = true; }),
                 UINT64_MAX);
      auto t0 = std::chrono::steady_clock::now();
      for (int i = 0; i < bench_iters; ++i) {
        auto e2 = dev.CreateCommandEncoder();
        up.encode(e2, src_view, dst_view, p);
        auto c2 = e2.Finish();
        queue.Submit(1, &c2);
      }
      in.WaitAny(queue.OnSubmittedWorkDone(wgpu::CallbackMode::WaitAnyOnly,
                                           [&](wgpu::QueueWorkDoneStatus, wgpu::StringView) { done = true; }),
                 UINT64_MAX);
      auto t1 = std::chrono::steady_clock::now();
      ms_avg = std::chrono::duration<double, std::milli>(t1 - t0).count() / double(bench_iters);
    }

    std::printf("[%s] %-28s %3ux%-3u -> %4ux%-4u | max_err=%2d mae=%.4f >1=%zu | GPU %.2f ms/tex (%.0f tex/s)\n",
                ok ? "PASS" : "FAIL", name, W, H, OW, OH, max_err, mae, over1, ms_avg,
                ms_avg > 0 ? 1000.0 / ms_avg : 0.0);
    if (!ok) ++fails;
  }

  // Verify Scout V2.1 paced chunked upscale_rgba8 (6-disp chunks) matches 1-pass & cancel works
  {
    std::vector<uint8_t> synth(64u * 64u * 4u, 255u);
    for (uint32_t i = 0; i < 64u * 64u; ++i) {
      synth[i * 4u + 0u] = uint8_t((i * 7u) & 255u);
      synth[i * 4u + 1u] = uint8_t((i * 13u) & 255u);
      synth[i * 4u + 2u] = uint8_t((i * 29u) & 255u);
    }
    aurora::gfx::scout_v21::UpscaleParams sp{};
    sp.width = 64u; sp.height = 64u; sp.format_id = 1u;
    std::vector<uint8_t> out_unpaced, out_paced, out_canceled;
    std::string uerr;
    if (!up.upscale_rgba8(in, synth.data(), sp, out_unpaced, &uerr, 0u) ||
        !up.upscale_rgba8(in, synth.data(), sp, out_paced, &uerr, 200u) ||
        out_unpaced != out_paced) {
      std::fprintf(stderr, "[FAIL] Scout V2.1 paced chunked upscale_rgba8 mismatch (%s)\n", uerr.c_str());
      ++fails;
    } else {
      int cancel_polls = 0;
      const bool ok_cancel = !up.upscale_rgba8(in, synth.data(), sp, out_canceled, &uerr, 200u,
                                               [&]() { return (++cancel_polls) >= 3; });
      std::printf("[%s] Scout V2.1 paced chunked upscale_rgba8 (6-disp chunks) bit-exact vs 1-pass + cancel=%d\n",
                  ok_cancel ? "PASS" : "FAIL", ok_cancel ? 1 : 0);
      if (!ok_cancel) ++fails;
    }
  }
  std::printf("Summary: %u/%u cases passed (%d failed)\n", ncases - uint32_t(fails), ncases, fails);
  return fails == 0 ? 0 : 1;
}
