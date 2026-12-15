/* SPDX-License-Identifier: GPL-3.0-only */
/* Independent outside-C11 test suite for eop_ps2_producer_attach() and eop_ps2_producer_readback().
 *
 * Compiles strictly against public headers (<providence/eop.h>, <providence/ps2_producer.h>) with zero
 * private headers, zero disk writes, and zero game data.
 *
 * Covers:
 *   1. Upload-backed TRXDIR=1 readback WITHOUT a renderer (IMAGE + overlapping HWREG, NULL query, untouched short buffer, exact bytes)
 *   2. Attach contract: non-PS2 context refused, attach after begin() refused, NULL handle refused
 *   3. Attached PS2 context render-target TRXDIR=1 readback (@1x & @2x, NULL query, untouched short buffer, exact pixels)
 *   4. Attached PS2 context render-target TRXDIR=2 local->local copy -> sampled as texture in the same frame
 *   5. eop_ps2_producer_reset() preserves the attached renderer binding
 *   6. Closing the attached EopContext refuses subsequent render-target TRXDIR=1 and TRXDIR=2 cleanly (no UAF/crash)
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

static void append_setup_clear_and_rect(GifBuf* b,
                                        uint8_t br, uint8_t bg, uint8_t bb,
                                        unsigned rx0, unsigned ry0, unsigned rx1, unsigned ry1,
                                        uint8_t rr, uint8_t rg, uint8_t rb) {
  gb_qw(b, gif_tag_lo(15u, 1u, 0u, 0u, 0u, 1u), 0x0EULL);
  gb_ad(b, 0x1Au, 1ULL);
  gb_ad(b, 0x46u, 1ULL);
  gb_ad(b, 0x40u, 0x01670000027F0000ULL);
  gb_ad(b, 0x4Cu, 0x00000000000A0000ULL); /* FRAME_1: FBP=0, FBW=10, CT32 */
  gb_ad(b, 0x47u, 0x0000000000030000ULL);
  gb_ad(b, 0x4Eu, 0x0000000101000080ULL);
  gb_ad(b, 0x18u, 0ULL);
  gb_ad(b, 0x00u, 6ULL);
  gb_ad(b, 0x01u, gs_rgbaq_u64(br, bg, bb, 0x80u));
  gb_ad(b, 0x05u, gs_xyz_u64(0u, 0u, 0x00200000u));
  gb_ad(b, 0x05u, gs_xyz_u64(640u, 360u, 0x00200000u));
  gb_ad(b, 0x00u, 6ULL);
  gb_ad(b, 0x01u, gs_rgbaq_u64(rr, rg, rb, 0x80u));
  gb_ad(b, 0x05u, gs_xyz_u64(rx0, ry0, 0x00200000u));
  gb_ad(b, 0x05u, gs_xyz_u64(rx1, ry1, 0x00200000u));
}

static void append_image_ct32(GifBuf* b, uint32_t dbp, uint32_t dbw,
                              unsigned dx, unsigned dy, unsigned w, unsigned h,
                              const uint32_t* pixels) {
  const unsigned nqw = (w * h) / 4u;
  gb_qw(b, gif_tag_lo(4u, 0u, 0u, 0u, 0u, 1u), 0x0EULL);
  gb_ad(b, 0x50u, ((uint64_t)dbp << 32) | ((uint64_t)dbw << 48));
  gb_ad(b, 0x51u, ((uint64_t)dx << 32) | ((uint64_t)dy << 48));
  gb_ad(b, 0x52u, (uint64_t)w | ((uint64_t)h << 32));
  gb_ad(b, 0x53u, 0ULL);
  gb_qw(b, gif_tag_lo(nqw, 1u, 0u, 0u, 2u, 0u), 0ULL);
  for (unsigned i = 0; i < w * h; i += 4u)
    gb_qw4(b, pixels[i], pixels[i + 1u], pixels[i + 2u], pixels[i + 3u]);
}

static void append_hwreg_ct32(GifBuf* b, uint32_t dbp, uint32_t dbw,
                              unsigned dx, unsigned dy, unsigned w, unsigned h,
                              const uint32_t* pixels) {
  const unsigned n64 = (w * h) / 2u;
  gb_qw(b, gif_tag_lo(4u + n64, 1u, 0u, 0u, 0u, 1u), 0x0EULL);
  gb_ad(b, 0x50u, ((uint64_t)dbp << 32) | ((uint64_t)dbw << 48));
  gb_ad(b, 0x51u, ((uint64_t)dx << 32) | ((uint64_t)dy << 48));
  gb_ad(b, 0x52u, (uint64_t)w | ((uint64_t)h << 32));
  gb_ad(b, 0x53u, 0ULL);
  for (unsigned i = 0; i < w * h; i += 2u) {
    uint64_t pair = (uint64_t)pixels[i] | ((uint64_t)pixels[i + 1u] << 32);
    gb_ad(b, 0x54u, pair);
  }
}

static void append_trxdir1_ct32(GifBuf* b, uint32_t sbp, uint32_t sbw,
                                unsigned sx, unsigned sy, unsigned w, unsigned h) {
  gb_qw(b, gif_tag_lo(4u, 1u, 0u, 0u, 0u, 1u), 0x0EULL);
  gb_ad(b, 0x50u, (uint64_t)sbp | ((uint64_t)sbw << 16));
  gb_ad(b, 0x51u, (uint64_t)sx | ((uint64_t)sy << 16));
  gb_ad(b, 0x52u, (uint64_t)w | ((uint64_t)h << 32));
  gb_ad(b, 0x53u, 1ULL); /* TRXDIR = 1 local->host */
}

static void append_trxdir2_ct32(GifBuf* b, uint32_t sbp, uint32_t sbw, unsigned sx, unsigned sy,
                                uint32_t dbp, uint32_t dbw, unsigned dx, unsigned dy,
                                unsigned w, unsigned h) {
  gb_qw(b, gif_tag_lo(4u, 1u, 0u, 0u, 0u, 1u), 0x0EULL);
  gb_ad(b, 0x50u, (uint64_t)sbp | ((uint64_t)sbw << 16) | ((uint64_t)dbp << 32) | ((uint64_t)dbw << 48));
  gb_ad(b, 0x51u, (uint64_t)sx | ((uint64_t)sy << 16) | ((uint64_t)dx << 32) | ((uint64_t)dy << 48));
  gb_ad(b, 0x52u, (uint64_t)w | ((uint64_t)h << 32));
  gb_ad(b, 0x53u, 2ULL); /* TRXDIR = 2 local->local */
}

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

static int check_ct32_block(const uint8_t* buf, size_t nbytes,
                            unsigned er, unsigned eg, unsigned eb, unsigned tol, const char* label) {
  for (size_t off = 0; off + 4u <= nbytes; off += 4u) {
    int dr = abs((int)buf[off + 0u] - (int)er);
    int dg = abs((int)buf[off + 1u] - (int)eg);
    int db = abs((int)buf[off + 2u] - (int)eb);
    if ((unsigned)dr > tol || (unsigned)dg > tol || (unsigned)db > tol) {
      fprintf(stderr, "  [FAIL] %s pixel %zu: got=(%u,%u,%u,%u) exp=(%u,%u,%u) tol=%u\n",
              label, off / 4u, buf[off], buf[off + 1u], buf[off + 2u], buf[off + 3u], er, eg, eb, tol);
      return 0;
    }
  }
  return 1;
}

static int verify_short_buffer_untouched(EopPs2Producer* prod, size_t expected_bytes, const char* label) {
  uint8_t small[64];
  memset(small, 0xA5, sizeof small);
  size_t reported = 0;
  int r = eop_ps2_producer_readback(prod, small, sizeof small, &reported);
  if (r != 0 || reported != expected_bytes || eop_ps2_producer_last_error(prod)[0] == '\0') {
    fprintf(stderr, "  [FAIL] %s short-buf contract: r=%d reported=%zu exp=%zu err='%s'\n",
            label, r, reported, expected_bytes, eop_ps2_producer_last_error(prod));
    return 0;
  }
  for (size_t i = 0; i < sizeof small; ++i) {
    if (small[i] != 0xA5u) {
      fprintf(stderr, "  [FAIL] %s short-buf mutated byte %zu\n", label, i);
      return 0;
    }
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

  /* ---- CASE 1: Upload-backed TRXDIR=1 WITHOUT an attached renderer ---- */
  {
    uint32_t base[256], patch[64], exp_sub[64];
    for (unsigned y = 0; y < 16u; ++y)
      for (unsigned x = 0; x < 16u; ++x)
        base[y * 16u + x] = abgr((uint8_t)(x * 16u), (uint8_t)(y * 16u), 90u, 0x80u);
    for (unsigned i = 0; i < 64u; ++i) patch[i] = abgr(220u, 55u, 190u, 0x80u);
    for (unsigned y = 0; y < 8u; ++y)
      for (unsigned x = 0; x < 8u; ++x) {
        unsigned gx = x + 2u, gy = y + 2u;
        int in_patch = (gx >= 4u && gx < 12u && gy >= 4u && gy < 12u);
        exp_sub[y * 8u + x] = in_patch ? patch[0] : base[gy * 16u + gx];
      }

    GifBuf gif; gb_init(&gif);
    append_image_ct32(&gif, 0x2000u, 1u, 0u, 0u, 16u, 16u, base);
    append_hwreg_ct32(&gif, 0x2000u, 1u, 4u, 4u, 8u, 8u, patch);
    append_trxdir1_ct32(&gif, 0x2000u, 1u, 2u, 2u, 8u, 8u);

    EopPs2Producer* prod = eop_ps2_producer_open();
    EopPs2Display d1 = make_display(1u);
    size_t sz = 999u;
    int ok = (prod != NULL);
    /* Before any TRXDIR=1, readback must fail cleanly with *bytes = 0 */
    ok &= (eop_ps2_producer_readback(prod, NULL, 0u, &sz) == 0 && sz == 0u);
    ok &= eop_ps2_producer_begin(prod, &d1) && eop_ps2_producer_feed(prod, 2u, gif.data, gif.len);
    /* NULL query -> returns 1 and exact byte size (8*8*4 = 256) */
    sz = 0;
    ok &= (eop_ps2_producer_readback(prod, NULL, 0u, &sz) == 1 && sz == 256u);
    /* Short buffer untouched */
    ok &= verify_short_buffer_untouched(prod, 256u, "case1_upload_trxdir1");
    /* Full readback byte-exact */
    uint8_t got[256];
    memset(got, 0, sizeof got);
    sz = 0;
    ok &= (eop_ps2_producer_readback(prod, got, sizeof got, &sz) == 1 && sz == 256u);
    ok &= (memcmp(got, exp_sub, sizeof got) == 0);
    printf("[CASE 1 upload-backed TRXDIR=1 (no renderer, NULL query, short-buf, overlap)] -> %s\n",
           ok ? "PASS" : "FAIL");
    if (!ok) ++failures;
    eop_ps2_producer_close(prod);
    gb_free(&gif);
  }

  if (producer_only) {
    printf("\nPS2 readback test summary (--producer-only): %d failure(s)\n", failures);
    return failures ? 1 : 0;
  }

  /* ---- CASE 2: Attach contract (non-PS2 context refused, attach after begin refused, NULL refused) ---- */
  {
    EopContext* gba_ctx = eop_open("gba", 1);
    EopContext* ps2_ctx = eop_open("ps2", 1);
    EopPs2Producer* prod = eop_ps2_producer_open();
    EopPs2Display d1 = make_display(1u);
    int ok = (gba_ctx && ps2_ctx && prod);
    ok &= (eop_ps2_producer_attach(NULL, ps2_ctx) == 0);
    ok &= (eop_ps2_producer_attach(prod, gba_ctx) == 0 && eop_ps2_producer_last_error(prod)[0] != '\0');
    ok &= eop_ps2_producer_begin(prod, &d1);
    /* Attach after first begin must be refused */
    ok &= (eop_ps2_producer_attach(prod, ps2_ctx) == 0 && eop_ps2_producer_last_error(prod)[0] != '\0');
    printf("[CASE 2 attach contract: NULL / non-PS2 / after-begin refusals] -> %s\n", ok ? "PASS" : "FAIL");
    if (!ok) ++failures;
    eop_ps2_producer_close(prod);
    eop_close(ps2_ctx);
    eop_close(gba_ctx);
  }

  /* ---- CASE 3 + 4 + 5 + 6: Attached PS2 render-target TRXDIR=1, TRXDIR=2, reset(), and close() refusal ---- */
  {
    const unsigned scales[2] = {1u, 2u};
    const size_t img_cap = 1280u * 720u * 4u;
    uint8_t* img = (uint8_t*)malloc(img_cap);
    if (!img) return 2;

    for (unsigned si = 0; si < 2u; ++si) {
      const unsigned sc = scales[si];
      EopContext* ctx = eop_open("ps2", sc);
      EopPs2Producer* prod = eop_ps2_producer_open();
      int ok = (ctx != NULL && prod != NULL);

      /* Attach BEFORE first begin */
      ok &= eop_ps2_producer_attach(prod, ctx);

      /* CASE 3: Draw orange sprite at [64..128)x[64..128) on dark bg (20,30,50), read back 16x16 via TRXDIR=1 */
      GifBuf g3a, g3b; gb_init(&g3a); gb_init(&g3b);
      append_setup_clear_and_rect(&g3a, 20u, 30u, 50u, 64u, 64u, 128u, 128u, 240u, 120u, 30u);
      append_trxdir1_ct32(&g3a, 0u, 10u, 80u, 80u, 16u, 16u);
      append_trxdir1_ct32(&g3b, 0u, 10u, 16u, 16u, 16u, 16u);

      EopPs2Display d1 = make_display(1u);
      ok &= eop_ps2_producer_begin(prod, &d1) && eop_ps2_producer_feed(prod, 2u, g3a.data, g3a.len);
      size_t sz = 0;
      uint8_t rb[1024];
      ok &= (eop_ps2_producer_readback(prod, NULL, 0u, &sz) == 1 && sz == sizeof rb);
      ok &= verify_short_buffer_untouched(prod, sizeof rb, "case3_rt_trxdir1");
      ok &= (eop_ps2_producer_readback(prod, rb, sizeof rb, &sz) == 1 && sz == sizeof rb);
      if (ok) ok &= check_ct32_block(rb, sizeof rb, 240u, 120u, 30u, 2u, "case3_rt_orange");

      /* Second TRXDIR=1 in the same frame reads background (20,30,50) */
      ok &= eop_ps2_producer_feed(prod, 2u, g3b.data, g3b.len);
      ok &= (eop_ps2_producer_readback(prod, rb, sizeof rb, &sz) == 1 && sz == sizeof rb);
      if (ok) ok &= check_ct32_block(rb, sizeof rb, 20u, 30u, 50u, 2u, "case3_rt_bg");

      size_t pkt_bytes = 0;
      const void* pkt = ok ? eop_ps2_producer_finish(prod, &pkt_bytes) : NULL;
      ok &= (pkt != NULL && eop_submit(ctx, pkt, pkt_bytes) && eop_wait(ctx, 10000));
      gb_free(&g3a); gb_free(&g3b);

      /* CASE 4: Render-target TRXDIR=2 -> sample copied texture on another screen rect */
      GifBuf g4; gb_init(&g4);
      append_setup_clear_and_rect(&g4, 20u, 30u, 50u, 64u, 64u, 128u, 128u, 30u, 220u, 235u);
      append_trxdir2_ct32(&g4, 0u, 10u, 80u, 80u, 0x2100u, 1u, 0u, 0u, 16u, 16u);
      append_draw_16x16(&g4, 0x2100u, 320u, 120u, 448u, 248u);
      EopPs2Display d2 = make_display(2u);
      ok &= eop_ps2_producer_begin(prod, &d2) && eop_ps2_producer_feed(prod, 2u, g4.data, g4.len);
      pkt = ok ? eop_ps2_producer_finish(prod, &pkt_bytes) : NULL;
      unsigned w = 0, h = 0;
      ok &= (pkt != NULL && eop_submit(ctx, pkt, pkt_bytes) && eop_wait(ctx, 10000) &&
             eop_read_rgba8(ctx, img, img_cap, &w, &h));
      if (ok) {
        const unsigned px = 384u * sc + sc / 2u;
        const unsigned py = 184u * sc + sc / 2u;
        const uint8_t* c = img + ((size_t)py * w + px) * 4u;
        if (abs((int)c[0] - 30) > 2 || abs((int)c[1] - 220) > 2 || abs((int)c[2] - 235) > 2) {
          fprintf(stderr, "  [FAIL] case4 @%ux rt->trxdir2->draw: got=(%u,%u,%u) exp=(30,220,235)\n",
                  sc, c[0], c[1], c[2]);
          ok = 0;
        }
      }
      gb_free(&g4);

      /* CASE 5: reset() preserves the attached renderer binding -> RT TRXDIR=1 still works! */
      GifBuf g5; gb_init(&g5);
      append_setup_clear_and_rect(&g5, 20u, 30u, 50u, 64u, 64u, 128u, 128u, 60u, 235u, 80u);
      append_trxdir1_ct32(&g5, 0u, 10u, 80u, 80u, 16u, 16u);
      ok &= eop_ps2_producer_reset(prod) && eop_ps2_producer_begin(prod, &d1) &&
            eop_ps2_producer_feed(prod, 2u, g5.data, g5.len);
      ok &= (eop_ps2_producer_readback(prod, rb, sizeof rb, &sz) == 1 && sz == sizeof rb);
      if (ok) ok &= check_ct32_block(rb, sizeof rb, 60u, 235u, 80u, 2u, "case5_after_reset_lime");
      gb_free(&g5);

      /* CASE 6: Closing the attached EopContext MUST refuse future render-target TRXDIR=1 and TRXDIR=2 cleanly! */
      eop_close(ctx);
      ctx = NULL;
      {
        GifBuf g6a, g6b; gb_init(&g6a); gb_init(&g6b);
        append_setup_clear_and_rect(&g6a, 20u, 30u, 50u, 64u, 64u, 128u, 128u, 200u, 50u, 50u);
        append_trxdir1_ct32(&g6a, 0u, 10u, 80u, 80u, 16u, 16u);
        append_setup_clear_and_rect(&g6b, 20u, 30u, 50u, 64u, 64u, 128u, 128u, 200u, 50u, 50u);
        append_trxdir2_ct32(&g6b, 0u, 10u, 80u, 80u, 0x2100u, 1u, 0u, 0u, 16u, 16u);

        int r6a = eop_ps2_producer_reset(prod) && eop_ps2_producer_begin(prod, &d1) &&
                  !eop_ps2_producer_feed(prod, 2u, g6a.data, g6a.len) &&
                  eop_ps2_producer_last_error(prod)[0] != '\0';
        int r6b = eop_ps2_producer_reset(prod) && eop_ps2_producer_begin(prod, &d1) &&
                  !eop_ps2_producer_feed(prod, 2u, g6b.data, g6b.len) &&
                  eop_ps2_producer_last_error(prod)[0] != '\0';
        if (!r6a || !r6b) {
          fprintf(stderr, "  [FAIL] case6 @%ux closed-context refusal: r6a=%d r6b=%d\n", sc, r6a, r6b);
          ok = 0;
        }
        gb_free(&g6a); gb_free(&g6b);
      }

      printf("[CASE 3-6 @%ux: RT TRXDIR=1, RT TRXDIR=2->draw, reset keeps attach, close refuses RT] -> %s\n",
             sc, ok ? "PASS" : "FAIL");
      if (!ok) ++failures;
      eop_ps2_producer_close(prod);
    }
    free(img);
  }

  printf("\nPS2 readback/attach test summary: %d failure(s)\n", failures);
  return failures ? 1 : 0;
}
