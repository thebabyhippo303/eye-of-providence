/* Copyright (c) 2026 The Nimbus Project.
 * SPDX-License-Identifier: GPL-3.0-only */
/* gs_proto_frames: dev tool (never shipped). Builds NGSF frames from real GIF packets through the specs reference producer
 * (PS2 REVERSE ENGINEERING/specs/runtime/nimbus_ps2_dma_vif_gif.c) and writes them as an .ngsf stream (frames back to back).
 * The v1 producer applies IMAGE transfers to its own VRAM only, so every frame is re-emitted as v2 with one NGS_VRAM_IMAGE
 * keyframe record (the producer's whole 4 MB after the frame's uploads; uploads precede draws in these scenes) in front.
 *   scene "raster": the specs gs_raster_test packet (PSMZ24 depth, PSMT8H over the Z page through a CSM1 CLUT).
 *   scene "anim":   N animated frames: clear sprite, Gouraud triangle (rotating), PSMT8+CSM1 CLUT textured sprite, PSMT4 strip,
 *                   alpha-blended sprite, Z-tested overlapping triangles, a CT16 render target sampled back, fog, lines.
 * usage: gs_proto_frames raster|anim OUT.ngsf [frames] */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "raster_frame.h"
#include "nimbus_ps2_ctx.h"

typedef struct NimbusPs2GsCollector NimbusPs2GsCollector;
void nimbus_ps2_gs_reset(NimbusPs2GsCollector* g);
uint32_t nimbus_ps2_gif_submit(NimbusPs2GsCollector* g, const NimbusPs2Reg128* qws, uint32_t max_qws, uint8_t path);
uint32_t nimbus_ps2_gs_finish_frame(NimbusPs2GsCollector* g, uint8_t* out_buf, uint32_t out_cap, uint64_t frame_seq);
/* specs swizzle helper for the pre-populated test VRAM */
#include "nimbus_gs_swizzle.h"

#define VRAM_BYTES (4u * 1024u * 1024u)
static NimbusPs2Reg128 P[65536]; static unsigned q;
static void ad(unsigned reg, uint64_t v) { P[q].u64[0] = v; P[q].u64[1] = reg; q++; }
static unsigned ad_tag_at; static unsigned ad_count;
static void ad_begin(void) { ad_tag_at = q++; ad_count = 0; }
static void ad_w(unsigned reg, uint64_t v) { ad(reg, v); ad_count++; }
static void ad_end(int eop) { P[ad_tag_at].u64[0] = (uint64_t)ad_count | ((uint64_t)(eop ? 1 : 0) << 15) | (1ull << 60); P[ad_tag_at].u64[1] = 0xE; }
static uint64_t xyz(float x, float y, uint32_t z) { return (uint64_t)(uint32_t)lroundf(x * 16.f) | ((uint64_t)(uint32_t)lroundf(y * 16.f) << 16) | ((uint64_t)z << 32); }
static uint64_t rgbaq(unsigned r, unsigned g, unsigned b, unsigned a) { const float one = 1.0f; uint32_t qb; memcpy(&qb, &one, 4); return (uint64_t)(r | g << 8 | b << 16 | a << 24) | ((uint64_t)qb << 32); }
static uint64_t uv(float u, float v) { return (uint64_t)(uint32_t)lroundf(u * 16.f) | ((uint64_t)(uint32_t)lroundf(v * 16.f) << 16); }

/* image upload: BITBLTBUF/TRXPOS/TRXREG/TRXDIR via A+D, then an IMAGE GIFtag with the bytes */
static void upload(unsigned dbp, unsigned dbw, unsigned dpsm, unsigned x, unsigned y, unsigned w, unsigned h, const void* data, unsigned bytes) {
  ad_begin();
  ad_w(0x50, ((uint64_t)dbp << 32) | ((uint64_t)dbw << 48) | ((uint64_t)dpsm << 56));
  ad_w(0x51, ((uint64_t)x << 32) | ((uint64_t)y << 48));
  ad_w(0x52, (uint64_t)w | ((uint64_t)h << 32));
  ad_w(0x53, 0);
  ad_end(0);
  unsigned qw = (bytes + 15) / 16;
  P[q].u64[0] = (uint64_t)qw | (2ull << 58); P[q].u64[1] = 0; q++;
  memset(&P[q], 0, qw * 16); memcpy(&P[q], data, bytes); q += qw;
}

static uint8_t* g_out; static size_t g_out_cap;
/* Re-emit the producer's v1 frame as v2 with an NGS_VRAM_IMAGE keyframe of `vram` in front and append it to `f`. */
static int emit(FILE* f, NimbusPs2GsCollector* col, const uint8_t* vram, uint64_t seq) {
  uint32_t need = nimbus_ps2_gs_finish_frame(col, NULL, 0, seq);
  if (need > g_out_cap) { g_out_cap = need * 2; g_out = realloc(g_out, g_out_cap); }
  nimbus_ps2_gs_finish_frame(col, g_out, (uint32_t)g_out_cap, seq);
  NimbusGsFrameHeader h; memcpy(&h, g_out, sizeof h);
  const uint32_t rec_extra = (uint32_t)(sizeof(NimbusGsRecord) + sizeof(NimbusGsVramImage));
  const uint32_t rec_bytes = h.record_bytes + rec_extra, rec_al = (rec_bytes + 15u) & ~15u;
  const uint32_t blob_off = (uint32_t)sizeof h + rec_al, blob_bytes = h.blob_bytes + VRAM_BYTES, total = blob_off + blob_bytes;
  uint8_t* o = calloc(1, total); if (!o) return 0;
  NimbusGsRecord r = { NGS_VRAM_IMAGE, 0, rec_extra }; NimbusGsVramImage vi = { 0, VRAM_BYTES, h.blob_bytes, 0 };
  memcpy(o + sizeof h, &r, sizeof r); memcpy(o + sizeof h + sizeof r, &vi, sizeof vi);
  memcpy(o + sizeof h + rec_extra, g_out + sizeof h, h.record_bytes);
  memcpy(o + blob_off, g_out + h.blob_offset, h.blob_bytes);
  memcpy(o + blob_off + h.blob_bytes, vram, VRAM_BYTES);
  h.version = NIMBUS_GS_STREAM_VERSION_2; h.record_bytes = rec_bytes; h.record_count += 1; h.blob_offset = blob_off; h.blob_bytes = blob_bytes; h.total_bytes = total;
  memcpy(o, &h, sizeof h);
  const int ok = fwrite(o, 1, total, f) == total; free(o); return ok;
}

static void setup_ctx(void) {
  ad_begin();
  ad_w(0x4C, (10ull << 16));                       /* FRAME_1 FBP 0 FBW 10 CT32 */
  ad_w(0x4E, 0x8Cull | (1ull << 24));              /* ZBUF_1 ZBP 140 Z24 */
  ad_w(0x18, 0);                                   /* XYOFFSET_1 */
  ad_w(0x40, 639ull << 16 | 447ull << 48);         /* SCISSOR_1 0..639 x 0..447 */
  ad_w(0x1A, 1);                                   /* PRMODECONT */
  ad_w(0x47, (1ull << 16) | (2ull << 17));         /* TEST_1 ZTE GEQUAL */
  ad_w(0x3B, 0x80ull | (0x80ull << 32));           /* TEXA TA0 0x80 TA1 0x80 */
  ad_w(0x46, 1);                                   /* COLCLAMP */
  ad_w(0x08, 0);                                   /* CLAMP_1 repeat */
  ad_end(0);
}

static int scene_anim(FILE* f, NimbusPs2GsCollector* col, unsigned frames) {
  const uint8_t* vram = (const uint8_t*)col;
  /* texture data (synthetic): 64x64 PSMT8 rings + 256-entry CSM1 CLUT; 32x32 PSMT4 checker + 16-entry CLUT */
  static uint8_t t8[64 * 64], t4[32 * 32 / 2]; static uint32_t clut8[256], clut4[16];
  for (int y = 0; y < 64; y++) for (int x = 0; x < 64; x++) { int dx = x - 32, dy = y - 32; t8[y * 64 + x] = (uint8_t)((int)sqrtf((float)(dx * dx + dy * dy)) * 8); }
  for (int j = 0; j < 256; j++) { /* stored position j holds logical entry csm1(j) */
    unsigned i = nimbus_gs_csm1_index((uint32_t)j);
    unsigned r = (i * 7) & 255, g = (255 - i), b = (i * 3 + 64) & 255;
    clut8[j] = r | g << 8 | b << 16 | 0x80u << 24;
  }
  for (int y = 0; y < 32; y++) for (int x = 0; x < 32; x += 2) { unsigned a = ((x >> 2) + (y >> 2)) & 1 ? 3 : 12, b = (((x + 1) >> 2) + (y >> 2)) & 1 ? 3 : 12; t4[(y * 32 + x) / 2] = (uint8_t)(a | b << 4); }
  for (int i = 0; i < 16; i++) clut4[i] = (unsigned)(i * 16) | (unsigned)(255 - i * 16) << 8 | 0x40u << 16 | 0x80u << 24;
  const unsigned TBP8 = 280 * 32, CBP8 = 300 * 32, TBP4 = 302 * 32, CBP4 = 304 * 32, CT16P = 310; /* blocks / pages */
  for (unsigned fr = 0; fr < frames; fr++) {
    nimbus_ps2_gs_reset(col); q = 0;
    setup_ctx();
    upload(TBP8, 2, 0x13, 0, 0, 64, 64, t8, sizeof t8);
    upload(CBP8, 1, 0x00, 0, 0, 16, 16, clut8, sizeof clut8);
    upload(TBP4, 2, 0x14, 0, 0, 32, 32, t4, sizeof t4);
    upload(CBP4, 1, 0x00, 0, 0, 8, 2, clut4, sizeof clut4);
    const float t = (float)fr / 60.0f;
    ad_begin();
    /* clear: full-screen sprite, Z ALWAYS, z 0 */
    ad_w(0x47, (1ull << 16) | (1ull << 17));
    ad_w(0x00, 6); ad_w(0x01, rgbaq(16, 24, 48, 0x80)); ad_w(0x05, xyz(0, 0, 0)); ad_w(0x05, xyz(640, 448, 0));
    ad_w(0x47, (1ull << 16) | (2ull << 17));
    /* Gouraud triangle, rotating */
    ad_w(0x00, 3 | 8);
    for (int k = 0; k < 3; k++) {
      float a = t * 1.5f + (float)k * 2.0943951f;
      ad_w(0x01, rgbaq(k == 0 ? 255 : 0, k == 1 ? 255 : 0, k == 2 ? 255 : 0, 0x80));
      ad_w(0x05, xyz(160 + 110 * cosf(a), 224 + 110 * sinf(a), 0x1000));
    }
    /* PSMT8 + CSM1 CLUT textured sprite (FST UV), modulate, moving */
    ad_w(0x06, (uint64_t)TBP8 | (2ull << 14) | (0x13ull << 20) | (6ull << 26) | (6ull << 30) | (1ull << 34) | (0ull << 35) | ((uint64_t)CBP8 << 37) | (1ull << 61));
    ad_w(0x00, 6 | 16 | 256);
    { float x0 = 330 + 60 * sinf(t), y0 = 40;
      ad_w(0x01, rgbaq(128, 128, 128, 0x80)); ad_w(0x03, uv(0, 0)); ad_w(0x05, xyz(x0, y0, 0x2000));
      ad_w(0x03, uv(64, 64)); ad_w(0x05, xyz(x0 + 192, y0 + 192, 0x2000)); }
    /* PSMT4 strip (FST UV), decal, region repeat on U */
    ad_w(0x06, (uint64_t)TBP4 | (2ull << 14) | (0x14ull << 20) | (5ull << 26) | (5ull << 30) | (1ull << 34) | (1ull << 35) | ((uint64_t)CBP4 << 37) | (1ull << 61));
    ad_w(0x00, 4 | 16 | 256);
    for (int k = 0; k < 4; k++) { float x = 40 + (k >> 1) * 240, y = 300 + (k & 1) * 120; ad_w(0x03, uv((float)((k >> 1) * 96) + t * 16, (float)((k & 1) * 32))); ad_w(0x05, xyz(x, y, 0x1800)); }
    /* Z test: far big triangle then a near one; then a far one that must be hidden */
    ad_w(0x00, 3);
    ad_w(0x01, rgbaq(200, 200, 40, 0x80)); ad_w(0x05, xyz(420, 260, 0x3000)); ad_w(0x05, xyz(620, 260, 0x3000)); ad_w(0x05, xyz(520, 430, 0x3000));
    ad_w(0x01, rgbaq(40, 40, 40, 0x80)); ad_w(0x05, xyz(440, 300, 0x0100)); ad_w(0x05, xyz(600, 300, 0x0100)); ad_w(0x05, xyz(520, 400, 0x0100));
    /* alpha blend (Cs-Cd)*As+Cd, As = 0x40, moving across the screen */
    ad_w(0x42, 0ull | (1ull << 2) | (0ull << 4) | (1ull << 6));
    ad_w(0x00, 6 | 64);
    { float x0 = 20 + fmodf(t * 120.0f, 560.0f);
      ad_w(0x01, rgbaq(255, 255, 255, 0x40)); ad_w(0x05, xyz(x0, 180, 0x4000)); ad_w(0x05, xyz(x0 + 60, 290, 0x4000)); }
    /* lines (linestrip) with Gouraud */
    ad_w(0x00, 2 | 8);
    for (int k = 0; k < 6; k++) { ad_w(0x01, rgbaq(255, (unsigned)(k * 40), 0, 0x80)); ad_w(0x05, xyz(20 + k * 40, 20 + (k & 1) * 30, 0x5000)); }
    /* fogged sprite: fog 0x40 toward FOGCOL magenta */
    ad_w(0x3D, 0xFF00FFull);
    ad_w(0x00, 6 | 32);
    ad_w(0x01, rgbaq(0, 160, 255, 0x80)); ad_w(0x04, xyz(560, 20, 0x5000) | (0x40ull << 56)); ad_w(0x04, xyz(630, 120, 0x5000) | (0x40ull << 56));
    /* CT16 render target at page CT16P: draw a gradient sprite into it (context 1 FRAME switch), then sample it back as PSMCT16 */
    ad_w(0x4C, (uint64_t)CT16P | (1ull << 16) | (2ull << 24));
    ad_w(0x47, 0);
    ad_w(0x00, 3 | 8);
    ad_w(0x01, rgbaq(255, 0, 0, 0x80)); ad_w(0x05, xyz(0, 0, 0)); ad_w(0x01, rgbaq(0, 255, 0, 0x80)); ad_w(0x05, xyz(64, 0, 0)); ad_w(0x01, rgbaq(0, 0, 255, 0x80)); ad_w(0x05, xyz(0, 64, 0));
    ad_w(0x01, rgbaq(255, 255, 0, 0x80)); ad_w(0x05, xyz(64, 64, 0));
    ad_w(0x4C, (10ull << 16));
    ad_w(0x47, (1ull << 16) | (1ull << 17));
    ad_w(0x06, (uint64_t)(CT16P * 32) | (1ull << 14) | (0x02ull << 20) | (6ull << 26) | (6ull << 30) | (1ull << 34) | (1ull << 35));
    ad_w(0x00, 6 | 16 | 256);
    ad_w(0x01, rgbaq(128, 128, 128, 0x80)); ad_w(0x03, uv(0, 0)); ad_w(0x05, xyz(300, 300, 0x6000)); ad_w(0x03, uv(64, 64)); ad_w(0x05, xyz(396, 396, 0x6000));
    ad_end(1);
    nimbus_ps2_gif_submit(col, P, q, 3);
    if (!emit(f, col, vram, fr + 1)) return 0;
  }
  return 1;
}

static int scene_raster(FILE* f, NimbusPs2GsCollector* col) {
  /* verbatim inputs of specs/tests/gs_raster_test.c */
  nimbus_ps2_gs_reset(col);
  uint8_t* vram = (uint8_t*)col;
  uint32_t csm1_phys = nimbus_gs_csm1_index(10u);
  uint32_t clut_addr = nimbus_gs_addr_ct32(0x3000u, 1u, csm1_phys & 15u, csm1_phys >> 4);
  uint32_t clut_color = 0x8000FF80u; memcpy(vram + clut_addr, &clut_color, 4);
  for (uint32_t y = 16; y < 24; y++) for (uint32_t x = 16; x < 24; x++) {
    /* NOTE: the specs test writes the ID bytes with the PSMCT32 table; gscore reads PSMT8H through the same table, so it lines up. */
    uint32_t za = nimbus_gs_addr_ct32(0x1C00u, 10u, x, y); uint32_t zw = (10u << 24) | 0x0000100u; memcpy(vram + za, &zw, 4);
  }
  q = 0;
  P[q].u64[0] = 17ull | (1ull << 15) | (1ull << 60); P[q].u64[1] = 0xE; q++;
  ad(0x40, 639ull << 16 | 447ull << 48);   /* SCISSOR_1 (added: the specs test left it 0 = pixel (0,0) only on hardware) */
  ad(0x4C, 10ull << 16); ad(0x4E, 0xE0ull | (1ull << 24)); ad(0x18, 0); ad(0x1A, 1); ad(0x47, (1ull << 16) | (2ull << 17));
  ad(0x00, 3); ad(0x01, 0x80402010ull | (0x3F800000ull << 32));
  ad(0x05, (16ull * 16) | ((16ull * 16) << 16) | (0x500ull << 32)); ad(0x05, (28ull * 16) | ((16ull * 16) << 16) | (0x500ull << 32)); ad(0x05, (16ull * 16) | ((28ull * 16) << 16) | (0x500ull << 32));
  ad(0x06, 0x1C00ull | (10ull << 14) | (0x1Bull << 20) | (6ull << 26) | (6ull << 30) | (1ull << 34) | (1ull << 35) | (0x3000ull << 37) | (1ull << 61));
  ad(0x00, 0x116); ad(0x03, (16ull * 16) | ((16ull * 16) << 16)); ad(0x04, (16ull * 16) | ((16ull * 16) << 16) | (0x600ull << 32));
  ad(0x03, (20ull * 16) | ((20ull * 16) << 16)); ad(0x04, (20ull * 16) | ((20ull * 16) << 16) | (0x600ull << 32));
  nimbus_ps2_gif_submit(col, P, q, 3);
  return emit(f, col, vram, 1);
}

int main(int argc, char** argv) {
  if (argc < 3) { fprintf(stderr, "usage: gs_proto_frames raster|anim OUT.ngsf [frames]\n"); return 2; }
  NimbusPs2GsCollector* col = calloc(1, 12u * 1024u * 1024u); if (!col) return 1;
  FILE* f = fopen(argv[2], "wb"); if (!f) { perror(argv[2]); return 1; }
  int ok = !strcmp(argv[1], "raster") ? scene_raster(f, col) : !strcmp(argv[1], "anim") ? scene_anim(f, col, argc > 3 ? (unsigned)atoi(argv[3]) : 120) : 0;
  fclose(f); free(col); free(g_out);
  if (!ok) { fprintf(stderr, "gs_proto_frames: failed\n"); return 1; }
  printf("gs_proto_frames: wrote %s\n", argv[2]);
  return 0;
}
