// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Vertex walk layout (the payload elements of one VCD/VAT combination) and the per-caller state the decoders keep
// between calls. State is passed explicitly - owned by the object or thread that decodes - never thread_local:
// TLS in a shared object costs a __tls_get_addr call per access, and explicit ownership shows which thread uses what.
#include <cstdint>
#include <memory>
#include <vector>

namespace nimbus::gxcore {

// One element of a vertex as it sits in the draw payload, in the order the CP vertex descriptor (VCD) lists the
// attributes. Derived once per VCD/VAT combination; the decoders then walk the entries of each vertex in order.
struct WalkEntry {
  enum Kind : std::uint8_t {
    kPosMtxIdx,
    kTexMtxIdx,
    kPos,
    kNormal,
    kColor,
    kTex,
  };
  Kind kind = kPos;
  std::uint8_t attr = 0;           // CP attribute (0 pos, 1 nrm, 2-3 color, 4-11 tex): DrawGeometry::arrays index
  std::uint8_t vcd_type = 0;       // VCD input type: 1 direct, 2 index8, 3 index16 (matrix index bytes are direct)
  std::uint8_t format = 0;         // VAT component format (u8, s8, u16, s16, f32), or the color format for colors
  std::uint8_t count = 0;          // components per element
  std::uint8_t frac = 0;           // fixed-point fraction bits (VAT shift, or the fixed normal shift)
  std::uint8_t out_slot = 0;       // output slot: color channel, texcoord / texture-matrix slot, or N/B/T part
  std::uint32_t element_size = 0;  // bytes of one element (in the payload when direct, else in the array)
};

struct WalkLayout {
  // At most 1 position matrix index + 8 texture matrix indices + position + 3 N/B/T parts + 2 colors + 8 texcoords.
  WalkEntry entries[24]{};
  std::uint32_t entry_count = 0;
  std::uint32_t vertex_size = 0;       // payload bytes per vertex
  bool has_pos_mtx_idx = false;        // PNMTXIDX byte present
  bool has_tex_mtx_idx = false;        // any TEXMTXIDX byte present
  bool has_normal = false;             // normal present
  bool has_nbt = false;                // normal + binormal + tangent (VAT NBT flag)
  bool has_color[2]{};                 // color channel c present
  std::uint8_t uv_mask = 0;            // bit t: texcoord t present
  std::uint8_t tex_mtx_idx_mask = 0;   // bit t: TEXMTXIDX t present (slots below kMaxTexGens)

  // The used entries, in payload order: for (const WalkEntry& en : walk).
  const WalkEntry* begin() const { return entries; }
  const WalkEntry* end() const { return entries + entry_count; }
};

// Consecutive draws share one VCD/VAT: the walk is derived once per change.
struct WalkMemo {
  std::uint32_t key[5]{};
  bool valid = false;
  bool ok = false;
  WalkLayout walk;
};

// Scratch buffers for decoding deferred vertices; one per decoding thread.
struct DecodeScratch {
  std::vector<const std::uint8_t*> elems;  // element pointers per vertex (decode_compact_fast)
  std::vector<std::uint8_t> check;         // SAGAS_DECODE_VERIFY comparison output
  std::shared_ptr<void> gpu;               // append_gpu_decode's state for this thread (plan.cpp), made on first use
};

}  // namespace nimbus::gxcore
