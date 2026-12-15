// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// nimbus_agb_boot (AOT precompile, plan step 6): builds the GBA layers' WHOLE boot pipeline set on a real device through the
// registry's own entry (sagas::agb::precompile::build_boot_set), and proves it:
//   1. counts what was created (nimbus::pipes, the GBA front end's own counters) against agb_precompile.hpp;
//   2. locks (nimbus::pipes::lock()) and checks that a creation after the lock kills the process (a forked child that builds the
//      set a second time must die of SIGABRT);
//   3. --record DIR --fingerprint HEX: writes DIR/<GAME_ID>/boot-set.json for the two GBA games, the records the build gate
//      (tests/precompile_gate/verify_precompile.py) requires. HEX = verify_precompile.py RENDERER_BASE --fingerprint GBA.
// The set is the same on every device (four pipelines, one shader module: no draw state reaches a GBA pipeline).   exit 0 = all passed.
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>

#include "../../include/nimbus/pipeline_events.hpp"
#include "agb_compositor.h"
#include "agb_precompile.hpp"

namespace aurora::webgpu {wgpu::Device g_device;wgpu::Queue g_queue;wgpu::Instance g_instance;}   // g_instance: AgbNativeLayers::read_times / the compositor's frame dump wait on it (2.2 ROWS-37: the tool did not link without it)
static unsigned g_errors = 0;

int main(int argc, char** argv) {
  std::string record, fingerprint;
  for (int i = 1; i < argc; i++) {
    if (!std::strcmp(argv[i], "--record") && i + 1 < argc) record = argv[++i];
    else if (!std::strcmp(argv[i], "--fingerprint") && i + 1 < argc) fingerprint = argv[++i];
    else { std::fprintf(stderr, "usage: nimbus_agb_boot [--record DIR --fingerprint HEX]\n"); return 1; }
  }
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  const wgpu::InstanceFeatureName feature = wgpu::InstanceFeatureName::TimedWaitAny;
  const wgpu::InstanceDescriptor id{.requiredFeatureCount = 1, .requiredFeatures = &feature};
  auto instance = wgpu::CreateInstance(&id);
  aurora::webgpu::g_instance = instance;
  wgpu::Adapter adapter; const wgpu::RequestAdapterOptions options{.backendType = wgpu::BackendType::Vulkan};
  auto a = instance.RequestAdapter(&options, wgpu::CallbackMode::WaitAnyOnly, [&](wgpu::RequestAdapterStatus s, wgpu::Adapter v, wgpu::StringView msg) {
    if (s == wgpu::RequestAdapterStatus::Success) adapter = std::move(v); else std::fprintf(stderr, "adapter: %.*s\n", int(msg.length), msg.data); });
  instance.WaitAny(a, 5000000000); if (!adapter) return 3;
  wgpu::DeviceDescriptor dd;
  dd.SetUncapturedErrorCallback([](const wgpu::Device&, wgpu::ErrorType, wgpu::StringView msg) { g_errors++; std::fprintf(stderr, "GPU: %.*s\n", int(msg.length), msg.data); });
  auto d = adapter.RequestDevice(&dd, wgpu::CallbackMode::WaitAnyOnly, [](wgpu::RequestDeviceStatus s, wgpu::Device v, wgpu::StringView msg) {
    if (s == wgpu::RequestDeviceStatus::Success) aurora::webgpu::g_device = std::move(v); else std::fprintf(stderr, "device: %.*s\n", int(msg.length), msg.data); });
  instance.WaitAny(d, 5000000000); if (!aurora::webgpu::g_device) return 3;
  aurora::webgpu::g_queue = aurora::webgpu::g_device.GetQueue();
  wgpu::AdapterInfo info; adapter.GetInfo(&info);
  const std::string adapter_name(info.device.data, info.device.length);
  std::printf("GPU adapter: %s; backend=%u; type=%u\n", adapter_name.c_str(), unsigned(info.backendType), unsigned(info.adapterType));
  namespace np = nimbus::pipes; namespace pc = nimbus::sagas::agb::precompile; using Clock = std::chrono::steady_clock;
  int failed = 0;
  auto check = [&](bool ok, const char* what) { std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what); if (!ok) failed++; };
  {
    nimbus::sagas::AgbCompositor compositor;
    const uint64_t p0 = np::before_front(np::kAgb), m0 = np::modules_front(np::kAgb);
    const auto t0 = Clock::now();
    pc::build_boot_set(&compositor);
    const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    const uint64_t pipelines = np::before_front(np::kAgb) - p0, modules = np::modules_front(np::kAgb) - m0;
    std::printf("boot set: %llu pipelines, %llu shader modules in %.0f ms\n", static_cast<unsigned long long>(pipelines), static_cast<unsigned long long>(modules), ms);
    check(pipelines == pc::kBootPipelines && modules == pc::kBootShaderModules, "counts == agb_precompile.hpp");
    check(g_errors == 0, "no WebGPU error while building the set");
    np::lock();
    check(np::locked(), "boot lock set");
    {   // a creation after the lock must kill the process before it starts
      std::fflush(stdout); const pid_t pid = fork();
      if (pid == 0) { if (!std::freopen("/dev/null", "w", stderr)) _exit(99); nimbus::sagas::AgbCompositor second; pc::build_boot_set(&second); _exit(0); }
      int status = 0; waitpid(pid, &status, 0);
      check(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT, "after the lock, creating a pipeline or shader module aborts the process (child died of SIGABRT)");
    }
    if (!record.empty() && !failed) {
      if (fingerprint.size() != 64) { std::printf("FAIL  --record needs --fingerprint <sha256 hex>\n"); failed++; }
      else for (const char* game : {"AZJE70", "BDBE70"}) {
        std::error_code ec; std::filesystem::create_directories(record + "/" + game, ec);
        const std::string path = record + "/" + game + "/boot-set.json";
        if (FILE* f = std::fopen(path.c_str(), "w")) {
          std::fprintf(f, "{\n  \"format\": \"nimbus.boot-set.v1\",\n  \"game\": \"%s\",\n  \"console\": \"GBA\",\n  \"core\": \"native/sagas (agb)\",\n  \"pipelines\": %llu,\n  \"shader_modules\": %llu,\n"
                          "  \"locked\": true,\n  \"creations_after_lock\": 0,\n  \"creation_after_lock_aborts\": true,\n  \"adapter\": \"%s\",\n  \"recorded_by\": \"native/sagas/agb_boot.cpp\",\n  \"fingerprint\": \"%s\"\n}\n",
                       game, static_cast<unsigned long long>(pipelines), static_cast<unsigned long long>(modules), adapter_name.c_str(), fingerprint.c_str());
          std::fclose(f); std::printf("record written: %s\n", path.c_str());
        } else { std::printf("FAIL  cannot write %s\n", path.c_str()); failed++; }
      }
    }
  }
  std::printf("nimbus_agb_boot: %s\n", failed ? "FAILED" : "all checks passed");
  aurora::webgpu::g_queue = nullptr; aurora::webgpu::g_device = nullptr; adapter = nullptr; instance = nullptr;
  return failed ? 1 : 0;
}
