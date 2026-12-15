// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#include <stdlib.h>
#include <string.h>
#include "gecap.h"
#include "gecap_mem.h"
#include "ge_xxh64.h"

typedef struct WBuf { uint8_t* p; size_t n, cap; } WBuf;
static void wb_put(WBuf* b, const void* d, size_t n) {
  if (!n) return;
  if (b->n + n > b->cap) { size_t nc = b->cap ? b->cap : 8192; while (nc < b->n + n) nc *= 2; b->p = (uint8_t*)realloc(b->p, nc); b->cap = nc; }
  memcpy(b->p + b->n, d, n); b->n += n;
}
static void wb_chunk(WBuf* b, uint32_t tag, const void* d, uint32_t n) { wb_put(b, &tag, 4); wb_put(b, &n, 4); if (n) wb_put(b, d, n); }
typedef struct VerRec { uint32_t addr, n; uint64_t ver; } VerRec;
struct GecapWriter {
  FILE* f; int wrote_header, versioned; NgeMem real; GmStore store; int wrote_opts; NgeOptions opts; int have_opts;
  WBuf head, body, pre, pending; int in_frame, have_pending;
  VerRec* vers; uint32_t nvers, capvers; const NgeDecoder* dec;
};
GecapWriter* gecap_open(const char* path) {
  GecapWriter* w = (GecapWriter*)calloc(1, sizeof *w); if (!w) return NULL;
  w->f = fopen(path, "wb"); if (!w->f) { free(w); return NULL; }
  return w;
}
void gecap_set_options(GecapWriter* w, const NgeOptions* o) { w->opts = *o; w->have_opts = 1; }
static void write_header(GecapWriter* w) {
  if (w->wrote_header) return; uint8_t h[24] = {'G','E','C','A','P','0','0','1', 1, 0, 0, 0}; h[8 + 4] = (uint8_t)(w->versioned ? 1 : 0); fwrite(h, 1, 24, w->f); w->wrote_header = 1;
}
static void flush_pending(GecapWriter* w) {
  if (!w->have_pending) { wb_put(&w->body, w->pre.p, w->pre.n); w->pre.n = 0; return; }
  wb_put(&w->body, w->pre.p, w->pre.n); w->pre.n = 0; wb_put(&w->body, w->pending.p, w->pending.n); w->pending.n = 0; w->have_pending = 0;
}
static void emit_page(GecapWriter* w, uint32_t addr, const void* data) {
  uint32_t tag = GECAP_MPAG, n = 8 + GECAP_PAGE, a = addr, sz = GECAP_PAGE; wb_put(&w->pre, &tag, 4); wb_put(&w->pre, &n, 4); wb_put(&w->pre, &a, 4); wb_put(&w->pre, &sz, 4); wb_put(&w->pre, data, GECAP_PAGE); }
static void begin_op(GecapWriter* w, uint32_t tag, const void* d, uint32_t n) {
  flush_pending(w);
  /* refresh pages the CPU changed since the last op */
  uint8_t cur[GM_PAGE];
  for (uint32_t i = 0; i < w->store.cap; i++) { GmPage* p = w->store.slots[i]; if (!p) continue;
    if (w->real.read && !w->real.read(w->real.user, p->addr, cur, GM_PAGE) && memcmp(cur, p->data, GM_PAGE)) { memcpy(p->data, cur, GM_PAGE); emit_page(w, p->addr, cur); } }
  wb_chunk(&w->pending, tag, d, n); w->have_pending = 1;
}
static int ensure_page(GecapWriter* w, uint32_t pg) {
  if (gm_find(&w->store, pg)) return 0;
  uint8_t buf[GM_PAGE]; if (!w->real.read || w->real.read(w->real.user, pg, buf, GM_PAGE)) return -1;
  gm_put(&w->store, pg, buf); emit_page(w, pg, buf); return 0;
}
static int cw_read(void* u, uint32_t addr, void* dst, uint32_t n) {
  GecapWriter* w = (GecapWriter*)u; if (!n) return 0;
  for (uint64_t a = addr & ~(GM_PAGE - 1); a < (uint64_t)addr + n; a += GM_PAGE) if (ensure_page(w, (uint32_t)a)) return -1;
  uint32_t done = 0; while (done < n) { uint32_t a = addr + done; GmPage* p = gm_find(&w->store, a); uint32_t off = a & (GM_PAGE - 1), c = GM_PAGE - off; if (c > n - done) c = n - done;
    memcpy((uint8_t*)dst + done, p->data + off, c); done += c; }
  return 0;
}
static int cw_write(void* u, uint32_t addr, const void* src, uint32_t n) {
  GecapWriter* w = (GecapWriter*)u; if (!n) return 0;
  for (uint64_t a = addr & ~(GM_PAGE - 1); a < (uint64_t)addr + n; a += GM_PAGE) if (ensure_page(w, (uint32_t)a)) return -1;
  if (!w->real.write || w->real.write(w->real.user, addr, src, n)) return -1;
  uint32_t done = 0; while (done < n) { uint32_t a = addr + done; GmPage* p = gm_find(&w->store, a); uint32_t off = a & (GM_PAGE - 1), c = GM_PAGE - off; if (c > n - done) c = n - done;
    memcpy(p->data + off, (const uint8_t*)src + done, c); done += c; }
  return 0;
}
static uint64_t cw_ver(void* u, uint32_t addr, uint32_t n) {
  GecapWriter* w = (GecapWriter*)u; uint64_t v = w->real.page_version ? w->real.page_version(w->real.user, addr, n) : 0;
  if (w->nvers == w->capvers) { w->capvers = w->capvers ? w->capvers * 2 : 64; w->vers = (VerRec*)realloc(w->vers, w->capvers * sizeof *w->vers); }
  w->vers[w->nvers++] = (VerRec){addr, n, v}; return v;
}
NgeMem gecap_wrap_mem(GecapWriter* w, const NgeMem* real) {
  w->real = *real; w->versioned = real->page_version != NULL; NgeMem m = {cw_read, cw_write, real->page_version ? cw_ver : NULL, w}; return m;
}
void gecap_frame_begin(GecapWriter* w, const NgeDecoder* dec, uint64_t seq, uint64_t field, uint32_t console, const NgeList* lists, uint32_t nlists) {
  gm_clear(&w->store); w->head.n = w->body.n = w->pre.n = w->pending.n = 0; w->have_pending = 0; w->nvers = 0; w->in_frame = 1; w->dec = dec;
  uint8_t fr[24]; memcpy(fr, &seq, 8); memcpy(fr + 8, &field, 8); memcpy(fr + 16, &console, 4); uint32_t sb = (uint32_t)nge_dec_state_bytes(); memcpy(fr + 20, &sb, 4);
  wb_chunk(&w->head, GECAP_FRAM, fr, 24);
  NgeDecState* st = (NgeDecState*)malloc(sizeof *st); nge_dec_save_state(dec, st); wb_chunk(&w->head, GECAP_DSTA, st, sizeof *st); free(st);
  WBuf l = {0}; wb_put(&l, &nlists, 4); if (nlists) wb_put(&l, lists, nlists * sizeof *lists); wb_chunk(&w->head, GECAP_LSTS, l.p, (uint32_t)l.n); free(l.p);
}
void gecap_op_enqueue(GecapWriter* w, uint32_t id, uint32_t start, uint32_t stall, uint32_t cbid, uint32_t arg) { uint32_t d[5] = {id, start, stall, cbid, arg}; begin_op(w, GECAP_OENQ, d, sizeof d); }
void gecap_op_stall(GecapWriter* w, uint32_t id, uint32_t stall) { uint32_t d[2] = {id, stall}; begin_op(w, GECAP_OSTL, d, sizeof d); }
void gecap_op_display(GecapWriter* w, uint32_t fb, uint32_t stride, uint32_t psm, uint64_t field) { uint8_t d[24] = {0}; memcpy(d, &fb, 4); memcpy(d + 4, &stride, 4); memcpy(d + 8, &psm, 4); memcpy(d + 16, &field, 8); begin_op(w, GECAP_ODSP, d, sizeof d); }
void gecap_op_time(GecapWriter* w, uint64_t ns) { begin_op(w, GECAP_OTIM, &ns, 8); }
int gecap_frame_end(GecapWriter* w, uint32_t flags, uint64_t field, uint64_t seq, const void* frame, size_t bytes) {
  if (!w->in_frame) return -1;
  flush_pending(w); write_header(w);
  if (w->have_opts && !w->wrote_opts) { uint32_t tag = GECAP_OPTS, n = sizeof w->opts; fwrite(&tag, 4, 1, w->f); fwrite(&n, 4, 1, w->f); fwrite(&w->opts, sizeof w->opts, 1, w->f); w->wrote_opts = 1; }
  fwrite(w->head.p, 1, w->head.n, w->f);
  { WBuf v = {0}; wb_put(&v, &w->nvers, 4); if (w->nvers) wb_put(&v, w->vers, w->nvers * sizeof(VerRec)); uint32_t tag = GECAP_VERS, n = (uint32_t)v.n; fwrite(&tag, 4, 1, w->f); fwrite(&n, 4, 1, w->f); fwrite(v.p, 1, v.n, w->f); free(v.p); }
  fwrite(w->body.p, 1, w->body.n, w->f);
  uint8_t s[48] = {0}; uint64_t dg = frame ? nge_xxh64(frame, bytes, 0) : 0; uint32_t fb = (uint32_t)bytes;
  memcpy(s, &flags, 4); memcpy(s + 8, &field, 8); memcpy(s + 16, &seq, 8); memcpy(s + 24, &dg, 8); memcpy(s + 32, &fb, 4);
  uint32_t tag = GECAP_SEAL, n = sizeof s; fwrite(&tag, 4, 1, w->f); fwrite(&n, 4, 1, w->f); fwrite(s, 1, n, w->f);
  w->in_frame = 0; return ferror(w->f) ? -1 : 0;
}
int gecap_close(GecapWriter* w) {
  if (!w) return -1; int r = 0; write_header(w); if (w->f && fclose(w->f)) r = -1;
  gm_free(&w->store); free(w->head.p); free(w->body.p); free(w->pre.p); free(w->pending.p); free(w->vers); free(w); return r;
}
