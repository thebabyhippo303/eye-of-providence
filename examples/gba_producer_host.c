/* SPDX-License-Identifier: GPL-3.0-only */
/* Eye of Providence standalone C example: generic GBA scanline-to-NAGB v1 producer.
 *
 * Feeds 160 live GBA scanlines (with moving VCOUNT/DISPSTAT, a Mode 3 bitmap sky + sun, a mid-frame affine BG2Y
 * reload at scanline 80, and a mid-frame VRAM horizon band swap at scanline 120) through eop_gba_producer_* to build
 * a 3-span NAGBFRM1 packet in memory, submits it to eop_open("gba", scale), reads back RGBA8, and verifies expected
 * pixels. Writes no files unless --write-nagb PATH is explicitly passed.
 */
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

static uint64_t fnv1a_64(const uint8_t* p, size_t n) {
  uint64_t h = 0xCBF29CE484222325ULL;
  for (size_t i = 0; i < n; ++i) {
    h ^= (uint64_t)p[i];
    h *= 0x100000001B3ULL;
  }
  return h;
}

typedef struct {
  const char* name;
  unsigned x;
  unsigned y;
  unsigned r;
  unsigned g;
  unsigned b;
} Probe;

/* Expected 5-bit -> 8-bit GBA color expansion: (c5 * 255 + 15) / 31 (tolerance +-2 across GPUs). */
static const Probe kProbes[] = {
    {"sky_top_left",        20u,  20u,  33u,  66u, 148u}, /* bgr555(4, 8, 18)  */
    {"sun_disc_center",    120u,  44u, 255u, 222u,  49u}, /* bgr555(31, 27, 6) */
    {"water_reloaded_row", 120u,  96u,  16u, 115u, 181u}, /* bgr555(2, 14, 22) via BG2Y reload @line 80 */
    {"deep_band_swap",     120u, 140u,  16u,  49u,  99u}, /* bgr555(2, 6, 12)  via VRAM swap @line 120 */
};

static int check_probes(const uint8_t* rgba, unsigned w, unsigned scale) {
  int ok = 1;
  const size_t n = sizeof kProbes / sizeof kProbes[0];
  for (size_t i = 0; i < n; ++i) {
    const unsigned px = kProbes[i].x * scale + scale / 2u;
    const unsigned py = kProbes[i].y * scale + scale / 2u;
    const uint8_t* c = rgba + ((size_t)py * w + px) * 4u;
    const int dr = abs((int)c[0] - (int)kProbes[i].r);
    const int dg = abs((int)c[1] - (int)kProbes[i].g);
    const int db = abs((int)c[2] - (int)kProbes[i].b);
    if (dr > 2 || dg > 2 || db > 2 || c[3] != 255u) {
      fprintf(stderr, "FAIL %s (%u,%u): got=(%u,%u,%u,%u) exp=(%u,%u,%u,255)\n",
              kProbes[i].name, px, py, c[0], c[1], c[2], c[3],
              kProbes[i].r, kProbes[i].g, kProbes[i].b);
      ok = 0;
    }
  }
  return ok;
}

int main(int argc, char** argv) {
  unsigned scale = 1u;
  const char* write_nagb = NULL;
  for (int i = 1; i < argc; ++i) {
    if (strcmp(argv[i], "--scale") == 0 && i + 1 < argc) {
      scale = (unsigned)strtoul(argv[++i], NULL, 10);
    } else if (strcmp(argv[i], "--write-nagb") == 0 && i + 1 < argc) {
      write_nagb = argv[++i];
    } else {
      fprintf(stderr, "Usage: %s [--scale 1..8] [--write-nagb OUT.nagb]\n", argv[0]);
      return 2;
    }
  }
  if (scale < 1u || scale > 8u) {
    fprintf(stderr, "Invalid scale %u (expected 1..8).\n", scale);
    return 2;
  }

  uint8_t* vram = (uint8_t*)calloc(1, EOP_AGB_VRAM_BYTES);
  uint8_t palette[EOP_AGB_PALETTE_BYTES];
  uint8_t oam[EOP_AGB_OAM_BYTES];
  uint8_t io[EOP_AGB_IO_BYTES];
  if (!vram) return 2;
  memset(palette, 0, sizeof palette);
  memset(oam, 0, sizeof oam);
  memset(io, 0, sizeof io);

  /* Populate Mode 3 bitmap:
   *   VRAM rows   0..79: sky bgr555(4,8,18) with a golden sun disc bgr555(31,27,6) centered at (120, 44), r=20.
   *   VRAM rows  80..99: bright water bgr555(2,14,22) (stretched 2x vertically via PD=0.5 & BG2Y=80<<8 at line 80).
   *   VRAM rows 100..119: deep water bgr555(2,6,12) (written mid-frame at line 120 without rewriting BG2Y, so
   *                       screen line 140 reads 80 + 0.5*(140-80) = VRAM row 110 — proving ref_line stays at 80!).
   *   VRAM rows 120..159: magenta sentinel bgr555(31,0,31) (catches broken back-projection!). */
  const uint16_t c_sky      = bgr555(4, 8, 18);
  const uint16_t c_sun      = bgr555(31, 27, 6);
  const uint16_t c_water    = bgr555(2, 14, 22);
  const uint16_t c_deep     = bgr555(2, 6, 12);
  const uint16_t c_sentinel = bgr555(31, 0, 31);
  for (unsigned y = 0; y < EOP_AGB_LINES; ++y) {
    for (unsigned x = 0; x < EOP_AGB_WIDTH; ++x) {
      uint16_t c = (y < 80u) ? c_sky : (y < 100u) ? c_water : c_sentinel;
      if (y < 80u) {
        int dx = (int)x - 120;
        int dy = (int)y - 44;
        if (dx * dx + dy * dy <= 20 * 20) c = c_sun;
      }
      wr16(vram + (y * EOP_AGB_WIDTH + x) * 2u, c);
    }
  }

  /* Mode 3 + BG2 enabled, identity affine matrix (PA=1, PD=1, origin 0,0). */
  wr16(io + 0x00, 0x0403u);
  wr16(io + 0x20, 0x0100u);
  wr16(io + 0x26, 0x0100u);
  wr32(io + 0x28, 0u);
  wr32(io + 0x2C, 0u);

  EopGbaProducer* prod = eop_gba_producer_open();
  if (!prod) {
    fprintf(stderr, "eop_gba_producer_open failed.\n");
    free(vram);
    return 1;
  }

  EopGbaVersions ver;
  memset(&ver, 0, sizeof ver);
  eop_gba_producer_begin(prod);
  for (unsigned line = 0; line < EOP_AGB_LINES; ++line) {
    /* VCOUNT/DISPSTAT move on every scanline and must not cause spurious span splits. */
    wr16(io + 0x04, (uint16_t)(line & 1u));
    wr16(io + 0x06, (uint16_t)line);

    if (line == 80u) {
      /* Mid-frame affine reload: PD=0.5 (0x0080) and BG2Y=80.0 (Span 1 -> back-projects to 40.0 at line 0). */
      wr16(io + 0x26, 0x0080u);
      wr32(io + 0x2C, 80u << 8);
    } else if (line == 120u) {
      /* Mid-frame VRAM update on rows 100..119 WITHOUT rewriting BG2Y (Span 2; affine ref_line stays 80). */
      for (unsigned y = 100u; y < 120u; ++y) {
        for (unsigned x = 0; x < EOP_AGB_WIDTH; ++x) {
          const size_t off = (y * EOP_AGB_WIDTH + x) * 2u;
          wr16(vram + off, c_deep);
        }
      }
      const unsigned pg_lo = (100u * EOP_AGB_WIDTH * 2u) >> 12;
      const unsigned pg_hi = (120u * EOP_AGB_WIDTH * 2u - 1u) >> 12;
      for (unsigned pg = pg_lo; pg <= pg_hi; ++pg) ver.vram[pg]++;
    }

    if (!eop_gba_producer_line_versioned(prod, line, &ver, vram, palette, oam, io, (uint64_t)line * 1232u)) {
      fprintf(stderr, "eop_gba_producer_line_versioned failed at line %u: %s\n",
              line, eop_gba_producer_last_error(prod));
      eop_gba_producer_close(prod);
      free(vram);
      return 1;
    }
  }

  size_t pkt_bytes = 0;
  unsigned spans = 0;
  const void* pkt = eop_gba_producer_finish(prod, &pkt_bytes, &spans);
  if (!pkt || spans != 3u) {
    fprintf(stderr, "eop_gba_producer_finish failed (spans=%u): %s\n",
            spans, eop_gba_producer_last_error(prod));
    eop_gba_producer_close(prod);
    free(vram);
    return 1;
  }

  if (write_nagb) {
    FILE* f = fopen(write_nagb, "wb");
    if (!f || fwrite(pkt, 1, pkt_bytes, f) != pkt_bytes) {
      fprintf(stderr, "Failed to write %s.\n", write_nagb);
      if (f) fclose(f);
      eop_gba_producer_close(prod);
      free(vram);
      return 1;
    }
    fclose(f);
  }

  EopContext* ctx = eop_open("gba", scale);
  if (!ctx) {
    fprintf(stderr, "eop_open(\"gba\", %u) failed: %s\n", scale, eop_last_error());
    eop_gba_producer_close(prod);
    free(vram);
    return 1;
  }

  int ok = eop_submit(ctx, pkt, pkt_bytes) && eop_wait(ctx, 10000);
  unsigned w = 0, h = 0;
  if (ok) ok = eop_read_rgba8(ctx, NULL, 0, &w, &h);
  uint8_t* rgba = ok ? (uint8_t*)malloc((size_t)w * h * 4u) : NULL;
  if (ok && rgba) ok = eop_read_rgba8(ctx, rgba, (size_t)w * h * 4u, &w, &h);
  if (!ok || !rgba) {
    fprintf(stderr, "GBA render/readback failed: %s\n", eop_last_error());
    free(rgba);
    eop_close(ctx);
    eop_gba_producer_close(prod);
    free(vram);
    return 1;
  }

  const int pixels_ok = (w == EOP_AGB_WIDTH * scale && h == EOP_AGB_LINES * scale) && check_probes(rgba, w, scale);
  const uint64_t digest = fnv1a_64(rgba, (size_t)w * h * 4u);
  printf("gba_producer_host  %ux%u  spans=%u  nagb=%zu B  RGBA8 FNV-1a %016llx  %s\n",
         w, h, spans, pkt_bytes, (unsigned long long)digest, pixels_ok ? "PASS" : "FAIL");

  free(rgba);
  eop_close(ctx);
  eop_gba_producer_close(prod);
  free(vram);
  return pixels_ok ? 0 : 1;
}
