// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// gscore CPU core (no GPU types): the GS register model, the render-side 4 MB local-memory mirror (fed only by NGSF records),
// the CLUT buffer (CLD/CSA/CBP0/CBP1 as hardware), the NGSF frame walker and the software rasterizer (oracle + interim path).
// Everything here runs on the renderer's GX thread from an immutable packet; nothing feeds back into guest state.
#include <array>
#include <cstdlib>
#include <cstdint>
#include <string>
#include <string>
#include <unordered_map>
#include <vector>
#include "gscore/gs_psm.hpp"
#include "gscore/raster_frame.h"

namespace nimbus::gscore {

// ---- register field helpers (GS User's Manual bit layouts; ps2tek) ----
struct Frame { uint32_t fbp, fbw, psm, fbmsk; };
inline Frame frame_reg(uint64_t r) { return {uint32_t(r & 0x1FF), uint32_t((r >> 16) & 0x3F), uint32_t((r >> 24) & 0x3F), uint32_t(r >> 32)}; }
struct Zbuf { uint32_t zbp, psm, zmsk; };
inline Zbuf zbuf_reg(uint64_t r) { return {uint32_t(r & 0x1FF), uint32_t(((r >> 24) & 0xF) | 0x30), uint32_t((r >> 32) & 1)}; }
struct Test { uint32_t ate, atst, aref, afail, date, datm, zte, ztst; };
inline Test test_reg(uint64_t r) {
  return {uint32_t(r & 1), uint32_t((r >> 1) & 7), uint32_t((r >> 4) & 0xFF), uint32_t((r >> 12) & 3), uint32_t((r >> 14) & 1), uint32_t((r >> 15) & 1),
          uint32_t((r >> 16) & 1), uint32_t((r >> 17) & 3)};
}
struct Alpha { uint32_t a, b, c, d, fix; };
inline Alpha alpha_reg(uint64_t r) { return {uint32_t(r & 3), uint32_t((r >> 2) & 3), uint32_t((r >> 4) & 3), uint32_t((r >> 6) & 3), uint32_t((r >> 32) & 0xFF)}; }
struct Tex1 { uint32_t lcm, mxl, mmag, mmin, mtba, l, k; };
inline Tex1 tex1_reg(uint64_t r) {
  return {uint32_t(r & 1), uint32_t((r >> 2) & 7), uint32_t((r >> 5) & 1), uint32_t((r >> 6) & 7), uint32_t((r >> 9) & 1), uint32_t((r >> 19) & 3), uint32_t((r >> 32) & 0xFFF)};
}
struct Clamp { uint32_t wms, wmt, minu, maxu, minv, maxv; };
inline Clamp clamp_reg(uint64_t r) {
  return {uint32_t(r & 3), uint32_t((r >> 2) & 3), uint32_t((r >> 4) & 0x3FF), uint32_t((r >> 14) & 0x3FF), uint32_t((r >> 24) & 0x3FF), uint32_t((r >> 34) & 0x3FF)};
}
struct Scissor { int32_t x0, x1, y0, y1; };
inline Scissor scissor_reg(uint64_t r) { return {int32_t(r & 0x7FF), int32_t((r >> 16) & 0x7FF), int32_t((r >> 32) & 0x7FF), int32_t((r >> 48) & 0x7FF)}; }
struct Texa { uint32_t ta0, aem, ta1; };
inline Texa texa_of(const NimbusGsState& s) { return {s.texa_lo & 0xFF, (s.texa_lo >> 15) & 1, s.texa_hi & 0xFF}; }
struct DispFb { uint32_t fbp, fbw, psm, dbx, dby; };
inline DispFb dispfb_reg(uint64_t r) { return {uint32_t(r & 0x1FF), uint32_t((r >> 9) & 0x3F), uint32_t((r >> 15) & 0x1F), uint32_t((r >> 32) & 0x7FF), uint32_t((r >> 43) & 0x7FF)}; }
struct Display { uint32_t dx, dy, magh, magv, dw, dh; };
inline Display display_reg(uint64_t r) {
  return {uint32_t(r & 0xFFF), uint32_t((r >> 12) & 0x7FF), uint32_t((r >> 23) & 0xF), uint32_t((r >> 27) & 3), uint32_t((r >> 32) & 0xFFF), uint32_t((r >> 44) & 0x7FF)};
}

// ---- counters: every unimplemented / approximated GS feature is counted and logged once (loud traps) ----
struct GsStats {
  uint64_t frames = 0, repeats = 0, blanks = 0, invalid_frames = 0, records = 0, unsupported_records = 0;
  uint64_t draws = 0, draws_skipped = 0, prims = 0, pixels = 0;
  uint64_t transfers = 0, transfer_bytes = 0, transfers_local = 0, transfers_to_host = 0, vram_images = 0;
  uint64_t uploads_identical = 0, bytes_identical = 0, uploads_skipped = 0;   // GS run 5 (doc 8 item 1): complete uploads equal to the previous one over untouched pages
  uint64_t clut_loads = 0, textures = 0;
  // approximations / unimplemented (each must be 0 for a "skipped 0" proof unless documented)
  uint64_t csm2 = 0, mipmap_ignored = 0, dither_ignored = 0, aa1_ignored = 0, z32_precision = 0, bad_psm = 0, pmode_both = 0, transfer_psm_mismatch = 0;
  uint64_t lines = 0, points = 0;
  uint64_t uploads_hashed = 0, keys_made = 0, keys_no_upload = 0, keys_stale = 0, keys_unsupported_psm = 0;   // KEYS-V2 (HD replacement)
  double cpu_ms_last = 0, ms_transfers = 0, ms_clut = 0, ms_draw_cb = 0;   // CPU time: transfers applied to the mirror, CLUT loads, executor draws
  uint64_t skipped_total() const { return draws_skipped + unsupported_records + bad_psm + csm2; }
};

// The CLUT buffer (1 KB = 512 halfwords): CT32 entry i at hw[i] (low) / hw[i + 256] (high), CT16 entry i at hw[i].
struct ClutBuffer {
  std::array<uint16_t, 512> hw{};
  uint32_t cbp0 = 0, cbp1 = 0;
};

// KEYS-V2 ("KEY SPEC FOR THE GS LANE"): the payload hash is taken at upload time over the exact IMAGE bytes
// (first ceil(RRW*RRH*bits/8) bytes, raster order) and remembered against the destination; a draw's TEX0.TBP0/PSM maps back to it.
struct UploadRecord {
  uint32_t dbp = 0, dbw = 0, dpsm = 0, x = 0, y = 0, rrw = 0, rrh = 0;
  uint64_t hash = 0;            // xxh64 seed 0 of the payload
  uint32_t page_lo = 0, page_hi = 0; uint64_t fingerprint = 0;   // page versions right after the upload (stale if anything else wrote)
};

// One resolved draw (pointers valid during the walker callback only).
struct DrawCtx {
  const NimbusGsDraw* draw = nullptr;
  const NimbusGsState* state = nullptr;
  const NimbusGsTarget* target = nullptr;
  const NimbusGsTexture* texture = nullptr;   // nullptr when TME = 0
  const NimbusGsStateExt* ext = nullptr;
  const NimbusGsVertex* verts = nullptr;
  uint32_t ctx = 0;   // 0 = context 1
  bool tme() const { return (draw->flags >> 1) & 1; }
  bool iip() const { return draw->flags & 1; }
  bool fge() const { return (draw->flags >> 2) & 1; }
  bool abe() const { return (draw->flags >> 3) & 1; }
  bool aa1() const { return (draw->flags >> 4) & 1; }
  bool fst() const { return (draw->flags >> 5) & 1; }
};

// Conservative byte range [lo, hi) of the pages a rectangle of a buffer touches (page-granular; may wrap: hi can exceed 4 MB).
void gs_rect_range(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t* lo, uint32_t* hi);

// The presented rectangle, resolved from NGS_DISPLAY2 / NGS_DISPLAY / state DISPFB, else the last drawn target.
struct DisplayRect { uint32_t bp = 0, bw = 10, psm = PSMCT32, x = 0, y = 0, w = 640, h = 448; bool valid = false; };


// Checks an NGSF frame before the renderer walks it. false = refused; why (optional) names the reason.
bool gs_validate(const NimbusGsFrameHeader* f, size_t bytes, std::string* why = nullptr);
// The header's own checks of gs_validate (magic, version, sizes, where the records and the blob lie), without the walk over every record.
bool gs_validate_bounds(const NimbusGsFrameHeader* f, size_t bytes);

// xxh64-free 64-bit FNV-1a used only for debug digests of local memory / pictures (the HD key uses xxh64 in the HW path).
uint64_t gs_fnv64(const void* p, size_t n);

}  // namespace nimbus::gscore
