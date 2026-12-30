// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// PSP GE renderer (lane GECORE, ADR-2 decision 3): draws the immutable per-frame GE batches (portable_frame.h) with
// WebGPU. Runs on one thread (the GX thread in the live renderer, the main thread in tools/tests). Device and queue are
// passed in, so the same code serves the Aurora renderer (aurora::webgpu::g_device) and the offscreen replay tool.
//
// What it keeps across frames: render targets keyed by VRAM address (fb_addr, psm, stride) at internal resolution,
// depth/stencil keyed by (z_addr, size), the texture cache keyed by (address, page version, format, CLUT hash), the
// pipeline cache and replacement images. Nothing here feeds back into guest state (ADR-2 decision 2).
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include <webgpu/webgpu_cpp.h>
#include "gecore/ge_regs.hpp"
#include "gecore/ge_fast_rows.hpp"   // FASTROWS exact-row profile (3.7)
#include "gecore/ge_pack_blocks.hpp"
#include "gecore/ge_text_runs.hpp"
#include "gecore/ge_look_params.hpp"   // LOOK (2.0)
#include "portable_frame.h"
#include "nimbus_ge_texkey.h"

namespace nimbus::gecore {

// Draw replacement hook: a hit returns an immutable GPU image from the explicit
// preload phase. CPU pixels are load input only; no draw can create/upload a pack
// image. Tiers:0 Classic,1 Remastered,2..HD. Missing keys mean the pack does not
// cover that original texture; a configured image that failed preload aborts load.
// Read-only DISPLAY/capture diagnosis; disabled without GECORE_DISPLAY_AUDIT=from[:to].
bool ge_display_audit(uint64_t field);
bool ge_display_audit_enabled();
class GeRenderer;
// Immutable GPU image, constructible only through GeRenderer's explicit load
// phase. No guest address, shader state or first-use work belongs to this stock.
class GePackTexture {
 public:
  const wgpu::Texture& texture() const { return texture_; }
  const wgpu::TextureView& view() const { return view_; }
  unsigned width() const { return w_; } unsigned height() const { return h_; }
  unsigned physical_width() const { return pw_; } unsigned physical_height() const { return ph_; }
  uint64_t bytes() const { return bytes_; }
  unsigned levels() const { return levels_; } unsigned alpha_max() const { return amax_; }
  WGPUDevice device() const { return device_; }
 private:
  friend class GeRenderer;
  GePackTexture(WGPUDevice device, wgpu::Texture texture, wgpu::TextureView view,
                unsigned w, unsigned h, unsigned pw,unsigned ph,unsigned levels,unsigned amax,uint64_t bytes)
      : device_(device), texture_(std::move(texture)), view_(std::move(view)), w_(w), h_(h), pw_(pw),ph_(ph),levels_(levels),amax_(amax),bytes_(bytes) {}
  WGPUDevice device_; wgpu::Texture texture_; wgpu::TextureView view_;
  unsigned w_, h_, pw_,ph_,levels_,amax_; uint64_t bytes_;
};
struct GeReplacement {
  // CPU pixels are accepted ONLY by preload_pack_texture(), before render().
  const uint8_t* rgba = nullptr; unsigned w = 0, h = 0; unsigned levels = 1;
  bool pending = false; // legacy producer indicator: never accepted in play
  const uint8_t* blocks=nullptr;uint64_t block_bytes=0;GePackFormat format=GePackFormat::None;unsigned alpha_max=255,physical_w=0,physical_h=0;
  std::shared_ptr<const GePackTexture> resident;
};
using GeTextureResolver = bool (*)(void* user, const char* key, unsigned tier, GeReplacement* out);

// Live real-time AI upscaler callback (Scout V2.1 / Worker V2), decoupled from Aurora so standalone gecore tests stay self-contained.
// Strictly non-blocking: enqueue() submits to a background GPU worker and poll() drains completed 4x RGBA8 textures for swap-in.
struct GeAiUpscaler {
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

struct GeRenderOptions {
  unsigned scale = 1;                  // internal resolution 1..8 on the 480x272 base
  unsigned tier = 0;                   // texture tier (see above)
  GeTextureResolver resolver = nullptr;
  void* resolver_user = nullptr;
  const NgeTexKeyIndex* key_index = nullptr;   // HD-RUNTIME: static index of the pack (canonical KEYS-V2 keys); null = legacy keys only
  const GeTextRunRules* text_runs = nullptr; // null: original draw path; immutable component-owned rules
  bool retain_translation_sources = false; // keep bounded raw source snapshots for language switches under texture dedupe
  bool persistent_rtt = true;          // sample targets drawn in earlier frames (ADR-2 decision 5); off = decoder hint only
  // OUTLINE (1.6): internal scale cap of the "bits-consumed" chains (TTT ink outlines: scene ID byte -> 565 edge mask -> multiply
  // composite). 0 = legacy: such reads are rebuilt at 1x (480x272 outline mask, pixelated/blurred at HD). N = pixel-aligned reads of a
  // scaled target, and the full-width targets only read that way, run at min(N, scale): smooth contours that follow the HD geometry.
  // GPU-only cost (~ N^2). Env NIMBUS_PSP_OUTLINE=0..8 overrides (A/B).
  unsigned outline_scale = 0;
  unsigned ink_width = 2;              // STROKE: ink line width in internal pixels (1..8)
  bool ki_style = true;                // KI (TTT setting psp_ki): additive effects (ki, beams, auras) get a hot core, soft banding and a bright rim
  GeTouchHudParams touch_hud;          // LOOK2 (2.0): touch HUD (on == 0: today's path)
  GeLookParams look;                   // LOOK (2.0): per-game post look (look.on == 0: today's path)
  bool linear_present = true;          // Bilinear by default. NIMBUS_PSP_NEAREST_PRESENT=1 selects nearest sampling.
  bool shadow_enhanced = true;         // SHADOW (TTT setting psp_shadows): silhouette target at the outline scale + inky curve; false = the game's own 1x shadow
  bool display_aa = true;              // the display blit's light baked AA when the shown target's scale > 1 (NIMBUS_PSP_AA=0 also turns it off)
  const fastrows::RowSet* row_set = nullptr;  // FASTROWS (3.7): per-game exact-row profile; null/legacy = generic pipelines only
  uint8_t row_class = 0;                      // fastrows device class bit (kDesktop/kAdreno/kMali); 0 = rows never selected
  GeAiUpscaler ai;                            // Live real-time AI upscaler (always inactive when an HD texture pack is loaded)
};

struct GeFrameStats {
  uint64_t frames = 0, draws = 0, draws_skipped = 0, clears = 0, transfers = 0, transfers_gpu = 0, textures = 0, texture_uploads = 0,
           texture_cache_hits = 0, texture_memo_hits = 0, target_scans = 0, uniform_repeats = 0, stroke_masks = 0, texture_decode_failures = 0, replacements = 0, rtt_binds = 0, rtt_snapshots = 0, pipelines = 0,
           vertices = 0, indices = 0, uniform_blocks = 0, passes = 0, unsupported_records = 0, invalid_frames = 0,
           pipelines_async = 0,   // PERF: specialised pipelines requested asynchronously (generic stand-in drawn meanwhile)
           copies_kept = 0, copies_used = 0,   // pictures copied out of a target into guest memory: kept, and read back from there
           predecoded_draws = 0,   // PERF: draws whose vertices were decoded ahead on the decode thread
           display_without_target = 0, repeats = 0,
           rtt_reinterprets = 0, rtt_reinterpret_hits = 0,   // texture reads rebuilt from a target's stored bits (passes run / reused)
           rtt_alias_resolved = 0,                          // decoder rt hint overridden by a more recently written aliasing target
           rtt_reinterprets_hd = 0,                         // OUTLINE: reinterpretations rebuilt at the target's internal scale
           rmw_draws = 0, rmw_snapshots = 0,                 // read-modify-write draw groups and the snapshots they needed
           alpha_passes = 0, alpha_dual = 0 /* 2.0 GS P6: single-pass dual-source draws */, stencil_syncs = 0, alpha_half_fallbacks = 0,   // stencil = alpha bookkeeping (NOTES-GECORE.md)
           target_rescales = 0, transfers_bytes = 0, patches_tessellated = 0;
  uint64_t draws_skipped_net = 0 /* 2.0 GS safety net: draws skipped while their pipeline was built async */, draws_merged = 0, interp_memo_hits = 0, upload_fallbacks = 0, shadow_draws = 0;   // shadow_draws: SHADOW boost applied (sampled 64x64 4444 target)   // RENDER-PERF: draws folded into the previous DrawIndexed; interpret_draw results reused; frames uploaded through WriteBuffer (no staging slot ready)         // targets moved between internal scales; CPU bytes uploaded into targets
  // HD-RUNTIME (texture replacement). Classes = NGE_TK_* (0 nodata, 1 static, 2 uv, 3 region, 4 fb), 5 = not classified (legacy key path / replacement off).
  // *_draws: textured draws by class and replaced (0 original, 1 replacement); *_keys: distinct texture uploads by class and replaced.
  uint64_t text_runs_replaced=0, text_glyphs_hidden=0, source_restore_hits=0;
  uint64_t hd_draws[6][2] = {}, hd_keys[6][2] = {};
  uint64_t hd_uvscaled = 0, hd_bad_aspect = 0, hd_bytes_uploaded = 0, hd_legacy_hits = 0;
  uint64_t hd_deferred = 0, draws_dead = 0, hd_pending_frames = 0, hd_mip_draws = 0, hd_mip_draws_skipped_atest = 0;   // pending resolves, draws that sampled a replacement chain, alpha-tested draws that kept level 0 only
  double hd_pending_orig_ms = 0;   // CPU spent building the ORIGINAL texture of entries whose HD replacement was still pending
  double hd_resolve_ms = 0, hd_upload_ms = 0;           // cumulative CPU: canonical key + resolver (PNG decode) + texture upload
  uint64_t pack_created_images=0,pack_uploaded_mips=0; // Explicit load-only GPU operations, separate from guest texture uploads.
  uint64_t tex_live_bytes = 0, hd_live_bytes = 0, hd_live_textures = 0;   // RGBA8 bytes alive in the texture cache (updated by stats())
  ApproxCounters approx;
  double cpu_ms_last = 0;              // CPU time of the last render() (decode + encode + submit)
};

struct GePreDraw { uint32_t v0 = 0, i0 = 0, nv = 0, ni = 0; uint8_t topo = 0, ok = 0; uint64_t vertices_in = 0; };
struct GePreFrame { std::vector<GeVertex> verts; std::vector<uint32_t> indices; std::vector<GePreDraw> draws; bool validated = false; };
void ge_predecode(const NimbusGeFrameHeader* frame, size_t bytes, GePreFrame& out);

class GeRenderer {
 public:
  GeRenderer(wgpu::Device device, wgpu::Queue queue);
  ~GeRenderer();
  GeRenderer(const GeRenderer&) = delete;
  GeRenderer& operator=(const GeRenderer&) = delete;

  // Explicit load-only GPU stock builder. Every image/level must be uploaded
  // here and finish_pack_preload() must complete successfully before render().
  // Calls after play starts fail; draws accept resident handles only.
  bool begin_pack_preload(std::string* message,uint64_t expected_bytes=0);
  bool preload_pack_texture(const GeReplacement& image, GeReplacement* resident, std::string* message);
  bool finish_pack_preload(std::string* message);
  bool pack_failed() const;
  void set_options(const GeRenderOptions&);   // a scale change drops the GPU targets (they are re-created at the new size)
  const GeRenderOptions& options() const;
  // Validates (nimbus_ge_frame_validate) and draws one sealed frame; updates the picture when the frame displays a target.
  // Returns false for an invalid frame (nothing drawn, counted).
  bool render(const NimbusGeFrameHeader* frame, size_t bytes);
  // PERF (thread split, 2026-11-06): the frame's vertex fetch/decode (the largest CPU phase of record) done ahead on another thread.
  // ge_predecode() is a pure function of the frame bytes (no renderer state); render(frame, bytes, &pre) consumes its arrays and
  // skips fetch_draw per draw. Output is identical with or without it.
  bool render(const NimbusGeFrameHeader* frame, size_t bytes, GePreFrame* pre);
  // The presented picture: 480x272 * scale, RGBA8Unorm, opaque. Null texture before the first displayed frame.
  const wgpu::Texture& picture() const;
  const wgpu::TextureView& picture_view() const;
  const wgpu::Sampler& picture_sampler() const;
  unsigned picture_width() const;
  unsigned picture_height() const;
  const GeFrameStats& stats() const;
  void prepare_look();         // LOOK (2.0): kept for callers; the 5 look pipelines are part of the boot set now (created by the constructor)
  const float* picture_crop() const;   // LOOK: uv rect of the 480x272 picture inside picture() (0,0,1,1 except for a look picture)
  uint64_t look_stat(int k) const;
  uint64_t touch_hud_stat(int k) const;   // LOOK2: 0 frames, 1 draws hidden, 2 draws moved, 3 closing-run draws kept, 4 of those kept because their texture has no rule     // LOOK: 0 look frames, 1 closing 2D draws moved, 2 reads of a target whose HUD moved, 3 extra sub-passes
  // AOT precompile (plan step 3): the constructor builds EVERY pipeline of the renderer (the draw set of the device's caps, the
  // utility passes, the look passes); none is created afterwards. The warm lists and warm_all() / warm_pending() are gone.
  size_t boot_draw_pipelines() const;   // pipelines of the draw set (ge_regs.hpp boot_draw_pipelines(caps))
  bool dynamic_blend() const;           // the device sets blend state and write mask per draw (else: fixed blend table + RMW rule)
  bool dual_source() const;
  double boot_ms() const;               // wall time of the draw set's creation
  void reset();                               // drop targets, caches and the picture
  void clear_ai_cache();                      // drop live AI 4x textures (keeps 1x originals intact for instant toggles)

  // Tools/tests: synchronous readbacks (wait on `instance`). The picture, or a target region in logical pixels at scale.
  bool read_picture(const wgpu::Instance& instance, std::vector<uint8_t>* rgba, unsigned* w, unsigned* h);
  // Opaque RGBA8 for the public offscreen host. The regular picture and
  // target paths keep the original alpha for renderer diagnostics.
  bool read_picture_opaque(const wgpu::Instance& instance, void* dst, size_t capacity);
  bool read_target(const wgpu::Instance& instance, uint32_t fb_addr, uint32_t psm, uint32_t stride, unsigned x, unsigned y,
                   unsigned w, unsigned h, std::vector<uint8_t>* rgba);
  // Internal scale of a target (1 for bit-consumed index targets, see NOTES-GECORE.md) and whether its bits are consumed.
  bool target_info(uint32_t fb_addr, uint32_t psm, uint32_t stride, unsigned* scale, bool* exact) const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Determinism gate (decoder side, ADR-2): xxh64 of the frame bytes; identical on every platform for the same guest run.
uint64_t ge_batch_digest(const void* frame, size_t bytes);
// Image digest: xxh64 of tightly packed RGBA8 rows. GPU output differs across vendors, so compare these only inside one
// GPU group (same driver family), as the GameCube frame digests do.
uint64_t ge_image_digest(const uint8_t* rgba, size_t bytes);

}  // namespace nimbus::gecore
