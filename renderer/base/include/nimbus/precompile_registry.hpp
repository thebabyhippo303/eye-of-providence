// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Console startup does not depend on a title registry. Named profiles can opt
// into a checked warm-up and a pipeline lock after initialization.
#include <array>
#include <cstddef>
#include <string_view>

#include "../../graphics/gecore/include/gecore/ge_precompile.hpp"
#include "../../graphics/gscore/include/gscore/gs_precompile.hpp"
#include "../../graphics/gxcore/include/nimbus/gxcore/precompile.hpp"
#include "../../native/sagas/agb_precompile.hpp"

namespace nimbus::precompile {

enum class Console : unsigned char { GameCube = 0, GBA = 1, PSP = 2, PS2 = 3 };
inline constexpr std::size_t kConsoles = 4;

// One console core's boot set, as the core declares it.
struct BootSet {
  Console console;
  unsigned front;                   // the core's front end in nimbus::pipes (pipeline_events.hpp Front; asserted equal in precompile_registry.cpp):
                                    // its builder is checked against this front end's own creation counts
  std::string_view core;            // source directory of the core, for messages
  bool implemented;                 // the complete boot builder has landed
  std::size_t pipelines;            // pipelines it creates at boot
  std::size_t shader_modules;       // shader modules it creates at boot
  void (*build)(void* front_end);   // the builder (must be defined by the core: an undefined one fails the link)
  // What the builder creates on the device the front end runs on (the set can depend on device capabilities: PSP without per-draw
  // blend state bakes a blend table). nullptr: the two counts above on every device.
  void (*counts)(void* front_end, std::size_t* pipelines, std::size_t* shader_modules);
};
inline constexpr std::array<BootSet, kConsoles> kBootSets{{
    {Console::GameCube, 0u, "graphics/gxcore", gxcore::precompile::kBootSetImplemented, gxcore::precompile::kBootPipelines,
     gxcore::precompile::kBootShaderModules, nullptr, nullptr},
    {Console::GBA, 3u, "native/sagas (agb)", sagas::agb::precompile::kBootSetImplemented, sagas::agb::precompile::kBootPipelines,
     sagas::agb::precompile::kBootShaderModules, &sagas::agb::precompile::build_boot_set, nullptr},
    {Console::PSP, 1u, "graphics/gecore", gecore::precompile::kBootSetImplemented, gecore::precompile::kBootPipelines,
     gecore::precompile::kBootShaderModules, &gecore::precompile::build_boot_set, &gecore::precompile::boot_counts},
    {Console::PS2, 2u, "graphics/gscore", gscore::precompile::kBootSetImplemented, gscore::precompile::kBootPipelines,
     gscore::precompile::kBootShaderModules, &gscore::precompile::build_boot_set, &gscore::precompile::boot_counts},
}};
constexpr const BootSet& boot_set(Console c) { return kBootSets[static_cast<std::size_t>(c)]; }
static_assert(boot_set(Console::GameCube).console == Console::GameCube && boot_set(Console::GBA).console == Console::GBA &&
                  boot_set(Console::PSP).console == Console::PSP && boot_set(Console::PS2).console == Console::PS2,
              "AOT precompile registry: kBootSets must be indexed by Console");

constexpr bool locked_console(Console c) {
  return boot_set(c).implemented && boot_set(c).build != nullptr;
}

struct Game {
  std::string_view id;      // the game's product id, as the launcher and the hosts use it
  std::string_view title;
  Console console;
};

#if EOP_NIMBUS_PROFILES
#include "../../profiles/nimbus_profiles.hpp"
#else
inline constexpr std::array<Game, 0> kAllGames{};
#endif

constexpr bool valid_profiles() {
  for (std::size_t i = 0; i < kAllGames.size(); ++i) {
    const Game& game = kAllGames[i];
    if (game.id.empty()) return false;
    for (std::size_t j = 0; j < i; ++j)
      if (game.id == kAllGames[j].id) return false;
    const auto& set = boot_set(game.console);
    if (set.implemented && (!set.build || !set.pipelines || !set.shader_modules)) return false;
  }
  return true;
}
static_assert(valid_profiles(), "Check the optional profile IDs and console builders");

const Game* find_game(std::string_view id);
bool locks(std::string_view id);
// The caller identifies the console even when no profile ID was supplied.
// The front-end argument must match that console's builder.
void build_boot_set_for(Console console, std::string_view id, void* front_end);
void write_boot_record();

}  // namespace nimbus::precompile
