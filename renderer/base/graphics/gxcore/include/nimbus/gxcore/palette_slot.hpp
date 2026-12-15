// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// Matrix-palette slot as a vertex attribute. The palette shaders (ShaderKey::litchan[0].matrix_palette != 0) take their
// slot from a per-instance attribute (format Uint32, stride 4, step mode instance, bound from a static buffer holding
// 0, 1, 2, ...) addressed by each sub-draw's firstInstance, instead of @builtin(instance_index). Same value on every
// API: instance_index = firstInstance for a single-instance draw.
// Why: Dawn's OpenGL / GLES backend has no base instance and emulates instance_index with a per-draw uniform upload
// (tint_immediates), which Intel iris mishandles (2026-10-27, every backend-v2 renderer: shattered skinned characters,
// trees and flowers drawn with the wrong slot on GL, correct on Vulkan). The attribute goes through the pointer-offset
// path every plain draw's baseVertex already uses correctly there.
// The attribute takes the first of locations 15..12 the key's vertex inputs leave free (the same conditions under
// which draw_shader_wgsl_body declares them and build_draw_pipeline binds them); kPaletteSlotNone (every location in
// use: an emboss draw with binormal, tangent, texture matrix rows and a lit normal) keeps instance_index.
#pragma once

#include "nimbus/gxcore/shader.hpp"

#include <cstdint>

namespace nimbus::gxcore {

inline constexpr std::uint32_t kPaletteSlotNone = 0xffffffffu;

inline std::uint32_t palette_slot_location(const ShaderKey& key) {
  if (key.litchan[0].matrix_palette == 0u) return kPaletteSlotNone;
  bool emboss = false;
  const std::uint32_t gens = key.num_tex_gens < kMaxTexGens ? key.num_tex_gens : kMaxTexGens;
  for (std::uint32_t i = 0; i < gens; ++i)
    emboss = emboss || key.tex_gens[i].texgentype == static_cast<std::uint8_t>(TexGenType::EmbossMap);
  if (!(emboss && key.has_vertex_tangent != 0u)) return 15u;
  if (!(emboss && key.has_vertex_binormal != 0u)) return 14u;
  if (key.has_tex_mtx_idx == 0u) return 13u;
  if (!(key.has_vertex_normal != 0u && (key.lit_valid != 0u || emboss))) return 12u;
  return kPaletteSlotNone;
}

}  // namespace nimbus::gxcore
