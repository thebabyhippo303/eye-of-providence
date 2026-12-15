/* SPDX-License-Identifier: GPL-3.0-only */
/* Generic GBA scanline-to-NAGB v1 frame producer (per-context, zero globals, zero game logic). */
#include <providence/gba_producer.h>
#ifndef EOP_GBA_PRODUCER_NO_INTERNAL_ERROR
#include "eop_error.h"
#endif
#include <stdlib.h>
#include <string.h>

struct EopGbaProducer {
  uint8_t* buf;
  size_t cap;
  unsigned span_count;
  unsigned next_line;
  int failed;
  int have_versions;
  EopGbaVersions open_versions;
  uint8_t open_io_raw[EOP_AGB_IO_BYTES];
  unsigned ref_line[2][2];       /* [bg 0..1][axis 0=X,1=Y]: line where BGxX/Y was last latched */
  uint8_t affine_touched[2][2];  /* explicit mid-frame write notification for the upcoming line */
  char error[192];
};

static void mirror_error(const char* msg) {
#ifndef EOP_GBA_PRODUCER_NO_INTERNAL_ERROR
  (void)eop_internal_error(msg);
#else
  (void)msg;
#endif
}

static void set_error(EopGbaProducer* p, const char* msg) {
  mirror_error(msg);
  if (!p) return;
  size_t n = strlen(msg);
  if (n >= sizeof p->error) n = sizeof p->error - 1u;
  memcpy(p->error, msg, n);
  p->error[n] = '\0';
  p->failed = 1;
}

static int32_t read_s28_le(const uint8_t* b) {
  uint32_t v = (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
  v &= 0x0FFFFFFFu;
  return (v & 0x08000000u) ? (int32_t)(v | 0xF0000000u) : (int32_t)v;
}

static void write_u28_le(uint8_t* b, int32_t v) {
  uint32_t u = (uint32_t)v & 0x0FFFFFFFu;
  b[0] = (uint8_t)(u & 0xFFu);
  b[1] = (uint8_t)((u >> 8) & 0xFFu);
  b[2] = (uint8_t)((u >> 16) & 0xFFu);
  b[3] = (uint8_t)((u >> 24) & 0xFFu);
}

static int16_t read_s16_le(const uint8_t* b) {
  uint16_t u = (uint16_t)((uint16_t)b[0] | ((uint16_t)b[1] << 8));
  return (int16_t)u;
}

/* Normalize display IO for NAGB: zero DISPSTAT/VCOUNT (0x04..0x07) and back-project BG2/BG3 affine references
 * to screen line 0 using the scanline at which each reference register was last latched. */
static void normalize_io(const EopGbaProducer* p, const uint8_t live[EOP_AGB_IO_BYTES],
                         uint8_t dst[EOP_AGB_IO_BYTES]) {
  memcpy(dst, live, EOP_AGB_IO_BYTES);
  memset(dst + 4, 0, 4);
  for (unsigned bg = 0; bg < 2u; ++bg) {
    uint8_t* r = dst + 0x20u + bg * 0x10u;
    const int32_t pb = (int32_t)read_s16_le(r + 2);
    const int32_t pd = (int32_t)read_s16_le(r + 6);
    const int32_t ref_x = read_s28_le(r + 8) - pb * (int32_t)p->ref_line[bg][0];
    const int32_t ref_y = read_s28_le(r + 12) - pd * (int32_t)p->ref_line[bg][1];
    write_u28_le(r + 8, ref_x);
    write_u28_le(r + 12, ref_y);
  }
}

static int io_changed_ignoring_status(const uint8_t a[EOP_AGB_IO_BYTES], const uint8_t b[EOP_AGB_IO_BYTES]) {
  if (memcmp(a, b, 4) != 0) return 1;
  return memcmp(a + 8, b + 8, EOP_AGB_IO_BYTES - 8u) != 0;
}

static int ensure_spans_capacity(EopGbaProducer* p, unsigned needed_spans) {
  const size_t need = sizeof(EopAgbHeader) + (size_t)needed_spans * sizeof(EopAgbSpan);
  if (need <= p->cap) return 1;
  unsigned new_spans = p->cap > sizeof(EopAgbHeader)
                           ? (unsigned)((p->cap - sizeof(EopAgbHeader)) / sizeof(EopAgbSpan)) * 2u
                           : 4u;
  if (new_spans < needed_spans) new_spans = needed_spans;
  if (new_spans > EOP_AGB_LINES) new_spans = EOP_AGB_LINES;
  const size_t new_cap = sizeof(EopAgbHeader) + (size_t)new_spans * sizeof(EopAgbSpan);
  uint8_t* grown = (uint8_t*)realloc(p->buf, new_cap);
  if (!grown) {
    set_error(p, "eop_gba_producer: out of memory growing NAGB span buffer.");
    return 0;
  }
  p->buf = grown;
  p->cap = new_cap;
  return 1;
}

static EopAgbSpan* span_at(EopGbaProducer* p, unsigned index) {
  return (EopAgbSpan*)(void*)(p->buf + sizeof(EopAgbHeader) + (size_t)index * sizeof(EopAgbSpan));
}

EopGbaProducer* eop_gba_producer_open(void) {
  EopGbaProducer* p = (EopGbaProducer*)calloc(1, sizeof *p);
  if (!p) {
    mirror_error("eop_gba_producer: out of memory allocating producer.");
    return NULL;
  }
  if (!ensure_spans_capacity(p, 4u)) {
    free(p);
    return NULL;
  }
  mirror_error(NULL);
  return p;
}

void eop_gba_producer_close(EopGbaProducer* p) {
  if (!p) return;
  free(p->buf);
  free(p);
}

void eop_gba_producer_begin(EopGbaProducer* p) {
  if (!p) return;
  p->span_count = 0;
  p->next_line = 0;
  p->failed = 0;
  p->have_versions = 0;
  memset(&p->open_versions, 0, sizeof p->open_versions);
  memset(p->open_io_raw, 0, sizeof p->open_io_raw);
  memset(p->ref_line, 0, sizeof p->ref_line);
  memset(p->affine_touched, 0, sizeof p->affine_touched);
  p->error[0] = '\0';
  mirror_error(NULL);
}

void eop_gba_producer_touch_affine(EopGbaProducer* p, unsigned bg, unsigned axis) {
  if (!p || bg >= 2u || axis >= 2u) return;
  p->affine_touched[bg][axis] = 1u;
}

int eop_gba_producer_line_versioned(EopGbaProducer* p, unsigned line,
                                    const EopGbaVersions* versions,
                                    const uint8_t vram[EOP_AGB_VRAM_BYTES],
                                    const uint8_t palette[EOP_AGB_PALETTE_BYTES],
                                    const uint8_t oam[EOP_AGB_OAM_BYTES],
                                    const uint8_t io[EOP_AGB_IO_BYTES],
                                    uint64_t machine_tick) {
  if (!p) {
    mirror_error("eop_gba_producer: null producer handle.");
    return 0;
  }
  if (p->failed) {
    mirror_error(p->error);
    return 0;
  }
  if (!vram || !palette || !oam || !io) {
    set_error(p, "eop_gba_producer: null memory or IO pointer.");
    return 0;
  }
  if (line >= EOP_AGB_LINES) {
    set_error(p, "eop_gba_producer: scanline index out of range (expected 0..159).");
    return 0;
  }
  if (line != p->next_line) {
    set_error(p, "eop_gba_producer: scanlines must be fed sequentially from 0 to 159.");
    return 0;
  }

  if (line == 0u) {
    for (unsigned bg = 0; bg < 2u; ++bg) {
      p->ref_line[bg][0] = 0u;
      p->ref_line[bg][1] = 0u;
      p->affine_touched[bg][0] = 0u;
      p->affine_touched[bg][1] = 0u;
    }
    if (!ensure_spans_capacity(p, 1u)) return 0;
    EopAgbSpan* s = span_at(p, 0u);
    s->first_line = 0u;
    s->line_count = 1u;
    s->reserved = 0u;
    s->machine_tick = machine_tick;
    memcpy(s->vram, vram, EOP_AGB_VRAM_BYTES);
    memcpy(s->palette, palette, EOP_AGB_PALETTE_BYTES);
    memcpy(s->oam, oam, EOP_AGB_OAM_BYTES);
    memcpy(p->open_io_raw, io, EOP_AGB_IO_BYTES);
    normalize_io(p, io, s->io);
    if (versions) {
      p->open_versions = *versions;
      p->have_versions = 1;
    } else {
      p->have_versions = 0;
    }
    p->span_count = 1u;
    p->next_line = 1u;
    return 1;
  }

  /* Detect whether any affine reference register (BG2X/Y, BG3X/Y) was rewritten on this scanline. */
  int affine_reloaded = 0;
  for (unsigned bg = 0; bg < 2u; ++bg) {
    for (unsigned axis = 0; axis < 2u; ++axis) {
      const unsigned off = 0x20u + bg * 0x10u + 8u + axis * 4u;
      if (p->affine_touched[bg][axis] || memcmp(p->open_io_raw + off, io + off, 4u) != 0) {
        p->ref_line[bg][axis] = line;
        p->affine_touched[bg][axis] = 0u;
        affine_reloaded = 1;
      }
    }
  }

  EopAgbSpan* cur = span_at(p, p->span_count - 1u);
  int mem_changed = 0;
  if (versions && p->have_versions) {
    mem_changed = memcmp(versions, &p->open_versions, sizeof *versions) != 0;
  } else {
    mem_changed = (memcmp(cur->vram, vram, EOP_AGB_VRAM_BYTES) != 0) ||
                  (memcmp(cur->palette, palette, EOP_AGB_PALETTE_BYTES) != 0) ||
                  (memcmp(cur->oam, oam, EOP_AGB_OAM_BYTES) != 0);
  }
  const int io_changed = affine_reloaded || io_changed_ignoring_status(p->open_io_raw, io);

  if (!mem_changed && !io_changed) {
    cur->line_count = (uint16_t)(cur->line_count + 1u);
    p->next_line = line + 1u;
    return 1;
  }

  if (!ensure_spans_capacity(p, p->span_count + 1u)) return 0;
  EopAgbSpan* next = span_at(p, p->span_count);
  next->first_line = (uint16_t)line;
  next->line_count = 1u;
  next->reserved = 0u;
  next->machine_tick = machine_tick;
  memcpy(next->vram, vram, EOP_AGB_VRAM_BYTES);
  memcpy(next->palette, palette, EOP_AGB_PALETTE_BYTES);
  memcpy(next->oam, oam, EOP_AGB_OAM_BYTES);
  memcpy(p->open_io_raw, io, EOP_AGB_IO_BYTES);
  normalize_io(p, io, next->io);
  if (versions) {
    p->open_versions = *versions;
    p->have_versions = 1;
  } else {
    p->have_versions = 0;
  }
  p->span_count += 1u;
  p->next_line = line + 1u;
  return 1;
}

int eop_gba_producer_line(EopGbaProducer* p, unsigned line,
                          const uint8_t vram[EOP_AGB_VRAM_BYTES],
                          const uint8_t palette[EOP_AGB_PALETTE_BYTES],
                          const uint8_t oam[EOP_AGB_OAM_BYTES],
                          const uint8_t io[EOP_AGB_IO_BYTES],
                          uint64_t machine_tick) {
  return eop_gba_producer_line_versioned(p, line, NULL, vram, palette, oam, io, machine_tick);
}

const void* eop_gba_producer_finish(EopGbaProducer* p, size_t* out_bytes, unsigned* out_spans) {
  if (!p) {
    mirror_error("eop_gba_producer: null producer handle.");
    return NULL;
  }
  if (p->failed) {
    mirror_error(p->error);
    return NULL;
  }
  if (p->next_line != EOP_AGB_LINES || p->span_count < 1u || p->span_count > EOP_AGB_LINES) {
    set_error(p, "eop_gba_producer: frame is incomplete (all 160 scanlines 0..159 are required).");
    return NULL;
  }
  EopAgbHeader head;
  memcpy(head.magic, EOP_AGB_MAGIC, 8u);
  head.version = EOP_AGB_VERSION;
  head.span_count = p->span_count;
  memcpy(p->buf, &head, sizeof head);
  if (out_bytes) *out_bytes = sizeof(EopAgbHeader) + (size_t)p->span_count * sizeof(EopAgbSpan);
  if (out_spans) *out_spans = p->span_count;
  return p->buf;
}

const char* eop_gba_producer_last_error(const EopGbaProducer* p) {
  if (!p) return "eop_gba_producer: null producer handle.";
  return p->error;
}
