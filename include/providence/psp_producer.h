/* SPDX-License-Identifier: GPL-3.0-only */
/* PSP GE display lists and guest memory to NGEF v1. No window or GPU is needed here. */
#ifndef EOP_PSP_PRODUCER_H
#define EOP_PSP_PRODUCER_H

#include <stddef.h>
#include <stdint.h>
#include "portable_frame.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct EopPspProducer EopPspProducer;

/* The producer copies this table. Keep user and the callbacks alive until close.
 * GE addresses are 28-bit byte addresses. Read/write exactly bytes and return 1
 * on success or 0 for an unmapped range. The write callback is optional unless
 * the list uses TRXKICK. Transfer writes take effect immediately.
 * During list execution only these callbacks may change the mapped bytes. */
typedef struct EopPspMemory {
  void* user;
  int (*read)(void* user, uint32_t address, void* dst, uint32_t bytes);
  int (*write)(void* user, uint32_t address, const void* src, uint32_t bytes);
} EopPspMemory;

typedef struct EopPspDisplay {
  uint32_t address;   /* first displayed byte, e.g. 0x04000000 */
  uint32_t stride;    /* pixels per row, e.g. 512 */
  uint32_t format;    /* 0 = 5650, 1 = 5551, 2 = 4444, 3 = 8888 */
  uint64_t field;     /* display field number */
  uint64_t sequence;  /* host frame number */
} EopPspDisplay;

typedef enum EopPspResult {
  EOP_PSP_ERROR = 0,
  EOP_PSP_DONE = 1,     /* list reached END */
  EOP_PSP_STALLED = 2,  /* move or clear the stall address before resuming */
  EOP_PSP_YIELD = 3,    /* command budget exhausted, resume or reset */
  EOP_PSP_PAUSED = 4    /* process SIGNAL or FINISH, then resume */
} EopPspResult;

/* One caller at a time per producer. Producers are independent. A zero budget
 * selects the default of 1,048,576 commands per call. */
EopPspProducer* eop_psp_producer_open(const EopPspMemory* memory, uint32_t command_budget);
void eop_psp_producer_close(EopPspProducer* producer);
int eop_psp_producer_reset(EopPspProducer* producer);

/* Start a list at a 4-byte-aligned GE address. A zero stall disables stalls.
 * After PAUSED, read the events and resume when ready.
 * Run additional lists in order after DONE. Registers, matrices and palette
 * state carry between lists and across frame boundaries. After a decoder
 * error reset the producer before starting over. Reset leaves guest RAM alone. */
EopPspResult eop_psp_producer_list(EopPspProducer* producer, uint32_t id, uint32_t address, uint32_t stall);
EopPspResult eop_psp_producer_resume(EopPspProducer* producer, uint32_t stall);

/* Take a pending NGE_SIGNAL or NGE_FINISH event and return its kind. Zero
 * means the queue is empty. The queue retains the latest 64 events. The
 * complete event sequence is also in the sealed frame. */
unsigned eop_psp_producer_event(EopPspProducer* producer, NimbusGeEvent* event);

/* Append the display record and return a complete NGEF packet for eop_submit.
 * The pointer belongs to the producer until the next successful finish, reset
 * or close. Failure returns NULL with *bytes = 0. A stalled list can continue
 * on a later display field. A command-budget yield must be resumed first.
 * For a command-free repeat of the same display, the packet retains its
 * display record and sets NGE_FRAME_REPEAT. A host retaining the previous
 * picture can reuse it. Reset the producer when starting a new session. */
const void* eop_psp_producer_finish(EopPspProducer* producer, const EopPspDisplay* display, size_t* bytes);
const char* eop_psp_producer_last_error(const EopPspProducer* producer);

#ifdef __cplusplus
}
#endif
#endif
