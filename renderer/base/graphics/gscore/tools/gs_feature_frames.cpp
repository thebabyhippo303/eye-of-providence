// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// gs_feature_frames: writes a synthetic NGSF v2 stream that exercises every GS feature the HW path implements, for the oracle
// (gscore_hw_oracle: HW vs soft per frame + local memory). Records are written directly (v2 transfers with bytes, TEX0 CLD timing,
// several targets, DISPLAY2), so memory coherence between the CPU mirror, the GPU copy and the targets is exercised for real:
//   textures uploaded once and reused by later frames, re-uploaded mid-stream; alpha test with every AFAIL mode; DATE/DATM; ZTST
//   GEQUAL/GREATER/ALWAYS, ZMSK; blends incl. As > 0x80, FIX, Ad, subtract, COLCLAMP 0, PABE, FBA; partial and channel FBMSK; CT16 and
//   CT24 targets; TEXA (TA0/TA1/AEM) on CT16/CT24 textures; CLAMP / REGION_CLAMP / REGION_REPEAT; bilinear; STQ perspective; fog;
//   points + lines; a CLUT rendered by the GPU then loaded (CLD) for a T8 texture; PSMT8H over a Z24 page (ID bytes written through a
//   CT32 FRAME with FBMSK); a local->local copy out of the rendered frame; a host->local IMAGE partly over the rendered frame; feedback
//   (a sprite sampling the target it draws into); a PSMZ16 depth buffer with a CT16 colour target.
// usage: gs_feature_frames OUT.ngsf [frames=30]
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "gscore/raster_frame.h"

namespace {
struct Ngsf {
  std::vector<uint8_t> rec, blob; uint32_t count = 0;
  template <class T> void add(uint16_t kind, const T& p) {
    NimbusGsRecord r{kind, 0, uint32_t(sizeof r + sizeof p)}; const size_t o = rec.size(); rec.resize(o + r.bytes);
    std::memcpy(rec.data() + o, &r, sizeof r); std::memcpy(rec.data() + o + sizeof r, &p, sizeof p); count++;
  }
  uint32_t data(const void* d, size_t n) { const uint32_t o = uint32_t(blob.size()); blob.resize((o + n + 15) & ~size_t(15), 0); std::memcpy(blob.data() + o, d, n); return o; }
  void write(FILE* f, uint64_t seq) {
    NimbusGsFrameHeader h{}; h.magic = NIMBUS_GS_FRAME_MAGIC; h.version = 2; h.header_bytes = sizeof h;
    const uint32_t rb = uint32_t((rec.size() + 15) & ~size_t(15)); rec.resize(rb, 0);
    h.record_bytes = rb; h.blob_offset = sizeof h + rb; h.blob_bytes = uint32_t(blob.size()); h.total_bytes = h.blob_offset + h.blob_bytes; h.record_count = count;
    h.field = seq; h.frame_seq = seq; h.display_target = NIMBUS_GS_NONE;
    std::fwrite(&h, sizeof h, 1, f); std::fwrite(rec.data(), 1, rec.size(), f); std::fwrite(blob.data(), 1, blob.size(), f);
  }
};

uint32_t g_id = 1;
Ngsf* F = nullptr;
// registers
uint64_t TEST(int ate, int atst, int aref, int afail, int date, int datm, int zte, int ztst) {
  return uint64_t(ate) | uint64_t(atst) << 1 | uint64_t(aref) << 4 | uint64_t(afail) << 12 | uint64_t(date) << 14 | uint64_t(datm) << 15 | uint64_t(zte) << 16 | uint64_t(ztst) << 17;
}
uint64_t ALPHA(int a, int b, int c, int d, int fix) { return uint64_t(a) | uint64_t(b) << 2 | uint64_t(c) << 4 | uint64_t(d) << 6 | uint64_t(fix) << 32; }
uint64_t SCISSOR(int x0, int x1, int y0, int y1) { return uint64_t(x0) | uint64_t(x1) << 16 | uint64_t(y0) << 32 | uint64_t(y1) << 48; }
uint64_t CLAMP(int wms, int wmt, int minu, int maxu, int minv, int maxv) { return uint64_t(wms) | uint64_t(wmt) << 2 | uint64_t(minu) << 4 | uint64_t(maxu) << 14 | uint64_t(minv) << 24 | uint64_t(maxv) << 34; }

struct St {
  uint64_t test = TEST(0, 1, 0, 0, 0, 0, 1, 1), alpha = ALPHA(0, 1, 0, 1, 0), scissor = SCISSOR(0, 639, 0, 447), clamp = CLAMP(1, 1, 0, 0, 0, 0), tex1 = 0;
  uint32_t texa_lo = 0x80, texa_hi = 0x80, fba = 0, pabe = 0, colclamp = 1; uint64_t fogcol = 0;
  // target
  uint32_t fbp = 0, fbw = 640, fpsm = 0, fbmsk = 0, zbp = 150 * 32, zpsm = 0x31, zmsk = 0;
};
St S;
struct Tx { uint32_t tbp, tbw, psm, w, h, tcc = 1, tfx = 0, cpsm = 0, cbp = 0, csa = 0, cld = 0; };

struct PV { float x, y, z, s, t, q; uint32_t rgba; uint16_t fog; };
static NimbusGsVertex tri_v(const PV& p, const PV& kick, float zmax) { NimbusGsVertex o{}; o.pos[0] = p.x; o.pos[1] = p.y; o.pos[2] = std::min(std::floor(std::max(0.0f, p.z)), zmax) / (zmax >= 4294967295.0f ? 4294967296.0f : 16777216.0f); o.pos[3] = 0;
  o.stqf[0] = p.s; o.stqf[1] = p.t; o.stqf[2] = p.q; o.stqf[3] = float(p.fog); o.col = p.rgba; o.fcol = kick.rgba; o.sp2[3] = p.z; return o; }
static void quad6(std::vector<NimbusGsVertex>& out, float x0, float y0, float x1, float y1, const NimbusGsVertex& proto) {
  const float xs[6] = {x0, x1, x0, x1, x1, x0}, ys[6] = {y0, y0, y1, y0, y1, y1};
  for (int i = 0; i < 6; i++) { NimbusGsVertex o = proto; o.pos[0] = xs[i]; o.pos[1] = ys[i]; out.push_back(o); } }
/* assemble GS primitives (prim 0..6 over plain vertices) into v3 vertices; returns the assembled prim type (3, 6 or 0) */
static int assemble(int prim, const std::vector<PV>& v, std::vector<NimbusGsVertex>& out, float zmax = 16777215.0f) {
  const uint32_t n = uint32_t(v.size());
  auto tri = [&](const PV& a, const PV& b, const PV& c) { out.push_back(tri_v(a, c, zmax)); out.push_back(tri_v(b, c, zmax)); out.push_back(tri_v(c, c, zmax)); };
  auto px = [&](int32_t x, int32_t y, const PV& p, uint32_t col) { NimbusGsVertex o{}; o.pos[2] = std::min(std::floor(std::max(0.0f, p.z)), zmax) / 16777216.0f; o.pos[3] = 2; o.fcol = col; o.col = col;
    o.sp1[0] = p.s; o.sp1[1] = p.t; o.sp2[0] = p.q; o.sp2[2] = float(p.fog); o.sp2[3] = p.z; o.stqf[0] = p.s; o.stqf[1] = p.t; o.stqf[2] = p.q; o.stqf[3] = float(p.fog);
    quad6(out, float(x) - 0.5f, float(y) - 0.5f, float(x) + 0.5f, float(y) + 0.5f, o); };
  auto line = [&](const PV& a, const PV& b) { const double dx = double(b.x) - a.x, dy = double(b.y) - a.y; const int nn = std::max(1, int(std::max(std::fabs(dx), std::fabs(dy))));
    for (int i = 0; i < nn; i++) { const double f = double(i) / nn; PV p = b; p.z = float(a.z + (b.z - a.z) * f); px(int32_t(std::floor(a.x + dx * f + 0.5)), int32_t(std::floor(a.y + dy * f + 0.5)), p, b.rgba); } };
  switch (prim) {
    case 0: for (uint32_t i = 0; i < n; i++) px(int32_t(std::floor(v[i].x + 0.5f)), int32_t(std::floor(v[i].y + 0.5f)), v[i], v[i].rgba); return 0;
    case 1: for (uint32_t i = 1; i < n; i += 2) line(v[i - 1], v[i]); return 0;
    case 2: for (uint32_t i = 1; i < n; i++) line(v[i - 1], v[i]); return 0;
    case 3: for (uint32_t i = 2; i < n; i += 3) tri(v[i - 2], v[i - 1], v[i]); return 3;
    case 4: for (uint32_t i = 2; i < n; i++) tri(v[i - 2], v[i - 1], v[i]); return 3;
    case 5: for (uint32_t i = 2; i < n; i++) tri(v[0], v[i - 1], v[i]); return 3;
    default: for (uint32_t i = 1; i < n; i += 2) { const PV& a = v[i - 1]; const PV& b = v[i];
      const int64_t x0 = int64_t(std::llround(double(a.x) * 16)), x1 = int64_t(std::llround(double(b.x) * 16)), y0 = int64_t(std::llround(double(a.y) * 16)), y1 = int64_t(std::llround(double(b.y) * 16));
      const int64_t lx = std::min(x0, x1), hx = std::max(x0, x1), ly = std::min(y0, y1), hy = std::max(y0, y1); if (lx == hx || ly == hy) continue;
      NimbusGsVertex o{}; o.pos[2] = std::min(std::floor(std::max(0.0f, b.z)), zmax) / 16777216.0f; o.pos[3] = 1; o.fcol = b.rgba; o.col = b.rgba;
      o.sp0[0] = float(x0); o.sp0[1] = float(y0); o.sp0[2] = float(x1); o.sp0[3] = float(y1); o.sp1[0] = a.s; o.sp1[1] = a.t; o.sp1[2] = b.s; o.sp1[3] = b.t;
      o.sp2[0] = a.q; o.sp2[1] = b.q; o.sp2[2] = float(b.fog); o.sp2[3] = b.z; o.stqf[0] = b.s; o.stqf[1] = b.t; o.stqf[2] = b.q; o.stqf[3] = float(b.fog);
      quad6(out, float(lx) / 16.0f, float(ly) / 16.0f, float(hx) / 16.0f, float(hy) / 16.0f, o); } return 6;
  }
}
void draw(int prim, uint32_t flags, const std::vector<PV>& pv, const Tx* t = nullptr) {
  std::vector<NimbusGsVertex> v; const int aprim = assemble(prim, pv, v);
  NimbusGsState s{}; s.id = g_id++; s.test_1 = S.test; s.alpha_1 = S.alpha; s.scissor_1 = S.scissor; s.clamp_1 = S.clamp; s.tex1_1 = S.tex1;
  s.texa_lo = S.texa_lo; s.texa_hi = S.texa_hi; s.fba_1 = S.fba; s.pabe = S.pabe; s.colclamp = S.colclamp; s.fogcol = S.fogcol;
  s.dispfb1 = 0 | (10ull << 9); F->add(NGS_STATE, s);
  NimbusGsTarget tg{}; tg.id = g_id++; tg.fbp_block = S.fbp; tg.fbw = S.fbw; tg.fb_psm = S.fpsm; tg.fbmsk = S.fbmsk; tg.zbp_block = S.zbp; tg.z_psm = S.zpsm; tg.zmsk = S.zmsk;
  F->add(NGS_TARGET, tg);
  uint32_t tid = NIMBUS_GS_NONE;
  if (t) {
    NimbusGsTexture x{}; x.id = tid = g_id++; x.tbp0_block = t->tbp; x.tbw = t->tbw; x.psm = t->psm; x.w = uint16_t(t->w); x.h = uint16_t(t->h);
    x.tcc = uint8_t(t->tcc); x.tfx = uint8_t(t->tfx); x.cpsm = uint8_t(t->cpsm); x.cbp_block = t->cbp; x.csa = uint16_t(t->csa); x.cld = uint16_t(t->cld); x.rt_id = NIMBUS_GS_NONE;
    F->add(NGS_TEXTURE, x);
  }
  NimbusGsDraw d{}; d.state_id = s.id; d.target_id = tg.id; d.texture_id = tid; d.prim_type = uint8_t(aprim); d.path = 3; d.flags = uint8_t(flags | (t ? 2u : 0u));
  d.vertex_count = uint32_t(v.size()); d.vtx_bytes = uint32_t(v.size() * sizeof(NimbusGsVertex)); d.vtx_blob_off = F->data(v.data(), d.vtx_bytes);
  F->add(NGS_DRAW, d);
}
PV V(float x, float y, float z, uint32_t rgba, float s = 0, float t = 0, float q = 1, uint16_t fog = 0) {
  PV v{}; v.x = x; v.y = y; v.z = z; v.rgba = rgba; v.s = s; v.t = t; v.q = q; v.fog = fog; return v;
}
uint32_t RGBA(int r, int g, int b, int a) { return uint32_t(r) | uint32_t(g) << 8 | uint32_t(b) << 16 | uint32_t(a) << 24; }
void sprite(float x0, float y0, float x1, float y1, uint32_t c, float z = 0, const Tx* t = nullptr, float u0 = 0, float v0 = 0, float u1 = 0, float v1 = 0, uint32_t extra = 0) {
  draw(6, (t ? 32u : 0u) | extra, {V(x0, y0, z, c, u0, v0), V(x1, y1, z, c, u1, v1)}, t);
}
void upload(uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t x, uint32_t y, uint32_t w, uint32_t h, const void* data, size_t bytes) {
  NimbusGsTransfer t{}; t.bitbltbuf = (uint64_t(dbp) << 32) | (uint64_t(dbw) << 48) | (uint64_t(dpsm) << 56);
  t.trxpos = (uint64_t(x) << 32) | (uint64_t(y) << 48); t.trxreg = uint64_t(w) | (uint64_t(h) << 32); t.trxdir = 0;
  // split into two chunks (CONTINUE) to exercise the cursor
  const size_t half = ((bytes / 2) + 15) & ~size_t(15);
  std::vector<uint8_t> a(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + bytes); a.resize((bytes + 15) & ~size_t(15), 0);
  if (half > 0 && half < a.size()) {
    t.data_bytes = uint32_t(half); t.data_blob_off = F->data(a.data(), half); F->add(NGS_TRANSFER, t);
    t.flags = NGS_TRANSFER_CONTINUE; t.data_bytes = uint32_t(a.size() - half); t.data_blob_off = F->data(a.data() + half, a.size() - half); F->add(NGS_TRANSFER, t);
  } else { t.data_bytes = uint32_t(a.size()); t.data_blob_off = F->data(a.data(), a.size()); F->add(NGS_TRANSFER, t); }
}
void local_copy(uint32_t sbp, uint32_t sbw, uint32_t spsm, uint32_t sx, uint32_t sy, uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h) {
  NimbusGsTransfer t{}; t.bitbltbuf = uint64_t(sbp) | uint64_t(sbw) << 16 | uint64_t(spsm) << 24 | (uint64_t(dbp) << 32) | (uint64_t(dbw) << 48) | (uint64_t(dpsm) << 56);
  t.trxpos = uint64_t(sx) | uint64_t(sy) << 16 | (uint64_t(dx) << 32) | (uint64_t(dy) << 48); t.trxreg = uint64_t(w) | (uint64_t(h) << 32); t.trxdir = 2;
  F->add(NGS_TRANSFER, t);
}
}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) { std::fprintf(stderr, "usage: gs_feature_frames OUT.ngsf [frames]\n"); return 2; }
  const unsigned frames = argc > 2 ? unsigned(std::atoi(argv[2])) : 30;
  FILE* f = std::fopen(argv[1], "wb"); if (!f) { std::perror(argv[1]); return 1; }
  // ---- texture data (deterministic)
  // CT32 64x64 with an alpha ramp 0..0xFF (As > 0x80 present) and a colour pattern
  std::vector<uint32_t> ct32(64 * 64); for (int y = 0; y < 64; y++) for (int x = 0; x < 64; x++) ct32[y * 64 + x] = RGBA((x * 4) & 255, (y * 4) & 255, ((x ^ y) * 8) & 255, (x * 4 + 3) & 255);
  // T8 32x32 indices + T4 16x16 indices
  std::vector<uint8_t> t8(32 * 32); for (int i = 0; i < 32 * 32; i++) t8[i] = uint8_t((i * 7 + (i >> 5) * 13) & 255);
  std::vector<uint8_t> t4(16 * 16 / 2); for (int i = 0; i < 16 * 16; i += 2) t4[i / 2] = uint8_t(((i / 2 + (i >> 4)) & 15) | ((((i + 1) / 2 + (i >> 4) + 5) & 15) << 4));
  std::vector<uint32_t> clut256(256); for (int i = 0; i < 256; i++) clut256[i] = RGBA((i * 5) & 255, (i * 11) & 255, 255 - i, (i * 3) & 255);
  std::vector<uint32_t> clut16(16); for (int i = 0; i < 16; i++) clut16[i] = RGBA(i * 16, 255 - i * 16, (i * 40) & 255, 0x80);
  // CT16 32x32 with the alpha bit on half the texels and some all-zero texels (TEXA AEM)
  std::vector<uint16_t> ct16(32 * 32); for (int y = 0; y < 32; y++) for (int x = 0; x < 32; x++) ct16[y * 32 + x] = uint16_t(((x + y) % 5 == 0) ? 0 : ((x & 31) | ((y & 31) << 5) | (((x * y) & 31) << 10) | ((x & 8) ? 0x8000 : 0)));
  // CT24 32x32 (3 bytes per pixel), black squares for AEM
  std::vector<uint8_t> ct24(32 * 32 * 3); for (int i = 0; i < 32 * 32; i++) { const bool blk = ((i % 32) / 8 + (i / 32) / 8) % 2; ct24[i * 3] = blk ? 0 : uint8_t(i * 3); ct24[i * 3 + 1] = blk ? 0 : uint8_t(i >> 2); ct24[i * 3 + 2] = blk ? 0 : 200; }
  // blocks / pages (texture area from page 300)
  const uint32_t TB32 = 300 * 32, TB8 = 304 * 32, CB8 = 306 * 32, TB4 = 307 * 32, CB4 = 308 * 32, TB16 = 309 * 32, TB24 = 311 * 32;
  const uint32_t CLUTRT = 312 * 32;            // CLUT block rendered by the GPU (16x16 CT32)
  const uint32_t ZP = 150 * 32;                // main Z24 buffer (page 150)
  const uint32_t RT16 = 320 * 32, Z16 = 330 * 32;   // CT16 render target + PSMZ16 depth (64 wide)
  const uint32_t COPY = 340 * 32;              // local->local destination (CT32, fbw 2)
  for (unsigned fr = 0; fr < frames; fr++) {
    Ngsf ng; F = &ng; g_id = 1; S = St{};
    const float ph = float(fr) / float(frames);
    if (fr == 0 || fr == frames / 2) {   // uploads on the first frame, and again mid-stream with changed data (cache invalidation)
      if (fr) for (auto& v : ct32) v ^= 0x00102030u;
      upload(TB32, 1, 0x00, 0, 0, 64, 64, ct32.data(), ct32.size() * 4);
      upload(TB8, 1, 0x13, 0, 0, 32, 32, t8.data(), t8.size());
      upload(TB4, 1, 0x14, 0, 0, 16, 16, t4.data(), t4.size());
      upload(CB4, 1, 0x00, 0, 0, 8, 2, clut16.data(), clut16.size() * 4);
      upload(CB8, 1, 0x00, 0, 0, 16, 16, clut256.data(), clut256.size() * 4);
      upload(TB16, 1, 0x02, 0, 0, 32, 32, ct16.data(), ct16.size() * 2);
      upload(TB24, 1, 0x01, 0, 0, 32, 32, ct24.data(), ct24.size());
    }
    NimbusGsDisplay2 d2{}; d2.pmode = 1; d2.dispfb1 = 0 | (10ull << 9); d2.display1 = (639ull << 32) | (447ull << 44); d2.target_id = NIMBUS_GS_NONE;
    // ---- clear colour + Z (Z ALWAYS, z 0)
    S.test = TEST(0, 1, 0, 0, 0, 0, 1, 1); sprite(0, 0, 640, 448, RGBA(20, 30, 60, 0x00), 0);
    S.test = TEST(0, 1, 0, 0, 0, 0, 1, 2);
    const Tx t32{TB32, 1, 0x00, 64, 64};
    // row 1: alpha test, AFAIL modes (cells 100 px wide at y 10..90)
    S.test = TEST(1, 6, 0x60, 0, 0, 0, 1, 2); sprite(10, 10, 90, 90, RGBA(128, 128, 128, 0x80), 100, &t32, 0, 0, 64, 64);           // GREATER, KEEP
    S.test = TEST(1, 6, 0x60, 1, 0, 0, 1, 2); sprite(110, 10, 190, 90, RGBA(128, 128, 128, 0x80), 300, &t32, 0, 0, 64, 64);         // FB_ONLY: no Z where failing
    S.test = TEST(1, 6, 0x60, 2, 0, 0, 1, 2); sprite(210, 10, 290, 90, RGBA(128, 128, 128, 0x80), 300, &t32, 0, 0, 64, 64);         // ZB_ONLY: Z only where failing
    S.test = TEST(1, 2, 0x60, 3, 0, 0, 1, 2); sprite(310, 10, 390, 90, RGBA(128, 128, 128, 0x80), 300, &t32, 0, 0, 64, 64);         // LESS, RGB_ONLY
    S.test = TEST(1, 0, 0, 1, 0, 0, 1, 2); sprite(410, 10, 490, 90, RGBA(200, 50, 50, 0x80), 300);                                   // NEVER + FB_ONLY
    // far sprite over cells 2..5 (z 200): shows where Z was / was not written
    S.test = TEST(0, 1, 0, 0, 0, 0, 1, 2); sprite(100 + 40 * ph, 40, 500, 70, RGBA(250, 250, 0, 0x80), 200);
    // ZTST GREATER with equal Z (nothing), GEQUAL with equal Z (draws); ZMSK
    S.test = TEST(0, 1, 0, 0, 0, 0, 1, 3); sprite(510, 10, 560, 90, RGBA(255, 0, 255, 0x80), 300);   // equal to cell? no: fresh area, Z 0 < 300 -> draws
    sprite(510, 10, 560, 90, RGBA(0, 255, 0, 0x80), 300);                                             // GREATER equal -> hidden
    S.test = TEST(0, 1, 0, 0, 0, 0, 1, 2); sprite(570, 10, 630, 90, RGBA(0, 255, 255, 0x80), 300);
    S.zmsk = 1; sprite(570, 30, 630, 50, RGBA(255, 128, 0, 0x80), 400); S.zmsk = 0;                    // drawn but Z kept at 300
    sprite(575, 20, 625, 80, RGBA(90, 90, 255, 0x80), 350);                                             // passes over the ZMSK strip
    // row 2: blends (y 100..180) with the textured alpha ramp (As up to 0xFF)
    S.test = TEST(0, 1, 0, 0, 0, 0, 1, 1);
    sprite(10, 100, 630, 180, RGBA(60, 120, 180, 0x80));
    const struct { uint64_t a; int pabe, clamp, fba; } blends[] = {
      {ALPHA(0, 1, 0, 1, 0), 0, 1, 0}, {ALPHA(1, 0, 2, 0, 0x50), 0, 1, 0}, {ALPHA(0, 2, 1, 1, 0), 0, 1, 0}, {ALPHA(2, 0, 0, 1, 0), 0, 1, 0},
      {ALPHA(0, 2, 2, 1, 0x80), 0, 0, 0}, {ALPHA(0, 1, 0, 1, 0), 1, 1, 0}, {ALPHA(0, 1, 2, 1, 0x30), 0, 1, 1}};
    for (int i = 0; i < 7; i++) {
      S.alpha = blends[i].a; S.pabe = uint32_t(blends[i].pabe); S.colclamp = uint32_t(blends[i].clamp); S.fba = uint32_t(blends[i].fba);
      sprite(15 + i * 88, 105, 95 + i * 88, 175, RGBA(200, 100, 50, 0x80), 0, &t32, 0, 0, 64, 64, 8u);
    }
    S.alpha = ALPHA(0, 1, 0, 1, 0); S.pabe = 0; S.colclamp = 1; S.fba = 0;
    // row 3: FBMSK (partial + channel), DATE/DATM (y 190..260)
    S.fbmsk = 0x00F0F00Fu; sprite(10, 190, 90, 260, RGBA(255, 255, 255, 0x80));
    S.fbmsk = 0x0000FF00u; sprite(100, 190, 180, 260, RGBA(255, 0, 255, 0x80)); S.fbmsk = 0;
    // destination alpha pattern then DATE
    sprite(190, 190, 270, 260, RGBA(30, 30, 30, 0x00)); sprite(190, 190, 230, 225, RGBA(30, 30, 30, 0x80)); sprite(230, 225, 270, 260, RGBA(30, 30, 30, 0xC0));
    S.test = TEST(0, 1, 0, 0, 1, 1, 1, 1); sprite(190, 190, 270, 260, RGBA(255, 220, 0, 0x80));
    S.test = TEST(0, 1, 0, 0, 1, 0, 1, 1); sprite(200, 200, 260, 250, RGBA(0, 220, 255, 0x80));
    S.test = TEST(0, 1, 0, 0, 0, 0, 1, 1);
    // TEXA on CT16 (TA0 0x40, TA1 0xC0, AEM on) and CT24 (AEM) with alpha test on the result
    S.texa_lo = 0x40 | (1u << 15); S.texa_hi = 0xC0;
    { Tx t{TB16, 1, 0x02, 32, 32}; S.test = TEST(1, 5, 0x40, 0, 0, 0, 1, 1); sprite(280, 190, 360, 260, RGBA(128, 128, 128, 0x80), 0, &t, 0, 0, 32, 32); }
    { Tx t{TB24, 1, 0x01, 32, 32}; S.test = TEST(1, 6, 0x00, 0, 0, 0, 1, 1); sprite(370, 190, 450, 260, RGBA(128, 128, 128, 0x80), 0, &t, 0, 0, 32, 32); }
    S.texa_lo = 0x80; S.texa_hi = 0x80; S.test = TEST(0, 1, 0, 0, 0, 0, 1, 1);
    // CLAMP modes (sprites with UVs outside), bilinear magnification, STQ perspective triangle with CLAMP
    { Tx t{TB32, 1, 0x00, 64, 64, 1, 1};
      S.clamp = CLAMP(2, 2, 8, 40, 8, 40); sprite(460, 190, 540, 260, RGBA(128, 128, 128, 0x80), 0, &t, -16, -16, 80, 80);
      S.clamp = CLAMP(3, 3, 15, 16, 7, 32); sprite(550, 190, 630, 260, RGBA(128, 128, 128, 0x80), 0, &t, 0, 0, 96 + 16 * ph, 96);
      S.clamp = CLAMP(1, 1, 0, 0, 0, 0); S.tex1 = 1ull << 5; sprite(10, 270, 130, 350, RGBA(128, 128, 128, 0x80), 0, &t, 4, 4, 20, 20); S.tex1 = 0;
      S.clamp = CLAMP(0, 1, 0, 0, 0, 0);
      draw(3, 0, {V(140, 270, 0, RGBA(128, 128, 128, 0x80), 0.0f, 0.0f, 1.0f), V(260, 280, 0, RGBA(128, 128, 128, 0x80), 2.0f * 0.5f, 0.0f, 0.5f), V(150, 350, 0, RGBA(128, 128, 128, 0x80), 0.0f, 1.2f * 0.7f, 0.7f)}, &t);
      S.clamp = CLAMP(1, 1, 0, 0, 0, 0); }
    // T4 (CSA) + T8 texture through a CLUT rendered by the GPU: draw the CLUT (16x16 CT32 at CLUTRT), then load it (CLD 1)
    { const St keep = S; S.fbp = CLUTRT; S.fbw = 64; S.zbp = ZP; S.test = TEST(0, 1, 0, 0, 0, 0, 0, 1);
      S.scissor = SCISSOR(0, 15, 0, 15);
      draw(4, 1u, {V(0, 0, 0, RGBA(255, 0, 0, 0x80)), V(16, 0, 0, RGBA(0, 255, 0, 0x80)), V(0, 16, 0, RGBA(0, 0, 255, 0x80)), V(16, 16, 0, RGBA(255, 255, 255, 0x80))});
      sprite(4, 4, 12, 12, RGBA(uint32_t(255 * ph), 0, 128, 0x80));
      S = keep; }
    { Tx t{TB8, 1, 0x13, 32, 32, 1, 1, 0, CLUTRT, 0, 1}; sprite(270, 270, 350, 350, RGBA(128, 128, 128, 0x80), 0, &t, 0, 0, 32, 32); }
    { Tx t{TB4, 1, 0x14, 16, 16, 1, 1, 0, CB4, 0, 1}; sprite(360, 270, 420, 330, RGBA(128, 128, 128, 0x80), 0, &t, 0, 0, 16, 16); }
    // CPU CLUT again after the GPU one (taint rule): T8 with the uploaded 16-entry CLUT region reused as CT32 256-entry source (CLD 1)
    { Tx t{TB8, 1, 0x13, 32, 32, 1, 1, 0, CB8, 0, 1}; sprite(425, 270, 465, 310, RGBA(128, 128, 128, 0x80), 0, &t, 0, 0, 32, 32); }
    // PSMT8H over a Z24 page: Z written by a sprite, ID bytes written through a CT32 FRAME at the Z page (FBMSK keeps the 24 Z bits)
    { const St keep = S; S.fbp = 200 * 32; S.fbw = 64; S.zbp = 200 * 32; S.zpsm = 0x31; S.test = TEST(0, 1, 0, 0, 0, 0, 1, 1); S.scissor = SCISSOR(0, 31, 0, 31);
      S.fbp = 210 * 32; sprite(0, 0, 32, 32, RGBA(0, 0, 0, 0), float(0x123456 + fr));   // colour elsewhere, Z into page 200
      S.fbp = 200 * 32; S.fbmsk = 0x00FFFFFFu; S.test = TEST(0, 1, 0, 0, 0, 0, 0, 1);
      draw(4, 1u, {V(0, 0, 0, RGBA(0, 0, 0, 0x10)), V(32, 0, 0, RGBA(0, 0, 0, 0x90)), V(0, 32, 0, RGBA(0, 0, 0, 0x50)), V(32, 32, 0, RGBA(0, 0, 0, 0xF0))});
      S = keep;
      Tx t{200 * 32, 1, 0x1B, 32, 32, 1, 1, 0, CB8, 0, 1}; sprite(470, 270, 550, 350, RGBA(128, 128, 128, 0x80), 0, &t, 0, 0, 32, 32); }
    // CT16 target + PSMZ16 depth (64 wide): Gouraud + blend + FBMSK, then sampled back as CT16 with TEXA
    { const St keep = S; S.fbp = RT16; S.fbw = 64; S.fpsm = 0x02; S.zbp = Z16; S.zpsm = 0x32; S.scissor = SCISSOR(0, 63, 0, 63);
      S.test = TEST(0, 1, 0, 0, 0, 0, 1, 1); sprite(0, 0, 64, 64, RGBA(10, 10, 10, 0x80), 100);
      S.test = TEST(0, 1, 0, 0, 0, 0, 1, 2);
      draw(3, 1u, {V(2, 2, 200, RGBA(255, 0, 0, 0x80)), V(62, 10, 50, RGBA(0, 255, 0, 0x00)), V(10, 62, 300, RGBA(0, 0, 255, 0x80))});
      S.alpha = ALPHA(0, 1, 2, 1, 0x40); sprite(20, 20, 50, 50, RGBA(255, 255, 255, 0x80), 400, nullptr, 0, 0, 0, 0, 8u);
      S.fbmsk = 0x0000F800u; sprite(40, 0, 64, 30, RGBA(255, 255, 255, 0x80), 500);
      S = keep;
      S.texa_lo = 0x20; S.texa_hi = 0xFF;
      Tx t{RT16, 1, 0x02, 64, 64, 1, 1}; sprite(560, 270, 630, 340, RGBA(128, 128, 128, 0x80), 0, &t, 0, 0, 64, 64);
      S.texa_lo = 0x80; S.texa_hi = 0x80; }
    // points + lines (textured lines, Gouraud lines)
    { std::vector<PV> pts; for (int i = 0; i < 40; i++) pts.push_back(V(15.0f + i * 3.0f, 360.0f + float((i * 7) % 20), 0, RGBA(255, i * 6, 0, 0x80)));
      draw(0, 0, pts);
      draw(2, 1u, {V(140, 360, 0, RGBA(255, 0, 0, 0x80)), V(200, 380 + 10 * ph, 0, RGBA(0, 255, 0, 0x80)), V(260, 362, 0, RGBA(0, 0, 255, 0x80)), V(262, 390, 0, RGBA(255, 255, 0, 0x80))});
      Tx t{TB32, 1, 0x00, 64, 64, 1, 1}; draw(1, 32u, {V(140, 400, 0, RGBA(128, 128, 128, 0x80), 0, 0), V(260, 420, 0, RGBA(128, 128, 128, 0x80), 63, 30)}, &t); }
    // fog on a Gouraud triangle
    S.fogcol = 0x40FF20; draw(3, 1u | 4u, {V(280, 360, 0, RGBA(255, 255, 255, 0x80), 0, 0, 1, 255), V(380, 360, 0, RGBA(0, 0, 255, 0x80), 0, 0, 1, 0), V(330, 440, 0, RGBA(255, 0, 0, 0x80), 0, 0, 1, 128)}); S.fogcol = 0;
    // feedback: a sprite sampling the display target it draws into (copy of the top-left cell, modulated)
    { Tx t{0, 10, 0x00, 128, 128, 1, 0}; sprite(400, 360, 480, 440, RGBA(100, 128, 128, 0x80), 0, &t, 10, 10, 90, 90); }
    // local->local copy out of the rendered frame (needs the GPU's pixels on the CPU), drawn back through a texture
    local_copy(0, 10, 0x00, 110, 10, COPY, 2, 0x00, 0, 0, 80, 80);
    { Tx t{COPY, 2, 0x00, 128, 128, 1, 1}; sprite(490, 360, 570, 440, RGBA(128, 128, 128, 0x80), 0, &t, 0, 0, 80, 80); }
    // host->local IMAGE partly over the rendered frame (a 24x24 patch: the rest of its pages must survive)
    { std::vector<uint32_t> patch(24 * 24); for (int i = 0; i < 24 * 24; i++) patch[i] = RGBA(255, (i * 5) & 255, 255 - ((i * 3) & 255), 0x80);
      upload(0, 10, 0x00, 600, 400 - (fr % 8), 24, 24, patch.data(), patch.size() * 4); }
    F->add(NGS_DISPLAY2, d2);
    ng.write(f, fr + 1);
  }
  std::fclose(f);
  std::printf("wrote %u frames to %s\n", frames, argv[1]);
  return 0;
}
