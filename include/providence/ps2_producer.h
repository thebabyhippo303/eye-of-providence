/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef EOP_PS2_PRODUCER_H
#define EOP_PS2_PRODUCER_H

#include <stddef.h>
#include <stdint.h>
#include "eop.h"

#ifdef __cplusplus
extern "C" {
#endif

/* A stateful PS2 GIF stream producer. Each handle owns its three input
 * paths, GS register file, vertex queue, palette and upload history.
 * Feed one graphics stream per handle, from one thread at a time. */
typedef struct EopPs2Producer EopPs2Producer;

typedef struct EopPs2Display {
  uint64_t pmode, smode2;
  uint64_t dispfb1, display1, dispfb2, display2;
  uint64_t bgcolor;
  uint64_t field;
} EopPs2Display;

EopPs2Producer* eop_ps2_producer_open(void);
void eop_ps2_producer_close(EopPs2Producer* producer);
int eop_ps2_producer_reset(EopPs2Producer* producer);

/* Optional. Attach the PS2 renderer that will receive this producer's packets
 * before the first field. This also permits TRXDIR reads of rendered surfaces.
 * Do not operate on its renderer concurrently with the producer. A reset keeps
 * the attachment. Closing the renderer invalidates it. Pass NULL to detach. */
int eop_ps2_producer_attach(EopPs2Producer* producer, EopContext* renderer);

/* The latest local-to-host transfer (TRXDIR 1), packed in GS memory order.
 * A NULL destination or zero capacity queries the required byte count.
 * On a short buffer, returns 0, sets *bytes and leaves dst untouched.
 * A successful read can be repeated until another transfer or reset. */
int eop_ps2_producer_readback(EopPs2Producer* producer, void* dst, size_t capacity, size_t* bytes);

/* Provide the display registers for the new field before feeding commands.
 * GS drawing and texture state persists across fields. */
int eop_ps2_producer_begin(EopPs2Producer* producer, const EopPs2Display* display);

/* Path 1 = XGKICK, 2 = DIRECT, 3 = DMA/FIFO. Input is a stream of
 * little-endian GIF tags and their payloads. Chunks may end mid-quadword.
 * The producer takes a copy before returning. Returns 1 on success. */
int eop_ps2_producer_feed(EopPs2Producer* producer, unsigned path, const void* data, size_t bytes);

/* Returns the complete NGSF v3 packet or NULL. The result remains valid
 * through the next begin and feed calls, until the next successful finish,
 * reset or close. Submit successive packets to the same PS2 context so
 * retained upload IDs continue to name the same data. */
const void* eop_ps2_producer_finish(EopPs2Producer* producer, size_t* bytes);
const char* eop_ps2_producer_last_error(const EopPs2Producer* producer);

#ifdef __cplusplus
}
#endif
#endif
