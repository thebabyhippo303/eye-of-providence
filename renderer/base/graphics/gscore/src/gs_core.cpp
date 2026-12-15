// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// gscore: NGSF frame validation. The console side owns console memory (ps2_gs.c); the renderer holds GPU objects only.
#include "gscore/gs_core.hpp"
#include "gscore/gs_upload_map.h"
#include <cstring>

namespace nimbus::gscore {

uint64_t gs_fnv64(const void* p, size_t n) {
  const uint8_t* b = static_cast<const uint8_t*>(p); uint64_t h = 0xCBF29CE484222325ull;
  for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 0x100000001B3ull; }
  return h;
}

static size_t record_min_bytes(uint16_t kind) {
  switch (kind) {
    case NGS_STATE: return sizeof(NimbusGsState);
    case NGS_TARGET: return sizeof(NimbusGsTarget);
    case NGS_TEXTURE: return sizeof(NimbusGsTexture);
    case NGS_DRAW: return sizeof(NimbusGsDraw);
    case NGS_TRANSFER: return sizeof(NimbusGsTransfer);
    case NGS_DISPLAY: return sizeof(NimbusGsDisplay);
    case NGS_VRAM_IMAGE: return sizeof(NimbusGsVramImage);
    case NGS_DISPLAY2: return sizeof(NimbusGsDisplay2);
    case NGS_STATE_EXT: return sizeof(NimbusGsStateExt);
    case NGS_UPLOAD: return sizeof(NimbusGsUpload);
    case NGS_UPLOAD_FREE: return sizeof(NimbusGsUploadFree);
    case NGS_TEXSRC: return sizeof(NimbusGsTexSrc);
    case NGS_RT_WRITE: return sizeof(NimbusGsRtWrite);
    case NGS_RB_MARK: return sizeof(NimbusGsRbMark);
    case NGS_TEX_BASE: return sizeof(NimbusGsTexBase);
    default: return 0;
  }
}

bool gs_validate_bounds(const NimbusGsFrameHeader* f, size_t bytes) {
  if (!f || bytes < sizeof(NimbusGsFrameHeader) || f->magic != NIMBUS_GS_FRAME_MAGIC || f->version != NIMBUS_GS_STREAM_VERSION_3) return false;
  if (f->header_bytes != 0 && f->header_bytes != sizeof(NimbusGsFrameHeader)) return false;
  if (f->total_bytes > bytes || f->total_bytes < sizeof(NimbusGsFrameHeader)) return false;
  if (uint64_t(ngs_record_offset(f)) + f->record_bytes > f->total_bytes) return false;
  if (f->blob_bytes && (uint64_t(f->blob_offset) + f->blob_bytes > f->total_bytes || (f->blob_offset != 64u && f->blob_offset < sizeof(NimbusGsFrameHeader) + f->record_bytes))) return false;
  return true;
}
bool gs_validate(const NimbusGsFrameHeader* f, size_t bytes, std::string* why) {
  auto fail = [&](const char* w) { if (why) *why = w; return false; };
  if (!f || bytes < sizeof(NimbusGsFrameHeader)) return fail("short");
  if (f->magic != NIMBUS_GS_FRAME_MAGIC) return fail("magic");
  if (f->version != NIMBUS_GS_STREAM_VERSION_3) return fail("version");   /* v3: assembled GPU vertices; older frames are refused */
  if (f->header_bytes != 0 && f->header_bytes != sizeof(NimbusGsFrameHeader)) return fail("header_bytes");
  if (f->total_bytes > bytes || f->total_bytes < sizeof(NimbusGsFrameHeader)) return fail("total_bytes");
  const uint32_t rec_off = ngs_record_offset(f);
  if (uint64_t(rec_off) + f->record_bytes > f->total_bytes) return fail("record_bytes");
  if (f->blob_bytes && (uint64_t(f->blob_offset) + f->blob_bytes > f->total_bytes || (f->blob_offset != 64u && f->blob_offset < sizeof(NimbusGsFrameHeader) + f->record_bytes))) return fail("blob");
  const uint8_t* base = reinterpret_cast<const uint8_t*>(f);
  uint32_t off = rec_off; const uint32_t end = off + f->record_bytes;
  for (uint32_t r = 0; r < f->record_count; r++) {
    if (off + sizeof(NimbusGsRecord) > end) return fail("record overrun");
    NimbusGsRecord rec; std::memcpy(&rec, base + off, sizeof rec);
    if (rec.bytes < sizeof(NimbusGsRecord) || rec.bytes > end - off) return fail("record size");
    const size_t need = record_min_bytes(rec.kind);
    if (need && rec.bytes - sizeof(NimbusGsRecord) < need) return fail("payload size");
    if (rec.kind == NGS_UPLOAD) {
      NimbusGsUpload u;
      std::memcpy(&u, base + off + sizeof rec, sizeof u);
      const uint32_t bits = gsu_bits(u.dpsm);
      const uint64_t needed = (uint64_t(u.w) * u.h * bits + 7u) / 8u;
      if (!bits || !needed || u.data_bytes < needed || uint64_t(u.data_blob_off) + u.data_bytes > f->blob_bytes)
        return fail("GS upload payload does not cover its pixels");
    }
    if (rec.kind == NGS_TEXSRC) {
      NimbusGsTexSrc source;
      std::memcpy(&source, base + off + sizeof rec, sizeof source);
      if (source.n_up > 8u) return fail("GS texture source count exceeds its ID array");
    }
    if (rec.kind == NGS_DRAW) {
      NimbusGsDraw d; std::memcpy(&d, base + off + sizeof rec, sizeof d);
      if (uint64_t(d.vertex_count) * sizeof(NimbusGsVertex) > d.vtx_bytes || uint64_t(d.vtx_blob_off) + d.vtx_bytes > f->blob_bytes) return fail("draw vertices");
    }
    // The standalone consumer supports standard vertex packets. Never report
    // success for optional mesh or wall-extension records it cannot draw.
    if (rec.kind == NGS_VU_DRAW || rec.kind == 20) return fail("unsupported optional graphics extension");
    off += rec.bytes;
  }
  return true;
}

}  // namespace nimbus::gscore
