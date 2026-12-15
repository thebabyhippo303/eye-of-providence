// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// gscore CPU tests: swizzle tables (bijective pages, cross-check with the specs v1 helpers), host->local transfers in every PSM,
// CLUT buffer (CSM1 T8 swap, T4 CSA, CLD conditions), and soft-raster checks on hand-built NGSF frames.
#include <cassert>
#include <cstdio>
#include <cstring>
#include <set>
#include <vector>
#include "gscore/gs_core.hpp"
#include "nimbus_gs_swizzle.h"
#define XXH_INLINE_ALL
#include "xxhash.h"   // specs v1 helpers (gscore/include/gscore has none of these names: this is the specs copy when on the path)
using namespace nimbus::gscore;

static unsigned g_checks = 0, g_fail = 0;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; if (g_fail < 20) std::fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

struct FrameBuilder {
  std::vector<uint8_t> rec, blob; uint32_t count = 0;
  template <class T> void add(uint16_t kind, const T& p) {
    NimbusGsRecord r{kind, 0, uint32_t(sizeof(NimbusGsRecord) + sizeof(T))};
    rec.insert(rec.end(), reinterpret_cast<uint8_t*>(&r), reinterpret_cast<uint8_t*>(&r) + sizeof r);
    rec.insert(rec.end(), reinterpret_cast<const uint8_t*>(&p), reinterpret_cast<const uint8_t*>(&p) + sizeof(T)); count++;
  }
  uint32_t add_blob(const void* p, size_t n) { const uint32_t o = uint32_t(blob.size()); blob.insert(blob.end(), static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n); while (blob.size() & 15) blob.push_back(0); return o; }
  std::vector<uint8_t> finish() {
    NimbusGsFrameHeader h{}; h.magic = NIMBUS_GS_FRAME_MAGIC; h.version = NIMBUS_GS_STREAM_VERSION_2; h.header_bytes = sizeof h;
    const uint32_t ra = uint32_t((rec.size() + 15) & ~size_t(15));
    h.record_bytes = uint32_t(rec.size()); h.record_count = count; h.blob_offset = uint32_t(sizeof h) + ra; h.blob_bytes = uint32_t(blob.size()); h.total_bytes = h.blob_offset + h.blob_bytes;
    std::vector<uint8_t> o(h.total_bytes, 0); std::memcpy(o.data(), &h, sizeof h); std::memcpy(o.data() + sizeof h, rec.data(), rec.size()); std::memcpy(o.data() + h.blob_offset, blob.data(), blob.size());
    return o;
  }
};

static void test_swizzle() {
  const Storage all[] = {Storage::CT32, Storage::Z32, Storage::CT16, Storage::CT16S, Storage::Z16, Storage::Z16S, Storage::T8, Storage::T4};
  for (Storage s : all) {   // every pixel of one page maps to a distinct unit inside the page
    std::set<uint32_t> seen; const unsigned pw = page_w(s), ph = page_h(s), unit = bits_of(s) / 8;
    for (unsigned y = 0; y < ph; y++) for (unsigned x = 0; x < pw; x++) {
      const uint32_t a = gs_address(s, 0, 2, x, y);
      CHECK(seen.insert(a).second);
      CHECK(s == Storage::T4 ? a < kPageBytes * 2 : a < kPageBytes);
      if (unit) CHECK(a % unit == 0);
    }
    CHECK(seen.size() == size_t(pw) * ph);
  }
  // cross-check with the specs v1 helpers (CT32, CT16, T8, T4) over several buffers
  for (uint32_t bp : {0u, 32u, 0x1C00u, 0x2220u}) for (uint32_t bw : {1u, 2u, 4u, 10u}) for (uint32_t y = 0; y < 130; y += 3) for (uint32_t x = 0; x < 300; x += 7) {
    CHECK(gs_address(Storage::CT32, bp, bw, x, y) == nimbus_gs_addr_ct32(bp, bw, x, y));
    CHECK(gs_address(Storage::CT16, bp, bw, x, y) == nimbus_gs_addr_ct16(bp, bw, x, y));
    if (bw >= 2) {
      CHECK(gs_address(Storage::T8, bp, bw, x, y) == nimbus_gs_addr_psmt8(bp, bw, x, y));
      CHECK(gs_address(Storage::T4, bp, bw, x, y) == nimbus_gs_nibble_addr_psmt4(bp, bw, x, y));
    }
  }
  // a CT32 block is 8x8 contiguous 256 bytes; Z32 block 0 of page 0 is at pixel (32,16)
  CHECK(gs_address(Storage::Z32, 0, 1, 32, 16) == 0);
  CHECK(gs_address(Storage::CT32, 0, 1, 0, 0) == 0 && gs_address(Storage::CT32, 0, 1, 8, 0) == 256);
  for (uint32_t i = 0; i < 256; i++) CHECK(csm1_index(csm1_index(i)) == i);
  CHECK(csm1_index(8) == 16 && csm1_index(16) == 8 && csm1_index(40) == 48 && csm1_index(7) == 7);
}

static NimbusGsTransfer xfer(uint32_t dbp, uint32_t dbw, uint32_t psm, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t off, uint32_t bytes) {
  NimbusGsTransfer t{}; t.bitbltbuf = (uint64_t(dbp) << 32) | (uint64_t(dbw) << 48) | (uint64_t(psm) << 56);
  t.trxpos = (uint64_t(x) << 32) | (uint64_t(y) << 48); t.trxreg = w | (uint64_t(h) << 32); t.trxdir = 0; t.data_blob_off = off; t.data_bytes = bytes; return t;
}

struct Null final : GsExecutor { void on_draw(GsMachine&, const DrawCtx&) override {} };

static void test_transfers() {
  struct Case { uint32_t psm, bits; };
  for (Case c : {Case{PSMCT32, 32}, Case{PSMCT24, 24}, Case{PSMCT16, 16}, Case{PSMCT16S, 16}, Case{PSMT8, 8}, Case{PSMT4, 4}, Case{PSMT8H, 8}, Case{PSMT4HL, 4}, Case{PSMT4HH, 4}, Case{PSMZ32, 32}, Case{PSMZ24, 24}, Case{PSMZ16, 16}}) {
    const uint32_t w = 40, h = 24, bytes = (w * h * c.bits / 8 + 15) & ~15u;
    std::vector<uint8_t> data(bytes); for (uint32_t i = 0; i < bytes; i++) data[i] = uint8_t(i * 37 + 11);
    FrameBuilder fb; const uint32_t o = fb.add_blob(data.data(), data.size());
    // split in two chunks (CONTINUE) to exercise the cursor and a 24-bit pixel straddling the chunk boundary
    const uint32_t half = (bytes / 2 + 15) & ~15u;
    NimbusGsTransfer t1 = xfer(0x400, 2, c.psm, 5, 3, w, h, o, half), t2 = xfer(0x400, 2, c.psm, 5, 3, w, h, o + half, bytes - half); t2.flags = NGS_TRANSFER_CONTINUE;
    fb.add(NGS_TRANSFER, t1); fb.add(NGS_TRANSFER, t2);
    auto f = fb.finish(); GsMachine m; Null n;
    CHECK(m.run_frame(reinterpret_cast<const NimbusGsFrameHeader*>(f.data()), f.size(), n));
    bool ok = true;
    for (uint32_t i = 0; i < w * h; i++) {
      const uint32_t x = 5 + i % w, y = 3 + i / w; uint32_t want = 0;
      if (c.bits == 4) want = (data[i / 2] >> ((i & 1) * 4)) & 15u;
      else for (uint32_t k = 0; k < c.bits / 8; k++) want |= uint32_t(data[i * (c.bits / 8) + k]) << (8 * k);
      if (gs_read_pixel(m.mem(), c.psm, 0x400, 2, x, y) != want) ok = false;
    }
    CHECK(ok);
    if (!ok) std::fprintf(stderr, "  transfer psm 0x%02x\n", c.psm);
  }
  // PSMCT24 keeps the upper byte; PSMT8H writes only it
  GsMachine m; gs_write_pixel(m.mem(), PSMCT32, 0, 1, 3, 3, 0x11223344u); gs_write_pixel(m.mem(), PSMCT24, 0, 1, 3, 3, 0xAABBCCu); CHECK(gs_read_pixel(m.mem(), PSMCT32, 0, 1, 3, 3) == 0x11AABBCCu);
  gs_write_pixel(m.mem(), PSMT8H, 0, 1, 3, 3, 0x5A); CHECK(gs_read_pixel(m.mem(), PSMCT32, 0, 1, 3, 3) == 0x5AAABBCCu);
  gs_write_pixel(m.mem(), PSMT4HL, 0, 1, 3, 3, 0x3); CHECK(gs_read_pixel(m.mem(), PSMCT32, 0, 1, 3, 3) == 0x53AABBCCu);
}

static void test_clut_and_raster() {
  // 16x16 CSM1 CT32 CLUT at block 0x3000 where stored position j holds colour j; logical index i reads stored csm1(i).
  FrameBuilder fb;
  std::vector<uint32_t> clut(256); for (uint32_t j = 0; j < 256; j++) clut[j] = 0x80000000u | j | (j << 8);
  const uint32_t co = fb.add_blob(clut.data(), 1024);
  fb.add(NGS_TRANSFER, xfer(0x3000, 1, PSMCT32, 0, 0, 16, 16, co, 1024));
  // 64x64 T8 texture at block 0x2000, TBW 2: texel (x,y) = index x + 4*y (wraps)
  std::vector<uint8_t> tex(64 * 64); for (uint32_t i = 0; i < tex.size(); i++) tex[i] = uint8_t((i % 64) + 4 * (i / 64));
  const uint32_t to = fb.add_blob(tex.data(), tex.size());
  fb.add(NGS_TRANSFER, xfer(0x2000, 2, PSMT8, 0, 0, 64, 64, to, uint32_t(tex.size())));
  NimbusGsState st{}; st.id = 1; st.frame_1 = 10ull << 16; st.scissor_1 = 639ull << 16 | 447ull << 48; st.test_1 = 0; st.colclamp = 1; st.texa_lo = 0x80; st.texa_hi = 0x80;
  fb.add(NGS_STATE, st);
  NimbusGsTarget tg{}; tg.id = 1; tg.fbp_block = 0; tg.fbw = 640; tg.fb_psm = PSMCT32; tg.zbp_block = 0x1C00; tg.z_psm = PSMZ24; tg.zmsk = 1;
  fb.add(NGS_TARGET, tg);
  NimbusGsTexture tx{}; tx.id = 1; tx.tbp0_block = 0x2000; tx.tbw = 2; tx.psm = PSMT8; tx.w = 64; tx.h = 64; tx.tcc = 1; tx.tfx = 1; tx.cbp_block = 0x3000; tx.cpsm = 0; tx.csm = 0; tx.cld = 1;
  fb.add(NGS_TEXTURE, tx);
  NimbusGsVertex v[2]{}; v[0].x = 100; v[0].y = 50; v[0].s = 0; v[0].t = 0; v[0].q = 1; v[0].rgba = 0x80808080u;
  v[1] = v[0]; v[1].x = 164; v[1].y = 114; v[1].s = 64; v[1].t = 64;
  NimbusGsDraw d{}; d.state_id = 1; d.target_id = 1; d.texture_id = 1; d.prim_type = 6; d.flags = 2 | 32; d.vertex_count = 2; d.vtx_blob_off = fb.add_blob(v, sizeof v); d.vtx_bytes = sizeof v;
  fb.add(NGS_DRAW, d);
  // a flat triangle, top-left rule: (300,100) (340,100) (300,140) covers x 300..339 on row 100, not x 340
  NimbusGsVertex t3[3]{}; for (auto& q : t3) { q.q = 1; q.rgba = 0x80112233u; }
  t3[0].x = 300; t3[0].y = 100; t3[1].x = 340; t3[1].y = 100; t3[2].x = 300; t3[2].y = 140;
  NimbusGsDraw d2{}; d2.state_id = 1; d2.target_id = 1; d2.texture_id = NIMBUS_GS_NONE; d2.prim_type = 3; d2.vertex_count = 3; d2.vtx_blob_off = fb.add_blob(t3, sizeof t3); d2.vtx_bytes = sizeof t3;
  fb.add(NGS_DRAW, d2);
  auto f = fb.finish(); GsMachine m; GsSoftRaster soft;
  CHECK(m.run_frame(reinterpret_cast<const NimbusGsFrameHeader*>(f.data()), f.size(), soft));
  CHECK(m.stats().clut_loads == 1 && m.stats().skipped_total() == 0);
  for (uint32_t y = 0; y < 64; y += 5) for (uint32_t x = 0; x < 64; x += 3) {
    const uint32_t idx = uint8_t(x + 4 * y), stored = csm1_index(idx);
    CHECK(gs_read_pixel(m.mem(), PSMCT32, 0, 10, 100 + x, 50 + y) == (0x80000000u | stored | (stored << 8)));
  }
  CHECK(gs_read_pixel(m.mem(), PSMCT32, 0, 10, 164, 60) == 0);   // sprite right edge exclusive
  CHECK(gs_read_pixel(m.mem(), PSMCT32, 0, 10, 300, 100) == 0x80112233u);
  CHECK(gs_read_pixel(m.mem(), PSMCT32, 0, 10, 339, 100) == 0x80112233u);
  CHECK(gs_read_pixel(m.mem(), PSMCT32, 0, 10, 340, 100) == 0);
  CHECK(gs_read_pixel(m.mem(), PSMCT32, 0, 10, 300, 139) == 0x80112233u);
  CHECK(gs_read_pixel(m.mem(), PSMCT32, 0, 10, 300, 140) == 0);
  // invalid frames are refused and counted
  std::vector<uint8_t> bad = f; reinterpret_cast<NimbusGsFrameHeader*>(bad.data())->total_bytes += 64;
  CHECK(!m.run_frame(reinterpret_cast<const NimbusGsFrameHeader*>(bad.data()), bad.size(), soft));
  CHECK(m.stats().invalid_frames == 1);
}

static void test_keys() {   // TEX-LOG "KEY SPEC FOR THE GS LANE": payload = IMAGE bytes (first ceil(RRW*RRH*bits/8)), CLUT logical order
  FrameBuilder fb;
  // CT32 100x35 crop inside a 128x64 TEX0 (non-pow2 upload: VRAM read-back could not match; upload-time hash must)
  std::vector<uint8_t> ct(100 * 35 * 4 + 16); for (size_t i = 0; i < ct.size(); i++) ct[i] = uint8_t(i * 13 + 7);
  const uint32_t o1 = fb.add_blob(ct.data(), ct.size()); fb.add(NGS_TRANSFER, xfer(0x800, 2, PSMCT32, 0, 0, 100, 35, o1, uint32_t(ct.size())));
  // T4 32x32 + 16-entry CT32 CLUT (8x2), TEX0 CSA 0
  std::vector<uint8_t> t4(32 * 32 / 2); for (size_t i = 0; i < t4.size(); i++) t4[i] = uint8_t(i * 5);
  const uint32_t o2 = fb.add_blob(t4.data(), t4.size()); fb.add(NGS_TRANSFER, xfer(0xA00, 2, PSMT4, 0, 0, 32, 32, o2, uint32_t(t4.size())));
  uint32_t c16[16]; for (uint32_t i = 0; i < 16; i++) c16[i] = 0x80000000u | (i * 0x0F0E0D);
  const uint32_t o3 = fb.add_blob(c16, sizeof c16); fb.add(NGS_TRANSFER, xfer(0xB00, 1, PSMCT32, 0, 0, 8, 2, o3, sizeof c16));
  NimbusGsTexture a{}; a.id = 1; a.tbp0_block = 0x800; a.tbw = 2; a.psm = PSMCT32; a.w = 128; a.h = 64;
  NimbusGsTexture b{}; b.id = 2; b.tbp0_block = 0xA00; b.tbw = 2; b.psm = PSMT4; b.w = 32; b.h = 32; b.cbp_block = 0xB00; b.cld = 1;
  fb.add(NGS_TEXTURE, a); fb.add(NGS_TEXTURE, b);
  auto f = fb.finish(); GsMachine m; Null n;
  CHECK(m.run_frame(reinterpret_cast<const NimbusGsFrameHeader*>(f.data()), f.size(), n));
  char k[128], want[128]; const Texa ta{0x80, 0, 0x80};
  std::snprintf(want, sizeof want, "tex1_128x64_%016llx_0", (unsigned long long)XXH64(ct.data(), 100 * 35 * 4, 0));
  CHECK(m.texture_key(a, ta, k, sizeof k) && !std::strcmp(k, want));
  std::snprintf(want, sizeof want, "tex1_32x32_%016llx_%016llx_20", (unsigned long long)XXH64(t4.data(), t4.size(), 0), (unsigned long long)XXH64(c16, sizeof c16, 0));
  CHECK(m.texture_key(b, ta, k, sizeof k) && !std::strcmp(k, want));
  // a later write over the texture's pages makes the key stale (counted, no key)
  std::printf("  key example: %s\n", k);
  CHECK(m.stats().uploads_hashed == 3 && m.stats().keys_made == 2);
}

// GS run 4: gs_read_row == gs_read_pixel for every PSM (random memory, buffers incl. wrap at the end of local memory)
static void test_read_row() {
  std::vector<uint8_t> m(kVramBytes); uint32_t r = 12345u; for (auto& b : m) { r = r * 1664525u + 1013904223u; b = uint8_t(r >> 24); }
  const uint32_t psms[] = {PSMCT32, PSMCT24, PSMCT16, PSMCT16S, PSMZ32, PSMZ24, PSMZ16, PSMZ16S, PSMT8, PSMT4, PSMT8H, PSMT4HL, PSMT4HH};
  std::vector<uint32_t> row(2048);
  for (uint32_t psm : psms) for (uint32_t bp : {0u, 96u, 16000u}) for (uint32_t bw : {1u, 2u, 8u, 10u})
    for (uint32_t y = 0; y < 300; y += 7) {
      const uint32_t w = std::min(2048u, bw * 64u + 37u);
      gs_read_row(m.data(), psm, bp, bw, y, w, row.data());
      bool ok = true; for (uint32_t x = 0; x < w; x++) ok = ok && row[x] == gs_read_pixel(m.data(), psm, bp, bw, x, y);
      CHECK(ok);
    }
}
int main() {
  test_read_row();
  test_keys();
  test_swizzle();
  test_transfers();
  test_clut_and_raster();
  std::printf("gscore_cpu_tests: %u checks, %u failures\n", g_checks, g_fail);
  return g_fail ? 1 : 0;
}
