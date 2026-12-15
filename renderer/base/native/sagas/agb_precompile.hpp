// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Startup builder and reference counts for the optional profile checks.
#include <cstddef>

namespace nimbus::sagas::agb::precompile {
inline constexpr bool kBootSetImplemented = true;    // plan step 6, 2026-11-10: the GBA layers never had a draw-state-dependent pipeline
// The whole set, the same on every device (AgbNativeLayers::prepare, agb_native_layers.cpp): background cell resolve, instanced
// object materials, object-window geometry, the fixed layer compositor; one shader module; and (2.2 GS ROWS-37) the same
// four again per fast row with the row's frame words folded (agb_native_layers_shader.h kAgbRows). Nothing else is ever created.
inline constexpr std::size_t kBootPipelines = 24;     // pipelines build_boot_set() creates: the generic four + four per fast row (2.2 GS ROWS-37: kAgbRows, 5 rows; agb_native_layers.cpp static_asserts it); checked against the boot log ("[pipes] LOCKED")
inline constexpr std::size_t kBootShaderModules = 1;  // shader modules build_boot_set() creates
// Creates the whole set. front_end: the GBA compositor (nimbus::sagas::AgbCompositor). Defined in native/sagas/agb_compositor.cpp.
void build_boot_set(void* front_end);
}  // namespace nimbus::sagas::agb::precompile
