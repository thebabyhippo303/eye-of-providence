// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// gecore CPU-side tests (no GPU): vertex fetch for every VTYPE field format (weights 1..8, morph 1..8, through mode,
// u8/u16 indices), primitive expansion, and the register -> pipeline/uniform interpretation.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>
#include "gecore/ge_regs.hpp"
#include "gecore/ge_bleach_rows.hpp"   // FASTROWS: GvG's harvested exact rows (the fixed-blend build proof below)
#include "nimbus_ge_decoder.h"
#include "nimbus_ge_texdec.h"

using namespace nimbus::gecore;
static int g_fail = 0, g_checks = 0;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; if (g_fail < 40) std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
static bool near(float a, float b, float eps) { return std::fabs(a - b) <= eps; }

struct Raw { float w[8], uv[2], n[3], p[3]; uint8_t c[4]; };
// Encode one vertex the way the GE reads it (layout from nge_vtx_layout; scales from NOTES-GE.md).
static void encode(const NgeVtxLayout& L, const Raw& r, uint8_t* b) {
  const unsigned esz[4] = {0, 1, 2, 4};
  auto put = [&](uint8_t* p, unsigned fmt, float v, bool raw, bool uns) {
    if (fmt == 3) { std::memcpy(p, &v, 4); return; }
    if (fmt == 1) { const long x = std::lround(v * (raw ? 1.f : 128.f)); p[0] = uns ? uint8_t(x) : uint8_t(int8_t(x)); return; }
    const long x = std::lround(v * (raw ? 1.f : 32768.f)); const uint16_t u = uint16_t(uns ? uint16_t(x) : uint16_t(int16_t(x))); std::memcpy(p, &u, 2);
  };
  if (L.wfmt) for (unsigned k = 0; k < L.nweights; k++) put(b + L.w_off + k * esz[L.wfmt], L.wfmt, r.w[k], false, true);
  if (L.tfmt) for (unsigned k = 0; k < 2; k++) put(b + L.t_off + k * esz[L.tfmt], L.tfmt, r.uv[k], L.through, true);
  if (L.cfmt == 7) std::memcpy(b + L.c_off, r.c, 4);
  else if (L.cfmt == 4) { const uint16_t s = uint16_t((r.c[0] >> 3) | ((r.c[1] >> 2) << 5) | ((r.c[2] >> 3) << 11)); std::memcpy(b + L.c_off, &s, 2); }
  else if (L.cfmt == 5) { const uint16_t s = uint16_t((r.c[0] >> 3) | ((r.c[1] >> 3) << 5) | ((r.c[2] >> 3) << 10) | ((r.c[3] >> 7) << 15)); std::memcpy(b + L.c_off, &s, 2); }
  else if (L.cfmt == 6) { const uint16_t s = uint16_t((r.c[0] >> 4) | ((r.c[1] >> 4) << 4) | ((r.c[2] >> 4) << 8) | ((r.c[3] >> 4) << 12)); std::memcpy(b + L.c_off, &s, 2); }
  if (L.nfmt) for (unsigned k = 0; k < 3; k++) put(b + L.n_off + k * esz[L.nfmt], L.nfmt, r.n[k], false, false);
  for (unsigned k = 0; k < 3; k++) put(b + L.p_off + k * esz[L.pfmt], L.pfmt, r.p[k], L.through, L.through && k == 2);
}
static uint32_t expect_color(unsigned cfmt, const uint8_t c[4]) {
  auto e5 = [](unsigned v) { return (v << 3) | (v >> 2); }; auto e6 = [](unsigned v) { return (v << 2) | (v >> 4); };
  unsigned r = 0, g = 0, b = 0, a = 0;
  switch (cfmt) {
    case 4: r = e5(c[0] >> 3); g = e6(c[1] >> 2); b = e5(c[2] >> 3); a = 255; break;
    case 5: r = e5(c[0] >> 3); g = e5(c[1] >> 3); b = e5(c[2] >> 3); a = (c[3] >> 7) ? 255 : 0; break;
    case 6: r = (c[0] >> 4) * 17u; g = (c[1] >> 4) * 17u; b = (c[2] >> 4) * 17u; a = (c[3] >> 4) * 17u; break;
    case 7: r = c[0]; g = c[1]; b = c[2]; a = c[3]; break;
  }
  return r | (g << 8) | (b << 16) | (a << 24);
}
static float quant(unsigned fmt, float v, bool raw) { if (fmt == 3 || raw) return fmt == 3 ? v : std::round(v); return fmt == 1 ? std::round(v * 128.f) / 128.f : std::round(v * 32768.f) / 32768.f; }

// Sparse indexed spans must produce the same primitive attributes as an
// equivalent dense, non-indexed input. The reference uses source bytes in
// reference order; it does not use the sparse remap or its output indices.
static void sparse_indexed_fetch_contract() {
  const uint32_t formats[] = {0x00111a, 0x000942,
    3u | (7u << 2) | (3u << 5) | (3u << 7) | (3u << 9) | (2u << 14) | (1u << 23)};
  for (uint32_t format : formats) for (unsigned idxf : {1u, 2u})
    for (unsigned morph : {1u, 3u}) for (unsigned flat : {0u, 1u}) for (unsigned prim = 0; prim <= 6; prim++) {
      const uint32_t refs[] = {80, 3, 80, 17, 220, 17, 6, 220};
      constexpr uint32_t nv = 240, n = 8, min = 7;
      const uint32_t vt = (format & ~((3u << 11) | (7u << 18))) | (idxf << 11) | ((morph - 1) << 18);
      NgeVtxLayout L; CHECK(nge_vtx_layout(vt, &L) == 0);
      std::vector<uint8_t> frame(64 + size_t(nv) * L.total + n * idxf, 0);
      for (unsigned i = 0; i < nv; i++) for (unsigned k = 0; k < morph; k++) {
        Raw raw{};
        for (unsigned j = 0; j < 8; j++) raw.w[j] = float((i + j + k) % 8) / 16.f;
        raw.uv[0] = float(i % 16) / 16.f; raw.uv[1] = float(k + 1) / 8.f;
        for (unsigned j = 0; j < 3; j++) { raw.p[j] = float(int((i + j + k) % 8) - 4) / 8.f; raw.n[j] = float((i + j) % 4) / 4.f; }
        for (unsigned j = 0; j < 4; j++) raw.c[j] = uint8_t(i + j * 37 + k * 11);
        encode(L, raw, frame.data() + 64 + size_t(i) * L.total + k * L.size);
      }
      NimbusGeState st{}; st.reg[0x50] = (0x50u << 24) | (flat ? 0 : 1);
      const float weights[] = {.2f, .3f, .5f};
      for (unsigned k = 0; k < 3; k++) std::memcpy(&st.morph[k], &weights[k], 4);
      NimbusGeDraw d{}; d.vtype = vt; d.prim = prim; d.vertex_count = n;
      d.vtx_blob_off = 64; d.vtx_bytes = nv * L.total;
      d.idx_blob_off = uint32_t(64 + nv * L.total); d.idx_bytes = n * idxf; d.index_min = min; d.index_max = 227;
      for (unsigned i = 0; i < n; i++) {
        const uint32_t v = refs[i] + min; frame[d.idx_blob_off + i * idxf] = uint8_t(v);
        if (idxf == 2) frame[d.idx_blob_off + i * idxf + 1] = uint8_t(v >> 8);
      }
      std::vector<uint8_t> dense(64 + n * L.total, 0);
      for (unsigned i = 0; i < n; i++) std::memcpy(dense.data() + 64 + i * L.total, frame.data() + 64 + refs[i] * L.total, L.total);
      NimbusGeDraw ref = d; ref.vtype &= ~(3u << 11); ref.vtx_bytes = n * L.total; ref.idx_bytes = 0;
      std::vector<GeVertex> V(3), expected; std::vector<uint32_t> I(1, 42), expected_i;
      Topology topology{}, expected_topology{}; FetchStats stats{}, expected_stats{};
      CHECK(fetch_draw(reinterpret_cast<const NimbusGeFrameHeader*>(dense.data()), ref, st, 0, &expected, &expected_i, &expected_topology, &expected_stats));
      CHECK(fetch_draw(reinterpret_cast<const NimbusGeFrameHeader*>(frame.data()), d, st, 5, &V, &I, &topology, &stats));
      CHECK(topology == expected_topology && I.size() == 1 + expected_i.size() && I[0] == 42);
      CHECK(stats.vertices_in == n && stats.indices_out == expected_i.size());
      CHECK(stats.vertices_out == (prim == 6 ? 16 : 5));
      CHECK(V.size() == 3 + stats.vertices_out);
      for (size_t i = 0; i < expected_i.size(); i++) {
        const size_t at = size_t(I[i + 1]) - 5;
        CHECK(at >= 3 && at < V.size());
        if (at < V.size()) CHECK(std::memcmp(&V[at], &expected[expected_i[i]], sizeof(GeVertex)) == 0);
      }
      // Reject malformed input before appending any output, even on this sparse path.
      auto bad = d; bad.idx_bytes--;
      const size_t before_v = V.size(), before_i = I.size();
      CHECK(!fetch_draw(reinterpret_cast<const NimbusGeFrameHeader*>(frame.data()), bad, st, 5, &V, &I, &topology, &stats));
      frame[d.idx_blob_off] = 0; if (idxf == 2) frame[d.idx_blob_off + 1] = 0;
      CHECK(!fetch_draw(reinterpret_cast<const NimbusGeFrameHeader*>(frame.data()), d, st, 5, &V, &I, &topology, &stats));
      frame[d.idx_blob_off] = uint8_t(min + nv); if (idxf == 2) frame[d.idx_blob_off + 1] = uint8_t((min + nv) >> 8);
      CHECK(!fetch_draw(reinterpret_cast<const NimbusGeFrameHeader*>(frame.data()), d, st, 5, &V, &I, &topology, &stats));
      CHECK(V.size() == before_v && I.size() == before_i);
    }
  // Upper u16 domain, nonzero source min, duplicate references and thread-local
  // high-water reuse after the smaller u8/u16/morph cases above.
  NgeVtxLayout L; const uint32_t vt = (3u << 7) | (2u << 11); CHECK(nge_vtx_layout(vt, &L) == 0);
  constexpr uint32_t nv = 65523, n = 3, min = 13;
  std::vector<uint8_t> frame(64 + size_t(nv) * L.total + 6, 0);
  const uint16_t source[] = {65535, 13, 65535};
  NimbusGeDraw d{}; d.vtype = vt; d.prim = 3; d.vertex_count = n; d.vtx_blob_off = 64; d.vtx_bytes = nv * L.total;
  d.idx_blob_off = uint32_t(64 + nv * L.total); d.idx_bytes = 6; d.index_min = min; d.index_max = 65535;
  std::memcpy(frame.data() + d.idx_blob_off, source, sizeof source);
  Raw raw{}; raw.p[0] = .75f; encode(L, raw, frame.data() + 64 + size_t(nv - 1) * L.total);
  std::vector<GeVertex> V; std::vector<uint32_t> I; Topology topology{}; FetchStats stats{}; NimbusGeState st{};
  CHECK(fetch_draw(reinterpret_cast<const NimbusGeFrameHeader*>(frame.data()), d, st, 0, &V, &I, &topology, &stats));
  CHECK(V.size() == 2 && stats.vertices_out == 2 && I.size() == 3);
  CHECK(V[I[0]].pos[0] == .75f && V[I[1]].pos[0] == 0.f && V[I[2]].pos[0] == .75f);
}

// A PSP colour block: four rows of selectors, then the two colours with red in the high bits. A PC block starts with the colours.
static void compressed_blocks() {
  uint8_t b[8] = {0xE4, 0x00, 0x55, 0xE4, 0x00, 0xF8, 0x1F, 0x00}, px[64];   // rows 0123, 0000, 1111, 0123 of red (0) and blue (1)
  const NgeTexDesc d{8, 0, 0, 0, 0, 0, 4, 4, 4, 0};
  auto at = [&](int x, int y) { uint32_t v; std::memcpy(&v, px + (y * 4 + x) * 4, 4); return v; };
  CHECK(nge_tex_decode(px, &d, b, sizeof b, nullptr, 0) == 0);
  CHECK(at(0, 0) == 0xFF0000FFu && at(1, 0) == 0xFFFF0000u && at(2, 0) == 0xFF5500AAu && at(3, 0) == 0xFFAA0055u);
  for (int x = 0; x < 4; x++) CHECK(at(x, 1) == 0xFF0000FFu && at(x, 2) == 0xFFFF0000u);
  CHECK(at(0, 3) == 0xFF0000FFu && at(1, 3) == 0xFFFF0000u);
}

int main() {
  compressed_blocks();
  sparse_indexed_fetch_contract();
  std::mt19937 rng(1234); std::uniform_real_distribution<float> uni(-0.9f, 0.9f), pos01(0.f, 0.99f);
  // ---- vertex fetch: random VTYPEs ----
  for (int iter = 0; iter < 4000; iter++) {
    uint32_t vt = 0; const unsigned tf = rng() % 4, cf = (rng() % 2) ? 4 + rng() % 4 : 0, nf = rng() % 4, pf = 1 + rng() % 3, wf = rng() % 4;
    const unsigned nw = 1 + rng() % 8, morph = 1 + rng() % 8, idxf = rng() % 3; const bool through = (rng() % 4) == 0;
    vt = tf | (cf << 2) | (nf << 5) | (pf << 7) | (wf << 9) | (idxf << 11) | ((nw - 1) << 14) | ((morph - 1) << 18) | (through ? 1u << 23 : 0);
    NgeVtxLayout L; if (nge_vtx_layout(vt, &L)) continue;
    const unsigned nv = 6; std::vector<Raw> raws(nv * morph);
    for (auto& r : raws) {
      for (auto& x : r.w) x = pos01(rng); for (auto& x : r.n) x = uni(rng);
      for (int k = 0; k < 2; k++) r.uv[k] = through ? float(rng() % (tf == 1 ? 255 : 1000)) : pos01(rng) * (tf == 1 ? 1.9f : 1.9f);
      for (int k = 0; k < 3; k++) r.p[k] = through ? float(int(rng() % (pf == 1 ? 120 : 400))) : uni(rng);
      if (through && pf == 1) r.p[2] = float(rng() % 200);
      if (!through && tf == 1) { r.uv[0] = std::min(r.uv[0], 1.98f); r.uv[1] = std::min(r.uv[1], 1.98f); }
      if (!through && tf == 2) { r.uv[0] = std::min(r.uv[0], 1.99f); r.uv[1] = std::min(r.uv[1], 1.99f); }
      for (auto& x : r.c) x = uint8_t(rng());
    }
    if (wf == 1) for (auto& r : raws) for (auto& x : r.w) x = std::min(x, 1.98f);
    std::vector<uint8_t> frame(64 + nv * L.total + 64, 0);
    for (unsigned i = 0; i < nv; i++) for (unsigned k = 0; k < morph; k++) encode(L, raws[i * morph + k], frame.data() + 64 + i * L.total + k * L.size);
    NimbusGeState st{}; float mw[8]; for (unsigned k = 0; k < 8; k++) mw[k] = k < morph ? 1.f / float(morph) : 0;
    for (unsigned k = 0; k < 8; k++) std::memcpy(&st.morph[k], &mw[k], 4);
    st.reg[0x50] = (0x50u << 24) | 1;   // gouraud
    NimbusGeDraw d{}; d.vtype = vt; d.prim = 3; d.vertex_count = nv; d.vtx_blob_off = 64; d.vtx_bytes = nv * L.total; d.texture_id = NIMBUS_GE_NONE;
    std::vector<uint8_t> idx;
    if (idxf) { // reversed indices 5..0, index_min 0
      const unsigned isz = idxf; d.idx_blob_off = uint32_t(64 + nv * L.total); d.idx_bytes = nv * isz; d.index_min = 0; d.index_max = nv - 1;
      for (unsigned i = 0; i < nv; i++) { const unsigned v = nv - 1 - i; frame[d.idx_blob_off + i * isz] = uint8_t(v); if (isz == 2) frame[d.idx_blob_off + i * isz + 1] = 0; }
    }
    std::vector<GeVertex> V; std::vector<uint32_t> I; Topology topo; FetchStats fs;
    const bool ok = fetch_draw(reinterpret_cast<const NimbusGeFrameHeader*>(frame.data()), d, st, 0, &V, &I, &topo, &fs);
    CHECK(ok); if (!ok) continue;
    CHECK(V.size() == nv); CHECK(I.size() == nv); CHECK(topo == Topology::Triangles);
    for (unsigned i = 0; i < nv && i < V.size(); i++) {
      const unsigned src = idxf ? (nv - 1 - i) : i; const GeVertex& g = V[I[i]];
      CHECK(I[i] == src);
      // expected: morph-weighted mean of the quantised components
      float ep[3] = {0, 0, 0}, euv[2] = {0, 0}, en[3] = {0, 0, 0}, ew[8] = {0}; float ec[4] = {0, 0, 0, 0};
      for (unsigned k = 0; k < morph; k++) {
        const Raw& r = raws[src * morph + k]; const float w = morph > 1 ? mw[k] : 1.f;
        for (int c = 0; c < 3; c++) ep[c] += w * quant(pf, r.p[c], through);
        if (tf) for (int c = 0; c < 2; c++) euv[c] += w * quant(tf, r.uv[c], through);
        if (nf) for (int c = 0; c < 3; c++) en[c] += w * quant(nf, r.n[c], false);
        if (wf) for (unsigned c = 0; c < nw; c++) ew[c] += w * quant(wf, r.w[c], false);
        if (cf) { const uint32_t e = expect_color(cf, r.c); for (int c = 0; c < 4; c++) ec[c] += w * float((e >> (c * 8)) & 255); }
      }
      for (int c = 0; c < 3; c++) CHECK(near(g.pos[c], ep[c], 1e-4f + std::fabs(ep[c]) * 1e-5f));
      for (int c = 0; c < 2; c++) CHECK(near(g.uv[c], euv[c], 1e-4f + std::fabs(euv[c]) * 1e-5f));
      for (int c = 0; c < 3; c++) CHECK(near(g.nrm[c], en[c], 1e-4f));
      for (unsigned c = 0; c < 8; c++) CHECK(near(g.w[c], c < nw ? ew[c] : 0.f, 1e-4f));
      if (cf) for (int c = 0; c < 4; c++) CHECK(std::abs(int((g.color >> (c * 8)) & 255) - int(std::lround(ec[c]))) <= 1);
    }
  }
  // ---- primitive expansion ----
  {
    NgeVtxLayout L; const uint32_t vt = 3u << 7 | 7u << 2; nge_vtx_layout(vt, &L);
    std::vector<uint8_t> frame(64 + 8 * L.total, 0);
    for (unsigned i = 0; i < 8; i++) { float p[3] = {float(i), float(i * 2), 0}; std::memcpy(frame.data() + 64 + i * L.total + L.p_off, p, 12); uint32_t c = 0xFF000000u | i; std::memcpy(frame.data() + 64 + i * L.total + L.c_off, &c, 4); }
    NimbusGeState st{}; st.reg[0x50] = (0x50u << 24) | 1;
    auto run = [&](unsigned prim, unsigned n, NimbusGeState& s, std::vector<GeVertex>& V, std::vector<uint32_t>& I, Topology& t) {
      NimbusGeDraw d{}; d.vtype = vt; d.prim = uint8_t(prim); d.vertex_count = n; d.vtx_blob_off = 64; d.vtx_bytes = n * L.total; d.texture_id = NIMBUS_GE_NONE; FetchStats fs;
      V.clear(); I.clear(); return fetch_draw(reinterpret_cast<const NimbusGeFrameHeader*>(frame.data()), d, s, 0, &V, &I, &t, &fs);
    };
    std::vector<GeVertex> V; std::vector<uint32_t> I; Topology t;
    CHECK(run(4, 6, st, V, I, t) && I.size() == 12 && t == Topology::Triangles);                  // strip: 4 triangles
    CHECK(I.size() >= 6 && I[3] == 2 && I[4] == 1 && I[5] == 3);                                 // odd strip triangle keeps winding
    CHECK(run(5, 6, st, V, I, t) && I.size() == 12 && I[0] == 0 && I[3] == 0 && I[4] == 2);       // fan
    CHECK(run(2, 5, st, V, I, t) && I.size() == 8 && t == Topology::Lines);                       // line strip
    CHECK(run(0, 3, st, V, I, t) && I.size() == 3 && t == Topology::Points);
    CHECK(run(6, 4, st, V, I, t) && V.size() == 8 && I.size() == 12);                             // 2 sprites -> 2 quads
    CHECK(V.size() == 8 && V[0].pos[0] == 0 && V[1].pos[0] == 1 && V[2].pos[1] == 2 && V[3].pos[1] == 2 && (V[0].color & 255) == 1);   // corners, second vertex colour
    NimbusGeState flat = st; flat.reg[0x50] = (0x50u << 24);
    CHECK(run(3, 3, flat, V, I, t) && I.size() == 3 && I[0] == 2 && I[1] == 0 && I[2] == 1);      // flat: provoking (last) first
    NimbusGeDraw bad{}; bad.vtype = vt; bad.prim = 3; bad.vertex_count = 9; bad.vtx_blob_off = 64; bad.vtx_bytes = 8 * L.total; FetchStats fs;
    CHECK(!fetch_draw(reinterpret_cast<const NimbusGeFrameHeader*>(frame.data()), bad, st, 0, &V, &I, &t, &fs));   // more vertices than copied
  }
  // ---- register interpretation ----
  {
    auto W = [](NimbusGeState& s, unsigned op, uint32_t arg) { s.reg[op] = (op << 24) | (arg & 0xFFFFFF); };
    NimbusGeState s{}; NimbusGeDraw d{}; d.vtype = (7u << 2) | (2u << 7) | (1u << 23); d.prim = 6; d.texture_id = NIMBUS_GE_NONE;
    PipelineKey k; GeUniforms u; DrawFixed fx; ApproxCounters ap;
    interpret_draw(s, d, Topology::Triangles, true, 512, 272, 0, 0, &k, &u, &fx, &ap);
    CHECK(!k.blend && k.depth_test == CMP_ALWAYS && !k.depth_write && !k.stencil && k.write_mask == 7);   // stencil off: alpha (= stencil) kept
    CHECK(fx.scissor[0] == 0 && fx.scissor[2] == 512 && fx.scissor[3] == 272 && !fx.skip);   // unwritten scissor = whole target
    CHECK((u.flags[0] & F_THROUGH) && (u.flags[0] & F_HAS_COLOR));
    W(s, 0x21, 1); W(s, 0xDF, 2 | (3 << 4)); interpret_draw(s, d, Topology::Triangles, true, 512, 272, 0, 0, &k, &u, &fx, &ap);
    CHECK(k.blend && k.src == BF_SRC_ALPHA && k.dst == BF_ONE_MINUS_SRC_ALPHA && k.blend_op == 0);
    W(s, 0xDF, 10 | (10 << 4) | (1 << 8)); W(s, 0xE0, 0x808080); W(s, 0xE1, 0x404040); interpret_draw(s, d, Topology::Triangles, true, 512, 272, 0, 0, &k, &u, &fx, &ap);
    CHECK(k.src == BF_ONE && (u.flags[0] & F_PREMUL_SFIX) && k.dst == BF_CONSTANT && near(fx.blend_constant[0], 64.f / 255.f, 1e-6f) && k.blend_op == 1);
    W(s, 0xDF, 0 | (1 << 4)); interpret_draw(s, d, Topology::Triangles, true, 512, 272, 0, 0, &k, &u, &fx, &ap);
    CHECK(k.src == BF_DST && k.dst == BF_ONE_MINUS_SRC);   // slot-dependent meaning of factors 0/1
    W(s, 0xDF, 2 | (3 << 4) | (5 << 8)); const uint64_t before = ap.blend_abs; interpret_draw(s, d, Topology::Triangles, true, 512, 272, 0, 0, &k, &u, &fx, &ap);
    CHECK(ap.blend_abs == before + 1);
    W(s, 0x21, 0); W(s, 0x23, 1); W(s, 0xDE, 7); W(s, 0xE7, 0); W(s, 0x24, 1); W(s, 0xDC, 2 | (5 << 8) | (0xF0 << 16)); W(s, 0xDD, 1 | (4 << 8) | (2 << 16)); W(s, 0xE9, 0x0F);
    interpret_draw(s, d, Topology::Triangles, true, 512, 272, 0, 0, &k, &u, &fx, &ap);
    CHECK(k.depth_test == CMP_GREATER_EQUAL && k.depth_write && k.stencil && k.stencil_func == CMP_EQUAL && k.stencil_read == 0xF0 && fx.stencil_ref == 5);
    CHECK(k.sfail == SO_ZERO && k.zfail == SO_INCR && k.zpass == SO_REPLACE && k.stencil_write == 0xF0);
    interpret_draw(s, d, Topology::Triangles, false, 512, 272, 0, 0, &k, &u, &fx, &ap);
    CHECK(!k.has_depth && k.depth_test == CMP_ALWAYS && !k.stencil);   // no depth buffer: tests off
    W(s, 0xD4, 10 | (20 << 10)); W(s, 0xD5, 99 | (199 << 10)); interpret_draw(s, d, Topology::Triangles, true, 512, 272, 0, 0, &k, &u, &fx, &ap);
    CHECK(fx.scissor[0] == 10 && fx.scissor[1] == 20 && fx.scissor[2] == 100 && fx.scissor[3] == 200);
    W(s, 0xD4, 50); W(s, 0xD5, 40); interpret_draw(s, d, Topology::Triangles, true, 512, 272, 0, 0, &k, &u, &fx, &ap); CHECK(fx.skip);   // empty scissor
    W(s, 0xD4, 0); W(s, 0xD5, 479 | (271 << 10)); W(s, 0xE9, 0);   // (a partial PMSKA would route everything below through RMW)
    W(s, 0x28, 1); W(s, 0xE6, 5); interpret_draw(s, d, Topology::Triangles, true, 512, 272, 0, 0, &k, &u, &fx, &ap); CHECK(fx.skip);   // logic NOOP
    W(s, 0xE6, 0); interpret_draw(s, d, Topology::Triangles, true, 512, 272, 0, 0, &k, &u, &fx, &ap); CHECK((u.flags[0] & F_OUT_ZERO) != 0);
    W(s, 0xE6, 6); const uint64_t lb = ap.logic_op; interpret_draw(s, d, Topology::Triangles, true, 512, 272, 0, 0, &k, &u, &fx, &ap); CHECK(ap.logic_op == lb + 1);
    W(s, 0x28, 0); W(s, 0xE8, 0x00FF00); interpret_draw(s, d, Topology::Triangles, true, 512, 272, 0, 0, &k, &u, &fx, &ap); CHECK(k.write_mask == (1 | 4 | 8));
    W(s, 0xE8, 0);
    // clear-mode draw
    NimbusGeDraw cd = d; cd.clear = 0x80 | 5; interpret_draw(s, cd, Topology::Triangles, true, 512, 272, 0, 0, &k, &u, &fx, &ap);
    CHECK((u.flags[0] & F_CLEAR) && k.write_mask == 7 && k.depth_write && k.depth_test == CMP_ALWAYS && !k.stencil);
    cd.clear = 0x80 | 2; interpret_draw(s, cd, Topology::Triangles, true, 512, 272, 0, 0, &k, &u, &fx, &ap);
    CHECK(k.write_mask == 8 && k.stencil && k.zpass == SO_REPLACE && !k.depth_write);
    // lighting / skinning flags for non-through
    NimbusGeDraw d3 = d; d3.prim = 3; d3.vtype = (3u << 7) | (3u << 5) | (3u << 9) | (7u << 14); d3.prim = 3; W(s, 0x17, 1); W(s, 0x18, 1); W(s, 0x5F, 1 | (2 << 8));
    interpret_draw(s, d3, Topology::Triangles, true, 512, 272, 0, 0, &k, &u, &fx, &ap);
    CHECK((u.flags[0] & F_LIGHTING) && (u.flags[0] & F_SKIN) && u.flags[1] == 8 && u.lights[0] == (1u | (2u << 4) | (1u << 8)));
    // 1.7: FFACE 0 culls clockwise (1), FFACE 1 culls counter-clockwise (2). ge_regs.cpp.
    // Sprites (prim 6) stay exempt: the cull assignment requires prim != 6, and interpret_impl zeroes the key.
    W(s, 0x1D, 1); W(s, 0x9B, 1); interpret_draw(s, d3, Topology::Triangles, true, 512, 272, 0, 0, &k, &u, &fx, &ap); CHECK(k.cull == 2);
    W(s, 0x9B, 0); interpret_draw(s, d3, Topology::Triangles, true, 512, 272, 0, 0, &k, &u, &fx, &ap); CHECK(k.cull == 1);
    d3.prim = 6; interpret_draw(s, d3, Topology::Triangles, true, 512, 272, 0, 0, &k, &u, &fx, &ap); CHECK(k.cull == 0);
    // Fog that must not show. With every exponent bit set the GE has a huge number, not a "not a number": two of them with the same
    // sign give full colour at every depth, two with different signs give full fog. Ordinary values stay as they are.
    auto fog_at = [&](uint32_t end, uint32_t slope, float z) {
      W(s, 0x1F, 1); W(s, 0xCD, end); W(s, 0xCE, slope); d3.prim = 3;
      interpret_draw(s, d3, Topology::Triangles, true, 512, 272, 0, 0, &k, &u, &fx, &ap);
      CHECK((u.flags[0] & F_FOG) != 0);
      const float f = (u.fog[0] + z) * u.fog[1];      // the shader's sum, before it is limited to 0..1
      CHECK(f == f && f - f == 0.f);                  // a finite number
      return f < 0.f ? 0.f : f > 1.f ? 1.f : f;
    };
    for (float z : {-1.f, -5000.f, -65535.f}) {
      CHECK(fog_at(0xFFC000, 0xFFC000, z) == 1.f);    // 0 / 0 twice, as OutRun 2006 sends it for its sky and sea
      CHECK(fog_at(0x7FC000, 0x7FC000, z) == 1.f && fog_at(0x7F8000, 0x7F8000, z) == 1.f && fog_at(0xFF8000, 0xFF8000, z) == 1.f);
      CHECK(fog_at(0x7F8000, 0xFF8000, z) == 0.f);
    }
    fog_at(0x45E808, 0x392116, -1000.f); CHECK(u.fog[0] == ge_float24(0x45E808) && u.fog[1] == ge_float24(0x392116));
    W(s, 0x1F, 0);
    CHECK(pipeline_key_hash(k) != 0);
  }
  // ---- GECORE-2: target formats, RMW routing, stencil = alpha, doubled alpha, alpha bounds, primitive bounds ----
  {
    for (unsigned psm = 0; psm < 4; psm++) for (unsigned v = 0; v < 65536; v += (psm == 3 ? 977 : 1)) {   // native -> RGBA8 -> native is the identity
      const uint32_t px = psm == 3 ? (v * 2654435761u) : v; uint8_t c[4]; psm_unpack(psm, px, c);
      const uint32_t back = psm_pack(psm, c); CHECK(back == (psm == 0 ? (px & 0xFFFF) : px));
    }
    auto W = [](NimbusGeState& s, unsigned op, uint32_t arg) { s.reg[op] = (op << 24) | (arg & 0xFFFFFF); };
    NimbusGeState s{}; NimbusGeDraw d{}; d.vtype = (7u << 2) | (2u << 7) | (1u << 23); d.prim = 6; d.texture_id = NIMBUS_GE_NONE;
    PipelineKey k; GeUniforms u; DrawFixed fx; ApproxCounters ap; TargetDesc td; td.has_depth = true;
    // ABS -> RMW, disjoint
    W(s, 0x21, 1); W(s, 0xDF, 5 << 8); interpret_draw(s, d, Topology::Triangles, td, 0, 0, &k, &u, &fx, &ap);
    CHECK(fx.rmw && fx.rmw_disjoint && k.rmw && !k.blend && ((u.rmw[0] >> 8) & 15) == 5 && (u.rmw[0] & RMW_BLEND) && ap.blend_abs == 1);
    // TTT 0x76 (2a / 1-2a): fixed function, doubled alpha in the shader output, alpha (stencil off) not written
    W(s, 0xDF, 6 | (7 << 4)); interpret_draw(s, d, Topology::Triangles, td, 0, 0, &k, &u, &fx, &ap);
    CHECK(!fx.rmw && k.blend && k.src == BF_ONE && k.dst == BF_ONE_MINUS_SRC_ALPHA && (u.flags[0] & F_PREMUL_2A) && (u.flags[0] & F_OUT_ALPHA_2A) && !(k.write_mask & 8));
    // 2*dstA factor -> RMW
    W(s, 0xDF, 2 | (8 << 4)); interpret_draw(s, d, Topology::Triangles, td, 0, 0, &k, &u, &fx, &ap); CHECK(fx.rmw && fx.rmw_disjoint);
    W(s, 0x21, 0);
    // partial pixel masks depend on the stored bits: 0x0F on a 4444 channel is no mask at all, 0xEF is partial
    td.psm = 2; W(s, 0xE8, 0x0F0F0F); interpret_draw(s, d, Topology::Triangles, td, 0, 0, &k, &u, &fx, &ap); CHECK(!fx.rmw && (k.write_mask & 7) == 7);
    W(s, 0xE8, 0xFFFFEF); interpret_draw(s, d, Topology::Triangles, td, 0, 0, &k, &u, &fx, &ap);
    // AOT precompile: the RMW key writes every channel; the channels the mask keeps whole (G, B here) are RMW_KEEP bits for the shader
    CHECK(fx.rmw && !fx.rmw_disjoint && fx.rmw_share != 0 && u.rmw[3] == 0xF0F0E0u && k.write_mask == 15 && ((u.rmw[0] >> RMW_KEEP_SHIFT) & 15) == 6);
    td.psm = 0; W(s, 0xE8, 0x000007); interpret_draw(s, d, Topology::Triangles, td, 0, 0, &k, &u, &fx, &ap); CHECK(!fx.rmw);   // 565 R stores bits 3-7 only
    td.psm = 3; W(s, 0xE8, 0x000007); interpret_draw(s, d, Topology::Triangles, td, 0, 0, &k, &u, &fx, &ap); CHECK(fx.rmw);
    W(s, 0xE8, 0);
    // logic ops: XOR -> RMW, CLEAR/SET/COPY_INVERTED stay fixed function
    W(s, 0x28, 1); W(s, 0xE6, 6); interpret_draw(s, d, Topology::Triangles, td, 0, 0, &k, &u, &fx, &ap); CHECK(fx.rmw && (u.rmw[0] & RMW_LOGIC) && ((u.rmw[0] >> 12) & 15) == 6);
    W(s, 0xE6, 15); interpret_draw(s, d, Topology::Triangles, td, 0, 0, &k, &u, &fx, &ap); CHECK(!fx.rmw && (u.flags[0] & F_OUT_ONE));
    W(s, 0x28, 0);
    // stencil = alpha: REPLACE writes the ref into alpha (F_ALPHA_SET), stencil off keeps alpha (no alpha write)
    W(s, 0x24, 1); W(s, 0xDC, 1 | (0x0E << 8) | (0xFF << 16)); W(s, 0xDD, 2 << 16); interpret_draw(s, d, Topology::Triangles, td, 0, 0, &k, &u, &fx, &ap);
    { float av; std::memcpy(&av, &u.extra[2], 4); CHECK((u.flags[0] & F_ALPHA_SET) && near(av * 255.f, 14.f, 1e-3f) && (k.write_mask & 8) && k.zpass == SO_REPLACE); }
    W(s, 0x21, 1); W(s, 0xDF, 2 | (3 << 4)); interpret_draw(s, d, Topology::Triangles, td, 0, 0, &k, &u, &fx, &ap);
    CHECK(fx.alpha_pass && !(u.flags[0] & F_ALPHA_SET));   // the colour factors read source alpha: alpha goes through a second pass
    PipelineKey ak; alpha_pass_key(k, &ak); CHECK(ak.write_mask == 8 && !ak.blend && ak.stencil == 0);
    td.psm = 2; W(s, 0xDD, 4 << 16); W(s, 0x21, 0); interpret_draw(s, d, Topology::Triangles, td, 0, 0, &k, &u, &fx, &ap);
    { float av; std::memcpy(&av, &u.extra[2], 4); CHECK(k.alpha_op == AM_INCR && near(av, 1.f / 15.f, 1e-6f) && ap.stencil_small_incr == 1); }
    td.psm = 3; W(s, 0x24, 0); interpret_draw(s, d, Topology::Triangles, td, 0, 0, &k, &u, &fx, &ap); CHECK(!(k.write_mask & 8));
    // exact 16-bit target: quantisation + blends through RMW; dither only there
    td.psm = 0; td.exact = true; W(s, 0x20, 1); interpret_draw(s, d, Topology::Triangles, td, 0, 0, &k, &u, &fx, &ap); CHECK((u.flags[0] & F_QUANT) && (u.flags[0] & F_DITHER) && u.rmw2[1] == 0);
    W(s, 0x21, 1); interpret_draw(s, d, Topology::Triangles, td, 0, 0, &k, &u, &fx, &ap); CHECK(fx.rmw && fx.rmw_disjoint);
    td.exact = false; const uint64_t b16 = ap.blend_16bit; interpret_draw(s, d, Topology::Triangles, td, 0, 0, &k, &u, &fx, &ap); CHECK(!fx.rmw && ap.blend_16bit == b16 + 1);
    W(s, 0x21, 0); W(s, 0x20, 0); td.psm = 3;
    // alpha bound: modulate RGBA = vertex * texture; replace RGBA = texture; no RGBA = vertex
    NimbusGeDraw dt = d; dt.texture_id = 0; W(s, 0xC9, 0 | 0x100); CHECK(alpha_bound(s, dt, 128, 255) == 128 && alpha_bound(s, dt, 128, 128) == 65);
    W(s, 0xC9, 3 | 0x100); CHECK(alpha_bound(s, dt, 255, 100) == 100); W(s, 0xC9, 0); CHECK(alpha_bound(s, dt, 77, 255) == 77);
    // primitive bounds (through mode)
    std::vector<GeVertex> V(3); V[0].pos[0] = 10; V[0].pos[1] = 20; V[1].pos[0] = 30; V[1].pos[1] = 25; V[2].pos[0] = 12; V[2].pos[1] = 40;
    const uint32_t I3[3] = {0, 1, 2}; std::vector<int32_t> bx; NimbusGeDraw dd = d; dd.prim = 3;
    CHECK(prim_bounds(s, dd, V.data(), I3, 3, 3, 0, &bx) && bx.size() == 4 && bx[0] == 9 && bx[1] == 19 && bx[2] == 31 && bx[3] == 41);
  }
  // ---- AOT precompile (plan step 3): the boot pipeline set and the rule that maps every draw onto it ----
  {
    constexpr BootCaps full{true, true}, nodual{true, false}, table{false, true}, table_nodual{false, false};
    // 2.2 ROWS-37: the five-variant set is unchanged (26 / 16 / 128 / 103); the fast rows come on top (one pipeline per row of the class)
    auto variant_keys = [](const BootCaps& c) { unsigned n = 0; for_each_boot_key(c, [&](const StaticKey& sk) { if (sk.variant < kVariantCount) n++; }); return n; };
    CHECK(variant_keys(full) == 26 && variant_keys(nodual) == 16 && variant_keys(table) == 128 && variant_keys(table_nodual) == 103);
    for (const BootCaps& c : {full, nodual, table, table_nodual}) {
      unsigned rows = 0; for_each_boot_key(c, [&](const StaticKey& sk) { if (sk.variant >= kVariantCount) rows++; });
      CHECK(rows + variant_keys(c) == boot_draw_pipelines(c));
      std::printf("  fast rows (kRows %u in all) built for blend %s dual %d: %u\n", kRowCount, c.dynamic_blend ? "per-draw" : "table", int(c.dual), rows);
      // every row of the class is REACHED: a draw of the row's shape, static class and blend entry resolves to exactly the row's pipeline
      for (unsigned i = 0; i < kRowCount; i++) {
        if (!row_for(i, c)) continue;
        const RowUse& x = kRows[i]; PipelineKey k; k.topology = x.topology; k.has_depth = x.has_depth; k.rmw = x.program == uint8_t(Program::Rmw); k.dual = x.program == uint8_t(Program::Dual);
        if (!c.dynamic_blend && !k.rmw) { const BlendTuple t = (k.dual ? kDualBlends : kMainBlends)[x.blend].t; k.blend = t.enabled; k.blend_op = t.op; k.src = t.src; k.dst = t.dst; k.alpha_op = t.alpha; k.write_mask = t.mask; }
        StaticKey sk; const bool ok = resolve_static(k, x.flags, x.tfn == 8 ? 0u : x.tfn, c, &sk);
        CHECK(ok && sk.variant >= kVariantCount && in_boot_set(sk, c));
        if (ok && sk.variant >= kVariantCount) { const RowUse& y = kRows[sk.variant - kVariantCount]; CHECK(y.flags == x.flags && y.tfn == x.tfn && y.topology == x.topology && y.has_depth == x.has_depth && y.program == x.program); }
      }
    }
    static_assert(&fastrows::active_rows_for_game("NPHG00087") == &fastrows::kBleachRows);
    static_assert(&fastrows::active_rows_for_game("NPJH50107") == &fastrows::kGvgRows);
    for (auto id : {"ULUS10537","ULUS10234","ULUS10081","UCES00422"})
      CHECK(&fastrows::active_rows_for_game(id) == &fastrows::kLegacyRows);
    // FASTROWS (GvG exact rows, ge_fast_rows_data.hpp): every harvested row is BUILDABLE on its device class: row_key()
    // resolves to the row's own static class, blend entry included. Regression (d58 harvest): build_row_pipelines
    // rebuilt the key without blend state, resolved entry 0 on the fixed-blend phones, and built 0 of their rows.
    for (const auto& cc : {std::pair{full, fastrows::kDesktop}, std::pair{table, fastrows::kAdreno}, std::pair{table_nodual, fastrows::kMali}}) {
      unsigned built = 0, eligible = 0;
      for (const fastrows::ExactUse& r : fastrows::kGvgHarvestedRows) {
        if (!fastrows::supported(r, cc.first, cc.second)) continue;
        eligible++;
        StaticKey sk; const bool ok = resolve_static(fastrows::row_key(r, cc.first), r.shape.words[1], r.shape.words[3], cc.first, &sk);
        CHECK(ok && sk.topology == r.topology && sk.has_depth == r.has_depth && sk.program == r.program && sk.blend == r.blend);
        if (ok && sk.blend == r.blend) { built++; CHECK(fastrows::exact_row(fastrows::kGvgRows, fastrows::Use{r.shape, sk.topology, sk.has_depth, sk.program, sk.blend}, cc.first, cc.second).has_value()); }
      }
      std::printf("  GvG exact rows buildable for blend %s dual %d (class %u): %u of %u\n", cc.first.dynamic_blend ? "per-draw" : "table", int(cc.first.dual), unsigned(cc.second), built, eligible);
      CHECK(eligible > 0 && built == eligible);
    }
    // a draw whose shape no row lists keeps its variant (the 2.0 rule)
    { PipelineKey k; StaticKey sk; CHECK(resolve_static(k, F_THROUGH | F_HAS_COLOR | (1u << 30) | (1u << 29), 0, full, &sk) && sk.variant < kVariantCount); }
    std::printf("boot draw pipelines: per-draw blend + dual %u, per-draw blend %u, blend table + dual %u, blend table %u (main table %u entries, dual table %u)\n",
                boot_draw_pipelines(full), boot_draw_pipelines(nodual), boot_draw_pipelines(table), boot_draw_pipelines(table_nodual), kMainBlendCount, kDualBlendCount);
    CHECK(boot_draw_pipelines(table) + 12 <= 300 && boot_draw_pipelines(table_nodual) + 12 <= 300 && boot_draw_pipelines(full) + 12 <= 300 && boot_draw_pipelines(nodual) + 12 <= 300);   // The specialized row budget is 300 pipelines per device class.
    // no table entry twice; every entry has the generic variant; every clear mask resolves in every class
    for (unsigned i = 0; i < kMainBlendCount; i++) { CHECK(kMainBlends[i].variants & 1); for (unsigned j = i + 1; j < kMainBlendCount; j++) CHECK(!(kMainBlends[i].t == kMainBlends[j].t)); }
    for (unsigned i = 0; i < kDualBlendCount; i++) { CHECK(kDualBlends[i].variants & 1); for (unsigned j = i + 1; j < kDualBlendCount; j++) CHECK(!(kDualBlends[i].t == kDualBlends[j].t)); }
    for (const BootCaps& caps : {full, nodual, table, table_nodual}) {
      // every key the enumeration yields is unique and in the set; the RMW program exists for every class
      std::vector<uint32_t> ids; for_each_boot_key(caps, [&](const StaticKey& sk) { ids.push_back(static_key_id(sk)); CHECK(in_boot_set(sk, caps)); });
      std::sort(ids.begin(), ids.end()); CHECK(std::adjacent_find(ids.begin(), ids.end()) == ids.end()); CHECK(ids.size() == boot_draw_pipelines(caps));
      for (uint8_t topo = 0; topo < 3; topo++) for (uint8_t depth = 0; depth < 2; depth++) {
        PipelineKey rk; rk.topology = topo; rk.has_depth = depth; rk.rmw = 1; StaticKey sk; CHECK(resolve_static(rk, 0, 0, caps, &sk) && sk.program == uint8_t(Program::Rmw));
        for (unsigned flags = 1; flags < 8; flags++) { PipelineKey ck; interpret_clear(flags, depth != 0, &ck); ck.topology = topo; CHECK(resolve_static(ck, F_THROUGH | F_CLEAR | F_HAS_COLOR, 0, caps, &sk)); }
      }
      // THE RULE: sweep the registers that reach the pipeline key (blend on/off x 11 x 11 factors x 6 ops, fix colours, stencil on/off x
      // 6 zpass ops x funcs, pixel masks, logic ops, depth test, cull, target formats, depth attachment, topology, textured / tfunc):
      // every draw either is an RMW draw or every pass plan_draw() can give it resolves to a boot pipeline. No register value is left
      // without a pipeline on any device class.
      auto W = [](NimbusGeState& st, unsigned op, uint32_t arg) { st.reg[op] = (op << 24) | (arg & 0xFFFFFF); };
      uint64_t draws = 0, rmw = 0, forced = 0, unresolved = 0; std::mt19937 rng(20261110u);
      const uint32_t masks[] = {0x000000, 0xFFFFFF, 0x0000FF, 0x00FF00, 0xFF0000, 0x00FFFF, 0x0F0F0F, 0x000001};
      const uint32_t fixes[] = {0x000000, 0xFFFFFF, 0x808080};
      for (int abe = 0; abe < 2; abe++) for (unsigned sf = 0; sf < (abe ? 11u : 1u); sf++) for (unsigned df = 0; df < (abe ? 11u : 1u); df++) for (unsigned op = 0; op < (abe ? 6u : 1u); op++)
        for (int ste = 0; ste < 2; ste++) for (unsigned zp = 0; zp < (ste ? 6u : 1u); zp++) for (unsigned topo = 0; topo < 3; topo++) for (int depth = 0; depth < 2; depth++) {
          NimbusGeState st{}; NimbusGeDraw d{}; d.vtype = (7u << 2) | (2u << 7) | (1u << 23); d.prim = topo == 0 ? 3 : topo == 1 ? 1 : 0;
          const bool textured = (rng() & 1) != 0; d.texture_id = textured ? 0 : NIMBUS_GE_NONE;
          W(st, 0x21, uint32_t(abe)); W(st, 0xDF, sf | (df << 4) | (op << 8)); W(st, 0xE0, fixes[rng() % 3]); W(st, 0xE1, fixes[rng() % 3]);
          W(st, 0x24, uint32_t(ste)); W(st, 0xDC, (rng() % 8) | (0x35u << 8) | (0xFFu << 16)); W(st, 0xDD, (rng() % 6) | ((rng() % 6) << 8) | (zp << 16));
          W(st, 0xE8, masks[rng() % 8]); W(st, 0xE9, (rng() % 4 == 0) ? 0xFF : (rng() % 4 == 1) ? 0x0F : 0);
          if (rng() % 5 == 0) { W(st, 0x28, 1); W(st, 0xE6, rng() % 16); }
          if (rng() % 2) { W(st, 0x23, 1); W(st, 0xDE, rng() % 8); W(st, 0xE7, rng() % 2); }
          if (rng() % 3 == 0) { W(st, 0x1D, 1); W(st, 0x9B, rng() % 2); }
          W(st, 0xC9, (rng() % 5) | 0x100);
          TargetDesc td; td.has_depth = depth != 0; td.psm = rng() % 4; td.exact = (rng() % 4) == 0; td.caps = caps;
          PipelineKey k; GeUniforms u; DrawFixed fx; ApproxCounters ap;
          interpret_draw(st, d, Topology(topo), td, textured ? 64 : 0, textured ? 64 : 0, &k, &u, &fx, &ap);
          if (fx.skip) continue;
          draws++; StaticKey sk;
          if (fx.rmw) { rmw++; forced += ap.rmw_no_pipeline; if (!resolve_static(k, u.flags[0], u.flags[2], caps, &sk)) unresolved++; CHECK(k.rmw && k.write_mask == 15); continue; }
          CHECK(ap.rmw_no_pipeline == 0);
          for (int above = 0; above < (fx.alpha_half ? 2 : 1); above++) {
            DrawPlan plan; plan_draw(k, fx, u.flags[0], above != 0, caps, &plan);
            if (!resolve_static(plan.colour, u.flags[0], u.flags[2], caps, &sk)) unresolved++;
            if (plan.alpha_pass && !resolve_static(plan.alpha, u.flags[0], u.flags[2], caps, &sk)) unresolved++;
            CHECK(!plan.dual || caps.dual);
          }
        }
      std::printf("  caps blend %s dual %d: %llu draws swept, %llu RMW (%llu because the blend state has no boot pipeline), unresolved %llu\n", caps.dynamic_blend ? "per-draw" : "table",
                  int(caps.dual), (unsigned long long)draws, (unsigned long long)rmw, (unsigned long long)forced, (unsigned long long)unresolved);
      CHECK(unresolved == 0); CHECK(draws > 5000);
      if (caps.dynamic_blend) CHECK(forced == 0);   // with per-draw blend state nothing is ever rerouted
    }
    // the variant of a draw: textured by texture function, untextured (clear too), the generic one otherwise
    CHECK(variant_of(F_TEXTURED, 0) == Variant::Modulate && variant_of(F_TEXTURED, 3) == Variant::Replace && variant_of(F_TEXTURED, 4) == Variant::Add);
    CHECK(variant_of(F_TEXTURED, 1) == Variant::Generic && variant_of(F_TEXTURED, 2) == Variant::Generic && variant_of(F_CLEAR | F_THROUGH, 0) == Variant::Untextured);
    // canonical blend tuples: a masked-out channel's blend does not matter; SET is a plain replace; blend ONE, ZERO is "off"
    { PipelineKey a, b; a.blend = 1; a.src = BF_SRC_ALPHA; a.dst = BF_ONE; a.write_mask = 8; b.write_mask = 8; CHECK(blend_tuple(a) == blend_tuple(b));
      a = PipelineKey{}; b = PipelineKey{}; a.alpha_op = AM_SET; CHECK(blend_tuple(a) == blend_tuple(b));
      a = PipelineKey{}; a.alpha_op = AM_INVERT; a.write_mask = 7; b = PipelineKey{}; b.write_mask = 7; CHECK(blend_tuple(a) == blend_tuple(b)); CHECK(blend_tuple(a).enabled == 0);
      a = PipelineKey{}; a.blend = 1; a.src = BF_ONE; a.dst = BF_ZERO; CHECK(blend_tuple(a).enabled == 0); }
  }
  // 2D pictures cut out of a texture: which part each one shows and how far inside it the finer samples stay (ge_edges.cpp)
  {
    struct Frame {
      std::vector<GeVertex> v; std::vector<uint32_t> i; std::vector<PieceDraw> d;
      void draw(const std::vector<std::array<float, 4>>& corners, const std::vector<uint32_t>& order, uint32_t texture = 1, uint32_t target = 0) {
        const uint32_t v0 = uint32_t(v.size()), i0 = uint32_t(i.size());
        for (auto& c : corners) { GeVertex g{}; g.pos[0] = c[0]; g.pos[1] = c[1]; g.uv[0] = c[2]; g.uv[1] = c[3]; v.push_back(g); }
        for (uint32_t k : order) i.push_back(v0 + k);
        d.push_back({v0, uint32_t(corners.size()), i0, uint32_t(order.size()), texture, target});
      }
      void quad(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1, uint32_t texture = 1, uint32_t target = 0) {
        draw({{x0, y0, u0, v0}, {x1, y0, u1, v0}, {x0, y1, u0, v1}, {x1, y1, u1, v1}}, {0, 1, 2, 2, 1, 3}, texture, target); }
      void mark() { mark_piece_edges(d.data(), d.size(), v, i); }
      bool is(size_t first, size_t count, std::array<float, 8> w) const {
        for (size_t k = first; k < first + count; k++) for (int c = 0; c < 8; c++) if (v[k].w[c] != w[size_t(c)]) {
          std::printf("  vertex %zu: %g %g %g %g | %g %g %g %g\n", k, v[k].w[0], v[k].w[1], v[k].w[2], v[k].w[3], v[k].w[4], v[k].w[5], v[k].w[6], v[k].w[7]); return false; }
        return true;
      }
    };
    const std::array<float, 8> none{}, letter{8, 16, 16, 24, .5f, .5f, .5f, .5f};
    { Frame f; f.quad(100, 50, 108, 58, 8, 16, 16, 24); f.mark(); CHECK(f.is(0, 4, letter)); }                       // a letter at its own size
    { Frame f; f.quad(100, 50, 108, 58, 16, 24, 8, 16); f.mark(); CHECK(f.is(0, 4, letter)); }                       // mirrored both ways
    { Frame f; f.draw({{0, 0, 8, 16}, {0, 8, 16, 16}, {8, 0, 8, 24}, {8, 8, 16, 24}}, {0, 1, 2, 2, 1, 3}); f.mark(); CHECK(f.is(0, 4, letter)); }   // u runs down
    { Frame f; f.draw({{100, 50, 8, 16}, {108, 50, 16, 16}, {108, 58, 16, 24}, {100, 58, 8, 24}}, {0, 1, 2, 0, 2, 3}); f.mark(); CHECK(f.is(0, 4, letter)); }   // a fan
    { Frame f; f.draw({{100, 50, 8, 16}, {108, 50, 16, 16}, {100, 58, 8, 24}, {108, 50, 16, 16}, {108, 58, 16, 24}, {100, 58, 8, 24}}, {0, 1, 2, 3, 4, 5}); f.mark(); CHECK(f.is(0, 6, letter)); }   // a list
    // two letters in one strip, joined by triangles without area
    { Frame f; f.draw({{0, 0, 0, 0}, {8, 0, 8, 0}, {0, 8, 0, 8}, {8, 8, 8, 8}, {20, 0, 32, 0}, {28, 0, 40, 0}, {20, 8, 32, 8}, {28, 8, 40, 8}},
                       {0, 1, 2, 2, 1, 3, 2, 3, 3, 3, 3, 4, 3, 4, 4, 4, 4, 5, 4, 5, 6, 6, 5, 7}); f.mark();
      CHECK(f.is(0, 4, {0, 0, 8, 8, .5f, .5f, .5f, .5f})); CHECK(f.is(4, 4, {32, 0, 40, 8, .5f, .5f, .5f, .5f})); }
    // drawn at twice and at half its size, and between pixels: never further inside than the PSP's own outermost pixel, half a texel at most
    { Frame f; f.quad(0, 0, 16, 16, 8, 16, 16, 24); f.mark(); CHECK(f.is(0, 4, {8, 16, 16, 24, .25f, .25f, .25f, .25f})); }
    { Frame f; f.quad(0, 0, 4, 4, 8, 16, 16, 24); f.mark(); CHECK(f.is(0, 4, letter)); }
    { Frame f; f.quad(0.25f, 0.5f, 8.25f, 8.5f, 8, 16, 16, 24); f.mark(); CHECK(f.is(0, 4, {8, 16, 16, 24, .25f, 0, .5f, .5f})); }
    { Frame f; f.quad(0.6f, 0, 1.4f, 8, 8, 16, 16, 24); f.mark(); CHECK(f.is(0, 4, {8, 16, 16, 24, 0, .5f, 0, .5f})); }   // no pixel centre across it: that way nothing is kept
    // one picture in strips, in tiles and as one strip of triangles: only its outer sides end
    { Frame f; for (int k = 0; k < 3; k++) f.quad(float(16 * k), 0, float(16 * k + 16), 8, float(16 * k), 0, float(16 * k + 16), 8); f.mark();
      CHECK(f.is(0, 4, {0, 0, 16, 8, .5f, .5f, 0, .5f})); CHECK(f.is(4, 4, {16, 0, 32, 8, 0, .5f, 0, .5f})); CHECK(f.is(8, 4, {32, 0, 48, 8, 0, .5f, .5f, .5f})); }
    { Frame f; for (int k = 0; k < 4; k++) { const float x = float(16 * (k & 1)), y = float(16 * (k >> 1)); f.quad(x, y, x + 16, y + 16, x, y, x + 16, y + 16); } f.mark();
      CHECK(f.is(0, 4, {0, 0, 16, 16, .5f, .5f, 0, 0})); CHECK(f.is(12, 4, {16, 16, 32, 32, 0, 0, .5f, .5f})); }
    { Frame f; f.draw({{0, 0, 0, 0}, {0, 8, 0, 8}, {16, 0, 16, 0}, {16, 8, 16, 8}, {32, 0, 32, 0}, {32, 8, 32, 8}}, {0, 1, 2, 2, 1, 3, 2, 3, 4, 4, 3, 5}); f.mark(); CHECK(f.is(0, 6, {0, 0, 32, 8, .5f, .5f, .5f, .5f})); }
    // side by side on the screen but not in the texture, or in another texture, or on another target: every side ends
    { Frame f; f.quad(0, 0, 8, 8, 0, 0, 8, 8); f.quad(8, 0, 16, 8, 40, 0, 48, 8); f.mark(); CHECK(f.is(0, 4, {0, 0, 8, 8, .5f, .5f, .5f, .5f})); CHECK(f.is(4, 4, {40, 0, 48, 8, .5f, .5f, .5f, .5f})); }
    { Frame f; f.quad(0, 0, 8, 8, 0, 0, 8, 8, 1); f.quad(8, 0, 16, 8, 8, 0, 16, 8, 2); f.mark(); CHECK(f.is(0, 4, {0, 0, 8, 8, .5f, .5f, .5f, .5f})); }
    { Frame f; f.quad(0, 0, 8, 8, 0, 0, 8, 8, 1, 0); f.quad(8, 0, 16, 8, 8, 0, 16, 8, 1, 1); f.mark(); CHECK(f.is(0, 4, {0, 0, 8, 8, .5f, .5f, .5f, .5f})); }
    // a picture made of one half and its mirror image: the texture turns back at the seam, so it ends there
    { Frame f; f.quad(0, 0, 8, 8, 8, 16, 16, 24); f.quad(8, 0, 16, 8, 16, 16, 8, 24); f.mark(); CHECK(f.is(0, 8, letter)); }
    // no rectangle: a slanted one, a turned one, a triangle, and a rectangle that shares its corners with a triangle
    { Frame f; f.draw({{0, 0, 0, 0}, {8, 0, 8, 0}, {2, 8, 0, 8}, {10, 8, 8, 8}}, {0, 1, 2, 2, 1, 3}); f.mark(); CHECK(f.is(0, 4, none)); }
    { Frame f; f.draw({{8, 0, 0, 0}, {16, 8, 8, 0}, {0, 8, 0, 8}, {8, 16, 8, 8}}, {0, 1, 2, 2, 1, 3}); f.mark(); CHECK(f.is(0, 4, none)); }
    { Frame f; f.draw({{0, 0, 0, 0}, {8, 0, 8, 0}, {0, 8, 0, 8}}, {0, 1, 2}); f.mark(); CHECK(f.is(0, 3, none)); }
    { Frame f; f.draw({{0, 0, 0, 0}, {8, 0, 8, 0}, {0, 8, 0, 8}, {8, 8, 8, 8}, {20, 9, 20, 9}}, {0, 1, 2, 2, 1, 3, 1, 3, 4}); f.mark(); CHECK(f.is(0, 5, none)); }
    { Frame f; f.draw({{0, 0, 0, 0}, {8, 0, 8, 0}, {0, 8, 0, 8}, {8, 8, 9, 8}}, {0, 1, 2, 2, 1, 3}); f.mark(); CHECK(f.is(0, 4, none)); }   // the texture is not along the axes
    { Frame f; f.draw({{0, 0, 0, 0}, {8, 0, 8, 0}, {0, 8, 0, 8}, {8, 8, 8, 8}}, {0, 1, 2, 0, 1, 2}); f.mark(); CHECK(f.is(0, 4, none)); }     // the same half twice
    { Frame f; const float nan = std::nanf(""); f.quad(nan, 0, 8, 8, 0, 0, 8, 8); f.quad(0, 0, 8, nan, 0, 0, 8, 8); f.mark(); CHECK(f.is(0, 8, none)); }
    { Frame f; f.mark(); CHECK(f.v.empty()); }
    // random letters and tiles: a sample at a PSP pixel centre is never moved, so 1x and the centre of every bigger pixel read what they read before
    std::mt19937 rng(20261222u); unsigned moved = 0, marked = 0;
    for (int round = 0; round < 400; round++) {
      Frame f; struct Q { float x0, y0, x1, y1, u0, v0, u1, v1; }; std::vector<Q> qs;
      for (int k = 0; k < 24; k++) {
        auto at = [&](unsigned n) { return float(rng() % n) + (rng() % 3 ? 0.f : float(rng() % 16) / 16.f); };
        Q q{}; q.x0 = at(200); q.y0 = at(100); q.x1 = q.x0 + 1 + at(40); q.y1 = q.y0 + 1 + at(40); q.u0 = at(200); q.v0 = at(200); q.u1 = q.u0 + at(60); q.v1 = q.v0 + at(60);
        if (rng() % 4 == 0) std::swap(q.u0, q.u1);
        if (k && rng() % 3 == 0) { const Q& p = qs.back(); const float w = q.x1 - q.x0; q.y0 = p.y0; q.y1 = p.y1; q.v0 = p.v0; q.v1 = p.v1; q.x0 = p.x1; q.x1 = q.x0 + w; q.u0 = p.u1; q.u1 = q.u0 + w; }   // carries the last one on
        qs.push_back(q); f.quad(q.x0, q.y0, q.x1, q.y1, q.u0, q.v0, q.u1, q.v1);
      }
      f.mark();
      for (size_t k = 0; k < qs.size(); k++) {
        const Q& q = qs[k]; const float* w = f.v[k * 4].w; marked += w[4] != 0 || w[5] != 0 || w[6] != 0 || w[7] != 0;
        for (float x = std::floor(q.x0) + .5f; x < q.x1; x += 1.f) if (x >= q.x0) { const float u = q.u0 + (q.u1 - q.u0) * (x - q.x0) / (q.x1 - q.x0); if (w[2] > w[0] && (u < w[0] + w[4] - 1e-3f || u > w[2] - w[6] + 1e-3f)) moved++; }
        for (float y = std::floor(q.y0) + .5f; y < q.y1; y += 1.f) if (y >= q.y0) { const float v = q.v0 + (q.v1 - q.v0) * (y - q.y0) / (q.y1 - q.y0); if (w[3] > w[1] && (v < w[1] + w[5] - 1e-3f || v > w[3] - w[7] + 1e-3f)) moved++; }
        for (int c = 4; c < 8; c++) CHECK(w[c] >= 0.f && w[c] <= .5f);
      }
    }
    CHECK(moved == 0); CHECK(marked > 5000);
    std::printf("  2D pieces: %u of 9600 random ones marked, %u samples at PSP pixel centres moved\n", marked, moved);
  }
  std::printf("gecore_cpu_tests: %d checks, %d failures\n", g_checks, g_fail);
  return g_fail ? 1 : 0;
}
