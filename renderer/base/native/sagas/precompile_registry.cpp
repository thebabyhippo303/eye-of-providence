// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// Console startup and optional profile validation.
#include "../../include/nimbus/precompile_registry.hpp"
#include "../../include/nimbus/dev_env.hpp"   // 2.2 NOPROF: dev / capture / profiling switches, NULL in a final release renderer

#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>

#include "../../include/nimbus/pipeline_events.hpp"

namespace nimbus::precompile {

static_assert(boot_set(Console::GameCube).front == nimbus::pipes::kAurora && boot_set(Console::GBA).front == nimbus::pipes::kAgb &&
                  boot_set(Console::PSP).front == nimbus::pipes::kGe && boot_set(Console::PS2).front == nimbus::pipes::kGs,
              "AOT precompile registry: BootSet::front must name the core's front end in nimbus::pipes");

namespace {
// What build_boot_set_for() built in this session (for write_boot_record).
struct Built { const Game* game = nullptr; std::uint64_t pipelines = 0, modules = 0; std::size_t want_p = 0, want_m = 0, ref_p = 0, ref_m = 0; } g_built;
const char* console_name(Console c) { return c == Console::GameCube ? "GC" : c == Console::GBA ? "GBA" : c == Console::PSP ? "PSP" : "PS2"; }
}  // namespace

const Game* find_game(std::string_view id) {
  for (const Game& g : kAllGames)
    if (g.id == id) return &g;
  return nullptr;
}

bool locks(std::string_view id) {
  const Game* g = find_game(id);
  return g && locked_console(g->console) && boot_set(g->console).build;
}

void build_boot_set_for(Console console, std::string_view id, void* front_end) {
  const BootSet& s = boot_set(console);
  const Game* g = find_game(id);
  g_built = {};
  if (!s.build) return;
  // Use the host's actual front end for an unregistered title. Only a matching
  // named profile supplies a reference count or participates in release records.
  if (!g || g->console != console) {
    s.build(front_end);
    return;
  }
  // This front end's own counts: the other front ends (shared post-processing, the GameCube side) build on other threads meanwhile.
  const std::uint64_t p0 = nimbus::pipes::before_front(s.front), m0 = nimbus::pipes::modules_front(s.front);
  s.build(front_end);
  const std::uint64_t p = nimbus::pipes::before_front(s.front) - p0, m = nimbus::pipes::modules_front(s.front) - m0;
  std::size_t want_p = s.pipelines, want_m = s.shader_modules;
  if (s.counts) s.counts(front_end, &want_p, &want_m);   // the set of the device this front end runs on
  std::fprintf(stderr, "[precompile] %.*s (%.*s): boot set built: %" PRIu64 " pipelines (this device's set: %zu; reference class: %zu), %" PRIu64 " shader modules (%zu; reference %zu)\n",
               int(g->id.size()), g->id.data(), int(s.core.size()), s.core.data(), p, want_p, s.pipelines, m, want_m, s.shader_modules);
  g_built = Built{g, p, m, want_p, want_m, s.pipelines, s.shader_modules};
  if (p != want_p || m != want_m) {
    std::fprintf(stderr, "[precompile] FATAL: the boot set built for %.*s does not match its declared counts: the builder and its header disagree. Aborting.\n",
                 int(g->id.size()), g->id.data());
    std::fflush(stderr);
    std::abort();
  }
}

void write_boot_record() {
  const char* dir = NIMBUS_DEVENV("NIMBUS_BOOT_RECORD_DIR");
  if (!dir || !*dir) return;
  const char* fp = NIMBUS_DEVENV("NIMBUS_BOOT_RECORD_FINGERPRINT");
  const Built& b = g_built;
  auto refuse = [](const char* why) { std::fprintf(stderr, "[precompile] boot record NOT written: %s\n", why); };
  if (!b.game) return;
  if (!fp || std::strlen(fp) != 64) return refuse("NIMBUS_BOOT_RECORD_FINGERPRINT is not a sha256 hex value");
  if (!nimbus::pipes::locked()) return refuse("the boot lock was never set");
  std::uint64_t after = 0, async = 0; double ms = 0, mx = 0; nimbus::pipes::miss_totals(after, async, ms, mx);
  if (after) return refuse("pipelines were created after the gate");
  const std::uint64_t ref_p = b.game->id == "SLPS25499" ? gscore::precompile::kBootPipelinesSLPS25499 : b.game->id == "NPHG00087" ? gecore::precompile::kBootPipelinesNPHG00087 : (b.game->console == Console::PSP && b.game->id == "NPJH50107") ? gecore::precompile::kBootPipelinesNPJH50107 : b.ref_p;   // FASTROWS (3.7) per-game set
  const std::uint64_t ref_m = b.game->id == "SLPS25499" ? gscore::precompile::kBootShaderModulesSLPS25499 : b.ref_m;   // 2.4: YYH's own set has its own module count (no stencil)
  if (b.pipelines != ref_p || b.modules != ref_m) return refuse("this device is not of the reference class (its set differs from the declared counts): record on a device with per-draw blend state");
  const BootSet& s = boot_set(b.game->console);
  const std::string id(b.game->id), folder = std::string(dir) + "/" + id, path = folder + "/boot-set.json";
  std::error_code ec; std::filesystem::create_directories(folder, ec);
  FILE* f = std::fopen(path.c_str(), "w");
  if (!f) return refuse("the record file could not be created");
  const char* note = NIMBUS_DEVENV("NIMBUS_BOOT_RECORD_NOTE");
  std::string choices;   // PS2: the game's own choices, as data in its boot set (gscore/gs_precompile.hpp kGameChoices)
  if (b.game->console == Console::PS2) { const auto* c = gscore::precompile::game_choice(b.game->id); if (!c) return refuse("the PS2 game has no row in kGameChoices");
    choices = std::string("  \"stencil_rule\": \"") + gscore::stencil_rule_name(c->stencil) + "\",\n"; }
  std::fprintf(f, "{\n  \"format\": \"nimbus.boot-set.v1\",\n  \"game\": \"%s\",\n  \"console\": \"%s\",\n  \"core\": \"%.*s\",\n  \"pipelines\": %" PRIu64 ",\n  \"shader_modules\": %" PRIu64 ",\n"
                  "  \"locked\": true,\n  \"creations_after_lock\": 0,\n  \"creation_after_lock_aborts\": true,\n  \"all_pipelines_at_lock\": %" PRIu64 ",\n  \"all_shader_modules_at_lock\": %" PRIu64 ",\n"
                  "%s  \"note\": \"%s\",\n  \"recorded_by\": \"native/sagas/precompile_registry.cpp (a real session of the game)\",\n  \"fingerprint\": \"%s\"\n}\n",
               id.c_str(), console_name(b.game->console), int(s.core.size()), s.core.data(), b.pipelines, b.modules, nimbus::pipes::before_total(), nimbus::pipes::modules_total(),
               choices.c_str(), note ? note : "", fp);
  std::fclose(f);
  std::fprintf(stderr, "[precompile] boot record written: %s (%" PRIu64 " pipelines, %" PRIu64 " shader modules, lock on, 0 after)\n", path.c_str(), b.pipelines, b.modules);
}

}  // namespace nimbus::precompile
