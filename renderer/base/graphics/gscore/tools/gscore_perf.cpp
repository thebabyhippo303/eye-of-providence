// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// gscore_perf (AOT precompile, plan step 4): replays an .ngsf stream (NGSF frames back to back, as the PS2 host hands them over)
// through the PS2 core on a real offscreen device and writes one picture digest per presented frame, so two builds of the core can be
// compared frame by frame on real game streams. Uses only GsRenderer's public API.
//   gscore_perf STREAM.ngsf [--game ID] [--scale N] [--first N] [--last N] [--digests FILE] [--exact] [--lock] [--png DIR --png-every N]
//   --game: a registered game whose stream it is (gs_precompile.hpp kGameChoices) gives that game's stencil rule and behaviours. Without
//           it, GSCORE_STENCIL_RULE=keep|live|live-buffer if set, else keep (any original or unknown stream).
//   --lock: nimbus::pipes::lock() once the renderer exists (the game's boot lock): a pipeline or shader module created during the
//           replay aborts the process. Only a core with a complete boot set survives it.
//   env: GECORE_BACKEND / GECORE_ADAPTER / GECORE_CACHE_DIR (the shared test device, graphics/gecore/tests/gecore_gpu_util.cpp).
// Digest line: "<frame> <width>x<height> <fnv64 of the RGBA picture>"; frames that present nothing are not listed.
#include "../../../../../src/eop_queue.hpp"
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "../../../include/nimbus/pipeline_events.hpp"
#include "../../gecore/tests/gecore_gpu_util.hpp"
#include "gscore/gs_precompile.hpp"
#include "gscore/gs_renderer.hpp"

int main(int argc, char** argv) {
  if (argc < 2) { std::fprintf(stderr, "usage: gscore_perf STREAM.ngsf [--scale N] [--first N] [--last N] [--digests FILE] [--exact] [--lock] [--png DIR --png-every N]\n"); return 1; }
  unsigned scale = 1, png_every = 0; long first = 0, last = -1; bool exact = false, lock = false; std::string digests, png, game;
  for (int i = 2; i < argc; i++) {
    if (!std::strcmp(argv[i], "--scale") && i + 1 < argc) scale = unsigned(std::atoi(argv[++i]));
    else if (!std::strcmp(argv[i], "--first") && i + 1 < argc) first = std::atol(argv[++i]);
    else if (!std::strcmp(argv[i], "--last") && i + 1 < argc) last = std::atol(argv[++i]);
    else if (!std::strcmp(argv[i], "--digests") && i + 1 < argc) digests = argv[++i];
    else if (!std::strcmp(argv[i], "--game") && i + 1 < argc) game = argv[++i];
    else if (!std::strcmp(argv[i], "--png") && i + 1 < argc) png = argv[++i];
    else if (!std::strcmp(argv[i], "--png-every") && i + 1 < argc) png_every = unsigned(std::atoi(argv[++i]));
    else if (!std::strcmp(argv[i], "--exact")) exact = true;
    else if (!std::strcmp(argv[i], "--lock")) lock = true;
    else { std::fprintf(stderr, "unknown argument %s\n", argv[i]); return 1; }
  }
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  FILE* in = std::fopen(argv[1], "rb"); if (!in) { std::fprintf(stderr, "cannot open %s\n", argv[1]); return 2; }
  GpuCtx gpu; if (!gpu_open(gpu)) { std::fprintf(stderr, "no GPU\n"); return 3; }
  std::printf("GPU adapter: %s (%s), group %s\n", gpu.adapter_name.c_str(), gpu.driver.c_str(), gpu_group(gpu).c_str());
  using Clock = std::chrono::steady_clock;
  const auto b0 = Clock::now();
  const uint32_t gs21 = nimbus::gscore::precompile::game_gs21(game);   // 2.1: the game's behaviours and shader texts (none without --game)
  auto r = std::make_unique<nimbus::gscore::GsRenderer>(gpu.device, gpu.queue, gs21);
  nimbus::gscore::GsRenderOptions o; o.scale = scale; o.exact = exact; o.gs21 = gs21;
  if (!game.empty()) { const auto* c = nimbus::gscore::precompile::game_choice(game); if (!c) { std::fprintf(stderr, "--game %s: not a PS2 game of gs_precompile.hpp kGameChoices\n", game.c_str()); return 1; }
    o.stencil_rule = c->stencil; }
  r->set_options(o);
  std::printf("stencil rule: %s (%s)\n", nimbus::gscore::stencil_rule_name(r->options().stencil_rule), game.empty() ? "no --game: GSCORE_STENCIL_RULE or keep" : game.c_str());
  std::printf("renderer ready in %.0f ms (scale %u%s)\n", std::chrono::duration<double, std::milli>(Clock::now() - b0).count(), scale, exact ? ", exact" : "");
  if (lock) { nimbus::pipes::lock(); std::printf("boot lock set: a pipeline or shader module created from here on aborts\n"); }
  FILE* dg = digests.empty() ? nullptr : std::fopen(digests.c_str(), "w");
  std::vector<uint8_t> buf, px; long n = 0, shown = 0, invalid = 0; double ms = 0;
  for (;; n++) {
    NimbusGsFrameHeader h;
    if (std::fread(&h, 1, sizeof h, in) != sizeof h) break;
    if (h.total_bytes < sizeof h || h.total_bytes > (1u << 30)) { std::fprintf(stderr, "frame %ld: bad total_bytes %u: stop\n", n, h.total_bytes); break; }
    buf.resize(h.total_bytes); std::memcpy(buf.data(), &h, sizeof h);
    if (std::fread(buf.data() + sizeof h, 1, h.total_bytes - sizeof h, in) != h.total_bytes - sizeof h) break;
    if (last >= 0 && n > last) break;
    // every frame is rendered (frames before --first build the targets and textures the later ones use); digests from --first on
    const auto t0 = Clock::now();
    const uint64_t presented0 = r->stats().presented;
    const bool ok = r->render(reinterpret_cast<const NimbusGsFrameHeader*>(buf.data()), buf.size());
    gpu.instance.ProcessEvents();
    if (n >= first) ms += std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    if (!ok) { invalid++; continue; }
    if (n < first || r->stats().presented == presented0) continue;
    unsigned w = 0, hgt = 0;
    if (!r->read_picture(gpu.instance, &px, &w, &hgt)) { std::fprintf(stderr, "frame %ld: picture readback failed\n", n); return 4; }
    shown++;
    if (dg) std::fprintf(dg, "%ld %ux%u %016" PRIx64 "\n", n, w, hgt, nimbus::gscore::gs_image_digest(px.data(), px.size()));
    if (!png.empty() && png_every && (shown % png_every) == 1 % png_every) { char p[600]; std::snprintf(p, sizeof p, "%s/f%05ld.png", png.c_str(), n); write_png(p, px, w, hgt); }
  }
  std::fclose(in); if (dg) std::fclose(dg);
  const auto& s = r->stats();
  std::printf("frames read %ld, rendered from %ld: presented %ld, invalid %ld, repeats %" PRIu64 ", blanks %" PRIu64 ", no-display %" PRIu64 "; %.2f ms per frame (render + submit, CPU side)\n",
              n, first, shown, invalid, s.repeats, s.blanks, s.no_display, n > first ? ms / double(n - first) : 0.0);
  std::printf("core: draws %" PRIu64 " (skipped %" PRIu64 "), unsupported records %" PRIu64 "; WebGPU errors %u\n", s.core.draws, s.core.draws_skipped, s.core.unsupported_records, gpu.errors);
  const bool complete = eop::drain(gpu.instance, gpu.queue, 10000);
  r.reset();
  eop::release(gpu.instance, gpu.adapter, gpu.device, gpu.queue);
  if (!complete) std::fprintf(stderr, "Queue did not complete before shutdown.\n");
  return (!complete || gpu.errors || invalid || !shown) ? 5 : 0;
}
