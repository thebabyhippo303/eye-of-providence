// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// Synthetic GE scenes (see gecore_scenes.hpp). Command encodings follow pspgu.h / the decoder lane's test helpers; the
// expected pixels are computed here independently of the renderer and of tex_decode.c.
#include "nimbus_ge_texdec.h"  // 2.0 GS B3: nge_tex_hash_texels for the NPOT scene
#include "gecore_scenes.hpp"
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>
#include "gecap.h"
#include "ge_test_util.h"
#include "ge_xxh64.h"

namespace {
// opcodes not in ge_test_util.h
enum : unsigned {
  O_LTE = 0x17, O_LTE0 = 0x18, O_BCE = 0x1D, O_FGE = 0x1F, O_ABE = 0x21, O_ATE = 0x22, O_ZTE = 0x23, O_STE = 0x24, O_CTE = 0x27,
  O_XSCALE = 0x42, O_YSCALE = 0x43, O_ZSCALE = 0x44, O_XPOS = 0x45, O_YPOS = 0x46, O_ZPOS = 0x47, O_OFFX = 0x4C, O_OFFY = 0x4D,
  O_SHADE = 0x50, O_CMAT = 0x53, O_EMC = 0x54, O_AMC = 0x55, O_DMC = 0x56, O_SMC = 0x57, O_AMA = 0x58, O_ALC = 0x5C, O_ALA = 0x5D,
  O_LT0 = 0x5F, O_LXP0 = 0x63, O_ALC0 = 0x8F, O_DLC0 = 0x90, O_SLC0 = 0x91, O_FFACE = 0x9B, O_TFLT = 0xC6, O_TWRAP = 0xC7,
  O_TFUNC = 0xC9, O_TEC = 0xCA, O_FFAR = 0xCD, O_FDIST = 0xCE, O_FCOL = 0xCF, O_CTST = 0xD8, O_CREF = 0xD9, O_CMSK = 0xDA,
  O_ATST = 0xDB, O_STST = 0xDC, O_SOP = 0xDD, O_ZTST = 0xDE, O_ALPHA = 0xDF, O_SFIX = 0xE0, O_DFIX = 0xE1, O_ZMSK = 0xE7,
  O_PMSKC = 0xE8, O_PMSKA = 0xE9, O_DTE = 0x20, O_LOE = 0x28, O_LOP = 0xE6, O_DTH0 = 0xE2, O_TBIAS = 0xC8, O_TMODE = 0xC2
};
uint32_t f24(float f) { uint32_t b; std::memcpy(&b, &f, 4); return b >> 8; }
uint32_t rgb24(int r, int g, int b) { return uint32_t(r & 255) | (uint32_t(g & 255) << 8) | (uint32_t(b & 255) << 16); }
uint32_t abgr(int r, int g, int b, int a = 255) { return rgb24(r, g, b) | (uint32_t(a & 255) << 24); }

struct V { float w[8] = {0}; float uv[2] = {0, 0}; uint32_t col = 0xFFFFFFFF; float n[3] = {0, 0, 0}; float p[3] = {0, 0, 0}; };
V vt(float x, float y, float z, uint32_t col, float u = 0, float v = 0) { V o; o.p[0] = x; o.p[1] = y; o.p[2] = z; o.col = col; o.uv[0] = u; o.uv[1] = v; return o; }

constexpr uint32_t DISP = 0x04000000u, ZBUF = 0x04088000u, OFFS = 0x04150000u;

struct Builder {
  TMem m; Asm a; GecapWriter* w = nullptr; NgeDecoder* d = nullptr; NgeOptions o{};
  uint32_t heap = 0x08100000u, list_at = 0x08001000u; uint64_t seq = 0; GeScene* sc;
  Builder(GeScene* s, const std::string& path, bool patches = false) : sc(s) {
    tm_init(&m); std::memset(&o, 0, sizeof o); o.patch_passthrough = patches ? 1 : 0;
    w = gecap_open(path.c_str()); gecap_set_options(w, &o);
    NgeMem real = tm_mem(&m); NgeMem cm = gecap_wrap_mem(w, &real); d = nge_dec_create(&cm, &o); nge_dec_reset_state(d);
    s->gecap = path;
  }
  ~Builder() { nge_dec_destroy(d); gecap_close(w); tm_free(&m); }
  uint32_t put(const void* p, size_t n, unsigned align = 16) { heap = (heap + align - 1) & ~(align - 1); tm_put(&m, heap, p, uint32_t(n)); const uint32_t at = heap; heap += uint32_t(n); return at; }
  void c(unsigned op, uint32_t arg) { emit(&a, C(op, arg)); }
  void begin() { asm_init(&a, list_at); c(OP_BASE, 0x080000); }
  void end(uint32_t display_fb = DISP, uint32_t stride = 512, uint32_t psm = 3) {
    c(OP_FINISH, 0); c(OP_END, 0); asm_load(&a, &m);
    gecap_frame_begin(w, d, seq, 100 + seq, 0, nullptr, 0);
    gecap_op_enqueue(w, uint32_t(1 + seq), list_at, 0, 0, 0); NgeList l; nge_list_init(&l, uint32_t(1 + seq), list_at, 0); nge_dec_run(d, &l);
    gecap_op_display(w, display_fb, stride, psm, 100 + seq); nge_dec_display(d, display_fb, stride, psm, 100 + seq);
    size_t n = 0; void* f = nge_dec_seal(d, 0, 100 + seq, seq, &n);
    gecap_frame_end(w, 0, 100 + seq, seq, f, n);
    const auto* h = static_cast<const NimbusGeFrameHeader*>(f); sc->unsupported += h->unsupported;
    sc->frames.emplace_back(static_cast<uint8_t*>(f), static_cast<uint8_t*>(f) + n); sc->digests.push_back(nge_xxh64(f, n, 0));
    std::free(f); asm_free(&a); list_at += 0x20000; seq++;
  }
  // targets
  void fb(uint32_t addr, unsigned stride, unsigned psm, uint32_t zaddr = 0, unsigned zstride = 0, unsigned w = 480, unsigned h = 272) {
    c(OP_FBP, addr & 0xFFFFFF); c(OP_FBW, ((addr >> 24) & 0xFF) << 16 | stride); c(OP_PSM, psm);
    c(OP_ZBP, zaddr & 0xFFFFFF); c(OP_ZBW, zstride ? (((zaddr >> 24) & 0xFF) << 16 | zstride) : 0);
    c(OP_SCISSOR1, 0); c(OP_SCISSOR2, (w - 1) | ((h - 1) << 10));
  }
  void display_target() { fb(DISP, 512, 3, ZBUF, 512); }
  // vertices
  std::vector<uint8_t> pack(uint32_t vtype, const std::vector<V>& vs) {
    NgeVtxLayout L; nge_vtx_layout(vtype, &L); std::vector<uint8_t> out(vs.size() * L.size, 0);
    auto put_comp = [&](uint8_t* p, unsigned fmt, float v, bool raw, bool is_unsigned) {
      if (fmt == 3) { std::memcpy(p, &v, 4); return; }
      if (fmt == 1) { const float s = raw ? 1.f : 128.f; const int x = int(std::lround(v * s)); if (is_unsigned) p[0] = uint8_t(x); else p[0] = uint8_t(int8_t(x)); return; }
      const float s = raw ? 1.f : 32768.f; long x = std::lround(v * s); if (!is_unsigned) x = std::max(-32768l, std::min(32767l, x)); else x = std::max(0l, std::min(65535l, x));
      const uint16_t u = uint16_t(x); std::memcpy(p, &u, 2);
    };
    const unsigned esz[4] = {0, 1, 2, 4};
    for (size_t i = 0; i < vs.size(); i++) {
      uint8_t* b = out.data() + i * L.size; const V& v = vs[i];
      if (L.wfmt) for (unsigned k = 0; k < L.nweights; k++) put_comp(b + L.w_off + k * esz[L.wfmt], L.wfmt, v.w[k], false, true);
      if (L.tfmt) for (unsigned k = 0; k < 2; k++) put_comp(b + L.t_off + k * esz[L.tfmt], L.tfmt, v.uv[k], L.through, true);
      if (L.cfmt == 7) std::memcpy(b + L.c_off, &v.col, 4);
      else if (L.cfmt == 4) { const uint32_t c = v.col; const uint16_t s = uint16_t(((c & 255) >> 3) | (((c >> 8 & 255) >> 2) << 5) | (((c >> 16 & 255) >> 3) << 11)); std::memcpy(b + L.c_off, &s, 2); }
      if (L.nfmt) for (unsigned k = 0; k < 3; k++) put_comp(b + L.n_off + k * esz[L.nfmt], L.nfmt, v.n[k], false, false);
      for (unsigned k = 0; k < 3; k++) put_comp(b + L.p_off + k * esz[L.pfmt], L.pfmt, v.p[k], L.through, L.through && k == 2);
    }
    return out;
  }
  void prim(unsigned type, uint32_t vtype, const std::vector<V>& vs, const std::vector<uint16_t>* idx = nullptr, bool idx8 = false) {
    auto bytes = pack(vtype, vs); const uint32_t va = put(bytes.data(), bytes.size(), 4);
    c(OP_VTYPE, vtype); c(OP_VADDR, va & 0xFFFFFF);
    NgeVtxLayout L; nge_vtx_layout(vtype, &L);
    unsigned count = unsigned(vs.size() / (L.morph ? L.morph : 1));   // morph targets are consecutive copies of one vertex
    if (idx) {
      if (idx8) { std::vector<uint8_t> i8(idx->begin(), idx->end()); const uint32_t ia = put(i8.data(), i8.size(), 4); c(OP_IADDR, ia & 0xFFFFFF); }
      else { const uint32_t ia = put(idx->data(), idx->size() * 2, 4); c(OP_IADDR, ia & 0xFFFFFF); }
      count = unsigned(idx->size());
    }
    c(OP_PRIM, (type << 16) | count);
  }
  static constexpr uint32_t VT_SPR = VT_COL(7) | VT_POS(2) | VT_THROUGH;
  static constexpr uint32_t VT_TSPR = VT_TEX(2) | VT_COL(7) | VT_POS(2) | VT_THROUGH;
  void sprite(int x0, int y0, int x1, int y1, uint32_t col, int z = 0) { prim(P_SPRITES, VT_SPR, {vt(float(x0), float(y0), float(z), col), vt(float(x1), float(y1), float(z), col)}); }
  void tsprite(int x0, int y0, int x1, int y1, float u0, float v0, float u1, float v1, uint32_t col = 0xFFFFFFFF) {
    prim(P_SPRITES, VT_TSPR, {vt(float(x0), float(y0), 0, col, u0, v0), vt(float(x1), float(y1), 0, col, u1, v1)});
  }
  void clear(uint32_t col, int z, unsigned flags = 7) { c(OP_CLEAR, 1 | (flags << 8)); sprite(0, 0, 480, 272, col, z); c(OP_CLEAR, 0); }
  void texture(uint32_t addr, unsigned psm, unsigned lw, unsigned lh, unsigned bufw, bool swz = false) {
    c(OP_TBP0, addr & 0xFFFFFF); c(OP_TBW0, (((addr >> 24) & 0xF) << 16) | bufw); c(OP_TSIZE0, lw | (lh << 8)); c(OP_TPSM, psm); c(OP_TMODE, swz ? 1 : 0);
    c(O_TFLT, 0); c(O_TWRAP, 1 | (1 << 8)); c(OP_TME, 1);
  }
  // CLOAD counts 32-byte blocks: 8 entries of an 8888 palette, 16 of a 16-bit one
  void clut(uint32_t addr, unsigned cpsm, unsigned entries, unsigned shift = 0, unsigned mask = 0xFF, unsigned start = 0) {
    c(OP_CMODE, cpsm | (shift << 2) | (mask << 8) | (start << 16)); c(OP_CBP, addr & 0xFFFFFF); c(OP_CBPH, ((addr >> 24) & 0xF) << 16);
    c(OP_CLOAD, (entries * (cpsm == 3 ? 4u : 2u) + 31) / 32);
  }
  void mat(unsigned sel_op, unsigned data_op, const float* m, unsigned n) { c(sel_op, 0); for (unsigned i = 0; i < n; i++) c(data_op, f24(m[i])); }
  void setup3d() {
    const float I43[12] = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0}, I44[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    mat(OP_WMS, OP_WORLD, I43, 12); mat(OP_VMS, OP_VIEW, I43, 12); mat(OP_PMS, OP_PROJ, I44, 16);
    c(O_XSCALE, f24(240)); c(O_YSCALE, f24(-136)); c(O_ZSCALE, f24(-32000)); c(O_XPOS, f24(2048)); c(O_YPOS, f24(2048)); c(O_ZPOS, f24(32768));
    c(O_OFFX, (2048 - 240) << 4); c(O_OFFY, (2048 - 136) << 4); c(O_SHADE, 1);
  }
};
float nx(float px) { return px / 240.f - 1.f; }
float ny(float py) { return 1.f - py / 136.f; }
void chk(GeScene& s, const std::string& what, unsigned x, unsigned y, int r, int g, int b, int tol = 0) { s.checks.push_back({what, x, y, r, g, b, tol}); }

// independent texel expansion (NOTES-GE.md "Texture formats")
uint32_t e5(uint32_t v) { return (v << 3) | (v >> 2); }
uint32_t e6(uint32_t v) { return (v << 2) | (v >> 4); }
void c5650(uint16_t s, int out[3]) { out[0] = int(e5(s & 31)); out[1] = int(e6((s >> 5) & 63)); out[2] = int(e5(s >> 11)); }

GeScene scene_clear(const std::string& dir) {
  GeScene s; s.name = "clear"; Builder b(&s, dir + "/clear.gecap");
  b.begin(); b.display_target(); b.clear(abgr(16, 32, 48), 0); b.end();
  chk(s, "clear tl", 10, 10, 16, 32, 48); chk(s, "clear br", 479, 271, 16, 32, 48); chk(s, "clear mid", 240, 136, 16, 32, 48);
  return s;
}

GeScene scene_textures(const std::string& dir) {
  GeScene s; s.name = "textures"; Builder b(&s, dir + "/textures.gecap");
  b.begin(); b.display_target(); b.clear(abgr(0, 0, 0), 0);
  b.c(O_TFUNC, 3 | 0x100);
  auto texcheck = [&](const std::string& name, int x0, int y0, unsigned tw, unsigned th, unsigned px, const std::function<void(unsigned, unsigned, int*)>& expect) {
    for (unsigned ty = 0; ty < th; ty++) for (unsigned tx = 0; tx < tw; tx++) { int e[3]; expect(tx, ty, e); chk(s, name, unsigned(x0) + tx * px + px / 2, unsigned(y0) + ty * px + px / 2, e[0], e[1], e[2]); }
  };
  // a) 8888 16x16
  { std::vector<uint8_t> t(16 * 16 * 4); for (unsigned y = 0; y < 16; y++) for (unsigned x = 0; x < 16; x++) { uint8_t* p = &t[(y * 16 + x) * 4]; p[0] = uint8_t(x * 16); p[1] = uint8_t(y * 16); p[2] = 128; p[3] = 255; }
    const uint32_t at = b.put(t.data(), t.size()); b.texture(at, 3, 4, 4, 16); b.tsprite(16, 16, 80, 80, 0, 0, 16, 16);
    texcheck("8888", 16, 16, 16, 16, 4, [](unsigned x, unsigned y, int* e) { e[0] = int(x * 16); e[1] = int(y * 16); e[2] = 128; }); }
  // b) 5650
  { std::vector<uint16_t> t(256); for (unsigned i = 0; i < 256; i++) t[i] = uint16_t(i * 257u + 0x1234u);
    const uint32_t at = b.put(t.data(), t.size() * 2); b.texture(at, 0, 4, 4, 16); b.tsprite(96, 16, 160, 80, 0, 0, 16, 16);
    texcheck("5650", 96, 16, 16, 16, 4, [t](unsigned x, unsigned y, int* e) { c5650(t[y * 16 + x], e); }); }
  // c) 5551
  { std::vector<uint16_t> t(256); for (unsigned i = 0; i < 256; i++) t[i] = uint16_t((i * 997u + 77u) | 0x8000u);
    const uint32_t at = b.put(t.data(), t.size() * 2); b.texture(at, 1, 4, 4, 16); b.tsprite(176, 16, 240, 80, 0, 0, 16, 16);
    texcheck("5551", 176, 16, 16, 16, 4, [t](unsigned x, unsigned y, int* e) { const uint16_t v = t[y * 16 + x]; e[0] = int(e5(v & 31)); e[1] = int(e5((v >> 5) & 31)); e[2] = int(e5((v >> 10) & 31)); }); }
  // d) 4444
  { std::vector<uint16_t> t(256); for (unsigned i = 0; i < 256; i++) t[i] = uint16_t((i * 4099u + 5u) | 0xF000u);
    const uint32_t at = b.put(t.data(), t.size() * 2); b.texture(at, 2, 4, 4, 16); b.tsprite(256, 16, 320, 80, 0, 0, 16, 16);
    texcheck("4444", 256, 16, 16, 16, 4, [t](unsigned x, unsigned y, int* e) { const uint16_t v = t[y * 16 + x]; e[0] = int((v & 15) * 17); e[1] = int(((v >> 4) & 15) * 17); e[2] = int(((v >> 8) & 15) * 17); }); }
  // e) T4 + 8888 CLUT (low nibble = even texel)
  { std::vector<uint8_t> pal(16 * 4); for (unsigned i = 0; i < 16; i++) { pal[i * 4] = uint8_t(i * 17); pal[i * 4 + 1] = uint8_t(255 - i * 17); pal[i * 4 + 2] = uint8_t(i * 8); pal[i * 4 + 3] = 255; }
    std::vector<uint8_t> t(16 * 16 / 2); for (unsigned y = 0; y < 16; y++) for (unsigned x = 0; x < 16; x++) { const unsigned idx = (x + y * 3) & 15; uint8_t& by = t[(y * 16 + x) / 2]; by = uint8_t((x & 1) ? ((by & 0x0F) | (idx << 4)) : ((by & 0xF0) | idx)); }
    const uint32_t pa = b.put(pal.data(), pal.size()), at = b.put(t.data(), t.size());
    b.clut(pa, 3, 16); b.texture(at, 4, 4, 4, 16); b.tsprite(336, 16, 400, 80, 0, 0, 16, 16);
    texcheck("T4/8888", 336, 16, 16, 16, 4, [](unsigned x, unsigned y, int* e) { const unsigned i = (x + y * 3) & 15; e[0] = int(i * 17); e[1] = int(255 - i * 17); e[2] = int(i * 8); }); }
  // f) T8 32x16 SWIZZLED + 5650 CLUT (256 entries)
  { std::vector<uint16_t> pal(256); for (unsigned i = 0; i < 256; i++) pal[i] = uint16_t(i * 131u + 7u);
    std::vector<uint8_t> lin(32 * 16), swz(32 * 16); for (unsigned y = 0; y < 16; y++) for (unsigned x = 0; x < 32; x++) lin[y * 32 + x] = uint8_t(x * 7 + y * 13);
    for (unsigned y = 0; y < 16; y++) for (unsigned x = 0; x < 32; x++) { const unsigned bx = x / 16, by = y / 8; swz[(by * 2 + bx) * 128 + (y % 8) * 16 + x % 16] = lin[y * 32 + x]; }
    const uint32_t pa = b.put(pal.data(), pal.size() * 2), at = b.put(swz.data(), swz.size());
    b.clut(pa, 0, 256); b.texture(at, 5, 5, 4, 32, true); b.tsprite(16, 96, 144, 160, 0, 0, 32, 16);
    texcheck("T8swz/5650", 16, 96, 32, 16, 4, [pal, lin](unsigned x, unsigned y, int* e) { c5650(pal[lin[y * 32 + x]], e); }); }
  // g) T8 + 8888 CLUT with CMODE mask 0x0F and start 1 (entries 16..31)
  { std::vector<uint8_t> pal(32 * 4); for (unsigned i = 0; i < 32; i++) { pal[i * 4] = uint8_t(i * 8); pal[i * 4 + 1] = uint8_t(i < 16 ? 0 : 200); pal[i * 4 + 2] = uint8_t(255 - i * 8); pal[i * 4 + 3] = 255; }
    std::vector<uint8_t> t(16 * 16); for (unsigned i = 0; i < 256; i++) t[i] = uint8_t(i * 37u);
    const uint32_t pa = b.put(pal.data(), pal.size()), at = b.put(t.data(), t.size());
    b.clut(pa, 3, 32, 0, 0x0F, 1); b.texture(at, 5, 4, 4, 16); b.tsprite(176, 96, 240, 160, 0, 0, 16, 16);
    texcheck("T8/mask/start", 176, 96, 16, 16, 4, [t](unsigned x, unsigned y, int* e) { const unsigned i = ((t[y * 16 + x] & 0x0F) | 0x10); e[0] = int(i * 8); e[1] = 200; e[2] = int(255 - i * 8); }); }
  b.c(OP_TME, 0); b.end();
  return s;
}

GeScene scene_tris3d(const std::string& dir) {
  GeScene s; s.name = "tris3d"; Builder b(&s, dir + "/tris3d.gecap");
  b.begin(); b.display_target(); b.clear(abgr(20, 20, 20), 0); b.setup3d();
  const uint32_t VT = VT_COL(7) | VT_POS(3);
  b.prim(P_TRIS, VT, {vt(-0.5f, -0.5f, 0, abgr(255, 0, 0)), vt(0.5f, -0.5f, 0, abgr(0, 255, 0)), vt(0, 0.5f, 0, abgr(0, 0, 255))});
  chk(s, "gouraud centroid-ish", 240, 150, 77, 77, 101, 3); chk(s, "outside", 50, 50, 20, 20, 20);
  b.c(O_SHADE, 0);   // flat: the last vertex's colour
  b.prim(P_TRIS, VT, {vt(0.6f, 0.6f, 0, abgr(255, 0, 0)), vt(0.9f, 0.6f, 0, abgr(0, 255, 0)), vt(0.75f, 0.9f, 0, abgr(0, 0, 255))});
  chk(s, "flat = last vertex", 420, 45, 0, 0, 255);
  b.c(O_SHADE, 1);
  std::vector<uint16_t> strip = {0, 1, 2, 3};
  b.prim(P_TSTRIP, VT | VT_IDX(2), {vt(-0.9f, -0.9f, 0, abgr(255, 255, 0)), vt(-0.7f, -0.9f, 0, abgr(255, 255, 0)), vt(-0.9f, -0.7f, 0, abgr(255, 255, 0)), vt(-0.7f, -0.7f, 0, abgr(255, 255, 0))}, &strip);
  chk(s, "u16 strip", 48, 245, 255, 255, 0);
  std::vector<uint16_t> fan = {2, 3, 4, 5};   // index_min 2: the decoder copies from vertex 2
  b.prim(P_TFAN, VT | VT_IDX(1), {vt(0, 0, 0, 0), vt(0, 0, 0, 0), vt(0.7f, -0.9f, 0, abgr(0, 255, 255)), vt(0.9f, -0.9f, 0, abgr(0, 255, 255)), vt(0.9f, -0.7f, 0, abgr(0, 255, 255)), vt(0.7f, -0.7f, 0, abgr(0, 255, 255))}, &fan, true);
  chk(s, "u8 fan (index_min 2)", 432, 245, 0, 255, 255);
  b.prim(P_LINES, VT, {vt(-0.5f, 0.8f, 0, abgr(255, 255, 255)), vt(0.5f, 0.8f, 0, abgr(255, 255, 255))});   // drawn, not asserted (raster rules)
  b.end();
  return s;
}

GeScene scene_skin(const std::string& dir) {
  GeScene s; s.name = "skin8"; Builder b(&s, dir + "/skin8.gecap");
  b.begin(); b.display_target(); b.clear(abgr(0, 0, 0), 0); b.setup3d();
  const float d[8] = {0.1f, -0.1f, 0.2f, -0.2f, 0.25f, -0.25f, 0.0625f, -0.0625f};
  auto bones = [&](const std::function<void(unsigned, float*)>& tr) {
    b.c(OP_BOFS, 0); for (unsigned i = 0; i < 8; i++) { float t[3]; tr(i, t); const float m[12] = {1, 0, 0, 0, 1, 0, 0, 0, 1, t[0], t[1], t[2]}; for (float x : m) b.c(OP_BONE, f24(x)); }
  };
  bones([&](unsigned i, float* t) { t[0] = 0.25f + d[i]; t[1] = 0; t[2] = 0; });
  const uint32_t VT = VT_WGT(3) | VT_NWGT(8) | VT_COL(7) | VT_POS(3);
  auto quad = [&](float cx, float cy, uint32_t col, const float* wts) {
    std::vector<V> vs = {vt(cx - 0.1f, cy - 0.1f, 0, col), vt(cx + 0.1f, cy - 0.1f, 0, col), vt(cx - 0.1f, cy + 0.1f, 0, col), vt(cx + 0.1f, cy + 0.1f, 0, col)};
    for (auto& v : vs) std::memcpy(v.w, wts, sizeof v.w);
    b.prim(P_TSTRIP, VT, vs);
  };
  const float even[8] = {0.125f, 0.125f, 0.125f, 0.125f, 0.125f, 0.125f, 0.125f, 0.125f};
  quad(0, 0, abgr(255, 0, 255), even);   // mean translation +0.25 ndc = +60 px
  chk(s, "8-bone blend moved +60px", 300, 136, 255, 0, 255); chk(s, "not at rest position", 228, 136, 0, 0, 0);
  bones([&](unsigned i, float* t) { t[0] = i == 7 ? -0.5f : 0; t[1] = i == 7 ? 0.5f : 0; t[2] = 0; });
  const float last[8] = {0, 0, 0, 0, 0, 0, 0, 1};
  quad(0, 0, abgr(0, 255, 0), last);
  chk(s, "bone 7 only", 120, 68, 0, 255, 0); chk(s, "first quad kept", 300, 136, 255, 0, 255);
  b.end();
  return s;
}

GeScene scene_blend(const std::string& dir) {
  GeScene s; s.name = "blend"; Builder b(&s, dir + "/blend.gecap");
  b.begin(); b.display_target(); b.clear(abgr(100, 100, 100), 0);
  struct Case { const char* n; unsigned src, dst, op; uint32_t sfix, dfix; uint32_t col; int r, g, b; };
  const Case cs[] = {
    {"srcalpha/1-srcalpha", 2, 3, 0, 0, 0, abgr(200, 0, 0, 128), 150, 50, 50},
    {"add fix white", 10, 10, 0, 0xFFFFFF, 0xFFFFFF, abgr(50, 60, 70), 150, 160, 170},
    {"subtract", 10, 10, 1, 0xFFFFFF, 0xFFFFFF, abgr(150, 180, 200), 50, 80, 100},
    {"reverse subtract", 10, 10, 2, 0xFFFFFF, 0xFFFFFF, abgr(30, 40, 50), 70, 60, 50},
    {"min", 10, 10, 3, 0xFFFFFF, 0xFFFFFF, abgr(50, 150, 250), 50, 100, 100},
    {"max", 10, 10, 4, 0xFFFFFF, 0xFFFFFF, abgr(50, 150, 250), 100, 150, 250},
    {"fix 0.5 / 0.25", 10, 10, 0, rgb24(128, 128, 128), rgb24(64, 64, 64), abgr(200, 100, 0), 126, 75, 25},
    {"dst colour", 0, 10, 0, 0, 0, abgr(255, 128, 0), 100, 50, 0},
    {"2*srcalpha / 1-srcalpha", 6, 3, 0, 0, 0, abgr(100, 200, 50, 64), 125, 175, 100},
  };
  int i = 0;
  for (const Case& k : cs) {
    const int x = 10 + 50 * (i % 9), y = 10;
    b.c(O_ABE, 1); b.c(O_ALPHA, k.src | (k.dst << 4) | (k.op << 8)); b.c(O_SFIX, k.sfix); b.c(O_DFIX, k.dfix);
    b.sprite(x, y, x + 40, y + 40, k.col); chk(s, k.n, unsigned(x + 20), unsigned(y + 20), k.r, k.g, k.b, 2); i++;
  }
  b.c(O_ABE, 0); b.end();
  return s;
}

GeScene scene_depth(const std::string& dir) {
  GeScene s; s.name = "depth"; Builder b(&s, dir + "/depth.gecap");
  b.begin(); b.display_target(); b.clear(abgr(0, 0, 0), 0, 1 | 4);
  b.c(O_ZTE, 1); b.c(O_ZTST, 7);   // GEQUAL
  b.sprite(100, 100, 200, 200, abgr(255, 0, 0), 30000);
  b.sprite(150, 150, 250, 250, abgr(0, 255, 0), 20000);
  b.sprite(180, 180, 190, 190, abgr(0, 0, 255), 40000);
  b.c(O_ZMSK, 1); b.sprite(110, 110, 130, 130, abgr(255, 255, 0), 50000); b.c(O_ZMSK, 0);
  b.sprite(115, 115, 125, 125, abgr(255, 255, 255), 35000);
  b.c(O_ZTE, 0); b.end();
  chk(s, "nearer A kept", 175, 175, 255, 0, 0); chk(s, "B over empty", 225, 225, 0, 255, 0); chk(s, "C nearest", 185, 185, 0, 0, 255);
  chk(s, "masked write drawn", 112, 112, 255, 255, 0); chk(s, "behind masked write passes", 120, 120, 255, 255, 255);
  return s;
}

GeScene scene_stencil(const std::string& dir) {
  GeScene s; s.name = "stencil"; Builder b(&s, dir + "/stencil.gecap");
  b.begin(); b.display_target(); b.clear(abgr(60, 60, 60, 0), 0, 1 | 2 | 4);
  b.c(O_STE, 1); b.c(O_STST, 1 | (1 << 8) | (0xFF << 16)); b.c(O_SOP, 0 | (0 << 8) | (2 << 16)); b.c(O_PMSKC, 0xFFFFFF);
  b.sprite(50, 50, 150, 100, abgr(255, 0, 0));
  b.c(O_PMSKC, 0); b.c(O_STST, 2 | (1 << 8) | (0xFF << 16)); b.c(O_SOP, 0);
  b.sprite(0, 0, 480, 272, abgr(255, 255, 255));
  b.c(O_STE, 0); b.end();
  chk(s, "stencil = 1 area", 100, 75, 255, 255, 255); chk(s, "outside (below)", 100, 150, 60, 60, 60); chk(s, "outside (right)", 200, 75, 60, 60, 60);
  return s;
}

GeScene scene_scissor(const std::string& dir) {
  GeScene s; s.name = "scissor"; Builder b(&s, dir + "/scissor.gecap");
  b.begin(); b.display_target(); b.clear(abgr(0, 0, 80), 0);
  b.c(OP_SCISSOR1, 200 | (100 << 10)); b.c(OP_SCISSOR2, 299 | (199 << 10)); b.sprite(0, 0, 480, 272, abgr(255, 0, 0));
  b.c(OP_SCISSOR1, 0); b.c(OP_SCISSOR2, 479 | (271 << 10)); b.end();
  chk(s, "inside", 250, 150, 255, 0, 0); chk(s, "left", 150, 150, 0, 0, 80); chk(s, "x1 exclusive", 300, 150, 0, 0, 80); chk(s, "below", 250, 200, 0, 0, 80);
  chk(s, "corner x0y0", 200, 100, 255, 0, 0); chk(s, "corner x1y1 inclusive", 299, 199, 255, 0, 0);
  return s;
}

void offscreen_pass(Builder& b) {
  b.fb(OFFS, 64, 3, 0, 0, 64, 64); b.clear(abgr(0, 0, 255), 0, 1); b.sprite(0, 0, 32, 32, abgr(255, 255, 0));
}
GeScene scene_rtt(const std::string& dir) {
  GeScene s; s.name = "rtt"; Builder b(&s, dir + "/rtt.gecap");
  b.begin(); offscreen_pass(b);
  b.display_target(); b.clear(abgr(80, 80, 80), 0); b.c(O_TFUNC, 3 | 0x100);
  b.texture(OFFS, 3, 6, 6, 64); b.tsprite(100, 100, 164, 164, 0, 0, 64, 64);
  // feedback: sample the display target itself (region at 100,100) into 300,100
  b.texture(DISP + (100 * 512 + 100) * 4, 3, 6, 6, 512); b.tsprite(300, 100, 364, 164, 0, 0, 64, 64);
  b.c(OP_TME, 0);
  // block transfers: inside the display target (overlap-safe path) and offscreen -> display
  auto trx = [&](uint32_t src, unsigned sstride, unsigned sx, unsigned sy, uint32_t dst, unsigned dstride, unsigned dx, unsigned dy, unsigned w, unsigned h) {
    b.c(OP_TRXSBP, src & 0xFFFFFF); b.c(OP_TRXSBW, (((src >> 24) & 0xFF) << 16) | sstride); b.c(OP_TRXDBP, dst & 0xFFFFFF); b.c(OP_TRXDBW, (((dst >> 24) & 0xFF) << 16) | dstride);
    b.c(OP_TRXSPOS, sx | (sy << 10)); b.c(OP_TRXDPOS, dx | (dy << 10)); b.c(OP_TRXSIZE, (w - 1) | ((h - 1) << 10)); b.c(OP_TRXKICK, 1);
  };
  trx(DISP, 512, 100, 100, DISP, 512, 200, 180, 64, 64);
  trx(OFFS, 64, 0, 0, DISP, 512, 400, 200, 32, 32);
  b.end();
  chk(s, "rtt yellow", 110, 110, 255, 255, 0); chk(s, "rtt blue", 150, 150, 0, 0, 255);
  chk(s, "feedback yellow", 310, 110, 255, 255, 0); chk(s, "feedback blue", 350, 150, 0, 0, 255);
  chk(s, "trx self yellow", 210, 190, 255, 255, 0); chk(s, "trx self blue", 250, 230, 0, 0, 255);
  chk(s, "trx offscreen", 410, 210, 255, 255, 0); chk(s, "untouched", 20, 20, 80, 80, 80);
  s.target_checks.push_back({"offscreen yellow", OFFS, 3, 64, 10, 10, 255, 255, 0, 0});
  s.target_checks.push_back({"offscreen blue", OFFS, 3, 64, 40, 40, 0, 0, 255, 0});
  return s;
}
GeScene scene_rtt_persist(const std::string& dir) {
  GeScene s; s.name = "rtt_persist"; Builder b(&s, dir + "/rtt_persist.gecap");
  b.begin(); offscreen_pass(b); b.display_target(); b.clear(abgr(80, 80, 80), 0); b.end();
  b.begin(); b.display_target(); b.clear(abgr(80, 80, 80), 0); b.c(O_TFUNC, 3 | 0x100);
  b.texture(OFFS, 3, 6, 6, 64); b.tsprite(100, 100, 164, 164, 0, 0, 64, 64); b.c(OP_TME, 0); b.end();
  chk(s, "previous-frame target yellow", 110, 110, 255, 255, 0); chk(s, "previous-frame target blue", 150, 150, 0, 0, 255);
  return s;
}

GeScene scene_tests(const std::string& dir) {
  GeScene s; s.name = "alpha_color_test"; Builder b(&s, dir + "/alpha_color_test.gecap");
  b.begin(); b.display_target(); b.clear(abgr(255, 0, 0), 0);
  std::vector<uint8_t> t(16 * 16 * 4); for (unsigned y = 0; y < 16; y++) for (unsigned x = 0; x < 16; x++) { uint8_t* p = &t[(y * 16 + x) * 4]; const bool r = x >= 8; p[0] = 0; p[1] = r ? 0 : 255; p[2] = r ? 255 : 0; p[3] = r ? 255 : 0; }
  const uint32_t at = b.put(t.data(), t.size()); b.c(O_TFUNC, 3 | 0x100); b.texture(at, 3, 4, 4, 16);
  b.c(O_ATE, 1); b.c(O_ATST, 6 | (0 << 8) | (0xFF << 16)); b.tsprite(100, 100, 164, 164, 0, 0, 16, 16); b.c(O_ATE, 0);
  b.c(O_CTE, 1); b.c(O_CTST, 3); b.c(O_CREF, rgb24(0, 0, 255)); b.c(O_CMSK, 0xFFFFFF); b.tsprite(200, 100, 264, 164, 0, 0, 16, 16); b.c(O_CTE, 0);
  b.c(OP_TME, 0); b.end();
  chk(s, "alpha 0 discarded", 110, 130, 255, 0, 0); chk(s, "alpha 255 kept", 150, 130, 0, 0, 255);
  chk(s, "colour test keeps non-ref", 210, 130, 0, 255, 0); chk(s, "colour test drops ref", 250, 130, 255, 0, 0);
  return s;
}

GeScene scene_lighting(const std::string& dir) {
  GeScene s; s.name = "light_fog"; Builder b(&s, dir + "/light_fog.gecap");
  b.begin(); b.display_target(); b.clear(abgr(0, 0, 0), 0); b.setup3d();
  b.c(O_LTE, 1); b.c(O_LTE0, 1); b.c(O_LT0, 0); b.c(O_LXP0, f24(0)); b.c(O_LXP0 + 1, f24(0)); b.c(O_LXP0 + 2, f24(1));
  b.c(O_ALC0, 0); b.c(O_DLC0, 0xFFFFFF); b.c(O_SLC0, 0); b.c(O_ALC, 0); b.c(O_ALA, 0xFF); b.c(O_EMC, 0); b.c(O_AMC, 0); b.c(O_AMA, 0xFF);
  b.c(O_DMC, rgb24(50, 100, 200)); b.c(O_SMC, 0); b.c(O_CMAT, 0);
  const uint32_t VT = VT_NRM(3) | VT_POS(3);
  auto quad = [&](float cx, float cy, float n0, float n1, float n2, uint32_t vtype, uint32_t col = 0) {
    std::vector<V> vs = {vt(cx - 0.1f, cy - 0.1f, -0.5f, col), vt(cx + 0.1f, cy - 0.1f, -0.5f, col), vt(cx - 0.1f, cy + 0.1f, -0.5f, col), vt(cx + 0.1f, cy + 0.1f, -0.5f, col)};
    for (auto& v : vs) { v.n[0] = n0; v.n[1] = n1; v.n[2] = n2; }
    b.prim(P_TSTRIP, vtype, vs);
  };
  quad(-0.5f, 0, 0, 0, 1, VT); chk(s, "N.L = 1", 120, 136, 50, 100, 200, 2);
  quad(0, 0, 0, 0.6f, 0.8f, VT); chk(s, "N.L = 0.8", 240, 136, 40, 80, 160, 2);
  b.c(O_LTE, 0);
  b.c(O_FGE, 1); b.c(O_FFAR, f24(1)); b.c(O_FDIST, f24(1)); b.c(O_FCOL, rgb24(255, 255, 255));
  quad(0.5f, 0, 0, 0, 1, VT_COL(7) | VT_POS(3), abgr(0, 0, 0)); chk(s, "fog 0.5", 360, 136, 128, 128, 128, 3);
  b.c(O_FGE, 0); b.end();
  return s;
}

GeScene scene_morph(const std::string& dir) {
  GeScene s; s.name = "morph"; Builder b(&s, dir + "/morph.gecap");
  b.begin(); b.display_target(); b.clear(abgr(0, 0, 0), 0); b.setup3d();
  b.c(OP_MW0, f24(0.5f)); b.c(OP_MW0 + 1, f24(0.5f));
  const uint32_t VT = VT_COL(7) | VT_POS(3) | VT_MORPH(2);
  std::vector<V> vs;
  const float cx[4] = {-0.1f, 0.1f, -0.1f, 0.1f}, cy[4] = {-0.1f, -0.1f, 0.1f, 0.1f};
  for (int i = 0; i < 4; i++) { vs.push_back(vt(cx[i] - 0.5f, cy[i], 0, abgr(255, 0, 0))); vs.push_back(vt(cx[i] + 0.5f, cy[i], 0, abgr(0, 0, 255))); }
  b.prim(P_TSTRIP, VT, vs);   // 8 packed vertices = 4 vertices x 2 morph targets (pack() writes them consecutively)
  b.end();
  chk(s, "morphed centre", 240, 136, 128, 0, 128, 2); chk(s, "target 0 position empty", 120, 136, 0, 0, 0);
  return s;
}

GeScene scene_tfunc(const std::string& dir) {
  GeScene s; s.name = "tfunc"; Builder b(&s, dir + "/tfunc.gecap");
  b.begin(); b.display_target(); b.clear(abgr(0, 0, 0), 0);
  std::vector<uint8_t> t(16 * 16 * 4); for (unsigned i = 0; i < 256; i++) { t[i * 4] = 200; t[i * 4 + 1] = 100; t[i * 4 + 2] = 50; t[i * 4 + 3] = 255; }
  const uint32_t at = b.put(t.data(), t.size()); b.texture(at, 3, 4, 4, 16); b.c(O_TEC, rgb24(0, 0, 255));
  struct K { const char* n; uint32_t tfunc; uint32_t col; int r, g, bb; };
  const K ks[] = {{"modulate", 0, abgr(128, 255, 255), 100, 100, 50}, {"add", 4, abgr(50, 50, 50), 250, 150, 100}, {"blend env", 2, abgr(255, 255, 255), 55, 155, 255},
                  {"decal rgb", 1, abgr(10, 20, 30), 200, 100, 50}, {"modulate x2", 0x10000, abgr(64, 64, 64), 100, 50, 25}};
  int i = 0;
  for (const K& k : ks) { const int x = 20 + i * 70; b.c(O_TFUNC, k.tfunc); b.tsprite(x, 50, x + 48, 98, 0, 0, 16, 16, k.col); chk(s, k.n, unsigned(x + 24), 74, k.r, k.g, k.bb, 2); i++; }
  b.c(OP_TME, 0); b.end();
  return s;
}

GeScene scene_cull(const std::string& dir) {
  GeScene s; s.name = "cull"; Builder b(&s, dir + "/cull.gecap");
  b.begin(); b.display_target(); b.clear(abgr(0, 0, 0), 0); b.setup3d();
  b.c(O_BCE, 1); b.c(O_FFACE, 0);   // ge_regs.cpp maps 0 to counter-clockwise front faces in framebuffer coordinates.
  const uint32_t VT = VT_COL(7) | VT_POS(3);
  // screen-clockwise (y down): (100,100) -> (150,100) -> (100,150)
  b.prim(P_TRIS, VT, {vt(nx(100), ny(100), 0, abgr(255, 0, 0)), vt(nx(150), ny(100), 0, abgr(255, 0, 0)), vt(nx(100), ny(150), 0, abgr(255, 0, 0))});
  // screen-counter-clockwise: (300,100) -> (300,150) -> (350,100)
  b.prim(P_TRIS, VT, {vt(nx(300), ny(100), 0, abgr(0, 255, 0)), vt(nx(300), ny(150), 0, abgr(0, 255, 0)), vt(nx(350), ny(100), 0, abgr(0, 255, 0))});
  b.c(O_BCE, 0); b.end();
  chk(s, "clockwise culled", 110, 110, 0, 0, 0); chk(s, "counter-clockwise kept", 310, 110, 0, 255, 0);
  return s;
}

// ---------------------------------------------------------------------------------------------------------------------------
// GECORE-2 scenes: read-modify-write (ABS, per-bit pixel masks, logic ops), stencil = alpha, render targets read back through
// CLUT / other formats (the stored bits), 16-bit quantisation + dither, doubled alpha factors, transfers with bytes, 16-bit CLOAD.
constexpr uint32_t T565 = 0x04158000u, T4444 = 0x04170000u;
uint32_t p565(int r, int g, int b) { return uint32_t((r >> 3) | ((g >> 2) << 5) | ((b >> 3) << 11)); }

// ABS blend on a 565 target, the result read back as T16 CLUT indices (one field at a time) onto the display.
GeScene scene_abs_565(const std::string& dir) {
  GeScene s; s.name = "abs_565"; Builder b(&s, dir + "/abs_565.gecap");
  b.begin();
  b.fb(T565, 512, 0); b.clear(abgr(100, 150, 200), 0, 1);
  b.c(O_ABE, 1); b.c(O_ALPHA, 0 | (0 << 4) | (5 << 8));                 // ABS, factors ignored
  b.sprite(0, 0, 64, 32, abgr(200, 40, 56)); b.c(O_ABE, 0);
  // display: R5 / G6 / B5 of the 565 target through CLUTs (index = (v >> shift) & mask) -> 8888 entry (i, i, i)
  b.display_target(); b.clear(abgr(0, 0, 0), 0); b.c(O_TFUNC, 3 | 0x100);
  std::vector<uint8_t> ramp(256 * 4); for (unsigned i = 0; i < 256; i++) { ramp[i * 4] = ramp[i * 4 + 1] = ramp[i * 4 + 2] = uint8_t(i); ramp[i * 4 + 3] = 255; }
  const uint32_t pa = b.put(ramp.data(), ramp.size());
  const unsigned fields[3][2] = {{0, 0x1F}, {5, 0x3F}, {11, 0x1F}};
  for (int f = 0; f < 3; f++) { b.clut(pa, 3, 256, fields[f][0], fields[f][1]); b.texture(T565, 6, 6, 5, 512); b.tsprite(10 + f * 80, 10, 74 + f * 80, 42, 0, 0, 64, 32); }
  b.c(OP_TME, 0); b.end();
  // expected: stored 565 bits of clear = (12, 37, 25); source (200,40,56) -> |E(12)-200| etc. in 8 bits then truncated
  const int dr = std::abs(int(e5(12)) - 200), dg = std::abs(int(e6(37)) - 40), db = std::abs(int(e5(25)) - 56);
  chk(s, "ABS R5 field", 30, 20, dr >> 3, dr >> 3, dr >> 3); chk(s, "ABS G6 field", 110, 20, dg >> 2, dg >> 2, dg >> 2); chk(s, "ABS B5 field", 190, 20, db >> 3, db >> 3, db >> 3);
  return s;
}

// Per-bit pixel masks on 4444 / 8888, read back exactly.
GeScene scene_pixel_mask(const std::string& dir) {
  GeScene s; s.name = "pixel_mask"; Builder b(&s, dir + "/pixel_mask.gecap");
  b.begin();
  // an aliasing target first (TTT: a 565 buffer at the same address, other stride): the later 4444 target must win the read
  b.fb(T4444, 512, 0); b.clear(abgr(255, 255, 255), 0, 1);
  b.fb(T4444, 64, 2, 0, 0, 64, 64); b.clear(abgr(0, 0, 0, 0), 0, 1 | 2);
  b.c(O_PMSKC, 0xFFFFEF); b.c(O_PMSKA, 0xFF); b.sprite(0, 0, 40, 64, abgr(255, 255, 255, 255));   // R bit 4 only (R4 bit 0)
  b.c(O_PMSKC, 0xFFFFDF); b.sprite(24, 0, 64, 64, abgr(255, 255, 255, 255));                     // R bit 5 only (R4 bit 1)
  b.c(O_PMSKC, 0); b.c(O_PMSKA, 0);
  b.display_target(); b.clear(abgr(0x12, 0x34, 0x56), 0); b.c(O_TFUNC, 3 | 0x100);
  std::vector<uint8_t> pal = {0, 0, 0, 255, 255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255};
  const uint32_t pa = b.put(pal.data(), pal.size());
  b.clut(pa, 3, 8, 0, 0x03); b.texture(T4444, 6, 6, 6, 64); b.tsprite(100, 100, 164, 164, 0, 0, 64, 64);
  b.c(OP_TME, 0);
  b.c(O_PMSKC, 0x0F0F0F); b.sprite(300, 100, 340, 140, abgr(0xFF, 0xFF, 0xFF)); b.c(O_PMSKC, 0);   // 8888 partial: low nibbles protected
  b.end();
  chk(s, "bit0 only -> red", 110, 130, 255, 0, 0); chk(s, "both bits -> blue", 132, 130, 0, 0, 255); chk(s, "bit1 only -> green", 160, 130, 0, 255, 0);
  chk(s, "8888 mask 0x0f0f0f", 320, 120, 0xF2, 0xF4, 0xF6);
  return s;
}

// Logic ops (all 16) on 8888.
GeScene scene_logic(const std::string& dir) {
  GeScene s; s.name = "logic_ops"; Builder b(&s, dir + "/logic_ops.gecap");
  b.begin(); b.display_target(); b.clear(abgr(0x5A, 0xA5, 0x3C), 0);
  const uint32_t S[3] = {0xF0, 0x0F, 0xCC}, D[3] = {0x5A, 0xA5, 0x3C};
  b.c(O_LOE, 1);
  for (unsigned op = 0; op < 16; op++) {
    const int x = 10 + int(op % 8) * 56, y = 10 + int(op / 8) * 56;
    b.c(O_LOP, op); b.sprite(x, y, x + 40, y + 40, abgr(int(S[0]), int(S[1]), int(S[2])));
    int e[3];
    for (int c = 0; c < 3; c++) {
      const uint32_t a = S[c], d = D[c]; uint32_t r = 0;
      switch (op) { case 0: r = 0; break; case 1: r = a & d; break; case 2: r = a & ~d; break; case 3: r = a; break; case 4: r = ~a & d; break; case 5: r = d; break;
        case 6: r = a ^ d; break; case 7: r = a | d; break; case 8: r = ~(a | d); break; case 9: r = ~(a ^ d); break; case 10: r = ~d; break; case 11: r = a | ~d; break;
        case 12: r = ~a; break; case 13: r = ~a | d; break; case 14: r = ~(a & d); break; default: r = 0xFF; }
      e[c] = int(r & 0xFF);
    }
    chk(s, "logic op " + std::to_string(op), unsigned(x + 20), unsigned(y + 20), e[0], e[1], e[2]);
  }
  b.c(O_LOE, 0); b.end();
  return s;
}

// Stencil = alpha: STE REPLACE writes ids into the alpha bits, stencil-off draws keep them; the display read as T32 CLUT
// (shift 24, mask 0x1F) like TTT's ID-edge pass; a clear-mode stencil write followed by an EQUAL stencil test (stencil sync).
GeScene scene_stencil_alpha(const std::string& dir) {
  GeScene s; s.name = "stencil_alpha"; Builder b(&s, dir + "/stencil_alpha.gecap");
  b.begin(); b.display_target(); b.clear(abgr(40, 40, 40, 0), 0, 1 | 2 | 4);
  b.c(O_STE, 1); b.c(O_SOP, 0 | (0 << 8) | (2 << 16));
  b.c(O_STST, 1 | (0x0E << 8) | (0xFF << 16)); b.sprite(10, 10, 60, 60, abgr(255, 0, 0, 0x33));
  b.c(O_STST, 1 | (0x13 << 8) | (0xFF << 16)); b.c(O_ABE, 1); b.c(O_ALPHA, 2 | (3 << 4)); b.sprite(40, 10, 90, 60, abgr(0, 255, 0, 0x80));   // blended: alpha pass
  b.c(O_ABE, 0); b.c(O_STE, 0);
  b.sprite(70, 30, 120, 60, abgr(0, 0, 255, 0x77));                 // stencil off: keeps the ids underneath (0x13 / background 0)
  // ids -> colours: 32-entry 565 CLUT at T565 (in RAM here), T32 read of the display (alpha byte)
  std::vector<uint16_t> pal(32); for (unsigned i = 0; i < 32; i++) pal[i] = uint16_t(p565(int(i * 8), 255 - int(i * 8), int((i * 37) & 255)));
  const uint32_t pa = b.put(pal.data(), pal.size() * 2);
  b.c(O_TFUNC, 3 | 0x100); b.clut(pa, 0, 32, 24, 0x1F); b.texture(DISP, 7, 7, 6, 512); b.tsprite(0, 136, 128, 200, 0, 0, 128, 64); b.c(OP_TME, 0);
  // clear-mode stencil write (vertex alpha 5, colour untouched) then EQUAL 5 test
  b.c(OP_CLEAR, 1 | (2 << 8));   // two sprites in one PRIM: a clear-mode DRAW (not an NGE_CLEAR record), stencil from the vertex alpha
  b.prim(P_SPRITES, Builder::VT_SPR, {vt(200, 10, 0, abgr(0, 0, 0, 5)), vt(230, 60, 0, abgr(0, 0, 0, 5)), vt(230, 10, 0, abgr(0, 0, 0, 6)), vt(260, 60, 0, abgr(0, 0, 0, 6))});   // two values: the stencil buffer must be rebuilt (sync)
  b.c(OP_CLEAR, 0);
  b.c(O_STE, 1); b.c(O_STST, 2 | (5 << 8) | (0xFF << 16)); b.c(O_SOP, 0); b.sprite(180, 0, 280, 80, abgr(255, 255, 0)); b.c(O_STE, 0);
  b.end();
  auto col = [&](unsigned id, int* e) { c5650(pal[id], e); };
  int a[3], bb[3], z[3]; col(0x0E, a); col(0x13, bb); col(0, z);
  chk(s, "id 0x0e", 20, 146, a[0], a[1], a[2]); chk(s, "id 0x13 (blended draw, alpha pass)", 70, 146, bb[0], bb[1], bb[2]);
  chk(s, "stencil-off draw kept 0x13", 80, 176, bb[0], bb[1], bb[2]); chk(s, "stencil-off draw kept 0", 110, 176, z[0], z[1], z[2]);
  chk(s, "background id 0", 5, 196, z[0], z[1], z[2]);
  const float ha = 128.f / 255.f;
  chk(s, "blended colour", 70, 20, int(std::lround(40 * (1 - ha))), int(std::lround(255 * ha + 40 * (1 - ha))), int(std::lround(40 * (1 - ha))), 2); chk(s, "stencil EQUAL after clear-mode write", 215, 30, 255, 255, 0); chk(s, "stencil 6 fails EQUAL 5 (synced)", 245, 30, 40, 40, 40); chk(s, "stencil EQUAL fails outside", 190, 70, 40, 40, 40);
  return s;
}

// 16-bit quantisation and dither on a bit-consumed 565 target (read back through a T16 CLUT), and a T8 read of the same bytes.
GeScene scene_quant(const std::string& dir) {
  GeScene s; s.name = "quant_dither"; Builder b(&s, dir + "/quant_dither.gecap");
  b.begin();
  b.fb(T565, 512, 0); b.clear(abgr(0, 0, 0), 0, 1);
  b.sprite(0, 0, 32, 16, abgr(101, 150, 200));
  b.c(O_DTE, 1); for (unsigned r = 0; r < 4; r++) b.c(O_DTH0 + r, 0x7777); b.sprite(32, 0, 64, 16, abgr(101, 150, 200)); b.c(O_DTE, 0);
  b.display_target(); b.clear(abgr(0, 0, 0), 0); b.c(O_TFUNC, 3 | 0x100);
  std::vector<uint8_t> ramp(256 * 4); for (unsigned i = 0; i < 256; i++) { ramp[i * 4] = ramp[i * 4 + 1] = ramp[i * 4 + 2] = uint8_t(i); ramp[i * 4 + 3] = 255; }
  const uint32_t pa = b.put(ramp.data(), ramp.size());
  b.clut(pa, 3, 256, 0, 0x1F); b.texture(T565, 6, 6, 4, 512); b.tsprite(10, 10, 74, 26, 0, 0, 64, 16);     // R5
  b.clut(pa, 3, 256, 5, 0x3F); b.texture(T565, 6, 6, 4, 512); b.tsprite(10, 40, 74, 56, 0, 0, 64, 16);     // G6
  b.clut(pa, 3, 256, 0, 0xFF); b.texture(T565, 5, 7, 4, 1024); b.tsprite(10, 70, 138, 86, 0, 0, 128, 16);   // T8: low byte of each pixel
  b.c(OP_TME, 0); b.end();
  chk(s, "R5 no dither", 20, 18, 12, 12, 12); chk(s, "R5 dither +7", 60, 18, 13, 13, 13);
  chk(s, "G6 no dither", 20, 48, 37, 37, 37); chk(s, "G6 dither +7", 60, 48, 39, 39, 39);
  const int lo = int(p565(101, 150, 200) & 0xFF), hi = int(p565(101, 150, 200) >> 8);
  chk(s, "T8 low byte", 10, 78, lo, lo, lo); chk(s, "T8 high byte", 11, 78, hi, hi, hi);
  return s;
}

// Doubled alpha factors (TTT's ALPHA 0x76: 2a / 1-2a) keep the stored alpha (= stencil) untouched.
GeScene scene_double_alpha(const std::string& dir) {
  GeScene s; s.name = "double_alpha"; Builder b(&s, dir + "/double_alpha.gecap");
  b.begin(); b.display_target(); b.clear(abgr(100, 100, 100, 0x0E), 0, 1 | 2 | 4);
  b.c(O_ABE, 1); b.c(O_ALPHA, 6 | (7 << 4));
  b.sprite(10, 10, 50, 50, abgr(200, 0, 50, 0x40));   // 2a = 0.502: 200*0.502 + 100*0.498
  b.sprite(60, 10, 100, 50, abgr(200, 0, 50, 0x80));  // 2a > 1: source only (clamped)
  b.c(O_ABE, 0);
  std::vector<uint8_t> pal(32 * 4, 0); for (unsigned i = 0; i < 32; i++) { pal[i * 4] = uint8_t(i * 8); pal[i * 4 + 3] = 255; }
  const uint32_t pa = b.put(pal.data(), pal.size());
  b.c(O_TFUNC, 3 | 0x100); b.clut(pa, 3, 32, 24, 0x1F); b.texture(DISP, 7, 7, 6, 512); b.tsprite(0, 136, 128, 200, 0, 0, 128, 64); b.c(OP_TME, 0);
  b.end();
  const float a1 = 2.f * 0x40 / 255.f;
  chk(s, "2a/1-2a blend", 30, 30, int(std::lround(200 * a1 + 100 * (1 - a1))), int(std::lround(100 * (1 - a1))), int(std::lround(50 * a1 + 100 * (1 - a1))), 1);
  chk(s, "2a > 1 clamps", 80, 30, std::min(255, int(std::lround(200 * 2.f * 0x80 / 255.f))), 0, int(std::lround(50 * 2.f * 0x80 / 255.f)), 1);
  chk(s, "alpha (stencil 0x0e) kept under 2a blends", 30, 146, 0x0E * 8, 0, 0); chk(s, "alpha kept (clamped draw)", 80, 146, 0x0E * 8, 0, 0);
  return s;
}

// TRXKICK from RAM into a live render target (bytes travel with the frame), and a 16-bit CLUT loaded with 32-byte blocks.
GeScene scene_transfer_clut(const std::string& dir) {
  GeScene s; s.name = "transfer_clut16"; Builder b(&s, dir + "/transfer_clut16.gecap");
  b.begin(); b.display_target(); b.clear(abgr(0, 0, 80), 0);
  std::vector<uint8_t> px(16 * 16 * 4); for (unsigned y = 0; y < 16; y++) for (unsigned x = 0; x < 16; x++) { uint8_t* p = &px[(y * 16 + x) * 4]; p[0] = uint8_t(x * 16); p[1] = uint8_t(y * 16); p[2] = 77; p[3] = 255; }
  const uint32_t src = b.put(px.data(), px.size());
  b.c(OP_TRXSBP, src & 0xFFFFFF); b.c(OP_TRXSBW, (((src >> 24) & 0xFF) << 16) | 16); b.c(OP_TRXDBP, DISP & 0xFFFFFF); b.c(OP_TRXDBW, (((DISP >> 24) & 0xFF) << 16) | 512);
  b.c(OP_TRXSPOS, 0); b.c(OP_TRXDPOS, 200 | (100 << 10)); b.c(OP_TRXSIZE, 15 | (15 << 10)); b.c(OP_TRXKICK, 1);
  // T8 with a 256-entry 5650 CLUT: indices >= 128 need the second half of the load (CLOAD 16 blocks)
  std::vector<uint16_t> pal(256); for (unsigned i = 0; i < 256; i++) pal[i] = uint16_t(p565(int(i), int(255 - i), i >= 128 ? 255 : 0));
  std::vector<uint8_t> t(16 * 16); for (unsigned i = 0; i < 256; i++) t[i] = uint8_t(i);
  const uint32_t pa = b.put(pal.data(), pal.size() * 2), ta = b.put(t.data(), t.size());
  b.c(O_TFUNC, 3 | 0x100); b.clut(pa, 0, 256); b.texture(ta, 5, 4, 4, 16); b.tsprite(10, 10, 74, 74, 0, 0, 16, 16); b.c(OP_TME, 0);
  b.end();
  chk(s, "transferred texel (0,0)", 200, 100, 0, 0, 77); chk(s, "transferred texel (15,15)", 215, 115, 240, 240, 77); chk(s, "transferred texel (3,9)", 203, 109, 48, 144, 77);
  int e[3]; c5650(pal[200], e); chk(s, "CLUT entry 200 (second half)", 10 + 8 * 4 + 2, 10 + 12 * 4 + 2, e[0], e[1], e[2]);
  c5650(pal[5], e); chk(s, "CLUT entry 5", 10 + 5 * 4 + 2, 10 + 2, e[0], e[1], e[2]);
  return s;
}

// TBIAS constant LOD selects mip level 1.
GeScene scene_lod(const std::string& dir) {
  GeScene s; s.name = "lod_bias"; Builder b(&s, dir + "/lod_bias.gecap");
  b.begin(); b.display_target(); b.clear(abgr(0, 0, 0), 0);
  std::vector<uint8_t> l0(8 * 8 * 4), l1(4 * 4 * 4);
  for (unsigned i = 0; i < 64; i++) { l0[i * 4] = 255; l0[i * 4 + 3] = 255; } for (unsigned i = 0; i < 16; i++) { l1[i * 4 + 1] = 255; l1[i * 4 + 3] = 255; }
  const uint32_t a0 = b.put(l0.data(), l0.size()), a1 = b.put(l1.data(), l1.size());
  b.c(O_TFUNC, 3 | 0x100); b.texture(a0, 3, 3, 3, 8);
  b.c(OP_TBP0 + 1, a1 & 0xFFFFFF); b.c(OP_TBW0 + 1, (((a1 >> 24) & 0xF) << 16) | 4); b.c(OP_TSIZE0 + 1, 2 | (2 << 8));
  b.c(O_TMODE, 1u << 16);   // max mip level 1, linear
  b.c(O_TFLT, 4);           // min: nearest, mipmap nearest
  b.tsprite(10, 10, 50, 50, 0, 0, 8, 8);
  b.c(O_TBIAS, 1 | (16u << 16)); b.tsprite(60, 10, 100, 50, 0, 0, 8, 8); b.c(O_TBIAS, 0);
  b.c(OP_TME, 0); b.end();
  chk(s, "level 0", 30, 30, 255, 0, 0); chk(s, "TBIAS const 1 -> level 1", 80, 30, 0, 255, 0);
  return s;
}

// Bezier and spline patches (decoder patch_passthrough): a flat 4x4 Bezier square, a bulged Bezier, an open-open spline.
// TASK72: the TTT fight HUD (Battle 100 / 2v2 portrait box, character-select portrait) is a SWIZZLED T8 texture whose register bufw is
// smaller than its width (256x64, bufw 192). Real GE addressing: block rows sit bufw/16 = 12 blocks apart and a 16-block row spills into
// the next block row, so the level is ((8-1)*12+16)*128 = 12800 bytes and the decoder sends exactly that. A renderer whose texlib clamps
// bufw up to w (pre TEX-SCRAMBLE) wants 16384 bytes, refuses the level and draws the 1x1 white fallback (the white HUD box).
GeScene scene_swz_bufw(const std::string& dir) {
  GeScene s; s.name = "swz_bufw_hud"; Builder b(&s, dir + "/swz_bufw_hud.gecap");
  b.begin(); b.display_target(); b.clear(abgr(0, 0, 0), 0);
  b.c(O_TFUNC, 3 | 0x100);
  enum : unsigned { TW = 256, TH = 64, BW = 192, BPR = BW / 16, NB = TW / 16 };
  std::vector<uint8_t> pal(256 * 4); for (unsigned i = 0; i < 256; i++) { pal[i * 4] = uint8_t(i); pal[i * 4 + 1] = uint8_t(255 - i); pal[i * 4 + 2] = uint8_t(i * 3); pal[i * 4 + 3] = 255; }
  std::vector<uint8_t> lvl(((TH / 8 - 1) * BPR + NB) * 128); for (size_t i = 0; i < lvl.size(); i++) lvl[i] = uint8_t(i * 7 + (i >> 7) * 3);
  const uint32_t pa = b.put(pal.data(), pal.size()), at = b.put(lvl.data(), lvl.size());
  b.clut(pa, 3, 256); b.texture(at, 5, 8, 6, BW, true); b.tsprite(16, 16, 16 + TW, 16 + TH, 0, 0, float(TW), float(TH));
  b.end();
  auto idx = [&](unsigned x, unsigned y) { return lvl[((y >> 3) * BPR + (x >> 4)) * 128 + (y & 7) * 16 + (x & 15)]; };
  for (unsigned y = 0; y < TH; y += 5) for (unsigned x = 0; x < TW; x += 7) { const unsigned i = idx(x, y); chk(s, "T8 swizzled bufw<w (HUD)", 16 + x, 16 + y, int(i), int(255 - i), int((i * 3) & 255)); }
  for (unsigned x = BW; x < TW; x += 3) { const unsigned i = idx(x, TH - 1); chk(s, "spill texels of the last block row", 16 + x, 16 + TH - 1, int(i), int(255 - i), int((i * 3) & 255)); }
  chk(s, "outside", 300, 50, 0, 0, 0);
  return s;
}
GeScene scene_patches(const std::string& dir) {
  GeScene s; s.name = "patches"; Builder b(&s, dir + "/patches.gecap", true);
  b.begin(); b.display_target(); b.clear(abgr(0, 0, 0), 0); b.setup3d();
  const uint32_t VT = VT_COL(7) | VT_POS(3);
  auto grid = [&](float cx, float cy, float half, uint32_t col, float bulge) {
    std::vector<V> cp;
    for (int j = 0; j < 4; j++) for (int i = 0; i < 4; i++) {
      float x = cx - half + 2 * half * float(i) / 3.f, y = cy - half + 2 * half * float(j) / 3.f;
      if ((i == 1 || i == 2) && j == 0) y -= bulge;   // pull the bottom edge's inner control points down
      cp.push_back(vt(x, y, 0, col));
    }
    return cp;
  };
  b.c(OP_PSUB, 8 | (8 << 8)); b.c(OP_PPRIM, 0);
  { auto cp = grid(-0.5f, 0.3f, 0.2f, abgr(255, 0, 0), 0); auto bytes = b.pack(VT, cp); const uint32_t va = b.put(bytes.data(), bytes.size(), 4);
    b.c(OP_VTYPE, VT); b.c(OP_VADDR, va & 0xFFFFFF); b.c(OP_BEZIER, 4 | (4 << 8)); }
  { auto cp = grid(0.0f, 0.3f, 0.2f, abgr(0, 255, 0), 0.4f); auto bytes = b.pack(VT, cp); const uint32_t va = b.put(bytes.data(), bytes.size(), 4);
    b.c(OP_VTYPE, VT); b.c(OP_VADDR, va & 0xFFFFFF); b.c(OP_BEZIER, 4 | (4 << 8)); }
  { auto cp = grid(0.5f, 0.3f, 0.2f, abgr(0, 0, 255), 0); auto bytes = b.pack(VT, cp); const uint32_t va = b.put(bytes.data(), bytes.size(), 4);
    b.c(OP_VTYPE, VT); b.c(OP_VADDR, va & 0xFFFFFF); b.c(OP_SPLINE, 4 | (4 << 8) | (3u << 16) | (3u << 18)); }   // open-open: interpolates the corners
  b.end();
  // flat Bezier square: centre (-0.5, 0.3) -> pixel (120, 95); half 0.2 ndc = 48 x 27 px
  chk(s, "flat Bezier centre", 120, 95, 255, 0, 0); chk(s, "flat Bezier inside near corner", 76, 120, 255, 0, 0); chk(s, "outside", 60, 95, 0, 0, 0);
  // bulged Bezier: the bottom edge (ndc y 0.1) bows down by 0.75 * 0.4 = 0.3 ndc at the middle -> pixel y ~ 163; inside at y 150, x 240
  chk(s, "Bezier bulge covered", 240, 150, 0, 255, 0); chk(s, "Bezier bulge does not reach the corners' line further out", 194, 150, 0, 0, 0);
  // open-open spline on a uniform grid: covers the control square
  chk(s, "spline centre", 360, 95, 0, 0, 255); chk(s, "spline interpolates corner region", 316, 120, 0, 0, 255);
  return s;
}
}  // namespace

GeScene scene_npot_hd(const std::string& dir, uint64_t* hash) {
  GeScene s; s.name = "npot_hd"; Builder b(&s, dir + "/npot_hd.gecap");
  b.begin(); b.display_target(); b.clear(abgr(0, 0, 0), 0);
  b.c(O_TFUNC, 3 | 0x100);
  // the image is stored 12 texels wide (TEXBUFWIDTH 12) inside a 16x8 register: the static key's width candidates are bufw and the
  // register width (KEYS-V2 s2), so the key is tex1_12x8 (Ridge Racer 2: stored/bufw 496 inside a 512-wide register)
  std::vector<uint8_t> t(12 * 8 * 4 + 64, 0);
  for (unsigned y = 0; y < 8; y++) for (unsigned x = 0; x < 12; x++) { uint8_t* p = &t[(y * 12 + x) * 4]; p[0] = uint8_t(x * 20); p[1] = uint8_t(y * 30); p[2] = 100; p[3] = 255; }
  *hash = nge_tex_hash_texels(3, 12, 8, 12, 0, t.data(), 12 * 8 * 4);
  const uint32_t at = b.put(t.data(), t.size()); b.texture(at, 3, 4, 3, 12);
  b.c(O_TWRAP, 1 | (0 << 8));            // U clamp, V repeat
  b.tsprite(0, 0, 96, 64, 0, 0, 12, 16);  // u over the 12-texel key, v twice the 8-texel register height
  b.c(OP_TME, 0); b.end();
  return s;
}

GeScene scene_padded_hd(const std::string& dir,uint64_t* hash) {
  GeScene s;s.name="padded_hd";Builder b(&s,dir+"/padded_hd.gecap");
  b.begin();b.display_target();b.clear(abgr(0,0,0),0);b.c(O_TFUNC,3|0x100);
  std::vector<uint8_t> texels(2*8*4,255);*hash=nge_tex_hash_texels(3,2,8,2,0,texels.data(),texels.size());
  const uint32_t at=b.put(texels.data(),texels.size());b.texture(at,3,1,3,2);b.c(O_TFLT,1|(1<<8));
  b.c(O_TWRAP,0|(1<<8));b.tsprite(0,0,96,64,0,-4,4,12); // repeat U twice; clamp V beyond both edges
  b.c(O_TWRAP,1|(1<<8));b.tsprite(0,80,96,144,-1,0,3,8); // clamp U beyond both padded edges
  b.c(OP_TME,0);b.end();return s;
}

// 2D pictures cut out of one texture with linear filtering (ge_edges.cpp). The sheet has 8x8 cells of one colour each. A cell drawn at its own
// size reads only its own texels on the PSP, so every pixel of it must be that colour at 2x and up too, whatever primitive drew it. A
// picture drawn in pieces must look like the same picture drawn at once.
GeScene scene_pieces(const std::string& dir) {
  GeScene s; s.name = "pieces"; Builder b(&s, dir + "/pieces.gecap");
  b.begin(); b.display_target(); b.clear(abgr(0, 0, 0), 0); b.c(O_TFUNC, 3 | 0x100);
  std::vector<uint32_t> sheet(64 * 64);
  const uint32_t around[4] = {abgr(255, 0, 0), abgr(0, 255, 0), abgr(0, 0, 255), abgr(255, 0, 255)};
  for (unsigned y = 0; y < 64; y++) for (unsigned x = 0; x < 64; x++)
    sheet[y * 64 + x] = y >= 32 ? abgr(int(40 + x * 3), int(250 - x * 3), int((y - 32) * 7 + (x % 8) * 4)) : (x / 8 == 1 && y / 8 == 1) || (x / 8 == 5 && y / 8 == 2) ? abgr(255, 255, 255) : around[(x / 8 + 2 * (y / 8)) & 3];
  b.texture(b.put(sheet.data(), sheet.size() * 4), 3, 6, 6, 64); b.c(O_TFLT, 1 | (1 << 8));
  const uint32_t vt2 = Builder::VT_TSPR, white = 0xFFFFFFFF;
  auto p = [&](float x, float y, float u, float v) { return vt(x, y, 0, white, u, v); };
  auto cell = [&](const char* what, unsigned x, unsigned y, unsigned w = 8, unsigned h = 8) { s.areas.push_back({what, x, y, x + w, y + h, 255, 255, 255, 0}); };
  b.tsprite(8, 8, 16, 16, 8, 8, 16, 16); cell("a sprite", 8, 8);
  b.tsprite(24, 8, 32, 16, 16, 16, 8, 8); cell("a sprite, mirrored both ways", 24, 8);
  b.prim(P_TFAN, vt2, {p(40, 8, 8, 8), p(48, 8, 16, 8), p(48, 16, 16, 16), p(40, 16, 8, 16)}); cell("a fan", 40, 8);
  b.prim(P_TSTRIP, vt2, {p(56, 8, 8, 8), p(56, 16, 8, 16), p(64, 8, 16, 8), p(64, 16, 16, 16)}); cell("a strip", 56, 8);
  b.prim(P_TRIS, vt2, {p(72, 8, 8, 8), p(80, 8, 16, 8), p(72, 16, 8, 16), p(80, 8, 16, 8), p(80, 16, 16, 16), p(72, 16, 8, 16)}); cell("a triangle list", 72, 8);
  b.prim(P_TSTRIP, vt2, {p(88, 8, 8, 8), p(88, 16, 16, 8), p(96, 8, 8, 16), p(96, 16, 16, 16)}); cell("turned by a quarter", 88, 8);
  { std::vector<uint16_t> ix = {0, 1, 2, 3, 3, 4, 4, 5, 6, 7};      // two letters in one strip, from two places of the sheet
    b.prim(P_TSTRIP, vt2 | VT_IDX(2), {p(104, 8, 8, 8), p(104, 16, 8, 16), p(112, 8, 16, 8), p(112, 16, 16, 16), p(112, 8, 40, 16), p(112, 16, 40, 24), p(120, 8, 48, 16), p(120, 16, 48, 24)}, &ix);
    cell("two letters in one strip", 104, 8, 16, 8); }
  b.tsprite(128, 8, 136, 16, 8, 8, 16, 16); b.tsprite(136, 8, 144, 16, 16, 8, 8, 16); cell("a half and its mirror image", 128, 8, 16, 8);
  b.tsprite(152, 8, 168, 24, 8, 8, 16, 16); s.areas.push_back({"at twice its size, inside", 153, 9, 167, 23, 255, 255, 255, 0});
  b.tsprite(176, 8, 180, 12, 8, 8, 16, 16); cell("at half its size", 176, 8, 4, 4);
  // one picture of 64x32: at once, in strips from separate draws, as one strip of triangles, in tiles, and in strips drawn from right to left
  b.tsprite(8, 40, 72, 72, 0, 32, 64, 64);
  for (int k = 0; k < 4; k++) b.tsprite(88 + 16 * k, 40, 104 + 16 * k, 72, float(16 * k), 32, float(16 * k + 16), 64);
  { std::vector<V> v; for (int k = 0; k < 5; k++) { v.push_back(p(float(168 + 16 * k), 40, float(16 * k), 32)); v.push_back(p(float(168 + 16 * k), 72, float(16 * k), 64)); } b.prim(P_TSTRIP, vt2, v); }
  { std::vector<V> v; for (int y = 0; y < 4; y++) for (int x = 0; x < 8; x++) { v.push_back(p(float(248 + 8 * x), float(40 + 8 * y), float(8 * x), float(32 + 8 * y))); v.push_back(p(float(256 + 8 * x), float(48 + 8 * y), float(8 * x + 8), float(40 + 8 * y))); } b.prim(P_SPRITES, vt2, v); }
  for (int k = 3; k >= 0; k--) b.tsprite(328 + 16 * k, 40, 344 + 16 * k, 72, float(16 * k), 32, float(16 * k + 16), 64);
  const char* how[4] = {"in strips", "as one strip of triangles", "in tiles", "in strips from the right"};
  for (int k = 0; k < 4; k++) s.same.push_back({how[k], 8, 40, unsigned(88 + 80 * k), 40, 64, 32, 1});
  b.c(OP_TME, 0); b.end(); return s;
}

// A white screen with the display pass's smoothing: white up to the last pixel. What lies beside the picture in its target was never drawn.
GeScene scene_white(const std::string& dir) {
  GeScene s; s.name = "white_smoothed"; s.smoothed = true; Builder b(&s, dir + "/white_smoothed.gecap");
  b.begin(); b.display_target(); b.sprite(0, 0, 480, 272, abgr(255, 255, 255)); b.end();
  s.areas.push_back({"the whole picture", 0, 0, 480, 272, 255, 255, 255, 0}); return s;
}

// Copies out of a target, the way a game makes a glow: it puts a corner of the screen aside in main memory, draws the whole screen tiny in that
// corner, copies the tiny picture to main memory too, puts the corner back, and lays the tiny picture over the screen. Guest memory never
// holds these pixels. The corner must come back exactly at every scale; the stretched picture has the PSP's own pixels, each a flat block.
GeScene scene_copies(const std::string& dir) {
  GeScene s; s.name = "copies"; Builder b(&s, dir + "/copies.gecap");
  constexpr uint32_t A = 0x08200000u, B = 0x08210000u, D = 0x08220000u;
  auto copy = [&](uint32_t src, unsigned ss, unsigned sx, unsigned sy, uint32_t dst, unsigned ds, unsigned dx, unsigned dy, unsigned w, unsigned h) {
    b.c(OP_TRXSBP, src & 0xFFFFFF); b.c(OP_TRXSBW, ((src >> 24) << 16) | ss); b.c(OP_TRXDBP, dst & 0xFFFFFF); b.c(OP_TRXDBW, ((dst >> 24) << 16) | ds);
    b.c(OP_TRXSPOS, sx | (sy << 10)); b.c(OP_TRXDPOS, dx | (dy << 10)); b.c(OP_TRXSIZE, (w - 1) | ((h - 1) << 10)); b.c(OP_TRXKICK, 1); };
  auto corner = [&](const char* what, unsigned x, unsigned y) {
    s.areas.push_back({std::string(what) + ", red", x, y, x + 31, y + 34, 255, 0, 0, 0}); s.areas.push_back({std::string(what) + ", the line", x + 31, y, x + 37, y + 34, 255, 255, 0, 0});
    s.areas.push_back({std::string(what) + ", green", x + 37, y, x + 60, y + 34, 0, 255, 0, 0}); s.areas.push_back({std::string(what) + ", blue", x, y + 34, x + 60, y + 64, 0, 0, 255, 0});
    s.areas.push_back({std::string(what) + ", the rest", x + 60, y, x + 64, y + 64, 100, 100, 100, 0}); };
  b.begin(); b.display_target(); b.clear(abgr(100, 100, 100), 0); b.c(O_TFUNC, 3);
  b.sprite(0, 0, 31, 34, abgr(255, 0, 0)); b.sprite(31, 0, 37, 34, abgr(255, 255, 0)); b.sprite(37, 0, 60, 34, abgr(0, 255, 0)); b.sprite(0, 34, 60, 64, abgr(0, 0, 255));
  copy(DISP, 512, 0, 0, A, 64, 0, 0, 64, 64);
  b.texture(DISP, 3, 9, 9, 512); b.tsprite(0, 0, 64, 64, 0, 0, 480, 272); b.c(OP_TME, 0);
  copy(DISP, 512, 0, 0, B, 64, 0, 0, 64, 64); copy(DISP, 512, 0, 0, D, 64, 0, 0, 64, 64);
  copy(A, 64, 0, 0, DISP, 512, 0, 0, 64, 64); corner("the corner put back", 0, 0);
  // the tiny picture: its pixel i shows the screen at (i + 1/2) * 480/64: 4 pixels red, 1 the thin line, 3 green; 8 rows of them, then 7 rows blue. On the
  // screen each is 3 3/4 pixels wide: the line fills one, although it is only 3 of 240 pixels wide in the picture itself
  b.texture(B, 3, 6, 6, 64); b.tsprite(100, 100, 340, 236, 0, 0, 64, 64); b.c(OP_TME, 0);
  s.areas.push_back({"the tiny picture stretched, red", 100, 100, 115, 117, 255, 0, 0, 0}); s.areas.push_back({"the tiny picture stretched, the line", 115, 100, 118, 117, 255, 255, 0, 0});
  s.areas.push_back({"the tiny picture stretched, green", 119, 100, 130, 117, 0, 255, 0, 0}); s.areas.push_back({"the tiny picture stretched, blue", 100, 117, 130, 131, 0, 0, 255, 0});
  s.areas.push_back({"the tiny picture stretched, the rest", 130, 100, 340, 236, 100, 100, 100, 0});
  b.end();
  // the next frame: the copy still is where it was; one that the game has written over since shows what the game wrote
  std::vector<uint32_t> own(64 * 64, abgr(200, 0, 200)); tm_put(&b.m, D, own.data(), uint32_t(own.size() * 4));
  b.begin(); b.display_target(); b.c(O_TFUNC, 3);
  b.texture(A, 3, 6, 6, 64); b.tsprite(400, 180, 464, 244, 0, 0, 64, 64); corner("the corner drawn from memory a frame later", 400, 180);
  b.texture(D, 3, 6, 6, 64); b.tsprite(400, 100, 464, 164, 0, 0, 64, 64); s.areas.push_back({"memory the game wrote over", 400, 100, 464, 164, 200, 0, 200, 0});
  // and a part of it, copied onto the screen
  copy(A, 64, 16, 16, DISP, 512, 360, 20, 32, 32); s.areas.push_back({"a part put back, red", 360, 20, 375, 38, 255, 0, 0, 0}); s.areas.push_back({"a part put back, blue", 360, 38, 392, 52, 0, 0, 255, 0});
  b.c(OP_TME, 0); b.end(); return s;
}

std::vector<GeScene> build_scenes(const std::string& dir) {
  std::vector<GeScene> v;
  v.push_back(scene_clear(dir)); v.push_back(scene_textures(dir)); v.push_back(scene_tris3d(dir)); v.push_back(scene_skin(dir));
  v.push_back(scene_blend(dir)); v.push_back(scene_depth(dir)); v.push_back(scene_stencil(dir)); v.push_back(scene_scissor(dir));
  v.push_back(scene_rtt(dir)); v.push_back(scene_rtt_persist(dir)); v.push_back(scene_tests(dir)); v.push_back(scene_lighting(dir));
  v.push_back(scene_morph(dir)); v.push_back(scene_tfunc(dir)); v.push_back(scene_cull(dir));
  v.push_back(scene_abs_565(dir)); v.push_back(scene_pixel_mask(dir)); v.push_back(scene_logic(dir)); v.push_back(scene_stencil_alpha(dir));
  v.push_back(scene_quant(dir)); v.push_back(scene_double_alpha(dir)); v.push_back(scene_transfer_clut(dir)); v.push_back(scene_lod(dir)); v.push_back(scene_patches(dir));
  v.push_back(scene_swz_bufw(dir));   // TASK72
  v.push_back(scene_pieces(dir)); v.push_back(scene_white(dir)); v.push_back(scene_copies(dir));
  return v;
}
