/* SPDX-License-Identifier: GPL-3.0-only */
/* Independent outside-C11 test of PS2 GIF local transfers (HWREG 0x54, TRXDIR 2, unmapped TRXDIR 1 refusal),
 * overlapping writes at the same destination, and reordered field / packet submission on eop_open("ps2").
 *
 * Compiles strictly against public headers (<providence/eop.h>, <providence/ps2_producer.h>) with zero
 * private headers, zero disk writes, and zero game data.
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

static uint32_t abgr(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
  return (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16) | ((uint32_t)a << 24);
}

static EopPs2Display make_display(uint64_t field) {
  EopPs2Display d;
  memset(&d, 0, sizeof d);
  d.pmode = 0x0000000000000001ULL;
  d.dispfb1 = 0x0000000000001400ULL;
  d.display1 = 0x0016727F00000000ULL; /* 640x360 */
  d.field = field;
  return d;
}

static void append_clear(GifBuf* b) {
  gb_qw(b, gif_tag_lo(11u, 1u, 0u, 0u, 0u, 1u), 0x0EULL);
  gb_ad(b, 0x1Au, 1ULL);
  gb_ad(b, 0x46u, 1ULL);
  gb_ad(b, 0x40u, 0x01670000027F0000ULL);
  gb_ad(b, 0x4Cu, 0x00000000000A0000ULL);
  gb_ad(b, 0x47u, 0x0000000000030000ULL);
  gb_ad(b, 0x4Eu, 0x0000000101000080ULL);
  gb_ad(b, 0x18u, 0ULL);
  gb_ad(b, 0x00u, 6ULL);
  gb_ad(b, 0x01u, gs_rgbaq_u64(16u, 24u, 40u, 0x80u));
  gb_ad(b, 0x05u, gs_xyz_u64(0u, 0u, 0x00200000u));
  gb_ad(b, 0x05u, gs_xyz_u64(640u, 360u, 0x00200000u));
}

/* Upload w x h CT32 pixels via IMAGE (FLG=2) to (dbp, dbw, dx, dy). */
static void append_image_ct32(GifBuf* b, uint32_t dbp, uint32_t dbw,
                              unsigned dx, unsigned dy, unsigned w, unsigned h,
                              const uint32_t* pixels) {
  const unsigned nqw = (w * h) / 4u;
  gb_qw(b, gif_tag_lo(4u, 0u, 0u, 0u, 0u, 1u), 0x0EULL);
  gb_ad(b, 0x50u, ((uint64_t)dbp << 32) | ((uint64_t)dbw << 48));
  gb_ad(b, 0x51u, ((uint64_t)dx << 32) | ((uint64_t)dy << 48));
  gb_ad(b, 0x52u, (uint64_t)w | ((uint64_t)h << 32));
  gb_ad(b, 0x53u, 0ULL); /* TRXDIR = 0 host->local */
  gb_qw(b, gif_tag_lo(nqw, 1u, 0u, 0u, 2u, 0u), 0ULL);
  for (unsigned i = 0; i < w * h; i += 4u)
    gb_qw4(b, pixels[i], pixels[i + 1u], pixels[i + 2u], pixels[i + 3u]);
}

/* Upload w x h CT32 pixels via 64-bit HWREG (0x54) A+D writes (2 pixels per 64-bit write). */
static void append_hwreg_ct32(GifBuf* b, uint32_t dbp, uint32_t dbw,
                              unsigned dx, unsigned dy, unsigned w, unsigned h,
                              const uint32_t* pixels) {
  const unsigned n64 = (w * h) / 2u;
  gb_qw(b, gif_tag_lo(4u + n64, 1u, 0u, 0u, 0u, 1u), 0x0EULL);
  gb_ad(b, 0x50u, ((uint64_t)dbp << 32) | ((uint64_t)dbw << 48));
  gb_ad(b, 0x51u, ((uint64_t)dx << 32) | ((uint64_t)dy << 48));
  gb_ad(b, 0x52u, (uint64_t)w | ((uint64_t)h << 32));
  gb_ad(b, 0x53u, 0ULL); /* TRXDIR = 0 host->local */
  for (unsigned i = 0; i < w * h; i += 2u) {
    uint64_t pair = (uint64_t)pixels[i] | ((uint64_t)pixels[i + 1u] << 32);
    gb_ad(b, 0x54u, pair); /* HWREG */
  }
}

/* Issue TRXDIR=2 (local->local) copying w x h CT32 from (sbp,sbw,sx,sy) to (dbp,dbw,dx,dy). */
static void append_local_copy_ct32(GifBuf* b, uint32_t sbp, uint32_t sbw, unsigned sx, unsigned sy,
                                   uint32_t dbp, uint32_t dbw, unsigned dx, unsigned dy,
                                   unsigned w, unsigned h) {
  gb_qw(b, gif_tag_lo(4u, 1u, 0u, 0u, 0u, 1u), 0x0EULL);
  gb_ad(b, 0x50u, (uint64_t)sbp | ((uint64_t)sbw << 16) | ((uint64_t)dbp << 32) | ((uint64_t)dbw << 48));
  gb_ad(b, 0x51u, (uint64_t)sx | ((uint64_t)sy << 16) | ((uint64_t)dx << 32) | ((uint64_t)dy << 48));
  gb_ad(b, 0x52u, (uint64_t)w | ((uint64_t)h << 32));
  gb_ad(b, 0x53u, 2ULL); /* TRXDIR = 2 local->local */
}

/* Draw a 16x16 CT32 texture at tbp0 (tbw=1, DECAL, nearest) into [x0..x1) x [y0..y1). */
static void append_draw_16x16(GifBuf* b, uint32_t tbp0, unsigned x0, unsigned y0, unsigned x1, unsigned y1) {
  uint64_t tex0 = ((uint64_t)tbp0 & 0x3FFFu) | (1ULL << 14) | (4ULL << 26) | (4ULL << 30) | (1ULL << 34) | (1ULL << 35);
  gb_qw(b, gif_tag_lo(10u, 1u, 0u, 0u, 0u, 1u), 0x0EULL);
  gb_ad(b, 0x3Fu, 0ULL);
  gb_ad(b, 0x08u, 5ULL);
  gb_ad(b, 0x06u, tex0);
  gb_ad(b, 0x14u, 0ULL);
  gb_ad(b, 0x00u, 0x116ULL);
  gb_ad(b, 0x01u, gs_rgbaq_u64(0x80u, 0x80u, 0x80u, 0x80u));
  gb_ad(b, 0x03u, 0ULL);
  gb_ad(b, 0x05u, gs_xyz_u64(x0, y0, 0x00200000u));
  gb_ad(b, 0x03u, 0x0000000001000100ULL);
  gb_ad(b, 0x05u, gs_xyz_u64(x1, y1, 0x00200000u));
}

static int submit_read(EopContext* ctx, const void* pkt, size_t bytes,
                       uint8_t* out, size_t cap, unsigned* w, unsigned* h) {
  if (!eop_submit(ctx, pkt, bytes)) { fprintf(stderr, "  eop_submit: %s\n", eop_last_error()); return 0; }
  if (!eop_wait(ctx, 10000)) { fprintf(stderr, "  eop_wait: %s\n", eop_last_error()); return 0; }
  if (!eop_read_rgba8(ctx, out, cap, w, h)) { fprintf(stderr, "  eop_read_rgba8: %s\n", eop_last_error()); return 0; }
  return 1;
}

static int probe(const uint8_t* img, unsigned w, unsigned x, unsigned y,
                 unsigned er, unsigned eg, unsigned eb, const char* name) {
  const uint8_t* p = img + ((size_t)y * w + x) * 4u;
  int ok = (abs((int)p[0] - (int)er) <= 2 && abs((int)p[1] - (int)eg) <= 2 &&
            abs((int)p[2] - (int)eb) <= 2 && p[3] == 255u);
  if (!ok) {
    fprintf(stderr, "  [FAIL] %s (%u,%u): got=(%u,%u,%u,%u) exp=(%u,%u,%u,255)\n",
            name, x, y, p[0], p[1], p[2], p[3], er, eg, eb);
  }
  return ok;
}

/* Helper for CASE 4b */

int main(void) {
  int failures = 0;
  const size_t img_cap = 640u * 360u * 4u;
  uint8_t* img = (uint8_t*)malloc(img_cap);
  if (!img) return 2;

  /* ---- CASE 1 + 2 + 3: HWREG upload + TRXDIR 2 local copy + overlapping writes (IMAGE + HWREG + TRXDIR 2) ---- */
  {
    uint32_t hw_px[256], quad_px[256], red_px[256], blue_px[64], green_px[64];
    for (unsigned y = 0; y < 16u; ++y) {
      for (unsigned x = 0; x < 16u; ++x) {
        hw_px[y * 16u + x] = (x < 8u) ? abgr(240, 80, 30, 0x80) : abgr(30, 180, 240, 0x80);
        uint32_t q;
        if (y < 8u && x < 8u) q = abgr(40, 220, 80, 0x80);      /* TL green */
        else if (y < 8u)      q = abgr(240, 210, 40, 0x80);     /* TR yellow */
        else if (x < 8u)      q = abgr(40, 120, 240, 0x80);     /* BL blue */
        else                  q = abgr(220, 40, 200, 0x80);     /* BR magenta */
        quad_px[y * 16u + x] = q;
        red_px[y * 16u + x] = abgr(230, 30, 30, 0x80);
      }
    }
    for (unsigned i = 0; i < 64u; ++i) {
      blue_px[i] = abgr(30, 80, 235, 0x80);
      green_px[i] = abgr(40, 215, 70, 0x80);
    }

    GifBuf gif; gb_init(&gif);
    append_clear(&gif);

    /* (1) HWREG 0x54 upload 16x16 to DBP=0x2000 (orange left / sky-blue right) -> draw at [20..148) x [40..168) */
    append_hwreg_ct32(&gif, 0x2000u, 1u, 0u, 0u, 16u, 16u, hw_px);
    append_draw_16x16(&gif, 0x2000u, 20u, 40u, 148u, 168u);

    /* (2) Upload 4-quadrant source to SBP=0x2100, then TRXDIR=2 local->local into DBP=0x2200:
     *     Copy full 16x16 first, then overwrite top-left 8x8 of 0x2200 with BR magenta (sx=8,sy=8 -> dx=0,dy=0)!
     *     Draw DBP=0x2200 at [180..308) x [40..168). */
    append_image_ct32(&gif, 0x2100u, 1u, 0u, 0u, 16u, 16u, quad_px);
    append_local_copy_ct32(&gif, 0x2100u, 1u, 0u, 0u, 0x2200u, 1u, 0u, 0u, 16u, 16u);
    append_local_copy_ct32(&gif, 0x2100u, 1u, 8u, 8u, 0x2200u, 1u, 0u, 0u, 8u, 8u);
    append_draw_16x16(&gif, 0x2200u, 180u, 40u, 308u, 168u);

    /* (3) Overlap of THREE writes into DBP=0x2300:
     *     (a) IMAGE full 16x16 RED (230,30,30)
     *     (b) HWREG 8x8 BLUE (30,80,235) at (4,4)..(12,12)
     *     (c) Upload 8x8 GREEN to 0x2400, then TRXDIR=2 local->local 8x8 GREEN onto (0,0)..(8,8) of 0x2300!
     *     Expected layout of 0x2300 (16x16 -> drawn 128x128 at [340..468) x [40..168), 8 px per texel):
     *       texel (2,2)   -> (356, 56): GREEN (40,215,70)
     *       texel (6,6)   -> (388, 88): GREEN (40,215,70) (TRXDIR=2 overwrote HWREG BLUE in overlap [4..8)!)
     *       texel (10,10) -> (420,120): BLUE  (30, 80,235) (HWREG BLUE surviving outside TRXDIR=2!)
     *       texel (14,14) -> (452,152): RED   (230,30, 30) (base IMAGE RED surviving outside both!) */
    append_image_ct32(&gif, 0x2300u, 1u, 0u, 0u, 16u, 16u, red_px);
    append_hwreg_ct32(&gif, 0x2300u, 1u, 4u, 4u, 8u, 8u, blue_px);
    append_image_ct32(&gif, 0x2400u, 1u, 0u, 0u, 8u, 8u, green_px);
    append_local_copy_ct32(&gif, 0x2400u, 1u, 0u, 0u, 0x2300u, 1u, 0u, 0u, 8u, 8u);
    append_draw_16x16(&gif, 0x2300u, 340u, 40u, 468u, 168u);

    EopPs2Producer* prod = eop_ps2_producer_open();
    EopContext* ctx = eop_open("ps2", 1);
    EopPs2Display d1 = make_display(1u);
    size_t bytes = 0;
    unsigned w = 0, h = 0;
    int ok = (prod && ctx && eop_ps2_producer_begin(prod, &d1) && eop_ps2_producer_feed(prod, 2u, gif.data, gif.len));
    const void* pkt = ok ? eop_ps2_producer_finish(prod, &bytes) : NULL;
    if (!pkt) fprintf(stderr, "  finish error: %s\n", eop_ps2_producer_last_error(prod));
    ok &= (pkt != NULL && submit_read(ctx, pkt, bytes, img, img_cap, &w, &h));
    if (ok) {
      ok &= probe(img, w,  52u, 104u, 240u,  80u,  30u, "hwreg_left_orange");
      ok &= probe(img, w, 116u, 104u,  30u, 180u, 240u, "hwreg_right_sky");
      ok &= probe(img, w, 212u,  72u, 220u,  40u, 200u, "trxdir2_tl_overwritten_magenta");
      ok &= probe(img, w, 276u,  72u, 240u, 210u,  40u, "trxdir2_tr_yellow");
      ok &= probe(img, w, 212u, 136u,  40u, 120u, 240u, "trxdir2_bl_blue");
      ok &= probe(img, w, 276u, 136u, 220u,  40u, 200u, "trxdir2_br_magenta");
      ok &= probe(img, w, 356u,  56u,  40u, 215u,  70u, "overlap_tl_green");
      ok &= probe(img, w, 388u,  88u,  40u, 215u,  70u, "overlap_center_trxdir2_over_hwreg_green");
      ok &= probe(img, w, 420u, 120u,  30u,  80u, 235u, "overlap_mid_hwreg_blue");
      ok &= probe(img, w, 452u, 152u, 230u,  30u,  30u, "overlap_br_base_red");
    }
    printf("[CASE 1-3 HWREG + TRXDIR=2 + 3-way overlap (IMAGE/HWREG/TRXDIR=2)] -> %s\n", ok ? "PASS" : "FAIL");
    if (!ok) ++failures;

    /* Also verify TRXDIR=1 (local->host) and stray HWREG without active transfer refuse cleanly after a reset */
    {
      GifBuf bad1, bad2; gb_init(&bad1); gb_init(&bad2);
      gb_qw(&bad1, gif_tag_lo(4u, 1u, 0u, 0u, 0u, 1u), 0x0EULL);
      gb_ad(&bad1, 0x50u, 0x2000ULL);
      gb_ad(&bad1, 0x51u, 0ULL);
      gb_ad(&bad1, 0x52u, 16ULL | (16ULL << 32));
      gb_ad(&bad1, 0x53u, 1ULL); /* TRXDIR = 1 local->host */

      gb_qw(&bad2, gif_tag_lo(1u, 1u, 0u, 0u, 0u, 1u), 0x0EULL);
      gb_ad(&bad2, 0x54u, 0x1122334455667788ULL); /* stray HWREG with no active TRXDIR=0 */

      int r1 = eop_ps2_producer_reset(prod) && eop_ps2_producer_begin(prod, &d1) &&
               !eop_ps2_producer_feed(prod, 2u, bad1.data, bad1.len) &&
               eop_ps2_producer_last_error(prod)[0] != '\0';
      const char* e1 = eop_ps2_producer_last_error(prod);
      printf("[CASE 3b unmapped GS read refusal] ok=%d msg='%s'\n", r1, e1);
      int r2 = eop_ps2_producer_reset(prod) && eop_ps2_producer_begin(prod, &d1) &&
               !eop_ps2_producer_feed(prod, 2u, bad2.data, bad2.len) &&
               eop_ps2_producer_last_error(prod)[0] != '\0';
      const char* e2 = eop_ps2_producer_last_error(prod);
      printf("[CASE 3c stray HWREG refusal] ok=%d msg='%s'\n", r2, e2);
      if (!r1 || !r2) ++failures;
      gb_free(&bad1); gb_free(&bad2);
    }

    eop_close(ctx);
    eop_ps2_producer_close(prod);
    gb_free(&gif);
  }

  /* ---- CASE 4a: Non-monotonic EopPs2Display.field (10 -> 5 -> 12) with overwrite at same DBP ---- */
  {
    uint32_t cyan[256], mag[256];
    for (unsigned i = 0; i < 256u; ++i) { cyan[i] = abgr(30, 210, 235, 0x80); mag[i] = abgr(225, 45, 195, 0x80); }
    GifBuf g1, g2, g3; gb_init(&g1); gb_init(&g2); gb_init(&g3);
    append_clear(&g1); append_image_ct32(&g1, 0x2000u, 1u, 0u, 0u, 16u, 16u, cyan); append_draw_16x16(&g1, 0x2000u, 100u, 100u, 228u, 228u);
    append_clear(&g2); append_image_ct32(&g2, 0x2000u, 1u, 0u, 0u, 16u, 16u, mag);  append_draw_16x16(&g2, 0x2000u, 100u, 100u, 228u, 228u);
    append_clear(&g3); append_draw_16x16(&g3, 0x2000u, 100u, 100u, 228u, 228u);

    EopPs2Producer* prod = eop_ps2_producer_open();
    EopContext* ctx = eop_open("ps2", 1);
    EopPs2Display f10 = make_display(10u), f5 = make_display(5u), f12 = make_display(12u);
    size_t n1 = 0, n2 = 0, n3 = 0;
    unsigned w = 0, h = 0;
    int ok = 1;
    ok &= eop_ps2_producer_begin(prod, &f10) && eop_ps2_producer_feed(prod, 2u, g1.data, g1.len);
    const void* p1 = eop_ps2_producer_finish(prod, &n1);
    ok &= (p1 && submit_read(ctx, p1, n1, img, img_cap, &w, &h) && probe(img, w, 164u, 164u, 30u, 210u, 235u, "field10_cyan"));

    ok &= eop_ps2_producer_begin(prod, &f5) && eop_ps2_producer_feed(prod, 2u, g2.data, g2.len);
    const void* p2 = eop_ps2_producer_finish(prod, &n2);
    ok &= (p2 && submit_read(ctx, p2, n2, img, img_cap, &w, &h) && probe(img, w, 164u, 164u, 225u, 45u, 195u, "field5_magenta"));

    ok &= eop_ps2_producer_begin(prod, &f12) && eop_ps2_producer_feed(prod, 2u, g3.data, g3.len);
    const void* p3 = eop_ps2_producer_finish(prod, &n3);
    ok &= (p3 && submit_read(ctx, p3, n3, img, img_cap, &w, &h) && probe(img, w, 164u, 164u, 225u, 45u, 195u, "field12_reuse_magenta"));

    printf("[CASE 4a non-monotonic display.field (10->5->12)] -> %s\n", ok ? "PASS" : "FAIL");
    if (!ok) ++failures;
    eop_close(ctx); eop_ps2_producer_close(prod);
    gb_free(&g1); gb_free(&g2); gb_free(&g3);
  }

  /* ---- CASE 4b: Out-of-order submission of sealed NGSF packets to eop_open("ps2") (stale/freed upload probe!) ---- */
  {
    uint32_t cyan[256], mag[256];
    for (unsigned i = 0; i < 256u; ++i) { cyan[i] = abgr(30, 210, 235, 0x80); mag[i] = abgr(225, 45, 195, 0x80); }
    GifBuf g_up1, g_reuse, g_up2; gb_init(&g_up1); gb_init(&g_reuse); gb_init(&g_up2);
    append_clear(&g_up1);   append_image_ct32(&g_up1, 0x2000u, 1u, 0u, 0u, 16u, 16u, cyan); append_draw_16x16(&g_up1, 0x2000u, 100u, 100u, 228u, 228u);
    append_clear(&g_reuse); append_draw_16x16(&g_reuse, 0x2000u, 100u, 100u, 228u, 228u);
    append_clear(&g_up2);   append_image_ct32(&g_up2, 0x2000u, 1u, 0u, 0u, 16u, 16u, mag);  append_draw_16x16(&g_up2, 0x2000u, 100u, 100u, 228u, 228u);

    EopPs2Producer* prod = eop_ps2_producer_open();
    EopPs2Display d1 = make_display(1u), d2 = make_display(2u), d3 = make_display(3u), d4 = make_display(4u);
    size_t n1 = 0, n2 = 0, n3 = 0, n4 = 0;
    /* Record 4 packets in order: P1(upload U1 cyan), P2(reuse U1 cyan), P3(overwrite U2 magenta + FREE U1), P4(reuse U2 magenta) */
    eop_ps2_producer_begin(prod, &d1); eop_ps2_producer_feed(prod, 2u, g_up1.data, g_up1.len);
    const void* t1 = eop_ps2_producer_finish(prod, &n1);
    uint8_t* P1 = (uint8_t*)malloc(n1); memcpy(P1, t1, n1);

    eop_ps2_producer_begin(prod, &d2); eop_ps2_producer_feed(prod, 2u, g_reuse.data, g_reuse.len);
    const void* t2 = eop_ps2_producer_finish(prod, &n2);
    uint8_t* P2 = (uint8_t*)malloc(n2); memcpy(P2, t2, n2);

    eop_ps2_producer_begin(prod, &d3); eop_ps2_producer_feed(prod, 2u, g_up2.data, g_up2.len);
    const void* t3 = eop_ps2_producer_finish(prod, &n3);
    uint8_t* P3 = (uint8_t*)malloc(n3); memcpy(P3, t3, n3);

    eop_ps2_producer_begin(prod, &d4); eop_ps2_producer_feed(prod, 2u, g_reuse.data, g_reuse.len);
    const void* t4 = eop_ps2_producer_finish(prod, &n4);
    uint8_t* P4 = (uint8_t*)malloc(n4); memcpy(P4, t4, n4);

    /* Now submit OUT OF ORDER to one EopContext*:
     *   1. P1 (cyan) accepted -> (30,210,235)
     *   2. P3 (magenta, frees U1) accepted -> (225,45,195)
     *   3. P2 (references freed U1) MUST be refused (eop_submit == 0, non-empty eop_last_error),
     *      and P3's magenta picture MUST remain intact on eop_read_rgba8!
     *   4. Subsequent valid P4 (references still-live U2) MUST succeed -> (225,45,195).
     *   5. P4 on a fresh ctx2 (missing U2) MUST be refused (eop_submit == 0, non-empty eop_last_error). */
    EopContext* ctx = eop_open("ps2", 1);
    EopContext* ctx2 = eop_open("ps2", 1);
    unsigned w = 0, h = 0;
    int ok = (ctx != NULL && ctx2 != NULL);
    ok &= submit_read(ctx, P1, n1, img, img_cap, &w, &h) && probe(img, w, 164u, 164u, 30u, 210u, 235u, "4b_p1_cyan");
    ok &= submit_read(ctx, P3, n3, img, img_cap, &w, &h) && probe(img, w, 164u, 164u, 225u, 45u, 195u, "4b_p3_magenta");

    /* P2 after P3 freed U1 -> must refuse with reason & preserve P3's picture */
    int s2_refused = (eop_submit(ctx, P2, n2) == 0 && eop_last_error()[0] != '\0');
    const char* err2 = eop_last_error();
    ok &= s2_refused;
    ok &= (eop_read_rgba8(ctx, img, img_cap, &w, &h) == 1 && probe(img, w, 164u, 164u, 225u, 45u, 195u, "4b_p3_kept_after_refusal"));
    /* Recovery: valid P4 (uses live U2) succeeds */
    ok &= submit_read(ctx, P4, n4, img, img_cap, &w, &h) && probe(img, w, 164u, 164u, 225u, 45u, 195u, "4b_p4_recovery_magenta");

    /* Fresh ctx2: P4 referencing missing U2 -> must refuse with reason */
    int s4_refused = (eop_submit(ctx2, P4, n4) == 0 && eop_last_error()[0] != '\0');
    const char* err4 = eop_last_error();
    ok &= s4_refused;

    printf("[CASE 4b stale/missing upload rejection + picture preservation + recovery] -> %s\n", ok ? "PASS" : "FAIL");
    if (!ok) {
      fprintf(stderr, "  s2_refused=%d ('%s') s4_refused=%d ('%s')\n", s2_refused, err2, s4_refused, err4);
      ++failures;
    }

    free(P1); free(P2); free(P3); free(P4);
    eop_close(ctx); eop_close(ctx2); eop_ps2_producer_close(prod);
    gb_free(&g_up1); gb_free(&g_reuse); gb_free(&g_up2);
  }

  free(img);
  printf("\nPS2 transfer/reorder test summary: %d failure(s)\n", failures);
  return failures ? 1 : 0;
}
