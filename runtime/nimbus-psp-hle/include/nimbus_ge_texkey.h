// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Canonical texture keys (KEYS-V2, lane TEX-KEYS). The legacy key (nge_tex_make_key) hashes the REGISTER region of a texture (TSIZE x
// TSIZE, rows bufw apart). A game that stores a small image inside a larger texture register (portraits: 272x176 swizzled T8 inside a
// 512x256 register, bufw 272, blocks spaced 0xC000 apart) hashes the neighbouring image too, so the legacy key changes with the
// neighbour and never equals the static key (= the image's own stored size + its own texel bytes). The canonical key bounds the hash
// to the image itself:
//   1. static-resolvable: the registered index (built from the HD pack file names / static_keys.tsv) lists (psm, swizzle, W, H, texel
//      hash) of every static image. For the width candidates {bufw if bufw < W, W, bufw} and every stored height H the index knows for
//      that (psm, swizzle, width), the guest rows are hashed incrementally (one pass, a digest per candidate height) and looked up. A hit
//      gives a key identical to the static key (same hash, same CLUT hash). cls = NGE_TK_STATIC.
//   2. no static source: tight bounds from the sampled UV extent (NGE_TK_UV; runtime-only), or the register region with the tight width
//      (NGE_TK_REGION; runtime-only). Render targets: NGE_TK_FB (key = legacy key, not replaceable by art).
// Everything is a pure function of the record + its blobs + the index; a NgeTexKeyCache only memoizes per (addr, version, shape).
// The batch format is unchanged (the canonical key is computed where the renderer already builds the legacy key, or by
// nge_texkey_frame_table for tools). Cost: one pass over the used guest bytes on a cache miss, a table probe on a hit.
#include <stddef.h>
#include <stdint.h>
#include "portable_frame.h"
#ifdef __cplusplus
extern "C" {
#endif
/* Stability contract between the HD pack manifest ("keys_version"), the key tools and the renderer (games/ULUS10537/HD-RUNTIME-REQUIREMENTS.md s1).
 * Bump on ANY change of what a key hashes: CLUT range rule, swizzle in the key, width/height candidates, mip rule, CLOAD block size. 2 = KEYS-V2 (+ 32-byte CLOAD blocks, GECORE-2). */
#define NGE_KEYS_VERSION 2
enum { NGE_TK_NODATA = 0, NGE_TK_STATIC = 1, NGE_TK_UV = 2, NGE_TK_REGION = 3, NGE_TK_FB = 4 };
typedef struct NgeTexKeyIndex NgeTexKeyIndex;
typedef struct NgeTexKeyCache NgeTexKeyCache;
typedef struct NgeTexHint { uint16_t u, v; } NgeTexHint;     /* sampled extent in texels (max over the frame's draws of the texture); 0 = unknown */
typedef struct NgeTexCanon {
  char key[80];        /* canonical replacement key (what the HD resolver looks up first) */
  char legacy[80];     /* the legacy key of the same record ("" when it has no data) */
  uint64_t texels;     /* the texel hash inside key */
  uint16_t w, h;       /* canonical size */
  uint8_t cls;         /* NGE_TK_* */
  uint8_t same_as_legacy;
  uint8_t pad[2];
} NgeTexCanon;

NgeTexKeyIndex* nge_texkey_index_new(void);
void nge_texkey_index_free(NgeTexKeyIndex*);
/* Register one static image: texel hash as in nge_tex_hash_texels(psm, w, h, w, swizzle, ...). Returns 1 added, 0 duplicate/invalid. */
int nge_texkey_index_add(NgeTexKeyIndex*, unsigned psm, int swizzle, unsigned w, unsigned h, uint64_t texels);
/* Register by key / file name: "tex1_{W}x{H}_{16hex}[_{16hex}]_{psm}[s][.png]" (directory parts ignored). Returns 1 added, 0 not a key. */
int nge_texkey_index_add_name(NgeTexKeyIndex*, const char* name);
size_t nge_texkey_index_count(const NgeTexKeyIndex*);
NgeTexKeyCache* nge_texkey_cache_new(void);
void nge_texkey_cache_free(NgeTexKeyCache*);
/* Renderer use: nge_texkey_cache_set_legacy(c, 0) skips the legacy key (NgeTexCanon.legacy stays empty, same_as_legacy 0): a cache hit then costs one table probe + the CLUT hash. Default on (tools). */
void nge_texkey_cache_set_legacy(NgeTexKeyCache*, int on);
void nge_texkey_cache_stats(const NgeTexKeyCache*, uint64_t* hits, uint64_t* misses);

/* Canonical key of one texture record (level 0). idx/cache/hint may be NULL (no static matching / no memo / no UV bound).
 * Returns the class (also out->cls). */
int nge_texkey_canon(const NgeTexKeyIndex* idx, NgeTexKeyCache* cache, const NimbusGeTexture* t, const uint8_t* level0, size_t level0_bytes,
                     const uint8_t* clut, size_t clut_bytes, const NgeTexHint* hint, NgeTexCanon* out);
/* Sampled UV extents per texture id of a sealed frame (out[id], ids < cap). Handles UV-map-mode draws with u8/u16/f32 coords, through mode,
 * the texture scale/offset registers. Returns the number of texture records seen. */
size_t nge_texkey_frame_hints(const NimbusGeFrameHeader* f, NgeTexHint* out, size_t cap);
typedef struct NgeTexKeyRow { uint32_t id; NgeTexCanon c; } NgeTexKeyRow;
/* One row per sampled texture record of the frame (transfer sources skipped). Returns rows written (<= cap). */
size_t nge_texkey_frame_table(const NimbusGeFrameHeader* f, const NgeTexKeyIndex* idx, NgeTexKeyCache* cache, NgeTexKeyRow* rows, size_t cap);
#ifdef __cplusplus
}
#endif
