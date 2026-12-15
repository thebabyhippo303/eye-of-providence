// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// Compact vertex layout and repacking for the WGSL vertex path.

#include "nimbus/gxcore/shader.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

// The layout computed here and the VertexIn that draw_shader_wgsl declares
// describe one and the same vertex record, once on the CPU side and once
// in WGSL. They have to agree attribute for attribute: if they drift
// apart the draw still renders, but with shifted inputs, and only the
// byte-identical golden gate holds. This file holds the compact vertex input
// layout, which draw_shader_wgsl and the substrate pipeline both derive from.

namespace nimbus::gxcore {

bool normal_texgen(const ShaderKey& key) {
  for (std::uint32_t i = 0; i < key.num_tex_gens && i < kMaxTexGens; ++i)
    if (key.tex_gens[i].texgentype == static_cast<std::uint8_t>(TexGenType::Regular) &&
        key.tex_gens[i].sourcerow == static_cast<std::uint8_t>(TexSourceRow::Normal)) return true;
  return false;
}

CompactVertexLayout compact_vertex_layout(const ShaderKey& key) {
  // Mirrors draw_shader_wgsl's VertexIn: normal for lit or emboss draws, binormal/
  // tangent for emboss, each only when the vertex format carries it.
  bool has_emboss = false;
  for (std::uint32_t i = 0; i < key.num_tex_gens && i < kMaxTexGens; ++i)
    if (static_cast<TexGenType>(key.tex_gens[i].texgentype) ==
        TexGenType::EmbossMap)
      has_emboss = true;
  CompactVertexLayout layout;
  std::int32_t offset = 16; // pos vec3f + posmtx u32
  if (key.has_color0 != 0) {
    layout.color0 = offset;
    offset += 4;
  }
  if (key.has_color1 != 0) {
    layout.color1 = offset;
    offset += 4;
  }
  for (std::uint32_t t = 0; t < kMaxTexGens; ++t) {
    if ((key.uv_mask & (1u << t)) != 0u) {
      layout.uv[t] = offset;
      offset += 8;
    }
  }
  if ((key.lit_valid != 0 || has_emboss || normal_texgen(key)) && key.has_vertex_normal != 0) {
    layout.normal = offset;
    offset += 12;
  }
  if (key.has_tex_mtx_idx != 0) {
    layout.texmtxidx = offset;
    offset += 8;
  }
  if (has_emboss && key.has_vertex_binormal != 0) {
    layout.binormal = offset;
    offset += 12;
  }
  if (has_emboss && key.has_vertex_tangent != 0) {
    layout.tangent = offset;
    offset += 12;
  }
  layout.stride = static_cast<std::uint32_t>(offset);
  return layout;
}

void pack_compact_vertex(const float* fixed, const CompactVertexLayout& layout,
                         std::uint8_t* out) {
  const auto* src = reinterpret_cast<const std::uint8_t*>(fixed);
  std::memcpy(out, src, 16);
  auto color = [&](std::int32_t dst, std::uint32_t src_offset) {
    if (dst < 0)
      return;
    const float* c = fixed + src_offset / 4u;
    for (int k = 0; k < 4; ++k)
      out[dst + k] = static_cast<std::uint8_t>(
          std::lround(std::clamp(c[k], 0.f, 1.f) * 255.f));
  };
  color(layout.color0, kVertexColor0Offset);
  color(layout.color1, kVertexColor1Offset);
  for (std::uint32_t t = 0; t < kMaxTexGens; ++t)
    if (layout.uv[t] >= 0)
      std::memcpy(out + layout.uv[t], src + kVertexUvOffset + 8u * t, 8);
  if (layout.normal >= 0)
    std::memcpy(out + layout.normal, src + kVertexNormalOffset, 12);
  if (layout.texmtxidx >= 0)
    std::memcpy(out + layout.texmtxidx, src + kVertexTexMtxIdxOffset, 8);
  if (layout.binormal >= 0)
    std::memcpy(out + layout.binormal, src + kVertexBinormalOffset, 12);
  if (layout.tangent >= 0)
    std::memcpy(out + layout.tangent, src + kVertexTangentOffset, 12);
}

void compact_plan_vertices(DrawPlan& plan) {
  if (!plan.ok || plan.compact_vertices ||
      plan.vertices.size() !=
          static_cast<std::size_t>(plan.vertex_count) * kVertexFloats)
    return;
  const CompactVertexLayout layout = compact_vertex_layout(plan.pipeline.shader);
  PlanVertices packed(static_cast<std::size_t>(plan.vertex_count) * (layout.stride / 4u), 0.f);
  auto* out = reinterpret_cast<std::uint8_t*>(packed.data());
  for (std::uint32_t v = 0; v < plan.vertex_count; ++v)
    pack_compact_vertex(plan.vertices.data() +
                            static_cast<std::size_t>(v) * kVertexFloats,
                        layout, out + static_cast<std::size_t>(v) * layout.stride);
  plan.vertices = std::move(packed);
  plan.compact_vertices = true;
  plan.vertex_stride = layout.stride;
}

}  // namespace nimbus::gxcore
