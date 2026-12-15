/* Copyright (c) 2026 The Nimbus Project.
 * SPDX-License-Identifier: GPL-3.0-only
 * Typed GX stream, renderer ABI v1: the calls a game's GX layer makes instead of writing GameCube FIFO bytes.
 *
 * Each call becomes one typed record in the same ordered stream that carries raw FIFO bytes (the gather pipe), so a
 * typed call and the raw writes around it keep program order. A caller that still has gather-pipe bytes pending
 * must hand them to the renderer (sagas_gx_stream_write) before the typed call; the host's wrappers do that.
 *
 * In the stream a record is framed by an escape byte that GameCube FIFOs never use:
 *   [NIMBUS_GX_TYPED_ESCAPE] [kind] [payload length, 32-bit little-endian] [payload]
 * Payloads are little-endian (host order). Records are applied exactly as the FIFO command they stand for.
 */
#ifndef EOP_DRAW_TYPES_H
#define EOP_DRAW_TYPES_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NIMBUS_GX_TYPED_VERSION 1u
#define NIMBUS_GX_TYPED_ESCAPE 0xF0u
#define NIMBUS_GX_TYPED_HEADER 6u /* escape, kind, 32-bit payload length */

enum NimbusGxTypedKind {
  NIMBUS_GX_TYPED_XF = 1,      /* u16 XF address, u16 word count (1-16), the words (floats as bit patterns) */
  NIMBUS_GX_TYPED_BP = 2,      /* u8 BP register, u32 value (low 24 bits) - the write mask 0xFE included */
  NIMBUS_GX_TYPED_CP = 3,      /* u8 CP register, u32 value */
  NIMBUS_GX_TYPED_CALL_DL = 4, /* u32 guest physical address, u32 size in bytes */
  NIMBUS_GX_TYPED_DRAW = 5,    /* u8 GX draw opcode (primitive | vertex format), u16 vertex count, the vertices as the
                                  FIFO carries them (big-endian, the format's vertex size each) */
};

uint32_t sagas_gx_typed_version(void);
/* XF memory / registers from xf_addr: count host-order words (any count; split into loads of at most 16). */
void sagas_gx_typed_xf(void* gx, uint16_t xf_addr, const uint32_t* words, uint32_t count);
void sagas_gx_typed_bp(void* gx, uint8_t reg, uint32_t value);
void sagas_gx_typed_cp(void* gx, uint8_t reg, uint32_t value);
void sagas_gx_typed_call_dl(void* gx, uint32_t phys_addr, uint32_t size);
void sagas_gx_typed_draw(void* gx, uint8_t opcode, uint16_t count, const void* vertices, uint32_t vertex_bytes);

#ifdef __cplusplus
}
#endif

#endif
