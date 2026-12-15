// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// The VI state the renderer reads: which XFB the next present shows, whether the output is blanked, and the frame /
// XFB size. The host never sets a render mode, so both sizes are the retail 640 x 480.
#include "vi_internal.hpp"

namespace aurora::vi {
namespace {
uint32_t g_queued = 0;  // XFB physical address the host queued
uint32_t g_shown = 0;   // the one shown since the last flush
bool g_black = false;
}  // namespace

Vec2<uint32_t> configured_fb_size() noexcept { return {640, 480}; }

void set_next_xfb(uint32_t address) noexcept { g_queued = address; }
void show_queued_xfb() noexcept {
  if (g_queued != 0) g_shown = g_queued;
}
uint32_t current_xfb() noexcept { return g_shown; }

bool output_blanked() noexcept { return g_black; }
void set_output_blanked(bool black) noexcept { g_black = black; }
}  // namespace aurora::vi
