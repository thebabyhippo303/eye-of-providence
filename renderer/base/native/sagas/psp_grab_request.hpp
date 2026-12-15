// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstdint>

namespace nimbus::sagas {
// Private capture protocol, protected by PspGrab::m in the live renderer. The
// explicit flag keeps field zero valid; no value is reserved as a wildcard.
struct PspGrabRequest {
  enum class Action { None, Wait, Read, Missed };
  int state = 0; // 0 idle, 1 armed, 2 ready, 3 failed
  bool field_bound = false;
  uint64_t expected_field = 0;

  void arm_next() { field_bound = false; state = 1; }
  bool arm_field(uint64_t field) {
    if (state == 1) return false;
    expected_field = field; field_bound = true; state = 1; return true;
  }
  Action select(uint64_t field) {
    if (state != 1) return Action::None;
    if (!field_bound || field == expected_field) return Action::Read;
    if (field < expected_field) return Action::Wait;
    state = 3; return Action::Missed;
  }
};
} // namespace nimbus::sagas
