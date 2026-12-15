// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// gscore_ref_tests: the recon's reference frames, ported from PS2 REVERSE ENGINEERING/specs/tests/gs_raster_test.c and
// dma_vif_gif_test.c, run through BOTH the specs oracle (specs/runtime/nimbus_gs_raster_ref.c) and gscore's soft path, and
// compared pixel by pixel. Every gscore change is checked against these frames (2026-11-07).
//
// Inputs are the original packets verbatim. Two documented fixtures are applied to the NGSF the producer emits, identically for
// both renderers, because the oracle has behaviours real hardware does not:
//   F1 SCISSOR 0 -> 0..639 x 0..447 (the oracle substitutes this when SCISSOR was never written; hardware draws pixel (0,0) only).
//   F2 TEX0 CLD 0 -> 1 on indexed textures (the oracle reads the CLUT from VRAM at draw time; hardware/gscore use the CLUT buffer).
// Known, documented differences (counted, bounded, never silent):
//   D1 the oracle samples pixel centres at +0.5 and fills triangles inclusively; gscore uses the GS integer sample point + top-left
//      rule -> differences only on primitive edges (bounded below).
//   D2 the oracle addresses PSMZ24 with the PSMCT32 block table; gscore uses the Z block table -> Z words are not compared.
// The optional external reference test uses the original SLUS_209.98 executable supplied through NIMBUS_PS2_B3_ELF or
// ~/Games/PS2/SLUS20998/extracted/SLUS_209.98; without it that case prints SKIP (loudly) and the raster case still runs.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include "gscore/gs_core.hpp"
#include "nimbus_gs_swizzle.h"
#include "nimbus_ps2_ctx.h"

extern "C" {
typedef struct NimbusPs2GsCollector NimbusPs2GsCollector;
typedef struct NimbusPs2Mem { uint8_t* base; int ram_fd, spr_fd, vumem_fd, io_fd; } NimbusPs2Mem;
int nimbus_ps2_mem_init(NimbusPs2Mem* m);
void nimbus_ps2_mem_destroy(NimbusPs2Mem* m);
void nimbus_ps2_ctx_reset(NimbusPs2Ctx* c, uint8_t* mem_base);
void nimbus_ps2_gs_reset(NimbusPs2GsCollector* g);
uint32_t nimbus_ps2_gif_submit(NimbusPs2GsCollector* g, const NimbusPs2Reg128* qws, uint32_t max_qws, uint8_t path);
void nimbus_ps2_dmac_run_chain(NimbusPs2GsCollector* g, NimbusPs2Ctx* ctx, uint32_t ch, uint32_t tadr, int tte);
uint32_t nimbus_ps2_gs_finish_frame(NimbusPs2GsCollector* g, uint8_t* out_buf, uint32_t out_cap, uint64_t frame_seq);
uint32_t nimbus_gs_raster_frame(uint8_t* vram, const uint8_t* frame_buf, uint32_t frame_bytes);
}
using namespace nimbus::gscore;

static unsigned g_checks = 0, g_fail = 0;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; std::fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)
constexpr size_t kVram = 4u * 1024u * 1024u;

// F1/F2 fixtures on a v1 NGSF frame (in place).
static void apply_fixtures(std::vector<uint8_t>& f) {
  auto* h = reinterpret_cast<NimbusGsFrameHeader*>(f.data()); uint32_t off = sizeof *h;
  for (uint32_t r = 0; r < h->record_count; r++) {
    NimbusGsRecord rec; std::memcpy(&rec, f.data() + off, sizeof rec); uint8_t* p = f.data() + off + sizeof rec;
    if (rec.kind == NGS_STATE) { NimbusGsState s; std::memcpy(&s, p, sizeof s);
      if (!s.scissor_1) s.scissor_1 = 639ull << 16 | 447ull << 48; if (!s.scissor_2) s.scissor_2 = 639ull << 16 | 447ull << 48; std::memcpy(p, &s, sizeof s); }
    if (rec.kind == NGS_TEXTURE) { NimbusGsTexture t; std::memcpy(&t, p, sizeof t); if (psm_is_indexed(t.psm) && t.cld == 0) t.cld = 1; std::memcpy(p, &t, sizeof t); }
    off += rec.bytes;
  }
}
// v1 frame + VRAM keyframe -> v2 frame for gscore (the oracle shares the collector's VRAM; gscore gets a copy through the packet).
static std::vector<uint8_t> with_keyframe(const std::vector<uint8_t>& v1, const uint8_t* vram) {
  NimbusGsFrameHeader h; std::memcpy(&h, v1.data(), sizeof h);
  const uint32_t extra = sizeof(NimbusGsRecord) + sizeof(NimbusGsVramImage), rb = h.record_bytes + extra, ra = (rb + 15u) & ~15u;
  const uint32_t blob_off = sizeof h + ra, total = blob_off + h.blob_bytes + uint32_t(kVram);
  std::vector<uint8_t> o(total, 0);
  NimbusGsRecord r{NGS_VRAM_IMAGE, 0, extra}; NimbusGsVramImage vi{0, uint32_t(kVram), h.blob_bytes, 0};
  std::memcpy(o.data() + sizeof h, &r, sizeof r); std::memcpy(o.data() + sizeof h + sizeof r, &vi, sizeof vi);
  std::memcpy(o.data() + sizeof h + extra, v1.data() + sizeof h, h.record_bytes);
  std::memcpy(o.data() + blob_off, v1.data() + h.blob_offset, h.blob_bytes); std::memcpy(o.data() + blob_off + h.blob_bytes, vram, kVram);
  h.version = NIMBUS_GS_STREAM_VERSION_2; h.record_bytes = rb; h.record_count++; h.blob_offset = blob_off; h.blob_bytes += uint32_t(kVram); h.total_bytes = total;
  std::memcpy(o.data(), &h, sizeof h); return o;
}
static std::vector<uint8_t> finish(NimbusPs2GsCollector* col) {
  std::vector<uint8_t> f(nimbus_ps2_gs_finish_frame(col, nullptr, 0, 1)); nimbus_ps2_gs_finish_frame(col, f.data(), uint32_t(f.size()), 1); return f;
}
// Runs the oracle (on `ref_vram`, the collector's own) and gscore (fresh machine + keyframe of the pre-raster VRAM); compares FRAME_1.
static void compare(const char* name, NimbusPs2GsCollector* col, std::vector<uint8_t> v1, unsigned max_edge_diffs, GsMachine* out_m) {
  apply_fixtures(v1);
  uint8_t* vram = reinterpret_cast<uint8_t*>(col);
  auto v2 = with_keyframe(v1, vram);
  const uint32_t shaded = nimbus_gs_raster_frame(vram, v1.data(), uint32_t(v1.size()));
  GsSoftRaster soft;
  CHECK(out_m->run_frame(reinterpret_cast<const NimbusGsFrameHeader*>(v2.data()), v2.size(), soft));
  unsigned diff = 0, covered = 0;
  for (uint32_t y = 0; y < 448; y++) for (uint32_t x = 0; x < 640; x++) {
    uint32_t a, b; std::memcpy(&a, vram + nimbus_gs_addr_ct32(0, 10, x, y), 4); b = gs_read_pixel(out_m->mem(), PSMCT32, 0, 10, x, y);
    if (a || b) covered++;
    if (a != b) { if (diff < 8) std::fprintf(stderr, "  %s diff (%u,%u) oracle %08X gscore %08X\n", name, x, y, a, b); diff++; }
  }
  std::printf("%s: oracle shaded %u, gscore pixels %llu, FRAME_1 pixels set %u, differing %u (edge bound %u), gscore skipped %llu\n", name, shaded,
              (unsigned long long)out_m->stats().pixels, covered, diff, max_edge_diffs, (unsigned long long)out_m->stats().skipped_total());
  CHECK(diff <= max_edge_diffs);
  CHECK(out_m->stats().skipped_total() == 0);
}

static void raster_case() {   // verbatim packet of specs/tests/gs_raster_test.c
  NimbusPs2GsCollector* col = static_cast<NimbusPs2GsCollector*>(std::calloc(1, 12u * 1024u * 1024u)); nimbus_ps2_gs_reset(col);
  uint8_t* vram = reinterpret_cast<uint8_t*>(col);
  const uint32_t phys = nimbus_gs_csm1_index(10u); const uint32_t clut_color = 0x8000FF80u;
  std::memcpy(vram + nimbus_gs_addr_ct32(0x3000u, 1u, phys & 15u, phys >> 4), &clut_color, 4);
  for (uint32_t y = 16; y < 24; y++) for (uint32_t x = 16; x < 24; x++) { const uint32_t zw = (10u << 24) | 0x100u; std::memcpy(vram + nimbus_gs_addr_ct32(0x1C00u, 10u, x, y), &zw, 4); }
  NimbusPs2Reg128 pkt[32]; std::memset(pkt, 0, sizeof pkt); uint32_t q = 0;
  auto ad = [&](uint64_t v, uint64_t r) { pkt[q].u64[0] = v; pkt[q].u64[1] = r; q++; };
  ad(16ull | (1ull << 15) | (1ull << 60), 0xE);
  ad(10ull << 16, 0x4C); ad(0xE0ull | (1ull << 24), 0x4E); ad(0, 0x18); ad(1, 0x1A); ad((1ull << 16) | (2ull << 17), 0x47);
  ad(3, 0x00); ad(0x80402010ull | (0x3F800000ull << 32), 0x01);
  ad((16ull * 16) | ((16ull * 16) << 16) | (0x500ull << 32), 0x05); ad((28ull * 16) | ((16ull * 16) << 16) | (0x500ull << 32), 0x05); ad((16ull * 16) | ((28ull * 16) << 16) | (0x500ull << 32), 0x05);
  ad(0x1C00ull | (10ull << 14) | (0x1Bull << 20) | (6ull << 26) | (6ull << 30) | (1ull << 34) | (1ull << 35) | (0x3000ull << 37), 0x06);
  ad(0x116, 0x00); ad((16ull * 16) | ((16ull * 16) << 16), 0x03); ad((16ull * 16) | ((16ull * 16) << 16) | (0x600ull << 32), 0x04);
  ad((20ull * 16) | ((20ull * 16) << 16), 0x03); ad((20ull * 16) | ((20ull * 16) << 16) | (0x600ull << 32), 0x04);
  nimbus_ps2_gif_submit(col, pkt, q, 3u);
  GsMachine m; compare("gs_raster_test", col, finish(col), 0, &m);
  // the original test's own expectations, on both renderers
  uint32_t o1, o2; std::memcpy(&o1, vram + nimbus_gs_addr_ct32(0, 10, 17, 17), 4); std::memcpy(&o2, vram + nimbus_gs_addr_ct32(0, 10, 21, 17), 4);
  CHECK(o1 == 0x8000FF80u); CHECK(o2 == 0x80402010u);
  CHECK(gs_read_pixel(m.mem(), PSMCT32, 0, 10, 17, 17) == 0x8000FF80u);
  CHECK(gs_read_pixel(m.mem(), PSMCT32, 0, 10, 21, 17) == 0x80402010u);
  std::free(col);
}

static void dma_case() {   // verbatim DMAC chain of specs/tests/dma_vif_gif_test.c (b3_vu1_prog_15)
  std::string elf = std::getenv("NIMBUS_PS2_B3_ELF") ? std::getenv("NIMBUS_PS2_B3_ELF") : std::string(std::getenv("HOME") ? std::getenv("HOME") : "") + "/Games/PS2/SLUS20998/extracted/SLUS_209.98";
  FILE* ef = std::fopen(elf.c_str(), "rb");
  if (!ef) { std::printf("dma_vif_gif_test: SKIP (no %s; set NIMBUS_PS2_B3_ELF) -- NOT a pass\n", elf.c_str()); return; }
  NimbusPs2Mem mem; if (!nimbus_ps2_mem_init(&mem)) { std::fclose(ef); g_fail++; std::fprintf(stderr, "FAIL fastmem init\n"); return; }
  NimbusPs2Ctx ctx; nimbus_ps2_ctx_reset(&ctx, mem.base);
  NimbusPs2GsCollector* col = static_cast<NimbusPs2GsCollector*>(std::calloc(1, 12u * 1024u * 1024u)); nimbus_ps2_gs_reset(col);
  std::fseek(ef, 0x80, SEEK_SET); const bool rd = std::fread(nimbus_ps2_host(&ctx, 0x00100000u), 1, 0x00370200u, ef) == 0x00370200u; std::fclose(ef); CHECK(rd);
  NimbusPs2Reg128* chain = reinterpret_cast<NimbusPs2Reg128*>(nimbus_ps2_host(&ctx, 0x00600000u)); uint32_t q = 0;
  chain[q].u64[0] = 6ull | (1ull << 28); chain[q].u64[1] = uint64_t(0x50000006u) << 32; q++;
  chain[q].u64[0] = 5ull | (1ull << 15) | (1ull << 60); chain[q].u64[1] = 0xE; q++;
  chain[q].u64[0] = 10ull << 16; chain[q].u64[1] = 0x4C; q++;
  chain[q].u64[0] = 0xE0ull | (1ull << 24); chain[q].u64[1] = 0x4E; q++;
  chain[q].u64[0] = 27648ull | (29184ull << 32); chain[q].u64[1] = 0x18; q++;
  chain[q].u64[0] = 1; chain[q].u64[1] = 0x1A; q++;
  chain[q].u64[0] = (0x100ull << 32) | (1ull << 48); chain[q].u64[1] = 0x50; q++;
  chain[q].u64[0] = 2ull | (1ull << 28); chain[q].u64[1] = uint64_t(0x50000002u) << 32; q++;
  chain[q].u64[0] = 1ull | (1ull << 15) | (1ull << 60); chain[q].u64[1] = 0xE; q++;
  chain[q].u64[0] = 4ull | (1ull << 32); chain[q].u64[1] = 0x52; q++;
  chain[q].u64[0] = 2ull | (1ull << 28); chain[q].u64[1] = uint64_t(0x50000002u) << 32; q++;
  chain[q].u64[0] = 1ull | (1ull << 15) | (2ull << 58); chain[q].u64[1] = 0; q++;
  chain[q].u32[0] = 0x80112233u; chain[q].u32[1] = 0x80445566u; chain[q].u32[2] = 0x80778899u; chain[q].u32[3] = 0x80AABBCCu; q++;
  chain[q].u64[0] = 58ull | (3ull << 28) | (uint64_t(0x0031EAE0u) << 32); chain[q].u64[1] = uint64_t(0x4A730000u) << 32; q++;
  const uint32_t tag3 = q++; uint32_t* vif = reinterpret_cast<uint32_t*>(&chain[q]); uint32_t w = 0;
  vif[w++] = 0x01000101u; vif[w++] = 0x03000000u; vif[w++] = 0x02000000u;
  vif[w++] = (0x6Cu << 24) | (60u << 16);
  float* u = reinterpret_cast<float*>(&vif[w]); std::memset(u, 0, 60u * 16u);
  for (int b : {0, 8, 12, 16, 20, 24}) for (int r = 0; r < 4; r++) u[(b + r) * 4 + r] = 1.0f;
  u[0] = 1.0f; u[5] = 1.0f; u[12] = 2048.0f; u[13] = 2048.0f; u[14] = 1000.0f; u[15] = 1.0f;
  u[48] = 0.0f; u[53] = 0.0f; u[58] = 0.0f; u[60] = 0.0f; u[61] = 0.0f; u[62] = 0.0f; u[63] = 1.0f;
  uint64_t* gt = reinterpret_cast<uint64_t*>(&u[48 * 4]); gt[0] = 3ull | (1ull << 15) | (1ull << 46) | (3ull << 47) | (2ull << 60); gt[1] = 0x41;
  u[51 * 4 + 0] = 128.0f; u[51 * 4 + 1] = 64.0f; u[51 * 4 + 2] = 32.0f; u[51 * 4 + 3] = 128.0f;
  w += 240u;
  vif[w++] = 0x14000000u;
  vif[w++] = (0x6Cu << 24) | (5u << 16);
  vif[w++] = 0; vif[w++] = 3; vif[w++] = 0; vif[w++] = 0;
  const float vtx[16] = {0, 0, 0, 1, 32, 0, 0, 1, 0, 32, 0, 1, 0, 0, 0, 1}; std::memcpy(&vif[w], vtx, sizeof vtx); w += 16;
  vif[w++] = 0x17000000u; while (w & 3u) vif[w++] = 0u;
  chain[tag3].u64[0] = uint64_t(w >> 2) | (7ull << 28); chain[tag3].u64[1] = 0;
  nimbus_ps2_dmac_run_chain(col, &ctx, 1u, 0x00600000u, 1);
  auto v1 = finish(col);
  const auto* fh = reinterpret_cast<const NimbusGsFrameHeader*>(v1.data());
  const auto* ov = reinterpret_cast<const NimbusGsVertex*>(v1.data() + fh->blob_offset);
  CHECK(fh->record_count >= 3 && fh->blob_bytes == 3 * sizeof(NimbusGsVertex));   // the original test's expectations
  CHECK(std::fabs(ov[0].x - 320.0f) < 0.01f && std::fabs(ov[0].y - 224.0f) < 0.01f && std::fabs(ov[1].x - 352.0f) < 0.01f && std::fabs(ov[2].y - 256.0f) < 0.01f && ov[0].rgba == 0x80204080u);
  GsMachine m; compare("dma_vif_gif_test", col, v1, 0, &m);
  CHECK(gs_read_pixel(m.mem(), PSMCT32, 0, 10, 325, 230) == 0x80204080u);   // interior of the VU1 triangle
  // the uploaded 4x1 PSMCT32 strip at block 0x100 reached gscore's memory through the keyframe
  CHECK(gs_read_pixel(m.mem(), PSMCT32, 0x100, 1, 0, 0) == 0x80112233u && gs_read_pixel(m.mem(), PSMCT32, 0x100, 1, 3, 0) == 0x80AABBCCu);
  std::free(col); nimbus_ps2_mem_destroy(&mem);
}

int main() {
  raster_case();
  dma_case();
  std::printf("gscore_ref_tests: %u checks, %u failures\n", g_checks, g_fail);
  return g_fail ? 1 : 0;
}
