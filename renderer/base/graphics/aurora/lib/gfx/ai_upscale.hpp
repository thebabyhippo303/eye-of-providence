// Live Real-Time Asynchronous AI Texture Upscaling Dispatcher (APIS Scout V2.1 / APIS Worker V2)
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>
#include <webgpu/webgpu_cpp.h>

#include "scout_v21_upscaler.hpp"
#include "texture.hpp"
#include "worker_v2_rt.hpp"

namespace aurora::gfx::ai_upscale {

enum class AiMode : uint8_t {
  Off = 0,
  Scout = 1,
  Worker = 2,
};

// User-requested AI mode (default Off). Never auto-enabled.
AiMode mode();
// Set requested AI mode. Returns false if unavailable or locked off by an HD texture pack.
// Automatically cancels stale queued jobs and warms the secondary compute device off-thread.
bool set_mode(AiMode m);
// Effective active mode (always Off whenever an HD texture pack is loaded).
AiMode effective_mode();
bool is_active();

// True if weights are compiled in or readable on disk for this mode (Off is always available).
bool available(AiMode m);
const char* mode_name(AiMode m);

// HD texture pack lock: whenever true, effective_mode() is forced Off and neither AI model can activate.
bool hd_pack_loaded();
void set_hd_pack_loaded(bool loaded);

// Real-time frame upload budget, texture size bounds, and cache byte caps per model/platform.
uint32_t frame_budget(AiMode m);
uint32_t max_dim(AiMode m);
uint64_t max_pixels(AiMode m);
uint64_t hash_cache_byte_limit();

// Monotonic generation bumped on every mode change, HD-pack lock, or cancel_all().
uint64_t current_generation();
// Non-blocking cancellation: bumps generation and drops queued/completed work immediately.
void cancel_all();
// Spawn the background async compute worker and compile pipelines/upload weights off the render thread.
void warm_async(AiMode m);

// Console-agnostic non-blocking background upscale request (zero render-thread or main-encoder work).
struct AsyncRequest {
  AiMode mode = AiMode::Off;
  uint64_t key = 0;                  // caller cache/job identifier (returned unchanged in AsyncResult)
  uint64_t tag = 0;                  // optional caller metadata (e.g. texture hash)
  uint64_t generation = 0;           // 0 = auto-stamp current_generation() on submit
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t format_id = 18;           // canonical codec ID (0..17, 18 fallback)
  int32_t alpha_kind_override = -1;  // -1 = auto (+ specular/matte-alpha guard), 0..5 = explicit
  uint32_t border_u = 0;
  uint32_t border_v = 0;
  bool is_dual_ia8 = false;
  std::vector<uint8_t> rgba;         // 1x RGBA8 pixels (may be empty if decode_fn populates it)
  std::vector<uint8_t> partner_rgba; // Dual-IA8 BA 1x RGBA8 (may be empty if decode_fn populates it)
  size_t payload_bytes = 0;          // encoded/raw bytes captured inside decode_fn (counted against pending byte cap)
  // Optional decoder executed strictly on the background worker thread (never on the render thread).
  // Capture owned data by value only; return false to skip/cancel.
  std::function<bool(std::vector<uint8_t>& out_rgba, std::vector<uint8_t>& out_partner_rgba)> decode_fn;
};

struct AsyncResult {
  AiMode mode = AiMode::Off;
  uint64_t key = 0;
  uint64_t tag = 0;
  uint64_t generation = 0;
  uint32_t width_4x = 0;
  uint32_t height_4x = 0;
  bool is_dual_ia8 = false;
  bool ok = false;                   // false = decode/upscale failed (caller clears pending state)
  std::vector<uint8_t> rgba_4x;
  std::vector<uint8_t> partner_rgba_4x;
};

// Enqueue work for the dedicated background compute thread (secondary wgpu::Device/Queue).
// Never blocks. Returns false if inactive, HD pack loaded, mode mismatch, or queue is full.
bool submit_async(AsyncRequest req);

// Pop completed 4x RGBA8 results matching current_generation() (stale results are silently dropped).
// Always pops at least 1 item if non-empty so a single oversized 4x texture never blocks the queue.
size_t poll_completed(std::vector<AsyncResult>& out, size_t max_items = 2,
                      size_t max_bytes = 4u * 1024u * 1024u);

// Legacy inline encoder entry points kept temporarily for smooth cross-console migration (no-op once callers migrate).
struct Job {
  AiMode mode = AiMode::Off;
  TextureHandle src;
  TextureHandle dst;
  TextureHandle src_partner;
  TextureHandle dst_partner;
  scout_v21::UpscaleParams params;
  worker_v2_rt::CondFeatures worker_cond;
};

void encode_jobs(const wgpu::CommandEncoder& enc, const std::vector<Job>& jobs);
bool encode_one_view(const wgpu::CommandEncoder& enc, const wgpu::TextureView& src_view,
                     const wgpu::TextureView& dst_view_4x, const uint8_t* src_rgba_opt,
                     const scout_v21::UpscaleParams& params, AiMode mode_override = AiMode::Off);
void release_shared_upscalers();

// Build-time embedded weights hooks (defined in generated eop_ai_weights_embed.cpp).
const uint8_t* embedded_scout_weights_data();
size_t embedded_scout_weights_size();
const uint8_t* embedded_worker_weights_data();
size_t embedded_worker_weights_size();

}  // namespace aurora::gfx::ai_upscale
