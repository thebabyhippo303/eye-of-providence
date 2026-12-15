/* SPDX-License-Identifier: GPL-3.0-only */
/* Independent raw PS2 GIF stream test suite for eop_ps2_producer_* + eop_open("ps2", scale).
 *
 * Compiles strictly against public headers (<providence/eop.h>, <providence/ps2_producer.h>) with zero
 * private headers, zero disk writes, and zero game data.
 *
 * Covers:
 *   1. PACKED (FLG=0, PRE=1, direct RGBAQ/XYZ2 REGS=0x51) + PACKED A+D + prime-sized mid-quadword chunking
 *   2. REGLIST (FLG=1) with odd total register counts (3 writes + 8B sentinel pad, then 1 write + 8B pad)
 *   3. ADC (drawing kick disable) via both PACKED XYZ2 bit 111 and A+D XYZ3 (0x0D) in a TRIANGLE_STRIP
 *   4. Multi-frame IMAGE upload on PATH 3 (Frame 1 upload -> Frame 2 reuse without upload -> Frame 3 overwrite at same DBP)
 *   5. Negative controls: invalid paths (0, 4), incomplete quadword, incomplete PACKED tag, incomplete IMAGE upload,
 *      call-order/NULL checks, post-reset recovery, and two simultaneous interleaved producers.
 */
#include <providence/eop.h>
#include <providence/ps2_producer.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  uint8_t* data;
  size_t len;
  size_t cap;
} GifBuf;

static void gb_init(GifBuf* b) { b->data = NULL; b->len = 0; b->cap = 0; }
static void gb_free(GifBuf* b) { free(b->data); b->data = NULL; b->len = 0; b->cap = 0; }

static void gb_reserve(GifBuf* b, size_t extra) {
  if (b->len + extra <= b->cap) return;
  size_t ncap = b->cap ? b->cap * 2u : 512u;
  while (ncap < b->len + extra) ncap *= 2u;
  uint8_t* p = (uint8_t*)realloc(b->data, ncap);
  if (!p) { fprintf(stderr, "out of memory\n"); exit(2); }
  b->data = p;
  b->cap = ncap;
}

static void gb_u64(GifBuf* b, uint64_t v) {
  gb_reserve(b, 8u);
  for (unsigned i = 0; i < 8u; ++i) b->data[b->len++] = (uint8_t)((v >> (8u * i)) & 0xFFu);
}

static void gb_qw(GifBuf* b, uint64_t lo, uint64_t hi) { gb_u64(b, lo); gb_u64(b, hi); }

static void gb_qw4(GifBuf* b, uint32_t w0, uint32_t w1, uint32_t w2, uint32_t w3) {
  gb_qw(b, (uint64_t)w0 | ((uint64_t)w1 << 32), (uint64_t)w2 | ((uint64_t)w3 << 32));
}

static uint64_t gif_tag_lo(unsigned nloop, unsigned eop, unsigned pre, unsigned prim, unsigned flg, unsigned nreg) {
  return ((uint64_t)(nloop & 0x7FFFu)) |
         ((uint64_t)(eop & 1u) << 15) |
         ((uint64_t)(pre & 1u) << 46) |
         ((uint64_t)(prim & 0x7FFu) << 47) |
         ((uint64_t)(flg & 3u) << 58) |
         ((uint64_t)(nreg & 0xFu) << 60);
}

static void gb_ad(GifBuf* b, uint8_t reg, uint64_t val) { gb_qw(b, val, (uint64_t)reg); }

static uint64_t gs_rgbaq_u64(uint8_t r, uint8_t g, uint8_t bl, uint8_t a) {
  return (uint64_t)r | ((uint64_t)g << 8) | ((uint64_t)bl << 16) | ((uint64_t)a << 24) | (0x3F800000ULL << 32);
}

static uint64_t gs_xyz_u64(unsigned x_px, unsigned y_px, uint32_t z) {
  return ((uint64_t)(x_px << 4) & 0xFFFFu) | (((uint64_t)(y_px << 4) & 0xFFFFu) << 16) | ((uint64_t)z << 32);
}

static EopPs2Display make_display_640x360(uint64_t field) {
  EopPs2Display d;
  memset(&d, 0, sizeof d);
  d.pmode = 0x0000000000000001ULL;     /* EN1 = 1 */
  d.smode2 = 0x0000000000000000ULL;    /* progressive */
  d.dispfb1 = 0x0000000000001400ULL;   /* FBP=0, FBW=10 (640 px), PSM=CT32 */
  d.display1 = 0x0016727F00000000ULL;  /* MAGH=0, DW=639, DH=359 -> 640x360 */
  d.field = field;
  return d;
}

/* Emit standard 640x360 CT32 context-1 setup + full-screen clear sprite (bg RGB 16,24,40). */
static void append_setup_and_clear(GifBuf* b) {
  gb_qw(b, gif_tag_lo(11u, 1u, 0u, 0u, 0u, 1u), 0x0EULL);
  gb_ad(b, 0x1Au, 1ULL);                                         /* PRMODECONT = 1 (use PRIM) */
  gb_ad(b, 0x46u, 1ULL);                                         /* TEST_1: no tests blocking */
  gb_ad(b, 0x40u, 0x01670000027F0000ULL);                        /* SCISSOR_1: (0,0)-(639,359) */
  gb_ad(b, 0x4Cu, 0x00000000000A0000ULL);                        /* FRAME_1: FBP=0, FBW=10, PSM=CT32 */
  gb_ad(b, 0x47u, 0x0000000000030000ULL);                        /* TEST_1: ZTE=1, ZTST=ALWAYS */
  gb_ad(b, 0x4Eu, 0x0000000101000080ULL);                        /* ZBUF_1: ZBP=0x80, PSM=Z24, ZMSK=1 */
  gb_ad(b, 0x18u, 0ULL);                                         /* XYOFFSET_1: (0,0) */
  gb_ad(b, 0x00u, 6ULL);                                         /* PRIM: SPRITE */
  gb_ad(b, 0x01u, gs_rgbaq_u64(16u, 24u, 40u, 0x80u));           /* RGBAQ: dark slate bg */
  gb_ad(b, 0x05u, gs_xyz_u64(0u, 0u, 0x00200000u));              /* XYZ2 (0,0) */
  gb_ad(b, 0x05u, gs_xyz_u64(640u, 360u, 0x00200000u));          /* XYZ2 (640,360) */
}

/* Append PACKED (FLG=0, PRE=1, PRIM=TRIANGLE, NREG=2, REGS=0x51 [RGBAQ, XYZ2]) orange triangle. */
static void append_packed_orange_tri(GifBuf* b) {
  gb_qw(b, gif_tag_lo(3u, 1u, 1u, 3u, 0u, 2u), 0x51ULL);
  const unsigned pts[3][2] = {{60u, 60u}, {220u, 60u}, {140u, 220u}};
  for (unsigned i = 0; i < 3u; ++i) {
    gb_qw4(b, 230u, 120u, 30u, 0x80u); /* PACKED RGBAQ */
    gb_qw4(b, pts[i][0] << 4, pts[i][1] << 4, 0x00200000u, 0u); /* PACKED XYZ2, ADC=0 */
  }
}

/* Append REGLIST (FLG=1) with ODD register counts (3 writes + 8B sentinel pad, then 1 write + 8B pad).
 * Draws a green sprite (40,210,120) at [280..400) x [60..200). */
static void append_odd_reglist_green_sprite(GifBuf* b) {
  /* Tag 1: FLG=1 (REGLIST), NLOOP=1, NREG=3, REGS = [0:PRIM, 1:RGBAQ, 5:XYZ2] = 0x510 */
  gb_qw(b, gif_tag_lo(1u, 0u, 0u, 0u, 1u, 3u), 0x510ULL);
  gb_u64(b, 6ULL);                                   /* reg 0: PRIM = SPRITE */
  gb_u64(b, gs_rgbaq_u64(40u, 210u, 120u, 0x80u));   /* reg 1: RGBAQ */
  gb_u64(b, gs_xyz_u64(280u, 60u, 0x00200000u));     /* reg 5: XYZ2 top-left */
  gb_u64(b, 0xDEADBEEFCAFEBABEULL);                  /* trailing 8-byte pad MUST be skipped! */

  /* Tag 2: FLG=1 (REGLIST), NLOOP=1, NREG=1, REGS = [5:XYZ2] = 0x5 */
  gb_qw(b, gif_tag_lo(1u, 1u, 0u, 0u, 1u, 1u), 0x5ULL);
  gb_u64(b, gs_xyz_u64(400u, 200u, 0x00200000u));    /* reg 5: XYZ2 bottom-right */
  gb_u64(b, 0xFEEDFACE12345678ULL);                  /* trailing 8-byte pad MUST be skipped! */
}

/* Append TRIANGLE_STRIP with ADC=1 in PACKED (V3, bit 111) and A+D XYZ3=0x0D (V4).
 * Two yellow triangles (240,220,40) at x=[60..140] and x=[260..340], y=[260..330]; gap [150..250] stays bg! */
static void append_adc_strip(GifBuf* b) {
  /* PACKED FLG=0, PRE=1, PRIM=4 (TRISTRIP), NREG=2, REGS=0x51, NLOOP=4: V0, V1, V2 (draw tri 1), V3 (ADC=1!) */
  gb_qw(b, gif_tag_lo(4u, 0u, 1u, 4u, 0u, 2u), 0x51ULL);
  const unsigned pts[4][3] = {
      {60u, 260u, 0u},
      {140u, 260u, 0u},
      {100u, 330u, 0u},
      {260u, 260u, 1u}, /* ADC=1 -> push without drawing bridge [V1,V2,V3]! */
  };
  for (unsigned i = 0; i < 4u; ++i) {
    gb_qw4(b, 240u, 220u, 40u, 0x80u);
    gb_qw4(b, pts[i][0] << 4, pts[i][1] << 4, 0x00200000u, pts[i][2] ? (1u << 15) : 0u);
  }
  /* A+D: V4 via XYZ3 (0x0D, ADC=1 no bridge [V2,V3,V4]!), then V5 via XYZ2 (0x05, draws tri 2 [V3,V4,V5]!) */
  gb_qw(b, gif_tag_lo(2u, 1u, 0u, 0u, 0u, 1u), 0x0EULL);
  gb_ad(b, 0x0Du, gs_xyz_u64(340u, 260u, 0x00200000u)); /* XYZ3 (no kick) */
  gb_ad(b, 0x05u, gs_xyz_u64(300u, 330u, 0x00200000u)); /* XYZ2 (kick tri 2) */
}

/* Append 16x16 CT32 host->local IMAGE upload to DBP=0x2000, DBW=1. */
static void append_upload_16x16_ct32(GifBuf* b, uint32_t top_abgr, uint32_t bot_abgr) {
  gb_qw(b, gif_tag_lo(4u, 1u, 0u, 0u, 0u, 1u), 0x0EULL);
  gb_ad(b, 0x50u, (0x2000ULL << 32) | (1ULL << 48));  /* BITBLTBUF: DBP=0x2000, DBW=1, DPSM=CT32 */
  gb_ad(b, 0x51u, 0ULL);                              /* TRXPOS: (0,0) */
  gb_ad(b, 0x52u, 16ULL | (16ULL << 32));             /* TRXREG: 16x16 */
  gb_ad(b, 0x53u, 0ULL);                              /* TRXDIR: host -> local */
  /* IMAGE tag: FLG=2, NLOOP=64 qwords (64 * 16 = 1024 bytes = 16x16x4) */
  gb_qw(b, gif_tag_lo(64u, 1u, 0u, 0u, 2u, 0u), 0ULL);
  for (unsigned y = 0; y < 16u; ++y) {
    uint32_t px = (y < 8u) ? top_abgr : bot_abgr;
    for (unsigned q = 0; q < 4u; ++q) gb_qw4(b, px, px, px, px);
  }
}

/* Append textured sprite sampling TBP0=0x2000 (16x16 CT32 DECAL) at [x0..x1) x [y0..y1). */
static void append_draw_tex_sprite(GifBuf* b, unsigned x0, unsigned y0, unsigned x1, unsigned y1) {
  gb_qw(b, gif_tag_lo(10u, 1u, 0u, 0u, 0u, 1u), 0x0EULL);
  gb_ad(b, 0x3Fu, 0ULL);                               /* TEXFLUSH */
  gb_ad(b, 0x08u, 5ULL);                               /* CLAMP_1: CLAMP S/T */
  gb_ad(b, 0x06u, 0x0000000D10006000ULL);              /* TEX0_1: TBP0=0x2000, TBW=1, CT32, 16x16, TCC=1, TFX=DECAL */
  gb_ad(b, 0x14u, 0ULL);                               /* TEX1_1: nearest */
  gb_ad(b, 0x00u, 0x116ULL);                           /* PRIM: SPRITE(6) | TME(0x10) | FST(0x100) */
  gb_ad(b, 0x01u, gs_rgbaq_u64(0x80u, 0x80u, 0x80u, 0x80u));
  gb_ad(b, 0x03u, 0ULL);                               /* UV (0,0) */
  gb_ad(b, 0x05u, gs_xyz_u64(x0, y0, 0x00200000u));
  gb_ad(b, 0x03u, 0x0000000001000100ULL);              /* UV (16.0, 16.0) in 10.4 */
  gb_ad(b, 0x05u, gs_xyz_u64(x1, y1, 0x00200000u));
}

static int feed_chunked(EopPs2Producer* p, unsigned path, const GifBuf* b) {
  static const size_t kChunks[] = {7u, 13u, 1u, 19u, 3u, 29u, 5u};
  size_t pos = 0;
  unsigned ci = 0;
  while (pos < b->len) {
    size_t step = kChunks[ci++ % (sizeof kChunks / sizeof kChunks[0])];
    if (step > b->len - pos) step = b->len - pos;
    if (!eop_ps2_producer_feed(p, path, b->data + pos, step)) return 0;
    pos += step;
  }
  return 1;
}

static int check_px(const uint8_t* rgba, unsigned w, unsigned scale,
                    unsigned x, unsigned y, unsigned er, unsigned eg, unsigned eb,
                    const char* label) {
  const unsigned px = x * scale + scale / 2u;
  const unsigned py = y * scale + scale / 2u;
  const uint8_t* c = rgba + ((size_t)py * w + px) * 4u;
  int dr = abs((int)c[0] - (int)er);
  int dg = abs((int)c[1] - (int)eg);
  int db = abs((int)c[2] - (int)eb);
  if (dr > 2 || dg > 2 || db > 2 || c[3] != 255u) {
    fprintf(stderr, "  [FAIL] %s @%ux (%u,%u): got=(%u,%u,%u,%u) exp=(%u,%u,%u,255)\n",
            label, scale, px, py, c[0], c[1], c[2], c[3], er, eg, eb);
    return 0;
  }
  return 1;
}

static int submit_and_read(EopContext* ctx, const void* pkt, size_t bytes,
                           uint8_t* out, size_t cap, unsigned* w, unsigned* h) {
  if (!eop_submit(ctx, pkt, bytes)) {
    fprintf(stderr, "  eop_submit failed: %s\n", eop_last_error());
    return 0;
  }
  if (!eop_wait(ctx, 10000)) {
    fprintf(stderr, "  eop_wait failed: %s\n", eop_last_error());
    return 0;
  }
  if (!eop_read_rgba8(ctx, out, cap, w, h)) {
    fprintf(stderr, "  eop_read_rgba8 failed: %s\n", eop_last_error());
    return 0;
  }
  return 1;
}

int main(int argc, char** argv) {
  int producer_only = 0;
  for (int i = 1; i < argc; ++i) {
    if (strcmp(argv[i], "--producer-only") == 0) producer_only = 1;
    else { fprintf(stderr, "Usage: %s [--producer-only]\n", argv[0]); return 2; }
  }

  int failures = 0;

  /* ---- Build Frame 1 (PACKED + odd REGLIST + ADC strip + PATH3 IMAGE upload) ---- */
  GifBuf f1_p2, f1_p3, f2_p2, f3_p3, f3_p2;
  gb_init(&f1_p2); gb_init(&f1_p3); gb_init(&f2_p2); gb_init(&f3_p3); gb_init(&f3_p2);

  /* PATH 3: upload 16x16 CT32 cyan (30,210,235) top / magenta (225,45,195) bottom */
  append_upload_16x16_ct32(&f1_p3, 0x80EBD21Eu, 0x80C32DE1u);
  /* PATH 2: setup + clear + PACKED orange tri + odd REGLIST green sprite + ADC yellow strip + textured sprite */
  append_setup_and_clear(&f1_p2);
  append_packed_orange_tri(&f1_p2);
  append_odd_reglist_green_sprite(&f1_p2);
  append_adc_strip(&f1_p2);
  append_draw_tex_sprite(&f1_p2, 440u, 60u, 568u, 188u);

  /* Frame 2 (ZERO upload! Reuse Frame 1's upload at DBP=0x2000 at new screen position [440..568)x[200..328)) */
  append_setup_and_clear(&f2_p2);
  append_draw_tex_sprite(&f2_p2, 440u, 200u, 568u, 328u);

  /* Frame 3 (Replacement upload at SAME DBP=0x2000: solid lime (80,240,60), drawn at [440..568)x[200..328)) */
  append_upload_16x16_ct32(&f3_p3, 0x803CF050u, 0x803CF050u);
  append_setup_and_clear(&f3_p2);
  append_draw_tex_sprite(&f3_p2, 440u, 200u, 568u, 328u);

  /* ---- CASE 1: Whole-buffer vs prime mid-quadword chunked byte-identity ---- */
  {
    EopPs2Producer* pa = eop_ps2_producer_open();
    EopPs2Producer* pb = eop_ps2_producer_open();
    EopPs2Display d1 = make_display_640x360(1u);
    size_t ba = 0, bb = 0;
    int ok = (pa != NULL && pb != NULL);
    ok &= eop_ps2_producer_begin(pa, &d1) &&
          eop_ps2_producer_feed(pa, 3u, f1_p3.data, f1_p3.len) &&
          eop_ps2_producer_feed(pa, 2u, f1_p2.data, f1_p2.len);
    ok &= eop_ps2_producer_begin(pb, &d1) &&
          feed_chunked(pb, 3u, &f1_p3) &&
          feed_chunked(pb, 2u, &f1_p2);
    const void* pkta = ok ? eop_ps2_producer_finish(pa, &ba) : NULL;
    const void* pktb = ok ? eop_ps2_producer_finish(pb, &bb) : NULL;
    ok &= (pkta != NULL && pktb != NULL && ba == bb && ba > 64u && memcmp(pkta, pktb, ba) == 0);
    printf("[CASE 1 whole vs mid-qword chunked NGSF byte-identity] bytes=%zu -> %s\n", ba, ok ? "PASS" : "FAIL");
    if (!ok) {
      fprintf(stderr, "  errA='%s' errB='%s'\n", eop_ps2_producer_last_error(pa), eop_ps2_producer_last_error(pb));
      ++failures;
    }
    eop_ps2_producer_close(pa);
    eop_ps2_producer_close(pb);
  }

  /* ---- CASE 2: Negative controls (invalid path, incomplete qword/PACKED/IMAGE, order, reset recovery) ---- */
  {
    EopPs2Producer* p = eop_ps2_producer_open();
    EopPs2Display d1 = make_display_640x360(1u);
    size_t nb = 999u;
    int ok = (p != NULL);

    /* Invalid paths 0 and 4 */
    ok &= eop_ps2_producer_begin(p, &d1);
    ok &= (eop_ps2_producer_feed(p, 0u, f1_p2.data, 16u) == 0 && eop_ps2_producer_last_error(p)[0] != '\0');
    ok &= (eop_ps2_producer_feed(p, 4u, f1_p2.data, 16u) == 0 && eop_ps2_producer_last_error(p)[0] != '\0');

    /* Trailing partial quadword (9 bytes on PATH 1) -> finish must fail cleanly */
    ok &= eop_ps2_producer_reset(p) && eop_ps2_producer_begin(p, &d1);
    ok &= eop_ps2_producer_feed(p, 1u, f1_p2.data, 9u);
    nb = 999u;
    ok &= (eop_ps2_producer_finish(p, &nb) == NULL && nb == 0u && eop_ps2_producer_last_error(p)[0] != '\0');

    /* Incomplete PACKED tag (NLOOP=3, NREG=2 -> expects 6 qwords, feed only tag + 2 qwords) */
    GifBuf partial_packed; gb_init(&partial_packed);
    gb_qw(&partial_packed, gif_tag_lo(3u, 1u, 1u, 3u, 0u, 2u), 0x51ULL);
    gb_qw4(&partial_packed, 255u, 0u, 0u, 0x80u);
    gb_qw4(&partial_packed, 100u << 4, 100u << 4, 0x00200000u, 0u);
    ok &= eop_ps2_producer_reset(p) && eop_ps2_producer_begin(p, &d1);
    ok &= eop_ps2_producer_feed(p, 2u, partial_packed.data, partial_packed.len);
    nb = 999u;
    ok &= (eop_ps2_producer_finish(p, &nb) == NULL && nb == 0u && eop_ps2_producer_last_error(p)[0] != '\0');
    gb_free(&partial_packed);

    /* Incomplete IMAGE upload (TRXREG 16x16 -> IMAGE NLOOP=64 qwords, feed only 32 qwords!) */
    ok &= eop_ps2_producer_reset(p) && eop_ps2_producer_begin(p, &d1);
    ok &= eop_ps2_producer_feed(p, 3u, f1_p3.data, 16u * 6u + 16u * 32u);
    nb = 999u;
    ok &= (eop_ps2_producer_finish(p, &nb) == NULL && nb == 0u && eop_ps2_producer_last_error(p)[0] != '\0');

    /* NULL / missing-begin checks */
    ok &= (eop_ps2_producer_begin(p, NULL) == 0 && eop_ps2_producer_last_error(p)[0] != '\0');
    ok &= eop_ps2_producer_reset(p);
    nb = 999u;
    ok &= (eop_ps2_producer_finish(p, &nb) == NULL && nb == 0u && eop_ps2_producer_last_error(p)[0] != '\0');

    /* Recovery after reset: a fresh valid frame must succeed! */
    ok &= eop_ps2_producer_reset(p) && eop_ps2_producer_begin(p, &d1);
    ok &= eop_ps2_producer_feed(p, 2u, f1_p2.data, f1_p2.len);
    const void* recovered = eop_ps2_producer_finish(p, &nb);
    ok &= (recovered != NULL && nb > 64u);

    printf("[CASE 2 negative controls: invalid path / incomplete qword,PACKED,IMAGE / recovery] -> %s\n",
           ok ? "PASS" : "FAIL");
    if (!ok) ++failures;
    eop_ps2_producer_close(p);
  }

  /* ---- CASE 3: Live GPU verification across scales 1x & 2x (Frames 1, 2, 3 on one context + simultaneous context) ---- */
  if (!producer_only) {
    const unsigned scales[2] = {1u, 2u};
    const size_t img_cap = 1280u * 720u * 4u;
    uint8_t* img = (uint8_t*)malloc(img_cap);
    if (!img) return 2;

    for (unsigned si = 0; si < 2u; ++si) {
      const unsigned sc = scales[si];
      EopPs2Producer* prod = eop_ps2_producer_open();
      EopPs2Producer* side = eop_ps2_producer_open();
      EopContext* ctx = eop_open("ps2", sc);
      int ok = (prod != NULL && side != NULL && ctx != NULL);
      unsigned w = 0, h = 0;

      /* Interleave a second producer mid-sequence to verify zero global cross-talk */
      EopPs2Display ds = make_display_640x360(1u);
      ok &= eop_ps2_producer_begin(side, &ds) && eop_ps2_producer_feed(side, 2u, f2_p2.data, f2_p2.len);

      /* Frame 1: PACKED tri + odd REGLIST green sprite + ADC yellow strip (gap clean!) + PATH3 cyan/magenta upload */
      EopPs2Display d1 = make_display_640x360(1u);
      size_t n1 = 0;
      ok &= eop_ps2_producer_begin(prod, &d1) &&
            feed_chunked(prod, 3u, &f1_p3) &&
            feed_chunked(prod, 2u, &f1_p2);
      const void* pkt1 = ok ? eop_ps2_producer_finish(prod, &n1) : NULL;
      ok &= (pkt1 != NULL && submit_and_read(ctx, pkt1, n1, img, img_cap, &w, &h));
      ok &= (w == 640u * sc && h == 360u * sc);
      if (ok) {
        ok &= check_px(img, w, sc, 10u, 10u, 16u, 24u, 40u, "f1_bg");
        ok &= check_px(img, w, sc, 140u, 120u, 230u, 120u, 30u, "f1_packed_orange_tri");
        ok &= check_px(img, w, sc, 340u, 130u, 40u, 210u, 120u, "f1_odd_reglist_green_sprite");
        ok &= check_px(img, w, sc, 100u, 290u, 240u, 220u, 40u, "f1_adc_tri1_yellow");
        ok &= check_px(img, w, sc, 300u, 290u, 240u, 220u, 40u, "f1_adc_tri2_yellow");
        ok &= check_px(img, w, sc, 180u, 290u, 16u, 24u, 40u, "f1_adc_gap_clean_1");
        ok &= check_px(img, w, sc, 210u, 280u, 16u, 24u, 40u, "f1_adc_gap_clean_2");
        ok &= check_px(img, w, sc, 500u, 90u, 30u, 210u, 235u, "f1_tex_top_cyan");
        ok &= check_px(img, w, sc, 500u, 155u, 225u, 45u, 195u, "f1_tex_bot_magenta");
      }

      /* Finish the interleaved side producer and confirm it does not disturb prod */
      size_t ns = 0;
      ok &= (eop_ps2_producer_finish(side, &ns) != NULL && ns > 64u);

      /* Frame 2: Reuse Frame 1's upload WITHOUT re-uploading at new position [440..568)x[200..328) */
      EopPs2Display d2 = make_display_640x360(2u);
      size_t n2 = 0;
      ok &= eop_ps2_producer_begin(prod, &d2) && eop_ps2_producer_feed(prod, 2u, f2_p2.data, f2_p2.len);
      const void* pkt2 = ok ? eop_ps2_producer_finish(prod, &n2) : NULL;
      ok &= (pkt2 != NULL && submit_and_read(ctx, pkt2, n2, img, img_cap, &w, &h));
      if (ok) {
        ok &= check_px(img, w, sc, 500u, 90u, 16u, 24u, 40u, "f2_old_pos_cleared");
        ok &= check_px(img, w, sc, 500u, 230u, 30u, 210u, 235u, "f2_reused_tex_top_cyan");
        ok &= check_px(img, w, sc, 500u, 295u, 225u, 45u, 195u, "f2_reused_tex_bot_magenta");
      }

      /* Frame 3: Replace upload at SAME DBP=0x2000 with solid lime (80,240,60) */
      EopPs2Display d3 = make_display_640x360(3u);
      size_t n3 = 0;
      ok &= eop_ps2_producer_begin(prod, &d3) &&
            eop_ps2_producer_feed(prod, 3u, f3_p3.data, f3_p3.len) &&
            eop_ps2_producer_feed(prod, 2u, f3_p2.data, f3_p2.len);
      const void* pkt3 = ok ? eop_ps2_producer_finish(prod, &n3) : NULL;
      ok &= (pkt3 != NULL && submit_and_read(ctx, pkt3, n3, img, img_cap, &w, &h));
      if (ok) {
        ok &= check_px(img, w, sc, 500u, 230u, 80u, 240u, 60u, "f3_replaced_tex_top_lime");
        ok &= check_px(img, w, sc, 500u, 295u, 80u, 240u, 60u, "f3_replaced_tex_bot_lime");
      }

      printf("[CASE 3 GPU @%ux: PACKED + odd REGLIST + ADC + 3-frame upload/reuse/replace] -> %s\n",
             sc, ok ? "PASS" : "FAIL");
      if (!ok) ++failures;
      eop_close(ctx);
      eop_ps2_producer_close(prod);
      eop_ps2_producer_close(side);
    }
    free(img);
  }

  gb_free(&f1_p2); gb_free(&f1_p3); gb_free(&f2_p2); gb_free(&f3_p3); gb_free(&f3_p2);
  printf("\nPS2 raw GIF test summary: %d failure(s)\n", failures);
  return failures ? 1 : 0;
}
