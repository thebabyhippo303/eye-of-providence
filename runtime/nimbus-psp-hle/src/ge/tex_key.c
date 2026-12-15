// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// Canonical texture keys (KEYS-V2). See include/nimbus_ge_texkey.h for the design.
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "nimbus_ge_texkey.h"
#include "nimbus_ge_texdec.h"
#include "nimbus_ge_decoder.h"
#include "ge_xxh64.h"

/* ---------------------------------------------------------------- static index */
typedef struct { uint64_t hash; uint16_t w, h; uint8_t psm, sw, used, pad; } IdxEnt;
typedef struct { uint16_t w, h; uint8_t psm, sw; } Shape;
struct NgeTexKeyIndex { IdxEnt* tab; size_t cap, n; Shape* shapes; size_t nsh, capsh; int dirty; uint32_t gen; };

static uint64_t ihash(unsigned psm, int sw, unsigned w, unsigned h, uint64_t th) {
  uint64_t x = th ^ ((uint64_t)w << 40) ^ ((uint64_t)h << 20) ^ ((uint64_t)psm << 8) ^ (uint64_t)(sw & 1);
  x ^= x >> 33; x *= 0xff51afd7ed558ccdull; x ^= x >> 33; return x;
}
NgeTexKeyIndex* nge_texkey_index_new(void) { return (NgeTexKeyIndex*)calloc(1, sizeof(NgeTexKeyIndex)); }
void nge_texkey_index_free(NgeTexKeyIndex* x) { if (x) { free(x->tab); free(x->shapes); free(x); } }
size_t nge_texkey_index_count(const NgeTexKeyIndex* x) { return x ? x->n : 0; }
static int idx_find(const NgeTexKeyIndex* x, unsigned psm, int sw, unsigned w, unsigned h, uint64_t th) {
  if (!x->cap) return 0;
  for (size_t i = ihash(psm, sw, w, h, th) & (x->cap - 1);; i = (i + 1) & (x->cap - 1)) {
    const IdxEnt* e = &x->tab[i]; if (!e->used) return 0;
    if (e->hash == th && e->w == w && e->h == h && e->psm == psm && e->sw == (sw & 1)) return 1;
  }
}
static int idx_grow(NgeTexKeyIndex* x) {
  size_t nc = x->cap ? x->cap * 2 : 1024; IdxEnt* nt = (IdxEnt*)calloc(nc, sizeof *nt); if (!nt) return 0;
  for (size_t i = 0; i < x->cap; i++) if (x->tab[i].used) { const IdxEnt* e = &x->tab[i];
    size_t j = ihash(e->psm, e->sw, e->w, e->h, e->hash) & (nc - 1); while (nt[j].used) j = (j + 1) & (nc - 1); nt[j] = *e; }
  free(x->tab); x->tab = nt; x->cap = nc; return 1;
}
int nge_texkey_index_add(NgeTexKeyIndex* x, unsigned psm, int sw, unsigned w, unsigned h, uint64_t th) {
  if (!x || psm > 10 || !w || !h || w > 2048 || h > 2048) return 0;
  if (idx_find(x, psm, sw, w, h, th)) return 0;
  if ((x->n + 1) * 2 > x->cap && !idx_grow(x)) return 0;
  size_t i = ihash(psm, sw, w, h, th) & (x->cap - 1); while (x->tab[i].used) i = (i + 1) & (x->cap - 1);
  x->tab[i] = (IdxEnt){th, (uint16_t)w, (uint16_t)h, (uint8_t)psm, (uint8_t)(sw & 1), 1, 0}; x->n++;
  if (x->nsh == x->capsh) { size_t nc = x->capsh ? x->capsh * 2 : 256; Shape* s = (Shape*)realloc(x->shapes, nc * sizeof *s); if (!s) return 1; x->shapes = s; x->capsh = nc; }
  x->shapes[x->nsh++] = (Shape){(uint16_t)w, (uint16_t)h, (uint8_t)psm, (uint8_t)(sw & 1)}; x->dirty = 1; x->gen++;
  return 1;
}
static int shape_cmp(const void* a, const void* b) {
  const Shape *p = (const Shape*)a, *q = (const Shape*)b;
  if (p->psm != q->psm) return (int)p->psm - q->psm; if (p->sw != q->sw) return (int)p->sw - q->sw;
  if (p->w != q->w) return (int)p->w - q->w; return (int)p->h - q->h;
}
static void idx_finalize(NgeTexKeyIndex* x) {   /* lazily sort + unique the shape list (mutable cache of a logically const index) */
  if (!x->dirty) return; qsort(x->shapes, x->nsh, sizeof(Shape), shape_cmp);
  size_t o = 0; for (size_t i = 0; i < x->nsh; i++) if (!o || shape_cmp(&x->shapes[o - 1], &x->shapes[i])) x->shapes[o++] = x->shapes[i];
  x->nsh = o; x->dirty = 0;
}
static int hexv(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; }
static int parse16(const char* p, uint64_t* v) { uint64_t r = 0; for (int i = 0; i < 16; i++) { int d = hexv(p[i]); if (d < 0) return 0; r = r << 4 | (uint64_t)d; } *v = r; return 1; }
int nge_texkey_index_add_name(NgeTexKeyIndex* x, const char* name) {
  if (!name) return 0;
  const char* b = strrchr(name, '/'); const char* b2 = strrchr(name, '\\'); if (b2 > b) b = b2; name = b ? b + 1 : name;
  if (strncmp(name, "tex1_", 5)) return 0;
  const char* p = name + 5; char* e; unsigned long w = strtoul(p, &e, 10); if (e == p || *e != 'x') return 0;
  p = e + 1; unsigned long h = strtoul(p, &e, 10); if (e == p || *e != '_') return 0;
  p = e + 1; uint64_t th; if (!parse16(p, &th)) return 0; p += 16; if (*p != '_') return 0; p++;
  if (strlen(p) >= 17 && p[16] == '_') { uint64_t c; if (!parse16(p, &c)) return 0; p += 17; }
  unsigned long psm = strtoul(p, &e, 10); if (e == p) return 0; int sw = 0; if (*e == 's') { sw = 1; e++; }
  if (*e && strcmp(e, ".png") && strcmp(e, ".webp")) return 0;   /* Android packs hold.webp (+.png fallbacks); rejecting.webp left them out of the static index (cropped text, wrong palette variants) */
  return nge_texkey_index_add(x, (unsigned)psm, sw, (unsigned)w, (unsigned)h, th);
}

/* ---------------------------------------------------------------- cache */
typedef struct { uint64_t version, texels; uint32_t addr, par, hint, gen; uint16_t w, h; uint8_t cls, used; } CEnt;
#define CN 1024
struct NgeTexKeyCache { CEnt e[CN]; uint64_t hits, misses; int no_legacy; };
void nge_texkey_cache_set_legacy(NgeTexKeyCache* c, int on) { if (c) c->no_legacy = !on; }
NgeTexKeyCache* nge_texkey_cache_new(void) { return (NgeTexKeyCache*)calloc(1, sizeof(NgeTexKeyCache)); }
void nge_texkey_cache_free(NgeTexKeyCache* c) { free(c); }
void nge_texkey_cache_stats(const NgeTexKeyCache* c, uint64_t* h, uint64_t* m) { if (h) *h = c ? c->hits : 0; if (m) *m = c ? c->misses : 0; }

/* ---------------------------------------------------------------- static search */
/* Memory layout of a level: swizzled rows are 16-byte-block rows (8 texel rows = one block row), stride = blocks of bufw; linear rows are stride bytes of bufw.
 * Hash unit u of a candidate image of width cw = the cw-wide part of unit u (nb blocks / row bytes) at unit offset u * stride. */
static int unit_span(unsigned psm, int sw, unsigned cw, unsigned bufw, size_t* ustride, size_t* ulen) {
  if (psm >= 8) return 0;
  size_t rbc = nge_tex_row_bytes(psm, cw), rbm = nge_tex_row_bytes(psm, bufw);
  if (sw) { *ulen = ((rbc + 15) >> 4) << 7; *ustride = ((rbm + 15) >> 4) << 7; } else { *ulen = rbc; *ustride = rbm; }
  return 1;
}
static int static_search(const NgeTexKeyIndex* x, unsigned psm, int sw, unsigned W, unsigned bufw, const uint8_t* data, size_t bytes, unsigned* ow, unsigned* oh, uint64_t* oth) {
  unsigned ws[2], nw = 0;
  if (bufw && bufw < W) { ws[nw++] = bufw; ws[nw++] = W; } else { ws[nw++] = W; if (bufw && bufw != W) ws[nw++] = bufw; }
  for (unsigned k = 0; k < nw; k++) {
    unsigned cw = ws[k]; size_t us, ul;
    if (!unit_span(psm, sw, cw, bufw ? bufw : W, &us, &ul)) return 0;
    /* candidate heights = shapes of (psm, sw, cw), ascending (binary search for the first) */
    size_t lo = 0, hi = x->nsh; Shape key = {(uint16_t)cw, 0, (uint8_t)psm, (uint8_t)(sw & 1)};
    while (lo < hi) { size_t m = (lo + hi) / 2; if (shape_cmp(&x->shapes[m], &key) < 0) lo = m + 1; else hi = m; }
    if (lo >= x->nsh || x->shapes[lo].psm != psm || x->shapes[lo].sw != (sw & 1) || x->shapes[lo].w != cw) continue;
    unsigned unit_rows = sw ? 8u : 1u; NgeXxh64 s; nge_xxh64_init(&s, 0); size_t done = 0;
    for (size_t j = lo; j < x->nsh && x->shapes[j].psm == psm && x->shapes[j].sw == (sw & 1) && x->shapes[j].w == cw; j++) {
      unsigned h = x->shapes[j].h; size_t units = (h + unit_rows - 1) / unit_rows;
      if (units > 0 && (units - 1) * us + ul > bytes) break;      /* ascending: the rest is longer */
      for (; done < units; done++) nge_xxh64_update(&s, data + done * us, ul);
      uint64_t th = nge_xxh64_digest(&s);
      if (idx_find(x, psm, sw, cw, h, th)) { *ow = cw; *oh = h; *oth = th; return 1; }
    }
  }
  return 0;
}

/* ---------------------------------------------------------------- canonical key */
static void fmt_key(NgeTexCanon* o, const NimbusGeTexture* t, unsigned w, unsigned h, uint64_t th, const uint8_t* clut, size_t cb) {
  int hc = t->psm >= 4 && t->psm <= 7; uint64_t ch = 0;
  if (hc) ch = nge_tex_hash_clut(t->psm, t->clut_psm, t->clut_shift, t->clut_mask, t->clut_start, clut, cb);
  nimbus_ge_texture_key(o->key, w, h, th, hc, ch, t->psm, t->swizzle);
}
int nge_texkey_canon(const NgeTexKeyIndex* xi, NgeTexKeyCache* cache, const NimbusGeTexture* t, const uint8_t* l0, size_t l0b,
                     const uint8_t* clut, size_t cb, const NgeTexHint* hint, NgeTexCanon* o) {
  memset(o, 0, sizeof *o);
  unsigned W = t->w[0], H = t->h[0], bufw = t->bufw[0] ? t->bufw[0] : W;
  if (!l0 || !l0b) { snprintf(o->key, sizeof o->key, "NODATA_%ux%u_%u", W, H, t->psm); o->w = (uint16_t)W; o->h = (uint16_t)H; o->cls = NGE_TK_NODATA; return o->cls; }
  int want_legacy = !cache || !cache->no_legacy;
  if (want_legacy || t->rt_id != NIMBUS_GE_NONE) nge_tex_make_key(o->legacy, t, l0, l0b, clut, cb);
  uint64_t lth = 0;
  if (t->rt_id != NIMBUS_GE_NONE) { lth = nge_tex_hash_texels(t->psm, W, H, bufw, t->swizzle, l0, l0b); memcpy(o->key, o->legacy, sizeof o->key); o->w = (uint16_t)W; o->h = (uint16_t)H; o->texels = lth; o->cls = NGE_TK_FB; o->same_as_legacy = 1; return o->cls; }
  NgeTexKeyIndex* x = (NgeTexKeyIndex*)xi; if (x) idx_finalize(x);
  uint32_t hv = hint ? ((uint32_t)hint->u << 16 | hint->v) : 0;
  uint32_t par = (uint32_t)(t->psm | t->swizzle << 4 | W << 8 | (uint32_t)(H >> 1) << 20) ^ (bufw * 0x9E3779B1u);
  uint32_t gen = x ? x->gen + 1u : 0;
  CEnt* ce = NULL;
  if (cache) { size_t slot = ((t->addr[0] * 0x9E3779B1u) ^ (uint32_t)(t->version >> 7) ^ (uint32_t)t->version ^ par) % CN; ce = &cache->e[slot];
    if (ce->used && ce->addr == t->addr[0] && ce->version == t->version && ce->par == par && ce->hint == hv && ce->gen == gen && ce->h && W == t->w[0]) {
      cache->hits++; o->w = ce->w; o->h = ce->h; o->texels = ce->texels; o->cls = ce->cls; fmt_key(o, t, o->w, o->h, o->texels, clut, cb); o->same_as_legacy = want_legacy && !strcmp(o->key, o->legacy); return o->cls; } }
  unsigned cw = 0, ch = 0; uint64_t th = 0; int cls;
  if (x && x->n && static_search(x, t->psm, t->swizzle, W, bufw, l0, l0b, &cw, &ch, &th)) cls = NGE_TK_STATIC;
  else {
    /* runtime-only: tight width (bufw when the image is narrower than the register and the sampled extent fits), height from the sampled extent */
    cw = W; if (bufw < W && t->psm < 8 && (!hint || !hint->u || hint->u <= bufw)) cw = bufw;
    ch = H; cls = NGE_TK_REGION;
    if (hint && hint->v && hint->v < H) { unsigned r = t->swizzle ? 8u : 1u; ch = (hint->v + r - 1) / r * r; if (ch > H) ch = H; cls = NGE_TK_UV; }
    else if (hint && hint->u && hint->v) cls = NGE_TK_UV;
    th = nge_tex_hash_texels(t->psm, cw, ch, bufw, t->swizzle, l0, l0b);
    if (!th) { cw = W; ch = H; th = nge_tex_hash_texels(t->psm, W, H, bufw, t->swizzle, l0, l0b); }
  }
  o->w = (uint16_t)cw; o->h = (uint16_t)ch; o->texels = th; o->cls = (uint8_t)cls;
  fmt_key(o, t, cw, ch, th, clut, cb); o->same_as_legacy = want_legacy && !strcmp(o->key, o->legacy);
  if (ce) { cache->misses++; *ce = (CEnt){t->version, th, t->addr[0], par, hv, gen, (uint16_t)cw, (uint16_t)ch, (uint8_t)cls, 1}; }
  return cls;
}

/* ---------------------------------------------------------------- UV extents + frame table */
size_t nge_texkey_frame_hints(const NimbusGeFrameHeader* f, NgeTexHint* out, size_t cap) {
  if (out && cap) memset(out, 0, cap * sizeof *out);
  const uint8_t* base = (const uint8_t*)f; const uint8_t* p = base + f->header_bytes; const uint8_t* e = p + f->record_bytes;
  const NimbusGeState* st = NULL; size_t ntex = 0;
  uint16_t tw[4096], th_[4096]; memset(tw, 0, sizeof tw); memset(th_, 0, sizeof th_);   /* register size per id (first 256 ids; larger ids unhinted) */
  for (const uint8_t* q = p; q + sizeof(NimbusGeRecord) <= e;) {
    const NimbusGeRecord* r = (const NimbusGeRecord*)q; const uint8_t* d = q + sizeof *r;
    if (r->kind == NGE_STATE && r->bytes >= sizeof(NimbusGeState)) st = (const NimbusGeState*)d;
    else if (r->kind == NGE_TEXTURE && r->bytes >= sizeof(NimbusGeTexture)) { const NimbusGeTexture* t = (const NimbusGeTexture*)d; ntex++; if (t->id < 4096) { tw[t->id] = t->w[0]; th_[t->id] = t->h[0]; } }
    else if (r->kind == NGE_DRAW && r->bytes >= sizeof(NimbusGeDraw) && st) {
      const NimbusGeDraw* dr = (const NimbusGeDraw*)d; unsigned id = dr->texture_id;
      if (id < cap && id < 4096 && dr->kind == NGE_DRAW_PRIM && dr->vtx_bytes && (st->reg[0x1E] & 3) == 0 && tw[id]) {
        NgeVtxLayout L; if (!nge_vtx_layout(dr->vtype, &L) && L.tfmt && L.size) {
          float su = 1, sv = 1, ou = 0, ov = 0;
          if (!L.through) { su = nge_ge_float(st->reg[0x48]); sv = nge_ge_float(st->reg[0x49]); ou = nge_ge_float(st->reg[0x4A]); ov = nge_ge_float(st->reg[0x4B]); }
          const uint8_t* vb = base + dr->vtx_blob_off; size_t nv = dr->vtx_bytes / L.total; float mu = 0, mv = 0;
          for (size_t i = 0; i < nv; i++) { NgeVertex v; nge_vtx_decode(&L, vb + i * L.total, &v);
            float u = L.through ? v.uv[0] : (v.uv[0] * su + ou) * tw[id], w = L.through ? v.uv[1] : (v.uv[1] * sv + ov) * th_[id];
            if (u > mu) mu = u; if (w > mv) mv = w; }
          if (!(mu >= 0) || !(mv >= 0) || mu > 4096 || mv > 4096) mu = mv = 0;
          unsigned iu = (unsigned)(mu - 0.001f), iv = (unsigned)(mv - 0.001f); if ((float)iu < mu - 0.001f) iu++; if ((float)iv < mv - 0.001f) iv++;
          if (iu > out[id].u) out[id].u = (uint16_t)iu; if (iv > out[id].v) out[id].v = (uint16_t)iv;
        }
      }
    }
    q += sizeof *r + ((r->bytes + 7u) & ~7u);
  }
  return ntex;
}
size_t nge_texkey_frame_table(const NimbusGeFrameHeader* f, const NgeTexKeyIndex* idx, NgeTexKeyCache* cache, NgeTexKeyRow* rows, size_t cap) {
  NgeTexHint hints[4096]; nge_texkey_frame_hints(f, hints, 4096);
  const uint8_t* base = (const uint8_t*)f; const uint8_t* p = base + f->header_bytes; const uint8_t* e = p + f->record_bytes; size_t n = 0;
  for (const uint8_t* q = p; q + sizeof(NimbusGeRecord) <= e && n < cap;) {
    const NimbusGeRecord* r = (const NimbusGeRecord*)q; const uint8_t* d = q + sizeof *r;
    if (r->kind == NGE_TEXTURE && r->bytes >= sizeof(NimbusGeTexture)) { const NimbusGeTexture* t = (const NimbusGeTexture*)d;
      if (!(t->flags & NGE_TEX_TRANSFER_SOURCE)) {
        const uint8_t* l0 = t->level_blob_bytes[0] ? base + t->level_blob_off[0] : NULL; const uint8_t* cl = t->clut_blob_bytes ? base + t->clut_blob_off : NULL;
        rows[n].id = t->id; nge_texkey_canon(idx, cache, t, l0, t->level_blob_bytes[0], cl, t->clut_blob_bytes, t->id < 4096 ? &hints[t->id] : NULL, &rows[n].c); n++; } }
    q += sizeof *r + ((r->bytes + 7u) & ~7u);
  }
  return n;
}
