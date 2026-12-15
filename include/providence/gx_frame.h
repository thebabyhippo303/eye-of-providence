/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef PROVIDENCE_GX_FRAME_H
#define PROVIDENCE_GX_FRAME_H

#include <stdint.h>

/* NGXF v1 carries a GameCube command stream to eop_submit after eop_open("gc", scale).
 * The header is little-endian. Its C layout matches the file on little-endian machines.
 * The FIFO immediately follows the header. FIFO words, floats and vertex counts are
 * big-endian, as on the console. No alignment padding or trailing bytes are needed.
 *
 * Provide one complete frame, ending with its display copy. When FIFO commands
 * refer to texture data, arrays, palettes or lists, append their contiguous RAM
 * block after the FIFO and set ram_base to its physical guest address. Both
 * sizes are byte counts. The producer in examples/scene_gc.cpp is self-contained
 * and uses no RAM block. The destination of a texture copy does not need
 * initial RAM bytes when it is only read after that copy in this packet.
 * See gx_copy.h to carry copies into later frames. */
#define EOP_GX_MAGIC "NGXFRM01"
#define EOP_GX_VERSION 1u
#define EOP_GX_HEADER_BYTES 32u

typedef struct EopGxHeader {
  char magic[8];          /* Eight bytes of EOP_GX_MAGIC, without the terminating NUL. */
  uint32_t version;       /* EOP_GX_VERSION */
  uint32_t fifo_bytes;    /* Excludes this header. */
  uint32_t ram_base;      /* Physical base address, zero when the block is absent. */
  uint32_t ram_bytes;     /* Byte count following the FIFO, up to 24 MiB. */
  uint32_t reserved[2];   /* Both zero. */
} EopGxHeader;

#if defined(__cplusplus) && __cplusplus >= 201103L
static_assert(sizeof(EopGxHeader) == EOP_GX_HEADER_BYTES, "NGXF header layout");
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(EopGxHeader) == EOP_GX_HEADER_BYTES, "NGXF header layout");
#endif

#endif
