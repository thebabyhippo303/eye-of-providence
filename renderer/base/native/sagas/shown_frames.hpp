// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstdint>
#include <unordered_map>
namespace nimbus::sagas {
// HUD game-frame counting (live_graphics.cpp), game-agnostic with no fallback: every new picture on screen arrives
// through exactly one EFB->XFB display copy to the buffer being shown, so a present counts when its own buffer has
// a new display copy since that buffer was last shown. Copies to buffers that are never shown (Sagas makes extra
// ones, the old ~1.4x) and address flips without a new copy never count. Single-buffer games, double-buffered
// scenes, draw-less frames (movies, fades) and repeat fields all count exactly their new pictures.
struct ShownFrameCounter {
  void copy(std::uint32_t dest) { ++copies[dest & 0x1fffffffu]; }
  // True when presenting addr shows a new frame: count it once. GPU thread only.
  bool present(std::uint32_t addr) {
    const std::uint32_t shown = addr & 0x1fffffffu;
    const auto it = copies.find(shown);
    if (it == copies.end()) return false;
    const auto jt = shown_at.find(shown);
    const bool fresh = it->second != (jt == shown_at.end() ? 0 : jt->second);
    shown_at[shown] = it->second;
    return fresh;
  }
  std::unordered_map<std::uint32_t, std::uint64_t> copies, shown_at;
};
}  // namespace nimbus::sagas
