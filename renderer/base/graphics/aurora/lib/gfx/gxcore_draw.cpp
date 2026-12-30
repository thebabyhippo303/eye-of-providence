#include "../../../../include/nimbus/pipeline_events.hpp"  // 2.0 GS B1: every pipeline creation is counted (pipeline_events.hpp)
#include "../../../../include/nimbus/dev_env.hpp"   // 2.2 NOPROF: dev / capture / profiling switches, NULL in a final release renderer
#include "visual_aux_wgsl.hpp"
#include "visual_events.hpp"
#include "visual_profile.hpp"
#include <fstream>
#include <sstream>
#include <nimbus/gxcore/stylize.hpp>
// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#include "gxcore_draw.hpp"
#include "depth_resolve.hpp"
#include "gpu_decode.hpp"
#include "pipeline_cache.hpp"
#include "tex_gpu_decode.hpp"
#include "ai_upscale.hpp"
#include "nimbus/gxcore/palette_slot.hpp"
#include "nimbus/gxcore/gpu_decode.hpp"

#include "../compat/vi/vi_internal.hpp"
#include "../gx/gx.hpp"
#include "../webgpu/gpu.hpp"
#include "../webgpu/gpu_prof.hpp"
#include "efb_readback.hpp"
#include "plane_capture.hpp"
#include "tex_copy_conv.hpp"
#include "texture.hpp"
#include "texture_bytes.hpp"
#include "texture_convert.hpp"
#include "xfb_fields.hpp"
#include "xfb_present.hpp"
#include "lfx_style.hpp"

#include <nimbus/gxcore/shader.hpp>
#include <nimbus/gxcore/pixel_ops.hpp>
#include <nimbus/gxcore/texture_decode.hpp>  // core::is_ci_format
extern "C" {
#include <nimbus/yuyv_encode.h>  // XFB copy-to-RAM: RGBA8 rectangle -> 4:2:2 YUYV (C)
}
#include "texture_decode.hpp"  // ngx::decode_texture_rgba8 (clean src/)
#include "yuyv_decode.hpp"     // ngx::yuyv_decode_rgba8 (clean src/)

#include <absl/container/flat_hash_map.h>
#include <atomic>
#include <cstddef>
#include <algorithm>
#include <map>
#include <array>
#include <bit>
#include <cstdlib>
#include <cstdint>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <mutex>
#include <optional>
#include <deque>
#include <condition_variable>
#include <thread>
#include <vector>

#include <fmt/format.h>
#include <xxhash.h>
#include "dds_io.hpp"
#include "png_io.hpp"
#include <atomic>
#include <cctype>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <cstring>

namespace aurora::gfx::gxcore {
namespace core = nimbus::gxcore;  // the planner's records (DrawPlan, EfbCopyCommand, ...)
static Module Log("nimbus::gfx::plans");

// Guest RAM for the XFB paths (presenting a CPU-written XFB, writing an EFB-to-XFB copy back to RAM), by physical
// address: set_guest_ram installs it; without one both paths stay off.
static GuestRamFn g_guestRam = nullptr;
static void* g_guestRamUser = nullptr;
void set_guest_ram(GuestRamFn fn, void* user) { g_guestRamUser = user, g_guestRam = fn; }
static bool guest_ram(uint32_t physical, uint32_t size, const void** data, uint32_t* available) {
  *data = nullptr, *available = 0;
  const bool mapped = g_guestRam != nullptr && size != 0u && g_guestRam(g_guestRamUser, physical, size, data, available) &&
                      *data != nullptr && *available >= size;
  if (!mapped) *data = nullptr, *available = 0;
  return mapped;
}

// Texture key (shared by the dump, the static extractor gxtex and the pack loader; same as aurora texture_replacement
// and the common custom-texture packs): tex1_{w}x{h}_{xxh64 base-level texels}[_{xxh64 referenced TLUT range}]_{fmt}.
// Empty for a CI texture without its palette.
std::string gc_texture_key(uint32_t format, uint32_t width, uint32_t height, const uint8_t* bytes, uint32_t size,
                           bool has_tlut, const void* tlut_data, uint32_t tlut_available) {
  const uint32_t base = std::min<uint32_t>(size, gx_base_level_bytes(width, height, format));
  const uint64_t tex_hash = XXH64(bytes, base, 0);
  if (!core::is_ci_format(format)) return fmt::format("tex1_{}x{}_{:016x}_{}", width, height, tex_hash, format);
  if (!has_tlut || tlut_data == nullptr) return {};
  uint32_t lo = 0xffff, hi = 0;  // referenced palette range, as compute_referenced_tlut_hash
  if (format == 0x8) { for (uint32_t i = 0; i < base; i++) { const uint32_t a = bytes[i] & 0xf, b = bytes[i] >> 4; lo = std::min({lo, a, b}); hi = std::max({hi, a, b}); } }
  else if (format == 0x9) { for (uint32_t i = 0; i < base; i++) { lo = std::min<uint32_t>(lo, bytes[i]); hi = std::max<uint32_t>(hi, bytes[i]); } }
  else { for (uint32_t i = 0; i + 2 <= base; i += 2) { const uint32_t v = ((uint32_t(bytes[i]) << 8) | bytes[i + 1]) & 0x3fff; lo = std::min(lo, v); hi = std::max(hi, v); } }
  if (lo > hi || 2 * (size_t(hi) + 1) > tlut_available) return {};
  const uint64_t tlut_hash = XXH64(static_cast<const uint8_t*>(tlut_data) + 2 * size_t(lo), 2 * (size_t(hi) + 1 - lo), 0);
  return fmt::format("tex1_{}x{}_{:016x}_{:016x}_{}", width, height, tex_hash, tlut_hash, format);
}
const char* env2(const char* a, const char* b) { const char* v = std::getenv(a); return (v && *v) ? v : std::getenv(b); }
static const char* first_set(const char* a, const char* b) { return (a && *a) ? a : b; }   // 2.2 NOPROF: env2 for dev switches (read with NIMBUS_DEVENV)

// SAGAS_TEX_DUMP=<dir>: write every texture once, decoded to RGBA8, as DDS named like aurora's texture_replacement
// keys (tex1_{w}x{h}_{xxh64 texels}[_{xxh64 referenced TLUT range}]_{fmt}.dds, the common custom-texture scheme), so
// an upscaled pack keyed by the same names can be swapped in later. Off (no cost but one branch) unless set.
void sagas_texture_dump(uint32_t address, uint32_t format, uint32_t width, uint32_t height, const uint8_t* bytes, uint32_t size,
                        bool has_tlut, const void* tlut_data, uint32_t tlut_available,
                        const std::vector<uint8_t>& rgba) {
  static const char* dir = first_set(NIMBUS_DEVENV("GC_TEX_DUMP"), NIMBUS_DEVENV("SAGAS_TEX_DUMP"));
  if (dir == nullptr || *dir == 0) return;
  static std::unordered_set<std::string> written;
  static bool made = false;
  if (!made) { std::error_code ec; std::filesystem::create_directories(dir, ec); made = true; }
  std::string name = gc_texture_key(format, width, height, bytes, size, has_tlut, tlut_data, tlut_available);
  if (name.empty()) return;
  name += ".dds";
  // movies and other per-frame textures (FMV decode buffers, render targets copied each frame) reuse one guest
  // address with new contents every frame: after 3 distinct contents the address counts as dynamic, its dumps are
  // removed and it is not dumped again
  struct AddrState { std::vector<std::string> names; bool dynamic = false; };
  static std::unordered_map<uint64_t, AddrState> by_addr;
  auto& st = by_addr[(uint64_t(address) << 32) ^ (uint64_t(width) << 20) ^ (uint64_t(height) << 8) ^ format];
  if (st.dynamic) return;
  if (!written.insert(name).second) return;
  st.names.push_back(name);
  std::error_code ec;
  if (st.names.size() > 3) {
    st.dynamic = true;
    for (const auto& n : st.names) std::filesystem::remove(std::filesystem::path(dir) / n, ec);
    st.names.clear();
    return;
  }
  const auto path = std::filesystem::path(dir) / name;
  if (std::filesystem::exists(path, ec)) return;
  dds::write_rgba8_dds(path, width, height, ArrayRef<u8>{rgba.data(), rgba.size()});
}

// GC_TEX_PACK (or SAGAS_TEX_PACK)=<dir>: replacement textures named by gc_texture_key (.png, or .dds RGBA8/BC where
// supported), searched recursively. A pack may hold scale tiers: subfolders named "2x", "3x", "4x", ... each with the
// same file names (e.g. SagasHD/2x, SagasHD/4x); files anywhere else count as one untiered set. On a texture-cache
// miss the decoded original is swapped for the pack's file at the wanted tier: the largest tier not above it, else the
// smallest above it (untiered files when the texture has no tiered file). The "Upscaled textures" hotkey
// (set_texture_pack_enabled) and set_texture_pack_tier re-resolve every texture by flushing the texture cache.
std::string g_texturePackRootOverride;  // set_texture_pack_root (one-file builds: the bundled pack unpacked by the host)
struct TexturePack {
  bool scanned = false;
  std::string root;
  std::vector<int> tiers;  // tiers present, ascending (untiered files are not listed)
  size_t count = 0;        // distinct texture names
  std::unordered_map<std::string, std::vector<std::pair<int, std::filesystem::path>>> files;  // name -> (tier|0, file)
  static int tier_of(const std::string& dir) {
    if (dir.size() < 2 || dir.size() > 3 || (dir.back() != 'x' && dir.back() != 'X')) return 0;
    int n = 0;
    for (size_t i = 0; i + 1 < dir.size(); i++) { if (dir[i] < '0' || dir[i] > '9') return 0; n = n * 10 + (dir[i] - '0'); }
    return n >= 1 && n <= 16 ? n : 0;
  }
  void scan() {
    scanned = true;
    const char* dir = !g_texturePackRootOverride.empty() ? g_texturePackRootOverride.c_str() : env2("GC_TEX_PACK", "SAGAS_TEX_PACK");
    if (dir == nullptr || *dir == 0) return;
    root = dir;
    std::error_code ec;
    // A GPU without BC textures but with ASTC (Mali / Adreno / Apple handhelds): use the pack's ASTC sibling
    // Select a sibling pack with the ASTC suffix when available. The BC7 files would be
    // refused at upload (texture_replacement.cpp) and the game would show the originals.
    if (!aurora::webgpu::g_bcTexturesSupported && aurora::webgpu::g_astcTexturesSupported) {
      std::string r = root;
      while (!r.empty() && (r.back() == '/' || r.back() == '\\')) r.pop_back();
      std::string alt;
      if (const auto pos = r.rfind("BC7"); pos != std::string::npos && r.find('/', pos) == std::string::npos) {
        alt = r.substr(0, pos) + "ASTC" + r.substr(pos + 3);
      } else {
        alt = r + "-ASTC";
      }
      if (std::filesystem::is_directory(alt, ec)) {
        Log.info("Texture pack: no BC texture support, using the ASTC pack {}", alt);
        root = alt;
      } else {
        Log.warn("Texture pack {}: this GPU has no BC textures and there is no ASTC pack at {}", r, alt);
      }
    }
    const std::filesystem::path base(root);
    for (auto it = std::filesystem::recursive_directory_iterator(base, ec); !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
      if (!it->is_regular_file(ec)) continue;
      auto ext = it->path().extension().string();
      for (auto& ch : ext) ch = char(std::tolower(static_cast<unsigned char>(ch)));
      if (ext != ".png" && ext != ".dds") continue;
      const auto rel = std::filesystem::relative(it->path(), base, ec);
      const int tier = rel.begin() != rel.end() && std::next(rel.begin()) != rel.end() ? tier_of(rel.begin()->string()) : 0;
      auto& v = files[it->path().stem().string()];
      bool dup = false;
      for (const auto& e : v) dup |= e.first == tier;
      if (!dup) v.emplace_back(tier, it->path());
      if (tier && std::find(tiers.begin(), tiers.end(), tier) == tiers.end()) tiers.push_back(tier);
    }
    std::sort(tiers.begin(), tiers.end());
    count = files.size();
    std::string t;
    for (int x : tiers) t += (t.empty() ? "" : ", ") + std::to_string(x) + "x";
    Log.info("texture pack {}: {} textures{}{}", root, count, tiers.empty() ? "" : ", tiers ", t);
    ai_upscale::set_hd_pack_loaded(!files.empty());
  }
  const std::filesystem::path* pick(const std::string& key, int want, int* got = nullptr) const {   // got: the tier of the returned file (0 = flat pack)
    const auto it = files.find(key);
    if (it == files.end()) return nullptr;
    const std::filesystem::path *below = nullptr, *above = nullptr, *flat = nullptr;
    int bt = 0, at = 1 << 20;
    for (const auto& [tier, path] : it->second) {
      if (tier == 0) flat = &path;
      else if (tier <= want && tier > bt) { bt = tier; below = &path; }
      else if (tier > want && tier < at) { at = tier; above = &path; }
    }
    if (got) *got = below ? bt : above ? at : 0;
    return below ? below : above ? above : flat;
  }
};
TexturePack g_texturePack;
std::atomic<bool> g_texturePackOn{true};
std::atomic<bool> g_texturePackFlush{false};
std::atomic<int> g_texturePackTier{4};

// Upscaled textures load in the background: decoding a big PNG (a 4x tier texture is up to 2048x2048) on the render
// thread stalls the game. pack_request(file) queues the decode on worker threads and returns the decoded image once
// ready; until then the caller shows the original texture and remembers the file (CachedTexture::pack).
namespace {
// Pack textures: RGBA8 (PNG or DDS), or GPU-compressed DDS the device can sample (BC with texture-compression-bc,
// ASTC with texture-compression-astc). Compressed sizes must be whole blocks (WebGPU rule).
static bool is_block_compressed(wgpu::TextureFormat f) {
  switch (f) {
  case wgpu::TextureFormat::BC1RGBAUnorm: case wgpu::TextureFormat::BC3RGBAUnorm: case wgpu::TextureFormat::BC7RGBAUnorm:
  case wgpu::TextureFormat::ASTC4x4Unorm: return true;
  default: return false;
  }
}
static bool pack_format_ok(const aurora::gfx::ConvertedTexture& t) {
  if (!t.width || !t.height) return false;
  if (t.format == wgpu::TextureFormat::RGBA8Unorm) return t.data.size() >= size_t(t.width) * t.height * 4;
  const bool bc = t.format == wgpu::TextureFormat::BC1RGBAUnorm || t.format == wgpu::TextureFormat::BC3RGBAUnorm ||
                  t.format == wgpu::TextureFormat::BC7RGBAUnorm;
  const bool astc = t.format == wgpu::TextureFormat::ASTC4x4Unorm;
  if (!(bc && aurora::webgpu::g_bcTexturesSupported) && !(astc && aurora::webgpu::g_astcTexturesSupported)) return false;
  if (t.width % 4 || t.height % 4) return false;
  return t.data.size() >= calc_texture_size(t.format, t.width, t.height, 1);
}
struct PackLoader {
  std::mutex m; std::condition_variable cv;
  std::deque<std::filesystem::path> queue;
  std::unordered_map<std::string, int> state;                                   // 1 queued, 2 ready, 3 failed
  std::unordered_map<std::string, std::shared_ptr<aurora::gfx::ConvertedTexture>> ready;
  std::vector<std::thread> workers; bool stop = false;
  std::atomic<uint32_t> ready_gen{0};
  void start(unsigned want = 0) {
    if (want == 0) want = std::clamp(std::thread::hardware_concurrency() / 4u, 1u, 3u);
    while (workers.size() < want) workers.emplace_back([this] { run(); });
  }
  void run() {
    for (;;) {
      std::filesystem::path f;
      { std::unique_lock l(m); cv.wait(l, [&] { return stop || !queue.empty(); }); if (stop) return; f = queue.front(); queue.pop_front(); }
      auto ext = f.extension().string();
      for (auto& ch : ext) ch = char(std::tolower(static_cast<unsigned char>(ch)));
      auto tex = ext == ".png" ? png::load_png_file(f) : dds::load_dds_file(f);
      std::shared_ptr<aurora::gfx::ConvertedTexture> out;
      if (tex && pack_format_ok(*tex)) {
        tex->mips = 1;  // pack textures are single-level (extra levels in a DDS are ignored)
        out = std::make_shared<aurora::gfx::ConvertedTexture>(std::move(*tex));
      } else if (tex && is_block_compressed(tex->format)) {
        static std::atomic<bool> once{false};
        if (!once.exchange(true))
          Log.warn("texture pack: this GPU cannot sample compressed format {} textures; those keep the original textures ({})",
                   static_cast<uint32_t>(tex->format), f.string());
      } else Log.warn("texture pack: cannot load {} (PNG, RGBA8 or BC1/BC3/BC7/ASTC DDS expected)", f.string());
      { std::lock_guard l(m); const auto k = f.string(); if (out) { ready[k] = out; state[k] = 2; } else state[k] = 3; }
      ready_gen.fetch_add(1, std::memory_order_release);
    }
  }
  // 0 = not ready yet (queued now if new), 1 = ready (*img set, handed over once), -1 = failed.
  // take=false: report readiness only (the per-frame upload budget is spent), keep the image for a later frame.
  int request(const std::filesystem::path& f, std::shared_ptr<aurora::gfx::ConvertedTexture>* img, bool take = true) {
    std::lock_guard l(m);
    const auto k = f.string();
    auto it = state.find(k);
    if (it == state.end()) { start(); state[k] = 1; queue.push_back(f); cv.notify_one(); return 0; }
    if (it->second == 3) return -1;
    if (it->second != 2 || !take) return 0;
    auto r = ready.find(k);
    if (r == ready.end()) { state[k] = 1; queue.push_back(f); cv.notify_one(); return 0; }   // handed over before: decode again
    *img = std::move(r->second); ready.erase(r);
    return 1;
  }
  ~PackLoader() { { std::lock_guard l(m); stop = true; } cv.notify_all(); for (auto& t : workers) t.join(); }
};
PackLoader& pack_loader() { static PackLoader p; return p; }
}  // namespace

// System memory (MiB) from /proc/meminfo: total and currently available. 0 when unknown (non-Linux).
static void sys_mem_mb(uint64_t* total, uint64_t* avail) {
  *total = *avail = 0;
  if (FILE* f = std::fopen("/proc/meminfo", "r")) {
    char line[128]; unsigned long long v;
    while (std::fgets(line, sizeof line, f)) {
      if (std::sscanf(line, "MemTotal: %llu kB", &v) == 1) *total = v >> 10;
      else if (std::sscanf(line, "MemAvailable: %llu kB", &v) == 1) *avail = v >> 10;
    }
    std::fclose(f);
  }
}
// Pack texture budget, picked once from the machine: 30% of the RAM available at startup, at most 25% of total,
// within [512 MiB, 8 GiB] (integrated GPUs share system RAM; more memory = fewer HD reloads). GC_TEX_BUDGET_MB wins.
// Android: the GPU (Adreno / Mali) cannot map a quarter of system RAM as textures; the RP5 (12 GB) ran out of device
// memory (VK_ERROR_OUT_OF_DEVICE_MEMORY, a fatal WebGPU error) preloading ~2.2 GB of 2x textures. The pack cache stays
// under this cap there, at startup and when the live budget grows. GC_TEX_BUDGET_MB still wins.
static uint64_t pack_budget_cap_mb() {
#if defined(__ANDROID__)
  return 768;
#else
  return 8192;
#endif
}
static uint64_t pack_budget_mb() {
  static uint64_t mb = [] {
    if (const char* e = NIMBUS_DEVENV("GC_TEX_BUDGET_MB")) return uint64_t(std::max(64L, std::atol(e)));
    uint64_t total, avail; sys_mem_mb(&total, &avail);
    uint64_t b = total ? std::min(avail * 3 / 10, total / 4) : 1024;
    b = std::clamp<uint64_t>(b, std::min<uint64_t>(512, pack_budget_cap_mb()), pack_budget_cap_mb());
    Log.info("texture pack budget: {} MiB (system {} MiB, available {} MiB; GC_TEX_BUDGET_MB overrides)", b, total, avail);
    return b;
  }();
  return mb;
}
// Live pack budget: starts from pack_budget_mb() and follows the machine's free memory (tex_budget_adapt, called
// from tex_upload_frame every ~300 frames). Fixed when GC_TEX_BUDGET_MB is set.
uint64_t g_packBudgetLive = 0;
// Original textures are cached decoded (RGBA8, 4 bytes a texel), so a stadium-sized scene can hold several hundred
// MiB: Beyblade VForce's battle intro uses ~390 MiB in ~690 textures. A fixed 64 MiB / 512-entry cache evicted
// them every picture and decoded them again (~250 ms a picture on the renderer's GPU thread). Sized from memory
// like the pack budget, smaller: 1/4 of what is available, at most 1/8 of the system, within 256..1024 MiB
// (Android 128..512). GC_TEX_ORIG_MB overrides.
static uint64_t orig_budget_mb() {
  static uint64_t mb = [] {
    if (const char* e = NIMBUS_DEVENV("GC_TEX_ORIG_MB")) return uint64_t(std::max(64L, std::atol(e)));
#if defined(__ANDROID__)
    const uint64_t lo = 128, hi = 512;
#else
    const uint64_t lo = 256, hi = 1024;
#endif
    uint64_t total, avail; sys_mem_mb(&total, &avail);
    const uint64_t b = total ? std::clamp<uint64_t>(std::min(avail / 4, total / 8), lo, hi) : lo;
    Log.info("texture cache budget: {} MiB (system {} MiB, available {} MiB; GC_TEX_ORIG_MB overrides)", b, total, avail);
    return b;
  }();
  return mb;
}
uint64_t texture_cache_byte_limit() {
  if (!g_packBudgetLive) g_packBudgetLive = pack_budget_mb() << 20;
  const uint64_t pack_budget = g_packBudgetLive;
  return ((g_texturePackOn.load(std::memory_order_relaxed) && !g_texturePack.files.empty()) || ai_upscale::is_active()) ? pack_budget : orig_budget_mb() << 20;
}
size_t texture_cache_entry_limit() {
  return 8192;
}

// The pack file for this texture at the current tier, or nullptr.
const std::filesystem::path* pack_file_for(const std::string& key) {
  if (!g_texturePackOn.load(std::memory_order_relaxed) || key.empty()) return nullptr;
  if (!g_texturePack.scanned) g_texturePack.scan();
  if (g_texturePack.files.empty()) return nullptr;
  return g_texturePack.pick(key, g_texturePackTier.load(std::memory_order_relaxed));
}
// Upload a decoded pack image; empty handle if it is not ready yet (or failed).
// HD uploads are spread over frames: a burst of finished decodes (a new scene) uploaded in one frame stalls for
// seconds at the 4x tier. GC_TEX_UPLOAD_MB (default 24) per frame; tex_upload_frame() resets it at each present.
uint64_t g_packUploadBytes = 0;
static void sys_mem_mb(uint64_t* total, uint64_t* avail);
uint64_t pack_upload_budget() {   // MiB per frame: 24 below 16 GiB of RAM, 48 on bigger machines; GC_TEX_UPLOAD_MB wins
  static uint64_t b = [] {
    if (const char* e = NIMBUS_DEVENV("GC_TEX_UPLOAD_MB")) return uint64_t(std::max(1L, std::atol(e))) << 20;
    uint64_t total, avail; sys_mem_mb(&total, &avail);
    return uint64_t(total >= 16384 ? 48 : 24) << 20;
  }();
  return b;
}
// Adapt the pack budget to what the machine is using now: grow toward resident + 30% of free RAM (<= 25% of total,
// within 512 MiB..8 GiB) when memory is plentiful; when it is tight (< 1.5 GiB or < 10% free) shrink to 3/4 of what
// is resident and evict least-recently-used textures at once (they reload from disk when needed again).
void tex_upload_frame_impl() { g_packUploadBytes = 0; }
static TextureHandle upload_pack_image(aurora::gfx::ConvertedTexture* img);
// Preloaded HD textures (loading screen): file -> GPU texture, filled by texture_pack_preload_step().
static std::unordered_map<std::string, TextureHandle> g_packPreloaded;
TextureHandle pack_texture_if_ready(const std::filesystem::path& file, bool* failed = nullptr) {
  if (!g_packPreloaded.empty()) {
    const auto preloaded = g_packPreloaded.find(file.string());
    if (preloaded != g_packPreloaded.end()) {
      if (failed != nullptr)
        *failed = false;
      return preloaded->second;
    }
  }
  std::shared_ptr<aurora::gfx::ConvertedTexture> img;
  const int r = pack_loader().request(file, &img, g_packUploadBytes < pack_upload_budget());
  if (failed) *failed = r < 0;
  if (r != 1 || !img) return {};
  g_packUploadBytes += calc_texture_size(img->format, img->width, img->height, 1);
  return upload_pack_image(img.get());
}
// The upscaler writes 252-254 for texels that were fully opaque (255) on the disc. Budokai's HUD
// alpha test keeps only 255, so the face fill drops and the outline is all that remains.
static void snap_pack_opaque_alpha(aurora::gfx::ConvertedTexture* img) {
  if (img->format != wgpu::TextureFormat::RGBA8Unorm) return;
  const size_t n = size_t(img->width) * img->height;
  if (img->data.size() < n * 4u) return;
  uint8_t* p = img->data.data();
  for (size_t i = 0; i < n; ++i) {
    uint8_t& a = p[i * 4u + 3u];
    if (a >= 252u) a = 255u;
  }
}
static TextureHandle upload_pack_image(aurora::gfx::ConvertedTexture* img) {
  snap_pack_opaque_alpha(img);
  const uint64_t need = calc_texture_size(img->format, img->width, img->height, 1);
  if (img->format == wgpu::TextureFormat::RGBA8Unorm)
    return new_static_texture_2d(img->width, img->height, 1, GX_TF_RGBA8_PC, ArrayRef<uint8_t>{img->data.data(), size_t(need)}, false, "GC Pack Texture");
  // GPU-compressed (BC7 / BC1 / BC3 / ASTC): upload the blocks as they are, no decode.
  const wgpu::Extent3D size{img->width, img->height, 1};
  const wgpu::TextureDescriptor desc{.label = "GC Pack Texture (compressed)", .usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst,
                                     .dimension = wgpu::TextureDimension::e2D, .size = size, .format = img->format, .mipLevelCount = 1, .sampleCount = 1};
  auto texture = webgpu::g_device.CreateTexture(&desc);
  const wgpu::TextureViewDescriptor viewDesc{.label = "GC Pack Texture view", .format = img->format, .dimension = wgpu::TextureViewDimension::e2D, .mipLevelCount = 1};
  auto view = texture.CreateView(&viewDesc);
  auto handle = std::make_shared<TextureRef>(std::move(texture), std::move(view), wgpu::TextureView{}, size, img->format, 1u, InvalidTextureFormat);
  write_texture(*handle, ArrayRef<uint8_t>{img->data.data(), size_t(need)});
  return handle;
}

// ---- gxcore plan -> WebGPU translation ----
// Sampler of one texmap from the plan's host-side sampler fields: the planner has already turned TexMode0/1 into host
// wrap / filter / LOD values. WebGPU has no LOD bias field, so the bias is dropped here.
wgpu::SamplerDescriptor sampler_from_plan(const core::PlanSampler& s) {
  // Host wrap code: 1 repeat, 2 mirrored repeat, anything else clamps.
  const auto wrap = [](uint8_t code) {
    if (code == 2)
      return wgpu::AddressMode::MirrorRepeat;
    return code == 1 ? wgpu::AddressMode::Repeat : wgpu::AddressMode::ClampToEdge;
  };
  const wgpu::FilterMode magF = s.host_mag != 0u ? wgpu::FilterMode::Linear : wgpu::FilterMode::Nearest;
  const wgpu::FilterMode minF = s.host_min != 0u ? wgpu::FilterMode::Linear : wgpu::FilterMode::Nearest;
  // mip code 1 = linear; any other code samples the nearest level ("no mips" relies on the LOD range the planner set)
  const wgpu::MipmapFilterMode mipF =
      s.host_mip == 1u ? wgpu::MipmapFilterMode::Linear : wgpu::MipmapFilterMode::Nearest;
  // anisotropy: a request above 1 is capped at the configured maximum; a maximum of 1 or less turns it off
  const uint16_t limit = webgpu::g_graphicsConfig.textureAnisotropy;
  uint16_t aniso = 1;
  if (s.host_max_anisotropy > 1u && limit > 1u) aniso = std::min<uint16_t>(s.host_max_anisotropy, limit);
  // WebGPU accepts anisotropy only with linear magnification, minification and mip filtering
  if (magF != wgpu::FilterMode::Linear || minF != wgpu::FilterMode::Linear || mipF != wgpu::MipmapFilterMode::Linear)
    aniso = 1;
  wgpu::SamplerDescriptor d{};
  d.label = "texmap sampler";
  d.addressModeU = wrap(s.host_address_u);
  d.addressModeV = wrap(s.host_address_v);
  d.addressModeW = wgpu::AddressMode::Repeat;
  d.magFilter = magF;
  d.minFilter = minF;
  d.mipmapFilter = mipF;
  d.lodMinClamp = std::max(0.f, s.host_lod_min);  // a negative minimum LOD clamps at the base level
  d.lodMaxClamp = std::max(d.lodMinClamp, s.host_lod_max);
  d.maxAnisotropy = aniso;
  return d;
}

// Depth compare by GX code (never, <, ==, <=, >, !=, >=, always; codes past 7 compare always). The EFB depth is
// stored reversed (1 near) when gx::UseReversedZ, which mirrors every ordered comparison.
wgpu::CompareFunction to_compare(core::CompareMode func) {
  using C = wgpu::CompareFunction;
  static constexpr C kForward[8] = {C::Never,   C::Less,     C::Equal,        C::LessEqual,
                                    C::Greater, C::NotEqual, C::GreaterEqual, C::Always};
  static constexpr C kMirrored[8] = {C::Never, C::Greater,  C::Equal,     C::GreaterEqual,
                                     C::Less,  C::NotEqual, C::LessEqual, C::Always};
  const auto code = static_cast<unsigned>(func);
  return code < 8u ? (gx::UseReversedZ ? kMirrored : kForward)[code] : C::Always;
}

// Blend factors (GX_BL_*). With dual-source blending the source-alpha terms read the second fragment output: the real
// alpha, while the first output carries the constant destination alpha.
// Both enums use the GX codes 0-7 (anything above 7 acts as 7): 0 zero, 1 one, 2 / 3 the other side's colour and its
// inverse, 4 / 5 source alpha and its inverse, 6 / 7 destination alpha and its inverse.
static wgpu::BlendFactor blend_factor_from_code(unsigned code, wgpu::BlendFactor other_color,
                                                wgpu::BlendFactor inv_other_color, bool dual_src) {
  using B = wgpu::BlendFactor;
  const B by_code[8] = {B::Zero,
                        B::One,
                        other_color,
                        inv_other_color,
                        dual_src ? B::Src1Alpha : B::SrcAlpha,
                        dual_src ? B::OneMinusSrc1Alpha : B::OneMinusSrcAlpha,
                        B::DstAlpha,
                        B::OneMinusDstAlpha};
  return by_code[std::min(code, 7u)];
}
// The pipeline key's GX source / destination factors into `out` (blend_factor_from_code by side).
static void map_blend_factors(const core::PipelineKey& key, bool dual_src, wgpu::BlendComponent& out) {
  out.srcFactor = blend_factor_from_code(key.src_factor, wgpu::BlendFactor::Dst, wgpu::BlendFactor::OneMinusDst, dual_src);
  out.dstFactor = blend_factor_from_code(key.dst_factor, wgpu::BlendFactor::Src, wgpu::BlendFactor::OneMinusSrc, dual_src);
}
wgpu::BlendFactor to_blend_factor_src(core::SrcBlendFactor f, bool dual_src) {
  return blend_factor_from_code(static_cast<unsigned>(f), wgpu::BlendFactor::Dst, wgpu::BlendFactor::OneMinusDst,
                                dual_src);
}
wgpu::BlendFactor to_blend_factor_dst(core::DstBlendFactor f, bool dual_src) {
  return blend_factor_from_code(static_cast<unsigned>(f), wgpu::BlendFactor::Src, wgpu::BlendFactor::OneMinusSrc,
                                dual_src);
}

// Texture bind group layout of a set of texmaps (bit t = texmap t, 8 at most). Texmap t binds its texture at
// core::texmap_texture_binding(mask, t) and its sampler in the slot after it, fragment stage; only set bits get entries.
// One layout per mask for the life of the process (pipeline worker and GPU thread share it). Mask 1 is the
// single-texmap layout (bindings 0 / 1, whichever texmap that is); mask 0 is an empty layout. A made layout never
// changes, so lookups read it without the lock (taken only to make a mask's layout the first time).
std::mutex g_pipelineLayoutMutex;
absl::flat_hash_map<uint32_t, wgpu::PipelineLayout> g_pipelineLayouts;
// One snapshot is sufficient. Command order separates the copy, its readers
// and the following copy. Only the render worker touches the texture and group.
static const bool g_copyStatsOn = NIMBUS_DEVENV("SAGAS_COPY_STATS") && NIMBUS_DEVENV("SAGAS_COPY_STATS")[0] == '1';
static uint64_t g_priorCopies = 0, g_priorPixels = 0;
static std::array<wgpu::BindGroupLayout, 2> g_priorLayouts;
struct SampleCopy {
  wgpu::RenderPipeline pipeline;
  wgpu::BindGroup group;
  wgpu::TextureView source, destination;
};
static SampleCopy g_priorSamples;
static wgpu::Texture g_priorTexture;
static wgpu::BindGroup g_priorGroup;
static wgpu::Buffer g_priorUniform;
// The caller holds g_pipelineLayoutMutex. Binding 1 supplies GX_SetDstAlpha
// for non-TEV draws, where no pixel constants group is otherwise available.
static wgpu::BindGroupLayout prior_layout_locked(bool multi) {
  auto& layout = g_priorLayouts[multi ? 1u : 0u];
  if (!layout) {
    wgpu::BindGroupLayoutEntry entries[2]{};
    entries[0].visibility = entries[1].visibility = wgpu::ShaderStage::Fragment;
    entries[0].binding = 0;
    entries[0].texture.sampleType = multi ? wgpu::TextureSampleType::UnfilterableFloat : wgpu::TextureSampleType::Float;
    entries[0].texture.multisampled = multi;
    entries[0].texture.viewDimension = wgpu::TextureViewDimension::e2D;
    entries[1].binding = 1;
    entries[1].buffer.type = wgpu::BufferBindingType::Uniform;
    entries[1].buffer.hasDynamicOffset = true;
    entries[1].buffer.minBindingSize = 4;
    const wgpu::BindGroupLayoutDescriptor d{.label="GX prior color", .entryCount=2, .entries=entries};
    layout = webgpu::g_device.CreateBindGroupLayout(&d);
  }
  return layout;
}

// A resolved pixel loses the distinction between untouched samples and
// samples written by the preceding triangle. Preserve them until display.
// Multisample attachments cannot be copied with CopyTextureToTexture.
static void copy_prior_samples(wgpu::CommandEncoder& encoder, const wgpu::TextureView& attachment,
                               const ClipRect& clip) {
  auto& state = g_priorSamples;
  if (!state.pipeline) {
    static constexpr char code[] = R"(
@group(0) @binding(0) var image: texture_multisampled_2d<f32>;
@vertex fn vs(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {
  let corners = array<vec2f,3>(vec2f(-1,-1), vec2f(3,-1), vec2f(-1,3));
  return vec4f(corners[i], 0.0, 1.0);
}
@fragment fn fs(@builtin(position) p: vec4f, @builtin(sample_index) s: u32) -> @location(0) vec4f {
  return textureLoad(image, vec2i(p.xy), i32(s));
}
)";
    wgpu::ShaderSourceWGSL text;
    text.code = code;
    const wgpu::ShaderModuleDescriptor moduleDesc{.nextInChain=&text, .label="GX per-sample copy"};
    auto module = nimbus::pipes::timed_module(nimbus::pipes::kAurora, "gx-sample-copy",
        [&] { return webgpu::g_device.CreateShaderModule(&moduleDesc); });
    const wgpu::ColorTargetState color{.format=g_priorTexture.GetFormat()};
    const wgpu::FragmentState fragment{.module=module, .entryPoint="fs", .targetCount=1, .targets=&color};
    wgpu::RenderPipelineDescriptor desc{};
    desc.label = "GX per-sample copy";
    desc.vertex.module = module;
    desc.vertex.entryPoint = "vs";
    desc.multisample.count = g_priorTexture.GetSampleCount();
    desc.fragment = &fragment;
    state.pipeline = nimbus::pipes::timed(nimbus::pipes::kAurora, "gx-sample-copy", nullptr, 0,
        [&] { return webgpu::g_device.CreateRenderPipeline(&desc); });
    state.destination = g_priorTexture.CreateView();
  }
  if (!state.group || state.source.Get() != attachment.Get()) {
    state.source = attachment;
    const wgpu::BindGroupEntry entry{.binding=0, .textureView=attachment};
    const wgpu::BindGroupDescriptor desc{.layout=state.pipeline.GetBindGroupLayout(0), .entryCount=1, .entries=&entry};
    state.group = webgpu::g_device.CreateBindGroup(&desc);
  }
  const wgpu::RenderPassColorAttachment target{.view=state.destination, .loadOp=wgpu::LoadOp::Clear, .storeOp=wgpu::StoreOp::Store};
  const wgpu::RenderPassDescriptor desc{.label="GX sample copy", .colorAttachmentCount=1, .colorAttachments=&target};
  auto pass = encoder.BeginRenderPass(&desc);
  pass.SetPipeline(state.pipeline);
  pass.SetBindGroup(0, state.group);
  pass.SetScissorRect(uint32_t(clip.x), uint32_t(clip.y), uint32_t(clip.width), uint32_t(clip.height));
  pass.Draw(3);
  pass.End();
}

wgpu::BindGroup snapshot_color(wgpu::CommandEncoder& encoder, const wgpu::Texture& source,
                               const wgpu::TextureView& attachment, uint32_t samples, const ClipRect& clip) {
  const bool multi = samples > 1;
  if (!g_priorTexture || samples != g_priorTexture.GetSampleCount() || source.GetWidth() != g_priorTexture.GetWidth() ||
      source.GetHeight() != g_priorTexture.GetHeight() || source.GetFormat() != g_priorTexture.GetFormat()) {
    wgpu::TextureDescriptor desc{};
    desc.label = "GX window prior color";
    desc.format = source.GetFormat();
    desc.size = {source.GetWidth(), source.GetHeight(), 1};
    desc.sampleCount = samples;
    desc.usage = wgpu::TextureUsage::TextureBinding |
                 (multi ? wgpu::TextureUsage::RenderAttachment : wgpu::TextureUsage::CopyDst);
    g_priorSamples = {};
    g_priorTexture = webgpu::g_device.CreateTexture(&desc);
    g_priorGroup = {};
  }
  if (!g_priorGroup || g_priorUniform.Get() != g_uniformBuffer.Get()) {
    g_priorUniform = g_uniformBuffer;
    const wgpu::BindGroupEntry entries[] = {
      {.binding=0, .textureView=g_priorTexture.CreateView()},
      {.binding=1, .buffer=g_priorUniform, .size=4}
    };
    std::lock_guard lock(g_pipelineLayoutMutex);
    const wgpu::BindGroupDescriptor d{.label="GX prior color", .layout=prior_layout_locked(multi),
                                      .entryCount=2, .entries=entries};
    g_priorGroup = webgpu::g_device.CreateBindGroup(&d);
  }
  const wgpu::Origin3D origin{uint32_t(clip.x),uint32_t(clip.y),0};
  const wgpu::TexelCopyTextureInfo from{.texture=source, .origin=origin};
  const wgpu::TexelCopyTextureInfo to{.texture=g_priorTexture, .origin=origin};
  const wgpu::Extent3D size{uint32_t(clip.width), uint32_t(clip.height), 1};
  if (multi) copy_prior_samples(encoder, attachment, clip);
  else encoder.CopyTextureToTexture(&from, &to, &size);
  if (g_copyStatsOn) {
    ++g_priorCopies;
    g_priorPixels += uint64_t(size.width) * size.height;
  }
  return g_priorGroup;
}

std::mutex g_texLayoutMutex;
std::array<wgpu::BindGroupLayout, 256> g_texLayouts;
std::array<std::atomic<bool>, 256> g_texLayoutMade{};
const wgpu::BindGroupLayout& texture_bind_group_layout(uint32_t used_mask = 1) {
  used_mask &= 0xffu;
  wgpu::BindGroupLayout& cached = g_texLayouts[used_mask];
  if (g_texLayoutMade[used_mask].load(std::memory_order_acquire)) return cached;
  std::lock_guard lock(g_texLayoutMutex);
  if (!cached) {
    // per used texmap: its texture, then its sampler in the next binding (bindings from the shared rule, shader.hpp)
    std::array<wgpu::BindGroupLayoutEntry, 16> e{};
    uint32_t n = 0;
    for (uint32_t map = 0; map < 8u; ++map) {
      if (((used_mask >> map) & 1u) == 0u) continue;
      const uint32_t at = core::texmap_texture_binding(used_mask, map);
      e[n].binding = at;
      e[n].visibility = wgpu::ShaderStage::Fragment;
      e[n].texture.sampleType = wgpu::TextureSampleType::Float;
      e[n].texture.viewDimension = wgpu::TextureViewDimension::e2D;
      e[n + 1].binding = at + 1u;
      e[n + 1].visibility = wgpu::ShaderStage::Fragment;
      e[n + 1].sampler.type = wgpu::SamplerBindingType::Filtering;
      n += 2;
    }
    wgpu::BindGroupLayoutDescriptor d{};
    d.label = "texmap bind group layout";
    d.entryCount = n;
    d.entries = e.data();
    cached = webgpu::g_device.CreateBindGroupLayout(&d);
    g_texLayoutMade[used_mask].store(true, std::memory_order_release);
  }
  return cached;
}

// Decoded-texture cache key: where the texels live and how they are read, plus one hash over the texel bytes and the
// palette bytes in use. Equal CI texels with another palette decode again; a guest buffer rewritten with other
// contents (another image, the next video frame) misses; unchanged RAM (replays) keeps hitting. Direct-colour formats
// carry zero TLUT fields.
struct TextureKey {
  uint64_t content_hash = 0;
  std::array<uint32_t, 8> source{};  // address, size, format, width, height, TLUT address / format / entries
  uint8_t ai_ak_tag = 0;             // 0 = AI off, 1 = AI ak_override 0 (non-coverage/opaque), 2 = AI ak_override -1 (auto/coverage)
  bool operator==(const TextureKey&) const = default;
  template <typename H>
  friend H AbslHashValue(H h, const TextureKey& k) {
    return H::combine(std::move(h), k.content_hash, k.source, k.ai_ak_tag);
  }
};
// Multiple valid palette/content variants can share a guest address. Evicting
// solely by address thrashes when a frame alternates between those variants.
// Keep the complete content key, with bounded LRU residency instead.
// pack: the pack file this entry is waiting for (empty = final); the original is shown until the background decode
// of that file is ready, then the entry is upgraded in place on its next use.
struct TextureStyle {
  std::array<float,4> mean{0.f,0.f,0.f,0.f};
  uint64_t identity = 0;
  int role = -1; // -1 automatic; 0 explicitly excluded
  float gain = 1.f;
  bool valid = false;
};
struct CachedTexture {TextureHandle handle;uint64_t bytes;uint64_t last_use;std::string pack;TextureStyle style;uint8_t ai_state=0;};
struct AiInflight {
  TextureKey key;
  TextureKey partner_key{};
  uint64_t ckey = 0;
  bool is_dual_ia8 = false;
};
struct AiHashEntry {
  TextureHandle hd;
  TextureHandle partner_hd;
  uint64_t bytes = 0;
  uint64_t last_use = 0;
};
// Byte-bounded 4x upscaled texture cache keyed by (mode, content_hash ^ partner_hash, dims, borders, ak_ov).
absl::flat_hash_map<uint64_t, AiHashEntry> g_aiHashCache;
uint64_t g_aiHashCacheBytes = 0;
uint64_t g_aiHashClock = 0;
void ai_hash_cache_put(uint64_t ckey, TextureHandle hd0, TextureHandle hd1) {
  const uint64_t limit = ai_upscale::hash_cache_byte_limit();
  const uint64_t c0 = hd0 ? calc_texture_size(hd0->format, hd0->size.width, hd0->size.height, hd0->mipCount) : 0ull;
  const uint64_t c1 = hd1 ? calc_texture_size(hd1->format, hd1->size.width, hd1->size.height, hd1->mipCount) : 0ull;
  const uint64_t total = c0 + c1;
  if (auto old = g_aiHashCache.find(ckey); old != g_aiHashCache.end()) {
    g_aiHashCacheBytes = (g_aiHashCacheBytes >= old->second.bytes) ? (g_aiHashCacheBytes - old->second.bytes) : 0ull;
    g_aiHashCache.erase(old);
  }
  while (!g_aiHashCache.empty() && (g_aiHashCache.size() >= 512u || g_aiHashCacheBytes + total > limit)) {
    auto vic = std::min_element(g_aiHashCache.begin(), g_aiHashCache.end(),
                                [](const auto& a, const auto& b) { return a.second.last_use < b.second.last_use; });
    g_aiHashCacheBytes = (g_aiHashCacheBytes >= vic->second.bytes) ? (g_aiHashCacheBytes - vic->second.bytes) : 0ull;
    g_aiHashCache.erase(vic);
  }
  if (total <= limit) {
    g_aiHashCache.emplace(ckey, AiHashEntry{std::move(hd0), std::move(hd1), total, ++g_aiHashClock});
    g_aiHashCacheBytes += total;
  }
}
uint64_t ai_cache_key(ai_upscale::AiMode mode, uint64_t h0, uint64_t h1, uint32_t w, uint32_t h, uint32_t bu, uint32_t bv, int32_t ak_ov = -1) {
  uint64_t k = h0 ^ (h1 * 0x9e3779b97f4a7c15ull) ^ (uint64_t(mode) << 56);
  k ^= (uint64_t(w) << 32) | (uint64_t(h) << 16) | (uint64_t(uint32_t(ak_ov + 2)) << 8) | (uint64_t(bu) << 4) | uint64_t(bv);
  k ^= k >> 33; k *= 0xff51afd7ed558ccdull; k ^= k >> 33;
  return k;
}
absl::flat_hash_map<uint64_t, AiInflight> g_aiInflight;
uint64_t g_aiNextJobId = 1;
uint64_t g_aiLastDrainFrame = 0;
uint64_t g_aiRetryFrame = 0;
uint32_t g_aiRetriesThisFrame = 0;
uint32_t gx_to_ai_format_id(uint32_t gx_fmt) {
  switch (gx_fmt) {
    case 0x06u: return 0u;  // RGBA8 -> rgba8_direct
    case 0x0Eu: return 1u;  // CMPR -> gc_cmpr
    case 0x05u: return 2u;  // RGB5A3 -> gc_rgb5a3
    case 0x04u: return 3u;  // RGB565 -> gc_rgb565
    case 0x08u: return 4u;  // CI4 -> gc_ci4
    case 0x09u: return 5u;  // CI8 -> gc_ci8
    default:    return 0u;  // I4/I8/IA4/IA8 -> rgba8_direct
  }
}
absl::flat_hash_map<TextureKey, CachedTexture> g_textureCache;
// Per-slot bound (t820 patch_texslots.py): a slot that changes contents every frame (FMV frames, per-frame
// buffers) keeps at most kTexSlotKeep contents in the cache instead of filling the pack-sized budget with dead
// frames (uncapped: hundreds per second -> VK_ERROR_OUT_OF_DEVICE_MEMORY on Adreno).
constexpr size_t kTexSlotKeep = 16;
struct TextureSlotKey {
  uint32_t address, size, format, width, height, tlut_address;
  bool operator==(const TextureSlotKey&) const = default;
  template <typename H> friend H AbslHashValue(H h, const TextureSlotKey& k) {
    return H::combine(std::move(h), k.address, k.size, k.format, k.width, k.height, k.tlut_address);
  }
};
absl::flat_hash_map<TextureSlotKey, std::deque<TextureKey>> g_textureSlots;
struct AiSlotSeen { uint64_t frame = 0; uint64_t content_hash = 0; };
absl::flat_hash_map<TextureSlotKey, AiSlotSeen> g_aiSlotFrame;
// Budget: originals are small (64 MB is plenty); an upscaled pack needs far more (a 4x 512x512 texture is 16 MB),
// otherwise HD textures evict each other every frame and re-load endlessly. GC_TEX_BUDGET_MB overrides the pack budget.
uint64_t texture_cache_byte_limit();
size_t texture_cache_entry_limit();
#define TextureCacheByteLimit texture_cache_byte_limit()
#define TextureCacheEntryLimit texture_cache_entry_limit()
uint64_t g_textureCacheClock=0;
TextureCacheTally g_textureCacheStats;
void tex_budget_adapt() {
  if (NIMBUS_DEVENV("GC_TEX_BUDGET_MB") || !g_texturePackOn.load(std::memory_order_relaxed) || g_texturePack.files.empty()) return;
  uint64_t total, avail; sys_mem_mb(&total, &avail);
  if (!total) return;
  const uint64_t resident = g_textureCacheStats.resident_bytes >> 20, old = g_packBudgetLive >> 20;
  uint64_t want;
  if (avail < 1536 || avail * 10 < total) want = std::max<uint64_t>(256, resident * 3 / 4);          // tight: shed
  else want = std::clamp<uint64_t>(std::min(resident + avail * 3 / 10, total / 4), std::min<uint64_t>(512, pack_budget_cap_mb()), pack_budget_cap_mb());   // room: grow
  if (want == old) return;
  g_packBudgetLive = want << 20;
  if (want < old) Log.info("texture pack budget {} -> {} MiB (memory tight: {} MiB free)", old, want, avail);
  while (!g_textureCache.empty() && g_textureCacheStats.resident_bytes > g_packBudgetLive) {
    auto victim = std::min_element(g_textureCache.begin(), g_textureCache.end(), [](const auto& a, const auto& b) { return a.second.last_use < b.second.last_use; });
    g_textureCacheStats.resident_bytes -= victim->second.bytes; g_textureCache.erase(victim); ++g_textureCacheStats.evictions;
  }
}
// GPU textures made by EFB copies (GXCopyTex / GXCopyDisp), by guest physical destination address. A draw sampling
// that address uses the copy instead of decoding guest RAM (a texture copy's bytes exist only on the GPU), and the
// present shows the display copy made there. The gx layer's copy maps are keyed by host pointers; this one by address.
absl::flat_hash_map<uint32_t, TextureHandle> g_efbCopyTextures;
// What each (non-display) copy was, so a later texture at the same address that is not that copy any more is decoded
// from guest RAM instead of sampling the stale copy (B-124, 2026-10-31): the copy's guest size and format, and a hash
// of the RAM under it at copy time (a GPU copy never writes guest RAM, so RAM that changed means the CPU loaded
// something else there).
struct EfbCopyInfo { uint32_t width, height, format, bytes; uint64_t ram_hash; uint32_t stride = 0; };
// A texture copy sampled through a larger texture descriptor with the copy's own row pitch: on the console the
// copy's texels sit at the top-left of that texture (the rest is whatever RAM holds). Seen at bind time, applied
// from the next copy to that address on (placed_copy_size). Budokai 1 and 2 sample their 320x112 shadow map as a
// 640x224 texture; stretched over it, every shadow came out twice as large and twice as far from the origin.
struct PlacedCopy { uint32_t width, height; };
absl::flat_hash_map<uint32_t, PlacedCopy> g_placedCopies;
// Placed copy base addresses that also receive tiled sub-rectangle copies at positive byte offsets (e.g. split-screen
// left + right half GXCopyTex sharing one full-width row stride).
absl::flat_hash_map<uint32_t, bool> g_placedSubCopies;
struct GxTileDims { uint32_t w, h, bytes; };
static GxTileDims gx_tile_dims(uint32_t format) {
  const bool four_bit = format == GX_TF_I4 || format == GX_TF_C4 || format == GX_TF_CMPR || format == GX_CTF_R4 ||
                        format == GX_CTF_Z4;
  const uint32_t tile_w = format == GX_TF_RGBA8 ? 4u : four_bit ? 8u : (format == GX_TF_I8 || format == GX_TF_IA4 ||
                          format == GX_TF_C8 || format == GX_CTF_RA4 || format == GX_CTF_A8 || format == GX_CTF_R8 ||
                          format == GX_CTF_G8 || format == GX_CTF_B8 || format == GX_TF_Z8 || format == GX_CTF_Z8M ||
                          format == GX_CTF_Z8L) ? 8u : 4u;
  const uint32_t tile_h = four_bit ? 8u : 4u;
  const uint32_t tile_bytes = format == GX_TF_RGBA8 || format == GX_TF_Z24X8 ? 64u : 32u;
  return {tile_w, tile_h, tile_bytes};
}
// Bytes per row of tiles of a GX texture `width` texels wide (4-bit formats: 8x8 tiles of 32 bytes; RGBA8: 4x4
// tiles of 64; every other format: 32-byte tiles four rows high).
static uint32_t gx_tile_row_bytes(uint32_t width, uint32_t format) {
  const auto d = gx_tile_dims(format);
  return (width + d.w - 1u) / d.w * d.bytes;
}
absl::flat_hash_map<uint32_t, EfbCopyInfo> g_efbCopyInfo;
uint64_t g_efbCopyStale = 0;
uint64_t g_displayCopies = 0;  // display (XFB) copies so far: the picture number the frame dump / digest uses
// SAGAS_COPY_STATS=1 (measurement only, record thread): what each EFB copy destination feeds. Per guest address:
// copies, how often a draw sampled / the present showed the latest copy, and copies overwritten before anything used
// them (dead). Printed every 300 display copies.
struct CopyStat { uint64_t copies = 0, sampled = 0, presented = 0, dead = 0; bool used = true, xfb = false;
                  uint32_t fmt = 0, w = 0, h = 0, srcW = 0, srcH = 0, pass = 0; };
static std::map<uint32_t, CopyStat> g_copyStats;
static void copy_stat_use(uint32_t address, bool presented) {
  auto it = g_copyStats.find(address);
  if (it == g_copyStats.end()) return;
  (presented ? it->second.presented : it->second.sampled)++;
  it->second.used = true;
}
// Textures previously used at an address, by (address, size, kind), so copies of different sizes to one address
// reuse their own texture instead of creating a new one each time (Sagas makes a 64x64 and a full-frame display
// copy to the same address every frame: without this, a new full-resolution texture per frame - 30 MB at 5x,
// zeroed by the kernel on first use). A same-size re-copy already reused its texture in place.
struct EfbCopyPoolKey {
  uint32_t address, width, height, kind;
  bool operator==(const EfbCopyPoolKey&) const = default;
  template <typename H> friend H AbslHashValue(H h, const EfbCopyPoolKey& k) {
    return H::combine(std::move(h), k.address, k.width, k.height, k.kind);
  }
};
absl::flat_hash_map<EfbCopyPoolKey, TextureHandle> g_efbCopyPool;

// ---- XFB presentation ----
// XFB pictures converted straight from guest RAM (no display-copy texture at that address, e.g. a frame the CPU
// wrote), per physical address: the texture and the bytes and geometry it was made from.
struct RamXfb {
  TextureHandle handle;
  uint64_t hash = 0;
  uint32_t width = 0, height = 0, stride = 0;
};
absl::flat_hash_map<uint32_t, RamXfb> g_xfbRamTextures;
// The newest display copy written to RAM: its row stride in bytes (BP 0x4D x 32) and its XFB row count (from the BP
// 0x4E y-scale; 0 = the VI height applies). The RAM presenter reads XFBs with them.
uint32_t g_lastXfbStride = 0;
uint32_t g_lastXfbLines = 0;
std::atomic<unsigned long long> g_dstAlphaFallbacks{0};
unsigned long long dst_alpha_fallbacks() noexcept { return g_dstAlphaFallbacks.load(std::memory_order_relaxed); }

// The XFB extent the RAM presenter reads at an address: the VI frame-buffer width, the newest display copy's row
// count and stride (else the VI height and two bytes a pixel). False when the size cannot be a YUYV picture.
static bool xfb_ram_extent(uint32_t& width, uint32_t& height, uint32_t& stride) noexcept {
  const Vec2<uint32_t> vi_size = vi::configured_fb_size();  // the XFB size
  width = vi_size.x;
  height = g_lastXfbLines != 0u ? g_lastXfbLines : vi_size.y;
  if (width < 2u || (width & 1u) != 0u || height == 0u || width > 720u || height > 1024u) return false;
  stride = std::max(width * 2u, g_lastXfbStride);
  stride = (stride + 1u) & ~1u;
  return true;
}
// A display copy's RAM identity: the hash of the guest RAM bytes the copy covers (its stride times its rows, not the
// VI frame-buffer size: memory past the copy's last row is the game's own) when the copy was made (copies are not
// written to RAM unless xfb_copy_to_ram is on). Changed bytes there afterwards mean the CPU wrote a picture of its
// own into the XFB (a movie player decoding straight to the frame buffer, as Power Rangers: Dino Thunder's Bink
// player does): on the console that picture is what VI scans out, so it replaces the GPU copy.
// Taught by Cars: its 640x448 display copies sit in a 480-row VI buffer whose last 32 rows the game uses for other
// data; hashing 480 rows took those writes for a CPU picture and flashed mostly-zero (green) frames.
struct XfbCopyRam {
  uint64_t hash = 0;
  uint32_t bytes = 0;
};
absl::flat_hash_map<uint32_t, XfbCopyRam> g_xfbCopyRamHash;
static uint64_t xfb_ram_hash(uint32_t physical_address, uint32_t bytes) noexcept {
  const void* data = nullptr;
  uint32_t available = 0;
  if (bytes == 0u || !guest_ram(physical_address, bytes, &data, &available) || data == nullptr) return 0;
  // Twice a picture (the copy, then its present) over some 600 KB the game hardly ever writes. With the host's write
  // tracking a 4 KiB page's hash stands until the page is written, so only written pages are read again; the result is
  // the hash of the pages' hashes. Without tracking every page is read, as before.
  struct Page { uint64_t hash; uint32_t stamp; };
  struct Last { const uint8_t* data = nullptr; uint32_t size = 0, stamp = 0; uint64_t hash = 0; std::vector<Page> pages; };
  static absl::flat_hash_map<uint32_t, Last> g_last;  // GPU thread
  const auto* bytes_at = static_cast<const uint8_t*>(data);
  const uint32_t size = std::min(bytes, available);
  Last& last = g_last[physical_address];
  const bool known = last.data == bytes_at && last.size == size;
  if (known && core::gpu_mirror_same(bytes_at, size, last.stamp)) return last.hash;
  if (!known) {
    last.data = bytes_at;
    last.size = size;
    last.pages.assign((size + 4095u) / 4096u, Page{0u, 0u});
  }
  last.stamp = core::gpu_mirror_watch(bytes_at, size);  // before the read
  for (uint32_t p = 0; p < last.pages.size(); ++p) {
    const uint8_t* at = bytes_at + size_t(p) * 4096u;
    const uint32_t n = std::min(4096u, size - p * 4096u);
    Page& page = last.pages[p];
    if (page.stamp != 0u && core::gpu_mirror_same(at, n, page.stamp)) continue;
    page.stamp = core::gpu_mirror_stamp(at, n);  // before the read
    page.hash = XXH3_64bits(at, n);
  }
  XXH3_state_t state;
  XXH3_64bits_reset(&state);
  for (const Page& page : last.pages) XXH3_64bits_update(&state, &page.hash, sizeof page.hash);
  return last.hash = XXH3_64bits_digest(&state);
}
// True when those bytes are all zero: not a picture (zero YUYV is solid green), the game cleared the memory.
static bool xfb_ram_blank(uint32_t physical_address, uint32_t bytes) noexcept {
  const void* data = nullptr;
  uint32_t available = 0;
  if (bytes == 0u || !guest_ram(physical_address, bytes, &data, &available) || data == nullptr) return false;
  const auto* p = static_cast<const uint8_t*>(data);
  const uint32_t n = std::min(bytes, available);
  for (uint32_t i = 0; i < n; ++i)
    if (p[i] != 0u) return false;
  return true;
}
std::atomic<unsigned long long> g_xfbCpuPictures{0};
std::atomic<unsigned long long> g_xfbBlankRam{0};

const TextureHandle* lookup_xfb_texture(uint32_t physical_address) noexcept {
  if (physical_address == 0u) return nullptr;
  // a display copy made on the GPU to this address, unless the CPU has written a picture there since
  if (const auto it = g_efbCopyTextures.find(physical_address); it != g_efbCopyTextures.end() && it->second) {
    const auto id = gfx::xfb_copy_to_ram() ? g_xfbCopyRamHash.end() : g_xfbCopyRamHash.find(physical_address);
    const bool have = id != g_xfbCopyRamHash.end();
    const uint64_t now = have ? xfb_ram_hash(physical_address, id->second.bytes) : 0u;
    if (static int tr = NIMBUS_DEVENV("AURORA_TRACE_XFB") ? 400 : 0; tr > 0 && tr--)
      Log.info("[xfb] lookup {:08x} to_ram={} have={} bytes={} copy_hash={:016x} ram_hash={:016x}", physical_address,
               gfx::xfb_copy_to_ram(), have, have ? id->second.bytes : 0u, have ? id->second.hash : 0ull, now);
    if (!have || id->second.hash == 0u || now == id->second.hash) {
      if (g_copyStatsOn) copy_stat_use(physical_address, true);
      return &it->second;
    }
    // Changed to all zero bytes: the game cleared the memory, it did not draw there. Keep the copy, and take the
    // cleared bytes as its new RAM identity so a picture the CPU writes later is still seen.
    if (xfb_ram_blank(physical_address, id->second.bytes)) {
      const auto n = ++g_xfbBlankRam;
      if (n <= 4u || n % 1024u == 0u)
        Log.info("XFB at {:08x}: guest RAM cleared after the display copy: showing the copy ({} so far)", physical_address, n);
      id->second.hash = now;
      if (g_copyStatsOn) copy_stat_use(physical_address, true);
      return &it->second;
    }
    const auto n = ++g_xfbCpuPictures;
    if (n <= 4u || n % 1024u == 0u)
      Log.info("XFB at {:08x}: the CPU wrote a picture over the display copy: showing guest RAM ({} so far)", physical_address, n);
    g_xfbCopyRamHash.erase(id);
    g_efbCopyTextures.erase(it);
  }
  // No GPU copy: convert the 4:2:2 YUYV picture in guest RAM, at the VI frame-buffer size.
  uint32_t width = 0, height = 0, stride = 0;
  if (!xfb_ram_extent(width, height, stride)) return nullptr;
  const uint32_t need = stride * height;
  const void* data = nullptr;
  uint32_t available = 0;
  if (!guest_ram(physical_address, need, &data, &available)) return nullptr;
  const uint64_t hash = XXH3_64bits(data, need);
  RamXfb& rec = g_xfbRamTextures[physical_address];
  if (rec.handle && rec.hash == hash && rec.width == width && rec.height == height && rec.stride == stride) {
    return &rec.handle;
  }
  rec = RamXfb{};  // the slot stays (empty) if the conversion below fails
  static std::vector<uint8_t> rgba;
  rgba.resize(size_t(width) * height * 4u);
  const auto* const yuyv = static_cast<const uint8_t*>(data);
  const bool decoded = ngx::yuyv_decode_rgba8(yuyv, width, height, stride, rgba.data());
  // A pixel pair of four zero bytes is memory nothing has written yet, not a picture (it would decode to solid green):
  // here display copies are not written to RAM, so a movie player that has drawn only the top rows of its first frame
  // over a copy (Power Rangers: Dino Thunder's Bink) leaves zeros below, where the console would show the copy's
  // black. Shown black.
  if (decoded)
    for (uint32_t y = 0; y < height; ++y)
      for (uint32_t x = 0; x + 1u < width; x += 2u) {
        const uint8_t* q = yuyv + size_t(y) * stride + size_t(x) * 2u;
        if ((q[0] | q[1] | q[2] | q[3]) != 0u) continue;
        uint8_t* o = rgba.data() + (size_t(y) * width + x) * 4u;
        o[0] = o[1] = o[2] = 0u; o[3] = 255u;
        o[4] = o[5] = o[6] = 0u; o[7] = 255u;
      }
  // A movie stored as two TV fields: both shown at once, everything that moves is fringed (Finding Nemo's Pixar logo).
  if (decoded) weave_fringes_to_even_field(rgba.data(), width, height);
  if (static int tz = NIMBUS_DEVENV("AURORA_TRACE_XFB") ? 60 : 0; tz > 0 && tz--) {
    uint32_t zero = 0, first_row = height, last_row = 0;
    for (uint32_t y = 0; y < height; ++y) {
      bool any = false;
      for (uint32_t x = 0; x < width * 2u; ++x) {
        if (yuyv[size_t(y) * stride + x] == 0u) ++zero; else any = true;
      }
      if (any) { first_row = std::min(first_row, y); last_row = y; }
    }
    auto px = [&](uint32_t x, uint32_t y) { const size_t o = (size_t(y) * width + x) * 4u; return (uint32_t(rgba[o]) << 16) | (uint32_t(rgba[o + 1]) << 8) | rgba[o + 2]; };
    Log.info("[xfb] RAM {:08x} zero bytes {}/{}, rows with data {}..{}, quarter px {:06x} {:06x} {:06x} {:06x}", physical_address, zero,
             width * 2u * height, first_row, last_row, px(width / 4, height / 4), px(3 * width / 4, height / 4), px(width / 4, 3 * height / 4),
             px(3 * width / 4, 3 * height / 4));
  }
  if (static int tr = NIMBUS_DEVENV("AURORA_TRACE_XFB") ? 60 : 0; tr > 0 && tr--)
    Log.info("[xfb] RAM {:08x} {}x{} stride {} decoded={} mid {:02x}{:02x}{:02x}{:02x}", physical_address, width, height, stride, decoded,
             rgba[(size_t(height / 2) * width + width / 2) * 4], rgba[(size_t(height / 2) * width + width / 2) * 4 + 1],
             rgba[(size_t(height / 2) * width + width / 2) * 4 + 2], rgba[(size_t(height / 2) * width + width / 2) * 4 + 3]);
  if (!decoded) return nullptr;
  const ArrayRef<uint8_t> pixels{rgba.data(), rgba.size()};
  // Written now: this frame's present samples it (a queued upload would land a frame late, and with a game that
  // rewrites its XFBs every frame every picture would be shown before its upload: black).
  TextureHandle handle = new_rgba8_texture_now(width, height, pixels, "GXCore XFB from RAM");
  if (!handle) return nullptr;
  rec = RamXfb{std::move(handle), hash, width, height, stride};
  return &rec.handle;
}

// ---- pipelines ----
// (t820) compatibility mode: @interpolate(flat) is (flat, first), not supported there; (flat, either) is.
static void lfx_compat_flat(std::string& code) {
  const std::string from = "@interpolate(flat)", to = "@interpolate(flat, either)";
  for (size_t p = code.find(from); p != std::string::npos; p = code.find(from, p + to.size())) code.replace(p, from.size(), to);
}
wgpu::RenderPipeline build_draw_pipeline(const PlanPipelineConfig& config) {
  core::PipelineKey mask_key;
  const uint8_t maskRole = uint8_t(config.compactVertices >> kStyleMaskShift);
  const bool surfaceOutput = (config.compactVertices & kStyleSurfaceTarget) != 0;
  if (maskRole) {
    mask_key = config.key;
    mask_key.shader.use_dst_alpha = 0; mask_key.shader.rgba6_format = 0;
    if (maskRole==7u) { mask_key.shader.litchan[0].cel=0; mask_key.shader.litchan[1].cel=0; }
    if (mask_key.src_factor==1u && mask_key.dst_factor==1u) mask_key.shader.litchan[1].cel |= core::kStyleAddOne;
  }
  const core::PipelineKey& key = maskRole ? mask_key : config.key;
  static const bool locations_set = [] {  // (t820) the device limit, once, before the first shader
    wgpu::Limits l{}; webgpu::g_device.GetLimits(&l);
    if (l.maxInterStageShaderVariables != 0 && l.maxInterStageShaderVariables != WGPU_LIMIT_U32_UNDEFINED)
      core::set_max_inter_stage_locations(l.maxInterStageShaderVariables);
    return true;
  }();
  (void)locations_set;
  const bool dual = webgpu::g_graphicsConfig.dualSourceBlending;
  const bool ordered = !maskRole && core::pixels::ordered(key, dual);
  const bool dual_src = !maskRole && core::pixels::dualOutput(key, dual);
  const bool compact = (config.compactVertices & 1u) != 0;
  core::WgslOptions options;
  if (const auto mask = (config.compactVertices >> kFieldMaskShift) & 3u) {
    options.field_mask = uint8_t(mask);
    options.efb_scale = uint8_t((config.compactVertices >> kFieldScaleShift) & 31u);
  }
  std::string wgsl = (ordered || dual_src)
      ? core::pixels::shader(key, dual, compact, options, config.msaaSamples > 1)
      : core::draw_shader_wgsl(key.shader, compact,
                               maskRole ? uint8_t(maskRole | (key.blend_enable ? 0u : 0x80u)) : 0u, surfaceOutput, options);
  if (!webgpu::g_hasCoreFeatures) lfx_compat_flat(wgsl);  // (t820) GLES: flat -> flat, either
  // GPU cost experiments (CHANGE PIXELS; measurement only, never a default): SAGAS_EXP_FS=1 makes every fragment
  // shader return a constant at once (no texturing, TEV math or alpha test: the pass's ALU share); SAGAS_EXP_NOBLEND=1
  // turns blending off (the pass's blend/ROP share).
  if (static const bool exp_fs = NIMBUS_DEVENV("SAGAS_EXP_FS") && NIMBUS_DEVENV("SAGAS_EXP_FS")[0] == '1'; exp_fs) {
    const bool frag_out = wgsl.find("-> FragOut {") != std::string::npos;
    const std::string head = frag_out ? "fn fs_main(in: VertexOut) -> FragOut {\n" : "fn fs_main(in: VertexOut) -> @location(0) vec4f {\n";
    if (const auto at = wgsl.find(head); at != std::string::npos) {
      std::string early;
      if (frag_out) {
        early = "    if (true) { var o: FragOut; o.color = vec4f(0.5, 0.5, 0.5, 0.5);";
        if (wgsl.find("blend_src: vec4f") != std::string::npos) early += " o.blend_src = vec4f(0.5, 0.5, 0.5, 0.5);";
        if (wgsl.find("@builtin(frag_depth) depth") != std::string::npos) early += " o.depth = in.pos.z;";
        early += " return o; }\n";
      } else {
        early = "    if (true) { return vec4f(0.5, 0.5, 0.5, 0.5); }\n";
      }
      wgsl.insert(at + head.size(), early);
    }
  }
  // NIMBUS_WGSL_DUMP=DIR: write every generated shader to DIR/<hash of the pipeline config>.wgsl (compare builds by
  // diffing two dumps: the same config must give the same text).
  if (static const char* dump = NIMBUS_DEVENV("NIMBUS_WGSL_DUMP"); dump && *dump) {
    const std::size_t h = std::hash<std::string_view>{}(
        std::string_view(reinterpret_cast<const char*>(&config), sizeof config));
    char path[1024];
    std::snprintf(path, sizeof path, "%s/%016zx.wgsl", dump, h);
    if (FILE* f = std::fopen(path, "wb")) {
      std::fwrite(wgsl.data(), 1, wgsl.size(), f);
      std::fclose(f);
    }
  }
  wgpu::ShaderSourceWGSL source;
  source.code = wgsl.c_str();
  const std::string label = fmt::format("GXCore pipeline {:016x}", static_cast<uint64_t>(xxh3_hash(config)));
  const wgpu::ShaderModuleDescriptor moduleDescriptor{.nextInChain = &source, .label = label.c_str()};
  const wgpu::ShaderModule module = nimbus::pipes::timed_module(nimbus::pipes::kAurora, "gxcore", [&] { return webgpu::g_device.CreateShaderModule(&moduleDescriptor); });
  const core::ShaderKey& sk = key.shader;
  const bool tev = sk.tev_valid, textured = sk.textured;
  const uint32_t tex_mask = textured ? core::texture_layout_mask(core::used_texmap_mask(key.shader)) : 1u;
  // Pipeline layout: 0 static, 1 vertex constants, then 2 pixel constants + 3 textures (TEV) or 2 textures (non-TEV);
  // untextured pipelines stop before the texture group. One layout per combination, shared by all pipelines.
  wgpu::PipelineLayout pipelineLayout;
  {
    const bool multi = ordered && config.msaaSamples > 1;
    const uint32_t id = (multi ? 0x800u : 0u) | (ordered ? 0x400u : 0u) | (tev ? 0x200u : 0u) | (textured ? 0x100u | (tex_mask & 0xffu) : 0u);
    std::lock_guard lock(g_pipelineLayoutMutex);
    wgpu::PipelineLayout& cached = g_pipelineLayouts[id];
    if (!cached) {
      std::vector<wgpu::BindGroupLayout> groups{ordered ? prior_layout_locked(multi) : g_staticBindGroupLayout, g_uniformBindGroupLayout};
      if (tev) groups.push_back(g_uniformBindGroupLayout);
      if (textured) groups.push_back(texture_bind_group_layout(tex_mask));
      wgpu::PipelineLayoutDescriptor d{};
      d.label = "draw plan pipeline layout";
      d.bindGroupLayoutCount = static_cast<uint32_t>(groups.size());
      d.bindGroupLayouts = groups.data();
      cached = webgpu::g_device.CreatePipelineLayout(&d);
    }
    pipelineLayout = cached;
  }
  // Vertex inputs of the fixed post-decode vertex: exactly one attribute per input the WGSL declares (pos, position
  // matrix index, both colours and the eight raw texcoords always; normal / texture matrix indices / binormal /
  // tangent when the shader reads them). A shader without one of the optional inputs reads its cached uniform value.
  bool emboss = false;
  for (uint32_t i = 0; i < key.shader.num_tex_gens && i < core::kMaxTexGens; ++i)
    if (key.shader.tex_gens[i].texgentype == static_cast<uint8_t>(core::TexGenType::EmbossMap)) emboss = true;
  std::vector<wgpu::VertexAttribute> attributes;
  attributes.reserve(16);
  const auto fixed = [&](uint32_t offset, wgpu::VertexFormat format, uint32_t location) {
    attributes.push_back(wgpu::VertexAttribute{.format = format, .offset = offset, .shaderLocation = location});
  };
  fixed(core::kVertexPosOffset, wgpu::VertexFormat::Float32x3, 0);
  fixed(core::kVertexPosMtxOffset, wgpu::VertexFormat::Uint32, 1);
  fixed(core::kVertexColor0Offset, wgpu::VertexFormat::Float32x4, 2);
  fixed(core::kVertexColor1Offset, wgpu::VertexFormat::Float32x4, 3);
  for (uint32_t t = 0; t < core::kMaxTexGens; ++t)
    fixed(core::kVertexUvOffset + 8u * t, wgpu::VertexFormat::Float32x2, 4u + t);
  if ((key.shader.lit_valid != 0u || emboss || core::normal_texgen(key.shader)) && key.shader.has_vertex_normal != 0u)
    fixed(core::kVertexNormalOffset, wgpu::VertexFormat::Float32x3, 12);
  if (key.shader.has_tex_mtx_idx != 0u) fixed(core::kVertexTexMtxIdxOffset, wgpu::VertexFormat::Uint32x2, 13);
  if (emboss && key.shader.has_vertex_binormal != 0u)
    fixed(core::kVertexBinormalOffset, wgpu::VertexFormat::Float32x3, 14);
  if (emboss && key.shader.has_vertex_tangent != 0u)
    fixed(core::kVertexTangentOffset, wgpu::VertexFormat::Float32x3, 15);
  if ((config.compactVertices & 1u) != 0) {
    // Same @locations, packed: only the inputs the shader declares.
    const core::CompactVertexLayout layout =
        core::compact_vertex_layout(key.shader);
    attributes.resize(2);
    auto add = [&](std::int32_t offset, wgpu::VertexFormat format,
                   std::uint32_t location) {
      if (offset >= 0)
        attributes.push_back(wgpu::VertexAttribute{
            .format = format,
            .offset = static_cast<uint64_t>(offset),
            .shaderLocation = location,
        });
    };
    add(layout.color0, wgpu::VertexFormat::Unorm8x4, 2);
    add(layout.color1, wgpu::VertexFormat::Unorm8x4, 3);
    for (std::uint32_t t = 0; t < core::kMaxTexGens; ++t)
      add(layout.uv[t], wgpu::VertexFormat::Float32x2, 4u + t);
    add(layout.normal, wgpu::VertexFormat::Float32x3, 12);
    add(layout.texmtxidx, wgpu::VertexFormat::Uint32x2, 13);
    add(layout.binormal, wgpu::VertexFormat::Float32x3, 14);
    add(layout.tangent, wgpu::VertexFormat::Float32x3, 15);
  }
  // Dawn releases differ in member declaration order; assign by name.
  wgpu::VertexBufferLayout vertexLayout{};
  vertexLayout.arrayStride =
      (config.compactVertices & 1u) != 0
          ? core::compact_vertex_layout(key.shader).stride
          : core::kVertexStrideBytes;
  vertexLayout.stepMode = wgpu::VertexStepMode::Vertex;
  vertexLayout.attributeCount = attributes.size();
  vertexLayout.attributes = attributes.data();
  // Matrix-palette slot (shader.hpp palette_slot_location): buffer 1 steps per instance over the static slot buffer
  // (begin_pass binds it), so each sub-draw's firstInstance selects its slot without Dawn's GL first-instance uniform.
  const uint32_t slotLocation = core::palette_slot_location(key.shader);
  const wgpu::VertexAttribute slotAttribute{.format = wgpu::VertexFormat::Uint32, .offset = 0, .shaderLocation = slotLocation};
  wgpu::VertexBufferLayout layouts[2] = {vertexLayout, {}};
  layouts[1].arrayStride = sizeof(uint32_t);
  layouts[1].stepMode = wgpu::VertexStepMode::Instance;
  layouts[1].attributeCount = 1;
  layouts[1].attributes = &slotAttribute;
  // Depth (GX_SetZMode): the compare applies only with the test on; writes need the test and the update bit.
  wgpu::DepthStencilState depth{};
  depth.format = webgpu::g_graphicsConfig.depthFormat;
  depth.depthWriteEnabled = key.depth_test != 0u && key.depth_update != 0u;
  depth.depthCompare = wgpu::CompareFunction::Always;
  if (key.depth_test != 0u) depth.depthCompare = to_compare(core::CompareMode(key.depth_func));
  // With no dual-source feature a destination snapshot supplies the blend and alpha result.
  if (key.shader.use_dst_alpha != 0u && !dual_src) g_dstAlphaFallbacks.fetch_add(1, std::memory_order_relaxed);
  // GX blending, alpha the same as colour: subtract is dst - src at full weight; blend adds with the mapped factors;
  // neither writes the source (One / Zero, add).
  wgpu::BlendComponent mix{};
  mix.operation = key.blend_subtract != 0u ? wgpu::BlendOperation::ReverseSubtract : wgpu::BlendOperation::Add;
  mix.srcFactor = wgpu::BlendFactor::One;
  mix.dstFactor = key.blend_subtract != 0u ? wgpu::BlendFactor::One : wgpu::BlendFactor::Zero;
  if (key.blend_subtract == 0u && key.blend_enable != 0u) map_blend_factors(key, dual_src, mix);
  wgpu::BlendState blend{};
  blend.color = mix;
  blend.alpha = mix;
  static const bool exp_noblend = NIMBUS_DEVENV("SAGAS_EXP_NOBLEND") && NIMBUS_DEVENV("SAGAS_EXP_NOBLEND")[0] == '1';
  if (dual_src) {
    blend.alpha.operation = wgpu::BlendOperation::Add;
    blend.alpha.srcFactor = wgpu::BlendFactor::One;
    blend.alpha.dstFactor = wgpu::BlendFactor::Zero;
  }
  const bool blends = !ordered && !exp_noblend && (key.blend_enable != 0u || key.blend_subtract != 0u || dual_src);
  wgpu::ColorTargetState target{};
  target.format = webgpu::g_graphicsConfig.surfaceConfiguration.format;
  target.blend = blends ? &blend : nullptr;
  target.writeMask = (key.color_update != 0u ? wgpu::ColorWriteMask::Red | wgpu::ColorWriteMask::Green |
                                                    wgpu::ColorWriteMask::Blue
                                              : wgpu::ColorWriteMask::None) |
                     (key.alpha_update != 0u ? wgpu::ColorWriteMask::Alpha : wgpu::ColorWriteMask::None);
  if (maskRole) {
    target.format = wgpu::TextureFormat::RGBA8Unorm;
    // Independent maximum coverage in R fighter / G energy / B smoke.
    blend.color = {.operation = wgpu::BlendOperation::Max, .srcFactor = wgpu::BlendFactor::One, .dstFactor = wgpu::BlendFactor::One};
    blend.alpha = blend.color;
    target.blend = &blend; target.writeMask = wgpu::ColorWriteMask::All;
    depth.depthWriteEnabled = false;
    if(maskRole==7u) {
      // Keep the last visible native reflective layer's alpha and surface together.
      target.blend=nullptr;target.writeMask=wgpu::ColorWriteMask::Alpha;
      depth.depthCompare=gx::UseReversedZ?wgpu::CompareFunction::GreaterEqual:wgpu::CompareFunction::LessEqual;
    }
    // Equality is included: the captured fighter already wrote the depth.
    if (depth.depthCompare == wgpu::CompareFunction::Less) depth.depthCompare = wgpu::CompareFunction::LessEqual;
    if (depth.depthCompare == wgpu::CompareFunction::Greater) depth.depthCompare = wgpu::CompareFunction::GreaterEqual;
  }
  wgpu::FragmentState fragment{};
  fragment.module = module;
  fragment.entryPoint = "fs_main";
  std::array<wgpu::ColorTargetState,2> targets{target,wgpu::ColorTargetState{.format=wgpu::TextureFormat::RGBA16Float,
    .writeMask=maskRole==7u?wgpu::ColorWriteMask::All:wgpu::ColorWriteMask::None}};
  fragment.targetCount = surfaceOutput?2u:1u;
  fragment.targets = targets.data();
  wgpu::RenderPipelineDescriptor desc{};
  desc.label = label.c_str();
  desc.layout = pipelineLayout;
  desc.vertex.module = module;
  desc.vertex.entryPoint = "vs_main";
  desc.vertex.bufferCount = slotLocation != core::kPaletteSlotNone ? 2u : 1u;
  desc.vertex.buffers = layouts;
  desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
  desc.primitive.frontFace = wgpu::FrontFace::CW;
  // GX back / front culling maps across; none and all draw both faces (cull-all draws never get here)
  static constexpr wgpu::CullMode kCull[4] = {wgpu::CullMode::None, wgpu::CullMode::Back, wgpu::CullMode::Front,
                                              wgpu::CullMode::None};
  desc.primitive.cullMode = kCull[key.cull_mode & 3u];
  desc.depthStencil = &depth;
  desc.multisample.count = std::max(config.msaaSamples, 1u);
  desc.fragment = &fragment;
  // pipes-counted-by: pipeline_cache.cpp build_counted (build_draw_pipeline is only called through find_pipeline / the cache warm-up)
  return webgpu::g_device.CreateRenderPipeline(&desc);
}

// ---- encoding (render worker) ----
// SAGAS_BIND_ONCE=1 binds the index buffer once per pass and the
// vertex buffer once per run of same-stride draws; each draw then addresses its range with firstIndex / baseVertex
// (the gxcore draw shaders do not read vertex_index, so baseVertex changes nothing they see). Another draw type in
// the pass, or a new pass, rebinds (reset_pass_bindings).
static bool bind_once(){static const bool on=NIMBUS_DEVENV("SAGAS_BIND_ONCE")&&NIMBUS_DEVENV("SAGAS_BIND_ONCE")[0]=='1';return on;}
static struct { WGPURenderPassEncoder pass=nullptr; WGPUBuffer vb=nullptr, ib=nullptr; uint64_t vbOffset=0; uint32_t vbStride=0; } g_bound;
void reset_pass_bindings() { g_bound = {}; }
// At every render pass's start: the matrix-palette slot buffer on vertex buffer 1 (the palette pipelines' second
// layout; the pass keeps it, other draw types bind buffer 0 only), and the SAGAS_BIND_ONCE state forgotten.
void begin_pass(const wgpu::RenderPassEncoder& pass) {
  g_bound = {};
  if (g_paletteSlotBuffer) pass.SetVertexBuffer(1, g_paletteSlotBuffer, 0, wgpu::kWholeSize);
}
static bool render_impl(const PlanDrawCmd& data, const wgpu::RenderPassEncoder& pass, const SubDrawArena& subDraws,const StyleMaskDraw* saved, const SubDraw* part = nullptr) {

  const auto* snapshot=saved?saved->snapshot.get():nullptr;
  const auto& vertexBuffer=snapshot?snapshot->vertices:g_vertexBuffer;
  const auto& indexBuffer=snapshot?snapshot->indices:g_indexBuffer;
  const auto& uniformGroup=snapshot?snapshot->uniformGroup:g_uniformBindGroup;
  const auto& largeGroup=snapshot?snapshot->largeGroup:g_uniformBindGroupLarge;
  if (!bind_pipeline(data.pipeline, pass)) {
    return false;  // pipeline still compiling: the draw is skipped this frame
  }
  // group 1: vertex constants (the large window for matrix palettes); then a TEV draw's pixel constants; textures last
  const uint32_t vertex_constants = data.uniformRange.offset;
  pass.SetBindGroup(1, data.largeUniform ? largeGroup : uniformGroup, 1, &vertex_constants);
  uint32_t next_group = 2;
  if (data.tev) {
    const uint32_t pixel_constants = data.pixelUniformRange.offset;
    pass.SetBindGroup(next_group, uniformGroup, 1, &pixel_constants);
    ++next_group;
  }
  if (data.textureBindGroup != 0) pass.SetBindGroup(next_group, snapshot?saved->savedTexture:find_bind_group(data.textureBindGroup));
  uint32_t firstIndex = 0;
  int32_t baseVertex = 0;
  if (bind_once()) {
    if (g_bound.pass != pass.Get()) { g_bound = {}; g_bound.pass = pass.Get(); }
    if (g_bound.ib != indexBuffer.Get()) {
      pass.SetIndexBuffer(indexBuffer, wgpu::IndexFormat::Uint16, 0, wgpu::kWholeSize);
      g_bound.ib = indexBuffer.Get();
    }
    firstIndex = static_cast<uint32_t>(data.idxRange.offset / sizeof(uint16_t));
    const uint32_t stride = data.vertexStride;
    if (g_bound.vb == vertexBuffer.Get() && g_bound.vbStride == stride && data.vertRange.offset >= g_bound.vbOffset &&
        (data.vertRange.offset - g_bound.vbOffset) % stride == 0 && (data.vertRange.offset - g_bound.vbOffset) / stride <= INT32_MAX) {
      baseVertex = static_cast<int32_t>((data.vertRange.offset - g_bound.vbOffset) / stride);
    } else {
      pass.SetVertexBuffer(0, vertexBuffer, data.vertRange.offset, wgpu::kWholeSize);
      g_bound.vb = vertexBuffer.Get(); g_bound.vbOffset = data.vertRange.offset; g_bound.vbStride = stride;
    }
  } else {
    const Range v = data.vertRange, x = data.idxRange;  // this draw's own ranges
    pass.SetVertexBuffer(0, vertexBuffer, v.offset, v.size);
    pass.SetIndexBuffer(indexBuffer, wgpu::IndexFormat::Uint16, x.offset, x.size);
  }
  if (part) {
    pass.DrawIndexed(part->indexCount, 1, firstIndex + part->firstIndex, baseVertex, part->firstInstance);
    return true;
  }
  if (data.subCount != 0) {  // matrix palette: same state, one call per palette slot's index range
    for (uint32_t i = 0; i < data.subCount; ++i) {
      const SubDraw& s = snapshot?saved->savedSubdraws[i]:subDraws.at(data.subFirst + i);
      pass.DrawIndexed(s.indexCount, 1, firstIndex + s.firstIndex, baseVertex, s.firstInstance);
    }
    return true;
  }
  pass.DrawIndexed(data.indexCount, 1, firstIndex, baseVertex, 0);
  return true;
}
bool render(const PlanDrawCmd& data, const wgpu::RenderPassEncoder& pass, const SubDrawArena& subDraws,
            const SubDraw* part) {
  return render_impl(data, pass, subDraws, nullptr, part);
}


namespace lfx { void reset_history(); }
void drop_cached_textures() {
  lfx::reset_history();
  // decoded textures with their slot history, EFB copy textures and their pool, RAM XFB textures; then the counters
  g_textureCache = {};
  g_textureSlots = {};
  g_efbCopyTextures = {};
  g_efbCopyInfo = {};
  g_placedCopies = {};
  g_placedSubCopies = {};
  g_efbCopyPool = {};
  g_xfbRamTextures = {};
  g_xfbCopyRamHash = {};
  ai_upscale::cancel_all();
  g_aiInflight.clear(); g_aiSlotFrame.clear(); g_aiHashCache.clear(); g_aiHashCacheBytes = 0; g_aiLastDrainFrame = 0;
  g_textureCacheClock = 0;
  g_textureCacheStats.resident_bytes = g_textureCacheStats.entries = 0;
}
const TextureCacheTally& texture_cache_tally() { return g_textureCacheStats; }
void set_texture_pack_enabled(bool on) { if (g_texturePackOn.exchange(on) != on) g_texturePackFlush.store(true); }
void flush_texture_cache() { g_texturePackFlush.store(true); }
bool texture_pack_enabled() { return g_texturePackOn.load(); }
bool has_texture_pack() {
  if (!g_texturePack.scanned) g_texturePack.scan();
  return !g_texturePack.files.empty();
}
void set_texture_pack_tier(int tier) {
  tier = std::clamp(tier, 1, 16);
  if (g_texturePackTier.exchange(tier) != tier) {
    g_packPreloaded.clear();  // another tier now: free the preloaded one (the new tier loads on demand)
    if (g_texturePackOn.load()) g_texturePackFlush.store(true);
  }
}

// --- HD texture preload (loading screen). Every file of the tier the game will use is decoded on worker threads and
// uploaded to the GPU before the game starts, so a texture's first use shows the HD version at once: no
// original-then-HD swap, no per-frame upload throttling. Skipped (on-demand loading as before) when the pack is off or
// the tier would not fit the texture budget. GC_TEX_PRELOAD=0 turns it off.
namespace {
struct PackPreload {
  bool started = false, active = false;
  std::vector<std::filesystem::path> pending;
  size_t total = 0, done = 0, failed = 0;
  uint64_t bytes = 0;
};
PackPreload g_preload;
// GPU size of a pack file without decoding it: DDS payload, or the PNG's upscaled size from its key (tex1_WxH_...).
uint64_t pack_file_gpu_bytes(const std::filesystem::path& f, int tier) {
  std::error_code ec;
  auto ext = f.extension().string();
  for (auto& ch : ext) ch = char(std::tolower(static_cast<unsigned char>(ch)));
  if (ext == ".dds") { const auto sz = std::filesystem::file_size(f, ec); return ec ? 0 : sz; }
  unsigned w = 0, h = 0;
  if (std::sscanf(f.filename().string().c_str(), "tex1_%ux%u_", &w, &h) == 2) return uint64_t(w) * tier * h * tier * 4;
  return 0;
}
}  // namespace
size_t texture_pack_preload_start() {
  if (g_preload.started) return g_preload.total;
  g_preload.started = true;
  if (const char* e = NIMBUS_DEVENV("GC_TEX_PRELOAD"); e && e[0] == '0') return 0;
  if (!g_texturePackOn.load()) return 0;
  if (!g_texturePack.scanned) g_texturePack.scan();
  if (g_texturePack.files.empty()) return 0;
  const int tier = g_texturePackTier.load();
  uint64_t estimate = 0;
  std::vector<std::filesystem::path> files;
  files.reserve(g_texturePack.files.size());
  for (const auto& [name, _] : g_texturePack.files)
    { int got = 0;   // the estimate uses the tier of the file picked: a missing tier falls back to the next one up (1x wanted, 2x..4x shipped = 4..16x the bytes)
      if (const auto* f = g_texturePack.pick(name, tier, &got)) { files.push_back(*f); estimate += pack_file_gpu_bytes(*f, got ? got : tier); } }
  const uint64_t budget = g_packBudgetLive ? g_packBudgetLive : pack_budget_mb() << 20;
  if (estimate > budget * 9 / 10) {
    Log.info("texture pack: not preloading the {}x tier ({} MiB > 90% of the {} MiB budget); textures load on demand",
             tier, estimate >> 20, budget >> 20);
    return 0;
  }
  g_preload.pending = std::move(files);
  g_preload.total = g_preload.pending.size();
  g_preload.active = true;
  pack_loader().start(std::max(2u, std::thread::hardware_concurrency() > 4 ? std::thread::hardware_concurrency() - 4 : 2u));
  for (const auto& f : g_preload.pending) { std::shared_ptr<aurora::gfx::ConvertedTexture> none; pack_loader().request(f, &none, false); }
  Log.info("texture pack: preloading {} textures of the {}x tier (~{} MiB)", g_preload.total, tier, estimate >> 20);
  return g_preload.total;
}
bool texture_pack_preload_step(size_t& done, size_t& total, uint64_t max_bytes) {
  total = g_preload.total;
  if (!g_preload.active) { done = total; return true; }
  uint64_t uploaded = 0;
  for (size_t i = 0; i < g_preload.pending.size() && uploaded < max_bytes;) {
    std::shared_ptr<aurora::gfx::ConvertedTexture> img;
    const int r = pack_loader().request(g_preload.pending[i], &img, true);
    if (r == 0) { ++i; continue; }
    if (r == 1 && img) {
      if (auto h = upload_pack_image(img.get())) { g_packPreloaded[g_preload.pending[i].string()] = h; g_preload.bytes += calc_texture_size(img->format, img->width, img->height, 1); }
      uploaded += calc_texture_size(img->format, img->width, img->height, 1);
    } else ++g_preload.failed;
    ++g_preload.done;
    g_preload.pending[i] = std::move(g_preload.pending.back());
    g_preload.pending.pop_back();
  }
  done = g_preload.done;
  if (g_preload.pending.empty()) {
    g_preload.active = false;
    Log.info("texture pack: preloaded {} textures ({} MiB on the GPU, {} not loadable)", g_packPreloaded.size(), g_preload.bytes >> 20, g_preload.failed);
    return true;
  }
  return false;
}
int texture_pack_tier() { return g_texturePackTier.load(); }
void set_texture_pack_root(const std::string& dir) {
  g_texturePackRootOverride = dir;
  g_texturePack = TexturePack{};  // rescan on next use
  g_packPreloaded.clear();
  ai_upscale::set_hd_pack_loaded(false);
}
TexturePackInfo texture_pack_info() {
  if (!g_texturePack.scanned) g_texturePack.scan();
  return {g_texturePack.root, g_texturePack.count, g_texturePack.tiers};
}

// Lighting FX (LIGHTING_FX_STATUS.md; design NIMBUS_LIGHTING_FX_FOR_OPUS.md). Env only, all off by default:
// NIMBUS_LFX_STATS=1 counters, NIMBUS_LFX_SHADOWS=1 hard-edged game shadows (9 = tint the receivers),
// NIMBUS_LFX_KILIGHT=1 ki lights (9 = tint the light-source draws). Off: no key byte, no pass split, no extra work
// beyond one predictable branch per draw and copy. Tag byte: ShaderKey::litchan[2].cel (a padding byte; key size and
// pipeline cache version unchanged), set on a copy of the key at submit (never in the plan, so plan digests and
// batching are untouched).
namespace lfx {
// Effective settings. Snapshot of the live requests (set_lighting_fx / set_world_fx, from the F1 menu every frame)
// with the environment overrides applied; refreshed on the record thread when a request changes.
struct Env {
  int shadows = 0, kilight = 0, stats = 0, cel = 0, afx = 0, lines = 0, impact = 0;
  float flash_cap=0.25f;
  uint32_t wfx = 0;     // WorldFx bits in effect (0 when the group is off)
  int wfx_debug = 0;    // NIMBUS_WFX=9: tint sky / water / fogged draws
  int clouds = 1;       // cloud layers 1..3
  int wfx_stats = 0;    // NIMBUS_WFX_STATS=1
};
static int env_int_v(const char* e, int def) { return e && *e ? std::atoi(e) : def; }   // 2.2 NOPROF: the value of a dev switch read with NIMBUS_DEVENV
static int env_int(const char* n, int def) { return env_int_v(NIMBUS_DEVENV(n), def); }   // the visual style overrides are dev switches (NULL in a final release renderer)
std::atomic<int> g_req_shadows{0}, g_req_kilight{0}, g_req_clouds{1}, g_req_cel{0}, g_req_afx{0};
std::atomic<bool> g_style_history{false};
std::atomic<bool> g_req_classic{false};
std::atomic<int> g_req_lines{0},g_req_impact{0},g_req_flash{25};
visual::Events g_events;
std::atomic<uint32_t> g_req_wfx{0}, g_req_gen{1};
std::atomic<bool> g_req_group{false};
Env g_env;
uint32_t g_env_gen = 0;
static void invalidate_shadow_images();
static void refresh_env() {
  static const int e_shadows = env_int_v(NIMBUS_DEVENV("NIMBUS_LFX_SHADOWS"), -1), e_kilight = env_int_v(NIMBUS_DEVENV("NIMBUS_LFX_KILIGHT"), -1),
                   e_stats = env_int_v(NIMBUS_DEVENV("NIMBUS_LFX_STATS"), 0), e_group = env_int_v(NIMBUS_DEVENV("NIMBUS_WFX"), -1),
                   e_preset = env_int_v(NIMBUS_DEVENV("NIMBUS_WFX_PRESET"), -1), e_clouds = env_int_v(NIMBUS_DEVENV("NIMBUS_WFX_CLOUD_LAYERS"), -1),
                   e_wstats = env_int_v(NIMBUS_DEVENV("NIMBUS_WFX_STATS"), 0);
  static const auto e_keys = [] {
    std::array<int, 10> k{};
    for (int i = 0; i < 10; ++i) {
      std::string n = "NIMBUS_WFX_";
      for (const char* c = kWorldFxKeys[i] + 4; *c; ++c) n += char(std::toupper(static_cast<unsigned char>(*c)));
      k[i] = env_int(n.c_str(), -1);
    }
    return k;
  }();
  const int old_kilight = g_env.kilight, old_afx = g_env.afx, old_shadows=g_env.shadows;
  g_env.cel = core::stylize_cel_mode(); g_env.afx = core::stylize_afx_mode();
  static const int lines=env_int_v(NIMBUS_DEVENV("NIMBUS_AFX_LINES"),-1), impact=env_int_v(NIMBUS_DEVENV("NIMBUS_AFX_IMPACT"),-1), cap=env_int_v(NIMBUS_DEVENV("NIMBUS_AFX_FLASH_MAX"),-1);
  g_env.lines=g_env.afx && (lines>=0?lines:g_req_lines.load(std::memory_order_relaxed));
  g_env.impact=g_env.afx && (impact>=0?impact:g_req_impact.load(std::memory_order_relaxed));
  g_env.flash_cap=float(std::clamp(cap>=0?cap:g_req_flash.load(std::memory_order_relaxed),0,40))*0.01f;
  const uint32_t old_wfx = g_env.wfx;
  g_env.shadows = e_shadows >= 0 ? e_shadows : g_req_shadows.load(std::memory_order_relaxed);
  g_env.kilight = e_kilight >= 0 ? e_kilight : g_req_kilight.load(std::memory_order_relaxed);
  g_env.stats = e_stats;
  g_env.wfx_stats = e_wstats;
  uint32_t f = g_req_wfx.load(std::memory_order_relaxed);
  int clouds = g_req_clouds.load(std::memory_order_relaxed);
  if (e_preset >= 0 && e_preset < 4 && e_preset != 0) {
    f = kWorldFxPreset[e_preset];
    clouds = kWorldFxPresetClouds[e_preset];
  }
  for (int i = 0; i < 10; ++i)
    if (e_keys[i] >= 0) f = e_keys[i] ? (f | (1u << i)) : (f & ~(1u << i));
  if (e_keys[2] > 1) clouds = e_keys[2];  // NIMBUS_WFX_CLOUDS=N: N layers
  if (e_clouds > 0) clouds = e_clouds;
  bool group = g_req_group.load(std::memory_order_relaxed);
  if (e_group >= 0) group = e_group != 0;
  // the environment alone (keys or a preset, no group variable) also turns the group on
  if (e_group < 0 && (e_preset > 0 || std::any_of(e_keys.begin(), e_keys.end(), [](int v) { return v > 0; })))
    group = true;
  g_env.wfx_debug = e_group == 9 ? 9 : 0;
  g_env.wfx = group ? f : 0u;
  g_env.clouds = std::clamp(clouds, 1, 3);
  if (core::stylize_suppressed()) { g_env.cel=g_env.afx=g_env.kilight=g_env.shadows=g_env.wfx_debug=g_env.lines=g_env.impact=0; g_env.wfx=0; }
  if(old_shadows!=g_env.shadows)invalidate_shadow_images();
  if (g_env.cel || g_env.afx || g_env.kilight || g_env.shadows || g_env.wfx) g_style_history.store(true, std::memory_order_relaxed);
  // texture mean colours (ki-light colour, sky tone) are taken at decode: re-decode once when they become needed
  const bool means_now = g_env.kilight != 0 || g_env.afx != 0 || g_env.wfx != 0;
  const bool means_before = old_kilight != 0 || old_afx != 0 || old_wfx != 0;
  if (means_now && !means_before && g_env_gen != 0) g_texturePackFlush.store(true);
}
const Env& env() { return g_env; }
// Anything to do for this draw/copy (also picks up a changed live setting).
bool any() {
  const uint32_t gen = g_req_gen.load(std::memory_order_acquire);
  if (gen != g_env_gen) {
    refresh_env();
    g_env_gen = gen;
  }
  return g_env.cel != 0 || g_env.afx != 0 || g_env.shadows != 0 || g_env.kilight != 0 || g_env.stats != 0 || g_env.wfx != 0 || g_env.wfx_debug != 0 ||
         g_env.wfx_stats != 0;
}
bool wants_tex_means() { return g_env.kilight != 0 || g_env.afx != 0 || g_env.wfx != 0; }
// Non-display EFB copies seen (dest address -> last copy), so a draw sampling one is known to sample the EFB.
struct CopyInfo {
  uint32_t format = 0, width = 0, height = 0;
  uint64_t picture = 0;
  uint32_t tone = 0;  // 0x01RRGGBB: every draw since the previous copy wrote this constant colour (shadow casters)
  uint32_t logicalWidth=0,logicalHeight=0;
};
// Constant-colour tracking for the caster tone: the colour of the draws since the last copy when all of them output
// one TEV colour register (stage 0: a = b = c = 0, d = CPREV/C0/C1/C2, one stage), else 0.
uint32_t g_tone = 0;
bool g_tone_mixed = false;
bool g_mask_casters=true;
uint32_t g_mask_caster_vertices=0;
absl::flat_hash_map<uint32_t, CopyInfo> g_copies;
struct Stats {
  uint64_t pictures = 0;
  uint64_t copies = 0, copies_small = 0, draws = 0, persp = 0, ortho = 0, efb_samplers = 0, receivers = 0,
           fx_a = 0, fx_a_verts = 0, ortho_after_persp = 0;
} g_stats, g_pic;
struct KiStats {
  uint64_t raw = 0, merged = 0, shown = 0, posts = 0, splits_failed = 0;
} g_ki;
uint64_t g_picture = 0;
uint64_t g_stats_in_between = 0;  // frame-interpolation in-between pictures drawn
uint64_t g_ib_xfb = 0, g_ib_posts = 0, g_ib_draws = 0;  // display copies, post passes and draws in them
bool g_in_between = false;     // frame interpolation in-between picture (no tracking update)
uint64_t g_scene_frames = 0;  // real pictures with a 3D scene (scrolling time base: 30 per second)
float scene_time() { return (float(g_scene_frames) - (g_in_between ? 0.5f : 0.f)) / 30.f; }
struct WfxStats { uint64_t sky = 0, water = 0, fog = 0, sky_verts = 0; } g_wstats;
uint32_t g_pic_persp = 0;     // perspective draws in this picture (a scene picture has >= 20; the shadow pass has ~6)
bool g_sky_base_done = false; // the first sky-dome layer of this picture was seen (the painted sky goes on it only)
std::vector<std::string> g_recent;  // NIMBUS_LFX_STATS: summaries of the draws since the last copy (caster dump)
bool g_seen_persp = false, g_ortho_mark = false;
// Picture trace (NIMBUS_LFX_STATS=1): the event sequence of a few pictures, run-length coded:
// P perspective draw, O ortho draw, R receiver (samples a non-display EFB copy), A additive FX, C<fmt>:<w>x<h> copy.
std::string g_trace;
char g_trace_last = 0;
uint32_t g_trace_run = 0;
static bool tracing() { return env().stats != 0 && (g_picture % 600) >= 300 && (g_picture % 600) < 306; }
static void trace_flush() {
  if (g_trace_run) {
    g_trace += g_trace_last;
    if (g_trace_run > 1) g_trace += std::to_string(g_trace_run);
    g_trace += ' ';
  }
  g_trace_run = 0;
  g_trace_last = 0;
}
static void trace_event(char c) {
  if (!tracing()) return;
  if (c != g_trace_last) trace_flush();
  g_trace_last = c;
  ++g_trace_run;
}
static bool perspective(const core::VertexShaderConstants& k) {
  return k.projection[3][3] == 0.f && k.projection[3][2] != 0.f;
}
// Additive effect draw (the AFX class-A test, computed here so it works with NIMBUS_AFX off): perspective,
// textured, unlit, depth-tested without z-write, SrcAlpha|One / One.
static bool additive_fx(const core::DrawPlan& p) {
  const auto& pk = p.pipeline;
  const auto& k = pk.shader;
  return perspective(p.constants) && k.num_tex_gens != 0u && !core::directional_lighting(k) && pk.depth_test != 0u &&
         pk.depth_update == 0u && pk.blend_enable != 0u && (pk.src_factor == 4u || pk.src_factor == 1u) &&
         pk.dst_factor == 1u;
}
// Shadow receiver: samples a small non-display EFB copy through a projective (STQ) texgen and multiplies the EFB
// colour by it (DstClr/Zero). In Sagas: ShadowMgr's 64x64 RGB565 copy, one ~200-vertex ground patch per picture.
static bool is_receiver(const core::DrawPlan& p, const CopyInfo& c) {
  const auto& pk = p.pipeline;
  if(c.format==GX_CTF_R4 && c.logicalWidth<=256u && c.logicalHeight<=256u)
    return pk.blend_enable && pk.src_factor==4u && pk.dst_factor==5u && pk.depth_test && !pk.depth_update &&
      pk.shader.num_tex_gens && perspective(p.constants);
  return c.format != 0xFu && pk.blend_enable != 0u && pk.src_factor == 2u && pk.dst_factor == 0u &&
         pk.shader.num_tex_gens != 0u && pk.shader.tex_gens[0].projection != 0u && perspective(p.constants);
}
// The first texmap of the draw that samples a non-display EFB copy (0 = none).
static const CopyInfo* sampled_copy(const core::DrawPlan& p, uint32_t* address) {
  if (p.pipeline.shader.textured == 0u || g_copies.empty()) return nullptr;
  auto find = [&](uint32_t a) -> const CopyInfo* {
    const auto it = g_copies.find(a);
    const bool known = it != g_copies.end();
    if (known) *address = a;
    return known ? &it->second : nullptr;
  };
  if (p.texmap_mask == 0u) return p.primary.valid ? find(p.primary.address) : nullptr;
  for (uint32_t t = 0; t < 8u; ++t)
    if ((p.texmap_mask & (1u << t)) && p.textures[t].valid)
      if (const CopyInfo* c = find(p.textures[t].address)) return c;
  return nullptr;
}
// View-space bounds of a draw (positions through posnormalmatrix rows 0-2; per-vertex PNMTXIDX draws use their
// transformmatrices rows) and its mean vertex colour 0 (white without one).
struct Bounds {
  float lo[3]{1e30f, 1e30f, 1e30f}, hi[3]{-1e30f, -1e30f, -1e30f};
  float color[4]{1.f, 1.f, 1.f, 1.f};
  uint32_t n = 0;
  float a[3]{}, b[3]{};  // the long axis: two far-apart vertices (view space)
};
static Bounds view_bounds(const core::DrawPlan& p) {
  Bounds b;
  const auto& k = p.constants;
  const size_t stride = p.vertex_stride / 4u;
  if (stride == 0u || p.vertices.size() < size_t(p.vertex_count) * stride || p.gpu_decode) return b;
  const bool pnmtx = p.pipeline.shader.has_pos_mtx_idx != 0u;
  int c0 = -1;
  bool c0_unorm = false;
  if (p.compact_vertices) {
    c0 = core::compact_vertex_layout(p.pipeline.shader).color0;
    c0_unorm = true;
  } else if (p.pipeline.shader.has_color0 != 0u) {
    c0 = int(core::kVertexColor0Offset);
  }
  double cs[4]{};
  static thread_local std::vector<float> pts;
  pts.clear();
  for (uint32_t v = 0; v < p.vertex_count; ++v) {
    const float* x = p.vertices.data() + size_t(v) * stride;
    const float* r[3] = {k.posnormalmatrix[0], k.posnormalmatrix[1], k.posnormalmatrix[2]};
    if (pnmtx) {
      uint32_t idx;
      std::memcpy(&idx, x + core::kVertexPosMtxOffset / 4u, 4);
      if (idx <= 61u) r[0] = k.transformmatrices[idx], r[1] = k.transformmatrices[idx + 1],
                      r[2] = k.transformmatrices[idx + 2];
    }
    for (int i = 0; i < 3; ++i) {
      const float q = r[i][0] * x[0] + r[i][1] * x[1] + r[i][2] * x[2] + r[i][3];
      b.lo[i] = std::min(b.lo[i], q);
      b.hi[i] = std::max(b.hi[i], q);
      pts.push_back(q);
    }
    if (c0 >= 0) {
      if (c0_unorm) {
        const auto* u8 = reinterpret_cast<const uint8_t*>(x) + c0;
        for (int i = 0; i < 4; ++i) cs[i] += u8[i] / 255.0;
      } else {
        for (int i = 0; i < 4; ++i) cs[i] += x[c0 / 4 + i];
      }
    }
  }
  b.n = p.vertex_count;
  if (b.n) {  // farthest vertex from the first, then the farthest from that one
    auto far_from = [&](const float* o) {
      size_t best = 0;
      float bd = -1.f;
      for (size_t i = 0; i < pts.size(); i += 3) {
        const float dx = pts[i] - o[0], dy = pts[i + 1] - o[1], dz = pts[i + 2] - o[2], d = dx * dx + dy * dy + dz * dz;
        if (d > bd) { bd = d; best = i; }
      }
      return best;
    };
    const size_t ia = far_from(pts.data());
    std::memcpy(b.a, pts.data() + ia, 12);
    std::memcpy(b.b, pts.data() + far_from(b.a), 12);
  }
  if (c0 >= 0 && b.n)
    for (int i = 0; i < 4; ++i) b.color[i] = float(cs[i] / b.n);
  return b;
}
static void print_stats() {
  const double n = double(std::max<uint64_t>(g_stats.pictures, 1));
  std::fprintf(stderr,
               "[lfx] %llu pictures, per picture: draws %.1f (persp %.1f, ortho %.1f), texture copies %.2f "
               "(<=256x256 %.2f), draws sampling an EFB copy %.2f, shadow receivers %.2f, additive FX %.2f (%.0f "
               "verts), ortho-after-3D points %.2f\n",
               (unsigned long long)g_stats.pictures, g_stats.draws / n, g_stats.persp / n, g_stats.ortho / n,
               g_stats.copies / n, g_stats.copies_small / n, g_stats.efb_samplers / n, g_stats.receivers / n,
               g_stats.fx_a / n, g_stats.fx_a_verts / n, g_stats.ortho_after_persp / n);
  if (env().kilight != 0)
    std::fprintf(stderr,
                 "[lfx] ki lights per picture: candidates %.2f, merged %.2f, drawn %.2f; post passes %.2f, splits "
                 "refused %llu; in-between pictures %llu (display copies %llu, post passes %llu, draws %llu)\n",
                 g_ki.raw / n, g_ki.merged / n, g_ki.shown / n, g_ki.posts / n, (unsigned long long)g_ki.splits_failed,
                 (unsigned long long)g_stats_in_between, (unsigned long long)g_ib_xfb, (unsigned long long)g_ib_posts,
                 (unsigned long long)g_ib_draws);
}
// ---- Ki lights (NIMBUS_LFX_KILIGHT=1; 8 = light-rect outlines only, 9 = lights + source tint) ----
// Additive effect draws (ki blasts, beams, glows) become point lights in view space: the centre of the draw's
// view-space bounds, a radius from its size. Lights closer than their radius merge, the brightest
// NIMBUS_LFX_KILIGHT_MAX (8, at most 16) stay, and they are tracked across pictures (new lights fade in over two
// pictures, missing ones fade out and go on the third). At the HUD-safe point (the first ortho draw after the 3D
// scene, else the display copy) the EFB pass is split and one instanced light-volume pass runs: per light a quad over
// its projected bounds; each pixel's view position comes from the EFB depth, its normal from the depth derivatives,
// and the blend (DstColor, One) gives dst * (1 + L), L = e / (1 + e): what is already there gets brighter (characters
// and terrain alike), with no game-draw shader variants.
// NIMBUS_LFX_KILIGHT_PARAMS="radius_scale,radius_min,intensity,saturation,radius_max,min_bright" (defaults below;
// view-space units: Goku is ~2 units tall in Arrival at ~8 units from the camera).
// Energy follows how visible the source is: its TEV mean brightness x alpha (SrcAlpha draws), x4, at most 1.5, times
// the intensity (a beam's k lights share it: / sqrt(k)), and the pass limits each light softly (e / (1 + e): one light
// at most doubles what it lights). A source fainter than min_bright gives no light: footstep dust (brown, alpha 0.01-0.03),
// coin sparkles and the faintest aura specks. An earlier brightness
// floor of 0.25 had turned every faint puff into a 0.3 light that popped on and off with each step).
constexpr uint32_t kMaxLights = 16;
struct KiParams {
  float radius_scale = 5.f, radius_min = 1.5f, intensity = 0.8f, saturation = 1.25f, radius_max = 6.f, min_bright = 0.015f;
  uint32_t max_lights = 8;
};
static const KiParams& ki_params() {
  static const KiParams p = [] {
    KiParams k;
    if (const char* e = NIMBUS_DEVENV("NIMBUS_LFX_KILIGHT_PARAMS"))
      std::sscanf(e, "%f,%f,%f,%f,%f,%f", &k.radius_scale, &k.radius_min, &k.intensity, &k.saturation, &k.radius_max,
                  &k.min_bright);
    if (const char* e = NIMBUS_DEVENV("NIMBUS_LFX_KILIGHT_MAX"))
      k.max_lights = std::clamp<uint32_t>(uint32_t(std::atoi(e)), 1u, kMaxLights);
    return k;
  }();
  return p;
}
struct KiLight {
  float c[3]{}, r = 0.f, rgb[3]{1.f, 1.f, 1.f}, energy = 0.f;
  uint64_t source = 0;
  unsigned role=0;
  uint64_t eventId=0;
};
// Mean colour of each decoded texture (by guest address, the last decode there): rgb weighted by alpha, mean alpha.
// Filled at decode time when the ki lights are on (lfx::note_texture).
absl::flat_hash_map<uint32_t, TextureStyle> g_tex_mean;
struct StyleRule { int role = -1; float gain = 1.f; };
static const auto& style_rules() {
  static const auto rules = [] {
    std::unordered_map<std::string, StyleRule> result;
    const char* path = NIMBUS_DEVENV("NIMBUS_STYLE_PROFILE");
    if (!path || !*path) return result;
    std::ifstream file(path);
    if (!file) { std::fprintf(stderr, "[style] cannot read profile %s\n", path); return result; }
    std::string line;
    while (std::getline(file, line)) {
      line.resize(line.find('#') == std::string::npos ? line.size() : line.find('#'));
      std::istringstream row(line); std::string key, kind; StyleRule rule;
      if (!(row >> key >> kind)) continue;
      static constexpr const char* names[] = {"none", "energy", "aura", "smoke", "trail", "spark", "impact"};
      for (int i=0; i<7; ++i) if (kind == names[i]) rule.role=i;
      if (rule.role < 0 || key.rfind("tex1_",0) != 0) { std::fprintf(stderr,"[style] invalid profile row: %s\n",line.c_str()); continue; }
      if (row >> rule.gain) rule.gain = std::isfinite(rule.gain) ? std::clamp(rule.gain,0.f,2.f) : 1.f;
      result.insert_or_assign(key,rule);
    }
    return result;
  }();
  return rules;
}
static const TextureStyle& texture_style(uint32_t address) {
  static const TextureStyle missing;
  const auto it=g_tex_mean.find(address); return it==g_tex_mean.end()?missing:it->second;
}
static void tex_mean_of(uint32_t address, float out[4]) {
  auto it = g_tex_mean.find(address);
  if (it == g_tex_mean.end()) { out[0] = out[1] = out[2] = out[3] = 1.f; return; }
  std::memcpy(out, it->second.mean.data(), 16);
}
TextureStyle note_texture(uint32_t address, const std::vector<uint8_t>& rgba, const std::string& key) {
  double c[3]{}, a = 0.0;
  const size_t n = rgba.size() / 4u;
  for (size_t i = 0; i < n; ++i) {
    const double w = rgba[i * 4 + 3] / 255.0;
    for (int j = 0; j < 3; ++j) c[j] += rgba[i * 4 + j] / 255.0 * w;
    a += w;
  }
  if (n == 0u) return {};
  std::array<float, 4> m{1.f, 1.f, 1.f, float(a / double(n))};
  if (a > 1e-6)
    for (int j = 0; j < 3; ++j) m[j] = float(c[j] / a);
  if (g_tex_mean.size() > 65536u) g_tex_mean.clear();
  TextureStyle info;
  info.mean=m; info.identity=XXH64(key.data(),key.size(),0); info.valid=true;
  if (const auto it=style_rules().find(key); it!=style_rules().end()) { info.role=it->second.role; info.gain=it->second.gain; }
  g_tex_mean.insert_or_assign(address, info);
  static const bool probe = NIMBUS_DEVENV("NIMBUS_STYLE_STATS") != nullptr;
  if (probe) std::fprintf(stderr,"[style-texture] addr=%08x %s mean %.3f %.3f %.3f alpha %.3f role %d gain %.2f\n",address,key.c_str(),m[0],m[1],m[2],m[3],info.role,info.gain);
  return info;
}
// The draw's mean output colour: its TEV stages evaluated in float on mean inputs (texture means, the mean vertex
// colour as the rasterized colour, registers and konst), compare stages passing d through.
static void tev_mean(const core::DrawPlan& p, const float ras0[4], float out[4]) {
  const auto& k = p.pipeline.shader;
  const auto& pc = p.pixel_constants;
  float reg[4][4];
  for (int r = 0; r < 4; ++r)
    for (int i = 0; i < 4; ++i) reg[r][i] = float(pc.colors[r][i]) / 255.f;
  static constexpr float kFixed[8] = {1.f, 7.f / 8, 6.f / 8, 5.f / 8, 4.f / 8, 3.f / 8, 2.f / 8, 1.f / 8};
  auto konst_sel = [&](uint8_t sel, int ch_alpha, float* v) {  // v[0..2] (colour) or v[3] (alpha)
    const uint8_t s8 = sel & 31u;
    float r = 0, g = 0, b = 0, a = 0;
    if (s8 < 8u) r = g = b = a = kFixed[s8];
    else if (s8 >= 12u && s8 < 16u) {
      const auto& kc = pc.kcolors[s8 - 12u];
      r = kc[0] / 255.f; g = kc[1] / 255.f; b = kc[2] / 255.f; a = 0.f;
    } else if (s8 >= 16u) {
      const float c = pc.kcolors[(s8 - 16u) & 3u][(s8 - 16u) >> 2] / 255.f;
      r = g = b = a = c;
    }
    if (ch_alpha) v[3] = a; else { v[0] = r; v[1] = g; v[2] = b; }
  };
  int last = 0,last_alpha=0;
  for (uint32_t si = 0; si < k.num_tev_stages && si < core::kMaxTevStages; ++si) {
    const auto& t = k.tev_stages[si];
    float tex[4] = {1.f, 1.f, 1.f, 1.f}, ras[4] = {0.f, 0.f, 0.f, 0.f}, kon[4] = {0.f, 0.f, 0.f, 0.f};
    if (t.tevorders_enable) {
      float m[4];
      uint32_t addr = p.primary.address;
      if (p.texmap_mask != 0u && t.tevorders_texmap < 8u) addr = p.textures[t.tevorders_texmap].address;
      tex_mean_of(addr, m);
      for (int i = 0; i < 4; ++i) tex[i] = m[t.tex_swap[i] & 3u];
    }
    if(t.tevorders_colorchan<std::min<unsigned>(k.num_color_chans,2u)){
      const unsigned chan=t.tevorders_colorchan;
      float material[4];
      for(unsigned i=0;i<4;i++){
        const auto& ctl=k.litchan[chan+(i==3?2u:0u)];
        const float vertex=chan==0u?ras0[i]:1.f;
        const bool captured=(k.chan_captured_mask&(1u<<chan))!=0;
        const float value=!captured || ctl.matsource==1u?vertex:float(p.constants.materials[chan+2u][i])/255.f;
        const float ambient=!captured || !ctl.enablelighting?1.f:
          ctl.ambsource==1u?vertex:float(p.constants.materials[chan][i])/255.f;
        material[i]=std::clamp(value*ambient,0.f,1.f);
      }
      for(unsigned i=0;i<4;i++)ras[i]=material[t.ras_swap[i]&3u];
    }
    konst_sel(t.ksel_kc, 0, kon);
    konst_sel(t.ksel_ka, 1, kon);
    auto carg = [&](uint8_t a, int i) -> float {
      switch (a) {
      case 0: return reg[0][i]; case 1: return reg[0][3]; case 2: return reg[1][i]; case 3: return reg[1][3];
      case 4: return reg[2][i]; case 5: return reg[2][3]; case 6: return reg[3][i]; case 7: return reg[3][3];
      case 8: return tex[i]; case 9: return tex[3]; case 10: return ras[i]; case 11: return ras[3];
      case 12: return 1.f; case 13: return 0.5f; case 14: return kon[i]; default: return 0.f;
      }
    };
    auto aarg = [&](uint8_t a) -> float {
      switch (a) {
      case 0: return reg[0][3]; case 1: return reg[1][3]; case 2: return reg[2][3]; case 3: return reg[3][3];
      case 4: return tex[3]; case 5: return ras[3]; case 6: return kon[3]; default: return 0.f;
      }
    };
    auto combine = [](float a, float b, float c, float d, uint8_t bias, uint8_t op, uint8_t scale, uint8_t clamp) {
      if (bias == 3u) return d;  // compare mode: d (approximation)
      float v = (1.f - c) * a + c * b;
      v = d + (op ? -v : v) + (bias == 1u ? 0.5f : bias == 2u ? -0.5f : 0.f);
      v *= scale == 1u ? 2.f : scale == 2u ? 4.f : scale == 3u ? 0.5f : 1.f;
      return clamp ? std::clamp(v, 0.f, 1.f) : std::clamp(v, -4.f, 4.f);
    };
    float rgb[3];
    for (int i = 0; i < 3; ++i)
      rgb[i] = combine(carg(t.cc_a, i), carg(t.cc_b, i), carg(t.cc_c, i), carg(t.cc_d, i), t.cc_bias, t.cc_op,
                       t.cc_scale, t.cc_clamp);
    const float a = combine(aarg(t.ac_a), aarg(t.ac_b), aarg(t.ac_c), aarg(t.ac_d), t.ac_bias, t.ac_op, t.ac_scale,
                            t.ac_clamp);
    const int cd = t.cc_dest & 3u, ad = t.ac_dest & 3u;
    for (int i = 0; i < 3; ++i) reg[cd][i] = rgb[i];
    reg[ad][3] = a;
    last = cd;
    last_alpha=ad;
  }
  for (int i = 0; i < 3; ++i) out[i] = std::clamp(reg[last][i], 0.f, 1.f);
  out[3] = std::clamp(reg[last_alpha][3], 0.f, 1.f);
}
static core::EffectRole style_role(const core::DrawPlan& p) {
  auto role = core::effect_draw(p.pipeline, perspective(p.constants));
  if (role == core::EffectRole::None) return role;
  const auto& info=texture_style(p.primary.address);
  if (info.role >= 0) return core::EffectRole(info.role);
  if (!info.valid) return role;
  const float white[4]={1,1,1,1}; float o[4]; tev_mean(p,white,o);
  const float hi=std::max({o[0],o[1],o[2]}), lo=std::min({o[0],o[1],o[2]});
  const float sat=(hi-lo)/std::max(hi,0.001f);
  const bool earthy=o[0]>o[2]*1.25f && o[1]>o[2]*1.15f && sat<0.72f;
  // Large alpha meshes are scenery (cloud layers, grass, distant haze), not
  // local combat emitters. Explicit content roles can opt in authored auras.
  if(role==core::EffectRole::Smoke){
    const auto b=view_bounds(p);
    if(!b.n || std::max({b.hi[0]-b.lo[0],b.hi[1]-b.lo[1],b.hi[2]-b.lo[2]})>128.f)return core::EffectRole::None;
  }
  if (earthy) return core::EffectRole::Smoke;
  const float aspect=float(std::max(p.primary.width,p.primary.height))/float(std::max(1u,std::min(p.primary.width,p.primary.height)));
  if (aspect>=3.f) return core::EffectRole::Trail;
  if (role==core::EffectRole::Smoke && sat>0.25f) return core::EffectRole::Aura;
  if (role==core::EffectRole::Energy && o[3]<0.28f && sat>0.22f) return core::EffectRole::Aura;
  return role;
}
static uint64_t style_identity(const core::DrawPlan& p) {
  uint64_t h=texture_style(p.primary.address).identity;
  for (uint32_t rest=p.texmap_mask&255u; rest; rest&=rest-1u) {
    const auto i=uint32_t(std::countr_zero(rest));
    h ^= texture_style(p.textures[i].address).identity + 0x9e3779b97f4a7c15ull + (h<<6) + (h>>2);
  }
  return h;
}
struct Tracked {
  KiLight l;
  float shown = 0.f;  // displayed energy (fades in / out)
  int missing = 0;
  uint64_t instance=0;
};
uint64_t g_next_light_instance=1,g_accent_frame=0;
unsigned g_accent_idle=0;
std::vector<KiLight> g_raw;    // this picture's light candidates
std::vector<Tracked> g_tracked;  // lights across real pictures
bool g_post_done = false;      // post point already passed this picture
struct StyleEnd { Range uniforms{}; uint32_t bits = 0; };
StyleEnd g_style_end;          // ink / speed lines: drawn at the display copy (every fighter drawn), not at the post point
// Lighting can split the scene before its final fighters/effects. Keep their mask
// replay commands until the deferred style pass consumes the complete picture.
static bool collecting_style_masks() { return !g_post_done || g_style_end.bits != 0u; }
bool g_have_cam = false;
float g_cam_proj[4][4]{};
Viewport g_cam_vp{};
static float dist3(const float* a, const float* b) {
  const float x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
  return std::sqrt(x * x + y * y + z * z);
}
static void ki_collect(const core::DrawPlan& p) {
  const auto role=style_role(p);
  const auto& info=texture_style(p.primary.address);
  if (!core::energy_role(role) || !info.valid || info.gain<=0.f) return;
  const Bounds b = view_bounds(p);
  if (b.n == 0u || b.lo[0] > b.hi[0]) return;
  const auto& kp = ki_params();
  // Long effects (beams, trails) become up to 4 lights along their long axis; the radius follows their width.
  float ext[3] = {b.hi[0] - b.lo[0], b.hi[1] - b.lo[1], b.hi[2] - b.lo[2]};
  std::sort(ext, ext + 3);
  const float len = dist3(b.a, b.b);
  const float r = std::clamp(0.5f * std::max(ext[1], 0.25f * len) * kp.radius_scale, kp.radius_min, kp.radius_max);
  const int k = std::clamp(int(std::ceil(len / (1.5f * r))), 1, 4);
  // Colour: the TEV output for mean inputs (texture means, mean vertex colour), hue normalised to its brightest
  // channel and saturated; brightness (x alpha with SrcAlpha) scales the energy.
  float o[4];
  tev_mean(p, b.color, o);
  const float bright = std::max({o[0], o[1], o[2]}) * (p.pipeline.src_factor == 4u ? o[3] : 1.f);
  const bool faint = bright < kp.min_bright;  // too faint to light anything (dust, sparkles): no light
  const float m = std::max({o[0], o[1], o[2], 1e-3f});
  const float y = (o[0] + o[1] + o[2]) / (3.f * m);
  KiLight l;
  for (int i = 0; i < 3; ++i) l.rgb[i] = std::clamp(y + (o[i] / m - y) * kp.saturation, 0.f, 1.f);
  l.energy = info.gain * kp.intensity * std::min(bright * 4.f, 1.5f) / std::sqrt(float(k));  // a beam's k lights share its light
  l.r = r; l.role=unsigned(role);
  for (int j = 0; j < k && !faint; ++j) {
    const float t = k == 1 ? 0.5f : (j + 0.5f) / k;
    if (k == 1) {
      for (int i = 0; i < 3; ++i) l.c[i] = 0.5f * (b.lo[i] + b.hi[i]);
    } else {
      for (int i = 0; i < 3; ++i) l.c[i] = b.a[i] + (b.b[i] - b.a[i]) * t;
    }
    if (l.c[2] > -0.5f * r) continue;  // at or behind the eye
    l.source=style_identity(p) ^ (uint64_t(role)<<56) ^ (uint64_t(j)*0xd6e8feb86659fd93ull);
    g_raw.push_back(l);
  }
  if (env().stats != 0) {
    static absl::flat_hash_map<uint32_t, int> shown;
    if (shown[p.primary.address]++ < 4)
      std::fprintf(stderr,
                   "[lfx-light] picture %llu: box (%.1f %.1f %.1f)-(%.1f %.1f %.1f) len %.1f -> %d light(s) r %.1f, TEV "
                   "mean %.2f %.2f %.2f a %.2f -> rgb %.2f %.2f %.2f energy %.2f (tex %08x, %u verts)%s\n",
                   (unsigned long long)g_picture, b.lo[0], b.lo[1], b.lo[2], b.hi[0], b.hi[1], b.hi[2], len, k, r, o[0],
                   o[1], o[2], o[3], l.rgb[0], l.rgb[1], l.rgb[2], l.energy, p.primary.address, p.vertex_count,
                   faint ? " - too faint, no light" : "");
  }
}
// Merge lights closer than the larger radius x 0.5 (energy-weighted), brightest first.
static std::vector<KiLight> ki_merge(std::vector<KiLight> in) {
  std::sort(in.begin(), in.end(), [](const KiLight& a, const KiLight& b) { return a.energy * a.r > b.energy * b.r; });
  std::vector<KiLight> out;
  for (const auto& l : in) {
    KiLight* into = nullptr;
    for (auto& o : out)
      if (o.source == l.source && dist3(o.c, l.c) < 0.5f * std::max(o.r, l.r)) { into = &o; break; }
    if (!into) { out.push_back(l); continue; }
    const float w = l.energy / std::max(into->energy + l.energy, 1e-6f);
    for (int i = 0; i < 3; ++i) {
      into->c[i] += (l.c[i] - into->c[i]) * w;
      into->rgb[i] += (l.rgb[i] - into->rgb[i]) * w;
    }
    into->r = std::max(into->r, l.r);
    into->energy = std::min(into->energy + 0.35f * l.energy, 1.5f * ki_params().intensity);
  }
  return out;
}
// Tracking: a real picture updates g_tracked; an in-between picture only takes the positions of its own lights.
static std::vector<KiLight> ki_finalize() {
  std::vector<KiLight> merged = ki_merge(std::move(g_raw));
  g_raw.clear();
  g_ki.merged += merged.size();
  std::vector<uint8_t> used(merged.size(), 0);
  auto nearest = [&](const KiLight& t) -> int {
    int best = -1;
    float bd = 0.f;
    for (size_t i = 0; i < merged.size(); ++i) {
      if (used[i] || t.source != merged[i].source) continue;
      float hue=0.f; for(int j=0;j<3;++j) hue+=std::fabs(t.rgb[j]-merged[i].rgb[j]);
      if (hue>0.8f) continue;
      const float d = dist3(t.c, merged[i].c);
      if (d < std::max(t.r, merged[i].r) && (best < 0 || d < bd)) { best = int(i); bd = d; }
    }
    return best;
  };
  std::vector<KiLight> out;
  if (g_in_between) {
    for (const auto& t : g_tracked) {
      KiLight l = t.l; l.eventId=t.instance;
      const int m = nearest(l);
      if (m >= 0) { used[size_t(m)] = 1; std::memcpy(l.c, merged[size_t(m)].c, sizeof l.c); }
      l.energy = t.shown;
      if (l.energy > 0.01f) out.push_back(l);
    }
  } else {
    for (auto& t : g_tracked) {
      const int m = nearest(t.l);
      if (m >= 0) {
        used[size_t(m)] = 1;
        const KiLight& n = merged[size_t(m)];
        std::memcpy(t.l.c, n.c, sizeof n.c);
        t.l.r = 0.5f * (t.l.r + n.r);
        for (int i = 0; i < 3; ++i) t.l.rgb[i] = 0.5f * (t.l.rgb[i] + n.rgb[i]);
        t.l.energy = n.energy;
        t.shown += (n.energy-t.shown) * (n.energy>t.shown ? 0.65f : 0.30f);
        t.missing = 0;
      } else {
        ++t.missing;
        t.shown *= 0.5f;
      }
    }
    std::erase_if(g_tracked, [](const Tracked& t) { return t.missing >= 3; });
    for (size_t i = 0; i < merged.size(); ++i)
      if (!used[i]) g_tracked.push_back(Tracked{merged[i], 0.5f * merged[i].energy, 0, g_next_light_instance++});
    std::sort(g_tracked.begin(), g_tracked.end(), [](const Tracked& a, const Tracked& b) { return a.shown > b.shown; });
    if (g_tracked.size() > 2u * ki_params().max_lights) g_tracked.resize(2u * ki_params().max_lights);
    for (const auto& t : g_tracked)
      if (t.shown > 0.01f) {
        KiLight l = t.l; l.eventId=t.instance;
        l.energy = t.shown;
        out.push_back(l);
      }
  }
  std::sort(out.begin(), out.end(), [](const KiLight& a, const KiLight& b) { return a.energy > b.energy; });
  if (out.size() > ki_params().max_lights) out.resize(ki_params().max_lights);
  return out;
}
constexpr uint32_t kAuxScale = 4u;  // ambient occlusion and sun shafts at 1/4 resolution (soft terms; the filter / bilinear upsample hide it)
constexpr uint32_t kLightScale = 4u;  // the ki-light buffer at 1/4 resolution (lfx_style: bounded cost for any number of lights)
// The post pass's uniform block (WGSL struct U in kPostWgsl / kCompositeWgsl).
struct PostLight {
  float cr[4];     // view-space centre, radius
  float color[4];  // rgb, energy
  float rect[4];   // render-target NDC x0, y0, x1, y1
};
struct PostUniform {
  float proj[16]; // view -> clip, paired with inv
  float inv[16];   // column-major inverse of (view -> viewport NDC x, y, depth fraction)
  float vp[4];     // viewport left, top, width, height (render-target pixels)
  float depth[4];  // min depth, 1 / (max - min), sky threshold, reversed-Z (+2 x debug view)
  // world FX composite: [0] haze start, end, bands, strength; [1] haze rgb, scene time; [2] sun px x, y, on, strength;
  // [3] sun rgb, heat-haze amplitude (px); [4] SSAO radius, tone, proj x scale, proj y scale; [5] lights for heat haze,
  // heat strength, LUT strength, 0
  float fx[6][4];
  float style[4]; // ink width at 1x, ink strength, light gain, relative crease depth
  float ink[4]; // ink RGB, live light count
  float reflection[4];
  float ambient[4];
  float grade[4];
  float event[4]; // viewport-normalized centre, line strength, impact strength
  float eventTime[4]; // age, duration, flash cap, real scene time
  float misc[4];      // [0] the lights' projected area in screens, [1] the light buffer's resolution divisor, [2..3] 0
  PostLight lights[kMaxLights];
};
// World FX composite parameters. NIMBUS_WFX_HAZE_PARAMS="start,end,bands,strength" (view units; 25,160,3,0.55),
// NIMBUS_WFX_HAZE_COLOR="r,g,b" (0..1; default: the stage fog colour, else the sky's mean colour, else a pale blue),
// NIMBUS_WFX_SUN_PARAMS="strength,r,g,b" (0.35,1,0.92,0.7); the sun = the brightest far GX light of the lit draws,
// else NIMBUS_WFX_SUN_DIR="x,y,z" (world/dome space, y up; -0.45,0.5,-0.74) through the sky dome's rotation, or
// NIMBUS_WFX_SUN="ndc_x,ndc_y" (a fixed screen position, wins over both), NIMBUS_WFX_HEAT_PARAMS="amplitude_px_at_1x,strength" (3,1), NIMBUS_WFX_SSAO_PARAMS=
// "radius,tone" (0.6,0.72), NIMBUS_WFX_LUT_PARAMS="strength,saturation,contrast,split" (1,1.18,0.35,0.04).
struct WfxParams {
  float haze[4] = {25.f, 160.f, 3.f, 0.45f};
  float haze_rgb[3] = {-1.f, -1.f, -1.f};
  float sun[4] = {0.35f, 1.f, 0.92f, 0.7f};
  float sun_ndc[2] = {0.f, 0.f};
  float sun_dir[3] = {-0.45f, 0.5f, -0.74f};  // world (dome) space, y up
  bool sun_fixed = false;
  float heat[2] = {3.f, 1.f};
  float ssao[2] = {0.6f, 0.72f};
  float lut[4] = {1.f, 1.18f, 0.35f, 0.04f};
};
static const WfxParams& wfx_params() {
  static const WfxParams p = [] {
    WfxParams w;
    if (const char* e = NIMBUS_DEVENV("NIMBUS_WFX_HAZE_PARAMS")) std::sscanf(e, "%f,%f,%f,%f", &w.haze[0], &w.haze[1], &w.haze[2], &w.haze[3]);
    if (const char* e = NIMBUS_DEVENV("NIMBUS_WFX_HAZE_COLOR")) std::sscanf(e, "%f,%f,%f", &w.haze_rgb[0], &w.haze_rgb[1], &w.haze_rgb[2]);
    if (const char* e = NIMBUS_DEVENV("NIMBUS_WFX_SUN_PARAMS")) std::sscanf(e, "%f,%f,%f,%f", &w.sun[0], &w.sun[1], &w.sun[2], &w.sun[3]);
    if (const char* e = NIMBUS_DEVENV("NIMBUS_WFX_SUN")) w.sun_fixed = std::sscanf(e, "%f,%f", &w.sun_ndc[0], &w.sun_ndc[1]) == 2;
    if (const char* e = NIMBUS_DEVENV("NIMBUS_WFX_SUN_DIR")) std::sscanf(e, "%f,%f,%f", &w.sun_dir[0], &w.sun_dir[1], &w.sun_dir[2]);
    {
      const float l = std::sqrt(w.sun_dir[0] * w.sun_dir[0] + w.sun_dir[1] * w.sun_dir[1] + w.sun_dir[2] * w.sun_dir[2]);
      for (float& c : w.sun_dir) c /= std::max(l, 1e-6f);
    }
    if (const char* e = NIMBUS_DEVENV("NIMBUS_WFX_HEAT_PARAMS")) std::sscanf(e, "%f,%f", &w.heat[0], &w.heat[1]);
    if (const char* e = NIMBUS_DEVENV("NIMBUS_WFX_SSAO_PARAMS")) std::sscanf(e, "%f,%f", &w.ssao[0], &w.ssao[1]);
    if (const char* e = NIMBUS_DEVENV("NIMBUS_WFX_LUT_PARAMS")) std::sscanf(e, "%f,%f,%f,%f", &w.lut[0], &w.lut[1], &w.lut[2], &w.lut[3]);
    w.haze[2] = std::max(1.f, w.haze[2]);
    if (w.haze[1] <= w.haze[0]) w.haze[1] = w.haze[0] + 1.f;
    return w;
  }();
  return p;
}
static bool invert4(const double m[4][4], double r[4][4]) {
  double a[4][8];
  // [m | I]
  for (int i = 0; i < 4; ++i) {
    for (int j = 0; j < 4; ++j) {
      a[i][j] = m[i][j];
      a[i][4 + j] = i == j ? 1.0 : 0.0;
    }
  }
  for (int c = 0; c != 4; ++c) {
    int piv = c;
    for (int i = c + 1; i < 4; ++i)
      if (std::fabs(a[i][c]) > std::fabs(a[piv][c])) piv = i;
    if (std::fabs(a[piv][c]) < 1e-12) return false;
    if (piv != c)
      for (int j = 0; j < 8; ++j) std::swap(a[c][j], a[piv][j]);
    const double d = a[c][c];
    for (int j = 0; j < 8; ++j) a[c][j] /= d;
    for (int i = 0; i < 4; ++i)
      if (i != c) {
        const double f = a[i][c];
        for (int j = 0; j < 8; ++j) a[i][j] -= f * a[c][j];
      }
  }
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j) r[i][j] = a[i][j + 4];
  return true;
}
// World FX composite features (one full-screen pass at the post point).
// The LUT grade is applied at the present (present_grade). The painted haze is drawn by the game draws (DrawFx::haze,
// 1.0-1.4 ms at 5x on the mini) when no world term needs the copy + composite anyway (preset 1: no post pass at all);
// when shafts / heat / AO / SSR run the composite, its haze term (0.5 ms) is the cheaper place.
static bool haze_in_draws() {
  const uint32_t w = env().wfx;
  return (w & WFX_HAZE) != 0u && (w & (WFX_SUNSHAFTS | WFX_HEATHAZE | WFX_SSAO | WFX_SSR_WATER)) == 0u;
}
static uint32_t composite_mask() {
  return (env().wfx & (WFX_SUNSHAFTS | WFX_HEATHAZE | WFX_SSAO | WFX_SSR_WATER)) | (haze_in_draws() ? 0u : env().wfx & WFX_HAZE) |
         (env().kilight > 0 && env().kilight < 5 ? STYLE_LIGHT : 0u) |
         (env().cel > 0 && env().cel < 8 ? STYLE_INK : 0u) |
         (env().lines?STYLE_LINES:0u) | (env().impact?STYLE_IMPACT:0u);
}
// Scene data the composite uses, captured from this picture's draws: the stage fog colour (fogged draws), the sky's
// mean colour (sky draws) and the strongest far light (lit draws; the sun's view-space direction).
bool g_fog_seen = false;
float g_fog_rgb[3]{};
float g_sky_rgb[3] = {-1.f, -1.f, -1.f};
bool g_sun_seen = false;
bool g_dome_seen = false;  // the sky dome's model->view rotation (for NIMBUS_WFX_SUN_DIR)
float g_dome_rot[3][3]{};
float g_sun_dir[3]{}, g_sun_rgb[3]{}, g_sun_level = 0.f;
// Painted haze: start, end, bands, strength (NIMBUS_WFX_HAZE_PARAMS, else the visual profile) and its colour
// (NIMBUS_WFX_HAZE_COLOR, the profile, the stage fog colour, a lighter sky colour, a pale blue).
void haze_params(float o[4]) {
  const auto& wp = wfx_params();
  static const bool legacy_haze = NIMBUS_DEVENV("NIMBUS_WFX_HAZE_PARAMS") != nullptr;
  std::memcpy(o, legacy_haze ? wp.haze : visual::profiles().values().haze.data(), sizeof wp.haze);
}
void haze_color(float o[3]) {
  const auto& wp = wfx_params();
  float hz[3] = {0.72f, 0.80f, 0.92f};
  if (wp.haze_rgb[0] >= 0.f) std::memcpy(hz, wp.haze_rgb, sizeof hz);
  else if (visual::profiles().values().hazeColor[0] >= 0.f) std::memcpy(hz, visual::profiles().values().hazeColor.data(), sizeof hz);
  else if (g_fog_seen) std::memcpy(hz, g_fog_rgb, sizeof hz);
  else if (g_sky_rgb[0] >= 0.f)
    for (int i = 0; i < 3; ++i) hz[i] = 0.5f * g_sky_rgb[i] + 0.5f;  // a lighter sky colour
  std::memcpy(o, hz, sizeof hz);
}
void prepare_post_pipes(uint32_t composite);  // pipelines on the record thread (defined below)
void prewarm_post_pipes();  // 2.0 GS B2: every variant the settings can reach, before play (defined below)
// The post point: build the light list and the composite parameters, stage the uniform block, split the EFB pass.
static void post_point() {
  g_post_done = true;
  uint32_t comp = composite_mask();
  const bool want_lights = env().kilight != 0 || (comp & (WFX_HEATHAZE|STYLE_LINES|STYLE_IMPACT)) != 0;
  if ((env().kilight == 0 && comp == 0u) || !g_have_cam) {
    g_raw.clear();
    return;
  }
  const std::vector<KiLight> lights = want_lights ? ki_finalize() : std::vector<KiLight>{};
  if (lights.empty() && comp == 0u) return;
  // M: view -> (clip x, clip y, depth clip z, w); the vertex shader negates clip.z (reversed Z).
  double m[4][4], inv[4][4];
  for (int j = 0; j < 4; ++j) {
    m[0][j] = g_cam_proj[0][j];
    m[1][j] = g_cam_proj[1][j];
    m[2][j] = -double(g_cam_proj[2][j]);
    m[3][j] = g_cam_proj[3][j];
  }
  // depth = minD + ndc_z * (maxD - minD): fold into the last stage as a depth fraction in the shader
  const Viewport& vp = g_cam_vp;
  const float minD = gx::UseReversedZ ? 1.f - vp.zfar : vp.znear;
  const float maxD = gx::UseReversedZ ? 1.f - vp.znear : vp.zfar;
  if (!invert4(m, inv) || vp.width <= 0.f || vp.height <= 0.f || maxD - minD <= 1e-6f) return;
  PostUniform u{};
  for (int col = 0; col < 4; ++col)
    for (int row = 0; row < 4; ++row) u.inv[col * 4 + row] = float(inv[row][col]);
  for(int col=0;col<4;col++) for(int row=0;row<4;row++) u.proj[col*4+row]=float(m[row][col]);
  u.vp[0] = vp.left; u.vp[1] = vp.top; u.vp[2] = vp.width; u.vp[3] = vp.height;
  u.depth[0] = minD; u.depth[1] = 1.f / (maxD - minD);
  u.depth[2] = gx::UseReversedZ ? minD + 1e-7f : maxD - 1e-7f;  // sky / cleared depth
  u.depth[3] = gx::UseReversedZ ? 1.f : 0.f;
  if (env().kilight == 7) u.depth[3] += 2.f;  // debug: fill the light quads with their rect as a colour
  if (env().kilight == 6) u.depth[3] += 4.f;  // debug: the light alone (grey + L / 2) over the light quads
  if (env().kilight == 5) u.depth[3] += 6.f;  // debug: reconstructed view position as colour bands
  const Vec2<uint32_t> ts = get_render_target_size();
  const float W = float(std::max(ts.x, 1u)), H = float(std::max(ts.y, 1u));
  uint32_t n = 0;
  for (const auto& l : lights) {
    if (n >= kMaxLights) break;
    // project the light's bounding cube; any corner near/behind the eye: the whole viewport
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    bool full = false;
    for (int c = 0; c < 8 && !full; ++c) {
      const double v[4] = {l.c[0] + ((c & 1) ? l.r : -l.r), l.c[1] + ((c & 2) ? l.r : -l.r),
                           l.c[2] + ((c & 4) ? l.r : -l.r), 1.0};
      double clip[4];
      for (int i = 0; i < 4; ++i) clip[i] = m[i][0] * v[0] + m[i][1] * v[1] + m[i][2] * v[2] + m[i][3] * v[3];
      if (clip[3] <= 1e-3) { full = true; break; }
      const float nx = float(clip[0] / clip[3]), ny = float(clip[1] / clip[3]);
      const float px = vp.left + (nx + 1.f) * 0.5f * vp.width, py = vp.top + (1.f - ny) * 0.5f * vp.height;
      x0 = std::min(x0, px); x1 = std::max(x1, px); y0 = std::min(y0, py); y1 = std::max(y1, py);
    }
    if (full) { x0 = vp.left; y0 = vp.top; x1 = vp.left + vp.width; y1 = vp.top + vp.height; }
    x0 = std::max(x0, vp.left); y0 = std::max(y0, vp.top);
    x1 = std::min(x1, vp.left + vp.width); y1 = std::min(y1, vp.top + vp.height);
    if (x1 <= x0 || y1 <= y0) continue;
    PostLight& o = u.lights[n++];
    std::memcpy(o.cr, l.c, sizeof l.c);
    o.cr[3] = l.r;
    std::memcpy(o.color, l.rgb, sizeof l.rgb);
    o.color[3] = l.energy;
    o.rect[0] = x0 / W * 2.f - 1.f; o.rect[1] = 1.f - y0 / H * 2.f;
    o.rect[2] = x1 / W * 2.f - 1.f; o.rect[3] = 1.f - y1 / H * 2.f;
  }
  if (env().kilight == 5 && n > 0) {  // debug: the first quad covers the whole viewport
    u.lights[0].rect[0] = vp.left / W * 2.f - 1.f; u.lights[0].rect[1] = 1.f - vp.top / H * 2.f;
    u.lights[0].rect[2] = (vp.left + vp.width) / W * 2.f - 1.f; u.lights[0].rect[3] = 1.f - (vp.top + vp.height) / H * 2.f;
    n = 1;
  }
  if(!g_in_between) {
    g_events.begin(g_accent_frame);
    for(const auto& l:lights) {
      const double v[4]={l.c[0],l.c[1],l.c[2],1.0}; double clip[4]{};
      for(int i=0;i<4;i++)for(int j=0;j<4;j++)clip[i]+=m[i][j]*v[j];
      if(clip[3]>1e-3)g_events.source(l.eventId,l.role,l.energy,l.r,float(clip[0]/clip[3]*0.5+0.5),float(0.5-clip[1]/clip[3]*0.5));
    }
    const auto& a=visual::profiles().values().accents;
    g_events.finish(a[2],unsigned(a[3]),env().flash_cap);
  }
  const auto accent=g_events.sample(float(g_accent_frame)-(g_in_between?0.5f:0.f));
  if(env().stats && !g_in_between && accent.age==0.f && (accent.lines>0.f || accent.impact>0.f))
    std::fprintf(stderr,"[style-event] picture %llu center %.3f %.3f lines %.3f impact %.3f\n",
      (unsigned long long)g_picture,accent.x,accent.y,accent.lines,accent.impact);
  const auto& accentProfile=visual::profiles().values().accents;
  u.event[0]=accent.x;u.event[1]=accent.y;
  u.event[2]=env().lines?accent.lines*accentProfile[0]:0.f;
  u.event[3]=env().impact?std::min(accent.impact,env().flash_cap)*accentProfile[1]/0.25f:0.f;
  u.eventTime[0]=accent.age;u.eventTime[1]=accent.duration;u.eventTime[2]=env().flash_cap;
  if(u.event[2]<=0.001f)comp&=~STYLE_LINES;
  if(u.event[3]<=0.001f)comp&=~STYLE_IMPACT;
  const uint32_t light_count = env().kilight != 0 ? n : 0u;
  if (light_count == 0u) comp &= ~STYLE_LIGHT;
  { float area = 0.f; for (uint32_t i = 0; i < n; ++i) area += (u.lights[i].rect[2] - u.lights[i].rect[0]) * (u.lights[i].rect[1] - u.lights[i].rect[3]) * 0.25f;
    u.misc[0] = area; u.misc[1] = float(kLightScale); }
  if (light_count == 0u && comp == 0u) return;
  if (comp != 0u) {
    const auto& wp = wfx_params();
    haze_params(u.fx[0]);
    haze_color(u.fx[1]);
    u.fx[1][3] = scene_time();
    // sun: the strongest far light of the lit draws, projected; else NIMBUS_WFX_SUN
    float sx = 0.f, sy = 0.f, on = 0.f;
    if (g_sun_seen && !wp.sun_fixed) {
      const double v[4] = {g_sun_dir[0] * 1e4, g_sun_dir[1] * 1e4, g_sun_dir[2] * 1e4, 1.0};
      double clip[4];
      for (int i = 0; i < 4; ++i) clip[i] = m[i][0] * v[0] + m[i][1] * v[1] + m[i][2] * v[2] + m[i][3] * v[3];
      if (clip[3] > 1e-3) {
        sx = vp.left + (float(clip[0] / clip[3]) + 1.f) * 0.5f * vp.width;
        sy = vp.top + (1.f - float(clip[1] / clip[3])) * 0.5f * vp.height;
        on = 1.f;
      }
    } else if (g_dome_seen && !wp.sun_fixed) {  // the default sun: a world direction (NIMBUS_WFX_SUN_DIR) through the dome's rotation
      double d[3];
      static const bool legacy_dir=NIMBUS_DEVENV("NIMBUS_WFX_SUN_DIR")!=nullptr;
      const auto& pd=visual::profiles().values().sunDirection;
      const float direction[3]={legacy_dir?wp.sun_dir[0]:pd[0],legacy_dir?wp.sun_dir[1]:pd[1],legacy_dir?wp.sun_dir[2]:pd[2]};
      for (int r = 0; r < 3; ++r)
        d[r] = g_dome_rot[r][0] * direction[0] + g_dome_rot[r][1] * direction[1] + g_dome_rot[r][2] * direction[2];
      const double v[4] = {d[0] * 1e4, d[1] * 1e4, d[2] * 1e4, 1.0};
      double clip[4];
      for (int i = 0; i < 4; ++i) clip[i] = m[i][0] * v[0] + m[i][1] * v[1] + m[i][2] * v[2] + m[i][3] * v[3];
      if (clip[3] > 1e-3) {
        sx = vp.left + (float(clip[0] / clip[3]) + 1.f) * 0.5f * vp.width;
        sy = vp.top + (1.f - float(clip[1] / clip[3])) * 0.5f * vp.height;
        on = 1.f;
      }
    } else if (wp.sun_fixed) {
      sx = vp.left + (wp.sun_ndc[0] + 1.f) * 0.5f * vp.width;
      sy = vp.top + (1.f - wp.sun_ndc[1]) * 0.5f * vp.height;
      on = 1.f;
    }
    const auto& profileSun=visual::profiles().values().sun;
    static const bool legacy_sun=NIMBUS_DEVENV("NIMBUS_WFX_SUN_PARAMS")!=nullptr;
    u.fx[2][0] = sx; u.fx[2][1] = sy; u.fx[2][2] = on; u.fx[2][3] = legacy_sun?wp.sun[0]:profileSun[0];
    for(int i=0;i<3;i++)u.fx[3][i]=legacy_sun?wp.sun[i+1]:profileSun[i+1];
    u.fx[3][3] = wp.heat[0] * std::max(1.f, vp.width / 640.f);
    u.fx[4][0] = wp.ssao[0]; u.fx[4][1] = wp.ssao[1];
    u.fx[4][2] = float(std::fabs(g_cam_proj[0][0]) * 0.5 * vp.width);
    u.fx[4][3] = float(std::fabs(g_cam_proj[1][1]) * 0.5 * vp.height);
    u.fx[5][0] = float(n); u.fx[5][1] = wp.heat[1]; u.fx[5][2] = wp.lut[0]; u.fx[5][3] = float(kAuxScale);  // AO / shafts resolution divisor
  }
  u.style[0]=0.675f; u.style[1]=0.85f; u.style[2]=0.9f; u.style[3]=0.018f;  // ink width 0.675 px at 1x (25% thinner than 0.9)
  u.ink[0]=0.035f; u.ink[1]=0.045f; u.ink[2]=0.07f; u.ink[3]=float(light_count);
  // Fixed artistic controls, read once; live effect toggles remain the existing menu toggles.
  static const std::array<float,4> params=[] {
    std::array<float,4> a{0.675f,0.85f,0.9f,0.018f};  // ink width 0.675 (25% thinner), ink strength, light gain, crease depth
    if(const char* e=NIMBUS_DEVENV("NIMBUS_STYLE_PARAMS")) std::sscanf(e,"%f,%f,%f,%f",&a[0],&a[1],&a[2],&a[3]);
    const std::array<float,4> lo{0.25f,0.f,0.f,0.003f}, hi{3.f,1.f,2.f,0.15f};
    for(int i=0;i<4;i++) a[i]=std::isfinite(a[i])?std::clamp(a[i],lo[i],hi[i]):lo[i];
    return a;
  }();
  std::memcpy(u.style,params.data(),sizeof u.style);
  const auto& profile=visual::profiles().values();
  std::memcpy(u.reflection,profile.reflection.data(),sizeof u.reflection);
  std::memcpy(u.ambient,profile.ao.data(),sizeof u.ambient);
  if(NIMBUS_DEVENV("NIMBUS_WFX_SSAO_PARAMS")) {
    const auto& legacy=wfx_params();
    if(std::isfinite(legacy.ssao[0]))u.ambient[0]=std::clamp(legacy.ssao[0],0.05f,4.f);
    if(std::isfinite(legacy.ssao[1]))u.ambient[1]=std::clamp(1.f-legacy.ssao[1],0.f,0.7f);
  }
  std::memcpy(u.grade,profile.grade.data(),sizeof u.grade);
  static const bool legacy_grade=NIMBUS_DEVENV("NIMBUS_WFX_LUT_PARAMS")!=nullptr;
  if(legacy_grade)std::memcpy(u.grade,wfx_params().lut,sizeof u.grade);
  u.eventTime[3]=scene_time();
  prepare_post_pipes(comp);
  g_ki.shown += light_count;
  const Range r = push_uniform(reinterpret_cast<const uint8_t*>(&u), sizeof u);
  // The ink and the speed lines run at the display copy (style_end_point): a projectile makes a light, the light moves
  // the post point from the display copy to the first 2D draw after the 3D scene, and every fighter drawn after that
  // point had no outline during projectile effects.
  const uint32_t style_end = comp & (STYLE_INK | STYLE_LINES);
  g_style_end = StyleEnd{r, style_end};
  const uint32_t now = comp & ~style_end;
  if (light_count == 0u && now == 0u) return;
  const uint32_t mode = (light_count && !(now & STYLE_LIGHT) ? (env().kilight >= 5 && env().kilight <= 8 ? 8u : 1u) : 0u) | (now << 8);
  if (split_efb_pass(PostPassData{.uniforms = r, .count = light_count, .mode = mode})) {
    g_ki.posts++;
    g_ib_posts += g_in_between;
  } else {
    g_ki.splits_failed++;
  }
}
// The display copy: the ink and speed lines over everything the picture drew (the masks since the post point).
static void style_end_point() {
  const StyleEnd e = g_style_end;
  g_style_end = StyleEnd{};
  if (e.bits == 0u || !g_have_cam) return;
  if (!split_efb_pass(PostPassData{.uniforms = e.uniforms, .count = 0u, .mode = e.bits << 8})) g_ki.splits_failed++;
}
void present_grade();  // the world-FX colour grade at the present (defined after PostPipes)
// A display (XFB) copy ends a picture.
static void end_picture() {
  present_grade();
  if(!g_in_between) {
    if(g_have_cam) {++g_accent_frame;g_accent_idle=0;}
    else if(++g_accent_idle==8u) {g_events.reset();g_tracked.clear();g_accent_frame=0;}
  }
  if (env().stats != 0) {
    if (tracing()) {
      trace_flush();
      std::fprintf(stderr, "[lfx-trace] picture %llu: %s\n", (unsigned long long)g_picture, g_trace.c_str());
      g_trace.clear();
    }
    g_stats.pictures++;
    if (g_stats.pictures % 300 == 0) print_stats();
  }
  if (g_env.wfx_stats != 0 && g_pic_persp >= 20u && !g_in_between && g_scene_frames % 100 == 99)
    std::fprintf(stderr, "[wfx] scene frames %llu: per frame sky %.2f (%.0f verts), water %.2f, fogged %.2f\n",
                 (unsigned long long)g_scene_frames + 1, g_wstats.sky / 100.0, g_wstats.sky_verts / 100.0,
                 g_wstats.water / 100.0, g_wstats.fog / 100.0),
        g_wstats = {};
  if (g_pic_persp >= 20u && !g_in_between) ++g_scene_frames;
  if(g_pic_persp>=20u && !g_in_between) visual::profiles().advance();
  g_pic_persp = 0;
  g_sky_base_done = false;
  ++g_picture;
  g_seen_persp = false;
  g_ortho_mark = false;
  g_post_done = false;
  g_style_end = StyleEnd{};
  g_have_cam = false;
  g_raw.clear();
  g_fog_seen = false;
  g_sun_seen = false;
  g_sun_level = 0.f;
  g_dome_seen = false;
}
void on_copy(const core::EfbCopyCommand& cmd, bool is_xfb, uint32_t dst_w, uint32_t dst_h) {
  g_mask_casters=true;g_mask_caster_vertices=0;
  struct ClearRecent { ~ClearRecent() { g_recent.clear(); } } clear_recent;
  if (is_xfb) {
    g_ib_xfb += g_in_between;
    g_tone = 0;
    g_tone_mixed = false;
    if (!g_post_done && g_seen_persp) post_point();
    style_end_point();
    if (env().stats != 0) trace_event('X');
    end_picture();
    end_style_picture();
    return;
  }
  g_copies.insert_or_assign(cmd.dest_address, CopyInfo{cmd.format, dst_w, dst_h, g_picture, g_tone_mixed ? 0u : g_tone,cmd.width,cmd.height});
  g_tone = 0;
  g_tone_mixed = false;
  if (env().stats == 0) return;
  g_stats.copies++;
  if (cmd.width <= 256u && cmd.height <= 256u) g_stats.copies_small++;
  if (tracing()) {
    trace_flush();
    char b[96];
    std::snprintf(b, sizeof b, "C%x:%ux%u%s@%08x ", cmd.format, cmd.width, cmd.height, cmd.clear ? "+clr" : "",
                  cmd.dest_address);
    g_trace += b;
  }
  static int shown = 0;
  if (shown < 2)
    for (const auto& r : g_recent) std::fprintf(stderr, "[lfx-caster] %s\n", r.c_str());
  if (shown++ < 12)
    std::fprintf(stderr,
                 "[lfx-copy] picture %llu: EFB copy fmt 0x%x src %u,%u %ux%u -> %08x (%ux%u) half %d clear %d "
                 "intensity %d\n",
                 (unsigned long long)g_picture, cmd.format, cmd.src_x, cmd.src_y, cmd.width, cmd.height,
                 cmd.dest_address, dst_w, dst_h, cmd.half_scale ? 1 : 0, cmd.clear ? 1 : 0,
                 cmd.is_intensity ? 1 : 0);
}
struct ShadowImage {TextureHandle texture,raw;uint64_t picture=0;};
static absl::flat_hash_map<uint32_t,ShadowImage> g_shadow_images;
static void invalidate_shadow_images(){g_shadow_images.clear();}
static void prepare_shadow(const core::EfbCopyCommand& cmd,bool display,const ClipRect& rect) {
  if(auto old=g_shadow_images.find(cmd.dest_address);old!=g_shadow_images.end())old->second.picture=UINT64_MAX;
  const bool mask=cmd.format==GX_CTF_R4 && g_mask_casters && g_mask_caster_vertices>4u;
  const bool color=cmd.format==GX_TF_RGB565 && g_tone && !g_tone_mixed;
  if(env().shadows!=2 || display || (!mask && !color) || cmd.width>256u || cmd.height>256u || !cmd.width || !cmd.height)return;
  const auto targetSize=get_render_target_size();
  uint32_t n=std::max(visual::profiles().values().shadowSize,uint32_t(std::max(rect.width,1)));
  uint32_t rawWidth=n,rawHeight=std::max(1u,uint32_t(std::lround(float(n)*float(rect.height)/float(std::max(rect.width,1)))));
  uint32_t height=rawHeight;
  if(!mask){
    const float scale=std::min({float(n)/std::max(rect.width,1),
      float(std::max(2048,rect.width))/std::max(rect.width,1),
      float(std::max(2048,rect.height))/std::max(rect.height,1)});
    n=rawWidth=std::max(1u,uint32_t(std::lround(rect.width*scale)));
    height=rawHeight=std::max(1u,uint32_t(std::lround(rect.height*scale)));
  }
  if(mask){
    // Render in the original EFB coordinate system, then crop with the existing
    // R4 converter. This preserves viewports that extend beyond the copy rect.
    const float scale=std::min({float(n)/std::max(rect.width,1),
      float(std::max(2048u,targetSize.x))/std::max(1u,targetSize.x),
      float(std::max(1536u,targetSize.y))/std::max(1u,targetSize.y)});
    rawWidth=std::max(1u,uint32_t(std::lround(targetSize.x*scale)));
    rawHeight=std::max(1u,uint32_t(std::lround(targetSize.y*scale)));
    n=std::max(1u,uint32_t(std::lround(rect.width*scale)));
    height=std::max(1u,uint32_t(std::lround(rect.height*scale)));
  }
  if(!g_shadow_images.contains(cmd.dest_address) && g_shadow_images.size()>=32u)g_shadow_images.clear();
  auto& entry=g_shadow_images[cmd.dest_address];
  if(!entry.raw || entry.raw->size.width!=rawWidth || entry.raw->size.height!=rawHeight ||
     entry.texture->size.width!=n || entry.texture->size.height!=height || bool(entry.texture!=entry.raw)!=mask) {
    const auto format=webgpu::g_graphicsConfig.surfaceConfiguration.format;
    const wgpu::TextureDescriptor d{.label="Anime projected shadow",.usage=wgpu::TextureUsage::RenderAttachment|wgpu::TextureUsage::TextureBinding,
      .dimension=wgpu::TextureDimension::e2D,.size={rawWidth,rawHeight,1},.format=format};
    auto tex=webgpu::g_device.CreateTexture(&d);auto view=tex.CreateView();
    entry.raw=std::make_shared<TextureRef>(tex,view,view,wgpu::Extent3D{rawWidth,rawHeight,1},format,1,GX_TF_RGBA8);
    entry.texture=entry.raw;
    if(mask){
      auto md=d;md.size={n,height,1};md.format=wgpu::TextureFormat::RGBA8Unorm;md.label="Character shadow R4";
      auto mt=webgpu::g_device.CreateTexture(&md);auto mv=mt.CreateView();
      entry.texture=std::make_shared<TextureRef>(mt,mv,mv,wgpu::Extent3D{n,height,1},md.format,1,GX_CTF_R4);
    }
  }
  if(request_shadow_replay(entry.raw,rect,mask?entry.texture:TextureHandle{}))entry.picture=g_picture;
  else entry.picture=UINT64_MAX;
  if(env().stats)std::fprintf(stderr,"[style-shadow] %08x %ux%u fmt %u redraw %s\n",cmd.dest_address,n,height,cmd.format,entry.picture==g_picture?"queued":"refused viewport");
}
static uint32_t constant_tone(const core::DrawPlan& p) {
  const auto& k = p.pipeline.shader;
  if (k.tev_valid == 0u || k.num_tev_stages != 1u) return 0;
  const auto& t = k.tev_stages[0];
  if (t.cc_a != 15u || t.cc_b != 15u || t.cc_c != 15u || t.cc_bias != 0u || t.cc_scale != 0u) return 0;
  int reg;
  switch (t.cc_d) {
  case 14:
    if(t.ksel_kc>=12u && t.ksel_kc<=15u){
      const auto& c=p.pixel_constants.kcolors[t.ksel_kc-12u];
      return 0x01000000u | (uint32_t(std::clamp(c[0],0,255))<<16) |
        (uint32_t(std::clamp(c[1],0,255))<<8) | uint32_t(std::clamp(c[2],0,255));
    }
    return 0;
  case 0: reg = 0; break;  // CPREV (colour register 0)
  case 2: reg = 1; break;  // C0
  case 4: reg = 2; break;  // C1
  case 6: reg = 3; break;  // C2
  default: return 0;
  }
  const auto& c = p.pixel_constants.colors[reg];
  auto u8 = [](int32_t v) { return uint32_t(std::clamp(v, 0, 255)); };
  return 0x01000000u | (u8(c[0]) << 16) | (u8(c[1]) << 8) | u8(c[2]);
}
// Tag byte for this draw (litchan[2].cel); 0 when every LFX switch is off. *tone: 0x01RRGGBB to put in the pixel
// uniform's alpha_ref.z (hard-edged shadow receivers), else 0.
// What a draw gets: the two tag bytes and, when set, pixel-uniform overrides in fields its shader never reads.
struct DrawFx {
  uint8_t lfx = 0, wfx = 0, afx = 0, mask_role = 0;
  bool override_afx = false;
  bool reflective = false;
  float reflectivity = 0.45f;
  bool haze = false;             // painted haze in the draw (litchan[2].cel 0x20): pixel uniform rows haze / hazecol
  bool sky = false;              // classified as a sky dome layer (never hazed)
  bool pc = false;               // override the pixel uniform
  int32_t alpha_ref_z = 0;       // 0xRRGGBB: shadow caster tone (receivers) / sky base colour (sky)
  float time = 0.f;              // scene time in seconds (sky clouds, water bands) -> fogcolor.w in ms
};
// ---- World FX tagging (litchan[3].cel) ----
// Bits: 0x01 painted sky, 0x02 clouds (layers - 1 in 0x30), 0x04 stylized water, 0x08 banded game fog, 0x40 flattened
// sky layer (dome layers after the first);
// 0x80 = debug tint (NIMBUS_WFX=9) with the class in the low bits.
enum : uint8_t { WT_SKY = 0x01, WT_CLOUDS = 0x02, WT_WATER = 0x04, WT_FOG = 0x08, WT_SKYFLAT = 0x40, WT_DEBUG = 0x80 };
// Texture scroll detection (water): per texture address, texgen 0's matrix translation and the scene frame it was seen.
struct Scroll { float t[2]{}; uint64_t frame = 0; bool moving = false; };
absl::flat_hash_map<uint32_t, Scroll> g_scroll;
// Sky: perspective, not an additive effect, z-write off, culled (domes cull back faces; effect billboards do not),
// unlit, textured, opaque or plain alpha, and dome-sized (view-space extent > 200 units; Arrival's three dome layers
// are 1000-2000 wide, the scene ~300).
static bool is_sky(const core::DrawPlan& p, bool persp, bool fx) {
  const auto& pk = p.pipeline;
  const auto& k = pk.shader;
  if (!(persp && !fx && pk.depth_update == 0u && pk.cull_mode != 0u && !core::directional_lighting(k) && k.textured != 0u &&
        k.num_tex_gens != 0u && (pk.blend_enable == 0u || (pk.src_factor == 4u && pk.dst_factor == 5u)) &&
        k.zfreeze == 0u))
    return false;
  const Bounds b = view_bounds(p);
  return b.n && std::max({b.hi[0] - b.lo[0], b.hi[1] - b.lo[1], b.hi[2] - b.lo[2]}) > 200.f;
}
// Water: perspective, depth-tested, alpha-blended, unlit-or-lit, its texgen-0 matrix translation scrolls from one
// scene frame to the next (and it is not the sky).
// NIMBUS_WFX_WATER_TEX="addr,addr,...": texture addresses (hex) that are water whatever the heuristic says (the
// per-stage allow list; also a way to try the water look on any surface).
static bool water_listed(uint32_t a) {
  static const std::vector<uint32_t> list = [] {
    std::vector<uint32_t> v;
    if (const char* e = NIMBUS_DEVENV("NIMBUS_WFX_WATER_TEX"))
      for (const char* q = e; *q;) {
        char* end;
        const unsigned long x = std::strtoul(q, &end, 16);
        if (end == q) break;
        v.push_back(uint32_t(x));
        q = *end ? end + 1 : end;
      }
    return v;
  }();
  return std::find(list.begin(), list.end(), a) != list.end();
}
static bool is_water(const core::DrawPlan& p, bool persp, bool fx) {
  const auto& pk = p.pipeline;
  const auto& k = pk.shader;
  if (persp && k.textured != 0u && k.num_tex_gens != 0u &&
      water_listed(p.texmap_mask ? p.textures[std::countr_zero(p.texmap_mask)].address : p.primary.address))
    return true;
  if (!persp || fx || pk.depth_test == 0u || pk.blend_enable == 0u || pk.src_factor != 4u || pk.dst_factor != 5u ||
      k.num_tex_gens == 0u || k.textured == 0u || k.has_pos_mtx_idx != 0u || k.zfreeze != 0u)
    return false;
  // Scrolling clouds and billboard scenery are common in Budokai. Automatic
  // water selection also requires a horizontal sheet; content profiles cover
  // authored surfaces that cannot be inferred from this geometry.
  const size_t stride=p.vertex_stride/4u;
  if(p.gpu_decode || stride<3u || p.vertex_count<3u || p.vertices.size()<size_t(p.vertex_count)*stride)return false;
  float lo[3]={1e30f,1e30f,1e30f},hi[3]={-1e30f,-1e30f,-1e30f};
  for(uint32_t i=0;i<p.vertex_count;i++)for(unsigned j=0;j<3;j++){
    const float v=p.vertices[size_t(i)*stride+j];if(!std::isfinite(v))return false;
    lo[j]=std::min(lo[j],v);hi[j]=std::max(hi[j],v);
  }
  const float span=std::max(hi[0]-lo[0],hi[2]-lo[2]);
  if(span<0.1f || hi[1]-lo[1]>std::max(0.005f,span*0.002f))return false;
  const uint32_t a = p.texmap_mask ? p.textures[std::countr_zero(p.texmap_mask)].address : p.primary.address;
  Scroll& sc = g_scroll[a];
  const float t[2] = {p.constants.texmatrices[0][3], p.constants.texmatrices[1][3]};
  if (!g_in_between && sc.frame != g_scene_frames) {
    sc.moving = sc.frame + 1 == g_scene_frames && (t[0] != sc.t[0] || t[1] != sc.t[1]);
    sc.t[0] = t[0];
    sc.t[1] = t[1];
    sc.frame = g_scene_frames;
  }
  if (g_scroll.size() > 4096u) g_scroll.clear();
  return sc.moving;
}
static uint8_t wfx_tag(const core::DrawPlan& p, bool persp, bool fx, DrawFx* d) {
  const auto& e = env();
  if ((e.wfx == 0u && e.wfx_debug == 0 && e.wfx_stats == 0) || p.pipeline.shader.tev_valid == 0u) return 0;
  const auto material=visual::profiles().material(texture_style(p.primary.address).identity);
  if(material.surface==visual::Surface::Ignore) return 0;
  uint8_t cls = 0;
  const bool profileSurface=persp && p.pipeline.color_update && p.pipeline.shader.textured && p.pipeline.shader.num_tex_gens;
  const bool forcedSky=profileSurface && material.surface==visual::Surface::Sky;
  const bool forcedWater=profileSurface && p.pipeline.depth_test && (material.surface==visual::Surface::Water || material.surface==visual::Surface::Reflective);
  if (forcedSky || is_sky(p, persp, fx)) cls = WT_SKY;
  else if (forcedWater || is_water(p, persp, fx)) cls = WT_WATER;
  else if (p.pipeline.shader.fog_fsel != 0u) cls = WT_FOG;
  d->sky = cls == WT_SKY;
  if (e.wfx_stats != 0 && cls != 0) {
    (cls == WT_SKY ? g_wstats.sky : cls == WT_WATER ? g_wstats.water : g_wstats.fog)++;
    if (cls == WT_SKY) g_wstats.sky_verts += p.vertex_count;
    static std::unordered_set<uint64_t> seen;
    const auto& pk = p.pipeline;
    const uint64_t sig = (uint64_t(cls) << 56) ^ (uint64_t(p.primary.address) << 8) ^ pk.cull_mode ^ (uint64_t(pk.depth_test) << 4);
    if (seen.insert(sig).second && seen.size() < 64) {
      const Bounds b = view_bounds(p);
      std::fprintf(stderr,
                   "[wfx-tag] scene frame %llu: %s verts %u tex %08x fmt %u %ux%u blend %u %u/%u z %u%u cull %u fog %u "
                   "texgens %u tev %u, view box (%.0f %.0f %.0f)-(%.0f %.0f %.0f)\n",
                   (unsigned long long)g_scene_frames, cls == WT_SKY ? "sky" : cls == WT_WATER ? "water" : "fogged",
                   p.vertex_count, p.primary.address, p.primary.format, p.primary.width, p.primary.height, pk.blend_enable,
                   pk.src_factor, pk.dst_factor, pk.depth_test, pk.depth_update, pk.cull_mode,
                   p.pipeline.shader.fog_fsel, p.pipeline.shader.num_tex_gens, p.pipeline.shader.num_tev_stages,
                   b.lo[0], b.lo[1], b.lo[2], b.hi[0], b.hi[1], b.hi[2]);
    }
  }
  if (cls == 0) return 0;
  d->reflective=cls==WT_WATER && persp && p.pipeline.color_update && p.pipeline.depth_test;
  d->reflectivity=material.reflection;
  if (cls == WT_SKY && (e.wfx & WFX_HAZE) && !(e.wfx & (WFX_SKY | WFX_CLOUDS))) {  // the haze colour fallback
    float o[4];
    const Bounds b = view_bounds(p);
    tev_mean(p, b.color, o);
    std::memcpy(g_sky_rgb, o, sizeof g_sky_rgb);
  }
  if (e.wfx_debug == 9) return uint8_t(WT_DEBUG | cls);
  uint8_t tag = 0;
  // The painted sky and the clouds replace the first dome layer of the picture (the sky itself); later layers
  // (Arrival: distant mountains, the game's own clouds) are drawn over it unchanged.
  const bool sky_base = cls == WT_SKY && !g_sky_base_done;
  if (cls == WT_SKY) g_sky_base_done = true;
  if (sky_base) {  // the dome's model space is world-aligned (y up): its rotation places a world sun direction
    for (int r = 0; r < 3; ++r)
      for (int c = 0; c < 3; ++c) g_dome_rot[r][c] = p.constants.posnormalmatrix[r][c];
    g_dome_seen = true;
  }
  if (sky_base && (e.wfx & (WFX_SKY | WFX_CLOUDS))) {
    if (e.wfx & WFX_SKY) tag |= WT_SKY;
    if (e.wfx & WFX_CLOUDS) tag |= uint8_t(WT_CLOUDS | ((e.clouds - 1) << 4));
    float o[4];
    const Bounds b = view_bounds(p);
    tev_mean(p, b.color, o);
    std::memcpy(g_sky_rgb, o, sizeof g_sky_rgb);
    auto u8 = [](float v) { return int32_t(std::lround(std::clamp(v, 0.f, 1.f) * 255.f)); };
    d->pc = true;
    d->alpha_ref_z = (u8(o[0]) << 16) | (u8(o[1]) << 8) | u8(o[2]);
    d->time = scene_time();
  } else if (cls == WT_SKY && !sky_base && (e.wfx & WFX_SKY)) {
    tag = WT_SKYFLAT;
  } else if (cls == WT_WATER && (e.wfx & WFX_WATER) && material.surface!=visual::Surface::Reflective) {
    tag = WT_WATER;
    d->pc = true;
    d->time = scene_time();
  } else if (cls == WT_FOG && (e.wfx & WFX_FOGBANDS)) {
    tag = WT_FOG;
  }
  return tag;
}
static bool mutable_style_source(const core::DrawPlan& p) {
  if (g_efbCopyTextures.contains(p.primary.address)) return true;
  for (uint32_t rest=p.texmap_mask&255u;rest;rest&=rest-1u)
    if (g_efbCopyTextures.contains(p.textures[std::countr_zero(rest)].address)) return true;
  return false;
}
void on_draw(const core::DrawPlan& p, DrawFx* d) {
  const bool persp = perspective(p.constants);
  g_pic_persp += persp;
  uint32_t addr = 0;
  const CopyInfo* src = sampled_copy(p, &addr);
  const bool fx = additive_fx(p);
  if(env().shadows){
    const bool caster=!persp && !p.pipeline.shader.textured && constant_tone(p)!=0u;
    g_mask_casters=g_mask_casters && caster;
    if(caster)g_mask_caster_vertices+=p.vertex_count;
  }
  const bool mutable_source = mutable_style_source(p);
  const bool style_fx = !mutable_source && core::effect_draw(p.pipeline,persp) != core::EffectRole::None;
  const auto role = style_fx ? style_role(p) : core::EffectRole::None;
  if(env().stats && persp && p.pipeline.blend_enable && !p.pipeline.depth_update && p.pipeline.shader.textured){
    static std::unordered_set<uint64_t> seen;
    const auto& k=p.pipeline.shader;
    const uint64_t signature=texture_style(p.primary.address).identity ^ (uint64_t(p.pipeline.src_factor)<<48) ^ (uint64_t(p.pipeline.dst_factor)<<52);
    if(seen.size()<192 && seen.insert(signature).second)
      std::fprintf(stderr,"[style-draw] tex %08x verts %u blend %u/%u ztest %u lit %u active %u pn %u cull %u role %u\n",
        p.primary.address,p.vertex_count,p.pipeline.src_factor,p.pipeline.dst_factor,p.pipeline.depth_test,k.lit_valid,
        core::directional_lighting(k),k.has_pos_mtx_idx,p.pipeline.cull_mode,unsigned(role));
  }
  if (env().afx && (style_fx || mutable_source)) {
    d->override_afx = true;
    d->afx = core::effect_tag(env().afx==9 ? core::EffectRole::Debug : role,p.pipeline);
  }
  if (!mutable_source && p.pipeline.shader.tev_valid && collecting_style_masks() && (composite_mask() & (STYLE_INK|STYLE_LIGHT|WFX_SSR_WATER|WFX_HEATHAZE|WFX_SSAO|WFX_SUNSHAFTS|STYLE_LINES|STYLE_IMPACT))) {
    if (core::character_draw(p.pipeline,persp)) d->mask_role=1;
    else if (style_fx && role!=core::EffectRole::None) d->mask_role=role==core::EffectRole::Smoke?4u:2u;
  }
  if (env().shadows != 0 && !g_tone_mixed) {
    const uint32_t t = constant_tone(p);
    if (t == 0u || (g_tone != 0u && g_tone != t)) g_tone_mixed = true;
    else g_tone = t;
  }
  if (env().stats != 0) {
    g_stats.draws++;
    g_ib_draws += g_in_between;
    (persp ? g_stats.persp : g_stats.ortho)++;
    if (!persp && g_seen_persp && !g_ortho_mark) {
      g_stats.ortho_after_persp++;
      g_ortho_mark = true;
    }
    if (src) {
      g_stats.efb_samplers++;
      if (is_receiver(p, *src)) g_stats.receivers++;
      const auto& pk = p.pipeline;
      const auto& k = pk.shader;
      // signature of an EFB-copy-sampling draw, printed at first sight
      static std::unordered_set<uint64_t> seen;
      const uint64_t sig = (uint64_t(pk.src_factor) << 56) | (uint64_t(pk.dst_factor) << 48) |
                           (uint64_t(pk.blend_enable) << 47) | (uint64_t(persp) << 46) |
                           (uint64_t(pk.depth_test) << 45) | (uint64_t(pk.depth_update) << 44) |
                           (uint64_t(k.lit_valid) << 43) | (uint64_t(k.num_tex_gens) << 36) |
                           (uint64_t(k.tex_gens[0].projection) << 35) | (uint64_t(k.tex_gens[0].sourcerow) << 28) |
                           (uint64_t(k.num_tev_stages) << 20) | (uint64_t(src->format & 0xff) << 8) |
                           uint64_t(k.has_pos_mtx_idx);
      if (seen.insert(sig).second && seen.size() < 48)
        std::fprintf(stderr,
                     "[lfx-sampler] picture %llu: draw samples EFB copy %08x (fmt 0x%x %ux%u, copied in picture "
                     "%llu): blend %u src %u dst %u sub %u, %s, ztest %u zupd %u zfunc %u, lit %u, texgens %u "
                     "(tg0 type %u row %u proj %u), tev %u, verts %u, pnmtx %u, cull %u, color0 %u\n",
                     (unsigned long long)g_picture, addr, src->format, src->width, src->height,
                     (unsigned long long)src->picture, pk.blend_enable, pk.src_factor, pk.dst_factor,
                     pk.blend_subtract, persp ? "persp" : "ortho", pk.depth_test, pk.depth_update, pk.depth_func,
                     k.lit_valid, k.num_tex_gens, k.tex_gens[0].texgentype, k.tex_gens[0].sourcerow,
                     k.tex_gens[0].projection, k.num_tev_stages, p.vertex_count, k.has_pos_mtx_idx, pk.cull_mode,
                     k.has_color0);
      static int shown_tev = 0;
      if (is_receiver(p, *src) && shown_tev++ < 2) {
        const auto& pc = p.pixel_constants;
        for (uint32_t i = 0; i < k.num_tev_stages && i < 4u; ++i) {
          const auto& t = k.tev_stages[i];
          std::fprintf(stderr,
                       "[lfx-recv-tev] stage %u: color a%u b%u c%u d%u bias %u op %u clamp %u scale %u dest %u | alpha "
                       "a%u b%u c%u d%u bias %u op %u | ksel kc %u ka %u | order texcoord %u texmap %u chan %u en %u "
                       "| tex_swap %u%u%u%u ras_swap %u%u%u%u\n",
                       i, t.cc_a, t.cc_b, t.cc_c, t.cc_d, t.cc_bias, t.cc_op, t.cc_clamp, t.cc_scale, t.cc_dest,
                       t.ac_a, t.ac_b, t.ac_c, t.ac_d, t.ac_bias, t.ac_op, t.ksel_kc, t.ksel_ka,
                       t.tevorders_texcoord, t.tevorders_texmap, t.tevorders_colorchan, t.tevorders_enable,
                       t.tex_swap[0], t.tex_swap[1], t.tex_swap[2], t.tex_swap[3], t.ras_swap[0], t.ras_swap[1],
                       t.ras_swap[2], t.ras_swap[3]);
        }
        std::fprintf(stderr,
                     "[lfx-recv-tev] regs: c0 %d %d %d %d c1 %d %d %d %d c2 %d %d %d %d c3 %d %d %d %d | k0 %d %d %d %d "
                     "k1 %d %d %d %d k2 %d %d %d %d k3 %d %d %d %d | chans %u lit %u mat0 src %u | fog %u | alpha "
                     "comp %u/%u logic %u\n",
                     pc.colors[0][0], pc.colors[0][1], pc.colors[0][2], pc.colors[0][3], pc.colors[1][0],
                     pc.colors[1][1], pc.colors[1][2], pc.colors[1][3], pc.colors[2][0], pc.colors[2][1],
                     pc.colors[2][2], pc.colors[2][3], pc.colors[3][0], pc.colors[3][1], pc.colors[3][2],
                     pc.colors[3][3], pc.kcolors[0][0], pc.kcolors[0][1], pc.kcolors[0][2], pc.kcolors[0][3],
                     pc.kcolors[1][0], pc.kcolors[1][1], pc.kcolors[1][2], pc.kcolors[1][3], pc.kcolors[2][0],
                     pc.kcolors[2][1], pc.kcolors[2][2], pc.kcolors[2][3], pc.kcolors[3][0], pc.kcolors[3][1],
                     pc.kcolors[3][2], pc.kcolors[3][3], k.num_color_chans, k.lit_valid, k.litchan[0].matsource,
                     k.fog_fsel, k.alpha_comp0, k.alpha_comp1, k.alpha_logic);
        const Bounds b = view_bounds(p);
        std::fprintf(stderr, "[lfx-recv-tev] vcolor0 %.2f %.2f %.2f %.2f, view box (%.0f %.0f %.0f)-(%.0f %.0f %.0f)\n",
                     b.color[0], b.color[1], b.color[2], b.color[3], b.lo[0], b.lo[1], b.lo[2], b.hi[0], b.hi[1],
                     b.hi[2]);
      }
    }
    if (fx) {
      g_stats.fx_a++;
      g_stats.fx_a_verts += p.vertex_count;
      static int shown = 0, seen = 0;
      if (shown < 60 && (seen++ % 5) == 0) {
        ++shown;
        const Bounds b = view_bounds(p);
        const auto& pc = p.pixel_constants;
        std::fprintf(stderr,
                     "[lfx-fx] picture %llu: additive FX verts %u src %u, view box (%.0f %.0f %.0f)-(%.0f %.0f %.0f), "
                     "vcolor0 %.2f %.2f %.2f %.2f, tev %u kc0 %d %d %d %d kc1 %d %d %d %d c0 %d %d %d %d, tex %08x "
                     "fmt %u %ux%u\n",
                     (unsigned long long)g_picture, p.vertex_count, p.pipeline.src_factor, b.lo[0], b.lo[1], b.lo[2],
                     b.hi[0], b.hi[1], b.hi[2], b.color[0], b.color[1], b.color[2], b.color[3],
                     p.pipeline.shader.num_tev_stages, pc.kcolors[0][0], pc.kcolors[0][1], pc.kcolors[0][2],
                     pc.kcolors[0][3], pc.kcolors[1][0], pc.kcolors[1][1], pc.kcolors[1][2], pc.kcolors[1][3],
                     pc.colors[1][0], pc.colors[1][1], pc.colors[1][2], pc.colors[1][3], p.primary.address, p.primary.format,
                     p.primary.width, p.primary.height);
      }
    }
    trace_event(src ? 'R' : fx ? 'A' : persp ? 'P' : 'O');
    if (g_recent.size() < 16) {
      const auto& pk = p.pipeline;
      const auto& k = pk.shader;
      const auto& pc = p.pixel_constants;
      const auto& t = k.tev_stages[0];
      char b[512];
      std::snprintf(b, sizeof b,
                    "%s verts %u blend %u %u/%u z %u%u tev %u st0 c %u %u %u %u a %u %u %u %u kc %u order tc %u map %u "
                    "chan %u en %u | c0 %d %d %d %d k0 %d %d %d %d k1 %d %d %d %d | lit %u chans %u tex %u cull %u | c2 %d %d %d "
                    "%d c1 %d %d %d %d",
                    persp ? "persp" : "ortho", p.vertex_count, pk.blend_enable, pk.src_factor, pk.dst_factor,
                    pk.depth_test, pk.depth_update, k.num_tev_stages, t.cc_a, t.cc_b, t.cc_c, t.cc_d, t.ac_a,
                    t.ac_b, t.ac_c, t.ac_d, t.ksel_kc, t.tevorders_texcoord, t.tevorders_texmap,
                    t.tevorders_colorchan, t.tevorders_enable, pc.colors[0][0], pc.colors[0][1], pc.colors[0][2],
                    pc.colors[0][3], pc.kcolors[0][0], pc.kcolors[0][1], pc.kcolors[0][2], pc.kcolors[0][3],
                    pc.kcolors[1][0], pc.kcolors[1][1], pc.kcolors[1][2], pc.kcolors[1][3], k.lit_valid,
                    k.num_color_chans, k.textured, pk.cull_mode, pc.colors[3][0], pc.colors[3][1], pc.colors[3][2],
                    pc.colors[3][3], pc.colors[2][0], pc.colors[2][1], pc.colors[2][2], pc.colors[2][3]);
      g_recent.emplace_back(b);
    }
  }
  if (!persp && g_seen_persp && !g_post_done && g_have_cam) {
    // Orthographic shadow tiles may follow world geometry before the HUD.
    // Only a 2D draw whose executed coverage reaches the scene can end it (never an effect sprite: not the HUD).
    const auto vp=current_viewport();const auto sc=current_scissor();
    const float left=std::max({vp.left,float(sc.x),g_cam_vp.left});
    const float top=std::max({vp.top,float(sc.y),g_cam_vp.top});
    const float right=std::min({vp.left+vp.width,float(sc.x+sc.width),g_cam_vp.left+g_cam_vp.width});
    const float bottom=std::min({vp.top+vp.height,float(sc.y+sc.height),g_cam_vp.top+g_cam_vp.height});
    if(left<right && top<bottom && !fx && !style_fx)post_point();
  }
  if (persp && !g_post_done && (env().kilight != 0 || composite_mask() != 0u)) {
    if (p.pipeline.depth_update != 0u && p.pipeline.depth_test != 0u) {
      std::memcpy(g_cam_proj, p.constants.projection, sizeof g_cam_proj);
      g_cam_vp = current_viewport();
      g_have_cam = true;
    }
    if (style_fx && (env().kilight != 0 || env().lines || env().impact || (env().wfx & WFX_HEATHAZE) != 0u)) {
      ki_collect(p);
      g_ki.raw++;
    }
    const auto& k = p.pipeline.shader;
    if ((env().wfx & WFX_HAZE) && k.fog_fsel != 0u && !g_fog_seen) {  // the stage fog colour
      for (int i = 0; i < 3; ++i) g_fog_rgb[i] = std::clamp(p.pixel_constants.fogcolor[i], 0, 255) / 255.f;
      g_fog_seen = true;
    }
    if ((env().wfx & WFX_SUNSHAFTS) && k.lit_valid != 0u) {  // the sun: the brightest far light of the lit draws
      const uint8_t mask = k.litchan[0].light_mask;
      for (int i = 0; i < 8; ++i) {
        if (!(mask & (1u << i))) continue;
        const auto& L = p.constants.lights[i];
        const float len = std::sqrt(L.pos[0] * L.pos[0] + L.pos[1] * L.pos[1] + L.pos[2] * L.pos[2]);
        const float lvl = float(L.color[0] + L.color[1] + L.color[2]);
        if (len < 1e4f || lvl <= g_sun_level) continue;
        for (int j = 0; j < 3; ++j) {
          g_sun_dir[j] = L.pos[j] / len;
          g_sun_rgb[j] = std::clamp(L.color[j], 0, 255) / 255.f;
        }
        g_sun_level = lvl;
        g_sun_seen = true;
      }
    }
  }
  if (persp) g_seen_persp = true;
  uint8_t tag = 0;
  if (p.pipeline.shader.tev_valid != 0u) {
    if (env().shadows != 0 && src && is_receiver(p, *src)) {
      if (env().shadows == 9) {
        tag |= 0x09u;
      } else if (src->tone != 0u && src->format==GX_TF_RGB565) {
        tag |= 0x01u;
        d->pc = true;
        d->alpha_ref_z = int32_t(src->tone & 0xFFFFFFu);
      }
    }
    if (env().kilight == 9 && fx) tag |= 0x10u;
  }
  d->lfx = tag;
  if (!src) d->wfx = wfx_tag(p, persp, fx, d);
  // The painted haze is drawn by every perspective colour draw that is not a sky layer or an additive effect (the
  // composite used to haze the whole picture by its depth; sky and additive energy stayed clear there too).
  if (haze_in_draws() && persp && !fx && !d->sky && p.pipeline.shader.tev_valid != 0u && p.pipeline.color_update != 0u &&
      (d->wfx & 0x80u) == 0u) {
    d->haze = true;
    d->lfx |= 0x20u;
    d->pc = true;
  }
  if(persp && !g_in_between) visual::profiles().observe(texture_style(p.primary.address).identity);
  if(!mutable_source && d->reflective) {
    d->override_afx=true; d->afx=0; // water is a surface, not alpha smoke
    if(env().wfx & WFX_SSR_WATER) { d->mask_role=7; d->pc=true; d->alpha_ref_z=int32_t(std::lround(d->reflectivity*255.f)); }
  }
}
void reset_history() {
  visual::profiles().reset(); g_events.reset();g_accent_frame=0;g_accent_idle=0;g_next_light_instance=1;
  g_shadow_images.clear();
  g_tex_mean.clear(); g_tracked.clear(); g_raw.clear(); g_copies.clear(); g_scroll.clear();
  g_post_done=false; g_have_cam=false; g_seen_persp=false; g_ortho_mark=false;
  g_pic_persp=0; g_scene_frames=0; g_fog_seen=false; g_sun_seen=false; g_dome_seen=false;
  g_sky_base_done=false; g_sky_rgb[0]=g_sky_rgb[1]=g_sky_rgb[2]=-1.f;
  g_sun_level=0.f; g_tone=0; g_tone_mixed=false; g_in_between=false;
  g_mask_casters=true;g_mask_caster_vertices=0;
  g_style_history.store(g_env.cel || g_env.afx || g_env.kilight || g_env.shadows || g_env.wfx,std::memory_order_relaxed);
}
}  // namespace lfx

bool visual_fx_needs_reset() noexcept { return lfx::g_style_history.load(std::memory_order_relaxed); }
void reset_visual_fx() noexcept { lfx::reset_history(); }

// The in-between picture is a replay of the held picture's draws and copies: both it and the real pass that follows
// start with fresh per-picture state (post point, camera, light candidates).
void set_anime_accents(bool lines,bool impact,float cap) noexcept {
  const int value=std::isfinite(cap)?int(std::lround(std::clamp(cap,0.f,0.4f)*100.f)):0;
  if((lfx::g_req_lines.exchange(lines)!=int(lines)) | (lfx::g_req_impact.exchange(impact)!=int(impact)) |
     (lfx::g_req_flash.exchange(value)!=value))lfx::g_req_gen.fetch_add(1,std::memory_order_release);
}
void style_event(bool impact,float x,float y,float strength) noexcept {
  lfx::any();
  if(lfx::env().afx)lfx::g_events.inject(impact,x,y,strength,lfx::env().flash_cap);
}
void set_lighting_fx(int shadows, int kilight) noexcept {
  if ((lfx::g_req_shadows.exchange(shadows) != shadows) | (lfx::g_req_kilight.exchange(kilight) != kilight) |
      (lfx::g_req_cel.exchange(core::stylize_cel_mode()) != core::stylize_cel_mode()) |
      (lfx::g_req_afx.exchange(core::stylize_afx_mode()) != core::stylize_afx_mode()) |
      (lfx::g_req_classic.exchange(core::stylize_suppressed()) != core::stylize_suppressed()))
    lfx::g_req_gen.fetch_add(1, std::memory_order_release);
}
void set_world_fx(bool group, uint32_t features, int clouds) noexcept {
  if (lfx::g_req_group.exchange(group) != group | lfx::g_req_wfx.exchange(features) != features |
      lfx::g_req_clouds.exchange(clouds) != clouds)
    lfx::g_req_gen.fetch_add(1, std::memory_order_release);
}

void lfx_set_in_between(bool on) noexcept {
  lfx::g_in_between = on;
  lfx::g_post_done = false;
  lfx::g_seen_persp = false;
  lfx::g_ortho_mark = false;
  lfx::g_have_cam = false;
  lfx::g_raw.clear();
  lfx::g_pic_persp = 0;
  lfx::g_sky_base_done = false;
  if (on) lfx::g_stats_in_between++;
}

namespace {
// Shared post-pass declarations: the uniform block and the EFB depth.
// (t820) compatibility mode (GL/GLES): no textureLoad on texture_depth_*: the depth binding becomes texture_2d<f32>
// (unfilterable-float view of the depth format) and every load reads .x through ld_depth.
void lfx_compat_depth(std::string& code) {
  lfx_compat_flat(code);
  const std::string decl = "var depth_tex: texture_depth_2d;";
  if (const auto p = code.find(decl); p != std::string::npos)
    code.replace(p, decl.size(), "var depth_tex: texture_2d<f32>;\nfn ld_depth(p: vec2i, l: i32) -> f32 { return textureLoad(depth_tex, p, l).x; }");
  const std::string from = "textureLoad(depth_tex,", to = "ld_depth(";
  const auto keep = code.find("{ return textureLoad(depth_tex, ");  // the helper itself
  for (size_t p = code.find(from); p != std::string::npos; p = code.find(from, p)) {
    if (keep != std::string::npos && p == keep + 9) { p += from.size(); continue; }
    code.replace(p, from.size(), to); p += to.size();
  }
}
constexpr const char* kPostCommonWgsl = R"(
struct Light { cr: vec4f, color: vec4f, rect: vec4f };
struct U { proj: mat4x4f, inv: mat4x4f, vp: vec4f, depth: vec4f, fx: array<vec4f, 6>, style: vec4f, ink: vec4f, reflection: vec4f, ambient: vec4f, grade: vec4f, event: vec4f, eventTime: vec4f, misc: vec4f, lights: array<Light, 16> };
@group(0) @binding(0) var<uniform> u: U;
@group(0) @binding(1) var depth_tex: texture_depth_2d;
fn view_pos(xy: vec2f, d: f32) -> vec3f {
  let ndc = vec2f((xy.x - u.vp.x) / u.vp.z * 2.0 - 1.0, 1.0 - (xy.y - u.vp.y) / u.vp.w * 2.0);
  let h = u.inv * vec4f(ndc, (d - u.depth.x) * u.depth.y, 1.0);
  return h.xyz / h.w;
}
fn is_far(d: f32) -> bool {
  return select(d >= u.depth.z, d <= u.depth.z, (u.depth.w - 2.0 * floor(u.depth.w * 0.5)) > 0.5);
}
)";
// Light-volume pass (lfx post point): one quad per light over its projected bounds (triangle strip, 4 vertices per
// instance); fs_light adds dst * L through the blend (DstColor, One); fs_outline (NIMBUS_LFX_KILIGHT=5..8) draws debug
// views instead.
constexpr const char* kPostWgsl = R"(
struct VO { @builtin(position) pos: vec4f, @location(0) @interpolate(flat) li: u32 };
@vertex fn vs(@builtin(vertex_index) vi: u32, @builtin(instance_index) ii: u32) -> VO {
  let r = u.lights[ii].rect;
  let c = vec2f(f32(vi & 1u), f32(vi >> 1u));
  var o: VO;
  o.pos = vec4f(mix(r.x, r.z, c.x), mix(r.y, r.w, c.y), 0.0, 1.0);
  o.li = ii;
  return o;
}
fn light_at(in: VO) -> vec3f {
  let d = textureLoad(depth_tex, vec2i(in.pos.xy), 0);
  let p = view_pos(in.pos.xy, d);
  let n0 = cross(dpdx(p), dpdy(p));
  let l = u.lights[in.li];
  let to_l = l.cr.xyz - p;
  let dist = length(to_l);
  let a = clamp(1.0 - dist * dist / (l.cr.w * l.cr.w), 0.0, 1.0);
  let n2 = dot(n0, n0);
  var n = select(-normalize(p), n0 * inverseSqrt(max(n2, 1e-30)), n2 > 1e-14 * dot(p, p) * dot(p, p));
  n = select(n, -n, dot(n, p) > 0.0);
  let ndl = max(dot(n, to_l / max(dist, 1e-4)), 0.0) * 0.75 + 0.25;
  let sky = select(1.0, 0.0, is_far(d));
  let e = l.color.w * a * a * ndl * sky;
  return l.color.rgb * (e / (1.0 + e));  // soft limit: one light at most doubles what it lights
}
@fragment fn fs_light(in: VO) -> @location(0) vec4f {
  return vec4f(light_at(in), 0.0);
}
@fragment fn fs_outline(in: VO) -> @location(0) vec4f {
  let lit = light_at(in);
  let dbg = floor(u.depth.w * 0.5);
  if (dbg > 2.5) {  // depth bands: view distance every 2 units, x/y grid every 1 unit
    let p = view_pos(in.pos.xy, textureLoad(depth_tex, vec2i(in.pos.xy), 0));
    return vec4f(fract(-p.z * 0.5), fract(p.x), fract(p.y), 1.0);
  }
  if (dbg > 1.5) { return vec4f(vec3f(0.12) + lit * 0.5, 1.0); }
  let l = u.lights[in.li];
  let tl = vec2f((l.rect.x + 1.0) * 0.5, (1.0 - l.rect.y) * 0.5);
  let br = vec2f((l.rect.z + 1.0) * 0.5, (1.0 - l.rect.w) * 0.5);
  let size = vec2f(textureDimensions(depth_tex));
  let q = in.pos.xy / size;
  let e = min(min(q.x - tl.x, br.x - q.x) * size.x, min(q.y - tl.y, br.y - q.y) * size.y);
  if (dbg > 0.5) { return vec4f(l.rect.x * 0.5 + 0.5, l.rect.y * 0.5 + 0.5, l.rect.z * 0.5 + 0.5, 1.0); }
  if (e > 2.0) { discard; }
  return vec4f(1.0, 0.0, 1.0, 1.0);
}
)";
// World FX composite (one full-screen pass after the lights; WORLD_FX_STATUS.md). The EFB colour was copied to
// color_tex first. Each feature is a pipeline-overridable constant, so a pipeline holds only the enabled terms.
constexpr const char* kCompositeWgsl = R"(
@group(0) @binding(2) var color_tex: texture_2d<f32>;
@group(0) @binding(3) var lut_tex: texture_3d<f32>;
@group(0) @binding(4) var lin: sampler;
@group(0) @binding(5) var style_mask: texture_2d<f32>;
@group(0) @binding(6) var surface_tex: texture_2d<f32>;
@group(0) @binding(7) var ao_tex: texture_2d<f32>;
@group(0) @binding(8) var reflection_tex: texture_2d<f32>;
@group(0) @binding(9) var shafts_tex: texture_2d<f32>;
override F_LUT: bool = false;
override F_HAZE: bool = false;
override F_SHAFTS: bool = false;
override F_HEAT: bool = false;
override F_SSAO: bool = false;
override F_STYLE_LIGHT: bool = false;
override F_STYLE_INK: bool = false;
override F_REFLECTION: bool = false;
override F_LINES: bool = false;
override F_IMPACT: bool = false;
override F_MASK_VIEW: u32 = 0u;
@vertex fn vs_full(@builtin(vertex_index) vi: u32) -> @builtin(position) vec4f {
  let p = vec2f(f32((vi << 1u) & 2u), f32(vi & 2u));
  return vec4f(p * 2.0 - 1.0, 0.0, 1.0);
}
fn c_hash(p: vec2f) -> f32 { return fract(sin(dot(p, vec2f(127.1, 311.7))) * 43758.5453); }
fn c_noise(p: vec2f) -> f32 {
  let i = floor(p); let f = fract(p); let w = f * f * (3.0 - 2.0 * f);
  return mix(mix(c_hash(i), c_hash(i + vec2f(1.0, 0.0)), w.x), mix(c_hash(i + vec2f(0.0, 1.0)), c_hash(i + vec2f(1.0, 1.0)), w.x), w.y);
}
// Four shared depth/mask taps serve normals, character silhouettes and crease ink.
// Luminance protection is global: light overlap is summed, then bounded ONCE.
fn style_finish(base: vec3f, pos: vec2f, center: vec3f, far: bool) -> vec3f {
  let dims=vec2i(textureDimensions(style_mask));
  let ip=clamp(vec2i(pos),vec2i(0),dims-1);
  let mask=textureLoad(style_mask,ip,0).rgb;
  let width=max(u.style.x*u.vp.z/640.0,0.75);
  let offsets=array<vec2f,4>(vec2f(-width,0.0),vec2f(width,0.0),vec2f(0.0,-width),vec2f(0.0,width));
  var points: array<vec3f,4>;
  var edge=0.0;
  for(var i=0u;i<4u;i++) {
    let q=clamp(vec2i(pos+offsets[i]),vec2i(0),dims-1);
    let nd=textureLoad(depth_tex,q,0);
    points[i]=view_pos(vec2f(q)+0.5,nd);
    let other=textureLoad(style_mask,q,0).r;
    let dz=abs(points[i].z-center.z);
    let threshold=max(0.035,abs(center.z)*u.style.w);
    // Outside ink is only drawn on a surface behind the neighbouring fighter.
    let outside=other>mask.r && (is_far(nd)==false) && (far || points[i].z>center.z-threshold);
    let inside=mask.r>other;
    let contour=select(0.0,abs(other-mask.r),inside || outside);
    let crease=min(mask.r,other)*smoothstep(threshold,threshold*2.5,dz);
    edge=max(edge,max(contour,crease*0.48));
  }
  var result=base;
  if(F_STYLE_LIGHT && !far) {
    let dx=select(points[1]-center,center-points[0],abs(points[0].z-center.z)<abs(points[1].z-center.z));
    let dy=select(points[3]-center,center-points[2],abs(points[2].z-center.z)<abs(points[3].z-center.z));
    let raw=cross(dx,dy);
    var n=raw*inverseSqrt(max(dot(raw,raw),1e-16));
    n=select(n,-n,dot(n,center)>0.0);
    var energy=vec3f(0.0);
    for(var i=0u;i<min(u32(u.ink.w),16u);i++) {
      let light=u.lights[i];
      let v=light.cr.xyz-center;
      let d2=dot(v,v);
      let fall=clamp(1.0-d2/max(light.cr.w*light.cr.w,1e-6),0.0,1.0);
      let diffuse=0.12+0.88*max(dot(n,v*inverseSqrt(max(d2,1e-8))),0.0);
      energy+=light.color.rgb*(light.color.w*fall*fall*diffuse);
    }
    let peak=max(energy.r,max(energy.g,energy.b));
    let bounded=energy/(1.0+peak);
    // Preserve energy sprites; matte dust is not a light receiver either.
    let receiver=1.0-clamp(max(mask.g*1.25,mask.b*0.8),0.0,1.0);
    let addition=min(base*bounded*u.style.z,max(vec3f(0.0),vec3f(1.0)-base)*0.35);
    result+=addition*receiver;
  }
  if(F_STYLE_INK) {
    let protection=(1.0-smoothstep(0.82,0.98,mask.g*1.35+mask.b*0.55))*(1.0-0.85*smoothstep(0.02,0.15,textureLoad(style_mask,ip,0).a));
    let ink=smoothstep(0.13,0.65,edge)*u.style.y*protection;
    result=mix(result,min(result,u.ink.rgb),ink);
  }
  return result;
}

fn filtered_ao(pos:vec2f,z:f32)->f32 {
  let size=vec2i(textureDimensions(ao_tex));let p=pos/u.fx[5].w-0.5;let origin=vec2i(floor(p));let f=fract(p);
  var sum=0.0;var weights=0.0;
  for(var y=0;y<2;y++){for(var x=0;x<2;x++){
    let q=clamp(origin+vec2i(x,y),vec2i(0),size-1);let sample=textureLoad(ao_tex,q,0);
    let w=select(1.0-f.x,f.x,x==1)*select(1.0-f.y,f.y,y==1)*exp(-abs(sample.g-z)/max(0.05,z*0.025));
    sum+=sample.r*w;weights+=w;
  }}
  return select(1.0,sum/max(weights,1e-6),weights>1e-5);
}
fn filtered_reflection(pos:vec2f)->vec4f {
  let size=vec2i(textureDimensions(reflection_tex));let p=pos*0.5-0.5;let origin=vec2i(floor(p));let f=fract(p);
  var rgb=vec3f(0.0);var confidence=0.0;
  for(var y=0;y<2;y++){for(var x=0;x<2;x++){
    let q=clamp(origin+vec2i(x,y),vec2i(0),size-1);let v=textureLoad(reflection_tex,q,0);
    let w=select(1.0-f.x,f.x,x==1)*select(1.0-f.y,f.y,y==1);
    rgb+=v.rgb*v.a*w;confidence+=v.a*w;
  }}
  return vec4f(rgb/max(confidence,1e-6),confidence);
}
fn anime_accent(color:vec3f,pos:vec2f,mask:vec3f)->vec3f {
  let center=u.vp.xy+u.event.xy*u.vp.zw;
  let delta=(pos-center)/max(u.vp.w,1.0);let radius=length(delta);
  let angle=atan2(delta.y,delta.x)/6.2831853+0.5;
  var c=color;
  if(F_LINES) {
    let cell=floor(angle*96.0);let pick=step(0.63,c_hash(vec2f(cell,17.0)));
    let line=1.0-smoothstep(0.012,0.065,abs(fract(angle*96.0+0.5)-0.5));
    let length_gate=smoothstep(0.12,0.3,radius)*(1.0-smoothstep(0.6,1.25,radius));
    let stroke=line*pick*length_gate*u.event.z*(1.0-0.85*max(mask.r,mask.g));
    c=mix(c,vec3f(0.04,0.05,0.09),stroke*0.75);
  }
  if(F_IMPACT) {
    let amount=min(u.event.w,u.eventTime.z)*(1.0-smoothstep(0.08,0.65,radius));
    let y=dot(c,vec3f(0.299,0.587,0.114));
    let tone=mix(vec3f(0.025,0.03,0.05),vec3f(1.0),smoothstep(0.30,0.55,y));
    c=mix(c,tone,amount*0.65);
    let ring=1.0-smoothstep(0.005,0.016,abs(radius-(0.055+u.eventTime.x*0.05)));
    c=mix(c,vec3f(0.95,0.98,1.0),ring*amount*0.4);
  }
  return c;
}

@fragment fn fs_comp(@builtin(position) pos: vec4f) -> @location(0) vec4f {
  let size = vec2i(textureDimensions(color_tex));
  let px = vec2i(pos.xy);
  let d = textureLoad(depth_tex, px, 0);
  let far = is_far(d);
  let p = view_pos(pos.xy, d);
  // haze factor (derivative taken in uniform control flow)
  let hf = clamp((length(p) - u.fx[0].x) / (u.fx[0].y - u.fx[0].x), 0.0, 1.0) * u.fx[0].z;
  let hw = clamp(fwidth(hf), 0.01, 0.5);
  var off = vec2f(0.0);
  if (F_HEAT) {  // heat shimmer around ki lights: scrolling noise offset, strongest at the light centres
    var heat = 0.0;
    let nl = u32(u.fx[5].x);
    for (var i = 0u; i < nl; i++) {
      let r = u.lights[i].rect;
      let tl = vec2f((r.x + 1.0) * 0.5, (1.0 - r.y) * 0.5) * vec2f(size);
      let br = vec2f((r.z + 1.0) * 0.5, (1.0 - r.w) * 0.5) * vec2f(size);
      let c = 0.5 * (tl + br);
      let rad = max(0.35 * min(br.x - tl.x, br.y - tl.y), 4.0);
      heat += (1.0 - smoothstep(0.2, 1.0, length(pos.xy - c) / rad)) * min(u.lights[i].color.w, 1.0);
    }
    heat = min(heat * u.fx[5].y, 1.0);
    let t = u.fx[1].w;
    let q = pos.xy * (0.045 / max(u.fx[3].w / 3.0, 1.0));
    off = (vec2f(c_noise(q + vec2f(0.0, t * 2.5)), c_noise(q + vec2f(17.3, -t * 2.5))) - 0.5) * 2.0 * u.fx[3].w * heat;
  }
  if(F_HEAT && dot(off,off)>0.01) {
    let q=clamp(px+vec2i(off),vec2i(0),size-1);let z=view_pos(vec2f(q)+0.5,textureLoad(depth_tex, q, 0)).z;
    off*=1.0-smoothstep(max(0.05,abs(p.z)*0.01),max(0.1,abs(p.z)*0.04),abs(z-p.z));
  }
  var c = textureLoad(color_tex, clamp(px + vec2i(off), vec2i(0), size - 1), 0).rgb;
  let original=textureLoad(color_tex,px,0).rgb;
  let masks=textureLoad(style_mask,clamp(px,vec2i(0),vec2i(textureDimensions(style_mask))-1),0);
  if(F_MASK_VIEW>0u && all(pos.xy>=u.vp.xy) && all(pos.xy<u.vp.xy+u.vp.zw)){
    if(F_MASK_VIEW==2u){return vec4f(vec3f(masks.a),1.0);}
    if(F_MASK_VIEW==3u || F_MASK_VIEW==6u){
      var z=textureLoad(surface_tex,px,0).w;if(F_MASK_VIEW==6u){z=d;}
      let bits=u32(round(clamp(z,0.0,1.0)*16777215.0));
      return vec4f(vec3f(f32(bits&255u),f32((bits>>8u)&255u),f32((bits>>16u)&255u))/255.0,1.0);
    }
    if(F_MASK_VIEW==4u){return vec4f(textureLoad(surface_tex,px,0).xyz*0.5+0.5,1.0);}
    if(F_MASK_VIEW==5u){return vec4f(vec3f(filtered_reflection(pos.xy).a),1.0);}
    return vec4f(masks.rgb,1.0);
  }
  if(F_SSAO && !far) {
    let visibility=filtered_ao(pos.xy,-p.z);
    let shade=u.ambient.y*smoothstep(0.0,0.65,1.0-visibility);
    c*=1.0-shade*(1.0-clamp(masks.g*1.4+masks.b*0.7,0.0,1.0));
  }
  if(F_REFLECTION && masks.a>0.005) {
    let surf=textureLoad(surface_tex,px,0);let n=surf.xyz*inverseSqrt(max(dot(surf.xyz,surf.xyz),1e-8));
    let wp=view_pos(pos.xy,surf.w);let v=-wp*inverseSqrt(max(dot(wp,wp),1e-8));
    let fresnel=0.08+0.92*pow(1.0-clamp(dot(n,v),0.0,1.0),5.0);
    let reflected=filtered_reflection(pos.xy);
    let amount=clamp(masks.a*u.reflection.x*reflected.a*(0.25+0.75*fresnel),0.0,0.85);
    c=mix(c,reflected.rgb,amount);
  }
  if (F_HAZE && !far) {  // painted depth haze: flat bands of the stage fog colour, a lighter top of screen
    let q = (floor(hf) + smoothstep(0.5 - hw, 0.5 + hw, fract(hf))) / u.fx[0].z;
    let col = mix(u.fx[1].rgb, mix(u.fx[1].rgb, vec3f(1.0), 0.3), 1.0 - pos.y / f32(size.y));
    c = mix(c, col, q * u.fx[0].w);
  }
  if (F_SHAFTS && u.fx[2].z > 0.5) {  // painted sun shafts: open sky toward the sun, 2-tone (inline: a separate pass
    let sun = u.fx[2].xy;                // costs ~1 ms on the Intel iGPU whatever its size, 2026-10-31)
    let dir = sun - pos.xy;
    var acc = 0.0;
    for (var i = 1; i <= 12; i++) {
      let sp = clamp(vec2i(pos.xy + dir * (f32(i) / 12.0) * 0.65), vec2i(0), size - 1);
      acc += select(0.0, 1.0, is_far(textureLoad(depth_tex, sp, 0)));
    }
    let rays = acc / 12.0;
    let tone = smoothstep(0.42, 0.48, rays) * 0.6 + smoothstep(0.78, 0.84, rays) * 0.4;
    let fall = exp(-length(dir) / (0.55 * f32(size.x)));
    c += u.fx[3].rgb * tone * fall * u.fx[2].w * select(1.0, 0.35, far) * (1.0-0.75*max(masks.r,masks.g));
  }
  if (F_LUT) {
    let y=dot(c,vec3f(0.299,0.587,0.114));
    var grade=mix(vec3f(y),c,u.grade.y);
    grade=(grade-0.5)*(1.0+u.grade.z)+0.5;
    grade+=u.grade.w*(vec3f(-0.2,0.0,0.45)*(1.0-smoothstep(0.1,0.6,y))+vec3f(0.4,0.12,-0.15)*smoothstep(0.45,0.95,y));
    let mapped=textureSampleLevel(lut_tex,lin,clamp(grade,vec3f(0.0),vec3f(1.0))*(15.0/16.0)+0.5/16.0,0.0).rgb;
    c=mix(c,mapped,u.grade.x);
  }
  if ((F_STYLE_LIGHT || F_STYLE_INK) && all(pos.xy>=u.vp.xy) && all(pos.xy<u.vp.xy+u.vp.zw)) {
    c=style_finish(c,pos.xy,p,far);
  }
  if(F_LINES || F_IMPACT){c=anime_accent(c,pos.xy,masks.rgb);}
  c=select(original,c,all(pos.xy>=u.vp.xy)&&all(pos.xy<u.vp.xy+u.vp.zw));
  return vec4f(clamp(c,vec3f(0.0),vec3f(1.0)),1.0);
}
)";
struct PostPipes {
  wgpu::BindGroupLayout bgl, cbgl;
  wgpu::PipelineLayout clayout;
  wgpu::ShaderModule cmod;
  wgpu::RenderPipeline light, outline;
  absl::flat_hash_map<uint32_t, wgpu::RenderPipeline> comp;  // by composite feature mask
  lfx_style::Pipes style;  // the blend-based style pass (lfx_style.cpp)
  WGPUBuffer bg_buffer = nullptr;
  WGPUTextureView bg_view = nullptr;
  wgpu::BindGroup bg;
  // composite: the EFB colour copy, the LUT, their bind group
  wgpu::Texture scratch, styleMask, surface, aoRaw, aoFinal, reflections, neutral, shafts;
  wgpu::TextureView shaftsView; wgpu::RenderPipeline shaftsPipeline; WGPUTextureView cbg_shafts = nullptr;
  WGPUTexture scratch_src = nullptr; wgpu::TextureView scratch_src_view; wgpu::BindGroup scratch_bg;  // the EFB -> scratch blit
  wgpu::TextureView scratch_view, styleMaskView, surfaceView, aoRawView, aoFinalView, reflectionsView, neutralView;
  wgpu::Texture maskMsaa,surfaceMsaa;
  wgpu::TextureView maskMsaaView,surfaceMsaaView;
  wgpu::BindGroupLayout surfaceResolveLayout;
  wgpu::RenderPipeline surfaceResolve;
  wgpu::BindGroupLayout auxLayout;
  wgpu::RenderPipeline aoPipeline, aoFilterPipeline, reflectionPipeline;
  wgpu::Texture lut;
  wgpu::TextureView lut_view;
  wgpu::Sampler sampler;
  WGPUBuffer cbg_buffer = nullptr;
  WGPUTextureView cbg_depth = nullptr, cbg_scratch = nullptr, cbg_mask = nullptr, cbg_surface = nullptr, cbg_ao = nullptr, cbg_reflections = nullptr;
  wgpu::BindGroup cbg;
};
std::mutex g_post_mutex;  // PostPipes (record thread creates, encode worker uses)
// The default grade: saturation x1.18 around luma, an S-curve, cool shadows and warm highlights; or a 256x16 strip
// PNG (x = r + 16 b, y = g) from NIMBUS_WFX_LUT_FILE.
static std::vector<uint8_t> make_lut() {
  std::vector<uint8_t> t(16 * 16 * 16 * 4);
  bool loaded = false;
  if (const char* f = NIMBUS_DEVENV("NIMBUS_WFX_LUT_FILE")) {
    if (auto img = png::load_png_file(f); img && img->width == 256 && img->height == 16 &&
                                          img->format == wgpu::TextureFormat::RGBA8Unorm && img->data.size() >= 256 * 16 * 4) {
      for (int b = 0; b < 16; ++b)
        for (int g = 0; g < 16; ++g)
          for (int r = 0; r < 16; ++r)
            std::memcpy(&t[((b * 16 + g) * 16 + r) * 4], img->data.data() + (g * 256 + b * 16 + r) * 4, 4);
      loaded = true;
    } else {
      std::fprintf(stderr, "[wfx] NIMBUS_WFX_LUT_FILE %s: not a 256x16 RGBA PNG strip, using the default grade\n", f);
    }
  }
  if (!loaded)
    for (int b = 0; b < 16; ++b)
      for (int g = 0; g < 16; ++g)
        for (int r = 0; r < 16; ++r) {
          float c[3] = {r / 15.f, g / 15.f, b / 15.f};
          uint8_t* o = &t[((b * 16 + g) * 16 + r) * 4];
          for (int i = 0; i < 3; ++i) o[i] = uint8_t(std::lround(c[i] * 255.f));
          o[3] = 255;
        }
  return t;
}
std::optional<PostPipes> g_post;
PostPipes& post_pipes() {
  // All callers hold g_post_mutex. One set of post-processing resources per device.
  if (g_post) return *g_post;
  PostPipes& p = g_post.emplace();
  {
    const std::array entries{
        wgpu::BindGroupLayoutEntry{
            .binding = 0,
            .visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment,
            .buffer = {.type = wgpu::BufferBindingType::Uniform, .hasDynamicOffset = true,
                       .minBindingSize = sizeof(lfx::PostUniform)},
        },
        wgpu::BindGroupLayoutEntry{
            .binding = 1,
            .visibility = wgpu::ShaderStage::Fragment,
            .texture = {.sampleType = webgpu::g_hasCoreFeatures ? wgpu::TextureSampleType::Depth : wgpu::TextureSampleType::UnfilterableFloat,  // (t820)
                        .viewDimension = wgpu::TextureViewDimension::e2D},
        },
    };
    const wgpu::BindGroupLayoutDescriptor bgld{.label = "LFX post", .entryCount = entries.size(),
                                               .entries = entries.data()};
    p.bgl = webgpu::g_device.CreateBindGroupLayout(&bgld);
    const wgpu::PipelineLayoutDescriptor pld{.label = "LFX post", .bindGroupLayoutCount = 1,
                                             .bindGroupLayouts = &p.bgl};
    const auto layout = webgpu::g_device.CreatePipelineLayout(&pld);
    std::string code = std::string(kPostCommonWgsl) + kPostWgsl;
    if (!webgpu::g_hasCoreFeatures) lfx_compat_depth(code);  // (t820) GLES
    wgpu::ShaderSourceWGSL src;
    src.code = code.c_str();
    const wgpu::ShaderModuleDescriptor md{.nextInChain = &src, .label = "LFX post"};
    const auto mod = nimbus::pipes::timed_module(nimbus::pipes::kAurora, "gxcore", [&] { return webgpu::g_device.CreateShaderModule(&md); });
    const wgpu::BlendState add{
        .color = {.operation = wgpu::BlendOperation::Add, .srcFactor = wgpu::BlendFactor::Dst,
                  .dstFactor = wgpu::BlendFactor::One},
        .alpha = {.operation = wgpu::BlendOperation::Add, .srcFactor = wgpu::BlendFactor::Zero,
                  .dstFactor = wgpu::BlendFactor::One},
    };
    for (int k = 0; k < 2; ++k) {
      const wgpu::ColorTargetState target{
          .format = webgpu::g_graphicsConfig.surfaceConfiguration.format,
          .blend = k == 0 ? &add : nullptr,
          .writeMask = wgpu::ColorWriteMask::Red | wgpu::ColorWriteMask::Green | wgpu::ColorWriteMask::Blue,
      };
      const wgpu::FragmentState frag{.module = mod, .entryPoint = k == 0 ? "fs_light" : "fs_outline",
                                     .targetCount = 1, .targets = &target};
      const wgpu::RenderPipelineDescriptor pd{
          .label = k == 0 ? "LFX ki lights" : "LFX ki light outlines",
          .layout = layout,
          .vertex = {.module = mod, .entryPoint = "vs"},
          .primitive = {.topology = wgpu::PrimitiveTopology::TriangleStrip},
          .multisample={.count=webgpu::g_graphicsConfig.msaaSamples},
          .fragment = &frag,
      };
      (k == 0 ? p.light : p.outline) = nimbus::pipes::timed(nimbus::pipes::kPost, "lfx", nullptr, 0, [&] { return webgpu::g_device.CreateRenderPipeline(&pd); });
    }
    lfx_style::init(p.style, entries[0], entries[1], kPostCommonWgsl, webgpu::g_graphicsConfig.surfaceConfiguration.format,
                    webgpu::g_graphicsConfig.msaaSamples, webgpu::g_hasCoreFeatures ? nullptr : &lfx_compat_depth);
    // composite: + the EFB colour copy, the LUT and a linear sampler
    const std::array centries{
        entries[0],
        entries[1],
        wgpu::BindGroupLayoutEntry{
            .binding = 2,
            .visibility = wgpu::ShaderStage::Fragment,
            .texture = {.sampleType = wgpu::TextureSampleType::Float, .viewDimension = wgpu::TextureViewDimension::e2D},
        },
        wgpu::BindGroupLayoutEntry{
            .binding = 3,
            .visibility = wgpu::ShaderStage::Fragment,
            .texture = {.sampleType = wgpu::TextureSampleType::Float, .viewDimension = wgpu::TextureViewDimension::e3D},
        },
        wgpu::BindGroupLayoutEntry{
            .binding = 4,
            .visibility = wgpu::ShaderStage::Fragment,
            .sampler = {.type = wgpu::SamplerBindingType::Filtering},
        },
        wgpu::BindGroupLayoutEntry{.binding=5, .visibility=wgpu::ShaderStage::Fragment,
          .texture={.sampleType=wgpu::TextureSampleType::Float,.viewDimension=wgpu::TextureViewDimension::e2D}},
        wgpu::BindGroupLayoutEntry{.binding=6,.visibility=wgpu::ShaderStage::Fragment,
          .texture={.sampleType=wgpu::TextureSampleType::Float,.viewDimension=wgpu::TextureViewDimension::e2D}},
        wgpu::BindGroupLayoutEntry{.binding=7,.visibility=wgpu::ShaderStage::Fragment,
          .texture={.sampleType=wgpu::TextureSampleType::Float,.viewDimension=wgpu::TextureViewDimension::e2D}},
        wgpu::BindGroupLayoutEntry{.binding=8,.visibility=wgpu::ShaderStage::Fragment,
          .texture={.sampleType=wgpu::TextureSampleType::Float,.viewDimension=wgpu::TextureViewDimension::e2D}},
        wgpu::BindGroupLayoutEntry{.binding=9,.visibility=wgpu::ShaderStage::Fragment,
          .texture={.sampleType=wgpu::TextureSampleType::Float,.viewDimension=wgpu::TextureViewDimension::e2D}},
    };
    const wgpu::BindGroupLayoutDescriptor cbgld{.label = "WFX composite", .entryCount = centries.size(),
                                                .entries = centries.data()};
    p.cbgl = webgpu::g_device.CreateBindGroupLayout(&cbgld);
    const wgpu::PipelineLayoutDescriptor cpld{.label = "WFX composite", .bindGroupLayoutCount = 1,
                                              .bindGroupLayouts = &p.cbgl};
    p.clayout = webgpu::g_device.CreatePipelineLayout(&cpld);
    std::string ccode = std::string(kPostCommonWgsl) + kCompositeWgsl;
    if (!webgpu::g_hasCoreFeatures) lfx_compat_depth(ccode);  // (t820) GLES
    wgpu::ShaderSourceWGSL csrc;
    csrc.code = ccode.c_str();
    const wgpu::ShaderModuleDescriptor cmd{.nextInChain = &csrc, .label = "WFX composite"};
    p.cmod = nimbus::pipes::timed_module(nimbus::pipes::kAurora, "gxcore", [&] { return webgpu::g_device.CreateShaderModule(&cmd); });
    const wgpu::SamplerDescriptor sd{.label = "WFX LUT",
                                     .addressModeU = wgpu::AddressMode::ClampToEdge,
                                     .addressModeV = wgpu::AddressMode::ClampToEdge,
                                     .addressModeW = wgpu::AddressMode::ClampToEdge,
                                     .magFilter = wgpu::FilterMode::Linear,
                                     .minFilter = wgpu::FilterMode::Linear};
    p.sampler = webgpu::g_device.CreateSampler(&sd);
    const wgpu::TextureDescriptor ltd{.label = "WFX LUT",
                                      .usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst,
                                      .dimension = wgpu::TextureDimension::e3D,
                                      .size = {16, 16, 16},
                                      .format = wgpu::TextureFormat::RGBA8Unorm};
    p.lut = webgpu::g_device.CreateTexture(&ltd);
    p.lut_view = p.lut.CreateView();
    const auto lut = make_lut();
    const wgpu::TexelCopyTextureInfo dst{.texture = p.lut};
    const wgpu::TexelCopyBufferLayout bl{.offset = 0, .bytesPerRow = 16 * 4, .rowsPerImage = 16};
    const wgpu::Extent3D ext{16, 16, 16};
    webgpu::g_queue.WriteTexture(&dst, lut.data(), lut.size(), &bl, &ext);
  }
  return p;
}
static void aux_pipelines(PostPipes& p) {
  if(p.aoPipeline)return;
  std::array<wgpu::BindGroupLayoutEntry,6> bindings{};
  bindings[0]={.binding=0,.visibility=wgpu::ShaderStage::Fragment,
    .buffer={.type=wgpu::BufferBindingType::Uniform,.hasDynamicOffset=true,.minBindingSize=sizeof(lfx::PostUniform)}};
  bindings[1]={.binding=1,.visibility=wgpu::ShaderStage::Fragment,
    .texture={.sampleType=webgpu::g_hasCoreFeatures?wgpu::TextureSampleType::Depth:wgpu::TextureSampleType::UnfilterableFloat,
              .viewDimension=wgpu::TextureViewDimension::e2D}};
  for(uint32_t i=2;i<bindings.size();i++)bindings[i]={.binding=i,.visibility=wgpu::ShaderStage::Fragment,
    .texture={.sampleType=wgpu::TextureSampleType::Float,.viewDimension=wgpu::TextureViewDimension::e2D}};
  const wgpu::BindGroupLayoutDescriptor b{.label="World auxiliary inputs",.entryCount=bindings.size(),.entries=bindings.data()};
  p.auxLayout=webgpu::g_device.CreateBindGroupLayout(&b);
  const wgpu::PipelineLayoutDescriptor ld{.label="World auxiliary layout",.bindGroupLayoutCount=1,.bindGroupLayouts=&p.auxLayout};
  auto layout=webgpu::g_device.CreatePipelineLayout(&ld);
  std::string code=std::string(kPostCommonWgsl)+visual::kAux;
  if(!webgpu::g_hasCoreFeatures)lfx_compat_depth(code);
  wgpu::ShaderSourceWGSL source;source.code=code.c_str();
  const wgpu::ShaderModuleDescriptor md{.nextInChain=&source,.label="Filtered AO and reflections"};
  auto module=nimbus::pipes::timed_module(nimbus::pipes::kAurora, "gxcore", [&] { return webgpu::g_device.CreateShaderModule(&md); });
  const wgpu::ColorTargetState target{.format=wgpu::TextureFormat::RGBA16Float,.writeMask=wgpu::ColorWriteMask::All};
  const char* entries[]={"fs_ao","fs_ao_filter","fs_reflection","fs_shafts"};
  wgpu::RenderPipeline* outputs[]={&p.aoPipeline,&p.aoFilterPipeline,&p.reflectionPipeline,&p.shaftsPipeline};
  for(unsigned i=0;i<4;i++) {
    const wgpu::FragmentState fs{.module=module,.entryPoint=entries[i],.targetCount=1,.targets=&target};
    const wgpu::RenderPipelineDescriptor d{.label=entries[i],.layout=layout,
      .vertex={.module=module,.entryPoint="vs_aux"},.primitive={.topology=wgpu::PrimitiveTopology::TriangleList},.fragment=&fs};
    *outputs[i]=nimbus::pipes::timed(nimbus::pipes::kPost, "aux", nullptr, 0, [&] { return webgpu::g_device.CreateRenderPipeline(&d); });
  }
}
static void aux_texture(wgpu::Texture& texture,wgpu::TextureView& view,uint32_t w,uint32_t h,const char* label) {
  if(texture && texture.GetWidth()==w && texture.GetHeight()==h)return;
  const wgpu::TextureDescriptor d{.label=label,.usage=wgpu::TextureUsage::RenderAttachment|wgpu::TextureUsage::TextureBinding,
    .dimension=wgpu::TextureDimension::e2D,.size={w,h,1},.format=wgpu::TextureFormat::RGBA16Float};
  texture=webgpu::g_device.CreateTexture(&d);view=texture.CreateView();
}
static void multisample_texture(wgpu::Texture& texture,wgpu::TextureView& view,uint32_t w,uint32_t h,
                                uint32_t samples,wgpu::TextureFormat format,const char* label){
  if(texture && texture.GetWidth()==w && texture.GetHeight()==h && texture.GetSampleCount()==samples)return;
  const wgpu::TextureDescriptor d{.label=label,.usage=wgpu::TextureUsage::RenderAttachment|wgpu::TextureUsage::TextureBinding,
    .dimension=wgpu::TextureDimension::e2D,.size={w,h,1},.format=format,.sampleCount=samples};
  texture=webgpu::g_device.CreateTexture(&d);view=texture.CreateView();
}
static void resolve_surface_samples(const wgpu::CommandEncoder& cmd,PostPipes& p){
  if(!p.surfaceResolve){
    const std::array entries{
      wgpu::BindGroupLayoutEntry{.binding=0,.visibility=wgpu::ShaderStage::Fragment,
        .texture={.sampleType=wgpu::TextureSampleType::UnfilterableFloat,.viewDimension=wgpu::TextureViewDimension::e2D,.multisampled=true}},
      wgpu::BindGroupLayoutEntry{.binding=1,.visibility=wgpu::ShaderStage::Fragment,
        .texture={.sampleType=wgpu::TextureSampleType::UnfilterableFloat,.viewDimension=wgpu::TextureViewDimension::e2D,.multisampled=true}}};
    const wgpu::BindGroupLayoutDescriptor b{.entryCount=entries.size(),.entries=entries.data()};p.surfaceResolveLayout=webgpu::g_device.CreateBindGroupLayout(&b);
    const wgpu::PipelineLayoutDescriptor l{.bindGroupLayoutCount=1,.bindGroupLayouts=&p.surfaceResolveLayout};auto layout=webgpu::g_device.CreatePipelineLayout(&l);
    std::string code=R"(
@group(0) @binding(0) var surface:texture_multisampled_2d<f32>;
@group(0) @binding(1) var coverage:texture_multisampled_2d<f32>;
@vertex fn vs(@builtin(vertex_index) i:u32)->@builtin(position) vec4f{
 let p=vec2f(f32((i<<1u)&2u),f32(i&2u));return vec4f(p*2.0-1.0,0.0,1.0);
}
@fragment fn fs(@builtin(position) p:vec4f)->@location(0) vec4f{
 var found=false;var selected=vec4f(0.0);
 for(var i=0u;i<textureNumSamples(surface);i++){
  let s=textureLoad(surface,vec2i(p.xy),i32(i));let a=textureLoad(coverage,vec2i(p.xy),i32(i)).a;
  if(a>0.0 && (!found || CLOSER)){selected=s;found=true;}
 }
 return selected;
})";
    code.replace(code.find("CLOSER"),6,gx::UseReversedZ?"s.w>selected.w":"s.w<selected.w");
    wgpu::ShaderSourceWGSL source;source.code=code.c_str();
    const wgpu::ShaderModuleDescriptor m{.nextInChain=&source,.label="Resolve visible reflective sample"};auto module=nimbus::pipes::timed_module(nimbus::pipes::kAurora, "gxcore", [&] { return webgpu::g_device.CreateShaderModule(&m); });
    const wgpu::ColorTargetState t{.format=wgpu::TextureFormat::RGBA16Float,.writeMask=wgpu::ColorWriteMask::All};
    const wgpu::FragmentState f{.module=module,.entryPoint="fs",.targetCount=1,.targets=&t};
    const wgpu::RenderPipelineDescriptor d{.label="Resolve visible reflective sample",.layout=layout,
      .vertex={.module=module,.entryPoint="vs"},.primitive={.topology=wgpu::PrimitiveTopology::TriangleList},.fragment=&f};
    p.surfaceResolve=nimbus::pipes::timed(nimbus::pipes::kPost, "surface-resolve", nullptr, 0, [&] { return webgpu::g_device.CreateRenderPipeline(&d); });
  }
  const std::array entries{wgpu::BindGroupEntry{.binding=0,.textureView=p.surfaceMsaaView},wgpu::BindGroupEntry{.binding=1,.textureView=p.maskMsaaView}};
  const wgpu::BindGroupDescriptor b{.layout=p.surfaceResolveLayout,.entryCount=entries.size(),.entries=entries.data()};auto bind=webgpu::g_device.CreateBindGroup(&b);
  const wgpu::RenderPassColorAttachment a{.view=p.surfaceView,.loadOp=wgpu::LoadOp::Clear,.storeOp=wgpu::StoreOp::Store};
  const wgpu::RenderPassDescriptor d{.label="Resolve visible reflective sample",.colorAttachmentCount=1,.colorAttachments=&a,
    .timestampWrites=webgpu::gpu_prof::pass_writes("Resolve visible reflective sample")};
  auto pass=cmd.BeginRenderPass(&d);pass.SetPipeline(p.surfaceResolve);pass.SetBindGroup(0,bind);pass.Draw(3);pass.End();
}
static void encode_aux(const wgpu::CommandEncoder& cmd,PostPipes& p,const wgpu::TextureView& depth,
                       const wgpu::TextureView& output,const wgpu::TextureView& aoInput,
                       const wgpu::RenderPipeline& pipeline,uint32_t offset,const char* label) {
  const std::array entries{
    wgpu::BindGroupEntry{.binding=0,.buffer=g_uniformBuffer,.size=sizeof(lfx::PostUniform)},
    wgpu::BindGroupEntry{.binding=1,.textureView=depth},
    wgpu::BindGroupEntry{.binding=2,.textureView=p.scratch_view},
    wgpu::BindGroupEntry{.binding=3,.textureView=p.styleMaskView},
    wgpu::BindGroupEntry{.binding=4,.textureView=p.surfaceView},
    wgpu::BindGroupEntry{.binding=5,.textureView=aoInput},
  };
  const wgpu::BindGroupDescriptor bd{.label=label,.layout=p.auxLayout,.entryCount=entries.size(),.entries=entries.data()};
  auto group=webgpu::g_device.CreateBindGroup(&bd);
  const wgpu::RenderPassColorAttachment a{.view=output,.loadOp=wgpu::LoadOp::Clear,.storeOp=wgpu::StoreOp::Store,.clearValue={0,0,0,0}};
  const wgpu::RenderPassDescriptor d{.label=label,.colorAttachmentCount=1,.colorAttachments=&a,
    .timestampWrites=webgpu::gpu_prof::pass_writes(label)};
  auto pass=cmd.BeginRenderPass(&d);pass.SetPipeline(pipeline);pass.SetBindGroup(0,group,1,&offset);pass.Draw(3);pass.End();
}
static const wgpu::RenderPipeline& composite_pipeline(PostPipes& p, uint32_t comp) {
  auto it = p.comp.find(comp);
  if (it != p.comp.end()) return it->second;
  const std::array consts{
      wgpu::ConstantEntry{.key = "F_LUT", .value = (comp & WFX_LUT) ? 1.0 : 0.0},
      wgpu::ConstantEntry{.key = "F_HAZE", .value = (comp & WFX_HAZE) ? 1.0 : 0.0},
      wgpu::ConstantEntry{.key = "F_SHAFTS", .value = (comp & WFX_SUNSHAFTS) ? 1.0 : 0.0},
      wgpu::ConstantEntry{.key = "F_HEAT", .value = (comp & WFX_HEATHAZE) ? 1.0 : 0.0},
      wgpu::ConstantEntry{.key = "F_SSAO", .value = (comp & WFX_SSAO) ? 1.0 : 0.0},
      wgpu::ConstantEntry{.key = "F_STYLE_LIGHT", .value = (comp & STYLE_LIGHT) ? 1.0 : 0.0},
      wgpu::ConstantEntry{.key = "F_STYLE_INK", .value = (comp & STYLE_INK) ? 1.0 : 0.0},
      wgpu::ConstantEntry{.key="F_REFLECTION",.value=(comp & WFX_SSR_WATER)?1.0:0.0},
      wgpu::ConstantEntry{.key="F_LINES",.value=(comp & STYLE_LINES)?1.0:0.0},
      wgpu::ConstantEntry{.key="F_IMPACT",.value=(comp & STYLE_IMPACT)?1.0:0.0},
      wgpu::ConstantEntry{.key="F_MASK_VIEW",.value=double(std::clamp(std::atoi(NIMBUS_DEVENV("NIMBUS_STYLE_MASK_DEBUG")?NIMBUS_DEVENV("NIMBUS_STYLE_MASK_DEBUG"):"0"),0,6))},
  };
  const wgpu::ColorTargetState target{
      .format = webgpu::g_graphicsConfig.surfaceConfiguration.format,
      .writeMask = wgpu::ColorWriteMask::Red | wgpu::ColorWriteMask::Green | wgpu::ColorWriteMask::Blue,
  };
  const wgpu::FragmentState frag{.module = p.cmod, .entryPoint = "fs_comp", .constantCount = consts.size(),
                                 .constants = consts.data(), .targetCount = 1, .targets = &target};
  const wgpu::RenderPipelineDescriptor pd{
      .label = "WFX composite",
      .layout = p.clayout,
      .vertex = {.module = p.cmod, .entryPoint = "vs_full"},
      .primitive = {.topology = wgpu::PrimitiveTopology::TriangleList},
      .multisample={.count=webgpu::g_graphicsConfig.msaaSamples},
      .fragment = &frag,
  };
  return p.comp.emplace(comp, nimbus::pipes::timed(nimbus::pipes::kPost, "wfx-comp", &comp, sizeof comp, [&] { return webgpu::g_device.CreateRenderPipeline(&pd); })).first->second;
}
}  // namespace

// The present's colour grade follows the world-FX LUT setting (the composite's F_LUT term, now at window resolution).
void lfx::present_grade() {
  static bool was = false;
  const bool on = (lfx::env().wfx & WFX_LUT) != 0u;
  if (!on) { if (was) { was = false; webgpu::set_present_grade(wgpu::TextureView{}, wgpu::Sampler{}, nullptr); } return; }
  std::lock_guard lock(g_post_mutex);
  auto& pp = post_pipes();
  float grade[4]; std::memcpy(grade, visual::profiles().values().grade.data(), sizeof grade);
  static const bool legacy_grade = NIMBUS_DEVENV("NIMBUS_WFX_LUT_PARAMS") != nullptr;
  if (legacy_grade) std::memcpy(grade, lfx::wfx_params().lut, sizeof grade);
  webgpu::set_present_grade(pp.lut_view, pp.sampler, grade);
  was = true;
}
void lfx::prepare_post_pipes(uint32_t comp) {
  std::lock_guard lock(g_post_mutex);
  auto& p = post_pipes();
  const uint32_t world = comp & ~(STYLE_INK | STYLE_LIGHT | STYLE_LINES);  // the composite's share (lfx_encode_post)
  if (world != 0u) (void)composite_pipeline(p, world);
  // The impact flash is the one style term still on the composite: its pipeline variant is made the first time any
  // style term is requested, not in the picture of the first hit (a pipeline built mid-fight was a one-second dip).
  if (comp & (STYLE_INK | STYLE_LIGHT | STYLE_LINES | STYLE_IMPACT)) {
    static uint32_t warmed = 0xFFFFFFFFu;
    if (warmed != (world & ~STYLE_IMPACT)) { warmed = world & ~STYLE_IMPACT; (void)composite_pipeline(p, warmed | STYLE_IMPACT); }
  }
  if((world & WFX_SSR_WATER) && (world & ~WFX_SSR_WATER)) (void)composite_pipeline(p,world & ~WFX_SSR_WATER);  // a dry scene drops SSR at encode
  if(comp & (WFX_SSAO|WFX_SSR_WATER))aux_pipelines(p);
}

// 2.0 GS B2: every composite variant the current settings can reach, built before play (called at the gate, GameCube games).
// Per picture only the impact flash and a dry scene (no SSR) change the mask; a variant the render worker meets before the
// record thread built it is skipped (note_missing_variant: a picture without the pass), so all of them are built here.
// A settings change later builds its variants on the next picture (counted by the pipeline counter).
void lfx::prewarm_post_pipes() {
  (void)any();   // apply the settings requested so far (set_world_fx etc. only queue them; draws pick them up the same way)
  const uint32_t comp = composite_mask();
  if (comp == 0u && env().kilight == 0) return;
  std::lock_guard lock(g_post_mutex);
  auto& p = post_pipes();
  const uint32_t world = comp & ~(STYLE_INK | STYLE_LIGHT | STYLE_LINES);
  const uint32_t base = world & ~STYLE_IMPACT;
  for (const uint32_t imp : {0u, world & STYLE_IMPACT})
    for (const uint32_t ssr : {0u, base & WFX_SSR_WATER}) {
      const uint32_t v = (base & ~ssr) | imp;
      if (v != 0u) (void)composite_pipeline(p, v);
    }
  if (comp & (WFX_SSAO | WFX_SSR_WATER)) aux_pipelines(p);
}

void lfx_encode_post(const wgpu::CommandEncoder& cmd, const wgpu::Texture& color_texture,
                     const wgpu::TextureView& color, const wgpu::TextureView& depth, wgpu::Extent3D size,
                     const PostPassData& post, std::span<const StyleMaskDraw> masks, const SubDrawArena& subDraws,
                     const wgpu::TextureView& resolve,const wgpu::TextureView& sceneDepth) {
  uint32_t comp = post.mode >> 8;
  // Dry scenes have no reflection work. Avoid allocating/tracing a full-size
  // reflector layer merely because the shared High preset enables SSR.
  if((comp & WFX_SSR_WATER) && std::none_of(masks.begin(),masks.end(),[](const StyleMaskDraw& draw){return draw.draw.styleRole==7u;}))
    comp &= ~WFX_SSR_WATER;
  if ((post.count == 0u && comp == 0u) || !color || !depth) return;
  std::lock_guard lock(g_post_mutex);
  auto& pp = post_pipes();
  if (!pp.light || !pp.outline) return;
  const uint32_t offset = post.uniforms.offset;
  {
    if (pp.bg_buffer != g_uniformBuffer.Get() || pp.bg_view != depth.Get()) {
      const std::array entries{
          wgpu::BindGroupEntry{.binding = 0, .buffer = g_uniformBuffer, .size = sizeof(lfx::PostUniform)},
          wgpu::BindGroupEntry{.binding = 1, .textureView = depth},
      };
      const wgpu::BindGroupDescriptor bgd{.label = "LFX post", .layout = pp.bgl, .entryCount = entries.size(),
                                          .entries = entries.data()};
      pp.bg = webgpu::g_device.CreateBindGroup(&bgd);
      pp.bg_buffer = g_uniformBuffer.Get();
      pp.bg_view = depth.Get();
    }
  }
  if (post.count != 0u && (post.mode & 0xffu) != 0u) {
    const wgpu::RenderPassColorAttachment att{
        .view = color, .resolveTarget=resolve, .loadOp = wgpu::LoadOp::Load, .storeOp = wgpu::StoreOp::Store};
    const wgpu::RenderPassDescriptor rpd{.label = "LFX ki lights", .colorAttachmentCount = 1, .colorAttachments = &att,
                                         .timestampWrites = webgpu::gpu_prof::pass_writes("LFX ki lights")};
    auto pass = cmd.BeginRenderPass(&rpd);
    pass.SetViewport(0.f, 0.f, float(size.width), float(size.height), 0.f, 1.f);
    pass.SetPipeline((post.mode & 0xffu) == 8u ? pp.outline : pp.light);
    pass.SetBindGroup(0, pp.bg, 1, &offset);
    pass.Draw(4, post.count, 0, 0);
    pass.End();
  }
  if (comp == 0u || !color_texture) return;
  const bool style=(comp & (STYLE_LIGHT|STYLE_INK|WFX_SSR_WATER|WFX_HEATHAZE|WFX_SSAO|WFX_SUNSHAFTS|STYLE_LINES|STYLE_IMPACT)) != 0;
  const bool reflection=(comp & WFX_SSR_WATER)!=0, ao=(comp & WFX_SSAO)!=0;
  const uint32_t samples=webgpu::g_graphicsConfig.msaaSamples;
  const uint32_t hw=(size.width+1)/2,hh=(size.height+1)/2;
  const uint32_t qw=(size.width+lfx::kAuxScale-1)/lfx::kAuxScale,qh=(size.height+lfx::kAuxScale-1)/lfx::kAuxScale;
  aux_texture(pp.surface,pp.surfaceView,reflection?size.width:1u,reflection?size.height:1u,"Reflection surface");
  aux_texture(pp.neutral,pp.neutralView,1,1,"World neutral input");
  aux_texture(pp.aoRaw,pp.aoRawView,ao?qw:1u,ao?qh:1u,"AO raw");
  aux_texture(pp.aoFinal,pp.aoFinalView,ao?qw:1u,ao?qh:1u,"AO filtered");
  aux_texture(pp.reflections,pp.reflectionsView,reflection?hw:1u,reflection?hh:1u,"SSR half resolution");
  aux_texture(pp.shafts,pp.shaftsView,1u,1u,"Sun shafts (inline in the composite)");
  const uint32_t mw=style?size.width:1u, mh=style?size.height:1u;
  if (!pp.styleMask || pp.styleMask.GetWidth()!=mw || pp.styleMask.GetHeight()!=mh) {
    const wgpu::TextureDescriptor td{.label="Anime classification mask",
      .usage=wgpu::TextureUsage::TextureBinding|wgpu::TextureUsage::RenderAttachment,
      .dimension=wgpu::TextureDimension::e2D,.size={mw,mh,1},.format=wgpu::TextureFormat::RGBA8Unorm};
    pp.styleMask=webgpu::g_device.CreateTexture(&td); pp.styleMaskView=pp.styleMask.CreateView();
  }
  if(samples>1){
    multisample_texture(pp.maskMsaa,pp.maskMsaaView,mw,mh,samples,wgpu::TextureFormat::RGBA8Unorm,"Multisample effect coverage");
    if(reflection)multisample_texture(pp.surfaceMsaa,pp.surfaceMsaaView,size.width,size.height,samples,wgpu::TextureFormat::RGBA16Float,"Multisample reflection surface");
  }
  {
    const std::array attachments{
      wgpu::RenderPassColorAttachment{.view=samples>1?pp.maskMsaaView:pp.styleMaskView,
        .resolveTarget=samples>1?pp.styleMaskView:wgpu::TextureView{},.loadOp=wgpu::LoadOp::Clear,.storeOp=wgpu::StoreOp::Store,.clearValue={0,0,0,0}},
      wgpu::RenderPassColorAttachment{.view=pp.surfaceView,.loadOp=wgpu::LoadOp::Clear,.storeOp=wgpu::StoreOp::Store,.clearValue={0,0,0,0}}};
    const wgpu::RenderPassDepthStencilAttachment z{.view=samples>1?sceneDepth:depth,.depthReadOnly=true,.stencilReadOnly=true};
    const wgpu::RenderPassDescriptor desc{.label="Anime mask replay",.colorAttachmentCount=1u,.colorAttachments=attachments.data(),
      .depthStencilAttachment=style?&z:nullptr,.timestampWrites=webgpu::gpu_prof::pass_writes("Anime mask replay")};
    auto pass=cmd.BeginRenderPass(&desc);
    if (style) {
      begin_pass(pass); pass.SetBindGroup(0,g_staticBindGroup);
      for (const auto& item:masks) {
        if(item.draw.styleRole==7u)continue;
        const auto& v=item.viewport;
        const float lo=gx::UseReversedZ?1.f-v.zfar:v.znear, hi=gx::UseReversedZ?1.f-v.znear:v.zfar;
        pass.SetViewport(v.left,v.top,v.width,v.height,lo,hi);
        const auto& sc=item.scissor;
        const uint32_t x=std::clamp(uint32_t(sc.x),0u,size.width), y=std::clamp(uint32_t(sc.y),0u,size.height);
        pass.SetScissorRect(x,y,std::clamp(uint32_t(sc.width),0u,size.width-x),std::clamp(uint32_t(sc.height),0u,size.height-y));
        render_impl(item.draw,pass,subDraws,&item);
      }
    }
    pass.End();
  }
  if(reflection) {
    aux_pipelines(pp);
    const std::array colors{
      wgpu::RenderPassColorAttachment{.view=samples>1?pp.maskMsaaView:pp.styleMaskView,
        .resolveTarget=samples>1?pp.styleMaskView:wgpu::TextureView{},.loadOp=wgpu::LoadOp::Load,.storeOp=wgpu::StoreOp::Store},
      wgpu::RenderPassColorAttachment{.view=samples>1?pp.surfaceMsaaView:pp.surfaceView,.loadOp=wgpu::LoadOp::Clear,.storeOp=wgpu::StoreOp::Store,.clearValue={0,0,0,0}}};
    // The game depth supplies exact per-sample occlusion; replay never alters it.
    const wgpu::RenderPassDepthStencilAttachment selectedDepth{.view=samples>1?sceneDepth:depth,.depthReadOnly=true,.stencilReadOnly=true};
    const wgpu::RenderPassDescriptor rd{.label="Visible reflective surfaces",.colorAttachmentCount=2,.colorAttachments=colors.data(),
      .depthStencilAttachment=&selectedDepth,.timestampWrites=webgpu::gpu_prof::pass_writes("Visible reflective surfaces")};
    auto pass=cmd.BeginRenderPass(&rd);begin_pass(pass);pass.SetBindGroup(0,g_staticBindGroup);
    for(const auto& item:masks) {
      if(item.draw.styleRole!=7u)continue;
      const auto& v=item.viewport;
      pass.SetViewport(v.left,v.top,v.width,v.height,gx::UseReversedZ?1.f-v.zfar:v.znear,gx::UseReversedZ?1.f-v.znear:v.zfar);
      const auto& sc=item.scissor;const uint32_t x=std::clamp(uint32_t(sc.x),0u,size.width),y=std::clamp(uint32_t(sc.y),0u,size.height);
      pass.SetScissorRect(x,y,std::clamp(uint32_t(sc.width),0u,size.width-x),std::clamp(uint32_t(sc.height),0u,size.height-y));
      render_impl(item.draw,pass,subDraws,&item);
    }
    pass.End();
    if(samples>1)resolve_surface_samples(cmd,pp);
  }
  // The style terms (ink, ki lights, lines) blend: the style pass draws them, inside the fighters' bounds and the lights'
  // rectangles, with no copy of the EFB. Only the world terms (and the impact flash, which needs the pixel's colour)
  // go through the copy and the full-screen composite, after which the style pass runs over the graded picture as before.
  const uint32_t styleBits = comp & (STYLE_INK | STYLE_LIGHT | STYLE_LINES);
  const auto style_pass = [&] {
    if (styleBits != 0u && pp.style.ready)
      lfx_style::encode(pp.style, cmd, g_uniformBuffer, sizeof(lfx::PostUniform), offset, color, resolve, depth, pp.styleMaskView, size,
                        mw, mh, (styleBits & STYLE_INK) != 0u, (styleBits & STYLE_LIGHT) ? post.count : 0u, (styleBits & STYLE_LINES) != 0u, lfx::kLightScale);
  };
  if (pp.style.ready) comp &= ~(STYLE_INK | STYLE_LIGHT | STYLE_LINES);
  if (comp == 0u) return style_pass();
  auto pit = pp.comp.find(comp);
  if (pit == pp.comp.end()) return lfx_style::note_missing_variant(comp, post.mode, pp.style.ready, [&] { std::vector<uint32_t> k; for (const auto& kv : pp.comp) k.push_back(kv.first); return k; }());
  // the EFB colour (after the lights) -> scratch; the composite reads it and writes the EFB
  if (!pp.scratch || pp.scratch.GetWidth() != size.width || pp.scratch.GetHeight() != size.height ||
      pp.scratch.GetFormat() != color_texture.GetFormat()) {
    const wgpu::TextureDescriptor td{.label = "WFX EFB copy",
                                     .usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst | wgpu::TextureUsage::RenderAttachment,
                                     .dimension = wgpu::TextureDimension::e2D,
                                     .size = {size.width, size.height, 1},
                                     .format = color_texture.GetFormat()};
    pp.scratch = webgpu::g_device.CreateTexture(&td);
    pp.scratch_view = pp.scratch.CreateView();
  }
  {  // the EFB colour -> scratch as a full-screen blit (CopyTextureToTexture took 3 ms per picture at 5x on Intel, 2026-10-31)
    if (pp.scratch_src != color_texture.Get()) {
      pp.scratch_src = color_texture.Get();
      pp.scratch_src_view = color_texture.CreateView();
      pp.scratch_bg = webgpu::create_copy_bind_group(webgpu::TextureWithSampler{
          color_texture, pp.scratch_src_view, {size.width, size.height}, color_texture.GetFormat(), webgpu::present_source().sampler});
    }
    const wgpu::RenderPassColorAttachment att{.view = pp.scratch_view, .loadOp = wgpu::LoadOp::Clear, .storeOp = wgpu::StoreOp::Store};
    const wgpu::RenderPassDescriptor rpd{.label = "WFX EFB copy", .colorAttachmentCount = 1, .colorAttachments = &att,
                                         .timestampWrites = webgpu::gpu_prof::pass_writes("WFX EFB copy")};
    auto pass = cmd.BeginRenderPass(&rpd);
    pass.SetViewport(0.f, 0.f, float(size.width), float(size.height), 0.f, 1.f);
    pass.SetPipeline(webgpu::g_CopyPipeline);
    pass.SetBindGroup(0, pp.scratch_bg, 0, nullptr);
    pass.Draw(3);
    pass.End();
  }
  if(ao || reflection) {
    aux_pipelines(pp);
    if(ao) {
      encode_aux(cmd,pp,depth,pp.aoRawView,pp.neutralView,pp.aoPipeline,offset,"Ambient occlusion");
      encode_aux(cmd,pp,depth,pp.aoFinalView,pp.aoRawView,pp.aoFilterPipeline,offset,"AO bilateral filter");
    }
    if(reflection)encode_aux(cmd,pp,depth,pp.reflectionsView,pp.neutralView,pp.reflectionPipeline,offset,"Water reflection trace");
  }
  if (pp.cbg_buffer != g_uniformBuffer.Get() || pp.cbg_depth != depth.Get() || pp.cbg_scratch != pp.scratch_view.Get() ||
      pp.cbg_mask != pp.styleMaskView.Get() || pp.cbg_surface!=pp.surfaceView.Get() || pp.cbg_ao!=pp.aoFinalView.Get() ||
      pp.cbg_reflections!=pp.reflectionsView.Get() || pp.cbg_shafts!=pp.shaftsView.Get()) {
    const std::array entries{
        wgpu::BindGroupEntry{.binding = 0, .buffer = g_uniformBuffer, .size = sizeof(lfx::PostUniform)},
        wgpu::BindGroupEntry{.binding = 1, .textureView = depth},
        wgpu::BindGroupEntry{.binding = 2, .textureView = pp.scratch_view},
        wgpu::BindGroupEntry{.binding = 3, .textureView = pp.lut_view},
        wgpu::BindGroupEntry{.binding = 4, .sampler = pp.sampler},
        wgpu::BindGroupEntry{.binding = 5, .textureView = pp.styleMaskView},
        wgpu::BindGroupEntry{.binding = 6, .textureView = pp.surfaceView},
        wgpu::BindGroupEntry{.binding = 7, .textureView = pp.aoFinalView},
        wgpu::BindGroupEntry{.binding = 8, .textureView = pp.reflectionsView},
        wgpu::BindGroupEntry{.binding = 9, .textureView = pp.shaftsView},
    };
    const wgpu::BindGroupDescriptor bgd{.label = "WFX composite", .layout = pp.cbgl, .entryCount = entries.size(),
                                        .entries = entries.data()};
    pp.cbg = webgpu::g_device.CreateBindGroup(&bgd);
    pp.cbg_buffer = g_uniformBuffer.Get();
    pp.cbg_depth = depth.Get();
    pp.cbg_scratch = pp.scratch_view.Get();
    pp.cbg_mask = pp.styleMaskView.Get();
    pp.cbg_surface=pp.surfaceView.Get();pp.cbg_ao=pp.aoFinalView.Get();pp.cbg_reflections=pp.reflectionsView.Get();pp.cbg_shafts=pp.shaftsView.Get();
  }
  const wgpu::RenderPassColorAttachment att{
      .view = color, .resolveTarget=resolve, .loadOp = wgpu::LoadOp::Load, .storeOp = wgpu::StoreOp::Store};
  const wgpu::RenderPassDescriptor rpd{.label = "WFX composite", .colorAttachmentCount = 1, .colorAttachments = &att,
                                       .timestampWrites = webgpu::gpu_prof::pass_writes("WFX composite")};
  auto pass = cmd.BeginRenderPass(&rpd);
  pass.SetViewport(0.f, 0.f, float(size.width), float(size.height), 0.f, 1.f);
  pass.SetPipeline(pit->second);
  pass.SetBindGroup(0, pp.cbg, 1, &offset);
  pass.Draw(3, 1, 0, 0);
  pass.End();
  style_pass();
}

// ---- EFB copies ----
// The copy post-process a copy command asks for: its row weights and clamps, gamma, intensity, half-size sampling and
// overflow behaviour, from a depth or a colour source (the EFB always has alpha). It is needed (active) when any of
// the weights, gamma, intensity, halving or overflow is.
static bool g_screenDoorDrawn = false;  // a draw since the last display copy used a screen-door mask (record thread)
static EfbCopyFilterParams copy_filter_of(const core::EfbCopyCommand& c, bool depth_source) {
  EfbCopyFilterParams f{};
  std::copy_n(c.filter_row, 3, f.filter_row);
  f.clamp_top = c.clamp_top;
  f.clamp_bottom = c.clamp_bottom;
  f.gamma_rcp = c.gamma_rcp;
  f.apply_gamma = c.apply_gamma;
  f.is_intensity = c.is_intensity;
  f.scale_by_half = c.half_scale;
  f.copy_filter_can_overflow = c.filter_can_overflow;
  f.all_copy_filter_coefs_needed = c.all_filter_coefs_needed;
  f.efb_has_alpha = true;
  f.is_depth_copy = depth_source;
  f.active = c.all_filter_coefs_needed || c.apply_gamma || c.is_intensity || c.half_scale || c.filter_can_overflow;
  return f;
}
void apply_efb_copy(const core::EfbCopyCommand& cmd) {
  // GXSetCopyClear equivalent: the clear that opens the next frame reads these, and under gxcore no gx-layer code sets
  // them (without this, frames clear with alpha 1 instead of the game's value, e.g. all-zero RGBA for XFB copies).
  const auto level = [&cmd](uint32_t value) {
    return core::pixels::clear_level(value, cmd.efb_pixel_format == 1u ? 6u : 8u);
  };
  gx::g_gxState.clearColor = Vec4<float>{level(cmd.clear_r), level(cmd.clear_g), level(cmd.clear_b), level(cmd.clear_a)};
  gx::g_gxState.clearDepth = cmd.clear_z & 0xFFFFFFu;
  const bool is_xfb = cmd.format == 0xFu;
  if (is_xfb && cmd.dest_address == 0u) return;  // a display copy without destination only sets the clear values
  if (cmd.width == 0u || cmd.height == 0u || current_pass_index() == UINT32_MAX) return;
  if (is_xfb) { ++g_displayCopies; gfx::note_display_copy(); }  // every display copy (the frame dump / digest picture number)
  {  // SAGAS_VIEWPORT_TRACE=A-B (diagnostic): the display copies' source rectangles for pictures A..B (field jitter hunt)
    static const auto ct = [] { unsigned long long a = 0, b = 0; const char* e = NIMBUS_DEVENV("SAGAS_VIEWPORT_TRACE"); if (e && std::sscanf(e, "%llu-%llu", &a, &b) == 2) return std::make_pair(a, b); return std::make_pair(0ull, 0ull); }();
    if (is_xfb && ct.second != 0ull && g_displayCopies >= ct.first && g_displayCopies <= ct.second)
      std::fprintf(stderr, "[vp] copy %llu: src %u,%u %ux%u half %d dest %08x\n", (unsigned long long)g_displayCopies, cmd.src_x, cmd.src_y, cmd.width, cmd.height, int(cmd.half_scale), cmd.dest_address);
  }
  // Display copies make RGBA8 host textures (RGBA8 stands in for YUYV); a texture copy's format code is a GXTexFmt.
  const GXTexFmt fmt = !is_xfb ? static_cast<GXTexFmt>(cmd.format) : GX_TF_RGBA8;
  // Source rectangle: logical EFB pixels -> render-target pixels (the internal resolution).
  gfx::ClipRect logicalRect{};
  logicalRect.x = static_cast<int32_t>(cmd.src_x);
  logicalRect.y = static_cast<int32_t>(cmd.src_y);
  logicalRect.width = static_cast<int32_t>(cmd.width);
  logicalRect.height = static_cast<int32_t>(cmd.height);
  const gfx::ClipRect srcRect = gx::map_logical_scissor(logicalRect);
  const uint32_t scaleShift = cmd.half_scale ? 1u : 0u;  // half-scale copies box-filter 2:1
  uint32_t dstWidth =
      std::max<uint32_t>(1u, static_cast<uint32_t>(std::max(srcRect.width, 1)) >> scaleShift);
  uint32_t dstHeight = std::max<uint32_t>(1u, static_cast<uint32_t>(std::max(srcRect.height, 1)) >> scaleShift);
  if (is_xfb) {
    const uint32_t xfb_h = cmd.xfb_height;  // XFB rows from the BP 0x4E y-scale (0 = as the source)
    // xfb_h is in logical (EFB pixel) lines; at a raised internal resolution
    // scale it like the source rect so the XFB keeps the copy's aspect.
    if (xfb_h != 0u)
      dstHeight = cmd.height > 0u
                      ? std::max<uint32_t>(1u, static_cast<uint32_t>(
                            (static_cast<uint64_t>(xfb_h) * static_cast<uint32_t>(srcRect.height) +
                             cmd.height / 2u) / cmd.height) >> scaleShift)
                      : xfb_h;
  }

  // Display copies at a raised internal resolution: no larger than the window can show. The present blit scales
  // the XFB to the window anyway; copying at that size saves writing and reading a full-resolution texture each
  // frame (the EFB copy filter and present blit were ~30% of GPU time at 5x). Only when the copy exceeds the
  // surface in both dimensions; the aspect is kept and neither side drops below the surface's, so every present
  // aspect mode still has at least one XFB texel per screen pixel. Off for XFB-to-RAM / plane captures (exact
  // XFB bytes) and with AURORA_XFB_FULL=1.
  if (is_xfb && !gfx::xfb_copy_to_ram() && !plane_capture::capturing()) {
    static const bool full = NIMBUS_DEVENV("AURORA_XFB_FULL") && NIMBUS_DEVENV("AURORA_XFB_FULL")[0] == '1';
    const uint32_t sw = webgpu::g_graphicsConfig.surfaceConfiguration.width,
                   sh = webgpu::g_graphicsConfig.surfaceConfiguration.height;
    if (!full && sw > 0u && sh > 0u && dstWidth > sw && dstHeight > sh) {
      const double f = std::max(double(sw) / dstWidth, double(sh) / dstHeight);
      dstWidth = std::max<uint32_t>(1u, static_cast<uint32_t>(std::ceil(dstWidth * f)));
      dstHeight = std::max<uint32_t>(1u, static_cast<uint32_t>(std::ceil(dstHeight * f)));
    }
  }
  // A placed copy (g_placedCopies): the texture takes the descriptor's size; the EFB rectangle it maps onto grows
  // by the same factors, so the copy lands on its own texels at the top-left and the rest reads past the copied
  // rectangle (clamped at the EFB's edge). When a second GXCopyTex targets a tile-aligned sub-offset inside that
  // same parent texture (same format and row stride, e.g. split-screen right half), composite directly into the
  // parent texture at that texel origin so both halves live in the single sampled texture.
  gfx::ClipRect placedRect = srcRect;
  bool placed = false;
  bool hasSubDst = false;
  gfx::ClipRect subDstOrigin{};
  TextureHandle subParentHandle{};
  const bool want_conv_early = !is_xfb && gfx::tex_copy_conv::needs_conversion(fmt);
  if (!is_xfb) {
    const uint32_t cw = std::max(1u, cmd.width >> scaleShift), ch = std::max(1u, cmd.height >> scaleShift);
    if (!want_conv_early && !cmd.half_scale && cmd.dest_stride_bytes != 0u) {
      const auto td = gx_tile_dims(static_cast<uint32_t>(fmt));
      for (const auto& [base, pc] : g_placedCopies) {
        if (cmd.dest_address <= base) continue;
        const auto infoIt = g_efbCopyInfo.find(base);
        const auto texIt = g_efbCopyTextures.find(base);
        if (infoIt == g_efbCopyInfo.end() || texIt == g_efbCopyTextures.end() || !texIt->second) continue;
        if (infoIt->second.format != static_cast<uint32_t>(fmt) || infoIt->second.stride != cmd.dest_stride_bytes)
          continue;
        if (gx_tile_row_bytes(pc.width, static_cast<uint32_t>(fmt)) != cmd.dest_stride_bytes) continue;
        const uint32_t off = cmd.dest_address - base;
        const uint32_t row = off / cmd.dest_stride_bytes;
        const uint32_t colBytes = off % cmd.dest_stride_bytes;
        if (colBytes % td.bytes != 0u) continue;
        const uint32_t dstTexX = (colBytes / td.bytes) * td.w;
        const uint32_t dstTexY = row * td.h;
        if (dstTexX + cw > pc.width || dstTexY + ch > pc.height) continue;
        const auto& pSize = texIt->second->size;
        const uint32_t dx = static_cast<uint32_t>(std::lround(double(dstTexX) * pSize.width / pc.width));
        const uint32_t dy = static_cast<uint32_t>(std::lround(double(dstTexY) * pSize.height / pc.height));
        if (dx + static_cast<uint32_t>(srcRect.width) <= pSize.width &&
            dy + static_cast<uint32_t>(srcRect.height) <= pSize.height) {
          subParentHandle = texIt->second;
          subDstOrigin.x = static_cast<int32_t>(dx);
          subDstOrigin.y = static_cast<int32_t>(dy);
          hasSubDst = true;
          g_placedSubCopies.insert_or_assign(base, true);
          break;
        }
      }
    }
    if (!hasSubDst) {
      if (const auto pc = g_placedCopies.find(cmd.dest_address); pc != g_placedCopies.end() &&
          pc->second.width >= cw && pc->second.height >= ch && (pc->second.width > cw || pc->second.height > ch) &&
          gx_tile_row_bytes(pc->second.width, static_cast<uint32_t>(fmt)) == cmd.dest_stride_bytes) {
        const double fx = double(pc->second.width) / cw, fy = double(pc->second.height) / ch;
        dstWidth = std::max<uint32_t>(1u, uint32_t(std::lround(dstWidth * fx)));
        dstHeight = std::max<uint32_t>(1u, uint32_t(std::lround(dstHeight * fy)));
        if (!want_conv_early && !cmd.half_scale && g_placedSubCopies.contains(cmd.dest_address)) {
          // Composite only the copied source rectangle at (0, 0) so sibling sub-copies keep their regions.
          subDstOrigin.x = 0;
          subDstOrigin.y = 0;
          hasSubDst = true;
        } else {
          placedRect.width = static_cast<int32_t>(std::lround(srcRect.width * fx));
          placedRect.height = static_cast<int32_t>(std::lround(srcRect.height * fy));
          placed = true;
        }
      }
    }
  }
  if (lfx::any()) {
    lfx::prepare_shadow(cmd,is_xfb,srcRect);
    lfx::on_copy(cmd, is_xfb, dstWidth, dstHeight);
  }
  // The destination's texture: reused in place when size and kind match, else a parked or a new one (below).
  TextureHandle handle = subParentHandle;
  if (!handle) {
  auto it = g_efbCopyTextures.find(cmd.dest_address);
  handle = it != g_efbCopyTextures.end() ? it->second : TextureHandle{};
  const bool want_conv = !is_xfb && gfx::tex_copy_conv::needs_conversion(fmt);
  const u32 want_gx = want_conv ? static_cast<u32>(fmt) : static_cast<u32>(GX_TF_RGBA8);
  if (!handle || handle->size.width != dstWidth || handle->size.height != dstHeight || handle->gxFormat != want_gx) {
    static const bool trace_create = NIMBUS_DEVENV("AURORA_TRACE_COPY_CREATE") != nullptr;
    if (trace_create) {
      static unsigned traced = 0;
      if (traced++ < 200)
        std::fprintf(stderr, "COPY-CREATE addr=%08x %ux%u xfb=%d fmt=%u had=%d old=%ux%u\n", cmd.dest_address, dstWidth, dstHeight,
                     is_xfb ? 1 : 0, unsigned(fmt), it != g_efbCopyTextures.end() && it->second ? 1 : 0,
                     it != g_efbCopyTextures.end() && it->second ? it->second->size.width : 0u,
                     it != g_efbCopyTextures.end() && it->second ? it->second->size.height : 0u);
    }
    static const bool pool_off = NIMBUS_DEVENV("AURORA_COPY_POOL") && NIMBUS_DEVENV("AURORA_COPY_POOL")[0] == '0';
    const bool conv = !is_xfb && gfx::tex_copy_conv::needs_conversion(fmt);
    // XFB and plain copies both make RGBA8 render textures; conversion targets differ by format.
    const auto kind_of = [](u32 gxFormat) { return gxFormat == GX_TF_RGBA8 ? 0u : 0x100u | gxFormat; };
    const uint32_t kind = conv ? kind_of(static_cast<u32>(fmt)) : 0u;
    // Park the texture being replaced under its own size, then take this size's texture if one is parked.
    if (!pool_off && it != g_efbCopyTextures.end() && it->second) {
      const auto& old = it->second;
      const uint32_t old_kind = kind_of(old->gxFormat);
      if (g_efbCopyPool.size() >= 64)
        g_efbCopyPool.clear();
      g_efbCopyPool.insert_or_assign(EfbCopyPoolKey{cmd.dest_address, old->size.width, old->size.height, old_kind}, old);
    }
    // This size's texture: parked by an earlier copy to this address, else a new one.
    if (const auto pooled = pool_off ? g_efbCopyPool.end() : g_efbCopyPool.find(EfbCopyPoolKey{cmd.dest_address, dstWidth, dstHeight, kind});
        pooled != g_efbCopyPool.end() && pooled->second) {
      handle = pooled->second;
    } else if (conv) {
      handle = new_conv_texture(dstWidth, dstHeight, static_cast<u32>(fmt), "GXCore EFB copy (converted)");
    } else {
      handle = new_render_texture(dstWidth, dstHeight, GX_TF_RGBA8, is_xfb ? "GXCore XFB copy" : "GXCore EFB copy");
    }
    if (!pool_off) g_efbCopyPool.erase(EfbCopyPoolKey{cmd.dest_address, dstWidth, dstHeight, kind});
    if (it != g_efbCopyTextures.end()) {
      it->second = handle;
    } else {
      if (g_efbCopyTextures.size() >= 1024) { g_efbCopyTextures.clear(); g_efbCopyInfo.clear(); g_xfbCopyRamHash.clear(); }  // bounded: copies to ever new addresses
      g_efbCopyTextures.emplace(cmd.dest_address, handle);
    }
  }
    if (!is_xfb) {  // Refresh backing-memory identity for each copy, including reused allocations.
      const uint32_t gw = std::max(1u, cmd.width >> scaleShift), gh = std::max(1u, cmd.height >> scaleShift);
      const uint32_t need = cmd.byte_size != 0u ? cmd.byte_size : gx_base_level_bytes(gw, gh, static_cast<uint32_t>(fmt));
      const void* dest = nullptr; uint32_t available = 0; uint64_t h = 0;
      if (need != 0u && guest_ram(cmd.dest_address, need, &dest, &available) && dest != nullptr && available != 0u) h = XXH3_64bits(dest, std::min(need, available));
      g_efbCopyInfo.insert_or_assign(cmd.dest_address, EfbCopyInfo{gw, gh, static_cast<uint32_t>(fmt), need, h, cmd.dest_stride_bytes});
    } else {
      g_efbCopyInfo.erase(cmd.dest_address);
      if (!gfx::xfb_copy_to_ram()) {
        // the copy's bytes in RAM, counted as the copy-to-RAM path counts them
        uint32_t stride = std::max(cmd.width * 2u, cmd.dest_stride_bytes);
        stride = (stride + 1u) & ~1u;
        uint32_t rows = cmd.xfb_height;
        if (rows == 0u) rows = cmd.byte_size >= stride ? cmd.byte_size / stride : cmd.height;
        const uint64_t bytes = uint64_t(stride) * rows;
        const uint32_t b = bytes <= UINT32_MAX ? static_cast<uint32_t>(bytes) : 0u;
        g_xfbCopyRamHash.insert_or_assign(cmd.dest_address, XfbCopyRam{xfb_ram_hash(cmd.dest_address, b), b});
      }
    }
  }
  if (g_copyStatsOn) {
    CopyStat& st = g_copyStats[cmd.dest_address];
    if (st.copies > 0 && !st.used) ++st.dead;
    ++st.copies; st.used = false; st.xfb = is_xfb; st.fmt = static_cast<uint32_t>(fmt); st.w = dstWidth; st.h = dstHeight;
    st.srcW = static_cast<uint32_t>(srcRect.width); st.srcH = static_cast<uint32_t>(srcRect.height);
    st.pass = gfx::current_pass_index();
    static uint64_t xfb_copies = 0;
    if (is_xfb && ++xfb_copies % 300 == 0) {
      std::string line = "[copies] per destination over the last 300 display copies (copies, sampled, presented, dead, kind fmt src->dst, pass):";
      for (auto& [a, c] : g_copyStats) {
        char b[200];
        std::snprintf(b, sizeof b, " | %08x x%llu s%llu p%llu dead%llu %s fmt%u %ux%u->%ux%u pass%u", a,
                      (unsigned long long)c.copies, (unsigned long long)c.sampled, (unsigned long long)c.presented,
                      (unsigned long long)c.dead, c.xfb ? "XFB" : "tex", c.fmt, c.srcW, c.srcH, c.w, c.h, c.pass);
        line += b;
        c.copies = c.sampled = c.presented = c.dead = 0;
      }
      std::fprintf(stderr, "%s\n", line.c_str());
    }
  }
  // Clear depth for the resolve: the 24-bit clear Z as a fraction (reversed Z: 1 minus that).
  const float clearZ = float(cmd.clear_z & 0xFFFFFFu) / 16777215.f;
  const float clearDepth = gx::UseReversedZ ? 1.f - clearZ : clearZ;
  // The copy filter of the resolve pass; display copies take it too (deflicker taps, gamma).
  EfbCopyFilterParams filter = copy_filter_of(cmd, !is_xfb && gx::is_depth_format(static_cast<u32>(fmt)));
  // A picture with a screen-door mask in it: the console's flicker filter blends the mask, so the copy has to.
  if (is_xfb) {
    if (g_screenDoorDrawn && filter.all_copy_filter_coefs_needed)
      filter.door_step = core::screen_door_step(float(srcRect.width) / float(cmd.width), float(srcRect.height) / float(cmd.height));
    g_screenDoorDrawn = false;
  }
  // XFB copies clear only when the EFB is kept between frames (otherwise the next frame's clear does it).
  const bool do_clear = cmd.clear && (!is_xfb || gfx::preserve_efb_between_frames());
  // The EFB clear after the copy (GX_SetCopyClear values), for each PE write enabled: colour, alpha, depth.
  const bool clear_color = do_clear && cmd.color_update;
  const bool clear_alpha = do_clear && cmd.alpha_update;
  const bool clear_depth = do_clear && cmd.depth_update;
  const bool xfb_to_ram = is_xfb && gfx::xfb_copy_to_ram();
  // The GX_SetCopyClear colour the cleared planes take.
  const Vec4<float> copyClearRgba = gx::g_gxState.clearColor;
  // Plane grabs and RAM XFBs read the EFB back: the read-back stays on (switching it on arms a grab), and this frame
  // is grabbed.
  const auto keep_readback_on = [](bool grab_now) {
    efb_readback::keep_continuous();
    if (grab_now) efb_readback::request_grab();
  };
  if (plane_capture::capturing() || xfb_to_ram) keep_readback_on(true);
  // Resolve the EFB into the copy texture (converted for its format, filtered), then clear the EFB if asked.
  set_copy_filter(filter);
  resolve_pass(handle, srcRect, clear_color, clear_alpha, clear_depth, copyClearRgba, clearDepth, fmt,
               placed ? &placedRect : nullptr, hasSubDst ? &subDstOrigin : nullptr);
  // Copy-to-RAM of a display copy (exact XFB bytes for a game that reads them): the newest EFB read-back, encoded to
  // 4:2:2 YUYV into guest RAM. Without a read-back yet nothing is written (the GPU copy is still presented).
  // YUYV packs pixel pairs, so the width must be even (and at least one pair).
  const bool whole_pairs = cmd.width >= 2u && cmd.width % 2u == 0u;
  if (xfb_to_ram && whole_pairs && cmd.dest_address != 0u) {
    keep_readback_on(false);
    const uint8_t* rgba = nullptr;
    uint32_t rbWidth = 0, rbHeight = 0;
    if (efb_readback::peek(&rgba, &rbWidth, &rbHeight) && rgba != nullptr &&
        uint64_t(cmd.src_x) + cmd.width <= rbWidth && uint64_t(cmd.src_y) + cmd.height <= rbHeight) {
      // row stride: two bytes per pixel, or the copy's own stride when larger; always even
      uint32_t stride = std::max(cmd.width * 2u, cmd.dest_stride_bytes);
      stride = (stride + 1u) & ~1u;
      g_lastXfbStride = stride;
      // XFB rows: the y-scaled count, else what the destination's byte size holds, else the source height
      uint32_t rows = cmd.xfb_height;
      if (rows == 0u) rows = cmd.byte_size >= stride ? cmd.byte_size / stride : cmd.height;
      g_lastXfbLines = rows;
      const uint64_t need = uint64_t(stride) * rows;
      const void* dest = nullptr;
      uint32_t available = 0;
      if (need != 0u && need <= UINT32_MAX && guest_ram(cmd.dest_address, static_cast<uint32_t>(need), &dest, &available)) {
        auto* out = static_cast<uint8_t*>(const_cast<void*>(dest));
        if (nimbus_yuyv_encode_rgba8_rect_yscale(rgba, rbWidth, rbHeight, cmd.src_x, cmd.src_y, cmd.width, cmd.height,
                                              rows, out, stride)) {
          plane_capture::Checkpoint key;
          if (plane_capture::last_taken_key(&key)) plane_capture::record_copy_bytes(key, out, size_t(need));
        }
      }
    }
  }
}
// GC_VTX_REUSE_STATS=1 (diagnostic only): hash each draw's decoded vertices + indices and count, per frame, how many
// draws and bytes were already drawn identically in the previous frame - the ceiling of a static-geometry cache.
// Printed every 300 frames. Off: one predictable branch per draw.
namespace {
struct VtxReuse { std::unordered_set<uint64_t> prev, cur; uint64_t draws = 0, hit_draws = 0, bytes = 0, hit_bytes = 0, frames = 0; };
int vtx_reuse_on() { static int on = -1; if (on < 0) { const char* e = NIMBUS_DEVENV("GC_VTX_REUSE_STATS"); on = e && *e == '1'; } return on; }
VtxReuse& vtx_reuse() { static VtxReuse r; return r; }
void vtx_reuse_note(const core::DrawPlan& plan) {
  if (__builtin_expect(!vtx_reuse_on(), 1)) return;
  auto& r = vtx_reuse();
  const size_t vb = plan.vertices.size() * sizeof(float), ib = plan.indices.size() * sizeof(uint16_t);
  uint64_t h = xxh3_hash_s(reinterpret_cast<const uint8_t*>(plan.vertices.data()), vb, 0);
  h = xxh3_hash_s(reinterpret_cast<const uint8_t*>(plan.indices.data()), ib, h);
  r.draws++; r.bytes += vb + ib;
  if (r.prev.count(h)) { r.hit_draws++; r.hit_bytes += vb + ib; }
  r.cur.insert(h);
}
}  // namespace
void tex_upload_frame() { tex_upload_frame_impl(); static unsigned frames; if (++frames % 300 == 0) tex_budget_adapt(); }
void vtx_reuse_frame() {
  if (!vtx_reuse_on()) return;
  auto& r = vtx_reuse();
  r.prev.swap(r.cur); r.cur.clear();
  if (++r.frames % 300 == 0 && r.draws) {
    std::fprintf(stderr, "[vtx-reuse] %llu frames: %.1f%% of draws and %.1f%% of vertex+index bytes repeat the previous frame exactly (%.1f MB/frame)\n",
                 (unsigned long long)r.frames, 100.0 * r.hit_draws / r.draws, 100.0 * r.hit_bytes / std::max<uint64_t>(r.bytes, 1),
                 r.bytes / 1e6 / 300.0);
    r.draws = r.hit_draws = r.bytes = r.hit_bytes = 0;
  }
}

// ---- draw plans ----
namespace {
// The pipeline of a draw by its key (GPU thread only). A key's live bytes decide its pipeline: everything before the
// TEV stages (stage count included), the stages in use and the fixed-function tail. The unused stages are always zero
// (build_draw_plan_into writes stages below num_tev_stages into a zeroed key; nothing else writes them), so equal live
// bytes are equal keys. A draw then reads 4-6 of the key's 14 cache lines - the planner's threads wrote them, so each
// one is a miss here - instead of copying all of them into a temporary config and comparing that. The configs of the
// last 64 built pipelines are remembered (direct-mapped by a hash of the live bytes), so draws that alternate between
// a few pipelines skip the config copy, the full-config hash, the cache lock and the creation callback's allocation.
// Exact: a remembered ref is only returned for a config equal to the one it was looked up for, and only refs of built
// pipelines are kept (a pending one goes through find_pipeline every time, as before). SAGAS_PIPELINE_MEMO=0: every
// draw takes the old lookup; =2: every memo answer is checked against the old lookup (prints any difference).
constexpr size_t kKeyHead = offsetof(core::ShaderKey, tev_stages);
constexpr size_t kKeyTail = offsetof(core::PipelineKey, cull_mode);
static_assert(offsetof(core::PipelineKey, shader) == 0u && kKeyTail == sizeof(core::ShaderKey) &&
              offsetof(core::ShaderKey, tev_stages) + sizeof(core::ShaderKey::tev_stages) == sizeof(core::ShaderKey),
              "live key layout: head, stages, tail");
inline size_t live_stage_bytes(const core::PipelineKey& k) {
  return size_t(std::min<uint32_t>(k.shader.num_tev_stages, core::kMaxTevStages)) * sizeof(core::TevStageKey);
}
inline bool same_live_key(const core::PipelineKey& a, const core::PipelineKey& b) {
  const auto* pa = reinterpret_cast<const uint8_t*>(&a);
  const auto* pb = reinterpret_cast<const uint8_t*>(&b);
  if (std::memcmp(pa, pb, kKeyHead) != 0) return false;  // includes num_tev_stages
  return std::memcmp(pa + kKeyHead, pb + kKeyHead, live_stage_bytes(a)) == 0 &&
         std::memcmp(pa + kKeyTail, pb + kKeyTail, sizeof a - kKeyTail) == 0;
}
int pipeline_memo_mode() {
  static const int mode = [] {
    const char* e = NIMBUS_DEVENV("SAGAS_PIPELINE_MEMO");
    return e != nullptr && *e ? std::atoi(e) : 1;
  }();
  return mode;
}
PipelineRef draw_pipeline(const core::PipelineKey& key, uint32_t msaa, uint32_t compact) {
  const auto lookup = [&] {
    const PlanPipelineConfig config{
        .version = GXCorePipelineConfigVersion, .key = key, .msaaSamples = msaa, .compactVertices = compact};
    return find_pipeline(ShaderType::GXCore, config, [config] { return build_draw_pipeline(config); });
  };
  const int mode = pipeline_memo_mode();
  if (mode == 0) return lookup();
  struct Entry {
    PlanPipelineConfig config{};
    PipelineRef ref = 0;
    bool valid = false;
  };
  static constexpr uint32_t kEntries = 64;
  static thread_local Entry memo[kEntries];
  static thread_local uint32_t memo_generation = 0, last_slot = 0;
  const uint32_t generation = pipeline_generation();
  if (generation != memo_generation) {
    for (auto& e : memo) e.valid = false;
    memo_generation = generation;
  }
  const auto matches = [&](const Entry& e) {
    return e.valid && e.config.msaaSamples == msaa && e.config.compactVertices == compact &&
           same_live_key(e.config.key, key);
  };
  uint32_t slot = last_slot;  // the previous draw's pipeline first: no hash when it repeats
  if (!matches(memo[slot])) {
    const auto* p = reinterpret_cast<const uint8_t*>(&key);
    const uint64_t h = XXH3_64bits_withSeed(p, kKeyHead + live_stage_bytes(key),
                                            XXH3_64bits(p + kKeyTail, sizeof key - kKeyTail) ^ (uint64_t(msaa) << 1 | compact));
    slot = static_cast<uint32_t>(h ^ (h >> 29)) & (kEntries - 1u);
    if (!matches(memo[slot])) {
      const PipelineRef ref = lookup();
      if (pipeline_ready(ref)) {
        Entry& e = memo[slot];
        e.config = PlanPipelineConfig{
            .version = GXCorePipelineConfigVersion, .key = key, .msaaSamples = msaa, .compactVertices = compact};
        e.ref = ref;
        e.valid = true;
        last_slot = slot;
      }
      return ref;
    }
  }
  last_slot = slot;
  if (mode == 2) {
    const PipelineRef ref = lookup();
    static std::atomic<int> shown{0};
    if (ref != memo[slot].ref && shown.fetch_add(1) < 8)
      std::fprintf(stderr, "[pipeline-memo] mismatch: memo %016llx, lookup %016llx\n",
                   (unsigned long long)memo[slot].ref, (unsigned long long)ref);
    return ref;
  }
  return memo[slot].ref;
}
}  // namespace

// GPU index generation statistics (GPU thread): plans whose indices came (partly) from the index pass, and their index
// counts; printed every ~2 s.
struct GpuIndexStats {
  uint64_t plans = 0, indices = 0, copied = 0, shown = 0;
  std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
  void tick() {
    if ((plans & 4095u) != 0u) return;
    const auto now = std::chrono::steady_clock::now();
    if (now - since < std::chrono::seconds(2)) return;
    std::fprintf(stderr, "[gpu-indices] %.1fs: %llu plans, %llu indices written by the index pass, %llu copied by the GPU thread\n",
                 std::chrono::duration<double>(now - since).count(), (unsigned long long)(plans - shown),
                 (unsigned long long)indices, (unsigned long long)copied);
    shown = plans;
    indices = copied = 0;
    since = now;
  }
};
static GpuIndexStats g_gpuIndexStats;

static bool record_one_plan(const core::DrawPlan& plan);

bool record_plan_draw(const core::DrawPlan& plan) {
  // With several samples per console pixel a 2D rectangle still fills whole console pixels (whole_pixel_edges), and a
  // repeating map does not show its other edge at the border of a piece (whole_texel_edges).
  const auto target = get_render_target_size();
  const auto logical = gx::logical_fb_size();
  const bool msaa = get_sample_count() > 1u;
  if (target.x > logical.x || target.y > logical.y || msaa) {
    float rows[2][4];
    // (from a pixel's border to its nearest sample: half a pixel, with MSAA a sixteenth, at the internal resolution)
    const bool moves = plan.indices.size() == 6u &&
                       core::pixels::whole_pixel_edges(plan, (msaa ? 1. / 16. : .5) * logical.x / std::max(target.x, 1u), rows);
    const auto maps = core::pixels::whole_texel_edges(plan);
    if (moves || maps) {
      static thread_local core::DrawPlan rectangle;  // a few rectangles at most
      rectangle = plan;
      if (moves) std::memcpy(rectangle.constants.projection, rows, sizeof rows);
      core::pixels::clamp_maps(rectangle, maps);
      return record_one_plan(rectangle);
    }
  }
  return record_one_plan(plan);
}

static bool record_one_plan(const core::DrawPlan& plan) {
  // A written scissor with no intersection covers no pixels. Inheriting the
  // preceding rectangle would let a completely clipped draw overwrite it.
  if (plan.scissor_valid && plan.scissor_rect_count == 0) return true;
  if (!plan.ok) return true;  // skipped by the planner (skip_reason): nothing to draw, not a failure
  const size_t vertexBytes = size_t(plan.vertex_count) * plan.vertex_stride;
  if (plan.indices.empty() || vertexBytes == 0u || plan.vertices.size() * sizeof(float) < vertexBytes) return true;
  if (current_pass_index() == UINT32_MAX) return false;  // no frame / render pass to record into
  if (!g_screenDoorDrawn && core::pixels::screen_door(plan)) g_screenDoorDrawn = true;  // the display copy blends it
  // Viewport from the XF viewport registers: scale x / y / z (wd / 2, -ht / 2, z range) and offset x / y / z (origin +
  // half size + scissor offset, far z).
  if (plan.viewport_valid) {
    const float sx = plan.viewport[0], sy = plan.viewport[1], sz = plan.viewport[2];
    const float ox = plan.viewport[3], oy = plan.viewport[4], oz = plan.viewport[5];
    gfx::Viewport vp{};
    vp.width = std::fabs(2.f * sx);
    vp.height = std::fabs(2.f * sy);
    vp.left = ox - plan.viewport_offset[0] - vp.width / 2.0f;
    vp.top = oy - plan.viewport_offset[1] - vp.height / 2.0f;
    // Depth: GC depth ranges past [0, 1] are already remapped by the vertex shader; giving them to the viewport as
    // well would make Dawn's viewport depth invalid (Sagas' far z is 16777216, just past the 24-bit maximum).
    constexpr float kZMax = 1.6777215e7f;
    vp.znear = plan.vertex_depth_range ? 0.f : std::clamp((oz - sz) / kZMax, 0.f, 1.f);
    vp.zfar = plan.vertex_depth_range ? 1.f : std::clamp(oz / kZMax, 0.f, 1.f);
    if (vp.znear > vp.zfar) std::swap(vp.znear, vp.zfar);  // projection reflected by the planner
    gx::set_logical_viewport(vp);
  }
  // Scissor: a single plan rectangle applies here; with several the draw repeats once per rectangle (below).
  const uint32_t scissor_count = plan.scissor_valid ? std::min<uint32_t>(plan.scissor_rect_count, 8u) : 0u;
  if (scissor_count == 1u) {
    const core::PlanScissorRect& r = plan.scissor_rects[0];
    gx::set_logical_scissor(gfx::ClipRect{r.x0, r.y0, std::max(r.x1 - r.x0, 0), std::max(r.y1 - r.y0, 0)});
  }
  // One texmap -> GPU texture: an EFB copy registered at its address, else the decoded-texture cache (identity and
  // content hash), decoding and uploading on a miss. Serves the single-texmap path and every texmap of a multi-texmap
  // draw (e.g. THP Y / U / V planes on texmaps 0 / 1 / 2).
  // Swap in finished 4x RGBA8 results from the background async AI worker (zero render-encoder compute, byte-capped).
  const auto drain_ai_completed = [&]() {
    const ai_upscale::AiMode cur_ai = ai_upscale::effective_mode();
    if (cur_ai == ai_upscale::AiMode::Off || !g_texturePack.files.empty()) {
      if (!g_aiInflight.empty()) { ai_upscale::cancel_all(); g_aiInflight.clear(); }
      return;
    }
    const uint64_t cur_frame = current_frame_id();
    if (cur_frame == 0u || cur_frame == g_aiLastDrainFrame || g_aiInflight.empty()) return;
    g_aiLastDrainFrame = cur_frame;
    static thread_local std::vector<ai_upscale::AsyncResult> done;
    ai_upscale::poll_completed(done, /*max_items=*/2u, /*max_bytes=*/4u * 1024u * 1024u);
    const char* lbl_base = (cur_ai == ai_upscale::AiMode::Worker) ? "Worker V2 4x" : "Scout V2.1 4x";
    const char* lbl_rg   = (cur_ai == ai_upscale::AiMode::Worker) ? "Worker V2 4x RG" : "Scout V2.1 4x RG";
    const char* lbl_ba   = (cur_ai == ai_upscale::AiMode::Worker) ? "Worker V2 4x BA" : "Scout V2.1 4x BA";
    for (auto& res : done) {
      auto inf = g_aiInflight.find(res.key);
      if (inf == g_aiInflight.end()) continue;
      const AiInflight meta = inf->second;
      g_aiInflight.erase(inf);
      if (res.mode != cur_ai) continue;
      auto it = g_textureCache.find(meta.key);
      if (it == g_textureCache.end()) continue;
      if (!res.ok || res.width_4x == 0u || res.height_4x == 0u || res.rgba_4x.empty()) {
        it->second.ai_state = 2u;
        if (meta.is_dual_ia8) {
          if (auto it2 = g_textureCache.find(meta.partner_key); it2 != g_textureCache.end()) it2->second.ai_state = 2u;
        }
        continue;
      }
      if (meta.is_dual_ia8) {
        auto it2 = g_textureCache.find(meta.partner_key);
        if (it2 == g_textureCache.end() || res.partner_rgba_4x.empty()) { it->second.ai_state = 2u; continue; }
        TextureHandle hd0 = new_static_texture_2d(res.width_4x, res.height_4x, 1, GX_TF_RGBA8_PC,
                                                  ArrayRef<uint8_t>{res.rgba_4x.data(), res.rgba_4x.size()}, false, lbl_rg);
        TextureHandle hd1 = new_static_texture_2d(res.width_4x, res.height_4x, 1, GX_TF_RGBA8_PC,
                                                  ArrayRef<uint8_t>{res.partner_rgba_4x.data(), res.partner_rgba_4x.size()}, false, lbl_ba);
        if (!hd0 || !hd1) { it->second.ai_state = 2u; it2->second.ai_state = 2u; continue; }
        const auto c0 = calc_texture_size(hd0->format, hd0->size.width, hd0->size.height, hd0->mipCount);
        const auto c1 = calc_texture_size(hd1->format, hd1->size.width, hd1->size.height, hd1->mipCount);
        g_textureCacheStats.resident_bytes = g_textureCacheStats.resident_bytes - it->second.bytes + c0;
        it->second.handle = hd0; it->second.bytes = c0; it->second.ai_state = 2u;
        g_textureCacheStats.resident_bytes = g_textureCacheStats.resident_bytes - it2->second.bytes + c1;
        it2->second.handle = hd1; it2->second.bytes = c1; it2->second.ai_state = 2u;
        ai_hash_cache_put(meta.ckey, std::move(hd0), std::move(hd1));
      } else {
        TextureHandle hd = new_static_texture_2d(res.width_4x, res.height_4x, 1, GX_TF_RGBA8_PC,
                                                 ArrayRef<uint8_t>{res.rgba_4x.data(), res.rgba_4x.size()}, false, lbl_base);
        if (!hd) { it->second.ai_state = 2u; continue; }
        const auto cost = calc_texture_size(hd->format, hd->size.width, hd->size.height, hd->mipCount);
        g_textureCacheStats.resident_bytes = g_textureCacheStats.resident_bytes - it->second.bytes + cost;
        it->second.handle = hd; it->second.bytes = cost; it->second.ai_state = 2u;
        ai_hash_cache_put(meta.ckey, std::move(hd), {});
      }
    }
  };
  auto eval_gx_acomp = [](uint32_t op, int32_t ref) -> bool {
    switch (op) {
      case 0u: return false;         // Never
      case 1u: return 0 < ref;       // Less
      case 2u: return 0 == ref;      // Equal
      case 3u: return 0 <= ref;      // LEqual
      case 4u: return 0 > ref;       // Greater
      case 5u: return 0 != ref;      // NEqual
      case 6u: return 0 >= ref;      // GEqual
      default: return true;          // Always
    }
  };
  const bool c0_pass = eval_gx_acomp(plan.pipeline.shader.alpha_comp0, plan.pixel_constants.alpha_ref[0]);
  const bool c1_pass = eval_gx_acomp(plan.pipeline.shader.alpha_comp1, plan.pixel_constants.alpha_ref[1]);
  bool a0_passes = true;
  switch (plan.pipeline.shader.alpha_logic) {
    case 0u: a0_passes = c0_pass && c1_pass; break;  // AND
    case 1u: a0_passes = c0_pass || c1_pass; break;  // OR
    case 2u: a0_passes = c0_pass != c1_pass; break;  // XOR
    default: a0_passes = c0_pass == c1_pass; break;  // XNOR
  }
  const bool blend_reads_src_alpha =
      (plan.pipeline.blend_enable != 0u) &&
      (plan.pipeline.src_factor == 4u || plan.pipeline.src_factor == 5u ||
       plan.pipeline.dst_factor == 4u || plan.pipeline.dst_factor == 5u);
  const bool pe_reads_src_alpha = (!a0_passes) || blend_reads_src_alpha;
  // Exact per-texmap GX TEV TEXA routing: track whether raw texel alpha of texmap t (accounting for tex_swap)
  // flows through TEV alpha combiners into final prev.a (the only alpha PE alpha-compare and blending read).
  // When raw texel alpha never reaches PE (opaque draw, fade-in via RASA/KONSTA alpha, or TEXA routed only to
  // TEV color_in for specular/ink/env-map masking), pass ak_override=0 so matte A<=1 artwork is never blackened.
  const auto texmap_ak_override = [&](uint32_t target_tm, bool want_intensity_as_alpha = false) -> int32_t {
    if (!pe_reads_src_alpha) return 0;
    const auto& sh = plan.pipeline.shader;
    if (sh.tev_valid == 0u) return -1;
    const uint32_t nstages = std::min<uint32_t>(sh.num_tev_stages, core::kMaxTevStages);
    uint8_t carry_a = 0u;  // bits 0..3: prev.a, c0.a, c1.a, c2.a carry true alpha from target_tm
    for (uint32_t s = 0u; s < nstages; ++s) {
      const auto& st = sh.tev_stages[s];
      const bool samples_t =
          (st.tevorders_enable != 0u) && (target_tm == 0xFFu || st.tevorders_texmap == target_tm);
      // Standard textures store alpha in channel 3; Dual-IA8 pairs store RGBA as (rg.a, rg.r, ba.a, ba.r),
      // so true RGBA alpha is the BA partner's intensity (channels 0..2), never channel 3 (Blue).
      const bool swap_a_matches = want_intensity_as_alpha
          ? ((st.tex_swap[3] & 3u) < 3u)
          : ((st.tex_swap[3] & 3u) == 3u);
      const bool reads_tex_a =
          (st.ac_a == 4u || st.ac_b == 4u || st.ac_c == 4u || st.ac_d == 4u);
      bool out_carries = samples_t && swap_a_matches && reads_tex_a;
      if (!out_carries) {
        for (uint8_t asel : {st.ac_a, st.ac_b, st.ac_c, st.ac_d}) {
          if (asel < 4u && (carry_a & (1u << asel)) != 0u) {
            out_carries = true;
            break;
          }
        }
      }
      const uint8_t adst = st.ac_dest & 3u;
      if (out_carries) carry_a |= uint8_t(1u << adst);
      else carry_a &= uint8_t(~(1u << adst));
    }
    return (carry_a & 1u) != 0u ? -1 : 0;
  };
  const auto texture_for = [&](const core::PlanTexture& map, uint32_t wrap_u = 0u, uint32_t wrap_v = 0u, bool defer_dual_ia8 = false, TextureKey* out_key = nullptr, int32_t tex_ak_ov = 0) -> TextureHandle {
    const uint32_t address = map.address, size = map.size, format = map.format, width = map.width, height = map.height;
    const void* const data = map.data;
    const uint32_t available = map.available;
    const bool has_tlut = map.has_tlut;
    const uint32_t tlut_address = map.tlut_address, tlut_format = map.tlut_format, tlut_entries = map.tlut_entries;
    const void* const tlut_data = map.tlut_data;
    const uint32_t tlut_available = map.tlut_available;
    const uint64_t known_hash = map.content_hash;
    if (g_texturePackFlush.exchange(false, std::memory_order_relaxed)) {  // pack toggled: re-resolve every texture
      ai_upscale::cancel_all(); g_aiInflight.clear(); g_aiSlotFrame.clear(); g_aiLastDrainFrame = 0; g_textureCache.clear(); g_textureSlots.clear(); g_textureCacheStats.resident_bytes = 0; g_textureCacheStats.entries = 0;
    }
    drain_ai_completed();
    // Only texture copies own tiled texels. A display copy shares the address
    // table for presentation, but must not shadow a texture supplied in RAM.
    const auto inf = g_efbCopyInfo.find(address);
    if (auto copy = g_efbCopyTextures.find(address);
        inf != g_efbCopyInfo.end() && copy != g_efbCopyTextures.end() && copy->second) {
      // A resized copy is still GPU-owned. Only changed backing bytes establish a CPU replacement.
      bool stale = false;
      // Games can sample a reduced EFB copy through the original texture descriptor during transitions.
      // A dimension change alone must not discard those pixels and expose unrelated guest RAM.
      if (data != nullptr && inf->second.ram_hash != 0u) {
        const uint32_t n = std::min(inf->second.bytes, available);
        stale = n != 0u && XXH3_64bits(data, n) != inf->second.ram_hash;
      }
      if (stale) {
        ++g_efbCopyStale;
        if (g_efbCopyStale <= 8u || g_efbCopyStale % 1024u == 0u)
          Log.info("EFB copy at {:08x} ({}x{}) replaced by a {}x{} texture the CPU loaded: decoding guest RAM ({} so far)", address, inf->second.width, inf->second.height, width, height, g_efbCopyStale);
        g_efbCopyTextures.erase(copy); g_efbCopyInfo.erase(inf);
      }
      if (!stale) {
        if (g_copyStatsOn) copy_stat_use(address, false);
        lfx::g_tex_mean.erase(address); // this slot is now a mutable EFB image, not its former decoded texture
        if(lfx::env().shadows==2) {
          const auto info=lfx::g_copies.find(address);const auto sharp=lfx::g_shadow_images.find(address);
          if(info!=lfx::g_copies.end() && sharp!=lfx::g_shadow_images.end() && sharp->second.picture==info->second.picture && lfx::is_receiver(plan,info->second))
            return sharp->second.texture;
        }
        if ((width > inf->second.width || height > inf->second.height) && width >= inf->second.width &&
            height >= inf->second.height && inf->second.stride != 0u &&
            gx_tile_row_bytes(width, static_cast<uint32_t>(format)) == inf->second.stride)
          g_placedCopies.insert_or_assign(address, PlacedCopy{width, height});
        return copy->second;
      }
    } else if (width > 0u && height > 0u) {
      // A texture sampled at a base address that only received sub-rectangle EFB copies at positive tile-aligned
      // offsets with the descriptor's own row stride (e.g. split-screen P2 bloom buffers copied to base + 0x1400):
      // register the parent placed texture so the sub-copies composite directly into it instead of decoding RAM.
      const auto td = gx_tile_dims(format);
      const uint32_t rowBytes = gx_tile_row_bytes(width, format);
      const uint32_t totalBytes = rowBytes * ((height + td.h - 1u) / td.h);
      for (const auto& [subAddr, subInfo] : g_efbCopyInfo) {
        if (subAddr <= address || subAddr - address >= totalBytes) continue;
        if (subInfo.format != format || subInfo.stride != rowBytes) continue;
        const auto subTexIt = g_efbCopyTextures.find(subAddr);
        if (subTexIt == g_efbCopyTextures.end() || !subTexIt->second) continue;
        const uint32_t off = subAddr - address;
        const uint32_t row = off / rowBytes;
        const uint32_t colBytes = off % rowBytes;
        if (colBytes % td.bytes != 0u) continue;
        const uint32_t dstTexX = (colBytes / td.bytes) * td.w;
        const uint32_t dstTexY = row * td.h;
        if (dstTexX + subInfo.width > width || dstTexY + subInfo.height > height) continue;
        const uint32_t scaleX = std::max(1u, static_cast<uint32_t>(std::lround(double(subTexIt->second->size.width) / std::max(1u, subInfo.width))));
        const uint32_t scaleY = std::max(1u, static_cast<uint32_t>(std::lround(double(subTexIt->second->size.height) / std::max(1u, subInfo.height))));
        const uint32_t parentW = width * scaleX;
        const uint32_t parentH = height * scaleY;
        const bool conv = gfx::tex_copy_conv::needs_conversion(static_cast<GXTexFmt>(format));
        if (conv) break;
        TextureHandle parent = new_render_texture(parentW, parentH, GX_TF_RGBA8, "GXCore EFB placed parent");
        g_placedCopies.insert_or_assign(address, PlacedCopy{width, height});
        g_placedSubCopies.insert_or_assign(address, true);
        g_efbCopyTextures.insert_or_assign(address, parent);
        g_efbCopyInfo.insert_or_assign(address, EfbCopyInfo{width, height, format, totalBytes, 0u, rowBytes});
        return parent;
      }
    }
    const uint32_t tsize = std::min(size, available);  // texel bytes actually readable
    if (data == nullptr || width == 0u || height == 0u || tsize == 0u) return TextureHandle{};
    const bool palette = core::is_ci_format(format);
    const auto* const bytes = static_cast<const uint8_t*>(data);
    const uint32_t tlut_bytes =
        palette && has_tlut && tlut_data != nullptr ? std::min(tlut_entries * 2u, tlut_available) : 0u;
    // content: the producer's texel hash when it has one (0 = hash here), with the palette bytes folded in
    uint64_t content_hash = known_hash != 0u ? known_hash : XXH3_64bits(bytes, tsize);
    if (tlut_bytes != 0u) content_hash = XXH3_64bits_withSeed(tlut_data, tlut_bytes, content_hash);
    const ai_upscale::AiMode cur_ai_key = ai_upscale::effective_mode();
    const bool ai_eligible_key =
        (cur_ai_key != ai_upscale::AiMode::Off && g_texturePack.files.empty() &&
         width >= 8u && height >= 8u &&
         width <= ai_upscale::max_dim(cur_ai_key) && height <= ai_upscale::max_dim(cur_ai_key) &&
         (uint64_t(width) * height) <= ai_upscale::max_pixels(cur_ai_key));
    const uint8_t ai_ak_tag = ai_eligible_key ? (tex_ak_ov == 0 ? 1u : 2u) : 0u;
    const TextureKey key{content_hash,
                         {address, tsize, format, width, height, tlut_bytes ? tlut_address : 0u,
                          tlut_bytes ? tlut_format : 0u, tlut_bytes ? tlut_entries : 0u},
                         ai_ak_tag};
    if (const auto it = g_textureCache.find(key); it != g_textureCache.end()) {
      ++g_textureCacheStats.hits;
      it->second.last_use=++g_textureCacheClock;
      if (lfx::any() && lfx::wants_tex_means()) lfx::g_tex_mean.insert_or_assign(address,it->second.style);
      if (__builtin_expect(!it->second.pack.empty(), 0)) {   // showing the original while the HD version decodes
        bool failed = false;
        if (TextureHandle hd = pack_texture_if_ready(it->second.pack, &failed)) {
          const auto cost = calc_texture_size(hd->format, hd->size.width, hd->size.height, hd->mipCount);
          g_textureCacheStats.resident_bytes = g_textureCacheStats.resident_bytes - it->second.bytes + cost;
          it->second.handle = hd; it->second.bytes = cost; it->second.pack.clear();
        } else if (failed) it->second.pack.clear();          // keep the original for good
      }
      // Retry textures that stayed at ai_state==0u because the async queue was full on their miss frame.
      if (ai_eligible_key && !defer_dual_ia8 && it->second.ai_state == 0u && it->second.pack.empty() &&
          it->second.handle && it->second.handle->format == wgpu::TextureFormat::RGBA8Unorm &&
          it->second.handle->size.width == width && it->second.handle->size.height == height) {
        const uint64_t cf = current_frame_id();
        if (cf != g_aiRetryFrame) { g_aiRetryFrame = cf; g_aiRetriesThisFrame = 0u; }
        if (g_aiRetriesThisFrame < 4u) {
          const uint32_t fmt_id = gx_to_ai_format_id(format);
          const uint32_t bu = wrap_u <= 2u ? wrap_u : 0u;
          const uint32_t bv = wrap_v <= 2u ? wrap_v : 0u;
          const uint64_t ckey = ai_cache_key(cur_ai_key, content_hash, 0u, width, height, bu, bv, tex_ak_ov);
          if (auto hit = g_aiHashCache.find(ckey); hit != g_aiHashCache.end() && hit->second.hd) {
            hit->second.last_use = ++g_aiHashClock;
            const auto cost = calc_texture_size(hit->second.hd->format, hit->second.hd->size.width, hit->second.hd->size.height, hit->second.hd->mipCount);
            g_textureCacheStats.resident_bytes = g_textureCacheStats.resident_bytes - it->second.bytes + cost;
            it->second.handle = hit->second.hd; it->second.bytes = cost; it->second.ai_state = 2u;
          } else {
            const auto* tlut_ptr = tlut_bytes != 0u ? static_cast<const uint8_t*>(tlut_data) : nullptr;
            std::vector<uint8_t> raw_tex(bytes, bytes + tsize);
            std::vector<uint8_t> raw_tlut;
            if (tlut_ptr != nullptr && tlut_bytes != 0u) raw_tlut.assign(tlut_ptr, tlut_ptr + tlut_bytes);
            const uint32_t f_cap = format, w_cap = width, h_cap = height, tf_cap = tlut_format, te_cap = tlut_bytes / 2u;
            ai_upscale::AsyncRequest req{};
            req.mode = cur_ai_key;
            req.key = g_aiNextJobId++;
            req.tag = content_hash;
            req.width = width; req.height = height;
            req.format_id = fmt_id;
            req.alpha_kind_override = tex_ak_ov;
            req.border_u = bu; req.border_v = bv;
            req.payload_bytes = raw_tex.size() + raw_tlut.size();
            req.decode_fn = [raw_tex = std::move(raw_tex), raw_tlut = std::move(raw_tlut), f_cap, w_cap, h_cap, tf_cap, te_cap](
                                std::vector<uint8_t>& out_rgba, std::vector<uint8_t>&) -> bool {
              out_rgba.resize(size_t(w_cap) * h_cap * 4u);
              return ngx::decode_texture_rgba8(f_cap, w_cap, h_cap, raw_tex.data(), raw_tex.size(),
                                               raw_tlut.empty() ? nullptr : raw_tlut.data(), tf_cap, te_cap, out_rgba.data());
            };
            const uint64_t jid = req.key;
            if (ai_upscale::submit_async(std::move(req))) {
              g_aiInflight.insert_or_assign(jid, AiInflight{key, {}, ckey, false});
              it->second.ai_state = 1u;
              ++g_aiRetriesThisFrame;
            }
          }
        }
      }
      if (out_key) *out_key = key;
      return it->second.handle;
    }
    // miss: decode one level to RGBA8 (palette formats through the TLUT bytes in use)
    static thread_local std::vector<uint8_t> decoded;
    const auto* tlut = tlut_bytes != 0u ? static_cast<const uint8_t*>(tlut_data) : nullptr;
    const auto cpu_decode = [&] {
      decoded.resize(size_t(width) * height * 4u);
      if (palette && tlut == nullptr) {
        decoded.clear();  // a CI texture without its palette cannot be decoded
      } else if (!ngx::decode_texture_rgba8(format, width, height, bytes, tsize, tlut, tlut_format, tlut_bytes / 2u,
                                            decoded.data())) {
        decoded.clear();
      }
    };
    // GPU decode (tex_gpu_decode.cpp): the texels go up raw and a compute pass writes the RGBA8 the CPU decoder
    // would; the CPU decodes when something here reads the RGBA8 (texture dump, lighting texture means).
    // Keep fast GPU decode enabled even when live AI is active: CPU decode, specular scan, and conditioning run
    // strictly on the background async AI worker thread (never stalling sagas-render on scene cuts).
    static const bool tex_dump_on = [] { const char* d = first_set(NIMBUS_DEVENV("GC_TEX_DUMP"), NIMBUS_DEVENV("SAGAS_TEX_DUMP")); return d != nullptr && *d != 0; }();
    const bool gpu_texdecode = tex_gpu_decode::enabled() && !tex_dump_on && !(lfx::any() && lfx::wants_tex_means());
    bool decodable;
    if (gpu_texdecode) {  // the compute pass takes whole-tile textures; anything else goes to the CPU decoder
      decoded.clear();
      const size_t need = ngx::tex_data_size(format, width, height);
      decodable = need != 0u && tsize >= need && !(palette && tlut == nullptr);
      // Short only by rows below the image in the last tile row (never read): the CPU decoder accepts it.
      if (!decodable) {
        cpu_decode();
        decodable = !decoded.empty();
      }
    } else {
      cpu_decode();
      decodable = !decoded.empty();
    }
    if (!decoded.empty()) sagas_texture_dump(address, format, width, height, bytes, tsize, has_tlut, tlut_data, tlut_available, decoded);
    TextureStyle textureStyle;
    if (!decoded.empty() && lfx::any() && lfx::wants_tex_means())
      textureStyle=lfx::note_texture(address, decoded, gc_texture_key(format,width,height,bytes,tsize,has_tlut,tlut_data,tlut_available));
    TextureHandle handle;
    std::string pending_pack;   // HD version decoding in the background: show the original meanwhile
    if (decodable && g_texturePackOn.load(std::memory_order_relaxed) &&
        (g_texturePack.scanned ? !g_texturePack.files.empty() : (!g_texturePackRootOverride.empty() || env2("GC_TEX_PACK", "SAGAS_TEX_PACK") != nullptr)))
      if (const auto* file = pack_file_for(gc_texture_key(format, width, height, bytes, tsize, has_tlut, tlut_data, tlut_available))) {
        handle = pack_texture_if_ready(*file);
        if (!handle) pending_pack = file->string();
      }
    const auto upload = [&](uint32_t fmt, const uint8_t* texels, size_t n, const char* label) {
      return new_static_texture_2d(width, height, 1, fmt, ArrayRef<uint8_t>{texels, n}, false, label);
    };
    // An HD replacement stands in for the original's upload; else the decoded texels (GPU decode, then the CPU),
    // else, for a direct format the decoder produced nothing for, the raw GX texels through aurora's converter.
    const bool raw_ok = !palette && (format <= 6u || format == 0xEu) && tsize >= gx_base_level_bytes(width, height, format);
    bool uploaded = static_cast<bool>(handle);
    if (!handle && decodable) {
      if (gpu_texdecode && decoded.empty()) handle = tex_gpu_decode::decode(format, width, height, bytes, tsize, tlut, tlut_format, tlut_bytes / 2u);
      if (!handle && decoded.empty()) cpu_decode();
      if (!handle && !decoded.empty()) handle = upload(GX_TF_RGBA8_PC, decoded.data(), decoded.size(), "GXCore texture");
      uploaded = true;
      g_textureCacheStats.ci_uploads += palette ? 1u : 0u;
    } else if (!handle && raw_ok) {
      handle = upload(format, bytes, tsize, "GXCore texture (raw)");
      uploaded = true;
      g_textureCacheStats.raw_fallback += 1u;
    }
    g_textureCacheStats.uploads += uploaded ? 1u : 0u;
    if(handle){
      const auto cost=calc_texture_size(handle->format,handle->size.width,handle->size.height,handle->mipCount);
      if(cost<=TextureCacheByteLimit){
        while(!g_textureCache.empty()&&(g_textureCache.size()>=TextureCacheEntryLimit||g_textureCacheStats.resident_bytes+cost>TextureCacheByteLimit)){
          auto victim=std::min_element(g_textureCache.begin(),g_textureCache.end(),[](const auto&a,const auto&b){return a.second.last_use<b.second.last_use;});
          g_textureCacheStats.resident_bytes-=victim->second.bytes;
          g_textureCache.erase(victim);++g_textureCacheStats.evictions;
        }
        uint8_t ai_st = 0u;
        const ai_upscale::AiMode cur_ai = ai_upscale::effective_mode();
        const uint64_t ai_cur_f = current_frame_id();
        const TextureSlotKey ai_skey{address, tsize, format, width, height, tlut_address};
        bool is_streaming_fmv = false;
        if (width >= 8u && height >= 8u) {
          if (g_aiSlotFrame.size() > 65536u) g_aiSlotFrame.clear();
          auto [sfit, inserted] = g_aiSlotFrame.emplace(ai_skey, AiSlotSeen{ai_cur_f, content_hash});
          if (!inserted) {
            is_streaming_fmv = (content_hash != sfit->second.content_hash &&
                                ai_cur_f > sfit->second.frame && (ai_cur_f - sfit->second.frame) <= 8u);
            sfit->second = AiSlotSeen{ai_cur_f, content_hash};
          }
        }
        if (is_streaming_fmv) ai_st = 2u;  // never retry streaming FMV frames via ai_state==0u on field 2
        const bool want_ai = cur_ai != ai_upscale::AiMode::Off && g_texturePack.files.empty() &&
                             pending_pack.empty() && !is_streaming_fmv && handle &&
                             handle->format == wgpu::TextureFormat::RGBA8Unorm &&
                             handle->size.width == width && handle->size.height == height &&
                             width >= 8u && height >= 8u &&
                             width <= ai_upscale::max_dim(cur_ai) && height <= ai_upscale::max_dim(cur_ai) &&
                             (uint64_t(width) * height) <= ai_upscale::max_pixels(cur_ai);
        if (out_key) *out_key = key;
        if (want_ai && !defer_dual_ia8) {
          const uint32_t fmt_id = gx_to_ai_format_id(format);
          const uint32_t bu = wrap_u <= 2u ? wrap_u : 0u;
          const uint32_t bv = wrap_v <= 2u ? wrap_v : 0u;
          const uint64_t ckey = ai_cache_key(cur_ai, content_hash, 0u, width, height, bu, bv, tex_ak_ov);
          if (auto hit = g_aiHashCache.find(ckey); hit != g_aiHashCache.end() && hit->second.hd) {
            hit->second.last_use = ++g_aiHashClock;
            handle = hit->second.hd;
            ai_st = 2u;
          } else {
            ai_upscale::AsyncRequest req{};
            req.mode = cur_ai;
            req.key = g_aiNextJobId++;
            req.tag = content_hash;
            req.width = width;
            req.height = height;
            req.format_id = fmt_id;
            req.alpha_kind_override = tex_ak_ov;
            req.border_u = bu;
            req.border_v = bv;
            if (!decoded.empty()) {
              req.rgba = decoded;
            } else {
              std::vector<uint8_t> raw_tex(bytes, bytes + tsize);
              std::vector<uint8_t> raw_tlut;
              if (tlut != nullptr && tlut_bytes != 0u) raw_tlut.assign(tlut, tlut + tlut_bytes);
              const uint32_t f_cap = format, w_cap = width, h_cap = height, tf_cap = tlut_format, te_cap = tlut_bytes / 2u;
              req.payload_bytes = raw_tex.size() + raw_tlut.size();
              req.decode_fn = [raw_tex = std::move(raw_tex), raw_tlut = std::move(raw_tlut), f_cap, w_cap, h_cap, tf_cap, te_cap](
                                  std::vector<uint8_t>& out_rgba, std::vector<uint8_t>&) -> bool {
                out_rgba.resize(size_t(w_cap) * h_cap * 4u);
                return ngx::decode_texture_rgba8(f_cap, w_cap, h_cap, raw_tex.data(), raw_tex.size(),
                                                 raw_tlut.empty() ? nullptr : raw_tlut.data(), tf_cap, te_cap, out_rgba.data());
              };
            }
            const uint64_t jid = req.key;
            if (ai_upscale::submit_async(std::move(req))) {
              g_aiInflight.insert_or_assign(jid, AiInflight{key, {}, ckey, false});
              ai_st = 1u;
            }
          }
        }
        const auto final_cost = calc_texture_size(handle->format, handle->size.width, handle->size.height, handle->mipCount);
        g_textureCache.emplace(key,CachedTexture{handle,final_cost,++g_textureCacheClock,pending_pack,textureStyle,ai_st});
        g_textureCacheStats.resident_bytes+=final_cost;
        {  // per-slot bound (see kTexSlotKeep)
          if (g_textureSlots.size() > 65536) g_textureSlots.clear();  // slot history only; the cache is unaffected
          auto& seen = g_textureSlots[TextureSlotKey{address, tsize, format, width, height, tlut_address}];
          seen.push_back(key);
          while (seen.size() > kTexSlotKeep) {
            const TextureKey old = seen.front(); seen.pop_front();
            if (old == key || std::find(seen.begin(), seen.end(), old) != seen.end()) continue;  // still recent
            if (auto o = g_textureCache.find(old); o != g_textureCache.end()) {
              g_textureCacheStats.resident_bytes -= o->second.bytes; g_textureCache.erase(o); ++g_textureCacheStats.evictions;
            }
          }
        }
        g_textureCacheStats.entries=g_textureCache.size();
      }
    }
    return TextureHandle{std::move(handle)};
  };
  const bool textured = plan.pipeline.shader.textured != 0u;
  BindGroupRef textureBindGroup{};
  // bind group entries, plus the textures and samplers they name, kept until the bind group exists
  static thread_local std::vector<WGPUBindGroupEntry> entries;
  static thread_local std::vector<TextureHandle> heldTextures;
  static thread_local std::vector<wgpu::Sampler> heldSamplers;
  // The texture bind group of the collected entries under `layout`.
  const auto texture_group = [&](const wgpu::BindGroupLayout& layout) {
    WGPUBindGroupDescriptor desc{};
    desc.label = {"GXCore texture bind group", WGPU_STRLEN};
    desc.layout = layout.Get();
    desc.entries = entries.data();
    desc.entryCount = entries.size();
    return bind_group_ref(desc);
  };
  entries.clear();
  heldTextures.clear();
  heldSamplers.clear();
  struct TexEntry {
    uint32_t binding = 0;
    WGPUSampler sampler = nullptr;
    WGPUTextureView textureView = nullptr;
  };
  // entries are hashed as bytes by bind_group_ref: build each one from zeroed storage
  const auto push_entry = [](const TexEntry& e) {
    WGPUBindGroupEntry z;
    std::memset(&z, 0, sizeof z);
    z.binding = e.binding;
    z.sampler = e.sampler;
    z.textureView = e.textureView;
    entries.push_back(z);
  };
  if (textured && plan.texmap_mask == 0u) {
    if (!plan.primary.valid) return true;  // the shader samples a texture the plan does not name: not drawable
    const int32_t primary_ak_ov = texmap_ak_override(plan.pipeline.shader.tev_valid != 0u ? 0xFFu : 0u);
    const TextureHandle tex = texture_for(plan.primary, plan.primary.sampler.host_address_u, plan.primary.sampler.host_address_v, false, nullptr, primary_ak_ov);
    if (!tex) return true;  // no texels (unresolved data, a CI texture without palette): not drawable
    heldSamplers.push_back(sampler_ref(sampler_from_plan(plan.primary.sampler)));
    push_entry(TexEntry{.binding = 0, .textureView = tex->sampleTextureView.Get()});
    push_entry(TexEntry{.binding = 1, .sampler = heldSamplers.back().Get()});
    textureBindGroup = texture_group(texture_bind_group_layout(1u));
  } else if (textured) {
    // several texmaps: texmap t at its own bindings with its own sampler; any texmap the mask names but the plan
    // cannot provide makes the whole draw undrawable
    // Detect GameCube dual-IA8 TLUT pairs (same texel address/dims/CI format, tlut_format==0 IA8, RG=lower tlut_addr, BA=higher tlut_addr)
    int8_t dual_partner[8] = {-1,-1,-1,-1,-1,-1,-1,-1};
    bool dual_is_rg[8] = {};
    for (uint32_t a = 0u; a < 8u; ++a) {
      if (!((plan.texmap_mask >> a) & 1u) || dual_partner[a] >= 0) continue;
      const auto& pa = plan.textures[a];
      if (!pa.valid || !core::is_ci_format(pa.format) || !pa.has_tlut || pa.tlut_format != 0u) continue;
      for (uint32_t b = a + 1u; b < 8u; ++b) {
        if (!((plan.texmap_mask >> b) & 1u) || dual_partner[b] >= 0) continue;
        const auto& pb = plan.textures[b];
        if (!pb.valid || pb.address != pa.address || pb.format != pa.format || pb.width != pa.width ||
            pb.height != pa.height || !pb.has_tlut || pb.tlut_format != 0u || pb.tlut_address == pa.tlut_address) continue;
        dual_partner[a] = int8_t(b); dual_partner[b] = int8_t(a);
        if (pa.tlut_address < pb.tlut_address) { dual_is_rg[a] = true; dual_is_rg[b] = false; }
        else { dual_is_rg[a] = false; dual_is_rg[b] = true; }
        break;
      }
    }
    TextureKey slot_keys[8]{};
    TextureHandle slot_tex[8]{};
    int32_t slot_ak_ov[8]{};
    for (uint32_t rest = plan.texmap_mask & 0xFFu; rest != 0u; rest &= rest - 1u) {
      const auto t = static_cast<uint32_t>(std::countr_zero(rest));
      if (dual_partner[t] >= 0) {
        const uint32_t ba_tm = dual_is_rg[t] ? uint32_t(dual_partner[t]) : t;
        slot_ak_ov[t] = texmap_ak_override(ba_tm, /*want_intensity_as_alpha=*/true);
      } else {
        slot_ak_ov[t] = texmap_ak_override(t);
      }
    }
    bool ok = true;
    for (uint32_t rest = plan.texmap_mask & 0xFFu; rest != 0u; rest &= rest - 1u) {
      const auto t = static_cast<uint32_t>(std::countr_zero(rest));
      const core::PlanTexture& pt = plan.textures[t];
      const bool is_dual = dual_partner[t] >= 0;
      TextureHandle tex = pt.valid ? texture_for(pt, plan.samplers[t].host_address_u, plan.samplers[t].host_address_v, is_dual, &slot_keys[t], slot_ak_ov[t]) : TextureHandle{};
      if (!tex) {
        ok = false;
        break;
      }
      slot_tex[t] = tex;
      heldTextures.push_back(std::move(tex));
      heldSamplers.push_back(sampler_ref(sampler_from_plan(plan.samplers[t])));
      {
        const uint32_t binding = core::texmap_texture_binding(plan.texmap_mask, t);
        push_entry(TexEntry{.binding = binding, .textureView = heldTextures.back()->sampleTextureView.Get()});
        push_entry(TexEntry{.binding = binding + 1u, .sampler = heldSamplers.back().Get()});
      }
    }
    // Enqueue / instant-hit any detected dual-IA8 pair jointly as ONE true RGBA8 AI upscale!
    const ai_upscale::AiMode cur_ai_dual = ai_upscale::effective_mode();
    if (ok && cur_ai_dual != ai_upscale::AiMode::Off && g_texturePack.files.empty()) {
      for (uint32_t a = 0u; a < 8u; ++a) {
        if (!dual_is_rg[a] || dual_partner[a] < 0) continue;
        const uint32_t b = uint32_t(dual_partner[a]);
        auto it_rg = g_textureCache.find(slot_keys[a]);
        auto it_ba = g_textureCache.find(slot_keys[b]);
        if (it_rg == g_textureCache.end() || it_ba == g_textureCache.end()) continue;
        if (it_rg->second.ai_state != 0u || it_ba->second.ai_state != 0u) continue;
        const auto& pt = plan.textures[a];
        const auto& pt_b = plan.textures[b];
        if (pt.width < 8u || pt.height < 8u || pt.width > ai_upscale::max_dim(cur_ai_dual) || pt.height > ai_upscale::max_dim(cur_ai_dual) ||
            (uint64_t(pt.width) * pt.height) > ai_upscale::max_pixels(cur_ai_dual)) continue;
        if (!slot_tex[a] || !slot_tex[b] || slot_tex[a]->size.width != pt.width || slot_tex[b]->size.width != pt.width) continue;
        const uint32_t fmt_id = gx_to_ai_format_id(pt.format);
        const uint32_t bu = plan.samplers[a].host_address_u <= 2u ? plan.samplers[a].host_address_u : 0u;
        const uint32_t bv = plan.samplers[a].host_address_v <= 2u ? plan.samplers[a].host_address_v : 0u;
        const int32_t ak_ov = slot_ak_ov[a];
        const uint64_t ckey = ai_cache_key(cur_ai_dual, slot_keys[a].content_hash, slot_keys[b].content_hash, pt.width, pt.height, bu, bv, ak_ov);
        if (auto hit = g_aiHashCache.find(ckey); hit != g_aiHashCache.end() && hit->second.hd && hit->second.partner_hd) {
          hit->second.last_use = ++g_aiHashClock;
          const auto c0 = calc_texture_size(hit->second.hd->format, hit->second.hd->size.width, hit->second.hd->size.height, hit->second.hd->mipCount);
          const auto c1 = calc_texture_size(hit->second.partner_hd->format, hit->second.partner_hd->size.width, hit->second.partner_hd->size.height, hit->second.partner_hd->mipCount);
          g_textureCacheStats.resident_bytes = g_textureCacheStats.resident_bytes - it_rg->second.bytes + c0;
          it_rg->second.handle = hit->second.hd; it_rg->second.bytes = c0; it_rg->second.ai_state = 2u;
          g_textureCacheStats.resident_bytes = g_textureCacheStats.resident_bytes - it_ba->second.bytes + c1;
          it_ba->second.handle = hit->second.partner_hd; it_ba->second.bytes = c1; it_ba->second.ai_state = 2u;
        } else if (pt.data && pt.tlut_data && pt_b.data && pt_b.tlut_data) {
          const uint32_t ts_a = std::min(pt.size, pt.available);
          const uint32_t ts_b = std::min(pt_b.size, pt_b.available);
          const uint32_t tl_a = std::min(pt.tlut_entries * 2u, pt.tlut_available);
          const uint32_t tl_b = std::min(pt_b.tlut_entries * 2u, pt_b.tlut_available);
          std::vector<uint8_t> raw_a(static_cast<const uint8_t*>(pt.data), static_cast<const uint8_t*>(pt.data) + ts_a);
          std::vector<uint8_t> raw_b(static_cast<const uint8_t*>(pt_b.data), static_cast<const uint8_t*>(pt_b.data) + ts_b);
          std::vector<uint8_t> tlut_a(static_cast<const uint8_t*>(pt.tlut_data), static_cast<const uint8_t*>(pt.tlut_data) + tl_a);
          std::vector<uint8_t> tlut_b(static_cast<const uint8_t*>(pt_b.tlut_data), static_cast<const uint8_t*>(pt_b.tlut_data) + tl_b);
          const uint32_t fa = pt.format, fb = pt_b.format, wa = pt.width, ha = pt.height, wb = pt_b.width, hb = pt_b.height;
          const uint32_t tfa = pt.tlut_format, tfb = pt_b.tlut_format, tea = tl_a / 2u, teb = tl_b / 2u;
          ai_upscale::AsyncRequest req{};
          req.mode = cur_ai_dual;
          req.key = g_aiNextJobId++;
          req.tag = slot_keys[a].content_hash;
          req.width = pt.width; req.height = pt.height;
          req.format_id = fmt_id;
          req.alpha_kind_override = ak_ov;
          req.border_u = bu; req.border_v = bv;
          req.is_dual_ia8 = true;
          req.payload_bytes = raw_a.size() + raw_b.size() + tlut_a.size() + tlut_b.size();
          req.decode_fn = [raw_a = std::move(raw_a), raw_b = std::move(raw_b),
                           tlut_a = std::move(tlut_a), tlut_b = std::move(tlut_b),
                           fa, fb, wa, ha, wb, hb, tfa, tfb, tea, teb](
                              std::vector<uint8_t>& out_rg, std::vector<uint8_t>& out_ba) -> bool {
            out_rg.resize(size_t(wa) * ha * 4u);
            out_ba.resize(size_t(wb) * hb * 4u);
            return ngx::decode_texture_rgba8(fa, wa, ha, raw_a.data(), raw_a.size(), tlut_a.data(), tfa, tea, out_rg.data()) &&
                   ngx::decode_texture_rgba8(fb, wb, hb, raw_b.data(), raw_b.size(), tlut_b.data(), tfb, teb, out_ba.data());
          };
          const uint64_t jid = req.key;
          if (ai_upscale::submit_async(std::move(req))) {
            g_aiInflight.insert_or_assign(jid, AiInflight{slot_keys[a], slot_keys[b], ckey, true});
            it_rg->second.ai_state = 1u;
            it_ba->second.ai_state = 1u;
          }
        }
      }
    }
    if (!ok) return true;
    textureBindGroup = texture_group(texture_bind_group_layout(core::texture_layout_mask(plan.texmap_mask)));
  }
  // Lighting FX tag byte (0 when NIMBUS_LFX_* are unset: the key is the plan's own).
  lfx::DrawFx dfx;
  if (lfx::any()) lfx::on_draw(plan, &dfx);
  // SAGAS_VIEWPORT_TRACE=A-B (diagnostic): the viewport of every draw whose viewport differs from the previous draw's,
  // for pictures A..B: finds field jitter that the plan.cpp de-jitter rule does not see (Budokai 1 select screen, 2026-10-31).
  {
    static const auto vt = [] { unsigned long long a = 0, b = 0; const char* e = NIMBUS_DEVENV("SAGAS_VIEWPORT_TRACE"); if (e && std::sscanf(e, "%llu-%llu", &a, &b) == 2) return std::pair<unsigned long long, unsigned long long>{a, b}; return std::pair<unsigned long long, unsigned long long>{0ull, 0ull}; }();
    if (vt.second != 0ull && g_displayCopies >= vt.first && g_displayCopies <= vt.second && plan.viewport_valid) {
      static float last[6] = {-1.f, -1.f, -1.f, -1.f, -1.f, -1.f};
      if (std::memcmp(last, plan.viewport, sizeof last) != 0) {
        std::memcpy(last, plan.viewport, sizeof last);
        std::fprintf(stderr, "[vp] picture %llu: wd %.2f ht %.2f xOrig %.3f yOrig %.3f offset %.0f,%.0f scissor %u\n", (unsigned long long)g_displayCopies,
                     plan.viewport[0], plan.viewport[1], plan.viewport[3], plan.viewport[4], plan.viewport_offset[0], plan.viewport_offset[1], unsigned(plan.scissor_valid));
      }
    }
  }
  static thread_local core::PipelineKey lfx_key;  // filled only for tagged draws (no per-draw key copy when off)
  const bool fx_tagged = dfx.lfx != 0u || dfx.wfx != 0u || dfx.override_afx;
  if (fx_tagged) {
    lfx_key = plan.pipeline;
    if (dfx.override_afx) lfx_key.shader.litchan[1].cel = dfx.afx;
    lfx_key.shader.litchan[2].cel = dfx.lfx;
    lfx_key.shader.litchan[3].cel = dfx.wfx;
    if (lfx_key.shader.litchan[0].cel && !(dfx.wfx & 0x80u))
      lfx_key.shader.litchan[3].cel &= uint8_t(~0x77u); // retain fog bands, exclude sky/water varying families
  }
  const core::PipelineKey& draw_key = fx_tagged ? lfx_key : plan.pipeline;
  vtx_reuse_note(plan);   // GC_VTX_REUSE_STATS=1: how much vertex data repeats frame to frame (static-mesh cache potential)
  // The lighting / world effects read decoded vertices on the CPU: while they are on, the decode thread keeps decoding.
  core::gpu_decode_set_block(core::kGpuDecodeBlockEffects, lfx::env().afx || lfx::env().kilight || lfx::env().lines || lfx::env().impact || lfx::env().shadows || lfx::env().wfx || lfx::env().stats || lfx::env().wfx_stats);
  // vertices once per plan (every scissor rectangle draws the same range)
  Range vertRange{};
  uint32_t decodeBlock = UINT32_MAX;  // the plan's GPU decode block (gpu_decode::submit), for its index entry
  if (plan.gpu_decode && plan.gpu_decode->stride == plan.vertex_stride) {
    // GPU vertex decode: reserve the range, copy only the vertices the CPU filled (the gaps between the GPU jobs), and
    // let the compute pass before this render pass write the rest.
    uint8_t* dst = nullptr;
    vertRange = reserve_verts_raw(vertexBytes, 4, &dst);
    const auto* src = reinterpret_cast<const uint8_t*>(plan.vertices.data());
    const size_t stride = plan.vertex_stride;
    const auto& cpu = plan.gpu_decode->cpu_ranges;
    if (plan.gpu_decode->cpu_ranges_valid)  // the decode thread's list of the CPU-filled ranges
      for (size_t i = 0; i + 1 < cpu.size(); i += 2)
        std::memcpy(dst + size_t(cpu[i]) * stride, src + size_t(cpu[i]) * stride, size_t(cpu[i + 1]) * stride);
    const auto& jobs = plan.gpu_decode->jobs;
    uint32_t cursor = 0;
    for (size_t j = 0; !plan.gpu_decode->cpu_ranges_valid && j + core::kGpuJobWords <= jobs.size(); j += core::kGpuJobWords) {
      const uint32_t first = jobs[j + 6], count = jobs[j + 1];
      if (first > cursor) std::memcpy(dst + cursor * stride, src + cursor * stride, size_t(first - cursor) * stride);
      cursor = first + count;
    }
    if (!plan.gpu_decode->cpu_ranges_valid && size_t(cursor) * stride < vertexBytes)
      std::memcpy(dst + cursor * stride, src + cursor * stride, vertexBytes - size_t(cursor) * stride);
    decodeBlock = gpu_decode::submit(*plan.gpu_decode, vertRange.offset);
  } else {
    vertRange = push_verts(reinterpret_cast<const uint8_t*>(plan.vertices.data()), vertexBytes, 4);
  }
  // GPU index generation: the index pass writes the indices of the plan's GPU pieces (the decode thread left their
  // room unwritten); this thread copies only the CPU's. A plan whose block was not recorded gets them filled here.
  const core::GpuDecodeBatch* gi =
      plan.gpu_decode && !plan.gpu_decode->index_jobs.empty() ? plan.gpu_decode.get() : nullptr;
  const uint16_t* indexSrc = plan.indices.data();
  if (gi != nullptr && decodeBlock == UINT32_MAX) {
    static thread_local core::PlanIndices filled;
    filled.assign(plan.indices.begin(), plan.indices.end());
    core::gpu_index_emulate(*gi, filled.data());
    indexSrc = filled.data();
    gi = nullptr;
  }
  GpuIndexMerge gpuIdx{};
  if (gi != nullptr) {
    gpuIdx.cpu = gi->index_cpu_valid ? gi->index_cpu.data() : nullptr;
    gpuIdx.cpuWords = gi->index_cpu_valid ? gi->index_cpu.size() : 0u;
    gpuIdx.block = decodeBlock;
    uint64_t cpu = plan.indices.size();
    if (gi->index_cpu_valid) {
      cpu = 0;
      for (size_t i = 1; i < gi->index_cpu.size(); i += 2) cpu += gi->index_cpu[i];
    }
    g_gpuIndexStats.plans++;
    g_gpuIndexStats.indices += plan.indices.size() - cpu;
    g_gpuIndexStats.copied += cpu;
    g_gpuIndexStats.tick();
  }
  Range idxRange{};
  bool indices_pushed=false;
  // matrix palette for PNMTXIDX draws: the constants and the palette slots (64 rows each) as one uniform block
  const bool largeUniform = plan.pipeline.shader.litchan[0].matrix_palette == 2 && !plan.palette_rows.empty();
  Range uniformRange{};
  if (largeUniform) {
    static thread_local std::vector<uint8_t> block;
    const size_t rows = std::min<size_t>(plan.palette_rows.size() * sizeof(float), LargeUniformSize - sizeof(plan.constants));
    block.resize(sizeof(plan.constants) + rows);
    std::memcpy(block.data(), &plan.constants, sizeof(plan.constants));
    std::memcpy(block.data() + sizeof(plan.constants), plan.palette_rows.data(), rows);
    uniformRange = push_uniform(block.data(), block.size());
  } else {
    // only the bytes this pipeline's vertex shader reads are copied (the rest of the range is never read)
    uint32_t readEnd = 0, skipBegin = 0, skipEnd = 0;
    core::vertex_uniform_reads(draw_key.shader, &readEnd, &skipBegin, &skipEnd);
    const auto* vertex_block = reinterpret_cast<const uint8_t*>(&plan.constants);
    uniformRange = push_uniform_reads(vertex_block, sizeof(plan.constants), readEnd, skipBegin, skipEnd);
  }
  const bool tev = plan.pipeline.shader.tev_valid != 0u;
  Range pixelUniformRange{};
  if (tev && fx_tagged && dfx.pc) {  // lighting/world FX data in fields the game's shaders never read
    core::PixelShaderConstants pc = plan.pixel_constants;
    pc.alpha_ref[2] = dfx.alpha_ref_z;
    pc.fogcolor[3] = static_cast<int32_t>(std::fmod(dfx.time, 3600.f) * 1000.f);  // .w unused (fog rgb only)
    if (dfx.haze) {  // the painted haze rows (the draw's shader reads them: litchan[2].cel 0x20)
      lfx::haze_params(pc.haze);
      lfx::haze_color(pc.hazecol);
      pc.hazecol[3] = 1.f / float(std::max(get_render_target_size().y, 1u));
    }
    pixelUniformRange = push_uniform(reinterpret_cast<const uint8_t*>(&pc), sizeof(pc));
  } else if (tev) {
    const auto* pixel_block = reinterpret_cast<const uint8_t*>(&plan.pixel_constants);
    pixelUniformRange = push_uniform(pixel_block, sizeof(plan.pixel_constants));
  }
  const uint32_t msaaSamples = get_sample_count();
  const bool ordered = core::pixels::ordered(draw_key, webgpu::g_graphicsConfig.dualSourceBlending);
  const unsigned scale = [&]() -> unsigned {
    if (!ordered && plan.field_mask == 3u) return 0;
    const auto size = get_render_target_size();
    const unsigned factor = size.x / 640u;
    return factor <= 31 && size.x == factor*640u && size.y == factor*528u ? factor : 0u;
  }();
  const bool shaderMask = plan.field_mask != 3u && scale;
  uint32_t layoutFlags = plan.compact_vertices ? 1u : 0u;
  if (shaderMask)
    layoutFlags |= uint32_t(plan.field_mask) << kFieldMaskShift | scale << kFieldScaleShift;

  // Only independent sprites may share a snapshot. For general meshes a later
  // triangle in the same indexed draw can read a pixel the preceding one wrote.
  uint32_t priorChunk = 0;
  PriorBounds priorBounds{};
  if (ordered) {
    priorChunk = 3;
    if (!tev && draw_key.shader.use_dst_alpha)
      pixelUniformRange = push_uniform(reinterpret_cast<const uint8_t*>(&plan.pixel_constants.alpha_ref[3]), 4);
    if (scale && !fx_tagged && core::pixels::sprites(plan, scale)) {
      const core::pixels::Region clip{0, 0, 640u * scale, 528u * scale};
      core::pixels::Region dirty{};
      bool independent = true, rectangles = true;
      for (size_t at = 0; at + 2 < plan.indices.size();) {
        unsigned count = 3;
        const auto area = core::pixels::spriteRegion(plan, at, scale, clip, count, msaaSamples > 1);
        rectangles &= count == 6;
        if (!area.empty()) {
          if (dirty.empty()) dirty = area;
          else {
            independent &= !dirty.overlaps(area);
            dirty.include(area);
          }
        }
        at += count;
      }
      if (!dirty.empty()) {
        priorBounds = {uint16_t(dirty.x0), uint16_t(dirty.y0), uint16_t(dirty.x1), uint16_t(dirty.y1)};
        if (independent) priorChunk = uint32_t(plan.indices.size());
        else if (rectangles) priorChunk = 6;
      }
    }
  }
  // Record the draw (once, or once per scissor rectangle); merged into the previous gxcore draw when it can be.
  const auto emit = [&]() {
    const auto indexCount = static_cast<uint32_t>(plan.indices.size());
    PlanDrawCmd data{};
    data.pipeline = draw_pipeline(draw_key, msaaSamples, layoutFlags);
    if (dfx.mask_role && lfx::collecting_style_masks() && !is_offscreen()) {
      const auto role = uint32_t(dfx.mask_role);
      data.stylePipeline = draw_pipeline(draw_key, msaaSamples, layoutFlags | (role << kStyleMaskShift) | (role==7u?kStyleSurfaceTarget:0u));
    }
    data.styleRole=dfx.mask_role;
    data.vertexStride = plan.vertex_stride;
    data.indexCount = indexCount;
    data.vertRange = vertRange;
    data.uniformRange = uniformRange;
    data.pixelUniformRange = pixelUniformRange;
    data.textureBindGroup = textureBindGroup;
    data.tev = tev;
    data.priorChunk = priorChunk;
    data.priorBounds = priorBounds;
    data.largeUniform=largeUniform;
    if(!plan.subdraws.empty()){  // matrix palette: one DrawIndexed per slot range (firstInstance = slot)
      SubDraw subs[core::kMatrixPaletteSlots*2];uint32_t n=0;
      for(const auto& sd:plan.subdraws){if(n==std::size(subs))break;subs[n++]={sd.index_first,sd.index_count,sd.slot};}
      data.subFirst=push_subdraws(subs,n);data.subCount=data.subFirst==UINT32_MAX?0u:n;
    }
    if(!priorChunk && plan.field_mask == 3u && scissor_count<=1u && merge_draw_command(data,indexSrc,plan.indices.size(),gi!=nullptr?&gpuIdx:nullptr))return;
    if(!indices_pushed){
      if (gi != nullptr) {
        uint8_t* dst = nullptr;
        idxRange = reserve_indices_raw(plan.indices.size() * sizeof(uint16_t), 4, &dst);
        copy_cpu_indices(reinterpret_cast<uint16_t*>(dst), indexSrc, plan.indices.size(), gpuIdx, 0u);
        add_gpu_index(decodeBlock, idxRange.offset / 2u, static_cast<uint32_t>(plan.indices.size()), 0u);
      } else {
        const auto* index_bytes = reinterpret_cast<const uint8_t*>(indexSrc);
        idxRange = push_indices(index_bytes, plan.indices.size() * sizeof(uint16_t), 4);
      }
      indices_pushed=true;
    }
    data.idxRange=idxRange;
    record_gxcore_draw(data);
  };

  // SAGAS_GPU_PROF=2: this draw's early-Z / fill traits on the current pass (alpha test as tev.cpp emits it: the
  // discard folds away only when the comparison is constant-true).
  if (pass_diagnostics()) {
    const auto& k = draw_key.shader;
    uint32_t traits = 0;
    if (k.tev_valid != 0u) {
      const bool t0 = k.alpha_comp0 == 7u, f0 = k.alpha_comp0 == 0u, t1 = k.alpha_comp1 == 7u, f1 = k.alpha_comp1 == 0u;
      const bool always = k.alpha_logic == 0u ? (t0 && t1)
                          : k.alpha_logic == 1u ? (t0 || t1)
                          : k.alpha_logic == 2u ? ((t0 && f1) || (f0 && t1))
                                                : ((t0 && t1) || (f0 && f1));
      if (!always) traits |= DrawTraitAlphaTest;
    }
    if (k.per_pixel_depth != 0u) traits |= DrawTraitDepthOut;
    if (draw_key.blend_enable != 0u) traits |= DrawTraitBlend;
    if (draw_key.depth_test != 0u && draw_key.depth_update != 0u) traits |= DrawTraitDepthWrite;
    if (draw_key.depth_test == 0u) traits |= DrawTraitNoDepthTest;
    if (draw_key.color_update == 0u && draw_key.alpha_update == 0u) traits |= DrawTraitNoColor;
    note_draw_traits(traits);
  }
  if (plan.field_mask != 3u && !shaderMask) {
    // An irregular render target cannot derive the native row from an
    // integer scale. Preserve the scissor mapping for this case.
    const gfx::ClipRect saved = gx::g_gxState.logicalScissor;
    const int parity = plan.field_mask == 1u ? 1 : 0;
    const auto field = [&](int left, int top, int right, int bottom) {
      top = std::max(0, top);
      bottom = std::min(528, bottom);
      if ((top & 1) != parity) ++top;
      if (left >= right) return;
      for (int y = top; y < bottom; y += 2) {
        gx::set_logical_scissor(gfx::ClipRect{left, y, right - left, 1});
        emit();
      }
    };
    if (!scissor_count) field(0, 0, 640, 528);
    for (uint32_t i = 0; i < scissor_count; ++i) {
      const auto& r = plan.scissor_rects[i];
      field(r.x0, r.y0, r.x1, r.y1);
    }
    gx::set_logical_scissor(saved);
  } else if (scissor_count <= 1u) {
    emit();
  } else {
    for (uint32_t i = 0; i < scissor_count; ++i) {
      const core::PlanScissorRect& r = plan.scissor_rects[i];
      gx::set_logical_scissor(gfx::ClipRect{r.x0, r.y0, std::max(r.x1 - r.x0, 0), std::max(r.y1 - r.y0, 0)});
      emit();
    }
  }
  return true;
}

LogicalView save_logical_view() noexcept {
  const auto& g = gx::g_gxState;
  const auto vp = [](const gfx::Viewport& v) { return std::array<float, 6>{v.left, v.top, v.width, v.height, v.znear, v.zfar}; };
  LogicalView out{};
  const auto lv = vp(g.logicalViewport), rv = vp(g.renderViewport);
  std::copy(lv.begin(), lv.end(), out.viewport);
  std::copy(rv.begin(), rv.end(), out.render_viewport);
  out.scissor[0] = g.logicalScissor.x; out.scissor[1] = g.logicalScissor.y;
  out.scissor[2] = g.logicalScissor.width; out.scissor[3] = g.logicalScissor.height;
  out.render_scissor[0] = g.renderScissor.x; out.render_scissor[1] = g.renderScissor.y;
  out.render_scissor[2] = g.renderScissor.width; out.render_scissor[3] = g.renderScissor.height;
  return out;
}
void restore_logical_view(const LogicalView& view) noexcept {
  // Only the state, no call into the frame machinery (no frame is open here); the next frame's begin takes the viewport
  // and scissor from it.
  auto& g = gx::g_gxState;
  const auto& v = view.viewport;
  const auto& r = view.render_viewport;
  g.logicalViewport = gfx::Viewport{v[0], v[1], v[2], v[3], v[4], v[5]};
  g.renderViewport = gfx::Viewport{r[0], r[1], r[2], r[3], r[4], r[5]};
  g.logicalScissor = gfx::ClipRect{view.scissor[0], view.scissor[1], view.scissor[2], view.scissor[3]};
  g.renderScissor = gfx::ClipRect{view.render_scissor[0], view.render_scissor[1], view.render_scissor[2], view.render_scissor[3]};
}


void release_device_resources() {
  // These caches are indexed by draw state. Layouts and texture handles from
  // the previous device cannot be reused even if a new draw has the same key.
  reset_pass_bindings();
  drop_cached_textures();
  g_copyStats.clear();
  g_packPreloaded.clear();
  g_texturePack = TexturePack{};
  g_texturePackRootOverride.clear();
  g_preload = PackPreload{};
  g_textureCacheStats = {};
  {
    std::lock_guard lock(g_post_mutex);
    g_post.reset();
  }
  {
    std::lock_guard lock(g_pipelineLayoutMutex);
    g_pipelineLayouts.clear();
    if (g_copyStatsOn && g_priorCopies) {
      std::fprintf(stderr, "[gx] prior color: %llu copies, %llu pixels\n",
                   (unsigned long long)g_priorCopies, (unsigned long long)g_priorPixels);
      g_priorCopies = g_priorPixels = 0;
    }
    g_priorGroup = {};
    g_priorTexture = {};
    g_priorUniform = {};
    g_priorSamples = {};
    g_priorLayouts.fill({});
  }
  {
    std::lock_guard lock(g_texLayoutMutex);
    for (auto& ready : g_texLayoutMade) ready.store(false, std::memory_order_release);
    g_texLayouts.fill({});
  }
}

} // namespace aurora::gfx::gxcore
