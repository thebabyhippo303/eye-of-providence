// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// PSP texture decoding library (tex_decode.c): all TPSM formats to RGBA8888, swizzle, CLUT, texture key hashing.
#include <stddef.h>
#include <stdint.h>
#include "portable_frame.h"
#include "nimbus_ge_texkey.h"   /* canonical keys (KEYS-V2) */
#ifdef __cplusplus
extern "C" {
#endif
typedef struct NgeTexDesc {
  uint8_t psm;                 /* TPSM 0..10 */
  uint8_t swizzle;
  uint8_t clut_psm;            /* CMODE bits 0-1 */
  uint8_t clut_shift, clut_mask, clut_start;   /* CMODE shift (5 bits), mask (8 bits), start (5 bits; entry offset = start*16) */
  uint16_t w, h, bufw;         /* texels; bufw = row pitch in texels */
  uint32_t clut_entries;       /* entries present in the clut buffer */
} NgeTexDesc;
/* Bytes of one level in guest memory (rows of bufw texels; swizzled rows round up to 8; DXT in 4x4 blocks). */
size_t nge_tex_level_bytes(unsigned psm, unsigned bufw, unsigned h, int swizzle);
size_t nge_tex_level_bytes_w(unsigned psm, unsigned w, unsigned bufw, unsigned h, int swizzle);   /* as above, plus the spill of a linear level whose bufw < w */
size_t nge_tex_row_bytes(unsigned psm, unsigned bufw);      /* bytes per row (DXT: per block row, 4 texel rows) */
unsigned nge_tex_bpp(unsigned psm);                         /* bits per texel (DXT1 4, DXT3/5 8) */
/* Swizzle layout: blocks of 16 bytes x 8 rows stored contiguously (128 B), blocks in row-major order across the pitch. */
void nge_tex_swizzle(uint8_t* dst, const uint8_t* src, size_t row_bytes, unsigned rows);
void nge_tex_unswizzle(uint8_t* dst, const uint8_t* src, size_t row_bytes, unsigned rows);
/* Decode level data to RGBA8888 (w*h*4 bytes, R first byte). Returns 0, or -1 for a bad descriptor / short buffers
 * (data_bytes must cover nge_tex_level_bytes; clut_bytes the loaded entries). Pure function, bounded work (w,h <= 512). */
int nge_tex_decode(uint8_t* rgba, const NgeTexDesc* d, const uint8_t* data, size_t data_bytes, const uint8_t* clut, size_t clut_bytes);
/* xxh64 of level-0 texel rows with the stride removed, stored order (swizzled blocks kept swizzled). */
uint64_t nge_tex_hash_texels(unsigned psm, unsigned w, unsigned h, unsigned bufw, int swizzle, const uint8_t* data, size_t data_bytes);
/* xxh64 of the effective palette: entries start*16 + ((i)) for i in 0..(16|256) of the loaded CLUT, in stored format. */
uint64_t nge_tex_hash_clut(unsigned psm, unsigned clut_psm, unsigned shift, unsigned mask, unsigned start, const uint8_t* clut, size_t clut_bytes);
/* Full replacement key (ADR-2 decision 7) for a texture record + its level-0 bytes and clut bytes. */
size_t nge_tex_make_key(char out[80], const NimbusGeTexture* t, const uint8_t* level0, size_t level0_bytes, const uint8_t* clut, size_t clut_bytes);
/* Palette entry -> RGBA8888 */
uint32_t nge_tex_color(unsigned fmt, uint32_t v);
#ifdef __cplusplus
}
#endif
