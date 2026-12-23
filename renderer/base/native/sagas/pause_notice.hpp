// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <string>
namespace nimbus::sagas {
// The line that stays on the screen while the Pause key holds the game; empty when there is nothing to say. The open menu
// has its own PAUSED line, and an online session its own notice (connection_overlay.h).
inline std::string pause_notice(bool held, bool menu_open, bool online, const std::string& key) {
  if (!held || menu_open || online) return {};
  return key.empty() ? std::string("Paused") : "Paused - press " + key + " to continue";
}
}  // namespace nimbus::sagas
