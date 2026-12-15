/* SPDX-License-Identifier: GPL-3.0-only */
/* Eye of Providence: the GBA frame packet (NAGB v1) that eop_submit takes after eop_open("gba", scale).
 *
 * A packet is an EopAgbHeader followed by span_count EopAgbSpan records, and nothing after them. Each span holds the
 * console's display memory as it was for lines first_line .. first_line + line_count - 1: VRAM, palette RAM, OAM and the
 * display IO registers (0x04000000-0x0400005F), as raw little-endian bytes. The spans cover lines 0..159 in order, with no
 * gap and no overlap: a still frame is one span of 160 lines; a frame whose registers or memory change between lines (a
 * raster effect) has one span per change. There are no pointers in the packet. The picture is 240 x 160 times the scale.
 * eop_submit refuses, with a reason in eop_last_error, a bad magic or version, a span count outside 1..160, a reserved
 * field that is not 0, a gap or overlap between spans, a span of 0 lines, and a packet that is short or has bytes after
 * its last span.
 * The structs match the packet on little-endian hosts (x86-64 and little-endian arm64).
 * A big-endian producer must write each integer field in little-endian order.
 * A span occupies about 100 KiB. Use heap storage on a small stack.
 * Compatible with C99 and C++11. Layout assertions require C11 or C++11. */
#ifndef PROVIDENCE_AGB_FRAME_H
#define PROVIDENCE_AGB_FRAME_H
#include <stdint.h>

#define EOP_AGB_MAGIC "NAGBFRM1"            /* the first 8 bytes, no terminating zero */
#define EOP_AGB_VERSION 1u
#define EOP_AGB_WIDTH 240u
#define EOP_AGB_LINES 160u
#define EOP_AGB_VRAM_BYTES 0x18000u
#define EOP_AGB_PALETTE_BYTES 0x400u        /* BG palette 0x000-0x1FF, OBJ palette 0x200-0x3FF, BGR555 */
#define EOP_AGB_OAM_BYTES 0x400u
#define EOP_AGB_IO_BYTES 0x60u
#define EOP_AGB_MEMORY_BYTES (EOP_AGB_VRAM_BYTES + EOP_AGB_PALETTE_BYTES + EOP_AGB_OAM_BYTES + EOP_AGB_IO_BYTES)

typedef struct EopAgbHeader {
  char magic[8];          /* EOP_AGB_MAGIC */
  uint32_t version;       /* EOP_AGB_VERSION */
  uint32_t span_count;    /* 1..160 */
} EopAgbHeader;

typedef struct EopAgbSpan {
  uint16_t first_line;    /* 0..159 */
  uint16_t line_count;    /* 1..160 - first_line */
  uint32_t reserved;      /* 0 (refused otherwise, so a later version can use it) */
  uint64_t machine_tick;  /* the host's clock for the span; informational */
  uint8_t vram[EOP_AGB_VRAM_BYTES];
  uint8_t palette[EOP_AGB_PALETTE_BYTES];
  uint8_t oam[EOP_AGB_OAM_BYTES];
  uint8_t io[EOP_AGB_IO_BYTES];
} EopAgbSpan;

#if defined(__cplusplus)
static_assert(sizeof(EopAgbHeader) == 16, "NAGB v1 header is 16 bytes");
static_assert(sizeof(EopAgbSpan) == 16 + EOP_AGB_MEMORY_BYTES, "NAGB v1 span is 16 bytes and the memory block");
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(EopAgbHeader) == 16, "NAGB v1 header is 16 bytes");
_Static_assert(sizeof(EopAgbSpan) == 16 + EOP_AGB_MEMORY_BYTES, "NAGB v1 span is 16 bytes and the memory block");
#endif

#endif
