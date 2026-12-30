// Live Real-Time AI Texture Upscaling Dispatcher (APIS Scout V2.1 / APIS Worker V2)
#pragma once

#include <cstddef>
#include <cstdint>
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

// Real-time frame budget and texture size bounds per model.
uint32_t frame_budget(AiMode m);
uint32_t max_dim(AiMode m);
uint64_t max_pixels(AiMode m);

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
// Direct view-level encode for non-GC consoles (PSP gecore / PS2 gscore) under the shared upscaler lock.
// Applies the specular/matte-alpha guard to BOTH Scout V2.1 and Worker V2 when src_rgba_opt is provided.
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
