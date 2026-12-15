// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// gecore_boot (AOT precompile, plan step 3): builds the PSP core's WHOLE boot pipeline set on a real device, exactly as the game
// does (GeRenderer's constructor), and proves it:
//   1. counts what was created (nimbus::pipes) against the tables (ge_regs.hpp boot_draw_pipelines(caps) + the 12 utility pipelines,
//      7 or 8 shader modules) and against ge_precompile.hpp when the device is of the reference class;
//   2. locks (nimbus::pipes::lock()) and checks that a creation after the lock kills the process (a forked child that constructs a
//      second renderer must die of SIGABRT);
//   3. --record DIR --fingerprint HEX writes records for the shared set.
//      --game NPJH50107 or --game NPHG00087 selects the respective additional rows.
//   env: GECORE_BACKEND / GECORE_ADAPTER as the other tools; GECORE_CACHE_DIR=<dir>: Dawn's blob cache on disk (first run cold, second
//        warm); GECORE_NO_DYNAMIC_BLEND=1: the fixed blend table path on a device that has per-draw blend state.
// Prints the wall time of the boot set (the figure for "first launch" and "later launches").   exit 0 = all checks passed.
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>

#include "../../../include/nimbus/pipeline_events.hpp"
#include "../tests/gecore_gpu_util.hpp"
#include "gecore/ge_precompile.hpp"
#include "gecore/ge_renderer.hpp"
#include "gecore/ge_bleach_rows.hpp"   // FASTROWS --game profile (3.7)

int main(int argc, char** argv) {
#ifdef _WIN32
  SetErrorMode(SEM_FAILCRITICALERRORS|SEM_NOGPFAULTERRORBOX);
#ifdef _WRITE_ABORT_MSG
  _set_abort_behavior(0,_WRITE_ABORT_MSG|_CALL_REPORTFAULT);
#endif
#endif
  std::string record, fingerprint, game;bool abort_probe=false;
  for (int i = 1; i < argc; i++) {
    if (!std::strcmp(argv[i], "--record") && i + 1 < argc) record = argv[++i];
    else if (!std::strcmp(argv[i], "--fingerprint") && i + 1 < argc) fingerprint = argv[++i];
    else if (!std::strcmp(argv[i], "--game") && i + 1 < argc) game = argv[++i];
    else if(!std::strcmp(argv[i],"--abort-probe"))abort_probe=true;
    else { std::fprintf(stderr, "usage: gecore_boot [--record DIR --fingerprint HEX] [--game NPJH50107|NPHG00087]\n"); return 1; }
  }
  const bool gvg_rows = game == "NPJH50107" || game == "NPHG00087";   // FASTROWS (3.7): per-game exact-row boot set
  if (!game.empty() && !gvg_rows) { std::fprintf(stderr, "--game accepts NPJH50107 or NPHG00087\n"); return 1; }
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  GpuCtx gpu; if (!gpu_open(gpu)) { std::fprintf(stderr, "no GPU\n"); return 3; }
  std::printf("GPU adapter: %s (%s), group %s\n", gpu.adapter_name.c_str(), gpu.driver.c_str(), gpu_group(gpu).c_str());
  namespace np = nimbus::pipes; using Clock = std::chrono::steady_clock;
  if(abort_probe){np::lock();nimbus::gecore::GeRenderer forbidden(gpu.device,gpu.queue);return 99;}
  const uint64_t p0 = np::before_front(np::kGe), m0 = np::modules_front(np::kGe);
  const auto t0 = Clock::now();
  auto r = std::make_unique<nimbus::gecore::GeRenderer>(gpu.device, gpu.queue);
  if (gvg_rows) { nimbus::gecore::GeRenderOptions o = r->options(); o.row_set = &nimbus::gecore::fastrows::active_rows_for_game(game); o.row_class = nimbus::gecore::fastrows::kDesktop; r->set_options(o); }
  const double total_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
  const uint64_t pipelines = np::before_front(np::kGe) - p0, modules = np::modules_front(np::kGe) - m0;
  const nimbus::gecore::BootCaps caps{r->dynamic_blend(), r->dual_source()};
  const size_t row_count = game == "NPHG00087" ? nimbus::gecore::precompile::kBootPipelinesNPHG00087 : nimbus::gecore::precompile::kBootPipelinesNPJH50107;
  const size_t want_draw = gvg_rows ? row_count - nimbus::gecore::precompile::kUtilityPipelines : nimbus::gecore::boot_draw_pipelines(caps), want_p = want_draw + nimbus::gecore::precompile::kUtilityPipelines, want_m = caps.dual ? 8 : 7;
  const bool reference = caps.dynamic_blend && caps.dual;
  int failed = 0;
  auto check = [&](bool ok, const char* what) { std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what); if (!ok) failed++; };
  std::printf("caps: per-draw blend state %s, dual-source blending %s (%s)\n", caps.dynamic_blend ? "yes" : "NO (fixed blend table + RMW rule)", caps.dual ? "yes" : "no",
              reference ? "the reference device class" : "not the reference class");
  std::printf("boot set: %llu pipelines (%zu draw + %zu utility), %llu shader modules\n", static_cast<unsigned long long>(pipelines), r->boot_draw_pipelines(),
              nimbus::gecore::precompile::kUtilityPipelines, static_cast<unsigned long long>(modules));
  std::printf("boot time: %.0f ms for the whole set (draw set %.0f ms on the creation pool, %u build threads)%s\n", total_ms, r->boot_ms(), np::build_threads(),
              std::getenv("GECORE_CACHE_DIR") ? "; blob cache on disk (GECORE_CACHE_DIR)" : "; no blob cache (every run is cold)");
  check(r->boot_draw_pipelines() == want_draw, "the draw set is the tables' set for this device (boot_draw_pipelines(caps))");
  check(pipelines == want_p, "pipelines created == the tables' count for this device");
  check(modules == want_m, "shader modules created == 7 (8 with dual source)");
  if (reference && !gvg_rows) check(pipelines == nimbus::gecore::precompile::kBootPipelines && modules == nimbus::gecore::precompile::kBootShaderModules, "counts == ge_precompile.hpp (reference class)");
  if (reference && gvg_rows) check(pipelines == row_count && modules == nimbus::gecore::precompile::kBootShaderModules, "counts match the selected handheld row set (reference class)");
  check(gpu.errors == 0, "no WebGPU error while building the set");
  np::lock();
  check(np::locked(), "boot lock set");
  { // Exercise the real renderer creation entry point in an isolated child.
#ifdef _WIN32
    char exe[MAX_PATH]={},temp[MAX_PATH]={},path[MAX_PATH]={};GetModuleFileNameA(nullptr,exe,MAX_PATH);GetTempPathA(MAX_PATH,temp);GetTempFileNameA(temp,"ngb",0,path);
    SECURITY_ATTRIBUTES sa{sizeof(sa),nullptr,TRUE};HANDLE output=CreateFileA(path,GENERIC_READ|GENERIC_WRITE,FILE_SHARE_READ,&sa,CREATE_ALWAYS,FILE_ATTRIBUTE_TEMPORARY,nullptr);
    HANDLE input=CreateFileA("NUL",GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE,&sa,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
    STARTUPINFOA si{};si.cb=sizeof(si);si.dwFlags=STARTF_USESTDHANDLES;si.hStdOutput=si.hStdError=output;si.hStdInput=input;PROCESS_INFORMATION pi{};
    std::string command="\""+std::string(exe)+"\" --abort-probe";DWORD code=0;bool aborted=false;
    if(output!=INVALID_HANDLE_VALUE&&input!=INVALID_HANDLE_VALUE&&CreateProcessA(nullptr,command.data(),nullptr,nullptr,TRUE,CREATE_NO_WINDOW,nullptr,nullptr,&si,&pi)){
      const auto wait=WaitForSingleObject(pi.hProcess,60000);if(wait==WAIT_TIMEOUT){TerminateProcess(pi.hProcess,98);WaitForSingleObject(pi.hProcess,5000);}GetExitCodeProcess(pi.hProcess,&code);
      CloseHandle(pi.hThread);CloseHandle(pi.hProcess);SetFilePointer(output,0,nullptr,FILE_BEGIN);char log[16384]={};DWORD n=0;ReadFile(output,log,sizeof(log)-1,&n,nullptr);
      aborted=wait==WAIT_OBJECT_0&&code==3&&std::strstr(log,"[pipes] FATAL:")&&std::strstr(log,"creation after the boot lock");
      std::printf("lock probe: exit %lu, actual fatal-lock diagnostic %s\n",static_cast<unsigned long>(code),std::strstr(log,"[pipes] FATAL:")?"yes":"NO");
    }
    if(output!=INVALID_HANDLE_VALUE)CloseHandle(output);if(input!=INVALID_HANDLE_VALUE)CloseHandle(input);DeleteFileA(path);
    check(aborted,"after the lock, renderer creation invokes abort (native Windows child exit3 and fatal-lock diagnostic)");
#else
    std::fflush(stdout);const pid_t pid=fork();if(pid==0){if(!std::freopen("/dev/null","w",stderr))_exit(99);nimbus::gecore::GeRenderer second(gpu.device,gpu.queue);_exit(0);}
    int status=0;waitpid(pid,&status,0);check(WIFSIGNALED(status)&&WTERMSIG(status)==SIGABRT,"after the lock, creating a pipeline or shader module aborts the process (child died of SIGABRT)");
#endif
  }
  if (!record.empty() && !failed) {
    if (fingerprint.size() != 64) { std::printf("FAIL  --record needs --fingerprint <sha256 hex>\n"); failed++; }
    else for (const char* game : gvg_rows ? std::initializer_list<const char*>{game.c_str()} : std::initializer_list<const char*>{"ULUS10537", "ULUS10234", "ULUS10081", "UCES00422"}) {
      std::error_code ec; std::filesystem::create_directories(record + "/" + game, ec);
      const std::string path = record + "/" + game + "/boot-set.json";
      if (FILE* f = std::fopen(path.c_str(), "wb")) {
        std::fprintf(f, "{\n  \"format\": \"nimbus.boot-set.v1\",\n  \"game\": \"%s\",\n  \"console\": \"PSP\",\n  \"core\": \"graphics/gecore\",\n  \"pipelines\": %llu,\n  \"shader_modules\": %llu,\n"
                        "  \"draw_pipelines\": %zu,\n  \"utility_pipelines\": %zu,\n  \"locked\": true,\n  \"creations_after_lock\": 0,\n  \"creation_after_lock_aborts\": true,\n"
                        "  \"per_draw_blend\": %s,\n  \"dual_source\": %s,\n  \"adapter\": \"%s\",\n  \"group\": \"%s\",\n  \"recorded_by\": \"graphics/gecore/tools/gecore_boot.cpp\",\n  \"fingerprint\": \"%s\"\n}\n",
                     game, static_cast<unsigned long long>(pipelines), static_cast<unsigned long long>(modules), r->boot_draw_pipelines(), nimbus::gecore::precompile::kUtilityPipelines,
                     caps.dynamic_blend ? "true" : "false", caps.dual ? "true" : "false", gpu.adapter_name.c_str(), gpu_group(gpu).c_str(), fingerprint.c_str());
        std::fclose(f); std::printf("record written: %s\n", path.c_str());
      } else { std::printf("FAIL  cannot write %s\n", path.c_str()); failed++; }
    }
  }
  std::printf("gecore_boot: %s\n", failed ? "FAILED" : "all checks passed");
  // release before the device goes away (and before any layer tears down its own globals)
  r.reset(); gpu.queue = nullptr; gpu.device = nullptr; gpu.adapter = nullptr; gpu.instance = nullptr;
  return failed ? 1 : 0;
}
