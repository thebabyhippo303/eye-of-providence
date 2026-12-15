// SPDX-License-Identifier: GPL-3.0-only
// Eye of Providence, GameCube: the EFB copies of the last drawn frame as the console writes them into main RAM.
//
// On the console, GXCopyTex writes the copied texture into main RAM and GXCopyDisp writes the picture into the XFB, and
// later frames (a copy drawn as a texture) or the CPU (a memory-card thumbnail, a screenshot) read them from there. A
// GC packet is drawn on its own, from the RAM block it carries (gx_frame.h), so a host that wants a copy in a later
// packet's RAM has to write it there itself, as the hardware would have done. With capture on, the context keeps each
// copy of the last drawn frame as the bytes the console writes:
//   - a texture copy: the GX texture format of the copy (EopGcCopyInfo.format), in its tiles. 4-bit formats are 8x8
//     texels a tile, 8-bit 8x4, 16-bit 4x4, each tile 32 bytes; 32-bit formats are 4x4 texels in 64 bytes, the AR
//     pairs of the 16 texels and then their GB pairs. 16-bit values are big-endian. A row is one row of tiles;
//   - the display copy: YUYV, two bytes a pixel (Y0 U Y1 V a pair, limited-range BT.601), one row a line.
// Rows are returned packed tightly (row_bytes each); a host writes row i at address + i * stride, so the bytes between
// rows in guest RAM stay as they were (stride is the copy's programmed stride, BP 0x4D).
//
// At scale 1 the bytes are the copy's own texels. At a larger scale they are made from the EFB averaged down to the
// console's size (each console pixel the mean of its scale x scale samples, depth included), then copied as at scale 1,
// so they are what the console makes only where the scaled picture agrees with the console's (flags: SCALED).
#pragma once

#include <stdint.h>
#include <stddef.h>
#include "eop.h"

#ifdef __cplusplus
extern "C" {
#endif

// What a context captures (the bits a host asks for; 0, the default: nothing, and no extra GPU work or readback).
#define EOP_GC_CAPTURE_TEXTURES 1u   // texture copies (GXCopyTex)
#define EOP_GC_CAPTURE_DISPLAY 2u    // the display copy (GXCopyDisp), as YUYV

// EopGcCopyInfo.flags
#define EOP_GC_COPY_DISPLAY 1u   // the display copy: format 0xF, YUYV rows
#define EOP_GC_COPY_DEPTH 2u     // a depth copy (a Z format): from the depth buffer
#define EOP_GC_COPY_SCALED 4u    // made at a scale above 1, from the EFB averaged down to the console's size
#define EOP_GC_COPY_PADDED 8u    // the last tile column or row reaches past the copied rectangle: as on the console,
                                 // whole tiles are written, those texels copied the same way from the EFB beyond the
                                 // rectangle (below it, its last line when the copy clamps there; past the EFB's edge,
                                 // the edge pixel)

typedef struct EopGcCopyInfo {
  uint32_t address;     // physical guest address of the first row (the copy's destination, BP 0x4B)
  uint32_t row_bytes;   // bytes of one row: a row of tiles, or one YUYV line (2 bytes a pixel)
  uint32_t stride;      // bytes from one row to the next in guest RAM (BP 0x4D times 32; row_bytes when never written)
  uint32_t rows;        // rows: of tiles, or lines
  uint32_t width;       // texels across (after half scale), or pixels of a line
  uint32_t height;      // texels down (after half scale), or lines (after the vertical scale, or the field's lines)
  uint32_t format;      // the copy's GX texture format (0x0-0x6, 0x20-0x2C colour, 0x11-0x3C depth), or 0xF (display)
  uint32_t flags;       // EOP_GC_COPY_*
} EopGcCopyInfo;

/* Opt in before eop_submit with either capture bit or both. Pass 0 to
 * disable future captures. The last accepted frame's copies remain readable
 * until the next accepted frame or eop_close, including after a refusal.
 * Returns 1 on success, 0 on invalid arguments or a device error. */
int eop_gc_capture_copies(EopContext* ctx, unsigned flags);

/* Number of copies in command order for the last accepted frame, or zero
 * before the first frame. Returns -1 on error. */
int eop_gc_copy_count(EopContext* ctx);

/* Read a zero-based copy. Both info and bytes are required. With dst NULL
 * or capacity zero, return only the descriptor and required byte count.
 * A short buffer is left untouched and both outputs are still set. Returns
 * 1 on success or 0 on failure. Copy row r to info.address + r * info.stride
 * after checking the destination against your guest memory size. */
int eop_gc_read_copy(EopContext* ctx, unsigned index, EopGcCopyInfo* info,
                     void* dst, size_t capacity, size_t* bytes);

#ifdef __cplusplus
}
#endif
