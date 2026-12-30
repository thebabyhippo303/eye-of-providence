// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// gscore: PS2 Graphics Synthesizer renderer (lane GS, Nimbus 1.8). Draws immutable per-frame NGSF packets (raster_frame.h)
// with WebGPU on one thread (the GX thread in the live renderer, the main thread in tools). Device and queue are passed in.
// Mirrors gecore (graphics/gecore): nothing here feeds back into guest state; REPEAT frames keep the previous picture.
//
// Paths (GsRenderOptions::path):
//   Hw    - (default, step 3) WebGPU targets keyed (FBP, PSM, FBW) at internal scale 1..8, WGSL uber shader, fixed-function blends where
//           the blend unit can express the GS equation, read-modify-write otherwise, GPU local-memory copy for reinterpretation (src/gs_hw.*).
//           exact = every blended draw through the integer RMW path (oracle gate: identical to the soft path where interpolation allows).
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>
#include <webgpu/webgpu_cpp.h>
#include "gscore/gs_boot.hpp"
#include "gscore/gs_core.hpp"
#include "gscore/raster_frame.h"

namespace nimbus::gscore {

// Texture replacement hook (KEYS-V2: tex1_{W}x{H}_{xxh64 texels}[_{xxh64 clut}]_{psm}). Same contract as gecore's resolver.
struct GsReplacement { const uint8_t* rgba = nullptr; unsigned w = 0, h = 0; unsigned levels = 1; bool pending = false; };
using GsTextureResolver = bool (*)(void* user, const char* key, unsigned tier, GsReplacement* out);
// 2.2 (the GvsG standard): one finished image of a compressed pack (gecore/ge_pack_blocks.hpp DDS: format = its DXGI number,
// blocks = the whole level chain). w / h: logical (key size x tier); alpha_min / alpha_max: of the decoded texels of every level.
struct GsPackImage { const uint8_t* blocks = nullptr; uint64_t block_bytes = 0; unsigned w = 0, h = 0, physical_w = 0, physical_h = 0, levels = 0, format = 0, alpha_max = 255, alpha_min = 0, ps2_flags = 0; bool alpha_exact = false;   /* alpha_min / alpha_max are the BAKED texels' (before compression), from the pack's bake table */ };

enum class GsPath : uint8_t { Soft = 0, Hw = 1 };

// Live real-time AI upscaler callback (Scout V2.1 / Worker V2), decoupled from Aurora so standalone gscore tests stay self-contained.
// Strictly non-blocking: enqueue() submits to a background GPU worker and poll() drains completed 4x RGBA8 textures for swap-in.
struct GsAiUpscaler {
  uint8_t mode = 0;  // 0 = Off, 1 = Scout V2.1, 2 = Worker V2
  uint32_t max_dim = 0;
  uint64_t max_pixels = 0;
  uint32_t upload_budget = 2;
  uint64_t upload_bytes_budget = 4ull << 20;
  bool (*enqueue)(void* user, uint64_t key, uint8_t mode,
                  const uint8_t* src_rgba, uint32_t w, uint32_t h,
                  uint32_t format_id, uint32_t border_u, uint32_t border_v,
                  int32_t alpha_kind_override) = nullptr;
  bool (*poll)(void* user, uint8_t mode, uint64_t* out_key,
               uint32_t* out_w, uint32_t* out_h, std::vector<uint8_t>* out_rgba) = nullptr;
  void (*cancel)(void* user) = nullptr;
  void* user = nullptr;
};

struct GsRenderOptions {
  unsigned scale = 1;                  // internal resolution 1..8 (HW path; the soft path is always 1x)
  unsigned tier = 0;                   // texture tier: 0 Classic (no replacement), 1 Remastered, 2.. HD
  GsTextureResolver resolver = nullptr;
  void* resolver_user = nullptr;
  GsPath path = GsPath::Hw;
  bool exact = false;
  StencilRule stencil_rule = StencilRule::Unset;   // the game's choice (gs_precompile.hpp kGameChoices; gs_boot.hpp). Unset: set_options uses GSCORE_STENCIL_RULE, else Keep
  uint32_t gs21 = 0;   // 2.1: the behaviours the game opts into (gs_precompile.hpp kGs21*); 0 = 2.0's
  uint32_t perf_options = 0;   // the player's performance options (gs_precompile.hpp kPerf*); 0 = the exact picture
  bool depth_blur = false;   // 2.1 (kGs21Fog games): the game's blur of distant things is drawn (F1 "Distance blur"); off = not drawn
  GsAiUpscaler ai;           // Live real-time AI upscaler (always inactive when an HD texture pack is loaded)
};

// 2.1 (gs_precompile.hpp kGs21SubmitThread): the one thread the recorded GPU work of such a game is replayed and submitted on. enqueue(user, work) must
// run `work` later on that thread, in FIFO order with everything else enqueued there. The live renderer passes aurora's render worker (ps2_graphics.cpp),
// the thread that already encodes and submits the present; unset (tools, the standalone API) = each packet is replayed at once on the renderer thread.
struct GsSubmitExec { void (*enqueue)(void* user, std::function<void()>&& work) = nullptr; void* user = nullptr; };

struct GsRenderStats {
  GsStats core;                        // walker + soft raster counters (gs_core.hpp)
  uint64_t frames = 0, presented = 0, picture_uploads = 0, invalid_frames = 0, repeats = 0, blanks = 0, no_display = 0;
  double cpu_ms_last = 0;
};
struct GsHwStats;

class GsRenderer {
 public:
  // gs21: the game's 2.1 behaviours (gs_precompile.hpp game_gs21). The boot set is built here, so the shader texts they need are chosen
  // here: set_options() can turn behaviours on later only if the renderer was built with them (otherwise they stay off, said once).
  GsRenderer(wgpu::Device device, wgpu::Queue queue, uint32_t gs21 = 0, StencilRule stencil = StencilRule::Unset);
  ~GsRenderer();
  GsRenderer(const GsRenderer&) = delete;
  GsRenderer& operator=(const GsRenderer&) = delete;

  void set_options(const GsRenderOptions&);
  // the whole linked pack made resident on the load path (after the first set_options, before the first frame). name: the
  // pack key, or "<key>@<full CLUT hash, 16 hex>" for a baked palette variant. A failure is final: the pack is refused, never half loaded.
  bool pack_preload_begin(uint64_t expected_bytes, std::string* message);
  bool pack_preload_texture(const char* name, unsigned tier, const GsPackImage& image, std::string* message);
  bool pack_preload_finish(std::string* message);
  bool pack_preloaded() const;
  size_t pack_preload_count() const;
  const GsRenderOptions& options() const;
  // Validates and draws one frame; updates the picture when the frame displays something. false = invalid frame (counted).
  bool render(const NimbusGsFrameHeader* frame, size_t bytes);
  // Before render, without side effects: whether every upload the frame names is held at that point of the stream (the uploads
  // earlier frames left, plus the frame's own uploads and frees in stream order). A REPEAT frame names none. false: *why says which.
  bool check_uploads(const NimbusGsFrameHeader* frame, size_t bytes, std::string* why) const;
  // The presented picture (RGBA8Unorm, opaque). Null before the first displayed frame.
  const wgpu::Texture& picture() const;
  const wgpu::TextureView& picture_view() const;
  const wgpu::Sampler& picture_sampler() const;
  unsigned picture_width() const;
  unsigned picture_height() const;
  const GsRenderStats& stats() const;
  void reset();
  void clear_ai_cache();
  // AOT precompile (plan step 4): the constructor creates the GPU core, which builds every pipeline and shader module of the PS2 core
  // (the boot set of this device, gscore/gs_boot.hpp); nothing is created afterwards. What it built:
  BootCaps boot_caps() const;
  unsigned boot_draw_pipelines() const;
  double boot_ms() const;
  // The pixels a guest readback (NGS_RB_MARK) in the last hidden frame asked for, in the guest's byte layout. false = none.
  bool take_readback(std::vector<uint8_t>* out, uint64_t* seq, uint64_t* key);
  bool read_picture(const wgpu::Instance& instance, std::vector<uint8_t>* rgba, unsigned* w, unsigned* h);
  // GPU path counters.
  const GsHwStats* hw_stats() const;
  // 2.1 (kGs21SubmitThread): where the recorded GPU work is submitted (see GsSubmitExec); a no-op for a game without the flag.
  void set_submit_exec(const GsSubmitExec& exec);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Image digest used by tools: FNV-1a 64 of tightly packed RGBA8 rows (soft path digests are platform independent).
uint64_t gs_image_digest(const uint8_t* rgba, size_t bytes);

}  // namespace nimbus::gscore
