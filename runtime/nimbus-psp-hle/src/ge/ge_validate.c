// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#include <string.h>
#include "portable_frame.h"

static const uint32_t kSize[12] = {0, sizeof(NimbusGeState), sizeof(NimbusGeTarget), sizeof(NimbusGeTexture), sizeof(NimbusGeDraw), sizeof(NimbusGeClear),
  sizeof(NimbusGeTransfer), sizeof(NimbusGeEvent), sizeof(NimbusGeEvent), sizeof(NimbusGeEvent), sizeof(NimbusGeDisplay), sizeof(NimbusGeUnsupported)};

static int blob_ok(const NimbusGeFrameHeader* h, uint32_t off, uint32_t n) {
  if (!n) return 1;
  return off >= h->blob_offset && (uint64_t)off + n <= (uint64_t)h->blob_offset + h->blob_bytes;
}
size_t nimbus_ge_frame_validate(const void* frame, size_t bytes) {
  if (!frame || bytes < sizeof(NimbusGeFrameHeader)) return 1;
  NimbusGeFrameHeader h; memcpy(&h, frame, sizeof h);
  if (h.magic != NIMBUS_GE_FRAME_MAGIC) return 1;
  if (h.version != NIMBUS_GE_STREAM_VERSION || h.header_bytes != sizeof h) return 5;
  if (h.total_bytes != bytes) return 9;
  if ((uint64_t)h.header_bytes + h.record_bytes > h.blob_offset || (h.blob_offset & 15u) || (uint64_t)h.blob_offset + h.blob_bytes > h.total_bytes) return 13;
  const uint8_t* rp = (const uint8_t*)frame + h.header_bytes; size_t pos = 0; uint32_t n = 0, uns = 0;
  while (pos < h.record_bytes) {
    if (pos + sizeof(NimbusGeRecord) > h.record_bytes) return h.header_bytes + pos + 1;
    NimbusGeRecord r; memcpy(&r, rp + pos, sizeof r);
    size_t at = h.header_bytes + pos;
    if (r.kind < 1 || r.kind > 11 || r.bytes != kSize[r.kind]) return at + 1;
    size_t adv = sizeof r + ((r.bytes + 7u) & ~7u);
    if (pos + adv > h.record_bytes) return at + 1;
    const uint8_t* pl = rp + pos + sizeof r;
    if (r.kind == NGE_TEXTURE) { NimbusGeTexture t; memcpy(&t, pl, sizeof t);
      if (t.psm > 10 || t.levels < 1 || t.levels > 8) return at + 1;
      for (int k = 0; k < 8; k++) if (!blob_ok(&h, t.level_blob_off[k], t.level_blob_bytes[k])) return at + 1;
      if (!blob_ok(&h, t.clut_blob_off, t.clut_blob_bytes)) return at + 1; }
    else if (r.kind == NGE_DRAW) { NimbusGeDraw dr; memcpy(&dr, pl, sizeof dr);
      if (!blob_ok(&h, dr.vtx_blob_off, dr.vtx_bytes) || !blob_ok(&h, dr.idx_blob_off, dr.idx_bytes) || dr.kind > 2) return at + 1; }
    else if (r.kind == NGE_UNSUPPORTED) uns++;
    n++; pos += adv;
  }
  if (pos != h.record_bytes || n != h.record_count) return h.header_bytes + pos + 1;
  if (uns > h.unsupported) return 49;
  return 0;
}
