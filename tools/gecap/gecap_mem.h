// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Sparse 4 KB page store shared by the .gecap writer and replay memory.
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#define GM_PAGE 4096u
typedef struct GmPage { uint32_t addr; uint8_t used; uint8_t data[GM_PAGE]; } GmPage;
typedef struct GmStore { GmPage** slots; uint32_t cap, n; } GmStore;
static inline uint32_t gm_hash(uint32_t a) { a >>= 12; a *= 2654435761u; return a ^ (a >> 15); }
static inline void gm_clear(GmStore* s) { for (uint32_t i = 0; i < s->cap; i++) { free(s->slots[i]); s->slots[i] = NULL; } s->n = 0; }
static inline void gm_free(GmStore* s) { gm_clear(s); free(s->slots); s->slots = NULL; s->cap = 0; }
static inline GmPage* gm_find(const GmStore* s, uint32_t addr) {
  if (!s->cap) return NULL; addr &= ~(GM_PAGE - 1);
  for (uint32_t i = gm_hash(addr) & (s->cap - 1);; i = (i + 1) & (s->cap - 1)) { if (!s->slots[i]) return NULL; if (s->slots[i]->addr == addr) return s->slots[i]; }
}
static inline GmPage* gm_put(GmStore* s, uint32_t addr, const void* data) {
  addr &= ~(GM_PAGE - 1); GmPage* p = gm_find(s, addr);
  if (!p) {
    if ((s->n + 1) * 2 > s->cap) {
      uint32_t nc = s->cap ? s->cap * 2 : 256; GmPage** ns = (GmPage**)calloc(nc, sizeof *ns); if (!ns) return NULL;
      for (uint32_t i = 0; i < s->cap; i++) if (s->slots[i]) { uint32_t j = gm_hash(s->slots[i]->addr) & (nc - 1); while (ns[j]) j = (j + 1) & (nc - 1); ns[j] = s->slots[i]; }
      free(s->slots); s->slots = ns; s->cap = nc;
    }
    p = (GmPage*)malloc(sizeof *p); if (!p) return NULL; p->addr = addr;
    uint32_t j = gm_hash(addr) & (s->cap - 1); while (s->slots[j]) j = (j + 1) & (s->cap - 1); s->slots[j] = p; s->n++;
  }
  memcpy(p->data, data, GM_PAGE); return p;
}
