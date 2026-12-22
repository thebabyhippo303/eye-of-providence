// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// One little-endian NGEF v1 frame. A producer seals the render state,
// draw records and referenced bytes before submitting them. Use psp_producer.h
// to execute GE lists against the host's guest memory callbacks, or build the
// records directly as in examples/scene_psp.cpp.
// Layout: NimbusGeFrameHeader | records (each NimbusGeRecord + payload, 8-aligned) | blob (16-aligned copied bytes).
// All integers little-endian host order (every supported host is little-endian; the static asserts pin the sizes).
// Floats are IEEE binary32 bit patterns stored in uint32_t (GE 24-bit floats are widened as arg << 8).
// Records appear in GE execution order. A record references blob bytes by (offset from frame start, bytes).
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#ifdef __cplusplus
extern "C" {
#endif
#define NIMBUS_GE_STREAM_VERSION 1u
#define NIMBUS_GE_FRAME_MAGIC 0x4645474Eu   /* bytes 'N','G','E','F' */
#define NIMBUS_GE_NONE 0xFFFFFFFFu          /* "no id" for target/texture/state references */

typedef struct NimbusGeFrameHeader {        /* 64 bytes */
  uint32_t magic;
  uint16_t version, header_bytes;           /* NIMBUS_GE_STREAM_VERSION, sizeof(NimbusGeFrameHeader) */
  uint32_t total_bytes;                     /* header + records + blob */
  uint32_t record_bytes;                    /* records start right after the header */
  uint32_t blob_offset, blob_bytes;         /* from the frame start; 16-aligned */
  uint32_t record_count;
  uint8_t  console;                         /* 0..3: which console of this process produced it */
  uint8_t  view;                            /* split-screen viewport index the host assigned (0 = full screen) */
  uint8_t  flags;                           /* NGE_FRAME_* */
  uint8_t  reserved0;
  uint64_t field;                           /* console field (vblank count) at which the frame was sealed */
  uint64_t frame_seq;                       /* per-console frame counter (gaps = frames the host dropped) */
  uint32_t display_target;                  /* target id shown by this frame (NIMBUS_GE_NONE = blank / unchanged) */
  uint32_t unsupported;                     /* number of NGE_UNSUPPORTED records (renderer reports, never hides) */
  uint64_t reserved1;
} NimbusGeFrameHeader;
enum { NGE_FRAME_BLANK = 1, NGE_FRAME_REPEAT = 2 /* no new GE work: present the previous picture again */ };

typedef struct NimbusGeRecord { uint16_t kind, flags; uint32_t bytes; } NimbusGeRecord;   /* payload bytes follow */
enum NimbusGeRecordKind {
  NGE_STATE = 1,        /* NimbusGeState: full render state snapshot, emitted only when it changed since the last one */
  NGE_TARGET = 2,       /* NimbusGeTarget: render target (FBP/FBW/PSM + ZBP/ZBW) becomes current */
  NGE_TEXTURE = 3,      /* NimbusGeTexture: texture descriptor, bytes copied only when its version changed */
  NGE_DRAW = 4,         /* NimbusGeDraw */
  NGE_CLEAR = 5,        /* NimbusGeClear: a clear-mode rectangle recognised by the decoder */
  NGE_TRANSFER = 6,     /* NimbusGeTransfer: block transfer the decoder already applied to guest memory */
  NGE_SIGNAL = 7,       /* NimbusGeEvent */
  NGE_FINISH = 8,       /* NimbusGeEvent */
  NGE_LIST = 9,         /* NimbusGeEvent: a display list started (flags 1) or ended (flags 2) */
  NGE_DISPLAY = 10,     /* NimbusGeDisplay: sceDisplaySetFrameBuf took effect */
  NGE_UNSUPPORTED = 11  /* NimbusGeUnsupported: decoder met state it cannot express (loud; counted in the header) */
};

/* Full render state. reg[] holds the last command word written for every opcode 0x00..0xFF (opcode in bits 24-31, so a
 * renderer reads any enable/blend/test/fog/light/texture-function setting from reg[op] & 0xFFFFFF). Matrices are the values
 * uploaded through the *DATA commands, as binary32 bits, row-major as the GE stores them (world/view/tex 4x3, proj 4x4). */
typedef struct NimbusGeState {              /* 1664 bytes */
  uint32_t id;                              /* frame-local id referenced by draws */
  uint32_t changed;                         /* NGE_STATE_CHANGED_* since the previous state record (hint only) */
  uint32_t reg[256];
  uint32_t world[12], view[12], proj[16], tex[12];
  uint32_t bone[8][12];
  uint32_t morph[8];                        /* morph weights */
  uint32_t reserved[2];
} NimbusGeState;
enum { NGE_STATE_CHANGED_REGS = 1, NGE_STATE_CHANGED_MATRICES = 2, NGE_STATE_CHANGED_BONES = 4 };

typedef struct NimbusGeTarget {             /* 32 bytes */
  uint32_t id;
  uint32_t fb_addr, fb_stride, fb_psm;      /* guest address (VRAM, 0x04xxxxxx folded), stride in pixels, 0..3 */
  uint32_t z_addr, z_stride;                /* 0 / 0 when the frame draws without depth */
  uint16_t width, height;                   /* drawable extent the decoder derived (region/scissor/stride); renderer may grow it */
  uint32_t flags;                           /* NGE_TARGET_* */
} NimbusGeTarget;
enum { NGE_TARGET_DEPTH = 1, NGE_TARGET_SAMPLED = 2 /* some later texture in this frame reads this address */ };

/* Texture. version = the console's page version of the source range (RAM pages by writeback epoch and host write
 * counters, VRAM by content hash). level_blob_bytes[l] == 0 means "same bytes as the last frame that sent this (key,
 * version)". content_hash is xxh64 of the level-0 texel rows (stride removed, swizzle kept) when the decoder computed it,
 * else 0 and the renderer computes it from the blob. rt_id != NIMBUS_GE_NONE: the address is a live render target. */
typedef struct NimbusGeTexture {            /* 200 bytes */
  uint32_t id;
  uint8_t  psm, levels, swizzle, clut_psm;  /* TPSM 0..10, mip levels 1..8, TMODE bit0, CMODE bits 0-1 */
  uint32_t addr[8];
  uint16_t bufw[8];
  uint16_t w[8], h[8];                      /* in texels (2^TSIZE) */
  uint32_t clut_addr;
  uint8_t  clut_shift, clut_mask, clut_start, clut_flags;
  uint32_t clut_entries;                    /* entries loaded by CLOAD (blocks * 8 or * 16 by format) */
  uint32_t reserved0;
  uint64_t version;
  uint64_t content_hash;
  uint32_t level_blob_off[8], level_blob_bytes[8];
  uint32_t clut_blob_off, clut_blob_bytes;
  uint32_t rt_id;
  uint32_t flags;                           /* NGE_TEX_* */
} NimbusGeTexture;
/* NimbusGeTexture.flags. NGE_TEX_TRANSFER_SOURCE (GECORE-2): not a sampled texture but the source pixels of the NGE_TRANSFER
 * record that follows it (w x h texels of bpp bytes, tightly packed rows in level 0); no draw references it.
 * NimbusGeTexture.reserved0 (GECORE-2, only with the decoder's texture_dedupe on): low 32 bits of the CLUT content hash | 1, so a
 * renderer can key a CLUT texture whose bytes were omitted; 0 otherwise. */
/* NGE_TEX_COPY_HINT: this memory received a copy out of video memory (an NGE_TRANSFER) and nothing has written to it since. If the source
 * was a target, its pixels exist only in the renderer: it should use the picture it kept of that copy. The bytes are still attached. */
enum { NGE_TEX_RT_HINT = 1, NGE_TEX_TRANSFER_SOURCE = 2, NGE_TEX_COPY_HINT = 4 };

/* A primitive batch. Vertex bytes are copied exactly as the GE would read them (VTYPE layout), covering every vertex the
 * draw references (index_min..index_max when indexed). Bezier/spline patches carry control points; the renderer
 * tessellates with the supplied patch divisions. */
typedef struct NimbusGeDraw {               /* 64 bytes */
  uint32_t state_id, target_id, texture_id;
  uint8_t  prim;                            /* PRIM bits 16-18: points, lines, strip, triangles, strip, fan, sprites */
  uint8_t  kind;                            /* NGE_DRAW_PRIM / BEZIER / SPLINE */
  uint8_t  clear;                           /* CLEAR command flags when drawn in clear mode, else 0 */
  uint8_t  reserved0;
  uint32_t vtype;                           /* VTYPE argument (24 bits) */
  uint32_t vertex_count;                    /* PRIM count (or ucount*vcount for patches) */
  uint32_t vtx_blob_off, vtx_bytes;
  uint32_t idx_blob_off, idx_bytes;         /* 0/0 when not indexed */
  uint32_t index_min, index_max;
  uint16_t patch_u, patch_v;
  uint8_t  patch_div_s, patch_div_t, patch_prim, patch_flags;
  uint32_t list_id;
  uint32_t cmd_addr;                        /* guest address of the PRIM/BEZIER/SPLINE command (diagnostics, .gecap) */
} NimbusGeDraw;
enum { NGE_DRAW_PRIM = 0, NGE_DRAW_BEZIER = 1, NGE_DRAW_SPLINE = 2 };

typedef struct NimbusGeClear {              /* 24 bytes */
  uint32_t target_id;
  uint32_t flags;                           /* NGE_CLEAR_COLOR | NGE_CLEAR_STENCIL | NGE_CLEAR_DEPTH */
  uint16_t x0, y0, x1, y1;                  /* exclusive x1/y1, in target pixels */
  uint32_t color;                           /* ABGR8888 (alpha = stencil value) */
  uint32_t depth;                           /* 16-bit depth in the low half */
} NimbusGeClear;
enum { NGE_CLEAR_COLOR = 1, NGE_CLEAR_STENCIL = 2, NGE_CLEAR_DEPTH = 4 };

/* NimbusGeRecord.flags of an NGE_TRANSFER: the source pixels travel in the NGE_TEXTURE record (NGE_TEX_TRANSFER_SOURCE) just
 * before it (decoder option transfer_bytes: transfers whose destination is VRAM). */
/* NGE_TRANSFER_FROM_COPY: the source is memory that still holds an earlier copy out of video memory (see NGE_TEX_COPY_HINT). */
enum { NGE_TRANSFER_HAS_BYTES = 1, NGE_TRANSFER_FROM_COPY = 2 };
typedef struct NimbusGeTransfer {           /* 32 bytes */
  uint32_t src_addr, src_stride, dst_addr, dst_stride;
  uint16_t sx, sy, dx, dy, w, h;
  uint32_t bpp;                             /* 2 or 4 */
} NimbusGeTransfer;

typedef struct NimbusGeEvent {              /* 24 bytes */
  uint32_t list_id;
  uint32_t arg;                             /* SIGNAL/FINISH argument, or list start address for NGE_LIST */
  uint32_t end_arg;                         /* the following END command's argument (SIGNAL behaviour) */
  uint32_t cmd_addr;
  uint64_t virtual_ns;                      /* console virtual time the decoder assigned to the event */
} NimbusGeEvent;

typedef struct NimbusGeDisplay {            /* 24 bytes */
  uint32_t fb_addr, stride, psm, target_id;
  uint64_t field;
} NimbusGeDisplay;

typedef struct NimbusGeUnsupported {        /* 16 bytes */
  uint32_t opcode, arg, cmd_addr, count;
} NimbusGeUnsupported;

#define NIMBUS_GE_ASSERT(c, m) _Static_assert(c, m)
#ifdef __cplusplus
#undef NIMBUS_GE_ASSERT
#define NIMBUS_GE_ASSERT(c, m) static_assert(c, m)
#endif
NIMBUS_GE_ASSERT(sizeof(NimbusGeFrameHeader) == 64, "NimbusGeFrameHeader size");
NIMBUS_GE_ASSERT(sizeof(NimbusGeRecord) == 8, "NimbusGeRecord size");
NIMBUS_GE_ASSERT(sizeof(NimbusGeState) == 1664, "NimbusGeState size");
NIMBUS_GE_ASSERT(sizeof(NimbusGeTarget) == 32, "NimbusGeTarget size");
NIMBUS_GE_ASSERT(sizeof(NimbusGeTexture) == 200, "NimbusGeTexture size");
NIMBUS_GE_ASSERT(sizeof(NimbusGeDraw) == 64, "NimbusGeDraw size");
NIMBUS_GE_ASSERT(sizeof(NimbusGeClear) == 24, "NimbusGeClear size");
NIMBUS_GE_ASSERT(sizeof(NimbusGeTransfer) == 32, "NimbusGeTransfer size");
NIMBUS_GE_ASSERT(sizeof(NimbusGeEvent) == 24, "NimbusGeEvent size");
NIMBUS_GE_ASSERT(sizeof(NimbusGeDisplay) == 24, "NimbusGeDisplay size");
NIMBUS_GE_ASSERT(sizeof(NimbusGeUnsupported) == 16, "NimbusGeUnsupported size");

/* Record walk. Returns the next record or NULL at the end / on a malformed frame (validate first). */
static inline const NimbusGeRecord* nimbus_ge_first(const NimbusGeFrameHeader* f) {
  return f->record_count ? (const NimbusGeRecord*)(const void*)((const uint8_t*)f + f->header_bytes) : (const NimbusGeRecord*)0;
}
static inline const NimbusGeRecord* nimbus_ge_next(const NimbusGeFrameHeader* f, const NimbusGeRecord* r) {
  const uint8_t* end = (const uint8_t*)f + f->header_bytes + f->record_bytes;
  const uint8_t* n = (const uint8_t*)r + sizeof *r + ((r->bytes + 7u) & ~7u);
  return n + sizeof *r <= end ? (const NimbusGeRecord*)(const void*)n : (const NimbusGeRecord*)0;
}
static inline const void* nimbus_ge_payload(const NimbusGeRecord* r) { return (const void*)(r + 1); }
/* Full structural check (magic, version, sizes, every record's kind/size, every blob reference in range). 0 = ok, else the
 * byte offset + 1 of the first problem. The renderer validates every frame before use. */
size_t nimbus_ge_frame_validate(const void* frame, size_t bytes);

/* Hand-off to the renderer. The producer keeps the bytes immutable until release() is called (from the GX thread). */
typedef struct NimbusGeFrameRef {
  const NimbusGeFrameHeader* frame;
  void (*release)(void* user, const NimbusGeFrameHeader* frame);
  void* user;
} NimbusGeFrameRef;
/* Legacy frame-reference interface. A missing callback means the frame was
 * allocated with malloc. Consumers that forward a reference must preserve its
 * callback and user pointer. eop_submit takes the raw packet and a byte count
 * instead. Its caller retains ownership of the source buffer. */
#define NIMBUS_GE_FRAME_RELEASE 1
static inline void nimbus_ge_frame_ref_release(const NimbusGeFrameRef* r) {
  if (!r || !r->frame) return;
  if (r->release) r->release(r->user, r->frame); else free((void*)r->frame);
}
/* For hosts using the queued interface, 1 transfers ownership, 0 leaves
 * the frame with the producer. */
typedef int (*NimbusPspGraphicsFrameFn)(void* renderer, const NimbusGeFrameRef* ref);
#define NIMBUS_PSP_GRAPHICS_FRAME_SYMBOL "nimbus_psp_graphics_frame"

/* Texture replacement key (shared naming scheme): tex1_{W}x{H}_{xxh64}[_{clut}]_{fmt}{s}
 *   W,H decimal level-0 size; xxh64 = 16 lower-case hex digits of the level-0 texel rows (stride removed, stored order);
 *   clut = 16 hex digits of xxh64 over the effective palette (16 or 256 entries after shift/mask/start), only for T4/T8/
 *   T16/T32; fmt = TPSM decimal; trailing 's' when swizzled. Example: tex1_256x128_0123456789abcdef_fedcba9876543210_5s
 * Writes at most 80 bytes including NUL; returns the length. */
static inline size_t nimbus_ge_texture_key(char out[80], unsigned w, unsigned h, uint64_t texels, int has_clut, uint64_t clut,
                                           unsigned psm, int swizzled) {
  static const char hx[] = "0123456789abcdef";
  char* p = out; const char* s = "tex1_"; while (*s) *p++ = *s++;
  unsigned v[2] = {w, h};
  for (int k = 0; k < 2; k++) { char t[12]; int n = 0; unsigned x = v[k]; do { t[n++] = (char)('0' + x % 10u); x /= 10u; } while (x && n < 11);
    while (n) *p++ = t[--n];
    *p++ = k ? '_' : 'x';
  }
  for (int i = 15; i >= 0; i--) *p++ = hx[(texels >> (i * 4)) & 15u];
  if (has_clut) { *p++ = '_'; for (int i = 15; i >= 0; i--) *p++ = hx[(clut >> (i * 4)) & 15u]; }
  *p++ = '_'; { char t[12]; int n = 0; unsigned x = psm; do { t[n++] = (char)('0' + x % 10u); x /= 10u; } while (x && n < 11); while (n) *p++ = t[--n]; }
  if (swizzled) *p++ = 's';
  *p = 0; return (size_t)(p - out);
}
#ifdef __cplusplus
}
#endif
