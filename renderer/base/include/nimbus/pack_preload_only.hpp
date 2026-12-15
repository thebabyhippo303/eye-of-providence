// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// A profile can require a complete compressed pack to be resident at startup.
// Those profiles never enter the per-draw upload path. Other profiles can keep
// loading textures on demand.

// kPreloadOnlyGames: the games whose session takes ONLY a finished compressed pack, preloaded whole before play. For such a game every function of the old
// route (read / decode / fix up / build mips / upload at a texture's first draw) refuses at its first statement:
//     if (nimbus::packs::preload_only()) return ...;
// A linked pack that lacks the finished compressed data falls back to original textures.
// Keep this list aligned with the host's pack preparation policy.
#pragma once
#include <atomic>
#include <string_view>

namespace nimbus::packs {
inline constexpr std::string_view kPreloadOnlyGames[] = {
    "SLES55605",   // Naruto Shippuden: Ultimate Ninja 5 (PS2)
    "NPJH50107",   // Gundam vs. Gundam NEXT PLUS (PSP): preload-only pack policy (psp_graphics.cpp prepare_packs at load barrier).
    "NPHG00087",   // Bleach: Heat the Soul 7 (PSP): preload-only pack policy (no streaming hitches in play).
    "SLPS25499",   // Yu Yu Hakusho Forever (PS2): preload-only pack policy.
};
inline std::atomic<bool> g_preload_only{false};
// the session's game (the console front end's prepare(game id), once, before any pack is opened)
inline void set_game(std::string_view id) {
  bool on = false;
  for (const auto g : kPreloadOnlyGames) on = on || g == id;
  g_preload_only.store(on, std::memory_order_relaxed);
}
inline bool preload_only() { return g_preload_only.load(std::memory_order_relaxed); }
}  // namespace nimbus::packs
