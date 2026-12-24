// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#include "stick_tuning.hpp"
using BOOL = int;
#include "aurora/compat/controller.h"
#include <cassert>
#include <cmath>
#include <cstdio>

int main() {
  using namespace nimbus::sagas;

  // 1. Shared radial deadzone (exact function called by PADRead): rest is exact (0, 0).
  {
    std::int8_t ox = 99, oy = 99;
    apply_radial_deadzone(0, 0, 0, ox, oy);
    assert(ox == 0 && oy == 0);
    apply_radial_deadzone(3000, -3000, 4587, ox, oy);
    assert(ox == 0 && oy == 0);
    apply_radial_deadzone(32767, 0, 4587, ox, oy);
    assert(ox == 127 && oy == 0);
    apply_radial_deadzone(0, -32767, 4587, ox, oy);
    assert(ox == 0 && oy == -127);
    apply_radial_deadzone(32767, 32767, 4587, ox, oy);
    assert(ox >= 89 && ox <= 91 && oy >= 89 && oy <= 91);
    aurora::pad::apply_radial_deadzone(16384, 0, false, 15000, ox, oy);
    assert(ox == 64 && oy == 0);
  }

  // 2. Option A stick tuning: default right_sens=3 is exact 1:1 passthrough.
  {
    StickTuning t{};
    assert(t.right_sens == 3);
    std::int8_t sx = 50, sy = -60, cx = 70, cy = -80;
    apply_stick_tuning(t, sx, sy, cx, cy);
    assert(sx == 50 && sy == -60 && cx == 70 && cy == -80);
  }

  // 3. Levels 1..2 slow cleanly inside GC active 15..74 substick band; 4..10 ramp faster.
  {
    std::int8_t sx = 0, sy = 0, cx1 = 127, cy1 = 0;
    StickTuning t1{}; t1.right_sens = 1;
    apply_stick_tuning(t1, sx, sy, cx1, cy1);
    assert(cx1 == 36);  // 15 + (127 - 15) * 0.1875 = 36

    std::int8_t cx2 = 127, cy2 = 0;
    StickTuning t2{}; t2.right_sens = 2;
    apply_stick_tuning(t2, sx, sy, cx2, cy2);
    assert(cx2 == 57);  // 15 + (127 - 15) * 0.375 = 57

    // Light push just above 15 clears GC PADClamp minSubstick=15 even on level 1 & 2.
    std::int8_t cxl1 = 20, cyl1 = 0, cxl2 = 20, cyl2 = 0;
    apply_stick_tuning(t1, sx, sy, cxl1, cyl1);
    apply_stick_tuning(t2, sx, sy, cxl2, cyl2);
    assert(cxl1 == 16 && cxl2 == 17);
    // Below 15 stays untouched (never inflated).
    std::int8_t cxs = 10, cys = 0;
    apply_stick_tuning(t1, sx, sy, cxs, cys);
    assert(cxs == 10);

    int prev = 0;
    for (int lvl = 1; lvl <= 10; ++lvl) {
      std::int8_t cx = 20, cy = 0;
      StickTuning tl{}; tl.right_sens = lvl;
      apply_stick_tuning(tl, sx, sy, cx, cy);
      assert(cx > prev);
      prev = cx;
    }
    std::int8_t cxd = 80, cyd = 80;
    StickTuning t10{}; t10.right_sens = 10;
    apply_stick_tuning(t10, sx, sy, cxd, cyd);
    assert(std::hypot(float(cxd), float(cyd)) <= 127.5f);
  }

  // 4. Inversion and stick swap.
  {
    StickTuning t{};
    t.inv_lx = true; t.inv_ly = true; t.inv_rx = true; t.inv_ry = true;
    t.swap_sticks = true; t.right_sens = 3;
    std::int8_t sx = 20, sy = -30, cx = 40, cy = -50;
    apply_stick_tuning(t, sx, sy, cx, cy);
    assert(sx == -40 && sy == 50 && cx == -20 && cy == 30);
  }

  // 5. Touch C-stick non-linear curve softens small drags and hits 1.0 at edge.
  {
    float dx = 0.5f, dy = 0.0f;
    apply_touch_cstick_curve(dx, dy);
    assert(dx > 0.35f && dx < 0.42f && std::fabs(dy) < 1e-5f);
    dx = 1.0f; dy = 0.0f;
    apply_touch_cstick_curve(dx, dy);
    assert(std::fabs(dx - 1.0f) < 1e-5f);
  }

  // 6. Bind baseline tracking: held stick returning to center lets same-direction push register.
  {
    int base = 30000;
    aurora::pad::update_bind_axis_baseline(base, 30000, false);
    assert(base == 30000);
    aurora::pad::update_bind_axis_baseline(base, 12000, false);
    assert(base == 12000);
    aurora::pad::update_bind_axis_baseline(base, 0, false);
    assert(base == 0);
    aurora::pad::update_bind_axis_baseline(base, 25000, false);
    assert(base == 0);
  }
  {
    int base = 28000;
    aurora::pad::update_bind_axis_baseline(base, -24000, false);
    assert(base == 0);
  }
  {
    int base = 32767;
    aurora::pad::update_bind_axis_baseline(base, 0, true);
    assert(base == 0);
    aurora::pad::update_bind_axis_baseline(base, 24000, true);
    assert(base == 0);
  }

  // 7. Axis-as-button encoding round-trip (LT/RT/sticks bound to digital buttons).
  {
    const u32 lt = PADEncodeAxisAsButton(4, AXIS_SIGN_POSITIVE);
    const u32 rt = PADEncodeAxisAsButton(5, AXIS_SIGN_POSITIVE);
    const u32 lsNeg = PADEncodeAxisAsButton(1, AXIS_SIGN_NEGATIVE);
    assert(PADNativeButtonIsAxis(lt) && PADNativeButtonIsAxis(rt) && PADNativeButtonIsAxis(lsNeg));
    assert(!PADNativeButtonIsAxis(0) && !PADNativeButtonIsAxis(PAD_NATIVE_BUTTON_INVALID));
    const auto dlt = PADDecodeAxisFromButton(lt);
    const auto drt = PADDecodeAxisFromButton(rt);
    const auto dls = PADDecodeAxisFromButton(lsNeg);
    assert(dlt.nativeAxis == 4 && dlt.sign == AXIS_SIGN_POSITIVE);
    assert(drt.nativeAxis == 5 && drt.sign == AXIS_SIGN_POSITIVE);
    assert(dls.nativeAxis == 1 && dls.sign == AXIS_SIGN_NEGATIVE);
  }
  std::printf("stick_tuning_tests: PASS\n");
  return 0;
}
