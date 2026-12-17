// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// GE display-list decoder (ADR-2 decision 1). Pure C, no renderer dependency, deterministic. Executes the command words of
// a list read through a memory callback, keeps the GE register file, and builds the immutable per-frame batch described in
// portable_frame.h. See NOTES-GE.md for decisions and the semantics that are still unverified.
#include <stddef.h>
#include <stdint.h>
#include "portable_frame.h"
#ifdef __cplusplus
extern "C" {
#endif

/* Guest memory as the GE sees it. Addresses are 28-bit GE addresses (top nibble stripped, e.g. 0x04xxxxxx VRAM, 0x08xxxxxx
 * RAM); the host maps them to its address space. read/write return 0 on success, non-zero on a fault (the decoder counts the
 * fault, zero-fills / skips, and never retries). page_version may be NULL (version then = 0 for RAM; VRAM is always hashed). */
#define NGE_MEM_HAS_PEEK 1   /* NgeMem.peek / write_version exist (tests build against older decoders too) */
typedef struct NgeMem {
  int (*read)(void* user, uint32_t addr, void* dst, uint32_t n);
  int (*write)(void* user, uint32_t addr, const void* src, uint32_t n);
  uint64_t (*page_version)(void* user, uint32_t addr, uint32_t n);
  void* user;
  /* ---- optional performance hooks (HLE-PERF lane; both may be NULL, trailing so positional initialisers stay valid) ----
   * peek: read-only pointer to n bytes of guest memory at addr (28-bit GE address), valid until the next guest write, or NULL when the
   *   range is not directly addressable (the decoder then falls back to read, including its fault accounting). Lets the decoder hash and
   *   copy texture / vertex bytes in place instead of through a temporary malloc + memcpy. Must return NULL while a capture wrapper is active.
   * write_version: a token for [addr, addr+n) that CHANGES whenever any byte of the range may have been written since the previous call that
   *   returned a different token. 0 means "no information" and the decoder re-reads and re-hashes (always correct). Equal non-zero tokens
   *   for the same range let the decoder reuse the content hash it computed earlier, so unchanged texture / CLUT memory is never re-hashed.
   *   The token never reaches any output (hash VALUES, frames and digests are the same with or without it), so it need not be reproducible
   *   across runs; it must only never repeat a token after a write (false "unchanged" would be a wrong frame). The host owns it; it must
   *   cover every writer of guest memory (CPU stores, DMA/IO/audio HLE writes, state loads); the decoder's own TRXKICK writes are tracked
   *   internally. Without it, hashes are still reused inside one nge_dec_run call (guest memory cannot change during a run). */
  const void* (*peek)(void* user, uint32_t addr, uint32_t n);
  uint64_t (*write_version)(void* user, uint32_t addr, uint32_t n);
} NgeMem;

#define NGE_HAS_REPEAT_DISPLAY 1
typedef struct NgeOptions {
  uint8_t  console, view;
  uint8_t  patch_passthrough;      /* 1: BEZIER/SPLINE become NGE_DRAW control-point draws; 0 (default): loud NGE_UNSUPPORTED */
  uint8_t  texture_dedupe;         /* 1 (default 0 = off): blob bytes of a texture are omitted when (params, version) was sent before */
  uint32_t max_cmds_per_run;       /* work bound per nge_dec_run (default 1<<20) */
  uint32_t max_blob_bytes;         /* per-frame blob cap (default 96 MiB); beyond it draws become NGE_UNSUPPORTED */
  uint32_t cost_cmd_ns, cost_vertex_ns, cost_byte_ns;   /* deterministic cost model; defaults 6 / 14 / 1 */
  uint8_t  repeat_by_hash;         /* 1: a field whose records+blob hash equals the previous sealed field's is flagged NGE_FRAME_REPEAT (the game
                                    *    re-submits the same display list on the second 60 Hz field of each 30 Hz tick; the picture is identical,
                                    *    so the renderer re-presents instead of re-rendering). 0 (default): only empty fields are repeats. */
  uint8_t  repeat_display;         /* 1: mark matching, command-free display fields NGE_FRAME_REPEAT.
                                    *    Invalidate memory after replacing the consumer or loading RAM. */
} NgeOptions;

typedef enum NgeRunResult {
  NGE_RUN_DONE = 0,       /* END reached (list finished) */
  NGE_RUN_STALLED = 1,    /* pc == stall address: call again after the stall moved */
  NGE_RUN_PAUSED = 2,     /* SIGNAL with suspend/pause behaviour: call nge_list_resume */
  NGE_RUN_ERROR = 3,      /* memory fault on list fetch, return-stack misuse: list aborted */
  NGE_RUN_LIMIT = 4       /* max_cmds_per_run hit (runaway list); list left runnable */
} NgeRunResult;

typedef struct NgeList {
  uint32_t id, start, pc, stall;     /* GE addresses (28-bit) */
  uint32_t stack[2]; uint8_t depth;  /* CALL return addresses (two levels) */
  uint8_t  state;                    /* NGE_LS_* */
  uint8_t  signal_pending;           /* paused on a SIGNAL; resume continues after it */
  uint8_t  reserved;
  uint32_t cbid, arg;                /* opaque to the decoder (HLE: callback id and argument) */
} NgeList;
enum { NGE_LS_NONE = 0, NGE_LS_QUEUED = 1, NGE_LS_RUNNING = 2, NGE_LS_COMPLETED = 3, NGE_LS_PAUSED = 4, NGE_LS_ERROR = 5 };

/* Events the HLE must act on (callbacks / sync), in order. Same data as the NGE_SIGNAL/NGE_FINISH records. */
typedef struct NgeEvent { uint8_t kind; uint8_t pad[3]; NimbusGeEvent ev; } NgeEvent;   /* kind: NGE_SIGNAL/NGE_FINISH/NGE_LIST */
#define NGE_EVENT_QUEUE 64

/* Cumulative statistics (never reset by frames; tools take differences). */
typedef struct NgeStats {
  uint64_t cmds, lists, frames, draws, prims[8], vertices, clears, transfers, textures, texture_bytes, targets;
  uint64_t signals, finishes, jumps, calls, rets, bboxes, bjumps, states, patches;
  uint64_t cmd_hist[256];           /* executed commands per opcode */
  uint64_t unknown_hist[256];       /* gap / unsupported opcodes per number (each also yields NGE_UNSUPPORTED) */
  uint64_t unsupported, mem_faults, list_errors, run_limits, blob_overflows, repeat_hash_hits, reserved[3];   /* repeat_hash_hits: fields flagged NGE_FRAME_REPEAT by repeat_by_hash */
} NgeStats;

/* Hash-cache / copy counters (HLE-PERF). Not part of any saved state. */
typedef struct NgePerf {
  uint64_t hash_lookups, hash_hits_run, hash_hits_version, hash_misses, hash_bytes;   /* region content hashes (texture levels) */
  uint64_t chash_hits, chash_misses, clut_hash_hits, clut_hash_misses;
  uint64_t bytes_zero_copy, bytes_copied_in;                                           /* guest bytes read via peek / via read+malloc */
} NgePerf;
typedef struct NgeDecoder NgeDecoder;
const NgePerf* nge_dec_perf(const NgeDecoder*);
/* Drop every cached content hash (call after guest memory was replaced behind the decoder's back, e.g. a state load). */
void nge_dec_invalidate_mem(NgeDecoder*);
NgeDecoder* nge_dec_create(const NgeMem* mem, const NgeOptions* opt);   /* opt may be NULL (defaults) */
void nge_dec_destroy(NgeDecoder*);
/* Enable complete live-list flow without changing the serialized list or options layouts. */
void nge_dec_live_lists(NgeDecoder*);
void nge_dec_reset_state(NgeDecoder*);          /* GE register file to power-on values (all zero) */
const NgeStats* nge_dec_stats(const NgeDecoder*);
uint64_t nge_dec_time_ns(const NgeDecoder*);
void nge_dec_set_time_ns(NgeDecoder*, uint64_t ns);   /* HLE sets the virtual time at which the next list starts */
const uint32_t* nge_dec_regs(const NgeDecoder*);      /* reg[256]: last command word per opcode (opcode in bits 24-31) */

void nge_list_init(NgeList*, uint32_t id, uint32_t start, uint32_t stall);
void nge_list_set_stall(NgeList*, uint32_t stall);
NgeRunResult nge_dec_run(NgeDecoder*, NgeList*);
NgeRunResult nge_list_resume(NgeDecoder*, NgeList*);   /* after NGE_RUN_PAUSED */

/* Events produced since the last drain (up to NGE_EVENT_QUEUE; older ones are dropped and counted in stats.reserved[0]). */
size_t nge_dec_drain_events(NgeDecoder*, NgeEvent* out, size_t max);

/* Frame production. nge_dec_display records the flip (NGE_DISPLAY); nge_dec_seal returns a malloc'd (or pooled, see below),
 * 16-aligned, validated frame (caller gives it back with nimbus_ge_frame_ref_release(): free() when release is NULL, else the pool release; *bytes = total_bytes) and starts a new frame. The next frame is self-contained: first
 * draw re-emits NGE_STATE and NGE_TARGET. */
void nge_dec_display(NgeDecoder*, uint32_t fb_addr, uint32_t stride, uint32_t psm, uint64_t field);
void* nge_dec_seal(NgeDecoder*, uint32_t flags, uint64_t field, uint64_t frame_seq, size_t* bytes);
/* Frame pool (RENDER-PERF, stream contract "frame release"): with a pool attached (once, before the first command), sealed frames
 * live in recycled buffers and the blob is built in place (seal copies only the records). Such a frame must be released with
 * nge_frame_pool_release(pool, frame), never free(); it is the NimbusGeFrameRef.release of the frame (user = pool). Frame bytes
 * are identical to the malloc path. The pool may be destroyed while frames are outstanding (freed with the last release);
 * release is thread-safe. Without a pool nge_dec_seal behaves as before (malloc, caller frees). */
typedef struct NgeFramePool NgeFramePool;
NgeFramePool* nge_frame_pool_create(unsigned max_free_buffers);   /* 0 = default (6) */
void nge_frame_pool_destroy(NgeFramePool*);
void nge_frame_pool_release(void* pool, const NimbusGeFrameHeader* frame);   /* pool NULL: free() */
int nge_dec_set_frame_pool(NgeDecoder*, NgeFramePool*);                      /* 0 ok */
/* Bytes read from guest memory since the last call to this (for .gecap writers): ranges as (addr, len) pairs. */
typedef void (*NgeReadHook)(void* user, uint32_t addr, uint32_t n);
void nge_dec_set_read_hook(NgeDecoder*, NgeReadHook, void* user);
/* Optional render-only ambient override for unindexed tag sprites. The hook returns the
 * original color or a replacement GE ambient register word. GE snapshots retain the guest word. */
typedef uint32_t (*NgeSpriteAmbientHook)(void* user, uint32_t address, uint32_t count, uint32_t ambient);
void nge_dec_set_sprite_ambient_hook(NgeDecoder*, NgeSpriteAmbientHook, void* user);

/* Decoder state snapshot: everything a list can depend on that lives in the GE (register file, matrices, address registers, loaded
 * CLUT). Plain data; .gecap stores one per frame so a frame replays without the frames before it. */
typedef struct NgeDecState {
  uint32_t reg[256], world[12], view[12], proj[16], tex[12], bone[96], morph[8];
  uint32_t offset_addr, vaddr, iaddr, wi, vi, pi, ti, bi;
  uint8_t clut[4096 + 16]; uint32_t clut_bytes, clut_entries, clut_addr, clut_psm;
  uint64_t now_ns; uint32_t bbox_visible, reserved;
} NgeDecState;
size_t nge_dec_state_bytes(void);
void nge_dec_save_state(const NgeDecoder*, NgeDecState*);
void nge_dec_load_state(NgeDecoder*, const NgeDecState*);

/* ---- vertex layout (ge_vtx.c) ---- */
typedef struct NgeVtxLayout {
  uint32_t vtype;
  uint16_t size;                    /* bytes of one vertex (one morph target), padded to the largest component alignment */
  uint16_t total;                   /* size * morph count: bytes the GE advances per vertex */
  uint16_t w_off, t_off, c_off, n_off, p_off;
  uint8_t  wfmt, tfmt, cfmt, nfmt, pfmt;   /* 0 absent, 1 s8/u8, 2 s16/u16, 3 f32; cfmt: 4 5650, 5 5551, 6 4444, 7 8888 */
  uint8_t  nweights, morph, through, idx_fmt;   /* idx_fmt: 0 none, 1 u8, 2 u16 */
  uint8_t  align;
} NgeVtxLayout;
/* Returns 0 ok, else 1 = reserved colour format 1-3, 2 = reserved index format 3. */
int nge_vtx_layout(uint32_t vtype, NgeVtxLayout* out);
typedef struct NgeVertex { float w[8], uv[2], nrm[3], pos[3]; uint32_t rgba; uint8_t has_w, has_uv, has_c, has_n, has_p; } NgeVertex;
/* Reference decode of morph target 0 (scales: s8 /128, s16 /32768, u8 uv /128, u16 uv /32768; through mode keeps raw
 * integer positions/uv). rgba = ABGR8888 as a little-endian word (R in the low byte). */
void nge_vtx_decode(const NgeVtxLayout*, const uint8_t* v, NgeVertex* out);
uint32_t nge_color_to_abgr8888(unsigned fmt /*0..3 PSM*/, uint32_t v);

/* ---- helpers ---- */
const char* nge_op_name(unsigned op);
int nge_op_known(unsigned op);          /* 1 when the opcode is defined (even if only recorded in reg[]) */
float nge_ge_float(uint32_t arg24);
uint64_t nge_frame_digest(const void* frame, size_t bytes);   /* xxh64 over the frame bytes */

#ifdef __cplusplus
}
#endif
