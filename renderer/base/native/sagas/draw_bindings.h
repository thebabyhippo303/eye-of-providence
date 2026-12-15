/* Copyright (c) 2026 The Nimbus Project.
 * SPDX-License-Identifier: GPL-3.0-only
 * Direct GX for recompiled game code (the core side of draw_api.h).
 *
 * The host fills in nimbus_gx_stream / nimbus_gx_table when the renderer serves ABI v2 (NULL otherwise: the gather
 * pipe as before). A hooked GX store site checks nimbus_gx_stream (and the CP link, sagas_gp_direct), runs its own
 * stores into a local buffer and hands the result to ngx_gp_block, or calls the ngx_* functions directly. Gather-pipe
 * bytes still pending from code that is not hooked go into the stream first (ngx_ready), so program order holds.
 * Guest RAM stores and CPU state are untouched: a hook only changes where its GX bytes go.
 */
#ifndef EOP_DRAW_BINDINGS_H
#define EOP_DRAW_BINDINGS_H

#include "draw_api.h"

#ifdef __cplusplus
extern "C" {
#endif

__attribute__((weak, visibility("default"))) NimbusGxStream* nimbus_gx_stream;
__attribute__((weak, visibility("default"))) const NimbusGxApi* nimbus_gx_table;
/* Bytes at the start of sagas_gp_buf that ngx_gp_block left there itself (its raw tail: it starts at a command
   boundary). Valid only while sagas_gp_n equals it: any other store into the buffer changes sagas_gp_n, and the host
   zeroes it at every flush. */
__attribute__((weak, visibility("default"))) unsigned nimbus_gx_tail_n;
/* The open draw (Direct GX C6, the GXBegin lift): a hooked GXBegin wrote its 3-byte header at sagas_gp_buf[0] and the
   game's vertex stores follow it in the buffer. Its whole size (header + vertex count x vertex size, the size taken
   from __GXData's VCD / VAT, as the GPU will see them); 0: no draw open. nimbus_gx_lift (the host's) turns a
   complete open draw into one NGX_DRAW record: mode 1 at a command boundary (an incomplete draw goes on as FIFO
   bytes), 0 when the buffer is full in the middle of one (the host keeps the bytes and the draw stays open), 2 only
   if it is complete (else nothing changes). */
__attribute__((weak, visibility("default"))) unsigned nimbus_gx_draw_open;
__attribute__((weak, visibility("default"))) void (*nimbus_gx_lift)(int mode);
/* A draw whose vertex size is not known here (not lifted): its bytes go on as FIFO bytes, so nothing decodes them. */
__attribute__((weak, visibility("default"))) unsigned nimbus_gx_draw_raw;
/* Direct GX scopes (step 12: every GX call the game makes leaves as typed records). A hooked function - every GX SDK
   function that writes the gather pipe, and the game's own GX writers - runs its base body between ngx_scope_enter and
   ngx_scope_exit; the commands it writes leave as the same commands in typed records (ngx__decode) at its exit and at
   every flush point inside it. A partial command - a body that stopped mid-command, to go on later - stays at the
   buffer's start as the tail (owned by its guest thread) and is joined by what that thread writes next.
   Scopes are counted per guest thread (the OS's current-thread word, which the host points nimbus_gx_curthread at): a
   thread that sleeps inside a scoped call keeps its count while other threads run with theirs. Two kinds:
     1, an SDK call: GX allows no SDK call in the middle of a draw, so entering one ends any draw first;
     2, a game function: it may write a draw's vertices, so entering one only lets a complete draw leave. */
typedef struct NgxScopeSlot { uint32_t thread, depth; } NgxScopeSlot;
/* Diagnostics (the host sets / prints them): scope kinds switched off (bit k: kind k; NIMBUS_GX_SCOPE_OFF), and how
   often a flush point inside a scope found a partial command behind whole ones (it goes on as bytes, in order). */
__attribute__((weak, visibility("default"))) unsigned nimbus_gx_scope_off;
__attribute__((weak, visibility("default"))) unsigned long long nimbus_gx_partial_raw;
#define NGX_SCOPE_SLOTS 16u
__attribute__((weak, visibility("default"))) NgxScopeSlot nimbus_gx_scopes[NGX_SCOPE_SLOTS];
__attribute__((weak, visibility("default"))) const volatile uint32_t* nimbus_gx_curthread;  /* big-endian */
__attribute__((weak, visibility("default"))) uint32_t nimbus_gx_tail_thread;  /* the tail's guest thread */
static inline __attribute__((always_inline)) uint32_t ngx__thread(void) {
  const volatile uint32_t* const p = nimbus_gx_curthread;
  return p ? __builtin_bswap32(*p) : 0u;
}
/* The current guest thread's open scopes (0: none). */
static inline __attribute__((always_inline)) uint32_t ngx__depth(void) {
  const uint32_t t = ngx__thread();
  for (unsigned i = 0; i < NGX_SCOPE_SLOTS; i++)
    if (nimbus_gx_scopes[i].depth && nimbus_gx_scopes[i].thread == t) return nimbus_gx_scopes[i].depth;
  return 0u;
}

extern unsigned char sagas_gp_buf[];
extern unsigned sagas_gp_n;

static inline __attribute__((always_inline)) void ngx__decode_pending(NimbusGxStream* const s);
/* The stream, with the gather bytes written so far moved into it ahead of the next record (an open draw that is
   complete goes as one NGX_DRAW record). */
static inline __attribute__((always_inline)) NimbusGxStream* ngx_ready(void) {
  NimbusGxStream* const s = nimbus_gx_stream;
  if (__builtin_expect(nimbus_gx_draw_open != 0u, 0) && nimbus_gx_lift) nimbus_gx_lift(1);
  const unsigned raw_draw_ends = nimbus_gx_draw_raw;  /* a command comes: a raw draw before it is complete */
  if (sagas_gp_n) {
    if (!nimbus_gx_draw_raw && ngx__depth()) ngx__decode_pending(s);  /* inside a scope: the commands as records */
    if (sagas_gp_n) {  /* outside scopes (or a partial command left): the bytes as they are, in order */
      if (ngx__depth() && !nimbus_gx_draw_raw) nimbus_gx_partial_raw++;
      ngx_fifo_bytes(s, sagas_gp_buf, sagas_gp_n);
      sagas_gp_n = 0;
    }
  }
  if (raw_draw_ends) nimbus_gx_draw_raw = 0;
  nimbus_gx_tail_n = 0;
  return s;
}

static inline __attribute__((always_inline)) uint32_t ngx__be32(const unsigned char* p) {
  return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/* The n bytes a run of GX stores produced, in order. Whole commands of a typed kind become records (the same
   commands, so the renderer applies the same thing); the first byte that does not start one - a draw header, whose
   vertices other stores write, or a partial command - and everything after it stays gather-pipe bytes, behind
   the records. n is small (one store run; at most a few hundred bytes). */
static inline __attribute__((always_inline)) void ngx__decode(NimbusGxStream* const s, const unsigned char* b, unsigned n) {
  unsigned i = 0;
  while (i < n) {
    const unsigned op = b[i], left = n - i;
    if (op == 0x61u && left >= 5u) {
      ngx_bp(s, b[i + 1], ngx__be32(b + i + 1) & 0xFFFFFFu);
      i += 5u;
    } else if (op == 0x08u && left >= 6u) {
      ngx_cp(s, b[i + 1], ngx__be32(b + i + 2));
      i += 6u;
    } else if (op == 0x10u && left >= 9u) {
      const uint32_t h = ngx__be32(b + i + 1), k = (h >> 16) + 1u;
      if ((h >> 16) > 15u || left < 5u + 4u * k) break;  /* not a whole canonical XF load here */
      uint32_t w[16];
      for (uint32_t j = 0; j < k; j++) w[j] = ngx__be32(b + i + 5u + 4u * j);
      ngx_xf(s, h & 0xFFFFu, w, k);
      i += 5u + 4u * k;
    } else if ((op == 0x20u || op == 0x28u || op == 0x30u || op == 0x38u) && left >= 5u) {
      ngx_xf_indexed(s, op, ngx__be32(b + i + 1));
      i += 5u;
    } else if (op == 0x40u && left >= 9u) {
      ngx_call_dl(s, ngx__be32(b + i + 1), ngx__be32(b + i + 5));
      i += 9u;
    } else if (op == 0x48u) {
      ngx_invalidate_vtx(s);
      i += 1u;
    } else if (op == 0x00u) {
      ngx_account(s, 1u);  /* a NOP byte: position only */
      i += 1u;
    } else {
      /* a draw nobody lifted (its vertex size is not known here): it and what follows go on as bytes until the next
         command boundary, so none of its vertices is ever read as a command */
      if ((op & 0xC0u) == 0x80u) nimbus_gx_draw_raw = 1;
      break;
    }
  }
  if (i < n) {  /* the rest is gather-pipe bytes (the buffer is empty: ngx_ready moved it); it starts a command */
    __builtin_memmove(sagas_gp_buf, b + i, n - i);  /* (b may be the buffer itself: ngx__decode_pending) */
    sagas_gp_n = n - i;
    nimbus_gx_tail_n = n - i;
    nimbus_gx_tail_thread = ngx__thread();
  }
}
/* What is pending in the buffer, whole commands from its start, as records; a partial command stays as the tail. Not
   while a draw's vertices are in the buffer (an open draw leaves through nimbus_gx_lift, a raw one as bytes). */
static inline __attribute__((always_inline)) void ngx__decode_pending(NimbusGxStream* const s) {
  const unsigned n = sagas_gp_n;
  if (n == 0u || nimbus_gx_draw_open || nimbus_gx_draw_raw) return;
  sagas_gp_n = 0;
  nimbus_gx_tail_n = 0;
  ngx__decode(s, sagas_gp_buf, n);
}
/* The slot the latest scope entry used. Every entry sets it and only entries change slot owners, so a slot whose
   owner is the entering thread is that thread's one possible open slot: the entry takes it without the scans. */
__attribute__((weak, visibility("default"))) uint32_t nimbus_gx_last_slot;
/* Enter one hooked call's scope (kind 1: an SDK call, 2: a game function); returns the thread's scope count to give
   to ngx_scope_exit (0: no scope - the table is full - and the body runs as before). */
static inline __attribute__((always_inline)) uint32_t* ngx_scope_enter(int kind) {
  if (__builtin_expect(nimbus_gx_scope_off != 0u, 0) && (nimbus_gx_scope_off >> kind & 1u)) return 0;
  const uint32_t t = ngx__thread();
  uint32_t* d = 0;
  const uint32_t last = nimbus_gx_last_slot & (NGX_SCOPE_SLOTS - 1u);
  if (__builtin_expect(nimbus_gx_scopes[last].thread == t, 1)) {
    d = &nimbus_gx_scopes[last].depth;
  } else {
    unsigned k = NGX_SCOPE_SLOTS;
    for (unsigned i = 0; i < NGX_SCOPE_SLOTS && k == NGX_SCOPE_SLOTS; i++)
      if (nimbus_gx_scopes[i].depth && nimbus_gx_scopes[i].thread == t) k = i;
    for (unsigned i = 0; i < NGX_SCOPE_SLOTS && k == NGX_SCOPE_SLOTS; i++)
      if (!nimbus_gx_scopes[i].depth) { nimbus_gx_scopes[i].thread = t; k = i; }
    if (k == NGX_SCOPE_SLOTS) return 0;
    nimbus_gx_last_slot = k;
    d = &nimbus_gx_scopes[k].depth;
  }
  if (kind == 1) {
    /* no draw goes on through an SDK call: an open one leaves (incomplete: as bytes), a raw one goes as bytes */
    if (nimbus_gx_draw_open && nimbus_gx_lift) nimbus_gx_lift(1);
    if (nimbus_gx_draw_raw) (void)ngx_ready();
  } else if (nimbus_gx_draw_open && nimbus_gx_lift) {
    nimbus_gx_lift(2);  /* a game function may write the vertices: only a complete draw leaves */
  }
  if (!nimbus_gx_draw_open && !nimbus_gx_draw_raw && sagas_gp_n) {
    if (*d) ngx__decode_pending(nimbus_gx_stream);  /* the enclosing call's commands */
    else if (!(sagas_gp_n == nimbus_gx_tail_n && nimbus_gx_tail_thread == t)) (void)ngx_ready();  /* from outside */
  }
  (*d)++;
  return d;
}
static inline __attribute__((always_inline)) void ngx_scope_exit(uint32_t* d) {
  (*d)--;
  ngx__decode_pending(nimbus_gx_stream);
}
/* The current thread's open scopes, for the host (its buffer-full flush keeps a scope's partial command). */
__attribute__((weak, visibility("default"), noinline)) unsigned nimbus_gx_scope_depth(void) { return ngx__depth(); }
/* The host's buffer-full flush inside a scope: the pending commands as records (a partial command stays). */
__attribute__((weak, visibility("default"), noinline)) void nimbus_gx_spill(void) {
  if (nimbus_gx_stream && ngx__depth()) ngx__decode_pending(nimbus_gx_stream);
}
/* A block that starts a command (its first store writes a constant command opcode). Inside a scope, whole pending
   commands leave first; a partial command still pending proves the block continues it (its "opcode" is a data word
   that starts with an opcode's value, such as a 0 that reads as NOP): the block joins it and the joined bytes are
   decoded together. */
static inline __attribute__((always_inline)) void ngx_gp_block(const unsigned char* b, unsigned n) {
  if (sagas_gp_n && !nimbus_gx_draw_open && !nimbus_gx_draw_raw && ngx__depth()) {
    NimbusGxStream* const s = nimbus_gx_stream;
    ngx__decode_pending(s);
    if (sagas_gp_n && sagas_gp_n + n <= 4096u) {
      __builtin_memcpy(sagas_gp_buf + sagas_gp_n, b, n);
      sagas_gp_n += n;
      ngx__decode_pending(s);
      return;
    }
  }
  ngx__decode(ngx_ready(), b, n);
}
/* A block that may continue a command an earlier store began. Decoded only when what is pending in the buffer is
   ngx_gp_block's own tail (so the bytes, joined, start at a command boundary); otherwise its bytes go into the buffer
   as the base code would put them. */
static inline __attribute__((always_inline)) void ngx_gp_block_cont(const unsigned char* b, unsigned n) {
  NimbusGxStream* const s = nimbus_gx_stream;
  const unsigned t = sagas_gp_n;
  if (t != 0u && t == nimbus_gx_tail_n && t + n <= 512u) {
    unsigned char j[512];
    __builtin_memcpy(j, sagas_gp_buf, t);
    __builtin_memcpy(j + t, b, n);
    sagas_gp_n = 0;
    nimbus_gx_tail_n = 0;
    ngx__decode(s, j, t + n);
    return;
  }
  if (sagas_gp_n > 4096u - n) {  /* no room: an open draw's bytes go aside (it stays open); else into the stream */
    if (nimbus_gx_draw_open && nimbus_gx_lift) nimbus_gx_lift(0);
    if (sagas_gp_n > 4096u - n && !nimbus_gx_draw_raw && ngx__depth())
      ngx__decode_pending(nimbus_gx_stream);  /* inside a scope: whole commands leave as records (a partial one stays) */
    if (sagas_gp_n > 4096u - n) {  /* still none (outside scopes, a raw draw): the bytes move on as they are; a raw
                                      draw stays raw (it is not over) */
      ngx_fifo_bytes(nimbus_gx_stream, sagas_gp_buf, sagas_gp_n);
      sagas_gp_n = 0;
    }
  }
  __builtin_memcpy(sagas_gp_buf + sagas_gp_n, b, n);
  sagas_gp_n += n;
  nimbus_gx_tail_n = 0;  /* unknown again */
}

/* Bytes per vertex of vertex format `fmt` for the CP's VCD (lo, hi) and that format's VAT words (a, b, c): the
   renderer's vertex walk (gxcore derive_walk) as a size. 0 when the format is not one the renderer takes (no
   position, a reserved component or colour format): then no lift. */
static inline uint32_t ngx__bits(uint32_t v, uint32_t n, uint32_t at) { return (v >> at) & ((1u << n) - 1u); }
static inline uint32_t ngx__comp(uint32_t f) { return f == 0u || f == 1u ? 1u : f == 2u || f == 3u ? 2u : f == 4u ? 4u : 0u; }
static inline uint32_t ngx__color(uint32_t f) { return f == 0u || f == 3u ? 2u : f == 1u || f == 4u ? 3u : f == 2u || f == 5u ? 4u : 0u; }
static inline uint32_t ngx__elem(uint32_t type, uint32_t direct) { return type == 1u ? direct : type == 2u ? 1u : 2u; }
static inline uint32_t ngx_vertex_size(uint32_t lo, uint32_t hi, uint32_t a, uint32_t b, uint32_t c) {
  uint32_t n = ngx__bits(lo, 1, 0);                                   /* position matrix index */
  for (uint32_t t = 0; t < 8u; t++) n += ngx__bits(lo, 1, 1u + t);  /* texture matrix indices */
  const uint32_t pos = ngx__bits(lo, 2, 9);
  if (pos == 0u) return 0u;
  {
    const uint32_t w = ngx__comp(ngx__bits(a, 3, 1));
    if (w == 0u) return 0u;
    n += ngx__elem(pos, (2u + ngx__bits(a, 1, 0)) * w);
  }
  const uint32_t nrm = ngx__bits(lo, 2, 11);
  if (nrm != 0u) {
    const uint32_t w = ngx__comp(ngx__bits(a, 3, 10));
    if (w == 0u) return 0u;
    const uint32_t nbt = ngx__bits(a, 1, 9);
    if (nbt && ngx__bits(a, 1, 31) && nrm != 1u) n += 3u * ngx__elem(nrm, 9u * w);  /* NBT3: one index per vector */
    else n += ngx__elem(nrm, (nbt ? 9u : 3u) * w);
  }
  for (uint32_t ch = 0; ch < 2u; ch++) {
    const uint32_t mode = ngx__bits(lo, 2, 13u + 2u * ch);
    if (mode == 0u) continue;
    const uint32_t size = ngx__color(ngx__bits(a, 3, 14u + 4u * ch));
    if (size == 0u) return 0u;
    n += ngx__elem(mode, size);
  }
  for (uint32_t t = 0; t < 8u; t++) {
    const uint32_t mode = ngx__bits(hi, 2, 2u * t);
    if (mode == 0u) continue;
    uint32_t cnt, fmt;
    if (t == 0u) { cnt = ngx__bits(a, 1, 21); fmt = ngx__bits(a, 3, 22); }
    else if (t == 4u) { cnt = ngx__bits(b, 1, 27); fmt = ngx__bits(b, 3, 28); }
    else {
      const uint32_t reg = t < 4u ? b : c, at = t < 4u ? 9u * (t - 1u) : 5u + 9u * (t - 5u);
      cnt = ngx__bits(reg, 1, at); fmt = ngx__bits(reg, 3, at + 1u);
    }
    const uint32_t w = ngx__comp(fmt);
    if (w == 0u) return 0u;
    n += ngx__elem(mode, (cnt ? 2u : 1u) * w);
  }
  return n;
}

/* A hooked GXBegin: what is pending goes into the stream, then the header goes into the empty buffer as the base
   code writes it (op, then the count big-endian) and the draw is open for `vsize` bytes a vertex (0: not lifted). */
static inline __attribute__((always_inline)) void ngx_begin(uint32_t op, uint32_t count, uint32_t vsize) {
  (void)ngx_ready();
  sagas_gp_buf[0] = (unsigned char)op;
  sagas_gp_buf[1] = (unsigned char)(count >> 8);
  sagas_gp_buf[2] = (unsigned char)count;
  sagas_gp_n = 3u;
  nimbus_gx_tail_n = 0;
  const unsigned lift = vsize != 0u && nimbus_gx_lift != 0;
  nimbus_gx_draw_open = lift ? 3u + (count & 0xFFFFu) * vsize : 0u;
  nimbus_gx_draw_raw = !lift;
}

#ifdef __cplusplus
}
#endif

#endif
