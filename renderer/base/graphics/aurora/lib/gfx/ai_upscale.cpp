// Live Real-Time AI Texture Upscaling Dispatcher (APIS Scout V2.1 / APIS Worker V2)
#include "ai_upscale.hpp"
#include "../webgpu/gpu.hpp"

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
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

std::mutex g_upscalers_mtx;
scout_v21::Upscaler g_scout;
bool g_scout_tried = false;
worker_v2_rt::Upscaler g_worker;
bool g_worker_tried = false;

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

scout_v21::Upscaler* shared_scout_locked() {
  if (g_scout.ready()) return &g_scout;
  if (g_scout_tried) return nullptr;
  g_scout_tried = true;
  if (!webgpu::g_device || !webgpu::g_queue) return nullptr;

  std::string err;
  // 1. Explicit env override first, 2. Embedded weights, 3. Portable sibling file
  if (const char* env_p = std::getenv("EOP_SCOUT_WEIGHTS"); env_p && *env_p && file_readable(env_p)) {
    if (g_scout.init(webgpu::g_device, webgpu::g_queue, env_p, &err)) {
      ai_log("[ai-upscale] Scout V2.1 initialized from env (%s) mode=%s", env_p, g_scout.using_f16() ? "f16" : "fp32");
      return &g_scout;
    }
    ai_log("[ai-upscale] Scout V2.1 env init failed (%s): %s", env_p, err.c_str());
  }
  if (has_embedded_scout()) {
    if (g_scout.init_from_memory(webgpu::g_device, webgpu::g_queue, embedded_scout_weights_data(),
                                 embedded_scout_weights_size(), &err)) {
      ai_log("[ai-upscale] Scout V2.1 initialized from embedded weights (%.2f KiB) mode=%s",
             double(embedded_scout_weights_size()) / 1024.0, g_scout.using_f16() ? "f16" : "fp32");
      return &g_scout;
    }
    ai_log("[ai-upscale] Scout V2.1 embedded init failed: %s", err.c_str());
  }
  const std::string ext = find_external_weights(nullptr, "scout_v21_final.bin");
  if (!ext.empty()) {
    if (g_scout.init(webgpu::g_device, webgpu::g_queue, ext.c_str(), &err)) {
      ai_log("[ai-upscale] Scout V2.1 initialized from %s mode=%s", ext.c_str(), g_scout.using_f16() ? "f16" : "fp32");
      return &g_scout;
    }
    ai_log("[ai-upscale] Scout V2.1 init failed (%s): %s", ext.c_str(), err.c_str());
  }
  return nullptr;
}

worker_v2_rt::Upscaler* shared_worker_locked() {
  if (g_worker.ready()) return &g_worker;
  if (g_worker_tried) return nullptr;
  g_worker_tried = true;
  if (!webgpu::g_device || !webgpu::g_queue) return nullptr;

  std::string err;
  if (const char* env_p = std::getenv("EOP_WORKER_WEIGHTS"); env_p && *env_p && file_readable(env_p)) {
    if (g_worker.init_from_file(webgpu::g_device, webgpu::g_queue, env_p, &err)) {
      ai_log("[ai-upscale] Worker V2 initialized from env (%s) mode=%s", env_p, g_worker.using_f16() ? "f16" : "fp32");
      return &g_worker;
    }
    ai_log("[ai-upscale] Worker V2 env init failed (%s): %s", env_p, err.c_str());
  }
  if (has_embedded_worker()) {
    if (g_worker.init_from_memory(webgpu::g_device, webgpu::g_queue, embedded_worker_weights_data(),
                                  embedded_worker_weights_size(), &err)) {
      ai_log("[ai-upscale] Worker V2 initialized from embedded weights (%.2f MiB) mode=%s",
             double(embedded_worker_weights_size()) / 1048576.0, g_worker.using_f16() ? "f16" : "fp32");
      return &g_worker;
    }
    ai_log("[ai-upscale] Worker V2 embedded init failed: %s", err.c_str());
  }
  const std::string ext = find_external_weights(nullptr, "worker_v2_final.bin");
  if (!ext.empty()) {
    if (g_worker.init_from_file(webgpu::g_device, webgpu::g_queue, ext.c_str(), &err)) {
      ai_log("[ai-upscale] Worker V2 initialized from %s mode=%s", ext.c_str(), g_worker.using_f16() ? "f16" : "fp32");
      return &g_worker;
    }
    ai_log("[ai-upscale] Worker V2 init failed (%s): %s", ext.c_str(), err.c_str());
  }
  return nullptr;
}

}  // namespace

AiMode mode() { return AiMode(g_mode.load(std::memory_order_relaxed)); }

bool set_mode(AiMode m) {
  if (m == AiMode::Off) {
    g_mode.store(uint8_t(AiMode::Off), std::memory_order_relaxed);
    return true;
  }
  if (hd_pack_loaded() || !available(m)) {
    g_mode.store(uint8_t(AiMode::Off), std::memory_order_relaxed);
    return false;
  }
  g_mode.store(uint8_t(m), std::memory_order_relaxed);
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
  if (loaded) {
    g_mode.store(uint8_t(AiMode::Off), std::memory_order_relaxed);
  }
}

uint32_t frame_budget(AiMode m) {
  if (m == AiMode::Worker) {
    static const uint32_t b = [] {
      if (const char* e = std::getenv("EOP_WORKER_BUDGET"); e && *e) {
        long v = std::strtol(e, nullptr, 10);
        if (v >= 0 && v <= 16) return uint32_t(v);
      }
#if defined(__ANDROID__)
      return 1u;
#else
      return 2u;
#endif
    }();
    return b;
  }
  static const uint32_t b = [] {
    if (const char* e = std::getenv("EOP_SCOUT_BUDGET"); e && *e) {
      long v = std::strtol(e, nullptr, 10);
      if (v >= 0 && v <= 16) return uint32_t(v);
    }
#if defined(__ANDROID__)
    return 1u;
#else
    return 4u;
#endif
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

void encode_jobs(const wgpu::CommandEncoder& enc, const std::vector<Job>& jobs) {
  if (jobs.empty() || !enc || hd_pack_loaded()) return;
  std::lock_guard<std::mutex> lk(g_upscalers_mtx);

  // Pre-size Worker scratch buffers to the max job in this batch so no mid-encoder reallocation happens.
  uint32_t max_wk_w = 0, max_wk_h = 0;
  for (const Job& j : jobs) {
    if (j.mode == AiMode::Worker) {
      max_wk_w = std::max(max_wk_w, j.params.width);
      max_wk_h = std::max(max_wk_h, j.params.height);
    }
  }
  if (max_wk_w > 0 && max_wk_h > 0) {
    if (auto* wk = shared_worker_locked(); wk && wk->ready()) {
      wk->ensure_scratch(max_wk_w, max_wk_h);
    }
  }

  static uint64_t scout_count = 0;
  static uint64_t worker_count = 0;

  for (const Job& j : jobs) {
    if (!j.src || !j.dst || j.mode == AiMode::Off) continue;
    if (j.mode == AiMode::Scout) {
      auto* up = shared_scout_locked();
      if (!up || !up->ready()) continue;
      const bool ok = (j.src_partner && j.dst_partner)
                          ? up->encode_dual_ia8(enc, j.src->sampleTextureView, j.src_partner->sampleTextureView,
                                                j.dst->sampleTextureView, j.dst_partner->sampleTextureView, j.params)
                          : up->encode(enc, j.src->sampleTextureView, j.dst->sampleTextureView, j.params);
      if (ok) {
        ++scout_count;
        if (scout_count <= 6u || scout_count % 50u == 0u) {
          ai_log("[ai-upscale] Scout V2.1 #%llu (%ux%u -> %ux%u fmt=%u %s)",
                 static_cast<unsigned long long>(scout_count),
                 j.params.width, j.params.height, j.params.width * 4u, j.params.height * 4u,
                 j.params.format_id, up->using_f16() ? "f16" : "fp32");
        }
      }
    } else if (j.mode == AiMode::Worker) {
      auto* up = shared_worker_locked();
      if (!up || !up->ready()) continue;
      worker_v2_rt::UpscaleParams wp{};
      wp.width = j.params.width;
      wp.height = j.params.height;
      wp.format_id = j.params.format_id;
      wp.alpha_kind_override = j.params.alpha_kind_override;
      wp.border_u = j.params.border_u;
      wp.border_v = j.params.border_v;
      wp.is_gc_block = (j.params.format_id == 1u);
      const bool ok = (j.src_partner && j.dst_partner)
                          ? up->encode_dual_ia8(enc, j.src->sampleTextureView, j.src_partner->sampleTextureView,
                                                j.dst->sampleTextureView, j.dst_partner->sampleTextureView,
                                                j.worker_cond, wp)
                          : up->encode(enc, j.src->sampleTextureView, j.dst->sampleTextureView, j.worker_cond, wp);
      if (ok) {
        ++worker_count;
        if (worker_count <= 6u || worker_count % 50u == 0u) {
          ai_log("[ai-upscale] Worker V2 #%llu (%ux%u -> %ux%u fmt=%u %s)",
                 static_cast<unsigned long long>(worker_count),
                 j.params.width, j.params.height, j.params.width * 4u, j.params.height * 4u,
                 j.params.format_id, up->using_f16() ? "f16" : "fp32");
        }
      }
    }
  }
}

bool encode_one_view(const wgpu::CommandEncoder& enc, const wgpu::TextureView& src_view,
                     const wgpu::TextureView& dst_view_4x, const uint8_t* src_rgba_opt,
                     const scout_v21::UpscaleParams& params, AiMode mode_override) {
  if (!enc || !src_view || !dst_view_4x || hd_pack_loaded() || params.width == 0u || params.height == 0u) return false;
  const AiMode m = (mode_override != AiMode::Off) ? mode_override : effective_mode();
  if (m == AiMode::Off) return false;

  scout_v21::UpscaleParams sp = params;
  if (src_rgba_opt && sp.alpha_kind_override < 0 &&
      worker_v2_rt::is_specular_alpha_mask(src_rgba_opt, sp.width, sp.height)) {
    sp.alpha_kind_override = 0;
  }

  static uint64_t raw_scout_count = 0;
  static uint64_t raw_worker_count = 0;

  std::lock_guard<std::mutex> lk(g_upscalers_mtx);
  if (m == AiMode::Scout) {
    auto* up = shared_scout_locked();
    if (!up || !up->ready()) return false;
    const bool ok = up->encode(enc, src_view, dst_view_4x, sp);
    if (ok) {
      ++raw_scout_count;
      if (raw_scout_count <= 6u || raw_scout_count % 50u == 0u) {
        ai_log("[ai-upscale] Scout V2.1 (raw) #%llu (%ux%u -> %ux%u fmt=%u %s)",
               static_cast<unsigned long long>(raw_scout_count),
               sp.width, sp.height, sp.width * 4u, sp.height * 4u,
               sp.format_id, up->using_f16() ? "f16" : "fp32");
      }
    }
    return ok;
  }
  if (m == AiMode::Worker) {
    auto* up = shared_worker_locked();
    if (!up || !up->ready()) return false;
    worker_v2_rt::UpscaleParams wp{};
    wp.width = sp.width; wp.height = sp.height;
    wp.format_id = sp.format_id;
    wp.alpha_kind_override = sp.alpha_kind_override;
    wp.border_u = sp.border_u; wp.border_v = sp.border_v;
    wp.is_gc_block = (sp.format_id == 1u);
    const auto cf = src_rgba_opt
                        ? worker_v2_rt::extract_cond_features(src_rgba_opt, sp.width, sp.height, sp.alpha_kind_override)
                        : worker_v2_rt::CondFeatures{};
    const bool ok = up->encode(enc, src_view, dst_view_4x, cf, wp);
    if (ok) {
      ++raw_worker_count;
      if (raw_worker_count <= 6u || raw_worker_count % 50u == 0u) {
        ai_log("[ai-upscale] Worker V2 (raw) #%llu (%ux%u -> %ux%u fmt=%u %s)",
               static_cast<unsigned long long>(raw_worker_count),
               sp.width, sp.height, sp.width * 4u, sp.height * 4u,
               sp.format_id, up->using_f16() ? "f16" : "fp32");
      }
    }
    return ok;
  }
  return false;
}

void release_shared_upscalers() {
  std::lock_guard<std::mutex> lk(g_upscalers_mtx);
  g_scout.release();
  g_scout_tried = false;
  g_worker.release();
  g_worker_tried = false;
}

}  // namespace aurora::gfx::ai_upscale
