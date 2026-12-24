// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace aurora::pad {

// Smooth scaled radial deadzone: maps [-32767..+32767] raw 2D stick vector to [-127..+127].
// Shared directly between PADRead (pad.cpp), sagas stick tuning, and unit tests.
inline void apply_radial_deadzone(int32_t raw_x, int32_t raw_y, bool use_deadzones, int32_t deadzone,
                                  int8_t& out_x, int8_t& out_y) {
  const double dx = static_cast<double>(std::clamp<int32_t>(raw_x, -32767, 32767));
  const double dy = static_cast<double>(std::clamp<int32_t>(raw_y, -32767, 32767));
  const double mag = std::hypot(dx, dy);
  const double dz = use_deadzones ? static_cast<double>(std::clamp<int32_t>(deadzone, 0, 30000)) : 0.0;
  if (mag <= dz || mag < 1e-6) {
    out_x = 0;
    out_y = 0;
    return;
  }
  const double norm = std::min(1.0, (mag - dz) / (32767.0 - dz));
  const double scale = (norm * 127.0) / mag;
  out_x = static_cast<int8_t>(std::clamp<int32_t>(static_cast<int32_t>(std::lround(dx * scale)), -127, 127));
  out_y = static_cast<int8_t>(std::clamp<int32_t>(static_cast<int32_t>(std::lround(dy * scale)), -127, 127));
}

// Tracks resting axis baseline toward center while waiting for a press-to-bind deflection.
// If a stick or trigger was held when binding began, releasing it pulls `base` back to 0 so
// pushing in the same direction again registers cleanly.
inline void update_bind_axis_baseline(int& base, int cur, bool is_trigger) {
  if (is_trigger) {
    if (cur < base) {
      base = cur;
    }
    return;
  }
  if (base != 0 && ((cur > 0 && base < 0) || (cur < 0 && base > 0))) {
    base = 0;
  } else if (std::abs(cur) < std::abs(base)) {
    base = cur;
  }
}

}  // namespace aurora::pad
