// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Gap counters of the GX core. Each one counts a place where a draw met a GX feature the core does not model
// (yet), or was planned from reset values because a register it needs was never written. Tools print the
// nonzero ones once a replay ends; a counter that grows names the unit to build next.
//
// Plain data with no dependencies, so diagnostics and tests can include it without the sink API (gxcore.hpp).
// Plan building and the sink increment the fields; nothing resets them implicitly. Field names and their order
// are read by reports and tests: keep them stable. Every field is an unsigned long long starting at 0.

namespace nimbus::gxcore {

struct GapCounters final {
  using Tally = unsigned long long;

  // Plans.
  Tally draws_planned{};           // plans built
  Tally draws_skipped{};           // plans that came back with ok == false
  Tally cull_all_draws{};          // the state culls everything (counted, not a gap)
  Tally missing_vcd{};             // a draw arrived before any VCD/VAT was written
  Tally vertex_decode_failures{};  // vertex bytes that could not be decoded

  // Vertex shading.
  Tally unsupported_texgen{};      // emboss / SRTG texgen kinds, or more texgens than supported
  Tally per_vertex_tex_mtx{};      // per-vertex TEXMTXIDX attributes present (stubbed)
  Tally unresolved_tex_matrix{};   // texture matrix rows referenced but never written
  Tally normals_ignored{};         // normals present on an unlit draw
  Tally lighting_ignored{};        // a channel asks for lighting the core does not handle

  // Textures and TEV.
  Tally tlut_texture{};            // palette formats (C4 / C8 / C14X2) bound
  Tally alpha_compare_ignored{};   // alpha test not always-pass on a draw without a TEV path
  Tally tev_stages_over{};         // more TEV stages than the supported maximum
  Tally tev_multi_texmap{};        // a used texmap had no resolved texture on a multi-texmap draw

  // EFB copies.
  Tally efb_copy_ignored{};        // copy execute written while no copy callback is set
  Tally efb_copies{};              // EFB -> texture copies done
  Tally efb_copy_depth{};          // the subset of efb_copies whose source is Z
  Tally efb_display_copies{};      // copies to the XFB (format code 0xF)

  // Pixel pipeline.
  Tally fog_ignored{};             // fog enabled on a draw without a TEV path
  Tally indirect_ignored{};        // indirect stages present but unusable
  Tally logic_op_ignored{};        // logic op with no mapping (should stay 0)
  Tally logic_op_approx{};         // logic op done by an inexact blend (the exact ones - clear, set, copy, noop,
                                   // invert, inverted copy - are not counted)
  Tally postmtx_ignored{};         // dual-texture post matrix skipped

  // Reset-value fallbacks.
  Tally sampler_defaulted{};       // a used texmap's mode0 register was never written
  Tally scissor_defaulted{};       // scissor registers never written: reset values used
  Tally scissor_multi_rect{};      // a draw split into more than one scissor rectangle
  Tally efb_format_defaulted{};    // PE control never written: RGB8 / Z24 and late Z assumed
  Tally zfreeze_ignored{};         // z-freeze on but no reference slope captured yet

  // TMEM model.
  Tally tmem_not_cached{};         // a bound texture cannot stay in TMEM (size or bank clash)
  Tally tmem_manual{};             // the manually-managed TMEM flag is set
};

}  // namespace nimbus::gxcore
