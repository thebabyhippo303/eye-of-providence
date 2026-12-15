// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// PlanningSink: render packets in; draw plans and EFB copy commands out, in stream order.
#include "gxcore_internal.hpp"

#include "../../aurora/lib/gfx/display_copy_src.hpp"
#include <algorithm>
#include <memory>
#include <utility>

namespace nimbus::gxcore {

PlanningSink::PlanningSink() {
  // The consumer streams (see the member): each draw is handed over as soon as it is assembled. A draw that finished
  // assembling is planned against draw_regs_ (the registers as of its draw packet), never regs_: the packet that
  // finished it may already have changed the live registers.
  consumer_.set_draw_observer(
      [](const ar::ConsumedDraw& draw, unsigned long long, void* user) {
        auto& sink = *static_cast<PlanningSink*>(user);
        sink.plan_out(sink.draw_regs_, draw, PlanGeometry::Fixed);
      },
      this);
}

bool PlanningSink::plan_out(const GxCoreState& state, const ar::ConsumedDraw& draw, PlanGeometry geometry) {
  if (snapshot_hook_.fn != nullptr)
    snapshot_hook_.fn(state, draw, snapshot_hook_.user);
  if (!compact_vertices_)
    geometry = PlanGeometry::Fixed;  // the deferred and the compact decode write the compact layout
  bool state_only = false;
  const auto finish = [&](DrawPlan& plan) {
    state_only = geometry == PlanGeometry::Deferred && plan.ok && plan.vertex_count == 0u;
    if (state_only) {
      // The layout compact_plan_vertices would have given the decoded draw; decode_deferred_vertices writes it.
      plan.compact_vertices = true;
      plan.vertex_stride = compact_vertex_layout(plan.pipeline.shader).stride;
    } else if (compact_vertices_) {
      compact_plan_vertices(plan);  // a no-op for a Compact plan
    }
    if (plan_hook_.fn != nullptr)
      plan_hook_.fn(plan, plan_hook_.user);
  };
  if (pooled_hook_.fn != nullptr) {  // F2: built in place, handed over by pointer
    std::unique_ptr<DrawPlan> plan = pooled_plan();
    state.build_draw_plan_into(*plan, draw, counters_, carry(), geometry);
    finish(*plan);
    // Observers may count a culled draw. Never submit it to a renderer as a failed draw.
    if (!plan->culled) pooled_hook_.fn(plan, pooled_hook_.user);
    if (plan)
      spare_plan_ = std::move(plan);
  } else if (plan_hook_.fn != nullptr || owned_hook_.fn != nullptr) {
    DrawPlan plan = state.build_draw_plan(draw, counters_, carry(), geometry);
    finish(plan);
    if (!plan.culled && owned_hook_.fn != nullptr)
      owned_hook_.fn(std::move(plan), owned_hook_.user);
  }
  return state_only;
}

void PlanningSink::append_plan_key(std::vector<std::uint8_t>& out) {
  finish_open_draw();
  regs_.append_state_bytes(out);
  const auto put = [&](const void* p, std::size_t n) {
    const auto* b = static_cast<const std::uint8_t*>(p);
    out.insert(out.end(), b, b + n);
  };
  put(&cached_attrs_, sizeof cached_attrs_);  // nine floats, no padding
  const float zslope[3] = {cached_zslope_.dfdx, cached_zslope_.dfdy, cached_zslope_.f0};
  const std::uint32_t zslope_valid = cached_zslope_.valid;
  put(zslope, sizeof zslope);
  put(&zslope_valid, sizeof zslope_valid);
  consumer_.append_binding_bytes(out);
}

std::unique_ptr<DrawPlan> PlanningSink::pooled_plan() {
  std::unique_ptr<DrawPlan> plan = std::move(spare_plan_);
  if (!plan && plan_take_ != nullptr)
    plan = plan_take_(pooled_hook_.user);
  if (!plan)
    return std::make_unique<DrawPlan>();
  reset_draw_plan(*plan);
  return plan;
}

namespace {
// BP addresses read by an EFB copy (GX hardware register map).
constexpr std::uint8_t kBpZMode = 0x40;          // PE ZMODE: bit 4 = Z update
constexpr std::uint8_t kBpCMode0 = 0x41;         // PE CMODE0: bit 3 = color update, bit 4 = alpha update
constexpr std::uint8_t kBpCopyStride = 0x4D;     // copy destination stride, in 32-byte units
constexpr std::uint8_t kBpCopyTl = 0x49;          // copy source top-left (X10Y10 pixels)
constexpr std::uint8_t kBpCopyWh = 0x4A;          // copy source width/height (X10Y10 extents, each one less)
constexpr std::uint8_t kBpCopyYScale = 0x4E;      // display copy vertical scale (9 bits; 256 = 1:1)
constexpr std::uint8_t kBpPeControl = 0x43;       // PE control: bits 0-2 the EFB pixel format
constexpr std::uint32_t kEfbWidth = 640u, kEfbHeight = 528u;  // EFB physical size (Dolphin EFB_WIDTH/HEIGHT)
constexpr std::uint8_t kBpClearAR = 0x4F;        // clear color: alpha bits 8-15, red bits 0-7
constexpr std::uint8_t kBpClearGB = 0x50;        // clear color: green bits 8-15, blue bits 0-7
constexpr std::uint8_t kBpClearZ = 0x51;         // clear depth, 24 bits
constexpr std::uint8_t kBpCopyExecute = 0x52;    // PE copy execute (filter, gamma, half scale, intensity, ...)
constexpr std::uint8_t kBpCopyFilter0 = 0x53;    // vertical copy filter taps 0-3
constexpr std::uint8_t kBpCopyFilter1 = 0x54;    // vertical copy filter taps 4-6

constexpr std::uint32_t kCopyFormatXfb = 0xFu;   // the front end's format code of a copy to the XFB
constexpr std::uint32_t kCopyFormatZBit = 0x10u; // folded in by the front end: the copy reads Z

// Return the scaled XFB line count, capped at 1024. Zero selects the original
// height. Between 1x and 2x, exact ratios have one more line when the source
// height is a multiple of the scale's odd factor (480 lines at 4/3 become 640).
std::uint32_t display_copy_lines(std::uint32_t height, std::uint32_t scale) {
  scale &= 0x1FFu;
  if (height == 0u || scale == 0u || scale == 256u) return 0u;
  std::uint32_t lines = ((height - 1u) << 8) / scale + 1u;
  if (scale > 128u && scale < 256u) {
    std::uint32_t s = scale;
    while ((s & 1u) == 0u) s >>= 1;   // (the odd factor)
    if (height - s * (height / s) == 0u) ++lines;
  }
  return std::min(lines, 1024u);
}

// The copy command of a resolved copy-target packet under the live registers.
EfbCopyCommand make_copy_command(const ar::RenderResourcePacket& r, const GxCoreState& s) {
  EfbCopyCommand c{};
  c.dest_address = r.address;
  c.byte_size = r.size;
  c.format = r.format;
  c.src_x = r.copy_src_x;
  c.src_y = r.copy_src_y;
  c.width = r.width;
  c.height = r.height;
  c.clear = r.copy_clear != 0u;
  c.clear_r = bits(s.bp_value(kBpClearAR), 8, 0);
  c.clear_a = bits(s.bp_value(kBpClearAR), 8, 8);
  c.clear_b = bits(s.bp_value(kBpClearGB), 8, 0);
  c.clear_g = bits(s.bp_value(kBpClearGB), 8, 8);
  c.clear_z = bits(s.bp_value(kBpClearZ), 24, 0);
  // GX init enables color, alpha and Z updates: an unwritten register counts as enabled.
  c.color_update = !s.bp_written(kBpCMode0) || bits(s.bp_value(kBpCMode0), 1, 3) != 0u;
  c.alpha_update = !s.bp_written(kBpCMode0) || bits(s.bp_value(kBpCMode0), 1, 4) != 0u;
  c.depth_update = !s.bp_written(kBpZMode) || bits(s.bp_value(kBpZMode), 1, 4) != 0u;
  // Copy execute details (defaults when never written) and the vertical filter, folded to per-row weights.
  decode_copy_execute(s.bp_value(kBpCopyExecute), s.bp_written(kBpCopyExecute), &c);
  copy_filter_taps(s.bp_value(kBpCopyFilter0), s.bp_written(kBpCopyFilter0), s.bp_value(kBpCopyFilter1),
                                  s.bp_written(kBpCopyFilter1), c.filter_w);
  collapse_copy_filter_rows(c.filter_w, c.filter_row);
  c.all_filter_coefs_needed = all_copy_filter_coefs_needed(c.filter_row);
  c.filter_can_overflow = copy_filter_can_overflow(c.filter_row);
  if (s.bp_written(kBpCopyStride))
    c.dest_stride_bytes = s.bp_value(kBpCopyStride) * 32u;
  if (c.format == kCopyFormatXfb) {
    // The hardware copy source is BP 0x49/0x4A (X10Y10, each extent one less than the size); the packet can
    // under-report it, so the source covers both (display_copy_src.hpp).
    const std::uint32_t tl = s.bp_value(kBpCopyTl), wh = s.bp_value(kBpCopyWh);
    const std::uint32_t reg_w = (wh & 0x3FFu) + 1u, reg_h = ((wh >> 10) & 0x3FFu) + 1u;
    const auto src = display_copy_src(true, r.copy_src_x, r.copy_src_y, r.width, r.height, tl & 0x3FFu,
                                      (tl >> 10) & 0x3FFu, reg_w, reg_h, kEfbWidth, kEfbHeight);
    c.src_x = src.x;
    c.src_y = src.y;
    c.width = src.width;
    c.height = src.height;
    // the vertical scale: the XFB lines of the copy, from its source height (before any half scale, which the copy's
    // consumers apply themselves)
    if (s.bp_written(kBpCopyYScale))
      c.xfb_height = display_copy_lines(c.height, s.bp_value(kBpCopyYScale));
  }
  // the EFB's pixel format at the copy (PE control, BP 0x43 bits 0-2; never written: RGB8_Z24)
  c.efb_pixel_format = static_cast<std::uint8_t>(s.bp_written(kBpPeControl) ? s.bp_value(kBpPeControl) & 7u : 0u);
  c.efb_z_format = static_cast<std::uint8_t>(s.bp_written(kBpPeControl) ? (s.bp_value(kBpPeControl) >> 3) & 7u : 0u);
  return c;
}
}  // namespace

// Order matters (see the header): state first into the live registers; a copy finishes the open draw before it is
// reported; then the packet goes to the consuming sink, which may finish the previous draw (planned against
// draw_regs_); only then does a draw packet's register snapshot replace draw_regs_.
bool PlanningSink::submit_packet(const ar::RenderPacket& p) {
  const ar::RenderPacketKind kind = p.kind;
  if (kind == ar::RenderPacketKind::State) {
    regs_.apply(p.state);
    if (copy_hook_.fn == nullptr && p.state.kind == ar::RenderStateKind::BpReg && p.state.index == kBpCopyExecute)
      counters_.efb_copy_ignored += 1;  // headless: nothing to copy into
  } else if (kind == ar::RenderPacketKind::Resource && copy_hook_.fn != nullptr &&
             p.resource.kind == ar::RenderResourceKind::CopyDestination) {
    finish_open_draw();  // the open draw lands in the EFB before the copy reads it
    const EfbCopyCommand command = make_copy_command(p.resource, regs_);
    copy_hook_.fn(command, copy_hook_.user);
    const bool to_xfb = command.format == kCopyFormatXfb;
    (to_xfb ? counters_.efb_display_copies : counters_.efb_copies) += 1;
    counters_.efb_copy_depth += !to_xfb && (command.format & kCopyFormatZBit) != 0u ? 1u : 0u;
  }
  if (kind != ar::RenderPacketKind::Draw)
    return consumer_.submit_packet(p);
  // A draw packet: the consumer finishes the previous draw first, then its registers become the ones planned from.
  const bool accepted = consumer_.submit_packet(p);
  draw_regs_ = regs_;
  return accepted;
}

bool PlanningSink::submit_direct_draw(ar::ConsumedDraw& draw, PlanGeometry geometry) {
  finish_open_draw();
  consumer_.snapshot_native_bindings(draw);
  return plan_out(regs_, draw, geometry);
}

}  // namespace nimbus::gxcore
