// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <string>
#include <vector>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <span>
#include <memory>

#include <webgpu/webgpu_cpp.h>

#include <nimbus/gxcore/shader.hpp>

#include "common.hpp"

// GXCore draw kind, a peer of the clear, GX and RmlUi draw kinds in common.cpp. The gxcore planner produces pipeline
// keys, WGSL and decoded vertex / constant data without touching the GPU; this unit only wires them to WebGPU:
// pipelines, bind groups, uploads, EFB copies and XFB presentation.
namespace aurora::gfx::gxcore {
// Called after the render and pipeline workers have joined.
void release_device_resources();

// Guest RAM by physical address, for the XFB paths (a CPU-written XFB presented, an EFB-to-XFB copy written back):
// true with *data / *available (>= size) when the range is mapped. None installed: both paths stay off.
using GuestRamFn = bool (*)(void* user, uint32_t physical, uint32_t size, const void** data, uint32_t* available);
void set_guest_ram(GuestRamFn fn, void* user);
// One recorded gxcore draw. Bind groups: 0 static (bound once per pass), 1 vertex constants (dynamic offset); a TEV
// draw then takes 2 pixel constants (dynamic offset) and 3 its textures, a non-TEV draw takes 2 its textures.
struct PriorBounds {
  uint16_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;  // Empty means the full scissor.
};
struct PlanDrawCmd {
  PipelineRef pipeline = 0;
  PipelineRef stylePipeline = 0; // optional mask replay, captured AFTER ordinary draw merging
  Range vertRange{};
  Range idxRange{};
  Range uniformRange{};       // VertexShaderConstants (bind group 1)
  Range pixelUniformRange{};  // PixelShaderConstants (bind group 2, TEV draws only)
  uint32_t indexCount = 0;
  BindGroupRef textureBindGroup = 0;  // 0 = untextured
  bool tev = false;                   // TEV path: pixel constants at group 2, textures at group 3
  uint32_t vertexStride = nimbus::gxcore::kVertexStrideBytes;
  uint32_t subFirst = 0, subCount = 0;  // matrix-palette sub-draws in the frame's SubDraw list (0 = one DrawIndexed)
  PriorBounds priorBounds{};
  uint32_t priorChunk = 0; // index count per destination snapshot, or zero for the ordinary path
  uint8_t styleRole = 0;
  bool largeUniform = false;  // constants + PNMTXIDX palette: bound through g_uniformBindGroupLarge
};
// Recorded draws live in the frame's command union (common.cpp) and are copied by value.
static_assert(std::is_trivially_copyable_v<PlanDrawCmd>);
struct StyleSnapshot {
  wgpu::Buffer vertices,indices,uniforms;
  wgpu::BindGroup uniformGroup,largeGroup;
};
struct StyleMaskDraw {
  PlanDrawCmd draw;
  Viewport viewport;
  ClipRect scissor;
  std::shared_ptr<StyleSnapshot> snapshot;
  wgpu::BindGroup savedTexture;
  std::vector<SubDraw> savedSubdraws;
}; // Replay keeps the merged draw ranges and their original viewport/scissor.
// compactVertices: bit 0 compact input, bits 8..15 mask role (0 ordinary).
// compactVertices holds the layout bit, field selector, internal scale and style.
// Progressive draws retain zero in the field bits so their keys are scale independent.
inline constexpr uint32_t kFieldMaskShift = 1;
inline constexpr uint32_t kFieldScaleShift = 3;
inline constexpr uint32_t kStyleMaskShift = 8;
inline constexpr uint32_t kStyleSurfaceTarget = 1u << 16;


// Pipeline cache key of a gxcore draw. The shader is gxcore::draw_shader_wgsl(key.shader, compactVertices != 0); the
// rest of key is fixed-function state (depth, blend, cull, write masks). Configs are persisted (pipeline cache,
// bundled seed) and hashed byte for byte, so bump the version whenever the WGSL, the vertex input layout or the bind
// group layouts made for an unchanged key change: stale entries are then dropped instead of reused.
// v9: compactVertices selects gxcore::compact_vertex_layout inputs.
constexpr uint32_t GXCorePipelineConfigVersion = 20;  // 20: byte-domain unlit colors and reduced-precision output
struct PlanPipelineConfig {
  uint32_t version = GXCorePipelineConfigVersion;  // first: a stored config of another version is dropped
  nimbus::gxcore::PipelineKey key{};               // shader + fixed-function state
  uint32_t msaaSamples = 1, compactVertices = 0;   // render target samples; vertex layout (0 fixed, 1 compact)
};
static_assert(std::has_unique_object_representations_v<PlanPipelineConfig>);  // no padding: hashed and stored as bytes
// Build the render pipeline of one config (pipeline worker or GPU thread; thread-safe).
wgpu::RenderPipeline build_draw_pipeline(const PlanPipelineConfig& config);
bool render(const PlanDrawCmd& data, const wgpu::RenderPassEncoder& pass, const SubDrawArena& subDraws,
            const SubDraw* part = nullptr);
wgpu::BindGroup snapshot_color(wgpu::CommandEncoder& encoder, const wgpu::Texture& source,
                               const wgpu::TextureView& attachment, uint32_t samples, const ClipRect& clip);
void begin_pass(const wgpu::RenderPassEncoder& pass);  // a render pass begins: the palette slot buffer bound, pass state reset
void reset_pass_bindings();  // SAGAS_BIND_ONCE: forget the buffers bound by earlier gxcore draws in this pass
// GPU index generation: a plan's CPU-written index ranges ((first, count) pairs; cpu == nullptr: every index) and its
// decode block, whose index jobs the index pass writes (rebased by a merge's bias).
struct GpuIndexMerge {
  const uint32_t* cpu = nullptr;
  size_t cpuWords = 0;
  uint32_t block = 0;
};
// The CPU's part of `count` plan indices into dst, each plus `bias` (the rest is left for the index pass).
void copy_cpu_indices(uint16_t* dst, const uint16_t* src, size_t count, const GpuIndexMerge& gpu, uint32_t bias);
// Merge only adjacent triangle draws with identical state; never reads staging.
bool merge_draw_command(const PlanDrawCmd& data, const uint16_t* indices, size_t count,
                        const GpuIndexMerge* gpu = nullptr);
// EFB copy, the GXCopyTex / GXCopyDisp equivalent, of one decoded copy command (PlanningSink copy observer; the sink has
// already flushed the triangles queued before it). A texture copy registers a GPU texture at its destination address
// for later draws to sample; a display copy (format 0xF) is what lookup_xfb_texture presents for that address.
// GPU (record) thread only.
void apply_efb_copy(const nimbus::gxcore::EfbCopyCommand& cmd);
// Record one finished draw plan (PlanningSink plan observer, native packet worker): viewport and scissor, textures,
// vertex / index / constant uploads and the draw command, merged into the previous gxcore draw when it can be.
// Plans the planner skipped and draws whose textures cannot be resolved are dropped and still return true; false
// means nothing could be recorded (no frame open). GPU (record) thread only.
bool record_plan_draw(const nimbus::gxcore::DrawPlan& plan);
// The renderer's logical and render viewport (left, top, width, height, znear, zfar) and scissor (x, y, width, height):
// recording a plan sets them. The vertex decoder test (native/sagas/decode_select.hpp) records synthetic plans and puts them back after.
struct LogicalView { float viewport[6], render_viewport[6]; int32_t scissor[4], render_scissor[4]; };
LogicalView save_logical_view() noexcept;
void restore_logical_view(const LogicalView& view) noexcept;
// Lighting FX (NIMBUS_LFX_*): encode the post pass staged by split_efb_pass (encode worker), and mark the draws that
// follow as a frame-interpolation in-between picture (lights then keep their smoothing state; live_graphics.cpp).
void lfx_encode_post(const wgpu::CommandEncoder& cmd, const wgpu::Texture& color_texture,
                     const wgpu::TextureView& color, const wgpu::TextureView& depth, wgpu::Extent3D size,
                     const PostPassData& post, std::span<const StyleMaskDraw> masks, const SubDrawArena& subDraws,
                     const wgpu::TextureView& resolve={},const wgpu::TextureView& sceneDepth={});
void lfx_set_in_between(bool on) noexcept;
// Stream reset: queried atomically by GX; reset is consumed in queue order on the record thread.
bool visual_fx_needs_reset() noexcept;
void reset_visual_fx() noexcept;
// Live settings (F1 > Video; applied every frame from live_graphics.cpp, off in Classic). An environment variable,
// when set, wins over the menu value for its own key: NIMBUS_LFX_SHADOWS, NIMBUS_LFX_KILIGHT; NIMBUS_WFX (group: 0
// forces all world FX off, 9 = debug tint of sky/water/fogged draws), NIMBUS_WFX_PRESET, NIMBUS_WFX_<KEY>.
void set_lighting_fx(int shadows, int kilight) noexcept;
void set_anime_accents(bool lines, bool impact, float flash_cap) noexcept;
// Test/control event in normalized viewport coordinates, consumed on the renderer owner thread.
void style_event(bool impact, float x, float y, float strength) noexcept;
// World FX (WORLD_FX_STATUS.md): `features` = WorldFx bits, already resolved from the menu's preset and keys;
// `group` = the wfx group toggle; `clouds` = cloud layers (1..3).
enum WorldFx : uint32_t {
  WFX_WATER = 1u << 0, WFX_SKY = 1u << 1, WFX_CLOUDS = 1u << 2, WFX_LUT = 1u << 3, WFX_HAZE = 1u << 4,
  WFX_FOGBANDS = 1u << 5, WFX_SUNSHAFTS = 1u << 6, WFX_HEATHAZE = 1u << 7, WFX_SSAO = 1u << 8,
  WFX_SSR_WATER = 1u << 9,
  STYLE_LIGHT = 1u << 10, STYLE_INK = 1u << 11,
  STYLE_LINES = 1u << 12, STYLE_IMPACT = 1u << 13,
};
// Presets 1 T820 (Mali), 2 desktop, 3 high (0 = custom: the keys as they are).
inline constexpr uint32_t kWorldFxPreset[4] = {
    0u,
    WFX_WATER | WFX_SKY | WFX_CLOUDS | WFX_LUT | WFX_HAZE,
    WFX_WATER | WFX_SKY | WFX_CLOUDS | WFX_LUT | WFX_HAZE | WFX_FOGBANDS | WFX_SUNSHAFTS | WFX_HEATHAZE,
    WFX_WATER | WFX_SKY | WFX_CLOUDS | WFX_LUT | WFX_HAZE | WFX_FOGBANDS | WFX_SUNSHAFTS | WFX_HEATHAZE | WFX_SSAO |
        WFX_SSR_WATER,
};
inline constexpr int kWorldFxPresetClouds[4] = {1, 1, 2, 3};
// settings.ini keys of the WorldFx bits, in bit order (also the env names: NIMBUS_WFX_<upper-case key minus wfx_>)
inline constexpr const char* kWorldFxKeys[10] = {"wfx_water",    "wfx_sky",       "wfx_clouds",   "wfx_lut",
                                                 "wfx_haze",     "wfx_fogbands",  "wfx_sunshafts", "wfx_heathaze",
                                                 "wfx_ssao",     "wfx_ssr_water"};
void set_world_fx(bool group, uint32_t features, int clouds) noexcept;
// Drop every cached GPU texture: decoded textures, EFB copy textures and their pool, XFB pictures converted from
// guest RAM (GPU thread, e.g. after a state load).
auto drop_cached_textures() -> void;
// Texture cache counters (written on the GPU thread, read by diagnostics): uploads = textures decoded and uploaded on
// a miss (an HD pack replacement counts as one), hits = lookups served from the cache, ci_uploads = palette formats
// (C4 / C8 / C14X2) among the uploads, raw_fallback = uploads handed to aurora's converter as raw GX texels because
// the decoder produced nothing. resident_bytes and entries describe the cache now; evictions is cumulative.
struct TextureCacheTally {
  using Count = unsigned long long;
  Count uploads = 0, hits = 0, ci_uploads = 0, raw_fallback = 0;  // since start
  Count resident_bytes = 0, entries = 0, evictions = 0;          // the cache now (evictions: since start)
};
const TextureCacheTally& texture_cache_tally();
// GC_TEX_PACK replacement textures: on/off at run time (flushes the texture cache on the GPU thread).
void set_texture_pack_enabled(bool on);
void flush_texture_cache();
bool texture_pack_enabled();
bool has_texture_pack();
// Scale tier of a tiered pack (subfolders 2x, 3x, ...): the largest tier not above this one is used, else the
// smallest above it. Changing it re-resolves every texture.
void set_texture_pack_tier(int tier);
void vtx_reuse_frame();
void tex_upload_frame();  // per-frame HD texture upload budget reset (call once per presented frame)   // GC_VTX_REUSE_STATS=1 diagnostic: call once per presented frame (GPU thread)
int texture_pack_tier();
struct TexturePackInfo { std::string root; size_t textures = 0; std::vector<int> tiers; };
TexturePackInfo texture_pack_info();  // scans the pack on first use (GPU/render thread)
// HD texture preload for a loading screen (GPU/render thread): start() picks the tier's files and queues their decode
// (0 = nothing to preload: pack off, empty, or over budget); step() uploads up to max_bytes of decoded textures per
// call and returns true when all are resident.
// Use this pack folder instead of GC_TEX_PACK (call before the pack is first used, e.g. during a loading screen).
void set_texture_pack_root(const std::string& dir);
size_t texture_pack_preload_start();
bool texture_pack_preload_step(size_t& done, size_t& total, uint64_t max_bytes);
// Pipelines whose shader wanted a constant destination alpha (GX_SetDstAlpha) through dual-source blending on a device
// without dual-source blending. They keep single-source factors, so the alpha they write is not the constant.
unsigned long long dst_alpha_fallbacks() noexcept;
namespace lfx { void prewarm_post_pipes(); }  // 2.0 GS B2: build the reachable post-FX variants before play
} // namespace aurora::gfx::gxcore
