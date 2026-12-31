// SPDX-License-Identifier: GPL-3.0-only
// Controller and device rumble settings: set by the Controls page, applied by gc_rumble_tick() and ps2_rumble_tick().
#pragma once
#include <atomic>

namespace nimbus::sagas {
inline std::atomic<int> g_rumble_enabled{1};
inline std::atomic<int> g_rumble_strength{33};
inline std::atomic<int> g_rumble_device{0};
}  // namespace nimbus::sagas
