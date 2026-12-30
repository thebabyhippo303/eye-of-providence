// Standalone Dawn WebGPU numerical parity, multi-job ring-buffer & GPU speed verification for APIS Worker V2
#include "worker_v2_rt.hpp"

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

struct GoldenCase {
  std::string name;
  uint32_t W = 0, H = 0, fmt = 0, ak = 0, bu = 0, bv = 0, is_gc_block = 1;
  const uint8_t* src_rgba = nullptr;
  const uint8_t* ref_rgba = nullptr;
  wgpu::Texture src_tex;
  wgpu::Texture dst_tex;
  wgpu::Buffer rb;
  uint32_t row_bytes = 0;
  uint64_t rb_size = 0;
};
}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    std::fprintf(stderr, "Usage: %s <worker_v2_final.bin> <worker_v2_golden.bin> [bench_iters]\n", argv[0]);
    return 2;
  }
  const char* weights_path = argv[1];
  const char* golden_path = argv[2];
  const int bench_iters = argc >= 4 ? std::atoi(argv[3]) : 10;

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

  aurora::gfx::worker_v2_rt::Upscaler up;
  std::string err;
  if (!up.init_from_file(dev, queue, weights_path, &err)) {
    std::fprintf(stderr, "Worker V2 init failed: %s\n", err.c_str());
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
  if (graw.size() < 8 || std::memcmp(graw.data(), "WG20", 4) != 0) {
    std::fprintf(stderr, "Invalid WG20 golden magic\n");
    return 1;
  }
  uint32_t ncases = 0;
  std::memcpy(&ncases, graw.data() + 4, 4);
  size_t pos = 8;

  std::vector<GoldenCase> cases;
  cases.reserve(ncases);
  uint32_t max_w = 0, max_h = 0;
  for (uint32_t ci = 0; ci < ncases; ++ci) {
    if (pos + 60 > graw.size()) return 1;
    GoldenCase c{};
    char cname[33]{};
    std::memcpy(cname, graw.data() + pos, 32);
    c.name = cname;
    uint32_t meta[7]{};
    std::memcpy(meta, graw.data() + pos + 32, 28);
    pos += 60;
    c.W = meta[0]; c.H = meta[1]; c.fmt = meta[2]; c.ak = meta[3];
    c.bu = meta[4]; c.bv = meta[5]; c.is_gc_block = meta[6];
    const size_t in_bytes = size_t(c.W) * c.H * 4u;
    const size_t out_bytes = size_t(c.W * 4u) * (c.H * 4u) * 4u;
    if (pos + in_bytes + out_bytes > graw.size()) return 1;
    c.src_rgba = graw.data() + pos;
    c.ref_rgba = graw.data() + pos + in_bytes;
    pos += in_bytes + out_bytes;
    max_w = std::max(max_w, c.W);
    max_h = std::max(max_h, c.H);

    wgpu::TextureDescriptor sd{};
    sd.size = {c.W, c.H, 1};
    sd.format = wgpu::TextureFormat::RGBA8Unorm;
    sd.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst;
    c.src_tex = dev.CreateTexture(&sd);
    wgpu::TexelCopyTextureInfo dst{.texture = c.src_tex};
    wgpu::TexelCopyBufferLayout lay{.bytesPerRow = c.W * 4u, .rowsPerImage = c.H};
    wgpu::Extent3D ext{c.W, c.H, 1};
    queue.WriteTexture(&dst, c.src_rgba, in_bytes, &lay, &ext);

    const uint32_t OW = c.W * 4u, OH = c.H * 4u;
    wgpu::TextureDescriptor dd{};
    dd.size = {OW, OH, 1};
    dd.format = wgpu::TextureFormat::RGBA8Unorm;
    dd.usage = wgpu::TextureUsage::StorageBinding | wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopySrc;
    c.dst_tex = dev.CreateTexture(&dd);

    c.row_bytes = (OW * 4u + 255u) & ~255u;
    c.rb_size = uint64_t(c.row_bytes) * OH;
    wgpu::BufferDescriptor rbd{.usage = wgpu::BufferUsage::MapRead | wgpu::BufferUsage::CopyDst, .size = c.rb_size};
    c.rb = dev.CreateBuffer(&rbd);
    cases.push_back(std::move(c));
  }

  // Encode ALL cases into ONE single CommandEncoder to prove multi-job ring-buffer safety!
  up.ensure_scratch(max_w, max_h);
  auto enc = dev.CreateCommandEncoder();
  for (auto& c : cases) {
    aurora::gfx::worker_v2_rt::UpscaleParams p{};
    p.width = c.W; p.height = c.H; p.format_id = c.fmt;
    p.alpha_kind_override = int32_t(c.ak);
    p.border_u = c.bu; p.border_v = c.bv;
    p.is_gc_block = c.is_gc_block != 0u;
    if (!up.encode(enc, c.src_tex.CreateView(), c.dst_tex.CreateView(), c.src_rgba, p)) {
      std::fprintf(stderr, "encode() failed on %s\n", c.name.c_str());
      return 1;
    }
    wgpu::TexelCopyTextureInfo from{.texture = c.dst_tex};
    wgpu::TexelCopyBufferInfo to{.layout = {.bytesPerRow = c.row_bytes, .rowsPerImage = c.H * 4u}, .buffer = c.rb};
    wgpu::Extent3D ext{c.W * 4u, c.H * 4u, 1};
    enc.CopyTextureToBuffer(&from, &to, &ext);
  }
  auto cb = enc.Finish();
  queue.Submit(1, &cb);

  int fails = 0;
  for (auto& c : cases) {
    bool mapped = false;
    in.WaitAny(c.rb.MapAsync(wgpu::MapMode::Read, 0, c.rb_size, wgpu::CallbackMode::WaitAnyOnly,
                             [&](wgpu::MapAsyncStatus s, wgpu::StringView) { mapped = s == wgpu::MapAsyncStatus::Success; }),
               UINT64_MAX);
    if (!mapped) {
      std::fprintf(stderr, "Readback failed on %s\n", c.name.c_str());
      return 1;
    }
    const uint32_t OW = c.W * 4u, OH = c.H * 4u;
    const auto* got = static_cast<const uint8_t*>(c.rb.GetConstMappedRange(0, c.rb_size));
    int max_err = 0;
    double sum_err = 0.0;
    size_t over1 = 0;
    for (uint32_t y = 0; y < OH; ++y) {
      const uint8_t* gr = got + size_t(y) * c.row_bytes;
      const uint8_t* rr = c.ref_rgba + size_t(y) * OW * 4u;
      for (uint32_t x = 0; x < OW * 4u; ++x) {
        int d = std::abs(int(gr[x]) - int(rr[x]));
        max_err = std::max(max_err, d);
        sum_err += d;
        if (d > 1) ++over1;
      }
    }
    c.rb.Unmap();
    const double mae = sum_err / double(size_t(OW) * OH * 4u);
    const bool ok = (c.name.rfind("flat_", 0) == 0) ? (max_err == 0) : (max_err <= 2 && mae < 0.15);

    double ms_avg = 0.0;
    if (bench_iters > 0) {
      aurora::gfx::worker_v2_rt::UpscaleParams p{};
      p.width = c.W; p.height = c.H; p.format_id = c.fmt;
      p.alpha_kind_override = int32_t(c.ak);
      p.border_u = c.bu; p.border_v = c.bv;
      p.is_gc_block = c.is_gc_block != 0u;
      const auto cf = aurora::gfx::worker_v2_rt::extract_cond_features(c.src_rgba, c.W, c.H, p.alpha_kind_override);
      auto sv = c.src_tex.CreateView();
      auto dv = c.dst_tex.CreateView();
      for (int i = 0; i < 2; ++i) {
        auto e2 = dev.CreateCommandEncoder();
        up.encode(e2, sv, dv, cf, p);
        auto c2 = e2.Finish();
        queue.Submit(1, &c2);
      }
      in.WaitAny(queue.OnSubmittedWorkDone(wgpu::CallbackMode::WaitAnyOnly,
                                           [](wgpu::QueueWorkDoneStatus, wgpu::StringView) {}),
                 UINT64_MAX);
      auto t0 = std::chrono::steady_clock::now();
      for (int i = 0; i < bench_iters; ++i) {
        auto e2 = dev.CreateCommandEncoder();
        up.encode(e2, sv, dv, cf, p);
        auto c2 = e2.Finish();
        queue.Submit(1, &c2);
      }
      in.WaitAny(queue.OnSubmittedWorkDone(wgpu::CallbackMode::WaitAnyOnly,
                                           [](wgpu::QueueWorkDoneStatus, wgpu::StringView) {}),
                 UINT64_MAX);
      auto t1 = std::chrono::steady_clock::now();
      ms_avg = std::chrono::duration<double, std::milli>(t1 - t0).count() / double(bench_iters);
    }

    std::printf("[%s] %-28s %3ux%-3u -> %4ux%-4u | max_err=%2d mae=%.4f >1=%zu | GPU %.2f ms/tex (%.0f tex/s)\n",
                ok ? "PASS" : "FAIL", c.name.c_str(), c.W, c.H, OW, OH, max_err, mae, over1, ms_avg,
                ms_avg > 0 ? 1000.0 / ms_avg : 0.0);
    if (!ok) ++fails;
  }

  // Verify paced chunked upscale_rgba8 (pace_yield_us=200) matches reference & mid-texture cancel aborts cleanly
  if (!cases.empty()) {
    const auto& c = cases.back();
    aurora::gfx::worker_v2_rt::UpscaleParams p{};
    p.width = c.W; p.height = c.H; p.format_id = c.fmt;
    p.alpha_kind_override = int32_t(c.ak);
    p.border_u = c.bu; p.border_v = c.bv;
    p.is_gc_block = c.is_gc_block != 0u;
    std::vector<uint8_t> out_unpaced, out_paced, out_canceled;
    std::string uerr;
    if (!up.upscale_rgba8(in, c.src_rgba, p, out_unpaced, &uerr, 0u) ||
        !up.upscale_rgba8(in, c.src_rgba, p, out_paced, &uerr, 200u) ||
        out_unpaced != out_paced) {
      std::fprintf(stderr, "[FAIL] Worker V2 paced chunked upscale_rgba8 mismatch (%s)\n", uerr.c_str());
      ++fails;
    } else {
      int cancel_polls = 0;
      const bool ok_cancel = !up.upscale_rgba8(in, c.src_rgba, p, out_canceled, &uerr, 200u,
                                               [&]() { return (++cancel_polls) >= 3; });
      std::printf("[%s] Worker V2 paced chunked upscale_rgba8 (4-disp chunks) bit-exact vs 1-pass + cancel=%d\n",
                  ok_cancel ? "PASS" : "FAIL", ok_cancel ? 1 : 0);
      if (!ok_cancel) ++fails;
    }
  }
  std::printf("Summary (batched 1-CommandEncoder): %u/%u cases passed (%d failed)\n",
              ncases - uint32_t(fails), ncases, fails);
  return fails == 0 ? 0 : 1;
}
