// SPDX-License-Identifier: GPL-3.0-only
// Exercise the registry's dispatch boundary without a device or a title.
#include "../include/nimbus/precompile_registry.hpp"
#include "../native/sagas/input_map.hpp"
#include <cstdio>
#include <cstdlib>
#include <string_view>

using nimbus::precompile::Console;
using nimbus::sagas::input::System;

namespace {
struct Probe {
  Console observed = Console::GameCube;
  unsigned calls = 0;
};
void record(void* context, Console c) {
  auto& probe = *static_cast<Probe*>(context);
  ++probe.calls;
  probe.observed = c;
}
}  // namespace

// Each front end normally creates pipelines. Record dispatch instead.
namespace nimbus::gecore::precompile {
void build_boot_set(void* p) { record(p, Console::PSP); }
void boot_counts(void*, std::size_t*, std::size_t*) { std::abort(); }
}
namespace nimbus::gscore::precompile {
void build_boot_set(void* p) { record(p, Console::PS2); }
void boot_counts(void*, std::size_t*, std::size_t*) { std::abort(); }
}
namespace nimbus::sagas::agb::precompile {
void build_boot_set(void* p) { record(p, Console::GBA); }
}

int main() {
  namespace boot = nimbus::precompile;
  namespace input = nimbus::sagas::input;
  namespace gs = nimbus::gscore;
  static_assert(gs::precompile::stencil_for("") == gs::StencilRule::Keep);
  static_assert(gs::precompile::game_gs21("untitled") == gs::precompile::kGs21None);
#if !EOP_NIMBUS_PROFILES
  static_assert(boot::kAllGames.empty());
#endif
  struct Case { const char* name; System system; Console console; unsigned calls; };
  const Case cases[] = {
    {"gc", System::GC, Console::GameCube, 0}, {"gba", System::GBA, Console::GBA, 1},
    {"psp", System::PSP, Console::PSP, 1}, {"ps2", System::PS2, Console::PS2, 1},
  };
  for (const Case& c : cases) {
    if (setenv("EOP_CONSOLE", c.name, 1) != 0) return 1;
    if (input::system_of(nullptr) != c.system) return 2;
    for (const char* id : {"", "untitled"}) {
      if (input::system_of(id) != c.system || boot::find_game(id) || boot::locks(id)) return 3;
      Probe probe;
      boot::build_boot_set_for(c.console, id, &probe);
      if (probe.calls != c.calls || probe.observed != c.console) return 4;
    }
  }
  if (unsetenv("EOP_CONSOLE") != 0 || input::system_of("") != System::GC) return 5;
  for (const auto& game : boot::kAllGames)
    if (!boot::find_game(game.id) || boot::locks(game.id) != boot::locked_console(game.console)) return 6;
  std::puts("All four front ends accept empty and unregistered IDs.");
}
