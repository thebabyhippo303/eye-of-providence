// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// GxCoreState register capture: the BP mirror, the TEV / konst colors decoded from it, and the CP vertex
// descriptor and attribute tables. Plan building (plan.cpp) reads these; XF state comes with each draw.
#include "nimbus/gxcore/gxcore.hpp"

#include "gxcore_internal.hpp"

namespace nimbus::gxcore {
namespace {
// An 11-bit two's-complement field (0x400-0x7FF are negative).
inline std::int32_t sign_extend11(std::uint32_t field) {
  return (field & 0x400u) != 0u ? static_cast<std::int32_t>(field) - 0x800 : static_cast<std::int32_t>(field);
}
}  // namespace

void GxCoreState::reset() {
  const bool window = window_adjustments_;
  *this = {};
  window_adjustments_ = window;
}

void GxCoreState::apply(const ar::RenderStatePacket& w) {
  const std::uint32_t at = w.index, value = w.value;
  if (w.kind == ar::RenderStateKind::CpVcd) {  // index 0: VCD_LO; anything else: VCD_HI
    const bool low = at == 0u;
    (low ? vcd_lo_ : vcd_hi_) = value;
    (low ? vcd_lo_valid_ : vcd_hi_valid_) = true;
    return;
  }
  if (w.kind == ar::RenderStateKind::CpVat) {  // index: vertex format 0-7; aux0: VAT group A, B or C
    if (at < 8u && w.aux0 < 3u) {
      vat_[at][w.aux0] = value;
      vat_valid_[at] |= static_cast<std::uint8_t>(1u << w.aux0);
    }
    return;
  }
  // Array bases / strides, XF loads, cull-all and the vertex cache invalidation are consumed downstream (the consuming
  // sink and the draw's own XF snapshot): only BP writes are mirrored here.
  if (w.kind != ar::RenderStateKind::BpReg || at >= 256u)
    return;
  bp_regs_[at] = value;
  bp_valid_[at] = true;
  if (at == 0x52u && (value & 0x4000u) != 0u) note_display_copy();  // the field de-jitter keys on this target's height
  zfreeze_seen_ = zfreeze_seen_ || (at == 0u && bits(value, 1, 19) != 0u);  // GEN_MODE bit 19
  if (at < 0xE0u || at > 0xE7u)
    return;
  // TEV_REGISTERL / TEV_REGISTERH pairs 0xE0-0xE7 (PREV, REG0, REG1, REG2, or K0-K3 with bit 23 set): the low word
  // carries red (bits 0-10) and alpha (12-22), the high word blue and green. Only the written half's two channels
  // change, so a konst and a TEV colour write to the same address never clobber each other.
  const std::uint32_t pair = (at - 0xE0u) / 2u;
  std::int32_t* const rgba = bits(value, 1, 23) != 0u ? konst_color_[pair] : tev_color_[pair];
  const bool low_word = (at & 1u) == 0u;
  rgba[low_word ? 0 : 2] = sign_extend11(bits(value, 11, 0));
  rgba[low_word ? 3 : 1] = sign_extend11(bits(value, 11, 12));
}

}  // namespace nimbus::gxcore
