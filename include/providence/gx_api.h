/* Copyright (c) 2026 The Nimbus Project.
 * SPDX-License-Identifier: GPL-3.0-only
 * <providence/gx_api.h> (installed; renderer/base/native/sagas/draw_api.h includes it).
 * Direct GX, renderer ABI v2: the game's GX layer hands the renderer typed records instead of GameCube FIFO bytes.
 *
 * One ordered stream per renderer (NimbusGxStream, owned by the renderer, written by the CPU thread only). Hooked GX
 * calls append records with the inline ngx_* functions below; gather-pipe bytes from code that is not hooked go into
 * the same stream as NGX_FIFO_BYTES records, so program order holds. Nothing crosses to the GX thread until a publish
 * (the host's flush points, a full chunk, or the renderer's legacy entries, which publish first).
 *
 * Every record is an exact FIFO equivalent: the renderer applies it as the command it stands for, through the same
 * code. fifo_delta = the FIFO bytes the record stands for plus the bytes of writes suppressed (or NOP padding)
 * since the previous record, so the sum of deltas is the FIFO path's stream position (token offsets, presents).
 *
 * Suppression (dedup) drops only writes the renderer's own redundancy filter would skip: a BP write (full write
 * mask, not an action register), a CP write or an XF load that repeats the value the register already holds. The
 * stream's shadow knows no more than the renderer's: FIFO bytes, display lists and indexed XF loads invalidate it.
 */
#ifndef EOP_DRAW_API_H
#define EOP_DRAW_API_H

#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NIMBUS_GX_API_VERSION 3u  /* 3: the tap gets the batch start position */

/* Record types. FIFO equivalent (own size in bytes) after each. */
enum NimbusGxCmdType {
  NGX_NOP = 0,            /* accounting only: fifo_delta bytes of suppressed writes / padding (0) */
  NGX_BP = 1,             /* a = register, b = value (24 bits): 61 rr vvvvvv (5). Tokens 0x47 / 0x48 and draw done
                             0x45 are BP records too */
  NGX_CP = 2,             /* a = register, b = value: 08 rr vvvvvvvv (6). GXSetArray = CP A0+n then CP B0+n */
  NGX_XF = 3,             /* a = XF address, d = words (1-16), payload = the words in host order:
                             10 ((d-1) << 16 | a) words (5 + 4d). flags: the SDK call it came from (diagnostic) */
  NGX_XF_INDEXED = 4,     /* a = opcode (0x20 / 0x28 / 0x30 / 0x38), b = the command word (5) */
  NGX_DRAW = 5,           /* a = opcode (0x80 | primitive << 3 | vertex format), b = vertex bytes, c = vertex count,
                             payload = the vertices as the FIFO carries them: aa cccc vertices (3 + b) */
  NGX_CALL_DL = 6,        /* a = address, b = length: 40 aaaaaaaa llllllll (9). The list's bytes stay in guest RAM */
  NGX_INVALIDATE_VTX = 7, /* 48 (1) */
  NGX_FIFO_BYTES = 8,     /* a = bytes, payload = raw FIFO bytes; may start or end inside a command (a) */
  NGX_TYPES = 9
};

typedef struct NimbusGxCmd {
  uint16_t type, flags;
  uint32_t a, b, c, d;
  uint32_t fifo_delta; /* FIFO-equivalent bytes: this record's own, plus suppressed / NOP bytes since the last record */
  uint64_t e;          /* payload offset (32-bit words) in the chunk */
} NimbusGxCmd;
#ifdef __cplusplus
static_assert(sizeof(NimbusGxCmd) == 32, "NimbusGxCmd ABI");
#else
_Static_assert(sizeof(NimbusGxCmd) == 32, "NimbusGxCmd ABI");
#endif

#define NGX_XF_SHADOW 0x1100u /* XF addresses the renderer's redundancy filter knows */

typedef struct NimbusGxStream NimbusGxStream;
struct NimbusGxStream {
  NimbusGxCmd *cmd, *cmd_begin, *cmd_end; /* record cursor in the current chunk */
  uint32_t *pay, *pay_begin, *pay_end;    /* payload cursor */
  uint64_t fifo_pos;                      /* FIFO-equivalent bytes submitted (the host's gather-pipe accounting) */
  uint32_t delta;                         /* bytes owed to the next record */
  uint32_t dedup;                         /* 1: suppress writes the renderer would skip (set by the renderer) */
  uint32_t gen;                           /* shadow generation: an entry is valid while its gen equals this */
  uint32_t bp_mask_full;                  /* the BP write mask is known to be 0xFFFFFF */
  uint64_t records, suppressed;           /* counters */
  /* the renderer: publish the chunk, take a new one with room for `words` payload words */
  void (*need)(NimbusGxStream* s, uint32_t words);
  void* renderer;
  uint32_t cp[256], cp_gen[256], bp[256], bp_gen[256];
  uint32_t xf[NGX_XF_SHADOW], xf_gen[NGX_XF_SHADOW];
};

/* ---- producer (inline: the core's hot path) ---- */

static inline __attribute__((always_inline)) NimbusGxCmd* ngx__put(NimbusGxStream* s, uint32_t type, uint32_t size, uint32_t words) {
  if (s->cmd == s->cmd_end || (uint64_t)(s->pay_end - s->pay) < words) s->need(s, words);
  NimbusGxCmd* c = s->cmd++;
  c->type = (uint16_t)type;
  c->flags = 0;
  c->fifo_delta = s->delta + size;
  c->e = (uint64_t)(s->pay - s->pay_begin);
  s->delta = 0;
  s->fifo_pos += size;
  s->records++;
  return c;
}
static inline __attribute__((always_inline)) void ngx__skip(NimbusGxStream* s, uint32_t size) {
  s->delta += size;
  s->fifo_pos += size;
  s->suppressed++;
}
/* Everything the stream's shadow knows is dropped (FIFO bytes, display lists, a renderer reset). */
static inline __attribute__((always_inline)) void ngx_invalidate(NimbusGxStream* s) {
  s->gen++;
  s->bp_mask_full = 0;
}
/* BP registers whose write is an action, never suppressed (a superset of the renderer's trigger set). */
static inline __attribute__((always_inline)) int ngx_bp_action(uint32_t r) {
  return r == 0x44u || r == 0x45u || r == 0x46u || r == 0x47u || r == 0x48u || r == 0x52u || (r >= 0x60u && r <= 0x67u) ||
         r == 0xFEu;
}

static inline __attribute__((always_inline)) void ngx_bp(NimbusGxStream* s, uint32_t r, uint32_t v) {
  r &= 0xFFu;
  v &= 0xFFFFFFu;
  if (!s->dedup) {
    /* no suppression: no shadow to keep (it is invalidated before dedup is ever turned on) */
  } else if (r == 0xFEu) {
    s->bp_mask_full = v == 0xFFFFFFu;
  } else {
    if (s->dedup && s->bp_mask_full && s->bp_gen[r] == s->gen && s->bp[r] == v && !ngx_bp_action(r)) {
      ngx__skip(s, 5u);
      return;
    }
    if (s->bp_mask_full) {
      s->bp[r] = v;
      s->bp_gen[r] = s->gen;
    } else {
      s->bp_gen[r] = s->gen - 1u; /* merged through a mask: value unknown here */
    }
    s->bp_mask_full = 1u; /* the mask holds for one write */
  }
  NimbusGxCmd* c = ngx__put(s, NGX_BP, 5u, 0u);
  c->a = r;
  c->b = v;
}

static inline __attribute__((always_inline)) void ngx_cp(NimbusGxStream* s, uint32_t r, uint32_t v) {
  r &= 0xFFu;
  if (s->dedup) {
    if (s->cp_gen[r] == s->gen && s->cp[r] == v) {
      ngx__skip(s, 6u);
      return;
    }
    s->cp[r] = v;
    s->cp_gen[r] = s->gen;
  }
  NimbusGxCmd* c = ngx__put(s, NGX_CP, 6u, 0u);
  c->a = r;
  c->b = v;
}

static inline __attribute__((always_inline)) void ngx_set_array(NimbusGxStream* s, uint32_t attr, uint32_t base, uint32_t stride) {
  ngx_cp(s, 0xA0u + (attr & 15u), base);
  ngx_cp(s, 0xB0u + (attr & 15u), stride);
}

/* One XF load of n = 1-16 host-order words at addr (flags: a diagnostic tag). */
static inline __attribute__((always_inline)) void ngx_xf_tagged(NimbusGxStream* s, uint32_t addr, const uint32_t* w, uint32_t n, uint32_t flags) {
  addr &= 0xFFFFu;
  const uint32_t size = 5u + 4u * n;
  if (s->dedup && addr + n <= NGX_XF_SHADOW) {
    uint32_t i = 0;
    while (i < n && s->xf_gen[addr + i] == s->gen && s->xf[addr + i] == w[i]) i++;
    if (i == n) {
      ngx__skip(s, size);
      return;
    }
  }
  if (s->dedup)
    for (uint32_t i = 0; i < n; i++)
      if (addr + i < NGX_XF_SHADOW) {
        s->xf[addr + i] = w[i];
        s->xf_gen[addr + i] = s->gen;
      }
  NimbusGxCmd* c = ngx__put(s, NGX_XF, size, n);
  c->flags = (uint16_t)flags;
  c->a = addr;
  c->d = n;
  memcpy(s->pay, w, 4u * n);
  s->pay += n;
}
static inline __attribute__((always_inline)) void ngx_xf(NimbusGxStream* s, uint32_t addr, const uint32_t* w, uint32_t n) { ngx_xf_tagged(s, addr, w, n, 0u); }

static inline __attribute__((always_inline)) void ngx_xf_indexed(NimbusGxStream* s, uint32_t op, uint32_t word) {
  /* the words come from guest RAM when the renderer runs the load: what they are is not known here */
  const uint32_t addr = word & 0xFFFu, n = ((word >> 12) & 15u) + 1u;
  if (s->dedup)
    for (uint32_t i = 0; i < n; i++)
      if (addr + i < NGX_XF_SHADOW) s->xf_gen[addr + i] = s->gen - 1u;
  NimbusGxCmd* c = ngx__put(s, NGX_XF_INDEXED, 5u, 0u);
  c->a = op & 0xFFu;
  c->b = word;
}

/* A draw: returns where its `bytes` vertex bytes go (FIFO layout); the caller writes all of them. */
static inline __attribute__((always_inline)) uint8_t* ngx_draw_begin(NimbusGxStream* s, uint32_t op, uint32_t count, uint32_t bytes) {
  const uint32_t words = (bytes + 3u) >> 2;
  NimbusGxCmd* c = ngx__put(s, NGX_DRAW, 3u + bytes, words);
  c->a = op & 0xFFu;
  c->b = bytes;
  c->c = count & 0xFFFFu;
  uint8_t* at = (uint8_t*)s->pay;
  s->pay += words;
  return at;
}
static inline __attribute__((always_inline)) void ngx_draw(NimbusGxStream* s, uint32_t op, uint32_t count, const void* v, uint32_t bytes) {
  memcpy(ngx_draw_begin(s, op, count, bytes), v, bytes);
}

static inline __attribute__((always_inline)) void ngx_call_dl(NimbusGxStream* s, uint32_t addr, uint32_t len) {
  ngx_invalidate(s); /* its commands write registers the shadow cannot see */
  NimbusGxCmd* c = ngx__put(s, NGX_CALL_DL, 9u, 0u);
  c->a = addr;
  c->b = len;
}

static inline __attribute__((always_inline)) void ngx_invalidate_vtx(NimbusGxStream* s) { (void)ngx__put(s, NGX_INVALIDATE_VTX, 1u, 0u); }

/* Raw gather-pipe bytes, in order with the records. */
static inline __attribute__((always_inline)) void ngx_fifo_bytes(NimbusGxStream* s, const void* p, uint32_t n) {
  if (n == 0u) return;
  ngx_invalidate(s);
  const uint32_t words = (n + 3u) >> 2;
  NimbusGxCmd* c = ngx__put(s, NGX_FIFO_BYTES, n, words);
  c->a = n;
  memcpy(s->pay, p, n);
  s->pay += words;
}

/* FIFO bytes that carry no command (GXFlush padding NOPs): accounting only. */
static inline __attribute__((always_inline)) void ngx_account(NimbusGxStream* s, uint32_t bytes) {
  s->delta += bytes;
  s->fifo_pos += bytes;
}

/* ---- the table (libsagas_live_graphics.so exports nimbus_gx_api) ---- */

/* Called on the CPU thread with each batch as it is published, before the renderer takes it (deterministic replay).
   start: the FIFO-equivalent stream position of the batch's first record (raw byte writes included). */
typedef void (*NimbusGxTap)(void* user, uint64_t start, const NimbusGxCmd* cmds, uint32_t ncmds, const uint32_t* words,
                            uint32_t nwords);

typedef struct NimbusGxApi {
  uint32_t version, size;                    /* NIMBUS_GX_API_VERSION, sizeof(NimbusGxApi) */
  NimbusGxStream* (*attach)(void* gx);       /* the renderer's stream (made once); NULL: none */
  void (*detach)(void* gx);                  /* publishes and drops it; before sagas_gx_graphics_close */
  void (*publish)(NimbusGxStream* s);        /* the host's flush: owed bytes become a NOP, the chunk goes out */
  void (*set_tap)(NimbusGxStream* s, NimbusGxTap tap, void* user);
  void (*invalidate)(NimbusGxStream* s);     /* drop the shadow (savestate load, the host wrote FIFO bytes itself) */
} NimbusGxApi;

const NimbusGxApi* nimbus_gx_api(uint32_t version); /* NULL when the version is not served */

/* ---- guest RAM write tracking (the host's; Direct GX P3: the renderer keeps a GPU copy of guest RAM) ----
   Pages are 4 KiB of guest physical RAM. dirty[p] is 0 while page p is unchanged since it was last armed, nonzero
   otherwise (never armed, or written since). A write to an armed page sets dirty[p] before the write takes effect, so
   a reader that sees dirty[p] == 0 after the writer went on (for example after a draw that the writer queued later)
   knows the page still holds what it held at arm time. arm: dirty[p] = 0 for pages [page, page + count), then
   write-protect them in every view the guest and the host write through; 0 on success, nonzero when it failed (the
   pages stay dirty). The renderer exports sagas_gx_ram_tracker(gx, tracker), arms from its decode thread and reads
   dirty there. */
typedef struct NimbusRamTracker {
  void* user;
  int (*arm)(void* user, uint32_t page, uint32_t count);
  const volatile uint8_t* dirty;  /* one byte per page */
} NimbusRamTracker;

#ifdef __cplusplus
}
#endif

#endif
