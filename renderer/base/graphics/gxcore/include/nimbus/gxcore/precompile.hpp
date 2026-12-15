// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// The GX front end creates pipelines on demand.
#include <cstddef>

namespace nimbus::gxcore::precompile {
inline constexpr bool kBootSetImplemented = false;
inline constexpr std::size_t kBootPipelines = 0;      // pipelines build_boot_set() creates; checked against the boot log ("[pipes] LOCKED")
inline constexpr std::size_t kBootShaderModules = 0;  // shader modules build_boot_set() creates
// Creates the whole set on the creation pool. front_end: the core's renderer object. Defined by the core (plan step 5).
void build_boot_set(void* front_end);
}  // namespace nimbus::gxcore::precompile
