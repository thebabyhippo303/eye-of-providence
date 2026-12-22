// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// gecore GPU tests: synthetic GE scenes (gecore_scenes.cpp) -> GE decoder -> gecore on a real WebGPU device (offscreen),
// pixel assertions against hand-computed expectations, PNGs, per-GPU-group golden image digests, and replay checks
// (the scene's .gecap replayed through a fresh decoder must give byte-identical batches and the same image).
//   gecore_gpu_tests [--out DIR] [--scales 1,2,4] [--golden FILE] [--write-golden]
//   env: GECORE_BACKEND=vulkan|gl|null, GECORE_ADAPTER=<name substring> (e.g. AMD)
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include "gecap.h"
#include "gecore/ge_renderer.hpp"
#include "gecore_gpu_util.hpp"
#include "gecore_scenes.hpp"
#include "psp_graphics.h"

using namespace nimbus::gecore;
static int g_fail = 0;

int main(int argc, char** argv) {
  std::string out = "gecore-out", golden; std::vector<unsigned> scales = {1, 2}; bool write_golden = false;
  for (int i = 1; i < argc; i++) {
    if (!std::strcmp(argv[i], "--out") && i + 1 < argc) out = argv[++i];
    else if (!std::strcmp(argv[i], "--golden") && i + 1 < argc) golden = argv[++i];
    else if (!std::strcmp(argv[i], "--write-golden")) write_golden = true;
    else if (!std::strcmp(argv[i], "--scales") && i + 1 < argc) { scales.clear(); std::stringstream ss(argv[++i]); std::string t; while (std::getline(ss, t, ',')) scales.push_back(unsigned(std::atoi(t.c_str()))); }
  }
  std::filesystem::create_directories(out);
  GpuCtx gpu; if (!gpu_open(gpu)) return 2;
  const std::string group = gpu_group(gpu);
  std::printf("GPU adapter: %s (%s), group %s\n", gpu.adapter_name.c_str(), gpu.driver.c_str(), group.c_str()); std::fflush(stdout);
  auto scenes = build_scenes(out);
  std::map<std::string, uint64_t> gold; // "group scene scale" -> digest
  if (!golden.empty()) { std::ifstream f(golden); std::string g, s; unsigned sc; std::string hex; while (f >> g >> s >> sc >> hex) gold[g + " " + s + " " + std::to_string(sc)] = std::strtoull(hex.c_str(), nullptr, 16); }
  std::map<std::string, uint64_t> produced;
  unsigned checks = 0, failed_checks = 0;
  for (auto& sc : scenes) {
    if (sc.unsupported) { std::printf("  FAIL %s: decoder emitted %llu NGE_UNSUPPORTED records\n", sc.name.c_str(), (unsigned long long)sc.unsupported); g_fail++; }
    // decoder determinism: replaying the capture gives byte-identical batches
    {
      GecapReader* rd = gecap_reader_open(sc.gecap.c_str()); NgeOptions o{}; gecap_reader_options(rd, &o); NgeMem m = gecap_replay_mem(rd);
      NgeDecoder* dec = nge_dec_create(&m, &o); GecapFrameResult fr; size_t n = 0; int r;
      while ((r = gecap_replay_next(rd, dec, &fr)) > 0) { if (n >= sc.digests.size() || fr.digest != sc.digests[n] || !fr.match) { std::printf("  FAIL %s: replayed frame %zu digest differs\n", sc.name.c_str(), n); g_fail++; } std::free(fr.frame); n++; }
      if (n != sc.frames.size()) { std::printf("  FAIL %s: replay produced %zu frames, expected %zu\n", sc.name.c_str(), n, sc.frames.size()); g_fail++; }
      nge_dec_destroy(dec); gecap_reader_close(rd);
    }
    for (unsigned scale : scales) {
      GeRenderer r(gpu.device, gpu.queue); GeRenderOptions o; o.scale = scale;
      // A 64x64 indexed target in pixel_mask is a literal colour test, not a shadow.
      o.shadow_enhanced = false;
      // Assertions are for unfiltered raster pixels, including hard boundaries, except in the scene about the display pass itself.
      o.display_aa = sc.smoothed;
      r.set_options(o);
      for (auto& f : sc.frames) if (!r.render(reinterpret_cast<const NimbusGeFrameHeader*>(f.data()), f.size())) { std::printf("  FAIL %s: frame rejected\n", sc.name.c_str()); g_fail++; }
      std::vector<uint8_t> px; unsigned w = 0, h = 0;
      if (!r.read_picture(gpu.instance, &px, &w, &h)) { std::printf("  FAIL %s %ux: no picture\n", sc.name.c_str(), scale); g_fail++; continue; }
      const uint64_t dg = ge_image_digest(px.data(), px.size());
      char name[256]; std::snprintf(name, sizeof name, "%s/%s_%ux.png", out.c_str(), sc.name.c_str(), scale); write_png(name, px, w, h);
      unsigned bad = 0;
      for (auto& c : sc.checks) {
        checks++;
        const unsigned x = c.x * scale + scale / 2, y = c.y * scale + scale / 2; const uint8_t* p = &px[(size_t(y) * w + x) * 4];
        const bool ok = std::abs(p[0] - c.r) <= c.tol && std::abs(p[1] - c.g) <= c.tol && std::abs(p[2] - c.b) <= c.tol;
        if (!ok) { failed_checks++; if (bad++ < 6) std::printf("  FAIL %s %ux: %s at (%u,%u): got %u,%u,%u expected %d,%d,%d (tol %d)\n", sc.name.c_str(), scale, c.what.c_str(), c.x, c.y, p[0], p[1], p[2], c.r, c.g, c.b, c.tol); }
      }
      for (auto& c : sc.target_checks) {
        checks++; std::vector<uint8_t> t;
        if (!r.read_target(gpu.instance, c.fb, c.psm, c.stride, c.x, c.y, 1, 1, &t)) { failed_checks++; std::printf("  FAIL %s %ux: target %08x not readable\n", sc.name.c_str(), scale, c.fb); continue; }
        const uint8_t* p = &t[(size_t(scale / 2) * scale + scale / 2) * 4];
        if (std::abs(p[0] - c.r) > c.tol || std::abs(p[1] - c.g) > c.tol || std::abs(p[2] - c.b) > c.tol) { failed_checks++; std::printf("  FAIL %s %ux: %s: got %u,%u,%u\n", sc.name.c_str(), scale, c.what.c_str(), p[0], p[1], p[2]); }
      }
      for (auto& c : sc.areas) {
        checks++; unsigned wrong = 0, fx = 0, fy = 0; const uint8_t* fp = nullptr;
        for (unsigned y = c.y0 * scale; y < c.y1 * scale; y++) for (unsigned x = c.x0 * scale; x < c.x1 * scale; x++) {
          const uint8_t* p = &px[(size_t(y) * w + x) * 4];
          if (std::abs(p[0] - c.r) > c.tol || std::abs(p[1] - c.g) > c.tol || std::abs(p[2] - c.b) > c.tol) { if (!wrong++) { fx = x; fy = y; fp = p; } }
        }
        if (wrong) { failed_checks++; if (bad++ < 12) std::printf("  FAIL %s %ux: %s: %u pixels differ, the first at %u,%u of the picture: %u,%u,%u, expected %d,%d,%d (tol %d)\n", sc.name.c_str(), scale, c.what.c_str(), wrong, fx, fy, fp[0], fp[1], fp[2], c.r, c.g, c.b, c.tol); }
      }
      for (auto& c : sc.same) {
        checks++; unsigned wrong = 0, fx = 0, fy = 0; int most = 0;
        for (unsigned y = 0; y < c.h * scale; y++) for (unsigned x = 0; x < c.w * scale; x++) {
          const uint8_t* p = &px[(size_t(c.ay * scale + y) * w + c.ax * scale + x) * 4]; const uint8_t* q = &px[(size_t(c.by * scale + y) * w + c.bx * scale + x) * 4];
          int d = 0; for (int k = 0; k < 3; k++) d = std::max(d, std::abs(p[k] - q[k]));
          if (d > c.tol) { if (!wrong++) { fx = x; fy = y; } most = std::max(most, d); }
        }
        if (wrong) { failed_checks++; if (bad++ < 12) std::printf("  FAIL %s %ux: %s: %u pixels differ by up to %d, the first at %u,%u of the area (tol %d)\n", sc.name.c_str(), scale, c.what.c_str(), wrong, most, fx, fy, c.tol); }
      }
      // same frames through the replayed capture -> same image (renderer determinism on one GPU)
      {
        GecapReader* rd = gecap_reader_open(sc.gecap.c_str()); NgeOptions oo{}; gecap_reader_options(rd, &oo); NgeMem m = gecap_replay_mem(rd);
        NgeDecoder* dec = nge_dec_create(&m, &oo); GecapFrameResult fr; GeRenderer r2(gpu.device, gpu.queue); r2.set_options(o);
        while (gecap_replay_next(rd, dec, &fr) > 0) { r2.render(static_cast<const NimbusGeFrameHeader*>(fr.frame), fr.frame_bytes); std::free(fr.frame); }
        std::vector<uint8_t> p2; unsigned w2, h2;
        if (!r2.read_picture(gpu.instance, &p2, &w2, &h2) || ge_image_digest(p2.data(), p2.size()) != dg) { std::printf("  FAIL %s %ux: replayed image differs\n", sc.name.c_str(), scale); g_fail++; }
        nge_dec_destroy(dec); gecap_reader_close(rd);
      }
      const auto& st = r.stats();
      const std::string key = group + " " + sc.name + " " + std::to_string(scale); produced[key] = dg;
      const auto gi = gold.find(key); const char* gs = gi == gold.end() ? "no golden" : gi->second == dg ? "golden ok" : "GOLDEN MISMATCH";
      if (gi != gold.end() && gi->second != dg && !write_golden) g_fail++;
      std::printf("%-17s %ux  %3zu checks %s  image %016llx (%s)  draws %llu clears %llu rtt %llu/%llu trx %llu/%llu pipelines %llu passes %llu approx[abs %llu dbl %llu logic %llu]\n",
                  sc.name.c_str(), scale, sc.checks.size() + sc.target_checks.size() + sc.areas.size() + sc.same.size(), bad ? "FAILED" : "ok", (unsigned long long)dg, gs, (unsigned long long)st.draws, (unsigned long long)st.clears,
                  (unsigned long long)st.rtt_binds, (unsigned long long)st.rtt_snapshots, (unsigned long long)st.transfers_gpu, (unsigned long long)st.transfers, (unsigned long long)st.pipelines,
                  (unsigned long long)st.passes, (unsigned long long)st.approx.blend_abs, (unsigned long long)st.approx.blend_double, (unsigned long long)st.approx.logic_op);
      std::fflush(stdout);
    }
  }
  // C API smoke test: create / configure / frame (release called) / picture / invalid frame / repeat frame
  {
    NimbusPspGfx* g = nimbus_psp_gfx_create(gpu.device.Get(), gpu.queue.Get());
    NimbusPspGfxConfig cfg{2, 0, 0, 0}; nimbus_psp_gfx_configure(g, &cfg);
    int released = 0; auto rel = [](void* u, const NimbusGeFrameHeader*) { ++*static_cast<int*>(u); };
    auto& f = scenes[0].frames[0]; NimbusGeFrameRef ref{reinterpret_cast<const NimbusGeFrameHeader*>(f.data()), rel, &released};
    const int ok = nimbus_psp_gfx_frame(g, &ref); uint32_t pw = 0, ph = 0; void* pic = nimbus_psp_gfx_picture(g, &pw, &ph);
    std::vector<uint8_t> broken = f; broken[0] ^= 1; NimbusGeFrameRef bad{reinterpret_cast<const NimbusGeFrameHeader*>(broken.data()), rel, &released};
    const int rejected = nimbus_psp_gfx_frame(g, &bad);
    NimbusPspGfxStats st; nimbus_psp_gfx_stats(g, &st);
    const bool pass = ok == 1 && released == 2 && pic && pw == 960 && ph == 544 && rejected == 0 && st.invalid_frames == 1 && st.frames == 1 &&
                      nimbus_psp_gfx_batch_digest(ref.frame) == scenes[0].digests[0];
    std::printf("C API: frame %d released %d picture %ux%u invalid-rejected %d stats frames %llu invalid %llu -> %s\n", ok, released, pw, ph, rejected == 0, (unsigned long long)st.frames, (unsigned long long)st.invalid_frames, pass ? "ok" : "FAILED");
    if (!pass) g_fail++;
    nimbus_psp_gfx_destroy(g);
  }
  if (write_golden && !golden.empty()) {
    std::map<std::string, uint64_t> merged = gold; for (auto& [k, v] : produced) merged[k] = v;
    std::ofstream f(golden); for (auto& [k, v] : merged) { char hx[32]; std::snprintf(hx, sizeof hx, "%016llx", (unsigned long long)v); f << k << " " << hx << "\n"; }
    std::printf("golden digests written: %s (%zu entries)\n", golden.c_str(), merged.size());
  }
  if (gpu.errors) { std::printf("  FAIL: %u WebGPU validation errors\n", gpu.errors); g_fail++; }
  std::printf("gecore_gpu_tests [%s]: %zu scenes x %zu scales, %u pixel checks, %u failed, %d other failures\n", group.c_str(), scenes.size(), scales.size(), checks, failed_checks, g_fail);
  return (failed_checks || g_fail) ? 1 : 0;
}
