// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include "aurora/compat/stick_math.hpp"

namespace nimbus::sagas {

// Per-port stick tuning (persisted per game in settings.ini).
// Defaults match standard hardware behavior 1:1 (no inversion, no swap, right_sens = 3 -> 1.00x).
struct StickTuning {
  bool inv_lx = false;
  bool inv_ly = false;
  bool inv_rx = false;
  bool inv_ry = false;
  bool swap_sticks = false;
  int right_sens = 3;  // 1..10 (3 = 1.00x stock; 1-2 slower above GC 15 floor; 4-10 faster ramp)
};

// Live post-tuning pad snapshot for the Controls page visualizer.
struct LivePadPreview {
  std::int8_t sx = 0, sy = 0, cx = 0, cy = 0;
  std::uint8_t tl = 0, tr = 0;
  std::uint16_t buttons = 0;
  std::int8_t err = -1;
};

// Option A sensitivity scale:
// 1..2 scale the active range above the 15-unit GC PADClamp floor (0.1875x / 0.375x), so full
// push lands at 36 / 57 while light pushes still wake the camera at the same ~25% deflection.
// 3 is exact 1.00x stock passthrough.
// 4..10 ramp progressively faster so lighter pushes reach full turn speed sooner (~25% steps).
inline float right_stick_gain(int level) {
  static constexpr float kGains[10] = {
    0.1875f, 0.375f, 1.00f,
    1.25f, 1.55f, 1.90f, 2.35f, 2.90f, 3.60f, 4.50f
  };
  return kGains[std::clamp(level, 1, 10) - 1];
}

inline std::int8_t negate_axis8(std::int8_t v) {
  return static_cast<std::int8_t>(std::clamp(-static_cast<int>(v), -127, 127));
}

// Delegates directly to aurora::pad::apply_radial_deadzone (the exact function PADRead calls).
inline void apply_radial_deadzone(std::int32_t raw_x, std::int32_t raw_y, std::int32_t deadzone,
                                  std::int8_t& out_x, std::int8_t& out_y) {
  aurora::pad::apply_radial_deadzone(raw_x, raw_y, true, deadzone, out_x, out_y);
}

// Non-linear response curve for the Android touch C-stick so small thumb drags feel controlled
// before the 1..10 sensitivity slider is applied.
inline void apply_touch_cstick_curve(float& dx, float& dy) {
  const float len = std::hypot(dx, dy);
  if (len <= 1e-5f) {
    dx = 0.0f;
    dy = 0.0f;
    return;
  }
  const float clamped = std::min(len, 1.0f);
  const float curved = std::pow(clamped, 1.35f);
  const float k = curved / len;
  dx *= k;
  dy *= k;
}

// Apply swap, per-axis inversion, and 2D radial right-stick sensitivity cleanly.
inline void apply_stick_tuning(const StickTuning& t,
                               std::int8_t& sx, std::int8_t& sy,
                               std::int8_t& cx, std::int8_t& cy) {
  if (t.swap_sticks) {
    std::swap(sx, cx);
    std::swap(sy, cy);
  }
  if (t.inv_lx) sx = negate_axis8(sx);
  if (t.inv_ly) sy = negate_axis8(sy);
  if (t.inv_rx) cx = negate_axis8(cx);
  if (t.inv_ry) cy = negate_axis8(cy);

  const int sens = std::clamp(t.right_sens, 1, 10);
  if (sens != 3 && (cx != 0 || cy != 0)) {
    const float g = right_stick_gain(sens);
    float fx = static_cast<float>(cx);
    float fy = static_cast<float>(cy);
    const float mag = std::hypot(fx, fy);
    if (sens < 3) {
      // Leave the first 15 units untouched so levels 1-2 do not inflate GameCube's PADClamp deadzone.
      if (mag > 15.0f) {
        const float new_mag = 15.0f + (mag - 15.0f) * g;
        const float k = new_mag / mag;
        fx *= k;
        fy *= k;
      }
    } else {
      fx *= g;
      fy *= g;
      const float new_mag = std::hypot(fx, fy);
      if (new_mag > 127.0f) {
        const float c = 127.0f / new_mag;
        fx *= c;
        fy *= c;
      }
    }
    cx = static_cast<std::int8_t>(std::clamp(static_cast<int>(std::lround(fx)), -127, 127));
    cy = static_cast<std::int8_t>(std::clamp(static_cast<int>(std::lround(fy)), -127, 127));
  }
}

}  // namespace nimbus::sagas
