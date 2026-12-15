// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
//
// efb_readback: the presented frame copied back to the CPU, for captures, plane grabs and RAM XFB copies. A grab is
// armed for one frame (request) or for every frame (set_continuous / keep_continuous). after_submit(), called once a
// frame's GPU work is queued, copies the present source into a staging buffer; once that maps, peek() shows the
// finished frame (it stays) and take() hands it out once.

#pragma once

#include <cstdint>

namespace aurora::gfx::efb_readback {

void after_submit();
bool is_continuous() noexcept;
void keep_continuous() noexcept;  // continuous from now on; arms a grab when it was off
void set_continuous(bool on) noexcept;
void request_grab() noexcept;  // the next frame, once
// The newest finished frame as tight RGBA rows, top row first; false when there is none (peek) or no new one (take).
bool peek(const uint8_t** rgba, uint32_t* width, uint32_t* height);
bool take(const uint8_t** rgba, uint32_t* width, uint32_t* height);

}  // namespace aurora::gfx::efb_readback
