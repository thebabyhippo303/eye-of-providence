// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// GS run 3: readback dependency culling vs the full window render. Feeds a stream to two readback objects (culled, NIMBUS_GS_READBACK_NOCULL)
// and reads the same rectangle after every frame (the IW fight-load pattern: sbp 3584 sbw 8 PSMCT32 512x448), comparing bytes and timing.
// usage: gscore_readback_cull_test STREAM.ngsf [sbp sbw psm w h]
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "gscore/gs_readback.h"
#include "gscore/raster_frame.h"
int main(int argc, char** argv) {
  if (argc < 2) { std::fprintf(stderr, "usage: gscore_readback_cull_test STREAM.ngsf [sbp sbw psm w h]\n"); return 2; }
  const unsigned sbp = argc > 2 ? unsigned(std::atoi(argv[2])) : 3584, sbw = argc > 3 ? unsigned(std::atoi(argv[3])) : 8, psm = argc > 4 ? unsigned(std::strtoul(argv[4], nullptr, 0)) : 0;
  const unsigned w = argc > 5 ? unsigned(std::atoi(argv[5])) : 512, h = argc > 6 ? unsigned(std::atoi(argv[6])) : 448;
  setenv("NIMBUS_GS_READBACK_CULL", "1", 1); NimbusGsReadback* a = nimbus_gs_readback_create(); unsetenv("NIMBUS_GS_READBACK_CULL");
  setenv("NIMBUS_GS_READBACK_NOCULL", "1", 1); if (const char* kb = std::getenv("CMP_K")) setenv("NIMBUS_GS_READBACK_FRAMES", kb, 1);
  NimbusGsReadback* b = nimbus_gs_readback_create(); unsetenv("NIMBUS_GS_READBACK_NOCULL"); unsetenv("NIMBUS_GS_READBACK_FRAMES");   // CMP_K=all: compare against another window size
  const uint64_t bitblt = uint64_t(sbp) | uint64_t(sbw) << 16 | uint64_t(psm) << 24, trxpos = 0, trxreg = uint64_t(w) | uint64_t(h) << 32;
  FILE* f = std::fopen(argv[1], "rb"); if (!f) return 1;
  std::vector<uint8_t> buf, ra, rb; uint64_t n = 0, bad = 0; double ta = 0, tb = 0;
  for (;;) {
    NimbusGsFrameHeader hd; if (std::fread(&hd, 1, sizeof hd, f) != sizeof hd) break;
    buf.resize(hd.total_bytes); std::memcpy(buf.data(), &hd, sizeof hd);
    if (std::fread(buf.data() + sizeof hd, 1, hd.total_bytes - sizeof hd, f) != hd.total_bytes - sizeof hd) break;
    nimbus_gs_readback_feed(a, reinterpret_cast<const NimbusGsFrameHeader*>(buf.data()), buf.size());
    nimbus_gs_readback_feed(b, reinterpret_cast<const NimbusGsFrameHeader*>(buf.data()), buf.size());
    const size_t need = nimbus_gs_readback_read(a, bitblt, trxpos, trxreg, nullptr, 0); ra.assign(need, 0); rb.assign(need, 0);
    auto t0 = std::chrono::steady_clock::now(); nimbus_gs_readback_read(a, bitblt, trxpos, trxreg, ra.data(), need);
    auto t1 = std::chrono::steady_clock::now(); nimbus_gs_readback_read(b, bitblt, trxpos, trxreg, rb.data(), need);
    auto t2 = std::chrono::steady_clock::now();
    ta += std::chrono::duration<double, std::milli>(t1 - t0).count(); tb += std::chrono::duration<double, std::milli>(t2 - t1).count();
    if (ra != rb) { bad++; if (bad < 5) std::printf("frame %llu: culled read differs\n", (unsigned long long)n); }
    n++;
  }
  std::printf("reads %llu, differing %llu | culled %.1f ms/read, full %.1f ms/read\n", (unsigned long long)n, (unsigned long long)bad, ta / double(n), tb / double(n));
  nimbus_gs_readback_destroy(a); nimbus_gs_readback_destroy(b);
  return bad ? 1 : 0;
}
