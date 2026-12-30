// Live Real-Time Asynchronous AI Texture Upscaling Dispatcher (APIS Scout V2.1 / APIS Worker V2)
// Runs pipeline compilation, weight upload, CPU texture decoding, specular-alpha detection, conditioning,
// GPU compute (with micro-chunk pacing on mobile/iGPU), and readback on a dedicated background thread
// owning its own secondary wgpu::Instance / Device / Queue. The main render thread draws 1x immediately
// and swaps in finished 4x RGBA8 textures only after completion.
#include "ai_upscale.hpp"
#include "../webgpu/gpu.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(__ANDROID__)
#include <android/log.h>
#elif defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__linux__)
#include <dlfcn.h>
#include <unistd.h>
#endif

namespace aurora::gfx::ai_upscale {
namespace {

std::atomic<uint8_t> g_mode{uint8_t(AiMode::Off)};
std::atomic<bool> g_hd_pack_loaded{false};
std::atomic<uint64_t> g_generation{1};

constexpr size_t kMaxPendingItems = 1024u;
#if defined(__ANDROID__)
constexpr size_t kMaxPendingBytes = 16u * 1024u * 1024u;
constexpr size_t kMaxCompletedBytes = 32u * 1024u * 1024u;
#else
constexpr size_t kMaxPendingBytes = 48u * 1024u * 1024u;
constexpr size_t kMaxCompletedBytes = 96u * 1024u * 1024u;
#endif

std::mutex g_q_mtx;
std::condition_variable g_q_cv;
std::deque<AsyncRequest> g_pending;
size_t g_pending_bytes = 0;
std::deque<AsyncResult> g_completed;
size_t g_completed_bytes = 0;
bool g_stop = false;
bool g_thread_started = false;
std::atomic<uint8_t> g_warm_target{uint8_t(AiMode::Off)};
std::thread g_worker_thread;

// Dedicated secondary WebGPU context owned exclusively by g_worker_thread.
wgpu::Instance g_bg_instance;
wgpu::Adapter g_bg_adapter;
wgpu::Device g_bg_device;
wgpu::Queue g_bg_queue;
bool g_bg_device_tried = false;
bool g_bg_is_igpu = false;

scout_v21::Upscaler g_bg_scout;
bool g_bg_scout_tried = false;
worker_v2_rt::Upscaler g_bg_worker;
bool g_bg_worker_tried = false;

void ai_log(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
#if defined(__ANDROID__)
  __android_log_vprint(ANDROID_LOG_INFO, "EoP-AI", fmt, ap);
#else
  std::vfprintf(stderr, fmt, ap);
  std::fputc('\n', stderr);
#endif
  va_end(ap);
}

bool file_readable(const std::string& p) {
  if (p.empty()) return false;
  std::ifstream f(p, std::ios::binary);
  return f.good();
}

std::vector<std::filesystem::path> module_search_dirs() {
  std::vector<std::filesystem::path> dirs;
#if defined(_WIN32)
  HMODULE hm = nullptr;
  if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                         reinterpret_cast<LPCSTR>(&module_search_dirs), &hm) && hm) {
    char buf[4096]{};
    if (GetModuleFileNameA(hm, buf, sizeof(buf) - 1) > 0) {
      dirs.push_back(std::filesystem::path(buf).parent_path());
    }
  }
  char exe[4096]{};
  if (GetModuleFileNameA(nullptr, exe, sizeof(exe) - 1) > 0) {
    dirs.push_back(std::filesystem::path(exe).parent_path());
  }
#elif defined(__linux__) && !defined(__ANDROID__)
  Dl_info dli{};
  if (dladdr(reinterpret_cast<const void*>(&module_search_dirs), &dli) && dli.dli_fname && *dli.dli_fname) {
    dirs.push_back(std::filesystem::path(dli.dli_fname).parent_path());
  }
  char exe[4096]{};
  const ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
  if (n > 0) {
    exe[n] = '\0';
    dirs.push_back(std::filesystem::path(exe).parent_path());
  }
#endif
  return dirs;
}

std::string find_external_weights(const char* env_name, const char* filename) {
  if (env_name) {
    if (const char* p = std::getenv(env_name); p && *p && file_readable(p)) return std::string(p);
  }
#if defined(__ANDROID__)
  std::string pkg;
  if (std::ifstream cmd("/proc/self/cmdline", std::ios::binary); cmd.good()) {
    std::getline(cmd, pkg, '\0');
  }
  std::vector<std::string> cands;
  if (!pkg.empty()) {
    cands.push_back("/storage/emulated/0/Android/data/" + pkg + "/files/" + filename);
    cands.push_back("/sdcard/Android/data/" + pkg + "/files/" + filename);
  }
  cands.push_back(std::string("/storage/emulated/0/Download/") + filename);
  cands.push_back(std::string("/sdcard/Download/") + filename);
  cands.push_back(std::string("/data/local/tmp/") + filename);
  cands.push_back(std::string(filename));
  for (const auto& c : cands) {
    if (file_readable(c)) return c;
  }
  return {};
#else
  for (const auto& dir : module_search_dirs()) {
    if (dir.empty()) continue;
    for (const auto& cand : {dir / filename, dir / "ai" / filename, dir.parent_path() / "share" / "eop" / filename}) {
      const std::string s = cand.string();
      if (file_readable(s)) return s;
    }
  }
  if (file_readable(filename)) return std::string(filename);
  return {};
#endif
}

bool has_embedded_scout() { return embedded_scout_weights_data() != nullptr && embedded_scout_weights_size() >= 64u; }
bool has_embedded_worker() { return embedded_worker_weights_data() != nullptr && embedded_worker_weights_size() >= 64u; }

size_t req_bytes(const AsyncRequest& r) { return r.rgba.size() + r.partner_rgba.size() + r.payload_bytes; }
size_t res_bytes(const AsyncResult& r) { return r.rgba_4x.size() + r.partner_rgba_4x.size(); }

uint32_t pace_yield_us_for_device(double last_job_ms = 0.0) {
  static const int32_t env_pace = [] {
    if (const char* e = std::getenv("EOP_AI_PACE_US"); e && *e) {
      return int32_t(std::clamp<long>(std::strtol(e, nullptr, 10), 0, 50000));
    }
    return int32_t(-1);
  }();
  if (env_pace >= 0) return uint32_t(env_pace);
#if defined(__ANDROID__)
  (void)last_job_ms;
  return 6000u;  // mobile single-queue GPUs (e.g. Adreno 650): interleave 60 FPS game frames between compute chunks
#else
  if (g_bg_is_igpu) return 2000u;
  return (last_job_ms > 2.0) ? 1500u : 0u;
#endif
}

#if defined(_WIN32) && defined(WEBGPU_DAWN) && defined(AURORA_DAWN_C_ABI_ONLY)
struct NimbusDawnInstanceDescriptor {
  WGPUChainedStruct chain;
  uint32_t pathCount;
  const char* const* paths;
  void* platform;
  uint32_t validation;
  bool capture;
  WGPULoggingCallbackInfo logging;
};
static_assert(sizeof(NimbusDawnInstanceDescriptor) == 80, "Pinned Windows MSVC Dawn descriptor ABI changed");
static_assert(offsetof(NimbusDawnInstanceDescriptor, paths) == 24 &&
              offsetof(NimbusDawnInstanceDescriptor, validation) == 40 &&
              offsetof(NimbusDawnInstanceDescriptor, logging) == 48,
              "Pinned Dawn descriptor offsets changed");
#endif

bool ensure_bg_device() {
  if (g_bg_device && g_bg_queue && g_bg_instance) return true;
  if (g_bg_device_tried) return false;
  g_bg_device_tried = true;

  const std::array req_inst{wgpu::InstanceFeatureName::TimedWaitAny};
  wgpu::InstanceDescriptor idesc{};
  idesc.requiredFeatureCount = req_inst.size();
  idesc.requiredFeatures = req_inst.data();
#if defined(_WIN32) && defined(WEBGPU_DAWN) && defined(AURORA_DAWN_C_ABI_ONLY)
  char systemDir[MAX_PATH]{};
  std::string systemPath;
  const char* systemPaths[1]{};
  NimbusDawnInstanceDescriptor nativeDesc{};
  const UINT systemLength = GetSystemDirectoryA(systemDir, MAX_PATH);
  if (systemLength > 0 && systemLength < MAX_PATH) {
    systemPath = std::string(systemDir) + "\\";
    systemPaths[0] = systemPath.c_str();
    nativeDesc.chain.next = nullptr;
    nativeDesc.chain.sType = WGPUSType_DawnInstanceDescriptor;
    nativeDesc.pathCount = 1;
    nativeDesc.paths = systemPaths;
    nativeDesc.validation = 2;  // dawn::native::BackendValidationLevel::Disabled
    idesc.nextInChain = reinterpret_cast<const wgpu::ChainedStruct*>(&nativeDesc);
  }
#endif
  g_bg_instance = wgpu::CreateInstance(&idesc);
  if (!g_bg_instance) {
    ai_log("[ai-upscale] background wgpu::CreateInstance failed");
    return false;
  }

  static const char* const kAdapterToggles[] = {"allow_unsafe_apis", "vulkan_enable_f16_on_nvidia"};
  wgpu::DawnTogglesDescriptor adapter_toggles{};
  adapter_toggles.enabledToggleCount = 2;
  adapter_toggles.enabledToggles = kAdapterToggles;

  auto request_adapter = [&](wgpu::BackendType bt) -> wgpu::Adapter {
    wgpu::RequestAdapterOptions opts{};
    opts.nextInChain = &adapter_toggles;
    opts.powerPreference = wgpu::PowerPreference::HighPerformance;
    opts.backendType = bt;
    wgpu::Adapter out_ad;
    wgpu::RequestAdapterStatus st = wgpu::RequestAdapterStatus::Error;
    g_bg_instance.WaitAny(
        g_bg_instance.RequestAdapter(&opts, wgpu::CallbackMode::WaitAnyOnly,
                                     [&](wgpu::RequestAdapterStatus s, wgpu::Adapter a, wgpu::StringView) {
                                       st = s;
                                       out_ad = std::move(a);
                                     }),
        UINT64_MAX);
    return (st == wgpu::RequestAdapterStatus::Success && out_ad) ? out_ad : wgpu::Adapter{};
  };

  wgpu::BackendType preferred = webgpu::g_backendType;
  if (preferred == wgpu::BackendType::Null || preferred == wgpu::BackendType::Undefined) {
    preferred = wgpu::BackendType::Vulkan;
  }
  g_bg_adapter = request_adapter(preferred);
  if (!g_bg_adapter && preferred != wgpu::BackendType::Undefined) {
    g_bg_adapter = request_adapter(wgpu::BackendType::Undefined);
  }
  if (!g_bg_adapter) {
    ai_log("[ai-upscale] background RequestAdapter failed");
    return false;
  }

  wgpu::AdapterInfo info{};
  g_bg_adapter.GetInfo(&info);
  g_bg_is_igpu = (info.adapterType != wgpu::AdapterType::DiscreteGPU);

  wgpu::Limits supported{};
  g_bg_adapter.GetLimits(&supported);
  wgpu::Limits required{};
  if (supported.maxComputeWorkgroupStorageSize > 0) {
    required.maxComputeWorkgroupStorageSize = supported.maxComputeWorkgroupStorageSize;
  }
  if (supported.maxStorageBuffersPerShaderStage >= 8) {
    required.maxStorageBuffersPerShaderStage = 8;
  }

  // Mirror gpu.cpp toggles: skip_validation + disable_robustness prevent bounds-check clamps in inner FMA loops.
  std::vector<const char*> dev_toggle_names = {
      "allow_unsafe_apis",
      "vulkan_enable_f16_on_nvidia",
  };
#ifdef NDEBUG
  dev_toggle_names.push_back("disable_robustness");
  const char* sv = std::getenv("SAGAS_DAWN_SKIP_VALIDATION");
  if (!(sv && sv[0] == '0')) dev_toggle_names.push_back("skip_validation");
#endif
  wgpu::DawnTogglesDescriptor dev_toggles{};
  dev_toggles.enabledToggleCount = dev_toggle_names.size();
  dev_toggles.enabledToggles = dev_toggle_names.data();

  wgpu::DeviceDescriptor dd{};
  dd.nextInChain = &dev_toggles;
  dd.requiredLimits = &required;
  wgpu::FeatureName feat_f16 = wgpu::FeatureName::ShaderF16;
  if (g_bg_adapter.HasFeature(wgpu::FeatureName::ShaderF16)) {
    dd.requiredFeatureCount = 1;
    dd.requiredFeatures = &feat_f16;
  }
  dd.SetUncapturedErrorCallback([](const wgpu::Device&, wgpu::ErrorType type, wgpu::StringView msg) {
    ai_log("[ai-upscale] async device error (%d): %.*s", int(type), int(msg.length), msg.data ? msg.data : "");
  });

  wgpu::RequestDeviceStatus dst = wgpu::RequestDeviceStatus::Error;
  g_bg_instance.WaitAny(
      g_bg_adapter.RequestDevice(&dd, wgpu::CallbackMode::WaitAnyOnly,
                                 [&](wgpu::RequestDeviceStatus s, wgpu::Device d, wgpu::StringView) {
                                   dst = s;
                                   g_bg_device = std::move(d);
                                 }),
      UINT64_MAX);
  if (dst != wgpu::RequestDeviceStatus::Success || !g_bg_device) {
    ai_log("[ai-upscale] background RequestDevice failed");
    return false;
  }
  g_bg_queue = g_bg_device.GetQueue();
  ai_log("[ai-upscale] async secondary device ready (%.*s, %s, f16=%d, pace=%uus)",
         int(info.device.length), info.device.data ? info.device.data : "WebGPU",
         g_bg_is_igpu ? "iGPU" : "dGPU/other",
         g_bg_adapter.HasFeature(wgpu::FeatureName::ShaderF16) ? 1 : 0,
         pace_yield_us_for_device());
  return true;
}

scout_v21::Upscaler* ensure_bg_scout() {
  if (g_bg_scout.ready()) return &g_bg_scout;
  if (g_bg_scout_tried) return nullptr;
  g_bg_scout_tried = true;
  if (!ensure_bg_device()) return nullptr;

  std::string err;
  const auto t0 = std::chrono::steady_clock::now();
  if (const char* env_p = std::getenv("EOP_SCOUT_WEIGHTS"); env_p && *env_p && file_readable(env_p)) {
    if (g_bg_scout.init(g_bg_device, g_bg_queue, env_p, &err)) {
      const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
      ai_log("[ai-upscale] Scout V2.1 async init from env (%s) mode=%s in %.1f ms",
             env_p, g_bg_scout.using_f16() ? "f16" : "fp32", ms);
      return &g_bg_scout;
    }
    ai_log("[ai-upscale] Scout V2.1 env init failed (%s): %s", env_p, err.c_str());
  }
  if (has_embedded_scout()) {
    if (g_bg_scout.init_from_memory(g_bg_device, g_bg_queue, embedded_scout_weights_data(),
                                    embedded_scout_weights_size(), &err)) {
      const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
      ai_log("[ai-upscale] Scout V2.1 async init from embedded weights (%.2f KiB) mode=%s in %.1f ms",
             double(embedded_scout_weights_size()) / 1024.0, g_bg_scout.using_f16() ? "f16" : "fp32", ms);
      return &g_bg_scout;
    }
    ai_log("[ai-upscale] Scout V2.1 embedded init failed: %s", err.c_str());
  }
  const std::string ext = find_external_weights(nullptr, "scout_v21_final.bin");
  if (!ext.empty()) {
    if (g_bg_scout.init(g_bg_device, g_bg_queue, ext.c_str(), &err)) {
      const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
      ai_log("[ai-upscale] Scout V2.1 async init from %s mode=%s in %.1f ms",
             ext.c_str(), g_bg_scout.using_f16() ? "f16" : "fp32", ms);
      return &g_bg_scout;
    }
    ai_log("[ai-upscale] Scout V2.1 init failed (%s): %s", ext.c_str(), err.c_str());
  }
  return nullptr;
}

worker_v2_rt::Upscaler* ensure_bg_worker() {
  if (g_bg_worker.ready()) return &g_bg_worker;
  if (g_bg_worker_tried) return nullptr;
  g_bg_worker_tried = true;
  if (!ensure_bg_device()) return nullptr;

  std::string err;
  const auto t0 = std::chrono::steady_clock::now();
  if (const char* env_p = std::getenv("EOP_WORKER_WEIGHTS"); env_p && *env_p && file_readable(env_p)) {
    if (g_bg_worker.init_from_file(g_bg_device, g_bg_queue, env_p, &err)) {
      const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
      ai_log("[ai-upscale] Worker V2 async init from env (%s) mode=%s in %.1f ms",
             env_p, g_bg_worker.using_f16() ? "f16" : "fp32", ms);
      return &g_bg_worker;
    }
    ai_log("[ai-upscale] Worker V2 env init failed (%s): %s", env_p, err.c_str());
  }
  if (has_embedded_worker()) {
    if (g_bg_worker.init_from_memory(g_bg_device, g_bg_queue, embedded_worker_weights_data(),
                                     embedded_worker_weights_size(), &err)) {
      const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
      ai_log("[ai-upscale] Worker V2 async init from embedded weights (%.2f MiB) mode=%s in %.1f ms",
             double(embedded_worker_weights_size()) / 1048576.0, g_bg_worker.using_f16() ? "f16" : "fp32", ms);
      return &g_bg_worker;
    }
    ai_log("[ai-upscale] Worker V2 embedded init failed: %s", err.c_str());
  }
  const std::string ext = find_external_weights(nullptr, "worker_v2_final.bin");
  if (!ext.empty()) {
    if (g_bg_worker.init_from_file(g_bg_device, g_bg_queue, ext.c_str(), &err)) {
      const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
      ai_log("[ai-upscale] Worker V2 async init from %s mode=%s in %.1f ms",
             ext.c_str(), g_bg_worker.using_f16() ? "f16" : "fp32", ms);
      return &g_bg_worker;
    }
    ai_log("[ai-upscale] Worker V2 init failed (%s): %s", ext.c_str(), err.c_str());
  }
  return nullptr;
}

bool dual_ia8_is_specular(const std::vector<uint8_t>& rg, const std::vector<uint8_t>& ba, uint32_t w, uint32_t h) {
  const size_t np = size_t(w) * h;
  if (rg.size() < np * 4u || ba.size() < np * 4u) return false;
  std::vector<uint8_t> joint(np * 4u);
  for (size_t i = 0; i < np; ++i) {
    joint[i * 4u + 0u] = rg[i * 4u + 3u];
    joint[i * 4u + 1u] = rg[i * 4u + 0u];
    joint[i * 4u + 2u] = ba[i * 4u + 3u];
    joint[i * 4u + 3u] = ba[i * 4u + 0u];
  }
  return worker_v2_rt::is_specular_alpha_mask(joint.data(), w, h);
}

void push_result(AsyncResult&& r) {
  std::lock_guard<std::mutex> lk(g_q_mtx);
  if (g_stop || r.generation != g_generation.load(std::memory_order_relaxed)) return;
  const size_t b = res_bytes(r);
  g_completed.push_back(std::move(r));
  g_completed_bytes += b;
}

void worker_loop() {
  uint64_t scout_count = 0;
  uint64_t worker_count = 0;
  double last_job_ms = 0.0;
  for (;;) {
    AsyncRequest req;
    bool has_job = false;
    AiMode warm = AiMode::Off;
    {
      std::unique_lock<std::mutex> lk(g_q_mtx);
      g_q_cv.wait(lk, [&] {
        return g_stop ||
               g_warm_target.load(std::memory_order_relaxed) != uint8_t(AiMode::Off) ||
               (!g_pending.empty() && g_completed_bytes < kMaxCompletedBytes);
      });
      if (g_stop) break;
      const uint8_t wt = g_warm_target.exchange(uint8_t(AiMode::Off), std::memory_order_relaxed);
      if (wt != uint8_t(AiMode::Off)) warm = AiMode(wt);
      if (!g_pending.empty() && g_completed_bytes < kMaxCompletedBytes) {
        req = std::move(g_pending.front());
        g_pending.pop_front();
        const size_t rb = req_bytes(req);
        g_pending_bytes = (g_pending_bytes >= rb) ? (g_pending_bytes - rb) : 0u;
        has_job = true;
      }
    }

    if (warm == AiMode::Scout) {
      ensure_bg_scout();
    } else if (warm == AiMode::Worker) {
      ensure_bg_worker();
    }
    if (!has_job) continue;

    if (req.generation != g_generation.load(std::memory_order_relaxed) || hd_pack_loaded()) continue;

    const auto should_cancel = [&]() {
      return g_stop || req.generation != g_generation.load(std::memory_order_relaxed) || hd_pack_loaded();
    };

    if (req.decode_fn) {
      if (!req.decode_fn(req.rgba, req.partner_rgba) || should_cancel()) {
        if (!should_cancel()) {
          AsyncResult fail{};
          fail.mode = req.mode; fail.key = req.key; fail.tag = req.tag; fail.generation = req.generation;
          fail.is_dual_ia8 = req.is_dual_ia8; fail.ok = false;
          push_result(std::move(fail));
        }
        continue;
      }
    }

    const size_t expect = size_t(req.width) * req.height * 4u;
    if (req.width == 0u || req.height == 0u || req.rgba.size() < expect ||
        (req.is_dual_ia8 && req.partner_rgba.size() < expect)) {
      AsyncResult fail{};
      fail.mode = req.mode; fail.key = req.key; fail.tag = req.tag; fail.generation = req.generation;
      fail.is_dual_ia8 = req.is_dual_ia8; fail.ok = false;
      push_result(std::move(fail));
      continue;
    }

    int32_t eff_ak = req.alpha_kind_override;
    if (eff_ak < 0) {
      const bool spec = req.is_dual_ia8
                            ? dual_ia8_is_specular(req.rgba, req.partner_rgba, req.width, req.height)
                            : worker_v2_rt::is_specular_alpha_mask(req.rgba.data(), req.width, req.height);
      if (spec) eff_ak = 0;
    }

    const uint32_t pace_us = pace_yield_us_for_device(last_job_ms);
    const auto t0 = std::chrono::steady_clock::now();
    AsyncResult res{};
    res.mode = req.mode;
    res.key = req.key;
    res.tag = req.tag;
    res.generation = req.generation;
    res.width_4x = req.width * 4u;
    res.height_4x = req.height * 4u;
    res.is_dual_ia8 = req.is_dual_ia8;
    std::string err;
    bool ok = false;

    if (req.mode == AiMode::Scout) {
      if (auto* up = ensure_bg_scout(); up && up->ready() && !should_cancel()) {
        scout_v21::UpscaleParams sp{};
        sp.width = req.width; sp.height = req.height;
        sp.format_id = req.format_id;
        sp.alpha_kind_override = eff_ak;
        sp.border_u = req.border_u; sp.border_v = req.border_v;
        ok = req.is_dual_ia8
                 ? up->upscale_dual_ia8_rgba8(g_bg_instance, req.rgba.data(), req.partner_rgba.data(), sp,
                                              res.rgba_4x, res.partner_rgba_4x, &err, pace_us, should_cancel)
                 : up->upscale_rgba8(g_bg_instance, req.rgba.data(), sp, res.rgba_4x, &err, pace_us, should_cancel);
        if (ok) {
          ++scout_count;
          if (scout_count <= 6u || scout_count % 50u == 0u) {
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            ai_log("[ai-upscale] Scout V2.1 async #%llu (%ux%u -> %ux%u fmt=%u %s %.1f ms)",
                   static_cast<unsigned long long>(scout_count), req.width, req.height,
                   res.width_4x, res.height_4x, req.format_id, up->using_f16() ? "f16" : "fp32", ms);
          }
        }
      }
    } else if (req.mode == AiMode::Worker) {
      if (auto* up = ensure_bg_worker(); up && up->ready() && !should_cancel()) {
        worker_v2_rt::UpscaleParams wp{};
        wp.width = req.width; wp.height = req.height;
        wp.format_id = req.format_id;
        wp.alpha_kind_override = eff_ak;
        wp.border_u = req.border_u; wp.border_v = req.border_v;
        wp.is_gc_block = (req.format_id == 1u);
        ok = req.is_dual_ia8
                 ? up->upscale_dual_ia8_rgba8(g_bg_instance, req.rgba.data(), req.partner_rgba.data(), wp,
                                              res.rgba_4x, res.partner_rgba_4x, &err, pace_us, should_cancel)
                 : up->upscale_rgba8(g_bg_instance, req.rgba.data(), wp, res.rgba_4x, &err, pace_us, should_cancel);
        if (ok) {
          ++worker_count;
          if (worker_count <= 6u || worker_count % 50u == 0u) {
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            ai_log("[ai-upscale] Worker V2 async #%llu (%ux%u -> %ux%u fmt=%u %s %.1f ms)",
                   static_cast<unsigned long long>(worker_count), req.width, req.height,
                   res.width_4x, res.height_4x, req.format_id, up->using_f16() ? "f16" : "fp32", ms);
          }
        }
      }
    }

    if (should_cancel()) continue;
    last_job_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    res.ok = ok;
    if (!ok) {
      res.rgba_4x.clear();
      res.partner_rgba_4x.clear();
      if (!err.empty()) ai_log("[ai-upscale] async job failed (%ux%u): %s", req.width, req.height, err.c_str());
    }
    push_result(std::move(res));

    // Additional inter-job yield on mobile/iGPU so consecutive textures never saturate the display queue.
    if (pace_us > 0u && !should_cancel()) {
      std::this_thread::sleep_for(std::chrono::microseconds(pace_us));
    }
  }

  g_bg_scout.release();
  g_bg_scout_tried = false;
  g_bg_worker.release();
  g_bg_worker_tried = false;
  g_bg_queue = {};
  g_bg_device = {};
  g_bg_adapter = {};
  g_bg_instance = {};
  g_bg_device_tried = false;
}

void ensure_thread_locked() {
  if (!g_thread_started) {
    g_stop = false;
    g_worker_thread = std::thread(worker_loop);
    g_thread_started = true;
  }
}

struct WorkerThreadGuard {
  ~WorkerThreadGuard() {
#if defined(_WIN32)
    std::lock_guard<std::mutex> lk(g_q_mtx);
    g_generation.fetch_add(1u, std::memory_order_relaxed);
    g_stop = true;
    g_pending.clear();
    g_pending_bytes = 0;
    g_completed.clear();
    g_completed_bytes = 0;
    g_q_cv.notify_all();
    if (g_thread_started && g_worker_thread.joinable()) {
      g_worker_thread.detach();
      g_thread_started = false;
    }
#else
    release_shared_upscalers();
#endif
  }
} g_worker_guard;

}  // namespace

AiMode mode() { return AiMode(g_mode.load(std::memory_order_relaxed)); }

bool set_mode(AiMode m) {
  const AiMode prev = mode();
  if (m == AiMode::Off) {
    g_mode.store(uint8_t(AiMode::Off), std::memory_order_relaxed);
    if (prev != AiMode::Off) cancel_all();
    return true;
  }
  if (hd_pack_loaded() || !available(m)) {
    g_mode.store(uint8_t(AiMode::Off), std::memory_order_relaxed);
    if (prev != AiMode::Off) cancel_all();
    return false;
  }
  if (prev != m) {
    cancel_all();
    g_mode.store(uint8_t(m), std::memory_order_relaxed);
    warm_async(m);
  }
  return true;
}

AiMode effective_mode() {
  if (hd_pack_loaded()) return AiMode::Off;
  return mode();
}

bool is_active() { return effective_mode() != AiMode::Off; }

bool available(AiMode m) {
  switch (m) {
    case AiMode::Off: return true;
    case AiMode::Scout:
      return has_embedded_scout() || !find_external_weights("EOP_SCOUT_WEIGHTS", "scout_v21_final.bin").empty();
    case AiMode::Worker:
      return has_embedded_worker() || !find_external_weights("EOP_WORKER_WEIGHTS", "worker_v2_final.bin").empty();
  }
  return false;
}

const char* mode_name(AiMode m) {
  switch (m) {
    case AiMode::Scout: return "APIS Scout V2.1 (4x)";
    case AiMode::Worker: return "APIS Worker V2 (4x)";
    default: return "Off";
  }
}

bool hd_pack_loaded() { return g_hd_pack_loaded.load(std::memory_order_relaxed); }

void set_hd_pack_loaded(bool loaded) {
  g_hd_pack_loaded.store(loaded, std::memory_order_relaxed);
  if (loaded && g_mode.exchange(uint8_t(AiMode::Off), std::memory_order_relaxed) != uint8_t(AiMode::Off)) {
    cancel_all();
  }
}

uint32_t frame_budget(AiMode m) {
  if (m == AiMode::Worker) {
    static const uint32_t b = [] {
      if (const char* e = std::getenv("EOP_WORKER_BUDGET"); e && *e) {
        long v = std::strtol(e, nullptr, 10);
        if (v >= 0 && v <= 16) return uint32_t(v);
      }
      return 2u;
    }();
    return b;
  }
  static const uint32_t b = [] {
    if (const char* e = std::getenv("EOP_SCOUT_BUDGET"); e && *e) {
      long v = std::strtol(e, nullptr, 10);
      if (v >= 0 && v <= 16) return uint32_t(v);
    }
    return 4u;
  }();
  return b;
}

uint32_t max_dim(AiMode m) {
  if (m == AiMode::Worker) {
    static const uint32_t d = [] {
      if (const char* e = std::getenv("EOP_WORKER_MAX_DIM"); e && *e) {
        long v = std::strtol(e, nullptr, 10);
        if (v >= 32 && v <= 1024) return uint32_t(v);
      }
#if defined(__ANDROID__)
      return 256u;
#else
      return 640u;
#endif
    }();
    return d;
  }
  static const uint32_t d = [] {
    if (const char* e = std::getenv("EOP_SCOUT_MAX_DIM"); e && *e) {
      long v = std::strtol(e, nullptr, 10);
      if (v >= 32 && v <= 1024) return uint32_t(v);
    }
#if defined(__ANDROID__)
    return 640u;
#else
    return 1024u;
#endif
  }();
  return d;
}

uint64_t max_pixels(AiMode m) {
  if (m == AiMode::Worker) {
#if defined(__ANDROID__)
    return 65536ull;
#else
    return 327680ull;  // up to 640x512 / 512x512
#endif
  }
#if defined(__ANDROID__)
  return 65536ull;
#else
  return 1048576ull;
#endif
}

uint64_t hash_cache_byte_limit() {
#if defined(__ANDROID__)
  return 128ull * 1024ull * 1024ull;
#else
  return 384ull * 1024ull * 1024ull;
#endif
}

uint64_t current_generation() { return g_generation.load(std::memory_order_relaxed); }

void cancel_all() {
  std::lock_guard<std::mutex> lk(g_q_mtx);
  g_generation.fetch_add(1u, std::memory_order_relaxed);
  g_pending.clear();
  g_pending_bytes = 0;
  g_completed.clear();
  g_completed_bytes = 0;
  g_warm_target.store(uint8_t(AiMode::Off), std::memory_order_relaxed);
  g_q_cv.notify_all();
}

void warm_async(AiMode m) {
  if (m == AiMode::Off || hd_pack_loaded() || !available(m)) return;
  {
    std::lock_guard<std::mutex> lk(g_q_mtx);
    ensure_thread_locked();
    g_warm_target.store(uint8_t(m), std::memory_order_relaxed);
  }
  g_q_cv.notify_one();
}

bool submit_async(AsyncRequest req) {
  if (hd_pack_loaded() || req.mode == AiMode::Off || req.mode != effective_mode()) return false;
  if (req.width == 0u || req.height == 0u) return false;
  if (!req.decode_fn && req.rgba.empty()) return false;
  const size_t rb = req_bytes(req);
  {
    std::lock_guard<std::mutex> lk(g_q_mtx);
    if (g_pending.size() >= kMaxPendingItems || g_pending_bytes + rb > kMaxPendingBytes) return false;
    if (req.generation == 0u) req.generation = g_generation.load(std::memory_order_relaxed);
    else if (req.generation != g_generation.load(std::memory_order_relaxed)) return false;
    ensure_thread_locked();
    g_pending_bytes += rb;
    g_pending.push_back(std::move(req));
  }
  g_q_cv.notify_one();
  return true;
}

size_t poll_completed(std::vector<AsyncResult>& out, size_t max_items, size_t max_bytes) {
  out.clear();
  if (max_items == 0u) return 0u;
  const uint64_t cur_gen = g_generation.load(std::memory_order_relaxed);
  size_t bytes_taken = 0u;
  bool notify = false;
  {
    std::lock_guard<std::mutex> lk(g_q_mtx);
    while (!g_completed.empty() && out.size() < max_items) {
      AsyncResult& front = g_completed.front();
      const size_t fb = res_bytes(front);
      if (front.generation != cur_gen) {
        g_completed_bytes = (g_completed_bytes >= fb) ? (g_completed_bytes - fb) : 0u;
        g_completed.pop_front();
        notify = true;
        continue;
      }
      if (!out.empty() && bytes_taken + fb > max_bytes) break;
      g_completed_bytes = (g_completed_bytes >= fb) ? (g_completed_bytes - fb) : 0u;
      bytes_taken += fb;
      out.push_back(std::move(front));
      g_completed.pop_front();
      notify = true;
    }
  }
  if (notify) g_q_cv.notify_one();
  return out.size();
}

// Legacy inline encoder entry points kept as no-ops during caller migration (never block the main render encoder).
void encode_jobs(const wgpu::CommandEncoder&, const std::vector<Job>&) {}
bool encode_one_view(const wgpu::CommandEncoder&, const wgpu::TextureView&, const wgpu::TextureView&,
                     const uint8_t*, const scout_v21::UpscaleParams&, AiMode) {
  return false;
}

void release_shared_upscalers() {
  std::thread join_th;
  {
    std::lock_guard<std::mutex> lk(g_q_mtx);
    g_generation.fetch_add(1u, std::memory_order_relaxed);
    g_stop = true;
    g_pending.clear();
    g_pending_bytes = 0;
    g_completed.clear();
    g_completed_bytes = 0;
    if (g_thread_started) {
      join_th = std::move(g_worker_thread);
      g_thread_started = false;
    }
    g_q_cv.notify_all();
  }
  if (join_th.joinable()) join_th.join();
}

}  // namespace aurora::gfx::ai_upscale
