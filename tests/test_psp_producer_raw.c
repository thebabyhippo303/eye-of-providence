/* SPDX-License-Identifier: GPL-3.0-only */
/* The PSP GE display list producer (providence/psp_producer.h) and the "psp" renderer, through the public C API only.
   GE list words, vertices, a CLUT4 and a CLUT8 texture and their palettes sit in a small guest memory (32 MiB main RAM
   at 0x08000000, 2 MiB VRAM at 0x04000000). The producer runs two lists and seals an NGEF packet; eop_open("psp", scale)
   draws it at scales 1 and 2; exact pixel sites are checked against this file's model of the GE rules (as PPSSPP's GPU
   sources state them: ge_constants.h, GPUState.h, VertexDecoderCommon.cpp, TextureDecoder.h, RasterizerRectangle.cpp,
   GPUCommon.cpp).

   List 1 (0x08800000), stalled once and resumed:
     a clear-mode sprite over the screen (background); a triangle; a 4-vertex triangle strip; an indexed quad (u16
     indices through IADDR); sprite A: a 16 x 16 CLUT4 texture (bufw 32, low nibble = even x) through an ABGR8888 palette
     loaded with LOADCLUT; sprite D: the same at 2 px a texel; sprite A2: the same texture after CLUTADDR moves to another
     palette WITHOUT a LOADCLUT, so it must still show palette A; [stall]; CALL to a sub-list that loads a 565 palette and
     draws sprite B, a 16 x 16 CLUT8 texture (bufw 32) through CLUTFORMAT shift 1, mask 0x0F, start 1; RET; FINISH; END.
   Between the lists the host (the CPU) rewrites the CLUT8 texture's bytes.
   List 2 (0x08801800), run after list 1 is DONE: sprite B2 from the state list 1 left (registers, texture and loaded
     CLUT carry between lists), after a TEXFLUSH, so it shows the rewritten texture while B keeps the old one; then a
     block transfer (TRXKICK, 32-bit, 16 x 1) copies a palette into empty RAM, which is loaded with LOADCLUT and drawn
     on sprite C (CLUT4), so the transfer must have reached guest memory, in order, through the write callback; then
     sprite E adds a CLUT4 texture to the background (BLENDMODE FIXA/FIXB 0xFFFFFF, op add): each pixel is texel + bg.
   Every check runs twice: on the original guest data, then on edited data (palette A reversed, palette B's entries
   16-31 rotated, the transferred and additive palettes rotated, new triangle and strip colours). The edited picture is
   also checked against the original expectations, which must fail, so a blank or unchanged picture cannot pass.
   Producer checks: STALLED at the stall, DONE, one FINISH event per list, no read outside guest memory, exactly the
   transfer's guest write; a command budget of 7 (every YIELD resumed) gives a byte-identical packet; a list whose
   vertices are unmapped stops with EOP_PSP_ERROR and a reason.
     test_psp_producer_raw [--producer-only]   (exit 0: pass; --producer-only: no GPU, the producer's checks only) */
#include <providence/eop.h>
#include <providence/psp_producer.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { kRamBase = 0x08000000u, kRamBytes = 0x02000000u, kVramBase = 0x04000000u, kVramBytes = 0x00200000u };
enum { kW = 480, kH = 272 };
/* guest addresses */
enum {
  kList1 = 0x08800000u, kSub = 0x08801000u, kList2 = 0x08801800u, kList3 = 0x08801C00u, kVerts = 0x08802000u,
  kIndices = 0x08803000u, kTex4 = 0x08804000u, kTex8 = 0x08805000u, kPalA = 0x08806000u, kPalA2 = 0x08806100u,
  kPalB = 0x08806200u, kPalT = 0x08806300u, kPalA3 = 0x08806400u, kPalK = 0x08806500u
};
enum { kBufw4 = 32, kBufw8 = 32 };   /* texels per row (CLUT4 rounds to 32, CLUT8 to 16) */
enum { kSpriteY = 128, kTexel = 6 };  /* sprites A, A2, B, B2: 16 x 16 texels, 6 px a texel, 96 x 96 px */
static const int kSpriteX[4] = {8, 112, 216, 320};
enum { kCX = 8, kCY = 232, kDX = 48, kEX = 96, kCTexel = 2 };   /* sprites C, E (list 2) and D (list 1): 16 x 16 texels, 2 px a texel */

typedef struct Guest { uint8_t* ram; uint8_t* vram; unsigned bad_reads, writes; uint32_t write_lo, write_hi; } Guest;

static uint8_t* at(Guest* g, uint32_t a, uint32_t n) {
  a &= 0x0FFFFFFFu;
  if (a >= kRamBase && a - kRamBase < kRamBytes && n <= kRamBytes - (a - kRamBase)) return g->ram + (a - kRamBase);
  if (a >= kVramBase && a - kVramBase < kVramBytes && n <= kVramBytes - (a - kVramBase)) return g->vram + (a - kVramBase);
  return NULL;
}
static int guest_read(void* user, uint32_t address, void* dst, uint32_t bytes) {
  Guest* g = user;
  uint8_t* p = at(g, address, bytes);
  if (!p) { g->bad_reads++; return 0; }
  memcpy(dst, p, bytes);
  return 1;
}
static int guest_write(void* user, uint32_t address, const void* src, uint32_t bytes) {
  Guest* g = user;
  uint8_t* p = at(g, address, bytes);
  if (!g->writes++ || address < g->write_lo) g->write_lo = address;
  if (address + bytes > g->write_hi) g->write_hi = address + bytes;
  if (!p) return 0;
  memcpy(p, src, bytes);
  return 1;
}
static Guest guest_new(void) {
  Guest g = {calloc(1, kRamBytes), calloc(1, kVramBytes), 0, 0, 0, 0};
  if (!g.ram || !g.vram) { fprintf(stderr, "out of memory\n"); exit(1); }
  return g;
}
static void guest_free(Guest* g) { free(g->ram), free(g->vram); }

static void put16(uint8_t* p, unsigned v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; ++i) p[i] = (uint8_t)(v >> (8 * i)); }

/* GE list words: little-endian, opcode in bits 24-31, data in bits 0-23 */
typedef struct List { Guest* g; uint32_t addr, n; } List;
static void w(List* l, unsigned op, uint32_t data) {
  put32(at(l->g, l->addr + 4u * l->n, 4), ((uint32_t)op << 24) | (data & 0xFFFFFFu));
  l->n++;
}
static uint32_t here(const List* l) { return l->addr + 4u * l->n; }
static uint32_t lo(uint32_t a) { return a & 0xFFFFFFu; }

/* vertices: through mode, colour ABGR8888 (bytes R, G, B, A), position s16 x, y, u16 z; textured adds u16 u, v first */
static uint32_t g_vtx;
static uint32_t cvert(Guest* g, int x, int y, const uint8_t c[3]) {   /* 12 bytes: colour 0, position 4 */
  const uint32_t a = g_vtx;
  uint8_t* p = at(g, a, 12);
  p[0] = c[0], p[1] = c[1], p[2] = c[2], p[3] = 255;
  put16(p + 4, (unsigned)x), put16(p + 6, (unsigned)y), put16(p + 8, 0);
  g_vtx += 12;
  return a;
}
static uint32_t tvert(Guest* g, int u, int v, int x, int y) {   /* 16 bytes: uv 0, colour 4 (white), position 8 */
  const uint32_t a = g_vtx;
  uint8_t* p = at(g, a, 16);
  put16(p, (unsigned)u), put16(p + 2, (unsigned)v);
  p[4] = p[5] = p[6] = p[7] = 255;
  put16(p + 8, (unsigned)x), put16(p + 10, (unsigned)y), put16(p + 12, 0);
  g_vtx += 16;
  return a;
}

enum {
  VADDR = 0x01, IADDR = 0x02, PRIM = 0x04, CALL = 0x0A, RET = 0x0B, END = 0x0C, FINISH = 0x0F, BASE = 0x10,
  VTYPE = 0x12, REGION1 = 0x15, REGION2 = 0x16, LIGHTING = 0x17, CULLFACE = 0x1D, TEXMAP = 0x1E, BLEND = 0x21,
  ATEST = 0x22, ZTEST = 0x23, STENCIL = 0x24, SHADE = 0x50, FBPTR = 0x9C, FBW = 0x9D, TEXADDR0 = 0xA0, TEXBUFW0 = 0xA8,
  CLUTADDR = 0xB0, CLUTUPPER = 0xB1, TRXSRC = 0xB2, TRXSRCW = 0xB3, TRXDST = 0xB4, TRXDSTW = 0xB5, TEXSIZE0 = 0xB8,
  TEXMODE = 0xC2, TEXFORMAT = 0xC3, LOADCLUT = 0xC4, CLUTFORMAT = 0xC5, TEXFILTER = 0xC6, TEXWRAP = 0xC7,
  TEXFUNC = 0xC9, TEXFLUSH = 0xCB, FBFMT = 0xD2, CLEARMODE = 0xD3, SCISSOR1 = 0xD4, SCISSOR2 = 0xD5, MASKRGB = 0xE8,
  MASKALPHA = 0xE9, BLENDMODE = 0xDF, BLENDFIXA = 0xE0, BLENDFIXB = 0xE1, TRXKICK = 0xEA, TRXSRCPOS = 0xEB, TRXDSTPOS = 0xEC, TRXSIZE = 0xEE
};
enum { THROUGH = 1u << 23, TC16 = 2u, COL8888 = 7u << 2, POS16 = 2u << 7, IDX16 = 2u << 11 };
enum { TRIANGLES = 3, STRIP = 4, SPRITES = 6 };
static uint32_t prim(unsigned type, unsigned count) { return (type << 16) | count; }

typedef struct Colours { uint8_t bg[3], tri[3], strip[3], quad[3]; } Colours;

static void palettes(Guest* g, int edited) {
  for (unsigned i = 0; i < 16; ++i) {   /* A: ABGR8888; A2: magenta, must never show; T: the transfer's source */
    const unsigned j = edited ? 15 - i : i, t = edited ? (i + 7) & 15 : i;
    uint8_t* p = at(g, kPalA + 4 * i, 4);
    p[0] = (uint8_t)(15 * j + 10), p[1] = (uint8_t)(250 - 14 * j), p[2] = (uint8_t)((j * 53 + 30) & 255), p[3] = 255;
    uint8_t* q = at(g, kPalA2 + 4 * i, 4);
    q[0] = 255, q[1] = 0, q[2] = 255, q[3] = 255;
    uint8_t* r = at(g, kPalT + 4 * i, 4);
    r[0] = (uint8_t)(255 - 12 * t), r[1] = (uint8_t)((40 * t + 5) & 255), r[2] = (uint8_t)(100 + 9 * t), r[3] = 255;
    const unsigned k = edited ? (i + 3) & 15 : i;   /* K: sprite E's additive palette */
    uint8_t* e = at(g, kPalK + 4 * i, 4);
    e[0] = (uint8_t)(10 + 9 * k), e[1] = (uint8_t)(20 + 6 * k), e[2] = (uint8_t)(30 + 5 * k), e[3] = 255;
  }
  for (unsigned i = 0; i < 32; ++i) {   /* B: BGR565 (R in bits 0-4); entries 0-15 magenta, never selected (start 1) */
    unsigned v = 0xF81Fu;
    if (i >= 16) {
      const unsigned j = edited ? 16 + ((i - 16 + 5) & 15) : i;
      v = ((j * 3) & 31) | (((63 - 2 * j) & 63) << 5) | (((j * 5 + 7) & 31) << 11);
    }
    put16(at(g, kPalB + 2 * i, 2), v);
  }
}

static void textures(Guest* g) {
  for (unsigned y = 0; y < 16; ++y)   /* CLUT4: index (x + 3y) & 15, low nibble the even x; the row's tail is junk */
    for (unsigned x = 0; x < kBufw4; x += 2) {
      const unsigned i0 = x < 16 ? (x + 3 * y) & 15 : 15, i1 = x < 16 ? (x + 1 + 3 * y) & 15 : 14;
      *at(g, kTex4 + y * (kBufw4 / 2) + x / 2, 1) = (uint8_t)(i0 | (i1 << 4));
    }
  for (unsigned y = 0; y < 16; ++y)   /* CLUT8: one byte a texel; the row's tail is junk */
    for (unsigned x = 0; x < kBufw8; ++x) *at(g, kTex8 + y * kBufw8 + x, 1) = (uint8_t)(x < 16 ? (x * 7 + y * 16 + 0x40) : 0xFF);
}
/* the host's CPU write between the two lists */
static void host_edit(Guest* g) {
  for (unsigned y = 0; y < 16; ++y)
    for (unsigned x = 0; x < 16; ++x) *at(g, kTex8 + y * kBufw8 + x, 1) ^= 0x1E;
}

/* Builds the guest memory and the lists. Returns the stall address (the CALL). */
static uint32_t build(Guest* g, int edited, Colours* c) {
  static const uint8_t bg[3] = {20, 40, 90}, tri[2][3] = {{230, 60, 40}, {40, 90, 230}}, strip[2][3] = {{60, 200, 90}, {250, 150, 20}},
                       quad[3] = {200, 200, 50};
  memcpy(c->bg, bg, 3), memcpy(c->tri, tri[edited], 3), memcpy(c->strip, strip[edited], 3), memcpy(c->quad, quad, 3);
  palettes(g, edited);
  textures(g);
  g_vtx = kVerts;
  const uint32_t v_clear = cvert(g, 0, 0, c->bg);
  cvert(g, kW, kH, c->bg);
  const uint32_t v_tri = cvert(g, 16, 16, c->tri);
  cvert(g, 136, 16, c->tri), cvert(g, 16, 106, c->tri);
  const uint32_t v_strip = cvert(g, 152, 16, c->strip);
  cvert(g, 232, 16, c->strip), cvert(g, 152, 106, c->strip), cvert(g, 232, 106, c->strip);
  const uint32_t v_quad = cvert(g, 248, 16, c->quad);
  cvert(g, 328, 16, c->quad), cvert(g, 248, 106, c->quad), cvert(g, 328, 106, c->quad);
  static const unsigned idx[6] = {0, 1, 2, 2, 1, 3};
  for (int i = 0; i < 6; ++i) put16(at(g, kIndices + 2u * (unsigned)i, 2), idx[i]);
  uint32_t v_sprite[4];
  for (int s = 0; s < 4; ++s) {
    v_sprite[s] = tvert(g, 0, 0, kSpriteX[s], kSpriteY);
    tvert(g, 16, 16, kSpriteX[s] + 16 * kTexel, kSpriteY + 16 * kTexel);
  }
  const uint32_t v_c = tvert(g, 0, 0, kCX, kCY);
  tvert(g, 16, 16, kCX + 16 * kCTexel, kCY + 16 * kCTexel);
  const uint32_t v_d = tvert(g, 0, 0, kDX, kCY);
  tvert(g, 16, 16, kDX + 16 * kCTexel, kCY + 16 * kCTexel);
  const uint32_t v_e = tvert(g, 0, 0, kEX, kCY);
  tvert(g, 16, 16, kEX + 16 * kCTexel, kCY + 16 * kCTexel);

  List l = {g, kList1, 0};
  w(&l, BASE, 0x08u << 16);
  w(&l, REGION1, 0), w(&l, REGION2, (271u << 10) | 479u);
  w(&l, FBPTR, 0), w(&l, FBW, 512), w(&l, FBFMT, 3);
  w(&l, SCISSOR1, 0), w(&l, SCISSOR2, (271u << 10) | 479u);
  w(&l, LIGHTING, 0), w(&l, CULLFACE, 0), w(&l, BLEND, 0), w(&l, ATEST, 0), w(&l, ZTEST, 0), w(&l, STENCIL, 0);
  w(&l, MASKRGB, 0), w(&l, MASKALPHA, 0), w(&l, SHADE, 1), w(&l, TEXMAP, 0);
  w(&l, CLEARMODE, 0x701);   /* clear colour, alpha/stencil and depth */
  w(&l, VTYPE, THROUGH | COL8888 | POS16), w(&l, VADDR, lo(v_clear)), w(&l, PRIM, prim(SPRITES, 2));
  w(&l, CLEARMODE, 0);
  w(&l, VADDR, lo(v_tri)), w(&l, PRIM, prim(TRIANGLES, 3));
  w(&l, VADDR, lo(v_strip)), w(&l, PRIM, prim(STRIP, 4));
  w(&l, VTYPE, THROUGH | COL8888 | POS16 | IDX16), w(&l, VADDR, lo(v_quad)), w(&l, IADDR, lo(kIndices)), w(&l, PRIM, prim(TRIANGLES, 6));
  /* sprite A: CLUT4 through palette A */
  w(&l, VTYPE, THROUGH | TC16 | COL8888 | POS16), w(&l, TEXMAP, 1);
  w(&l, CLUTADDR, lo(kPalA)), w(&l, CLUTUPPER, 0x08u << 16), w(&l, CLUTFORMAT, 0x00FF00u | 3u), w(&l, LOADCLUT, 2);
  w(&l, TEXMODE, 0), w(&l, TEXFORMAT, 4), w(&l, TEXADDR0, lo(kTex4)), w(&l, TEXBUFW0, (0x08u << 16) | kBufw4);
  w(&l, TEXSIZE0, (4u << 8) | 4u), w(&l, TEXFILTER, 0), w(&l, TEXWRAP, 0x101), w(&l, TEXFUNC, 0x103), w(&l, TEXFLUSH, 0);
  w(&l, VADDR, lo(v_sprite[0])), w(&l, PRIM, prim(SPRITES, 2));
  w(&l, VADDR, lo(v_d)), w(&l, PRIM, prim(SPRITES, 2));   /* sprite D: the same at 2 px a texel */
  /* sprite A2: CLUTADDR moves to palette A2, no LOADCLUT: the loaded palette A stays */
  w(&l, CLUTADDR, lo(kPalA2)), w(&l, VADDR, lo(v_sprite[1])), w(&l, PRIM, prim(SPRITES, 2));
  const uint32_t stall = here(&l);
  w(&l, CALL, lo(kSub));
  w(&l, FINISH, 0), w(&l, END, 0);

  List s = {g, kSub, 0};   /* sprite B: CLUT8 through palette B (565), shift 1, mask 0x0F, start 1 */
  w(&s, CLUTADDR, lo(kPalB)), w(&s, CLUTFORMAT, (1u << 16) | (0x0Fu << 8) | (1u << 2) | 0u), w(&s, LOADCLUT, 2);
  w(&s, TEXFORMAT, 5), w(&s, TEXADDR0, lo(kTex8)), w(&s, TEXBUFW0, (0x08u << 16) | kBufw8), w(&s, TEXFLUSH, 0);
  w(&s, VADDR, lo(v_sprite[2])), w(&s, PRIM, prim(SPRITES, 2));
  w(&s, RET, 0);

  List l2 = {g, kList2, 0};   /* sprite B2 from the state list 1 left, after the host's write */
  w(&l2, TEXFLUSH, 0), w(&l2, VADDR, lo(v_sprite[3])), w(&l2, PRIM, prim(SPRITES, 2));
  /* the block transfer: 16 x 1 32-bit pixels from palette T to the empty kPalA3, then loaded and drawn on sprite C */
  w(&l2, TRXSRC, lo(kPalT)), w(&l2, TRXSRCW, (0x08u << 16) | 16u), w(&l2, TRXDST, lo(kPalA3)), w(&l2, TRXDSTW, (0x08u << 16) | 16u);
  w(&l2, TRXSRCPOS, 0), w(&l2, TRXDSTPOS, 0), w(&l2, TRXSIZE, 15u), w(&l2, TRXKICK, 1);
  w(&l2, CLUTADDR, lo(kPalA3)), w(&l2, CLUTFORMAT, 0x00FF00u | 3u), w(&l2, LOADCLUT, 2);
  w(&l2, TEXFORMAT, 4), w(&l2, TEXADDR0, lo(kTex4)), w(&l2, TEXBUFW0, (0x08u << 16) | kBufw4), w(&l2, TEXFLUSH, 0);
  w(&l2, VADDR, lo(v_c)), w(&l2, PRIM, prim(SPRITES, 2));
  /* sprite E: palette K added to the background (BLENDMODE FIXA x src + FIXB x dst, op add, both fixes 0xFFFFFF) */
  w(&l2, CLUTADDR, lo(kPalK)), w(&l2, LOADCLUT, 2), w(&l2, TEXFLUSH, 0);
  w(&l2, BLENDMODE, 10u | (10u << 4) | (0u << 8)), w(&l2, BLENDFIXA, 0xFFFFFF), w(&l2, BLENDFIXB, 0xFFFFFF), w(&l2, BLEND, 1);
  w(&l2, VADDR, lo(v_e)), w(&l2, PRIM, prim(SPRITES, 2));
  w(&l2, BLEND, 0);
  w(&l2, FINISH, 0), w(&l2, END, 0);

  List l3 = {g, kList3, 0};   /* the probe: a triangle whose vertices sit at 0x0C000000, outside guest memory */
  w(&l3, BASE, 0x0Cu << 16), w(&l3, VTYPE, THROUGH | COL8888 | POS16), w(&l3, TEXMAP, 0), w(&l3, VADDR, 0);
  w(&l3, PRIM, prim(TRIANGLES, 3)), w(&l3, FINISH, 0), w(&l3, END, 0);
  return stall;
}

/* ---- the model: expected colours at sites ---- */
typedef struct Site { int x, y; uint8_t c[3]; } Site;
typedef struct Sites { Site* s; int n, cap; } Sites;
static void add(Sites* v, int x, int y, const uint8_t c[3]) {
  if (v->n == v->cap) {
    v->cap = v->cap ? 2 * v->cap : 1024;
    v->s = realloc(v->s, (size_t)v->cap * sizeof(Site));
    if (!v->s) exit(1);
  }
  v->s[v->n].x = x, v->s[v->n].y = y, memcpy(v->s[v->n].c, c, 3), v->n++;
}
static unsigned expand5(unsigned v) { return (v << 3) | (v >> 2); }
static unsigned expand6(unsigned v) { return (v << 2) | (v >> 4); }

static void texel_4(Guest* g, uint32_t palette, unsigned x, unsigned y, uint8_t out[3]) {
  const uint8_t b = *at(g, kTex4 + y * (kBufw4 / 2) + x / 2, 1);
  const unsigned index = (x & 1) ? b >> 4 : b & 15;   /* CLUT4: low nibble the even x */
  const unsigned entry = ((index >> 0) & 0xFF) | (0u << 4);
  memcpy(out, at(g, palette + 4 * entry, 4), 3);
}
static void texel_8(Guest* g, unsigned x, unsigned y, uint8_t out[3]) {
  const uint8_t b = *at(g, kTex8 + y * kBufw8 + x, 1);
  const unsigned entry = ((b >> 1) & 0x0F) | ((1u << 4) & 0x1FF);   /* shift 1, mask 0x0F, start 1 (x16) */
  const uint8_t* p = at(g, kPalB + 2 * entry, 2);
  const unsigned v = p[0] | (p[1] << 8);
  out[0] = (uint8_t)expand5(v & 31), out[1] = (uint8_t)expand6((v >> 5) & 63), out[2] = (uint8_t)expand5((v >> 11) & 31);
}
static const uint8_t* g_bg;
static void sprite_sites(Guest* g, Sites* v, int x0, int y0, int texel, int kind) {   /* kind 0: CLUT4 A, 1: CLUT8, 2: CLUT4 T, 3: CLUT4 K + bg */
  for (unsigned ty = 0; ty < 16; ++ty)
    for (unsigned tx = 0; tx < 16; ++tx) {
      uint8_t t[3];
      if (kind == 1) texel_8(g, tx, ty, t);
      else texel_4(g, kind == 0 ? kPalA : kind == 2 ? kPalT : kPalK, tx, ty, t);
      if (kind == 3)
        for (int ch = 0; ch < 3; ++ch) t[ch] = (uint8_t)(t[ch] + g_bg[ch] > 255 ? 255 : t[ch] + g_bg[ch]);
      add(v, x0 + texel * (int)tx + texel / 2, y0 + texel * (int)ty + texel / 2, t);
    }
}

static int in_box(int x, int y, int x0, int y0, int x1, int y1, int m) { return x >= x0 + m && x < x1 - m && y >= y0 + m && y < y1 - m; }
/* Sites drawn by list 1 (from the memory as list 1 saw it). */
static void expect_list1(Guest* g, const Colours* c, Sites* v) {
  g_bg = c->bg;
  /* the triangle (16,16) (136,16) (16,106): inside 3 px from every edge, and outside it within its box */
  for (int y = 16; y < 106; y += 5)
    for (int x = 16; x < 136; x += 5) {
      const int e = 90 * (x - 16) + 120 * (y - 16);   /* hypotenuse: e = 10800, 150 per px */
      if (x >= 19 && y >= 19 && e <= 10800 - 450) add(v, x, y, c->tri);
      else if (e >= 10800 + 450) add(v, x, y, c->bg);
    }
  for (int y = 19; y < 104; y += 6)
    for (int x = 155; x < 230; x += 6) add(v, x, y, c->strip);
  for (int y = 19; y < 104; y += 6)
    for (int x = 251; x < 326; x += 6) add(v, x, y, c->quad);
  sprite_sites(g, v, kSpriteX[0], kSpriteY, kTexel, 0);
  sprite_sites(g, v, kSpriteX[1], kSpriteY, kTexel, 0);
  sprite_sites(g, v, kSpriteX[2], kSpriteY, kTexel, 1);
  sprite_sites(g, v, kDX, kCY, kCTexel, 0);
  /* background: a grid clear of every shape's box by 4 px */
  for (int y = 2; y < kH; y += 10)
    for (int x = 2; x < kW; x += 10) {
      int clear = !in_box(x, y, 16, 16, 136, 106, -4) && !in_box(x, y, 152, 16, 232, 106, -4) && !in_box(x, y, 248, 16, 328, 106, -4) &&
                  !in_box(x, y, kCX, kCY, kCX + 16 * kCTexel, kCY + 16 * kCTexel, -4) &&
                  !in_box(x, y, kDX, kCY, kDX + 16 * kCTexel, kCY + 16 * kCTexel, -4) &&
                  !in_box(x, y, kEX, kCY, kEX + 16 * kCTexel, kCY + 16 * kCTexel, -4);
      for (int s = 0; s < 4; ++s) clear = clear && !in_box(x, y, kSpriteX[s], kSpriteY, kSpriteX[s] + 96, kSpriteY + 96, -4);
      if (clear) add(v, x, y, c->bg);
    }
}
/* Sites drawn by list 2 (after the host's write). */
static void expect_list2(Guest* g, Sites* v) {
  sprite_sites(g, v, kSpriteX[3], kSpriteY, kTexel, 1);
  sprite_sites(g, v, kCX, kCY, kCTexel, 2);
  sprite_sites(g, v, kEX, kCY, kCTexel, 3);
}

static int check(const Sites* v, const uint8_t* px, unsigned width, unsigned scale, int quiet) {
  int ok = 0, shown = 0;
  for (int i = 0; i < v->n; ++i) {
    const unsigned x = (unsigned)v->s[i].x * scale + (scale > 1), y = (unsigned)v->s[i].y * scale + (scale > 1);
    const uint8_t* p = px + ((size_t)y * width + x) * 4;
    if (!memcmp(p, v->s[i].c, 3)) { ok++; continue; }
    if (!quiet && shown++ < 8)
      printf("  site %d,%d: got %u,%u,%u want %u,%u,%u\n", v->s[i].x, v->s[i].y, p[0], p[1], p[2], v->s[i].c[0], v->s[i].c[1], v->s[i].c[2]);
  }
  return ok;
}

static const char* kind_name(unsigned k) { return k == NGE_FINISH ? "FINISH" : k == NGE_SIGNAL ? "SIGNAL" : k ? "other" : "none"; }

/* Runs the producer over list 1 (stalled once), the host's write, and list 2. Returns a copy of the sealed packet
   (NULL on failure); with Sites given, records the expectations at the matching moments. */
static uint8_t* run(Guest* g, uint32_t stall, uint32_t budget, int verbose, const Colours* c, Sites* want, size_t* bytes, int* bad) {
  const EopPspMemory memory = {g, guest_read, guest_write};
  EopPspProducer* prod = eop_psp_producer_open(&memory, budget);
  if (!prod) { printf("producer open failed: %s\n", eop_last_error()); *bad = 1; return NULL; }
  unsigned yields = 0;
  EopPspResult r = eop_psp_producer_list(prod, 1, kList1, stall);
  while (r == EOP_PSP_YIELD) yields++, r = eop_psp_producer_resume(prod, stall);
  if (verbose) printf("list 1 with stall at 0x%08x: %d (want 2 STALLED)\n", stall, (int)r);
  *bad |= r != EOP_PSP_STALLED;
  NimbusGeEvent ev;
  unsigned k = eop_psp_producer_event(prod, &ev);
  if (verbose) printf("  event while stalled: %s\n", kind_name(k));
  *bad |= k != 0;
  r = eop_psp_producer_resume(prod, 0);
  while (r == EOP_PSP_YIELD) yields++, r = eop_psp_producer_resume(prod, 0);
  if (verbose) printf("resume: %d (want 1 DONE)\n", (int)r);
  *bad |= r != EOP_PSP_DONE;
  k = eop_psp_producer_event(prod, &ev);
  if (verbose) printf("  event: %s list %u arg %u at 0x%08x\n", kind_name(k), k ? ev.list_id : 0, k ? ev.arg : 0, k ? ev.cmd_addr : 0);
  *bad |= k != NGE_FINISH || ev.list_id != 1;
  if (want) expect_list1(g, c, want);
  host_edit(g);
  r = eop_psp_producer_list(prod, 2, kList2, 0);
  while (r == EOP_PSP_YIELD) yields++, r = eop_psp_producer_resume(prod, 0);
  if (verbose) printf("list 2: %d (want 1 DONE)\n", (int)r);
  if (r == EOP_PSP_ERROR) printf("  producer: %s\n", eop_psp_producer_last_error(prod));
  *bad |= r != EOP_PSP_DONE;
  k = eop_psp_producer_event(prod, &ev);
  if (verbose) printf("  event: %s list %u at 0x%08x\n", kind_name(k), k ? ev.list_id : 0, k ? ev.cmd_addr : 0);
  *bad |= k != NGE_FINISH || ev.list_id != 2;
  *bad |= eop_psp_producer_event(prod, &ev) != 0;
  if (want) expect_list2(g, want);
  const int copied = !memcmp(at(g, kPalA3, 64), at(g, kPalT, 64), 64);
  if (verbose)
    printf("guest reads outside memory %u; guest writes %u, to [0x%08x, 0x%08x); the transfer's bytes %s (want 0; >= 1, "
           "within [0x%08x, 0x%08x); equal)\n",
           g->bad_reads, g->writes, g->write_lo, g->write_hi, copied ? "equal" : "DIFFER", kPalA3, kPalA3 + 64);
  *bad |= g->bad_reads != 0 || g->writes == 0 || g->write_lo < kPalA3 || g->write_hi > kPalA3 + 64 || !copied;
  if (budget) printf("command budget %u: %u yields\n", budget, yields);
  const EopPspDisplay display = {kVramBase, 512, 3, 1, 1};
  const void* packet = eop_psp_producer_finish(prod, &display, bytes);
  uint8_t* out = packet ? malloc(*bytes) : NULL;
  if (out) memcpy(out, packet, *bytes);
  else printf("finish failed: %s\n", eop_psp_producer_last_error(prod)), *bad = 1;
  eop_psp_producer_close(prod);
  return out;
}

static uint64_t fnv(const uint8_t* p, size_t n) {
  uint64_t h = 0xcbf29ce484222325ull;
  for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 0x100000001b3ull;
  return h;
}

/* One guest variant (original or edited): the producer's checks, then its picture at scales 1 and 2. */
static int variant(int edited, int producer_only) {
  int bad = 0;
  Guest g = guest_new();
  Colours colours;
  const uint32_t stall = build(&g, edited, &colours);
  Sites want = {0};
  size_t bytes = 0;
  printf("== %s guest data\n", edited ? "edited" : "original");
  uint8_t* packet = run(&g, stall, 0, 1, &colours, &want, &bytes, &bad);
  if (!packet) { free(want.s), guest_free(&g); return 1; }
  printf("packet %zu bytes, FNV-1a %016llx\n", bytes, (unsigned long long)fnv(packet, bytes));

  { /* the same lists with a command budget of 7: every YIELD resumed, the same packet */
    Guest g7 = guest_new();
    Colours c7;
    int bad7 = 0;
    size_t bytes7 = 0;
    uint8_t* p7 = run(&g7, build(&g7, edited, &c7), 7, 0, &c7, NULL, &bytes7, &bad7);
    const int same = p7 && bytes7 == bytes && !memcmp(p7, packet, bytes);
    printf("  its packet: %zu bytes, %s the unbudgeted one%s\n", bytes7, same ? "identical to" : "DIFFERENT from", bad7 ? " (run FAILED)" : "");
    bad |= !same || bad7;
    free(p7), guest_free(&g7);
  }
  { /* unmapped vertices: the list stops with an error and a reason */
    Guest g3 = guest_new();
    Colours c3;
    build(&g3, edited, &c3);
    const EopPspMemory memory = {&g3, guest_read, guest_write};
    EopPspProducer* prod = eop_psp_producer_open(&memory, 0);
    const EopPspResult r = prod ? eop_psp_producer_list(prod, 3, kList3, 0) : EOP_PSP_DONE;
    const char* why = prod ? eop_psp_producer_last_error(prod) : "";
    printf("vertices at 0x0C000000 (unmapped): result %d (want 0 ERROR), reason \"%s\"\n", (int)r, why ? why : "(null)");
    bad |= r != EOP_PSP_ERROR || !why || !*why;
    if (prod) eop_psp_producer_close(prod);
    guest_free(&g3);
  }

  for (unsigned scale = 1; !producer_only && scale <= 2; ++scale) {
    EopContext* ctx = eop_open("psp", scale);
    if (!ctx) { printf("eop_open(\"psp\", %u): %s\n", scale, eop_last_error()); bad = 1; break; }
    unsigned pw = 0, ph = 0;
    uint8_t* px = NULL;
    if (!eop_submit(ctx, packet, bytes)) printf("submit refused: %s\n", eop_last_error()), bad = 1;
    else if (!eop_wait(ctx, 10000)) printf("wait: %s\n", eop_last_error()), bad = 1;
    else if (!eop_read_rgba8(ctx, NULL, 0, &pw, &ph)) printf("read: nothing (%s)\n", eop_last_error()), bad = 1;
    else if (!(px = malloc((size_t)pw * ph * 4)) || !eop_read_rgba8(ctx, px, (size_t)pw * ph * 4, &pw, &ph))
      printf("read failed: %s\n", eop_last_error()), bad = 1;
    else {
      printf("picture %ux%u (want %ux%u)\n", pw, ph, kW * scale, kH * scale);
      bad |= pw != kW * scale || ph != kH * scale;
      const int ok = check(&want, px, pw, scale, 0);
      printf("%s %ux: %d/%d sites exact%s\n", edited ? "edited" : "original", scale, ok, want.n, ok == want.n ? "" : " FAIL");
      bad |= ok != want.n;
      if (edited) {   /* the unedited expectations must not hold for this picture */
        Guest g0 = guest_new();
        Colours c0;
        build(&g0, 0, &c0);
        Sites base = {0};
        expect_list1(&g0, &c0, &base);
        host_edit(&g0);
        expect_list2(&g0, &base);
        const int same = check(&base, px, pw, scale, 1);
        printf("the edited picture against the original expectations: %d/%d%s\n", same, base.n,
               same < base.n ? " (differs, as it must)" : " FAIL: unchanged");
        bad |= same == base.n;
        free(base.s), guest_free(&g0);
      }
    }
    free(px);
    eop_close(ctx);
  }
  free(packet), free(want.s), guest_free(&g);
  return bad;
}

int main(int argc, char** argv) {
  int producer_only = 0;
  for (int i = 1; i < argc; ++i) {
    if (!strcmp(argv[i], "--producer-only")) producer_only = 1;
    else { fprintf(stderr, "usage: test_psp_producer_raw [--producer-only]\n"); return 2; }
  }
  const int bad = variant(0, producer_only) | variant(1, producer_only);
  printf("%s\n", bad ? "FAIL" : "PASS");
  return bad;
}
