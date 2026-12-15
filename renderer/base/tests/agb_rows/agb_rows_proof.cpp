// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// agb_rows_proof (2.2 GS ROWS-37, DEV-ONLY, never packaged; built only with -DNIMBUS_AGB_GPU_TESTS=ON on Linux): the GBA layers' picture proof
// for the fast rows. Every picture-state file a GBA host wrote with --dump-at (u<console>-<frame>.bin: VRAM 0x18000, palette 0x400,
// OAM 0x400, video IO 0x60) is drawn the way live play draws a frame (agb_capture_scene -> agb_build_frame -> AgbCompositor::render at the
// given scale, cel level and HD word), the presented picture is read back, and one line per file is printed: "<file> <sha256-like digest>".
// Run the SAME source built against two trees (the tree before the rows, and with them) on the same dumps: equal lines = the same pictures.
//   agb_rows_proof DUMP_DIR [--scale N] [--cel C] [--hd 0|1]        exit 0 = every file drawn, 1 = a file could not be drawn, 3 = no GPU
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "../../native/sagas/agb_compositor.h"

namespace aurora::webgpu {wgpu::Device g_device;wgpu::Queue g_queue;wgpu::Instance g_instance;}
static unsigned g_errors = 0;

static uint64_t fnv(const uint8_t* p, size_t n, uint64_t h = 1469598103934665603ull) { for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; } return h; }

int main(int argc, char** argv) {
  if (argc < 2) { std::fprintf(stderr, "usage: agb_rows_proof DUMP_DIR [--scale N] [--cel C] [--hd 0|1]\n"); return 1; }
  const std::string dir = argv[1]; unsigned scale = 2, cel = 0; bool hd = true;
  for (int i = 2; i + 1 < argc; i += 2) {
    if (!std::strcmp(argv[i], "--scale")) scale = unsigned(std::atoi(argv[i + 1]));
    else if (!std::strcmp(argv[i], "--cel")) cel = unsigned(std::atoi(argv[i + 1]));
    else if (!std::strcmp(argv[i], "--hd")) hd = std::atoi(argv[i + 1]) != 0;
    else { std::fprintf(stderr, "unknown option %s\n", argv[i]); return 1; }
  }
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  const wgpu::InstanceFeatureName feature = wgpu::InstanceFeatureName::TimedWaitAny;
  const wgpu::InstanceDescriptor id{.requiredFeatureCount = 1, .requiredFeatures = &feature};
  auto instance = wgpu::CreateInstance(&id); aurora::webgpu::g_instance = instance;
  wgpu::Adapter adapter; const wgpu::RequestAdapterOptions options{.backendType = wgpu::BackendType::Vulkan};
  auto a = instance.RequestAdapter(&options, wgpu::CallbackMode::WaitAnyOnly, [&](wgpu::RequestAdapterStatus s, wgpu::Adapter v, wgpu::StringView) { if (s == wgpu::RequestAdapterStatus::Success) adapter = std::move(v); });
  instance.WaitAny(a, 5000000000); if (!adapter) return 3;
  wgpu::DeviceDescriptor dd;
  dd.SetUncapturedErrorCallback([](const wgpu::Device&, wgpu::ErrorType, wgpu::StringView msg) { g_errors++; std::fprintf(stderr, "GPU: %.*s\n", int(msg.length), msg.data); });
  auto d = adapter.RequestDevice(&dd, wgpu::CallbackMode::WaitAnyOnly, [](wgpu::RequestDeviceStatus s, wgpu::Device v, wgpu::StringView) { if (s == wgpu::RequestDeviceStatus::Success) aurora::webgpu::g_device = std::move(v); });
  instance.WaitAny(d, 5000000000); if (!aurora::webgpu::g_device) return 3;
  aurora::webgpu::g_queue = aurora::webgpu::g_device.GetQueue();
  wgpu::AdapterInfo info; adapter.GetInfo(&info);
  std::fprintf(stderr, "GPU adapter: %.*s\n", int(info.device.length), info.device.data);

  std::vector<std::filesystem::path> files;
  for (const auto& e : std::filesystem::directory_iterator(dir)) if (e.path().extension() == ".bin" && e.path().filename().string().rfind("u", 0) == 0) files.push_back(e.path());
  std::sort(files.begin(), files.end());
  int bad = 0; unsigned drawn = 0;
  {
    nimbus::sagas::AgbCompositor compositor; compositor.prepare();
    nimbus::sagas::AgbSceneCaptureCache cache;
    for (const auto& f : files) {
      std::ifstream in(f, std::ios::binary); std::vector<uint8_t> b((std::istreambuf_iterator<char>(in)), {});
      if (b.size() != 0x18000 + 0x400 + 0x400 + 0x60) { std::printf("%s BAD-SIZE %zu\n", f.filename().c_str(), b.size()); bad++; continue; }
      const NimbusAgbGraphicsSnapshot s{b.data(), b.data() + 0x18000, b.data() + 0x18400, b.data() + 0x18800, 0x18000, 0x400, 0x400, 0x60, uint64_t(drawn + 1), 0, 160};
      cache.palette(b.data() + 0x18000);
      auto span = nimbus::sagas::agb_capture_scene(s, nullptr, nullptr, &cache, uint64_t(drawn + 1), nullptr);
      std::shared_ptr<nimbus::sagas::AgbGpuScene> frame = span ? nimbus::sagas::agb_build_frame({span}) : nullptr;
      compositor.reset();
      if (!frame || !compositor.render(*frame, scale, cel, cel != 0, hd)) { std::printf("%s NOT-DRAWN\n", f.filename().c_str()); bad++; continue; }
      const auto& pic = compositor.picture(); const uint32_t w = pic.size.width, h = pic.size.height, pitch = (w * 4 + 255) & ~255u;
      const wgpu::BufferDescriptor bd{.usage = wgpu::BufferUsage::MapRead | wgpu::BufferUsage::CopyDst, .size = uint64_t(pitch) * h};
      auto buf = aurora::webgpu::g_device.CreateBuffer(&bd);
      auto enc = aurora::webgpu::g_device.CreateCommandEncoder();
      const wgpu::TexelCopyTextureInfo src{.texture = pic.texture};
      const wgpu::TexelCopyBufferInfo dst{.layout = {.offset = 0, .bytesPerRow = pitch, .rowsPerImage = h}, .buffer = buf};
      const wgpu::Extent3D ext{w, h, 1}; enc.CopyTextureToBuffer(&src, &dst, &ext);
      auto cmd = enc.Finish(); aurora::webgpu::g_queue.Submit(1, &cmd);
      bool ok = false; auto fut = buf.MapAsync(wgpu::MapMode::Read, 0, bd.size, wgpu::CallbackMode::WaitAnyOnly, [&](wgpu::MapAsyncStatus st, wgpu::StringView) { ok = st == wgpu::MapAsyncStatus::Success; });
      if (instance.WaitAny(fut, 10000000000ull) != wgpu::WaitStatus::Success || !ok) { std::printf("%s NO-READBACK\n", f.filename().c_str()); bad++; continue; }
      const auto* px = static_cast<const uint8_t*>(buf.GetConstMappedRange(0, bd.size)); uint64_t hsh = 1469598103934665603ull;
      for (uint32_t y = 0; y < h; y++) hsh = fnv(px + size_t(y) * pitch, size_t(w) * 4, hsh);
      buf.Unmap(); drawn++;
      std::printf("%s %ux%u %016llx\n", f.filename().c_str(), w, h, (unsigned long long)hsh);
    }
  }
  std::fprintf(stderr, "agb_rows_proof: %u drawn, %d not, %u GPU errors\n", drawn, bad, g_errors);
  aurora::webgpu::g_queue = nullptr; aurora::webgpu::g_device = nullptr; adapter = nullptr; aurora::webgpu::g_instance = nullptr; instance = nullptr;
  return (bad || g_errors) ? 1 : 0;
}
