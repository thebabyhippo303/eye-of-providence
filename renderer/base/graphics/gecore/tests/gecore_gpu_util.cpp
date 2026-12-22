#include <vector>
// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#include "gecore_gpu_util.hpp"
#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "gecap.h"
#include <fstream>
#include <iterator>
#if defined(_WIN32)
#define NOMINMAX
#include <windows.h>
// Dawn loads vulkan-1.dll by directory + name: without a directory Windows refuses it (error 87). The live renderer hands it the system
// directory (graphics/aurora/lib/webgpu/gpu.cpp), and this does the same. A plain copy of the descriptor's layout, because Dawn's own
// type has a constructor of another compiler.
struct DawnInstancePaths { WGPUChainedStruct chain; uint32_t count; const char* const* paths; void* platform; uint32_t validation; bool capture; WGPULoggingCallbackInfo logging; };
static_assert(sizeof(DawnInstancePaths) == 80 && offsetof(DawnInstancePaths, paths) == 24 && offsetof(DawnInstancePaths, validation) == 40, "Dawn's instance descriptor changed");
#endif

// GECORE_CACHE_DIR=<dir>: Dawn's blob cache (driver pipeline caches) kept as one file per key in <dir>, so a second run starts warm
// (the renderer library keeps the same blobs in its SQLite cache). Used by gecore_boot for the cold / warm boot times.
static std::string g_cache_dir;
static std::string cache_file(const void* key, size_t n) {
  uint64_t h = 0xcbf29ce484222325ull; const auto* p = static_cast<const uint8_t*>(key);
  for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
  char b[40]; std::snprintf(b, sizeof b, "/%016llx-%zu.blob", static_cast<unsigned long long>(h), n); return g_cache_dir + b;
}
static size_t cache_load(const void* key, size_t keySize, void* value, size_t valueSize, void*) {
  std::ifstream f(cache_file(key, keySize), std::ios::binary); if (!f) return 0;
  const std::vector<char> d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
  if (value && valueSize >= d.size()) std::memcpy(value, d.data(), d.size());
  return d.size();
}
static void cache_store(const void* key, size_t keySize, const void* value, size_t valueSize, void*) {
  std::ofstream f(cache_file(key, keySize), std::ios::binary | std::ios::trunc); if (f) f.write(static_cast<const char*>(value), std::streamsize(valueSize));
}

static std::string lower(std::string s) { for (auto& c : s) c = char(std::tolower(static_cast<unsigned char>(c))); return s; }

bool gpu_open(GpuCtx& ctx) {
  const char* be = std::getenv("GECORE_BACKEND"); const std::string want = be ? lower(be) : "vulkan";
  const wgpu::InstanceFeatureName feature = wgpu::InstanceFeatureName::TimedWaitAny;
  wgpu::InstanceDescriptor id{.requiredFeatureCount = 1, .requiredFeatures = &feature};
#if defined(_WIN32)
  char dir[MAX_PATH]; const UINT len = GetSystemDirectoryA(dir, MAX_PATH);
  const std::string system_dir = len && len < MAX_PATH ? std::string(dir, len) + "\\" : std::string(); const char* const paths[] = {system_dir.c_str()};
  DawnInstancePaths native{}; native.chain.sType = WGPUSType_DawnInstanceDescriptor; native.count = 1; native.paths = paths; native.validation = 2;   // 2: no backend validation
  if (!system_dir.empty()) id.nextInChain = reinterpret_cast<const wgpu::ChainedStruct*>(&native);
#endif
  ctx.instance = wgpu::CreateInstance(&id);
  if (!ctx.instance) { std::fprintf(stderr, "gecore: no WebGPU instance\n"); return false; }
  const wgpu::BackendType bt = want == "null" ? wgpu::BackendType::Null : want == "gl" ? wgpu::BackendType::OpenGL : wgpu::BackendType::Vulkan;
  const char* pick = std::getenv("GECORE_ADAPTER");
  if (pick && *pick) {   // enumerate and choose by name
    const wgpu::RequestAdapterOptions o{.backendType = bt};
    std::vector<wgpu::Adapter> all;
    for (auto power : {wgpu::PowerPreference::HighPerformance, wgpu::PowerPreference::LowPower}) {
      {
        wgpu::RequestAdapterOptions oo = o; oo.powerPreference = power; wgpu::Adapter a;
        auto f = ctx.instance.RequestAdapter(&oo, wgpu::CallbackMode::WaitAnyOnly, [&](wgpu::RequestAdapterStatus s, wgpu::Adapter v, wgpu::StringView) { if (s == wgpu::RequestAdapterStatus::Success) a = std::move(v); });
        ctx.instance.WaitAny(f, 5000000000ull);
        if (a) { wgpu::AdapterInfo info; a.GetInfo(&info); if (lower(std::string(info.device.data, info.device.length)).find(lower(pick)) != std::string::npos ||
                                                             lower(std::string(info.description.data, info.description.length)).find(lower(pick)) != std::string::npos) { ctx.adapter = a; break; } }
      }
      if (ctx.adapter) break;
    }
  } else {
    const wgpu::RequestAdapterOptions o{.backendType = bt};
    auto f = ctx.instance.RequestAdapter(&o, wgpu::CallbackMode::WaitAnyOnly, [&](wgpu::RequestAdapterStatus s, wgpu::Adapter v, wgpu::StringView msg) {
      if (s == wgpu::RequestAdapterStatus::Success) ctx.adapter = std::move(v); else std::fprintf(stderr, "adapter: %.*s\n", int(msg.length), msg.data); });
    ctx.instance.WaitAny(f, 5000000000ull);
  }
  if (!ctx.adapter) { std::fprintf(stderr, "gecore: no %s adapter%s%s\n", want.c_str(), pick ? " matching " : "", pick ? pick : ""); return false; }
  wgpu::DeviceDescriptor dd;
  // 2.0 GS: the optional features the live renderer (aurora) enables when present, so tests and replays take the same paths (dual-source blending)
  // AOT precompile: the Nimbus Dawn's per-draw render state (required by the renderer) and, where the adapter has it, per-draw blend
  // state; GECORE_NO_DYNAMIC_BLEND=1 leaves the blend feature off, so Dawn bakes blend state and the renderer uses its fixed blend
  // table and the RMW rule (the path of a Vulkan driver without VK_EXT_extended_dynamic_state3, e.g. the RP5's). ImplicitDeviceSynchronization
  // as the live renderer: the boot set is then created on several threads.
  const bool no_dyn_blend = std::getenv("GECORE_NO_DYNAMIC_BLEND") != nullptr;
  std::vector<wgpu::FeatureName> feats;
  for (auto fn : {wgpu::FeatureName::DualSourceBlending, wgpu::FeatureName::NimbusDynamicRenderState, wgpu::FeatureName::NimbusDynamicBlendState, wgpu::FeatureName::ImplicitDeviceSynchronization,wgpu::FeatureName::TextureCompressionBC,wgpu::FeatureName::TextureCompressionASTC}) {
    if (fn == wgpu::FeatureName::NimbusDynamicBlendState && no_dyn_blend) continue;
    if (ctx.adapter.HasFeature(fn)) feats.push_back(fn);
  }
  dd.requiredFeatureCount = feats.size(); dd.requiredFeatures = feats.data();
  static const char* const toggles_on[] = {"vulkan_use_extended_dynamic_state"};
  wgpu::DawnTogglesDescriptor toggles{}; toggles.enabledToggleCount = 1; toggles.enabledToggles = toggles_on;
  wgpu::DawnCacheDeviceDescriptor cache{};
  if (const char* cd = std::getenv("GECORE_CACHE_DIR"); cd && *cd) { g_cache_dir = cd; cache.loadDataFunction = cache_load; cache.storeDataFunction = cache_store; toggles.nextInChain = &cache; }
  dd.nextInChain = &toggles;
  dd.SetUncapturedErrorCallback([](const wgpu::Device&, wgpu::ErrorType, wgpu::StringView msg, GpuCtx* c) { c->errors++; std::fprintf(stderr, "GPU error: %.*s\n", int(msg.length), msg.data); }, &ctx);
  auto f = ctx.adapter.RequestDevice(&dd, wgpu::CallbackMode::WaitAnyOnly, [&](wgpu::RequestDeviceStatus s, wgpu::Device v, wgpu::StringView msg) {
    if (s == wgpu::RequestDeviceStatus::Success) ctx.device = std::move(v); else std::fprintf(stderr, "device: %.*s\n", int(msg.length), msg.data); });
  ctx.instance.WaitAny(f, 5000000000ull);
  if (!ctx.device) return false;
  ctx.queue = ctx.device.GetQueue();
  wgpu::AdapterInfo info; ctx.adapter.GetInfo(&info);
  ctx.adapter_name.assign(info.device.data, info.device.length); ctx.driver.assign(info.description.data, info.description.length);
  ctx.backend = want;
  return true;
}

std::string gpu_group(const GpuCtx& ctx) {
  const std::string n = lower(ctx.adapter_name + " " + ctx.driver);
  std::string fam = "other";
  if (n.find("radv") != std::string::npos || n.find("amd") != std::string::npos || n.find("radeon") != std::string::npos) fam = "radv";
  else if (n.find("nvidia") != std::string::npos) fam = "nvidia";
  else if (n.find("intel") != std::string::npos) fam = "intel";
  else if (n.find("mali") != std::string::npos) fam = "mali";
  else if (n.find("adreno") != std::string::npos) fam = "adreno";
  else if (ctx.backend == "null") fam = "null";
  return ctx.backend + "-" + fam;
}

int write_png(const std::string& path, const std::vector<uint8_t>& rgba, unsigned w, unsigned h) { return gecap_write_png(path.c_str(), rgba.data(), w, h); }
