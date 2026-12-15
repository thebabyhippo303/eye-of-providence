// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// gscore_boot (AOT precompile, plan step 4): builds the PS2 core's WHOLE boot pipeline set on a real device, exactly as the game
// does (GsRenderer's constructor), and proves it:
//   1. counts what was created (nimbus::pipes, the PS2 front end's own counters) against the tables (gscore/gs_boot.hpp:
//      boot_draw_pipelines(caps) + boot_utility_pipelines(caps), boot_shader_modules(caps)) and against gs_precompile.hpp when the
//      device is of the reference class;
//   2. locks (nimbus::pipes::lock()) and checks that a creation after the lock kills the process (a forked child that constructs a
//      second renderer must die of SIGABRT);
//   2.1: builds the set a second time with the 2.1 shader texts (gs_precompile.hpp kGs21Shader games) and checks the counts for each applicable game;
//   3. --record DIR --fingerprint HEX: writes DIR/<GAME_ID>/boot-set.json for every PS2 game of gs_precompile.hpp kGameChoices, the records the build gate
//      (tests/precompile_gate/verify_precompile.py) requires. HEX = sha256 of the canonical tests/stutter_gate/fingerprint.py output.
// 4. (2.4) --game SLPS25499 [--record DIR --fingerprint HEX]: that game's OWN set (its kGameGs21 flags: rowset 3, gs_yyh_rows.hpp), counted against
//      gs_yyh_rows.hpp kBootPipelinesSLPS25499 on the reference class; --record writes DIR/SLPS25499/boot-set.json only, and HEX is
//      verify_precompile.py --fingerprint SLPS25499. A plain --record skips the games with their own key (kOwnKeyGames).
//   env: GECORE_BACKEND / GECORE_ADAPTER / GECORE_CACHE_DIR (the shared test device, graphics/gecore/tests/gecore_gpu_util.cpp);
//        GSCORE_NO_DYNAMIC_BLEND=1: the fixed blend table path on a device that has per-draw blend state.
// Prints the wall time of the boot set (the figure for "first launch" and "later launches").   exit 0 = all checks passed.
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>

#include "../../../include/nimbus/pipeline_events.hpp"
#include "../../gecore/tests/gecore_gpu_util.hpp"
#include "gscore/gs_boot.hpp"
#include "gscore/gs_precompile.hpp"
#include "gscore/gs_renderer.hpp"
#include "gscore/gs_yyh_rows.hpp"   // 2.4: kBootPipelinesSLPS25499

static constexpr const char* kOwnKeyGames[] = {"SLPS25499"};   // 2.4: games whose boot set and record have their own fingerprint key
static bool own_key(const std::string& id) { for (const char* g : kOwnKeyGames) if (id == g) return true; return false; }

int main(int argc, char** argv) {
  std::string record, fingerprint, game_only;
  for (int i = 1; i < argc; i++) {
    if (!std::strcmp(argv[i], "--record") && i + 1 < argc) record = argv[++i];
    else if (!std::strcmp(argv[i], "--fingerprint") && i + 1 < argc) fingerprint = argv[++i];
    else if (!std::strcmp(argv[i], "--game") && i + 1 < argc) game_only = argv[++i];
    else { std::fprintf(stderr, "usage: gscore_boot [--game SLPS25499] [--record DIR --fingerprint HEX]\n"); return 1; }
  }
  if (!game_only.empty() && !own_key(game_only)) { std::fprintf(stderr, "gscore_boot: --game is for a game with its own set (SLPS25499); the others share the plain run\n"); return 1; }
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  GpuCtx gpu; if (!gpu_open(gpu)) { std::fprintf(stderr, "no GPU\n"); return 3; }
  std::printf("GPU adapter: %s (%s), group %s\n", gpu.adapter_name.c_str(), gpu.driver.c_str(), gpu_group(gpu).c_str());
  namespace np = nimbus::pipes; namespace gs = nimbus::gscore; using Clock = std::chrono::steady_clock;
  const uint64_t p0 = np::before_front(np::kGs), m0 = np::modules_front(np::kGs);
  const auto t0 = Clock::now();
  auto r = std::make_unique<gs::GsRenderer>(gpu.device, gpu.queue);
  const double total_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
  const uint64_t pipelines = np::before_front(np::kGs) - p0, modules = np::modules_front(np::kGs) - m0;
  const gs::BootCaps caps = r->boot_caps();
  const size_t want_draw = gs::boot_draw_pipelines(caps), want_util = gs::boot_utility_pipelines(caps), want_p = want_draw + want_util, want_m = gs::boot_shader_modules(caps);
  const bool reference = caps.dynamic_blend && caps.dual && caps.stencil;
  int failed = 0;
  auto check = [&](bool ok, const char* what) { std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what); if (!ok) failed++; };
  std::printf("caps: per-draw blend state %s, dual-source blending %s, stencil %s (%s)\n", caps.dynamic_blend ? "yes" : "NO (fixed blend table + RMW rule)", caps.dual ? "yes" : "no",
              caps.stencil ? "yes" : "no", reference ? "the reference device class" : "not the reference class");
  std::printf("boot set: %llu pipelines (%u draw + %zu utility), %llu shader modules\n", static_cast<unsigned long long>(pipelines), r->boot_draw_pipelines(), want_util,
              static_cast<unsigned long long>(modules));
  std::printf("boot time: %.0f ms for the whole set (draw set %.0f ms on the creation pool, %u build threads)%s\n", total_ms, r->boot_ms(), np::build_threads(),
              std::getenv("GECORE_CACHE_DIR") ? "; blob cache on disk (GECORE_CACHE_DIR)" : "; no blob cache (every run is cold)");
  check(r->boot_draw_pipelines() == want_draw, "the draw set is the tables' set for this device (boot_draw_pipelines(caps))");
  check(pipelines == want_p, "pipelines created == the tables' count for this device");
  check(modules == want_m, "shader modules created == the tables' count for this device");
  if (reference) check(pipelines == gs::precompile::kBootPipelines && modules == gs::precompile::kBootShaderModules, "counts == gs_precompile.hpp (reference class)");
  check(gpu.errors == 0, "no WebGPU error while building the set");
  // Each registered combination needs its own validation. Keep the per-title
  // pass separate from the common shader-set record in the product format.
  for (const auto& choice : gs::precompile::kGameGs21) {
    if (!game_only.empty() || own_key(std::string(choice.id))) continue;
    const uint32_t g21 = choice.gs21;
    const std::string who(choice.id);
    if (g21) {
      const uint64_t p1 = np::before_front(np::kGs), m1 = np::modules_front(np::kGs); const auto e1 = gpu.errors;
      auto r21 = std::make_unique<gs::GsRenderer>(gpu.device, gpu.queue, g21);
      const uint64_t p21 = np::before_front(np::kGs) - p1, m21 = np::modules_front(np::kGs) - m1;
      std::printf("boot set with the 2.1 shader texts (%s): %llu pipelines (%u draw), %llu shader modules\n", who.c_str(), static_cast<unsigned long long>(p21), r21->boot_draw_pipelines(),
                  static_cast<unsigned long long>(m21));
      const gs::BootCaps caps21 = r21->boot_caps();
      const size_t draw21 = gs::boot_draw_pipelines(caps21);
      const size_t total21 = draw21 + gs::boot_utility_pipelines(caps21) + gs::precompile::native_effect_pipelines(g21);
      check(r21->boot_draw_pipelines() == draw21 && p21 == total21 && m21 == gs::boot_shader_modules(caps21), "the game flags build the declared per-game boot set, including native effects");
      check(gpu.errors == e1, "no WebGPU error while building the set with the 2.1 shader texts");
      r21.reset();
    }
  }
  uint64_t game_pipelines = 0, game_modules = 0; unsigned game_draw = 0; size_t game_util = 0;
  if (!game_only.empty()) {   // 2.4: the game's own set, built as the game builds it (its kGameGs21 flags)
    const uint32_t g = gs::precompile::game_gs21(game_only);
    const uint64_t pg = np::before_front(np::kGs), mg = np::modules_front(np::kGs); const auto eg = gpu.errors;
    auto rg = std::make_unique<gs::GsRenderer>(gpu.device, gpu.queue, g);
    game_pipelines = np::before_front(np::kGs) - pg; game_modules = np::modules_front(np::kGs) - mg;
    const gs::BootCaps cg = rg->boot_caps(); game_draw = rg->boot_draw_pipelines(); game_util = gs::boot_utility_pipelines(cg);
    const size_t want_g = gs::boot_draw_pipelines(cg) + game_util + gs::precompile::native_effect_pipelines(g);
    std::printf("%s's own set (flags 0x%x, rowset %u): %llu pipelines (%u draw), %llu shader modules\n", game_only.c_str(), g, unsigned(cg.rowset),
                static_cast<unsigned long long>(game_pipelines), game_draw, static_cast<unsigned long long>(game_modules));
    check(cg.rowset == 3, "the game's flags select its own rows (rowset 3)");
    check(game_draw == gs::boot_draw_pipelines(cg) && game_pipelines == want_g && game_modules == gs::boot_shader_modules(cg), "the game's own set is the tables' set for this device");
    if (reference) check(game_pipelines == gs::precompile::kBootPipelinesSLPS25499 && game_modules == gs::precompile::kBootShaderModulesSLPS25499, "counts == gs_yyh_rows.hpp (reference class)");   // 2.4: its own module count
    else check(false, "a game's own record is made on the reference device class (per-draw blend, dual source, stencil)");
    check(gpu.errors == eg, "no WebGPU error while building the game's own set");
    rg.reset();
  }
  np::lock();
  check(np::locked(), "boot lock set");
  {   // a creation after the lock must kill the process before it starts
    std::fflush(stdout); const pid_t pid = fork();
    if (pid == 0) { if (!std::freopen("/dev/null", "w", stderr)) _exit(99); gs::GsRenderer second(gpu.device, gpu.queue); _exit(0); }
    int status = 0; waitpid(pid, &status, 0);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT, "after the lock, creating a pipeline or shader module aborts the process (child died of SIGABRT)");
  }
  if (!record.empty()) check(reference, "only the reference device class can create records");
  if (!record.empty() && !failed) {
    if (fingerprint.size() != 64) { std::printf("FAIL  --record needs --fingerprint <sha256 hex>\n"); failed++; }
    else for (const gs::precompile::GameChoice& row : gs::precompile::kGameChoices) {   // 2.1: the table, not a literal list (SLUS21842, SLUS21442, SLUS21678; 2.2 SLES55605)
      const std::string game_s(row.id); const char* game = game_s.c_str();
      if (game_only.empty() ? own_key(game_s) : game_s != game_only) continue;   // 2.4: an own-key game is recorded only by its --game run, and that run records only it
      const bool own = !game_only.empty();
      std::error_code ec; std::filesystem::create_directories(record + "/" + game, ec);
      const std::string path = record + "/" + game + "/boot-set.json";
      if (FILE* f = std::fopen(path.c_str(), "w")) {
        const gs::precompile::GameChoice* choice = gs::precompile::game_choice(game);   // the game's own choices are part of its boot set
        if (!choice) { std::fclose(f); std::printf("FAIL  %s has no row in gs_precompile.hpp kGameChoices\n", game); failed++; continue; }
        std::fprintf(f, "{\n  \"format\": \"nimbus.boot-set.v1\",\n  \"game\": \"%s\",\n  \"console\": \"PS2\",\n  \"core\": \"graphics/gscore\",\n  \"pipelines\": %llu,\n  \"shader_modules\": %llu,\n"
                        "  \"draw_pipelines\": %u,\n  \"utility_pipelines\": %zu,\n  \"locked\": true,\n  \"creations_after_lock\": 0,\n  \"creation_after_lock_aborts\": true,\n"
                        "  \"stencil_rule\": \"%s\",\n"
                        "  \"per_draw_blend\": %s,\n  \"dual_source\": %s,\n  \"adapter\": \"%s\",\n  \"group\": \"%s\",\n  \"recorded_by\": \"graphics/gscore/tools/gscore_boot.cpp\",\n  \"fingerprint\": \"%s\"\n}\n",
                     game, static_cast<unsigned long long>(own ? game_pipelines : pipelines), static_cast<unsigned long long>(own ? game_modules : modules), own ? game_draw : r->boot_draw_pipelines(),
                     own ? game_util : want_util, gs::stencil_rule_name(choice->stencil),
                     caps.dynamic_blend ? "true" : "false", caps.dual ? "true" : "false", gpu.adapter_name.c_str(), gpu_group(gpu).c_str(), fingerprint.c_str());
        std::fclose(f); std::printf("record written: %s\n", path.c_str());
      } else { std::printf("FAIL  cannot write %s\n", path.c_str()); failed++; }
    }
  }
  std::printf("gscore_boot: %s\n", failed ? "FAILED" : "all checks passed");
  // release before the device goes away (and before any layer tears down its own globals)
  r.reset(); gpu.queue = nullptr; gpu.device = nullptr; gpu.adapter = nullptr; gpu.instance = nullptr;
  return failed ? 1 : 0;
}
