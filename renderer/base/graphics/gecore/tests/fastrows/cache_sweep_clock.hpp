// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstdint>
// External proposed scheduler. The caller commits only after a real sweep.
struct GeCacheSweepClock {
 uint64_t last=0;
 constexpr bool due(uint64_t frame)const{return frame<last||frame-last>=64;}
 constexpr void swept(uint64_t frame){last=frame;}
};