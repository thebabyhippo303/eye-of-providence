// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// gs_ngsf_cut: dev tool. Cuts frames [FROM, FROM+COUNT) out of an .ngsf stream so they play on their own: the soft path runs frames < FROM,
// then one extra leading frame carries the resulting 4 MB local memory as an NGS_VRAM_IMAGE keyframe (CLUT buffer and record tables are
// not carried: the game reloads CLUTs (CLD) and re-sends its records each frame). usage: gs_ngsf_cut IN.ngsf OUT.ngsf FROM COUNT
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "gscore/gs_core.hpp"
using namespace nimbus::gscore;
int main(int argc, char** argv) {
  if (argc < 5) { std::fprintf(stderr, "usage: gs_ngsf_cut IN.ngsf OUT.ngsf FROM COUNT [DRAW_FROM]\n"); return 2; }
  FILE* f = std::fopen(argv[1], "rb"); FILE* o = std::fopen(argv[2], "wb"); if (!f || !o) { std::perror("open"); return 1; }
  const unsigned long long from = std::strtoull(argv[3], nullptr, 0), count = std::strtoull(argv[4], nullptr, 0);
  const unsigned long long draw_from = argc > 5 ? std::strtoull(argv[5], nullptr, 0) : 0;
  struct NoDraw final : GsExecutor { void on_draw(GsMachine&, const DrawCtx&) override {} } nodraw;
  GsMachine m; GsSoftRaster soft; std::vector<uint8_t> b; unsigned long long n = 0, written = 0;
  for (;;) {
    NimbusGsFrameHeader h; if (std::fread(&h, 1, sizeof h, f) != sizeof h) break;
    b.resize(h.total_bytes); std::memcpy(b.data(), &h, sizeof h);
    if (std::fread(b.data() + sizeof h, 1, h.total_bytes - sizeof h, f) != h.total_bytes - sizeof h) break;
    if (n < from) { if (n < draw_from) m.run_frame(reinterpret_cast<const NimbusGsFrameHeader*>(b.data()), b.size(), nodraw); else m.run_frame(reinterpret_cast<const NimbusGsFrameHeader*>(b.data()), b.size(), soft); n++; continue; }
    if (n == from) {   // keyframe
      NimbusGsFrameHeader k{}; k.magic = NIMBUS_GS_FRAME_MAGIC; k.version = 2; k.header_bytes = sizeof k; k.record_count = 1;
      k.record_bytes = 32; k.blob_offset = sizeof k + 32; k.blob_bytes = kVramBytes; k.total_bytes = k.blob_offset + kVramBytes; k.frame_seq = h.frame_seq; k.display_target = NIMBUS_GS_NONE;
      uint8_t rec[32] = {}; NimbusGsRecord r{NGS_VRAM_IMAGE, 0, sizeof(NimbusGsRecord) + sizeof(NimbusGsVramImage)}; NimbusGsVramImage v{0, kVramBytes, 0, 0};
      std::memcpy(rec, &r, sizeof r); std::memcpy(rec + sizeof r, &v, sizeof v);
      std::fwrite(&k, sizeof k, 1, o); std::fwrite(rec, 32, 1, o); std::fwrite(m.mem(), 1, kVramBytes, o);
    }
    if (n >= from + count) break;
    std::fwrite(b.data(), 1, b.size(), o); written++; n++;
  }
  std::fclose(f); std::fclose(o);
  std::printf("cut frames %llu..%llu (%llu written) + 1 keyframe\n", from, from + written, written);
  return 0;
}
