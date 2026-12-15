// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// gscore_readback_test: the guest-visible readback (gs_readback.h) against the soft path it wraps, and its determinism.
// usage: gscore_readback_test STREAM.ngsf   -> prints the final 4 MB digest + a per-100-frame digest chain (compare across machines)
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#include <vector>
#include "gscore/gs_core.hpp"
#include "gscore/gs_readback.h"
using namespace nimbus::gscore;
static uint64_t g_ref_out = 0, g_ref_back = 0;   // GS run 4: feed_ref ownership check
static void ref_release(void*, const NimbusGsFrameHeader* f) { g_ref_back++; std::free(const_cast<NimbusGsFrameHeader*>(f)); }
int main(int argc, char** argv) {
  if (argc < 2) { std::fprintf(stderr, "usage: gscore_readback_test STREAM.ngsf\n"); return 2; }
  FILE* f = std::fopen(argv[1], "rb"); if (!f) { std::perror(argv[1]); return 1; }
  const char* ke = std::getenv("NIMBUS_GS_READBACK_FRAMES"); const bool full = ke && std::string(ke) == "all";
  NimbusGsReadback* rb = nimbus_gs_readback_create(); NimbusGsReadback* rb2 = nullptr; NimbusGsReadback* rb3 = nimbus_gs_readback_create(); GsMachine ref; GsSoftRaster soft; unsigned window_mismatch = 0;
  unsigned fails = 0, checks = 0; uint64_t n = 0, chain = 0xCBF29CE484222325ull; std::vector<uint8_t> buf, out(4u << 20), mem(4u << 20);
  for (;;) {
    NimbusGsFrameHeader h; if (std::fread(&h, 1, sizeof h, f) != sizeof h) break;
    buf.resize(h.total_bytes); std::memcpy(buf.data(), &h, sizeof h);
    if (std::fread(buf.data() + sizeof h, 1, h.total_bytes - sizeof h, f) != h.total_bytes - sizeof h) break;
    const auto* fr = reinterpret_cast<const NimbusGsFrameHeader*>(buf.data());
    nimbus_gs_readback_feed(rb, fr, buf.size()); ref.run_frame(fr, buf.size(), soft);
    { void* cp = std::malloc(buf.size()); std::memcpy(cp, buf.data(), buf.size()); NimbusGsFrameRef r{static_cast<const NimbusGsFrameHeader*>(cp), ref_release, nullptr};
      g_ref_out++; nimbus_gs_readback_feed_ref(rb3, &r); }
    if (rb2) nimbus_gs_readback_feed(rb2, fr, buf.size());
    if (n == 60) {   // save/load round trip: a second object loaded from the state follows the same packets identically
      std::vector<uint8_t> st(nimbus_gs_readback_save(rb, nullptr, 0)); nimbus_gs_readback_save(rb, st.data(), st.size());
      rb2 = nimbus_gs_readback_create(); checks++; if (!nimbus_gs_readback_load(rb2, st.data(), st.size())) { fails++; std::fprintf(stderr, "FAIL load\n"); }
    }
    if (n % 25 == 0) {   // TRXDIR 1 of the displayed rectangle in CT32 and of a 64x32 CT16 / T4 window: equal to the reference machine
      const DisplayRect& d = ref.display();
      const uint64_t bb = uint64_t(d.bp) | uint64_t(d.bw) << 16 | uint64_t(PSMCT32) << 24, tp = uint64_t(d.x) | uint64_t(d.y) << 16, tr = uint64_t(d.w) | uint64_t(d.h) << 32;
      const size_t got = nimbus_gs_readback_read(rb, bb, tp, tr, out.data(), out.size()); checks++;
      bool ok = got == size_t(d.w) * d.h * 4;
      for (uint32_t y = 0; ok && y < d.h; y++) for (uint32_t x = 0; ok && x < d.w; x++) { uint32_t v; std::memcpy(&v, &out[(size_t(y) * d.w + x) * 4], 4); ok = v == gs_read_pixel(ref.mem(), PSMCT32, d.bp, d.bw, (d.x + x) & 2047u, (d.y + y) & 2047u); }
      if (!ok) { if (full) { fails++; std::fprintf(stderr, "FAIL readback frame %" PRIu64 "\n", n); } else window_mismatch++; }
      const uint64_t bb4 = uint64_t(d.bp) | uint64_t(d.bw) << 16 | uint64_t(PSMT4) << 24;
      const size_t g4 = nimbus_gs_readback_read(rb, bb4, 0, 64 | (32ull << 32), out.data(), out.size()); checks++;
      bool ok4 = g4 == 64 * 32 / 2;
      for (uint32_t i = 0; ok4 && i < 64 * 32; i++) ok4 = ((out[i / 2] >> ((i & 1) * 4)) & 15u) == gs_read_pixel(ref.mem(), PSMT4, d.bp, d.bw, i % 64, i / 64);
      if (!ok4) { if (full) { fails++; std::fprintf(stderr, "FAIL T4 readback frame %" PRIu64 "\n", n); } else window_mismatch++; }
      if (full) { nimbus_gs_readback_memory(rb, mem.data()); checks++;
        if (std::memcmp(mem.data(), ref.mem(), mem.size())) { fails++; std::fprintf(stderr, "FAIL memory frame %" PRIu64 "\n", n); } }
      if (rb2) { checks++; std::vector<uint8_t> o2(out.size()); nimbus_gs_readback_read(rb2, bb, tp, tr, o2.data(), o2.size()); nimbus_gs_readback_read(rb, bb, tp, tr, out.data(), out.size());
        if (std::memcmp(o2.data(), out.data(), size_t(d.w) * d.h * 4) || nimbus_gs_readback_digest(rb) != nimbus_gs_readback_digest(rb2)) { fails++; std::fprintf(stderr, "FAIL loaded state diverges at frame %" PRIu64 "\n", n); } }
    }
    if (n % 25 == 0) { checks++; std::vector<uint8_t> o3(out.size());
      const DisplayRect& d = ref.display(); const uint64_t bb = uint64_t(d.bp) | uint64_t(d.bw) << 16 | uint64_t(PSMCT32) << 24, tp = uint64_t(d.x) | uint64_t(d.y) << 16, tr = uint64_t(d.w) | uint64_t(d.h) << 32;
      const size_t a = nimbus_gs_readback_read(rb, bb, tp, tr, out.data(), out.size()), b = nimbus_gs_readback_read(rb3, bb, tp, tr, o3.data(), o3.size());
      if (a != b || std::memcmp(o3.data(), out.data(), a) || nimbus_gs_readback_digest(rb) != nimbus_gs_readback_digest(rb3)) { fails++; std::fprintf(stderr, "FAIL feed_ref diverges at frame %" PRIu64 "\n", n); } }
    if (n % 100 == 99) chain = (chain ^ nimbus_gs_readback_digest(rb)) * 0x100000001B3ull;
    n++;
  }
  uint64_t fr = 0, dr = 0, sk = 0, inv = 0; nimbus_gs_readback_stats(rb, &fr, &dr, &sk, &inv);
  nimbus_gs_readback_memory(rb, mem.data());
  std::printf("rendered memory (as read() sees it) FNV %016" PRIx64 "\n", gs_fnv64(mem.data(), mem.size()));
  std::printf("window K=%s: display/T4 reads differing from the full reference: %u\n", ke ? ke : "1 (default)", window_mismatch);
  std::printf("readback: %" PRIu64 " frames, draws %" PRIu64 ", skipped %" PRIu64 ", invalid %" PRIu64 " | final digest %016" PRIx64 " chain %016" PRIx64 " | %u checks, %u failures\n",
              fr, dr, sk, inv, nimbus_gs_readback_digest(rb), chain, checks, fails);
  nimbus_gs_readback_destroy(rb); if (rb2) nimbus_gs_readback_destroy(rb2);
  nimbus_gs_readback_destroy(rb3); checks++;
  std::printf("feed_ref: %" PRIu64 " references handed, %" PRIu64 " released\n", g_ref_out, g_ref_back);
  if (g_ref_out != g_ref_back) { fails++; std::fprintf(stderr, "FAIL feed_ref released %" PRIu64 " of %" PRIu64 "\n", g_ref_back, g_ref_out); }
  return fails ? 1 : 0;
}
