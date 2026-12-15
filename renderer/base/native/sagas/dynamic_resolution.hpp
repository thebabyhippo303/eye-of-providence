// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Dynamic resolution: the internal resolution follows the GPU, never above the level chosen in the settings.
// After the design of CubeEvil4's gx_auto_level.h (Andiweli, github.com/Andiweli/CubeEvil4-Android, MIT),
// reimplemented. Windows of at least 2 s and 20 game frames. A window is slow when the game shows fewer frames
// than its target and the GPU thread spent a real share of the window blocked on the GPU (wall time minus the time
// it waited for work minus its own CPU time): two slow windows in a row take one level down (one alone is a hitch:
// loading, a new shader). A game slow on its own (CPU-bound) leaves the GPU unblocked and the level alone. Up one
// level after five good windows in a row (target met, GPU hardly blocked), not sooner than 30 s after a step down;
// stepping down again within 15 s of a step up doubles that wait (at most 5 minutes).
// v2 (after MetroidPrimePort's port_dynamic_res.cpp, MIT): the scale is fractional (0.05 grid, steps of at least
// 0.1). A step down aims at 85% of the frame budget assuming GPU time grows with the pixel count (scale^2), but never
// below 0.6x the current scale in one step; a step up is +0.25 (no GPU timer on Mali to know the spare time).
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>

namespace nimbus::sagas {

class DynamicResolution {
public:
  static constexpr double kWindow = 2.0;
  static constexpr unsigned kWindowFrames = 20;
  static constexpr double kSlowShare = 0.95, kFastShare = 0.98;  // of the target frame rate
  static constexpr double kBlockedDown = 0.25, kBlockedUp = 0.08; // share of the window the GPU thread was blocked
  static constexpr int kBadWindows = 2, kGoodWindows = 5;
  static constexpr double kFirstHold = 30.0, kMostHold = 300.0, kBounce = 15.0;

  // (Re)start at `top` (the settings' level, the highest allowed).
  void start(int top, double t) { *this = DynamicResolution(); top_ = std::max(1, top); level_ = top_; since_ = t; started_ = true; }
  bool started() const { return started_; }
  double level() const { return level_; }
  int top() const { return top_; }
  static constexpr double kGrid = 0.05, kMinStep = 0.1, kHeadroom = 0.85, kMaxDrop = 0.6, kRaise = 0.25;
  static double snap(double v) { return std::round(v / kGrid) * kGrid; }

  // Once per presented picture: the time (s), game frames so far, seconds the GPU thread was blocked on the GPU so
  // far, the target game frame rate and whether a change is allowed now (no menu, not paused). Returns the level to
  // use; on a change `why` says why.
  double update(double t, std::uint64_t game_frames, double blocked_s, double target_fps, bool may_change, std::string* why) {
    if (!started_) return level_;
    if (!open_) { open_ = true; frames0_ = game_frames; blocked0_ = blocked_s; since_ = t; return level_; }
    const double seconds = t - since_;
    const std::uint64_t frames = game_frames - frames0_;
    if (seconds < kWindow || frames < kWindowFrames) return level_;
    const double rate = frames / seconds, blocked = std::max(0.0, blocked_s - blocked0_) / seconds;
    since_ = t; frames0_ = game_frames; blocked0_ = blocked_s;
    if (!may_change) { good_ = bad_ = 0; return level_; }
    char line[192];
    const bool slow = rate < kSlowShare * target_fps && blocked >= kBlockedDown && level_ > 1.0 + 1e-6;
    bad_ = slow ? bad_ + 1 : 0;
    if (slow && bad_ < kBadWindows) { good_ = 0; return level_; }
    if (slow) {
      bad_ = 0; good_ = 0;
      if (up_at_ >= 0.0 && t - up_at_ < kBounce) hold_ = std::min(kMostHold, hold_ * 2.0);
      up_at_ = -1.0; hold_until_ = t + hold_;
      // GPU-bound: frame time ~ 1/rate; aim at kHeadroom of the budget with GPU time proportional to scale^2
      double want = level_ * std::sqrt(std::max(0.05, kHeadroom * rate / target_fps));
      want = std::clamp(snap(std::max(want, level_ * kMaxDrop)), 1.0, level_ - kMinStep);
      std::snprintf(line, sizeof line, "dynamic resolution: %.2fx -> %.2fx (%.1f game fps of %.0f, GPU blocked %.0f%%)", level_, want, rate, target_fps, blocked * 100);
      level_ = std::max(1.0, want); if (why) *why = line;
      return level_;
    }
    if (rate >= kFastShare * target_fps && blocked < kBlockedUp && level_ < top_ - 1e-6) {
      if (++good_ >= kGoodWindows && t >= hold_until_) {
        good_ = 0; up_at_ = t;
        const double want = std::min<double>(top_, snap(level_ + kRaise));
        std::snprintf(line, sizeof line, "dynamic resolution: %.2fx -> %.2fx (%.0f s at %.1f game fps, GPU keeping up)", level_, want, kGoodWindows * kWindow, rate);
        level_ = want; if (why) *why = line;
      }
      return level_;
    }
    good_ = 0;
    return level_;
  }

private:
  bool started_ = false, open_ = false;
  int top_ = 1, bad_ = 0, good_ = 0;
  double level_ = 1.0;
  double since_ = 0, blocked0_ = 0, hold_ = kFirstHold, hold_until_ = 0, up_at_ = -1.0;
  std::uint64_t frames0_ = 0;
};

}  // namespace nimbus::sagas
