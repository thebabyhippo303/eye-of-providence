/* SPDX-License-Identifier: GPL-3.0-only */
#if defined(__GNUC__)
#pragma GCC visibility push(default)
#endif
#include <providence/psp_producer.h>
#if defined(__GNUC__)
#pragma GCC visibility pop
#endif
#include "eop_error.h"
#include "nimbus_ge_decoder.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct EopPspProducer {
  EopPspMemory memory;
  NgeDecoder* decoder;
  NgeList list;
  EopPspResult state;
  uint32_t budget;
  void* frame;
  char error[224];
};

static int error(EopPspProducer* p, const char* why) {
  if (p) snprintf(p->error, sizeof p->error, "%s", why);
  return eop_internal_error(why);
}

static void clear_error(EopPspProducer* p) {
  p->error[0] = 0;
  eop_internal_error(NULL);
}

static int valid_range(uint32_t address, uint32_t bytes) {
  return address < 0x10000000u && bytes <= 0x10000000u - address;
}

static int read_memory(void* user, uint32_t address, void* dst, uint32_t bytes) {
  EopPspProducer* p = user;
  return !valid_range(address, bytes) || !p->memory.read(p->memory.user, address, dst, bytes);
}

static int write_memory(void* user, uint32_t address, const void* src, uint32_t bytes) {
  EopPspProducer* p = user;
  return !valid_range(address, bytes) || !p->memory.write(p->memory.user, address, src, bytes);
}

int eop_psp_producer_reset(EopPspProducer* p) {
  if (!p) return error(NULL, "PSP GE reset needs a producer.");
  NgeMem mem = {0};
  mem.read = read_memory;
  mem.write = p->memory.write ? write_memory : NULL;
  mem.user = p;
  NgeOptions opt = {0};
  opt.max_cmds_per_run = p->budget;
  opt.repeat_display = 1;
  opt.patch_passthrough = 1;  /* the GE renderer tessellates Bezier and spline controls */
  NgeDecoder* fresh = nge_dec_create(&mem, &opt);
  if (!fresh) return error(p, "Cannot allocate PSP GE decoder.");
  nge_dec_destroy(p->decoder);
  nge_dec_live_lists(fresh);
  p->decoder = fresh;
  free(p->frame);
  p->frame = NULL;
  memset(&p->list, 0, sizeof p->list);
  p->state = EOP_PSP_DONE;
  clear_error(p);
  return 1;
}

EopPspProducer* eop_psp_producer_open(const EopPspMemory* memory, uint32_t command_budget) {
  if (!memory || !memory->read) {
    error(NULL, "PSP GE requires a guest memory read callback.");
    return NULL;
  }
  EopPspProducer* p = calloc(1, sizeof *p);
  if (!p) {
    error(NULL, "Cannot allocate PSP GE producer.");
    return NULL;
  }
  p->memory = *memory;
  p->budget = command_budget;
  if (!eop_psp_producer_reset(p)) {
    free(p);
    return NULL;
  }
  return p;
}

void eop_psp_producer_close(EopPspProducer* p) {
  eop_internal_error(NULL);
  if (!p) return;
  nge_dec_destroy(p->decoder);
  free(p->frame);
  free(p);
}

static EopPspResult execute(EopPspProducer* p) {
  const NgeRunResult result = p->state == EOP_PSP_PAUSED ? nge_list_resume(p->decoder, &p->list)
                                                        : nge_dec_run(p->decoder, &p->list);
  const NgeStats* stats = nge_dec_stats(p->decoder);
  const char* why = NULL;
  if (stats->mem_faults) why = "unmapped guest memory";
  else if (stats->blob_overflows) why = "frame data exceeds decoder capacity";
  else if (result == NGE_RUN_ERROR || stats->list_errors) why = "invalid list control flow";
  else if (stats->unsupported) why = "unsupported GE command or incomplete draw data";
  else if (result == NGE_RUN_PAUSED) p->state = EOP_PSP_PAUSED;
  else if (result == NGE_RUN_DONE) p->state = EOP_PSP_DONE;
  else if (result == NGE_RUN_STALLED) p->state = EOP_PSP_STALLED;
  else if (result == NGE_RUN_LIMIT) p->state = EOP_PSP_YIELD;
  else why = "unhandled GE stop condition";
  if (why) {
    char message[224];
    snprintf(message, sizeof message, "PSP GE list %u stopped at PC 0x%08x (%s). Reset before replay.",
             p->list.id, p->list.pc, why);
    error(p, message);
    p->state = EOP_PSP_ERROR;
  } else {
    clear_error(p);
  }
  return p->state;
}

static int word_address(uint32_t address) { return !(address & 3u) && valid_range(address, 4); }

EopPspResult eop_psp_producer_list(EopPspProducer* p, uint32_t id, uint32_t address, uint32_t stall) {
  if (!p) return error(NULL, "PSP GE list needs a producer.");
  if (p->state == EOP_PSP_ERROR) return error(p, "Reset the PSP GE producer after a decoder error.");
  if (p->state != EOP_PSP_DONE) return error(p, "Resume or reset the pending GE list first.");
  if (!word_address(address) || !word_address(stall))
    return error(p, "PSP GE list addresses must be aligned 28-bit addresses.");
  nge_list_init(&p->list, id, address, stall);
  return execute(p);
}

EopPspResult eop_psp_producer_resume(EopPspProducer* p, uint32_t stall) {
  if (!p || (p->state != EOP_PSP_STALLED && p->state != EOP_PSP_YIELD && p->state != EOP_PSP_PAUSED))
    return error(p, "No pending PSP GE list to resume.");
  if (!word_address(stall)) return error(p, "PSP GE stall must be an aligned 28-bit address.");
  nge_list_set_stall(&p->list, stall);
  return execute(p);
}

unsigned eop_psp_producer_event(EopPspProducer* p, NimbusGeEvent* event) {
  if (!p || !event) return error(p, "PSP GE event read needs a producer and a destination.");
  clear_error(p);
  NgeEvent entry;
  if (!nge_dec_drain_events(p->decoder, &entry, 1)) return 0;
  *event = entry.ev;
  return entry.kind;
}

const void* eop_psp_producer_finish(EopPspProducer* p, const EopPspDisplay* display, size_t* bytes) {
  if (bytes) *bytes = 0;
  if (!p || !display || !bytes) {
    error(p, "PSP GE finish needs a producer, a display and a byte count.");
    return NULL;
  }
  if (p->state == EOP_PSP_YIELD || p->state == EOP_PSP_ERROR) {
    error(p, "Cannot publish this PSP field. Resume a yielded list or reset a failed decoder.");
    return NULL;
  }
  if (!valid_range(display->address, 1) || !display->stride || display->stride > 0xffffu || display->format > 3u) {
    error(p, "Invalid PSP display address, stride or pixel format.");
    return NULL;
  }
  nge_dec_display(p->decoder, display->address, display->stride, display->format, display->field);
  size_t count = 0;
  void* frame = nge_dec_seal(p->decoder, 0, display->field, display->sequence, &count);
  if (!frame || nimbus_ge_frame_validate(frame, count) != 0 ||
      ((const NimbusGeFrameHeader*)frame)->unsupported != 0) {
    free(frame);
    p->state = EOP_PSP_ERROR;
    error(p, "Could not seal a valid PSP GE frame. Reset before replay.");
    return NULL;
  }
  free(p->frame);
  p->frame = frame;
  *bytes = count;
  clear_error(p);
  return frame;
}

const char* eop_psp_producer_last_error(const EopPspProducer* p) {
  return p ? p->error : "No PSP GE producer.";
}
