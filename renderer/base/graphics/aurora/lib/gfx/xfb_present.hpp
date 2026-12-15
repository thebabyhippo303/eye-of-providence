// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
//
// The XFB presentation hook core aurora calls, free of gxcore includes; it lives in the gxcore draw unit.
#pragma once

#include "common.hpp"

#include <cstdint>

namespace aurora::gfx::gxcore {

// The GPU texture to present for the XFB at a MEM1 physical address: the texture a display copy made there if there
// is one, else the 4:2:2 YUYV picture in game RAM at that address, converted (640 x 480; rows twice the width apart
// unless the last copy's stride is known). Null for address 0, an address that does not resolve, missing RAM bytes,
// or a black frame.
const TextureHandle* lookup_xfb_texture(uint32_t physical_address) noexcept;

}  // namespace aurora::gfx::gxcore
