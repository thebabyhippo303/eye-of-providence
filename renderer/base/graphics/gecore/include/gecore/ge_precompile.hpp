// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Startup builder and reference counts for the optional profile checks.
#include <cstddef>

namespace nimbus::gecore::precompile {
inline constexpr std::size_t kBootPipelinesNPHG00087 = 205;
inline constexpr bool kBootSetImplemented = true;
inline constexpr std::size_t kBootPipelines = 146;    // 134 draw (26 by rule + 108 fast rows, 2.2 GS ROWS-37) + 12 utility (reference device class)
inline constexpr std::size_t kBootPipelinesNPJH50107 = 169;  // 146 + 23 NPJH50107 exact-row pipelines (literal; Team A GS re-record proves the boot set)
inline constexpr std::size_t kBootShaderModules = 8;  // uber, uber dual-source, display blit, reinterpret, stencil sync, scale blit, ID min/max, look
inline constexpr std::size_t kUtilityPipelines = 12;
// Creates the whole set on the creation pool. front_end: a nimbus::sagas::PspBootArgs (native/sagas/psp_graphics.hpp).
void build_boot_set(void* front_end);
// What build_boot_set() creates on the device of this front end.
void boot_counts(void* front_end, std::size_t* pipelines, std::size_t* shader_modules);
}  // namespace nimbus::gecore::precompile
