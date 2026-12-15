// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstdint>

#include <aurora/math.hpp>

namespace aurora::vi {
// The frame size the renderer presents at (the XFB has the same).
Vec2<uint32_t> configured_fb_size() noexcept;
// The XFB to present: queued by the host (physical address), shown from the next flush on.
void set_next_xfb(uint32_t address) noexcept;
void show_queued_xfb() noexcept;
uint32_t current_xfb() noexcept;
// A blanked output presents black.
bool output_blanked() noexcept;
void set_output_blanked(bool black) noexcept;
}  // namespace aurora::vi
