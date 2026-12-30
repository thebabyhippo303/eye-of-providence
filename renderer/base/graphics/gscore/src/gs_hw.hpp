// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// gscore HW path (GS step 3): WebGPU render targets keyed (FBP, PSM, FBW) at internal scale 1..8, the WGSL uber shader, fixed-function GS
// blending where the blend unit can express it and read-modify-write against a target snapshot where it cannot, a GPU copy of local
// memory (4 MB storage buffer) that makes every reinterpretation (texture over a target, PSMT8H over Z, CLUT from a render) a compute
// pass, and page ownership so the CPU mirror, the GPU copy and the targets never disagree about which copy of a page is newest.
#include <cstdint>
#include <memory>
#include <webgpu/webgpu_cpp.h>
#include "gscore/gs_boot.hpp"
#include "gscore/gs_core.hpp"
#include "gscore/gs_renderer.hpp"

namespace nimbus::gscore {

struct GsHwStats {
  uint64_t draws = 0, draws_ff = 0, draws_rmw = 0, rmw_batches = 0, afail_splits = 0, alpha_two_pass = 0, prims = 0, ztst_never = 0, empty_scissor = 0;
  uint64_t bg1_creates = 0; uint64_t tex_cpu_decodes = 0, tex_cache_hits = 0, tex_gpu_decodes = 0, tex_rt_direct = 0, tex_feedback_copies = 0;
  uint64_t tex_hd = 0, hd_unique = 0, hd_pending = 0, hd_no_key = 0, hd_misses = 0, hd_tainted_clut = 0; uint64_t hd_denied = 0, hd_msb_textures = 0, hd_msb_fixed_textures = 0, hd_msb_texels = 0, hd_a0_textures = 0, hd_a0_texels = 0;
  uint64_t targets_1x = 0, target_rescales = 0, snap_clamped = 0, snap_skipped = 0, resolve_box_px = 0, resolve_full_px = 0, z_discards = 0, z_detached = 0, prewarmed = 0, overwrite_noload = 0, async_deferred = 0, sprites_prediv = 0, tc_upload_keys = 0, hd_prefetched = 0;   // GS run 5 levers   // GS run 5: HD alpha MSB rule
  uint64_t clut_cpu = 0, clut_gpu = 0, downloads = 0, download_pages = 0, page_uploads = 0, target_loads = 0, target_resolves = 0, targets = 0, target_grows = 0;
  uint64_t pipelines = 0, pipelines_async = 0, pipelines_warm = 0, passes = 0, submits = 0;
  uint64_t pass_hot = 0, pass_folded = 0, pass_boot = 0;   // HOTPASS: pipeline lookups by kind: a hot-pass row / folded in the background / one of the six boot variants
  uint64_t merges = 0, merges_full = 0, tex_cpu_merged = 0, clut_reused = 0, draw_calls = 0, draws_merged = 0, uniforms_reused = 0;   // GS run 3: transfer bits merged on the GPU instead of a download
  uint64_t present_target = 0, present_lm = 0, skipped = 0, scale_clamped = 0, rt_writes = 0;
  uint64_t tex_rt_index = 0, tex_view16_folded = 0, shuffles = 0, shuffle_proofs = 0, shuffle_px = 0, shuffle_refused = 0, view16_dropped = 0, present_other_scale = 0, rt_write_split = 0, display_merged = 0, rb_inside = 0, hd_tinted = 0, hd_tint_refused = 0, alpha_only_unblended = 0, fix_copy_unblended = 0;   // index reads of a colour target (texmode 4), shuffles (texmodes 5 / 6)
  uint64_t rmw_why[12] = {};   // GS run 3: first reason a draw went RMW: 0 exact, 1 colclamp off, 2 pabe, 3 ct16, 4 Ad, 5 unmappable, 6 fix>0x80, 7 As>0x80, 8 date, 9 partial fbmsk, 10 no boot pipeline for its blend state (device without per-draw blend: fixed table, AOT rule 1)
  uint64_t xff = 0, date_stencil = 0, date_layers = 0, date_split = 0, stencil_runs = 0, stencil_fills = 0, date_ct24 = 0, stencil_maint = 0, stencil_invalid = 0, stencil_dead = 0, clears = 0, alpha_dual = 0, blend_folded = 0, draws_noop = 0, hd_deferred = 0, tex_hw_linear = 0, loads_skipped = 0;   // GS run 4: exact FF blends, stencil DATE
  double ms_hd = 0, ms_rb_flush = 0, ms_rb_wait = 0; uint64_t hd_made = 0, rb_dropped = 0, tex_made = 0, tex_made_px = 0;
  double ms_fl_finish = 0, ms_fl_writes = 0, ms_fl_submit = 0;
  double ms_tex_cpu = 0, ms_draw = 0, ms_flush = 0, ms_pipeline = 0;   double ms_select = 0, ms_ensure = 0, ms_before = 0, ms_present = 0;   // FPS-GX: exact timers (texture selection, target validation, CPU-memory hook, present)   // CPU time in texture decode+upload, whole draw, submit, pipeline creation
};

class GsHw final {
 public:
  GsHw(wgpu::Device device, wgpu::Queue queue, uint32_t gs21 = 0);   // 2.1: gs21 (gs_precompile.hpp kGs21*) picks the shader texts, before the boot set
  ~GsHw();
  GsHw(const GsHw&) = delete;
  GsHw& operator=(const GsHw&) = delete;

  // exact = every blended draw through the read-modify-write path; default = fixed function where possible.
  // rule: the game's stencil rule (gs_boot.hpp StencilRule; gs_precompile.hpp kGameChoices). render() refuses a frame while it is Unset.
  void configure(unsigned scale, bool exact, unsigned tier, GsTextureResolver resolver, void* user, StencilRule rule);
  // 2.1: the behaviours the game opts into (gs_precompile.hpp kGs21*); 0 = 2.0's (Infinite World, Super DBZ)
  void set_gs21(uint32_t flags);
  // 2.1 (kGs21Fog games): the game's blur of distant things (StgFog_Draw) is drawn; off (the default) = none of its steps is
  void set_depth_blur(bool on);
  void set_perf_options(uint32_t bits);   // 2.2: the player's performance options (gs_precompile.hpp kPerf*), masked to what the game has
  void set_ai(const GsAiUpscaler& ai);
  void clear_ai_cache();
  // the linked compressed pack, resident before play (gs_renderer.hpp)
  bool pack_preload_begin(uint64_t expected_bytes, std::string* message);
  bool pack_preload_texture(const char* name, unsigned tier, const GsPackImage& image, std::string* message);
  bool pack_preload_finish(std::string* message);
  bool pack_preloaded() const;
  size_t pack_preload_count() const;
  unsigned scale() const;

  // Validates and walks one frame (records in stream order): uploads, texture sources, target writes and draws go straight to the GPU.
  bool render(const NimbusGsFrameHeader* frame, size_t bytes);
  // Before render: whether every upload the frame names is held where the stream names it, i.e. the uploads earlier frames left
  // plus this frame's NGS_UPLOAD and NGS_UPLOAD_FREE records in stream order. A textured draw names the uploads of its texture's
  // NGS_TEXSRC; an NGS_RT_WRITE names one. Reads only. false: *why names the record and the upload.
  bool check_uploads(const NimbusGsFrameHeader* frame, size_t bytes, std::string* why) const;
  // After render: draws the display rectangle into `out` (created/resized here, RGBA8Unorm, w*scale x h*scale) and submits the frame.
  // blank = black picture. false = nothing presentable.
  bool present(bool blank, wgpu::Texture* out, unsigned* w, unsigned* h);
  // Submits pending work without presenting (frames that display nothing).
  void submit();
  // 2.1 (kGs21SubmitThread): the thread the recorded GPU work is replayed and submitted on (unset: at once, on this thread); drain() returns when every
  // command recorded so far has been handed to Dawn (call before a GPU read of anything drawn). Both do nothing for a game without the flag.
  void set_submit_exec(const GsSubmitExec& exec);
  void drain();
  // The pixels an NGS_RB_MARK in the last frame read back (guest byte layout). false = the frame had no mark.
  bool take_readback(std::vector<uint8_t>* out, uint64_t* seq, uint64_t* key);
  const GsHwStats& stats() const;
  const GsStats& core_stats() const;
  const DisplayRect& display() const;
  void reset();
  // AOT precompile (plan step 4): the constructor builds every pipeline and shader module of this core (the boot set of this device,
  // gscore/gs_boot.hpp); nothing is created afterwards. The device class it found, the size of its draw set and the build time:
  BootCaps boot_caps() const;
  unsigned boot_draw_pipelines() const;
  double boot_ms() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> I;
};

}  // namespace nimbus::gscore
