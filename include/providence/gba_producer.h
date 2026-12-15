/* SPDX-License-Identifier: GPL-3.0-only */
/* Eye of Providence: generic GBA scanline-to-NAGB v1 frame producer.
 *
 * A host or emulator driving GBA video hardware calls eop_gba_producer_begin(), feeds scanlines 0..159 in order via
 * eop_gba_producer_line() (or eop_gba_producer_line_versioned() when it tracks 4 KiB VRAM page versions), and seals a
 * complete NAGBFRM1 packet via eop_gba_producer_finish() for eop_submit() on an eop_open("gba", scale) context.
 *
 * Per-context state only (no global or static mutable state, no external initialization). Masks DISPSTAT/VCOUNT
 * (0x04..0x07) so still frames coalesce to one span, splits spans whenever VRAM, palette, OAM, or display IO changes,
 * and back-projects mid-frame BG2/BG3 affine reference writes (0x28..0x2F, 0x38..0x3F) to screen line 0 as hardware
 * stepping requires.
 *
 * Compatible with C99/C11 and C++11/C++17. */
#ifndef PROVIDENCE_GBA_PRODUCER_H
#define PROVIDENCE_GBA_PRODUCER_H

#include <providence/agb_frame.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EOP_GBA_VRAM_PAGES 24u /* 96 KiB VRAM divided into 24 x 4 KiB pages */

/* Optional monotonic dirty counters for eop_gba_producer_line_versioned():
 * increment vram[addr >> 12], palette, or oam on guest writes to skip full memory compares across unchanged lines. */
typedef struct EopGbaVersions {
  uint64_t vram[EOP_GBA_VRAM_PAGES];
  uint64_t palette;
  uint64_t oam;
} EopGbaVersions;

typedef struct EopGbaProducer EopGbaProducer;

/* Open and close a reusable per-context GBA frame producer. Returns NULL on allocation failure. */
EopGbaProducer* eop_gba_producer_open(void);
void eop_gba_producer_close(EopGbaProducer* p);

/* Reset for a new 160-line frame (lines 0..159) and reset affine reference origins to line 0. */
void eop_gba_producer_begin(EopGbaProducer* p);

/* Optional: notify the producer that the guest explicitly wrote BG2/BG3 affine reference register
 * (bg: 0 = BG2, 1 = BG3; axis: 0 = X, 1 = Y) before the next scanline, even if the written value equals the prior one. */
void eop_gba_producer_touch_affine(EopGbaProducer* p, unsigned bg, unsigned axis);

/* Feed one scanline (0..159, strictly sequential from 0) by comparing raw VRAM/palette/OAM/IO against the open span.
 * Returns 1 on success, 0 on invalid arguments or sequence (see eop_gba_producer_last_error). */
int eop_gba_producer_line(EopGbaProducer* p, unsigned line,
                          const uint8_t vram[EOP_AGB_VRAM_BYTES],
                          const uint8_t palette[EOP_AGB_PALETTE_BYTES],
                          const uint8_t oam[EOP_AGB_OAM_BYTES],
                          const uint8_t io[EOP_AGB_IO_BYTES],
                          uint64_t machine_tick);

/* Feed one scanline using caller-maintained dirty version counters (skips 98 KiB memcmp when counters match).
 * Passing versions == NULL falls back to raw memory comparison. */
int eop_gba_producer_line_versioned(EopGbaProducer* p, unsigned line,
                                    const EopGbaVersions* versions,
                                    const uint8_t vram[EOP_AGB_VRAM_BYTES],
                                    const uint8_t palette[EOP_AGB_PALETTE_BYTES],
                                    const uint8_t oam[EOP_AGB_OAM_BYTES],
                                    const uint8_t io[EOP_AGB_IO_BYTES],
                                    uint64_t machine_tick);

/* Seal the completed 160-line frame as a valid NAGBFRM1 packet owned by `p` (valid until next begin/close).
 * Returns NULL if fewer than 160 lines were fed or on error. */
const void* eop_gba_producer_finish(EopGbaProducer* p, size_t* out_bytes, unsigned* out_spans);

/* Per-context error message from the last failed call on `p` (empty string if none; never NULL). */
const char* eop_gba_producer_last_error(const EopGbaProducer* p);

#ifdef __cplusplus
}
#endif

#endif /* PROVIDENCE_GBA_PRODUCER_H */
