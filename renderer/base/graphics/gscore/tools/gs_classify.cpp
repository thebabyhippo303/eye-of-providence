// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// gs_classify: where do a game's texel bytes come from? Walks an .ngsf stream with the CPU core (no rasterizer) and tags every 8 KB
// page of GS local memory with its last writer (host->local upload, local->local copy, VRAM keyframe, or a draw into a render
// target). For every textured draw it reports whether the texture's pages come from ONE exact upload (the direct-core fast case),
// other uploads, a render target, a mix, or were never written. Direct-to-GPU design study.
// usage: gs_classify STREAM.ngsf [--first N] [--last N]
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <tuple>
#include <vector>
#include <algorithm>
#include "gscore/gs_core.hpp"
using namespace nimbus::gscore;

enum Writer : uint8_t { W_NONE = 0, W_UPLOAD = 1, W_COPY = 2, W_KEYFRAME = 3, W_DRAW = 4 };
struct Classify final : GsExecutor {
  uint8_t last[512] = {};
  uint64_t cls[16] = {};
  static constexpr const char* kName[] = {"unwritten", "exact_upload", "other_upload", "render_target", "mixed_upload_draw", "copy", "keyframe_only", "draw_only_partial", "", "", "", "", "", "", "", ""};
  std::map<std::string, uint64_t> detail;   // class + psm + indexed
  std::set<std::tuple<uint32_t, uint32_t, uint32_t, uint32_t, int>> sites[16];   // (tbp0, psm, w, h)
  uint64_t textured = 0, untextured = 0, clut_draws = 0;
  uint64_t zdraw_pages = 0, cdraw_pages = 0;
  static void pages_of(uint32_t b, uint32_t e, uint32_t* p0, uint32_t* n) { *p0 = (b >> 13) & 511u; *n = std::min<uint32_t>(512u, ((e - 1) >> 13) - (b >> 13) + 1u); }
  void mark(uint32_t b, uint32_t e, uint8_t w) { if (e <= b) return; uint32_t p0, n; pages_of(b, e, &p0, &n); for (uint32_t i = 0; i < n; i++) last[(p0 + i) & 511u] = w; }
  void before_cpu_memory(GsMachine&, uint32_t b, uint32_t e, int use) override {
    if (use == kMemWriteTransfer) mark(b, e, W_UPLOAD);
    else if (use == kMemWrite) mark(b, e, W_COPY);
    else if (use == kMemWriteExact) mark(b, e, W_KEYFRAME);
  }
  void on_draw(GsMachine& m, const DrawCtx& c) override {
    const NimbusGsTexture* t = c.texture;
    if (t) {
      textured++;
      const uint32_t w = std::max<uint32_t>(1, t->w), h = std::max<uint32_t>(1, t->h);
      uint32_t lo, hi; gs_rect_range(t->psm, t->tbp0_block, t->tbw, 0, 0, w, h, &lo, &hi);
      uint32_t p0, n; pages_of(lo, hi, &p0, &n);
      uint32_t cnt[8] = {}; for (uint32_t i = 0; i < n; i++) cnt[last[(p0 + i) & 511u]]++;
      int k;
      if (cnt[W_NONE] == n) k = 0;
      else if (cnt[W_DRAW] == n) k = 3;
      else if (cnt[W_UPLOAD] + cnt[W_KEYFRAME] == n) {
        const UploadRecord* ur = m.upload_record(t->tbp0_block, t->psm);
        const bool exact = ur && ur->dbw == t->tbw && ur->x == 0 && ur->y == 0 && ur->rrw >= w && ur->rrh >= h && m.upload_current(*ur);
        k = exact ? 1 : (cnt[W_UPLOAD] == 0 ? 6 : 2);
      } else if (cnt[W_COPY] && !cnt[W_DRAW]) k = 5;
      else if (cnt[W_DRAW] && cnt[W_UPLOAD] + cnt[W_KEYFRAME] + cnt[W_COPY]) k = 4;
      else k = 7;
      cls[k]++;
      const bool idx = t->psm == 0x13 || t->psm == 0x14 || t->psm == 0x1B || t->psm == 0x24 || t->psm == 0x2C;
      char key[96]; std::snprintf(key, sizeof key, "%-18s psm %02x %s", kName[k], t->psm, idx ? "indexed" : "direct");
      detail[key]++;
      sites[k].insert({t->tbp0_block, t->psm, w, h, 0});
    } else untextured++;
    // this draw's writes (after the texture was classified: a draw that samples what it writes shows up as feedback next time)
    const NimbusGsTarget& tg = *c.target; const NimbusGsState& s = *c.state;
    const Scissor sc = scissor_reg(c.ctx ? s.scissor_2 : s.scissor_1);
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    for (uint32_t i = 0; i < c.draw->vertex_count; i++) { const auto& v = c.verts[i]; x0 = std::min(x0, v.pos[0]); y0 = std::min(y0, v.pos[1]); x1 = std::max(x1, v.pos[0]); y1 = std::max(y1, v.pos[1]); }
    int32_t ix0 = std::max<int32_t>(sc.x0, int32_t(x0)), iy0 = std::max<int32_t>(sc.y0, int32_t(y0));
    int32_t ix1 = std::min<int32_t>(sc.x1, int32_t(x1) + 1), iy1 = std::min<int32_t>(sc.y1, int32_t(y1) + 1);
    if (ix1 > ix0 && iy1 > iy0) {
      uint32_t lo, hi;
      if (tg.fbmsk != 0xFFFFFFFFu) { gs_rect_range(tg.fb_psm, tg.fbp_block, tg.fbw / 64u, uint32_t(ix0), uint32_t(iy0), uint32_t(ix1 - ix0), uint32_t(iy1 - iy0), &lo, &hi); mark(lo & ~0u, hi, W_DRAW); }
      if (!tg.zmsk) { gs_rect_range(tg.z_psm, tg.zbp_block, tg.fbw / 64u, uint32_t(ix0), uint32_t(iy0), uint32_t(ix1 - ix0), uint32_t(iy1 - iy0), &lo, &hi); mark(lo, hi, W_DRAW); }
    }
  }
};

int main(int argc, char** argv) {
  if (argc < 2) { std::fprintf(stderr, "usage: gs_classify STREAM.ngsf [--first N] [--last N]\n"); return 2; }
  uint64_t first = 0, last = UINT64_MAX;
  for (int i = 2; i + 1 < argc; i++) { if (!std::strcmp(argv[i], "--first")) first = std::strtoull(argv[++i], nullptr, 0); else if (!std::strcmp(argv[i], "--last")) last = std::strtoull(argv[++i], nullptr, 0); }
  FILE* f = std::fopen(argv[1], "rb"); if (!f) { std::perror(argv[1]); return 1; }
  std::vector<uint8_t> buf; GsMachine m; Classify c; uint64_t n = 0; Classify base; (void)base;
  uint64_t cls0[16] = {}; std::map<std::string, uint64_t> det0; uint64_t tex0 = 0, untex0 = 0, to_host0 = 0, local0 = 0, tr0 = 0, trb0 = 0;
  for (;; n++) {
    NimbusGsFrameHeader h;
    if (std::fread(&h, 1, sizeof h, f) != sizeof h) break;
    buf.resize(h.total_bytes); std::memcpy(buf.data(), &h, sizeof h);
    if (std::fread(buf.data() + sizeof h, 1, h.total_bytes - sizeof h, f) != h.total_bytes - sizeof h) break;
    if (n == first) { std::memcpy(cls0, c.cls, sizeof cls0); det0 = c.detail; tex0 = c.textured; untex0 = c.untextured; to_host0 = m.stats().transfers_to_host; local0 = m.stats().transfers_local; tr0 = m.stats().transfers; trb0 = m.stats().transfer_bytes; for (auto& s : c.sites) s.clear(); }
    m.run_frame(reinterpret_cast<const NimbusGsFrameHeader*>(buf.data()), buf.size(), c);
    if (n >= last) { n++; break; }
  }
  const uint64_t frames = n > first ? n - first : 1;
  std::printf("frames %" PRIu64 " (from %" PRIu64 "), textured draws %" PRIu64 " (%.1f/frame), untextured %" PRIu64 "\n", frames, first, c.textured - tex0, double(c.textured - tex0) / double(frames), c.untextured - untex0);
  std::printf("transfers/frame %.1f (%.2f MB/frame), local->local %.2f/frame, local->host %.2f/frame\n", double(m.stats().transfers - tr0) / double(frames), double(m.stats().transfer_bytes - trb0) / double(frames) / 1048576.0,
              double(m.stats().transfers_local - local0) / double(frames), double(m.stats().transfers_to_host - to_host0) / double(frames));
  std::printf("-- texture source per textured draw (page-level last writer):\n");
  for (int k = 0; k < 8; k++) { const uint64_t v = c.cls[k] - cls0[k]; if (v) std::printf("  %-18s %9" PRIu64 "  %5.1f%%  distinct sites %zu\n", Classify::kName[k], v, 100.0 * double(v) / double(std::max<uint64_t>(1, c.textured - tex0)), c.sites[k].size()); }
  std::printf("-- by psm (draw counts):\n");
  for (auto& kv : c.detail) { const uint64_t v = kv.second - (det0.count(kv.first) ? det0[kv.first] : 0); if (v) std::printf("  %-40s %9" PRIu64 "\n", kv.first.c_str(), v); }
  std::printf("-- non-exact sites (first 24 of render_target / mixed / other_upload / copy):\n");
  for (int k : {3, 4, 2, 5}) { int shown = 0; for (auto& s : c.sites[k]) { if (shown++ >= 8) break; std::printf("  %-18s tbp0 %5u psm %02x %ux%u\n", Classify::kName[k], std::get<0>(s), std::get<1>(s), std::get<2>(s), std::get<3>(s)); } }
  return 0;
}
