// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// Vertex layout from VTYPE. Component order in memory: weights, texcoord, colour, normal, position; each component is aligned
// to its own element size, the vertex is padded to the largest alignment (NOTES-GE.md "Vertex layout": convention from the
// pspgu.h usage examples; to be confirmed against captured game lists).
#include <string.h>
#include "nimbus_ge_decoder.h"
#include "nimbus_ge_texdec.h"

static const uint8_t kEsz[4] = {0, 1, 2, 4};
static unsigned al(unsigned off, unsigned a) { return (off + a - 1) & ~(a - 1); }

int nge_vtx_layout(uint32_t vtype, NgeVtxLayout* L) {
  memset(L, 0, sizeof *L);
  L->vtype = vtype & 0xFFFFFF;
  L->tfmt = vtype & 3; L->cfmt = (vtype >> 2) & 7; L->nfmt = (vtype >> 5) & 3; L->pfmt = (vtype >> 7) & 3;
  L->wfmt = (vtype >> 9) & 3; L->idx_fmt = (vtype >> 11) & 3;
  L->nweights = L->wfmt ? (uint8_t)(((vtype >> 14) & 7) + 1) : 0;
  L->morph = (uint8_t)(((vtype >> 18) & 7) + 1);
  L->through = (vtype >> 23) & 1;
  if (L->cfmt >= 1 && L->cfmt <= 3) return 1;
  if (L->idx_fmt == 3) return 2;
  unsigned off = 0, mx = 1;
  if (L->wfmt) { unsigned a = kEsz[L->wfmt]; off = al(off, a); L->w_off = (uint16_t)off; off += a * L->nweights; if (a > mx) mx = a; }
  if (L->tfmt) { unsigned a = kEsz[L->tfmt]; off = al(off, a); L->t_off = (uint16_t)off; off += a * 2; if (a > mx) mx = a; }
  if (L->cfmt) { unsigned a = L->cfmt == 7 ? 4 : 2; off = al(off, a); L->c_off = (uint16_t)off; off += a; if (a > mx) mx = a; }
  if (L->nfmt) { unsigned a = kEsz[L->nfmt]; off = al(off, a); L->n_off = (uint16_t)off; off += a * 3; if (a > mx) mx = a; }
  if (L->pfmt) { unsigned a = kEsz[L->pfmt]; off = al(off, a); L->p_off = (uint16_t)off; off += a * 3; if (a > mx) mx = a; }
  L->align = (uint8_t)mx; L->size = (uint16_t)al(off, mx); L->total = (uint16_t)(L->size * L->morph);
  return 0;
}
static float comp(const uint8_t* p, unsigned fmt, int is_unsigned, int through) {
  switch (fmt) {
    case 1: { if (through) return is_unsigned ? (float)p[0] : (float)(int8_t)p[0]; return is_unsigned ? p[0] / 128.0f : (int8_t)p[0] / 128.0f; }
    case 2: { if (is_unsigned) { uint16_t v; memcpy(&v, p, 2); return through ? (float)v : v / 32768.0f; }
              int16_t v; memcpy(&v, p, 2); return through ? (float)v : v / 32768.0f; }
    default: { float f; memcpy(&f, p, 4); return f; }
  }
}
void nge_vtx_decode(const NgeVtxLayout* L, const uint8_t* v, NgeVertex* o) {
  memset(o, 0, sizeof *o);
  if (L->wfmt) { o->has_w = 1; for (unsigned i = 0; i < L->nweights; i++) o->w[i] = comp(v + L->w_off + i * kEsz[L->wfmt], L->wfmt, 1, 0); }
  if (L->tfmt) { o->has_uv = 1; for (unsigned i = 0; i < 2; i++) o->uv[i] = comp(v + L->t_off + i * kEsz[L->tfmt], L->tfmt, 1, L->through); }
  if (L->cfmt) { o->has_c = 1; uint32_t c; if (L->cfmt == 7) memcpy(&c, v + L->c_off, 4); else { uint16_t s; memcpy(&s, v + L->c_off, 2); c = s; }
    o->rgba = nge_color_to_abgr8888(L->cfmt - 4, c); }
  if (L->nfmt) { o->has_n = 1; for (unsigned i = 0; i < 3; i++) o->nrm[i] = comp(v + L->n_off + i * kEsz[L->nfmt], L->nfmt, 0, 0); }
  if (L->pfmt) { o->has_p = 1; for (unsigned i = 0; i < 3; i++) {
    /* through mode: s16 x/y are raw pixels, z is an unsigned 16-bit depth; 8-bit through positions are raw */
    o->pos[i] = comp(v + L->p_off + i * kEsz[L->pfmt], L->pfmt, L->through && i == 2, L->through); } }
}
float nge_ge_float(uint32_t a) { uint32_t b = a << 8; float f; memcpy(&f, &b, 4); return f; }
