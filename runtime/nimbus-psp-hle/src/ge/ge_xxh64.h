// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// xxHash64 written from the public algorithm description (BSD-2 algorithm, no code copied). Used for texture keys,
// page hashes and frame digests. Little-endian hosts only (every Nimbus host is).
#include <stddef.h>
#include <stdint.h>
#include <string.h>

static inline uint64_t nge_xx_rotl(uint64_t x, int r) { return (x << r) | (x >> (64 - r)); }
static inline uint64_t nge_xx_rd64(const uint8_t* p) { uint64_t v; memcpy(&v, p, 8); return v; }
static inline uint32_t nge_xx_rd32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }
#define NGE_XXP1 11400714785074694791ull
#define NGE_XXP2 14029467366897019727ull
#define NGE_XXP3 1609587929392839161ull
#define NGE_XXP4 9650029242287828579ull
#define NGE_XXP5 2870177450012600261ull
static inline uint64_t nge_xx_round(uint64_t acc, uint64_t in) { acc += in * NGE_XXP2; acc = nge_xx_rotl(acc, 31); return acc * NGE_XXP1; }
static inline uint64_t nge_xx_merge(uint64_t acc, uint64_t v) { v = nge_xx_round(0, v); acc ^= v; return acc * NGE_XXP1 + NGE_XXP4; }

typedef struct NgeXxh64 { uint64_t v[4], total; uint8_t buf[32]; uint32_t nbuf; uint64_t seed; } NgeXxh64;
static inline void nge_xxh64_init(NgeXxh64* s, uint64_t seed) {
  s->seed = seed; s->total = 0; s->nbuf = 0;
  s->v[0] = seed + NGE_XXP1 + NGE_XXP2; s->v[1] = seed + NGE_XXP2; s->v[2] = seed; s->v[3] = seed - NGE_XXP1;
}
static inline void nge_xxh64_update(NgeXxh64* s, const void* data, size_t n) {
  const uint8_t* p = (const uint8_t*)data; s->total += n;
  if (s->nbuf) {
    size_t take = 32 - s->nbuf; if (take > n) take = n;
    memcpy(s->buf + s->nbuf, p, take); s->nbuf += (uint32_t)take; p += take; n -= take;
    if (s->nbuf < 32) return;
    for (int i = 0; i < 4; i++) s->v[i] = nge_xx_round(s->v[i], nge_xx_rd64(s->buf + 8 * i));
    s->nbuf = 0;
  }
  while (n >= 32) {
    for (int i = 0; i < 4; i++) s->v[i] = nge_xx_round(s->v[i], nge_xx_rd64(p + 8 * i));
    p += 32; n -= 32;
  }
  if (n) { memcpy(s->buf, p, n); s->nbuf = (uint32_t)n; }
}
static inline uint64_t nge_xxh64_digest(const NgeXxh64* s) {
  uint64_t h;
  if (s->total >= 32) {
    h = nge_xx_rotl(s->v[0], 1) + nge_xx_rotl(s->v[1], 7) + nge_xx_rotl(s->v[2], 12) + nge_xx_rotl(s->v[3], 18);
    for (int i = 0; i < 4; i++) h = nge_xx_merge(h, s->v[i]);
  } else h = s->seed + NGE_XXP5;
  h += s->total;
  const uint8_t* p = s->buf; size_t n = s->nbuf;
  while (n >= 8) { h ^= nge_xx_round(0, nge_xx_rd64(p)); h = nge_xx_rotl(h, 27) * NGE_XXP1 + NGE_XXP4; p += 8; n -= 8; }
  if (n >= 4) { h ^= (uint64_t)nge_xx_rd32(p) * NGE_XXP1; h = nge_xx_rotl(h, 23) * NGE_XXP2 + NGE_XXP3; p += 4; n -= 4; }
  while (n) { h ^= (uint64_t)(*p++) * NGE_XXP5; h = nge_xx_rotl(h, 11) * NGE_XXP1; n--; }
  h ^= h >> 33; h *= NGE_XXP2; h ^= h >> 29; h *= NGE_XXP3; h ^= h >> 32;
  return h;
}
static inline uint64_t nge_xxh64(const void* data, size_t n, uint64_t seed) {
  NgeXxh64 s; nge_xxh64_init(&s, seed); nge_xxh64_update(&s, data, n); return nge_xxh64_digest(&s);
}
