// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// GE display-list decoder and per-frame batch builder (ADR-2). No renderer dependency. Semantics marked "UNVERIFIED" in
// NOTES-GE.md are implemented from public documentation and conventions and must be confirmed against real game lists.
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include "nimbus_ge_decoder.h"
#include "nimbus_ge_texdec.h"
#include "ge_xxh64.h"

#define VRAM_BASE 0x04000000u
#define VRAM_END  0x04200000u
#define MAX_TARGETS 64
#define MAX_TEXTURES 512
#define MAX_UNS 128
#define SENT_SLOTS 1024
#define MAX_DRAW_BYTES (24u << 20)
#define MAX_TEX_LEVEL_BYTES (8u << 20)

enum { /* pseudo opcodes for NGE_UNSUPPORTED reasons that are not a command */
  UNS_STACK_OVERFLOW = 0x100, UNS_RET_UNDERFLOW, UNS_BAD_VTYPE, UNS_BLOB_OVERFLOW, UNS_MEM_FAULT, UNS_BAD_PRIM, UNS_BAD_TEXTURE,
  UNS_SIGNAL_BEHAVIOUR, UNS_CLEAR_NONSPRITE, UNS_TOO_BIG, UNS_OOM, UNS_BAD_CLUT, UNS_PATCH
};
/* Opcodes that never change render state (so they do not force a new NGE_STATE record). */
static int is_nonstate(unsigned op) {
  switch (op) {
    case 0x00: case 0x01: case 0x02: case 0x04: case 0x05: case 0x06: case 0x07: case 0x08: case 0x09: case 0x0A: case 0x0B: case 0x0C:
    case 0x0E: case 0x0F: case 0x10: case 0x13: case 0x14: case 0x2A: case 0x2B: case 0x3A: case 0x3B: case 0x3C: case 0x3D: case 0x3E:
    case 0x3F: case 0x40: case 0x41: case 0xB0: case 0xB1: case 0xB2: case 0xB3: case 0xB4: case 0xB5: case 0xC4: case 0xCB: case 0xCC:
    case 0xEA: case 0xEB: case 0xEC: case 0xEE: case 0xFF: return 1;   /* 0xFF: 2.0 FILL_FF, no register (ge_ops.c) */
  }
  return (op >= 0x2C && op <= 0x33) || (op >= 0xF0 && op <= 0xF9);   /* 0xF0-0xF9: 2.0, uOFW X2..I2; only the reset value 0 is accepted */
}

typedef struct Buf { uint8_t* p; size_t n, cap; } Buf;
typedef struct TgtRec { uint32_t fb, stride, psm, z, zstride; uint32_t maxw, maxh, flags; size_t rec_off; } TgtRec;
typedef struct TexSlot { uint64_t pkey; uint32_t id; } TexSlot;
typedef struct UnsSlot { uint32_t op, arg, addr, count; size_t rec_off; } UnsSlot;
typedef struct SentSlot { uint64_t pkey, content_hash; } SentSlot;
/* Content-hash cache for guest memory regions (texture levels), keyed (addr, size). An entry is valid while the decoder's own write epoch is
 * unchanged AND (it was made in this nge_dec_run call, OR the host's write_version token for the range still equals the stored one). */
#define HASH_SLOTS 256
typedef struct HashEnt { uint64_t run, wep, ver, h, chash, cpar; uint32_t addr, size, ok; } HashEnt;

/* Copies out of video memory. What the GE draws exists only in the renderer: guest memory never holds those pixels. When a game copies part of
 * a target somewhere else and uses it from there, the renderer has to know whether that memory still is the copy, so the last few are
 * remembered with a checksum of what guest memory got. `addr` is the first pixel; h 0 = free. */
enum { MAX_COPIES = 8 };
typedef struct CopyRec { uint32_t addr, stride, w, h, bpp; uint64_t sum, clock, run, wr; int intact; } CopyRec;
struct NgeDecoder {
  NgeMem mem; NgeOptions opt; NgeStats st;
  CopyRec copies[MAX_COPIES]; uint64_t copy_clock;   /* not serialized: after a load the checksum decides */
  /* A live producer owns one in-flight list. Keep this state private so the
   * historical capture format can still restore its fixed-size NgeList. */
  uint32_t call_offset[2];
  struct {
    uint32_t pc, stack[2], saved_offsets[2], offset;
    uint8_t depth;
  } signal_stack[32];
  unsigned live_lists, signal_depth, finish_action, stop_after_resume;
  NgeReadHook rhook; void* rhook_user;
  NgeSpriteAmbientHook sprite_ambient_hook; void* sprite_ambient_user;
  uint32_t reg[256];
  uint32_t offset_addr, vaddr, iaddr;
  uint32_t world[12], view[12], proj[16], tex[12], bone[96], morph[8];
  uint32_t wi, vi, pi, ti, bi;
  uint8_t clut[4096 + 16]; uint32_t clut_bytes, clut_entries, clut_addr, clut_psm_loaded;
  uint64_t now_ns;
  uint64_t cb_h[8]; uint32_t cb_off[8], cb_n[8]; unsigned cb_len, cb_next;   /* PERF: CLUT blobs appended this field (hash, offset, bytes): a texture record whose CLUT bytes equal an earlier one reuses its blob, so the renderer's per-frame texture memo hits (same offset = same bytes) */
  uint64_t seal_hash; uint8_t seal_hash_ok;   /* repeat_by_hash: hash of the previous sealed field's records+blob (not saved: a load just misses once) */
  uint64_t display_cmds;
  uint32_t last_fb, last_stride, last_psm;
  int last_display_valid;
  NgeEvent evq[NGE_EVENT_QUEUE]; uint32_t ev_head, ev_n;
  /* frame builder */
  Buf recs, blob; uint32_t rec_count, oom;
  uint32_t next_state, cur_state, emitted_ambient; int state_dirty; uint32_t chg;
  uint32_t ntgt, cur_tgt; TgtRec tgt[MAX_TARGETS];
  uint32_t ntex; TexSlot texs[MAX_TEXTURES]; uint32_t next_tex;
  uint32_t nuns, uns_dropped; UnsSlot uns[MAX_UNS];
  uint32_t display_target; uint32_t bbox_visible; uint32_t ndisp; size_t disp_rec[8]; uint32_t disp_fb[8], disp_psm[8];
  SentSlot sent[SENT_SLOTS];
  uint32_t cur_list_id;
  /* hash cache (HLE-PERF) */
  HashEnt hc[HASH_SLOTS]; uint64_t run_epoch, wr_epoch; uint64_t clut_hash; int clut_hash_ok; NgePerf perf;
  /* Last successful texture ID, valid only in this run and frame with unchanged
   * texture registers, loaded palette and decoder write epoch. Not serialized. */
  uint64_t texture_memo_run, texture_memo_wr; uint32_t texture_memo_id; int texture_memo_ok;
  /* frame pool (RENDER-PERF): the blob is built inside a pooled buffer behind a front reserve, so seal only copies the records */
  NgeFramePool* pool; uint8_t* blob_base; size_t blob_front; size_t rec_hint;
};

/* ---------- frame pool ----------
 * Buffer layout: [front reserve | blob ...]. A sealed frame starts inside the reserve at (blob - blob_offset), so the blob is never
 * copied; 16 bytes before the frame hold the buffer base and capacity (used by release). Buffers are recycled through a small
 * mutex-protected free list; the pool is freed when it was destroyed and no frame is outstanding. Frame bytes are exactly the
 * malloc path's bytes (same header, records, zeroed gaps, blob, zeroed tail). */
struct NgeFramePool { pthread_mutex_t mu; void** base; size_t* cap; unsigned n, max_free; long live; int dead; };
NgeFramePool* nge_frame_pool_create(unsigned max_free) {
  NgeFramePool* p = (NgeFramePool*)calloc(1, sizeof *p); if (!p) return NULL;
  p->max_free = max_free ? max_free : 6; p->base = (void**)calloc(p->max_free, sizeof(void*)); p->cap = (size_t*)calloc(p->max_free, sizeof(size_t));
  if (!p->base || !p->cap) { free(p->base); free(p->cap); free(p); return NULL; }
  pthread_mutex_init(&p->mu, NULL); return p;
}
static void pool_maybe_free(NgeFramePool* p) {   /* called with the lock held; returns with it released */
  const int gone = p->dead && p->live == 0;
  if (gone) { for (unsigned i = 0; i < p->n; i++) free(p->base[i]); p->n = 0; }
  pthread_mutex_unlock(&p->mu);
  if (gone) { pthread_mutex_destroy(&p->mu); free(p->base); free(p->cap); free(p); }
}
void nge_frame_pool_destroy(NgeFramePool* p) { if (!p) return; pthread_mutex_lock(&p->mu); p->dead = 1; pool_maybe_free(p); }
/* a buffer of at least `want` bytes (live count +1) */
static uint8_t* pool_get(NgeFramePool* p, size_t want, size_t* cap) {
  pthread_mutex_lock(&p->mu); void* b = NULL; size_t c = 0;
  for (unsigned i = 0; i < p->n; i++) if (p->cap[i] >= want || i + 1 == p->n) { b = p->base[i]; c = p->cap[i]; p->base[i] = p->base[p->n - 1]; p->cap[i] = p->cap[p->n - 1]; p->n--; break; }
  p->live++; pthread_mutex_unlock(&p->mu);
  if (b && c < want) { void* nb = realloc(b, want); if (!nb) { free(b); b = NULL; } else { b = nb; c = want; } }
  if (!b) { c = want; b = malloc(c); }
  if (!b) { pthread_mutex_lock(&p->mu); p->live--; pool_maybe_free(p); return NULL; }
  *cap = c; return (uint8_t*)b;
}
static void pool_put(NgeFramePool* p, void* base, size_t cap) {
  pthread_mutex_lock(&p->mu);
  if (!p->dead && p->n < p->max_free) { p->base[p->n] = base; p->cap[p->n] = cap; p->n++; base = NULL; }
  p->live--; pool_maybe_free(p);
  free(base);
}
void nge_frame_pool_release(void* pool, const NimbusGeFrameHeader* f) {
  if (!f) return;
  if (!pool) { free((void*)f); return; }
  void* base; size_t cap; memcpy(&base, (const uint8_t*)f - 16, sizeof base); memcpy(&cap, (const uint8_t*)f - 8, sizeof cap);
  pool_put((NgeFramePool*)pool, base, cap);
}
/* (re)attach a pooled blob buffer with a front reserve for `rec_hint` record bytes */
static int pool_blob_attach(NgeDecoder* d) {
  const size_t front = (((sizeof(NimbusGeFrameHeader) + d->rec_hint + d->rec_hint / 4 + 4096u) + 15u) & ~(size_t)15) + 16u;
  size_t cap = 0; uint8_t* b = pool_get(d->pool, front + (1u << 20), &cap); if (!b) { d->oom = 1; return 0; }
  d->blob_base = b; d->blob_front = front; d->blob.p = b + front; d->blob.cap = cap - front; d->blob.n = 0; return 1;
}

/* ---------- buffers ---------- */
static int buf_grow(NgeDecoder* d, Buf* b, size_t need) {
  if (b->n + need <= b->cap) return 1;
  size_t nc = b->cap ? b->cap : 4096; while (nc < b->n + need) nc *= 2;
  if (b == &d->blob && d->blob_base) {   /* pooled blob: grow the whole buffer, keep the front reserve */
    uint8_t* np = (uint8_t*)realloc(d->blob_base, d->blob_front + nc); if (!np) { d->oom = 1; return 0; }
    d->blob_base = np; b->p = np + d->blob_front; b->cap = nc; return 1;
  }
  uint8_t* np = (uint8_t*)realloc(b->p, nc); if (!np) { d->oom = 1; return 0; }
  b->p = np; b->cap = nc; return 1;
}
/* returns payload offset in recs, or (size_t)-1 */
static size_t rec_add(NgeDecoder* d, unsigned kind, unsigned flags, const void* payload, uint32_t bytes) {
  size_t pad = (bytes + 7u) & ~7u;
  if (!buf_grow(d, &d->recs, sizeof(NimbusGeRecord) + pad)) return (size_t)-1;
  NimbusGeRecord r; r.kind = (uint16_t)kind; r.flags = (uint16_t)flags; r.bytes = bytes;
  memcpy(d->recs.p + d->recs.n, &r, sizeof r); d->recs.n += sizeof r;
  size_t off = d->recs.n;
  if (bytes) memcpy(d->recs.p + off, payload, bytes);
  if (pad > bytes) memset(d->recs.p + off + bytes, 0, pad - bytes);
  d->recs.n += pad; d->rec_count++; return off;
}
/* In-place variant of rec_add for big payloads: reserves the record, zero-fills payload + padding, returns the payload pointer (valid until the next
 * rec_ or blob_ calls that grow the buffer) or NULL. */
static void* rec_reserve(NgeDecoder* d, unsigned kind, unsigned flags, uint32_t bytes, size_t* off_out) {
  size_t pad = (bytes + 7u) & ~7u;
  if (!buf_grow(d, &d->recs, sizeof(NimbusGeRecord) + pad)) return NULL;
  NimbusGeRecord r; r.kind = (uint16_t)kind; r.flags = (uint16_t)flags; r.bytes = bytes;
  memcpy(d->recs.p + d->recs.n, &r, sizeof r); d->recs.n += sizeof r;
  size_t off = d->recs.n; memset(d->recs.p + off, 0, pad);
  d->recs.n += pad; d->rec_count++; *off_out = off; return d->recs.p + off;
}
/* returns blob-relative offset (16-aligned) or (uint32_t)-1 on cap/oom. data may be NULL (zero fill). */
static uint32_t blob_add(NgeDecoder* d, const void* data, size_t n) {
  size_t pad = (d->blob.n + 15u) & ~(size_t)15;
  if (pad + n > d->opt.max_blob_bytes) return (uint32_t)-1;
  if (!buf_grow(d, &d->blob, pad - d->blob.n + n)) return (uint32_t)-1;
  if (pad > d->blob.n) memset(d->blob.p + d->blob.n, 0, pad - d->blob.n);
  d->blob.n = pad; if (data) memcpy(d->blob.p + pad, data, n); else memset(d->blob.p + pad, 0, n);
  d->blob.n += n; return (uint32_t)pad;
}
/* Move the existing renderer's sorted referenced-vertex packing earlier, into
 * the snapshot. Guest acquisition, faults, virtual cost and command count are
 * unchanged; the renderer receives the same ordered decoded vertices/indices
 * without copying the holes of a sparse min..max span through every frame pool.
 * Bounded small draws only; patches and clear handling retain their own path. */
#define COMPACT_INDEX_LIMIT 64u
static uint32_t snapshot_index(const uint8_t* idx, uint32_t size, uint32_t i) {
  return size == 1 ? idx[i] : (uint32_t)(idx[2 * i] | (idx[2 * i + 1] << 8));
}
static int blob_add_compact_vertices(NgeDecoder* d, const uint8_t* vb, const uint8_t* idx,
                                    uint32_t count, uint32_t isz, uint32_t stride,
                                    uint32_t imin, uint32_t imax, uint8_t* packed_idx,
                                    uint32_t* offset, uint32_t* vertices) {
  uint16_t used[COMPACT_INDEX_LIMIT]; uint32_t n = 0;
  for (uint32_t i = 0; i < count; i++) {
    const uint32_t value = snapshot_index(idx, isz, i);
    /* A read hook may have changed the indices after the original acquisition.
     * Preserve the existing path for that case rather than access outside vb. */
    if (value < imin || value > imax) return 0;
    uint32_t at = 0; while (at < n && used[at] < value) at++;
    if (at < n && used[at] == value) continue;
    memmove(used + at + 1, used + at, (n - at) * sizeof used[0]);
    used[at] = (uint16_t)value; n++;
  }
  /* Same alignment, capacity and growth rules as blob_add(). */
  const size_t pad = (d->blob.n + 15u) & ~(size_t)15, bytes = (size_t)n * stride;
  if (pad + bytes > d->opt.max_blob_bytes) return -1;
  if (!buf_grow(d, &d->blob, pad - d->blob.n + bytes)) return -1;
  if (pad > d->blob.n) memset(d->blob.p + d->blob.n, 0, pad - d->blob.n);
  for (uint32_t i = 0; i < n; i++)
    memcpy(d->blob.p + pad + (size_t)i * stride, vb + (size_t)(used[i] - imin) * stride, stride);
  d->blob.n = pad + bytes;
  for (uint32_t i = 0; i < count; i++) {
    const uint32_t value = snapshot_index(idx, isz, i); uint32_t lo = 0, hi = n;
    while (lo < hi) { const uint32_t mid = lo + (hi - lo) / 2; if (used[mid] < value) lo = mid + 1; else hi = mid; }
    packed_idx[i * isz] = (uint8_t)lo; if (isz == 2) packed_idx[i * isz + 1] = (uint8_t)(lo >> 8);
  }
  *offset = (uint32_t)pad; *vertices = n; return 1;
}

static int mem_read(NgeDecoder* d, uint32_t addr, void* dst, uint32_t n) {
  if (!n) return 0;
  if (d->rhook) d->rhook(d->rhook_user, addr & 0x0FFFFFFFu, n);
  if (!d->mem.read || d->mem.read(d->mem.user, addr & 0x0FFFFFFFu, dst, n)) { d->st.mem_faults++; memset(dst, 0, n); return -1; }
  return 0;
}
static void unsupported(NgeDecoder* d, uint32_t op, uint32_t arg, uint32_t addr) {
  d->st.unsupported++; if (op < 256) d->st.unknown_hist[op]++;
  for (uint32_t i = 0; i < d->nuns; i++) if (d->uns[i].op == op) { d->uns[i].count++; return; }
  if (d->nuns >= MAX_UNS) { d->uns_dropped++; return; }
  NimbusGeUnsupported u = {op, arg, addr, 1};
  size_t off = rec_add(d, NGE_UNSUPPORTED, 0, &u, sizeof u);
  d->uns[d->nuns++] = (UnsSlot){op, arg, addr, 1, off};
}

/* ---------- creation ---------- */
NgeDecoder* nge_dec_create(const NgeMem* mem, const NgeOptions* opt) {
  NgeDecoder* d = (NgeDecoder*)calloc(1, sizeof *d); if (!d) return NULL;
  if (mem) d->mem = *mem;
  if (opt) d->opt = *opt;
  if (!d->opt.max_cmds_per_run) d->opt.max_cmds_per_run = 1u << 20;
  if (!d->opt.max_blob_bytes) d->opt.max_blob_bytes = 96u << 20;
  if (!d->opt.cost_cmd_ns) d->opt.cost_cmd_ns = 6;
  if (!d->opt.cost_vertex_ns) d->opt.cost_vertex_ns = 14;
  if (!d->opt.cost_byte_ns) d->opt.cost_byte_ns = 1;
  d->cur_state = d->cur_tgt = d->display_target = NIMBUS_GE_NONE; d->bbox_visible = 1;
  return d;
}
void nge_dec_destroy(NgeDecoder* d) {
  if (!d) return;
  free(d->recs.p);
  if (d->blob_base) pool_put(d->pool, d->blob_base, d->blob_front + d->blob.cap); else free(d->blob.p);
  free(d);
}
int nge_dec_set_frame_pool(NgeDecoder* d, NgeFramePool* p) {
  if (!d || d->pool || !p || d->blob.n || d->recs.n) return -1;   /* once, before the first command */
  free(d->blob.p); d->blob.p = NULL; d->blob.cap = 0; d->pool = p; d->rec_hint = 64u << 10;
  return pool_blob_attach(d) ? 0 : -1;
}
void nge_dec_live_lists(NgeDecoder* d) { d->live_lists = 1; }
void nge_dec_reset_state(NgeDecoder* d) {
  d->signal_depth = d->finish_action = d->stop_after_resume = 0;
  memset(d->reg, 0, sizeof d->reg); memset(d->world, 0, sizeof d->world); memset(d->view, 0, sizeof d->view); memset(d->proj, 0, sizeof d->proj);
  memset(d->tex, 0, sizeof d->tex); memset(d->bone, 0, sizeof d->bone); memset(d->morph, 0, sizeof d->morph);
  d->offset_addr = d->vaddr = d->iaddr = 0; d->wi = d->vi = d->pi = d->ti = d->bi = 0; d->clut_bytes = d->clut_entries = 0; d->clut_hash_ok = 0; d->wr_epoch++;
  d->state_dirty = 1; d->chg = NGE_STATE_CHANGED_REGS | NGE_STATE_CHANGED_MATRICES | NGE_STATE_CHANGED_BONES;
}
const NgeStats* nge_dec_stats(const NgeDecoder* d) { return &d->st; }
const NgePerf* nge_dec_perf(const NgeDecoder* d) { return &d->perf; }
void nge_dec_invalidate_mem(NgeDecoder* d) {
  d->wr_epoch++;
  d->last_display_valid = 0;
  d->seal_hash_ok = 0;
}
uint64_t nge_dec_time_ns(const NgeDecoder* d) { return d->now_ns; }
void nge_dec_set_time_ns(NgeDecoder* d, uint64_t ns) { d->now_ns = ns; }
const uint32_t* nge_dec_regs(const NgeDecoder* d) { return d->reg; }
void nge_dec_set_read_hook(NgeDecoder* d, NgeReadHook h, void* u) { d->rhook = h; d->rhook_user = u; d->texture_memo_ok = 0; }
void nge_dec_set_sprite_ambient_hook(NgeDecoder* d, NgeSpriteAmbientHook hook, void* user) {
  d->sprite_ambient_hook = hook;
  d->sprite_ambient_user = user;
}

void nge_list_init(NgeList* l, uint32_t id, uint32_t start, uint32_t stall) {
  memset(l, 0, sizeof *l); l->id = id; l->start = l->pc = start & 0x0FFFFFFCu; l->stall = stall & 0x0FFFFFFCu; l->state = NGE_LS_QUEUED;
}
void nge_list_set_stall(NgeList* l, uint32_t stall) { l->stall = stall & 0x0FFFFFFCu; }

static void push_event(NgeDecoder* d, unsigned kind, const NimbusGeEvent* e) {
  if (d->ev_n == NGE_EVENT_QUEUE) { d->ev_head = (d->ev_head + 1) % NGE_EVENT_QUEUE; d->ev_n--; d->st.reserved[0]++; }
  NgeEvent* q = &d->evq[(d->ev_head + d->ev_n) % NGE_EVENT_QUEUE]; memset(q, 0, sizeof *q); q->kind = (uint8_t)kind; q->ev = *e; d->ev_n++;
}
size_t nge_dec_drain_events(NgeDecoder* d, NgeEvent* out, size_t max) {
  size_t n = 0; while (d->ev_n && n < max) { out[n++] = d->evq[d->ev_head]; d->ev_head = (d->ev_head + 1) % NGE_EVENT_QUEUE; d->ev_n--; } return n;
}

/* ---------- addresses ---------- */
static uint32_t resolve(const NgeDecoder* d, uint32_t arg) {
  uint32_t a = ((d->reg[0x10] & 0x0F0000u) << 8) | (arg & 0xFFFFFFu);   /* BASE bits 16-19 -> address bits 24-27 */
  return (a + d->offset_addr) & 0x0FFFFFFFu;
}
/* Frame/depth/texture/CLUT/transfer base addresses: the game writes them VRAM-relative (top byte 0, e.g. FBP 0x000000, ZBP 0x088000), the display
 * call uses 0x04xxxxxx. Fold both, and the mirrors 0x04200000-0x07FFFFFF, to 0x04000000 | (a & 0x1FFFFF). */
static uint32_t fold_vram(uint32_t a) { a &= 0x0FFFFFFFu; if (a < 0x00200000u) return VRAM_BASE | a; return (a >= VRAM_BASE && a < 0x08000000u) ? VRAM_BASE | (a & 0x1FFFFFu) : a; }

/* ---------- state / target / texture emission ---------- */
static void ensure_state(NgeDecoder* d, uint32_t ambient) {
  const int ambient_changed = d->cur_state != NIMBUS_GE_NONE && d->emitted_ambient != ambient;
  if (d->cur_state != NIMBUS_GE_NONE && !d->state_dirty && !ambient_changed) return;
  size_t off; NimbusGeState* s = (NimbusGeState*)rec_reserve(d, NGE_STATE, 0, sizeof *s, &off);   /* built in place: no stack copy */
  if (s) {
    s->id = d->next_state++; s->changed = d->chg ? d->chg : NGE_STATE_CHANGED_REGS;
    memcpy(s->reg, d->reg, sizeof s->reg); memcpy(s->world, d->world, sizeof s->world); memcpy(s->view, d->view, sizeof s->view);
    memcpy(s->proj, d->proj, sizeof s->proj); memcpy(s->tex, d->tex, sizeof s->tex); memcpy(s->bone, d->bone, sizeof s->bone); memcpy(s->morph, d->morph, sizeof s->morph);
    s->reg[0x55] = ambient;
    if (ambient_changed) s->changed |= NGE_STATE_CHANGED_REGS;
    d->emitted_ambient = ambient;
    d->cur_state = s->id; d->st.states++;
  }
  d->state_dirty = 0; d->chg = 0;
}
static void target_tuple(const NgeDecoder* d, TgtRec* t) {
  memset(t, 0, sizeof *t);
  t->fb = fold_vram((d->reg[0x9C] & 0xFFFFFFu) | ((d->reg[0x9D] & 0xFF0000u) << 8)); t->stride = d->reg[0x9D] & 0xFFFF; t->psm = d->reg[0xD2] & 3;
  uint32_t zs = d->reg[0x9F] & 0xFFFF;
  if (zs) { t->z = fold_vram((d->reg[0x9E] & 0xFFFFFFu) | ((d->reg[0x9F] & 0xFF0000u) << 8)); t->zstride = zs; }
}
static void ensure_target(NgeDecoder* d) {
  TgtRec t; target_tuple(d, &t);
  uint32_t sw = (d->reg[0xD5] & 0x3FF) + 1, sh = ((d->reg[0xD5] >> 10) & 0x3FF) + 1;
  if (d->cur_tgt != NIMBUS_GE_NONE) {
    TgtRec* c = &d->tgt[d->cur_tgt];
    if (c->fb == t.fb && c->stride == t.stride && c->psm == t.psm && c->z == t.z && c->zstride == t.zstride) {
      if (sw > c->maxw) c->maxw = sw; if (sh > c->maxh) c->maxh = sh; return; }
  }
  uint32_t id = NIMBUS_GE_NONE;
  for (uint32_t i = 0; i < d->ntgt; i++) { TgtRec* c = &d->tgt[i]; if (c->fb == t.fb && c->stride == t.stride && c->psm == t.psm && c->z == t.z && c->zstride == t.zstride) { id = i; break; } }
  NimbusGeTarget nt; memset(&nt, 0, sizeof nt);
  if (id == NIMBUS_GE_NONE) {
    if (d->ntgt >= MAX_TARGETS) { unsupported(d, UNS_TOO_BIG, d->ntgt, 0); id = d->ntgt - 1; }
    else { id = d->ntgt++; d->tgt[id] = t; d->tgt[id].rec_off = (size_t)-1; d->st.targets++; }
  }
  TgtRec* c = &d->tgt[id]; if (sw > c->maxw) c->maxw = sw; if (sh > c->maxh) c->maxh = sh;
  nt.id = id; nt.fb_addr = c->fb; nt.fb_stride = c->stride; nt.fb_psm = c->psm; nt.z_addr = c->z; nt.z_stride = c->zstride;
  nt.width = (uint16_t)c->maxw; nt.height = (uint16_t)c->maxh; nt.flags = c->zstride ? NGE_TARGET_DEPTH : 0;
  size_t off = rec_add(d, NGE_TARGET, 0, &nt, sizeof nt);
  if (c->rec_off == (size_t)-1) c->rec_off = off;     /* the first record of this target carries the final extent / flags */
  d->cur_tgt = id;
}

/* Bytes of guest memory without a copy when the host can address them (peek), else a malloc'd copy through mem_read (own != NULL, caller frees).
 * Same observable accounting as read_alloc: one read hook call per acquisition, faults counted and zero-filled by the fallback.
 * Returns the pointer, NULL on out-of-memory. *clean = 0 when the fallback read faulted. */
static const uint8_t* acquire(NgeDecoder* d, uint32_t addr, uint32_t n, uint8_t** own, int* clean) {
  *own = NULL; *clean = 1;
  if (d->mem.peek && n) {
    const uint8_t* p = (const uint8_t*)d->mem.peek(d->mem.user, addr & 0x0FFFFFFFu, n);
    if (p) { if (d->rhook) d->rhook(d->rhook_user, addr & 0x0FFFFFFFu, n); d->perf.bytes_zero_copy += n; return p; }
  }
  uint8_t* p = (uint8_t*)malloc(n ? n : 1); if (!p) { d->oom = 1; return NULL; }
  *clean = mem_read(d, addr, p, n) == 0; *own = p; d->perf.bytes_copied_in += n; return p;
}
static int is_vram(uint32_t a) { a &= 0x0FFFFFFFu; return a >= VRAM_BASE && a < 0x08000000u; }

/* ---------- copies out of video memory ---------- */
static int copy_sum(NgeDecoder* d, const CopyRec* c, uint64_t* sum) {
  const uint32_t row = c->w * c->bpp, pitch = c->stride * c->bpp; uint8_t* own; int clean;
  const uint8_t* p = acquire(d, c->addr, pitch * (c->h - 1) + row, &own, &clean); const int ok = p && clean;
  if (ok) { NgeXxh64 h; nge_xxh64_init(&h, 0xC0B1ull); for (uint32_t y = 0; y < c->h; y++) nge_xxh64_update(&h, p + (size_t)y * pitch, row); *sum = nge_xxh64_digest(&h); }
  free(own); return ok;
}
/* The newest copy that holds the pixel at `addr` and w x h more from there (with its stride and pixel size when stride is given), and that
 * nothing has written to since. */
static const CopyRec* copy_held(NgeDecoder* d, uint32_t addr, uint32_t stride, uint32_t bpp, uint32_t w, uint32_t h) {
  const CopyRec* best = NULL;
  for (unsigned i = 0; i < MAX_COPIES; i++) {
    CopyRec* c = &d->copies[i];
    if (!c->h || addr < c->addr || (best && c->clock < best->clock) || (stride && (stride != c->stride || bpp != c->bpp))) continue;
    const uint32_t o = (addr - c->addr) / c->bpp, x = o % c->stride, y = o / c->stride;
    if (x + w > c->w || y + h > c->h) continue;
    if (c->run != d->run_epoch || c->wr != d->wr_epoch) {   /* guest memory only changes between runs or by a transfer */
      uint64_t sum = 0; c->intact = copy_sum(d, c, &sum) && sum == c->sum; c->run = d->run_epoch; c->wr = d->wr_epoch;
      if (!c->intact) c->h = 0;
    }
    if (c->intact) best = c;
  }
  return best;
}
static void copy_remember(NgeDecoder* d, uint32_t addr, uint32_t stride, uint32_t w, uint32_t h, uint32_t bpp) {
  if (stride < w || !w || !h) return;
  CopyRec* c = &d->copies[0];
  for (unsigned i = 0; i < MAX_COPIES; i++) {
    CopyRec* e = &d->copies[i];
    if (e->h && e->addr == addr && e->stride == stride && e->bpp == bpp) { c = e; break; }
    if (!e->h ? c->h != 0 : c->h && e->clock < c->clock) c = e;
  }
  *c = (CopyRec){addr, stride, w, h, bpp, 0, ++d->copy_clock, d->run_epoch, d->wr_epoch, 1};
  if (!copy_sum(d, c, &c->sum)) c->h = 0;
}


/* xxh64(bytes of [addr, addr+n), seed 0), cached. On a miss the bytes are acquired (pointer returned through *bytes when the caller will need them
 * for the blob; *own is then the malloc'd copy to free, else NULL). *ent is the cache entry holding the hash (NULL when the region could not be read
 * cleanly: faults are re-counted on every use, exactly like the uncached decoder). */
static uint64_t region_hash(NgeDecoder* d, uint32_t addr, uint32_t n, const uint8_t** bytes, uint8_t** own, HashEnt** ent) {
  uint32_t a = addr & 0x0FFFFFFFu; *bytes = NULL; *own = NULL; *ent = NULL; d->perf.hash_lookups++;
  HashEnt* e = &d->hc[((a >> 4) * 0x9E3779B1u + n * 0x85EBCA77u) >> 24 & (HASH_SLOTS - 1)];
  uint64_t ver = 0;
  if (e->ok && e->addr == a && e->size == n && e->wep == d->wr_epoch) {
    if (e->run == d->run_epoch) { d->perf.hash_hits_run++; *ent = e; return e->h; }
    if (d->mem.write_version) { ver = d->mem.write_version(d->mem.user, a, n); if (ver && ver == e->ver) { e->run = d->run_epoch; d->perf.hash_hits_version++; *ent = e; return e->h; } }
  } else if (d->mem.write_version) ver = d->mem.write_version(d->mem.user, a, n);   /* token taken BEFORE the bytes are read */
  d->perf.hash_misses++;
  int clean; const uint8_t* p = acquire(d, a, n, own, &clean);
  uint64_t h = p ? nge_xxh64(p, n, 0) : 0; d->perf.hash_bytes += n;
  *bytes = p;
  if (p && clean) { *e = (HashEnt){d->run_epoch, d->wr_epoch, ver, h, 0, 0, a, n, 1}; *ent = e; }
  else e->ok = 0;
  return h;
}
static uint64_t clut_content_hash(NgeDecoder* d) {
  if (!d->clut_hash_ok) { d->clut_hash = nge_xxh64(d->clut, d->clut_bytes, 0); d->clut_hash_ok = 1; d->perf.clut_hash_misses++; }
  else d->perf.clut_hash_hits++;
  return d->clut_hash;
}

static uint32_t ensure_texture_full(NgeDecoder* d, uint32_t cmd_addr) {
  NimbusGeTexture t; memset(&t, 0, sizeof t);
  unsigned psm = d->reg[0xC3] & 0xF;
  unsigned ml = (d->reg[0xC2] >> 16) & 7;
  if (psm > 10) { unsupported(d, UNS_BAD_TEXTURE, d->reg[0xC3], cmd_addr); return NIMBUS_GE_NONE; }
  t.psm = (uint8_t)psm; t.levels = (uint8_t)(ml + 1); t.swizzle = d->reg[0xC2] & 1; t.clut_psm = d->reg[0xC5] & 3;
  for (unsigned l = 0; l < t.levels; l++) {
    uint32_t sz = d->reg[0xB8 + l]; unsigned tw = sz & 15, th = (sz >> 8) & 15;
    if (tw > 9 || th > 9) { if (l == 0) { unsupported(d, UNS_BAD_TEXTURE, sz, cmd_addr); return NIMBUS_GE_NONE; } t.levels = (uint8_t)l; break; }
    t.w[l] = (uint16_t)(1u << tw); t.h[l] = (uint16_t)(1u << th);
    t.addr[l] = (d->reg[0xA0 + l] & 0xFFFFFFu) | ((d->reg[0xA8 + l] & 0x0F0000u) << 8); t.addr[l] = fold_vram(t.addr[l]);
    t.bufw[l] = (uint16_t)(d->reg[0xA8 + l] & 0xFFFF);
    /* a linear (non-swizzled, non-DXT) texture may have bufw < w (the game sets bufw 480 for a 512-wide image): rows then sit bufw texels apart and a longer row spills into the next one (real GE addressing); a swizzled texture likewise strides its block rows by bufw (RHG portraits: 264 px in a 512 texture, bufw 272; clamping bufw up to w scrambled them: TEX-SCRAMBLE); only DXT needs bufw >= w */
    if (t.bufw[l] < t.w[l] && psm >= 8) t.bufw[l] = t.w[l];
  }
  int indexed = psm >= 4 && psm <= 7;
  if (indexed) {
    uint32_t cm = d->reg[0xC5]; t.clut_shift = (cm >> 2) & 31; t.clut_mask = (cm >> 8) & 255; t.clut_start = (cm >> 16) & 31;
    t.clut_addr = d->clut_addr; t.clut_entries = d->clut_entries;
  }
  /* levels: bytes and versions */
  const uint8_t* lvl[8] = {0}; uint8_t* own[8] = {0}; HashEnt* hent[8] = {0}; uint32_t lsz[8] = {0}; uint64_t ver = 0x9E3779B97F4A7C15ull;
  for (unsigned l = 0; l < t.levels; l++) {
    lsz[l] = (uint32_t)nge_tex_level_bytes_w(psm, t.w[l], t.bufw[l], t.h[l], t.swizzle);
    if (!lsz[l] || lsz[l] > MAX_TEX_LEVEL_BYTES) { unsupported(d, UNS_BAD_TEXTURE, lsz[l], cmd_addr); for (unsigned k = 0; k < l; k++) free(own[k]); return NIMBUS_GE_NONE; }
    uint64_t v;
    if (d->mem.page_version && !is_vram(t.addr[l])) v = d->mem.page_version(d->mem.user, t.addr[l], lsz[l]);
    else v = region_hash(d, t.addr[l], lsz[l], &lvl[l], &own[l], &hent[l]);
    ver = (ver ^ v) * NGE_XXP1 + l;
  }
  t.version = ver;
  if (psm <= 7 && copy_held(d, t.addr[0], 0, 0, 1, 1)) t.flags |= NGE_TEX_COPY_HINT;
  uint64_t clut_hash = indexed && d->clut_bytes ? clut_content_hash(d) : 0;
  NgeXxh64 hs; nge_xxh64_init(&hs, 0x7E57);
  nge_xxh64_update(&hs, &t.psm, 4); nge_xxh64_update(&hs, t.addr, sizeof t.addr); nge_xxh64_update(&hs, t.bufw, sizeof t.bufw);
  nge_xxh64_update(&hs, t.w, sizeof t.w); nge_xxh64_update(&hs, t.h, sizeof t.h); nge_xxh64_update(&hs, &t.clut_shift, 4);
  nge_xxh64_update(&hs, &t.clut_addr, 4); nge_xxh64_update(&hs, &t.clut_entries, 4); nge_xxh64_update(&hs, &t.version, 8);
  nge_xxh64_update(&hs, &clut_hash, 8);
  if (t.flags & NGE_TEX_COPY_HINT) nge_xxh64_update(&hs, "copy", 4);   /* the same bytes before and after a copy are two different textures */
  uint64_t pkey = nge_xxh64_digest(&hs);
  uint32_t found = NIMBUS_GE_NONE;
  for (uint32_t i = 0; i < d->ntex; i++) if (d->texs[i].pkey == pkey) { found = d->texs[i].id; break; }
  if (found != NIMBUS_GE_NONE) { for (unsigned k = 0; k < 8; k++) free(own[k]); return found; }
  if (d->ntex >= MAX_TEXTURES) { unsupported(d, UNS_TOO_BIG, d->ntex, cmd_addr); for (unsigned k = 0; k < 8; k++) free(own[k]); return NIMBUS_GE_NONE; }
  SentSlot* ss = &d->sent[pkey % SENT_SLOTS];
  int cached = d->opt.texture_dedupe && ss->pkey == pkey;
  uint64_t chash = 0;
  if (cached) chash = ss->content_hash;
  for (unsigned l = 0; l < t.levels; l++) {
    if (cached) break;
    if (!lvl[l]) { int clean; lvl[l] = acquire(d, t.addr[l], lsz[l], &own[l], &clean); }
    if (!lvl[l]) continue;
    if (l == 0) {
      uint64_t cpar = 1u + ((uint64_t)psm | (uint64_t)t.w[0] << 4 | (uint64_t)t.h[0] << 16 | (uint64_t)t.bufw[0] << 28 | (uint64_t)(t.swizzle & 1) << 44);
      HashEnt* h0 = hent[0] && hent[0]->ok && hent[0]->addr == (t.addr[0] & 0x0FFFFFFFu) && hent[0]->size == lsz[0] ? hent[0] : NULL;   /* a later level may have evicted the slot */
      if (h0 && h0->cpar == cpar) { chash = h0->chash; d->perf.chash_hits++; }
      else {
        /* nge_tex_hash_texels hashes the visible part of each row / block row. When that part is the whole level (bufw == w for linear, same
         * 16-byte block count for swizzled, no block padding for DXT) the stream is the level bytes in order, so chash == the level hash: no 2nd pass. */
        size_t rb = nge_tex_row_bytes(psm, t.bufw[0]), wb = nge_tex_row_bytes(psm, t.w[0]);
        int whole = psm >= 8 ? wb == rb : t.swizzle ? ((wb + 15) >> 4) == ((rb + 15) >> 4) : wb == rb;
        if (h0 && whole) chash = h0->h; else chash = nge_tex_hash_texels(psm, t.w[0], t.h[0], t.bufw[0], t.swizzle, lvl[0], lsz[0]);
        d->perf.chash_misses++; if (h0) { h0->chash = chash; h0->cpar = cpar; }
      }
    }
    uint32_t off = blob_add(d, lvl[l], lsz[l]);
    if (off == (uint32_t)-1) { d->st.blob_overflows++; unsupported(d, UNS_BLOB_OVERFLOW, lsz[l], cmd_addr); continue; }
    t.level_blob_off[l] = off; t.level_blob_bytes[l] = lsz[l]; d->st.texture_bytes += lsz[l];
  }
  if (indexed && d->clut_bytes && !cached) {
    const uint64_t ch = nge_xxh64(d->clut, d->clut_bytes, 0x5C1A7B10Bull); uint32_t off = (uint32_t)-1; unsigned i;
    for (i = 0; i < d->cb_len; i++) if (d->cb_h[i] == ch && d->cb_n[i] == d->clut_bytes && memcmp(d->blob.p + d->cb_off[i], d->clut, d->clut_bytes) == 0) { off = d->cb_off[i]; break; }
    if (off == (uint32_t)-1) { off = blob_add(d, d->clut, d->clut_bytes);
      if (off != (uint32_t)-1) { const unsigned k = d->cb_len < 8 ? d->cb_len++ : (d->cb_next++ & 7); d->cb_h[k] = ch; d->cb_off[k] = off; d->cb_n[k] = d->clut_bytes; } }
    if (off != (uint32_t)-1) { t.clut_blob_off = off; t.clut_blob_bytes = d->clut_bytes; } else { d->st.blob_overflows++; unsupported(d, UNS_BLOB_OVERFLOW, d->clut_bytes, cmd_addr); }
  }
  t.content_hash = chash;
  if (d->opt.texture_dedupe) { ss->pkey = pkey; ss->content_hash = chash; if (indexed) t.reserved0 = (uint32_t)clut_hash | 1u; }   /* GECORE-2: CLUT key without bytes */
  for (unsigned k = 0; k < 8; k++) free(own[k]);
  t.rt_id = NIMBUS_GE_NONE;
  for (uint32_t i = 0; i < d->ntgt; i++) {
    TgtRec* g = &d->tgt[i]; uint32_t bpp = g->psm == 3 ? 4 : 2, hh = g->maxh > 272 ? g->maxh : 272;
    if (t.addr[0] >= g->fb && t.addr[0] < g->fb + g->stride * bpp * hh) { t.rt_id = i; t.flags |= 1; g->flags |= NGE_TARGET_SAMPLED; break; }
  }
  t.id = d->next_tex++;
  rec_add(d, NGE_TEXTURE, 0, &t, sizeof t);
  d->texs[d->ntex++] = (TexSlot){pkey, t.id}; d->st.textures++;
  return t.id;
}

/* ---------- PRIM ---------- */
static uint32_t abgr_from_vertex(const NgeVtxLayout* L, const uint8_t* v) { NgeVertex o; nge_vtx_decode(L, v, &o); return o.has_c ? o.rgba : 0; }

/* GE memory is stable during one nge_dec_run (the same invariant as region_hash).
 * Avoid rebuilding/hashing an unchanged descriptor for every tiny indexed draw.
 * Capture hooks take the original path, and faults/unsupported outcomes are never
 * memoized: their observable diagnostics must still be counted on every use. */
static uint32_t ensure_texture(NgeDecoder* d, uint32_t cmd_addr) {
  if (!d->rhook && d->texture_memo_ok && d->texture_memo_run == d->run_epoch && d->texture_memo_wr == d->wr_epoch)
    return d->texture_memo_id;
  d->texture_memo_ok = 0;
  const uint64_t faults = d->st.mem_faults, unsupported_before = d->st.unsupported;
  const uint32_t id = ensure_texture_full(d, cmd_addr);
  if (!d->rhook && id != NIMBUS_GE_NONE && !d->oom && d->st.mem_faults == faults && d->st.unsupported == unsupported_before) {
    d->texture_memo_run = d->run_epoch; d->texture_memo_wr = d->wr_epoch;
    d->texture_memo_id = id; d->texture_memo_ok = 1;
  }
  return id;
}

static void do_prim(NgeDecoder* d, uint32_t arg, uint32_t cmd_addr, int kind) {
  uint32_t count, ptype = 0, pu = 0, pv = 0;
  if (kind == NGE_DRAW_PRIM) { count = arg & 0xFFFF; ptype = (arg >> 16) & 7; if (ptype == 7) { unsupported(d, UNS_BAD_PRIM, arg, cmd_addr); return; } }
  else { pu = arg & 0xFF; pv = (arg >> 8) & 0xFF; count = pu * pv; if (!d->opt.patch_passthrough) { unsupported(d, kind == NGE_DRAW_BEZIER ? 0x05 : 0x06, arg, cmd_addr); d->st.patches++; return; } }
  if (!count) return;
  NgeVtxLayout L; uint32_t vtype = d->reg[0x12] & 0xFFFFFF;
  if (nge_vtx_layout(vtype, &L)) { unsupported(d, UNS_BAD_VTYPE, vtype, cmd_addr); return; }
  if (!L.pfmt) { unsupported(d, UNS_BAD_VTYPE, vtype, cmd_addr); return; }
  d->st.draws++; d->st.vertices += count; if (kind == NGE_DRAW_PRIM) d->st.prims[ptype]++; else d->st.patches++;
  d->now_ns += (uint64_t)count * d->opt.cost_vertex_ns;
  uint32_t imin = 0, imax = 0, nverts, vstart = d->vaddr;
  const uint8_t* idx = NULL; uint8_t* idx_own = NULL; uint32_t idx_bytes = 0;
  if (L.idx_fmt) {
    uint32_t isz = L.idx_fmt == 1 ? 1u : 2u; idx_bytes = count * isz;
    { int clean; idx = acquire(d, d->iaddr, idx_bytes, &idx_own, &clean); } if (!idx) return;
    imin = 0xFFFF; imax = 0;
    for (uint32_t i = 0; i < count; i++) { uint32_t v = isz == 1 ? idx[i] : (uint32_t)(idx[2 * i] | (idx[2 * i + 1] << 8)); if (v < imin) imin = v; if (v > imax) imax = v; }
    d->iaddr = (d->iaddr + idx_bytes) & 0x0FFFFFFFu;
    nverts = imax - imin + 1; vstart = d->vaddr + imin * L.total;
  } else nverts = count;
  uint32_t vbytes = nverts * L.total;
  if (vbytes > MAX_DRAW_BYTES) { unsupported(d, UNS_TOO_BIG, vbytes, cmd_addr); free(idx_own); return; }
  const uint8_t* vb; uint8_t* vb_own = NULL; { int clean; vb = acquire(d, vstart, vbytes, &vb_own, &clean); }
  if (!vb) { free(idx_own); return; }
  if (!L.idx_fmt) d->vaddr = (d->vaddr + vbytes) & 0x0FFFFFFFu;
  uint32_t ambient = d->reg[0x55];
  if (d->sprite_ambient_hook && kind == NGE_DRAW_PRIM && ptype == 6 && vtype == 0x800182u &&
      !(d->reg[0xD3] & 1)) {
    ambient = d->sprite_ambient_hook(d->sprite_ambient_user, vstart, count, ambient);
  }
  ensure_state(d, ambient); ensure_target(d);
  /* clear mode: a 2-vertex sprite in through mode becomes NGE_CLEAR */
  if ((d->reg[0xD3] & 1) && kind == NGE_DRAW_PRIM && ptype == 6 && count == 2 && L.through) {
    const uint8_t* v0 = L.idx_fmt ? vb + ((idx[0] | (L.idx_fmt == 2 ? idx[1] << 8 : 0)) - imin) * L.total : vb;
    const uint8_t* v1;
    if (L.idx_fmt == 1) v1 = vb + (idx[1] - imin) * L.total; else if (L.idx_fmt == 2) v1 = vb + ((idx[2] | (idx[3] << 8)) - imin) * L.total; else v1 = vb + L.total;
    NgeVertex a, b; nge_vtx_decode(&L, v0, &a); nge_vtx_decode(&L, v1, &b);
    NimbusGeClear c; memset(&c, 0, sizeof c); c.target_id = d->cur_tgt; c.flags = (d->reg[0xD3] >> 8) & 7;
    float x0 = a.pos[0] < b.pos[0] ? a.pos[0] : b.pos[0], x1 = a.pos[0] < b.pos[0] ? b.pos[0] : a.pos[0];
    float y0 = a.pos[1] < b.pos[1] ? a.pos[1] : b.pos[1], y1 = a.pos[1] < b.pos[1] ? b.pos[1] : a.pos[1];
    if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0; if (x1 > 65535) x1 = 65535; if (y1 > 65535) y1 = 65535; if (x1 < 0) x1 = 0; if (y1 < 0) y1 = 0;
    c.x0 = (uint16_t)x0; c.y0 = (uint16_t)y0; c.x1 = (uint16_t)x1; c.y1 = (uint16_t)y1;
    c.color = abgr_from_vertex(&L, v1); float z = b.pos[2]; c.depth = z < 0 ? 0 : z > 65535 ? 65535 : (uint32_t)z;
    rec_add(d, NGE_CLEAR, 0, &c, sizeof c); d->st.clears++;
    free(vb_own); free(idx_own); return;
  }
  uint32_t tex = NIMBUS_GE_NONE;
  if ((d->reg[0x1E] & 1) && !(d->reg[0xD3] & 1) && L.tfmt) tex = ensure_texture(d, cmd_addr);
  else if ((d->reg[0x1E] & 1) && !(d->reg[0xD3] & 1) && !L.tfmt && ((d->reg[0xC0] & 3) || kind != NGE_DRAW_PRIM)) tex = ensure_texture(d, cmd_addr);   /* texture matrix / env map generate UVs; FIX17: a Bezier/spline patch generates its own UVs, so it samples the bound texture too (Another Road's stage floor patches were drawn untextured) */
  if ((d->reg[0xD3] & 1) && !(kind == NGE_DRAW_PRIM && ptype == 6)) unsupported(d, UNS_CLEAR_NONSPRITE, ptype, cmd_addr);
  NimbusGeDraw dr; memset(&dr, 0, sizeof dr);
  dr.state_id = d->cur_state; dr.target_id = d->cur_tgt; dr.texture_id = tex; dr.prim = (uint8_t)ptype; dr.kind = (uint8_t)kind;
  dr.clear = (d->reg[0xD3] & 1) ? (uint8_t)((d->reg[0xD3] >> 8) & 7) | 0x80 : 0; dr.vtype = vtype; dr.vertex_count = count;
  uint8_t compact_idx[COMPACT_INDEX_LIMIT * 2u]; const uint8_t* snapshot_idx = idx;
  uint32_t voff = (uint32_t)-1;
  if (L.idx_fmt && kind == NGE_DRAW_PRIM && !(d->reg[0xD3] & 1) &&
      count <= COMPACT_INDEX_LIMIT && (uint64_t)nverts > (uint64_t)count * 4u) {
    uint32_t compact_vertices = 0;
    const int compact = blob_add_compact_vertices(d, vb, idx, count, L.idx_fmt == 1 ? 1u : 2u,
                                                  L.total, imin, imax, compact_idx, &voff, &compact_vertices);
    if (compact > 0) { snapshot_idx = compact_idx; vbytes = compact_vertices * L.total; imin = 0; imax = compact_vertices - 1; }
    else if (!compact) voff = blob_add(d, vb, vbytes);
  } else voff = blob_add(d, vb, vbytes);
  if (voff == (uint32_t)-1) { d->st.blob_overflows++; unsupported(d, UNS_BLOB_OVERFLOW, vbytes, cmd_addr); free(vb_own); free(idx_own); return; }
  dr.vtx_blob_off = voff; dr.vtx_bytes = vbytes;
  if (idx_bytes) { uint32_t ioff = blob_add(d, snapshot_idx, idx_bytes); if (ioff == (uint32_t)-1) { d->st.blob_overflows++; unsupported(d, UNS_BLOB_OVERFLOW, idx_bytes, cmd_addr); free(vb_own); free(idx_own); return; }
    dr.idx_blob_off = ioff; dr.idx_bytes = idx_bytes; dr.index_min = imin; dr.index_max = imax; }
  if (kind != NGE_DRAW_PRIM) { dr.patch_u = (uint16_t)pu; dr.patch_v = (uint16_t)pv; dr.patch_div_s = d->reg[0x36] & 0xFF; dr.patch_div_t = (d->reg[0x36] >> 8) & 0xFF;
    dr.patch_prim = d->reg[0x37] & 3; dr.patch_flags = kind == NGE_DRAW_SPLINE ? (uint8_t)((arg >> 16) & 15) : 0; }
  dr.list_id = d->cur_list_id; dr.cmd_addr = cmd_addr;
  rec_add(d, NGE_DRAW, 0, &dr, sizeof dr);
  free(vb_own); free(idx_own);
}

static void do_trxkick(NgeDecoder* d, uint32_t arg, uint32_t cmd_addr) {
  uint32_t sb = fold_vram((d->reg[0xB2] & 0xFFFFFFu) | ((d->reg[0xB3] & 0xFF0000u) << 8)), ss = d->reg[0xB3] & 0xFFFF;
  uint32_t db = fold_vram((d->reg[0xB4] & 0xFFFFFFu) | ((d->reg[0xB5] & 0xFF0000u) << 8)), ds = d->reg[0xB5] & 0xFFFF;
  uint32_t sx = d->reg[0xEB] & 0x3FF, sy = (d->reg[0xEB] >> 10) & 0x3FF, dx = d->reg[0xEC] & 0x3FF, dy = (d->reg[0xEC] >> 10) & 0x3FF;
  uint32_t w = (d->reg[0xEE] & 0x3FF) + 1, h = ((d->reg[0xEE] >> 10) & 0x3FF) + 1, bpp = (arg & 1) ? 4 : 2;
  uint8_t row[1024 * 4];
  NimbusGeTransfer t = {sb, ss, db, ds, (uint16_t)sx, (uint16_t)sy, (uint16_t)dx, (uint16_t)dy, (uint16_t)w, (uint16_t)h, bpp};
  (void)cmd_addr;
  if (!d->mem.write) { unsupported(d, 0xEA, arg, cmd_addr); return; }
  const int from_copy = copy_held(d, (sb + (sy * ss + sx) * bpp) & 0x0FFFFFFFu, ss, bpp, w, h) != NULL;
  d->wr_epoch++;                                  /* any cached content hash may now be stale */
  for (uint32_t y = 0; y < h; y++) {
    uint32_t sa = (sb + ((sy + y) * ss + sx) * bpp) & 0x0FFFFFFFu, da = (db + ((dy + y) * ds + dx) * bpp) & 0x0FFFFFFFu;
    if (mem_read(d, sa, row, w * bpp)) break;
    if (d->mem.write(d->mem.user, da, row, w * bpp)) { d->st.mem_faults++; break; }
  }
  if (is_vram(sb) || from_copy) copy_remember(d, (db + (dy * ds + dx) * bpp) & 0x0FFFFFFFu, ds, w, h, bpp);
  d->now_ns += (uint64_t)w * h * bpp * d->opt.cost_byte_ns;
  ensure_state(d, d->reg[0x55]);
  /* GECORE-2: a transfer INTO VRAM may land in a live render target; the renderer has no guest memory, so the source pixels travel
   * with it: an NGE_TEXTURE (flags NGE_TEX_TRANSFER_SOURCE, w x h texels of bpp bytes, packed rows) right before the record, and
   * NGE_TRANSFER_HAS_BYTES on the record. Frames without VRAM-destination transfers are byte-identical to before. */
  unsigned rflags = from_copy ? NGE_TRANSFER_FROM_COPY : 0;
  if ((db & 0x0FE00000u) == 0x04000000u && (size_t)w * h * bpp <= (4u << 20) && d->ntex < MAX_TEXTURES) {
    size_t n = (size_t)w * h * bpp; uint8_t* px = (uint8_t*)malloc(n); int ok = px != NULL;
    for (uint32_t y = 0; ok && y < h; y++) {
      uint32_t sa = (sb + ((sy + y) * ss + sx) * bpp) & 0x0FFFFFFFu;
      if (mem_read(d, sa, px + (size_t)y * w * bpp, w * bpp)) ok = 0;
    }
    uint32_t off = ok ? blob_add(d, px, n) : (uint32_t)-1;
    if (ok && off == (uint32_t)-1) { d->st.blob_overflows++; unsupported(d, UNS_BLOB_OVERFLOW, (uint32_t)n, cmd_addr); }
    if (off != (uint32_t)-1) {
      NimbusGeTexture tx; memset(&tx, 0, sizeof tx);
      tx.psm = bpp == 4 ? 3 : 0; tx.levels = 1; tx.addr[0] = (sb + (sy * ss + sx) * bpp) & 0x0FFFFFFFu; tx.bufw[0] = (uint16_t)w; tx.w[0] = (uint16_t)w; tx.h[0] = (uint16_t)h;
      tx.level_blob_off[0] = off; tx.level_blob_bytes[0] = (uint32_t)n; tx.rt_id = NIMBUS_GE_NONE; tx.flags = NGE_TEX_TRANSFER_SOURCE;
      tx.id = d->next_tex++;
      rec_add(d, NGE_TEXTURE, 0, &tx, sizeof tx); rflags |= NGE_TRANSFER_HAS_BYTES;
    }
    free(px);
  }
  rec_add(d, NGE_TRANSFER, rflags, &t, sizeof t); d->st.transfers++;
}

static void do_cload(NgeDecoder* d, uint32_t arg, uint32_t cmd_addr) {
  d->texture_memo_ok = 0;   /* CLOAD changes the loaded palette even when its registers are unchanged. */
  /* A CLOAD block is 32 bytes (pspgu: "blocks of 8 entries", i.e. 8 x 32-bit): 8 entries of an 8888 palette, 16 of a 16-bit one
   * (GECORE-2: was 8 entries for every format, which loaded half of a 16-bit palette; TTT's ID-edge palette needs all 256). */
  uint32_t esz = (d->reg[0xC5] & 3) == 3 ? 4 : 2, n = (arg & 0xFFFFFF) * (32u / esz);
  d->clut_addr = fold_vram((d->reg[0xB0] & 0xFFFFFFu) | ((d->reg[0xB1] & 0x0F0000u) << 8));
  d->clut_psm_loaded = d->reg[0xC5] & 3; d->clut_hash_ok = 0;
  if (n * esz > 4096) { unsupported(d, UNS_BAD_CLUT, arg, cmd_addr); n = 4096 / esz; }
  d->clut_entries = n; d->clut_bytes = n * esz;
  if (n) mem_read(d, d->clut_addr, d->clut, d->clut_bytes);
}

/* ---------- list execution ---------- */
static void emit_sig(NgeDecoder* d, unsigned kind, NgeList* l, uint32_t arg, uint32_t end_arg, uint32_t addr) {
  NimbusGeEvent e = {l->id, arg, end_arg, addr, d->now_ns};
  rec_add(d, kind, 0, &e, sizeof e); push_event(d, kind, &e);
}
static void list_event(NgeDecoder* d, NgeList* l, unsigned flags) {
  NimbusGeEvent e = {l->id, l->start, 0, l->pc, d->now_ns}; rec_add(d, NGE_LIST, flags, &e, sizeof e);
}

/* GE list visibility, evaluated on the CPU because BJUMP changes the program
 * counter before the renderer sees any draw records. The register/matrix
 * packing follows ge_regs.cpp. No guest pointer survives a callback. */
static float bbox_float(uint32_t bits) {
  float value;
  memcpy(&value, &bits, sizeof value);
  return value;
}

static void bbox_transform(const uint32_t* matrix, unsigned height, const float in[3], float* out) {
  for (unsigned r = 0; r < height; ++r)
    out[r] = bbox_float(matrix[r]) * in[0] + bbox_float(matrix[height+r]) * in[1] +
             bbox_float(matrix[2*height+r]) * in[2] + bbox_float(matrix[3*height+r]);
}

/* Each bit is an outside half-space. A box is certainly outside only if
 * every tested corner lies outside at least one common plane. */
static unsigned bbox_planes(const NgeDecoder* d, const NgeVtxLayout* layout, const uint8_t* bytes) {
  float position[3] = {0}, weights[8] = {0};
  for (unsigned m = 0; m < layout->morph; ++m) {
    NgeVertex vertex;
    nge_vtx_decode(layout, bytes + m * layout->size, &vertex);
    float amount = layout->morph == 1 ? 1.0f : bbox_float(d->morph[m]);
    for (unsigned i = 0; i < 3; ++i) position[i] += amount * vertex.pos[i];
    for (unsigned i = 0; i < layout->nweights; ++i) weights[i] += amount * vertex.w[i];
  }
  float clip[4] = {position[0], position[1], position[2], 1.0f};
  if (!layout->through) {
    if (layout->nweights) {
      float sum[3] = {0};
      for (unsigned bone = 0; bone < layout->nweights; ++bone) {
        float part[3];
        bbox_transform(d->bone + 12 * bone, 3, position, part);
        for (unsigned k = 0; k < 3; ++k) sum[k] += weights[bone] * part[k];
      }
      memcpy(position, sum, sizeof sum);
    }
    float world[3], view[3];
    bbox_transform(d->world, 3, position, world);
    bbox_transform(d->view, 3, world, view);
    bbox_transform(d->proj, 4, view, clip);
  }
  const float w = clip[3];
  unsigned planes = w > 0.0f ? 0u : 64u;
  if (!layout->through && (d->reg[0x1C] & 1u)) {
    if (clip[2] < -w) planes |= 16u;
    if (clip[2] >  w) planes |= 32u;
  }
  for (unsigned axis = 0; axis < 2; ++axis) {
    unsigned lo = 0, hi = 1023;
    const unsigned shift = 10u * axis;
    for (unsigned i = 0; i < 2; ++i) {
      const unsigned start = i ? 0xD4u : 0x15u;
      uint32_t a = d->reg[start], b = d->reg[start+1u];
      unsigned low = (a >> shift) & 1023u, high = (b >> shift) & 1023u;
      if (a && low > lo) lo = low;
      if (b && high < hi) hi = high;
    }
    if (lo > hi) return 127u;
    const float offset = (float)(d->reg[0x4C+axis] & 0xFFFFu) / 16.0f;
    const float scale = nge_ge_float(d->reg[0x42+axis]);
    const float center = nge_ge_float(d->reg[0x45+axis]);
    const float coordinate = layout->through ? clip[axis] : scale * clip[axis] + (center - offset) * w;
    /* Reaching the outside of the 12-bit screen turns off that side's
     * rejection. The upper endpoint of the raster region is inclusive. */
    if ((layout->through || offset + lo > 0) && coordinate < ((float)lo - 1.0f) * w)
      planes |= 1u << (2u * axis);
    if ((layout->through || offset + hi < 4095.0f) && coordinate > (float)(hi + 1u) * w)
      planes |= 2u << (2u * axis);
  }
  return planes;
}

static void bbox_command(NgeDecoder* d, uint32_t arg, uint32_t pc) {
  const unsigned count = arg & 0xFFFFu;
  const uint32_t type = d->reg[0x12] & 0xFFFFFFu;
  const unsigned index_type = (type >> 11) & 3u;
  const unsigned index_bytes = index_type ? 1u << (index_type - 1u) : 0;
  NgeVtxLayout layout;
  uint8_t vertex[8 * 68];  /* 8 morphs, 8 weights, ST, color, normal and XYZ */
  d->bbox_visible = 0;
  if (!count) return;
  if (nge_vtx_layout(type & ~(3u << 11), &layout) || !layout.pfmt || layout.total > sizeof vertex) {
    unsupported(d, UNS_BAD_VTYPE, type, pc);
    return;
  }
  unsigned common = 127u;
  for (unsigned i = 0; i < count; ++i) {
    uint32_t index = i;
    if (index_bytes) {
      index = 0;
      if (mem_read(d, d->iaddr + index_bytes * i, &index, index_bytes)) return;
    }
    if (mem_read(d, d->vaddr + index * layout.total, vertex, layout.total)) return;
    common &= bbox_planes(d, &layout, vertex);
    if ((i & 7u) == 7u || i + 1u == count) {
      if (common == 0) d->bbox_visible = 1;
      common = 127u;
    }
  }
  if (index_bytes) d->iaddr = (d->iaddr + count * index_bytes) & 0x0FFFFFFFu;
  else d->vaddr = (d->vaddr + count * layout.total) & 0x0FFFFFFFu;
}

/* A SIGNAL call has a separate stack. The invoked list gets a fresh pair
 * of hardware CALL slots. The caller keeps its return addresses and offsets. */
static NgeRunResult live_signal(NgeDecoder* d, NgeList* l, unsigned behavior,
                                uint32_t target, uint32_t arg, uint32_t at) {
  switch (behavior) {
    case 0x01:
      l->state = NGE_LS_PAUSED;
      l->signal_pending = 1;
      return NGE_RUN_PAUSED;
    case 0x03: case 0x08:
      d->finish_action = behavior;
      break;
    case 0x10: case 0x11: case 0x13: case 0x14: case 0x15: case 0x16: {
      if (behavior == 0x11 || behavior == 0x14 || behavior == 0x16) {
        if (d->signal_depth >= 32) {
          unsupported(d, UNS_STACK_OVERFLOW, arg, at);
          return NGE_RUN_ERROR;
        }
        unsigned i = d->signal_depth++;
        d->signal_stack[i].pc = l->pc;
        d->signal_stack[i].offset = d->offset_addr;
        d->signal_stack[i].depth = l->depth;
        memcpy(d->signal_stack[i].stack, l->stack, sizeof l->stack);
        memcpy(d->signal_stack[i].saved_offsets, d->call_offset, sizeof d->call_offset);
        l->depth = 0;
      }
      uint32_t base = behavior >= 0x15 ? d->offset_addr : behavior >= 0x13 ? at : 0;
      l->pc = (base + target) & 0x0FFFFFFCu;
      break;
    }
    case 0x12: {
      if (!d->signal_depth) {
        unsupported(d, UNS_RET_UNDERFLOW, arg, at);
        return NGE_RUN_ERROR;
      }
      unsigned i = --d->signal_depth;
      l->pc = d->signal_stack[i].pc;
      d->offset_addr = d->signal_stack[i].offset;
      l->depth = d->signal_stack[i].depth;
      memcpy(l->stack, d->signal_stack[i].stack, sizeof l->stack);
      memcpy(d->call_offset, d->signal_stack[i].saved_offsets, sizeof d->call_offset);
      break;
    }
    case 0x00: case 0x02: case 0xF0: case 0xFF: break;
    default:
      unsupported(d, UNS_SIGNAL_BEHAVIOUR, arg, at);
      return NGE_RUN_ERROR;
  }
  return NGE_RUN_DONE;
}

NgeRunResult nge_dec_run(NgeDecoder* d, NgeList* l) {
  if (d->live_lists && d->stop_after_resume) {
    d->stop_after_resume = 0;
    l->state = NGE_LS_COMPLETED;
    list_event(d, l, 2);
    return NGE_RUN_DONE;
  }
  if (d->live_lists && l->state == NGE_LS_QUEUED) {
    d->signal_depth = d->finish_action = 0;
  }
  if (l->state == NGE_LS_COMPLETED) return NGE_RUN_DONE;
  if (l->state == NGE_LS_ERROR) return NGE_RUN_ERROR;
  if (l->state == NGE_LS_QUEUED) { d->st.lists++; list_event(d, l, 1); }
  l->state = NGE_LS_RUNNING; d->cur_list_id = l->id;
  d->run_epoch++;     /* guest memory can only change between runs (or by this decoder's own TRXKICK, which bumps wr_epoch) */
  uint32_t budget = d->opt.max_cmds_per_run;
  for (;;) {
    if (l->stall && l->pc == l->stall) return NGE_RUN_STALLED;
    if (!budget--) { d->st.run_limits++; return NGE_RUN_LIMIT; }
    uint32_t cmd, at = l->pc;
    if (d->rhook) d->rhook(d->rhook_user, at, 4);
    if (!d->mem.read || d->mem.read(d->mem.user, at, &cmd, 4)) { d->st.mem_faults++; d->st.list_errors++; l->state = NGE_LS_ERROR; unsupported(d, UNS_MEM_FAULT, 0, at); return NGE_RUN_ERROR; }
    unsigned op = cmd >> 24; uint32_t arg = cmd & 0xFFFFFF;
    l->pc = (at + 4) & 0x0FFFFFFFu;
    if (op == 0x0E || op == 0x0F) { if (l->stall && l->pc == l->stall) { l->pc = at; return NGE_RUN_STALLED; } }  /* wait for the END that follows */
    d->st.cmds++; d->st.cmd_hist[op]++; d->now_ns += d->opt.cost_cmd_ns;
    uint32_t old = d->reg[op]; d->reg[op] = cmd;
    if (old != cmd) {
      if ((op >= 0xA0 && op <= 0xAF) || (op >= 0xB8 && op <= 0xBF) || op == 0xC2 || op == 0xC3 || op == 0xC5)
        d->texture_memo_ok = 0;
      if (!is_nonstate(op)) { d->state_dirty = 1; d->chg |= NGE_STATE_CHANGED_REGS; }
    }
    switch (op) {
      case 0x00: case 0x10: case 0x12: break;
      case 0x01: d->vaddr = resolve(d, arg); break;
      case 0x02: d->iaddr = resolve(d, arg); break;
      case 0x04: do_prim(d, arg, at, NGE_DRAW_PRIM); break;
      case 0x05: do_prim(d, arg, at, NGE_DRAW_BEZIER); break;
      case 0x06: do_prim(d, arg, at, NGE_DRAW_SPLINE); break;
      case 0x07:
        d->st.bboxes++;
        if (d->live_lists) bbox_command(d, arg, at);
        else d->bbox_visible = 1;  /* original capture behavior */
        break;
      case 0x08: d->st.jumps++; l->pc = resolve(d, arg) & ~3u; break;
      case 0x09: d->st.bjumps++; if (!d->bbox_visible) l->pc = resolve(d, arg) & ~3u; break;
      case 0x0A:
        d->st.calls++;
        if (d->live_lists) {
          if (l->depth == 2) break;
          d->call_offset[l->depth] = d->offset_addr;
        }
        if (l->depth >= 2) { d->st.list_errors++; unsupported(d, UNS_STACK_OVERFLOW, arg, at); l->state = NGE_LS_ERROR; return NGE_RUN_ERROR; }
        l->stack[l->depth++] = l->pc; l->pc = resolve(d, arg) & ~3u; break;
      case 0x0B:
        d->st.rets++;
        if (d->live_lists && l->depth) d->offset_addr = d->call_offset[l->depth - 1u];
        if (!l->depth) { d->st.list_errors++; unsupported(d, UNS_RET_UNDERFLOW, arg, at); l->state = NGE_LS_ERROR; return NGE_RUN_ERROR; }
        l->pc = l->stack[--l->depth]; break;
      case 0x0C: l->state = NGE_LS_COMPLETED; list_event(d, l, 2); return NGE_RUN_DONE;
      case 0x0E: case 0x0F: {
        uint32_t nw = 0, end_arg = 0; int has_end = 0;
        if (!mem_read(d, l->pc, &nw, 4) && (nw >> 24) == 0x0C) { has_end = 1; end_arg = nw & 0xFFFFFF; l->pc = (l->pc + 4) & 0x0FFFFFFFu; d->st.cmds++; d->st.cmd_hist[0x0C]++; d->reg[0x0C] = nw; }
        if (op == 0x0F) {
          unsigned action = d->finish_action;
          d->finish_action = 0;
          if (action == 0x08 && has_end) break;
          d->st.finishes++; emit_sig(d, NGE_FINISH, l, arg, end_arg, at);
          if (action == 0x03 && has_end) {
            d->stop_after_resume = 1;
            l->signal_pending = 1;
            l->state = NGE_LS_PAUSED;
            return NGE_RUN_PAUSED;
          }
          if (has_end) { l->state = NGE_LS_COMPLETED; list_event(d, l, 2); return NGE_RUN_DONE; }
          break;
        }
        d->st.signals++; emit_sig(d, NGE_SIGNAL, l, arg, end_arg, at);
        unsigned beh = (arg >> 16) & 0xFF; uint32_t tgt = (((arg & 0xFFFF) << 16) | (end_arg & 0xFFFF)) & 0x0FFFFFFCu;
        if (d->live_lists && has_end) {
          NgeRunResult r = live_signal(d, l, beh, tgt, arg, at);
          if (r != NGE_RUN_DONE) return r;
          break;
        }
        switch (beh) {                                  /* behaviours per the uOFW sceGe documentation */
          case 0x00: case 0x01: case 0x02: case 0x03: case 0x08: case 0xF0: case 0xFF: break;   /* HLE acts on the event */
          case 0x10: l->pc = tgt; break;
          case 0x11:
            if (l->depth >= 2) { d->st.list_errors++; unsupported(d, UNS_STACK_OVERFLOW, arg, at); l->state = NGE_LS_ERROR; return NGE_RUN_ERROR; }
            l->stack[l->depth++] = l->pc; l->pc = tgt; break;
          case 0x12:
            if (!l->depth) { d->st.list_errors++; unsupported(d, UNS_RET_UNDERFLOW, arg, at); l->state = NGE_LS_ERROR; return NGE_RUN_ERROR; }
            l->pc = l->stack[--l->depth]; break;
          default: unsupported(d, UNS_SIGNAL_BEHAVIOUR, arg, at); break;       /* R/O jump/call, TBP/CBP behaviours: trap loudly */
        }
        break;
      }
      case 0x13: d->offset_addr = (arg << 8) & 0x0FFFFFFFu; break;
      case 0x14: d->offset_addr = at & 0x0FFFFFFFu; break;     /* UNVERIFIED: origin = address of the ORIGIN command */
      case 0x2A: d->bi = arg; d->chg |= NGE_STATE_CHANGED_BONES; break;
      case 0x2B: if (d->bi < 96) { if (d->bone[d->bi] != arg << 8) { d->state_dirty = 1; d->chg |= NGE_STATE_CHANGED_BONES; } d->bone[d->bi] = arg << 8; } d->bi++; break;
      case 0x2C: case 0x2D: case 0x2E: case 0x2F: case 0x30: case 0x31: case 0x32: case 0x33:
        if (d->morph[op - 0x2C] != arg << 8) { d->morph[op - 0x2C] = arg << 8; d->state_dirty = 1; d->chg |= NGE_STATE_CHANGED_REGS; } break;
      case 0x3A: d->wi = arg & 0xFFFF; break;
      case 0x3C: d->vi = arg & 0xFFFF; break;
      case 0x3E: d->pi = arg & 0xFFFF; break;
      case 0x40: d->ti = arg & 0xFFFF; break;
#define MATW(code, arr, idx, n) case code: if (d->idx < n) { if (d->arr[d->idx] != arg << 8) { d->arr[d->idx] = arg << 8; d->state_dirty = 1; d->chg |= NGE_STATE_CHANGED_MATRICES; } } d->idx++; break;
      MATW(0x3B, world, wi, 12) MATW(0x3D, view, vi, 12) MATW(0x3F, proj, pi, 16) MATW(0x41, tex, ti, 12)
#undef MATW
      case 0xC4: do_cload(d, arg, at); break;
      case 0xEA: do_trxkick(d, arg, at); break;
      case 0xF0: case 0xF1: case 0xF2: case 0xF3: case 0xF4: case 0xF5: case 0xF6: case 0xF7: case 0xF8: case 0xF9:
        if (arg) unsupported(d, op, arg, at);   /* 2.0: 0 = the sceGeInit reset value (uOFW save_regs); any other value has no implemented meaning: loud */
        break;
      case 0xFF:                                /* 2.0: FILL_FF, outside the command register file (uOFW sceGeGetCmd bound); counted in cmd_hist */
        if (arg) unsupported(d, op, arg, at);   /* only the FF000000 word games were seen to send is accepted; anything else: loud */
        break;
      default:
        if (!nge_op_known(op)) unsupported(d, op, arg, at);
        break;
    }
  }
}
NgeRunResult nge_list_resume(NgeDecoder* d, NgeList* l) { l->signal_pending = 0; return nge_dec_run(d, l); }

/* ---------- display / seal ---------- */
void nge_dec_display(NgeDecoder* d, uint32_t fb_addr, uint32_t stride, uint32_t psm, uint64_t field) {
  NimbusGeDisplay disp; memset(&disp, 0, sizeof disp);
  disp.fb_addr = fold_vram(fb_addr); disp.stride = stride; disp.psm = psm; disp.field = field; disp.target_id = NIMBUS_GE_NONE;
  size_t off = rec_add(d, NGE_DISPLAY, 0, &disp, sizeof disp);
  if (d->ndisp < 8) { d->disp_rec[d->ndisp] = off; d->disp_fb[d->ndisp] = disp.fb_addr; d->disp_psm[d->ndisp] = psm; d->ndisp++; }
}
/* Resolved at seal: the flip usually shows the buffer drawn in the PREVIOUS frame (double buffering) and arrives before this frame's draws, so a target
 * matching the displayed address (and pixel format) is looked up in the whole frame; when none exists a draw-less target record is appended for it. */
static void resolve_displays(NgeDecoder* d) {
  for (uint32_t k = 0; k < d->ndisp; k++) {
    uint32_t id = NIMBUS_GE_NONE;
    for (uint32_t i = 0; i < d->ntgt; i++) if (d->tgt[i].fb == d->disp_fb[k] && d->tgt[i].psm == d->disp_psm[k]) { id = i; break; }
    if (id == NIMBUS_GE_NONE) for (uint32_t i = 0; i < d->ntgt; i++) if (d->tgt[i].fb == d->disp_fb[k]) { id = i; break; }
    if (id == NIMBUS_GE_NONE && d->ntgt < MAX_TARGETS && d->disp_rec[k] != (size_t)-1) {
      NimbusGeDisplay* dp = (NimbusGeDisplay*)(void*)(d->recs.p + d->disp_rec[k]);
      TgtRec t; memset(&t, 0, sizeof t); t.fb = d->disp_fb[k]; t.stride = dp->stride; t.psm = d->disp_psm[k] & 3; t.maxw = 480; t.maxh = 272; t.rec_off = (size_t)-1;
      id = d->ntgt; d->tgt[d->ntgt++] = t;
      NimbusGeTarget nt; memset(&nt, 0, sizeof nt); nt.id = id; nt.fb_addr = t.fb; nt.fb_stride = t.stride; nt.fb_psm = t.psm; nt.width = 480; nt.height = 272;
      size_t o = rec_add(d, NGE_TARGET, 0, &nt, sizeof nt); d->tgt[id].rec_off = o;
    }
    if (d->disp_rec[k] != (size_t)-1) ((NimbusGeDisplay*)(void*)(d->recs.p + d->disp_rec[k]))->target_id = id;
    d->display_target = id;
  }
}

static const uint32_t kRecSize[12] = {0, sizeof(NimbusGeState), sizeof(NimbusGeTarget), sizeof(NimbusGeTexture), sizeof(NimbusGeDraw), sizeof(NimbusGeClear),
  sizeof(NimbusGeTransfer), sizeof(NimbusGeEvent), sizeof(NimbusGeEvent), sizeof(NimbusGeEvent), sizeof(NimbusGeDisplay), sizeof(NimbusGeUnsupported)};
uint64_t nge_frame_digest(const void* f, size_t n) { return nge_xxh64(f, n, 0); }

void* nge_dec_seal(NgeDecoder* d, uint32_t flags, uint64_t field, uint64_t frame_seq, size_t* bytes) {
  /* A flip is itself a record. Test before resolve_displays appends a
   * synthetic target. A different buffer, format or stride still needs
   * presentation even when the guest has executed no commands. */
  if (d->opt.repeat_display) {
    const int valid = d->ndisp == 1 && d->disp_rec[0] != (size_t)-1 &&
                      !(flags & (NGE_FRAME_BLANK | NGE_FRAME_REPEAT)) && !d->oom && !d->nuns && !d->uns_dropped;
    if (valid) {
      const NimbusGeDisplay* display = (const NimbusGeDisplay*)(const void*)(d->recs.p + d->disp_rec[0]);
      if (d->last_display_valid && d->rec_count == 1 && d->display_cmds == d->st.cmds &&
          d->last_fb == display->fb_addr && d->last_psm == display->psm && d->last_stride == display->stride)
        flags |= NGE_FRAME_REPEAT;
      d->last_fb = display->fb_addr;
      d->last_psm = display->psm;
      d->last_stride = display->stride;
      d->display_cmds = d->st.cmds;
    }
    d->last_display_valid = valid;
  }
  resolve_displays(d);
  size_t blob_off = (sizeof(NimbusGeFrameHeader) + d->recs.n + 15u) & ~(size_t)15, blob_bytes = (d->blob.n + 15u) & ~(size_t)15;
  size_t total = blob_off + blob_bytes; uint8_t* f = NULL;
  if (d->pool && !d->oom && blob_off + 16u <= d->blob_front && buf_grow(d, &d->blob, blob_bytes - d->blob.n + 16u)) {
    f = d->blob.p - blob_off;   /* in place: the blob already sits at f + blob_off */
    const size_t cap = d->blob_front + d->blob.cap; memcpy(f - 16, &d->blob_base, sizeof d->blob_base); memcpy(f - 8, &cap, sizeof cap);
  } else if (d->pool && !d->oom) {   /* records outgrew the reserve: a pooled copy (same bytes) */
    size_t cap = 0; uint8_t* b = pool_get(d->pool, 16u + total, &cap);
    if (b) {
      void* base = b;
      f = b + 16;
      memcpy(b, &base, sizeof base);
      memcpy(b + 8, &cap, sizeof cap);
      if (d->blob.n) memcpy(f + blob_off, d->blob.p, d->blob.n);
    }
  } else f = d->oom ? NULL : (uint8_t*)malloc(total ? total : 1);   /* every byte is written below: no calloc zero pass */
  if (!f) { d->last_display_valid = 0; d->st.list_errors++; if (bytes) *bytes = 0; goto reset; }
  { NimbusGeFrameHeader h; memset(&h, 0, sizeof h);
    h.magic = NIMBUS_GE_FRAME_MAGIC; h.version = NIMBUS_GE_STREAM_VERSION; h.header_bytes = sizeof h; h.total_bytes = (uint32_t)total;
    h.record_bytes = (uint32_t)d->recs.n; h.blob_offset = (uint32_t)blob_off; h.blob_bytes = (uint32_t)blob_bytes; h.record_count = d->rec_count;
    h.console = d->opt.console; h.view = d->opt.view; h.flags = (uint8_t)(flags | (d->rec_count ? 0 : NGE_FRAME_REPEAT)); h.field = field; h.frame_seq = frame_seq;
    if (d->opt.repeat_by_hash && d->rec_count && !(flags & NGE_FRAME_BLANK)) {   /* PERF: identical display list -> identical picture */
      NgeXxh64 hs; nge_xxh64_init(&hs, 0x5EA1); nge_xxh64_update(&hs, d->recs.p, d->recs.n); if (d->blob.n) nge_xxh64_update(&hs, d->blob.p, d->blob.n);
      const uint64_t sh = nge_xxh64_digest(&hs) ^ ((uint64_t)d->display_target << 32) ^ d->nuns;
      if (d->seal_hash_ok && sh == d->seal_hash) { h.flags |= NGE_FRAME_REPEAT; d->st.repeat_hash_hits++; }
      d->seal_hash = sh; d->seal_hash_ok = 1;
    } else d->seal_hash_ok = 0;
    h.display_target = d->display_target; h.unsupported = d->nuns + d->uns_dropped;
    memcpy(f, &h, sizeof h);
    uint8_t* rp = f + sizeof h; memcpy(rp, d->recs.p, d->recs.n); if (d->blob.n && !d->pool) memcpy(f + blob_off, d->blob.p, d->blob.n);
    memset(f + sizeof h + d->recs.n, 0, blob_off - (sizeof h + d->recs.n)); memset(f + blob_off + d->blob.n, 0, total - (blob_off + d->blob.n));   /* the alignment gaps */
    /* patch targets and unsupported counts, then blob offsets */
    for (uint32_t i = 0; i < d->ntgt; i++) if (d->tgt[i].rec_off != (size_t)-1) { NimbusGeTarget* t = (NimbusGeTarget*)(void*)(rp + d->tgt[i].rec_off);
      uint32_t w = d->tgt[i].maxw, hh = d->tgt[i].maxh; if (w > 0xFFFF) w = 0xFFFF; if (hh > 0xFFFF) hh = 0xFFFF; t->width = (uint16_t)w; t->height = (uint16_t)hh; t->flags |= d->tgt[i].flags; }
    for (uint32_t i = 0; i < d->nuns; i++) if (d->uns[i].rec_off != (size_t)-1) ((NimbusGeUnsupported*)(void*)(rp + d->uns[i].rec_off))->count = d->uns[i].count;
    size_t pos = 0;
    while (pos + sizeof(NimbusGeRecord) <= d->recs.n) {
      NimbusGeRecord r; memcpy(&r, rp + pos, sizeof r); uint8_t* pl = rp + pos + sizeof r;
      if (r.kind == NGE_TEXTURE) { NimbusGeTexture* t = (NimbusGeTexture*)(void*)pl; for (int k = 0; k < 8; k++) if (t->level_blob_bytes[k]) t->level_blob_off[k] += (uint32_t)blob_off;
        if (t->clut_blob_bytes) t->clut_blob_off += (uint32_t)blob_off; }
      else if (r.kind == NGE_DRAW) { NimbusGeDraw* dr = (NimbusGeDraw*)(void*)pl; if (dr->vtx_bytes) dr->vtx_blob_off += (uint32_t)blob_off; if (dr->idx_bytes) dr->idx_blob_off += (uint32_t)blob_off; }
      pos += sizeof r + ((r.bytes + 7u) & ~7u);
    }
    if (bytes) *bytes = total; d->st.frames++;
  }
reset:
  if (d->pool) {
    const int handed = f && d->blob_base && f == d->blob.p - blob_off;   /* this buffer is the frame now: take a fresh one */
    d->rec_hint = d->recs.n > d->rec_hint ? d->recs.n : (d->rec_hint * 7 + d->recs.n) / 8;
    if (handed) { d->blob_base = NULL; d->blob.p = NULL; d->blob.cap = 0; d->blob.n = 0; if (!pool_blob_attach(d)) { /* oom flagged: next seal fails */ } }
    else if (d->blob_base && d->blob_front < (((sizeof(NimbusGeFrameHeader) + d->rec_hint + 15u) & ~(size_t)15) + 16u)) {   /* reserve too small: re-layout */
      pool_put(d->pool, d->blob_base, d->blob_front + d->blob.cap); d->blob_base = NULL; d->blob.p = NULL; d->blob.cap = 0; pool_blob_attach(d);
    }
  }
  d->recs.n = 0; d->blob.n = 0; d->cb_len = 0; d->cb_next = 0; d->rec_count = 0; d->oom = 0; d->next_state = 0; d->cur_state = NIMBUS_GE_NONE; d->state_dirty = 1; d->chg = NGE_STATE_CHANGED_REGS | NGE_STATE_CHANGED_MATRICES | NGE_STATE_CHANGED_BONES;
  d->ntgt = 0; d->cur_tgt = NIMBUS_GE_NONE; d->ntex = 0; d->next_tex = 0; d->texture_memo_ok = 0; d->nuns = 0; d->uns_dropped = 0; d->display_target = NIMBUS_GE_NONE; d->ndisp = 0;
  (void)kRecSize;
  return f;
}

/* ---------- decoder state snapshot (for .gecap frames that start mid-stream) ---------- */
size_t nge_dec_state_bytes(void) { return sizeof(NgeDecState); }
void nge_dec_save_state(const NgeDecoder* d, NgeDecState* o) {
  memset(o, 0, sizeof *o);
  memcpy(o->reg, d->reg, sizeof o->reg); memcpy(o->world, d->world, sizeof o->world); memcpy(o->view, d->view, sizeof o->view); memcpy(o->proj, d->proj, sizeof o->proj);
  memcpy(o->tex, d->tex, sizeof o->tex); memcpy(o->bone, d->bone, sizeof o->bone); memcpy(o->morph, d->morph, sizeof o->morph);
  o->offset_addr = d->offset_addr; o->vaddr = d->vaddr; o->iaddr = d->iaddr; o->wi = d->wi; o->vi = d->vi; o->pi = d->pi; o->ti = d->ti; o->bi = d->bi;
  memcpy(o->clut, d->clut, sizeof o->clut); o->clut_bytes = d->clut_bytes; o->clut_entries = d->clut_entries; o->clut_addr = d->clut_addr; o->clut_psm = d->clut_psm_loaded;
  o->now_ns = d->now_ns; o->bbox_visible = d->bbox_visible;
}
void nge_dec_load_state(NgeDecoder* d, const NgeDecState* o) {
  nge_dec_invalidate_mem(d);
  memcpy(d->reg, o->reg, sizeof d->reg); memcpy(d->world, o->world, sizeof d->world); memcpy(d->view, o->view, sizeof d->view); memcpy(d->proj, o->proj, sizeof d->proj);
  memcpy(d->tex, o->tex, sizeof d->tex); memcpy(d->bone, o->bone, sizeof d->bone); memcpy(d->morph, o->morph, sizeof d->morph);
  d->offset_addr = o->offset_addr; d->vaddr = o->vaddr; d->iaddr = o->iaddr; d->wi = o->wi; d->vi = o->vi; d->pi = o->pi; d->ti = o->ti; d->bi = o->bi;
  memcpy(d->clut, o->clut, sizeof d->clut); d->clut_bytes = o->clut_bytes > 4096 ? 4096 : o->clut_bytes; d->clut_entries = o->clut_entries; d->clut_addr = o->clut_addr;
  d->clut_psm_loaded = o->clut_psm; d->now_ns = o->now_ns; d->bbox_visible = o->bbox_visible; d->clut_hash_ok = 0;
  d->state_dirty = 1; d->chg = NGE_STATE_CHANGED_REGS | NGE_STATE_CHANGED_MATRICES | NGE_STATE_CHANGED_BONES;
}
