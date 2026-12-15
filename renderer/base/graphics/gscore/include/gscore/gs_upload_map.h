// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Block-address mapping between GS buffers (2026-11-08, direct-to-GPU gscore). Two buffers of one PSM *layout class* put a pixel at the same place
// inside a block, so a texture pixel (u,v) is the upload pixel (X,Y) of the same block address. Only page / block sizes and the 32-entry block arrangement
// per class are needed: no pixel swizzle and no copy of GS memory. C-compatible, header-only, shared by the
// collector (runtime/nimbus-ps2-hle) and the renderer (graphics/gscore).
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* layout classes: 0 invalid, 1 CT32-like (CT32 CT24 T8H T4HL T4HH), 2 Z32-like (Z32 Z24), 3 CT16, 4 CT16S, 5 Z16, 6 Z16S, 7 T8, 8 T4 */
static inline uint32_t gsu_class(uint32_t psm) {
  switch (psm) {
    case 0x00: case 0x01: case 0x1B: case 0x24: case 0x2C: return 1;
    case 0x30: case 0x31: return 2;
    case 0x02: return 3; case 0x0A: return 4; case 0x32: return 5; case 0x3A: return 6;
    case 0x13: return 7; case 0x14: return 8;
    default: return 0;
  }
}
static inline uint32_t gsu_pw(uint32_t cls) { return cls == 7 || cls == 8 ? 128u : 64u; }
static inline uint32_t gsu_ph(uint32_t cls) { return cls == 1 || cls == 2 ? 32u : cls == 8 ? 128u : 64u; }
/* bits per pixel of the IMAGE payload for a destination PSM (CT24 packs 3 bytes per pixel, T8H 8 bits, T4HL/T4HH 4 bits) */
static inline uint32_t gsu_bits(uint32_t psm) {
  switch (psm) {
    case 0x00: case 0x30: return 32; case 0x01: case 0x31: return 24; case 0x02: case 0x0A: case 0x32: case 0x3A: return 16;
    case 0x13: case 0x1B: return 8; case 0x14: case 0x24: case 0x2C: return 4; default: return 0;
  }
}
static inline uint32_t gsu_ppr(uint32_t bw, uint32_t cls) { return (bw * 64u) / gsu_pw(cls); }   /* pages per row; 0 for a T8/T4 buffer of width 1, as hardware: one page column */
/* raw pixel value at buffer coordinates (X,Y) of an upload (dest PSM `dpsm`, rect x,y,w,h, `data`); returns 0 when outside the rect */
static inline int gsu_fetch(const uint8_t* data, uint32_t dpsm, uint32_t ux, uint32_t uy, uint32_t uw, uint32_t uh, uint32_t X, uint32_t Y, uint32_t* out) {
  if (X < ux || Y < uy || X >= ux + uw || Y >= uy + uh) return 0;
  const uint64_t n = (uint64_t)(Y - uy) * uw + (X - ux);
  switch (gsu_bits(dpsm)) {
    case 32: { const uint8_t* p = data + n * 4; *out = (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; return 1; }
    case 24: { const uint8_t* p = data + n * 3; *out = (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16; return 1; }
    case 16: { const uint8_t* p = data + n * 2; *out = (uint32_t)p[0] | (uint32_t)p[1] << 8; return 1; }
    case 8:  *out = data[n]; return 1;
    case 4:  *out = (data[n >> 1] >> ((n & 1u) * 4u)) & 15u; return 1;
    default: return 0;
  }
}
/* Block arrangement inside a page per layout class (row, col -> block number 0..31, row-major) and its inverse (block -> row << 4 | col). */
static const uint8_t gsu_blk[8][32] = {
  {0,1,4,5,16,17,20,21,2,3,6,7,18,19,22,23,8,9,12,13,24,25,28,29,10,11,14,15,26,27,30,31},
  {24,25,28,29,8,9,12,13,26,27,30,31,10,11,14,15,16,17,20,21,0,1,4,5,18,19,22,23,2,3,6,7},
  {0,2,8,10,1,3,9,11,4,6,12,14,5,7,13,15,16,18,24,26,17,19,25,27,20,22,28,30,21,23,29,31},
  {0,2,16,18,1,3,17,19,8,10,24,26,9,11,25,27,4,6,20,22,5,7,21,23,12,14,28,30,13,15,29,31},
  {24,26,16,18,25,27,17,19,28,30,20,22,29,31,21,23,8,10,0,2,9,11,1,3,12,14,4,6,13,15,5,7},
  {24,26,8,10,25,27,9,11,16,18,0,2,17,19,1,3,28,30,12,14,29,31,13,15,20,22,4,6,21,23,5,7},
  {0,1,4,5,16,17,20,21,2,3,6,7,18,19,22,23,8,9,12,13,24,25,28,29,10,11,14,15,26,27,30,31},
  {0,2,8,10,1,3,9,11,4,6,12,14,5,7,13,15,16,18,24,26,17,19,25,27,20,22,28,30,21,23,29,31}
};
static const uint8_t gsu_iblk[8][32] = {
  {0,1,16,17,2,3,18,19,32,33,48,49,34,35,50,51,4,5,20,21,6,7,22,23,36,37,52,53,38,39,54,55},
  {36,37,52,53,38,39,54,55,4,5,20,21,6,7,22,23,32,33,48,49,34,35,50,51,0,1,16,17,2,3,18,19},
  {0,16,1,17,32,48,33,49,2,18,3,19,34,50,35,51,64,80,65,81,96,112,97,113,66,82,67,83,98,114,99,115},
  {0,16,1,17,64,80,65,81,32,48,33,49,96,112,97,113,2,18,3,19,66,82,67,83,34,50,35,51,98,114,99,115},
  {66,82,67,83,98,114,99,115,64,80,65,81,96,112,97,113,2,18,3,19,34,50,35,51,0,16,1,17,32,48,33,49},
  {34,50,35,51,98,114,99,115,2,18,3,19,66,82,67,83,32,48,33,49,96,112,97,113,0,16,1,17,64,80,65,81},
  {0,1,16,17,2,3,18,19,32,33,48,49,34,35,50,51,4,5,20,21,6,7,22,23,36,37,52,53,38,39,54,55},
  {0,16,1,17,32,48,33,49,2,18,3,19,34,50,35,51,64,80,65,81,96,112,97,113,66,82,67,83,98,114,99,115}
};
static inline uint32_t gsu_bwpx(uint32_t cls) { return cls == 8 ? 32u : (cls == 7 || (cls >= 3 && cls <= 6)) ? 16u : 8u; }   /* block width in pixels */
static inline uint32_t gsu_bhpx(uint32_t cls) { return (cls == 7 || cls == 8) ? 16u : 8u; }                                      /* block height in pixels */
/* Block address of pixel (u,v) of buffer (bp, bw): bp + page * 32 + arrangement[row][col], the GS address formula. */
static inline uint32_t gsu_block(uint32_t bp, uint32_t bw, uint32_t cls, uint32_t u, uint32_t v) {
  const uint32_t pw = gsu_pw(cls), ph = gsu_ph(cls), bwp = gsu_bwpx(cls), bhp = gsu_bhpx(cls), cols = pw / bwp;
  return bp + (u / pw + (v / ph) * gsu_ppr(bw, cls)) * 32u + gsu_blk[cls - 1][((v % ph) / bhp) * cols + (u % pw) / bwp];
}
/* Texture pixel (u,v) of buffer (tbp, tbw, tcls) -> buffer coordinates (X,Y) of the same memory cell in a buffer at (dbp, dbw, ucls). 1 on success.
 * Inside a block the pixel layout depends only on the class, so a block-accurate inverse is exact for any base address, aligned to a page or not. */
static inline int gsu_map(uint32_t tbp, uint32_t tbw, uint32_t tcls, uint32_t dbp, uint32_t dbw, uint32_t ucls, uint32_t u, uint32_t v, uint32_t* X, uint32_t* Y) {
  if (tcls != ucls || !tcls) return 0;
  const uint32_t a = gsu_block(tbp, tbw, tcls, u, v); if (a < dbp) return 0;
  const uint32_t d = a - dbp, q = d / 32u, rc = gsu_iblk[ucls - 1][d % 32u], ppr = gsu_ppr(dbw, ucls), bwp = gsu_bwpx(ucls), bhp = gsu_bhpx(ucls);
  const uint32_t px = ppr ? q % ppr : q, py = ppr ? q / ppr : 0u;
  *X = px * gsu_pw(ucls) + (rc & 15u) * bwp + u % bwp;
  *Y = py * gsu_ph(ucls) + (rc >> 4) * bhp + v % bhp;
  return 1;
}
#ifdef __cplusplus
}
#endif
