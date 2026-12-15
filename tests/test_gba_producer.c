/* SPDX-License-Identifier: GPL-3.0-only */
/* Standalone external C11 test for eop_gba_producer + live eop_open("gba") rendering on real GPU.
 * Compiles strictly against public headers (<providence/eop.h>, <providence/agb_frame.h>, <providence/gba_producer.h>). */
#include <providence/agb_frame.h>
#include <providence/eop.h>
#include <providence/gba_producer.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void wr16(uint8_t* p, uint16_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void wr32(uint8_t* p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
  p[2] = (uint8_t)((v >> 16) & 0xFFu);
  p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint16_t bgr555(unsigned r5, unsigned g5, unsigned b5) {
  return (uint16_t)((r5 & 31u) | ((g5 & 31u) << 5) | ((b5 & 31u) << 10));
}

static int expect_px(const uint8_t* rgba, unsigned w, unsigned x, unsigned y,
                     unsigned er, unsigned eg, unsigned eb, unsigned tol, const char* label) {
  const uint8_t* p = rgba + ((size_t)y * w + x) * 4u;
  int dr = abs((int)p[0] - (int)er);
  int dg = abs((int)p[1] - (int)eg);
  int db = abs((int)p[2] - (int)eb);
  if ((unsigned)dr > tol || (unsigned)dg > tol || (unsigned)db > tol || p[3] != 255u) {
    fprintf(stderr, "[FAIL] %s at (%u,%u): got=(%u,%u,%u,%u) exp=(%u,%u,%u,255) tol=%u\n",
            label, x, y, p[0], p[1], p[2], p[3], er, eg, eb, tol);
    return 0;
  }
  return 1;
}

static int render_packet(EopContext* ctx, const void* pkt, size_t bytes,
                         uint8_t* out, size_t cap, unsigned* w, unsigned* h) {
  if (!eop_submit(ctx, pkt, bytes)) {
    fprintf(stderr, "eop_submit failed: %s\n", eop_last_error());
    return 0;
  }
  if (!eop_wait(ctx, 10000)) {
    fprintf(stderr, "eop_wait failed: %s\n", eop_last_error());
    return 0;
  }
  if (!eop_read_rgba8(ctx, out, cap, w, h)) {
    fprintf(stderr, "eop_read_rgba8 failed: %s\n", eop_last_error());
    return 0;
  }
  return 1;
}

int main(void) {
  int failures = 0;
  uint8_t* vram = (uint8_t*)calloc(1, EOP_AGB_VRAM_BYTES);
  uint8_t palette[EOP_AGB_PALETTE_BYTES];
  uint8_t oam[EOP_AGB_OAM_BYTES];
  uint8_t io[EOP_AGB_IO_BYTES];
  const size_t img_cap = 480u * 320u * 4u;
  uint8_t* img = (uint8_t*)malloc(img_cap);
  if (!vram || !img) return 2;

  EopContext* ctx1 = eop_open("gba", 1);
  EopContext* ctx2 = eop_open("gba", 2);
  EopGbaProducer* p1 = eop_gba_producer_open();
  EopGbaProducer* p2 = eop_gba_producer_open();
  if (!ctx1 || !ctx2 || !p1 || !p2) {
    fprintf(stderr, "open failed: %s\n", eop_last_error());
    return 2;
  }

  /* 1. Still Mode 3 frame with VCOUNT/DISPSTAT moving every line -> must coalesce to 1 span! */
  memset(vram, 0, EOP_AGB_VRAM_BYTES);
  memset(palette, 0, sizeof palette);
  memset(oam, 0, sizeof oam);
  memset(io, 0, sizeof io);
  wr16(io + 0x00, 0x0403u); /* DISPCNT: Mode 3 + BG2 enable */
  wr16(io + 0x20, 0x0100u); /* BG2PA = 1.0 */
  wr16(io + 0x26, 0x0100u); /* BG2PD = 1.0 */
  for (unsigned y = 0; y < EOP_AGB_LINES; ++y) {
    for (unsigned x = 0; x < EOP_AGB_WIDTH; ++x) {
      uint16_t c = (x < 120u) ? bgr555(31, 4, 4) : bgr555(4, 28, 31);
      wr16(vram + (y * EOP_AGB_WIDTH + x) * 2u, c);
    }
  }
  eop_gba_producer_begin(p1);
  for (unsigned line = 0; line < EOP_AGB_LINES; ++line) {
    wr16(io + 0x04, (uint16_t)(line & 1u)); /* DISPSTAT changing */
    wr16(io + 0x06, (uint16_t)line);        /* VCOUNT changing every line */
    if (!eop_gba_producer_line(p1, line, vram, palette, oam, io, (uint64_t)line * 1232u)) {
      fprintf(stderr, "[FAIL] case 1 line %u: %s\n", line, eop_gba_producer_last_error(p1));
      ++failures;
      break;
    }
  }
  size_t pkt_bytes = 0;
  unsigned spans = 0;
  const void* pkt = eop_gba_producer_finish(p1, &pkt_bytes, &spans);
  if (!pkt || spans != 1u || pkt_bytes != sizeof(EopAgbHeader) + sizeof(EopAgbSpan)) {
    fprintf(stderr, "[FAIL] case 1 coalesce: spans=%u bytes=%zu\n", spans, pkt_bytes);
    ++failures;
  } else {
    unsigned w = 0, h = 0;
    int ok = render_packet(ctx1, pkt, pkt_bytes, img, img_cap, &w, &h);
    ok &= (w == 240u && h == 160u);
    ok &= expect_px(img, w, 40, 80, 255, 33, 33, 2, "case1_1x_left");
    ok &= expect_px(img, w, 200, 80, 33, 230, 255, 2, "case1_1x_right");
    ok &= render_packet(ctx2, pkt, pkt_bytes, img, img_cap, &w, &h);
    ok &= (w == 480u && h == 320u);
    ok &= expect_px(img, w, 80, 160, 255, 33, 33, 2, "case1_2x_left");
    ok &= expect_px(img, w, 400, 160, 33, 230, 255, 2, "case1_2x_right");
    printf("[CASE 1 still frame coalesce + Mode 3 @1x/2x] spans=%u -> %s\n", spans, ok ? "PASS" : "FAIL");
    if (!ok) ++failures;
  }

  /* 2. Mid-frame palette raster split at line 80 (backdrop green -> blue) -> exactly 2 spans */
  memset(vram, 0, EOP_AGB_VRAM_BYTES);
  memset(palette, 0, sizeof palette);
  memset(oam, 0, sizeof oam);
  memset(io, 0, sizeof io);
  wr16(io + 0x00, 0x0000u); /* Mode 0, backdrop color only (palette[0]) */
  eop_gba_producer_begin(p1);
  for (unsigned line = 0; line < EOP_AGB_LINES; ++line) {
    wr16(io + 0x06, (uint16_t)line);
    wr16(palette + 0, (line < 80u) ? bgr555(0, 31, 0) : bgr555(0, 0, 31));
    if (!eop_gba_producer_line(p1, line, vram, palette, oam, io, line)) { ++failures; break; }
  }
  pkt = eop_gba_producer_finish(p1, &pkt_bytes, &spans);
  {
    unsigned w = 0, h = 0;
    int ok = (pkt != NULL && spans == 2u);
    ok &= render_packet(ctx1, pkt, pkt_bytes, img, img_cap, &w, &h);
    ok &= expect_px(img, w, 120, 40, 0, 255, 0, 2, "case2_top_green");
    ok &= expect_px(img, w, 120, 79, 0, 255, 0, 2, "case2_line79_green");
    ok &= expect_px(img, w, 120, 80, 0, 0, 255, 2, "case2_line80_blue");
    ok &= expect_px(img, w, 120, 120, 0, 0, 255, 2, "case2_bot_blue");
    printf("[CASE 2 mid-frame palette split @line 80] spans=%u -> %s\n", spans, ok ? "PASS" : "FAIL");
    if (!ok) ++failures;
  }

  /* 3. Mid-frame Mode 3 affine BG2Y reload at line 80:
   * Top half of VRAM (rows 0..39) = YELLOW, rows 40..79 = MAGENTA, rows 80..159 = CYAN.
   * Lines 0..79: BG2Y = 0 (reads VRAM rows 0..79 -> row 20 YELLOW, row 60 MAGENTA).
   * At line 80: reload BG2Y = 10<<8 (hardware starts reading VRAM row 10 at screen line 80, so screen line 90 reads row 20 YELLOW!).
   * Without back-projection (ref - PD*80), compositor would evaluate 10 + 90 = row 100 (CYAN) instead of row 20 (YELLOW)! */
  memset(vram, 0, EOP_AGB_VRAM_BYTES);
  memset(palette, 0, sizeof palette);
  memset(oam, 0, sizeof oam);
  memset(io, 0, sizeof io);
  for (unsigned y = 0; y < EOP_AGB_LINES; ++y) {
    uint16_t c = (y < 40u) ? bgr555(31, 31, 0) : (y < 80u) ? bgr555(31, 0, 31) : bgr555(0, 31, 31);
    for (unsigned x = 0; x < EOP_AGB_WIDTH; ++x) wr16(vram + (y * EOP_AGB_WIDTH + x) * 2u, c);
  }
  wr16(io + 0x00, 0x0403u); /* Mode 3 + BG2 */
  wr16(io + 0x20, 0x0100u); /* PA = 1.0 */
  wr16(io + 0x22, 0x0000u); /* PB = 0.0 */
  wr16(io + 0x24, 0x0000u); /* PC = 0.0 */
  wr16(io + 0x26, 0x0100u); /* PD = 1.0 */
  wr32(io + 0x28, 0u);      /* BG2X = 0 */
  wr32(io + 0x2C, 0u);      /* BG2Y = 0 */
  eop_gba_producer_begin(p1);
  for (unsigned line = 0; line < EOP_AGB_LINES; ++line) {
    wr16(io + 0x06, (uint16_t)line);
    if (line == 80u) wr32(io + 0x2C, 10u << 8); /* reload BG2Y = 10.0 at scanline 80 */
    if (!eop_gba_producer_line(p1, line, vram, palette, oam, io, line)) { ++failures; break; }
  }
  pkt = eop_gba_producer_finish(p1, &pkt_bytes, &spans);
  {
    unsigned w = 0, h = 0;
    int ok = (pkt != NULL && spans == 2u);
    ok &= render_packet(ctx1, pkt, pkt_bytes, img, img_cap, &w, &h);
    ok &= expect_px(img, w, 120, 20, 255, 255, 0, 2, "case3_line20_yellow");
    ok &= expect_px(img, w, 120, 60, 255, 0, 255, 2, "case3_line60_magenta");
    ok &= expect_px(img, w, 120, 90, 255, 255, 0, 2, "case3_line90_reloaded_yellow");
    ok &= expect_px(img, w, 120, 130, 255, 0, 255, 2, "case3_line130_reloaded_magenta");
    printf("[CASE 3 mid-frame affine BG2Y back-projection @line 80] spans=%u -> %s\n", spans, ok ? "PASS" : "FAIL");
    if (!ok) ++failures;
  }

  /* 4. Versioned fast path byte-identical to unversioned path + simultaneous producer interleaving */
  {
    EopGbaVersions ver;
    memset(&ver, 0, sizeof ver);
    memset(io, 0, sizeof io);
    wr16(io + 0x00, 0x0000u);
    eop_gba_producer_begin(p1);
    eop_gba_producer_begin(p2);
    for (unsigned line = 0; line < EOP_AGB_LINES; ++line) {
      wr16(io + 0x06, (uint16_t)line);
      if (line == 40u || line == 100u) {
        wr16(palette + 0, line == 40u ? bgr555(31, 0, 0) : bgr555(0, 31, 31));
        ver.palette++;
      }
      if (!eop_gba_producer_line(p1, line, vram, palette, oam, io, line)) { ++failures; break; }
      if (!eop_gba_producer_line_versioned(p2, line, &ver, vram, palette, oam, io, line)) { ++failures; break; }
    }
    size_t b1 = 0, b2 = 0;
    unsigned s1 = 0, s2 = 0;
    const void* k1 = eop_gba_producer_finish(p1, &b1, &s1);
    const void* k2 = eop_gba_producer_finish(p2, &b2, &s2);
    int ok = (k1 && k2 && s1 == 3u && s2 == 3u && b1 == b2 && memcmp(k1, k2, b1) == 0);
    printf("[CASE 4 versioned vs raw byte-identity + interleaved producers] spans=%u -> %s\n", s1, ok ? "PASS" : "FAIL");
    if (!ok) ++failures;
  }

  /* 5. Negative controls: partial frame, out-of-order line, null pointers -> all cleanly refused */
  {
    int ok = 1;
    eop_gba_producer_begin(p1);
    ok &= eop_gba_producer_line(p1, 0, vram, palette, oam, io, 0);
    ok &= (eop_gba_producer_finish(p1, NULL, NULL) == NULL && eop_gba_producer_last_error(p1)[0] != '\0');
    eop_gba_producer_begin(p1);
    ok &= (eop_gba_producer_line(p1, 5, vram, palette, oam, io, 0) == 0 && eop_gba_producer_last_error(p1)[0] != '\0');
    eop_gba_producer_begin(p1);
    ok &= (eop_gba_producer_line(p1, 0, NULL, palette, oam, io, 0) == 0 && eop_gba_producer_last_error(p1)[0] != '\0');
    printf("[CASE 5 negative error controls] -> %s\n", ok ? "PASS" : "FAIL");
    if (!ok) ++failures;
  }

  eop_gba_producer_close(p1);
  eop_gba_producer_close(p2);
  eop_close(ctx1);
  eop_close(ctx2);
  free(img);
  free(vram);
  printf("\nGBA producer summary: %d failure(s)\n", failures);
  return failures ? 1 : 0;
}
