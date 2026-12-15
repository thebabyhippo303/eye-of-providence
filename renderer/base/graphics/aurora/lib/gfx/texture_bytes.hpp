// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstdint>

#include "nimbus/gx_recomp.h"  // nimbus_gxs_texture_bytes

namespace aurora::gfx {

// Bytes of the base level of a width x height GX texture in format code `format`, tiled: the GX shadow's size table,
// and 32 bytes a texel for a code it has no size for (the reading aurora's GX layer gave). Sizes are 16-bit.
inline std::uint32_t gx_base_level_bytes(std::uint32_t width, std::uint32_t height, std::uint32_t format) {
  const auto w = static_cast<std::uint16_t>(width), h = static_cast<std::uint16_t>(height);
  std::uint32_t bytes = 0;
  return nimbus_gxs_texture_bytes(w, h, format, &bytes) ? bytes : 32u * w * h;
}

}  // namespace aurora::gfx
