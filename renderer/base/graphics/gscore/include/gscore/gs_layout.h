// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only AND BSD-2-Clause
// GS local-memory addressing per storage format (2.1), shared by the console-side collector (runtime/nimbus-ps2-hle ps2_gs.c:
// a texture whose memory was written by uploads of ANOTHER pixel layout is rebuilt from them in its own format, dg_relayout) and the
// renderer (gs_hw.cpp: a draw through a 16-bit view of a 32-bit buffer is proven pixel for pixel before it is drawn as a channel move).
// Neither side keeps a copy of GS memory. Each side owns its table instance: define GSL_TABLES before including this header to name it
// (the collector's is g_gsl), define that object once, and call gsl_init() once before use. C-compatible, header-only (as gs_upload_map.h).

// The C implementation follows the original renderer swizzle logic and its reference checks.
// The block, column and word tables are copied from Play! (Source/gs/GsPixelFormats.cpp), which is
// distributed under the BSD 2-clause licence:
//   Copyright (c) 2006-2026, Jean-Philip Desjardins. All rights reserved.
//   Redistribution and use in source and binary forms, with or without modification, are permitted provided that the following
//   conditions are met: * Redistributions of source code must retain the above copyright notice, this list of conditions and the
//   following disclaimer. * Redistributions in binary form must reproduce the above copyright notice, this list of conditions and
//   the following disclaimer in the documentation and/or other materials provided with the distribution.
//   THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
//   LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE
//   AUTHOR OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
//   BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
//   CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
//   ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
// The address arithmetic around the tables is gscore's own (page = x/PW + (y/PH) * (BW*64/PW), base = BP * 256).
#pragma once
#include <stdint.h>

enum { GSL_INVALID = 0, GSL_CT32, GSL_Z32, GSL_CT16, GSL_CT16S, GSL_Z16, GSL_Z16S, GSL_T8, GSL_T4 };
static inline int gsl_storage(uint32_t psm) {
  switch (psm) {
    case 0x00: case 0x01: case 0x1B: case 0x24: case 0x2C: return GSL_CT32;
    case 0x30: case 0x31: return GSL_Z32;
    case 0x02: return GSL_CT16; case 0x0A: return GSL_CT16S; case 0x32: return GSL_Z16; case 0x3A: return GSL_Z16S;
    case 0x13: return GSL_T8; case 0x14: return GSL_T4;
    default: return GSL_INVALID;
  }
}

typedef struct GslTables {
  uint32_t ct32[32][64], z32[32][64], ct16[64][64], ct16s[64][64], z16[64][64], z16s[64][64], t8[64][128], t4[128][128];
  uint16_t ict32[2048], iz32[2048];   /* inverse of ct32 / z32: word offset in the page -> px | py << 8 */
} GslTables;
#ifndef GSL_TABLES
#define GSL_TABLES g_gsl
#endif
extern GslTables GSL_TABLES;     /* built once by gsl_init() (the collector: at ps2_gs_init), read-only afterwards */
static inline void gsl_init(void) {
  /* --- Play! GsPixelFormats.cpp tables (BSD-2, see the header comment) --- */
  static const uint8_t kBlockCT32[4][8] = {{0, 1, 4, 5, 16, 17, 20, 21}, {2, 3, 6, 7, 18, 19, 22, 23}, {8, 9, 12, 13, 24, 25, 28, 29}, {10, 11, 14, 15, 26, 27, 30, 31}};
  static const uint8_t kColCT32[2][8] = {{0, 1, 4, 5, 8, 9, 12, 13}, {2, 3, 6, 7, 10, 11, 14, 15}};
  static const uint8_t kBlockZ32[4][8] = {{24, 25, 28, 29, 8, 9, 12, 13}, {26, 27, 30, 31, 10, 11, 14, 15}, {16, 17, 20, 21, 0, 1, 4, 5}, {18, 19, 22, 23, 2, 3, 6, 7}};
  static const uint8_t kBlockCT16[8][4] = {{0, 2, 8, 10}, {1, 3, 9, 11}, {4, 6, 12, 14}, {5, 7, 13, 15}, {16, 18, 24, 26}, {17, 19, 25, 27}, {20, 22, 28, 30}, {21, 23, 29, 31}};
  static const uint8_t kBlockCT16S[8][4] = {{0, 2, 16, 18}, {1, 3, 17, 19}, {8, 10, 24, 26}, {9, 11, 25, 27}, {4, 6, 20, 22}, {5, 7, 21, 23}, {12, 14, 28, 30}, {13, 15, 29, 31}};
  static const uint8_t kBlockZ16[8][4] = {{24, 26, 16, 18}, {25, 27, 17, 19}, {28, 30, 20, 22}, {29, 31, 21, 23}, {8, 10, 0, 2}, {9, 11, 1, 3}, {12, 14, 4, 6}, {13, 15, 5, 7}};
  static const uint8_t kBlockZ16S[8][4] = {{24, 26, 8, 10}, {25, 27, 9, 11}, {16, 18, 0, 2}, {17, 19, 1, 3}, {28, 30, 12, 14}, {29, 31, 13, 15}, {20, 22, 4, 6}, {21, 23, 5, 7}};
  static const uint8_t kCol16[2][16] = {{0, 2, 8, 10, 16, 18, 24, 26, 1, 3, 9, 11, 17, 19, 25, 27}, {4, 6, 12, 14, 20, 22, 28, 30, 5, 7, 13, 15, 21, 23, 29, 31}};
  static const uint8_t kBlockT8[4][8] = {{0, 1, 4, 5, 16, 17, 20, 21}, {2, 3, 6, 7, 18, 19, 22, 23}, {8, 9, 12, 13, 24, 25, 28, 29}, {10, 11, 14, 15, 26, 27, 30, 31}};
  static const uint8_t kBlockT4[8][4] = {{0, 2, 8, 10}, {1, 3, 9, 11}, {4, 6, 12, 14}, {5, 7, 13, 15}, {16, 18, 24, 26}, {17, 19, 25, 27}, {20, 22, 28, 30}, {21, 23, 29, 31}};
  static const uint8_t kWordT8T4[2][2][8] = {{{0, 1, 4, 5, 8, 9, 12, 13}, {2, 3, 6, 7, 10, 11, 14, 15}}, {{8, 9, 12, 13, 0, 1, 4, 5}, {10, 11, 14, 15, 2, 3, 6, 7}}};
  /* --- end of Play! tables --- */
  GslTables* t = &GSL_TABLES;
  for (unsigned y = 0; y < 32; y++)
    for (unsigned x = 0; x < 64; x++) {
      const unsigned col = (y & 7u) >> 1, w = kColCT32[y & 1u][x & 7u];
      t->ct32[y][x] = kBlockCT32[y >> 3][x >> 3] * 256u + col * 64u + w * 4u;
      t->z32[y][x] = kBlockZ32[y >> 3][x >> 3] * 256u + col * 64u + w * 4u;
      t->ict32[t->ct32[y][x] >> 2] = (uint16_t)(x | y << 8); t->iz32[t->z32[y][x] >> 2] = (uint16_t)(x | y << 8);
    }
  for (unsigned y = 0; y < 64; y++)
    for (unsigned x = 0; x < 64; x++) {
      const unsigned col = (y & 7u) >> 1, hw = kCol16[y & 1u][x & 15u], in = col * 64u + hw * 2u;
      t->ct16[y][x] = kBlockCT16[y >> 3][x >> 4] * 256u + in;
      t->ct16s[y][x] = kBlockCT16S[y >> 3][x >> 4] * 256u + in;
      t->z16[y][x] = kBlockZ16[y >> 3][x >> 4] * 256u + in;
      t->z16s[y][x] = kBlockZ16S[y >> 3][x >> 4] * 256u + in;
    }
  for (unsigned y = 0; y < 64; y++)
    for (unsigned x = 0; x < 128; x++) {
      const unsigned blk = kBlockT8[y >> 4][x >> 4], bx = x & 15u, by = y & 15u, col = by >> 2;
      const unsigned table = ((by & 2u) >> 1) ^ ((y >> 2) & 1u), byte = ((bx & 8u) >> 2) + ((by & 2u) >> 1);
      t->t8[y][x] = blk * 256u + col * 64u + kWordT8T4[table][by & 1u][bx & 7u] * 4u + byte;
    }
  for (unsigned y = 0; y < 128; y++)
    for (unsigned x = 0; x < 128; x++) {
      const unsigned blk = kBlockT4[y >> 4][x >> 5], bx = x & 31u, by = y & 15u, col = by >> 2;
      const unsigned nibble = ((bx & 0x18u) + ((by & 2u) << 1)) / 4u, table = ((by & 2u) >> 1) ^ (col & 1u);
      t->t4[y][x] = (col * 64u + blk * 256u + kWordT8T4[table][by & 1u][bx & 7u] * 4u) * 2u + nibble;
    }
}
/* Byte address (NIBBLE address for T4) of pixel (x, y) of a buffer at block `bp`, width `bw` (64-pixel units), in 4 MB of GS memory.
 * 32-bit storage: the address of the 4-byte word; 16-bit: of the halfword; T8: of the byte; T4: byte * 2 + (1 = high nibble). */
static inline uint32_t gsl_addr(int s, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y) {
  const GslTables* t = &GSL_TABLES;
  const unsigned sw = (s == GSL_T8 || s == GSL_T4) ? 7u : 6u, sh = (s == GSL_CT32 || s == GSL_Z32) ? 5u : s == GSL_T4 ? 7u : 6u;
  const uint32_t ppr = (bw * 64u) >> sw;   /* T8/T4 with BW 1 -> 0 (hardware: one page column) */
  const uint32_t page = (x >> sw) + (y >> sh) * ppr;
  const uint32_t px = x & ((1u << sw) - 1u), py = y & ((1u << sh) - 1u), base = bp * 256u + page * 8192u;
  switch (s) {
    case GSL_CT32: return (base + t->ct32[py][px]) & 0x3FFFFFu;
    case GSL_Z32: return (base + t->z32[py][px]) & 0x3FFFFFu;
    case GSL_CT16: return (base + t->ct16[py][px]) & 0x3FFFFFu;
    case GSL_CT16S: return (base + t->ct16s[py][px]) & 0x3FFFFFu;
    case GSL_Z16: return (base + t->z16[py][px]) & 0x3FFFFFu;
    case GSL_Z16S: return (base + t->z16s[py][px]) & 0x3FFFFFu;
    case GSL_T8: return (base + t->t8[py][px]) & 0x3FFFFFu;
    case GSL_T4: return ((base * 2u) + t->t4[py][px]) & 0x7FFFFFu;
    default: return 0;
  }
}
static inline uint32_t gsl_byte_of(int s, uint32_t a) { return s == GSL_T4 ? a >> 1 : a; }   /* the byte an address falls in */
/* The pixel (x, y) of the 32-bit buffer (storage GSL_CT32 or GSL_Z32, block bp, width bw in 64-pixel units) whose word holds byte address a:
 * the inverse of gsl_addr. 1 = found inside the buffer's first `rows` rows. */
static inline int gsl_xy32(int s, uint32_t bp, uint32_t bw, uint32_t rows, uint32_t a, uint32_t* x, uint32_t* y) {
  const GslTables* t = &GSL_TABLES;
  if ((s != GSL_CT32 && s != GSL_Z32) || !bw || bp % 32u) return 0;   /* page-aligned buffers only */
  const uint32_t base = bp * 256u; if (a < base) return 0;
  const uint32_t d = a - base, page = d / 8192u, xy = (s == GSL_CT32 ? t->ict32 : t->iz32)[(d % 8192u) >> 2];   /* 32-bit pages are 64 wide */
  *x = (page % bw) * 64u + (xy & 255u); *y = (page / bw) * 32u + (xy >> 8); return *y < rows;
}
