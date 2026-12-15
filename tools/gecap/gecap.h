// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// .gecap: dev capture of GE activity (ADR-2 decision 9). A capture is a sequence of FRAMES. Each frame holds the decoder state at
// its start, the memory pages the decoder touched, the ops the HLE issued (list enqueue / stall update / display flip), and the
// digest of the NimbusGeFrame the decoder produced. Replaying the ops through nge_dec_* must reproduce the digest byte for byte.
//
// File layout (little-endian):
//   header   : "GECAP001" u32 version(1) u32 flags u32 reserved u32 reserved                    (24 bytes)
//              flags bit0: the HLE memory had page_version (replay then serves VERS; else the decoder hashes texture bytes)
//   chunk    : u32 tag, u32 bytes, payload[bytes]                                               (8-byte aligned payloads not required)
//   FRAM     : u64 frame_seq, u64 field, u32 console, u32 nge_dec_state_bytes                   frame start
//   OPTS     : NgeOptions (once, after the header; replay must create its decoder with these)
//   DSTA     : NgeDecState (bytes as written by nge_dec_save_state)
//   LSTS     : u32 count, then count x NgeList   lists still alive at frame start (stalled / not finished)
//   VERS     : u32 count, then count x {u32 addr, u32 bytes, u64 version}   page_version answers in query order (replay serves them back)
//   MPAG     : u32 addr (4096-aligned), u32 4096, data[4096]   memory page; later MPAGs of the same page overwrite (CPU changed it)
//   OENQ     : u32 list_id, u32 start, u32 stall, u32 cbid, u32 arg     sceGeListEnQueue(+Head): init list and run
//   OSTL     : u32 list_id, u32 stall                                   sceGeListUpdateStallAddr: set stall and run
//   ODSP     : u32 fb_addr, u32 stride, u32 psm, u32 pad, u64 field     sceDisplaySetFrameBuf took effect
//   OTIM     : u64 virtual_ns                                           nge_dec_set_time_ns before the next op
//   SEAL     : u32 flags, u32 pad, u64 field, u64 frame_seq, u64 digest(xxh64 of the frame bytes), u32 frame_bytes, u32 pad   frame end
// Chunks of one frame appear in this order: FRAM DSTA VERS? then the op stream (MPAG* op)*, then SEAL. MPAG chunks precede the
// op that first needs them. Unknown tags are skipped by readers (forward compatibility).
#include <stdint.h>
#include <stdio.h>
#include "nimbus_ge_decoder.h"
#ifdef __cplusplus
extern "C" {
#endif
#define GECAP_TAG(a, b, c, d) ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
enum { GECAP_FRAM = GECAP_TAG('F','R','A','M'), GECAP_DSTA = GECAP_TAG('D','S','T','A'), GECAP_VERS = GECAP_TAG('V','E','R','S'),
       GECAP_MPAG = GECAP_TAG('M','P','A','G'), GECAP_OENQ = GECAP_TAG('O','E','N','Q'), GECAP_OSTL = GECAP_TAG('O','S','T','L'),
       GECAP_ODSP = GECAP_TAG('O','D','S','P'), GECAP_OTIM = GECAP_TAG('O','T','I','M'), GECAP_SEAL = GECAP_TAG('S','E','A','L'), GECAP_OPTS = GECAP_TAG('O','P','T','S'), GECAP_LSTS = GECAP_TAG('L','S','T','S') };
#define GECAP_PAGE 4096u

/* ---- writer (HLE side; also used by the synthetic generator) ---- */
typedef struct GecapWriter GecapWriter;
GecapWriter* gecap_open(const char* path);
int gecap_close(GecapWriter*);                         /* 0 ok; flushes an unfinished frame as-is */
/* Wrap the real memory for the decoder: reads/writes/page_version go through the capture. Use the returned NgeMem in nge_dec_create. */
NgeMem gecap_wrap_mem(GecapWriter*, const NgeMem* real);
void gecap_set_options(GecapWriter*, const NgeOptions*);   /* decoder options used (stored once; replay must use the same) */
void gecap_frame_begin(GecapWriter*, const NgeDecoder*, uint64_t frame_seq, uint64_t field, uint32_t console, const NgeList* lists, uint32_t nlists);
void gecap_op_enqueue(GecapWriter*, uint32_t id, uint32_t start, uint32_t stall, uint32_t cbid, uint32_t arg);   /* call BEFORE nge_dec_run */
void gecap_op_stall(GecapWriter*, uint32_t id, uint32_t stall);
void gecap_op_display(GecapWriter*, uint32_t fb, uint32_t stride, uint32_t psm, uint64_t field);
void gecap_op_time(GecapWriter*, uint64_t ns);
int gecap_frame_end(GecapWriter*, uint32_t flags, uint64_t field, uint64_t frame_seq, const void* frame, size_t frame_bytes);

/* ---- reader / replay ---- */
typedef struct GecapReader GecapReader;
GecapReader* gecap_reader_open(const char* path);
int gecap_reader_options(const GecapReader*, NgeOptions* out);   /* 1 when the capture carried OPTS */
void gecap_reader_close(GecapReader*);
typedef struct GecapFrameResult {
  uint64_t frame_seq, field; uint32_t console;
  void* frame; size_t frame_bytes;            /* produced by the replay (malloc'd; caller frees) */
  uint64_t digest, expected_digest;           /* expected 0 = capture had none */
  int match;                                  /* 1 when digest == expected_digest (or expected 0) */
  uint32_t ops, pages;
  NgeStats delta;                             /* decoder statistics for this frame only */
} GecapFrameResult;
/* Replays the next frame through `dec` (created by the caller with a memory from gecap_replay_mem). Returns 1 frame produced,
 * 0 end of file, -1 corrupt file. */
int gecap_replay_next(GecapReader*, NgeDecoder* dec, GecapFrameResult* out);
NgeMem gecap_replay_mem(GecapReader*);        /* sparse paged memory fed by the capture; give it to nge_dec_create */

/* ---- PNG (png.c): 8-bit RGBA, stored deflate (no compression), returns 0 ok ---- */
int gecap_write_png(const char* path, const uint8_t* rgba, unsigned w, unsigned h);
uint32_t gecap_crc32(uint32_t crc, const void* data, size_t n);
#ifdef __cplusplus
}
#endif
