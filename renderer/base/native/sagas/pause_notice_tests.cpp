// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#include "pause_notice.hpp"
#include <cassert>
int main() {
  using nimbus::sagas::pause_notice;
  assert(pause_notice(true, false, false, "P") == "Paused - press P to continue");
  assert(pause_notice(true, false, false, "Pause") == "Paused - press Pause to continue");   // the player's own key
  assert(pause_notice(true, false, false, "") == "Paused");                                  // no key is bound
  assert(pause_notice(false, false, false, "P").empty());
  assert(pause_notice(true, true, false, "P").empty());    // the menu says it
  assert(pause_notice(true, false, true, "P").empty());    // the online notice says it
}
