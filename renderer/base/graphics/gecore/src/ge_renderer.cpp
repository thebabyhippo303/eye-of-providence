// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// PSP GE renderer, WebGPU side (lanes GECORE, GECORE-2). See ge_renderer.hpp and NOTES-GECORE.md.
#include "../../../include/nimbus/renderer_diagnostics.hpp"
#include "ge_text_run_plan.hpp"
#include "../../../include/nimbus/pipeline_events.hpp"  // 2.0 GS B1: every pipeline creation is counted (pipeline_events.hpp)
#include "../../../include/nimbus/pack_preload_only.hpp"   // 2.2 final: the preload barrier is per game (render())
#include "../../../include/nimbus/dev_env.hpp"   // 2.2 NOPROF: dev / capture / profiling switches, NULL in a final release renderer
#include "gecore/ge_renderer.hpp"
#include "gecore/ge_precompile.hpp"   // AOT precompile: the declared boot counts (checked against the tables below)
#include "gecore/ge_fast_rows.hpp"   // FASTROWS discovery harvest (env GECORE_ROWS_HARVEST)
#include "gecore/ge_bleach_rows.hpp"
#include <map>
#include <filesystem>
#include <algorithm>
#include <array>
#include <deque>
#include <atomic>
#include <memory>
#include <mutex>
#include <chrono>
#include <condition_variable>
#include <thread>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <string>
#include <ctime>
#include <unordered_map>
#include <unordered_set>
#include "ge_shader.hpp"
#include "ge_look_wgsl.hpp"   // LOOK (2.0)
#include "ge_xxh64.h"
#include "nimbus_ge_decoder.h"
#include "nimbus_ge_texdec.h"
#include "nimbus_ge_texkey.h"
#if defined(__GLIBC__)
#include <malloc.h>
#endif

namespace nimbus::gecore {
// AOT precompile (plan step 3): the counts ge_precompile.hpp declares for the reference device class are the tables' own.
static_assert(precompile::kBootPipelines == boot_draw_pipelines(BootCaps{true, true}) + precompile::kUtilityPipelines, "ge_precompile.hpp kBootPipelines differs from the boot set tables (ge_regs.hpp)");
// Limit startup pipelines per device class, including the specialized rows.
static_assert(boot_draw_pipelines(BootCaps{true, true}) + precompile::kUtilityPipelines <= 300 && boot_draw_pipelines(BootCaps{true, false}) + precompile::kUtilityPipelines <= 300 &&
              boot_draw_pipelines(BootCaps{false, true}) + precompile::kUtilityPipelines <= 300 && boot_draw_pipelines(BootCaps{false, false}) + precompile::kUtilityPipelines <= 300,
              "gecore boot set: the fast rows must keep every device class within 300 pipelines");
static_assert(precompile::kUtilityPipelines == 12,"utility pipelines: display blit, blit AA, reinterpret, ID min/max x2, scale blit, stencil sync, look x5");


// PERF (-directed, 2026-11-05): with glibc's defaults the frame's large scratch blocks (Dawn command buffers, per-frame vectors)
// are handed back to the kernel every frame (mmap threshold / heap trim), so every frame re-faults ~2,000 fresh pages inside the vertex
// copy. Measured on the laptop (Arc, 6x, fight capture): 457k -> 48k page faults, pipelined 64 -> 153 fields/s, p99 59 -> 35 ms. Keep
// freed blocks in the process. Process-wide, done once; GECORE_NO_MALLOPT=1 restores the defaults for A/B runs.
static void keep_heap_warm() {
#if defined(__GLIBC__)
  static bool done = false; if (done || NIMBUS_DEVENV("GECORE_NO_MALLOPT")) return; done = true;
  mallopt(M_MMAP_THRESHOLD, 1 << 30); mallopt(M_TRIM_THRESHOLD, 1 << 30); mallopt(M_TOP_PAD, 256 << 20);
#endif
}

uint64_t ge_batch_digest(const void* frame, size_t bytes) { return nge_xxh64(frame, bytes, 0); }
uint64_t ge_image_digest(const uint8_t* rgba, size_t bytes) { return nge_xxh64(rgba, bytes, 0); }

namespace {
struct DisplayAuditRange { uint64_t from=UINT64_MAX,to=0; };
const DisplayAuditRange& display_audit_range(){
  static const DisplayAuditRange value=[] { DisplayAuditRange range;const char* arg=std::getenv("GECORE_DISPLAY_AUDIT");if(!arg||!*arg)return range;
    char* end=nullptr;range.from=std::strtoull(arg,&end,10);range.to=end&&*end==':'?std::strtoull(end+1,nullptr,10):range.from;return range;}();return value;
}
uint64_t display_audit_hash(const void* bytes,size_t n){const auto* p=static_cast<const uint8_t*>(bytes);uint64_t h=0xcbf29ce484222325ull;for(size_t i=0;i<n;i++)h=(h^p[i])*0x100000001b3ull;return h;}
}
bool ge_display_audit(uint64_t field){const auto& r=display_audit_range();return field>=r.from&&field<=r.to;}
bool ge_display_audit_enabled(){return display_audit_range().from!=UINT64_MAX;}
namespace {
constexpr unsigned kPspW = 480, kPspH = 272;
constexpr uint32_t kUniformStride = 1792;   // sizeof(GeUniforms) rounded up to the 256-byte dynamic offset alignment
static_assert(sizeof(GeUniforms) <= kUniformStride);
constexpr wgpu::TextureFormat kColor = wgpu::TextureFormat::RGBA8Unorm;
constexpr wgpu::TextureFormat kDepth = wgpu::TextureFormat::Depth24PlusStencil8;
constexpr unsigned kMaxRmwGroups = 64;      // per draw; further overlapping primitives share the last snapshot (counted)

wgpu::BlendFactor factor(uint8_t f) {
  switch (f) {
    case BF_ZERO: return wgpu::BlendFactor::Zero; case BF_ONE: return wgpu::BlendFactor::One; case BF_SRC: return wgpu::BlendFactor::Src;
    case BF_ONE_MINUS_SRC: return wgpu::BlendFactor::OneMinusSrc; case BF_SRC_ALPHA: return wgpu::BlendFactor::SrcAlpha;
    case BF_ONE_MINUS_SRC_ALPHA: return wgpu::BlendFactor::OneMinusSrcAlpha; case BF_DST: return wgpu::BlendFactor::Dst;
    case BF_ONE_MINUS_DST: return wgpu::BlendFactor::OneMinusDst; case BF_DST_ALPHA: return wgpu::BlendFactor::DstAlpha;
    case BF_ONE_MINUS_DST_ALPHA: return wgpu::BlendFactor::OneMinusDstAlpha; case BF_CONSTANT: return wgpu::BlendFactor::Constant;
    default: return wgpu::BlendFactor::OneMinusConstant;
  }
}
wgpu::BlendOperation blend_op(uint8_t o) {
  switch (o) { case 1: return wgpu::BlendOperation::Subtract; case 2: return wgpu::BlendOperation::ReverseSubtract;
    case 3: return wgpu::BlendOperation::Min; case 4: return wgpu::BlendOperation::Max; default: return wgpu::BlendOperation::Add; }
}
wgpu::CompareFunction compare(uint8_t c) {
  switch (c) { case CMP_NEVER: return wgpu::CompareFunction::Never; case CMP_EQUAL: return wgpu::CompareFunction::Equal;
    case CMP_NOT_EQUAL: return wgpu::CompareFunction::NotEqual; case CMP_LESS: return wgpu::CompareFunction::Less;
    case CMP_LESS_EQUAL: return wgpu::CompareFunction::LessEqual; case CMP_GREATER: return wgpu::CompareFunction::Greater;
    case CMP_GREATER_EQUAL: return wgpu::CompareFunction::GreaterEqual; default: return wgpu::CompareFunction::Always; }
}
wgpu::StencilOperation stencil_op(uint8_t o) {
  switch (o) { case SO_ZERO: return wgpu::StencilOperation::Zero; case SO_REPLACE: return wgpu::StencilOperation::Replace;
    case SO_INVERT: return wgpu::StencilOperation::Invert; case SO_INCR: return wgpu::StencilOperation::IncrementClamp;
    case SO_DECR: return wgpu::StencilOperation::DecrementClamp; default: return wgpu::StencilOperation::Keep; }
}
// Alpha channel blend for an AlphaMode (the shader outputs the value for SET/INVERT/INCR/DECR).
wgpu::BlendComponent alpha_component(uint8_t m) {
  switch (m) {
    case AM_KEEP: return {wgpu::BlendOperation::Add, wgpu::BlendFactor::Zero, wgpu::BlendFactor::One};
    case AM_ZERO: return {wgpu::BlendOperation::Add, wgpu::BlendFactor::Zero, wgpu::BlendFactor::Zero};
    case AM_INVERT: return {wgpu::BlendOperation::Subtract, wgpu::BlendFactor::One, wgpu::BlendFactor::One};   // 1 - d
    case AM_INCR: return {wgpu::BlendOperation::Add, wgpu::BlendFactor::One, wgpu::BlendFactor::One};         // d + step, clamped
    case AM_DECR: return {wgpu::BlendOperation::ReverseSubtract, wgpu::BlendFactor::One, wgpu::BlendFactor::One};   // d - step
    case AM_HALF: return {wgpu::BlendOperation::Add, wgpu::BlendFactor::Constant, wgpu::BlendFactor::Zero};          // 0.5 * min(2a,1)
    default: return {wgpu::BlendOperation::Add, wgpu::BlendFactor::One, wgpu::BlendFactor::Zero};
  }
}
// AOT precompile (plan step 3). The colour target blend state of a canonical blend tuple; false = blending off (nullptr).
// Dual source: the fragment alpha the GE blends with is src1's; the target alpha takes the stencil value (alpha_component).
bool blend_desc(const BlendTuple& t, bool dual, wgpu::BlendState* bs) {
  bs->color = {blend_op(t.op), factor(t.src), factor(t.dst)};
  if (dual) {
    auto f1 = [](wgpu::BlendFactor f) { return f == wgpu::BlendFactor::SrcAlpha ? wgpu::BlendFactor::Src1Alpha : f == wgpu::BlendFactor::OneMinusSrcAlpha ? wgpu::BlendFactor::OneMinusSrc1Alpha : f; };
    bs->color.srcFactor = f1(bs->color.srcFactor); bs->color.dstFactor = f1(bs->color.dstFactor);
  }
  bs->alpha = alpha_component(t.alpha);
  return t.enabled != 0;
}
// The fixed-function state of a draw that NO boot pipeline bakes, set on the render pass with the Nimbus Dawn setters
// (NimbusSet*State: a state set on a pass replaces the pipelines' own value until the pass ends). One DynApplied per open render pass
// (reset() when the pass begins): a state group is sent only when it differs from the last one sent in that pass. A pass that
// draws with these setters must draw every later draw of the pass through apply_dynamic() too.
// MALI (RG Slide, Mali-G57 r40p0, Unisoc T820; 2026-11-11): with the PSP stencil test on, whole parts of Ridge Racer 2's track
// (road, tunnel walls, the near ceiling) vanish on this device and only there; isolated Dawn proof cases (tests/dawn_nimbus2, 14 of 14)
// all pass, so the failing driver step is not identified. Measured on the Slide: stencil test off = the picture equals Linux. Devices
// without dual-source blending (the Slide is the only one in the fleet; the Pixel 9a, RP5 and PCs have it) draw with the stencil test
// off; every other device keeps it.
static bool g_stencil_off = false;
struct DynApplied { bool any = false; PipelineKey k; void reset() { any = false; } };
void apply_dynamic(const wgpu::RenderPassEncoder& p, const PipelineKey& k, bool dynamic_blend, DynApplied& a) {
  const bool first = !a.any; const PipelineKey& o = a.k;
  if (first || o.topology != k.topology || o.cull != k.cull) {
    const wgpu::PrimitiveTopology topo = k.topology == uint8_t(Topology::Lines) ? wgpu::PrimitiveTopology::LineList : k.topology == uint8_t(Topology::Points) ? wgpu::PrimitiveTopology::PointList : wgpu::PrimitiveTopology::TriangleList;
    // frontFace CCW in framebuffer space (y down) == GE screen space. cull == 1: the GE front face is CCW, so clockwise triangles are
    // culled: CullMode::Back. cull == 2: the GE front face is CW, so counter-clockwise triangles are culled: CullMode::Front.
    p.NimbusSetPrimitiveState(topo, wgpu::FrontFace::CCW, k.cull == 1 ? wgpu::CullMode::Back : k.cull == 2 ? wgpu::CullMode::Front : wgpu::CullMode::None);
  }
  if (k.has_depth) {
    if (first || !o.has_depth || o.depth_test != k.depth_test || o.depth_write != k.depth_write)
      p.NimbusSetDepthState(compare(k.depth_test), k.depth_write ? wgpu::OptionalBool::True : wgpu::OptionalBool::False);
    if (first || !o.has_depth || o.stencil != k.stencil || o.stencil_func != k.stencil_func || o.sfail != k.sfail || o.zfail != k.zfail || o.zpass != k.zpass ||
        o.stencil_read != k.stencil_read || o.stencil_write != k.stencil_write) {
      wgpu::StencilFaceState f{};   // stencil off: compare Always, every operation Keep, masks 0
      if (k.stencil && !g_stencil_off) f = {.compare = compare(k.stencil_func), .failOp = stencil_op(k.sfail), .depthFailOp = stencil_op(k.zfail), .passOp = stencil_op(k.zpass)};
      p.NimbusSetStencilState(&f, &f, k.stencil ? k.stencil_read : 0u, k.stencil ? k.stencil_write : 0u);
    }
  }
  if (dynamic_blend) {
    const BlendTuple t = blend_tuple(k);
    if (first || !(blend_tuple(o) == t) || o.dual != k.dual) {
      wgpu::BlendState bs; const bool on = blend_desc(t, k.dual != 0, &bs);
      p.NimbusSetColorTargetState(0, wgpu::ColorWriteMask(t.mask), on ? &bs : nullptr);
    }
  }
  a.k = k; a.any = true;
}
uint64_t mix64(uint64_t h, uint64_t v) { return (h ^ (v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2))) * 0x100000001b3ull; }
unsigned target_bpp(uint32_t psm) { return psm == 3 ? 4 : 2; }

struct Depth { uint32_t z = 0; unsigned w = 0, h = 0, s = 1; wgpu::Texture tex; wgpu::TextureView view; bool init = true; const void* stencil_owner = nullptr; };
struct Target {
  uint32_t fb = 0, stride = 0, psm = 0;
  unsigned w = 0, h = 0;                // logical size (PSP pixels)
  unsigned s = 1;                       // internal scale of THIS target (1 for bit-consumed index targets)
  wgpu::Texture tex; wgpu::TextureView view;
  wgpu::Texture dstcopy; wgpu::TextureView dstcopy_view; wgpu::BindGroup dst_group;   // read-modify-write snapshot
  bool init = true;                     // contents undefined: first pass clears
  bool gpu_authored = false;            // drawn by the GPU since the last CPU transfer into it
  bool exact = false;                   // its bits are consumed (CLUT / format reinterpretation): quantised, RMW blends
  bool full_used = false;               // displayed or sampled directly at least once (never demoted to 1x)
  bool alpha_dirty = false;             // alpha (= PSP stencil) written by draws that did not update the stencil buffer
  uint64_t writes = 0, last_frame = 0, gen = 0, stamp = 0;
  uint64_t dead_frame = 0;              // PERF17: frame number in which this target is a stroke-only ink mask: its pixels are never observed, its draws are not recorded
  uint64_t share_key = 0;               // RMW snapshot valid for pixel-mask draws with this key (0 = none)
  wgpu::Texture look_tex; wgpu::TextureView look_view; uint64_t look_writes = ~0ull; bool look_hud_moved = false;   // LOOK (2.0): this target's look picture (ge_look.hpp)
  unsigned wy1 = 0;                     // RR2-LINES: rows [0, wy1) may have been written by the GPU (draw bounds within the scissor, clears, transfers);
                                        // rows below were never drawn, so their VRAM bytes are the guest's own (a texture placed right after a target)
  std::shared_ptr<Target> small; uint64_t small_stamp = 0;   // a kept copy at the PSP's own size (kept_small)
};
struct TexEntry {
  wgpu::Texture tex; wgpu::TextureView view; unsigned w = 0, h = 0; uint64_t last_frame = 0; bool replaced = false;
  uint32_t audit_addr=0;uint64_t audit_rgba=0;
  uint64_t audit_texels=0; // opt-in cache identity diagnostic only
  uint32_t dbg_id = 0; uint8_t cls = 5; float uvs[2] = {1.f, 1.f}; bool uvscaled = false; bool uvclamp[2] = {true, true};   // HD-RUNTIME: NGE_TK_* class (5 = unclassified); register/stored UV factors of a replacement stored smaller than its register
  bool hd_pending = false; std::string pend_key; unsigned pend_sw = 0, pend_sh = 0;   // HD-LIVE-2: original drawn while a lazy pack decode is pending
  unsigned levels = 1;   // pack levels already exist in immutable GPU stock before play
  float pack_uv[2]={1.f,1.f}; unsigned logical_w=0,logical_h=0;
  unsigned amax = 255;                                     // largest texel alpha (alpha bounds for AM_HALF)
  uint8_t psm = 0;                                         // original PSP pixel format for live AI codec conditioning
  bool ai_upscaled = false;                                // true for 4x AI-upscaled entries in ai_textures
  std::shared_ptr<std::vector<uint8_t>> ai_src_rgba;       // bounded 1x RGBA8 snapshot for live AI toggles
  std::unordered_map<uint32_t, wgpu::BindGroup> groups;   // by sampler key
};
// A reinterpretation result (1x RGBA8 texture rebuilt from a target's stored bits), pooled and reused while the source is unchanged.
struct ReEntry {
  uint64_t key = 0; uint64_t frame = 0; unsigned w = 0, h = 0; size_t gcap = 0; bool hd = false; const void* group_src2 = nullptr; const void* group_src3 = nullptr; bool stroke = false; uint64_t use_frame = 0; unsigned uses = 0;   // w, h: texture pixels (texels x out scale); hd: rebuilt per internal pixel (OUTLINE)
  wgpu::Texture tex; wgpu::TextureView view; wgpu::Buffer ubuf, gbuf; wgpu::BindGroup group; const void* group_src = nullptr;
  TexEntry te;   // sampling bind groups of `tex`
};
struct ReUniform { uint32_t tgt[4], tgt2[4], tex[4], tex2[4], cmode[4]; float ink[4]; uint32_t xtra[4]; uint32_t clut[512]; };   // ink: STROKE colour (premultiplied by the darkening), computed on the CPU
static_assert(sizeof(ReUniform) == 112 + 2048);

// One unit of GPU work, recorded during the record walk and encoded afterwards (in order).
struct Cmd {
  enum Kind : uint8_t { Draw, Copy, Blit, Snap, Reinterp, Sync, IdMM } kind = Draw;
  Target* tgt = nullptr; Depth* depth = nullptr; bool thr = false;   // LOOK (2.0): thr = through-mode draw
  bool fbfeed = false;   // LOOK3: 2D draw into a display-size target sampling the other buffer of the same format and stride (previous-frame feedback)
  uint64_t tsig = 0;   // LOOK2: identity of the texture this draw samples (ge_hud_sig; 0 = none or a render target)
  uint64_t hud_texels = 0;
  uint64_t audit_texture=0; // diagnostic source identity, never shader state
  wgpu::RenderPipeline pipeline; PipelineKey key;   // AOT precompile: the boot pipeline, and the draw's full key (its per-draw state is set at replay: apply_dynamic)
  uint32_t ub = 0; uint32_t first = 0, count = 0;
  wgpu::BindGroup texgroup, dstgroup;
  int32_t sc[4] = {0, 0, 0, 0};          // scaled scissor (draw), scaled region (snap)
  uint32_t stencil_ref = 0; float blend[4] = {0, 0, 0, 0}; bool use_blend = false;
  // render-to-texture snapshot of the current target before this draw, or a transfer copy (scaled pixels)
  Target* snap_src = nullptr; wgpu::Texture snap_dst; uint32_t sx = 0, sy = 0, dx = 0, dy = 0, cw = 0, ch = 0; Target* copy_dst = nullptr;
  ReEntry* re = nullptr;                 // Reinterp
  wgpu::Buffer blit_ub; wgpu::BindGroup blit_group;   // Blit (copy between targets of different scales)
};
}  // namespace
#include "ge_look.hpp"   // LOOK (2.0): include fragment (uses Target and Cmd)
#include "ge_touchhud.hpp"   // LOOK2 (2.0): include fragment (uses Target and Cmd)

// FIX17 item 6: GECORE_DUMP_STRIPS=<dir> writes the exact RGBA of every run-time-composed WxH strip (H == 32, no pack entry) as <key>.png (stored-deflate PNG,
// texels + CLUT decoded exactly as the draw samples them) so the pack side can upscale them. Dev only; off = nothing happens.
static void fix17_write_png(const std::string& path, const uint8_t* rgba, unsigned w, unsigned h) {
  static uint32_t crc_t[256]; static bool init = false;
  if (!init) { for (uint32_t n = 0; n < 256; n++) { uint32_t c = n; for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1; crc_t[n] = c; } init = true; }
  auto crc = [&](const uint8_t* b, size_t n, uint32_t c) { c = ~c; for (size_t i = 0; i < n; i++) c = crc_t[(c ^ b[i]) & 255] ^ (c >> 8); return ~c; };
  std::vector<uint8_t> raw; raw.reserve((size_t(w) * 4 + 1) * h);
  for (unsigned y = 0; y < h; y++) { raw.push_back(0); raw.insert(raw.end(), rgba + size_t(y) * w * 4, rgba + size_t(y + 1) * w * 4); }
  std::vector<uint8_t> z = {0x78, 0x01}; uint32_t a = 1, b = 0;
  for (uint8_t v : raw) { a = (a + v) % 65521; b = (b + a) % 65521; }
  for (size_t o = 0; o < raw.size(); o += 65535) { const size_t n = std::min<size_t>(65535, raw.size() - o); z.push_back(o + n >= raw.size() ? 1 : 0); z.push_back(uint8_t(n)); z.push_back(uint8_t(n >> 8)); z.push_back(uint8_t(~n)); z.push_back(uint8_t((~n) >> 8)); z.insert(z.end(), raw.begin() + o, raw.begin() + o + n); }
  uint32_t ad = (b << 16) | a; for (int i = 3; i >= 0; i--) z.push_back(uint8_t(ad >> (8 * i)));
  std::vector<uint8_t> f = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
  auto chunk = [&](const char* ty, const std::vector<uint8_t>& d) {
    for (int i = 3; i >= 0; i--) f.push_back(uint8_t(d.size() >> (8 * i)));
    std::vector<uint8_t> c(ty, ty + 4); c.insert(c.end(), d.begin(), d.end()); f.insert(f.end(), c.begin(), c.end()); const uint32_t cc = crc(c.data(), c.size(), 0); for (int i = 3; i >= 0; i--) f.push_back(uint8_t(cc >> (8 * i)));
  };
  std::vector<uint8_t> ih; for (int i = 3; i >= 0; i--) ih.push_back(uint8_t(w >> (8 * i))); for (int i = 3; i >= 0; i--) ih.push_back(uint8_t(h >> (8 * i)));
  ih.insert(ih.end(), {8, 6, 0, 0, 0}); chunk("IHDR", ih); chunk("IDAT", z); chunk("IEND", {});
  if (FILE* fp = std::fopen(path.c_str(), "wb")) { std::fwrite(f.data(), 1, f.size(), fp); std::fclose(fp); }
}
// FIX17 (1.8): SAGAS_GPU_PROF=1 per-pass GPU timestamps for the PSP path (self-contained: aurora's gpu_prof is one global frame state shared with the present thread).
// Off (env unset or no TimestampQuery feature) = nothing is created and no pass gets a timestampWrites: the frame is encoded exactly as before.
struct GeGpuProf {
  static constexpr uint32_t kMax = 192;   // passes per frame (2 timestamps each)
  struct Slot { wgpu::Buffer readback; std::vector<std::string> names; uint32_t n = 0; uint64_t field = 0; std::atomic<int> state{0}; };   // 0 free, 1 mapping
  bool on = false; wgpu::QuerySet qs; wgpu::Buffer resolve; Slot slots[4]; unsigned cur = 0; std::deque<wgpu::PassTimestampWrites> tws;
  std::mutex m; std::unordered_map<std::string, std::pair<double, uint64_t>> acc; uint64_t frames = 0; double total_ms = 0; uint64_t last_report = 0;
  struct Slow { uint64_t field; double ms; std::string text; }; std::vector<Slow> slow;
  void init(const wgpu::Device& dev) {
    const char* e = NIMBUS_DEVENV("SAGAS_GPU_PROF"); if (!e || !e[0] || e[0] == '0' || !dev.HasFeature(wgpu::FeatureName::TimestampQuery)) return;
    const wgpu::QuerySetDescriptor qd{.label = "PSP GE prof", .type = wgpu::QueryType::Timestamp, .count = kMax * 2}; qs = dev.CreateQuerySet(&qd);
    const wgpu::BufferDescriptor rd{.label = "PSP GE prof resolve", .usage = wgpu::BufferUsage::QueryResolve | wgpu::BufferUsage::CopySrc, .size = kMax * 2 * 8}; resolve = dev.CreateBuffer(&rd);
    const wgpu::BufferDescriptor bd{.label = "PSP GE prof readback", .usage = wgpu::BufferUsage::MapRead | wgpu::BufferUsage::CopyDst, .size = kMax * 2 * 8};
    for (auto& sl : slots) sl.readback = dev.CreateBuffer(&bd);
    on = true; std::fprintf(stderr, "[gpu-psp] SAGAS_GPU_PROF: per-pass timestamps on (%u passes per frame max)\n", kMax);
  }
  bool begin_frame(uint64_t field) { if (!on) return false; Slot& sl = slots[cur]; if (sl.state.load()) return false; sl.names.clear(); sl.n = 0; sl.field = field; tws.clear(); return true; }
  const wgpu::PassTimestampWrites* pass(const std::string& name) {
    Slot& sl = slots[cur]; if (sl.n >= kMax) return nullptr;
    tws.push_back({.querySet = qs, .beginningOfPassWriteIndex = sl.n * 2, .endOfPassWriteIndex = sl.n * 2 + 1}); sl.names.push_back(name); sl.n++; return &tws.back();
  }
  void end_frame(const wgpu::CommandEncoder& enc) { Slot& sl = slots[cur]; if (!sl.n) return; enc.ResolveQuerySet(qs, 0, sl.n * 2, resolve, 0); enc.CopyBufferToBuffer(resolve, 0, sl.readback, 0, sl.n * 16); sl.state.store(1); }
  void after_submit() {
    Slot& sl = slots[cur]; if (sl.state.load() != 1) return; Slot* sp = &sl;
    sl.readback.MapAsync(wgpu::MapMode::Read, 0, sl.n * 16, wgpu::CallbackMode::AllowSpontaneous, [this, sp](wgpu::MapAsyncStatus st, wgpu::StringView) {
      if (st == wgpu::MapAsyncStatus::Success) {
        const uint64_t* t = static_cast<const uint64_t*>(sp->readback.GetConstMappedRange(0, sp->n * 16)); double tot = 0; std::string txt;
        std::lock_guard<std::mutex> lk(m);
        for (uint32_t i = 0; i < sp->n; i++) { const double ms = t[i * 2 + 1] > t[i * 2] ? double(t[i * 2 + 1] - t[i * 2]) / 1e6 : 0; auto& a = acc[sp->names[i]]; a.first += ms; a.second++; tot += ms;
          if (ms >= 0.5) { char b[96]; std::snprintf(b, sizeof b, " [%s %.1f]", sp->names[i].c_str(), ms); txt += b; } }
        frames++; total_ms += tot; if (tot >= 14.0 && slow.size() < 400) { slow.push_back({sp->field, tot, txt}); std::fprintf(stderr, "[gpu-psp] frame field %llu %.1f ms:%s\n", (unsigned long long)sp->field, tot, txt.c_str()); }
        if (frames - last_report >= 600) { last_report = frames; report_locked(); }
        sp->readback.Unmap();
      }
      sp->state.store(0); });
    cur = (cur + 1) % 4;
  }
  void report_locked() {
    std::vector<std::pair<std::string, std::pair<double, uint64_t>>> v(acc.begin(), acc.end()); std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second.first > b.second.first; });
    std::fprintf(stderr, "[gpu-psp] %llu frames timed, %.2f ms GPU per frame:", (unsigned long long)frames, total_ms / double(frames));
    for (size_t i = 0; i < v.size() && i < 14; i++) std::fprintf(stderr, " | %s %.2f ms (x%.2f)", v[i].first.c_str(), v[i].second.first / double(frames), double(v[i].second.second) / double(frames));
    std::fprintf(stderr, "\n"); slow.clear();
  }
};
struct GeRenderer::Impl {
  // FASTROWS discovery harvest (env GECORE_ROWS_HARVEST=path): cumulative emitted-pass shapes.
  const char* rows_dump_path = NIMBUS_DEVENV("GECORE_ROWS_HARVEST");
  std::map<fastrows::Use, uint64_t> rows_seen; uint64_t rows_passes = 0, rows_off_passes = 0;
  const fastrows::RowSet& discovery_rows() const {
    return opt.row_set == &fastrows::kBleachRows ? fastrows::kBleachRows : fastrows::kGvgRows;
  }
  void note_pass(const GeUniforms& u, fastrows::TextureRoute route, uint32_t sampler_key, const PipelineKey& pk) {
    if (!rows_dump_path) return;
    StaticKey sk; if (!resolve_static(pk, u.flags[0], u.flags[2], caps, &sk)) return;
    fastrows::Use use{fastrows::draw_shape(u, route, sampler_key, 0), sk.topology, sk.has_depth, sk.program, sk.blend};
    rows_seen[use]++; rows_passes++;
    const auto row_idx = fastrows::exact_row(discovery_rows(), use, caps, opt.row_class ? opt.row_class : fastrows::kDesktop);   // 2.2 (MERGE lane B1): the device's own class
    if (!row_idx || *row_idx >= row_pipelines.size() || !row_pipelines[*row_idx]) rows_off_passes++;   // off = the draw does not take a BUILT row pipeline (the DBG_ROWS measure; the table alone read 0 off on the phones while no row pipeline existed, d58)
  }
  ~Impl() {
    if (!rows_dump_path) return;
    FILE* fp = std::fopen(rows_dump_path, "w");
    if (!fp) return;
    std::fprintf(fp, "{\"version\":\"psp-fullshape-v3.discovery.0\",\"class\":%u,\"row_set\":\"%s\",\"passes\":%llu,\"distinct\":%zu,\"off_row_passes\":%llu,\"rows\":[", unsigned(opt.row_class ? opt.row_class : fastrows::kDesktop), std::string(discovery_rows().version).c_str(), (unsigned long long)rows_passes, rows_seen.size(), (unsigned long long)rows_off_passes);
    bool first = true;
    for (auto& [use, count] : rows_seen) {
      std::fprintf(fp, "%s{\"shape\":\"", first ? "" : ","); first = false;
      for (uint32_t w : use.shape.words) std::fprintf(fp, "%08x", w);
      std::fprintf(fp, "\",\"topology\":%u,\"has_depth\":%u,\"program\":%u,\"blend\":%u,\"passes\":%llu}", use.topology, use.has_depth, use.program, use.blend, (unsigned long long)count);
    }
    std::fprintf(fp, "]}\n");
    std::fclose(fp);
  }
  wgpu::Device dev; wgpu::Queue queue; GeRenderOptions opt; GeFrameStats st; GeGpuProf gp;   // FIX17
  wgpu::ShaderModule module, module_ds, blit_module, re_module, sync_module, sblit_module; bool has_dual = false;   // 2.0 GS P6: module_ds / has_dual   // (+ mm_module below)
  wgpu::BindGroupLayout ub_layout, tex_layout, dst_layout, blit_layout, re_layout, sync_layout, sblit_layout;
  wgpu::PipelineLayout layout, rmw_layout, blit_pl, re_pl, sync_pl, sblit_pl;
  wgpu::RenderPipeline blit_pipeline, blit_aa_pipeline, re_pipeline, sblit_pipeline;
  const bool blit_aa_on = [] { const char* e = NIMBUS_DEVENV("NIMBUS_PSP_AA"); return !(e && e[0] == '0'); }();   // baked light AA on the display blit (NIMBUS_PSP_AA=0 off)
  // AOT precompile (plan step 3): EVERY pipeline of this renderer is created in the constructor (init(), build_draw_set(), the look
  // passes) and none afterwards: nimbus::pipes::lock() aborts on a later creation. boot_pipelines: the draw set, by static_key_id.
  // Shader variants (ge_regs.hpp Variant): the uber shader with the texture flag and texture function folded (override FMASK / FVAL /
  // TFN), a fixed list of five. F_CLEAR is never folded: folding it changed 52 sub-pixels of one bottom-row PSP pixel on Adreno 650
  // (NOTES-RENDERPERF.md).
  wgpu::RenderPipeline sync_pipe; wgpu::BindGroupLayout sync_param_layout; wgpu::Buffer sync_params; wgpu::BindGroup sync_param_group;
  std::unordered_map<uint32_t, wgpu::RenderPipeline> boot_pipelines; BootCaps caps; double boot_ms = 0; unsigned boot_threads = 1;
  uint32_t dbg_n = 0;
  const size_t hd_budget = [] { const char* e = NIMBUS_DEVENV("NIMBUS_PSP_TEX_BUDGET_MB"); const long mb = e && *e ? std::atol(e) : 8; return size_t(mb > 0 ? mb : 8) << 20; }();
  size_t hd_frame_bytes = 0;
  // Immutable compressed stock is installed only at the explicit load barrier.
  bool pack_preloading = false, pack_ready = false, play_started = false, pack_failed = false;
  size_t pack_batch_bytes = 0; uint64_t pack_local_bytes=0,pack_total_bytes=0; std::string pack_error;
  void pack_failure(const std::string& why) {
    if (!pack_failed) { pack_error=why;std::fprintf(stderr, "[psp] PACK PRELOAD FAILED: %s\n", why.c_str()); }
    pack_failed = true;
  }
  void pack_error_scopes() {
    dev.PushErrorScope(wgpu::ErrorFilter::OutOfMemory);
    dev.PushErrorScope(wgpu::ErrorFilter::Validation);
    dev.PushErrorScope(wgpu::ErrorFilter::Internal);
  }
  bool drain_pack_uploads(std::string* message) {
    struct Wait { std::mutex m; std::condition_variable cv; unsigned pending = 4; std::string error; };
    const auto wait = std::make_shared<Wait>();
    auto done = [wait](const std::string& error) {
      std::lock_guard<std::mutex> lock(wait->m); if (!error.empty()) wait->error += error + "; ";
      --wait->pending; wait->cv.notify_all();
    };
    for (unsigned i = 0; i < 3; i++) dev.PopErrorScope(wgpu::CallbackMode::AllowSpontaneous,
      [done](wgpu::PopErrorScopeStatus status, wgpu::ErrorType type, wgpu::StringView text) {
        const std::string why = text.data ? std::string(text.data, text.length == wgpu::kStrlen ? std::strlen(text.data) : text.length) : "";
        done(status == wgpu::PopErrorScopeStatus::Success && type == wgpu::ErrorType::NoError ? "" : "GPU texture allocation/upload error: " + why);
      });
    queue.Submit(0, nullptr); // submit every queued WriteTexture before opening play
    queue.OnSubmittedWorkDone(wgpu::CallbackMode::AllowSpontaneous,
      [done](wgpu::QueueWorkDoneStatus status, wgpu::StringView text) {
        const std::string why = text.data ? std::string(text.data, text.length == wgpu::kStrlen ? std::strlen(text.data) : text.length) : "";
        done(status == wgpu::QueueWorkDoneStatus::Success ? "" : "GPU preload completion failed: " + why);
      });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    for (;;) {
      dev.Tick();
      std::unique_lock<std::mutex> lock(wait->m);
      if (!wait->pending) { if (message) *message = wait->error; return wait->error.empty(); }
      if (wait->cv.wait_until(lock, std::min(deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(2))) == std::cv_status::timeout && std::chrono::steady_clock::now() >= deadline) {
        if (message) *message = "GPU pack preload did not complete before the load deadline";
        return false;
      }
    }
  }
  TexEntry resident_entry(const GeReplacement& image) {
    TexEntry e;
    if (!image.resident || image.pending || image.resident->device() != dev.Get()) {
      pack_failure("a pack draw did not name a preloaded GPU image from this device"); return e;
    }
    const auto& stock = *image.resident;
    if (image.w != stock.width() || image.h != stock.height() || image.levels != stock.levels()) {
      pack_failure("pack resident metadata differs from the completed GPU stock"); return e;
    }
    e.tex = stock.texture(); e.view = stock.view(); e.w = stock.width(); e.h = stock.height();
    e.logical_w=stock.width();e.logical_h=stock.height();e.pack_uv[0]=float(stock.width())/stock.physical_width();e.pack_uv[1]=float(stock.height())/stock.physical_height();
    e.levels = stock.levels(); e.amax = stock.alpha_max(); e.replaced = true;
    return e;
  }
  const bool hd_mips = [] { const char* e = NIMBUS_DEVENV("NIMBUS_PSP_TEX_MIPS"); return !(e && e[0] == '0'); }();   // HD-LIVE-2: =0 disables trilinear sampling of replacement chains (before/after proofs)
  const int dbg_tex = [] { const char* e = NIMBUS_DEVENV("NIMBUS_PSP_TEX_DEBUG"); return !e ? 0 : std::string(e) == "tint" ? 1 : std::string(e) == "density" ? 2 : 0; }();   // HD-LIVE proof mode: draws whose texture is an HD replacement get a magenta/green 8 px checker tint
  std::unordered_map<uint64_t, std::unique_ptr<Target>> targets;
  std::unordered_map<uint64_t, std::unique_ptr<Depth>> depths;
  std::unordered_map<uint64_t, TexEntry> textures;
  // Live real-time AI upscaling (Scout V2.1 / Worker V2): strictly async background worker + 4x cache keyed by (tex_key, ai_mode, opaque_tag).
  struct AiPendingMeta {
    unsigned w = 0, h = 0, amax = 255;
    uint8_t cls = 5, psm = 0;
    uint64_t queued_frame = 0;
  };
  struct AiSlotHist { uint64_t frame = 0, last_hash = 0, stream_until = 0; uint32_t streak = 0; };
  std::unordered_map<uint64_t, TexEntry> ai_textures;
  std::unordered_map<uint64_t, AiPendingMeta> ai_pending;
  std::unordered_map<uint32_t, AiSlotHist> ai_slot_hist;
  uint32_t ai_enqueues_this_frame = 0;
  size_t ai_src_bytes = 0;
  uint32_t max_tex_dim = 8192;
  static uint32_t psm_to_format_id(uint8_t psm) {
    switch (psm) {
      case 0: return 11;  // psp_5650
      case 1: return 12;  // psp_5551
      case 2: return 13;  // psp_4444
      case 3: return 0;   // rgba8_direct (GU_PSM_8888)
      case 4: return 9;   // psp_t4
      case 5: return 10;  // psp_t8
      case 8: return 14;  // psp_dxt1
      default: return 18;
    }
  }
  void clear_ai_cache_impl() {
    ai_textures.clear();
    ai_pending.clear();
    ai_slot_hist.clear();
    if (opt.ai.cancel) opt.ai.cancel(opt.ai.user);
  }
  void evict_ai_textures() {
#if defined(__ANDROID__)
    static constexpr uint64_t kAiBytesBudget = 128ull << 20;
    static constexpr size_t kAiMaxCount = 256u;
#else
    static constexpr uint64_t kAiBytesBudget = 384ull << 20;
    static constexpr size_t kAiMaxCount = 512u;
#endif
    uint64_t abytes = 0;
    for (const auto& kv : ai_textures) abytes += uint64_t(kv.second.w) * kv.second.h * 4u;
    if (abytes <= kAiBytesBudget && ai_textures.size() <= kAiMaxCount) return;
    std::vector<std::pair<uint64_t, uint64_t>> by_age;
    by_age.reserve(ai_textures.size());
    for (const auto& kv : ai_textures) {
      if (kv.second.last_frame != frame_no) by_age.emplace_back(kv.second.last_frame, kv.first);
    }
    std::sort(by_age.begin(), by_age.end());
    for (const auto& a : by_age) {
      if (abytes <= kAiBytesBudget && ai_textures.size() <= kAiMaxCount * 3u / 4u) break;
      auto it = ai_textures.find(a.second);
      if (it != ai_textures.end()) {
        abytes -= uint64_t(it->second.w) * it->second.h * 4u;
        ai_textures.erase(it);
      }
    }
  }
  void drain_ai_completed() {
    if (opt.ai.mode == 0u || !opt.ai.poll || (opt.tier && opt.resolver)) return;
    // Expire stale pending entries if background queue dropped them.
    if (!ai_pending.empty() && (frame_no % 60u) == 0u) {
      for (auto it = ai_pending.begin(); it != ai_pending.end();) {
        if (frame_no > it->second.queued_frame && (frame_no - it->second.queued_frame) > 600u) it = ai_pending.erase(it);
        else ++it;
      }
    }
    const uint32_t max_uploads = opt.ai.upload_budget ? opt.ai.upload_budget : 2u;
    const uint64_t max_bytes = opt.ai.upload_bytes_budget ? opt.ai.upload_bytes_budget : (4ull << 20);
    uint32_t uploaded = 0;
    uint64_t bytes = 0;
    while (uploaded < max_uploads && bytes < max_bytes) {
      uint64_t out_key = 0;
      uint32_t out_w = 0, out_h = 0;
      std::vector<uint8_t> rgba;
      if (!opt.ai.poll(opt.ai.user, opt.ai.mode, &out_key, &out_w, &out_h, &rgba)) break;
      auto pit = ai_pending.find(out_key);
      if (pit == ai_pending.end()) continue;
      const AiPendingMeta meta = pit->second;
      ai_pending.erase(pit);
      if (out_w != meta.w * 4u || out_h != meta.h * 4u || rgba.size() != size_t(out_w) * out_h * 4u) continue;
      if (out_w > max_tex_dim || out_h > max_tex_dim) continue;
      TexEntry ae = make_texture(rgba.data(), out_w, out_h, nullptr, 1);
      ae.amax = meta.amax;
      ae.cls = meta.cls;
      ae.psm = meta.psm;
      ae.last_frame = frame_no;
      ae.ai_upscaled = true;
      ai_textures[out_key] = std::move(ae);
      evict_ai_textures();
      ++uploaded;
      bytes += rgba.size();
    }
    if (uploaded > 0u) tex_memo_map.clear();
  }
  NgeTexKeyCache* texkey_cache = nullptr;                  // HD-RUNTIME: memo of the canonical keys (single-threaded, renderer thread)
  std::vector<std::unique_ptr<ReEntry>> re_pool;
  // PERF17: feedback snapshot textures (a pass cannot sample its own attachment) are pooled by size instead of created per draw (a fresh 34 MB texture at 8x cost 10-20 ms at first use)
  struct SnapTex { wgpu::Texture tex; wgpu::TextureView view; unsigned w = 0, h = 0; uint64_t frame = 0; };
  std::vector<std::unique_ptr<SnapTex>> snap_pool;
  // PERF17: coarse object-ID min/max pyramid of the scene target (16x16 blocks, RG8: min, max of the ID in alpha bits 0..6). The STROKE pass
  // returns "no ink" without its tap search for every pixel whose (2*width+1)^2 neighbourhood lies in blocks of one single ID (exact: the full
  // search would find no ID change there either). Built once per scene generation, only when a stroke mask is (re)built.
  struct IdMM { wgpu::Texture t1, t2; wgpu::TextureView v1, v2; unsigned w1 = 0, h1 = 0, w2 = 0, h2 = 0, sw = 0, sh = 0; const void* src = nullptr; uint64_t gen = 0, stamp = 0;
                wgpu::BindGroup g1, g2; wgpu::Texture dt; wgpu::TextureView dv; } idmm;
  wgpu::ShaderModule mm_module; wgpu::BindGroupLayout mm_layout; wgpu::PipelineLayout mm_pl; wgpu::RenderPipeline mm1_pipeline, mm2_pipeline;
  std::unordered_map<uint32_t, wgpu::Sampler> samplers;
  TexEntry white;   // untextured draws
  wgpu::Buffer vbuf, ibuf, ubuf; size_t vcap = 0, icap = 0, ucap = 0; wgpu::BindGroup ub_group; const void* ub_group_key = nullptr;
  std::array<wgpu::Texture, 3> pics; std::array<wgpu::TextureView, 3> pic_views; unsigned pic_slot = 0; wgpu::Texture picture; wgpu::TextureView picture_view;
  GeTextRunPlan text_plan_;
  std::map<std::string,TexEntry> text_images_;
  struct SourceSnapshot { NimbusGeTexture texture{}; std::vector<uint8_t> bytes; uint64_t used=0; };
  std::map<std::array<uint64_t,8>,SourceSnapshot> source_snapshots_;
  size_t source_snapshot_bytes_=0;
  GeTouchHud thud_;   // LOOK2
  GeLook look_; float pic_crop[4] = {0, 0, 1, 1}; unsigned pic_w = 0, pic_h = 0;   // LOOK (2.0)
  // linear_pic: 2.0, the bilinear present of every PSP picture
  wgpu::Sampler nearest, linear_pic; wgpu::Buffer rect_buf; uint64_t frame_no = 0, stamp = 0;
  bool dedupe_seen = false;
  // per-frame scratch
  std::vector<GeVertex> verts; std::vector<uint32_t> indices; std::vector<uint8_t> ubo; std::unordered_map<uint64_t, uint32_t> ub_dedup; uint32_t last_ub = UINT32_MAX;
  std::vector<Cmd> cmds; std::vector<std::pair<wgpu::Texture, wgpu::TextureView>> frame_temps; std::vector<int32_t> boxes;
  std::vector<std::unique_ptr<Target>> retired;

  // PERF ablation (-directed, 2026-11-05; dev diagnostics, picture is WRONG by design): GECORE_ABL bits 1 = skip draws that sample a
  // render target (the outline / effect composites), 2 = skip the display blit (present stays black), 4 = no reinterpret passes.
  const int outline_env = [] { const char* e = NIMBUS_DEVENV("NIMBUS_PSP_OUTLINE"); return e && *e ? int(std::clamp(std::atoi(e), 0, 8)) : -1; }();   // OUTLINE A/B override
  // OUTLINE: scale of the bits-consumed outline chain (1 = legacy 1x rebuilds); never above the frame scale
  const bool stroke_on = [] { const char* e = NIMBUS_DEVENV("NIMBUS_PSP_STROKE"); return !(e && e[0] == '0'); }();   // STROKE A/B: =0 keeps the game's offset band
  const bool getenv_nofast = NIMBUS_DEVENV("PERF_NOFASTA") != nullptr;
  unsigned outline_scale() const { const unsigned o = outline_env >= 0 ? unsigned(outline_env) : opt.outline_scale; return std::clamp(std::min(o, opt.scale), 1u, 8u); }
  // A texture read whose texels map 1:1 onto the target's pixels (same bits per texel as the target's pixels, linear, row pitch = stride):
  // its reinterpretation can be rebuilt per internal pixel (OUTLINE).
  static bool texel_aligned(uint32_t tpsm, uint32_t swizzle, uint32_t bufw, uint32_t tgt_psm, uint32_t stride) {
    const unsigned bits = (tpsm == 3 || tpsm == 7) ? 32u : (tpsm <= 2 || tpsm == 6) ? 16u : 0u;
    return bits && !swizzle && bufw == stride && bits == target_bpp(tgt_psm & 3) * 8;
  }
  unsigned abl = 0; uint64_t area_dump_field = 0, fs_from = 0, fs_to = 0; GeFrameStats fs_prev{}; double fs_tcpu_last = 0, ph_fetch = 0, ph_tex = 0, ph_interp = 0, ph_upload = 0, ph_submit = 0, ph_remap = 0;
  Impl(wgpu::Device d, wgpu::Queue q) : dev(std::move(d)), queue(std::move(q)) {
    wgpu::Limits lim{}; if (dev.GetLimits(&lim) == wgpu::Status::Success && lim.maxTextureDimension2D >= 2048u) max_tex_dim = lim.maxTextureDimension2D;
    gp.init(dev); keep_heap_warm(); if (const char* e = NIMBUS_DEVENV("GECORE_ABL")) abl = unsigned(std::strtoul(e, nullptr, 0));
    if (const char* e = NIMBUS_DEVENV("GECORE_AREA_DUMP")) area_dump_field = std::strtoull(e, nullptr, 0);
    if (const char* e = NIMBUS_DEVENV("GECORE_FRAME_STATS")) { char* c = nullptr; fs_from = std::strtoull(e, &c, 0); fs_to = (c && *c == ':') ? std::strtoull(c + 1, nullptr, 0) : fs_from; }
    init(); build_draw_set(); look_.prepare(dev, queue); prewarm_staging(); }

  wgpu::ShaderModule shader(const char* code, const char* label) {
    wgpu::ShaderSourceWGSL src; src.code = code;
    const wgpu::ShaderModuleDescriptor md{.nextInChain = &src, .label = label}; return nimbus::pipes::timed_module(nimbus::pipes::kGe, "gecore", [&] { return dev.CreateShaderModule(&md); });
  }
  void init() {
    module = shader(kGeWgsl, "PSP GE uber shader"); blit_module = shader(kGeBlitWgsl, "PSP GE display blit");
    // 2.0 GS P6: single-pass stencil-value draws where the device has dual-source blending (GECORE_NO_DUAL=1: the two-pass path, A/B)
    has_dual = dev.HasFeature(wgpu::FeatureName::DualSourceBlending) && !NIMBUS_DEVENV("GECORE_NO_DUAL");
    if (has_dual) module_ds = shader((std::string(kGeDualEnable) + kGeWgsl + kGeDualWgsl).c_str(), "PSP GE uber shader (dual source)");
    re_module = shader(kGeReinterpretWgsl, "PSP GE reinterpret"); sync_module = shader(kGeStencilSyncWgsl, "PSP GE stencil sync");
    sblit_module = shader(kGeScaleBlitWgsl, "PSP GE scale blit");
    const wgpu::BindGroupLayoutEntry ue{.binding = 0, .visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment,
      .buffer = {.type = wgpu::BufferBindingType::Uniform, .hasDynamicOffset = true, .minBindingSize = sizeof(GeUniforms)}};
    const wgpu::BindGroupLayoutDescriptor ul{.label = "PSP GE draw uniforms", .entryCount = 1, .entries = &ue}; ub_layout = dev.CreateBindGroupLayout(&ul);
    const wgpu::BindGroupLayoutEntry te[2] = {{.binding = 0, .visibility = wgpu::ShaderStage::Fragment, .texture = {.sampleType = wgpu::TextureSampleType::Float, .viewDimension = wgpu::TextureViewDimension::e2D}},
      {.binding = 1, .visibility = wgpu::ShaderStage::Fragment, .sampler = {.type = wgpu::SamplerBindingType::Filtering}}};
    const wgpu::BindGroupLayoutDescriptor tl{.label = "PSP GE texture", .entryCount = 2, .entries = te}; tex_layout = dev.CreateBindGroupLayout(&tl);
    const wgpu::BindGroupLayoutEntry de{.binding = 0, .visibility = wgpu::ShaderStage::Fragment, .texture = {.sampleType = wgpu::TextureSampleType::UnfilterableFloat, .viewDimension = wgpu::TextureViewDimension::e2D}};
    const wgpu::BindGroupLayoutDescriptor dl{.label = "PSP GE rmw destination", .entryCount = 1, .entries = &de}; dst_layout = dev.CreateBindGroupLayout(&dl);
    { const wgpu::BindGroupLayout groups[2] = {ub_layout, tex_layout};
      const wgpu::PipelineLayoutDescriptor pld{.label = "PSP GE draw", .bindGroupLayoutCount = 2, .bindGroupLayouts = groups}; layout = dev.CreatePipelineLayout(&pld); }
    { const wgpu::BindGroupLayout groups[3] = {ub_layout, tex_layout, dst_layout};
      const wgpu::PipelineLayoutDescriptor pld{.label = "PSP GE rmw draw", .bindGroupLayoutCount = 3, .bindGroupLayouts = groups}; rmw_layout = dev.CreatePipelineLayout(&pld); }
    // display blit
    const wgpu::BindGroupLayoutEntry be[3] = {{.binding = 0, .visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment, .buffer = {.type = wgpu::BufferBindingType::Uniform, .minBindingSize = 16}},
      {.binding = 1, .visibility = wgpu::ShaderStage::Fragment, .texture = {.sampleType = wgpu::TextureSampleType::Float, .viewDimension = wgpu::TextureViewDimension::e2D}},
      {.binding = 2, .visibility = wgpu::ShaderStage::Fragment, .sampler = {.type = wgpu::SamplerBindingType::Filtering}}};
    const wgpu::BindGroupLayoutDescriptor bl{.label = "PSP GE blit", .entryCount = 3, .entries = be}; blit_layout = dev.CreateBindGroupLayout(&bl);
    const wgpu::PipelineLayoutDescriptor bpl{.label = "PSP GE blit", .bindGroupLayoutCount = 1, .bindGroupLayouts = &blit_layout}; blit_pl = dev.CreatePipelineLayout(&bpl);
    { const wgpu::ColorTargetState ct{.format = kColor, .writeMask = wgpu::ColorWriteMask::All};
      const wgpu::FragmentState fs{.module = blit_module, .entryPoint = "fs_blit", .targetCount = 1, .targets = &ct};
      const wgpu::RenderPipelineDescriptor rp{.label = "PSP GE display blit", .layout = blit_pl, .vertex = {.module = blit_module, .entryPoint = "vs_blit"},
        .primitive = {.topology = wgpu::PrimitiveTopology::TriangleList}, .fragment = &fs};
      blit_pipeline = nimbus::pipes::timed(nimbus::pipes::kGe, "blit", nullptr, 0, [&] { return dev.CreateRenderPipeline(&rp); });
      const wgpu::FragmentState fsa{.module = blit_module, .entryPoint = "fs_blit_aa", .targetCount = 1, .targets = &ct};
      wgpu::RenderPipelineDescriptor rpa = rp; rpa.label = "PSP GE display blit (AA)"; rpa.fragment = &fsa; blit_aa_pipeline = nimbus::pipes::timed(nimbus::pipes::kGe, "blit-aa", nullptr, 0, [&] { return dev.CreateRenderPipeline(&rpa); }); }
    // reinterpretation
    { const wgpu::BindGroupLayoutEntry re[5] = {{.binding = 0, .visibility = wgpu::ShaderStage::Fragment, .buffer = {.type = wgpu::BufferBindingType::Uniform, .minBindingSize = sizeof(ReUniform)}},
        {.binding = 1, .visibility = wgpu::ShaderStage::Fragment, .texture = {.sampleType = wgpu::TextureSampleType::UnfilterableFloat, .viewDimension = wgpu::TextureViewDimension::e2D}},
        {.binding = 3, .visibility = wgpu::ShaderStage::Fragment, .texture = {.sampleType = wgpu::TextureSampleType::UnfilterableFloat, .viewDimension = wgpu::TextureViewDimension::e2D}},   // STROKE: the scene target (object-ID alpha)
        {.binding = 2, .visibility = wgpu::ShaderStage::Fragment, .buffer = {.type = wgpu::BufferBindingType::ReadOnlyStorage, .minBindingSize = 4}},
        {.binding = 4, .visibility = wgpu::ShaderStage::Fragment, .texture = {.sampleType = wgpu::TextureSampleType::UnfilterableFloat, .viewDimension = wgpu::TextureViewDimension::e2D}}};   // PERF17: ID min/max pyramid
      const wgpu::BindGroupLayoutDescriptor rl{.label = "PSP GE reinterpret", .entryCount = 5, .entries = re}; re_layout = dev.CreateBindGroupLayout(&rl);
      const wgpu::PipelineLayoutDescriptor rpl{.label = "PSP GE reinterpret", .bindGroupLayoutCount = 1, .bindGroupLayouts = &re_layout}; re_pl = dev.CreatePipelineLayout(&rpl);
      const wgpu::ColorTargetState ct{.format = kColor, .writeMask = wgpu::ColorWriteMask::All};
      const wgpu::FragmentState fs{.module = re_module, .entryPoint = "fs_reinterpret", .targetCount = 1, .targets = &ct};
      const wgpu::RenderPipelineDescriptor rp{.label = "PSP GE reinterpret", .layout = re_pl, .vertex = {.module = re_module, .entryPoint = "vs_full"},
        .primitive = {.topology = wgpu::PrimitiveTopology::TriangleList}, .fragment = &fs};
      re_pipeline = nimbus::pipes::timed(nimbus::pipes::kGe, "reinterpret", nullptr, 0, [&] { return dev.CreateRenderPipeline(&rp); }); }
    // PERF17: ID min/max pyramid passes
    { mm_module = shader(kGeIdMinMaxWgsl, "PSP GE ID min/max");
      const wgpu::BindGroupLayoutEntry me{.binding = 0, .visibility = wgpu::ShaderStage::Fragment, .texture = {.sampleType = wgpu::TextureSampleType::UnfilterableFloat, .viewDimension = wgpu::TextureViewDimension::e2D}};
      const wgpu::BindGroupLayoutDescriptor ml{.label = "PSP GE ID min/max", .entryCount = 1, .entries = &me}; mm_layout = dev.CreateBindGroupLayout(&ml);
      const wgpu::PipelineLayoutDescriptor mpl{.label = "PSP GE ID min/max", .bindGroupLayoutCount = 1, .bindGroupLayouts = &mm_layout}; mm_pl = dev.CreatePipelineLayout(&mpl);
      const wgpu::ColorTargetState ct{.format = wgpu::TextureFormat::RG8Unorm, .writeMask = wgpu::ColorWriteMask::All};
      for (int k = 0; k < 2; k++) {
        const wgpu::FragmentState fs{.module = mm_module, .entryPoint = k ? "fs_mm2" : "fs_mm1", .targetCount = 1, .targets = &ct};
        const wgpu::RenderPipelineDescriptor rp{.label = "PSP GE ID min/max", .layout = mm_pl, .vertex = {.module = mm_module, .entryPoint = "vs_full"},
          .primitive = {.topology = wgpu::PrimitiveTopology::TriangleList}, .fragment = &fs};
        (k ? mm2_pipeline : mm1_pipeline) = nimbus::pipes::timed(nimbus::pipes::kGe, "idminmax", nullptr, 0, [&] { return dev.CreateRenderPipeline(&rp); }); }
      const wgpu::TextureDescriptor td{.label = "PSP GE ID min/max (unused)", .usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding, .dimension = wgpu::TextureDimension::e2D, .size = {1, 1, 1}, .format = wgpu::TextureFormat::RG8Unorm};
      idmm.dt = dev.CreateTexture(&td); idmm.dv = idmm.dt.CreateView(); }
    // stencil sync. AOT precompile: ONE pipeline, created here (it used to be one per bit and format, created at first use). The bit
    // and the target format are uniforms (group 1, one 256-byte slot per bit x format, picked by dynamic offset); the stencil write
    // mask of each bit is set per draw (NimbusSetStencilState).
    { const wgpu::BindGroupLayoutEntry se{.binding = 0, .visibility = wgpu::ShaderStage::Fragment, .texture = {.sampleType = wgpu::TextureSampleType::UnfilterableFloat, .viewDimension = wgpu::TextureViewDimension::e2D}};
      const wgpu::BindGroupLayoutDescriptor sl{.label = "PSP GE stencil sync", .entryCount = 1, .entries = &se}; sync_layout = dev.CreateBindGroupLayout(&sl);
      const wgpu::BindGroupLayoutEntry pe{.binding = 0, .visibility = wgpu::ShaderStage::Fragment, .buffer = {.type = wgpu::BufferBindingType::Uniform, .hasDynamicOffset = true, .minBindingSize = 16}};
      const wgpu::BindGroupLayoutDescriptor pl2{.label = "PSP GE stencil sync params", .entryCount = 1, .entries = &pe}; sync_param_layout = dev.CreateBindGroupLayout(&pl2);
      const wgpu::BindGroupLayout groups[2] = {sync_layout, sync_param_layout};
      const wgpu::PipelineLayoutDescriptor spl{.label = "PSP GE stencil sync", .bindGroupLayoutCount = 2, .bindGroupLayouts = groups}; sync_pl = dev.CreatePipelineLayout(&spl);
      std::vector<uint32_t> pv(9 * 4 * 64, 0u);   // slot (bit * 4 + psm): {bit, psm, 0, 0}; bit 8 = the clear pass
      for (uint32_t bit = 0; bit < 9; bit++) for (uint32_t psm = 0; psm < 4; psm++) { pv[(bit * 4 + psm) * 64] = bit; pv[(bit * 4 + psm) * 64 + 1] = psm; }
      const wgpu::BufferDescriptor pb{.label = "PSP GE stencil sync params", .usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst, .size = pv.size() * 4}; sync_params = dev.CreateBuffer(&pb);
      queue.WriteBuffer(sync_params, 0, pv.data(), pv.size() * 4);
      const wgpu::BindGroupEntry ge{.binding = 0, .buffer = sync_params, .offset = 0, .size = 16};
      const wgpu::BindGroupDescriptor gd{.label = "PSP GE stencil sync params", .layout = sync_param_layout, .entryCount = 1, .entries = &ge}; sync_param_group = dev.CreateBindGroup(&gd);
      const wgpu::FragmentState fs{.module = sync_module, .entryPoint = "fs_sync", .targetCount = 0};
      const wgpu::StencilFaceState f{.compare = wgpu::CompareFunction::Always, .failOp = wgpu::StencilOperation::Keep, .depthFailOp = wgpu::StencilOperation::Keep, .passOp = wgpu::StencilOperation::Replace};
      wgpu::DepthStencilState ds{.format = kDepth, .depthWriteEnabled = wgpu::OptionalBool::False, .depthCompare = wgpu::CompareFunction::Always,
        .stencilFront = f, .stencilBack = f, .stencilReadMask = 0xFF, .stencilWriteMask = 0xFF};
      const wgpu::RenderPipelineDescriptor rp{.label = "PSP GE stencil sync", .layout = sync_pl, .vertex = {.module = sync_module, .entryPoint = "vs_full"},
        .primitive = {.topology = wgpu::PrimitiveTopology::TriangleList}, .depthStencil = &ds, .fragment = &fs};
      sync_pipe = nimbus::pipes::timed(nimbus::pipes::kGe, "stencil-sync", nullptr, 0, [&] { return dev.CreateRenderPipeline(&rp); }); }
    // scale blit (target -> target copy across internal scales)
    { const wgpu::BindGroupLayoutEntry sb[2] = {{.binding = 0, .visibility = wgpu::ShaderStage::Fragment, .buffer = {.type = wgpu::BufferBindingType::Uniform, .minBindingSize = 32}},
        {.binding = 1, .visibility = wgpu::ShaderStage::Fragment, .texture = {.sampleType = wgpu::TextureSampleType::UnfilterableFloat, .viewDimension = wgpu::TextureViewDimension::e2D}}};
      const wgpu::BindGroupLayoutDescriptor sl{.label = "PSP GE scale blit", .entryCount = 2, .entries = sb}; sblit_layout = dev.CreateBindGroupLayout(&sl);
      const wgpu::PipelineLayoutDescriptor spl{.label = "PSP GE scale blit", .bindGroupLayoutCount = 1, .bindGroupLayouts = &sblit_layout}; sblit_pl = dev.CreatePipelineLayout(&spl);
      const wgpu::ColorTargetState ct{.format = kColor, .writeMask = wgpu::ColorWriteMask::All};
      const wgpu::FragmentState fs{.module = sblit_module, .entryPoint = "fs_sblit", .targetCount = 1, .targets = &ct};
      const wgpu::RenderPipelineDescriptor rp{.label = "PSP GE scale blit", .layout = sblit_pl, .vertex = {.module = sblit_module, .entryPoint = "vs_full"},
        .primitive = {.topology = wgpu::PrimitiveTopology::TriangleList}, .fragment = &fs};
      sblit_pipeline = nimbus::pipes::timed(nimbus::pipes::kGe, "scale-blit", nullptr, 0, [&] { return dev.CreateRenderPipeline(&rp); }); }
    const wgpu::SamplerDescriptor sd{.label = "PSP GE nearest", .magFilter = wgpu::FilterMode::Nearest, .minFilter = wgpu::FilterMode::Nearest};
    nearest = dev.CreateSampler(&sd);
    { wgpu::SamplerDescriptor ld = sd; ld.label = "PSP GE picture (bilinear present)"; ld.magFilter = wgpu::FilterMode::Linear; ld.minFilter = wgpu::FilterMode::Linear; linear_pic = dev.CreateSampler(&ld); }
    const wgpu::BufferDescriptor rb{.label = "PSP GE blit rect", .usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst, .size = 16}; rect_buf = dev.CreateBuffer(&rb);
    const uint8_t px[4] = {255, 255, 255, 255}; white = make_texture(px, 1, 1, nullptr, 1);
  }

  // HD replacement with a contiguous chain (level 0 then each mip, tightly packed)
  TexEntry make_texture_chain(const uint8_t* base, unsigned w, unsigned h, unsigned levels, unsigned source_addr=0) {
    std::vector<std::vector<uint8_t>> none; std::vector<const uint8_t*> ptr(levels); size_t off = 0;
    for (unsigned l = 0; l < levels; l++) { ptr[l] = base + off; off += size_t(std::max(1u, w >> l)) * std::max(1u, h >> l) * 4; }
    return make_texture_ptrs(ptr, w, h, levels, source_addr);
  }
  TexEntry make_texture(const uint8_t* rgba0, unsigned w, unsigned h, const std::vector<std::vector<uint8_t>>* mips, unsigned levels, unsigned source_addr=0) {
    std::vector<const uint8_t*> ptr(levels); ptr[0] = rgba0; for (unsigned l = 1; l < levels; l++) ptr[l] = (*mips)[l].data();
    return make_texture_ptrs(ptr, w, h, levels, source_addr);
  }
  TexEntry make_texture_ptrs(const std::vector<const uint8_t*>& ptr, unsigned w, unsigned h, unsigned levels, unsigned source_addr=0) {
    const uint8_t* rgba0 = ptr[0];
    TexEntry e; e.w = w; e.h = h; e.amax = 0; e.levels = levels;e.audit_addr=source_addr;
    const bool audit=source_addr&&source_addr==texture_gpu_audit.addr;
    if(audit)e.audit_rgba=nge_xxh64(rgba0,size_t(w)*h*4,0);

    for (size_t i = 3; i < size_t(w) * h * 4; i += 4) e.amax = std::max<unsigned>(e.amax, rgba0[i]);
    const wgpu::TextureDescriptor td{.label = "PSP GE texture", .usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst | (audit?wgpu::TextureUsage::CopySrc:wgpu::TextureUsage::None),
      .dimension = wgpu::TextureDimension::e2D, .size = {w, h, 1}, .format = kColor, .mipLevelCount = levels};
    e.tex = create_tex(&td); e.view = e.tex.CreateView();
    for (unsigned l = 0; l < levels; l++) {
      const unsigned lw = std::max(1u, w >> l), lh = std::max(1u, h >> l);
      const uint8_t* p = ptr[l];
      if (stage_texels(e.tex, l, lw, lh, p, source_addr)) continue;
      const wgpu::TexelCopyTextureInfo dst{.texture = e.tex, .mipLevel = l};
      const wgpu::TexelCopyBufferLayout lay{.bytesPerRow = lw * 4, .rowsPerImage = lh};
      const wgpu::Extent3D ext{lw, lh, 1};
      queue.WriteTexture(&dst, p, size_t(lw) * lh * 4, &lay, &ext);
    }
    return e;
  }
  // PERF (2026-11-06, root cause of the 17-37 ms first-use texture spikes on Intel/i915): queue.WriteTexture makes Dawn's uploader allocate a
  // fresh staging heap per upload; the kernel zeroes (kernel_init_pages) and clflushes those pages inside the next submit. Texels are staged
  // instead in a persistent MapWrite ring slot (rows padded to the 256-byte WebGPU pitch) and copied with CopyBufferToTexture at the start of
  // the frame's encoder, before any pass samples the texture. Falls back to WriteTexture (same bytes) when no slot is ready or it is full.
  struct Staging { wgpu::Buffer buf; size_t cap = 0; std::shared_ptr<std::atomic<int>> state = std::make_shared<std::atomic<int>>(0); };   // 0 idle 1 mapping 2 mapped
  struct TexUp { wgpu::Texture tex; unsigned level, w, h; size_t off, pitch; unsigned source_addr; uint64_t expected; };
  std::array<Staging, 2> tstaging; unsigned tstaging_next = 0; Staging* tex_stage = nullptr; uint8_t* tex_stage_map = nullptr; size_t tex_stage_off = 0; std::vector<TexUp> tex_ups;
  bool stage_texels(const wgpu::Texture& tex, unsigned level, unsigned lw, unsigned lh, const uint8_t* p, unsigned source_addr=0) {
    static const bool direct=[] {const char* value=std::getenv("GECORE_TEXTURE_DIRECT");return value&&value[0]=='1';}();
    if(direct)return false;

    const size_t pitch = (size_t(lw) * 4 + 255) & ~size_t(255), need = pitch * lh;
    if (need > (size_t(32) << 20)) return false;
    if (!tex_stage) {
      tex_stage = staging_slot(std::max<size_t>(need, size_t(16) << 20), tstaging, tstaging_next);
      if (!tex_stage) return false;
      tex_stage_map = static_cast<uint8_t*>(tex_stage->buf.GetMappedRange(0, tex_stage->cap)); tex_stage_off = 0;
      if (!tex_stage_map) { tex_stage->state->store(2, std::memory_order_release); tex_stage = nullptr; return false; }
    }
    const size_t off = (tex_stage_off + 511) & ~size_t(511);
    if (off + need > tex_stage->cap) return false;
    for (unsigned y = 0; y < lh; y++) std::memcpy(tex_stage_map + off + size_t(y) * pitch, p + size_t(y) * lw * 4, size_t(lw) * 4);
    tex_ups.push_back(TexUp{tex, level, lw, lh, off, pitch, source_addr, source_addr&&source_addr==texture_gpu_audit.addr?nge_xxh64(p,size_t(lw)*lh*4,0):0}); tex_stage_off = off + need;
    return true;
  }
  void flush_texels(wgpu::CommandEncoder& enc) {
    if (!tex_stage) return;
    for(const auto& upload:tex_ups)if(upload.expected) {
      NgeXxh64 bytes;nge_xxh64_init(&bytes,0);
      for(unsigned y=0;y<upload.h;y++)nge_xxh64_update(&bytes,tex_stage_map+upload.off+size_t(y)*upload.pitch,size_t(upload.w)*4);
      const auto actual=nge_xxh64_digest(&bytes);
      std::fprintf(stderr,"[texstage] field %llu addr %08x level %u %ux%u offset %zu pitch %zu expected %016llx staged %016llx equal %u\n",(unsigned long long)cur_field,upload.source_addr,upload.level,upload.w,upload.h,upload.off,upload.pitch,(unsigned long long)upload.expected,(unsigned long long)actual,unsigned(actual==upload.expected));
    }
    tex_stage->buf.Unmap(); tex_stage->state->store(0, std::memory_order_release);
    for (const TexUp& u : tex_ups) {
      const wgpu::TexelCopyBufferInfo src{.layout = {.offset = u.off, .bytesPerRow = uint32_t(u.pitch), .rowsPerImage = u.h}, .buffer = tex_stage->buf};
      const wgpu::TexelCopyTextureInfo dst{.texture = u.tex, .mipLevel = u.level};
      const wgpu::Extent3D ext{u.w, u.h, 1};
      enc.CopyBufferToTexture(&src, &dst, &ext);
    }
    tex_ups.clear(); tex_stage_map = nullptr; tex_stage_off = 0;
  }

  wgpu::Sampler sampler(uint32_t key) {
    auto it = samplers.find(key); if (it != samplers.end()) return it->second;
    const unsigned minf = key & 7, mag = (key >> 8) & 1, cu = (key >> 16) & 1, cv = (key >> 17) & 1, mips = (key >> 18) & 1;
    wgpu::SamplerDescriptor sd{.label = "PSP GE sampler"};
    sd.addressModeU = cu ? wgpu::AddressMode::ClampToEdge : wgpu::AddressMode::Repeat;
    sd.addressModeV = cv ? wgpu::AddressMode::ClampToEdge : wgpu::AddressMode::Repeat;
    sd.magFilter = mag ? wgpu::FilterMode::Linear : wgpu::FilterMode::Nearest;
    sd.minFilter = (minf & 1) ? wgpu::FilterMode::Linear : wgpu::FilterMode::Nearest;
    sd.mipmapFilter = (minf & 2) ? wgpu::MipmapFilterMode::Linear : wgpu::MipmapFilterMode::Nearest;
    sd.lodMaxClamp = (mips && (minf & 4)) ? 32.f : 0.f;
    if ((key >> 19) & 1) { sd.mipmapFilter = wgpu::MipmapFilterMode::Linear; sd.lodMaxClamp = 32.f; }   // HD-LIVE-2: replacement chain (trilinear) for a linear-minified, non-alpha-tested draw
    GeLook::sampler_desc(key, sd);   // LOOK: anisotropy (key bit 20)
    auto s = dev.CreateSampler(&sd); samplers.emplace(key, s); return s;
  }
  wgpu::BindGroup texgroup(TexEntry& e, uint32_t skey, const wgpu::TextureView* view_override = nullptr) {
    if (!view_override) { auto it = e.groups.find(skey); if (it != e.groups.end()) return it->second; }
    const wgpu::BindGroupEntry be[2] = {{.binding = 0, .textureView = view_override ? *view_override : e.view}, {.binding = 1, .sampler = sampler(skey)}};
    const wgpu::BindGroupDescriptor bd{.layout = tex_layout, .entryCount = 2, .entries = be};
    auto g = dev.CreateBindGroup(&bd); if (!view_override) e.groups.emplace(skey, g); return g;
  }

  // STUTTER-FP-BEGIN gecore-key (stutter gate c: manifest staleness hash; tests/stutter_gate/fingerprint.py)
  // AOT precompile (plan step 3): the descriptor of ONE boot pipeline (a StaticKey: topology class, depth attachment, program, shader
  // variant and, without per-draw blend state, an entry of the fixed blend table). Cull, depth and stencil state are placeholders:
  // every draw sets its own (apply_dynamic). The descriptor points into the PipeDesc: keep it where it is until the pipeline exists.
  struct PipeDesc { wgpu::VertexAttribute va[6]; wgpu::VertexBufferLayout vl; wgpu::BlendState bs; wgpu::ColorTargetState ct; wgpu::ConstantEntry c[24];
                    wgpu::ConstantEntry vc[24];
                    wgpu::FragmentState fs; wgpu::DepthStencilState ds; wgpu::PrimitiveState ps; wgpu::RenderPipelineDescriptor rp; };
  void describe_static(const StaticKey& sk, PipeDesc& d) const {
    d.va[0] = {.format = wgpu::VertexFormat::Float32x3, .offset = 0, .shaderLocation = 0}; d.va[1] = {.format = wgpu::VertexFormat::Float32x2, .offset = 12, .shaderLocation = 1};
    d.va[2] = {.format = wgpu::VertexFormat::Unorm8x4, .offset = 20, .shaderLocation = 2}; d.va[3] = {.format = wgpu::VertexFormat::Float32x3, .offset = 24, .shaderLocation = 3};
    d.va[4] = {.format = wgpu::VertexFormat::Float32x4, .offset = 36, .shaderLocation = 4}; d.va[5] = {.format = wgpu::VertexFormat::Float32x4, .offset = 52, .shaderLocation = 5};
    d.vl = {.stepMode = wgpu::VertexStepMode::Vertex, .arrayStride = sizeof(GeVertex), .attributeCount = 6, .attributes = d.va};
    const Program prog = Program(sk.program); const bool rmw = prog == Program::Rmw, dual = prog == Program::Dual;
    // colour target: the table entry's blend state; with per-draw blend state a placeholder (replaced by every draw). The RMW program
    // blends in the shader: no blend, every channel written (the shader puts back what the draw's mask keeps).
    BlendTuple t;
    if (sk.blend != kDynamicBlend) t = (dual ? kDualBlends : kMainBlends)[sk.blend].t;
    else if (dual) t = kDualBlends[0].t;
    const bool blend_on = blend_desc(t, dual, &d.bs);
    d.ct = {.format = kColor, .blend = blend_on ? &d.bs : nullptr, .writeMask = wgpu::ColorWriteMask(t.mask)};
    // RENDER-PERF round 5: DBG off unless the HD debug tint is on; TFN < 8 = the texture function folded (8 = read from the uniforms)
    const VariantDef v = any_variant_def(sk.variant);   // 2.2 ROWS-37: a fast row folds its whole shape (ge_regs.hpp kRows)
    d.c[0] = {.key = "FMASK", .value = double(v.fmask)}; d.c[1] = {.key = "FVAL", .value = double(v.fval)}; d.c[2] = {.key = "DBG", .value = dbg_tex ? 1.0 : 0.0}; d.c[3] = {.key = "TFN", .value = double(v.tfn)};
    d.fs = {.module = dual ? module_ds : module, .entryPoint = rmw ? "fs_rmw" : dual ? "fs_main_ds" : "fs_main", .constantCount = 4, .constants = d.c, .targetCount = 1, .targets = &d.ct};
    d.ds = {.format = kDepth, .depthWriteEnabled = wgpu::OptionalBool::False, .depthCompare = wgpu::CompareFunction::Always};
    d.ps = {};
    d.ps.topology = sk.topology == uint8_t(Topology::Lines) ? wgpu::PrimitiveTopology::LineList : sk.topology == uint8_t(Topology::Points) ? wgpu::PrimitiveTopology::PointList : wgpu::PrimitiveTopology::TriangleList;
    d.ps.frontFace = wgpu::FrontFace::CCW;   // framebuffer space (y down) == GE screen space
    d.ps.cullMode = wgpu::CullMode::None;
    d.rp = {.label = rmw ? "PSP GE rmw draw" : "PSP GE draw", .layout = rmw ? rmw_layout : layout,
      .vertex = {.module = dual ? module_ds : module, .entryPoint = "vs_main", .bufferCount = 1, .buffers = &d.vl}, .primitive = d.ps,
      .depthStencil = sk.has_depth ? &d.ds : nullptr, .fragment = &d.fs};
  }
  // STUTTER-FP-END gecore-key
  // The boot pipeline of a draw. There is no creation here and no fallback: interpret_draw() and plan_draw() only produce keys the
  // device's boot set holds (ge_regs.hpp), so a miss is a defect in that rule and stops the process with the key.
  // 2.2 ROWS-37: the answer for a (static key part, flag word, texture function) is remembered, so the row search runs once per
  // draw shape, not once per draw (the PS2 core's PipeMemo, gs_hw.cpp boot_pipeline). The key holds every field resolve_static reads.
  struct PipeMemo { uint64_t k = ~0ull; const wgpu::RenderPipeline* p = nullptr; };
  std::array<PipeMemo, 256> pipe_memo;
  // GECORE_DBG_ROWS reports passes per draw state, including hits and misses.
  // Set it to the interval in frames (minimum 600, or 1 for the default of 3000).
  // The counter also reports at shutdown and is omitted from final builds.
#ifndef NIMBUS_FINAL_RELEASE
  const bool dbg_rows = NIMBUS_DEVENV("GECORE_DBG_ROWS") != nullptr; std::unordered_map<uint64_t, uint64_t> dbg_row_n;
  const unsigned dbg_rows_every = dbg_rows ? unsigned(std::max(600, std::atoi(NIMBUS_DEVENV("GECORE_DBG_ROWS")) == 1 ? 3000 : std::atoi(NIMBUS_DEVENV("GECORE_DBG_ROWS")))) : 3000u;
  void dbg_rows_note(const StaticKey& sk, uint32_t flags, uint32_t tfunc, bool exact_row = false) {   // key: the shape (flag word << 32 | TFN << 24) | the static class without its variant
    // ROW = the pipeline the draw REALLY takes is a fast row: a kRows variant, or (2.2 MERGE lane B2) the game's exact-row pipeline (fastrows, GvG)
    StaticKey c = sk; c.variant = 0;
    dbg_row_n[(uint64_t(flags & kRowFoldMask) << 32) | (uint64_t(row_tfn(flags, tfunc)) << 24) | (uint64_t(sk.variant >= kVariantCount || exact_row) << 23) | static_key_id(c)]++;
  }
  void dbg_rows_dump() {
    std::vector<std::pair<uint64_t, uint64_t>> v(dbg_row_n.begin(), dbg_row_n.end()); std::sort(v.begin(), v.end(), [](auto& x, auto& y) { return x.second > y.second; });
    std::fprintf(stderr, "[rows] frame %llu: %zu shapes (psp, HD replacements %llu)\n", (unsigned long long)frame_no, v.size(), (unsigned long long)st.replacements);
    for (auto& e : v) { const uint32_t id = uint32_t(e.first) & 0x7FFFFFu;
      std::fprintf(stderr, "[rows] %s psp n %llu topo %u depth %u prog %u blend %u tfn %u flags %08x\n", ((e.first >> 23) & 1u) ? "ROW" : "off", (unsigned long long)e.second,
                   id & 3u, (id >> 2) & 1u, (id >> 3) & 3u, (id >> 13) & 255u, unsigned((e.first >> 24) & 15u), uint32_t(e.first >> 32)); }
  }
#endif
  wgpu::RenderPipeline pipeline(const PipelineKey& k, uint32_t flags, uint32_t tfunc = 8, bool note = true) {
    const BlendTuple bt = blend_tuple(k);
    const uint64_t mk = (uint64_t(flags) << 32) | uint64_t(k.topology & 3u) | (uint64_t(k.has_depth & 1u) << 2) | (uint64_t(k.rmw & 1u) << 3) | (uint64_t(k.dual & 1u) << 4) |
                        (uint64_t(bt.enabled & 1u) << 5) | (uint64_t(bt.op & 7u) << 6) | (uint64_t(bt.src & 15u) << 9) | (uint64_t(bt.dst & 15u) << 13) | (uint64_t(bt.alpha & 7u) << 17) |
                        (uint64_t(bt.mask & 15u) << 20) | (uint64_t(tfunc & 15u) << 24);
    PipeMemo& m = pipe_memo[size_t((mk * 0x9E3779B97F4A7C15ull) >> 56)];
#ifndef NIMBUS_FINAL_RELEASE
    if (m.k == mk && dbg_rows && note) { StaticKey sk; if (resolve_static(k, flags, tfunc, caps, &sk)) dbg_rows_note(sk, flags, tfunc); }
#endif
    if (m.k == mk) return *m.p;
    StaticKey sk;
    if (resolve_static(k, flags, tfunc, caps, &sk)) { auto it = boot_pipelines.find(static_key_id(sk));
      if (it != boot_pipelines.end()) {
#ifndef NIMBUS_FINAL_RELEASE
        if (dbg_rows && note) dbg_rows_note(sk, flags, tfunc);
#endif
        m = PipeMemo{mk, &it->second}; return it->second; } }
    char hex[2 * sizeof(PipelineKey) + 1]; nimbus::pipes::key_hex(&k, sizeof k, hex);
    std::fprintf(stderr, "[gecore] FATAL: no boot pipeline for key %s flags %08x tfunc %u (dynamic blend %d, dual %d). The boot set must hold every state by rule (ge_regs.hpp). Aborting.\n",
                 hex, flags, tfunc, int(caps.dynamic_blend), int(caps.dual));
    std::fflush(stderr); std::abort();
  }
  // STUTTER-FP-BEGIN gecore-rows (stutter gate c: manifest staleness hash; tests/stutter_gate/fingerprint.py)
  // FASTROWS (3.7): exact-row pipelines for the per-game profile. Built once when the profile is
  // set (load path, before the boot lock); selection is exact_row() or the generic pipeline.
  std::vector<wgpu::RenderPipeline> row_pipelines; bool row_built = false;
  void describe_row(const StaticKey& sk, const fastrows::Shape& shape, PipeDesc& d) {
    describe_static(sk, d);
    const auto& w = shape.words;
    const wgpu::ConstantEntry rows[19] = {
      {.key = "ROW_EXACT", .value = 1.0}, {.key = "ROW_BONES", .value = double(w[2])}, {.key = "ROW_PROJ", .value = double(w[4])},
      {.key = "ROW_L0", .value = double(w[5])}, {.key = "ROW_L1", .value = double(w[6])}, {.key = "ROW_L2", .value = double(w[7])}, {.key = "ROW_L3", .value = double(w[8])},
      {.key = "ROW_ENVS", .value = double(w[9])}, {.key = "ROW_ENVT", .value = double(w[10])}, {.key = "ROW_CMAT", .value = double(w[11])},
      {.key = "ROW_AFUNC", .value = double(w[12])}, {.key = "ROW_CFUNC", .value = double(w[13])},
      {.key = "ROW_RMW", .value = double(w[14])}, {.key = "ROW_PSM", .value = double(w[15])}, {.key = "ROW_EXTRA", .value = double(w[16])},
      {.key = "ROW_TEXMODE", .value = double(w[17])}, {.key = "ROW_WRAP", .value = double(w[18])},
      {.key = "ROW_PMASK_RGB", .value = double(w[21])}, {.key = "ROW_PMASK_A", .value = double(w[22])}};
    for (unsigned i = 0; i < 19; i++) { d.c[4 + i] = rows[i]; d.vc[i] = rows[i]; }
    d.fs.constantCount = 4 + 19; d.fs.constants = d.c;
    d.rp.vertex.constantCount = 19; d.rp.vertex.constants = d.vc;
  }
  void build_row_pipelines() {
    if (row_built) return; row_built = true;
    if (!opt.row_set || !fastrows::enabled(*opt.row_set) || !opt.row_class) return;
    const fastrows::RowSet& rows = *opt.row_set;
    row_pipelines.assign(rows.size(), wgpu::RenderPipeline{});
    size_t built = 0, eligible = 0;
    for (size_t i = 0; i < rows.size(); i++) {
      const fastrows::ExactUse& row = rows[i];
      if (row.shape.words[0] != uint32_t(fastrows::Family::Draw)) continue;   // Draw family only in v1
      if (!fastrows::supported(row, caps, opt.row_class)) continue;
      eligible++;
      const PipelineKey mk = fastrows::row_key(row, caps);   // the row's blend entry as key fields: without it a fixed-blend device resolves entry 0 and skips every row
      StaticKey sk; if (!resolve_static(mk, row.shape.words[1], row.shape.words[3], caps, &sk)) continue;
      if (sk.topology != row.topology || sk.has_depth != row.has_depth || sk.program != row.program || sk.blend != row.blend) continue;
      PipeDesc d; describe_row(sk, row.shape, d);
      const uint32_t id = 0x47520000u | uint32_t(i);
      auto p = nimbus::pipes::timed(nimbus::pipes::kGe, "boot-row", &id, sizeof id, [&] { return dev.CreateRenderPipeline(&d.rp); });
      if (!p) { std::fprintf(stderr, "[gecore] FATAL: exact-row pipeline %zu was not created. Aborting.\n", i); std::fflush(stderr); std::abort(); }
      row_pipelines[i] = p; st.pipelines++; built++;
    }
    std::fprintf(stderr, "[gecore] exact rows: %zu built of %zu (%s %s, class %u)\n", built, eligible, std::string(rows.game).c_str(), std::string(rows.version).c_str(), unsigned(opt.row_class));
  }
  // 2.2 (MERGE lane B2): a draw's pipeline as it is really taken (the game's exact row, else the boot / kRows pipeline), noted for the row dump AFTER
  // that choice. A game without an exact-row set (the four shipped PSP games) notes exactly what pipeline() noted before.
  wgpu::RenderPipeline draw_pipeline(const GeUniforms& u, fastrows::TextureRoute route, uint32_t sampler_key, const PipelineKey& k) {
    wgpu::RenderPipeline base = pipeline(k, u.flags[0], u.flags[2], false);
    wgpu::RenderPipeline p = row_pipeline(u, route, sampler_key, k, base);
#ifndef NIMBUS_FINAL_RELEASE
    if (dbg_rows) { StaticKey sk; if (resolve_static(k, u.flags[0], u.flags[2], caps, &sk)) dbg_rows_note(sk, u.flags[0], u.flags[2], p.Get() != base.Get()); }
#endif
    return p;
  }
  wgpu::RenderPipeline row_pipeline(const GeUniforms& u, fastrows::TextureRoute route, uint32_t sampler_key, const PipelineKey& pk, wgpu::RenderPipeline fallback) {
    if (row_pipelines.empty() || !opt.row_set) return fallback;
    StaticKey sk; if (!resolve_static(pk, u.flags[0], u.flags[2], caps, &sk)) return fallback;
    const fastrows::Use use{fastrows::draw_shape(u, route, sampler_key, 0), sk.topology, sk.has_depth, sk.program, sk.blend};
    const auto idx = fastrows::exact_row(*opt.row_set, use, caps, opt.row_class);
    if (idx && *idx < row_pipelines.size() && row_pipelines[*idx]) return row_pipelines[*idx];
    return fallback;
  }
  // STUTTER-FP-END gecore-rows
  // AOT precompile: builds the whole draw set now. 4: never one by one on one thread: the creations are spread over the
  // creation pool (several threads when the device is internally synchronised: ImplicitDeviceSynchronization).
  void build_draw_set() {
    if (!dev.HasFeature(wgpu::FeatureName::NimbusDynamicRenderState)) {
      std::fprintf(stderr, "[gecore] FATAL: the device has no per-draw render state (feature nimbus-dynamic-render-state of the Nimbus Dawn): the PSP boot pipeline set cannot draw. Aborting.\n");
      std::fflush(stderr); std::abort();
    }
    // GECORE_NO_DYNAMIC_BLEND=1 (tests): use the fixed blend table and the RMW rule on a device that has per-draw blend state too
    caps.dynamic_blend = dev.HasFeature(wgpu::FeatureName::NimbusDynamicBlendState) && !NIMBUS_DEVENV("GECORE_NO_DYNAMIC_BLEND");
    caps.dual = has_dual;
    g_stencil_off = !has_dual; if (g_stencil_off) std::fprintf(stderr, "[gecore] no dual-source blending on this device: PSP stencil test off (Mali workaround)\n");
    const auto t0 = std::chrono::steady_clock::now();
    struct Job { StaticKey sk; PipeDesc d; wgpu::RenderPipeline p; };
    std::vector<std::unique_ptr<Job>> jobs;
    for_each_boot_key(caps, [&](const StaticKey& sk) { auto j = std::make_unique<Job>(); j->sk = sk; describe_static(sk, j->d); jobs.push_back(std::move(j)); });
    boot_threads = dev.HasFeature(wgpu::FeatureName::ImplicitDeviceSynchronization) ? nimbus::pipes::build_threads() : 1u;
    nimbus::pipes::expect(jobs.size());   // loading-screen progress (live_graphics.cpp pre_gate)
    nimbus::pipes::parallel_for(jobs.size(), boot_threads, [&](size_t i) {
      Job& j = *jobs[i]; const uint32_t id = static_key_id(j.sk);
      j.p = nimbus::pipes::timed(nimbus::pipes::kGe, "boot-draw", &id, sizeof id, [&] { return dev.CreateRenderPipeline(&j.d.rp); });
    });
    for (auto& j : jobs) {
      if (!j->p) { std::fprintf(stderr, "[gecore] FATAL: boot pipeline %08x was not created. Aborting.\n", static_key_id(j->sk)); std::fflush(stderr); std::abort(); }
      boot_pipelines[static_key_id(j->sk)] = j->p; st.pipelines++;
    }
    boot_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (nimbus::diagnostics::verbose) std::fprintf(stderr, "[gecore] boot set: %zu draw pipelines (per-draw blend %s, dual source %s) on %u threads in %.0f ms\n", jobs.size(),
                 caps.dynamic_blend ? "yes" : "NO: fixed blend table + RMW rule", caps.dual ? "yes" : "no", boot_threads, boot_ms);
  }
  const bool merge_draws = [] { const char* e = NIMBUS_DEVENV("GECORE_NO_MERGE"); return !(e && e[0] == '1'); }();   // GECORE_NO_MERGE=1: one Cmd per guest draw (A/B)   // not the stencil-sync pipelines map below

  // ---- targets ----
  static uint64_t target_key(uint32_t fb, uint32_t stride, uint32_t psm) { return uint64_t(fb) | (uint64_t(psm & 3) << 32) | (uint64_t(stride & 0xFFFF) << 34); }
  // Create, grow or re-scale a target outside of any frame recording (prescan): old contents are carried over immediately.
  Target* ensure_target(uint32_t fb, uint32_t stride, uint32_t psm, unsigned want_w, unsigned want_h, unsigned want_s) {
    auto& slot = targets[target_key(fb, stride, psm)];
    unsigned w = std::clamp(std::max(want_w, stride ? stride : 512u), 1u, 1024u), h = std::clamp(std::max(want_h, kPspH), 1u, 1024u);
    if (slot) { w = std::max(w, slot->w); h = std::max(h, slot->h); }
    if (slot && slot->w == w && slot->h == h && slot->s == want_s) return slot.get();
    auto t = std::make_unique<Target>(); t->fb = fb; t->stride = stride; t->psm = psm & 3; t->w = w; t->h = h; t->s = want_s;
    const wgpu::TextureDescriptor td{.label = "PSP GE render target", .usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopySrc | wgpu::TextureUsage::CopyDst,
      .dimension = wgpu::TextureDimension::e2D, .size = {w * want_s, h * want_s, 1}, .format = kColor};
    t->tex = create_tex(&td); t->view = t->tex.CreateView();
    if (slot) {   // grown or re-scaled: keep the old contents
      auto enc = dev.CreateCommandEncoder();
      { const wgpu::RenderPassColorAttachment a{.view = t->view, .loadOp = wgpu::LoadOp::Clear, .storeOp = wgpu::StoreOp::Store, .clearValue = {0, 0, 0, 0}};
        const wgpu::RenderPassDescriptor rd{.colorAttachmentCount = 1, .colorAttachments = &a}; auto p = enc.BeginRenderPass(&rd); p.End(); }
      if (!slot->init) {
        if (slot->s == want_s) { const wgpu::TexelCopyTextureInfo from{.texture = slot->tex}, to{.texture = t->tex}; const wgpu::Extent3D e{slot->w * want_s, slot->h * want_s, 1}; enc.CopyTextureToTexture(&from, &to, &e); }
        else { Cmd c; make_blit(c, slot.get(), 0, 0, t.get(), 0, 0, slot->w, slot->h); encode_blit(enc, c); st.target_rescales++; }
      }
      auto cb = enc.Finish(); queue.Submit(1, &cb);
      t->init = slot->init; t->gpu_authored = slot->gpu_authored; t->writes = slot->writes; t->exact = slot->exact; t->full_used = slot->full_used;
      t->alpha_dirty = slot->alpha_dirty; t->gen = slot->gen + 1; t->stamp = slot->stamp; t->wy1 = slot->wy1;
      retired.push_back(std::move(slot));
    }
    slot = std::move(t);
    // PERF (2026-11-06): the RMW snapshot (full-size copy of the target) used to be created at the first blend that needs it - in the
    // fight, 16-19 ms per target at 6x (19 MB populated by the kernel inside that submit). Create it with the target and copy the target
    // into it once now, so both textures' pages are populated here (loading screen / menus), never mid-fight.
    if (slot->s > 1) {
      ensure_dstcopy(slot.get());
      auto enc = dev.CreateCommandEncoder();
      const wgpu::TexelCopyTextureInfo a{.texture = slot->tex}, b{.texture = slot->dstcopy}; const wgpu::Extent3D e{slot->w * slot->s, slot->h * slot->s, 1};
      enc.CopyTextureToTexture(&a, &b, &e); auto cb = enc.Finish(); queue.Submit(1, &cb);
    }
    return slot.get();
  }
  Target* find_target(uint32_t fb, uint32_t stride, uint32_t psm) { auto it = targets.find(target_key(fb, stride, psm)); return it == targets.end() ? nullptr : it->second.get(); }
  Depth* depth(uint32_t z, unsigned w, unsigned h, unsigned s) {
    const uint64_t key = uint64_t(z) | (uint64_t(w) << 32) | (uint64_t(h) << 44) | (uint64_t(s) << 56);
    auto& slot = depths[key]; if (slot) return slot.get();
    slot = std::make_unique<Depth>(); slot->z = z; slot->w = w; slot->h = h; slot->s = s;
    const wgpu::TextureDescriptor td{.label = "PSP GE depth/stencil", .usage = wgpu::TextureUsage::RenderAttachment, .dimension = wgpu::TextureDimension::e2D, .size = {w * s, h * s, 1}, .format = kDepth};
    slot->tex = create_tex(&td); slot->view = slot->tex.CreateView(); return slot.get();
  }
  // Live GPU-authored target containing [addr, addr + 1); the most recently written one when targets alias (same VRAM, other format).
  Target* target_at(uint32_t addr, unsigned* ox, unsigned* oy, int want_bpp = 0) {
    Target* best = nullptr;
    for (auto& [k, t] : targets) {
      if (!t->stride || !t->gpu_authored || (want_bpp && target_bpp(t->psm) != unsigned(want_bpp))) continue;
      const unsigned bpp = target_bpp(t->psm);
      const uint64_t end = uint64_t(t->fb) + uint64_t(t->stride) * bpp * t->h;
      if (addr >= t->fb && addr < end && (!best || t->stamp > best->stamp)) best = t.get();
    }
    if (best) { const uint32_t off = (addr - best->fb) / target_bpp(best->psm); *ox = off % best->stride; *oy = off / best->stride; }
    return best;
  }
  void note_write(Target* t, uint64_t share = 0) {
    t->look_hud_moved = false;   // LOOK
    t->writes++; t->gen++; t->gpu_authored = true; t->last_frame = frame_no; t->stamp = ++stamp;
    if (share == 0 || share != t->share_key) t->share_key = 0;
  }
  void ensure_dstcopy(Target* t) {
    if (t->dstcopy) return;
    const wgpu::TextureDescriptor td{.label = "PSP GE rmw snapshot", .usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst,
      .dimension = wgpu::TextureDimension::e2D, .size = {t->w * t->s, t->h * t->s, 1}, .format = kColor};
    t->dstcopy = create_tex(&td); t->dstcopy_view = t->dstcopy.CreateView();
    const wgpu::BindGroupEntry be{.binding = 0, .textureView = t->dstcopy_view};
    const wgpu::BindGroupDescriptor bd{.layout = dst_layout, .entryCount = 1, .entries = &be}; t->dst_group = dev.CreateBindGroup(&bd);
  }

  // ---- copies a game makes of a target ----
  // A game copies part of the screen to main memory (or to free video memory) and uses it from there: it puts a corner aside while it draws
  // something else in it, keeps the screen behind a menu, or lays a tiny version of the picture over everything as a glow. Guest memory never
  // gets those pixels, so the copy is kept here as a picture. The decoder says while that memory still is the copy (NGE_TEX_COPY_HINT,
  // NGE_TRANSFER_FROM_COPY); once the game wrote something else there, its own bytes are used as always.
  static constexpr size_t kKeptMost = 6; static constexpr uint64_t kKeptFrames = 1800;
  std::vector<std::unique_ptr<Target>> kept;
  std::unique_ptr<Target> picture_like(uint32_t addr, uint32_t stride, uint32_t psm, unsigned w, unsigned h, unsigned scale) {
    auto t = std::make_unique<Target>(); t->fb = addr; t->stride = stride; t->psm = psm; t->w = w; t->h = h; t->s = scale; t->last_frame = frame_no;
    const wgpu::TextureDescriptor td{.label = "PSP GE kept copy", .usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopySrc | wgpu::TextureUsage::CopyDst,
      .dimension = wgpu::TextureDimension::e2D, .size = {w * scale, h * scale, 1}, .format = kColor};
    t->tex = create_tex(&td); t->view = t->tex.CreateView(); return t;
  }
  void copy_pixels(Target* src, unsigned sx, unsigned sy, Target* dst, unsigned dx, unsigned dy, unsigned w, unsigned h) {
    Cmd c;
    if (src->s == dst->s) { const unsigned k = src->s; c.kind = Cmd::Copy; c.snap_src = src; c.copy_dst = dst; c.sx = sx * k; c.sy = sy * k; c.dx = dx * k; c.dy = dy * k; c.cw = w * k; c.ch = h * k; }
    else make_blit(c, src, sx, sy, dst, dx, dy, w, h, src->s > dst->s);
    note_write(dst); dst->wy1 = std::max(dst->wy1, dy + h); cmds.push_back(std::move(c));
  }
  void keep_copy(const NimbusGeTransfer& x, Target* src, unsigned sx, unsigned sy) {
    if (src->stride != x.src_stride || x.dst_stride < x.w || sx >= src->w || sy >= src->h) return;
    const unsigned w = std::min<unsigned>(x.w, src->w - sx), h = std::min<unsigned>(x.h, src->h - sy);
    size_t i = 0; while (i < kept.size() && !(kept[i]->fb == x.dst_addr && kept[i]->stride == x.dst_stride && kept[i]->psm == src->psm)) i++;
    if (i == kept.size()) {
      if (kept.size() >= kKeptMost) {   // the one unused for longest makes room
        size_t old = 0; for (size_t k = 1; k < kept.size(); k++) if (kept[k]->last_frame < kept[old]->last_frame) old = k;
        retired.push_back(std::move(kept[old])); kept.erase(kept.begin() + std::ptrdiff_t(old)); i = kept.size();
      }
      kept.push_back(picture_like(x.dst_addr, x.dst_stride, src->psm, x.dx + w, x.dy + h, src->s));
    } else if (kept[i]->s != src->s || kept[i]->w < x.dx + w || kept[i]->h < x.dy + h) {   // a picture copied in several pieces grows
      Target* old = kept[i].get();
      auto t = picture_like(x.dst_addr, x.dst_stride, src->psm, std::max<unsigned>(old->w, x.dx + w), std::max<unsigned>(old->h, x.dy + h), src->s);
      copy_pixels(old, 0, 0, t.get(), 0, 0, old->w, old->h); std::swap(kept[i], t); retired.push_back(std::move(t));
    }
    copy_pixels(src, sx, sy, kept[i].get(), x.dx, x.dy, w, h); st.copies_kept++;
  }
  // The newest kept copy that holds the pixel at `addr` (with this stride and pixel size when they are given).
  Target* kept_at(uint32_t addr, unsigned stride, unsigned bpp, unsigned* ox, unsigned* oy) {
    Target* best = nullptr;
    for (auto& t : kept) {
      const unsigned b = target_bpp(t->psm);
      if ((stride && (stride != t->stride || bpp != b)) || addr < t->fb || (best && best->stamp > t->stamp)) continue;
      const uint32_t o = (addr - t->fb) / b, x = o % t->stride, y = o / t->stride;
      if (x < t->w && y < t->h) { best = t.get(); *ox = x; *oy = y; }
    }
    if (best) best->last_frame = frame_no;
    return best;
  }
  // The same picture at the PSP's own size, for what is stretched over the screen: a glow made from a tiny picture is soft because the picture
  // is tiny, and must not get sharper with the internal resolution. Each pixel is what lies in the middle of the PSP's.
  Target* kept_small(Target* t) {
    if (t->s == 1) return t;
    if (!t->small) t->small = std::shared_ptr<Target>(picture_like(t->fb, t->stride, t->psm, t->w, t->h, 1));
    if (t->small_stamp != t->stamp) { t->small_stamp = t->stamp; copy_pixels(t, 0, 0, t->small.get(), 0, 0, t->w, t->h); }
    return t->small.get();
  }
  void forget_old_copies() {
    for (size_t i = 0; i < kept.size();) if (kept[i]->last_frame + kKeptFrames < frame_no) { retired.push_back(std::move(kept[i])); kept.erase(kept.begin() + std::ptrdiff_t(i)); } else i++;
  }

  uint32_t push_uniforms(const GeUniforms& u) {
    // RENDER-PERF: consecutive draws mostly push the block just pushed; a memcmp is cheaper than hashing 1600 bytes
    if (last_ub != UINT32_MAX && std::memcmp(ubo.data() + last_ub, &u, sizeof u) == 0) return last_ub;
    last_ub = push_uniforms_hashed(u); return last_ub;
  }
  uint32_t push_uniforms_hashed(const GeUniforms& u) {
    if (last_ub != UINT32_MAX && std::memcmp(ubo.data() + last_ub, &u, sizeof u) == 0) { st.uniform_repeats++; return last_ub; }   // PERF: consecutive draws usually share their block: one memcmp instead of a 1.6 KB hash + map lookup
    uint64_t h = 0xcbf29ce484222325ull; const auto* p = reinterpret_cast<const uint64_t*>(&u);
    for (size_t i = 0; i < sizeof u / 8; i++) h = mix64(h, p[i]);
    auto it = ub_dedup.find(h);
    if (it != ub_dedup.end() && std::memcmp(ubo.data() + it->second, &u, sizeof u) == 0) return it->second;
    const uint32_t off = uint32_t(ubo.size()); ubo.resize(ubo.size() + kUniformStride, 0); std::memcpy(ubo.data() + off, &u, sizeof u);
    ub_dedup[h] = off; st.uniform_blocks++; return off;
  }

  // ---- blits between targets of different internal scales (transfers, rescales) ----
  void make_blit(Cmd& c, Target* src, unsigned sx, unsigned sy, Target* dst, unsigned dx, unsigned dy, unsigned w, unsigned h, bool middle = false) {
    c.kind = Cmd::Blit; c.snap_src = src; c.copy_dst = dst;
    c.sx = sx; c.sy = sy; c.dx = dx; c.dy = dy; c.cw = w; c.ch = h;   // LOGICAL pixels
    const uint32_t ub[4] = {sx * src->s, sy * src->s, dx * dst->s, dy * dst->s};
    const float ratio = float(src->s) / float(dst->s);
    struct { uint32_t o[4]; float r[4]; } data{{ub[0], ub[1], ub[2], ub[3]}, {ratio, ratio, middle ? 1.f : 0.f, 0}};
    const wgpu::BufferDescriptor bd{.label = "PSP GE scale blit", .usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst, .size = sizeof data};
    c.blit_ub = dev.CreateBuffer(&bd); queue.WriteBuffer(c.blit_ub, 0, &data, sizeof data);
    const wgpu::BindGroupEntry be[2] = {{.binding = 0, .buffer = c.blit_ub, .size = sizeof data}, {.binding = 1, .textureView = src->view}};
    const wgpu::BindGroupDescriptor gd{.layout = sblit_layout, .entryCount = 2, .entries = be}; c.blit_group = dev.CreateBindGroup(&gd);
  }
  void encode_blit(wgpu::CommandEncoder& enc, const Cmd& c) {
    Target* d = c.copy_dst;
    wgpu::RenderPassColorAttachment a{.view = d->view, .loadOp = d->init ? wgpu::LoadOp::Clear : wgpu::LoadOp::Load, .storeOp = wgpu::StoreOp::Store, .clearValue = {0, 0, 0, 0}};
    const wgpu::RenderPassDescriptor rd{.label = "PSP GE scale blit", .colorAttachmentCount = 1, .colorAttachments = &a};
    auto p = enc.BeginRenderPass(&rd); d->init = false;
    const uint32_t x0 = std::min(c.dx * d->s, d->w * d->s), y0 = std::min(c.dy * d->s, d->h * d->s);
    const uint32_t x1 = std::min((c.dx + c.cw) * d->s, d->w * d->s), y1 = std::min((c.dy + c.ch) * d->s, d->h * d->s);
    if (x1 > x0 && y1 > y0) { p.SetScissorRect(x0, y0, x1 - x0, y1 - y0); p.SetPipeline(sblit_pipeline); p.SetBindGroup(0, c.blit_group); p.Draw(3); }
    p.End();
  }

  // ---- textures ----
  // Texture record -> bind group; fills tex_w/tex_h (original level-0 size) and the RTT rect.
  struct TexBind { unsigned w = 0, h = 0; bool rtt = false; bool uvs = false; bool reinterpreted = false; bool shadow = false; float uvr[4] = {0, 0, 1, 1}; Target* rt = nullptr; float rect[4] = {0, 0, 1, 1}; TexEntry* entry = nullptr; };
  // Upload the pack's replacement `r` as `e` (level chain when the resolver supplied one). false = refused (bad aspect): e untouched.
  bool install_hd(TexEntry& e, const GeReplacement& r, const NimbusGeTexture& t, unsigned sw, unsigned sh, uint8_t cls, const std::string& dbgkey) {
    // Order 3: NPJH50107's prepared pack is already on the GPU. The thirteen shipped PSP games keep main's lazy RGBA upload.
    if (r.resident) {
      if (!r.w || !r.h) { pack_failure("pack texture was not uploaded before play"); return false; }
      const bool sx = sw < t.w[0], sy = sh < t.h[0], differs = sw != t.w[0] || sh != t.h[0];
      const bool smaller = sx || sy;
      const bool uniform = uint64_t(r.w) * sh == uint64_t(r.h) * sw && r.w % sw == 0;   // exactly stored x integer tier
      if (differs && !uniform) { st.hd_bad_aspect++; pack_failure("preloaded pack image has invalid source aspect"); return false; }
      e = resident_entry(r); if (!e.tex) return false;
      if (dbg_tex == 2) { e.dbg_id = ++dbg_n; std::fprintf(stderr, "DBGTEX id %u key %s reg %ux%u hd %ux%u\n", e.dbg_id, dbgkey.c_str(), unsigned(t.w[0]), unsigned(t.h[0]), r.w, r.h); }
      e.cls = cls; st.replacements++;
      if (differs) { e.uvscaled = true; e.uvs[0] = float(t.w[0]) / float(sw); e.uvs[1] = float(t.h[0]) / float(sh); e.uvclamp[0] = sx; e.uvclamp[1] = sy; st.hd_uvscaled++; }
      (void)smaller;
      return true;
    }
    if (!(r.rgba && r.w && r.h && r.w <= 8192 && r.h <= 8192)) return false;
    const bool sx = sw < t.w[0], sy = sh < t.h[0], differs = sw != t.w[0] || sh != t.h[0];
    const bool smaller = sx || sy;
    const bool uniform = uint64_t(r.w) * sh == uint64_t(r.h) * sw && r.w % sw == 0;   // exactly stored x integer tier
    if (differs && !uniform) { st.hd_bad_aspect++; return false; }
#ifndef NIMBUS_FINAL_RELEASE   // 2.2 NOPROF: CPU timers whose only readers are the stats lines and dev reports: dev / test renderers only
    const auto u0 = std::chrono::steady_clock::now();
#endif
    const unsigned lv = std::min(std::max(r.levels, 1u), 14u);
    e = make_texture_chain(r.rgba, r.w, r.h, lv); e.replaced = true;
    if (dbg_tex == 2) { e.dbg_id = ++dbg_n; std::fprintf(stderr, "DBGTEX id %u key %s reg %ux%u hd %ux%u\n", e.dbg_id, dbgkey.c_str(), unsigned(t.w[0]), unsigned(t.h[0]), r.w, r.h); }
    e.cls = cls; st.replacements++; st.hd_bytes_uploaded += size_t(r.w) * r.h * 4;
    if (differs) { e.uvscaled = true; e.uvs[0] = float(t.w[0]) / float(sw); e.uvs[1] = float(t.h[0]) / float(sh); e.uvclamp[0] = sx; e.uvclamp[1] = sy; st.hd_uvscaled++; }
    (void)smaller;
#ifndef NIMBUS_FINAL_RELEASE   // 2.2 NOPROF: CPU timers whose only readers are the stats lines and dev reports: dev / test renderers only
    st.hd_upload_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - u0).count();
#endif
    return true;
  }
  // PERF: per-frame memo of the bind of each frame texture id (a fight frame has ~3,000 draws over ~60 textures; the cache key hashes the CLUT
  // per draw). Only the plain cached-texture path is memoised: target-sampling binds depend on draw order (target generation) and are recomputed.
  std::unordered_map<uint64_t, TexBind> tex_memo_map;
  const bool draw_ids_dbg = NIMBUS_DEVENV("GECORE_DRAW_IDS") != nullptr;
  struct TextureGpuAudit {uint64_t field=UINT64_MAX;uint32_t addr=0;};
  const TextureGpuAudit texture_gpu_audit=[] {
    TextureGpuAudit audit;const char* value=NIMBUS_DEVENV("GECORE_TEXTURE_GPU_AUDIT");if(!value)return audit;
    char* end=nullptr;audit.field=std::strtoull(value,&end,10);if(end&&*end==':')audit.addr=uint32_t(std::strtoul(end+1,nullptr,16));return audit;
  }();
  const uint64_t texture_audit_field=[]{const char* value=NIMBUS_DEVENV("GECORE_TEXTURE_AUDIT");return value?std::strtoull(value,nullptr,10):UINT64_MAX;}();
  const uint32_t proj_mode = [] { const char* e = NIMBUS_DEVENV("NIMBUS_PSP_PROJMODE"); return e ? uint32_t(std::atoi(e) & 3) : 0u; }();   // texture-matrix projection A/B (see vs_main)
  const bool ghost_fix = [] { const char* e = NIMBUS_DEVENV("NIMBUS_PSP_GHOSTFIX"); return e && std::atoi(e) != 0; }();   // STROKE repeat-use suppression (A/B; off by default pending the duplicate-fighter report)
  // SHADOW: boost factor in 1/256 for sampled shadow targets (NIMBUS_PSP_SHADOW percent; 100 or less = off)
  // SHADOW: NIMBUS_PSP_SHADOW="lo,hi" (percent of the shadow texture's alpha): alpha below lo stays clear, lo..hi ramps to 92% opaque, colour to 12%.
  // "0" = off. Default 4,28 (the game's own blob alpha peaks around a quarter). Packed lo | hi << 8 (8-bit each) into the low 16 bits of extra[3].
  const uint32_t shadow_boost = [] { const char* e = NIMBUS_DEVENV("NIMBUS_PSP_SHADOW"); int lo = 4, hi = 28; if (e) { if (std::atoi(e) == 0 && !std::strchr(e, ',')) return 0u; std::sscanf(e, "%d,%d", &lo, &hi); }
    lo = std::clamp(lo, 0, 99); hi = std::clamp(hi, lo + 1, 100); return uint32_t(lo * 255 / 100) | (uint32_t(hi * 255 / 100) << 8); }();
  static bool samples_target_directly(const NimbusGeTexture& tex, unsigned psm, unsigned stride) {
    return tex.psm <= 3 && tex.psm == psm && !tex.swizzle && (tex.bufw[0] == stride || tex.h[0] == 1);
  }

  TexBind prepare_texture(const NimbusGeFrameHeader* f, const NimbusGeTexture& t, const std::vector<Target*>& frame_targets, unsigned tid = UINT32_MAX, bool restored = false, bool stretched = false, uint32_t twrap = 0, bool ai_opaque_draw = false) {
    TexBind b; b.w = t.w[0]; b.h = t.h[0];
    const uint8_t* base = reinterpret_cast<const uint8_t*>(f);
    const uint32_t taddr = t.addr[0];
    // Bytes of this texture held by a live GPU target: the decoder's hint (drawn this frame) or a persistent GPU-authored one.
    // Targets can alias (TTT: a 565 edge buffer and a 64x64 4444 shadow buffer at the same VRAM address): the decoder's hint names
    // the FIRST target of the frame containing the address, so the most recently written target containing it wins.
    // Frame-local memo: the lookup runs BEFORE the target scan for records without a framebuffer hint, so a
    // memo hit costs one hash + one map find. A bind is memoised only when its first resolution found no live target; a framebuffer
    // sample (decoder hint, or a persistent GPU-authored target found below) always takes the RTT / reinterpret path. CLUT identity stays in the key.
    uint64_t fk = 0; const bool memo_ok = tid != UINT32_MAX && t.rt_id == NIMBUS_GE_NONE && !(t.flags & NGE_TEX_COPY_HINT);
    if (memo_ok) {
      fk = mix64(0x7E3A1C9D5B2F4E61ull, t.addr[0]); fk = mix64(fk, t.version); fk = mix64(fk, t.psm | (uint64_t(t.swizzle) << 8) | (uint64_t(t.levels) << 16) | (uint64_t(t.clut_psm) << 24));
      fk = mix64(fk, uint64_t(t.w[0]) | (uint64_t(t.h[0]) << 16) | (uint64_t(t.bufw[0]) << 32)); fk = mix64(fk, uint64_t(t.clut_blob_off) | (uint64_t(t.clut_blob_bytes) << 40)); fk = mix64(fk, t.reserved0);
      fk = mix64(fk, uint64_t(t.clut_shift) | (uint64_t(t.clut_mask) << 8) | (uint64_t(t.clut_start) << 16)); fk = mix64(fk, t.content_hash); fk = mix64(fk, opt.tier | (uint64_t(opt.ai.mode) << 32) | (ai_opaque_draw ? (1ull << 40) : 0ull));
      auto mi = tex_memo_map.find(fk); if (mi != tex_memo_map.end()) { const TexBind& m = mi->second; st.texture_memo_hits++; st.hd_draws[m.entry->cls][m.entry->replaced ? 1 : 0]++; return m; }
    }
    Target* rt = nullptr; unsigned ox = 0, oy = 0;
    if (t.rt_id != NIMBUS_GE_NONE && t.rt_id < frame_targets.size() && frame_targets[t.rt_id] && taddr >= frame_targets[t.rt_id]->fb) {
      Target* c = frame_targets[t.rt_id];
      unsigned ax = 0, ay = 0; Target* recent = target_at(taddr, &ax, &ay);
      if (recent && recent != c && recent->stamp > c->stamp) { c = recent; st.rtt_alias_resolved++; }
      const uint32_t off = (taddr - c->fb) / target_bpp(c->psm); ox = off % c->stride; oy = off / c->stride; rt = c;
    } else if (opt.persistent_rtt && t.psm <= 7) {
      rt = target_at(taddr, &ox, &oy); st.target_scans++;
      // a same-format read may use any GPU-authored target (as before); a reinterpreting read only a recently drawn one (VRAM that
      // a game reuses for CPU-written textures must not be read back from an old target)
      if (rt && !(t.psm <= 3 && t.psm == rt->psm) && rt->last_frame + 4 < frame_no) rt = nullptr;
    }
    if ((t.flags & NGE_TEX_COPY_HINT) && opt.persistent_rtt) {   // memory that holds a copy of a target: the kept picture, unless a target was drawn there since
      unsigned kx = 0, ky = 0; Target* k = kept_at(taddr, 0, 0, &kx, &ky);
      if (k && (!rt || k->stamp > rt->stamp)) { rt = stretched && samples_target_directly(t, k->psm, k->stride) ? kept_small(k) : k; ox = kx; oy = ky; st.copies_used++; }
    }
    // RR2-LINES (Ridge Racer 2 road): a texture that STARTS in rows of the target the GPU never wrote is guest data that merely lies inside the
    // target's scissor-derived extent (RR2: a 256-stride env target whose 481x273 scissor ends 0x340 bytes into the CPU-loaded road texture
    // and its CLUT). Reading it back from the target gave undrawn (zero) texels = dark lines where the road's v wraps. Use the guest bytes.
    if (rt && oy >= rt->wy1) {
      static int nlog = 0;
      if (nlog < 4) { nlog++; std::fprintf(stderr, "[gecore] texture %08x (psm %u %ux%u) starts in never-drawn row %u of target %08x (%ux%u, drawn rows %u): guest bytes used\n",
                                           unsigned(taddr), unsigned(t.psm), unsigned(t.w[0]), unsigned(t.h[0]), oy, rt->fb, rt->w, rt->h, rt->wy1); }
      rt = nullptr;
    }
    if (rt) {
      if (rt->look_hud_moved) look_.hud_reads++;   // LOOK: a target whose closing 2D run went to its look picture is read (counted)
      static const bool rt_log = NIMBUS_DEVENV("GECORE_RT_LOG") != nullptr;
      if (rt_log) {   // diagnostic: distinct (texture, target) shapes sampled from live targets
        static std::unordered_map<uint64_t, int> seen;
        const uint64_t k = mix64(uint64_t(t.psm) | (uint64_t(t.swizzle) << 8) | (uint64_t(t.w[0]) << 16) | (uint64_t(t.h[0]) << 32) | (uint64_t(t.bufw[0]) << 48), uint64_t(rt->psm) | (uint64_t(rt->w) << 8) | (uint64_t(rt->h) << 24) | (uint64_t(rt->stride) << 40));
        if (!seen[k]++) std::fprintf(stderr, "[gecore] rt sample: tex psm %u swz %u %ux%u bufw %u clut_psm %u; target psm %u %ux%u stride %u s%u fb %08x\n", unsigned(t.psm), unsigned(t.swizzle), unsigned(t.w[0]), unsigned(t.h[0]), unsigned(t.bufw[0]), unsigned(t.clut_psm), rt->psm, rt->w, rt->h, rt->stride, rt->s, rt->fb);
      }
      // Same format and pixel size as the target: sample the target directly (full internal resolution).
      if (samples_target_directly(t, rt->psm, rt->stride)) {
        b.rtt = true; b.rt = rt;
        b.rect[0] = float(ox) / float(rt->w); b.rect[1] = float(oy) / float(rt->h); b.rect[2] = float(t.w[0]) / float(rt->w); b.rect[3] = float(t.h[0]) / float(rt->h);
        rt->full_used = true; st.rtt_binds++; st.hd_draws[NGE_TK_FB][0]++; return b;
      }
      // Anything else (CLUT indices, another colour format, other pitch, swizzle): rebuild from the stored bits.
      if (t.psm <= 7 && !(abl & 4)) { b.entry = reinterpret(f, t, rt); if (b.entry) { b.reinterpreted = true; st.rtt_reinterprets++; st.hd_draws[NGE_TK_FB][0]++;
        b.shadow = rt->psm == 2 && rt->w <= 64;   // SHADOW: TTT's fighter shadow (64-wide 4444 target read as CLUT8 indices)
        if (b.entry->uvscaled) { b.uvs = true; b.uvr[0] = 0; b.uvr[1] = 0; b.uvr[2] = b.entry->uvclamp[0] ? b.entry->uvs[0] : -b.entry->uvs[0]; b.uvr[3] = b.entry->uvclamp[1] ? b.entry->uvs[1] : -b.entry->uvs[1]; }   // OUTLINE crop
        return b; } }
    }
    // cache key (ADR-2 decision 6): address, page version, format, CLUT hash (+ shape, which the version does not cover)
    uint64_t clut_hash = t.reserved0 ? (0xC1D7000000000000ull | t.reserved0) : t.clut_blob_bytes ? nge_xxh64(base + t.clut_blob_off, t.clut_blob_bytes, 0) : 0;
    uint64_t key = 0x51ED270B27C3A4D1ull;
    key = mix64(key, t.addr[0]); key = mix64(key, t.version); key = mix64(key, t.psm | (uint64_t(t.swizzle) << 8) | (uint64_t(t.levels) << 16) | (uint64_t(t.clut_psm) << 24));
    key = mix64(key, uint64_t(t.w[0]) | (uint64_t(t.h[0]) << 16) | (uint64_t(t.bufw[0]) << 32)); key = mix64(key, clut_hash);
    key = mix64(key, uint64_t(t.clut_shift) | (uint64_t(t.clut_mask) << 8) | (uint64_t(t.clut_start) << 16)); key = mix64(key, t.content_hash);
    key = mix64(key, opt.tier);
    auto it = textures.find(key);
    const uint64_t audit_hash=texture_audit_field!=UINT64_MAX&&t.level_blob_bytes[0]?nge_xxh64(base+t.level_blob_off[0],t.level_blob_bytes[0],0):0;
    if(texture_audit_field!=UINT64_MAX&&(it==textures.end()||cur_field==texture_audit_field||(audit_hash&&audit_hash!=it->second.audit_texels)))
      std::fprintf(stderr,"[texaudit] field %llu addr %08x psm %u version %016llx content %016llx clut %016llx key %016llx bytes %u raw %016llx cached %016llx hit %u alpha %u\n",(unsigned long long)cur_field,t.addr[0],unsigned(t.psm),(unsigned long long)t.version,(unsigned long long)t.content_hash,(unsigned long long)clut_hash,(unsigned long long)key,t.level_blob_bytes[0],(unsigned long long)audit_hash,(unsigned long long)(it==textures.end()?0:it->second.audit_texels),unsigned(it!=textures.end()),it==textures.end()?0:it->second.amax);
    const bool base_tex_miss = (it == textures.end());
    if (base_tex_miss) {
    // Language changes invalidate replacement bindings. The decoder may omit
    // unchanged texture bytes; retain their exact source snapshot independently.
    // This opt-in is off for games without a translation component.
    if (opt.retain_translation_sources && !restored && t.rt_id == NIMBUS_GE_NONE) {
      const std::array<uint64_t,8> identity={t.addr[0],t.version,t.content_hash,
        uint64_t(t.psm)|(uint64_t(t.swizzle)<<8)|(uint64_t(t.clut_psm)<<16),
        uint64_t(t.w[0])|(uint64_t(t.h[0])<<16)|(uint64_t(t.bufw[0])<<32),
        uint64_t(t.clut_addr)|(uint64_t(t.reserved0)<<32),
        uint64_t(t.clut_shift)|(uint64_t(t.clut_mask)<<8)|(uint64_t(t.clut_start)<<16),t.clut_entries};
      auto found=source_snapshots_.find(identity);
      if (found!=source_snapshots_.end()) {
        found->second.used=frame_no;
        if (!t.level_blob_bytes[0]) { st.source_restore_hits++; return prepare_texture(reinterpret_cast<const NimbusGeFrameHeader*>(found->second.bytes.data()),found->second.texture,frame_targets,tid,true); }
      } else if (t.level_blob_bytes[0] && (t.psm<4 || t.psm>7 || t.clut_blob_bytes)) {
        SourceSnapshot source;source.texture=t;source.used=frame_no;source.bytes.resize(sizeof(NimbusGeFrameHeader));
        std::memcpy(source.bytes.data(),f,sizeof(NimbusGeFrameHeader));
        const auto* bytes=reinterpret_cast<const uint8_t*>(f);
        auto append=[&](uint32_t off,uint32_t count){const uint32_t next=uint32_t(source.bytes.size());source.bytes.insert(source.bytes.end(),bytes+off,bytes+off+count);return count?next:0u;};
        for(unsigned level=0;level<8;level++)source.texture.level_blob_off[level]=append(t.level_blob_off[level],t.level_blob_bytes[level]);
        source.texture.clut_blob_off=append(t.clut_blob_off,t.clut_blob_bytes);
        constexpr size_t budget=64u*1024u*1024u;
        if(source.bytes.size()<=budget) {
          while(source_snapshot_bytes_+source.bytes.size()>budget&&!source_snapshots_.empty()) {
            auto oldest=std::min_element(source_snapshots_.begin(),source_snapshots_.end(),[](const auto& a,const auto& b){return a.second.used<b.second.used;});
            source_snapshot_bytes_-=oldest->second.bytes.size();source_snapshots_.erase(oldest);
          }
          source_snapshot_bytes_+=source.bytes.size();source_snapshots_.emplace(identity,std::move(source));
        }
      }
    }
      if (!t.level_blob_bytes[0]) { st.approx.texture_missing++; b.entry = &white; return b; }   // dedupe hit we never saw
      NgeTexDesc d{t.psm, t.swizzle, t.clut_psm, t.clut_shift, t.clut_mask, t.clut_start, t.w[0], t.h[0], t.bufw[0], t.clut_entries};
      const uint8_t* clut = t.clut_blob_bytes ? base + t.clut_blob_off : nullptr;
      std::vector<uint8_t> rgba(size_t(t.w[0]) * t.h[0] * 4);
      if (nge_tex_decode(rgba.data(), &d, base + t.level_blob_off[0], t.level_blob_bytes[0], clut, t.clut_blob_bytes)) {
        // TASK72: never silent. A refused level is drawn as the 1x1 white fallback (whole quads turn white); the usual cause is a
        // decoder/texlib skew (a host built after TEX-SCRAMBLE sends swizzled bufw<w levels spill-sized, a renderer built before it
        // clamps bufw to w and wants more bytes). First 8 per process, with the bytes the texlib wanted.
        if (st.texture_decode_failures < 8)
          std::fprintf(stderr, "[gecore] texture decode refused (drawn white): psm %u swz %u %ux%u bufw %u addr %08x bytes %u need %zu\n", unsigned(t.psm), unsigned(t.swizzle),
                       unsigned(t.w[0]), unsigned(t.h[0]), unsigned(t.bufw[0]), unsigned(t.addr[0]), unsigned(t.level_blob_bytes[0]),
                       nge_tex_level_bytes_w(t.psm, t.w[0], t.bufw[0] ? t.bufw[0] : t.w[0], t.h[0], t.swizzle));
        st.texture_decode_failures++; st.approx.texture_missing++; b.entry = &white; return b;
      }
      TexEntry e; std::string dbgkey;
      // replacement lookup (Classic = tier 0: none). With a key index (HD pack): canonical KEYS-V2 key first, the legacy key only for runtime-only classes.
      if (opt.tier && opt.resolver) {
#ifndef NIMBUS_FINAL_RELEASE   // 2.2 NOPROF: CPU timers whose only readers are the stats lines and dev reports: dev / test renderers only
        const auto h0 = std::chrono::steady_clock::now();
#endif
        GeReplacement r; bool hit = false; uint8_t cls = 5; unsigned sw = t.w[0], sh = t.h[0]; std::string pkey;
        if (opt.key_index) {
          if (!texkey_cache) { texkey_cache = nge_texkey_cache_new(); if (texkey_cache) nge_texkey_cache_set_legacy(texkey_cache, 0); }
          NgeTexCanon c; std::memset(&c, 0, sizeof c);
          nge_texkey_canon(opt.key_index, texkey_cache, &t, base + t.level_blob_off[0], t.level_blob_bytes[0], clut, t.clut_blob_bytes, nullptr, &c);
          cls = c.cls <= NGE_TK_FB ? c.cls : 5; dbgkey = c.key;
          if (cls != NGE_TK_FB && cls != NGE_TK_NODATA) {
            hit = opt.resolver(opt.resolver_user, c.key, opt.tier, &r); if (r.pending) pkey = c.key;
            if (!hit && cls != NGE_TK_STATIC) {   // first-seen-key packs: runtime-only classes may still match the legacy key
              char k80[80]; nge_tex_make_key(k80, &t, base + t.level_blob_off[0], t.level_blob_bytes[0], clut, t.clut_blob_bytes);
              hit = opt.resolver(opt.resolver_user, k80, opt.tier, &r); if (hit) st.hd_legacy_hits++; if (r.pending) pkey = k80;
            }
            if (cls == NGE_TK_STATIC && c.w && c.h) { sw = c.w; sh = c.h; }
          }
        } else {
          char k80[80]; nge_tex_make_key(k80, &t, base + t.level_blob_off[0], t.level_blob_bytes[0], clut, t.clut_blob_bytes);
          hit = opt.resolver(opt.resolver_user, k80, opt.tier, &r); if (r.pending) pkey = k80;
        }
        // HUD 2.0: also Tag Team's run-time text (32x16 CLUT4 glyph strips): any run-time class, CLUT4/CLUT8, 16 or 32 high (dev dump only; nothing happens without GECORE_DUMP_STRIPS)
        if (!hit && !r.pending && (t.h[0] == 32 || (t.h[0] == 16 && (t.psm == 4 || t.psm == 5))) && cls != NGE_TK_STATIC && cls != NGE_TK_FB && cls != NGE_TK_NODATA) {
          static const char* dd = NIMBUS_DEVENV("GECORE_DUMP_STRIPS");
          if (dd && dd[0]) { std::string kk = dbgkey; if (kk.empty()) { char k80[80]; nge_tex_make_key(k80, &t, base + t.level_blob_off[0], t.level_blob_bytes[0], clut, t.clut_blob_bytes); kk = k80; }
            static std::unordered_set<std::string> seen_strips; if (seen_strips.insert(kk).second) fix17_write_png(std::string(dd) + "/" + kk + ".png", rgba.data(), t.w[0], t.h[0]); }
        }
#ifndef NIMBUS_FINAL_RELEASE   // 2.2 NOPROF: CPU timers whose only readers are the stats lines and dev reports: dev / test renderers only
        st.hd_resolve_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - h0).count();
#endif
        e.cls = cls;
        if (hit) install_hd(e, r, t, sw, sh, cls, dbgkey);
        else if (r.pending && !pkey.empty()) { e.hd_pending = true; e.pend_key = pkey; e.pend_sw = sw; e.pend_sh = sh; e.cls = cls; st.hd_pending_frames++; }
        if (pack_failed) { b.entry = &white; return b; }
      }
#ifndef NIMBUS_FINAL_RELEASE   // 2.2 NOPROF: CPU timers whose only readers are the stats lines and dev reports: dev / test renderers only
      const auto orig0 = std::chrono::steady_clock::now();
#endif
      const bool orig_pending = e.hd_pending;
      if (!e.tex) {
        // mip chain only when every level is present and halves (WebGPU mip sizes)
        unsigned levels = 1; std::vector<std::vector<uint8_t>> mips(1);
        for (unsigned l = 1; l < t.levels; l++) {
          if (t.w[l] != std::max(1u, unsigned(t.w[0]) >> l) || t.h[l] != std::max(1u, unsigned(t.h[0]) >> l) || !t.level_blob_bytes[l]) break;
          NgeTexDesc dl = d; dl.w = t.w[l]; dl.h = t.h[l]; dl.bufw = t.bufw[l];
          std::vector<uint8_t> px(size_t(t.w[l]) * t.h[l] * 4);
          if (nge_tex_decode(px.data(), &dl, base + t.level_blob_off[l], t.level_blob_bytes[l], clut, t.clut_blob_bytes)) break;
          mips.push_back(std::move(px)); levels++;
        }
        const uint8_t cls0 = e.cls; const bool pend = e.hd_pending; const std::string pk = e.pend_key; const unsigned psw = e.pend_sw, psh = e.pend_sh;
        e = make_texture(rgba.data(), t.w[0], t.h[0], &mips, levels, t.addr[0]); e.cls = cls0; e.hd_pending = pend; e.pend_key = pk; e.pend_sw = psw; e.pend_sh = psh;
        e.psm = t.psm;
        constexpr size_t kAiSrcBudget = 32u * 1024u * 1024u;
        if (!e.replaced && !e.hd_pending && t.w[0] >= 8u && t.h[0] >= 8u && t.w[0] <= 512u && t.h[0] <= 512u &&
            ai_src_bytes + rgba.size() <= kAiSrcBudget) {
          e.ai_src_rgba = std::make_shared<std::vector<uint8_t>>(rgba);
          ai_src_bytes += rgba.size();
        }
      }
#ifndef NIMBUS_FINAL_RELEASE   // 2.2 NOPROF: CPU timers whose only readers are the stats lines and dev reports: dev / test renderers only
      if (orig_pending) st.hd_pending_orig_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - orig0).count();
#else
      (void)orig_pending;
#endif
      e.audit_texels=audit_hash;
      st.hd_keys[e.cls][e.replaced ? 1 : 0]++;
      st.texture_uploads++;
      it = textures.emplace(key, std::move(e)).first;
    } else {
      st.texture_cache_hits++;
      TexEntry& pe = it->second;
      if (pe.hd_pending && opt.tier && opt.resolver && hd_frame_bytes >= hd_budget) st.hd_deferred++;
      else if (pe.hd_pending && opt.tier && opt.resolver) {   // the original is shown; ask the pack again (async decode finished?)
        GeReplacement r; const bool hit = opt.resolver(opt.resolver_user, pe.pend_key.c_str(), opt.tier, &r);
        if (hit) { TexEntry old = std::move(pe); const uint8_t cls0 = old.cls; pe = TexEntry(); pe.cls = cls0; pe.last_frame = old.last_frame; install_hd(pe, r, t, old.pend_sw, old.pend_sh, cls0, pe.pend_key); hd_frame_bytes += size_t(r.w) * r.h * 4;
                   if (!pe.replaced) pe = std::move(old), pe.hd_pending = false; }   // bad aspect: keep the original for good
        else if (!r.pending) pe.hd_pending = false;   // final miss
        else st.hd_pending_frames++;
      }
    }
    if (!t.level_blob_bytes[0] && t.content_hash) dedupe_seen = true;   // decoder dedupe on: never evict (it will not resend)
    it->second.last_frame = frame_no;
    b.entry = &it->second;
    // Live real-time AI upscaling (Scout V2.1 / Worker V2): strictly async swap-in, never active when an HD texture pack is loaded.
    const bool hd_pack_active = (opt.tier && opt.resolver) || it->second.replaced || it->second.hd_pending;
    if (!hd_pack_active && opt.ai.mode != 0u && opt.ai.enqueue && it->second.tex &&
        it->second.w >= 8u && it->second.h >= 8u &&
        it->second.w <= opt.ai.max_dim && it->second.h <= opt.ai.max_dim &&
        uint64_t(it->second.w) * it->second.h <= opt.ai.max_pixels &&
        it->second.w * 4u <= max_tex_dim && it->second.h * 4u <= max_tex_dim) {
      auto& hist = ai_slot_hist[t.addr[0]];
      if (base_tex_miss) {
        const uint64_t cur_hash = t.content_hash ? t.content_hash : key;
        if (hist.last_hash != 0u && cur_hash != hist.last_hash && frame_no > hist.frame && (frame_no - hist.frame) <= 12u) {
          hist.streak++;
          if (hist.streak >= 2u) hist.stream_until = frame_no + 30u;
        } else if (frame_no > hist.frame && (frame_no - hist.frame) > 12u) {
          hist.streak = 0u;
        }
        if (frame_no > hist.frame || hist.frame == 0u) {
          hist.frame = frame_no;
          hist.last_hash = cur_hash;
        }
      }
      const uint64_t ai_key = mix64(key, (uint64_t(opt.ai.mode) | (ai_opaque_draw ? (1ull << 8) : 0ull)) ^ 0xA1E0B057ull);
      auto ai_it = ai_textures.find(ai_key);
      if (ai_it != ai_textures.end()) {
        ai_it->second.last_frame = frame_no;
        b.entry = &ai_it->second;
      } else if (frame_no > hist.stream_until && ai_pending.find(ai_key) == ai_pending.end() &&
                 ai_pending.size() < 64u && ai_enqueues_this_frame < 4u &&
                 it->second.ai_src_rgba && !it->second.ai_src_rgba->empty()) {
        const uint32_t bu = (twrap & 1u) ? 0u : 1u;
        const uint32_t bv = ((twrap >> 8u) & 1u) ? 0u : 1u;
        if (opt.ai.enqueue(opt.ai.user, ai_key, opt.ai.mode, it->second.ai_src_rgba->data(),
                           it->second.w, it->second.h, psm_to_format_id(it->second.psm),
                           bu, bv, ai_opaque_draw ? 0 : -1)) {
          ai_pending.emplace(ai_key, AiPendingMeta{it->second.w, it->second.h, it->second.amax, it->second.cls, it->second.psm, frame_no});
          ++ai_enqueues_this_frame;
        }
      }
    }
    st.hd_draws[it->second.cls][it->second.replaced ? 1 : 0]++;
    if (it->second.uvscaled) { b.uvs = true; b.uvr[0] = 0; b.uvr[1] = 0; b.uvr[2] = it->second.uvclamp[0] ? it->second.uvs[0] : -it->second.uvs[0]; b.uvr[3] = it->second.uvclamp[1] ? it->second.uvs[1] : -it->second.uvs[1]; }
    if (memo_ok && !rt) tex_memo_map.emplace(fk, b);
    return b;
  }

  // PERF17: (re)build the scene's ID min/max pyramid unless it is current for this generation; queues the IdMM command (before the stroke Reinterp)
  void build_idmm(Target* scene) {
    const unsigned sw = scene->w * scene->s, sh = scene->h * scene->s;
    const unsigned w1 = (sw + 3) / 4, h1 = (sh + 3) / 4, w2 = (w1 + 3) / 4, h2 = (h1 + 3) / 4;
    if (idmm.src == scene && idmm.gen == scene->gen && idmm.stamp == scene->stamp && idmm.sw == sw && idmm.sh == sh && idmm.v2) return;
    if (!idmm.t1 || idmm.w1 != w1 || idmm.h1 != h1) {
      const wgpu::TextureDescriptor t1{.label = "PSP GE ID min/max L1", .usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding, .dimension = wgpu::TextureDimension::e2D, .size = {w1, h1, 1}, .format = wgpu::TextureFormat::RG8Unorm};
      const wgpu::TextureDescriptor t2{.label = "PSP GE ID min/max L2", .usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding, .dimension = wgpu::TextureDimension::e2D, .size = {w2, h2, 1}, .format = wgpu::TextureFormat::RG8Unorm};
      idmm.t1 = dev.CreateTexture(&t1); idmm.v1 = idmm.t1.CreateView(); idmm.t2 = dev.CreateTexture(&t2); idmm.v2 = idmm.t2.CreateView(); idmm.w1 = w1; idmm.h1 = h1; idmm.w2 = w2; idmm.h2 = h2; idmm.g2 = nullptr; idmm.src = nullptr;
      const wgpu::BindGroupEntry e2{.binding = 0, .textureView = idmm.v1}; const wgpu::BindGroupDescriptor b2{.layout = mm_layout, .entryCount = 1, .entries = &e2}; idmm.g2 = dev.CreateBindGroup(&b2);
    }
    if (idmm.src != scene) { const wgpu::BindGroupEntry e1{.binding = 0, .textureView = scene->view}; const wgpu::BindGroupDescriptor b1{.layout = mm_layout, .entryCount = 1, .entries = &e1}; idmm.g1 = dev.CreateBindGroup(&b1); }
    idmm.src = scene; idmm.gen = scene->gen; idmm.stamp = scene->stamp; idmm.sw = sw; idmm.sh = sh;
    Cmd c; c.kind = Cmd::IdMM; c.tgt = scene; c.texgroup = idmm.g1; c.dstgroup = idmm.g2; cmds.push_back(std::move(c));
  }
  // Rebuild texture `t` (level 0) from the stored bits of target `rt` into a pooled 1x RGBA8 texture (Reinterp command).
  // OUTLINE: a pixel-aligned read of a scaled target is rebuilt at min(target scale, outline scale) instead (N x N texels per PSP pixel), cropped
  // to the target rows/columns it covers (+1 texel border for neighbour taps); the draw maps its UVs onto the crop (TexBind::uvs).
  TexEntry* reinterpret(const NimbusGeFrameHeader* f, const NimbusGeTexture& t, Target* rt) {
    const uint8_t* base = reinterpret_cast<const uint8_t*>(f);
    if (t.w[0] == 0 || t.h[0] == 0 || t.w[0] > 1024 || t.h[0] > 1024) return nullptr;
    rt->exact = true;   // its bits are consumed from now on: quantise 16-bit writes, RMW blends
    st.approx.rtt_format++;
    if (t.levels > 1) st.approx.rtt_levels++;
    // texels outside the target come from the guest copy (stale by design): count when the level reaches past the target
    const uint64_t tend = uint64_t(rt->fb) + uint64_t(rt->stride) * target_bpp(rt->psm) * rt->h;
    if (t.addr[0] < rt->fb || uint64_t(t.addr[0]) + t.level_blob_bytes[0] > tend) st.approx.rtt_partial++;
    // the CLUT itself inside a drawn target region: its guest bytes may be stale
    if (t.psm >= 4 && t.clut_addr) { unsigned cx = 0, cy = 0; Target* ct = target_at(t.clut_addr, &cx, &cy); (void)cy; if (ct && cx < 480) st.approx.clut_in_target++; }
    ReUniform u{}; std::memset(&u, 0, sizeof u);
    u.tgt[0] = rt->fb; u.tgt[1] = rt->stride; u.tgt[2] = rt->psm; u.tgt[3] = rt->s;
    // RR2-LINES 2: only rows the GPU may have written come from the target; texels in rows below (never drawn) are the guest's own bytes
    // (RR2 arcade12: car textures stored right after the lens-flare probe's scratch target were rebuilt from its undrawn, zero rows = black cars)
    u.tgt2[0] = rt->w; u.tgt2[1] = std::min(rt->h, rt->wy1);
    u.tex[0] = t.addr[0]; u.tex[1] = t.bufw[0]; u.tex[2] = t.psm; u.tex[3] = t.swizzle;
    u.tex2[0] = t.w[0]; u.tex2[1] = t.h[0]; u.tex2[3] = t.clut_psm & 3;
    u.cmode[0] = t.clut_shift; u.cmode[1] = t.clut_mask; u.cmode[2] = t.clut_start; u.cmode[3] = t.level_blob_bytes[0] ? 1 : 0;
    unsigned ew = t.w[0], eh = t.h[0], cw = t.w[0], ch = t.h[0], os = 1;   // texture pixels, texel crop, out scale
    if (rt->s > 1 && outline_scale() > 1 && t.addr[0] >= rt->fb && (t.addr[0] - rt->fb) % target_bpp(rt->psm) == 0
        && texel_aligned(t.psm, t.swizzle, t.bufw[0], rt->psm, rt->stride)) {
      const uint32_t off = (t.addr[0] - rt->fb) / target_bpp(rt->psm); const unsigned ox = off % rt->stride, oy = off / rt->stride;
      if (ox < rt->w && oy < rt->h) {
        os = std::min(rt->s, outline_scale()); cw = std::min<unsigned>(t.w[0], rt->w - ox + 1); ch = std::min<unsigned>(t.h[0], rt->h - oy + 1);
        ew = cw * os; eh = ch * os; u.tgt2[2] = os; st.rtt_reinterprets_hd++;
        // PERF17: texel (u, v) is target pixel (ox + u, oy + v) and the output scale is the target's: the shader reads sample px + (ox, oy) * s directly
        if (os == rt->s && !getenv_nofast) { u.xtra[0] = ox; u.xtra[1] = oy; u.cmode[3] |= 1u << 17; }
      }
    }
    // PERF17 guard: a dead (not drawn) mask must only ever be read by the stroke rebuild
    const bool dead_mask = rt->dead_frame == frame_no;
    // Stroke detection compares the ID buffer at two subpixel offsets using an absolute difference,
    // three multiply passes -> at HD a 3 px double band. When the full-width 565 edge mask is rebuilt at HD for the composite, the shader keeps
    // the game's ink colour only on the true object edge (ID change between neighbouring internal pixels of the scene target): one clean line.
    Target* scene = nullptr;
    if (os > 1 && stroke_on && rt->psm == 0 && t.psm == 6 && t.w[0] >= kPspW) {
      for (auto& [k, tg] : targets) if (tg.get() != rt && tg->psm == 3 && tg->w >= kPspW && tg->h >= kPspH && tg->gpu_authored && tg->s > 1 && (!scene || tg->stamp > scene->stamp)) scene = tg.get();
      if (scene) { u.tgt2[3] = scene->s; u.cmode[3] |= (std::clamp(opt.ink_width, 1u, 8u) << 8); st.stroke_masks++; }
    }
    if (dead_mask && !scene) { static int nw = 0; if (nw++ < 8) std::fprintf(stderr, "[gecore] WARNING: dead ink mask read without a stroke rebuild (field %llu)\n", (unsigned long long)cur_field); }
    if (t.psm >= 4 && t.clut_blob_bytes) {
      const unsigned esz = (t.clut_psm & 3) == 3 ? 4 : 2; const unsigned n = std::min<unsigned>({t.clut_entries, t.clut_blob_bytes / esz, 512u});
      for (unsigned i = 0; i < n; i++) { uint32_t v = 0; std::memcpy(&v, base + t.clut_blob_off + size_t(i) * esz, esz); u.clut[i] = v; }
      u.tex2[2] = n;
      if (scene) {   // STROKE: ink colour = the darkest palette entry, found once here instead of per ink pixel in the shader (RP5: the 512-entry loop per pixel)
        const unsigned cp = t.clut_psm & 3; float best = 4.f, ink[4] = {0, 0, 0, 1};
        for (unsigned i = 0; i < n; i++) {
          const uint32_t v = u.clut[i]; float c[4];
          if (cp == 0) { c[0] = (v & 31) / 31.f; c[1] = ((v >> 5) & 63) / 63.f; c[2] = ((v >> 11) & 31) / 31.f; c[3] = 1.f; }
          else if (cp == 1) { c[0] = (v & 31) / 31.f; c[1] = ((v >> 5) & 31) / 31.f; c[2] = ((v >> 10) & 31) / 31.f; c[3] = float((v >> 15) & 1); }
          else if (cp == 2) { c[0] = (v & 15) / 15.f; c[1] = ((v >> 4) & 15) / 15.f; c[2] = ((v >> 8) & 15) / 15.f; c[3] = ((v >> 12) & 15) / 15.f; }
          else { c[0] = (v & 255) / 255.f; c[1] = ((v >> 8) & 255) / 255.f; c[2] = ((v >> 16) & 255) / 255.f; c[3] = ((v >> 24) & 255) / 255.f; }
          const float l = c[0] + c[1] + c[2]; if (l < best) { best = l; std::memcpy(ink, c, sizeof ink); }
        }
        ink[0] *= 0.4f; ink[1] *= 0.4f; ink[2] *= 0.4f;   // the game's 1x ink reads near-black on screen
        std::memcpy(u.ink, ink, sizeof ink);
      }
    }
    uint64_t key = 0xBEEF;
    key = mix64(key, reinterpret_cast<uintptr_t>(rt)); key = mix64(key, rt->gen);
    if (scene) { key = mix64(key, reinterpret_cast<uintptr_t>(scene)); key = mix64(key, scene->gen); key = mix64(key, scene->stamp); }
    key = mix64(key, nge_xxh64(&u, sizeof u, 0));
    if (t.level_blob_bytes[0]) key = mix64(key, t.content_hash ^ t.version);
    // pooled entry: same key (still valid: reuse without a pass), else a free one of that size, else a new one
    ReEntry* e = nullptr;
    // the crop's UV factors (register texels / cropped texels): 1 = whole texture
    const float uvx = float(t.w[0]) / float(cw), uvy = float(t.h[0]) / float(ch); const bool cropped = cw != t.w[0] || ch != t.h[0];
    for (auto& p : re_pool) if (p->key == key && p->w == ew && p->h == eh) { e = p.get(); break; }
    if (e) { e->frame = frame_no; st.rtt_reinterpret_hits++; e->te.uvscaled = cropped; e->te.uvs[0] = uvx; e->te.uvs[1] = uvy;
      // STROKE ghosts: the game multiplies the ink composite 3x at +-1 px offsets; only the first use of the stroke mask per frame draws it, the repeats multiply by white
      if (e->stroke && ghost_fix) { if (e->use_frame == frame_no) { if (++e->uses > 1) return &white; } else { e->use_frame = frame_no; e->uses = 1; } }
      return &e->te; }
    const size_t gbytes = std::max<size_t>(4, (size_t(t.level_blob_bytes[0]) + 3) & ~size_t(3));
    for (auto& p : re_pool) if (p->frame != frame_no && p->w == ew && p->h == eh && p->gcap >= gbytes) { e = p.get(); break; }
    if (!e) {
      re_pool.push_back(std::make_unique<ReEntry>()); e = re_pool.back().get(); e->w = ew; e->h = eh;
      const wgpu::TextureDescriptor td{.label = "PSP GE reinterpreted texture", .usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding,
        .dimension = wgpu::TextureDimension::e2D, .size = {e->w, e->h, 1}, .format = kColor};
      e->tex = create_tex(&td); e->view = e->tex.CreateView(); e->te.tex = e->tex; e->te.view = e->view; e->te.w = e->w; e->te.h = e->h;
      const wgpu::BufferDescriptor ub{.label = "PSP GE reinterpret params", .usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst, .size = sizeof(ReUniform)};
      e->ubuf = dev.CreateBuffer(&ub);
    }
    if (e->gcap < gbytes) {
      e->gcap = std::max<size_t>(gbytes, 4096);
      const wgpu::BufferDescriptor gb{.label = "PSP GE reinterpret guest bytes", .usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst, .size = e->gcap};
      e->gbuf = dev.CreateBuffer(&gb); e->group_src = nullptr;
    }
    e->key = key; e->frame = frame_no; e->hd = os > 1; e->te.uvscaled = cropped; e->te.uvs[0] = uvx; e->te.uvs[1] = uvy; e->stroke = scene != nullptr; e->use_frame = frame_no; e->uses = 1;
    queue.WriteBuffer(e->ubuf, 0, &u, sizeof u);
    if (t.level_blob_bytes[0]) {
      std::vector<uint8_t> g(gbytes, 0); std::memcpy(g.data(), base + t.level_blob_off[0], t.level_blob_bytes[0]);
      queue.WriteBuffer(e->gbuf, 0, g.data(), gbytes);
    }
    const wgpu::TextureView& idv = scene ? scene->view : rt->view;
    if (scene) build_idmm(scene);
    const wgpu::TextureView& mmv = scene ? idmm.v2 : idmm.dv;
    if (e->group_src != rt->view.Get() || e->group_src2 != idv.Get() || e->group_src3 != mmv.Get()) {
      const wgpu::BindGroupEntry be[5] = {{.binding = 0, .buffer = e->ubuf, .size = sizeof(ReUniform)}, {.binding = 1, .textureView = rt->view}, {.binding = 2, .buffer = e->gbuf, .size = e->gcap}, {.binding = 3, .textureView = idv}, {.binding = 4, .textureView = mmv}};
      const wgpu::BindGroupDescriptor bd{.layout = re_layout, .entryCount = 5, .entries = be}; e->group = dev.CreateBindGroup(&bd); e->group_src = rt->view.Get(); e->group_src2 = idv.Get(); e->group_src3 = mmv.Get();
    }
    Cmd c; c.kind = Cmd::Reinterp; c.re = e; c.tgt = rt; cmds.push_back(std::move(c));
    return &e->te;
  }

  // ---- frame ----
  GePreFrame own_pre; GePreFrame* pre_ = nullptr; size_t pre_ix = 0; bool pre_swapped = false;   // pre_swapped: `verts` IS the pre-decoded array (zero copy): draw bases are the pre offsets, skips never truncate it
  void unrecord(size_t v0, size_t i0) { if (!pre_swapped) { verts.resize(v0); indices.resize(i0); } }
  bool render(const NimbusGeFrameHeader* f, size_t bytes, GePreFrame* pre = nullptr) {
    play_started = true;
    // The first frame after opening an HD pack must also use the preload
    // barrier belongs to the preload-only games (nimbus/pack_preload_only.hpp: the whole compressed pack resident before play). The four shipped PSP
    // games keep their run-time resolver and texture cache, as in 2.1: a pack tier with a resolver is their normal state, never a failure.
    if (pack_failed || (nimbus::packs::preload_only() && opt.tier && opt.resolver && !pack_ready)) {
      pack_failure("configured replacements have not completed the explicit preload barrier"); return false;
    }
    pre_ = pre; pre_ix = 0;
#ifndef NIMBUS_FINAL_RELEASE   // 2.2 NOPROF: CPU timers whose only readers are the stats lines and dev reports: dev / test renderers only
    const auto t0 = std::chrono::steady_clock::now();
#endif
    if (!(pre && pre->validated) && nimbus_ge_frame_validate(f, bytes)) { st.invalid_frames++; return false; }   // PERF: the decode thread validated this frame in ge_predecode
    frame_no++; st.frames++; hd_frame_bytes = 0;
#ifndef NIMBUS_FINAL_RELEASE
    if (dbg_rows && frame_no % dbg_rows_every == 0) dbg_rows_dump();   // 2.2 ROWS-37 (dev)
#endif
    cur_field = f->field;
    if(ge_display_audit(f->field))std::fprintf(stderr,"[gedisplay-frame] field %llu seq %llu flags %u header_target %u records %u bytes %zu fnv %016llx\n",(unsigned long long)f->field,(unsigned long long)f->frame_seq,unsigned(f->flags),f->display_target,f->record_count,bytes,(unsigned long long)display_audit_hash(f,bytes));
    if (f->flags & NGE_FRAME_REPEAT) { st.repeats++; return true; }
    if (!pre) { ge_predecode(f, bytes, own_pre); pre_ = &own_pre; }   // the marks of 2D pictures need the whole frame: one path for every caller
    verts.clear(); indices.clear(); ubo.clear(); ub_dedup.clear(); last_ub = UINT32_MAX; cmds.clear(); frame_temps.clear(); retired.clear();
    forget_old_copies();
    tex_memo_map.clear();
    ai_enqueues_this_frame = 0;
    if (ai_slot_hist.size() > 4096u) ai_slot_hist.clear();
    drain_ai_completed();
    static const uint64_t predecode_audit=[] { const char* value=std::getenv("GECORE_PREDECODE_AUDIT");return value?std::strtoull(value,nullptr,10):UINT64_MAX;}();
    if(pre_&&f->field==predecode_audit) {
      GePreFrame fresh;ge_predecode(f,bytes,fresh);
      const bool veq=pre_->verts.size()==fresh.verts.size()&&!std::memcmp(pre_->verts.data(),fresh.verts.data(),fresh.verts.size()*sizeof(GeVertex));
      const bool ieq=pre_->indices==fresh.indices;
      std::fprintf(stderr,"[preaudit] field %llu queued vertices %zu indices %zu draws %zu hash %016llx/%016llx fresh vertices %zu indices %zu draws %zu hash %016llx/%016llx equal %u/%u\n",(unsigned long long)f->field,pre_->verts.size(),pre_->indices.size(),pre_->draws.size(),(unsigned long long)nge_xxh64(pre_->verts.data(),pre_->verts.size()*sizeof(GeVertex),0),(unsigned long long)nge_xxh64(pre_->indices.data(),pre_->indices.size()*4,0),fresh.verts.size(),fresh.indices.size(),fresh.draws.size(),(unsigned long long)nge_xxh64(fresh.verts.data(),fresh.verts.size()*sizeof(GeVertex),0),(unsigned long long)nge_xxh64(fresh.indices.data(),fresh.indices.size()*4,0),unsigned(veq),unsigned(ieq));
      if(!veq)for(size_t i=0;i<std::min(pre_->verts.size(),fresh.verts.size());i++)if(std::memcmp(&pre_->verts[i],&fresh.verts[i],sizeof(GeVertex))) {
        const auto& a=pre_->verts[i];const auto& b=fresh.verts[i];std::fprintf(stderr,"[preaudit] first vertex %zu queued xy %g,%g,%g uv %g,%g color %08x fresh xy %g,%g,%g uv %g,%g color %08x\n",i,a.pos[0],a.pos[1],a.pos[2],a.uv[0],a.uv[1],a.color,b.pos[0],b.pos[1],b.pos[2],b.uv[0],b.uv[1],b.color);break;
      }
    }
    static const bool predecode_copy=std::getenv("GECORE_PREDECODE_COPY")!=nullptr; // diagnostic: existing append/rebase path
    pre_swapped = false; if (pre_ && !predecode_copy && !pre_->verts.empty()) { verts.swap(pre_->verts); pre_swapped = true; }   // the decode thread's vertices become this frame's vertex array
    ph_fetch = ph_tex = ph_interp = 0;
    text_plan_.build(f,opt.text_runs,[&](const GeTextRunRule& rule) {
      if(text_images_.find(rule.asset_key)!=text_images_.end())return true;
      if(!opt.resolver)return false;
      GeReplacement image;
      if(!opt.resolver(opt.resolver_user,rule.asset_key.c_str(),opt.tier,&image)) { pack_failure("translation asset is absent from GPU stock"); return false; }
      auto entry = resident_entry(image); if (!entry.tex) return false;
      text_images_.emplace(rule.asset_key,std::move(entry));
      return true;
    },[&](const auto& identity,const NimbusGeTexture** texture,const uint8_t** bytes) {
      auto source=source_snapshots_.find(identity);if(source==source_snapshots_.end())return false;
      source->second.used=frame_no;*texture=&source->second.texture;*bytes=source->second.bytes.data();return true;
    });
    if (pack_failed) return false;
    prescan(f);
#ifndef NIMBUS_FINAL_RELEASE   // 2.2 NOPROF: CPU timers whose only readers are the stats lines and dev reports: dev / test renderers only
    const auto t_prescan = std::chrono::steady_clock::now();
#endif
    std::vector<const NimbusGeState*> states; std::vector<Target*> ftargets; std::vector<Depth*> fdepths; std::vector<const NimbusGeTexture*> ftex;
    std::vector<uint64_t> hud_hashes;
    const NimbusGeState* cur_state = nullptr; Target* cur_target = nullptr; Depth* cur_depth = nullptr;
    const NimbusGeDisplay* display = nullptr; const NimbusGeTexture* trx_bytes = nullptr;
    auto put = [](auto& v, uint32_t id, auto p) { if (id >= v.size()) v.resize(size_t(id) + 1, nullptr); v[id] = p; };
    for (const NimbusGeRecord* r = nimbus_ge_first(f); r; r = nimbus_ge_next(f, r)) {
      const void* p = nimbus_ge_payload(r);
      switch (r->kind) {
        case NGE_STATE: { auto* sp = static_cast<const NimbusGeState*>(p); put(states, sp->id, sp); cur_state = sp; break; }
        case NGE_TARGET: {
          auto* tg = static_cast<const NimbusGeTarget*>(p);
          Target* t = find_target(tg->fb_addr, tg->fb_stride, tg->fb_psm);
          if (!t) t = ensure_target(tg->fb_addr, tg->fb_stride, tg->fb_psm, tg->width, tg->height, std::clamp(opt.scale, 1u, 8u));
          Depth* d = (tg->flags & NGE_TARGET_DEPTH) && tg->z_stride ? depth(tg->z_addr, t->w, t->h, t->s) : nullptr;
          if(ge_display_audit(f->field))std::fprintf(stderr,"[gedisplay-target] field %llu id %u fb %08x stride %u psm %u actual %08x tex %p view %p\n",(unsigned long long)f->field,tg->id,tg->fb_addr,tg->fb_stride,tg->fb_psm,t->fb,static_cast<void*>(t->tex.Get()),static_cast<void*>(t->view.Get()));
          put(ftargets, tg->id, t); put(fdepths, tg->id, d); cur_target = t; cur_depth = d; break;
        }
        case NGE_TEXTURE: { auto* tx = static_cast<const NimbusGeTexture*>(p); if (tx->flags & NGE_TEX_TRANSFER_SOURCE) trx_bytes = tx; else put(ftex, tx->id, tx); break; }
        case NGE_DRAW: record_draw(f, *static_cast<const NimbusGeDraw*>(p), states, ftargets, fdepths, ftex, hud_hashes); break;
        case NGE_CLEAR: {
          auto* c = static_cast<const NimbusGeClear*>(p);
          Target* t = c->target_id < ftargets.size() ? ftargets[c->target_id] : cur_target; Depth* d = c->target_id < fdepths.size() ? fdepths[c->target_id] : cur_depth;
          if (t && cur_state) record_clear(*c, *cur_state, t, d);
          break;
        }
        case NGE_TRANSFER: record_transfer(f, *static_cast<const NimbusGeTransfer*>(p), (r->flags & NGE_TRANSFER_HAS_BYTES) ? trx_bytes : nullptr, (r->flags & NGE_TRANSFER_FROM_COPY) != 0); trx_bytes = nullptr; break;
        case NGE_DISPLAY: display = static_cast<const NimbusGeDisplay*>(p);
          if(ge_display_audit(f->field))std::fprintf(stderr,"[gedisplay-rec] field %llu seq %llu offset %zu displayfield %llu id %u fb %08x stride %u psm %u\n",(unsigned long long)f->field,(unsigned long long)f->frame_seq,size_t(reinterpret_cast<const uint8_t*>(r)-reinterpret_cast<const uint8_t*>(f)),(unsigned long long)display->field,display->target_id,display->fb_addr,display->stride,display->psm);break;
        case NGE_UNSUPPORTED: st.unsupported_records++; st.approx.unsupported_records++;
          { static int logged = 0; if (logged < 12) { logged++; auto* un = static_cast<const NimbusGeUnsupported*>(p); std::fprintf(stderr, "[gecore] unsupported record: opcode %03x arg %08x cmd %08x count %u (field %llu)\n", un->opcode, un->arg, un->cmd_addr, un->count, (unsigned long long)f->field); } }
          break;
        default: break;
      }
    }
    // The decoder resolves NGE_DISPLAY at seal (address + format) and appends a draw-less NGE_TARGET for a displayed buffer
    // not drawn this frame, so the target id is valid whenever a flip happened; fall back to an address lookup otherwise.
    Target* shown = nullptr;
    if (display) {
      const uint32_t id = display->target_id != NIMBUS_GE_NONE ? display->target_id : f->display_target;
      if (id < ftargets.size()) shown = ftargets[id];
    }
    if(ge_display_audit(f->field))std::fprintf(stderr,"[gedisplay-select] field %llu seq %llu display %u requested %08x id %u headerid %u shown %08x tex %p view %p\n",(unsigned long long)f->field,(unsigned long long)f->frame_seq,unsigned(display!=nullptr),display?display->fb_addr:0u,display?display->target_id:NIMBUS_GE_NONE,f->display_target,shown?shown->fb:0u,shown?static_cast<void*>(shown->tex.Get()):nullptr,shown?static_cast<void*>(shown->view.Get()):nullptr);
    if (pack_failed) return false;
#ifndef NIMBUS_FINAL_RELEASE   // 2.2 NOPROF: CPU timers whose only readers are the stats lines and dev reports: dev / test renderers only
    const auto t_record = std::chrono::steady_clock::now();
#endif
    encode(f, display, shown);
#ifndef NIMBUS_FINAL_RELEASE   // 2.2 NOPROF: CPU timers whose only readers are the stats lines and dev reports: dev / test renderers only
    st.cpu_ms_last = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (fs_to && f->field >= fs_from && f->field <= fs_to) {   // PERF diagnostic: GECORE_FRAME_STATS=from:to -> per-frame deltas of the renderer counters
      double tcpu = 0; { struct timespec ts; if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0) { const double now = ts.tv_sec * 1e3 + ts.tv_nsec / 1e6; tcpu = fs_tcpu_last ? now - fs_tcpu_last : 0; fs_tcpu_last = now; } }
      const double ms_prescan = std::chrono::duration<double, std::milli>(t_prescan - t0).count(), ms_record = std::chrono::duration<double, std::milli>(t_record - t_prescan).count(), ms_encode = st.cpu_ms_last - ms_prescan - ms_record;
      std::fprintf(stderr, "[fstat] field %llu wall %.2f ms thread-cpu-since-last %.2f ms | prescan %.2f record %.2f (fetch %.2f tex %.2f interp %.2f) encode %.2f (upload %.2f cmds %.2f submit %.2f remap %.2f, fallbacks %llu) | verts %llu draws %llu passes %llu rmw %llu reinterp %llu(+%llu hits) syncs %llu pipelines %llu texup %llu(%llu hits, memo %llu, scans %llu) gpu-draws %llu repl %llu transfers %llu\n",
                   (unsigned long long)f->field, st.cpu_ms_last, tcpu, ms_prescan, ms_record, ph_fetch, ph_tex, ph_interp, ms_encode, ph_upload, ms_encode - ph_upload - ph_submit - ph_remap, ph_submit, ph_remap, (unsigned long long)(st.upload_fallbacks - fs_prev.upload_fallbacks), (unsigned long long)(st.vertices - fs_prev.vertices),
                   (unsigned long long)(st.draws - fs_prev.draws), (unsigned long long)(st.passes - fs_prev.passes),
                   (unsigned long long)(st.rtt_snapshots - fs_prev.rtt_snapshots), (unsigned long long)(st.rtt_reinterprets - fs_prev.rtt_reinterprets),
                   (unsigned long long)(st.rtt_reinterpret_hits - fs_prev.rtt_reinterpret_hits), (unsigned long long)(st.stencil_syncs - fs_prev.stencil_syncs),
                   (unsigned long long)(st.pipelines - fs_prev.pipelines), (unsigned long long)(st.texture_uploads - fs_prev.texture_uploads),
                   (unsigned long long)(st.texture_cache_hits - fs_prev.texture_cache_hits), (unsigned long long)(st.texture_memo_hits - fs_prev.texture_memo_hits), (unsigned long long)(st.target_scans - fs_prev.target_scans), (unsigned long long)((st.draws - fs_prev.draws) - (st.draws_merged - fs_prev.draws_merged)), (unsigned long long)(st.replacements - fs_prev.replacements),
                   (unsigned long long)(st.transfers - fs_prev.transfers));
      fs_prev = st; }
#endif
    return true;
  }

  // Before recording: decide each target's internal scale (1x when this frame only reinterprets its bits; promoted to full
  // scale when it is displayed or sampled directly) and create/grow every target, so nothing is resized mid-frame.
  const bool dead_off = NIMBUS_DEVENV("PERF_NODEAD") != nullptr;
  void prescan(const NimbusGeFrameHeader* f) {
    struct Plan { const NimbusGeTarget* rec = nullptr; bool direct = false, reinterp = false, shown = false, unaligned = false, stroke_read = false, other_read = false; unsigned s = 0; uint64_t last_write = 0; };
    std::vector<Plan> plan;
    uint32_t display_id = NIMBUS_GE_NONE; uint64_t seq = 0;
    for (const NimbusGeRecord* r = nimbus_ge_first(f); r; r = nimbus_ge_next(f, r)) {
      const void* p = nimbus_ge_payload(r);
      if (r->kind == NGE_TARGET) { auto* tg = static_cast<const NimbusGeTarget*>(p); if (tg->id >= plan.size()) plan.resize(tg->id + 1); plan[tg->id].rec = tg; }
      else if (r->kind == NGE_DRAW || r->kind == NGE_CLEAR) {
        const uint32_t id = r->kind == NGE_DRAW ? static_cast<const NimbusGeDraw*>(p)->target_id : static_cast<const NimbusGeClear*>(p)->target_id;
        if (id < plan.size()) plan[id].last_write = ++seq;
      } else if (r->kind == NGE_TEXTURE) {
        auto* tx = static_cast<const NimbusGeTexture*>(p);
        if (tx->rt_id == NIMBUS_GE_NONE) {   // PERF17: a texture the decoder did not tie to a target may still read one by address (persistent targets): not a stroke-only mask then
          for (auto& q : plan) if (q.rec && q.rec->fb_stride) { const uint64_t e = uint64_t(q.rec->fb_addr) + uint64_t(q.rec->fb_stride) * target_bpp(q.rec->fb_psm) * std::max<unsigned>(q.rec->height, kPspH); if (tx->addr[0] >= q.rec->fb_addr && tx->addr[0] < e) q.other_read = true; }
          continue; }
        // the most recently drawn target of this frame that contains the address (aliasing targets: see prepare_texture)
        uint32_t best = NIMBUS_GE_NONE;
        for (uint32_t i = 0; i < plan.size(); i++) {
          const NimbusGeTarget* tg = plan[i].rec; if (!tg || !plan[i].last_write || !tg->fb_stride) continue;
          const uint64_t end = uint64_t(tg->fb_addr) + uint64_t(tg->fb_stride) * target_bpp(tg->fb_psm) * std::max<unsigned>(tg->height, kPspH);
          if (tx->addr[0] >= tg->fb_addr && tx->addr[0] < end && (best == NIMBUS_GE_NONE || plan[i].last_write > plan[best].last_write)) best = i;
        }
        if (best == NIMBUS_GE_NONE) best = tx->rt_id < plan.size() && plan[tx->rt_id].rec ? tx->rt_id : NIMBUS_GE_NONE;
        if (best == NIMBUS_GE_NONE) continue;
        const NimbusGeTarget* tg = plan[best].rec;
        { static int nlog = 0; if ((tg->fb_psm & 3) == 2 && nlog < 6) { nlog++;
            unsigned ndraw = 0, nclear = 0; uint32_t first_tgt = 0, first_state = 0; for (const NimbusGeRecord* q = nimbus_ge_first(f); q; q = nimbus_ge_next(f, q)) if (q->kind == NGE_DRAW) { auto* dd = static_cast<const NimbusGeDraw*>(nimbus_ge_payload(q)); if (dd->texture_id == tx->id) { if (!ndraw) { first_tgt = dd->target_id; first_state = dd->state_id; } ndraw++; if (dd->clear & 0x80) nclear++; } }
            std::fprintf(stderr, "[shadowtex] field %llu texture id %u psm %u %ux%u bufw %u addr %08x rt_id %u -> 4444 target; draws using it %u (clear %u) first tgt %u state %u\n", (unsigned long long)f->field, unsigned(tx->id), unsigned(tx->psm), unsigned(tx->w[0]), unsigned(tx->h[0]), unsigned(tx->bufw[0]), unsigned(tx->addr[0]), unsigned(tx->rt_id), ndraw, nclear, first_tgt, first_state); } }
        if (samples_target_directly(*tx, tg->fb_psm & 3, tg->fb_stride)) plan[best].direct = true;
        else { plan[best].reinterp = true; if (!texel_aligned(tx->psm, tx->swizzle, tx->bufw[0], tg->fb_psm, tg->fb_stride)) plan[best].unaligned = true;
          // PERF17: the STROKE rebuild (65 reinterpret of a full-width 565 mask as CLUT16 at its own origin) ignores the mask's pixels
          if (stroke_on && !dead_off && (tg->fb_psm & 3) == 0 && tx->psm == 6 && tx->w[0] >= kPspW && tx->addr[0] == tg->fb_addr && texel_aligned(tx->psm, tx->swizzle, tx->bufw[0], tg->fb_psm, tg->fb_stride)) plan[best].stroke_read = true;
          else plan[best].other_read = true; }
      } else if (r->kind == NGE_DISPLAY) { auto* d = static_cast<const NimbusGeDisplay*>(p); display_id = d->target_id; }
    }
    if (display_id == NIMBUS_GE_NONE) display_id = f->display_target;
    if (display_id < plan.size()) plan[display_id].shown = true;
    const unsigned full = std::clamp(opt.scale, 1u, 8u);
    for (auto& p : plan) {
      if (!p.rec) continue;
      const NimbusGeTarget* tg = p.rec;
      { static int n4444 = 0; if ((tg->fb_psm & 3) == 2 && n4444 < 24) { n4444++; std::fprintf(stderr, "[shadowtgt] field %llu 4444 target %ux%u stride %u fb %08x writes %d direct %d reinterp %d shown %d\n", (unsigned long long)f->field, tg->width, tg->height, tg->fb_stride, tg->fb_addr, int(p.last_write != 0), int(p.direct), int(p.reinterp), int(p.shown)); } }
      Target* t = find_target(tg->fb_addr, tg->fb_stride, tg->fb_psm);
      unsigned s;
      if (p.direct || p.shown || (t && t->full_used)) s = full;   // seen at full resolution: never demoted
      // OUTLINE: a full-width target whose bits are only read pixel-aligned (TTT: the 565 ink-edge mask) renders at the outline scale; its readers are rebuilt per internal pixel
      else if (p.reinterp && !p.unaligned && (tg->width >= kPspW || ((tg->fb_psm & 3) == 2 && opt.shadow_enhanced)) && outline_scale() > 1) s = outline_scale();   // Include the 64 × 64 RGBA4444 fighter-shadow silhouette.
      else if (p.reinterp) s = 1;                                  // only its bits are consumed (1x data): render it at 1x
      else s = t ? t->s : full;
      t = ensure_target(tg->fb_addr, tg->fb_stride, tg->fb_psm, tg->width, tg->height, s); p.s = s;
      if (p.direct || p.shown) t->full_used = true;
      if (p.reinterp) t->exact = true;
    }
    // PERF17: stroke-only ink masks (TTT): when a scene target exists the STROKE pass rebuilds the composite from the scene's object IDs and never reads the
    // mask's pixels, so the draws into the mask (two full-width 8x passes with a snapshot copy) and the ID reinterpret feeding them are dead work.
    if (stroke_on && !dead_off && full > 1 && outline_scale() > 1)
      for (auto& p : plan) {
        if (!p.rec || !p.stroke_read || p.other_read || p.direct || p.shown || p.unaligned || p.s <= 1 || (p.rec->fb_psm & 3) != 0 || p.rec->width < kPspW) continue;
        bool scene = false;
        for (auto& q : plan) if (&q != &p && q.rec && (q.rec->fb_psm & 3) == 3 && q.rec->width >= kPspW && q.rec->height >= kPspH && q.s > 1) {
          Target* qt = find_target(q.rec->fb_addr, q.rec->fb_stride, q.rec->fb_psm); if (q.last_write || (qt && qt->gpu_authored)) scene = true; }
        Target* t = find_target(p.rec->fb_addr, p.rec->fb_stride, p.rec->fb_psm);
        if (scene && t && !t->full_used) t->dead_frame = frame_no;
      }
  }

  void record_draw(const NimbusGeFrameHeader* f, const NimbusGeDraw& d, const std::vector<const NimbusGeState*>& states,
                   const std::vector<Target*>& ftargets, const std::vector<Depth*>& fdepths,
                   const std::vector<const NimbusGeTexture*>& ftex, std::vector<uint64_t>& hud_hashes) {
    if (d.state_id >= states.size() || !states[d.state_id] || d.target_id >= ftargets.size() || !ftargets[d.target_id]) { st.draws_skipped++; return; }
    if (d.kind != NGE_DRAW_PRIM) st.patches_tessellated++;
    const NimbusGeState& s = *states[d.state_id]; Target* t = ftargets[d.target_id]; Depth* dz = fdepths[d.target_id];
    Topology topo = Topology::Triangles; FetchStats fs;
    const auto* text_action=text_plan_.action(pre_ix);
    const GePreDraw* pd = (pre_ && pre_ix < pre_->draws.size()) ? &pre_->draws[pre_ix] : nullptr; pre_ix++;
    if(text_action&&!text_action->first){st.text_glyphs_hidden++;return;}
    if (t->dead_frame == frame_no) { note_write(t); t->wy1 = std::max(t->wy1, t->h); st.draws_dead++; return; }   // PERF17: stroke-only ink mask (see prescan)
    const size_t v0 = (pd && pre_swapped) ? pd->v0 : verts.size(), i0 = indices.size();
    size_t v1 = 0;   // end of this draw's vertices (verts.size() unless the array is the swapped pre-decoded one)
    const auto tf0 = fs_to ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (pd) {   // pre-decoded on the decode thread: zero copy when swapped (indices are already absolute), else append + rebase
      if (!pd->ok) { st.draws_skipped++; return; }
      if (pre_swapped) { indices.insert(indices.end(), pre_->indices.begin() + pd->i0, pre_->indices.begin() + pd->i0 + pd->ni); v1 = v0 + pd->nv; }
      else { verts.insert(verts.end(), pre_->verts.begin() + pd->v0, pre_->verts.begin() + pd->v0 + pd->nv);
        const uint32_t rebase = uint32_t(v0) - pd->v0; indices.reserve(indices.size() + pd->ni);
        for (uint32_t i = 0; i < pd->ni; i++) indices.push_back(pre_->indices[pd->i0 + i] + rebase); v1 = verts.size(); }
      topo = Topology(pd->topo); fs.vertices_in = pd->vertices_in; fs.vertices_out = pd->nv; fs.indices_out = pd->ni; st.predecoded_draws++;
    } else if (!fetch_draw(f, d, s, 0, &verts, &indices, &topo, &fs)) { unrecord(v0, i0); st.draws_skipped++; return; }
    else v1 = verts.size();
    if (indices.size() == i0) { st.draws_skipped++; return; }
    st.vertices += fs.vertices_out; st.indices += fs.indices_out;
    const auto tf1 = fs_to ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (fs_to) ph_fetch += std::chrono::duration<double, std::milli>(tf1 - tf0).count();
    TexBind tb;
    const bool clear = (d.clear & 0x80) != 0;
    if (area_dump_field && f->field >= area_dump_field && f->field < area_dump_field + 4) {   // PERF diagnostic: GECORE_AREA_DUMP=<field>: per-draw screen area (target px x scale^2)
      float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
      for (size_t i = v0; i < v1; i++) { x0 = std::min(x0, verts[i].pos[0]); x1 = std::max(x1, verts[i].pos[0]); y0 = std::min(y0, verts[i].pos[1]); y1 = std::max(y1, verts[i].pos[1]); }
      const double area = double(std::max(0.f, std::min(x1, float(t->w)) - std::max(x0, 0.f))) * double(std::max(0.f, std::min(y1, float(t->h)) - std::max(y0, 0.f))) * double(t->s) * double(t->s);
      unsigned cmin = 255, cmax = 0, amin = 255, amax = 0;
      for (size_t i = v0; i < v1; i++) { const uint32_t c = verts[i].color; const unsigned l = ((c & 255) + ((c >> 8) & 255) + ((c >> 16) & 255)) / 3, a = c >> 24; cmin = std::min(cmin, l); cmax = std::max(cmax, l); amin = std::min(amin, a); amax = std::max(amax, a); }
      std::fprintf(stderr, "[area] field %llu draw#%llu tgt %u(%ux%u s%u) tex %u prim %u verts %zu bbox %.0f,%.0f-%.0f,%.0f area %.0f blend %08x atest %08x stest %06x sop %06x abe %u ate %u ste %u zte %u col %08x lum %u-%u alpha %u-%u tfunc %06x lte %u zmsk %u\n",
                   (unsigned long long)f->field, (unsigned long long)st.draws, d.target_id, t->w, t->h, t->s, d.texture_id, d.prim, v1 - v0, x0, y0, x1, y1, area, ge_arg(s, 0xDF), ge_arg(s, 0xDB),
                   ge_arg(s, OP_STST), ge_arg(s, OP_SOP), ge_arg(s, OP_ABE) & 1, ge_arg(s, OP_ATE) & 1, ge_arg(s, OP_STE) & 1, ge_arg(s, OP_ZTE) & 1, v1 > v0 ? verts[v0].color : 0u, cmin, cmax, amin, amax, ge_arg(s, OP_TFUNC), ge_arg(s, OP_LTE) & 1, ge_arg(s, OP_ZMSK) & 1);
    }
    if (d.texture_id != NIMBUS_GE_NONE && !clear && d.texture_id < ftex.size() && ftex[d.texture_id]) {
      bool stretched = false;   // a kept copy laid over more than it came from, in 2D (kept_small)
      if ((ftex[d.texture_id]->flags & NGE_TEX_COPY_HINT) && (d.vtype & (1u << 23)) && v1 > v0) {
        float lo[4] = {1e9f, 1e9f, 1e9f, 1e9f}, hi[4] = {-1e9f, -1e9f, -1e9f, -1e9f};
        for (size_t i = v0; i < v1; i++) { const float q[4] = {verts[i].pos[0], verts[i].pos[1], verts[i].uv[0], verts[i].uv[1]}; for (int k = 0; k < 4; k++) { lo[k] = std::min(lo[k], q[k]); hi[k] = std::max(hi[k], q[k]); } }
        stretched = (hi[2] - lo[2]) * 1.5f <= hi[0] - lo[0] && (hi[3] - lo[3]) * 1.5f <= hi[1] - lo[1];
      }
      const bool ai_opaque_draw = ((ge_arg(s, OP_TFUNC) & 0x100u) == 0u) || (((ge_arg(s, OP_ABE) & 1u) == 0u) && ((ge_arg(s, OP_ATE) & 1u) == 0u));
      tb = prepare_texture(f, *ftex[d.texture_id], ftargets, d.texture_id, false, stretched, ge_arg(s, OP_TWRAP), ai_opaque_draw); st.textures++; }
    if (area_dump_field && f->field >= area_dump_field && f->field < area_dump_field + 4 && d.texture_id != NIMBUS_GE_NONE && d.texture_id < ftex.size() && ftex[d.texture_id]) { const NimbusGeTexture& tx = *ftex[d.texture_id];
      std::fprintf(stderr, "[areatex] draw#%llu tex %u psm %u swz %u %ux%u bufw %u addr %08x rt_id %u clut_psm %u path %s%s%s%s\n", (unsigned long long)st.draws, d.texture_id, unsigned(tx.psm), unsigned(tx.swizzle), unsigned(tx.w[0]), unsigned(tx.h[0]), unsigned(tx.bufw[0]), unsigned(tx.addr[0]), unsigned(tx.rt_id), unsigned(tx.clut_psm), tb.rtt ? "rtt " : "", tb.reinterpreted ? "reinterp " : "", tb.shadow ? "shadow " : "", (tb.entry && tb.entry->replaced) ? "hd" : ""); }
    if(text_action) {
      const auto& rule=*text_action->rule;auto& image=text_images_.at(rule.asset_key);
      if(rule.kind!=GeTextRuleKind::GlyphRun) {
        for(size_t i=v0;i<v1;i++)GeTextRunPlan::apply_quad(rule,verts[i],image.w,image.h);
      } else {
        const auto& old=rule.glyphs.front().box;
        const float x=old[0]+text_action->dx,y=old[1]+text_action->dy;
        for(size_t i=v0;i<v1;i++) {
          auto& vertex=verts[i];const float fx=(vertex.pos[0]-x)/(old[2]-old[0]),fy=(vertex.pos[1]-y)/(old[3]-old[1]);
          vertex.pos[0]=rule.box[0]+text_action->dx+fx*rule.box[2];vertex.pos[1]=rule.box[1]+text_action->dy+fy*rule.box[3];
          vertex.uv[0]=fx*float(image.w);vertex.uv[1]=fy*float(image.h);
        }
      }
      for(size_t i=v0;i<v1;i++)std::memset(verts[i].w,0,sizeof verts[i].w);   // a picture of its own: nothing beside it (ge_edges.cpp)
      tb={};tb.entry=&image;tb.w=image.w;tb.h=image.h;
      if(++st.text_runs_replaced==1)std::fprintf(stderr,"[translation] exact %s %s matched (%zu glyphs)\n",rule.kind==GeTextRuleKind::GlyphRun?"text run":"word quad",rule.id.c_str(),rule.glyphs.size());
    }
    const auto tf2 = fs_to ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (fs_to) ph_tex += std::chrono::duration<double, std::milli>(tf2 - tf1).count();
    if (abl && ((abl & 1) && (tb.rtt || tb.reinterpreted))) { st.draws_skipped++; unrecord(v0, i0); return; }   // ablation (wrong picture by design)
    GeUniforms u; PipelineKey k; DrawFixed fx;
    TargetDesc td; td.has_depth = dz != nullptr; td.w = t->w; td.h = t->h; td.psm = t->psm; td.exact = t->exact; td.scale = t->s; td.caps = caps;
    interpret_memo(s, d, topo, td, tb.w, tb.h, &k, &u, &fx);
    u.extra[3] = (u.extra[3] & 0xffu) | (proj_mode << 24);   // extra[3]: bits 0-7 = alpha mode (fs_rmw reads it), bits 8-23 = SHADOW curve lo|hi, bits 24-25 = projection A/B
    if (fs_to) ph_interp += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tf2).count();
    if (dbg_tex == 2) u.env[3] = float(tb.entry ? tb.entry->dbg_id : 0u);
    u.misc[3] = (dbg_tex && tb.entry && tb.entry->replaced) ? (dbg_tex == 1 ? 1.f : 2.f + float(tb.entry->w) / float(tb.w ? tb.w : 1)) : 0.f;
    if (draw_ids_dbg) { u.misc[3] = 2.f; u.env[3] = float(st.draws & 0xffff); }   // diagnostic GECORE_DRAW_IDS=1: every pixel carries its draw number (g + 256*b) for probing
    if (fx.skip) { st.draws_skipped++; unrecord(v0, i0); return; }
    const uint32_t tflt = ge_arg(s, OP_TFLT), twrap = ge_arg(s, OP_TWRAP);
    uint32_t skey = (tflt & 7) | (((tflt >> 8) & 1) << 8) | ((twrap & 1) << 16) | (((twrap >> 8) & 1) << 17) | (1u << 18);
    // HD-LIVE-2: a replacement with a mip chain is sampled trilinearly when the draw minifies linearly (guest min filter linear) and is NOT alpha-tested (REQUIREMENTS s2.2: no mips under alpha test)
    if (tb.entry && tb.entry->replaced && tb.entry->levels > 1 && hd_mips && (skey & 1) && !tb.rtt) {
      if (u.flags[0] & F_ALPHA_TEST) st.hd_mip_draws_skipped_atest++; else { skey |= 1u << 19; st.hd_mip_draws++; }
    }
    GeLook::adjust(opt.look, u, skey);   // LOOK: bias VALUE floor + anisotropy in the sampler key (no pipeline key change)
    Cmd c; c.tgt = t; c.depth = dz; c.thr = (u.flags[0] & F_THROUGH) != 0;   // LOOK: thr
    c.audit_texture=tb.entry?tb.entry->audit_texels:0;
    c.fbfeed = c.thr && tb.rtt && tb.rt && tb.rt != t && tb.rt->psm == t->psm && tb.rt->stride == t->stride && t->w >= kPspW && t->h >= kPspH;   // LOOK3
    if (opt.touch_hud.on && c.thr && !clear && !tb.rtt && d.texture_id < ftex.size() && ftex[d.texture_id]) {
      const NimbusGeTexture& tx = *ftex[d.texture_id];
      c.tsig = ge_hud_sig(tx.addr[0], tx.psm, tx.w[0], tx.h[0], tx.bufw[0]);
      c.hud_texels = tx.content_hash;
      if (!c.hud_texels && tx.level_blob_bytes[0]) {
        if (hud_hashes.size() <= d.texture_id) hud_hashes.resize(d.texture_id + 1);
        uint64_t& hash = hud_hashes[d.texture_id];
        if (!hash) {
          // Hash a texture only when its format and dimensions match known HUD art.
          for (unsigned i = 0; i < opt.touch_hud.nrules; i++) {
            const GeHudRule& rule = opt.touch_hud.rules[i];
            if (!rule.texels || rule.psm != tx.psm || rule.w != tx.w[0] ||
                rule.h != tx.h[0] || rule.bufw != tx.bufw[0]) continue;
            const uint8_t* texels = reinterpret_cast<const uint8_t*>(f) + tx.level_blob_off[0];
            hash = nge_tex_hash_texels(tx.psm, tx.w[0], tx.h[0], tx.bufw[0],
                                       tx.swizzle, texels, tx.level_blob_bytes[0]);
            break;
          }
        }
        c.hud_texels = hash;
      }
    }
    if (dbg_tex == 2 && tb.entry && tb.entry->replaced) { static std::unordered_map<uint64_t, int> seen; const uint64_t sk = (uint64_t(tb.entry->dbg_id) << 32) | skey; if (!seen[sk]++) std::fprintf(stderr, "DBGSAMP id %u min %u(lin %u mipf %u) mag %u clampU %u clampV %u mipflag 1 tex_levels 1\n", tb.entry->dbg_id, skey & 7, skey & 1, (skey >> 1) & 1, (skey >> 8) & 1, (skey >> 16) & 1, (skey >> 17) & 1); }
    if (tb.rtt) {
      u.flags[0] |= F_RTT; std::memcpy(u.rtrect, tb.rect, sizeof tb.rect);
      if (tb.rt->psm == 2 && tb.rt->w <= 64) tb.shadow = true;
      const uint32_t rkey = skey | (1u << 16) | (1u << 17);   // render targets are sampled clamped
      if (tb.rt == t) {   // feedback: snapshot the region first (a pass cannot sample its own attachment)
        const unsigned ss = t->s;
        const unsigned ox = unsigned(tb.rect[0] * float(t->w) + 0.5f), oy = unsigned(tb.rect[1] * float(t->h) + 0.5f);
        const unsigned cw = std::min(unsigned(tb.w), t->w - std::min(ox, t->w)), ch = std::min(unsigned(tb.h), t->h - std::min(oy, t->h));
        if (!cw || !ch) { st.draws_skipped++; unrecord(v0, i0); return; }
        SnapTex* sp = nullptr;
        for (auto& q : snap_pool) if (q->w == cw * ss && q->h == ch * ss && q->frame != frame_no) { sp = q.get(); break; }
        if (!sp) {
          const wgpu::TextureDescriptor tdsc{.label = "PSP GE render-to-texture snapshot", .usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst,
            .dimension = wgpu::TextureDimension::e2D, .size = {cw * ss, ch * ss, 1}, .format = kColor};
          snap_pool.push_back(std::make_unique<SnapTex>()); sp = snap_pool.back().get(); sp->w = cw * ss; sp->h = ch * ss; sp->tex = create_tex(&tdsc); sp->view = sp->tex.CreateView();
        }
        sp->frame = frame_no; auto tex = sp->tex; auto view = sp->view;
        c.snap_src = t; c.snap_dst = tex; c.sx = ox * ss; c.sy = oy * ss; c.cw = cw * ss; c.ch = ch * ss;
        u.rtrect[0] = 0; u.rtrect[1] = 0; u.rtrect[2] = float(tb.w) / float(cw); u.rtrect[3] = float(tb.h) / float(ch);
        c.texgroup = texgroup(white, rkey, &view); st.rtt_snapshots++;
      } else c.texgroup = texgroup(white, rkey, &tb.rt->view);
     } else if(tb.entry && (tb.entry->pack_uv[0]!=1.f||tb.entry->pack_uv[1]!=1.f)) {
      // Padding is sampled in logical coordinates. Preserve the guest's wrap
      // before mapping into the offline edge-extended physical texture.
      u.flags[0]|=F_RTT;u.extra[3]|=(1u<<27)|((skey&1)?1u<<28:0u)|((skey&(1u<<8))?1u<<29:0u)|((skey&(1u<<19))?1u<<30:0u);u.rtrect[0]=tb.entry->pack_uv[0];u.rtrect[1]=tb.entry->pack_uv[1];
      for(unsigned axis=0;axis<2;axis++){
        const bool clamp=text_action || (tb.uvs&&tb.entry->uvclamp[axis]) || (axis?((twrap>>8)&1):(twrap&1));
        const float scale=tb.uvs?tb.entry->uvs[axis]:1.f;u.rtrect[axis+2]=clamp?scale:-scale;
      }
      c.texgroup=texgroup(*tb.entry,skey|(1u<<16)|(1u<<17));
    } else if (tb.entry && tb.uvs) {   // HD replacement whose key differs from its register: UV * register/key per axis; clamp only where the key is smaller (2.0 GS B3: rtrect.zw < 0 = keep the game's mode)
      u.flags[0] |= F_RTT; std::memcpy(u.rtrect, tb.uvr, sizeof tb.uvr);
      c.texgroup = texgroup(*tb.entry, skey | (tb.uvr[2] >= 0.f ? (1u << 16) : 0u) | (tb.uvr[3] >= 0.f ? (1u << 17) : 0u));
    } else if (tb.entry) c.texgroup = texgroup(*tb.entry, skey);
    else c.texgroup = texgroup(white, 0);
    // SHADOW: TTT draws each fighter's shadow into a 64-wide 4444 target and reads it back as CLUT8 indices onto the
    // ground; darken that sample a little (NIMBUS_PSP_SHADOW=percent, default 130, 100 = off). One uniform word, no extra passes.
    if (area_dump_field && f->field >= area_dump_field && f->field < area_dump_field + 4 && tb.shadow) {   // diagnostic: projected-shadow quads
      const float* m = u.texm;
      std::fprintf(stderr, "[shadowdraw] draw#%llu flags %08x tmap %06x texm t(%g %g) verts %zu\n", (unsigned long long)st.draws, u.flags[0], ge_arg(s, OP_TMAP), m[12], m[13], v1 - v0);
      for (size_t i = v0; i < v1; i++) { const float* P = verts[i].pos;
        const float wx = u.world[0] * P[0] + u.world[4] * P[1] + u.world[8] * P[2] + u.world[12], wy = u.world[1] * P[0] + u.world[5] * P[1] + u.world[9] * P[2] + u.world[13], wz = u.world[2] * P[0] + u.world[6] * P[1] + u.world[10] * P[2] + u.world[14];
        const float vx = u.view[0] * wx + u.view[4] * wy + u.view[8] * wz + u.view[12], vy = u.view[1] * wx + u.view[5] * wy + u.view[9] * wz + u.view[13], vz = u.view[2] * wx + u.view[6] * wy + u.view[10] * wz + u.view[14];
        auto tc = [&](float x, float y, float z, float* o) { o[0] = m[0] * x + m[4] * y + m[8] * z + m[12]; o[1] = m[1] * x + m[5] * y + m[9] * z + m[13]; };
        float a[2], b[2], c[2]; tc(P[0], P[1], P[2], a); tc(wx, wy, wz, b); tc(vx, vy, vz, c);
        std::fprintf(stderr, "[shadowvtx]   pos %g %g %g uv %g %g | model tc %g %g | world %g %g %g tc %g %g | view %g %g %g tc %g %g\n", P[0], P[1], P[2], verts[i].uv[0], verts[i].uv[1], a[0], a[1], wx, wy, wz, b[0], b[1], vx, vy, vz, c[0], c[1]); }
    }
    // KI style: the game's ki blasts, beams and auras are additive textured draws (blend add, dst ONE). Flag them (bit 26 of extra[3])
    if (opt.ki_style && k.blend && k.blend_op == 0 && k.dst == BF_ONE && (u.flags[0] & F_TEXTURED) && !clear && tb.entry && !tb.rtt && !tb.reinterpreted) u.extra[3] |= 1u << 26;
    if (shadow_boost && opt.shadow_enhanced && tb.shadow) {
      u.extra[3] |= shadow_boost << 8; st.shadow_draws++;
      if (st.shadow_draws == 1 || (area_dump_field && f->field >= area_dump_field && f->field < area_dump_field + 4)) std::fprintf(stderr, "[gecore] shadow boost %u/256 engaged (%s) draw#%llu\n", shadow_boost, tb.rtt ? "direct" : "reinterpret", (unsigned long long)st.draws);
    }
    const unsigned ss = t->s;
    for (int i = 0; i < 4; i++) c.sc[i] = fx.scissor[i] * int(ss);
    c.stencil_ref = fx.stencil_ref; std::memcpy(c.blend, fx.blend_constant, sizeof c.blend); c.use_blend = k.blend && (k.dst == BF_CONSTANT || k.src == BF_CONSTANT);
    // stencil test after alpha (= PSP stencil) changed behind the stencil buffer's back: rebuild it first
    if (fx.reads_stencil && dz && (t->alpha_dirty || dz->stencil_owner != t)) {
      Cmd sy; sy.kind = Cmd::Sync; sy.tgt = t; sy.depth = dz; cmds.push_back(std::move(sy)); st.stencil_syncs++;
      t->alpha_dirty = false; dz->stencil_owner = t;
    }
    if (k.stencil && dz) dz->stencil_owner = t;
    // doubled destination factor: the stored alpha is 0.5 * min(2a,1), exact while a <= 128 for every fragment of the draw
    bool above128 = false;
    if (fx.alpha_half) {
      unsigned va = 0; for (size_t i = v0; i < v1; i++) va = std::max<unsigned>(va, verts[i].color >> 24);
      const unsigned ta = tb.rtt ? 255u : tb.entry ? tb.entry->amax : 255u;
      above128 = alpha_bound(s, d, va, ta) > 128;
    }
    // AOT precompile: how the draw is drawn (one pass / colour + alpha pass / one dual-source pass) is decided in ONE place, plan_draw()
    // (ge_regs.cpp), which interpret_draw() has already checked against the device's boot set.
    const bool bind_ok = !fx.rmw && !text_action && !c.snap_src && !dbg_tex && !draw_ids_dbg;
    const PipelineKey kpre_save = k;
    BindMemo& bm = bind_memo;
    const bool bind_hit = bind_ok && bm.valid && bm.frame == frame_no && bm.s == &s && bm.vtype == d.vtype && bm.clear == d.clear && bm.prim == d.prim && bm.kind == d.kind && bm.texture_id == d.texture_id && bm.target_id == d.target_id && bm.topo == uint8_t(topo) && bm.t == t && bm.dz == dz && bm.entry == tb.entry && bm.rtt == tb.rtt && bm.uvs == tb.uvs && bm.rt == tb.rt && bm.tw == tb.w && bm.th == tb.h && std::memcmp(bm.uvr, tb.uvr, sizeof bm.uvr) == 0 && bm.kpre == k && bm.flags0 == u.flags[0] && bm.flags2 == u.flags[2] && bm.above128 == above128;
    DrawPlan plan;
    if (bind_hit) { plan.colour = bm.kcolour; plan.alpha = bm.kalpha; plan.alpha_pass = bm.apass; plan.alpha_set = bm.alpha_set; plan.half_blend = bm.half_blend; plan.half_fallback = bm.half_fallback; plan.dual = bm.dual; }
    else plan_draw(k, fx, u.flags[0], above128, caps, &plan);
    if (plan.half_fallback) st.alpha_half_fallbacks++; else if (plan.half_blend) { c.use_blend = true; c.blend[3] = 0.5f; }
    if (plan.dual) st.alpha_dual++;
    const bool apass = plan.alpha_pass; k = plan.colour;
    // RR2-LINES: rows this draw can reach = its screen bounds within the scissor; bounded only while the scissor reaches below the rows
    // already known as written (a full-height target stops paying after its first draw to the bottom). Unboundable (w <= 0) = the scissor.
    if (unsigned(std::max<int32_t>(fx.scissor[3], 0)) > t->wy1) {
      unsigned wy = unsigned(std::max<int32_t>(fx.scissor[3], 0));
      const size_t ni = indices.size() - i0;
      if (prim_bounds(s, d, verts.data(), indices.data() + i0, ni, unsigned(ni), 0, &boxes) && boxes.size() == 4) wy = std::min<unsigned>(wy, unsigned(std::max<int32_t>(boxes[3], 0)));
      t->wy1 = std::max(t->wy1, wy);
    }
    const fastrows::TextureRoute pass_route = tb.rtt ? fastrows::TextureRoute::RenderTarget : tb.entry ? (tb.entry->replaced ? fastrows::TextureRoute::Pack : fastrows::TextureRoute::Guest) : fastrows::TextureRoute::None;
    if (fx.rmw) record_rmw(c, s, d, t, k, u, fx, topo, i0);
    else {
      if (bind_hit) { c.pipeline = bm.pipe; c.key = bm.kcolour; c.ub = bm.ub; last_ub = bm.ub; }
      else { c.pipeline = draw_pipeline(u, pass_route, skey, k); c.key = k; c.ub = push_uniforms(u); }
      c.first = uint32_t(i0); c.count = uint32_t(indices.size() - i0);
      note_write(t);
      // PERF (RP5 inclusive profile 2026-11-06: Dawn's per-draw recording is ~1/4 of the render thread): a draw that continues the previous
      // one with the same target, pipeline, bind groups, uniform block, scissor, stencil ref and blend constant extends it (the indices are
      // appended contiguously, so the merged draw is one index range). The GPU result is identical: same state, same primitives, same order.
      bool merged = false;
      if (!cmds.empty() && merge_draws && !apass) {   // an alpha-pass draw follows its colour draw: never merge those
        Cmd& l = cmds.back();
        if (l.kind == Cmd::Draw && l.tgt == c.tgt && l.depth == c.depth && l.pipeline.Get() == c.pipeline.Get() && l.key == c.key && l.texgroup.Get() == c.texgroup.Get() && l.dstgroup.Get() == c.dstgroup.Get()
            && l.ub == c.ub && l.first + l.count == c.first && !l.snap_src && !c.snap_src && l.use_blend == c.use_blend && l.stencil_ref == c.stencil_ref
            && std::memcmp(l.sc, c.sc, sizeof l.sc) == 0 && std::memcmp(l.blend, c.blend, sizeof l.blend) == 0) { l.count += c.count; st.draws++; st.draws_merged++; merged = true; }
      }
      if (!merged) { cmds.push_back(c); st.draws++; note_pass(u, pass_route, skey, k); }
    }
    wgpu::RenderPipeline fill_pipe_alpha; uint32_t fill_ub_alpha = 0;
    if (apass) {   // second pass: the alpha channel only (stencil-op value, or the fragment alpha)
      const PipelineKey ak = plan.alpha;
      GeUniforms ua = u; ua.flags[0] = (u.flags[0] & ~F_OUT_ALPHA_2A) | (plan.alpha_set ? F_ALPHA_SET : 0u);
      if (fx.reads_stencil) st.approx.stencil_fail_ops++;   // the alpha pass cannot re-test stencil (the colour pass changed it)
      Cmd a = c; a.kind = Cmd::Draw; a.snap_src = nullptr; a.dstgroup = nullptr;
      if (bind_hit) { a.pipeline = bm.pipe_alpha; a.key = bm.kalpha; a.ub = bm.ub_alpha; last_ub = bm.ub_alpha; }
      else { a.pipeline = draw_pipeline(ua, pass_route, skey, ak); a.key = ak; a.ub = push_uniforms(ua); }
      fill_pipe_alpha = a.pipeline; fill_ub_alpha = a.ub;
      a.use_blend = false;
      a.first = uint32_t(i0); a.count = uint32_t(indices.size() - i0);
      cmds.push_back(std::move(a)); st.alpha_passes++; note_pass(ua, pass_route, skey, ak);
    }
    if (fx.writes_alpha_src) {
      // clear-mode stencil write: when every vertex carries the same alpha, that value IS the stencil value -> exact stencil ref,
      // no later sync needed (TTT's frame-start clear); otherwise the alpha channel is newer than the stencil buffer
      bool uniform = v1 > v0; const uint32_t a0 = uniform ? verts[v0].color >> 24 : 0;
      for (size_t i = v0; uniform && i < v1; i++) uniform = (verts[i].color >> 24) == a0;
      if (uniform && dz && clear) { for (size_t ci = cmds.size(); ci-- > 0;) if (cmds[ci].kind == Cmd::Draw && cmds[ci].tgt == t) { cmds[ci].stencil_ref = a0; break; } dz->stencil_owner = t; }
      else t->alpha_dirty = true;
    }
    if (!bind_hit && bind_ok) {
      bm.valid = true; bm.frame = frame_no; bm.s = &s; bm.vtype = d.vtype; bm.clear = d.clear; bm.prim = d.prim; bm.kind = d.kind; bm.texture_id = d.texture_id; bm.target_id = d.target_id; bm.topo = uint8_t(topo);
      bm.t = t; bm.dz = dz; bm.entry = tb.entry; bm.rtt = tb.rtt; bm.uvs = tb.uvs; bm.rt = tb.rt; bm.tw = tb.w; bm.th = tb.h; std::memcpy(bm.uvr, tb.uvr, sizeof bm.uvr);
      bm.kpre = kpre_save; bm.flags0 = u.flags[0]; bm.flags2 = u.flags[2]; bm.above128 = above128;
      bm.kcolour = plan.colour; bm.kalpha = plan.alpha; bm.pipe = c.pipeline; bm.ub = c.ub; bm.pipe_alpha = fill_pipe_alpha; bm.ub_alpha = fill_ub_alpha;
      bm.apass = plan.alpha_pass; bm.alpha_set = plan.alpha_set; bm.half_blend = plan.half_blend; bm.half_fallback = plan.half_fallback; bm.dual = plan.dual;
    }
  }

  // RENDER-PERF: interpret_draw is a pure function of (state record, vtype, clear, prim, textured, topology, target desc, texture
  // size) plus counter increments. Consecutive draws usually share one state record (a state is emitted only when it changed), so
  // the last result is kept and reused, and its counter increments are replayed, which keeps every output and counter identical.
  struct InterpMemo { const NimbusGeState* s = nullptr; uint32_t vtype = 0; uint8_t clear = 0, prim = 0, kind = 0, textured = 0, topo = 0;
    bool has_depth = false, exact = false; unsigned w = 0, h = 0, psm = 0, scale = 0, tw = 0, th = 0; uint64_t frame = 0;
    PipelineKey k; GeUniforms u; DrawFixed fx; ApproxCounters inc; } memo;
  // Whole-binding last-draw memo (candidate bindmemo01): every input that determines plan_draw,
  // pipeline(), push_uniforms() and the alpha-pass binding for a non-RMW, non-feedback,
  // non-text draw. A hit reuses those results; all other per-draw work (fetch, texture
  // prepare, interpret, uniform adjustments, Cmd build, merge, counters) runs unchanged.
  struct BindMemo { bool valid = false; uint64_t frame = 0;
    const NimbusGeState* s = nullptr; uint32_t vtype = 0; uint8_t clear = 0, prim = 0, kind = 0; uint32_t texture_id = 0, target_id = 0; uint8_t topo = 0;
    Target* t = nullptr; Depth* dz = nullptr; const TexEntry* entry = nullptr; bool rtt = false, uvs = false; Target* rt = nullptr; unsigned tw = 0, th = 0; float uvr[4] = {0, 0, 0, 0};
    PipelineKey kpre; uint32_t flags0 = 0, flags2 = 0; bool above128 = false;
    PipelineKey kcolour, kalpha; wgpu::RenderPipeline pipe, pipe_alpha; uint32_t ub = 0, ub_alpha = 0;
    bool apass = false, alpha_set = false, half_blend = false, half_fallback = false, dual = false; } bind_memo;
  void interpret_memo(const NimbusGeState& s, const NimbusGeDraw& d, Topology topo, const TargetDesc& td, unsigned tw, unsigned th, PipelineKey* k, GeUniforms* u, DrawFixed* fx) {
    InterpMemo& m = memo; const uint8_t textured = d.texture_id != NIMBUS_GE_NONE;
    if (m.frame == frame_no && m.s == &s && m.vtype == d.vtype && m.clear == d.clear && m.prim == d.prim && m.kind == d.kind && m.textured == textured && m.topo == uint8_t(topo) &&
        m.has_depth == td.has_depth && m.exact == td.exact && m.w == td.w && m.h == td.h && m.psm == td.psm && m.scale == td.scale && m.tw == tw && m.th == th) {
      *k = m.k; std::memcpy(u, &m.u, sizeof *u); *fx = m.fx;
      auto* a = reinterpret_cast<uint64_t*>(&st.approx); const auto* i = reinterpret_cast<const uint64_t*>(&m.inc);
      for (size_t j = 0; j < sizeof(ApproxCounters) / 8; j++) a[j] += i[j];
      st.interp_memo_hits++; return;
    }
    const ApproxCounters before = st.approx;
    interpret_draw(s, d, topo, td, tw, th, k, u, fx, &st.approx);
    m.frame = frame_no; m.s = &s; m.vtype = d.vtype; m.clear = d.clear; m.prim = d.prim; m.kind = d.kind; m.textured = textured; m.topo = uint8_t(topo);
    m.has_depth = td.has_depth; m.exact = td.exact; m.w = td.w; m.h = td.h; m.psm = td.psm; m.scale = td.scale; m.tw = tw; m.th = th;
    m.k = *k; std::memcpy(&m.u, u, sizeof *u); m.fx = *fx;
    auto* o = reinterpret_cast<uint64_t*>(&m.inc); const auto* a = reinterpret_cast<const uint64_t*>(&st.approx); const auto* b = reinterpret_cast<const uint64_t*>(&before);
    for (size_t j = 0; j < sizeof(ApproxCounters) / 8; j++) o[j] = a[j] - b[j];
  }

  // Read-modify-write draw: snapshot (the region of) the target, draw with fs_rmw reading it. Primitives whose result depends on
  // destination bits the draw writes are split into groups with disjoint screen boxes, one snapshot per group.
  void record_rmw(Cmd& base, const NimbusGeState& s, const NimbusGeDraw& d, Target* t, const PipelineKey& k, const GeUniforms& u, const DrawFixed& fx, Topology topo, size_t i0) {
    ensure_dstcopy(t);
    base.pipeline = pipeline(k, u.flags[0], u.flags[2]); base.key = k; base.ub = push_uniforms(u); base.dstgroup = t->dst_group;
    const size_t n = indices.size() - i0;
    std::vector<std::pair<size_t, size_t>> groups;   // index ranges
    std::vector<std::array<int32_t, 4>> gbox;       // union box per group (logical pixels)
    const int32_t full[4] = {0, 0, int32_t(t->w), int32_t(t->h)};
    if (fx.rmw_disjoint) {
      const unsigned per = d.kind == NGE_DRAW_PRIM && d.prim == 6 ? 6u : topo == Topology::Triangles ? 3u : topo == Topology::Lines ? 2u : 1u;
      prim_bounds(s, d, verts.data(), indices.data() + i0, n, per, 0, &boxes);
      std::vector<std::array<int32_t, 4>> cur; size_t gstart = 0; std::array<int32_t, 4> uni{INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN};
      // OUTLINE: through-mode sprites are tested on the internal pixels they actually cover (pixel centres, top-left rule) instead of the
      // padded boxes, so edge-sharing strips at fractional offsets (TTT's |ID - ID shifted| edge pass: 15 strips at -0.69 px) stay one
      // group: one snapshot + one draw instead of 15 pass breaks on a full-scale target. Same pixels (no pixel is covered twice).
      const bool exact_cov = per == 6 && (d.vtype & 0x800000u) && t->s > 1 && outline_scale() > 1;   // vtype bit 23 = through mode
      std::vector<std::array<int32_t, 4>> ccur;
      for (size_t p = 0; p * per < n; p++) {
        std::array<int32_t, 4> bx{boxes[p * 4], boxes[p * 4 + 1], boxes[p * 4 + 2], boxes[p * 4 + 3]};
        std::array<int32_t, 4> cv{};
        if (exact_cov) {
          float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f; const float sc = float(t->s);
          for (unsigned k = 0; k < per; k++) { const GeVertex& v = verts[indices[i0 + p * per + k]]; x0 = std::min(x0, v.pos[0]); x1 = std::max(x1, v.pos[0]); y0 = std::min(y0, v.pos[1]); y1 = std::max(y1, v.pos[1]); }
          cv = {int32_t(std::ceil(x0 * sc - 0.5f)), int32_t(std::ceil(y0 * sc - 0.5f)), int32_t(std::ceil(x1 * sc - 0.5f)), int32_t(std::ceil(y1 * sc - 0.5f))};
        }
        bool hit = false;
        if (groups.size() + 1 < kMaxRmwGroups) {
          if (exact_cov) { for (auto& o : ccur) if (cv[0] < o[2] && o[0] < cv[2] && cv[1] < o[3] && o[1] < cv[3]) { hit = true; break; } }
          else for (auto& o : cur) if (bx[0] < o[2] && o[0] < bx[2] && bx[1] < o[3] && o[1] < bx[3]) { hit = true; break; }
        }
        if (hit) { groups.push_back({gstart, p * per}); gbox.push_back(uni); cur.clear(); ccur.clear(); gstart = p * per; uni = {INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN}; }
        cur.push_back(bx); if (exact_cov) ccur.push_back(cv); uni = {std::min(uni[0], bx[0]), std::min(uni[1], bx[1]), std::max(uni[2], bx[2]), std::max(uni[3], bx[3])};
      }
      groups.push_back({gstart, n}); gbox.push_back(uni);
      if (groups.size() >= kMaxRmwGroups) st.approx.rmw_overlap++;
    } else { groups.push_back({0, n}); gbox.push_back({full[0], full[1], full[2], full[3]}); }
    for (size_t g = 0; g < groups.size(); g++) {
      // snapshot region = group box clipped to the draw's scissor (scaled)
      int32_t r[4] = {std::max(gbox[g][0], fx.scissor[0]), std::max(gbox[g][1], fx.scissor[1]), std::min(gbox[g][2], fx.scissor[2]), std::min(gbox[g][3], fx.scissor[3])};
      r[0] = std::clamp(r[0], 0, int32_t(t->w)); r[1] = std::clamp(r[1], 0, int32_t(t->h)); r[2] = std::clamp(r[2], r[0], int32_t(t->w)); r[3] = std::clamp(r[3], r[1], int32_t(t->h));
      if (r[2] <= r[0] || r[3] <= r[1]) continue;
      const bool reuse = fx.rmw_share && t->share_key == fx.rmw_share;
      if (!reuse) {
        Cmd sn; sn.kind = Cmd::Snap; sn.tgt = t;
        if (fx.rmw_share) { r[0] = fx.scissor[0]; r[1] = fx.scissor[1]; r[2] = std::min<int32_t>(fx.scissor[2], t->w); r[3] = std::min<int32_t>(fx.scissor[3], t->h); }
        for (int i = 0; i < 4; i++) sn.sc[i] = r[i] * int32_t(t->s);
        cmds.push_back(std::move(sn)); st.rmw_snapshots++;
      }
      Cmd c = base; c.first = uint32_t(i0 + groups[g].first); c.count = uint32_t(groups[g].second - groups[g].first);
      cmds.push_back(std::move(c)); st.draws++; st.rmw_draws++;
      note_write(t, fx.rmw_share);
      if (fx.rmw_share) t->share_key = fx.rmw_share;
    }
  }

  void record_clear(const NimbusGeClear& c, const NimbusGeState& s, Target* t, Depth* dz) {
    int32_t sc[4]; state_scissor(s, t->w, t->h, sc);
    sc[0] = std::max<int32_t>(sc[0], c.x0); sc[1] = std::max<int32_t>(sc[1], c.y0); sc[2] = std::min<int32_t>(sc[2], c.x1); sc[3] = std::min<int32_t>(sc[3], c.y1);
    if (sc[2] <= sc[0] || sc[3] <= sc[1] || !(c.flags & 7)) { st.clears++; return; }
    PipelineKey k; interpret_clear(c.flags, dz != nullptr, &k);
    GeUniforms u; std::memset(&u, 0, sizeof u);
    u.flags[0] = F_THROUGH | F_CLEAR | F_HAS_COLOR | (t->exact && t->psm != 3 ? F_QUANT : 0u); u.target[2] = 2.f / float(t->w); u.target[3] = 2.f / float(t->h);
    u.rmw2[1] = t->psm; u.extra[1] = t->s;
    const size_t at = verts.size();
    for (int i = 0; i < 4; i++) { GeVertex v{}; v.pos[0] = float((i & 1) ? sc[2] : sc[0]); v.pos[1] = float((i & 2) ? sc[3] : sc[1]); v.pos[2] = float(c.depth & 0xFFFF); v.color = c.color; verts.push_back(v); }
    const uint32_t i0 = uint32_t(indices.size()); const uint32_t q[6] = {0, 1, 2, 2, 1, 3}; for (uint32_t k6 : q) indices.push_back(uint32_t(at + k6));
    Cmd cmd; cmd.tgt = t; cmd.depth = dz; cmd.pipeline = pipeline(k, u.flags[0]); cmd.key = k; cmd.ub = push_uniforms(u); cmd.first = i0; cmd.count = 6; cmd.texgroup = texgroup(white, 0);
    for (int i = 0; i < 4; i++) cmd.sc[i] = sc[i] * int(t->s);
    cmd.stencil_ref = (c.color >> 24) & 0xFF;
    if (c.flags & 2) { if (dz) dz->stencil_owner = t; else t->alpha_dirty = true; }
    note_write(t); t->wy1 = std::max(t->wy1, unsigned(sc[3]));
    cmds.push_back(std::move(cmd)); st.clears++;
  }

  // TRXKICK. Target -> target: a GPU copy (a blit across internal scales). Bytes into a target (from RAM or VRAM that no target
  // holds): uploaded when the decoder attached them (NGE_TEXTURE flagged NGE_TEX_TRANSFER_SOURCE right before the record).
  void record_transfer(const NimbusGeFrameHeader* f, const NimbusGeTransfer& x, const NimbusGeTexture* bytes, bool from_copy) {
    st.transfers++;
    unsigned sox = 0, soy = 0, dox = 0, doy = 0;
    Target* src = target_at(x.src_addr, &sox, &soy, int(x.bpp));
    Target* dst = target_at(x.dst_addr, &dox, &doy, int(x.bpp));
    if (!dst) { for (auto& [k, t] : targets) { (void)k; if (target_bpp(t->psm) == x.bpp && t->stride && x.dst_addr >= t->fb && x.dst_addr < t->fb + t->stride * x.bpp * t->h) { dst = t.get(); const uint32_t o = (x.dst_addr - t->fb) / x.bpp; dox = o % t->stride; doy = o / t->stride; break; } } }
    if (from_copy && opt.persistent_rtt) {
      unsigned kx = 0, ky = 0; Target* k = kept_at(x.src_addr, x.src_stride, x.bpp, &kx, &ky);
      if (k && (!src || k->stamp > src->stamp)) { src = k; sox = kx; soy = ky; st.copies_used++; }
    }
    if (!dst) { if (src && opt.persistent_rtt) keep_copy(x, src, sox + x.sx, soy + x.sy); return; }   // into a texture / RAM: the decoder already applied it to guest memory; the pixels of a target are kept here
    const unsigned dx = dox + x.dx, dy = doy + x.dy;
    if (src && src->stride == x.src_stride && dst->stride == x.dst_stride) {
      const unsigned sx = sox + x.sx, sy = soy + x.sy;
      unsigned w = x.w, h = x.h;
      if (sx >= src->w || sy >= src->h || dx >= dst->w || dy >= dst->h) return;
      w = std::min({w, src->w - sx, dst->w - dx}); h = std::min({h, src->h - sy, dst->h - dy});
      Cmd c;
      if (src->s == dst->s) {
        const unsigned ss = src->s;
        c.kind = Cmd::Copy; c.snap_src = src; c.copy_dst = dst; c.sx = sx * ss; c.sy = sy * ss; c.dx = dx * ss; c.dy = dy * ss; c.cw = w * ss; c.ch = h * ss;
      } else { make_blit(c, src, sx, sy, dst, dx, dy, w, h); if (src == dst) st.approx.transfer_no_bytes++; }
      note_write(dst); dst->alpha_dirty = true; dst->wy1 = std::max(dst->wy1, dy + h);
      if (src->look_hud_moved) look_.hud_reads++;   // LOOK (counted)
      cmds.push_back(std::move(c)); st.transfers_gpu++;
      return;
    }
    // bytes attached by the decoder?
    if (!bytes || !bytes->level_blob_bytes[0] || dx >= dst->w || dy >= dst->h) { st.approx.transfer_no_bytes++; dst->gpu_authored = false; return; }
    const unsigned w = std::min<unsigned>(x.w, dst->w - dx), h = std::min<unsigned>(x.h, dst->h - dy);
    const uint8_t* p = reinterpret_cast<const uint8_t*>(f) + bytes->level_blob_off[0];
    std::vector<uint8_t> rgba(size_t(w) * h * 4);
    for (unsigned yy = 0; yy < h; yy++) for (unsigned xx = 0; xx < w; xx++) {
      uint32_t v = 0; const size_t o = (size_t(yy) * x.w + xx) * x.bpp; if (o + x.bpp > bytes->level_blob_bytes[0]) continue;
      std::memcpy(&v, p + o, x.bpp); psm_unpack(dst->psm, v, &rgba[(size_t(yy) * w + xx) * 4]);
      if (dst->psm == 0) rgba[(size_t(yy) * w + xx) * 4 + 3] = 255;
    }
    // upload at 1x into a temporary, then blit (nearest) into the target at its scale
    TexEntry tmp = make_texture(rgba.data(), w, h, nullptr, 1);
    Target fake; fake.tex = tmp.tex; fake.view = tmp.view; fake.w = w; fake.h = h; fake.s = 1; fake.init = false;
    auto holder = std::make_unique<Target>(fake); Cmd c; make_blit(c, holder.get(), 0, 0, dst, dx, dy, w, h);
    retired.push_back(std::move(holder));
    note_write(dst); dst->alpha_dirty = true; dst->wy1 = std::max(dst->wy1, dy + h);
    cmds.push_back(std::move(c)); st.transfers_bytes++;
  }

  template <class T> void upload(wgpu::Buffer& b, size_t& cap, const std::vector<T>& v, wgpu::BufferUsage usage, const char* label) {
    const size_t bytes = std::max<size_t>((v.size() * sizeof(T) + 4095) & ~size_t(4095), 256);
    if (!b || bytes > cap) { cap = 1u << 16; while (cap < bytes) cap *= 2; const wgpu::BufferDescriptor bd{.label = label, .usage = usage | wgpu::BufferUsage::CopyDst, .size = cap}; b = dev.CreateBuffer(&bd); }
    if (!v.empty()) queue.WriteBuffer(b, 0, v.data(), (v.size() * sizeof(T) + 3) & ~size_t(3));
  }

  // RENDER-PERF upload ring: the frame's vertices, indices and uniform blocks go through persistent MapWrite staging buffers and
  // three CopyBufferToBuffer at the start of the frame's encoder, instead of queue.WriteBuffer (Dawn's uploader allocated and
  // zeroed a fresh staging heap almost every frame at ~2.4 MB/frame). A slot is reused once its MapAsync completed; when none is
  // ready the frame falls back to WriteBuffer (same bytes, same order), so this never waits and never changes what is drawn.
  std::array<Staging, 8> staging; unsigned staging_next = 0;   // 8 slots: a slot maps back only after the GPU finished its copies; at 160+ frames/s with 3 frames queued, 4 slots missed ~1 frame in 8 (fallback = Dawn uploader = fresh pages)
  template <class T> void ensure_dst(wgpu::Buffer& b, size_t& cap, const std::vector<T>& v, wgpu::BufferUsage usage, const char* label) {
    const size_t bytes = std::max<size_t>((v.size() * sizeof(T) + 4095) & ~size_t(4095), 256);
    if (!b || bytes > cap) { cap = 1u << 16; while (cap < bytes) cap *= 2; const wgpu::BufferDescriptor bd{.label = label, .usage = usage | wgpu::BufferUsage::CopyDst, .size = cap}; b = dev.CreateBuffer(&bd); }
  }
  Staging* staging_slot(size_t bytes) { return staging_slot(bytes, staging, staging_next); }
  // diagnostics: every GPU texture creation is logged while GECORE_FRAME_STATS is active (label, size, mips) - fresh GPU memory is
  // populated by the kernel at its first submit, which is where the first-use spikes come from.
  uint64_t cur_field = 0;
  wgpu::Texture create_tex(const wgpu::TextureDescriptor* td) {
    if (fs_to && cur_field >= fs_from && cur_field <= fs_to)
      std::fprintf(stderr, "[fstat] field %llu create texture '%s' %ux%u levels %u (%.1f MB)\n", (unsigned long long)cur_field, td->label.data ? std::string(td->label.data, td->label.length == WGPU_STRLEN ? std::strlen(td->label.data) : td->label.length).c_str() : "?",
                   unsigned(td->size.width), unsigned(td->size.height), unsigned(td->mipLevelCount), double(td->size.width) * td->size.height * 4 / 1048576.0);
    return dev.CreateTexture(td);
  }
  // PERF (2026-11-06): the first touch of a fresh MapWrite staging buffer page-faults i915 shmem pages in (kernel zeroes + clflushes them):
  // 14-37 ms for a 16 MB slot, which used to land on the first texture upload of a fight. The ring slots are created and touched here,
  // on the loading screen, so every later map reuses populated pages. Sizes: frame ring 8 x 8 MB (a fight frame stages 3-4.5 MB), texture ring 2 x 16 MB.
  template <size_t N> void prewarm_ring(std::array<Staging, N>& ring, size_t cap) {
    for (auto& s : ring) {
      if (s.buf) continue;
      const wgpu::BufferDescriptor bd{.label = "PSP GE upload staging", .usage = wgpu::BufferUsage::MapWrite | wgpu::BufferUsage::CopySrc, .size = cap, .mappedAtCreation = true};
      s.buf = dev.CreateBuffer(&bd); s.cap = cap; s.state = std::make_shared<std::atomic<int>>(2);
      if (auto* m = s.buf.GetMappedRange(0, cap)) std::memset(m, 0, cap);
    }
  }
  void prewarm_staging() {
    prewarm_ring(staging,size_t(8)<<20);
    prewarm_ring(tstaging,size_t(16)<<20);
  }   // a fight frame stages ~3-4.5 MB: 4 MB slots were recreated/missed (fallbacks)
  template <size_t N> Staging* staging_slot(size_t bytes, std::array<Staging, N>& staging, unsigned& staging_next) {
    for (int pass = 0; pass < 2; pass++) {
      for (unsigned k = 0; k < staging.size(); k++) {
        Staging& s = staging[(staging_next + k) % staging.size()];
        const int state = s.state->load(std::memory_order_acquire);
        if (state == 2 && s.cap >= bytes) { staging_next = (staging_next + k + 1) % staging.size(); return &s; }
        if ((state == 0 || state == 2) && s.cap < bytes) {   // (re)create big enough, mapped at creation
          if (state == 2) s.buf.Unmap();
          size_t cap = 1u << 20; while (cap < bytes) cap *= 2;
          const wgpu::BufferDescriptor bd{.label = "PSP GE upload staging", .usage = wgpu::BufferUsage::MapWrite | wgpu::BufferUsage::CopySrc, .size = cap, .mappedAtCreation = true};
          s.buf = dev.CreateBuffer(&bd); s.cap = cap; s.state = std::make_shared<std::atomic<int>>(2);
          staging_next = (staging_next + k + 1) % staging.size(); return &s;
        }
      }
      if (pass == 0) dev.Tick();   // let completed MapAsync callbacks fire
    }
    st.upload_fallbacks++; return nullptr;
  }
  Staging* upload_frame(wgpu::CommandEncoder& enc) {
    ensure_dst(vbuf, vcap, verts, wgpu::BufferUsage::Vertex, "PSP GE vertices");
    ensure_dst(ibuf, icap, indices, wgpu::BufferUsage::Index, "PSP GE indices");
    ensure_dst(ubuf, ucap, ubo, wgpu::BufferUsage::Uniform, "PSP GE uniforms");
    // PERF (root cause of the 10-50 ms submit spikes on Intel/Mesa, 2026-11-05): vkCmdCopyBuffer goes through blorp_buffer_copy ->
    // isl_surf_from_mem, which searches a divisor of the copy size by trial division (isl.c:3624); an exact byte count with no small
    // factors spins the driver for up to ~size iterations. Every copy size is therefore padded to a 4 KB multiple (the destination
    // capacities are powers of two >= 64 KB, the staging slot holds the padded total; the padding bytes are never read by any draw).
    auto pad4k = [](size_t n) { return (n + 4095) & ~size_t(4095); };
    const size_t vb = pad4k(verts.size() * sizeof(GeVertex)), ib = pad4k(indices.size() * 4), ub = pad4k(ubo.size());
    const size_t io = (vb + 255) & ~size_t(255), uo = (io + ib + 255) & ~size_t(255), total = uo + ub;
    static const bool direct=[] {const char* value=std::getenv("GECORE_ARRAY_DIRECT");return value&&value[0]=='1';}();
    Staging* s = direct?nullptr:staging_slot(total); // diagnostic: existing queue.WriteBuffer fallback

    if (!s) {
      if (vb) queue.WriteBuffer(vbuf, 0, verts.data(), (verts.size() * sizeof(GeVertex) + 3) & ~size_t(3));
      if (ib) queue.WriteBuffer(ibuf, 0, indices.data(), (indices.size() * 4 + 3) & ~size_t(3));
      if (ub) queue.WriteBuffer(ubuf, 0, ubo.data(), (ubo.size() + 3) & ~size_t(3));
      return nullptr;
    }
    auto* m = static_cast<uint8_t*>(s->buf.GetMappedRange(0, total));
    if (vb) std::memcpy(m, verts.data(), verts.size() * sizeof(GeVertex));
    if (ib) std::memcpy(m + io, indices.data(), indices.size() * 4);
    if (ub) std::memcpy(m + uo, ubo.data(), ubo.size());
    s->buf.Unmap(); s->state->store(0, std::memory_order_release);
    if (vb) enc.CopyBufferToBuffer(s->buf, 0, vbuf, 0, vb);
    if (ib) enc.CopyBufferToBuffer(s->buf, io, ibuf, 0, ib);
    if (ub) enc.CopyBufferToBuffer(s->buf, uo, ubuf, 0, ub);
    return s;
  }
  void remap(Staging* s) {
    if (!s) return;
    auto state = s->state; state->store(1, std::memory_order_release);
    s->buf.MapAsync(wgpu::MapMode::Write, 0, s->cap, wgpu::CallbackMode::AllowSpontaneous,
                    [state](wgpu::MapAsyncStatus status, wgpu::StringView) { state->store(status == wgpu::MapAsyncStatus::Success ? 2 : 0, std::memory_order_release); });
  }

  void encode(const NimbusGeFrameHeader* f, const NimbusGeDisplay* display, Target* shown) {
    if (indices.size() & 1) indices.push_back(0);   // WriteBuffer sizes are 4-byte multiples anyway; keeps the copy simple
    if (ubo.empty()) ubo.resize(kUniformStride, 0);
    auto enc = dev.CreateCommandEncoder();
    const bool gpon = gp.begin_frame(f->field);
#ifndef NIMBUS_FINAL_RELEASE
    const auto te0 = std::chrono::steady_clock::now();
#endif
    flush_texels(enc);   // first-use textures of this frame (staged during record)
    thud_.plan(opt.touch_hud, shown, cmds, verts, indices);
    look_.plan(opt.look, cmds);   // LOOK: the closing 2D run (glow composite + HUD) of a 3D frame goes to the look picture
    static const uint64_t geometry_audit=[] { const char* value=std::getenv("GECORE_GEOMETRY_AUDIT");return value?std::strtoull(value,nullptr,10):UINT64_MAX;}();
    if(f->field==geometry_audit) {
      std::fprintf(stderr,"[gearrays] field %llu verts %zu indices %zu ubo %zu hashes %016llx/%016llx/%016llx thud %u look %u\n",(unsigned long long)f->field,verts.size(),indices.size(),ubo.size(),(unsigned long long)nge_xxh64(verts.data(),verts.size()*sizeof(GeVertex),0),(unsigned long long)nge_xxh64(indices.data(),indices.size()*4,0),(unsigned long long)nge_xxh64(ubo.data(),ubo.size(),0),unsigned(thud_.active),unsigned(opt.look.on));
      for(size_t number=0;number<cmds.size();number++) {
        const auto& command=cmds[number];if(command.kind!=Cmd::Draw)continue;
        NgeXxh64 payload;nge_xxh64_init(&payload,0);
        for(uint32_t j=0;j<command.count;j++){const uint32_t at=command.first+j;if(at<indices.size()&&indices[at]<verts.size())nge_xxh64_update(&payload,&verts[indices[at]],sizeof(GeVertex));}
        const uint64_t uniform=command.ub+sizeof(GeUniforms)<=ubo.size()?nge_xxh64(ubo.data()+command.ub,sizeof(GeUniforms),0):0;
        const auto& first=verts[indices[command.first]];
        std::fprintf(stderr,"[geframe] field %llu cmd %zu count %u first %u ub %u vertices %016llx uniforms %016llx key %016llx texture %016llx xy %g,%g uv %g,%g color %08x sc %d,%d,%d,%d stencil %u blend %g,%g,%g,%g\n",(unsigned long long)f->field,number,command.count,command.first,command.ub,(unsigned long long)nge_xxh64_digest(&payload),(unsigned long long)uniform,(unsigned long long)nge_xxh64(&command.key,sizeof command.key,0),(unsigned long long)command.audit_texture,first.pos[0],first.pos[1],first.uv[0],first.uv[1],first.color,command.sc[0],command.sc[1],command.sc[2],command.sc[3],command.stencil_ref,command.blend[0],command.blend[1],command.blend[2],command.blend[3]);
      }
    }
    Staging* used = upload_frame(enc);
#ifndef NIMBUS_FINAL_RELEASE
    if (fs_to) ph_upload = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - te0).count();
#endif
    if (ub_group_key != ubuf.Get()) {
      const wgpu::BindGroupEntry e{.binding = 0, .buffer = ubuf, .offset = 0, .size = sizeof(GeUniforms)};
      const wgpu::BindGroupDescriptor bd{.layout = ub_layout, .entryCount = 1, .entries = &e}; ub_group = dev.CreateBindGroup(&bd); ub_group_key = ubuf.Get();
    }
    // Adapt the existing GS pass-state cache (gscore/src/gs_hw.cpp:1033-1057):
    // leave already-bound state in place, reset all knowledge at every new pass.
    struct PassState {
      wgpu::RenderPipeline pipe; wgpu::BindGroup texture, destination;
      uint32_t uniform = 0, stencil = 0; int32_t scissor[4]{}; float blend[4]{};
      bool have_uniform = false, have_scissor = false, have_stencil = false, have_blend = false;
    } bound;
    wgpu::RenderPassEncoder pass; Target* open = nullptr; Depth* open_depth = nullptr; DynApplied dyn;   // dyn: the per-draw state sent in the open pass
    auto close0 = [&] { if (open) { pass.End(); pass = nullptr; open = nullptr; open_depth = nullptr; } };
    auto begin0 = [&](Target* t, Depth* d) {
      wgpu::RenderPassColorAttachment a{.view = t->view, .loadOp = t->init ? wgpu::LoadOp::Clear : wgpu::LoadOp::Load, .storeOp = wgpu::StoreOp::Store, .clearValue = {0, 0, 0, 0}};
      wgpu::RenderPassDepthStencilAttachment z{};
      if (d) { z.view = d->view; z.depthLoadOp = d->init ? wgpu::LoadOp::Clear : wgpu::LoadOp::Load; z.depthStoreOp = wgpu::StoreOp::Store; z.depthClearValue = 0;
               z.stencilLoadOp = d->init ? wgpu::LoadOp::Clear : wgpu::LoadOp::Load; z.stencilStoreOp = wgpu::StoreOp::Store; z.stencilClearValue = 0; }
      char pn[64]; const wgpu::PassTimestampWrites* tw = nullptr; if (gpon) { std::snprintf(pn, sizeof pn, "scene %ux%u x%u%s", t->w, t->h, t->s, d ? " +depth" : ""); tw = gp.pass(pn); }
      const wgpu::RenderPassDescriptor rd{.label = "PSP GE target", .colorAttachmentCount = 1, .colorAttachments = &a, .depthStencilAttachment = d ? &z : nullptr, .timestampWrites = tw};
      pass = enc.BeginRenderPass(&rd); dyn.reset(); bound = PassState{}; t->init = false; if (d) d->init = false; open = t; open_depth = d; st.passes++;
      pass.SetVertexBuffer(0, vbuf); pass.SetIndexBuffer(ibuf, wgpu::IndexFormat::Uint32);
      pass.SetViewport(0, 0, float(t->w * t->s), float(t->h * t->s), 0, 1);
    };
    // RENDER-PERF draw merging: a Draw that continues the previous one's index range with exactly the same pass, pipeline,
    // bind groups, scissor, stencil reference and blend constant is folded into one DrawIndexed. Primitives keep their order
    // (the API rasterises and blends in primitive order inside a draw as across draws), so the pixels are the same.
    const Cmd* pend = nullptr; uint32_t pend_first = 0, pend_count = 0; int32_t pend_sc[4] = {0, 0, 0, 0};
    auto flush = [&] { if (pend) { pass.DrawIndexed(pend_count, 1, pend_first, 0, 0); pend = nullptr; } };
    auto close = [&] { flush(); close0(); };
    auto begin = [&](Target* t, Depth* d) { flush(); begin0(t, d); };
    auto touch = [&](Target* t) { if (t->init) { begin(t, nullptr); close(); } };
    for (auto& c : cmds) {
      if (look_.skip(size_t(&c - cmds.data()))) break;   // LOOK
      if (thud_.hidden(size_t(&c - cmds.data()))) continue;   // LOOK2
      if (c.fbfeed && opt.look.on && opt.look.drop_feedback) { look_.feedback_dropped++; continue; }   // LOOK3: Enhanced only (nitrous feedback blur)
      switch (c.kind) {
        case Cmd::Copy: {
          close();
          if (c.snap_src == c.copy_dst) {   // overlapping copy inside one texture: through a temporary
            const wgpu::TextureDescriptor td{.usage = wgpu::TextureUsage::CopySrc | wgpu::TextureUsage::CopyDst, .size = {c.cw, c.ch, 1}, .format = kColor};
            auto tmp = create_tex(&td); frame_temps.emplace_back(tmp, nullptr);
            const wgpu::TexelCopyTextureInfo a{.texture = c.snap_src->tex, .origin = {c.sx, c.sy, 0}}, b{.texture = tmp}; const wgpu::Extent3D e{c.cw, c.ch, 1};
            enc.CopyTextureToTexture(&a, &b, &e);
            const wgpu::TexelCopyTextureInfo a2{.texture = tmp}, b2{.texture = c.copy_dst->tex, .origin = {c.dx, c.dy, 0}}; enc.CopyTextureToTexture(&a2, &b2, &e);
          } else {
            touch(c.snap_src); touch(c.copy_dst);
            const wgpu::TexelCopyTextureInfo a{.texture = c.snap_src->tex, .origin = {c.sx, c.sy, 0}}, b{.texture = c.copy_dst->tex, .origin = {c.dx, c.dy, 0}};
            const wgpu::Extent3D e{c.cw, c.ch, 1}; enc.CopyTextureToTexture(&a, &b, &e);
          }
          continue;
        }
        case Cmd::Blit: close(); touch(c.snap_src); encode_blit(enc, c); continue;
        case Cmd::Snap: {
          close(); touch(c.tgt);
          const uint32_t x0 = uint32_t(c.sc[0]), y0 = uint32_t(c.sc[1]), w = uint32_t(c.sc[2] - c.sc[0]), h = uint32_t(c.sc[3] - c.sc[1]);
          const wgpu::TexelCopyTextureInfo a{.texture = c.tgt->tex, .origin = {x0, y0, 0}}, b{.texture = c.tgt->dstcopy, .origin = {x0, y0, 0}};
          const wgpu::Extent3D e{w, h, 1}; enc.CopyTextureToTexture(&a, &b, &e);
          continue;
        }
        case Cmd::Reinterp: {
          close(); touch(c.tgt);
          // OUTLINE: a scaled rebuild writes every pixel: Load (no fast clear, so no CCS resolve before it is sampled)
          const wgpu::RenderPassColorAttachment a{.view = c.re->view, .loadOp = c.re->hd ? wgpu::LoadOp::Load : wgpu::LoadOp::Clear, .storeOp = wgpu::StoreOp::Store, .clearValue = {0, 0, 0, 0}};
          const wgpu::RenderPassDescriptor rd{.label = "PSP GE reinterpret", .colorAttachmentCount = 1, .colorAttachments = &a, .timestampWrites = gpon ? gp.pass(c.re->hd ? "reinterpret (hd)" : "reinterpret") : nullptr};
          auto p = enc.BeginRenderPass(&rd); p.SetPipeline(re_pipeline); p.SetBindGroup(0, c.re->group); p.Draw(3); p.End();
          continue;
        }
        case Cmd::IdMM: {
          close(); touch(c.tgt);
          for (int k = 0; k < 2; k++) {
            const wgpu::RenderPassColorAttachment a{.view = k ? idmm.v2 : idmm.v1, .loadOp = wgpu::LoadOp::Clear, .storeOp = wgpu::StoreOp::Store, .clearValue = {0, 0, 0, 0}};
            const wgpu::RenderPassDescriptor rd{.label = "PSP GE ID min/max", .colorAttachmentCount = 1, .colorAttachments = &a, .timestampWrites = gpon ? gp.pass(k ? "id min/max 2" : "id min/max 1") : nullptr};
            auto p = enc.BeginRenderPass(&rd); p.SetPipeline(k ? mm2_pipeline : mm1_pipeline); p.SetBindGroup(0, k ? c.dstgroup : c.texgroup); p.Draw(3); p.End();
          }
          continue;
        }
        case Cmd::Sync: {
          close(); touch(c.tgt);
          const wgpu::BindGroupEntry be{.binding = 0, .textureView = c.tgt->view};
          const wgpu::BindGroupDescriptor bd{.layout = sync_layout, .entryCount = 1, .entries = &be}; auto g = dev.CreateBindGroup(&bd);
          wgpu::RenderPassDepthStencilAttachment z{.view = c.depth->view, .depthLoadOp = c.depth->init ? wgpu::LoadOp::Clear : wgpu::LoadOp::Load, .depthStoreOp = wgpu::StoreOp::Store,
            .depthClearValue = 0, .stencilLoadOp = wgpu::LoadOp::Load, .stencilStoreOp = wgpu::StoreOp::Store};
          if (c.depth->init) z.stencilLoadOp = wgpu::LoadOp::Clear;
          const wgpu::RenderPassDescriptor rd{.label = "PSP GE stencil sync", .colorAttachmentCount = 0, .depthStencilAttachment = &z, .timestampWrites = gpon ? gp.pass("stencil sync") : nullptr};
          auto p = enc.BeginRenderPass(&rd); c.depth->init = false;
          p.SetBindGroup(0, g);
          const unsigned nbits = c.tgt->psm == 3 ? 8 : c.tgt->psm == 2 ? 4 : c.tgt->psm == 1 ? 1 : 0;
          // AOT precompile: one boot pipeline; the bit / format come from the uniform slot, the write mask of the bit is set per draw
          const wgpu::StencilFaceState sf{.compare = wgpu::CompareFunction::Always, .failOp = wgpu::StencilOperation::Keep, .depthFailOp = wgpu::StencilOperation::Keep, .passOp = wgpu::StencilOperation::Replace};
          auto sync_draw = [&](unsigned bit) { const uint32_t off = (bit * 4 + (c.tgt->psm & 3)) * 256; p.SetBindGroup(1, sync_param_group, 1, &off);
            p.NimbusSetStencilState(&sf, &sf, 0xFF, bit >= 8 ? 0xFFu : (1u << bit)); p.Draw(3); };
          p.SetPipeline(sync_pipe); p.SetStencilReference(0); sync_draw(8);
          p.SetStencilReference(0xFF);
          for (unsigned b = 0; b < nbits; b++) sync_draw(b);
          p.End();
          continue;
        }
        case Cmd::Draw: break;
      }
      if (c.snap_src) {
        close();
        touch(c.snap_src);
        const wgpu::TexelCopyTextureInfo a{.texture = c.snap_src->tex, .origin = {c.sx, c.sy, 0}}, b{.texture = c.snap_dst};
        const wgpu::Extent3D e{c.cw, c.ch, 1}; enc.CopyTextureToTexture(&a, &b, &e);
      }
      if (open != c.tgt || open_depth != c.depth) { close(); begin(c.tgt, c.depth); }
      const uint32_t tw = c.tgt->w * c.tgt->s, th = c.tgt->h * c.tgt->s;
      const int32_t x0 = std::clamp<int32_t>(c.sc[0], 0, int32_t(tw)), y0 = std::clamp<int32_t>(c.sc[1], 0, int32_t(th));
      const int32_t x1 = std::clamp<int32_t>(c.sc[2], x0, int32_t(tw)), y1 = std::clamp<int32_t>(c.sc[3], y0, int32_t(th));
      if (x1 <= x0 || y1 <= y0) continue;
      if (pend && !c.snap_src && !c.dstgroup && !pend->dstgroup && c.first == pend_first + pend_count && c.pipeline.Get() == pend->pipeline.Get() && c.key == pend->key && c.ub == pend->ub &&
          c.texgroup.Get() == pend->texgroup.Get() && x0 == pend_sc[0] && y0 == pend_sc[1] && x1 == pend_sc[2] && y1 == pend_sc[3] &&
          (!c.depth || c.stencil_ref == pend->stencil_ref) && c.use_blend == pend->use_blend && (!c.use_blend || std::memcmp(c.blend, pend->blend, sizeof c.blend) == 0)) {
        pend_count += c.count; st.draws_merged++; continue;
      }
      flush();
      if (!bound.have_scissor || x0 != bound.scissor[0] || y0 != bound.scissor[1] || x1 != bound.scissor[2] || y1 != bound.scissor[3]) {
        pass.SetScissorRect(uint32_t(x0), uint32_t(y0), uint32_t(x1 - x0), uint32_t(y1 - y0));
        bound.scissor[0] = x0; bound.scissor[1] = y0; bound.scissor[2] = x1; bound.scissor[3] = y1; bound.have_scissor = true;
      }
      if (!bound.pipe || c.pipeline.Get() != bound.pipe.Get()) {
        pass.SetPipeline(c.pipeline); bound.pipe = c.pipeline;
        // Conservatively rebind groups after pipeline/layout changes.
        bound.have_uniform = false; bound.texture = nullptr; bound.destination = nullptr;
      }
      apply_dynamic(pass, c.key, caps.dynamic_blend, dyn);   // AOT precompile: the draw's own cull / depth / stencil (/ blend) state
      if (!bound.have_uniform || c.ub != bound.uniform) {
        pass.SetBindGroup(0, ub_group, 1, &c.ub); bound.uniform = c.ub; bound.have_uniform = true;
      }
      if (!bound.texture || c.texgroup.Get() != bound.texture.Get()) { pass.SetBindGroup(1, c.texgroup); bound.texture = c.texgroup; }
      if (c.dstgroup && (!bound.destination || c.dstgroup.Get() != bound.destination.Get())) { pass.SetBindGroup(2, c.dstgroup); bound.destination = c.dstgroup; }
      if (c.depth && (!bound.have_stencil || c.stencil_ref != bound.stencil)) { pass.SetStencilReference(c.stencil_ref); bound.stencil = c.stencil_ref; bound.have_stencil = true; }
      if (c.use_blend && (!bound.have_blend || std::memcmp(c.blend, bound.blend, sizeof c.blend) != 0)) {
        const wgpu::Color bc{c.blend[0], c.blend[1], c.blend[2], c.blend[3]}; pass.SetBlendConstant(&bc);
        std::memcpy(bound.blend, c.blend, sizeof c.blend); bound.have_blend = true;
      }
      pend = &c; pend_first = c.first; pend_count = c.count; pend_sc[0] = x0; pend_sc[1] = y0; pend_sc[2] = x1; pend_sc[3] = y1;
    }
    close();
    look_.run(opt.look, enc, [&](const char* n) -> const wgpu::PassTimestampWrites* { return gpon ? gp.pass(n) : nullptr; }, vbuf, ibuf, ub_group, cmds, st.passes, caps.dynamic_blend, [&](size_t k) {   // LOOK (+ LOOK2 hidden draws, + LOOK3 nitrous feedback when it falls in the closing run)
      if (thud_.hidden(k)) return true;
      if (cmds[k].fbfeed && opt.look.drop_feedback) { look_.feedback_dropped++; return true; }
      return false; });
    // display
    if (display && !shown) {
      const uint32_t dfb = display->fb_addr;
      for (auto& [k, t] : targets) if (t->fb == dfb && t->psm == (display->psm & 3) && t->stride == display->stride) { shown = t.get(); break; }
      if (!shown) for (auto& [k, t] : targets) if (t->fb == dfb) { shown = t.get(); break; }
      if (!shown) st.display_without_target++;
    }
    const unsigned s = std::clamp(opt.scale, 1u, 8u);
    if (display && !(f->flags & NGE_FRAME_BLANK) && !(abl & 2) && GeLook::present(opt.look, shown)) {   // LOOK: the shown target's look picture (no display blit)
      picture = shown->look_tex; picture_view = shown->look_view; pic_w = kPspW * shown->s; pic_h = kPspH * shown->s;
      pic_crop[0] = 0; pic_crop[1] = 0; pic_crop[2] = float(kPspW) / float(shown->w); pic_crop[3] = float(kPspH) / float(shown->h);
    } else if (display || (f->flags & NGE_FRAME_BLANK)) {
      pic_slot = (pic_slot + 1) % 3;
      const unsigned pw = kPspW * s, ph = kPspH * s;
      if (!pics[pic_slot] || pics[pic_slot].GetWidth() != pw || pics[pic_slot].GetHeight() != ph) {
        const wgpu::TextureDescriptor td{.label = "PSP GE presented picture", .usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopySrc,
          .dimension = wgpu::TextureDimension::e2D, .size = {pw, ph, 1}, .format = kColor};
        pics[pic_slot] = create_tex(&td); pic_views[pic_slot] = pics[pic_slot].CreateView();
      }
      const wgpu::RenderPassColorAttachment a{.view = pic_views[pic_slot], .loadOp = wgpu::LoadOp::Clear, .storeOp = wgpu::StoreOp::Store, .clearValue = {0, 0, 0, 1}};
      const wgpu::RenderPassDescriptor rd{.label = "PSP GE display", .colorAttachmentCount = 1, .colorAttachments = &a, .timestampWrites = gpon ? gp.pass("display blit") : nullptr};
      auto p = enc.BeginRenderPass(&rd);
      if (shown && !(f->flags & NGE_FRAME_BLANK) && !(abl & 2)) {
        if (shown->init) { /* never drawn: black */ }
        else {
          const float rect[4] = {0, 0, float(kPspW) / float(shown->w), float(kPspH) / float(shown->h)};
          queue.WriteBuffer(rect_buf, 0, rect, 16);
          const wgpu::BindGroupEntry be[3] = {{.binding = 0, .buffer = rect_buf, .size = 16}, {.binding = 1, .textureView = shown->view}, {.binding = 2, .sampler = nearest}};
          const wgpu::BindGroupDescriptor bd{.layout = blit_layout, .entryCount = 3, .entries = be};
          p.SetPipeline((blit_aa_on && opt.display_aa && shown && shown->s > 1) ? blit_aa_pipeline : blit_pipeline); p.SetBindGroup(0, dev.CreateBindGroup(&bd)); p.Draw(3);
        }
      }
      p.End();
      picture = pics[pic_slot]; picture_view = pic_views[pic_slot];
      pic_w = pw; pic_h = ph; pic_crop[0] = 0; pic_crop[1] = 0; pic_crop[2] = 1; pic_crop[3] = 1;   // LOOK
    }
#ifndef NIMBUS_FINAL_RELEASE   // 2.2 NOPROF: CPU timers whose only readers are the stats lines and dev reports: dev / test renderers only
    const auto te1 = std::chrono::steady_clock::now();
#endif
    if (gpon) gp.end_frame(enc);
    if(ge_display_audit(f->field))std::fprintf(stderr,"[gedisplay-submit] field %llu seq %llu requested %08x shown %08x src %p view %p slot %u picture %p size %ux%u crop %g,%g,%g,%g\n",(unsigned long long)f->field,(unsigned long long)f->frame_seq,display?display->fb_addr:0u,shown?shown->fb:0u,shown?static_cast<void*>(shown->tex.Get()):nullptr,shown?static_cast<void*>(shown->view.Get()):nullptr,unsigned(pic_slot),static_cast<void*>(picture.Get()),pic_w,pic_h,pic_crop[0],pic_crop[1],pic_crop[2],pic_crop[3]);
    auto cb = enc.Finish(); queue.Submit(1, &cb);
    if (gpon) gp.after_submit();
#ifndef NIMBUS_FINAL_RELEASE   // 2.2 NOPROF: CPU timers whose only readers are the stats lines and dev reports: dev / test renderers only
    const auto te2 = std::chrono::steady_clock::now();
#endif
        if(f->field==texture_gpu_audit.field&&texture_gpu_audit.addr)for(auto& [key,entry]:textures) {
      if(entry.audit_addr!=texture_gpu_audit.addr||entry.last_frame!=frame_no)continue;
      std::vector<uint8_t> pixels;const bool ok=readback_poll(entry.tex,0,0,entry.w,entry.h,&pixels);
      const uint64_t actual=ok?nge_xxh64(pixels.data(),pixels.size(),0):0;
      std::fprintf(stderr,"[texgpu] field %llu addr %08x key %016llx %ux%u expected %016llx actual %016llx equal %u read %u\n",(unsigned long long)f->field,entry.audit_addr,(unsigned long long)key,entry.w,entry.h,(unsigned long long)entry.audit_rgba,(unsigned long long)actual,unsigned(ok&&actual==entry.audit_rgba),unsigned(ok));
      const char* dir=NIMBUS_DEVENV("GECORE_DUMP_DIR");if(ok&&dir&&*dir) {
        char path[1024];std::snprintf(path,sizeof path,"%s/texture-%08x-%llu-%016llx-%ux%u.rgba",dir,entry.audit_addr,(unsigned long long)f->field,(unsigned long long)key,entry.w,entry.h);
        if(FILE* output=std::fopen(path,"wb")){std::fwrite(pixels.data(),1,pixels.size(),output);std::fclose(output);}
      }
    }
    remap(used); if (tex_stage) { remap(tex_stage); tex_stage = nullptr; }
    // diagnostic GECORE_DUMP_TARGETS=<field>: every target and every reinterpreted texture of that frame as raw RGBA8 files (GECORE_DUMP_DIR)
    { static long dump_field = -2; if (dump_field == -2) { const char* e = NIMBUS_DEVENV("GECORE_DUMP_TARGETS"); dump_field = e ? std::atol(e) : -1; }
      if (dump_field >= 0 && f->field >= uint64_t(dump_field) && f->field < uint64_t(dump_field) + 2) {
        const char* dir = NIMBUS_DEVENV("GECORE_DUMP_DIR"); if (!dir) dir = ".";
        auto dump = [&](const wgpu::Texture& tex, unsigned w, unsigned h, const char* name) {
          std::vector<uint8_t> out; if (!readback_poll(tex, 0, 0, w, h, &out)) { std::fprintf(stderr, "[dump] %s readback failed\n", name); return; }
          char path[512]; std::snprintf(path, sizeof path, "%s/%s-%llu-%ux%u.rgba", dir, name, (unsigned long long)f->field, w, h);
          if (FILE* fp = std::fopen(path, "wb")) { std::fwrite(out.data(), 1, out.size(), fp); std::fclose(fp); std::fprintf(stderr, "[dump] wrote %s\n", path); } };
        for (auto& [k, t] : targets) if (t->tex) { char nm[64]; std::snprintf(nm, sizeof nm, "target-%08x-psm%u-s%u", t->fb, t->psm, t->s); dump(t->tex, t->w * t->s, t->h * t->s, nm); }
        { int ri = 0; for (auto& e : re_pool) if (e->frame == frame_no && e->tex) { char nm[64]; std::snprintf(nm, sizeof nm, "reinterp%d-%s", ri++, e->stroke ? "stroke" : "plain"); dump(e->tex, e->w, e->h, nm); } }
      } }
#ifndef NIMBUS_FINAL_RELEASE   // 2.2 NOPROF: CPU timers whose only readers are the stats lines and dev reports: dev / test renderers only
    if (fs_to) { ph_submit = std::chrono::duration<double, std::milli>(te2 - te1).count(); ph_remap = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - te2).count(); }    // evict textures unused for 600 frames (never while the decoder dedupes: it would not resend them)
#endif
    if (!dedupe_seen && (frame_no & 63) == 0) for (auto it = textures.begin(); it != textures.end();) { if (frame_no - it->second.last_frame > 600) it = textures.erase(it); else ++it; }
    // Census-justified (A11 intro: 331x512x512 originals, 347MB logical, under the TTL alone): byte-budgeted LRU
    // for non-replaced originals. Default 128 MiB (candidate texbudget01); GECORE_TEX_BUDGET_MB=N overrides, 0 = off.
    // Never while the decoder dedupes, never an entry used this frame, never a pack replacement (preload stock is separate).
    { static const uint64_t tex_budget = [] { const char* e = std::getenv("GECORE_TEX_BUDGET_MB"); return e ? uint64_t(std::strtoull(e, nullptr, 10)) << 20 : (uint64_t(128) << 20); }();
      if (tex_budget && !dedupe_seen && (frame_no & 63) == 0) {
        auto logical_bytes = [](const TexEntry& e) { uint64_t total = 0; unsigned w = e.w, h = e.h; for (unsigned l = 0; l < e.levels && w && h; l++) { total += uint64_t(w) * h * 4; w >>= 1; h >>= 1; } return total; };
        uint64_t total = 0; for (auto& [k, e] : textures) if (!e.replaced) total += logical_bytes(e);
        while (total > tex_budget) {
          auto oldest = textures.end();
          for (auto it = textures.begin(); it != textures.end(); ++it) { if (it->second.replaced || it->second.last_frame >= frame_no) continue; if (oldest == textures.end() || it->second.last_frame < oldest->second.last_frame) oldest = it; }
          if (oldest == textures.end()) break;
          total -= logical_bytes(oldest->second); textures.erase(oldest);
        }
      } }
    if ((frame_no & 63) == 0) snap_pool.erase(std::remove_if(snap_pool.begin(), snap_pool.end(), [&](const std::unique_ptr<SnapTex>& e) { return frame_no - e->frame > 240; }), snap_pool.end());
    if ((frame_no & 63) == 0) re_pool.erase(std::remove_if(re_pool.begin(), re_pool.end(), [&](const std::unique_ptr<ReEntry>& e) { return frame_no - e->frame > 120; }), re_pool.end());
  }

  // same as readback() without an Instance: polls dev.Tick() until the map completes (diagnostics only)
  bool readback_poll(const wgpu::Texture& tex, unsigned x, unsigned y, unsigned w, unsigned h, std::vector<uint8_t>* out) {
    if (!tex || !w || !h) return false;
    const uint32_t row = (w * 4 + 255) & ~255u;
    const wgpu::BufferDescriptor bd{.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::MapRead, .size = uint64_t(row) * h};
    auto buf = dev.CreateBuffer(&bd); auto enc = dev.CreateCommandEncoder();
    const wgpu::TexelCopyTextureInfo from{.texture = tex, .origin = {x, y, 0}}; const wgpu::TexelCopyBufferInfo to{.layout = {.bytesPerRow = row, .rowsPerImage = h}, .buffer = buf};
    const wgpu::Extent3D e{w, h, 1}; enc.CopyTextureToBuffer(&from, &to, &e); auto cb = enc.Finish(); queue.Submit(1, &cb);
    // The spontaneous callback can run on another thread, even after a timeout.
    const auto state = std::make_shared<std::atomic<int>>(0);
    buf.MapAsync(wgpu::MapMode::Read, 0, uint64_t(row) * h, wgpu::CallbackMode::AllowSpontaneous,
                 [state](wgpu::MapAsyncStatus s, wgpu::StringView) { state->store(s == wgpu::MapAsyncStatus::Success ? 1 : 2); });
    for (int i = 0; i < 20000 && state->load() == 0; i++) { dev.Tick(); std::this_thread::sleep_for(std::chrono::microseconds(200)); }
    if (state->load() != 1) return false;
    const auto* p = static_cast<const uint8_t*>(buf.GetConstMappedRange()); out->resize(size_t(w) * h * 4);
    for (unsigned r = 0; r < h; r++) std::memcpy(out->data() + size_t(r) * w * 4, p + size_t(r) * row, size_t(w) * 4);
    buf.Unmap(); return true;
  }
  // One synchronous map at a time per renderer. Only an unmapped buffer
  // returns to this slot. In particular, never reuse a timed-out map.
  wgpu::Buffer readback_buffer;
  bool readback(const wgpu::Instance& inst, const wgpu::Texture& tex, unsigned x, unsigned y,
                unsigned w, unsigned h, std::vector<uint8_t>* out, uint8_t* opaque = nullptr) {
    if (!tex || !w || !h || w > (UINT32_MAX - 255u) / 4) return false;
    const uint32_t row = (w * 4 + 255) & ~255u;
    const uint64_t bytes = uint64_t(row) * h;
    if (bytes > SIZE_MAX) return false;
    auto buf = std::move(readback_buffer);
    if (!buf || buf.GetSize() < bytes) {
      const wgpu::BufferDescriptor bd{.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::MapRead, .size = bytes};
      buf = dev.CreateBuffer(&bd);
    }
    if (!buf) return false;
    auto enc = dev.CreateCommandEncoder();
    const wgpu::TexelCopyTextureInfo from{.texture = tex, .origin = {x, y, 0}};
    const wgpu::TexelCopyBufferInfo to{.layout = {.bytesPerRow = row, .rowsPerImage = h}, .buffer = buf};
    const wgpu::Extent3D e{w, h, 1};
    enc.CopyTextureToBuffer(&from, &to, &e);
    auto cb = enc.Finish();
    queue.Submit(1, &cb);
    // A timed-out wait can leave the callback pending until device shutdown.
    const auto ok = std::make_shared<bool>(false);
    auto fut = buf.MapAsync(wgpu::MapMode::Read, 0, bytes, wgpu::CallbackMode::WaitAnyOnly,
                            [ok](wgpu::MapAsyncStatus s, wgpu::StringView) { *ok = s == wgpu::MapAsyncStatus::Success; });
    if (inst.WaitAny(fut, 10000000000ull) != wgpu::WaitStatus::Success || !*ok) return false;
    const auto* p = static_cast<const uint8_t*>(buf.GetConstMappedRange(0, bytes));
    if (!p) { buf.Unmap(); return false; }
    if (out) out->resize(size_t(w) * h * 4);
    for (unsigned r = 0; r < h; ++r) {
      const auto* src = p + size_t(r) * row;
      const size_t start = size_t(r) * w * 4;
      if (opaque) {
        // Copy directly to the host, even if it supplied an unaligned buffer.
        // Set display alpha in the same pass and leave GE target alpha intact.
        auto* dst = opaque + start;
        for (size_t i = 0; i < size_t(w) * 4; i += 4) {
          uint8_t pixel[4];
          std::memcpy(pixel, src + i, 4);
          pixel[3] = 255;
          std::memcpy(dst + i, pixel, 4);
        }
      } else {
        std::memcpy(out->data() + start, src, size_t(w) * 4);
      }
    }
    buf.Unmap();
    readback_buffer = std::move(buf);
    return true;
  }
};

GeRenderer::GeRenderer(wgpu::Device d, wgpu::Queue q) : impl_(std::make_unique<Impl>(std::move(d), std::move(q))) {}
GeRenderer::~GeRenderer() {
#ifndef NIMBUS_FINAL_RELEASE
  if (impl_ && impl_->dbg_rows) impl_->dbg_rows_dump();   // 2.2 ROWS-37 (dev): the last dump covers the whole run
#endif
  if (impl_ && impl_->texkey_cache) nge_texkey_cache_free(impl_->texkey_cache); }

bool GeRenderer::begin_pack_preload(std::string* message,uint64_t expected_bytes) {
  auto& I = *impl_;
  auto fail=[&](const std::string& why){I.pack_failure(why);if(message)*message=why;return false;};
  if (I.play_started || I.pack_preloading || I.pack_ready || I.pack_failed) {
    return fail("GPU pack preparation must begin once on the load path, before play");
  }
  const auto adapter=I.dev.GetAdapter();
  if(!adapter || !adapter.HasFeature(wgpu::FeatureName::AdapterPropertiesMemoryHeaps)) return fail("cannot verify physical device-local capacity for linked PSP pack");
  wgpu::AdapterPropertiesMemoryHeaps heaps{};wgpu::AdapterInfo info{};info.nextInChain=&heaps;
  if(adapter.GetInfo(&info)!=wgpu::Status::Success)return fail("cannot query physical GPU memory heaps");
  uint64_t local=0;for(size_t i=0;i<heaps.heapCount;i++)if(bool(heaps.heapInfo[i].properties&wgpu::HeapProperty::DeviceLocal))local+=heaps.heapInfo[i].size;
  if(!local||expected_bytes>local)return fail("compressed PSP pack requires "+std::to_string(expected_bytes)+" bytes, physical device-local heaps total "+std::to_string(local)+" bytes; preload refused");
  I.pack_local_bytes=local;I.pack_total_bytes=0;
  std::fprintf(stderr,"[gecore] compressed pack preload: expected %llu bytes, physical device-local %llu bytes\n",static_cast<unsigned long long>(expected_bytes),static_cast<unsigned long long>(local));
  I.pack_ready = false; I.pack_preloading = true; I.pack_batch_bytes = 0;
  I.pack_error_scopes(); return true;
}
bool GeRenderer::preload_pack_texture(const GeReplacement& image,GeReplacement* out,std::string* message) {
  auto& I=*impl_;auto fail=[&](const std::string& why){I.pack_failure(why);if(message)*message=why;return false;};
  if(!I.pack_preloading||I.play_started||!out)return fail("GPU pack upload was requested outside preload");
  const unsigned block=pack_block_width(image.format),unit=pack_unit_bytes(image.format),pw=image.physical_w,ph=image.physical_h;
  if(image.rgba||!image.blocks||!block||!image.w||!image.h||!pw||!ph||image.pending||image.alpha_max>255)
    return fail("PSP pack requires finished offline DDS mip payloads and alpha metadata; runtime pixel decode is refused");
  if(!pack_format_is_target(image.format))return fail("PSP pack format must be BC7 desktop / ASTC Android or a marked original exception");
  if(pw%block||ph%block||(image.w+block-1)/block*block!=pw||(image.h+block-1)/block*block!=ph||image.levels!=pack_full_levels(pw,ph)||image.block_bytes!=pack_chain_bytes(pw,ph,image.levels,image.format))return fail("compressed pack physical layout/full mip chain is invalid");
  if(image.block_bytes>I.pack_local_bytes-I.pack_total_bytes)return fail("compressed pack stock exceeds physical device-local GPU capacity");
  wgpu::TextureFormat format=wgpu::TextureFormat::Undefined;
  switch(image.format){case GePackFormat::RGBA8Original:format=wgpu::TextureFormat::RGBA8Unorm;break;case GePackFormat::BC7:format=wgpu::TextureFormat::BC7RGBAUnorm;break;case GePackFormat::ASTC4x4:format=wgpu::TextureFormat::ASTC4x4Unorm;break;case GePackFormat::ASTC6x6:format=wgpu::TextureFormat::ASTC6x6Unorm;break;default:break;}
  const auto feature=image.format==GePackFormat::BC7?wgpu::FeatureName::TextureCompressionBC:wgpu::FeatureName::TextureCompressionASTC;
  if(image.format!=GePackFormat::RGBA8Original&&!I.dev.HasFeature(feature))return fail("GPU device lacks the required pack compression feature");
  wgpu::Limits limits{};if(I.dev.GetLimits(&limits)!=wgpu::Status::Success||pw>limits.maxTextureDimension2D||ph>limits.maxTextureDimension2D)return fail("compressed pack exceeds GPU texture limits");
#ifndef NIMBUS_FINAL_RELEASE   // 2.2 NOPROF: CPU timers whose only readers are the stats lines and dev reports: dev / test renderers only
  const auto start=std::chrono::steady_clock::now();
#endif
  const wgpu::TextureDescriptor desc{.label="PSP compressed pack stock (load-only)",.usage=wgpu::TextureUsage::TextureBinding|wgpu::TextureUsage::CopyDst,.dimension=wgpu::TextureDimension::e2D,.size={pw,ph,1},.format=format,.mipLevelCount=image.levels};
  auto texture=I.dev.CreateTexture(&desc);if(!texture)return fail("compressed pack GPU allocation failed");auto view=texture.CreateView();if(!view)return fail("compressed pack GPU view failed");
  size_t offset=0;
  for(unsigned l=0;l<image.levels;l++){
    const unsigned w=std::max(1u,pw>>l),h=std::max(1u,ph>>l),bw=(w+block-1)/block,bh=(h+block-1)/block;
    const size_t bytes=size_t(bw)*bh*unit;const wgpu::TexelCopyTextureInfo dst{.texture=texture,.mipLevel=l};
    const wgpu::TexelCopyBufferLayout layout{.bytesPerRow=bw*unit,.rowsPerImage=bh};const wgpu::Extent3D extent{bw*block,bh*block,1};
    // Match Aurora texture.cpp's block layout/physical mip extent. Submit only
    // on the load path; no frame staging ring or runtime pixel conversion.
    I.queue.WriteTexture(&dst,image.blocks+offset,bytes,&layout,&extent);offset+=bytes;
  }
  *out=image;out->blocks=nullptr;out->rgba=nullptr;
  out->resident=std::shared_ptr<const GePackTexture>(new GePackTexture(I.dev.Get(),std::move(texture),std::move(view),image.w,image.h,pw,ph,image.levels,image.alpha_max,image.block_bytes));
  I.pack_total_bytes+=offset;I.st.hd_bytes_uploaded+=offset;I.pack_batch_bytes+=offset;I.st.pack_created_images++;I.st.pack_uploaded_mips+=image.levels;
#ifndef NIMBUS_FINAL_RELEASE   // 2.2 NOPROF: CPU timers whose only readers are the stats lines and dev reports: dev / test renderers only
  I.st.hd_upload_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
#endif
  if(I.pack_batch_bytes>=(size_t(32)<<20)){std::string why;const bool ok=I.drain_pack_uploads(&why);I.pack_batch_bytes=0;if(!ok){I.pack_preloading=false;I.pack_failure(why);return fail(why);}I.pack_error_scopes();}
  return true;
}
bool GeRenderer::finish_pack_preload(std::string* message) {
  auto& I = *impl_;
  if (!I.pack_preloading) { if (message) *message = "GPU pack preload is not active"; return false; }
  I.pack_preloading = false; I.pack_batch_bytes = 0;
  std::string why; const bool drained = I.drain_pack_uploads(&why);
  if(!drained)I.pack_failure(why);
  const bool ok=drained&&!I.pack_failed;if(!ok)why=I.pack_error;
  I.pack_ready = ok; if (message) *message = why;
  return ok;
}

bool GeRenderer::pack_failed() const { return impl_->pack_failed; }

void GeRenderer::set_options(const GeRenderOptions& o) {
  const bool rescale = std::clamp(o.scale, 1u, 8u) != std::clamp(impl_->opt.scale, 1u, 8u);
  const bool retier = o.tier != impl_->opt.tier || o.resolver != impl_->opt.resolver || o.key_index != impl_->opt.key_index;
  const bool rekey = o.key_index != impl_->opt.key_index;
  const bool ai_changed = o.ai.mode != impl_->opt.ai.mode || o.ai.enqueue != impl_->opt.ai.enqueue;
  if(o.text_runs!=impl_->opt.text_runs)impl_->text_images_.clear();
  if(!o.retain_translation_sources){impl_->source_snapshots_.clear();impl_->source_snapshot_bytes_=0;}
  impl_->opt = o;
  impl_->build_row_pipelines();   // FASTROWS: once, on the load path before the boot lock
  if (rescale) { impl_->kept.clear(); impl_->targets.clear(); impl_->depths.clear(); impl_->re_pool.clear(); }
  if (retier) { impl_->textures.clear(); impl_->ai_src_bytes = 0; impl_->clear_ai_cache_impl(); }
  if (ai_changed) { impl_->ai_pending.clear(); if (o.ai.mode == 0u) impl_->clear_ai_cache_impl(); }
  if (rekey && impl_->texkey_cache) { nge_texkey_cache_free(impl_->texkey_cache); impl_->texkey_cache = nullptr; }
}
const GeRenderOptions& GeRenderer::options() const { return impl_->opt; }
size_t GeRenderer::boot_draw_pipelines() const { size_t n = impl_->boot_pipelines.size(); for (auto& p : impl_->row_pipelines) if (p) n++; return n; }
bool GeRenderer::dynamic_blend() const { return impl_->caps.dynamic_blend; }
bool GeRenderer::dual_source() const { return impl_->caps.dual; }
double GeRenderer::boot_ms() const { return impl_->boot_ms; }
bool GeRenderer::render(const NimbusGeFrameHeader* f, size_t bytes) { return impl_->render(f, bytes, nullptr); }
bool GeRenderer::render(const NimbusGeFrameHeader* f, size_t bytes, GePreFrame* pre) { return impl_->render(f, bytes, pre); }
void ge_predecode(const NimbusGeFrameHeader* f, size_t bytes, GePreFrame& out) {
  out.verts.clear(); out.indices.clear(); out.draws.clear();
  out.validated = false;
  if (!f || (f->flags & NGE_FRAME_REPEAT) || nimbus_ge_frame_validate(f, bytes)) return;
  out.validated = true;
  std::vector<const NimbusGeState*> states; const NimbusGeState* cur = nullptr;
  thread_local std::vector<PieceDraw> pieces; pieces.clear();
  for (const NimbusGeRecord* r = nimbus_ge_first(f); r; r = nimbus_ge_next(f, r)) {
    const void* p = nimbus_ge_payload(r);
    if (r->kind == NGE_STATE) { auto* sp = static_cast<const NimbusGeState*>(p); if (sp->id >= states.size()) states.resize(size_t(sp->id) + 1, nullptr); states[sp->id] = sp; cur = sp; }
    else if (r->kind == NGE_DRAW) {
      const auto& d = *static_cast<const NimbusGeDraw*>(p); GePreDraw pd; pd.v0 = uint32_t(out.verts.size()); pd.i0 = uint32_t(out.indices.size());
      const NimbusGeState* s = d.state_id < states.size() ? states[d.state_id] : nullptr; Topology topo = Topology::Triangles; FetchStats fs;
      if (s && fetch_draw(f, d, *s, 0, &out.verts, &out.indices, &topo, &fs)) {   // FIX17: Bezier/spline patches are pre-decoded too (they were all marked ok=0 here, so record_draw skipped every patch: the stage floor tiles of Another Road)
        pd.nv = uint32_t(out.verts.size()) - pd.v0; pd.ni = uint32_t(out.indices.size()) - pd.i0; pd.topo = uint8_t(topo); pd.ok = 1; pd.vertices_in = fs.vertices_in;
        if (d.vtype & (1u << 23)) {   // 2D: no skinning, so w is free for the marks of pictures that are drawn finer than the PSP draws them (ge_edges.cpp)
          if (d.vtype & (3u << 9)) for (size_t i = pd.v0; i < out.verts.size(); i++) std::memset(out.verts[i].w, 0, sizeof out.verts[i].w);
          if (d.kind == NGE_DRAW_PRIM && topo == Topology::Triangles && d.texture_id != NIMBUS_GE_NONE && !(d.clear & 0x80) && (ge_arg(*s, OP_TFLT) & 0x101))   // linear filtering only
            pieces.push_back({pd.v0, pd.nv, pd.i0, pd.ni, d.texture_id, d.target_id});
        }
      } else { out.verts.resize(pd.v0); out.indices.resize(pd.i0); pd.ok = 0; }
      out.draws.push_back(pd);
    }
  }
  if (!pieces.empty()) mark_piece_edges(pieces.data(), pieces.size(), out.verts, out.indices);
}
const wgpu::Texture& GeRenderer::picture() const { return impl_->picture; }
const wgpu::TextureView& GeRenderer::picture_view() const { return impl_->picture_view; }
const wgpu::Sampler& GeRenderer::picture_sampler() const { return impl_->opt.linear_present ? impl_->linear_pic : impl_->nearest; }   // bilinear present for every PSP game, all looks; one sampler, no pipeline key
void GeRenderer::prepare_look() { impl_->look_.prepare(impl_->dev, impl_->queue); }   // LOOK
const float* GeRenderer::picture_crop() const { return impl_->pic_crop; }   // LOOK
uint64_t GeRenderer::touch_hud_stat(int k) const { const auto& T = impl_->thud_; return k == 0 ? T.frames : k == 1 ? T.hidden_draws : k == 2 ? T.moved_draws : k == 3 ? T.kept_draws : T.unknown_draws; }   // LOOK2
uint64_t GeRenderer::look_stat(int k) const { const auto& L = impl_->look_; return k == 0 ? L.frames : k == 1 ? L.tail_draws : k == 2 ? L.hud_reads : k == 3 ? L.subpasses : L.feedback_dropped; }   // LOOK
unsigned GeRenderer::picture_width() const { return impl_->picture ? (impl_->pic_w ? impl_->pic_w : impl_->picture.GetWidth()) : 0; }   // LOOK: pic_w
unsigned GeRenderer::picture_height() const { return impl_->picture ? (impl_->pic_h ? impl_->pic_h : impl_->picture.GetHeight()) : 0; }   // LOOK: pic_h
const GeFrameStats& GeRenderer::stats() const {
  GeFrameStats& st = impl_->st; st.tex_live_bytes = st.hd_live_bytes = st.hd_live_textures = 0;
  for (const auto& kv : impl_->textures) { const uint64_t b = uint64_t(kv.second.w) * kv.second.h * 4 * (kv.second.levels > 1 ? 4 : 3) / 3; st.tex_live_bytes += b; if (kv.second.replaced) { st.hd_live_bytes += b; st.hd_live_textures++; } }
  return st;
}
void GeRenderer::reset() {
  impl_->kept.clear(); impl_->targets.clear(); impl_->depths.clear(); impl_->textures.clear(); impl_->ai_src_bytes = 0; impl_->clear_ai_cache_impl(); impl_->re_pool.clear(); impl_->picture = nullptr; impl_->picture_view = nullptr;
  for (auto& p : impl_->pics) p = nullptr; for (auto& v : impl_->pic_views) v = nullptr;
  impl_->text_plan_=GeTextRunPlan{};impl_->text_images_.clear();
  impl_->source_snapshots_.clear();impl_->source_snapshot_bytes_=0;

}
void GeRenderer::clear_ai_cache() { impl_->clear_ai_cache_impl(); }
bool GeRenderer::read_picture(const wgpu::Instance& inst,std::vector<uint8_t>* rgba,unsigned* w,unsigned* h) {
  if(!impl_->picture)return false;auto& I=*impl_;*w=picture_width();*h=picture_height();
  const auto field=I.cur_field;const auto handle=I.picture.Get();const bool audit=ge_display_audit(field);
  if(audit)std::fprintf(stderr,"[gedisplay-read-begin] field %llu slot %u picture %p size %ux%u\n",(unsigned long long)field,unsigned(I.pic_slot),static_cast<void*>(handle),*w,*h);
  const bool ok=I.readback(inst,I.picture,0,0,*w,*h,rgba);
  if(audit)std::fprintf(stderr,"[gedisplay-read-end] field %llu nowfield %llu picture %p nowpicture %p ok %u size %zu fnv %016llx\n",(unsigned long long)field,(unsigned long long)I.cur_field,static_cast<void*>(handle),static_cast<void*>(I.picture.Get()),unsigned(ok),ok?rgba->size():0,(unsigned long long)(ok?display_audit_hash(rgba->data(),rgba->size()):0));
  return ok;
}
bool GeRenderer::read_picture_opaque(const wgpu::Instance& inst, void* dst, size_t capacity) {
  const unsigned w = picture_width(), h = picture_height();
  if (!dst || !impl_->picture || !h || w > capacity / 4 / h) return false;
  return impl_->readback(inst, impl_->picture, 0, 0, w, h, nullptr, static_cast<uint8_t*>(dst));
}
// Region in logical pixels, returned at the renderer's scale (a target kept at another internal scale is resampled, nearest).
bool GeRenderer::read_target(const wgpu::Instance& inst, uint32_t fb, uint32_t psm, uint32_t stride, unsigned x, unsigned y, unsigned w, unsigned h, std::vector<uint8_t>* rgba) {
  const unsigned s = std::clamp(impl_->opt.scale, 1u, 8u);
  for (auto& [k, t] : impl_->targets) if (t->fb == fb && t->psm == (psm & 3) && t->stride == stride) {
    if (x + w > t->w || y + h > t->h) return false;
    const unsigned ts = t->s;
    std::vector<uint8_t> raw; if (!impl_->readback(inst, t->tex, x * ts, y * ts, w * ts, h * ts, &raw)) return false;
    if (ts == s) { *rgba = std::move(raw); return true; }
    rgba->resize(size_t(w) * s * h * s * 4);
    for (unsigned yy = 0; yy < h * s; yy++) for (unsigned xx = 0; xx < w * s; xx++) {
      const unsigned sx = (xx * ts) / s, sy = (yy * ts) / s;
      std::memcpy(&(*rgba)[(size_t(yy) * w * s + xx) * 4], &raw[(size_t(sy) * w * ts + sx) * 4], 4);
    }
    return true;
  }
  return false;
}
bool GeRenderer::target_info(uint32_t fb, uint32_t psm, uint32_t stride, unsigned* scale, bool* exact) const {
  for (auto& [k, t] : impl_->targets) if (t->fb == fb && t->psm == (psm & 3) && t->stride == stride) { if (scale) *scale = t->s; if (exact) *exact = t->exact; return true; }
  return false;
}

}  // namespace nimbus::gecore
