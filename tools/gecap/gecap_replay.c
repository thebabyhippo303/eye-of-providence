// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#include <stdlib.h>
#include <string.h>
#include "gecap.h"
#include "gecap_mem.h"
#include "ge_xxh64.h"

typedef struct VerRec { uint32_t addr, n; uint64_t ver; } VerRec;
#define MAX_LISTS 256
struct GecapReader {
  uint8_t* data; size_t size, pos; uint32_t flags; NgeOptions opts; int have_opts;
  GmStore store; VerRec* vers; uint32_t nvers, vpos;
  NgeList lists[MAX_LISTS]; uint8_t live[MAX_LISTS];
};
GecapReader* gecap_reader_open(const char* path) {
  FILE* f = fopen(path, "rb"); if (!f) return NULL;
  fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
  if (sz < 24) { fclose(f); return NULL; }
  GecapReader* r = (GecapReader*)calloc(1, sizeof *r); r->data = (uint8_t*)malloc((size_t)sz); r->size = (size_t)sz;
  if (!r->data || fread(r->data, 1, (size_t)sz, f) != (size_t)sz || memcmp(r->data, "GECAP001", 8)) { fclose(f); free(r->data); free(r); return NULL; }
  fclose(f); r->pos = 24; memcpy(&r->flags, r->data + 12, 4);
  if (r->size >= 32) { uint32_t tag, n; memcpy(&tag, r->data + 24, 4); memcpy(&n, r->data + 28, 4);
    if (tag == GECAP_OPTS && n >= sizeof r->opts && 32 + (size_t)n <= r->size) { memcpy(&r->opts, r->data + 32, sizeof r->opts); r->have_opts = 1; r->pos = 32 + (size_t)n; } }
  return r;
}
void gecap_reader_close(GecapReader* r) { if (!r) return; gm_free(&r->store); free(r->vers); free(r->data); free(r); }
int gecap_reader_options(const GecapReader* r, NgeOptions* o) { if (r->have_opts) *o = r->opts; return r->have_opts; }
static int rm_read(void* u, uint32_t addr, void* dst, uint32_t n) {
  GecapReader* r = (GecapReader*)u; uint32_t done = 0;
  while (done < n) { uint32_t a = addr + done; GmPage* p = gm_find(&r->store, a); if (!p) return -1; uint32_t off = a & (GM_PAGE - 1), c = GM_PAGE - off; if (c > n - done) c = n - done;
    memcpy((uint8_t*)dst + done, p->data + off, c); done += c; }
  return 0;
}
static int rm_write(void* u, uint32_t addr, const void* src, uint32_t n) {
  GecapReader* r = (GecapReader*)u; uint32_t done = 0;
  while (done < n) { uint32_t a = addr + done; GmPage* p = gm_find(&r->store, a); if (!p) return -1; uint32_t off = a & (GM_PAGE - 1), c = GM_PAGE - off; if (c > n - done) c = n - done;
    memcpy(p->data + off, (const uint8_t*)src + done, c); done += c; }
  return 0;
}
static uint64_t rm_ver(void* u, uint32_t addr, uint32_t n) {
  GecapReader* r = (GecapReader*)u; if (r->vpos < r->nvers && r->vers[r->vpos].addr == addr && r->vers[r->vpos].n == n) return r->vers[r->vpos++].ver; return 0;
}
NgeMem gecap_replay_mem(GecapReader* r) { NgeMem m = {rm_read, rm_write, (r->flags & 1) ? rm_ver : NULL, r}; return m; }
static NgeList* find_list(GecapReader* r, uint32_t id) { for (int i = 0; i < MAX_LISTS; i++) if (r->live[i] && r->lists[i].id == id) return &r->lists[i]; return NULL; }
static NgeList* new_list(GecapReader* r, uint32_t id) { NgeList* l = find_list(r, id); if (l) return l; for (int i = 0; i < MAX_LISTS; i++) if (!r->live[i]) { r->live[i] = 1; return &r->lists[i]; } return NULL; }
static void gc_lists(GecapReader* r) { for (int i = 0; i < MAX_LISTS; i++) if (r->live[i] && (r->lists[i].state == NGE_LS_COMPLETED || r->lists[i].state == NGE_LS_ERROR)) r->live[i] = 0; }

int gecap_replay_next(GecapReader* r, NgeDecoder* dec, GecapFrameResult* out) {
  memset(out, 0, sizeof *out); int in_frame = 0; NgeStats before = *nge_dec_stats(dec);
  while (r->pos + 8 <= r->size) {
    uint32_t tag, n; memcpy(&tag, r->data + r->pos, 4); memcpy(&n, r->data + r->pos + 4, 4);
    if (r->pos + 8 + n > r->size) return -1;
    const uint8_t* p = r->data + r->pos + 8; r->pos += 8 + (size_t)n;
    switch (tag) {
      case GECAP_OPTS: if (n >= sizeof r->opts) { memcpy(&r->opts, p, sizeof r->opts); r->have_opts = 1; } break;
      case GECAP_FRAM:
        if (n < 24) return -1; memcpy(&out->frame_seq, p, 8); memcpy(&out->field, p + 8, 8); memcpy(&out->console, p + 16, 4);
        gm_clear(&r->store); free(r->vers); r->vers = NULL; r->nvers = r->vpos = 0; memset(r->live, 0, sizeof r->live); in_frame = 1; before = *nge_dec_stats(dec); break;
      case GECAP_DSTA: if (n != sizeof(NgeDecState)) return -1; { NgeDecState* st = (NgeDecState*)malloc(sizeof *st); if (!st) return -1; memcpy(st, p, sizeof *st); nge_dec_load_state(dec, st); free(st); } break;
      case GECAP_LSTS: { if (n < 4) return -1; uint32_t c; memcpy(&c, p, 4); if (n != 4 + c * sizeof(NgeList)) return -1;
        for (uint32_t i = 0; i < c; i++) { NgeList l; memcpy(&l, p + 4 + i * sizeof l, sizeof l); NgeList* d = new_list(r, l.id); if (d) *d = l; } break; }
      case GECAP_VERS: { if (n < 4) return -1; uint32_t c; memcpy(&c, p, 4); if (n != 4 + c * sizeof(VerRec)) return -1;
        r->vers = (VerRec*)malloc(c ? c * sizeof(VerRec) : 1); memcpy(r->vers, p + 4, c * sizeof(VerRec)); r->nvers = c; r->vpos = 0; break; }
      case GECAP_MPAG: { if (n != 8 + GECAP_PAGE) return -1; uint32_t a; memcpy(&a, p, 4); gm_put(&r->store, a, p + 8); out->pages++; break; }
      case GECAP_OTIM: { uint64_t t; memcpy(&t, p, 8); nge_dec_set_time_ns(dec, t); out->ops++; break; }
      case GECAP_OENQ: { uint32_t d[5]; memcpy(d, p, 20); NgeList* l = new_list(r, d[0]); if (!l) return -1; nge_list_init(l, d[0], d[1], d[2]); l->cbid = d[3]; l->arg = d[4]; nge_dec_run(dec, l); gc_lists(r); out->ops++; break; }
      case GECAP_OSTL: { uint32_t d[2]; memcpy(d, p, 8); NgeList* l = find_list(r, d[0]); if (l) { nge_list_set_stall(l, d[1]); nge_dec_run(dec, l); } gc_lists(r); out->ops++; break; }
      case GECAP_ODSP: { uint32_t fb, st, psm; uint64_t fld; memcpy(&fb, p, 4); memcpy(&st, p + 4, 4); memcpy(&psm, p + 8, 4); memcpy(&fld, p + 16, 8); nge_dec_display(dec, fb, st, psm, fld); out->ops++; break; }
      case GECAP_SEAL: {
        if (!in_frame || n < 36) return -1;
        uint32_t flags, fb; uint64_t fld, seq, dg; memcpy(&flags, p, 4); memcpy(&fld, p + 8, 8); memcpy(&seq, p + 16, 8); memcpy(&dg, p + 24, 8); memcpy(&fb, p + 32, 4);
        out->frame = nge_dec_seal(dec, flags, fld, seq, &out->frame_bytes); out->expected_digest = dg;
        out->digest = out->frame ? nge_xxh64(out->frame, out->frame_bytes, 0) : 0; out->match = (dg == 0 || dg == out->digest) && (!fb || fb == out->frame_bytes);
        const NgeStats* a = nge_dec_stats(dec); NgeStats d = *a;
        d.cmds -= before.cmds; d.lists -= before.lists; d.frames -= before.frames; d.draws -= before.draws; d.vertices -= before.vertices; d.clears -= before.clears;
        d.transfers -= before.transfers; d.textures -= before.textures; d.texture_bytes -= before.texture_bytes; d.targets -= before.targets; d.signals -= before.signals;
        d.finishes -= before.finishes; d.jumps -= before.jumps; d.calls -= before.calls; d.rets -= before.rets; d.bboxes -= before.bboxes; d.bjumps -= before.bjumps;
        d.states -= before.states; d.patches -= before.patches; d.unsupported -= before.unsupported; d.mem_faults -= before.mem_faults; d.list_errors -= before.list_errors;
        for (int i = 0; i < 8; i++) d.prims[i] -= before.prims[i];
        for (int i = 0; i < 256; i++) { d.cmd_hist[i] -= before.cmd_hist[i]; d.unknown_hist[i] -= before.unknown_hist[i]; }
        out->delta = d; return 1; }
      default: break;
    }
  }
  return 0;
}
