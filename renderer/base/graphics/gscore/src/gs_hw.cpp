// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// gscore HW path (GS step 3). See gs_hw.hpp for the model; "step 3" for the decisions and the oracle results.
//
// Direct-to-GPU core (2026-11-08): the renderer keeps NO copy of GS local memory. Textures come from immutable uploads announced by
// the console side (NGS_UPLOAD) and named per draw by NGS_TEXSRC; render targets are GPU textures keyed by address; an upload that lands on a
// live colour target is applied to that target (NGS_RT_WRITE). No page versions, no resolve/merge/decode compute passes, no CPU rasteriser.
#include "../../../include/nimbus/renderer_diagnostics.hpp"
#include "../../../include/nimbus/pipeline_events.hpp"  // 2.0 GS B1: every pipeline creation is counted (pipeline_events.hpp)
#include "gs_dev_env.hpp"
#include "../../../include/nimbus/pack_preload_only.hpp"   // 2.2 per game: the old pack route refuses for a preload-only game
#include "gs_hw.hpp"
#include <filesystem>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <condition_variable>
#include <functional>
#include <memory>
#include <deque>
#include <map>
#include <mutex>
#include <source_location>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "gs_hw_wgsl.hpp"
#include "gscore/gs_boot.hpp"   // AOT precompile: the boot pipeline set and its rule mapping
#include "gscore/gs_precompile.hpp"
#include "../../gecore/include/gecore/ge_pack_blocks.hpp"   // the compressed pack image contract (the GvsG file, unchanged)
#include "gscore/gs_upload_map.h"
#define GSL_TABLES g_gsl_gscore   // the renderer's own instance of the shared GS layout tables (the collector's is g_gsl)
#include "gscore/gs_layout.h"
GslTables g_gsl_gscore;
#define XXH_INLINE_ALL
#include "xxhash.h"   // xxHash 0.8.3 (BSD-2): page content hashes for the texture cache
// DEV ONLY, never in a tree build: a PRIVATE build tree that holds the marker header gs_dev_envfile.h (it is not in the tree) reads NAME=value
// lines from the file that header names when the library is loaded, before anything else in it runs, so a non-debuggable test app on a device
// can be given the renderer's dev switches (2026-11-13, RG Slide performance work). Without the header nothing is compiled.
#if __has_include("gs_dev_envfile.h")
#include "gs_dev_envfile.h"   // #define NIMBUS_GS_DEV_ENVFILE "/path/to/file"
namespace { const int g_gs_dev_env = [] {
  if (FILE* f = std::fopen(NIMBUS_GS_DEV_ENVFILE, "r")) { char l[512];
    while (std::fgets(l, sizeof l, f)) { l[std::strcspn(l, "\r\n")] = 0; char* eq = std::strchr(l, '='); if (eq && l[0] != '#') { *eq = 0; setenv(l, eq + 1, 1); std::fprintf(stderr, "[gscore] DEV env %s=%s\n", l, eq + 1); } }
    std::fclose(f); }
  return 0; }(); }
#endif

namespace nimbus::gscore {
// AOT precompile: what the registry declares for this core == the reference class of gs_boot.hpp
static_assert(precompile::kBootPipelines == boot_draw_pipelines(kReferenceCaps) + boot_utility_pipelines(kReferenceCaps), "gs_precompile.hpp kBootPipelines != gs_boot.hpp (reference class)");
static_assert(precompile::kBootShaderModules == boot_shader_modules(kReferenceCaps), "gs_precompile.hpp kBootShaderModules != gs_boot.hpp (reference class)");
// 2.4: SLPS25499's own set (rowset 3) on the reference class, with its native effects: the count its boot record carries (verify_precompile.py)
// (2.4 Change #1: a kGs21NativeRows game has no stencil buffer on any device (tri22), so its reference set has none either)
constexpr BootCaps yyh_reference_caps() { BootCaps c = kReferenceCaps; c.rowset = 3; if (precompile::game_gs21("SLPS25499") & precompile::kGs21NativeRows) c.stencil = false; return c; }
static_assert(precompile::kBootPipelinesSLPS25499 == boot_draw_pipelines(yyh_reference_caps()) + boot_utility_pipelines(yyh_reference_caps()) +
              precompile::native_effect_pipelines(precompile::game_gs21("SLPS25499")), "gs_yyh_rows.hpp kBootPipelinesSLPS25499 != the rowset-3 reference set");
static_assert(precompile::kBootShaderModulesSLPS25499 == boot_shader_modules(yyh_reference_caps()), "gs_yyh_rows.hpp kBootShaderModulesSLPS25499 != the rowset-3 reference set");
namespace {

constexpr uint32_t kSlot = 256;
constexpr uint64_t kUbufBytes = 4ull << 20, kVbufBytes = 16ull << 20, kRingBytes = 16ull << 20;
constexpr uint32_t kPalSlots = 1024;
using HwVertex = NimbusGsVertex;   // 2026-11-08: the stream vertex IS the GPU vertex (written by the kick converter, uploaded as is)
static_assert(sizeof(HwVertex) == 88, "HwVertex layout");
// Native BT3 triangle stream: the C/Rust ports use compact vertex formats rather
// than carrying sprite reconstruction data through every model/stage vertex.
struct Bt3TriangleVertex { float pos[3], stqf[4]; uint32_t col, fcol; float ramp[3]; };
static_assert(sizeof(Bt3TriangleVertex) == 48);
struct DrawU { uint32_t f0[4], f1[4], f2[4], f3[4]; float f4[4], f5[4]; };
struct JobU { uint32_t j0[4], j1[4]; float j2[4]; };
struct PresU { uint32_t r0[4]; float r1[4], r2[4], r3[4]; };   // 2.1: r2, r3 the merge circuit's circuit 2 (fs_present_tgt)
struct PresU20 { uint32_t r0[4]; float r1[4]; };   // what 2.0's present text reads (gs_hw_wgsl.hpp kGsWgslPresent)

inline uint64_t mix64(uint64_t h, uint64_t v) { h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2); h *= 0xFF51AFD7ED558CCDull; return h ^ (h >> 33); }
inline int64_t fx16(float v) { const double d = double(v) * 16.0; return int64_t(d + (d < 0.0 ? -0.5 : 0.5)); }   // llround: a float times 16 plus 0.5 is exact in a double
inline int32_t ch(uint32_t v, int i) { return int32_t((v >> (8 * i)) & 255u); }
inline int32_t clamp255(int32_t v) { return v < 0 ? 0 : v > 255 ? 255 : v; }
inline uint32_t pack(int32_t r, int32_t g, int32_t b, int32_t a) { return uint32_t(r & 255) | uint32_t(g & 255) << 8 | uint32_t(b & 255) << 16 | uint32_t(a & 255) << 24; }

struct Box { int32_t x0, y0, x1, y1; };   // GS pixels, inclusive
inline bool box_overlap(const Box& a, const Box& b) { return a.x0 <= b.x1 && b.x0 <= a.x1 && a.y0 <= b.y1 && b.y0 <= a.y1; }

// Prim outline for overlap tests (1/16 pixel units). Strictly overlapping interiors only (shared edges do not overlap: top-left rule).
struct Poly { int n; int64_t x[4], y[4]; Box box; };
bool sep_axis(const Poly& a, const Poly& b, const Poly& e) {
  for (int i = 0; i < e.n; i++) {
    const int j = (i + 1) % e.n;
    const int64_t nx = -(e.y[j] - e.y[i]), ny = e.x[j] - e.x[i];
    if (!nx && !ny) continue;
    int64_t amin = INT64_MAX, amax = INT64_MIN, bmin = INT64_MAX, bmax = INT64_MIN;
    for (int k = 0; k < a.n; k++) { const int64_t d = a.x[k] * nx + a.y[k] * ny; amin = std::min(amin, d); amax = std::max(amax, d); }
    for (int k = 0; k < b.n; k++) { const int64_t d = b.x[k] * nx + b.y[k] * ny; bmin = std::min(bmin, d); bmax = std::max(bmax, d); }
    if (amax <= bmin || bmax <= amin) return true;
  }
  return false;
}
bool poly_overlap(const Poly& a, const Poly& b) {
  if (!box_overlap(a.box, b.box)) return false;
  return !sep_axis(a, b, a) && !sep_axis(a, b, b);
}

// Ring of a GPU buffer: CPU staging written with WriteBuffer right before each submit (so every region is fresh for its submission).
// Staging bytes of a Ring: grows once and never zero-fills (every byte handed out is written by its caller).
struct RawStage {
  uint8_t* p = nullptr; size_t n = 0, c = 0; bool no_mem = false;   // no_mem: the bytes live in a mapped staging buffer, only the size is tracked here
  RawStage() = default; RawStage(const RawStage&) = delete; RawStage& operator=(const RawStage&) = delete;   // 2.1: owns p (swap() hands the bytes over)
  void swap(RawStage& o) { std::swap(p, o.p); std::swap(n, o.n); std::swap(c, o.c); std::swap(no_mem, o.no_mem); }
  ~RawStage() { std::free(p); }
  void resize(size_t m, int = 0) { if (m > c && !no_mem) { c = std::max<size_t>(m, c ? c * 2 : size_t(1) << 20); p = static_cast<uint8_t*>(std::realloc(p, c)); } n = m; }
  uint8_t* data() const { return p; }
  size_t size() const { return n; }
  bool empty() const { return !n; }
  void clear() { n = 0; }
};
struct Ring {
  wgpu::Buffer buf; uint64_t cap = 0, base = 0; RawStage stage; uint8_t* ext = nullptr;   // ext: mapped staging memory the draws write into directly
  // returns the buffer offset, or UINT64_MAX when the caller must flush first
  uint64_t alloc(uint64_t n, uint64_t align) {
    uint64_t off = (base + stage.size() + align - 1) & ~(align - 1);
    if (off + n > cap) return UINT64_MAX;
    stage.resize(off + n - base, 0);
    return off;
  }
  uint8_t* at(uint64_t off) { return (ext ? ext : stage.data()) + (off - base); }
  void write(const wgpu::Queue& q) {
    if (!stage.empty()) {
      stage.resize((stage.size() + 3) & ~size_t(3), 0);
      { const size_t rounded = (stage.size() + 4095u) & ~size_t(4095u); if (base + rounded <= cap) stage.resize(rounded, 0); }   // 4 KiB sizes: see the vertex copy in flush() (Mesa trial division)
      // pieces that fit Dawn's reusable 4 MB upload ring: one larger write makes it create (and zero) a dedicated staging buffer every time
      static constexpr size_t kPiece = size_t(2) << 20;
      for (size_t o = 0; o < stage.size(); o += kPiece) q.WriteBuffer(buf, base + o, stage.data() + o, std::min(kPiece, stage.size() - o));
    }
    base += stage.size(); stage.clear();
    if (base + (1u << 20) > cap) base = 0;   // wrap only right after a submit (earlier submissions are ordered before the next writes)
  }
  // 2.1 (kGs21SubmitThread): write() split in two. Here, on the renderer thread: the same rounding, the bytes handed to `out` (out's empty buffer
  // comes back as the new stage), the same base advance and wrap. sub_write() on the submit thread then makes write()'s WriteBuffer calls.
  void sub_take(RawStage& out, uint64_t* at) {
    if (!stage.empty()) {
      stage.resize((stage.size() + 3) & ~size_t(3), 0);
      { const size_t rounded = (stage.size() + 4095u) & ~size_t(4095u); if (base + rounded <= cap) stage.resize(rounded, 0); }
    }
    *at = base; out.clear(); out.swap(stage);
    base += out.size(); stage.clear();
    if (base + (1u << 20) > cap) base = 0;
  }
  static void sub_write(const wgpu::Queue& q, const wgpu::Buffer& buf, uint64_t at, const RawStage& s) {
    static constexpr size_t kPiece = size_t(2) << 20;
    for (size_t o = 0; o < s.size(); o += kPiece) q.WriteBuffer(buf, at + o, s.data() + o, std::min(kPiece, s.size() - o));
  }
};

// Vertex staging blocks (moved here from GsHw::Impl for the 2.1 submit packets; unchanged): see Impl::vblock_acquire.
static constexpr uint64_t kVStage = uint64_t(8) << 20;
struct VBlock { wgpu::Buffer b; uint8_t* p = nullptr; std::atomic<int> state{0}; };   // state: 0 mapped and free, 1 waiting for the GPU, 2 failed

// ------------------------------------------------------------------ 2.1 (GS lane, SUBMIT brief): the GPU work on one submit thread
// gs_precompile.hpp kGs21SubmitThread (SLUS21678 only). The renderer thread (sagas-gpu) decides and RECORDS: every Dawn encoder call becomes a SubCmd
// and every queue call an ordered command of the same packet (one packet per submission); ONE submit thread replays each packet into Dawn in exactly
// that order and submits: the same encoders, command buffers, submit boundaries and queue order as the single-thread path. The GameCube path works
// this way (aurora gfx/render_worker.cpp: the recording thread fills frame packets, the render worker encodes them and makes every queue call), and in
// the live renderer the submit thread IS aurora's render worker (ps2_graphics.cpp), so the present blit it submits follows the frame's packets in one
// FIFO. Why the encoder calls move too (GS-LOG "SUBMIT"): Dawn holds its device lock for the whole Queue::Submit and takes it in BeginRenderPass,
// RenderPassEncoder::End, Finish, CreateCommandEncoder and ProcessEvents, so with only the queue calls moved (GSCORE_SUBMIT_THREAD=1, kept to measure
// it) the renderer thread waits on that lock at its next pass. Without the flag PassEnc / CmdEnc hold the Dawn encoders and forward every call at once:
// Infinite World and Super DBZ make the same calls on the same thread as before.
// Single-consumer invariants when using two threads.
//  - every member of GsHw::Impl is the renderer thread's, except what the submit thread touches: the packet it replays, SubCtx (its encoders), the
//    packet free list (mutex) and atomics (SubSync, VBlock / RbSlot / GsGpuProf::Slot state, set by MapAsync callbacks on any thread);
//  - Dawn encoders are single-thread objects: with the flag only the submit thread makes and uses them (queue-only mode: only the renderer thread);
//  - Ring::write wraps a ring "only right after a submit" and a palette slot is rewritten only for a later submission: both rely on writes and submits
//    in one queue order, which the one FIFO keeps;
//  - a vertex block is written only while mapped and free (state 0); flush hands it to the packet (Unmap, copy, Submit, MapAsync on the submit
//    thread) and only its MapAsync callback frees it again, after the GPU used it;
//  - upload_stg (one staging buffer reused by every upload) and rb_ubo (one uniform reused by every guest readback): with the flag the upload bytes
//    live in the packet's arena, and rb_ubo's write and its submit are made by one closure on the one thread;
//  - the picture ring (3 textures) is sampled by the present blit, which aurora's worker submits after the frame's packets (same FIFO);
//  - a wait on GPU results (rb_read, dbg_dump, GsRenderer::read_picture) drains the submit thread first, and so do ~Impl and reset();
//  - GsHwStats is written by the renderer thread only (the submit thread counts in SubSync).
struct SubCtx;
struct SubPacket;
using SubFn = std::function<void(SubCtx&, SubPacket&)>;
enum : uint8_t { SK_PIPE, SK_BG, SK_BGD, SK_VB, SK_DRAW, SK_SCIS, SK_BLEND, SK_SREF, SK_DEPTH, SK_STEN, SK_CTGT, SK_END, SK_BEGIN, SK_COPY, SK_FN, SK_FLUSH, SK_IB, SK_DRAWI };
struct SubCmd { uint8_t k; uint32_t a, b, c, d; uint64_t q; };
struct SubPass { wgpu::RenderPassColorAttachment ca; wgpu::RenderPassDepthStencilAttachment da; wgpu::PassTimestampWrites tw; bool has_c = false, has_z = false, has_tw = false; };
struct SubCopy { wgpu::TexelCopyTextureInfo src, dst; wgpu::Extent3D ext; };
struct SubFlush {   // flush()'s queue work, in flush()'s order (Impl::sub_flush records it, sub_do_flush makes the calls)
  wgpu::CommandBuffer cb;   // queue-only mode: finished by the renderer thread; else null (the submit thread finishes its own encoder)
  std::vector<std::pair<uint32_t, std::array<uint16_t, 512>>> pal; RawStage u, r, ix; uint64_t u_at = 0, r_at = 0, ix_at = 0;
  std::shared_ptr<VBlock> vb; uint64_t v_at = 0, v_size = 0;
};
struct SubPacket {   // one submission's commands; the side vectors are consumed in order by the replay; reused (cleared on the submit thread)
  std::vector<SubCmd> c; std::vector<wgpu::RenderPipeline> pipes; std::vector<wgpu::BindGroup> bgs; std::vector<wgpu::Buffer> bufs; std::vector<SubPass> passes;
  std::vector<SubCopy> copies; std::vector<wgpu::Color> colors; std::vector<wgpu::StencilFaceState> stencils; std::vector<wgpu::BlendState> blends;
  std::vector<SubFn> fns; RawStage bytes;   // bytes: the arena of the packet's WriteTexture data (offsets in its closures)
  SubFlush fl; bool frame_end = false;
  void clear() {
    c.clear(); pipes.clear(); bgs.clear(); bufs.clear(); passes.clear(); copies.clear(); colors.clear(); stencils.clear(); blends.clear(); fns.clear();
    if (bytes.c > (size_t(16) << 20)) { RawStage none; bytes.swap(none); } else bytes.clear();   // a burst of uploads does not stay allocated
    fl.cb = nullptr; fl.pal.clear(); fl.u.clear(); fl.r.clear(); fl.ix.clear(); fl.vb.reset(); frame_end = false;
  }
};
struct SubCtx {   // the submit thread's side: its encoders and the constant buffers flush() writes
  wgpu::Device dev; wgpu::Queue queue; wgpu::Instance inst; wgpu::CommandEncoder enc; wgpu::RenderPassEncoder pass; wgpu::Buffer pal, ubuf, ring, vbuf, ibuf;
  const wgpu::CommandEncoder& encoder() { if (!enc) enc = dev.CreateCommandEncoder(); return enc; }
};
struct SubSync { std::atomic<uint64_t> done{0}, frames_done{0}, busy_ns{0}; };   // owned by every packet closure too: the last thing a closure touches
[[noreturn]] inline void sub_fatal(const char* what) { std::fprintf(stderr, "[gscore] FATAL (kGs21SubmitThread): %s cannot be recorded. Aborting.\n", what); std::fflush(stderr); std::abort(); }
struct SubRec {   // the renderer thread's open packet
  SubPacket* cur = nullptr;
  SubCmd& add(uint8_t k) { cur->c.push_back(SubCmd{k, 0, 0, 0, 0, 0}); return cur->c.back(); }
  void fn(SubFn f) { add(SK_FN); cur->fns.push_back(std::move(f)); }
  size_t arena(size_t n) { const size_t at = cur->bytes.size(); cur->bytes.resize(at + n, 0); return at; }   // n bytes at the returned offset (not zeroed)
};
// The render pass being encoded: Dawn's pass encoder (no flag; queue-only mode) or the recorder. The method names and arguments are Dawn's, so the
// call sites (emit, apply_dynamic, stencil_fill, present) read as before.
struct PassEnc {
  wgpu::RenderPassEncoder e; SubRec* r = nullptr; bool open = false;
  explicit operator bool() const { return r ? open : bool(e); }
  PassEnc& operator=(std::nullptr_t) { e = nullptr; open = false; return *this; }
  void SetPipeline(const wgpu::RenderPipeline& p) { if (!r) { e.SetPipeline(p); return; } r->add(SK_PIPE); r->cur->pipes.push_back(p); }
  void SetBindGroup(uint32_t i, const wgpu::BindGroup& g, size_t n = 0, const uint32_t* dyn = nullptr) {
    if (!r) { e.SetBindGroup(i, g, n, dyn); return; }
    if (n > 1) sub_fatal("SetBindGroup with more than one dynamic offset");
    SubCmd& c = r->add(n ? SK_BGD : SK_BG); c.a = i; c.b = n ? dyn[0] : 0u; r->cur->bgs.push_back(g);
  }
  void SetVertexBuffer(uint32_t slot, const wgpu::Buffer& b, uint64_t off = 0, uint64_t size = wgpu::kWholeSize) {
    if (!r) { e.SetVertexBuffer(slot, b, off, size); return; }
    SubCmd& c = r->add(SK_VB); c.a = slot; c.b = uint32_t(off); c.c = uint32_t(off >> 32); c.q = size; r->cur->bufs.push_back(b);
  }
  void Draw(uint32_t n, uint32_t inst = 1, uint32_t first = 0, uint32_t first_inst = 0) {
    if (!r) { e.Draw(n, inst, first, first_inst); return; }
    SubCmd& c = r->add(SK_DRAW); c.a = n; c.b = inst; c.c = first; c.d = first_inst;
  }
  void SetIndexBuffer(const wgpu::Buffer& b, uint64_t size) {
    if (!r) { e.SetIndexBuffer(b, wgpu::IndexFormat::Uint32, 0, size); return; }
    r->add(SK_IB).q = size; r->cur->bufs.push_back(b);
  }
  void DrawIndexed(uint32_t count, uint32_t first) {
    if (!r) { e.DrawIndexed(count, 1, first, 0, 0); return; }
    SubCmd& c = r->add(SK_DRAWI); c.a = count; c.b = first;
  }
  void SetScissorRect(uint32_t x, uint32_t y, uint32_t w, uint32_t h) { if (!r) { e.SetScissorRect(x, y, w, h); return; } SubCmd& c = r->add(SK_SCIS); c.a = x; c.b = y; c.c = w; c.d = h; }
  void SetBlendConstant(const wgpu::Color* col) { if (!r) { e.SetBlendConstant(col); return; } r->add(SK_BLEND); r->cur->colors.push_back(*col); }
  void SetStencilReference(uint32_t v) { if (!r) { e.SetStencilReference(v); return; } r->add(SK_SREF).a = v; }
  void NimbusSetDepthState(wgpu::CompareFunction cmp, wgpu::OptionalBool w) {
    if (!r) { e.NimbusSetDepthState(cmp, w); return; }
    SubCmd& c = r->add(SK_DEPTH); c.a = uint32_t(cmp); c.b = uint32_t(w);
  }
  void NimbusSetStencilState(const wgpu::StencilFaceState* f, const wgpu::StencilFaceState* bk, uint32_t rm, uint32_t wm) {
    if (!r) { e.NimbusSetStencilState(f, bk, rm, wm); return; }
    SubCmd& c = r->add(SK_STEN); c.a = rm; c.b = wm; r->cur->stencils.push_back(*f); r->cur->stencils.push_back(*bk);
  }
  void NimbusSetColorTargetState(uint32_t att, wgpu::ColorWriteMask m, const wgpu::BlendState* bs = nullptr) {
    if (!r) { e.NimbusSetColorTargetState(att, m, bs); return; }
    SubCmd& c = r->add(SK_CTGT); c.a = att; c.b = bs ? 1u : 0u; c.q = uint64_t(m); if (bs) r->cur->blends.push_back(*bs);
  }
  void End() { if (!r) { e.End(); return; } r->add(SK_END); open = false; }
};
// The command encoder of the open submission: Dawn's (no flag; queue-only mode) or the recorder.
struct CmdEnc {
  wgpu::CommandEncoder e; SubRec* r = nullptr;
  CmdEnc& operator=(wgpu::CommandEncoder x) { e = std::move(x); return *this; }
  PassEnc BeginRenderPass(const wgpu::RenderPassDescriptor* d) {
    PassEnc p; if (!r) { p.e = e.BeginRenderPass(d); return p; }
    if (d->colorAttachmentCount > 1 || d->nextInChain || d->occlusionQuerySet) sub_fatal("a render pass with more than one colour attachment, a chained struct or an occlusion query");
    SubPass sp; if (d->colorAttachmentCount) { sp.ca = d->colorAttachments[0]; sp.has_c = true; } if (d->depthStencilAttachment) { sp.da = *d->depthStencilAttachment; sp.has_z = true; }
    if (d->timestampWrites) { sp.tw = *d->timestampWrites; sp.has_tw = true; }
    r->add(SK_BEGIN); r->cur->passes.push_back(std::move(sp)); p.r = r; p.open = true; return p;
  }
  void CopyTextureToTexture(const wgpu::TexelCopyTextureInfo* s, const wgpu::TexelCopyTextureInfo* d, const wgpu::Extent3D* x) {
    if (!r) { e.CopyTextureToTexture(s, d, x); return; }
    r->add(SK_COPY); r->cur->copies.push_back(SubCopy{*s, *d, *x});
  }
  wgpu::ComputePassEncoder BeginComputePass(const wgpu::ComputePassDescriptor* d) { if (r) sub_fatal("BeginComputePass"); return e.BeginComputePass(d); }
  // GsGpuProf: an empty compute pass that only writes its timestamps; the query resolve and its copy
  void TimestampPass(const wgpu::PassTimestampWrites& tw) {
    if (!r) { wgpu::ComputePassDescriptor cd; cd.timestampWrites = &tw; auto p = e.BeginComputePass(&cd); p.End(); return; }
    r->fn([tw](SubCtx& x, SubPacket&) { wgpu::ComputePassDescriptor cd; cd.timestampWrites = &tw; auto p = x.encoder().BeginComputePass(&cd); p.End(); });
  }
  void ResolveQuerySet(const wgpu::QuerySet& qs, uint32_t first, uint32_t n, const wgpu::Buffer& dst, uint64_t off) {
    if (!r) { e.ResolveQuerySet(qs, first, n, dst, off); return; }
    r->fn([qs, first, n, dst, off](SubCtx& x, SubPacket&) { x.encoder().ResolveQuerySet(qs, first, n, dst, off); });
  }
  void CopyBufferToBuffer(const wgpu::Buffer& s, uint64_t so, const wgpu::Buffer& d, uint64_t dof, uint64_t size) {
    if (!r) { e.CopyBufferToBuffer(s, so, d, dof, size); return; }
    r->fn([s, so, d, dof, size](SubCtx& x, SubPacket&) { x.encoder().CopyBufferToBuffer(s, so, d, dof, size); });
  }
  wgpu::CommandBuffer Finish() { return e.Finish(); }   // the renderer thread's own encoder (no flag; queue-only mode)
};
// flush()'s queue work on the submit thread, in flush()'s order: Finish, the palette slots, the uniform and upload rings, the vertex block (Unmap,
// copy), Submit, the vertex block's MapAsync; then Dawn's events (MapAsync callbacks) are processed here, so the renderer thread need not.
inline void sub_do_flush(SubCtx& x, SubFlush& f) {
  const bool own = !f.cb;   // encoder + queue mode: the submit thread finishes its own encoder
  wgpu::CommandBuffer cb = own ? x.encoder().Finish() : std::move(f.cb);
  if (own) x.enc = nullptr;   // finished: the next command makes a new encoder
  for (auto& s : f.pal) x.queue.WriteBuffer(x.pal, uint64_t(s.first) * 1024, s.second.data(), 1024);
  Ring::sub_write(x.queue, x.ubuf, f.u_at, f.u); Ring::sub_write(x.queue, x.ring, f.r_at, f.r);
  if (x.ibuf) Ring::sub_write(x.queue, x.ibuf, f.ix_at, f.ix);
  wgpu::CommandBuffer cbs[2]; uint32_t ncb = 0;
  if (f.vb) { f.vb->b.Unmap(); wgpu::CommandEncoder ce = x.dev.CreateCommandEncoder(); ce.CopyBufferToBuffer(f.vb->b, 0, x.vbuf, f.v_at, f.v_size); cbs[ncb++] = ce.Finish(); }
  cbs[ncb++] = cb;
  x.queue.Submit(ncb, cbs);
  if (f.vb) {
    std::shared_ptr<VBlock> b = std::move(f.vb);
    b->b.MapAsync(wgpu::MapMode::Write, 0, kVStage, wgpu::CallbackMode::AllowSpontaneous, [b](wgpu::MapAsyncStatus s, wgpu::StringView) { if (s == wgpu::MapAsyncStatus::Success) { b->p = static_cast<uint8_t*>(b->b.GetMappedRange(0, kVStage)); b->state.store(0); } else b->state.store(2); });
  }
  x.inst.ProcessEvents();
}
inline void sub_replay(SubCtx& x, SubPacket& k) {
  size_t ip = 0, ib = 0, iu = 0, ia = 0, io = 0, ic = 0, is = 0, il = 0, ifn = 0;
  for (const SubCmd& c : k.c) switch (c.k) {
    case SK_PIPE: x.pass.SetPipeline(k.pipes[ip++]); break;
    case SK_BG: x.pass.SetBindGroup(c.a, k.bgs[ib++]); break;
    case SK_BGD: { const uint32_t off = c.b; x.pass.SetBindGroup(c.a, k.bgs[ib++], 1, &off); break; }
    case SK_VB: x.pass.SetVertexBuffer(c.a, k.bufs[iu++], uint64_t(c.b) | uint64_t(c.c) << 32, c.q); break;
    case SK_DRAW: x.pass.Draw(c.a, c.b, c.c, c.d); break;
    case SK_IB: x.pass.SetIndexBuffer(k.bufs[iu++], wgpu::IndexFormat::Uint32, 0, c.q); break;
    case SK_DRAWI: x.pass.DrawIndexed(c.a, 1, c.b, 0, 0); break;
    case SK_SCIS: x.pass.SetScissorRect(c.a, c.b, c.c, c.d); break;
    case SK_BLEND: x.pass.SetBlendConstant(&k.colors[io++]); break;
    case SK_SREF: x.pass.SetStencilReference(c.a); break;
    case SK_DEPTH: x.pass.NimbusSetDepthState(wgpu::CompareFunction(c.a), wgpu::OptionalBool(c.b)); break;
    case SK_STEN: { const wgpu::StencilFaceState& f = k.stencils[is], &bk = k.stencils[is + 1]; is += 2; x.pass.NimbusSetStencilState(&f, &bk, c.a, c.b); break; }
    case SK_CTGT: x.pass.NimbusSetColorTargetState(c.a, wgpu::ColorWriteMask(c.q), c.b ? &k.blends[il++] : nullptr); break;
    case SK_END: x.pass.End(); x.pass = nullptr; break;
    case SK_BEGIN: {
      const SubPass& sp = k.passes[ia++]; wgpu::RenderPassDescriptor rp; rp.colorAttachmentCount = sp.has_c ? 1 : 0; rp.colorAttachments = sp.has_c ? &sp.ca : nullptr;
      rp.depthStencilAttachment = sp.has_z ? &sp.da : nullptr; rp.timestampWrites = sp.has_tw ? &sp.tw : nullptr;
      x.pass = x.encoder().BeginRenderPass(&rp); break; }
    case SK_COPY: { const SubCopy& cp = k.copies[ic++]; x.encoder().CopyTextureToTexture(&cp.src, &cp.dst, &cp.ext); break; }
    case SK_FN: k.fns[ifn++](x, k); break;
    case SK_FLUSH: sub_do_flush(x, k.fl); break;
    default: sub_fatal("an unknown recorded command");
  }
}

struct Target {
  int32_t id = 0; bool depth = false; uint32_t bp = 0, fbw = 64, psm = 0, w = 64, h = 32; unsigned scale = 1; int32_t drawn_y1 = -1;   /* 2.2: the lowest row any draw has reached on this target (clear by load op, see clear_ok) */
  wgpu::Texture tex, snap, date_tex; wgpu::TextureView view, snap_view, bview, date_view;   // bview: binding view (depth aspect only for depth+stencil targets)
  bool loaded = false; uint64_t used_frame = 0;
  uint64_t wseq = 0;   // 2.2 (kGs21DepthAlias): the draw sequence number of the last draw into this target (colour or depth)
  // GS run 5 lever 4096: snapshot validity for feedback reads: snap holds the target's content inside snap_box as of the last copy, and
  // nothing drawn since (dirty, conservative: marked at draw() time) touched it
  bool snap_ok = false, dirty_any = false; Box snap_box{0, 0, -1, -1}, dirty{0, 0, -1, -1};
  uint64_t m_read = 0; wgpu::Texture spare; wgpu::TextureView spare_view;   // 2.1 HOIST (Impl::hoist_*): the draw that last sampled it from the frame target's pass; its second texture
};

struct TexEntry { wgpu::Texture tex; wgpu::TextureView view; uint32_t w = 0, h = 0; int max_alpha = 255, min_alpha = 0; std::vector<uint8_t> acell;   /* 2.2 (kGs21NativeRows): the largest alpha of every 8x8-texel cell, when max_alpha > 0x80 */ uint64_t used = 0; bool indexed = false; bool mips = false; wgpu::TextureView full, lvl0; int const_alpha = -1;   /* 2.2: a preloaded pack texture whose baked alpha is one value: drawn with exactly that alpha (hd_tint) */ bool pre = false;   /* 2.2 (PARITY 3.8): a preloaded pack texture: the pack stock owns it, a cache only names it */ };   // mips (2.1 HD MIPS): the texture has its whole level chain; full / lvl0: its two views (view is lvl0 until the smaller levels are uploaded)

// direct core: what the console side announced (uploads) and what each texture record resolved to
struct UpEntry { NimbusGsUpload h; std::vector<uint8_t> data; };
inline const uint16_t kZeroClut[512] = {};
// Protocol 3 (BT3): a palette the console side named. It arrives once and stays here, with its hashes, until the name's epoch ends.
struct ResClut { uint64_t name = 0; uint16_t hw[512] = {}, base[512] = {}; uint64_t h_hw = 0, h_base = 0; bool has_base = false, hw_hashed = false, base_hashed = false; };
struct TexRec { NimbusGsTexture t; const uint16_t* hw = kZeroClut; bool has_hw = false; NimbusGsTexSrc src{}; bool has_src = false; const uint16_t* base_hw = nullptr; ResClut* res = nullptr; };   // hw points into the frame's blob; base_hw (2.1, NGS_TEX_BASE): the palette as uploaded
template <class T> struct Gen {   // record ids are per frame and a frame names only records it carries: a table reused every frame, no allocation per record
  struct E { uint32_t id = 0, gen = 0; T v{}; };
  std::vector<E> t = std::vector<E>(size_t(1) << 12); uint32_t g = 1, used = 0;
  T* find(uint32_t id) { const uint32_t m = uint32_t(t.size()) - 1u; for (uint32_t i = id & m;; i = (i + 1u) & m) { E& e = t[i]; if (e.gen != g) return nullptr; if (e.id == id) return &e.v; } }
  T& put(uint32_t id) {
    if ((size_t(used) + 1u) * 2u > t.size()) { std::vector<E> o(t.size() * 2u); o.swap(t); const uint32_t m = uint32_t(t.size()) - 1u; for (E& e : o) if (e.gen == g) { uint32_t i = e.id & m; while (t[i].gen == g) i = (i + 1u) & m; t[i] = e; } }
    const uint32_t m = uint32_t(t.size()) - 1u;
    for (uint32_t i = id & m;; i = (i + 1u) & m) { E& e = t[i]; if (e.gen != g) { e.gen = g; e.id = id; used++; return e.v; } if (e.id == id) return e.v; }
  }
  void next_frame() { g++; used = 0; }
  void clear() { next_frame(); }
};
inline uint32_t expand16(uint32_t v, const Texa& ta) {
  const uint32_t r = (v & 31u) << 3, g = ((v >> 5) & 31u) << 3, b = ((v >> 10) & 31u) << 3;
  const uint32_t a = (v & 0x8000u) ? ta.ta1 : ((ta.aem && (v & 0x7FFFu) == 0) ? 0u : ta.ta0);
  return r | g << 8 | b << 16 | a << 24;
}
wgpu::BlendFactor to_factor(uint32_t f) {
  switch (f) {
    case F_ZERO: return wgpu::BlendFactor::Zero; case F_ONE: return wgpu::BlendFactor::One; case F_SRCA: return wgpu::BlendFactor::SrcAlpha;
    case F_INV_SRCA: return wgpu::BlendFactor::OneMinusSrcAlpha; case F_CONST: return wgpu::BlendFactor::Constant; default: return wgpu::BlendFactor::OneMinusConstant;
  }
}

// The pass key bits (K_*), the shader variants, the boot pipeline set and its rule mapping: gscore/gs_boot.hpp (AOT precompile, plan step 4).

// GS run 3: SAGAS_GPU_PROF=1 per-pass GPU timestamps for the PS2 path (self-contained, the FIX17 gecore pattern: aurora's gpu_prof is one global
// frame state shared with the present thread). Off (env unset or no TimestampQuery feature) = nothing is created, no pass gets timestampWrites
// and the frame is encoded exactly as before. On: draw passes are also split by category (ff/rmw x texture kind) so each category is timed.
// Report every 600 frames: "[gpu-ps2] N frames timed, X ms GPU per frame (span Y): | category avg ms (x passes/frame) ..."; frames >= 14 ms are
// listed with their passes >= 0.5 ms. "span" = first to last timestamp of the frame (includes copies/barriers between passes: "outside").
struct GsGpuProf {
  static constexpr uint32_t kMax = 2000;   // passes per frame (2 timestamps each) + the frame span pair
  struct Slot { wgpu::Buffer readback; std::vector<std::string> names; uint32_t n = 0; uint64_t frame = 0; std::atomic<int> state{0}; };
  bool on = false, open = false; wgpu::QuerySet qs; wgpu::Buffer resolve; Slot slots[4]; unsigned cur = 0; std::deque<wgpu::PassTimestampWrites> tws;
  std::mutex m; std::unordered_map<std::string, std::pair<double, uint64_t>> acc; uint64_t frames = 0, last_report = 0; double total_ms = 0, span_ms = 0;
  std::vector<double> frame_ms;   // for the 1% low
  void init(const wgpu::Device& dev) {
    const char* e = NIMBUS_DEVENV("SAGAS_GPU_PROF"); if (!e || !e[0] || e[0] == '0') return;
    if (!dev.HasFeature(wgpu::FeatureName::TimestampQuery)) { std::fprintf(stderr, "[gpu-ps2] SAGAS_GPU_PROF set but the device has no TimestampQuery: off\n"); return; }
    wgpu::QuerySetDescriptor qd; qd.label = "PS2 GS prof"; qd.type = wgpu::QueryType::Timestamp; qd.count = (kMax + 1) * 2; qs = dev.CreateQuerySet(&qd);
    wgpu::BufferDescriptor rd; rd.label = "PS2 GS prof resolve"; rd.usage = wgpu::BufferUsage::QueryResolve | wgpu::BufferUsage::CopySrc; rd.size = (kMax + 1) * 16; resolve = dev.CreateBuffer(&rd);
    wgpu::BufferDescriptor bd; bd.label = "PS2 GS prof readback"; bd.usage = wgpu::BufferUsage::MapRead | wgpu::BufferUsage::CopyDst; bd.size = (kMax + 1) * 16;
    for (auto& sl : slots) sl.readback = dev.CreateBuffer(&bd);
    on = true; std::fprintf(stderr, "[gpu-ps2] SAGAS_GPU_PROF: per-pass timestamps on (%u passes per frame max)\n", kMax);
  }
  SubRec* sub = nullptr;   // 2.1 (kGs21SubmitThread): after_submit's MapAsync is recorded (it must follow the submit on the submit thread)
  // frame span: an empty compute pass at the start (begin index 2*kMax) and one at the end (2*kMax+1)
  void begin_frame(CmdEnc& enc, uint64_t frame) {
    if (!on || open) return; Slot& sl = slots[cur]; if (sl.state.load()) return;
    sl.names.clear(); sl.n = 0; sl.frame = frame; tws.clear(); open = true;
    wgpu::PassTimestampWrites tw; tw.querySet = qs; tw.beginningOfPassWriteIndex = kMax * 2; tw.endOfPassWriteIndex = wgpu::kQuerySetIndexUndefined;
    enc.TimestampPass(tw);
  }
  const wgpu::PassTimestampWrites* pass(const std::string& name) {
    if (!open) return nullptr; Slot& sl = slots[cur]; if (sl.n >= kMax) return nullptr;
    wgpu::PassTimestampWrites tw; tw.querySet = qs; tw.beginningOfPassWriteIndex = sl.n * 2; tw.endOfPassWriteIndex = sl.n * 2 + 1;
    static const bool ordinal = NIMBUS_DEVENV("GSCORE_GPU_PROF_ORDINAL") != nullptr;   // 2.2 dev (with SAGAS_GPU_PROF=2): names every natural pass by its place in the frame
    if (ordinal) { char b[16]; std::snprintf(b, sizeof b, "p%02u ", sl.n); tws.push_back(tw); sl.names.push_back(b + name); sl.n++; return &tws.back(); }
    tws.push_back(tw); sl.names.push_back(name); sl.n++; return &tws.back();
  }
  bool end_frame(CmdEnc& enc) {
    if (!open) return false; open = false; Slot& sl = slots[cur];
    wgpu::PassTimestampWrites tw; tw.querySet = qs; tw.beginningOfPassWriteIndex = wgpu::kQuerySetIndexUndefined; tw.endOfPassWriteIndex = kMax * 2 + 1;
    enc.TimestampPass(tw);
    if (sl.n) enc.ResolveQuerySet(qs, 0, sl.n * 2, resolve, 0);
    enc.ResolveQuerySet(qs, kMax * 2, 2, resolve, kMax * 16);
    enc.CopyBufferToBuffer(resolve, 0, sl.readback, 0, (kMax + 1) * 16); sl.state.store(1); return true;
  }
  void after_submit() {
    Slot& sl = slots[cur]; if (sl.state.load() != 1) return;
    if (sub) { sub->fn([this, sp = &sl](SubCtx&, SubPacket&) { map_slot(sp); }); cur = (cur + 1) % 4; return; }   // 2.1: on the submit thread, after the submit
    map_slot(&sl); cur = (cur + 1) % 4;
  }
  void map_slot(Slot* sp) {
    sp->readback.MapAsync(wgpu::MapMode::Read, 0, (kMax + 1) * 16, wgpu::CallbackMode::AllowSpontaneous, [this, sp](wgpu::MapAsyncStatus st, wgpu::StringView) {
      if (st == wgpu::MapAsyncStatus::Success) {
        const uint64_t* t = static_cast<const uint64_t*>(sp->readback.GetConstMappedRange(0, (kMax + 1) * 16)); double tot = 0; std::string txt;
        std::lock_guard<std::mutex> lk(m);
        std::unordered_map<std::string, std::pair<double, uint64_t>> fr;
        for (uint32_t i = 0; i < sp->n; i++) { const double ms = t[i * 2 + 1] > t[i * 2] ? double(t[i * 2 + 1] - t[i * 2]) / 1e6 : 0; auto& a = acc[sp->names[i]]; a.first += ms; a.second++; tot += ms; auto& b = fr[sp->names[i]]; b.first += ms; b.second++; }
        const double span = t[kMax * 2 + 1] > t[kMax * 2] ? double(t[kMax * 2 + 1] - t[kMax * 2]) / 1e6 : tot;
        frames++; total_ms += tot; span_ms += span; frame_ms.push_back(span);
        static const double spike = [] { const char* e = NIMBUS_DEVENV("GSCORE_GPU_PROF_SPIKE_MS"); return e && std::atof(e) > 0 ? std::atof(e) : 14.0; }();   // 2.2 dev: the per-frame line's threshold (default 14 ms as before)
        if (span >= spike) { for (auto& x : fr) if (x.second.first >= 0.5) { char b[128]; std::snprintf(b, sizeof b, " [%s %.1f x%llu]", x.first.c_str(), x.second.first, (unsigned long long)x.second.second); txt += b; }
          std::fprintf(stderr, "[gpu-ps2] frame %llu %.1f ms (passes %.1f):%s\n", (unsigned long long)sp->frame, span, tot, txt.c_str()); }
        if (frames - last_report >= 600) { last_report = frames; report_locked(); }
        sp->readback.Unmap();
      }
      sp->state.store(0); });
  }
  void report_locked() {
    std::vector<std::pair<std::string, std::pair<double, uint64_t>>> v(acc.begin(), acc.end()); std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second.first > b.second.first; });
    std::vector<double> s = frame_ms; std::sort(s.begin(), s.end()); const double p99 = s.empty() ? 0 : s[std::min(s.size() - 1, s.size() * 99 / 100)];
    std::fprintf(stderr, "[gpu-ps2] %llu frames timed, %.2f ms GPU per frame in passes, span %.2f ms (outside passes %.2f), p99 span %.2f ms:", (unsigned long long)frames,
                 total_ms / double(frames), span_ms / double(frames), (span_ms - total_ms) / double(frames), p99);
    for (size_t i = 0; i < v.size() && i < 16; i++) std::fprintf(stderr, " | %s %.2f ms (x%.2f)", v[i].first.c_str(), v[i].second.first / double(frames), double(v[i].second.second) / double(frames));
    std::fprintf(stderr, "\n");
  }
  void report() { if (!on) return; std::lock_guard<std::mutex> lk(m); if (frames) report_locked(); }
};

}  // namespace

struct GsHw::Impl {
  wgpu::Device dev; wgpu::Queue queue; wgpu::Instance inst;
  GsHwStats st; GsGpuProf gp; const bool gp_natural = [] { const char* e = NIMBUS_DEVENV("SAGAS_GPU_PROF"); return e && e[0] == '2'; }(); std::string pass_cat;   // GS run 3: SAGAS_GPU_PROF
  // dev (2.1): GSCORE_PROF_SIG=1 adds the GS state of a pass's first draw (frame block, texture block / PSM, ALPHA) to its SAGAS_GPU_PROF name
  const bool prof_sig = NIMBUS_DEVENV("GSCORE_PROF_SIG") != nullptr; std::string pass_sig;
  unsigned scale = 1, want_scale = 1; bool exact = false; unsigned tier = 0; GsTextureResolver resolver = nullptr; void* resolver_user = nullptr;
  GsAiUpscaler ai{};
  struct AiEntry { wgpu::Texture tex; wgpu::TextureView view; uint32_t w = 0, h = 0; uint64_t used = 0; int const_alpha = -1; bool half_alpha = false; };
  struct AiPendingMeta { uint32_t w = 0, h = 0; int const_alpha = -1; bool half_alpha = false; uint64_t queued_frame = 0; };
  struct AiSlotHist { uint64_t frame = 0, last_key = 0, stream_until = 0; uint32_t streak = 0; };
  std::unordered_map<uint64_t, AiEntry> aicache;
  std::unordered_map<uint64_t, AiPendingMeta> ai_pending;
  std::unordered_map<uint64_t, AiSlotHist> ai_slot_hist;
  uint32_t ai_enqueues_this_frame = 0;
  static uint32_t ps2_psm_to_format_id(uint8_t psm) {
    switch (psm) {
      case PSMCT32:
      case PSMCT24: return 0;   // rgba8_direct
      case PSMCT16:
      case PSMCT16S: return 8;  // ps2_ct16
      case PSMT8:
      case PSMT8H: return 7;    // ps2_t8
      case PSMT4:
      case PSMT4HL:
      case PSMT4HH: return 6;   // ps2_t4
      default: return 18;
    }
  }
  void clear_ai_cache_impl() {
    if (!aicache.empty() || !ai_pending.empty() || !ai_slot_hist.empty()) {
      aicache.clear();
      ai_pending.clear();
      ai_slot_hist.clear();
      upload_selections.next_frame();
      bg1_clear();
    }
    if (ai.cancel) ai.cancel(ai.user);
  }
  void drain_ai_completed() {
    if (ai.mode == 0u || !ai.poll || pre_on || (resolver != nullptr && tier > 0u) || exact) return;
    if (!ai_pending.empty() && (frame_no % 60u) == 0u) {
      for (auto it = ai_pending.begin(); it != ai_pending.end();) {
        if (frame_no > it->second.queued_frame && (frame_no - it->second.queued_frame) > 600u) it = ai_pending.erase(it);
        else ++it;
      }
    }
    const uint32_t max_uploads = ai.upload_budget ? ai.upload_budget : 2u;
    const uint64_t max_bytes = ai.upload_bytes_budget ? ai.upload_bytes_budget : (4ull << 20);
    uint32_t uploaded = 0;
    uint64_t bytes = 0;
    while (uploaded < max_uploads && bytes < max_bytes) {
      uint64_t out_key = 0;
      uint32_t out_w = 0, out_h = 0;
      std::vector<uint8_t> rgba;
      if (!ai.poll(ai.user, ai.mode, &out_key, &out_w, &out_h, &rgba)) break;
      auto pit = ai_pending.find(out_key);
      if (pit == ai_pending.end()) continue;
      const AiPendingMeta meta = pit->second;
      ai_pending.erase(pit);
      if (out_w != meta.w * 4u || out_h != meta.h * 4u || rgba.size() != size_t(out_w) * out_h * 4u) continue;
      if (out_w > max_dim || out_h > max_dim) continue;
      AiEntry ae;
      ae.w = out_w;
      ae.h = out_h;
      ae.used = frame_no;
      ae.const_alpha = meta.const_alpha;
      ae.half_alpha = meta.half_alpha;
      ae.tex = texture(ae.w, ae.h, wgpu::TextureFormat::RGBA8Unorm,
                       wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst,
                       "gscore AI 4x texture");
      ae.view = ae.tex.CreateView();
      upload_texture(ae.tex, rgba.data(), ae.w, ae.h, 4);
      aicache[out_key] = std::move(ae);
      ++uploaded;
      bytes += rgba.size();
    }
    if (uploaded > 0u) upload_selections.next_frame();
  }
  uint32_t max_dim = 8192;

  // GPU objects created once (the >1 MB ones: LM 4 MB, rings, palette 1 MB, readback 4 MB)
  wgpu::ShaderModule m_draw, m_pres;
  wgpu::Buffer pal;
  Ring ubuf, vbuf, ring, ibuf;
  std::vector<std::pair<uint32_t, std::array<uint16_t, 512>>> pal_stage;   // CPU CLUT slots, written before the submit
  wgpu::BindGroupLayout bgl0, bgl1; wgpu::PipelineLayout draw_layout; wgpu::BindGroup bg0;
  wgpu::Texture dummy_u, dummy_f, dummy_d; wgpu::TextureView dummy_u_view, dummy_f_view, dummy_d_view; wgpu::Sampler smp_nearest, smp_linear_clamp, smp_linear_repeat, smp_hd_clamp, smp_hd_repeat;
  wgpu::RenderPipeline p_present_tgt, p_fill;
  wgpu::RenderPipeline p_outline;   // 2.1 (kGs21Outline): BT3's native outline (fs_outline), made with the boot set
  wgpu::RenderPipeline p_d2c; bool tri22 = false;   /* 2.2 (kGs21NativeRows): BT3's compact triangle rows for another game, with fog */ bool work_nodepth22 = false;   /* 2.2 (kGs21NativeRows): a work-target pass (shadow buffer, glow chain) whose draws neither test nor write depth has no depth attachment: SLES55605 leaves ZBUF set and ZTST ALWAYS + ZMSK on its 256 / 128 / 64 copies, and every such pass loaded and stored a depth texture of its own. With the same look-ahead as the frame target's (next_depth_target). GSCORE_UN5_WORKDEPTH=1: attached, as before (dev) */ bool alias21 = false; uint64_t wseq_ctr = 0, d2c_n = 0, ztex_n = 0;   // 2.2 (kGs21DepthAlias): fs_depth_from_colour, made with the boot set
  wgpu::RenderPipeline p_fog;   // 2.1 (kGs21Fog): BT3's native depth tone (fs_fog), made with the boot set
  // With fog_draw disabled, the table step,
  // the half-size copy into the work page and the composite are all left out (a stage without the feature draws none of them, so nothing later
  // reads what they leave); above 1x the composite laid a half-size picture over everything far away
  bool fog_draw = false; uint64_t fog_dropped = 0;
  bool fog_have = false; uint8_t fog_tab[256] = {}; uint64_t fog_native = 0, fog_skipped = 0, fog_miss = 0;   // the table pass seen this frame (its alpha bytes); counts
  bool dbg_pass_open = false; uint32_t dbg_pass_draws = 0;   // 2.1 dev (GSCORE_DBG_PASSES)
  bool ol_active = false; uint64_t ol_native = 0, ol_skipped = 0, ol_noid = 0;   // the game's outline sequence is under way this frame; counts
  // GS run 4: depth targets carry an 8-bit stencil (Depth32FloatStencil8, optional feature) = alpha MSB of the colour target during a DATE run
  bool has_dual = false; wgpu::ShaderModule m_draw_ds;   // GS run 4: single-pass alpha
  bool has_ds8 = false; wgpu::TextureFormat zfmt = wgpu::TextureFormat::Depth32Float; wgpu::ShaderModule m_fill;

  // frame encoding (2.1: CmdEnc / PassEnc are Dawn's encoders, or the recorder of kGs21SubmitThread; see SubCmd)
  CmdEnc enc; PassEnc pass; Target* pass_c = nullptr; Target* pass_z = nullptr;
  uint64_t frame_no = 0;

  // 2.1 (kGs21SubmitThread; see SubCmd): mode 0 off (everything on this thread: Infinite World, Super DBZ, GSCORE_SUBMIT_THREAD=0), 1 the queue calls
  // only on the submit thread (dev: GSCORE_SUBMIT_THREAD=1, the brief's form, kept to measure Dawn's lock), 2 the encoder and queue calls (the default
  // with the flag). Fixed at construction.
  int sub_mode = 0; bool sub_on = false, sub_rec = false, sub_frame_end = false;
  SubRec sub_r; SubCtx sub_ctx; GsSubmitExec sub_exec{}; std::shared_ptr<SubSync> sub_sync = std::make_shared<SubSync>();
  std::vector<std::unique_ptr<SubPacket>> sub_all; std::mutex sub_free_m; std::vector<SubPacket*> sub_free;   // packets: made here, recycled by the submit thread
  uint64_t sub_handed = 0, sub_frames = 0, sub_wait_n = 0, sub_wait_ns = 0, sub_drains = 0, sub_drain_ns = 0, sub_report_frames = 0, sub_report_busy = 0, sub_report_handed = 0;
  unsigned sub_ahead = 2; uint64_t sub_stress_us = 0;
  static constexpr uint64_t kSubMaxPackets = 64;
  SubPacket* sub_packet() {
    { std::lock_guard<std::mutex> lk(sub_free_m); if (!sub_free.empty()) { SubPacket* k = sub_free.back(); sub_free.pop_back(); return k; } }
    sub_all.push_back(std::make_unique<SubPacket>()); return sub_all.back().get();
  }
  static uint64_t ns_now() { return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()); }
  // waits until the counter reaches `target` (the submit thread notifies after every packet)
  static void sub_wait_for(std::atomic<uint64_t>& a, uint64_t target) { for (uint64_t v = a.load(); v < target; v = a.load()) a.wait(v); }
  // The open packet goes to the submit thread (or is replayed here when there is none). The closure owns a reference to SubSync, the last thing it
  // touches, so ~Impl may run as soon as the count says the packet is done.
  void sub_handoff() {
    SubPacket* k = sub_r.cur;
    if (k->c.empty()) return;
    k->frame_end = sub_frame_end; sub_frame_end = false;
    sub_r.cur = sub_packet();
    sub_handed++; if (k->frame_end) sub_frames++;
    if (sub_handed > kSubMaxPackets && sub_sync->done.load() < sub_handed - kSubMaxPackets) {   // bound: packets in flight
      const uint64_t t0 = ns_now(); sub_wait_for(sub_sync->done, sub_handed - kSubMaxPackets); sub_wait_n++; sub_wait_ns += ns_now() - t0; }
    auto run = [this, k, sync = sub_sync, stress = sub_stress_us] {
      if (stress) std::this_thread::sleep_for(std::chrono::microseconds(stress));   // GSCORE_SUBMIT_STRESS (dev): a widened window
      const uint64_t t0 = ns_now();
      sub_replay(sub_ctx, *k);
      const bool fe = k->frame_end; k->clear();
      { std::lock_guard<std::mutex> lk(sub_free_m); sub_free.push_back(k); }
      sync->busy_ns.fetch_add(ns_now() - t0);
      if (fe) { sync->frames_done.fetch_add(1); sync->frames_done.notify_all(); }
      sync->done.fetch_add(1); sync->done.notify_all();   // (from here on only `sync`, which this closure owns)
    };
    if (sub_exec.enqueue) sub_exec.enqueue(sub_exec.user, std::move(run)); else run();
  }
  // Everything recorded so far is handed to Dawn when this returns (before any wait on GPU results; ~Impl; reset).
  void sub_drain() {
    if (!sub_on) return;
    sub_handoff();
    if (sub_sync->done.load() >= sub_handed) return;
    const uint64_t t0 = ns_now(); sub_wait_for(sub_sync->done, sub_handed); sub_drains++; sub_drain_ns += ns_now() - t0;
  }
  // back-pressure, at the end of every presented frame: at most sub_ahead frames recorded and not yet submitted (GSCORE_SUBMIT_AHEAD)
  void sub_bound() {
    if (sub_frames <= sub_ahead || sub_sync->frames_done.load() >= sub_frames - sub_ahead) return;
    const uint64_t t0 = ns_now(); sub_wait_for(sub_sync->frames_done, sub_frames - sub_ahead); sub_wait_n++; sub_wait_ns += ns_now() - t0;
  }
  void sub_report() {   // every 600 presented frames
    if (sub_frames - sub_report_frames < 600) return;
    const uint64_t busy = sub_sync->busy_ns.load(); const double nf = double(sub_frames - sub_report_frames);
    std::fprintf(stderr, "[gscore] submit thread (%s, %s): last %.0f frames: %.1f packets per frame, submit thread busy %.2f ms per frame | renderer waited: %llu times %.1f ms (frames ahead > %u, packets > %llu), %llu drains %.1f ms (in all)\n",
                 sub_rec ? "encoder + queue calls" : "queue calls only", sub_exec.enqueue ? "aurora's render worker" : "inline", nf, double(sub_handed - sub_report_handed) / nf, double(busy - sub_report_busy) / 1e6 / nf,
                 (unsigned long long)sub_wait_n, double(sub_wait_ns) / 1e6, sub_ahead, (unsigned long long)kSubMaxPackets, (unsigned long long)sub_drains, double(sub_drain_ns) / 1e6);
    sub_report_frames = sub_frames; sub_report_busy = busy; sub_report_handed = sub_handed;
  }
  // flush() with the flag: the renderer thread closes the submission exactly as flush() does (palette slots, ring bases, the vertex block) and records
  // the queue work as SK_FLUSH (sub_do_flush makes the calls on the submit thread); the packet then goes to the submit thread.
  void sub_flush() {
    SubFlush& f = sub_r.cur->fl;
    if (!sub_rec) f.cb = enc.Finish();   // queue-only mode: this thread's own encoder
    f.pal.swap(pal_stage); pal_stage.clear();
    pal_used_since_flush = 0; submit_id++; slot_used[pal_cur] = submit_id;
    ubuf.sub_take(f.u, &f.u_at); ring.sub_take(f.r, &f.r_at); if (rows21) ibuf.sub_take(f.ix, &f.ix_at); ucache.clear(); last_u_off = ~0ull;
    if (vcur && !vbuf.stage.empty()) {   // the vertices the draws wrote into mapped memory go to the vertex buffer first in this submission
      uint64_t csize = (uint64_t(vbuf.stage.size()) + 4095u) & ~uint64_t(4095u); if (vbuf.base + csize > vbuf.cap || csize > kVStage) csize = vbuf.stage.size();
      for (auto& q : vpool) if (q.get() == vcur) f.vb = q;
      f.v_at = vbuf.base; f.v_size = csize; vcur->p = nullptr;   // this thread writes it no more; the submit thread unmaps it
      vbuf.base += vbuf.stage.size(); vbuf.stage.clear(); if (vbuf.base + (1u << 20) > vbuf.cap) vbuf.base = 0;
    } else { vbuf.stage.clear(); }
    sub_r.add(SK_FLUSH); st.submits++;
    if (f.vb) { f.vb->state.store(1); vcur = nullptr; vbuf.ext = nullptr; }   // free again only through its MapAsync callback
    if (!sub_rec) enc = dev.CreateCommandEncoder();
    sub_handoff();
  }
  // queue.WriteTexture of `bytes` bytes at `at` in the open packet's arena (rows of `row` bytes; w x h texels at org), made on the submit thread
  void sub_write_texture(const wgpu::Texture& tex, wgpu::Origin3D org, size_t at, size_t bytes, uint32_t row, uint32_t w, uint32_t h, uint32_t level = 0) {
    sub_r.fn([tex, org, at, bytes, row, w, h, level](SubCtx& x, SubPacket& k) {
      wgpu::TexelCopyTextureInfo dst{}; dst.texture = tex; dst.origin = org; dst.mipLevel = level;
      wgpu::TexelCopyBufferLayout lay{}; lay.bytesPerRow = row; lay.rowsPerImage = h;
      wgpu::Extent3D e{w, h, 1};
      x.queue.WriteTexture(&dst, k.bytes.data() + at, bytes, &lay, &e); });
  }

  // targets + textures
  std::vector<std::unique_ptr<Target>> targets; int32_t next_tid = 1;
  std::unordered_map<uint64_t, TexEntry> tcache;
  // 2.1 2026-11-13 TEXTURE STOCK (dips on ki effects and character switches, worse with the HD pack; RP5 measurement of that day: of 694 ms
  // spent on new textures in one fight, 691 ms were dev.CreateTexture, 21..37 ms for a 32 x 32 texture). With the submit thread (kGs21SubmitThread,
  // mode 2) every other Dawn call of a frame is made on that thread; a texture CREATED on the renderer thread waits inside Dawn / the driver until
  // the submit thread is through with the frame it is replaying: about one frame period, in every frame that makes a texture. So the renderer
  // thread no longer creates sampled textures: it takes one of the right size from a stock that the submit thread fills (a closure in the packet,
  // tpool_ask), and the textures of entries the caches drop go back into it. A size the stock does not have yet is still created here (once: the
  // refill is asked for at the same time). An HD texture waits for its stock texture instead (it is late by a frame; HD loads are asynchronous anyway).
  // GSCORE_BT3_TEX_STOCK=0: off.
  struct PoolTex { wgpu::Texture tex; wgpu::TextureView view; uint64_t freed = 0; wgpu::TextureView lvl0; };   // lvl0 (the chained kind): a view of level 0 alone
  struct TexPool { std::mutex m; std::unordered_map<uint64_t, std::vector<PoolTex>> ready; std::unordered_map<uint64_t, uint32_t> coming; uint64_t made = 0; };
  std::shared_ptr<TexPool> tpool = std::make_shared<TexPool>(); bool tpool_on = false; uint64_t tpool_hits = 0, tpool_misses = 0, tpool_recycled = 0, tpool_hd_waited = 0;
  static uint64_t tpool_key(uint32_t w, uint32_t h, bool mips = false) { return uint64_t(w) | uint64_t(h) << 32 | uint64_t(mips) << 63; }
  static uint32_t mip_levels(uint32_t w, uint32_t h) { uint32_t n = 1; for (uint32_t m = std::max(w, h); m > 1; m >>= 1) n++; return n; }
  void tpool_ask(uint32_t w, uint32_t h, uint32_t n, bool mips = false) {   // n more of that size, made by the submit thread when it replays this packet
    if (!tpool_on || !n) return; const uint64_t k = tpool_key(w, h, mips);
    { std::lock_guard<std::mutex> lk(tpool->m); tpool->coming[k] += n; }
    sub_r.fn([pool = tpool, w, h, n, k, mips](SubCtx& x, SubPacket&) {
      std::vector<PoolTex> made; made.reserve(n);
      for (uint32_t i = 0; i < n; i++) { wgpu::TextureDescriptor td; td.size = {w, h, 1}; td.format = wgpu::TextureFormat::RGBA8Unorm; td.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst; td.label = "gscore texture (stock)"; if (mips) td.mipLevelCount = mip_levels(w, h);
        PoolTex q; q.tex = x.dev.CreateTexture(&td); q.view = q.tex.CreateView();
        if (mips) { wgpu::TextureViewDescriptor vd; vd.baseMipLevel = 0; vd.mipLevelCount = 1; q.lvl0 = q.tex.CreateView(&vd); }
        made.push_back(std::move(q)); }
      std::lock_guard<std::mutex> lk(pool->m); auto& v = pool->ready[k]; for (auto& q : made) v.push_back(std::move(q)); pool->coming[k] -= n; pool->made += n; });
  }
  bool tpool_take(uint32_t w, uint32_t h, wgpu::Texture* t, wgpu::TextureView* v, uint32_t keep, bool mips = false, wgpu::TextureView* v0 = nullptr) {   // keep: how many of that size to have ready or coming afterwards (0: none asked for here)
    if (!tpool_on) return false; const uint64_t k = tpool_key(w, h, mips); bool got = false; size_t left = 0;
    { std::lock_guard<std::mutex> lk(tpool->m); auto& vec = tpool->ready[k];
      for (size_t i = 0; i < vec.size(); i++) if (vec[i].freed + 2 <= frame_no) { *t = std::move(vec[i].tex); *v = std::move(vec[i].view); if (v0) *v0 = std::move(vec[i].lvl0); vec.erase(vec.begin() + ptrdiff_t(i)); got = true; break; }   // (one dropped by a cache: not in the frame it was dropped in, a draw recorded there may still sample it)
      left = vec.size() + tpool->coming[k]; }
    if (left < keep) tpool_ask(w, h, keep - uint32_t(left), mips);
    if (got) tpool_hits++; else tpool_misses++; return got;
  }
  void tpool_give(TexEntry& e) {   // a texture a cache drops
    if (e.pre) return;
    if (!tpool_on || !e.tex || !e.view || !e.w || !e.h || uint64_t(e.w) * e.h > (uint64_t(2048) << 11)) return;
    std::lock_guard<std::mutex> lk(tpool->m); auto& vec = tpool->ready[tpool_key(e.w, e.h, e.mips)]; if (vec.size() >= 48) return;
    if (e.mips && (!e.full || !e.lvl0)) return;   // a chained texture made outside the stock without both views
    vec.push_back(PoolTex{std::move(e.tex), e.mips ? std::move(e.full) : std::move(e.view), frame_no, std::move(e.lvl0)}); tpool_recycled++;
  }
  // 2.2 (the GvsG standard; the PSP renderer's ge_renderer.cpp begin_pack_preload / preload_pack_texture / drain_pack_uploads /
  // finish_pack_preload, copied): every image of the linked pack is a finished DX10 DDS (BC7 on desktops, ASTC on Android, RGBA8 for a marked
  // original-pixel exception) with all mip levels. The PS2 corrections are baked offline.
  // Upload the entire chain before the first frame to avoid work during play (no
  // decode, no fix-up, no allocation at first draw). A palette variant appends @ and the 16-digit CLUT hash to its key.
  std::unordered_map<unsigned, std::unordered_map<std::string, TexEntry>> pre; std::vector<unsigned> pre_tiers;
  bool pre_open = false, pre_on = false, pre_failed = false; uint64_t pre_local = 0, pre_total = 0, pre_images = 0, pre_levels = 0, pre_orig = 0, pre_hits = 0, pre_variant_hits = 0, pre_fallback_hits = 0, pre_misses = 0; size_t pre_batch = 0; std::string pre_error;
  void pre_failure(const std::string& why) { if (!pre_failed) { pre_error = why; std::fprintf(stderr, "[gscore] PACK PRELOAD FAILED: %s\n", why.c_str()); } pre_failed = true; }
  void pre_error_scopes() { dev.PushErrorScope(wgpu::ErrorFilter::OutOfMemory); dev.PushErrorScope(wgpu::ErrorFilter::Validation); dev.PushErrorScope(wgpu::ErrorFilter::Internal); }
  bool pre_drain(std::string* message) {
    struct Wait { std::mutex m; std::condition_variable cv; unsigned pending = 4; std::string error; };
    const auto wait = std::make_shared<Wait>();
    auto done = [wait](const std::string& error) { std::lock_guard<std::mutex> lock(wait->m); if (!error.empty()) wait->error += error + "; "; --wait->pending; wait->cv.notify_all(); };
    for (unsigned i = 0; i < 3; i++) dev.PopErrorScope(wgpu::CallbackMode::AllowSpontaneous,
      [done](wgpu::PopErrorScopeStatus status, wgpu::ErrorType type, wgpu::StringView text) {
        const std::string why = text.data ? std::string(text.data, text.length == wgpu::kStrlen ? std::strlen(text.data) : text.length) : "";
        done(status == wgpu::PopErrorScopeStatus::Success && type == wgpu::ErrorType::NoError ? "" : "GPU texture allocation/upload error: " + why); });
    queue.Submit(0, nullptr);   // every queued WriteTexture, before play
    queue.OnSubmittedWorkDone(wgpu::CallbackMode::AllowSpontaneous,
      [done](wgpu::QueueWorkDoneStatus status, wgpu::StringView text) {
        const std::string why = text.data ? std::string(text.data, text.length == wgpu::kStrlen ? std::strlen(text.data) : text.length) : "";
        done(status == wgpu::QueueWorkDoneStatus::Success ? "" : "GPU preload completion failed: " + why); });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    for (;;) {
      dev.Tick(); inst.ProcessEvents();
      std::unique_lock<std::mutex> lock(wait->m);
      if (!wait->pending) { if (message) *message = wait->error; return wait->error.empty(); }
      if (wait->cv.wait_until(lock, std::min(deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(2))) == std::cv_status::timeout && std::chrono::steady_clock::now() >= deadline) {
        if (message) *message = "GPU pack preload did not complete before the load deadline"; return false; }
    }
  }
  bool pre_begin(uint64_t expected, std::string* message) {
    auto fail = [&](const std::string& why) { pre_failure(why); if (message) *message = why; return false; };
    if (frame_no || pre_open || pre_on || pre_failed) return fail("GPU pack preparation must begin once on the load path, before play");
    const auto adapter = dev.GetAdapter();
    if (!adapter || !adapter.HasFeature(wgpu::FeatureName::AdapterPropertiesMemoryHeaps)) return fail("cannot verify physical device-local capacity for the linked pack");
    wgpu::AdapterPropertiesMemoryHeaps heaps{}; wgpu::AdapterInfo info{}; info.nextInChain = &heaps;
    if (adapter.GetInfo(&info) != wgpu::Status::Success) return fail("cannot query physical GPU memory heaps");
    uint64_t local = 0; for (size_t i = 0; i < heaps.heapCount; i++) if (bool(heaps.heapInfo[i].properties & wgpu::HeapProperty::DeviceLocal)) local += heaps.heapInfo[i].size;
    if (!local || expected > local) return fail("compressed pack requires " + std::to_string(expected) + " bytes, physical device-local heaps total " + std::to_string(local) + " bytes; preload refused");
    pre_local = local; pre_total = 0; pre_batch = 0;
    std::fprintf(stderr, "[gscore] compressed pack preload: expected %llu bytes, physical device-local %llu bytes\n", (unsigned long long)expected, (unsigned long long)local);
    pre_open = true; pre_error_scopes(); return true;
  }
  bool pre_texture(const char* name, unsigned ptier, const GsPackImage& im, std::string* message) {
    using nimbus::gecore::GePackFormat;
    auto fail = [&](const std::string& why) { pre_failure(why); if (message) *message = why; return false; };
    if (!pre_open || frame_no || !name || !*name || !ptier) return fail("GPU pack upload was requested outside preload");
    const GePackFormat pf = static_cast<GePackFormat>(im.format);
    const unsigned block = nimbus::gecore::pack_block_width(pf), unit = nimbus::gecore::pack_unit_bytes(pf), pw = im.physical_w, ph = im.physical_h;
    if (!im.blocks || !block || !im.w || !im.h || !pw || !ph || im.alpha_max > 255 || im.alpha_min > im.alpha_max) return fail("pack requires finished offline DDS mip payloads and alpha metadata; runtime pixel decode is refused");
    if (!nimbus::gecore::pack_format_is_target(pf)) return fail("pack format must be BC7 desktop / ASTC Android or a marked original exception");
    if (pw % block || ph % block || (im.w + block - 1) / block * block != pw || (im.h + block - 1) / block * block != ph || im.levels != nimbus::gecore::pack_full_levels(pw, ph) || im.block_bytes != nimbus::gecore::pack_chain_bytes(pw, ph, im.levels, pf)) return fail("compressed pack physical layout/full mip chain is invalid");
    // PS2: the draw reads the texture by its logical size (the shaders' texel coordinate over the level-0 size), so a block-padded image
    // (logical size not a multiple of the block) has no exact draw here: such an image must be an original-pixel exception in the pack.
    if (pw != im.w || ph != im.h) return fail(std::string("PS2 pack image is block-padded (must be an original-pixel exception): ") + name);
    if (im.block_bytes > pre_local - pre_total) return fail("compressed pack stock exceeds physical device-local GPU capacity");
    wgpu::TextureFormat format = wgpu::TextureFormat::Undefined;
    switch (pf) { case GePackFormat::RGBA8Original: format = wgpu::TextureFormat::RGBA8Unorm; break; case GePackFormat::BC7: format = wgpu::TextureFormat::BC7RGBAUnorm; break; case GePackFormat::ASTC4x4: format = wgpu::TextureFormat::ASTC4x4Unorm; break; case GePackFormat::ASTC6x6: format = wgpu::TextureFormat::ASTC6x6Unorm; break; default: break; }
    const auto feature = pf == GePackFormat::BC7 ? wgpu::FeatureName::TextureCompressionBC : wgpu::FeatureName::TextureCompressionASTC;
    if (pf != GePackFormat::RGBA8Original && !dev.HasFeature(feature)) return fail("GPU device lacks the required pack compression feature");
    if (pw > max_dim || ph > max_dim) return fail("compressed pack exceeds GPU texture limits");
    auto& map = pre[ptier]; if (map.count(name)) return fail(std::string("duplicate pack texture name: ") + name);
    wgpu::TextureDescriptor td; td.label = "gscore compressed pack stock (load-only)"; td.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst; td.dimension = wgpu::TextureDimension::e2D; td.size = {pw, ph, 1}; td.format = format; td.mipLevelCount = im.levels;
    TexEntry e; e.tex = dev.CreateTexture(&td); if (!e.tex) return fail("compressed pack GPU allocation failed");
    e.full = e.tex.CreateView(); wgpu::TextureViewDescriptor vd; vd.baseMipLevel = 0; vd.mipLevelCount = 1; e.lvl0 = e.tex.CreateView(&vd);   // the level-0 view: alpha-tested draws (HD MIPS rule)
    if (!e.full || !e.lvl0) return fail("compressed pack GPU view failed");
    size_t off = 0;
    for (unsigned l = 0; l < im.levels; l++) {
      const unsigned w = std::max(1u, pw >> l), h = std::max(1u, ph >> l), bw = (w + block - 1) / block, bh = (h + block - 1) / block; const size_t bytes = size_t(bw) * bh * unit;
      wgpu::TexelCopyTextureInfo dst; dst.texture = e.tex; dst.mipLevel = l; wgpu::TexelCopyBufferLayout layout; layout.bytesPerRow = bw * unit; layout.rowsPerImage = bh; const wgpu::Extent3D extent{bw * block, bh * block, 1};
      queue.WriteTexture(&dst, im.blocks + off, bytes, &layout, &extent); off += bytes;
    }
    e.view = e.full; e.mips = true; e.pre = true; e.w = im.w; e.h = im.h; e.max_alpha = int(im.alpha_max); e.min_alpha = int(im.alpha_min); if (im.alpha_exact && im.alpha_min == im.alpha_max) e.const_alpha = int(im.alpha_min); map.emplace(name, std::move(e));
    pre_total += off; pre_batch += off; pre_images++; pre_levels += im.levels; if (pf == GePackFormat::RGBA8Original) pre_orig++;
    if (pre_batch >= (size_t(32) << 20)) { std::string why; const bool ok = pre_drain(&why); pre_batch = 0; if (!ok) { pre_open = false; return fail(why); } pre_error_scopes(); }
    return true;
  }
  bool pre_finish(std::string* message) {
    if (!pre_open) { if (message) *message = "GPU pack preload is not active"; return false; }
    pre_open = false; pre_batch = 0; std::string why; const bool drained = pre_drain(&why); if (!drained) pre_failure(why);
    const bool ok = drained && !pre_failed; if (!ok) { why = pre_error; pre.clear(); }
    pre_tiers.clear(); for (auto& kv : pre) pre_tiers.push_back(kv.first); std::sort(pre_tiers.begin(), pre_tiers.end());
    pre_on = ok && !pre_tiers.empty(); hd_mips_on = hd_mips_on || pre_on; if (message) *message = why;
    if (pre_on) std::fprintf(stderr, "[gscore] compressed pack resident before play: %llu images (%llu original-pixel exceptions), %llu levels, %llu bytes\n", (unsigned long long)pre_images, (unsigned long long)pre_orig, (unsigned long long)pre_levels, (unsigned long long)pre_total);
    return ok;
  }
  // the pack tier a wanted tier draws from (psp_texpack pick_tier: the largest not above it, else the smallest)
  const std::unordered_map<std::string, TexEntry>* pre_map(unsigned wanted) const { unsigned used = 0; for (unsigned t : pre_tiers) if (t <= wanted) used = t; if (!used && !pre_tiers.empty()) used = pre_tiers.front(); const auto it = pre.find(used); return it == pre.end() ? nullptr : &it->second; }
  std::unordered_map<uint64_t, TexEntry> hdcache;   // GS run 4: keyed by (upload hash, CLUT hash, size, psm); the string key is made only on a miss
  std::unordered_map<uint64_t, TexEntry> decode_pool;
  struct Bg1Entry { wgpu::BindGroup g; uint64_t used = 0; };   // as the GameCube renderer: each entry ages out by itself; a bind group keeps its views alive, so a key can never name a reused address
  std::unordered_map<uint64_t, Bg1Entry> bg1_cache;

  // palette
  uint32_t pal_cur = 0, pal_used_since_flush = 0; bool clut_tainted = false;

  // pipelines: the boot set (AOT precompile: every pipeline is built in the constructor; gscore/gs_boot.hpp defines the set)
  static constexpr unsigned kBootSlots = 13u * kVariantCount * 3u * 2u;   // (blend entry + 1) x variant x program x depth attachment
  static constexpr unsigned boot_slot(const StaticKey& s) { return (((s.blend == kDynamicBlend ? 0u : unsigned(s.blend) + 1u) * kVariantCount + s.variant) * 3u + s.program) * 2u + s.has_depth; }
  static_assert(kMainBlendCount < 13 && kDualBlendCount < 13, "gscore boot slots: the blend table outgrew boot_slot()");
  std::array<wgpu::RenderPipeline, kBootSlots> boot_pipes; BootCaps caps; unsigned boot_draw_count = 0, boot_threads = 1; double boot_ms = 0;
  bool no_merge = false; uint64_t direct_presents = 0;
  // BT3's native DATE mask is captured once per consecutive run, as in the MIT BT3 ports.
  // The other games retain their original stencil/RMW path. The knob restores it for A/B.
  bool snapshot_date = false;
  // 2.1 2026-11-13 (RG Slide, Mali-G57;: beat the Android competitor): FETCH. On a device without dual-source blending that lets the
  // fragment shader read the pixel it draws over (Dawn FramebufferFetch; asked for in aurora gpu.cpp for this game only), the read-modify-write
  // program reads the framebuffer itself: no snapshot copy, no batch of non-overlapping prims, and the pass stays open. The draws that needed
  // a second pass or a copy take it: the alpha write of an As blend that kOneAsBlend cannot do (FBA: every character), and the destination
  // alpha test (the game's DATE runs: a bounded copy and a pass break each, about 14 a frame in a fight). On a tile GPU every pass break is a
  // full load and store of the 2x colour and depth targets. GSCORE_BT3_FETCH=0: off (the paths of 2026-11-13 morning).
  bool fetch = false; uint64_t fetch_two = 0, fetch_date = 0, fetch_rmw = 0;
  // On tile GPUs, each pass over a scaled target can require a load and
  // a store of its attachments) the passes of a fight frame are cut where nothing needs them:
  //   - a pass that starts with a draw whose depth test cannot reject or write (ALWAYS, ZMSK) gets no depth attachment, unless a later draw of
  //     the same run on that buffer needs the depth (run_needs_depth reads on in the frame): the game's one- and two-draw composites between its
  //     work-target passes carried the depth target through a load and a store each;
  //   - a full-target depth fill (begin_zclear) or frame clear inside an OPEN pass on that target is drawn as the sprite it is: the load-op form
  //     ended the pass (the HUD: three more passes a frame);
  //   - the native outline, depth tone and depth byte draw in the open pass when it already is the colour-only pass on their target, and leave
  //     it open for the draws that follow.
  // GSCORE_BT3_TILE=0: off. Pictures are the same either way (the same draws with the same state, in the same order).
  bool tile = false; uint64_t tile_nodepth = 0, tile_depth_ahead = 0, tile_zfill_drawn = 0, tile_joined = 0;
  Gen<NimbusGsState> ahead_states; Gen<NimbusGsTarget> ahead_targets;
  // On the same devices the renderer can leave the scaled frame target for a small work
  // target and comes back (the 64-wide page before the effects, the 256-wide page the HUD draws into before the frame's last layer): each return
  // was a new pass on the frame target, a full load and store. A pass on a small target whose draws read neither the frame target nor its
  // depth, and whose own target the open frame pass has not sampled, gives the same picture when it runs BEFORE the frame pass: its commands
  // are recorded where they arrive and then moved in front of the frame pass's begin in the packet (the submit thread replays one linear
  // list: sub_replay), and the frame pass stays open. A small target the frame pass has sampled can still go first when its pass starts
  // with a clear of all of it: it gets its second texture (hoist_rename), the draws already recorded keep the first one.
  // Anything else that ends a pass (end_pass) ends the held frame pass first (unhold). Needs the recorder (kGs21SubmitThread, mode 2).
  // GSCORE_BT3_HOIST=0: off.
  struct HoistMark { size_t c = 0, pipes = 0, bgs = 0, bufs = 0, passes = 0, copies = 0, colors = 0, stencils = 0, blends = 0, fns = 0; };
  struct HoistHeld { bool on = false; Target* c = nullptr; Target* z = nullptr; std::string cat; HoistMark seg; } held;
  bool hoist_on = false, hoist_ok = false; uint64_t hoist_tick = 0, m_first = 0; HoistMark m_mark; const SubPacket* m_packet = nullptr; Target* m_c = nullptr;
  uint64_t hoisted = 0, hoist_resumed = 0, hoist_unheld = 0, hoist_renamed = 0;
  HoistMark hoist_now() const { const SubPacket& k = *sub_r.cur; return HoistMark{k.c.size(), k.pipes.size(), k.bgs.size(), k.bufs.size(), k.passes.size(), k.copies.size(), k.colors.size(), k.stencils.size(), k.blends.size(), k.fns.size()}; }
  void hoist_mark(Target* c) { if (hoist_on && c->fbw >= 512u) { m_mark = hoist_now(); m_packet = sub_r.cur; m_c = c; m_first = hoist_tick; } }   // (before the pass's begin is recorded)
  template <class V> static void hoist_move(V& v, size_t& m, size_t s) { std::rotate(v.begin() + ptrdiff_t(m), v.begin() + ptrdiff_t(s), v.end()); m += v.size() - s; }
  void hoist_splice() {   // what was recorded since the frame pass was put on hold goes in front of that pass's begin
    SubPacket& k = *sub_r.cur; const HoistMark& s = held.seg;
    hoist_move(k.c, m_mark.c, s.c); hoist_move(k.pipes, m_mark.pipes, s.pipes); hoist_move(k.bgs, m_mark.bgs, s.bgs); hoist_move(k.bufs, m_mark.bufs, s.bufs); hoist_move(k.passes, m_mark.passes, s.passes);
    hoist_move(k.copies, m_mark.copies, s.copies); hoist_move(k.colors, m_mark.colors, s.colors); hoist_move(k.stencils, m_mark.stencils, s.stencils); hoist_move(k.blends, m_mark.blends, s.blends); hoist_move(k.fns, m_mark.fns, s.fns);
  }
  bool hoist_target_free(const Target* c, const Target* z, const Target* mc, const Target* mz) const {   // a pass on (c, z) touches nothing of the frame pass (mc, mz), and that pass has not sampled c
    return c != mc && c != mz && z != mc && (!z || z != mz) && c->fbw < 512u && !c->depth;
  }
  bool hoist_rename(Target* t) {
    if (t->depth) return false;
    if (!t->spare) { t->spare = texture(t->w * t->scale, t->h * t->scale, wgpu::TextureFormat::RGBA8Unorm, wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopySrc | wgpu::TextureUsage::CopyDst, "gscore colour target (second)"); t->spare_view = t->spare.CreateView(); }
    std::swap(t->tex, t->spare); std::swap(t->view, t->spare_view); t->bview = t->view; t->snap_ok = false; t->m_read = 0; hoist_renamed++; return true;
  }
  // 2.1 (kGs21Blur, gs_precompile.hpp): the glow blur run as one native pass. A step of the run = one sprite over the whole 64-wide page, textured
  // from the other 64 x 64 page through the bilinear filter with a fixed offset, written unblended (ALPHA 0x64 FIX 0x80), vertex colour 0x80: the
  // page becomes the other page seen through a two-tap box per axis. A run of them is the product of those boxes: its taps and weights are
  // worked out here from each step's own offset, the first step draws them all at once into the page the run ends in, the rest are skipped.
  bool blur21 = false, blur_on = false; wgpu::RenderPipeline p_blur; uint64_t blur_frame = ~0ull, blur_native = 0, blur_steps_skipped = 0; uint32_t blur_first_off = 0, blur_last_off = 0;
  Gen<NimbusGsTexture> ahead_texs;
  static bool blur_step(const NimbusGsDraw& d, const NimbusGsState& S, const NimbusGsTarget& TG, const NimbusGsTexture* tx, const NimbusGsVertex& v, float* s0, float* t0) {
    if ((d.prim_type & 7u) != 6 || d.vertex_count != 6 || !tx || !((d.flags >> 1) & 1u) || !((d.flags >> 5) & 1u) || !((d.flags >> 3) & 1u) || ((d.flags >> 2) & 1u)) return false;   // one FST sprite, textured, ABE, no fog
    const uint32_t ctx = d.context & 1u; const Test t = test_reg(ctx ? S.test_2 : S.test_1); const Alpha al = alpha_reg(ctx ? S.alpha_2 : S.alpha_1); const Tex1 t1 = tex1_reg(ctx ? S.tex1_2 : S.tex1_1);
    if (TG.fbw != 64u || TG.fb_psm != PSMCT32 || TG.fbmsk != 0u || !TG.zmsk || !t.zte || t.ztst != 1 || t.ate || t.date) return false;
    if (al.a != 0 || al.b != 1 || al.c != 2 || al.d != 1 || al.fix != 0x80u || (S.pabe & 1)) return false;
    if (tx->psm != PSMCT32 || tx->w != 64 || tx->h != 64 || tx->tfx != 0 || tx->tbp0_block == TG.fbp_block || t1.mmag != 1) return false;   // (that the texture is the other page's render target: try_native_blur, by its source record)
    if (v.sp0[0] != 0.0f || v.sp0[1] != 0.0f || v.sp0[2] != 1024.0f || v.sp0[3] != 1024.0f || v.sp1[2] - v.sp1[0] != 64.0f || v.sp1[3] - v.sp1[1] != 64.0f || v.col != 0x80808080u || v.fcol != 0x80808080u) return false;
    *s0 = v.sp1[0]; *t0 = v.sp1[1]; return std::isfinite(*s0) && std::isfinite(*t0) && std::fabs(*s0) < 8.0f && std::fabs(*t0) < 8.0f;
  }
  struct BlurKernel { std::vector<double> w{1.0}; int o = 0;   // out(x) = sum over j of w[j] * in(x + o + j)
    void step(float s) { const double u = double(s) - 0.5; const int b = int(std::floor(u)); const double f = u - double(b);   // the filter's two taps: b by 1 - f, b + 1 by f
      std::vector<double> n(w.size() + 1, 0.0); for (size_t j = 0; j < w.size(); j++) { n[j] += w[j] * (1.0 - f); n[j + 1] += w[j] * f; } w.swap(n); o += b;
      while (w.size() > 1 && w.back() == 0.0) w.pop_back(); while (w.size() > 1 && w.front() == 0.0) { w.erase(w.begin()); o++; } } };
  // Does a draw after the one at record offset `from`, before the frame leaves the buffer `tkey`, need the depth target (a test that can reject, or a depth write)?
  // 0 no; 1 yes; 2 yes, and the first one that does is a depth fill of the whole target (an untextured sprite over tw x th, ZTST ALWAYS, depth
  // written, no test that can reject a pixel): nothing reads the depth the target holds now, so the pass may CLEAR it to *zv on load
  // instead of loading it (the fill itself is still drawn). The HUD starts that way.
  uint32_t pend_zclear_off = ~0u; float pend_zclear_v = 0.0f; Target* pend_zclear_T = nullptr; Target* pend_zclear_Z = nullptr; uint64_t tile_zload_cleared = 0;
  int run_needs_depth(uint32_t from, uint64_t tkey, uint32_t tw, uint32_t th, float* zv, uint32_t fbp = ~0u, uint32_t zbp = ~0u) {
    const NimbusGsFrameHeader& f = *cur_f; const auto* base = reinterpret_cast<const uint8_t*>(&f);
    const uint8_t* end = base + ngs_record_offset(&f) + f.record_bytes; const uint8_t* p = base + from;
    ahead_states.next_frame(); ahead_targets.next_frame(); if (hoist_on) ahead_texs.next_frame(); bool first = true;
    while (p + sizeof(NimbusGsRecord) <= end) {
      NimbusGsRecord rec; std::memcpy(&rec, p, sizeof rec);
      if (rec.bytes < sizeof rec || size_t(end - p) < rec.bytes) break;
      const uint8_t* payload = p + sizeof rec;
      if (rec.kind == NGS_STATE) { NimbusGsState st_; std::memcpy(&st_, payload, sizeof st_); ahead_states.put(st_.id) = st_; }
      else if (rec.kind == NGS_TARGET) { NimbusGsTarget tg; std::memcpy(&tg, payload, sizeof tg); ahead_targets.put(tg.id) = tg; }
      else if (rec.kind == NGS_TEXTURE && hoist_on) { NimbusGsTexture tx_; std::memcpy(&tx_, payload, sizeof tx_); ahead_texs.put(tx_.id) = tx_; }
      else if (rec.kind == NGS_DRAW) {
        if (first) first = false;   // the draw being drawn
        else {
          NimbusGsDraw d; std::memcpy(&d, payload, sizeof d);
          const NimbusGsState* st_ = ahead_states.find(d.state_id); if (!st_) st_ = states.find(d.state_id);
          const NimbusGsTarget* tg = ahead_targets.find(d.target_id); if (!tg) tg = trecs.find(d.target_id);
          if (!st_ || !tg) return 0;
          if (date_buf_key(*tg) != tkey) {   // the frame leaves the buffer: the pass ends there...
            // ...HOIST: unless it is a draw on a small work target that reads neither this buffer nor its depth: its pass can run before this one, which stays open: read on
            if (!hoist_on || fbp == ~0u || tg->fbw >= 512u || tg->fbp_block == fbp || tg->fbp_block == zbp) return 0;
            if ((d.flags >> 1) & 1u) {
              const NimbusGsTexture* tx_ = d.texture_id != NIMBUS_GS_NONE ? ahead_texs.find(d.texture_id) : nullptr;
              if (!tx_ && d.texture_id != NIMBUS_GS_NONE) if (const TexRec* tr = texrecs.find(d.texture_id)) tx_ = &tr->t;
              if (!tx_ || tx_->tbp0_block == fbp || tx_->tbp0_block == zbp) return 0;
            }
            p += rec.bytes; continue;
          }
          const Test t = test_reg((d.context & 1u) ? st_->test_2 : st_->test_1);
          if (t.zte && !(t.ztst == 1 && tg->zmsk) && tg->fbp_block != tg->zbp_block) {   // (FBP = ZBP: the depth page drawn as colour; SLUS21678's depth table step there is the native depth byte pass, which reads the depth as a texture)
            if (rec.kind == NGS_DRAW && d.prim_type == 6 && d.vertex_count == 6 && !((d.flags >> 1) & 1u) && !((d.flags >> 2) & 1u) && t.ztst == 1 && !tg->zmsk && !t.date && (!t.ate || t.atst == 1)) {
              NimbusGsVertex v; std::memcpy(&v, base + f.blob_offset + d.vtx_blob_off, sizeof v);
              const Scissor sc = scissor_reg((d.context & 1u) ? st_->scissor_2 : st_->scissor_1);
              const int64_t x0 = int64_t(v.sp0[0]), y0 = int64_t(v.sp0[1]), x1 = int64_t(v.sp0[2]), y1 = int64_t(v.sp0[3]);
              const int64_t lx = std::min(x0, x1), hx = std::max(x0, x1), ly = std::min(y0, y1), hy = std::max(y0, y1);
              const int32_t bx0 = std::max(int32_t((lx + 15) >> 4), sc.x0), by0 = std::max(int32_t((ly + 15) >> 4), sc.y0), bx1 = std::min(int32_t((hx + 15) >> 4) - 1, sc.x1), by1 = std::min(int32_t((hy + 15) >> 4) - 1, sc.y1);
              if (bx0 == 0 && by0 == 0 && bx1 == int32_t(tw) - 1 && by1 == int32_t(th) - 1 && std::isfinite(v.pos[2])) { *zv = std::clamp(v.pos[2], 0.0f, 1.0f); return 2; }
            }
            return 1;
          }
        }
      } else if (rec.kind == NGS_RT_WRITE || rec.kind == NGS_RB_MARK || rec.kind == NGS_CLEAR || rec.kind == NGS_TRANSFER) return 0;
      p += rec.bytes;
    }
    return 0;
  }
  // 2.2 (kGs21NativeRows): the target record of the first later draw on frame block `fbp` that tests or writes depth, before the frame leaves that block.
  bool next_depth_target(uint32_t from, uint32_t fbp, NimbusGsTarget* out) {
    if (!cur_f) return false;
    const NimbusGsFrameHeader& f = *cur_f; const auto* base = reinterpret_cast<const uint8_t*>(&f);
    const uint8_t* end = base + ngs_record_offset(&f) + f.record_bytes; const uint8_t* p = base + from;
    ahead_states.next_frame(); ahead_targets.next_frame(); bool first = true;
    while (p + sizeof(NimbusGsRecord) <= end) {
      NimbusGsRecord rec; std::memcpy(&rec, p, sizeof rec);
      if (rec.bytes < sizeof rec || size_t(end - p) < rec.bytes) break;
      const uint8_t* payload = p + sizeof rec;
      if (rec.kind == NGS_STATE) { NimbusGsState st_; std::memcpy(&st_, payload, sizeof st_); ahead_states.put(st_.id) = st_; }
      else if (rec.kind == NGS_TARGET) { NimbusGsTarget tg; std::memcpy(&tg, payload, sizeof tg); ahead_targets.put(tg.id) = tg; }
      else if (rec.kind == NGS_DRAW) {
        if (first) first = false;
        else {
          NimbusGsDraw d; std::memcpy(&d, payload, sizeof d);
          const NimbusGsState* st_ = ahead_states.find(d.state_id); if (!st_) st_ = states.find(d.state_id);
          const NimbusGsTarget* tg = ahead_targets.find(d.target_id); if (!tg) tg = trecs.find(d.target_id);
          if (!st_ || !tg || tg->fbp_block != fbp) return false;
          const Test t2 = test_reg((d.context & 1u) ? st_->test_2 : st_->test_1);
          if (t2.zte && !(t2.ztst == 1 && tg->zmsk)) { *out = *tg; return true; }
        }
      } else if (rec.kind == NGS_RT_WRITE || rec.kind == NGS_RB_MARK || rec.kind == NGS_CLEAR || rec.kind == NGS_TRANSFER) return false;
      p += rec.bytes;
    }
    return false;
  }
  bool one_as_on = false; uint64_t one_as_draws = 0, one_as_no_fba = 0, one_as_no_fmt = 0, one_as_no_other = 0;   // 2.1: kOneAsBlend (gs_boot.hpp)
  uint32_t snapshot_run_seen = 0;
  uint64_t snapshot_copies = 0, snapshot_draws = 0;
  // GS run 5: every env knob read once
  const bool env_st_always = NIMBUS_DEVENV("GSCORE_STENCIL_ALWAYS_STORE") != nullptr, env_keep_gates = NIMBUS_DEVENV("GSCORE_SPEC_KEEP_GATES") != nullptr, env_no_clear = NIMBUS_DEVENV("GSCORE_NO_CLEAR_OP") != nullptr,
             dbg_targets = NIMBUS_DEVENV("GSCORE_DBG_TARGETS") != nullptr, dbg_hd_log = NIMBUS_DEVENV("GSCORE_HD_LOG") != nullptr; const char* const dbg_hd_dump = NIMBUS_DEVENV("GSCORE_HD_DUMP");

  // pictures
  wgpu::Texture pics[3]; wgpu::TextureView pic_views[3]; unsigned pic_slot = 0; uint64_t draw_tick = 0;

  Impl(wgpu::Device d, wgpu::Queue q, uint32_t g21) : dev(std::move(d)), queue(std::move(q)) {
    wgsl21 = (g21 & precompile::kGs21Shader) != 0;   // 2.1: the shader texts of the game, before init() and the boot set
    outline21 = (g21 & precompile::kGs21Outline) != 0;   // 2.1: the native outline pipeline is part of the boot set (gs21 itself is set after init())
    rows21 = (g21 & precompile::kGs21Rows) != 0;
    yyh24 = (g21 & precompile::kGs24YyhRows) != 0;   // 2.4: SLPS25499 (its own rows, gs_yyh_rows.hpp); takes the texture stock (init)
    const char* snap_env = NIMBUS_DEVENV("GSCORE_BT3_SNAPSHOT_DATE");
    snapshot_date = rows21 && !(snap_env && snap_env[0] == '0');   // Use the default supported behavior unless a developer override is present.
    { const char* e = NIMBUS_DEVENV("GSCORE_BT3_ONE_AS"); one_as_on = rows21 && !(e && e[0] == '0'); }   // 2.1 2026-11-13: one-pass As write on devices without dual source (GSCORE_BT3_ONE_AS=0: two passes, as before)
    if ((rows21 || (g21 & precompile::kGs21OwnRows)) && NIMBUS_DEVENV("GSCORE_BG_SPEC_ON") == nullptr) bg_spec = false;   // kGs21OwnRows too // 2.1 2026-11-13 (background folding off for SLUS21678): the game draws with its boot set and rows only; the app compiled 39 folded pipelines mid-fight on the Slide (up to 1.6 s each). GSCORE_BG_SPEC_ON=1: on (harvest runs)
    blur21 = (g21 & precompile::kGs21Blur) != 0;   // 2.1: the native glow blur pipeline is part of the boot set (drawn where blur_on says)
    { const char* e = NIMBUS_DEVENV("GSCORE_UN5_NATIVE"); tri22 = (g21 & precompile::kGs21NativeRows) != 0 && !(e && e[0] == '0'); }
    { const char* e = NIMBUS_DEVENV("GSCORE_UN5_WORKDEPTH"); work_nodepth22 = tri22 && !(e && e[0] == '1'); }   // 2.2: the compact triangle rows (vs_bt3_triangle with normal GS shading). GSCORE_UN5_NATIVE=0: the 88-byte vertex and the integer rows, as before
    perf_avail22 = tri22 ? precompile::perf_options_available(g21) : 0u; glow22 = (g21 & precompile::kGs22NativeGlow) != 0;   // 2.2: the player's performance options (set_perf), the native glow pipeline in the boot set
    alias21 = (g21 & precompile::kGs21DepthAlias) != 0;   // 2.2: the depth-from-colour pipeline is part of the boot set
    fog21 = (g21 & precompile::kGs21Fog) != 0;   // 2.1: the native depth tone pipeline is part of the boot set   // 2.1: the game's own hot-pass rows (gs_boot.hpp BootCaps.rowset), part of the boot set
    if ((g21 & precompile::kGs21SubmitThread) || (g21 & precompile::kGs21NativeRows)) {   /* 2.2: a kGs21NativeRows game takes the submit thread too (RP5 2026-11-15, SLES55605 fight at 2x: 49.6 -> 60.1 game fps, same picture; GSCORE_SUBMIT_THREAD=0 = off) */   // 2.1: the submit thread (see SubCmd), before init() makes the first encoder (2.2 dev: a kGs21NativeRows game takes it when GSCORE_SUBMIT_THREAD is set, to measure)
      const char* e = NIMBUS_DEVENV("GSCORE_SUBMIT_THREAD"); sub_mode = e && *e ? std::clamp(std::atoi(e), 0, 2) : 2;
      if (const char* a = NIMBUS_DEVENV("GSCORE_SUBMIT_AHEAD")) sub_ahead = unsigned(std::clamp(std::atoi(a), 1, 8));
      if (const char* s = NIMBUS_DEVENV("GSCORE_SUBMIT_STRESS")) sub_stress_us = uint64_t(std::max(0, std::atoi(s)));
      std::fprintf(stderr, "[gscore] submit thread (kGs21SubmitThread): %s%s; frames ahead at most %u%s\n", sub_mode == 2 ? "encoder and queue calls on the submit thread" : sub_mode == 1 ? "queue calls only on the submit thread (GSCORE_SUBMIT_THREAD=1, dev)" : "OFF (GSCORE_SUBMIT_THREAD=0): everything on the renderer thread",
                   sub_mode ? " (replayed at once on the renderer thread until an executor is set)" : "", sub_ahead, sub_stress_us ? " | GSCORE_SUBMIT_STRESS: the submit thread sleeps before every packet (dev)" : "");
    }
    sub_on = sub_mode != 0; sub_rec = sub_mode == 2;
    inst = dev.GetAdapter().GetInstance();
    no_merge = NIMBUS_DEVENV("GSCORE_NO_MERGE") != nullptr;   // GS run 3 A/B: old download-before-transfer path
    rmw_defer = NIMBUS_DEVENV("GSCORE_NO_RMW_DEFER") == nullptr;
    no_dmerge = NIMBUS_DEVENV("GSCORE_NO_DRAW_MERGE") != nullptr;
    init_levers();
    // 2026-11-08: the depth+stencil target is Depth24PlusStencil8 (core WebGPU, 32 bits per pixel) instead of
    // Depth32FloatStencil8 (64 bits): the game's Z buffers are 24-bit, so 24-bit depth is exact for them and the attachment
    // traffic halves on integrated GPUs. GSCORE_DS32=1 restores the 32-bit float depth + stencil format.
    const bool ds32 = NIMBUS_DEVENV("GSCORE_DS32") != nullptr;
    has_dual = dev.HasFeature(wgpu::FeatureName::DualSourceBlending) && lv(L_DUAL_SOURCE);
    has_ds8 = (ds32 ? bool(dev.HasFeature(wgpu::FeatureName::Depth32FloatStencil8)) : true) && lv(L_STENCIL_DATE) && NIMBUS_DEVENV("GSCORE_NO_STENCIL_DATE") == nullptr;   // GS run 4 (A/B: =1 -> DATE via RMW)
    // MALI (RG Slide, Mali-G57 r40p0; 2026-11-11): the stencil test draws wrong on this device (PSP: Ridge Racer 2's track vanished,
    // ge_renderer.cpp g_stencil_off; PS2 on the same device). Devices without dual-source blending (only the Slide in the fleet) do DATE
    // through the RMW path instead (exact, as GSCORE_NO_STENCIL_DATE=1), with no stencil buffer at all.
    // 2.2 (kGs21NativeRows; RP5 2026-11-15): no stencil buffer for this game: its fights draw no destination-alpha test at all (hw2: date draws 0),
    // yet every pass on the frame target loaded and stored a packed depth + stencil buffer (about 1.5 ms of a 13 ms frame on the Adreno 650). A DATE
    // draw, where one comes, takes the read-modify-write path (exact, as on devices without dual-source blending). GSCORE_UN5_STENCIL=1: as before.
    if (has_ds8 && tri22 && NIMBUS_DEVENV("GSCORE_UN5_STENCIL") == nullptr) { has_ds8 = false; std::fprintf(stderr, "[gscore] no stencil buffer for this game (kGs21NativeRows): DATE via RMW\n"); }
    if (has_ds8 && !has_dual) { has_ds8 = false; std::fprintf(stderr, "[gscore] no dual-source blending on this device: DATE via RMW, no stencil (Mali workaround)\n"); }
    { const char* e = NIMBUS_DEVENV("GSCORE_BT3_FETCH"); fetch = rows21 && wgsl21 && !has_dual && dev.HasFeature(wgpu::FeatureName::FramebufferFetch) && !(e && e[0] == '0');
      // 2026-11-13: measured on the RP5 (Adreno 650, dual source, no framebuffer fetch): with these cuts and no fetch the same fight ran at 30.9 fps
      // uncapped against 34.9 without them (55 passes a frame against 60): the depth fills drawn as sprites in the open pass cost that GPU more
      // than the passes they save. So they stay with the fetch; GSCORE_BT3_TILE=1 asks for them anywhere (measurements).
      { const char* t = NIMBUS_DEVENV("GSCORE_BT3_TILE"); tile = (fetch || (rows21 && wgsl21 && t && t[0] == '1')) && !(t && t[0] == '0'); }
      if (rows21 && !has_dual) std::fprintf(stderr, "[gscore] tile pass cuts: %s\n", tile ? "on" : "off");
      { const char* h = NIMBUS_DEVENV("GSCORE_BT3_HOIST"); hoist_on = tile && sub_rec && h && h[0] == '1'; }   // Disabled by default after a visual regression with no measured speedup.
      if (tile) std::fprintf(stderr, "[gscore] small passes moved in front of the open frame pass: %s\n", hoist_on ? "on" : "off");
      { const char* b = NIMBUS_DEVENV("GSCORE_BT3_NATIVE_BLUR"); blur_on = blur21 && wgsl21 && b && b[0] == '1'; }   // OFF unless asked for (same build, same day: not yet cleared as the cause)
      if (blur21) std::fprintf(stderr, "[gscore] native glow blur (kGs21Blur): %s\n", blur_on ? "on: a run of blur steps is one pass" : "off (the game's own steps)");
      if (rows21 && !has_dual) std::fprintf(stderr, "[gscore] framebuffer fetch (no dual source): %s\n", fetch ? "ON: read-modify-write, As alpha writes with FBA and DATE draw in the open pass, no copies" : dev.HasFeature(wgpu::FeatureName::FramebufferFetch) ? "off (GSCORE_BT3_FETCH=0)" : "not on this device"); }
    zfmt = has_ds8 ? (ds32 ? wgpu::TextureFormat::Depth32FloatStencil8 : wgpu::TextureFormat::Depth24PlusStencil8) : wgpu::TextureFormat::Depth32Float;
    no_xff = NIMBUS_DEVENV("GSCORE_NO_XFF") != nullptr || !lv(L_XFF);
    wgpu::Limits lim{}; if (dev.GetLimits(&lim) == wgpu::Status::Success && lim.maxTextureDimension2D) max_dim = lim.maxTextureDimension2D;
    // 2.0 GS stutter gate: the device states that change gscore's pipeline keys or pipeline set, in one
    // machine-readable line; gate_run.py compares it with the manifest's recorded class.
    if (nimbus::diagnostics::verbose) std::fprintf(stderr, "[gscore] pipeline class: dual-source %d depth-stencil %s no-discard %d\n", int(has_dual),
                 has_ds8 ? (ds32 ? "d32fs8" : "d24s8") : "d32f", int(lv(L_NO_DISCARD)));
    // AOT precompile: the device class decides the boot set (gscore/gs_boot.hpp). Per-draw depth / stencil state is required (the renderer
    // refuses an adapter without it); per-draw blend + write mask where the driver has it. GSCORE_NO_DYNAMIC_BLEND=1: test knob, the
    // fixed blend table + RMW rule on a device that has per-draw blend (the RP5's Vulkan class on any machine).
    if (!dev.HasFeature(wgpu::FeatureName::NimbusDynamicRenderState)) {
      std::fprintf(stderr, "[gscore] FATAL: the device has no per-draw render state (NimbusDynamicRenderState): the PS2 core cannot draw on it. Aborting.\n"); std::fflush(stderr); std::abort();
    }
    caps.dynamic_blend = dev.HasFeature(wgpu::FeatureName::NimbusDynamicBlendState) && NIMBUS_DEVENV("GSCORE_NO_DYNAMIC_BLEND") == nullptr;
    caps.dual = has_dual; caps.stencil = has_ds8; caps.rowset = rows21 ? 1 : (g21 & precompile::kGs21OwnRows) ? 2 : (g21 & precompile::kGs24YyhRows) ? 3 : 0;   // 2.4: 3 = SLPS25499 (gs_yyh_rows.hpp)
    if (bg_spec) nimbus::pipes::allow_background_after_lock(nimbus::pipes::kGs);   // background specialisation (spec_pipeline)
    init();
    build_draw_set();
    gp.init(dev);
    if (sub_on) gp.sub = &sub_r;   // 2.1
  }
  // AOT precompile (plan step 4): the WHOLE draw pipeline set of this device, built here, before frame 1, on the creation pool. The set
  // is gs_boot.hpp's for_each_boot_key(caps). Nothing is created later: boot_pipeline() only looks up, and after the game's boot lock
  // (nimbus::pipes::lock()) a creation aborts. Several build threads need an internally synchronised device (ImplicitDeviceSynchronization).
  void build_draw_set() {
    const auto t0 = std::chrono::steady_clock::now();
    struct Job { StaticKey s; uint32_t id = 0; GsDesc d; wgpu::RenderPipeline p; };
    std::vector<std::unique_ptr<Job>> jobs;
    for_each_boot_key(caps, [&](const StaticKey& s) { auto j = std::make_unique<Job>(); j->s = s; j->id = static_key_id(s); describe_static(s, j->d); jobs.push_back(std::move(j)); });
    boot_threads = dev.HasFeature(wgpu::FeatureName::ImplicitDeviceSynchronization) ? nimbus::pipes::build_threads() : 1u;
    nimbus::pipes::expect(jobs.size());   // loading-screen progress (live_graphics.cpp pre_gate)
    nimbus::pipes::parallel_for(jobs.size(), boot_threads, [&](size_t i) {
      Job& j = *jobs[i];
      j.p = nimbus::pipes::timed(nimbus::pipes::kGs, "boot-draw", &j.id, sizeof j.id, [&] { return dev.CreateRenderPipeline(&j.d.rp); });
    });
    for (auto& j : jobs) {
      if (!j->p) { std::fprintf(stderr, "[gscore] FATAL: boot pipeline %08x was not created. Aborting.\n", j->id); std::fflush(stderr); std::abort(); }
      boot_pipes[boot_slot(j->s)] = j->p; st.pipelines++;
    }
    boot_draw_count = unsigned(jobs.size());
    { unsigned hot = 0; for (auto& j : jobs) if (j->s.variant >= uint8_t(Variant::Exact0)) hot++;
      if (nimbus::diagnostics::verbose) std::fprintf(stderr, "[gscore] hot passes: %u of the boot pipelines are completely folded hot-pass rows (gs_boot.hpp kExact, %u rows in all)\n", hot, kExactCount); }
    boot_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (nimbus::diagnostics::verbose) std::fprintf(stderr, "[gscore] boot set: %u draw pipelines (per-draw blend %s, dual source %s, stencil %s) on %u threads in %.0f ms\n", boot_draw_count,
                 caps.dynamic_blend ? "yes" : "NO: fixed blend table + RMW rule", caps.dual ? "yes" : "no", caps.stencil ? "yes" : "no", boot_threads, boot_ms);
  }
  std::unordered_map<std::string, uint64_t> dbg_hist, dbg_prims;
  // GS run 5 (doc 7 item 10): HD prefetch list (NIMBUS_PS2_HD_PREFETCH=file): keys resolved in the first 3000 frames are saved; on the next
  // start every listed key is requested once from the resolver when HD turns on, so the pack's async decode runs during loading
  std::string hd_pf_path = [] { const char* e = std::getenv("NIMBUS_PS2_HD_PREFETCH"); return std::string(e ? e : ""); }();
  std::vector<std::string> hd_pf_seen; std::unordered_set<std::string> hd_pf_set; bool hd_pf_started = false, hd_pf_dirty = false;
  void hd_prefetch_start() {
    if (nimbus::packs::preload_only()) return;   // per game: no old-route pack stage for a preload-only game (nimbus/pack_preload_only.hpp)
    if (hd_pf_path.empty()) { const char* e = std::getenv("NIMBUS_PS2_HD_PREFETCH"); if (e) hd_pf_path = e; }   // may be set by the glue after construction
    if (hd_pf_path == "0") hd_pf_path.clear();
    if (hd_pf_started || hd_pf_path.empty() || !resolver) return;
    hd_pf_started = true; FILE* f = std::fopen(hd_pf_path.c_str(), "rb"); if (!f) return;
    char line[160]; size_t n = 0;
    while (std::fgets(line, sizeof line, f)) { size_t L = std::strlen(line); while (L && (line[L - 1] == '\n' || line[L - 1] == '\r')) line[--L] = 0; if (!L) continue;
      hd_pf_set.insert(line); hd_pf_seen.push_back(line); GsReplacement rr; (void)resolver(resolver_user, line, tier, &rr); n++; }
    std::fclose(f); st.hd_prefetched += n;
    std::fprintf(stderr, "[gscore] HD prefetch: %zu keys requested from %s\n", n, hd_pf_path.c_str());
  }
  void hd_prefetch_note(const char* key) { if (hd_pf_path.empty() || hd_pf_path == "0" || frame_no > 3000) return; if (hd_pf_set.insert(key).second) { hd_pf_seen.emplace_back(key); hd_pf_dirty = true; } }
  void hd_prefetch_save() { if (!hd_pf_dirty || hd_pf_path.empty() || hd_pf_path == "0") return; const std::string tmp = hd_pf_path + ".tmp";
    if (FILE* f = std::fopen(tmp.c_str(), "wb")) { for (auto& k : hd_pf_seen) std::fprintf(f, "%s\n", k.c_str()); std::fclose(f); std::error_code ec; std::filesystem::rename(tmp, hd_pf_path, ec); if (ec) std::fprintf(stderr, "[gscore] HD prefetch list not saved: %s\n", ec.message().c_str()); else hd_pf_dirty = false; } }   // 2.0 GS B2: Windows-safe replace
  const bool dbg_nokey = NIMBUS_DEVENV("GSCORE_DBG_NOKEY") != nullptr; std::unordered_map<std::string, uint64_t> nokey_hist;
  ~Impl() { sub_drain();   // 2.1: every recorded command reaches Dawn before anything here goes (no-op without kGs21SubmitThread)
    // Queue completion covers commands, but Dawn can still be compiling a specialized
    // pipeline. Its spontaneous completion needs the device mutex. Let that finish
    // before releasing the last device reference, which takes the same mutex.
    for (const auto& item : spec_pipes) item.second->state.wait(1, std::memory_order_acquire);
    if (hd_th.joinable()) { { std::lock_guard<std::mutex> lk(hd_m); hd_quit = true; } hd_cv.notify_all(); hd_th.join(); } hd_prefetch_save(); gp.report();
    if (!nokey_hist.empty()) { std::vector<std::pair<uint64_t, std::string>> v; for (auto& x : nokey_hist) v.emplace_back(x.second, x.first); std::sort(v.rbegin(), v.rend()); uint64_t all = 0; for (auto& x : v) all += x.first;
      std::fprintf(stderr, "[gscore] no-key draws: %llu total\n", (unsigned long long)all); for (size_t i = 0; i < v.size() && i < 16; i++) std::fprintf(stderr, "  %9llu  %s\n", (unsigned long long)v[i].first, v[i].second.c_str()); }
    if (!dbg_hist.empty()) { std::vector<std::pair<uint64_t, std::string>> v; for (auto& x : dbg_hist) v.emplace_back(x.second, x.first); std::sort(v.rbegin(), v.rend());
      for (size_t i = 0; i < v.size() && i < 25; i++) std::fprintf(stderr, "[gscore] rmw %8llu draws %9llu prims | %s\n", (unsigned long long)v[i].first, (unsigned long long)dbg_prims[v[i].second], v[i].second.c_str()); } }

  wgpu::ShaderModule module(const std::string& code, const char* label) {
    wgpu::ShaderSourceWGSL src; src.code = code.c_str();
    wgpu::ShaderModuleDescriptor md; md.nextInChain = &src; md.label = label;
    return nimbus::pipes::timed_module(nimbus::pipes::kGs, "gscore", [&] { return dev.CreateShaderModule(&md); });
  }
  wgpu::Buffer buffer(uint64_t size, wgpu::BufferUsage u, const char* label) {
    wgpu::BufferDescriptor bd; bd.size = size; bd.usage = u; bd.label = label; return dev.CreateBuffer(&bd);
  }
  wgpu::Texture texture(uint32_t w, uint32_t h, wgpu::TextureFormat f, wgpu::TextureUsage u, const char* label) {
    st.tex_made++; st.tex_made_px += uint64_t(w) * h;
    wgpu::TextureDescriptor td; td.size = {w, h, 1}; td.format = f; td.usage = u; td.label = label; return dev.CreateTexture(&td);
  }

  void init() {
    const char* const render = wgsl21 ? kGsWgslRender21 : kGsWgslRender;   // 2.1: the game's texts (gs_hw_wgsl.hpp; 2.0's unless it opts in)
    std::string draw_text = std::string(kGsWgslCommon) + render;
    if (fetch) {   // 2.1 FETCH: the same text; fs_rmw's destination is the framebuffer (@color(0)) instead of the snapshot DST. fs_main is untouched (its pipelines read nothing).
      static const std::string head = "@fragment fn fs_rmw(i: VOut) -> @location(0) vec4<f32> {", load = "textureLoad(DST, vec2<i32>(i.pos.xy), 0)";
      const size_t a = draw_text.find(head), b = a == std::string::npos ? a : draw_text.find(load, a);
      if (a == std::string::npos || b == std::string::npos || draw_text.find(head, a + 1) != std::string::npos) { std::fprintf(stderr, "[gscore] FATAL: framebuffer fetch: fs_rmw's destination read is not where the text has it. Aborting.\n"); std::fflush(stderr); std::abort(); }
      draw_text.replace(b, load.size(), "fbc"); draw_text.replace(a, head.size(), "@fragment fn fs_rmw(i: VOut, @color(0) fbc: vec4<f32>) -> @location(0) vec4<f32> {");
      draw_text = "enable chromium_experimental_framebuffer_fetch;\n" + draw_text;
    }
    m_draw = module(draw_text, "gscore draw");
    if (has_dual) m_draw_ds = module(std::string(kGsWgslDualEnable) + kGsWgslCommon + render + (wgsl21 ? kGsWgslDual21 : kGsWgslDual), "gscore draw (dual source)");
    m_pres = module(std::string(kGsWgslCommon) + (wgsl21 ? kGsWgslPresent21 : kGsWgslPresent), "gscore present");
    pal = buffer(uint64_t(kPalSlots) * 1024, wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::CopySrc, "gscore CLUT slots");
    ubuf.cap = kUbufBytes; ubuf.buf = buffer(kUbufBytes, wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst, "gscore uniforms");
    vbuf.cap = kVbufBytes; vbuf.buf = buffer(kVbufBytes, wgpu::BufferUsage::Vertex | wgpu::BufferUsage::CopyDst, "gscore vertices"); vbuf.stage.no_mem = true;
    ring.cap = kRingBytes; ring.buf = buffer(kRingBytes, wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopySrc | wgpu::BufferUsage::CopyDst, "gscore upload ring");
    { std::vector<uint8_t> zp(uint64_t(kPalSlots) * 1024, 0); queue.WriteBuffer(pal, 0, zp.data(), zp.size()); }
    dummy_u = texture(1, 1, wgpu::TextureFormat::RGBA8Uint, wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst, "gscore dummy u");
    dummy_f = texture(1, 1, wgpu::TextureFormat::RGBA8Unorm, wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst, "gscore dummy f");
    dummy_u_view = dummy_u.CreateView(); dummy_f_view = dummy_f.CreateView();
    if (wgsl21) { dummy_d = texture(1, 1, wgpu::TextureFormat::Depth32Float, wgpu::TextureUsage::TextureBinding, "gscore dummy depth"); dummy_d_view = dummy_d.CreateView(); }   // 2.1: TEXD when no shuffle reads depth
    { wgpu::SamplerDescriptor sd; sd.magFilter = sd.minFilter = wgpu::FilterMode::Nearest; smp_nearest = dev.CreateSampler(&sd);
      sd.magFilter = sd.minFilter = wgpu::FilterMode::Linear; sd.addressModeU = sd.addressModeV = wgpu::AddressMode::ClampToEdge; smp_linear_clamp = dev.CreateSampler(&sd);
      sd.addressModeU = sd.addressModeV = wgpu::AddressMode::Repeat; smp_linear_repeat = dev.CreateSampler(&sd);
      sd.mipmapFilter = wgpu::MipmapFilterMode::Linear; smp_hd_repeat = dev.CreateSampler(&sd);   // 2.1 HD MIPS
      sd.addressModeU = sd.addressModeV = wgpu::AddressMode::ClampToEdge; smp_hd_clamp = dev.CreateSampler(&sd); }
    { // draw layout
      wgpu::BindGroupLayoutEntry e0[2] = {};
      e0[0].binding = 0; e0[0].visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment; e0[0].buffer.type = wgpu::BufferBindingType::Uniform;
      e0[0].buffer.hasDynamicOffset = true; e0[0].buffer.minBindingSize = sizeof(DrawU) + (wgsl21 ? 384u : 0u);
      e0[1].binding = 1; e0[1].visibility = wgpu::ShaderStage::Fragment; e0[1].buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
      wgpu::BindGroupLayoutDescriptor d0; d0.entryCount = 2; d0.entries = e0; bgl0 = dev.CreateBindGroupLayout(&d0);
      wgpu::BindGroupLayoutEntry e1[7] = {};
      e1[0].binding = 0; e1[0].visibility = wgpu::ShaderStage::Fragment; e1[0].texture.sampleType = wgpu::TextureSampleType::Uint; e1[0].texture.viewDimension = wgpu::TextureViewDimension::e2D;
      e1[1].binding = 1; e1[1].visibility = wgpu::ShaderStage::Fragment; e1[1].texture.sampleType = wgpu::TextureSampleType::Float; e1[1].texture.viewDimension = wgpu::TextureViewDimension::e2D;
      e1[2].binding = 2; e1[2].visibility = wgpu::ShaderStage::Fragment; e1[2].sampler.type = wgpu::SamplerBindingType::Filtering;
      e1[3].binding = 3; e1[3].visibility = wgpu::ShaderStage::Fragment; e1[3].texture.sampleType = wgpu::TextureSampleType::Float; e1[3].texture.viewDimension = wgpu::TextureViewDimension::e2D;
      e1[4].binding = 4; e1[4].visibility = wgpu::ShaderStage::Fragment; e1[4].texture.sampleType = wgpu::TextureSampleType::Depth; e1[4].texture.viewDimension = wgpu::TextureViewDimension::e2D;   // 2.1: TEXD
      wgpu::BindGroupLayoutDescriptor d1; d1.entryCount = wgsl21 ? 5 : 4; d1.entries = e1; bgl1 = dev.CreateBindGroupLayout(&d1);   // 2.0's texts: 2.0's four
      wgpu::BindGroupLayout ls[2] = {bgl0, bgl1};
      wgpu::PipelineLayoutDescriptor pl; pl.bindGroupLayoutCount = 2; pl.bindGroupLayouts = ls; draw_layout = dev.CreatePipelineLayout(&pl);
      wgpu::BindGroupEntry b[2] = {};
      b[0].binding = 0; b[0].buffer = ubuf.buf; b[0].size = sizeof(DrawU) + (wgsl21 ? 384u : 0u);
      b[1].binding = 1; b[1].buffer = pal; b[1].size = uint64_t(kPalSlots) * 1024;
      wgpu::BindGroupDescriptor bd; bd.layout = bgl0; bd.entryCount = 2; bd.entries = b; bg0 = dev.CreateBindGroup(&bd);
    }
    { // present + depth load
      auto mk = [&](const char* fs, wgpu::TextureFormat cf, bool depth) {
        wgpu::RenderPipelineDescriptor rp; rp.label = fs;
        rp.vertex.module = m_pres; rp.vertex.entryPoint = "vs_full";
        wgpu::ColorTargetState ct; ct.format = cf;
        wgpu::FragmentState fst; fst.module = m_pres; fst.entryPoint = fs; fst.targetCount = depth ? 0 : 1; fst.targets = depth ? nullptr : &ct;
        rp.fragment = &fst;
        wgpu::DepthStencilState ds; ds.format = zfmt; ds.depthWriteEnabled = wgpu::OptionalBool::True; ds.depthCompare = wgpu::CompareFunction::Always;
        if (depth) rp.depthStencil = &ds;
        return nimbus::pipes::timed(nimbus::pipes::kGs, "present", nullptr, 0, [&] { return dev.CreateRenderPipeline(&rp); });
      };
      p_present_tgt = mk("fs_present_tgt", wgpu::TextureFormat::RGBA8Unorm, false);
      if (blur21 && wgsl21) {   // 2.1 (kGs21Blur): one pass for a run of the game's blur steps; unblended, every channel written
        wgpu::RenderPipelineDescriptor rp; rp.label = "BT3 native glow blur";
        rp.vertex.module = m_pres; rp.vertex.entryPoint = "vs_full";
        wgpu::ColorTargetState ct; ct.format = wgpu::TextureFormat::RGBA8Unorm;
        wgpu::FragmentState fs; fs.module = m_pres; fs.entryPoint = "fs_bt3_blur"; fs.targetCount = 1; fs.targets = &ct; rp.fragment = &fs;
        p_blur = nimbus::pipes::timed(nimbus::pipes::kGs, "glow-blur", nullptr, 0, [&] { return dev.CreateRenderPipeline(&rp); });
      }
      if (glow22 && wgsl21) {   // 2.2 (kGs22NativeGlow): one pipeline for both passes of the native glow; unblended, every channel written
        wgpu::RenderPipelineDescriptor rp; rp.label = "UN5 native glow";
        rp.vertex.module = m_pres; rp.vertex.entryPoint = "vs_full";
        wgpu::ColorTargetState ct; ct.format = wgpu::TextureFormat::RGBA8Unorm;
        wgpu::FragmentState fs; fs.module = m_pres; fs.entryPoint = "fs_un5_glow"; fs.targetCount = 1; fs.targets = &ct; rp.fragment = &fs;
        p_glow22 = nimbus::pipes::timed(nimbus::pipes::kGs, "native-glow", nullptr, 0, [&] { return dev.CreateRenderPipeline(&rp); });
      }
      if (outline21 && wgsl21) {   // 2.1: dst - src on RGB (the darkening), alpha replaced by the pass's 0x80
        wgpu::RenderPipelineDescriptor rp; rp.label = "fs_outline";
        rp.vertex.module = m_pres; rp.vertex.entryPoint = "vs_full";
        wgpu::BlendState bs; bs.color.operation = wgpu::BlendOperation::ReverseSubtract; bs.color.srcFactor = wgpu::BlendFactor::One; bs.color.dstFactor = wgpu::BlendFactor::One;
        bs.alpha.operation = wgpu::BlendOperation::Add; bs.alpha.srcFactor = wgpu::BlendFactor::One; bs.alpha.dstFactor = wgpu::BlendFactor::Zero;
        wgpu::ColorTargetState ct; ct.format = wgpu::TextureFormat::RGBA8Unorm; ct.blend = &bs;
        wgpu::FragmentState fst; fst.module = m_pres; fst.entryPoint = "fs_outline"; fst.targetCount = 1; fst.targets = &ct; rp.fragment = &fst;
        p_outline = nimbus::pipes::timed(nimbus::pipes::kGs, "outline", nullptr, 0, [&] { return dev.CreateRenderPipeline(&rp); });
      }
      if (alias21 && wgsl21) {   // 2.2 (kGs21DepthAlias): a depth target takes its colour twin's stored words (depth only, ALWAYS, written)
        wgpu::RenderPipelineDescriptor rp; rp.label = "fs_depth_from_colour";
        rp.vertex.module = m_pres; rp.vertex.entryPoint = "vs_full";
        wgpu::FragmentState fst; fst.module = m_pres; fst.entryPoint = "fs_depth_from_colour"; fst.targetCount = 0; rp.fragment = &fst;
        wgpu::DepthStencilState ds; ds.format = zfmt; ds.depthWriteEnabled = wgpu::OptionalBool::True; ds.depthCompare = wgpu::CompareFunction::Always; rp.depthStencil = &ds;
        p_d2c = nimbus::pipes::timed(nimbus::pipes::kGs, "depth-from-colour", nullptr, 0, [&] { return dev.CreateRenderPipeline(&rp); });
      }
      if (fog21 && wgsl21) {   // 2.1 (kGs21Fog): the half-size copy over the frame by the table's weight; RGB only (the game's FBMSK keeps the alpha)
        wgpu::RenderPipelineDescriptor rp; rp.label = "fs_fog";
        rp.vertex.module = m_pres; rp.vertex.entryPoint = "vs_full";
        wgpu::BlendState bs; bs.color.operation = wgpu::BlendOperation::Add; bs.color.srcFactor = wgpu::BlendFactor::SrcAlpha; bs.color.dstFactor = wgpu::BlendFactor::OneMinusSrcAlpha;
        bs.alpha.operation = wgpu::BlendOperation::Add; bs.alpha.srcFactor = wgpu::BlendFactor::Zero; bs.alpha.dstFactor = wgpu::BlendFactor::One;
        wgpu::ColorTargetState ct; ct.format = wgpu::TextureFormat::RGBA8Unorm; ct.blend = &bs; ct.writeMask = wgpu::ColorWriteMask::Red | wgpu::ColorWriteMask::Green | wgpu::ColorWriteMask::Blue;
        wgpu::FragmentState fst; fst.module = m_pres; fst.entryPoint = "fs_fog"; fst.targetCount = 1; fst.targets = &ct; rp.fragment = &fst;
        p_fog = nimbus::pipes::timed(nimbus::pipes::kGs, "fog", nullptr, 0, [&] { return dev.CreateRenderPipeline(&rp); });
      }
    }
    if (has_ds8) {   // GS run 4: stencil fill (stencil := 1 where the colour target's alpha MSB is set; cleared to 0 by the pass)
      m_fill = module(kGsWgslFill, "gscore stencil fill");
      wgpu::RenderPipelineDescriptor rp; rp.label = "gscore stencil fill";
      rp.vertex.module = m_fill; rp.vertex.entryPoint = "vs_fill";
      wgpu::FragmentState fst; fst.module = m_fill; fst.entryPoint = "fs_fill"; fst.targetCount = 0; rp.fragment = &fst;
      wgpu::DepthStencilState ds; ds.format = zfmt; ds.depthWriteEnabled = wgpu::OptionalBool::False; ds.depthCompare = wgpu::CompareFunction::Always;
      ds.stencilFront.compare = wgpu::CompareFunction::Always; ds.stencilFront.passOp = wgpu::StencilOperation::Replace; ds.stencilBack = ds.stencilFront;
      rp.depthStencil = &ds;
      p_fill = nimbus::pipes::timed(nimbus::pipes::kGs, "fill", nullptr, 0, [&] { return dev.CreateRenderPipeline(&rp); });
    }
    rb_prepare(512u, 448u); for (auto& z : rb_slots) { z = std::make_shared<RbSlot>(); rb_slot_size(*z, uint64_t(2048u) * 448u); } rb_out.reserve(size_t(512u) * 448u * 4u);
    if (sub_on) {   // 2.1: the submit thread's side, and the first open packet (encoder + queue mode: no encoder on this thread at all)
      sub_ctx.dev = dev; sub_ctx.queue = queue; sub_ctx.inst = inst; sub_ctx.pal = pal; sub_ctx.ubuf = ubuf.buf; sub_ctx.ring = ring.buf; sub_ctx.vbuf = vbuf.buf; sub_ctx.ibuf = ibuf.buf;
      sub_r.cur = sub_packet(); if (sub_rec) enc.r = &sub_r;
      { const char* e = NIMBUS_DEVENV("GSCORE_BT3_HD_MIPS"); hd_mips_on = rows21 && wgsl21 && !exact && !(e && e[0] == '0'); }
      // 2.2 (kGs21NativeRows, clause 2): the compact triangle text reads the level hd_lod picks, so SLES55605's HD textures carry their chain
      // too (RP5 2x fight: 61.7 fps pack on against 66.6 off with one level). GSCORE_UN5_HD_MIPS=0: one level, as before (dev)
      if (tri22 && !exact) { const char* e = NIMBUS_DEVENV("GSCORE_UN5_HD_MIPS"); hd_mips_on = !(e && e[0] == '0'); }
      if (rows21 || tri22) std::fprintf(stderr, "[gscore] HD textures with their level chain (mipmaps): %s\n", hd_mips_on ? "on" : "off");
      // 2.4 (RP5 development build YYH HD-off fight, GSCORE_DBG_TEXSLOW=5): a new 32x32..512x256 texture spent 20-35 ms in CreateTexture on this
      // thread (decode 0.0-2 ms): Dawn's device lock, held by the submit thread. Every burst of the fight trace was that. SLPS25499 takes the stock too.
      { const char* e = NIMBUS_DEVENV("GSCORE_BT3_TEX_STOCK"); tpool_on = (rows21 || yyh24) && sub_rec && !exact && !(e && e[0] == '0'); }
      if (rows21 || yyh24) std::fprintf(stderr, "[gscore] texture stock (textures made on the submit thread, never by the renderer thread mid-frame): %s\n", tpool_on ? "on" : "off");
      if (tpool_on) for (uint32_t w = 8; w <= 512; w *= 2) for (uint32_t h = 8; h <= 512; h *= 2) tpool_ask(w, h, w * h <= 128u * 128u ? 8u : w * h <= 256u * 256u ? 4u : 2u);   // GS texture sizes are powers of two
      if (tpool_on && hd_mips_on) for (uint32_t w = 32; w <= 1024; w *= 2) for (uint32_t h = 32; h <= 1024; h *= 2) tpool_ask(w, h, hd_keep(w, h), true);   // the HD sizes (a tier's multiple of those), with their level chain
    }
    if (!sub_rec) enc = dev.CreateCommandEncoder();
  }

  // ------------------------------------------------------------------ encoding helpers
  wgpu::ComputePassEncoder cpass(const char* name) { wgpu::ComputePassDescriptor cd; cd.timestampWrites = gp.pass(name); return enc.BeginComputePass(&cd); }
  // GS run 3: pass state tracking + merging of consecutive draws with identical state over contiguous vertices (one Draw call)
  struct PassState { wgpu::RenderPipeline pipe; wgpu::BindGroup g1; uint32_t dyn = ~0u, sx = ~0u, sy = 0, sw = 0, sh = 0; wgpu::Buffer vb, ib; double bc = -1; uint32_t sref = ~0u; uint32_t dkey = 0; bool dyn_any = false; } ps;
  struct PendDraw { bool has = false, indexed = false; uint32_t first = 0, count = 0; } pd;
  bool no_dmerge = false;
#ifdef NIMBUS_FINAL_RELEASE
  bool cpu_timing() const { return false; }   // a final renderer never times
#else
  bool cpu_timing() const { static const bool on = NIMBUS_DEVENV("GSCORE_CPU_TIMING") != nullptr; return !(rows21 || tri22) || on; }   // a kGs21NativeRows game takes no per-draw CPU timers either
#endif
  void flush_draw() { if (pd.has) { dbg_pass_draws++; if (pd.indexed) pass.DrawIndexed(pd.count, pd.first); else pass.Draw(pd.count, 1, pd.first, 0); pd.has = false; st.draw_calls++; } }
  void emit(const wgpu::RenderPipeline& pipe, uint32_t key, const wgpu::BindGroup& g1, uint32_t dyn, uint32_t sx, uint32_t sy, uint32_t sw, uint32_t sh, bool bconst, double fix, uint32_t first, uint32_t count, uint32_t sref = ~0u, bool indexed = false) {
    const auto& vb = vbuf.buf;
    const double bc = bconst ? fix : ps.bc;
    const bool same = ps.vb.Get() == vb.Get() && pipe.Get() == ps.pipe.Get() && ps.dyn_any && key == ps.dkey && g1.Get() == ps.g1.Get() && dyn == ps.dyn && sx == ps.sx && sy == ps.sy && sw == ps.sw && sh == ps.sh && bc == ps.bc && (sref == ~0u || sref == ps.sref);
    if (same && pd.has && pd.indexed == indexed && !no_dmerge && first == pd.first + pd.count) { pd.count += count; st.draws_merged++; return; }
    flush_draw();
    if (ps.vb.Get() != vb.Get()) { pass.SetVertexBuffer(0, vb, 0, vbuf.cap); ps.vb = vb; }
    if (pipe.Get() != ps.pipe.Get()) { pass.SetPipeline(pipe); ps.pipe = pipe; }
    apply_dynamic(key);   // AOT precompile: depth / stencil (/ blend + write mask) are per-draw state, not pipelines
    if (g1.Get() != ps.g1.Get()) { pass.SetBindGroup(1, g1); ps.g1 = g1; }
    if (dyn != ps.dyn) { pass.SetBindGroup(0, bg0, 1, &dyn); ps.dyn = dyn; }
    if (sx != ps.sx || sy != ps.sy || sw != ps.sw || sh != ps.sh) { pass.SetScissorRect(sx, sy, sw, sh); ps.sx = sx; ps.sy = sy; ps.sw = sw; ps.sh = sh; }
    if (bconst && fix != ps.bc) { wgpu::Color cc{fix, fix, fix, fix}; pass.SetBlendConstant(&cc); ps.bc = fix; }
    if (sref != ~0u && sref != ps.sref) { pass.SetStencilReference(sref); ps.sref = sref; }
    pd.has = true; pd.indexed = indexed; pd.first = first; pd.count = count;
  }
  // TILE: a kept target write (rt_write's texture copy) that arrives while a pass is open on ANOTHER target waits for that pass to end instead of
  // ending it (SLUS21678 lays its picture over the 256-wide work buffer right after the frame clear, every frame: the frame's first pass ended
  // after two draws and the scene began with a full load of colour and depth). A draw that reads the written target as a texture, a native
  // effect, or anything else that ends the pass runs the copy first; the copy sits where the pass ends in the command stream.
  struct RtwPend { wgpu::Texture tex; Target* T; uint32_t x, y, w, h; };
  std::vector<RtwPend> rtw_pend; uint64_t tile_rtw_deferred = 0;
  bool rtw_pending_on(const Target* t) const { for (const RtwPend& q : rtw_pend) if (q.T == t) return true; return false; }
  void rtw_run_pending() {   // (no pass is open)
    for (RtwPend& q : rtw_pend) { wgpu::TexelCopyTextureInfo src{}, dst{}; src.texture = q.tex; dst.texture = q.T->tex; dst.origin = {q.x, q.y, 0}; wgpu::Extent3D e{q.w, q.h, 1};
      enc.CopyTextureToTexture(&src, &dst, &e); q.T->snap_ok = false; }
    rtw_pend.clear();
  }
  void end_pass_raw() { if (pass) { flush_draw(); pass.End(); pass = nullptr; pass_c = pass_z = nullptr; } if (!held.on && !rtw_pend.empty()) rtw_run_pending(); }
  unsigned dbg_end_line = 0;   // 2.1 dev (GSCORE_DBG_PASSES): the source line that ended the pass before the one being printed
  // HOIST (see hoist_on): the frame pass on hold, and the small pass recorded since.
  void hoist_end_small() { if (pb.open) close_batch(); if (pass) { flush_draw(); pass.End(); pass = nullptr; pass_c = pass_z = nullptr; } }
  void hoist_suspend() { flush_draw(); held.on = true; held.c = pass_c; held.z = pass_z; held.cat = pass_cat; held.seg = hoist_now(); pass = nullptr; pass_c = pass_z = nullptr; hoisted++; }   // (no End is recorded: the pass stays open in the list)
  void hoist_resume() { hoist_end_small(); hoist_splice(); held.on = false; pass.r = &sub_r; pass.open = true; pass_c = held.c; pass_z = held.z; pass_cat = held.cat; ps = PassState{}; pd = PendDraw{}; hoist_resumed++; }
  void unhold() {   // the held frame pass ends here (after the small passes moved in front of it)
    if (!held.on) return;
    hoist_end_small(); hoist_splice(); held.on = false; sub_r.add(SK_END); hoist_unheld++;
    if (!rtw_pend.empty()) rtw_run_pending();
  }
  void end_pass(std::source_location loc = std::source_location::current()) { if (held.on) { dbg_end_line = loc.line(); unhold(); return; } if (pass) dbg_end_line = loc.line(); close_batch(); end_pass_raw(); }
  // What begin_pass / begin_clear do with the pass that is open or on hold when a pass on (c, z) is wanted; true: the wanted pass is the held one, open again.
  bool hoist_enter(Target* c, Target* z, bool whole_clear) {
    if (held.on) {
      if (c == held.c && z == held.z && !whole_clear) { hoist_resume(); return true; }
      if (hoist_ok && hoist_target_free(c, z, held.c, held.z) && (c->m_read < m_first || (whole_clear && !z && hoist_rename(c)))) { hoist_end_small(); return false; }
      unhold(); return false;
    }
    if (hoist_ok && pass && pass_c == m_c && m_packet == sub_r.cur && !pb.open && hoist_target_free(c, z, pass_c, pass_z) && (c->m_read < m_first || (whole_clear && !z && hoist_rename(c)))) { hoist_suspend(); return false; }
    end_pass(); return false;
  }

  // GS run 3: deferred RMW batches. Consecutive read-modify-write draws on one target whose prims do not overlap each other share ONE
  // snapshot copy (union rectangle) and one render pass: the commands are recorded here and encoded when the batch closes (an overlapping
  // prim, another target, a non-RMW draw, or any other GPU work: end_pass() closes it first). Every prim still reads a destination that no
  // earlier prim of its batch wrote, exactly as the per-draw batches did. GSCORE_NO_RMW_DEFER=1 = the per-draw path (A/B).
  // GS run 4: mode 1 = a stencil DATE run: consecutive DATE draws (plus FF draws that leave the alpha alone) on one (target, depth) pair;
  // at close: ONE stencil fill pass over the run's rectangle (stencil := alpha MSB of the target) and ONE draw pass with the stencil test,
  // instead of a snapshot copy + pass per non-overlapping batch. Draws that write alpha keep the stencil equal to the alpha MSB themselves.
  struct BCmd { const wgpu::RenderPipeline* pipe; uint32_t key; wgpu::BindGroup g1; uint32_t dyn, first, count, sx, sy, sw, sh; bool bconst; double fix; uint32_t sref = ~0u; };
  struct PBatch { bool open = false; int mode = 0; Target* T = nullptr; Target* Z = nullptr; Box bb{}; std::vector<Poly> polys; std::vector<BCmd> cmds; std::string sig;
                  std::vector<std::vector<uint32_t>> grid = std::vector<std::vector<uint32_t>>(64 * 64); std::vector<uint32_t> touched; std::string cat; } pb;
  // GS run 4: every FPS lever behind one toggle mask. NIMBUS_GS_LEVERS_OFF / NIMBUS_GS_LEVERS_ON = bit mask (decimal or 0x..)
  // applied over the defaults; the effective mask is logged once. Bits below.
  enum : uint32_t { L_STENCIL_DATE = 1, L_XFF = 2, L_CLEAR_OP = 4, L_STENCIL_KEEP = 8, L_NO_DISCARD = 16, L_STENCIL_DISCARD = 32, L_DUAL_SOURCE = 64,
                    L_UPLOAD = 128, L_HW_LINEAR = 256, L_FOLD = 512, L_SKIP_LOAD = 1024,
                    // GS run 5: unfolded levers (/ 22:02)
                    L_WORK_1X = 2048, L_SNAP_CLAMP = 4096, L_RESOLVE_BOX = 8192, L_SPRITE_PREDIV = 16384, L_DEPTH_PRESCAN = 32768,
                    L_BLOCK_OWN = 65536, L_PREWARM = 131072, L_OVERWRITE_NOLOAD = 262144,
                    L_DIRTY_LIST = 524288, L_TC_UPLOADKEY = 1048576, L_TARGET_MAP = 2097152 };   // doc 7 / doc 8
  uint32_t levers = 0x3FFFFFu;
  bool lv(uint32_t b) const { return (levers & b) != 0; }
  void init_levers() {
    uint32_t def = 0x3FFFFFu;
    wgpu::AdapterInfo ai; dev.GetAdapter().GetInfo(&ai);
    // discard-free pipelines: Intel (Mesa ANV, Arc MTL) gave run-to-run different pixels in exact mode with them (GS run 4 determinism check,
    // 3 runs of the fight's first 180 frames); default off there until proven, on elsewhere (each device is checked in the verification pass)
    if (ai.vendorID == 0x8086) def &= ~uint32_t(L_NO_DISCARD);
    auto mask = [](const char* e) -> uint32_t { return e ? uint32_t(std::strtoul(e, nullptr, 0)) : 0u; };
    levers = (def & ~mask(NIMBUS_DEVENV("NIMBUS_GS_LEVERS_OFF"))) | mask(NIMBUS_DEVENV("NIMBUS_GS_LEVERS_ON"));
    if (nimbus::diagnostics::verbose) std::fprintf(stderr, "[gscore] levers 0x%05x (stencil-date %d xff %d clear-op %d stencil-keep %d no-discard %d stencil-discard %d dual-source %d upload %d hw-linear %d; vendor 0x%04x)\n",
                 levers, lv(L_STENCIL_DATE), lv(L_XFF), lv(L_CLEAR_OP), lv(L_STENCIL_KEEP), lv(L_NO_DISCARD), lv(L_STENCIL_DISCARD), lv(L_DUAL_SOURCE), lv(L_UPLOAD), lv(L_HW_LINEAR), ai.vendorID);
    if (nimbus::diagnostics::verbose) std::fprintf(stderr, "[gscore] lever bits: 1 stencil-date 2 xff 4 clear-op 8 stencil-keep 16 no-discard 32 stencil-discard 64 dual-source 128 upload 256 hw-linear 512 blend-fold 1024 skip-load-before-clear | run 5: 2048 work-targets-1x 4096 snap-clamp 8192 resolve-bbox 16384 sprite-prediv 32768 depth-prescan 65536 block-ownership 131072 pipeline-prewarm 262144 overwrite-noload | doc 7: 524288 dirty-page-list | doc 8: 1048576 tcache-upload-key 2097152 target-map\n");
  }
  bool rmw_defer = true, no_xff = false;
  // GS run 4: persistent stencil pair (see draw())
  Target* sv_T = nullptr; Target* sv_Z = nullptr; bool sv_valid = false;
  // 2026-11-08 (DATE liveness): per frame, the ordinal of the last DATE draw on each target id (pre-scan of the frame's
  // records at frame begin). Stencil-MSB maintenance on a blended draw is only worth paying while a later DATE draw on that target
  // will read it; after the last DATE consumer every blended draw runs the plain pipeline (the stencil is invalidated, the next
  // frame's first DATE draw refills it). GSCORE_NO_DATE_LIVE=1 = maintain always (old behaviour).
  // Disabled by default. In an RP5 measurement every stencil fill (about 1.1 a frame,
  // a full 3x colour + depth reload each) came from this invalidation; with it off the fills are gone and pass traffic fell 76 -> 60 MB
  // a frame with no visual difference.
  // STENCILRULE, the same day (after GPU-time replays on the RP5 against the 1.9 core: "Per-game best wins... Record each choice
  // per game in its boot set, as data, not as a global default"; "go with the best per"): which of the three it is comes from the game
  // (configure(); gs_boot.hpp StencilRule; gs_precompile.hpp kGameChoices with the numbers). Keep = the stencil never dies early (the
  // paragraph above); Live = the rule of 2026-11-08, per target record; LiveBuffer = the same liveness keyed by the COLOUR BUFFER (FBP,
  // FBW, PSM). A game reaches one buffer through several records (another ZMSK / FBMSK / context = another id): keyed by id, draws
  // under an id without DATE draws gave the stencil up although DATE draws on the same buffer still followed under another id, and
  // each such DATE run paid a stencil fill (a full target reload on a tiler). LiveBuffer also counts a draw's ordinal as the pre-scan
  // does (walk_ord: every NGS_DRAW record; draw() returns early for culled draws, so its own count ran behind and "a DATE draw is
  // still ahead" stayed true too long), and it keeps the pair known after giving the stencil up (sv_stale), so the frame clear can
  // take the depth target again.
  StencilRule stencil_rule = StencilRule::Unset; bool date_live_on = false, date_buf = false;
  bool sv_stale = false;   // LiveBuffer: the stencil of (sv_T, sv_Z) was given up after the frame's last DATE draw; the pair is still known
  Gen<uint64_t> date_tkeys; uint32_t walk_ord = 0;   // the liveness key of each target record of the frame; the ordinal of the current NGS_DRAW record
  static uint64_t date_buf_key(const NimbusGsTarget& t) { return uint64_t(t.fbp_block) << 1 | uint64_t(std::clamp<uint32_t>(t.fbw, 64u, 2048u)) << 20 | uint64_t(t.fb_psm) << 40; }
  uint64_t date_key(const NimbusGsTarget& t) const { return date_buf ? date_buf_key(t) : uint64_t(t.id); }
  Gen<std::array<uint64_t, 2>> date_tests; std::unordered_map<uint64_t, uint32_t> date_last; uint32_t draw_ord = 0;
  struct DateRun { uint64_t target; Box box{INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN}; };
  std::vector<DateRun> date_runs;
  std::vector<uint32_t> date_run_for_draw;
  Gen<NimbusGsState> snapshot_states;
  Gen<NimbusGsTarget> snapshot_targets;
  // Precompute a run's sampling rectangle. The stream already contains transformed vertices,
  // so even model draws get a bounded copy, unlike the VU-shader ports' whole-target fallback.
  // 2.1 (BT3 lean path): no walk over the frame before the walk that draws it. A run's rectangle is found when its first DATE draw is
  // reached, by reading on from that record until the run ends (snapshot_run_box: the pre-scan's own rules). GSCORE_BT3_LAZY_DATE=0: the pre-scan.
  const NimbusGsFrameHeader* cur_f = nullptr; uint32_t walk_off = 0;   // the frame being drawn; the record offset of the draw being drawn
  uint64_t lazy_run_key = 0, lazy_run_frame = 0; uint32_t lazy_run_first = 0, lazy_run_last = 0;
  bool lazy_date() const { static const bool on = [] { const char* e = NIMBUS_DEVENV("GSCORE_BT3_LAZY_DATE"); return !e || e[0] != '0'; }(); return rows21 && snapshot_date && !exact && on; }
  Box snapshot_run_box(uint32_t from, uint64_t tkey, uint32_t* last) {
    const NimbusGsFrameHeader& f = *cur_f; const auto* base = reinterpret_cast<const uint8_t*>(&f);
    const uint8_t* end = base + ngs_record_offset(&f) + f.record_bytes; const uint8_t* p = base + from;
    snapshot_states.next_frame(); snapshot_targets.next_frame();   // the records this read passes (the walk has not reached them yet)
    Box out{INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN}; *last = from;
    while (p + sizeof(NimbusGsRecord) <= end) {
      NimbusGsRecord rec; std::memcpy(&rec, p, sizeof rec);
      if (rec.bytes < sizeof rec || size_t(end - p) < rec.bytes) break;
      const uint8_t* payload = p + sizeof rec;
      if (rec.kind == NGS_STATE) { NimbusGsState st; std::memcpy(&st, payload, sizeof st); snapshot_states.put(st.id) = st; }
      else if (rec.kind == NGS_TARGET) { NimbusGsTarget tg; std::memcpy(&tg, payload, sizeof tg); snapshot_targets.put(tg.id) = tg; }
      else if (rec.kind == NGS_DRAW) {
        NimbusGsDraw d; std::memcpy(&d, payload, sizeof d);
        const NimbusGsState* st = snapshot_states.find(d.state_id); if (!st) st = states.find(d.state_id);
        const NimbusGsTarget* tg = snapshot_targets.find(d.target_id); if (!tg) tg = trecs.find(d.target_id);
        const uint32_t ctx = d.context & 1u;
        if (!st || !tg || !test_reg(ctx ? st->test_2 : st->test_1).date || psm_is_24(tg->fb_psm) || date_buf_key(*tg) != tkey) break;   // the run ends before this draw
        const Scissor sc = scissor_reg(ctx ? st->scissor_2 : st->scissor_1);
        Box b{INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN};
        for (uint32_t i = 0; rec.kind == NGS_DRAW && i < d.vertex_count; ++i) {
          NimbusGsVertex v; std::memcpy(&v, base + f.blob_offset + d.vtx_blob_off + size_t(i) * sizeof v, sizeof v);
          if (!std::isfinite(v.pos[0]) || !std::isfinite(v.pos[1])) { b = {sc.x0, sc.y0, sc.x1, sc.y1}; break; }
          const int32_t x = int32_t(std::floor(std::clamp(v.pos[0], -4096.0f, 4096.0f)));
          const int32_t y = int32_t(std::floor(std::clamp(v.pos[1], -4096.0f, 4096.0f)));
          b.x0 = std::min(b.x0, x - 1); b.y0 = std::min(b.y0, y - 1);
          b.x1 = std::max(b.x1, x + 2); b.y1 = std::max(b.y1, y + 2);
        }
        b.x0 = std::max(b.x0, sc.x0); b.y0 = std::max(b.y0, sc.y0); b.x1 = std::min(b.x1, sc.x1); b.y1 = std::min(b.y1, sc.y1);
        if (b.x0 <= b.x1 && b.y0 <= b.y1) out = {std::min(out.x0, b.x0), std::min(out.y0, b.y0), std::max(out.x1, b.x1), std::max(out.y1, b.y1)};
        *last = uint32_t(p - base);
      } else if (rec.kind == NGS_RT_WRITE || rec.kind == NGS_RB_MARK || rec.kind == NGS_CLEAR || rec.kind == NGS_TRANSFER) break;
      p += rec.bytes;
    }
    return out;
  }
  void snapshot_prescan(const NimbusGsFrameHeader& f) {
    snapshot_run_seen = 0; date_runs.clear(); date_run_for_draw.clear();
    date_runs.push_back({0}); date_run_for_draw.push_back(0);
    if (!snapshot_date || exact || lazy_date()) return;
    snapshot_states.next_frame(); snapshot_targets.next_frame();
    const auto* base = reinterpret_cast<const uint8_t*>(&f);
    const uint8_t* p = base + ngs_record_offset(&f); const uint8_t* end = p + f.record_bytes;
    uint32_t run = 0;
    while (p + sizeof(NimbusGsRecord) <= end) {
      NimbusGsRecord rec; std::memcpy(&rec, p, sizeof rec);
      if (rec.bytes < sizeof rec || size_t(end - p) < rec.bytes) break;
      const uint8_t* payload = p + sizeof rec;
      if (rec.kind == NGS_STATE) { NimbusGsState st; std::memcpy(&st, payload, sizeof st); snapshot_states.put(st.id) = st; }
      else if (rec.kind == NGS_TARGET) { NimbusGsTarget tg; std::memcpy(&tg, payload, sizeof tg); snapshot_targets.put(tg.id) = tg; }
      else if (rec.kind == NGS_DRAW) {
        NimbusGsDraw d; std::memcpy(&d, payload, sizeof d);
        const auto* st = snapshot_states.find(d.state_id); const auto* tg = snapshot_targets.find(d.target_id);
        const uint32_t ctx = d.context & 1u;
        const bool date = st && tg && test_reg(ctx ? st->test_2 : st->test_1).date && !psm_is_24(tg->fb_psm);
        if (!date) run = 0;
        else {
          const uint64_t key = date_buf_key(*tg);
          if (!run || date_runs[run].target != key) { run = uint32_t(date_runs.size()); date_runs.push_back({key}); }
          const Scissor sc = scissor_reg(ctx ? st->scissor_2 : st->scissor_1);
          Box b{INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN};
          for (uint32_t i = 0; rec.kind == NGS_DRAW && i < d.vertex_count; ++i) {
            NimbusGsVertex v; std::memcpy(&v, base + f.blob_offset + d.vtx_blob_off + size_t(i) * sizeof v, sizeof v);
            // Clip before integer conversion (including invalid/non-finite stream coordinates).
            if (!std::isfinite(v.pos[0]) || !std::isfinite(v.pos[1])) { b = {sc.x0, sc.y0, sc.x1, sc.y1}; break; }
            const int32_t x = int32_t(std::floor(std::clamp(v.pos[0], -4096.0f, 4096.0f)));
            const int32_t y = int32_t(std::floor(std::clamp(v.pos[1], -4096.0f, 4096.0f)));
            b.x0 = std::min(b.x0, x - 1); b.y0 = std::min(b.y0, y - 1);
            b.x1 = std::max(b.x1, x + 2); b.y1 = std::max(b.y1, y + 2);
          }
          b.x0 = std::max(b.x0, sc.x0); b.y0 = std::max(b.y0, sc.y0); b.x1 = std::min(b.x1, sc.x1); b.y1 = std::min(b.y1, sc.y1);
          if (b.x0 <= b.x1 && b.y0 <= b.y1) {
            auto& out = date_runs[run].box;
            out = {std::min(out.x0, b.x0), std::min(out.y0, b.y0), std::max(out.x1, b.x1), std::max(out.y1, b.y1)};
          }
        }
        date_run_for_draw.push_back(run);
      } else if (rec.kind == NGS_RT_WRITE || rec.kind == NGS_RB_MARK || rec.kind == NGS_CLEAR || rec.kind == NGS_TRANSFER) run = 0;
      p += rec.bytes;
    }
  }
  void snapshot_date_mask(Target* t) {
    const uint64_t tkey = uint64_t(t->bp) << 1 | uint64_t(t->fbw) << 20 | uint64_t(t->psm) << 40;
    const bool lazy = lazy_date(); uint32_t run = 0; Box lazy_box{};
    if (lazy) {
      if (lazy_run_frame == frame_no && lazy_run_key == tkey && walk_off >= lazy_run_first && walk_off <= lazy_run_last) return;   // this run's copy is made
      uint32_t last = walk_off; lazy_box = snapshot_run_box(walk_off, tkey, &last);
      lazy_run_frame = frame_no; lazy_run_key = tkey; lazy_run_first = walk_off; lazy_run_last = last;
    } else {
    if (walk_ord >= date_run_for_draw.size()) sub_fatal("DATE draw missing from pre-scan");
    run = date_run_for_draw[walk_ord];
    if (!run || date_runs[run].target != tkey) sub_fatal("DATE run target mismatch");
    if (snapshot_run_seen == run) return;
    }
    end_pass();
    if (!t->date_tex || t->date_tex.GetWidth() != t->w * t->scale || t->date_tex.GetHeight() != t->h * t->scale) {
      t->date_tex = texture(t->w * t->scale, t->h * t->scale, wgpu::TextureFormat::RGBA8Unorm,
          wgpu::TextureUsage::CopyDst | wgpu::TextureUsage::TextureBinding, "BT3 DATE snapshot");
      t->date_view = t->date_tex.CreateView();
    }
    Box b = lazy ? lazy_box : date_runs[run].box;
    b.x0 = std::max(0, b.x0); b.y0 = std::max(0, b.y0); b.x1 = std::min(int32_t(t->w) - 1, b.x1); b.y1 = std::min(int32_t(t->h) - 1, b.y1);
    if (b.x0 <= b.x1 && b.y0 <= b.y1) {
      wgpu::TexelCopyTextureInfo src{}, dst{}; src.texture = t->tex; dst.texture = t->date_tex;
      src.origin = dst.origin = {uint32_t(b.x0) * t->scale, uint32_t(b.y0) * t->scale, 0};
      wgpu::Extent3D size{uint32_t(b.x1 - b.x0 + 1) * t->scale, uint32_t(b.y1 - b.y0 + 1) * t->scale, 1};
      enc.CopyTextureToTexture(&src, &dst, &size); snapshot_copies++;
    }
    snapshot_run_seen = run;
  }
  void date_prescan(const NimbusGsFrameHeader& f) {
    date_last.clear(); draw_ord = 0; walk_ord = 0; walk_off = 0;
    if (!date_live_on || (rows21 && snapshot_date && !exact)) return;   // (BT3's snapshot DATE never asks whether a later DATE draw follows)
    const uint8_t* base = reinterpret_cast<const uint8_t*>(&f); const uint8_t* p = base + ngs_record_offset(&f); const uint8_t* end = p + f.record_bytes;
    date_tests.next_frame(); date_tkeys.next_frame(); uint32_t ord = 0;
    while (p + 8 <= end) {
      NimbusGsRecord r; std::memcpy(&r, p, 8); if (r.bytes < 8 || p + r.bytes > end) break;
      if (r.kind == NGS_STATE && r.bytes >= 8 + sizeof(NimbusGsState)) { NimbusGsState st; std::memcpy(&st, p + 8, sizeof st); auto& dt = date_tests.put(st.id); dt[0] = st.test_1; dt[1] = st.test_2; }
      else if (r.kind == NGS_TARGET && r.bytes >= 8 + sizeof(NimbusGsTarget)) { NimbusGsTarget tg; std::memcpy(&tg, p + 8, sizeof tg); date_tkeys.put(tg.id) = date_key(tg); }
      else if ((r.kind == NGS_DRAW) && r.bytes >= 8 + sizeof(NimbusGsDraw)) {
        NimbusGsDraw d; std::memcpy(&d, p + 8, sizeof d); ord++;
        const auto* dt = date_tests.find(d.state_id);
        if (dt && (((*dt)[d.context ? 1 : 0] >> 14) & 1u)) { const uint64_t* tk = date_tkeys.find(d.target_id); date_last[tk ? *tk : uint64_t(d.target_id)] = ord; }
      }
      p += r.bytes;
    }
  }
  std::vector<std::pair<uint32_t, uint32_t>> seg_buf;
  void sv_drop(const Target* t) { if (t == sv_T || t == sv_Z) sv_stale = false; if (sv_valid && (t == sv_T || t == sv_Z)) { sv_valid = false; st.stencil_invalid++; } } std::unordered_map<uint64_t, uint64_t> ucache;   // uniform dedupe within one submission
  DrawU last_u{}; uint64_t last_u_off = ~0ull;   // GS run 5 (doc 7): consecutive identical uniforms skip the hash
  uint64_t uniform(const DrawU& uu) {
    if (last_u_off != ~0ull && last_u_off >= ubuf.base && std::memcmp(ubuf.at(last_u_off), &uu, sizeof uu) == 0) { st.uniforms_reused++; return last_u_off; }
    const uint64_t h = XXH3_64bits(&uu, sizeof uu); uint64_t o;
    if (auto it = ucache.find(h); it != ucache.end() && it->second >= ubuf.base && std::memcmp(ubuf.at(it->second), &uu, sizeof uu) == 0) { o = it->second; st.uniforms_reused++; }
    else {
      o = alloc(ubuf, wgsl21 ? 512u : kSlot, kSlot); std::memcpy(ubuf.at(o), &uu, sizeof uu);
      ucache[h] = o;
    }
    last_u = uu; last_u_off = o; return o;
  }
  static uint32_t tile_of(int32_t x, int32_t y) { return uint32_t(std::clamp(y, 0, 2047) >> 5) * 64u + uint32_t(std::clamp(x, 0, 2047) >> 5); }
  bool pb_overlaps(const Poly& q) {
    const Box& b = q.box; if (!box_overlap(pb.bb, b)) return false;
    for (int32_t ty = std::clamp(b.y0, 0, 2047) >> 5; ty <= (std::clamp(b.y1, 0, 2047) >> 5); ty++)
      for (int32_t tx = std::clamp(b.x0, 0, 2047) >> 5; tx <= (std::clamp(b.x1, 0, 2047) >> 5); tx++)
        for (uint32_t id : pb.grid[uint32_t(ty) * 64u + uint32_t(tx)]) if (poly_overlap(q, pb.polys[id])) return true;
    return false;
  }
  void pb_add(const Poly& q) {
    const uint32_t id = uint32_t(pb.polys.size()); pb.polys.push_back(q);
    const Box& b = q.box; pb.bb = {std::min(pb.bb.x0, b.x0), std::min(pb.bb.y0, b.y0), std::max(pb.bb.x1, b.x1), std::max(pb.bb.y1, b.y1)};
    for (int32_t ty = std::clamp(b.y0, 0, 2047) >> 5; ty <= (std::clamp(b.y1, 0, 2047) >> 5); ty++)
      for (int32_t tx = std::clamp(b.x0, 0, 2047) >> 5; tx <= (std::clamp(b.x1, 0, 2047) >> 5); tx++) {
        auto& g = pb.grid[uint32_t(ty) * 64u + uint32_t(tx)]; if (g.empty()) pb.touched.push_back(uint32_t(ty) * 64u + uint32_t(tx)); g.push_back(id); }
  }
  void close_batch() {
    if (!pb.open) return;
    pb.open = false;
    Target* T = pb.T; Target* Z = pb.Z;
    if (!pb.cmds.empty()) {
      end_pass_raw();
      Box bb = pb.bb; bb.x0 -= 1; bb.y0 -= 1; bb.x1 += 1; bb.y1 += 1;   // at scale > 1 the GPU coverage of a GS pixel edge can reach one GS pixel further
      if (pb.mode == 1) stencil_fill(T, Z, bb); else copy_snap(T, bb);
      if (prof_sig) pass_sig = pb.sig;
      begin_pass(T, Z, pb.cat);
      for (const BCmd& c : pb.cmds) emit(*c.pipe, c.key, c.g1, c.dyn, c.sx, c.sy, c.sw, c.sh, c.bconst, c.fix, c.first, c.count, c.sref);
      end_pass_raw();
      if (pb.mode == 1) st.stencil_runs++; else st.rmw_batches++;
    }
    pb.mode = 0;
    for (uint32_t t : pb.touched) pb.grid[t].clear();
    pb.touched.clear(); pb.polys.clear(); pb.cmds.clear();
  }
  void flush() {
#ifndef NIMBUS_FINAL_RELEASE
    const auto ft0 = std::chrono::steady_clock::now();
    struct Acc { double& d; std::chrono::steady_clock::time_point t; ~Acc() { d += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count(); } } facc{st.ms_flush, ft0};
#endif
    end_pass();
    if (sub_on) { sub_flush(); return; }   // 2.1 (kGs21SubmitThread): the same work, recorded for the submit thread
#ifndef NIMBUS_FINAL_RELEASE
    const auto fp0 = std::chrono::steady_clock::now();
#endif
    auto cb = enc.Finish();
#ifndef NIMBUS_FINAL_RELEASE
    const auto fp1 = std::chrono::steady_clock::now();
#endif
    for (auto& s : pal_stage) queue.WriteBuffer(pal, uint64_t(s.first) * 1024, s.second.data(), 1024);
    pal_stage.clear(); pal_used_since_flush = 0; submit_id++; slot_used[pal_cur] = submit_id;
    ubuf.write(queue); ring.write(queue); if (rows21) ibuf.write(queue); ucache.clear(); last_u_off = ~0ull;
    wgpu::CommandBuffer cbs[2]; uint32_t ncb = 0;
    if (vcur && !vbuf.stage.empty()) {   // the vertices the draws wrote into mapped memory go to the vertex buffer first in this submission
      vcur->p = nullptr; vcur->b.Unmap();
      // copy sizes rounded to 4 KiB: Mesa ANV finds a divisor of the size by trial division, an awkward size cost 14 ms of CPU in the submit (the extra bytes are unused)
      uint64_t csize = (uint64_t(vbuf.stage.size()) + 4095u) & ~uint64_t(4095u); if (vbuf.base + csize > vbuf.cap || csize > kVStage) csize = vbuf.stage.size();
      wgpu::CommandEncoder ce = dev.CreateCommandEncoder(); ce.CopyBufferToBuffer(vcur->b, 0, vbuf.buf, vbuf.base, csize); cbs[ncb++] = ce.Finish();
      vbuf.base += vbuf.stage.size(); vbuf.stage.clear(); if (vbuf.base + (1u << 20) > vbuf.cap) vbuf.base = 0;
    } else { vbuf.stage.clear(); }
    cbs[ncb++] = cb;
#ifndef NIMBUS_FINAL_RELEASE
    const auto fp2 = std::chrono::steady_clock::now();
#endif
    queue.Submit(ncb, cbs); st.submits++;
#ifndef NIMBUS_FINAL_RELEASE
    const auto fp3 = std::chrono::steady_clock::now();
#endif
#ifndef NIMBUS_FINAL_RELEASE
    st.ms_fl_finish += std::chrono::duration<double, std::milli>(fp1 - fp0).count(); st.ms_fl_writes += std::chrono::duration<double, std::milli>(fp2 - fp1).count(); st.ms_fl_submit += std::chrono::duration<double, std::milli>(fp3 - fp2).count();
#endif
    if (vcur && !vcur->p) {   // ready again once this submission is done with it
      std::shared_ptr<VBlock> b; for (auto& q : vpool) if (q.get() == vcur) b = q;   // the callback owns a reference: it can still fire while the device shuts down
      b->state.store(1); vcur = nullptr; vbuf.ext = nullptr;
      b->b.MapAsync(wgpu::MapMode::Write, 0, kVStage, wgpu::CallbackMode::AllowProcessEvents, [b](wgpu::MapAsyncStatus s, wgpu::StringView) { if (s == wgpu::MapAsyncStatus::Success) { b->p = static_cast<uint8_t*>(b->b.GetMappedRange(0, kVStage)); b->state.store(0); } else b->state.store(2); });
    }
    enc = dev.CreateCommandEncoder();
  }
  // Vertex staging: a small pool of persistently mapped buffers. Draws write straight into one; at submit it is copied to the vertex buffer and mapped again for reuse,
  // so a frame's vertices cost one copy and no allocation (WriteBuffer made a new zero-filled staging buffer per large write). (VBlock, kVStage: above, with SubFlush)
  static constexpr size_t kVBlocks = 12;
  std::vector<std::shared_ptr<VBlock>> vpool; VBlock* vcur = nullptr;
  void vblock_acquire() {
    if (vcur) return;
    for (;;) {
      if (!sub_on) inst.ProcessEvents();   // 2.1: with the flag the submit thread processes Dawn's events after every submit (ProcessEvents takes Dawn's lock)
      for (auto& b : vpool) if (b->state.load() == 0 && b->p) { vcur = b.get(); vbuf.ext = b->p; return; }
      if (vpool.size() < kVBlocks) {
        auto nb = std::make_shared<VBlock>(); wgpu::BufferDescriptor bd; bd.label = "gscore vertex staging"; bd.size = kVStage; bd.usage = wgpu::BufferUsage::MapWrite | wgpu::BufferUsage::CopySrc; bd.mappedAtCreation = true;
        nb->b = dev.CreateBuffer(&bd); nb->p = static_cast<uint8_t*>(nb->b.GetMappedRange(0, kVStage)); vpool.push_back(std::move(nb)); continue;
      }
      if (sub_on) inst.ProcessEvents();   // 2.1: every block is with the submit thread or the GPU: deliver the callbacks of the finished ones
      std::this_thread::yield();   // every block is with the GPU: wait for the oldest
    }
  }
  uint64_t alloc(Ring& r, uint64_t n, uint64_t align) {
    uint64_t o = r.alloc(n, align);
    if (o == UINT64_MAX) { { if (dbg_copies) dbg_fl[0]++; flush(); } o = r.alloc(n, align); }
    if (o == UINT64_MAX) { r.base = 0; o = r.alloc(n, align); }   // right after a submit the whole ring is free
    if (o == UINT64_MAX) { std::fprintf(stderr, "[gscore] HW ring overflow (%llu bytes)\n", (unsigned long long)n); std::abort(); }
    return o;
  }
  // vertices: offsets are multiples of the vertex size from the buffer start (deferred batches bind the whole buffer and use firstVertex)
  uint64_t alloc_v(uint64_t n, uint64_t a = sizeof(HwVertex)) {
    auto try_alloc = [&]() -> uint64_t { vblock_acquire(); uint64_t off = ((vbuf.base + vbuf.stage.size() + a - 1) / a) * a; if (off + n > vbuf.cap || off + n - vbuf.base > kVStage) return UINT64_MAX; vbuf.stage.resize(off + n - vbuf.base, 0); return off; };
    uint64_t o = try_alloc();
    if (o == UINT64_MAX) { { if (dbg_copies) dbg_fl[0]++; flush(); } o = try_alloc(); }
    if (o == UINT64_MAX) { vbuf.base = 0; o = try_alloc(); }
    if (o == UINT64_MAX) { std::fprintf(stderr, "[gscore] HW vertex ring overflow (%llu bytes)\n", (unsigned long long)n); std::abort(); }
    return o;
  }
  uint64_t job(const JobU& j) { const uint64_t o = alloc(ubuf, kSlot, kSlot); std::memcpy(ubuf.at(o), &j, sizeof j); return o; }

  // ------------------------------------------------------------------ direct-core state (records, uploads, display; no GS memory)
  GsStats cs;   // walker counters (GsRenderStats::core)
  std::map<std::string, uint64_t> traps;
  void trap(const char* what) { auto& n = traps[what]; if (n++ == 0) std::fprintf(stderr, "[gscore] UNIMPLEMENTED/APPROX: %s (counted; logged once)\n", what); }
  Gen<NimbusGsState> states; Gen<NimbusGsStateExt> exts; Gen<NimbusGsTarget> trecs; Gen<TexRec> texrecs;
  std::unordered_map<uint32_t, UpEntry> ups;
  NimbusGsDisplay disp1{}; NimbusGsDisplay2 disp2{}; bool have_disp1 = false, have_disp2 = false; uint64_t last_dispfb1 = 0;
  NimbusGsTarget last_target{}; bool have_last_target = false; DisplayRect display;
  std::unordered_map<uint64_t, Target*> tmap;   // (depth, bp, fbw, psm) -> target
  Target* tgt_by_id(int32_t id) { for (auto& t : targets) if (t->id == id) return t.get(); return nullptr; }

  // ------------------------------------------------------------------ targets
  uint64_t target_gen = 1;   // any target made, dropped or resized (the BT3 plan memo holds target pointers)
  void create_textures(Target* t) {
    sv_drop(t); target_gen++;
    const uint32_t W = t->w * t->scale, H = t->h * t->scale;
    if (t->depth) {
      t->tex = texture(W, H, zfmt, wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopySrc, "gscore depth target");
      t->snap = nullptr; t->snap_view = nullptr;
    } else {
      wgpu::TextureUsage usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopySrc | wgpu::TextureUsage::CopyDst;
      // The native BT3 backend never binds colour targets as storage images. Keep
      // the render/sample/copy usage of the MIT native backends, not the removed
      // GS-memory compute path's storage-image allocation requirements.
      if (!rows21) usage |= wgpu::TextureUsage::StorageBinding;
      t->tex = texture(W, H, wgpu::TextureFormat::RGBA8Unorm, usage, "gscore colour target");
      // the RMW snapshot is created WITH its target (1.7 rule: GPU objects > 1 MB are never created mid-scene on their own)
      t->snap = texture(W, H, wgpu::TextureFormat::RGBA8Unorm, wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst, "gscore target snapshot");
      t->snap_view = t->snap.CreateView();
    }
    t->view = t->tex.CreateView(); t->loaded = false; t->snap_ok = false; t->spare = nullptr; t->spare_view = nullptr; t->m_read = 0;
    if (t->depth && has_ds8) { wgpu::TextureViewDescriptor vd; vd.aspect = wgpu::TextureAspect::DepthOnly; t->bview = t->tex.CreateView(&vd); } else t->bview = t->view;
    bg1_clear();
  }
  // GS run 5 lever 2048: offscreen work targets (blur/glow/shadow buffers narrower than the displayed buffer) stay at 1x; their samplers
  // already carry the target's own scale (tscale). Never in exact mode; the displayed buffer, its width class and depth follow the colour target.
  unsigned target_scale_for(bool depth, uint32_t bp, uint32_t fbw) const {
    if (depth || exact || scale == 1 || !lv(L_WORK_1X)) return scale;
    const DisplayRect& d = display;
    if (!d.valid || bp == d.bp) return scale;
    return fbw < std::max(1u, d.bw) * 64u ? 1u : scale;
  }
  Target* get_target(bool depth, uint32_t bp, uint32_t fbw, uint32_t psm, uint32_t need_h, unsigned want = 0) {
    fbw = std::clamp<uint32_t>(fbw, 64u, 2048u);
    need_h = std::clamp<uint32_t>((need_h + 31u) & ~31u, 32u, 2048u);
    if (!want) want = target_scale_for(depth, bp, fbw);
    const uint64_t tk = uint64_t(depth) | uint64_t(bp) << 1 | uint64_t(fbw) << 20 | uint64_t(psm) << 40;
    if (lv(L_TARGET_MAP)) {   // GS run 5 (doc 8 item 13): keyed lookup instead of a scan
      auto it = tmap.find(tk);
      if (it != tmap.end()) { Target* t = it->second;
        if (t->scale == want) { t->used_frame = frame_no; if (need_h > t->h) grow(t, need_h); return t; }
        drop_target(t); st.target_rescales++; }
    } else
    for (auto& t : targets)
      if (t->depth == depth && t->bp == bp && t->fbw == fbw && t->psm == psm) {
        if (t->scale != want) { drop_target(t.get()); st.target_rescales++; break; }   // recreated below at the wanted scale
        t->used_frame = frame_no;
        if (need_h > t->h) grow(t.get(), need_h);
        return t.get();
      }
    auto t = std::make_unique<Target>();
    t->id = next_tid++; t->depth = depth; t->bp = bp; t->fbw = fbw; t->psm = psm; t->w = fbw; t->h = need_h; t->scale = want; t->used_frame = frame_no;
    if (want != scale) st.targets_1x++;
    create_textures(t.get());
    st.targets++;
    if (dbg_targets) std::fprintf(stderr, "[gscore] target %d %s bp %u fbw %u psm 0x%x h %u scale %u frame %llu\n", t->id, depth ? "Z" : "C", bp, fbw, psm, t->h, t->scale, (unsigned long long)frame_no);
    tmap[tk] = t.get(); targets.push_back(std::move(t));
    return targets.back().get();
  }
  void grow(Target* t, uint32_t h) {   // a taller target keeps its rows (copied into the new texture)
    wgpu::Texture old = t->tex; const uint32_t oh = t->h * t->scale, ow = t->w * t->scale; const bool had = t->loaded;
    t->h = h; create_textures(t); st.target_grows++;
    if (had && old) { end_pass(); wgpu::TexelCopyTextureInfo a{}, b{}; a.texture = old; b.texture = t->tex; wgpu::Extent3D e{ow, oh, 1}; enc.CopyTextureToTexture(&a, &b, &e); t->loaded = true; }
  }
  void drop_target(Target* t) {
    sv_drop(t); target_gen++;
    bg1_clear();
    for (auto it = tmap.begin(); it != tmap.end(); ++it) if (it->second == t) { tmap.erase(it); break; }
    targets.erase(std::remove_if(targets.begin(), targets.end(), [&](const std::unique_ptr<Target>& x) { return x.get() == t; }), targets.end());
  }
  // A fresh GPU texture is zero-initialised by WebGPU, which is what unwritten GS memory reads as: nothing to load.
  void ensure_valid(Target* t) { if (t->loaded) return; end_pass(); sv_drop(t); t->loaded = true; t->snap_ok = false; st.target_loads++; }
  void drop_all_targets() { while (!targets.empty()) drop_target(targets.back().get()); }
  // 2.2 (kGs21DepthAlias, precompile header): a depth target about to be bound takes the stored words of its colour twin (the same buffer
  // drawn as a picture with FRAME PSM Z24/Z32: same bp, fbw and psm) when the twin was drawn after it: one depth-only pass, ALWAYS, written.
  void depth_from_colour(Target* Z) {
    if (!Z->depth || (Z->psm != PSMZ32 && Z->psm != PSMZ24)) return;
    const auto it = tmap.find(uint64_t(Z->bp) << 1 | uint64_t(Z->fbw) << 20 | uint64_t(Z->psm) << 40);
    if (it == tmap.end()) return;
    Target* C = it->second;
    if (C->depth || C->wseq <= Z->wseq) return;
    end_pass(); ensure_valid(C); ensure_valid(Z);
    PresU u{}; u.r0[2] = Z->psm == PSMZ32 ? 1u : 0u; u.r1[0] = float(C->scale) / float(Z->scale); u.r1[1] = Z->psm == PSMZ32 ? 1.0f / 4294967296.0f : 1.0f / 16777216.0f;
    const uint64_t o = alloc(ubuf, kSlot, kSlot); std::memcpy(ubuf.at(o), &u, sizeof u);
    wgpu::RenderPassDepthStencilAttachment da; da.view = Z->view; da.depthLoadOp = wgpu::LoadOp::Load; da.depthStoreOp = wgpu::StoreOp::Store;
    if (has_ds8) { da.stencilLoadOp = wgpu::LoadOp::Load; da.stencilStoreOp = wgpu::StoreOp::Store; }
    wgpu::RenderPassDescriptor rp; rp.colorAttachmentCount = 0; rp.colorAttachments = nullptr; rp.depthStencilAttachment = &da;
    pass = enc.BeginRenderPass(&rp); pass_c = nullptr; pass_z = Z; st.passes++;
    pass.SetPipeline(p_d2c);
    wgpu::BindGroupEntry b0{}; b0.binding = 0; b0.buffer = ubuf.buf; b0.offset = o; b0.size = sizeof(PresU);
    wgpu::BindGroupDescriptor bd; bd.layout = p_d2c.GetBindGroupLayout(0); bd.entryCount = 1; bd.entries = &b0; pass.SetBindGroup(0, dev.CreateBindGroup(&bd));
    wgpu::BindGroupEntry t1e{}; t1e.binding = 0; t1e.textureView = C->view;
    wgpu::BindGroupDescriptor b1d; b1d.layout = p_d2c.GetBindGroupLayout(1); b1d.entryCount = 1; b1d.entries = &t1e; pass.SetBindGroup(1, dev.CreateBindGroup(&b1d));
    pass.SetScissorRect(0, 0, Z->w * Z->scale, Z->h * Z->scale);
    pass.Draw(3, 1, 0, 0);
    pass.End(); pass = nullptr; pass_c = pass_z = nullptr; ps = PassState{}; pd = PendDraw{};
    sv_drop(Z); Z->snap_ok = false; Z->wseq = C->wseq; d2c_n++;
    { static const long d2c_dump = NIMBUS_DEVENV("GSCORE_DBG_D2C") ? std::atol(NIMBUS_DEVENV("GSCORE_DBG_D2C")) : -1;   // 2.2 dev: dump the colour twin of the N-th conversion (and its depth twin's colour-side source, the scene depth read)
      if (d2c_dump > 0 && long(d2c_n) == d2c_dump) dbg_dump_t(C, C->bp, 900000u + uint32_t(d2c_n)); }
    if (d2c_n % 600u == 1u) std::fprintf(stderr, "[gscore] depth from colour (kGs21DepthAlias): %llu passes, %llu Z-texture reads\n", (unsigned long long)d2c_n, (unsigned long long)ztex_n);
  }

  // ------------------------------------------------------------------ CLUT
  // GS run 3: palette slots are content-addressed (IW reloads the same CLUT before most of its ~1800 draws per fight frame): a CPU CLUT
  // whose 1 KB content is already in a slot reuses it; a new slot is never one that a draw of the open submission still reads.
  std::array<uint64_t, kPalSlots> slot_hash{}, slot_used{}; std::unordered_map<uint64_t, uint32_t> pal_by_hash; uint64_t submit_id = 1; uint32_t pal_rr = 0;
  uint32_t next_pal_slot() {
    for (int pass_no = 0; pass_no < 2; pass_no++) {
      for (uint32_t k = 0; k < kPalSlots; k++) {
        const uint32_t sl = (pal_rr + 1 + k) % kPalSlots;
        if (slot_used[sl] == submit_id || sl == pal_cur) continue;
        pal_rr = sl;
        if (slot_hash[sl]) { auto it = pal_by_hash.find(slot_hash[sl]); if (it != pal_by_hash.end() && it->second == sl) pal_by_hash.erase(it); slot_hash[sl] = 0; }
        slot_used[sl] = submit_id; return sl;
      }
      { if (dbg_copies) dbg_fl[1]++; flush(); }   // every slot is read by the open submission
    }
    std::fprintf(stderr, "[gscore] palette slots exhausted\n"); std::abort();
  }
  static uint32_t clut_entry(const NimbusGsTexture& t, const Texa& ta, const uint16_t* hw, uint32_t i) {
    const bool t8 = t.psm == PSMT8 || t.psm == PSMT8H;
    if (t.cpsm == 0 || t.cpsm == 1) { const uint32_t slot = ((t8 ? 0u : (t.csa & 15u) * 16u) + i) & 255u; return uint32_t(hw[slot]) | uint32_t(hw[256 + slot]) << 16; }
    return expand16(hw[((t.csa & 31u) * 16u + i) & 511u], ta);
  }
  static constexpr uint32_t kResCluts = 8192;
  std::vector<ResClut> res_cluts = std::vector<ResClut>(kResCluts); uint32_t res_clut_epoch = ~0u; uint64_t res_clut_missing = 0, res_clut_held = 0;
  ResClut* res_clut(uint64_t name, bool add) {
    for (uint32_t i = uint32_t(name >> 24) & (kResCluts - 1u), n = 0; n < kResCluts; i = (i + 1u) & (kResCluts - 1u), n++) {
      ResClut& e = res_cluts[i]; if (e.name == name) return &e;
      if (!e.name) { if (!add) return nullptr; e.name = name; res_clut_held++; return &e; }
    }
    return nullptr;
  }
  // XXH3 of a palette's 1 KB: remembered for a resident palette (its bytes never change under its name), computed for any other
  uint64_t hw_hash(const uint16_t* hw) {
    const uint8_t* lo = reinterpret_cast<const uint8_t*>(res_cluts.data()); const uint8_t* q = reinterpret_cast<const uint8_t*>(hw);
    if (q >= lo && q < lo + res_cluts.size() * sizeof(ResClut)) {
      ResClut& e = res_cluts[size_t(q - lo) / sizeof(ResClut)];
      if (hw == e.hw) { if (!e.hw_hashed) { e.h_hw = XXH3_64bits(hw, 1024); e.hw_hashed = true; } return e.h_hw; }
      if (hw == e.base) { if (!e.base_hashed) { e.h_base = XXH3_64bits(hw, 1024); e.base_hashed = true; } return e.h_base; }
    }
    return XXH3_64bits(hw, 1024);
  }
  struct ClutMemoE { uint64_t key = 0, hash = 0, hash_rgb = 0; int lo = 0, hi = 255; bool has = false; };   // hash_rgb (2.1, kGs21KeyColours): every alpha byte zero
  ClutMemoE clut_memo_[64];
  const uint16_t* cm_hw = nullptr; uint64_t cm_p = 0; ClutMemoE* cm_e = nullptr;   // the console side reuses one blob copy while the CLUT is unchanged: same pointer, same answer, no hash
  ClutMemoE& clut_memo(const NimbusGsTexture& t, const Texa& ta, const uint16_t* hw) {
    const uint64_t pk = uint64_t(t.csa & 31u) | uint64_t(t.cpsm & 15u) << 8 | uint64_t(t.psm & 63u) << 16 | uint64_t(ta.ta0 & 255u) << 24 | uint64_t(ta.ta1 & 255u) << 32 | uint64_t(ta.aem & 1u) << 40;
    if (hw == cm_hw && pk == cm_p) return *cm_e;
    const uint64_t k = mix64(hw_hash(hw), pk) | 1u;
    ClutMemoE& e = clut_memo_[k & 63u]; cm_hw = hw; cm_p = pk; cm_e = &e;
    if (e.key != k) { e = ClutMemoE{}; e.key = k; }
    if (!e.has) {
      const uint32_t cnt = (t.psm == PSMT8 || t.psm == PSMT8H) ? 256u : 16u; uint8_t buf[1024]; int a = 0, l = 255;
      for (uint32_t i = 0; i < cnt; i++) { const uint32_t v = clut_entry(t, ta, hw, i); buf[i * 4] = uint8_t(v); buf[i * 4 + 1] = uint8_t(v >> 8); buf[i * 4 + 2] = uint8_t(v >> 16); buf[i * 4 + 3] = uint8_t(v >> 24);
        a = std::max(a, int(v >> 24)); l = std::min(l, int(v >> 24)); }
      e.hash = XXH64(buf, cnt * 4, 0); e.lo = l; e.hi = a; e.has = true;
      if (gs21 & precompile::kGs21KeyColours) { for (uint32_t i = 0; i < cnt; i++) buf[i * 4 + 3] = 0; e.hash_rgb = XXH64(buf, cnt * 4, 0); }
    }
    return e;
  }
  // 2.1 (kGs21KeyColours): the change colour sprites made to a palette (hw) against the palette as uploaded (base), as one per-channel
  // c * a + b over every entry of the texture: ok when the fit reproduces every colour within 2 of 255 (SLUS21678 fade 0x64, tint / flash
  // 0x68), or a channel became one value in every entry (the dim sprite 0x44 at alpha over 0x80 clamps the palette to flat red), and the
  // alpha is unchanged (the HD texture's alpha is the original texel's) or became one value in every entry (the dim sprite writes its own).
  // Memoised by both palettes' contents.
  struct TintE { uint64_t key = 0; bool ok = false, ident = true; float a[4] = {1, 1, 1, 1}, b[4] = {0, 0, 0, 0}; uint8_t why = 0, wch = 0; uint16_t wi = 0; };   // why (dev key log): 1 entry wi's alpha changed (not to one value), 2 channel wch misses at entry wi
  TintE tint_memo_[64];
  const TintE& tint_of(const NimbusGsTexture& t, const Texa& ta, const uint16_t* hw, const uint16_t* base) {
    const uint64_t k = mix64(mix64(hw_hash(hw), hw_hash(base)), uint64_t(t.psm) | uint64_t(t.csa) << 8 | uint64_t(t.cpsm) << 16) | 1u;
    TintE& e = tint_memo_[k & 63u]; if (e.key == k) return e;
    e = TintE{}; e.key = k;
    const uint32_t cnt = (t.psm == PSMT8 || t.psm == PSMT8H) ? 256u : 16u;
    uint32_t fv[256], bv[256]; int achg = -1; bool aone = true;
    for (uint32_t i = 0; i < cnt; i++) { fv[i] = clut_entry(t, ta, hw, i); bv[i] = clut_entry(t, ta, base, i); if (achg < 0 && (fv[i] >> 24) != (bv[i] >> 24)) achg = int(i); if ((fv[i] >> 24) != (fv[0] >> 24)) aone = false; }
    if (achg >= 0 && !aone) { e.why = 1; e.wi = uint16_t(achg); return e; }
    if (achg >= 0) { e.a[3] = 0.0f; e.b[3] = float(double(fv[0] >> 24) / 255.0); e.ident = false; }
    for (int ch = 0; ch < 3; ch++) {
      double n = 0, sb = 0, sf = 0, sbb = 0, sbf = 0;
      for (uint32_t i = 0; i < cnt; i++) { const double f = (fv[i] >> (8 * ch)) & 255u, b = (bv[i] >> (8 * ch)) & 255u; if (f <= 0.0 || f >= 255.0) continue; n += 1; sb += b; sf += f; sbb += b * b; sbf += b * f; }
      double a = 1.0, c = 0.0;
      if (n >= 2 && n * sbb - sb * sb > 1e-6) { a = (n * sbf - sb * sf) / (n * sbb - sb * sb); c = (sf - a * sb) / n; }
      else if (n >= 1) c = (sf - sb) / n;
      for (uint32_t i = 0; i < cnt; i++) {
        const double f = (fv[i] >> (8 * ch)) & 255u, b = (bv[i] >> (8 * ch)) & 255u, pr = std::clamp(std::round(a * b + c), 0.0, 255.0);
        if (std::fabs(pr - f) <= 2.0) continue;
        bool one = true; for (uint32_t j = 1; j < cnt && one; j++) one = ((fv[j] >> (8 * ch)) & 255u) == (fv[0] >> (8 * ch) & 255u);
        if (!one) { e.why = 2; e.wch = uint8_t(ch); e.wi = uint16_t(i); return e; }
        a = 0.0; c = double((fv[0] >> (8 * ch)) & 255u); break;   // one value in every entry: the HD texel is that value
      }
      e.a[ch] = float(a); e.b[ch] = float(c / 255.0); if (std::fabs(a - 1.0) > 1e-3 || std::fabs(c) > 0.5) e.ident = false;
    }
    e.ok = true; return e;
  }
  static uint32_t half2(float lo, float hi) {   // two IEEE binary16 (round to nearest) in one word, lo first (WGSL unpack2x16float)
    auto h = [](float v) -> uint32_t { uint32_t x; std::memcpy(&x, &v, 4); const uint32_t s = (x >> 16) & 0x8000u; int32_t ex = int32_t((x >> 23) & 255u) - 127 + 15; uint32_t m = x & 0x7FFFFFu;
      if (ex <= 0) return s; if (ex >= 31) return s | 0x7C00u; uint32_t r = s | uint32_t(ex) << 10 | m >> 13; if ((m & 0x1FFFu) > 0x1000u || ((m & 0x1FFFu) == 0x1000u && (r & 1u))) r++; return r; };
    return h(lo) | h(hi) << 16;
  }
  // KEYS-V2 identity: the upload hash named by the console side (one complete upload at exactly this address and PSM) and the CLUT hash
  bool texture_key_ids(const NimbusGsTexture& t, const Texa& ta, const TexRec& tr, uint64_t* uh, uint64_t* chh) {
    if (t.psm != PSMCT32 && t.psm != PSMT8 && t.psm != PSMT4) { cs.keys_unsupported_psm++; return false; }
    if (!tr.has_src || tr.src.kind != NGS_SRC_UPLOAD || !(tr.src.flags & NGS_SRC_F_KEYED)) { cs.keys_no_upload++; return false; }
    *uh = tr.src.texel_hash; *chh = t.psm != PSMCT32 ? clut_memo(t, ta, tr.hw).hash : 0; cs.keys_made++; return true;   // the full CLUT hash (cache key); the key string: key_clut_hash
  }
  // The pack key string of these ids (KEYS-V2); 2.1 kGs21KeyColours: an indexed texture's CLUT part is the colours-only hash
  void hd_key_string(const NimbusGsTexture& t, const Texa& ta, const uint16_t* hw, uint64_t uh, uint64_t chh, char* key, size_t n) {   // hw: the palette the key names
    const uint64_t kch = (gs21 & precompile::kGs21KeyColours) && t.psm != PSMCT32 ? clut_memo(t, ta, hw).hash_rgb : chh;
    if (t.psm == PSMCT32) std::snprintf(key, n, "tex1_%ux%u_%016llx_0", unsigned(t.w), unsigned(t.h), (unsigned long long)uh);
    else std::snprintf(key, n, "tex1_%ux%u_%016llx_%016llx_%u", unsigned(t.w), unsigned(t.h), (unsigned long long)uh, (unsigned long long)kch, unsigned(t.psm));
  }
  std::unordered_set<std::string> keylog_seen;   // dev (GSCORE_HD_KEYLOG)
  std::unordered_set<uint64_t> hd_seen;
  void note_hd_unique(uint64_t hk) { if (hd_seen.insert(hk).second) st.hd_unique++; }
  // The texture's texels from the uploads that cover it (oldest first, newer overwrite): texture pixel -> its page -> the upload that holds
  // that page (gs_upload_map.h). Pixels no upload covers are 0, like unwritten GS memory.
  uint32_t decode_texel(const NimbusGsTexture& t, const Texa& ta, const uint16_t* hw, uint32_t raw, uint32_t word) {   // decode_upload_tex's switch, for its by-block loop
    switch (t.psm) {
      case PSMCT32: case PSMZ32: return word;
      case PSMCT24: case PSMZ24: return (word & 0xFFFFFFu) | ((ta.aem && (word & 0xFFFFFFu) == 0) ? 0u : ta.ta0) << 24;
      case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: return expand16(raw & 0xFFFFu, ta);
      case PSMT8: return clut_entry(t, ta, hw, raw & 255u);
      case PSMT4: return clut_entry(t, ta, hw, raw & 15u);
      case PSMT8H: return clut_entry(t, ta, hw, (word >> 24) & 255u);
      case PSMT4HL: return clut_entry(t, ta, hw, (word >> 24) & 15u);
      case PSMT4HH: return clut_entry(t, ta, hw, (word >> 28) & 15u);
      default: return 0;
    }
  }
  bool decode_upload_tex(const TexRec& tr, const Texa& ta, std::vector<uint32_t>* out) {
    const NimbusGsTexture& t = tr.t; const uint32_t w = std::max<uint32_t>(1, t.w), h = std::max<uint32_t>(1, t.h);
    out->assign(size_t(w) * h, 0);
    if (!tr.has_src || tr.src.kind != NGS_SRC_UPLOAD) return false;
    const uint32_t tcls = gsu_class(t.psm); if (!tcls) return false;
    bool any = false;
    for (uint32_t k = 0; k < tr.src.n_up && k < 8; k++) {
      auto it = ups.find(tr.src.up_id[k]);
      if (it == ups.end()) { trap("texture names an upload the renderer never received"); { static const bool dbgm = NIMBUS_DEVENV("GSCORE_DBG_TEX") != nullptr; static int sm = 0; if (dbgm && sm++ < 16) std::fprintf(stderr, "[gscore] missing upload f%llu: tex %u tbp0 %u tbw %u psm 0x%x %ux%u names id %u (%u of %u), %zu uploads known\n", (unsigned long long)frame_no, t.id, t.tbp0_block, t.tbw, t.psm, t.w, t.h, tr.src.up_id[k], k, tr.src.n_up, ups.size()); } continue; }
      const UpEntry& U = it->second; const NimbusGsUpload& H = U.h;
      if (gsu_class(H.dpsm) != tcls) { trap("texture PSM layout differs from its upload (reinterpretation is not implemented in the direct core)"); continue; }
      // Decoded texels are cached by content, so the whole texture is decoded (a later draw may sample another part of it). An upload at the texture's own
      // address and width maps pixel for pixel, which keeps large declared sizes cheap (a 512x448 picture inside a 1024x1024 TEX0).
      const bool same_buf = H.dbp_block == t.tbp0_block && H.dbw == t.tbw;
      const uint32_t uu0 = same_buf ? std::min<uint32_t>(H.x, w) : 0, uu1 = same_buf ? std::min<uint32_t>(uint32_t(H.x) + H.w, w) : w;
      const uint32_t vv0 = same_buf ? std::min<uint32_t>(H.y, h) : 0, vv1 = same_buf ? std::min<uint32_t>(uint32_t(H.y) + H.h, h) : h;
      // 2.1 2026-11-13 (ki effects and character switches dip; RP5 probe: 4.8 ms per new texture, up to 33 ms a frame, all of it here): the
      // texture -> upload mapping (gsu_map: a block address, about ten divisions) was worked out for EVERY texel of the texture for EVERY upload,
      // and most texels are not in that upload at all. Inside one GS block the mapping is a plain offset (gs_upload_map.h: X = block X + u % bw,
      // Y = block Y + v % bh), so it is worked out once per block, a block that lies outside the upload is skipped whole, and the texels of
      // the others are read by that offset. The same texels get the same values. SLUS21678 only (rows21): the other games keep the loop below.
      const uint32_t bwp = gsu_bwpx(tcls), bhp = gsu_bhpx(tcls);
      const bool by_block = rows21 && !same_buf;
      for (uint32_t vb = by_block ? vv0 - vv0 % bhp : vv1; vb < vv1; vb += bhp) for (uint32_t ub = uu0 - uu0 % bwp; ub < uu1; ub += bwp) {
        uint32_t X0, Y0;
        if (!gsu_map(t.tbp0_block, t.tbw, tcls, H.dbp_block, H.dbw, tcls, ub, vb, &X0, &Y0)) continue;
        if (X0 + bwp <= H.x || Y0 + bhp <= H.y || X0 >= uint32_t(H.x) + H.w || Y0 >= uint32_t(H.y) + H.h) continue;   // no texel of the block is in the upload
        const uint32_t v_lo = std::max(vb, vv0), v_hi = std::min(vb + bhp, vv1), u_lo = std::max(ub, uu0), u_hi = std::min(ub + bwp, uu1);
        for (uint32_t v = v_lo; v < v_hi; v++) for (uint32_t u = u_lo; u < u_hi; u++) {
          uint32_t raw;
          if (!gsu_fetch(U.data.data(), H.dpsm, H.x, H.y, H.w, H.h, X0 + (u - ub), Y0 + (v - vb), &raw)) continue;
          uint32_t word = raw;
          if (H.dpsm == PSMT8H) word = raw << 24; else if (H.dpsm == PSMT4HL) word = (raw & 15u) << 24; else if (H.dpsm == PSMT4HH) word = (raw & 15u) << 28;
          (*out)[size_t(v) * w + u] = decode_texel(t, ta, tr.hw, raw, word); any = true;
        }
      }
      if (by_block) continue;
      for (uint32_t v = vv0; v < vv1; v++) for (uint32_t u = uu0; u < uu1; u++) {
        uint32_t X = u, Y = v, raw;
        if (!same_buf && !gsu_map(t.tbp0_block, t.tbw, tcls, H.dbp_block, H.dbw, tcls, u, v, &X, &Y)) continue;
        if (!gsu_fetch(U.data.data(), H.dpsm, H.x, H.y, H.w, H.h, X, Y, &raw)) continue;
        uint32_t word = raw;   // the 32-bit view of a CT32-class cell
        if (H.dpsm == PSMT8H) word = raw << 24; else if (H.dpsm == PSMT4HL) word = (raw & 15u) << 24; else if (H.dpsm == PSMT4HH) word = (raw & 15u) << 28;
        uint32_t px;
        switch (t.psm) {
          case PSMCT32: case PSMZ32: px = word; break;
          case PSMCT24: case PSMZ24: px = (word & 0xFFFFFFu) | ((ta.aem && (word & 0xFFFFFFu) == 0) ? 0u : ta.ta0) << 24; break;
          case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: px = expand16(raw & 0xFFFFu, ta); break;
          case PSMT8: px = clut_entry(t, ta, tr.hw, raw & 255u); break;
          case PSMT4: px = clut_entry(t, ta, tr.hw, raw & 15u); break;
          case PSMT8H: px = clut_entry(t, ta, tr.hw, (word >> 24) & 255u); break;
          case PSMT4HL: px = clut_entry(t, ta, tr.hw, (word >> 24) & 15u); break;
          case PSMT4HH: px = clut_entry(t, ta, tr.hw, (word >> 28) & 15u); break;
          default: px = 0; break;
        }
        (*out)[size_t(v) * w + u] = px; any = true;
      }
    }
    return any;
  }
  int palette_max_alpha(const TexRec& tr, const Texa& ta, int* amin = nullptr) {
    const ClutMemoE& e = clut_memo(tr.t, ta, tr.hw); if (amin) *amin = e.lo; return e.hi;
  }
  // mode 4 = an index read from a colour target (rt_index_texel), 5 / 6 = a shuffle's source (shuffle_texel): pal_slot is the CLUT's
  // palette slot (mode 4), dv / drange the depth target and its depth range (mode 6)
  struct TexSel { int mode = 0; wgpu::TextureView u, f, dv; uint32_t tfmt = 0; float tscale = 1, drange = 0; int max_alpha = 255, min_alpha = 0; const TexEntry* te = nullptr;   /* 2.2: the decoded upload's entry (its alpha cells) */ bool hd_linear = false; bool hd_repeat = false; Target* rt = nullptr; uint32_t pal_slot = 0;
                  bool tint = false; float tint_a[4] = {1, 1, 1, 1}, tint_b[4] = {0, 0, 0, 0}; };   // tint (2.1, mode 3): hd_tint's c * a + b (R G B A)
  // 2.1: the shuffle being drawn (try_shuffle sets it around its draw() call): its source target, which half it reads and which it writes
  struct ShuffleNow { bool on = false; Target* src = nullptr; uint32_t hs = 0, hd = 0; } shuffle_now;
  // 2.1: the render target an NGS_SRC_TARGET names. A 16-bit view the renderer never made (its draws were shuffles drawn into the 32-bit
  // buffer, try_shuffle) is that buffer.
  Target* target_of_src(const NimbusGsTexSrc& s) {
    auto key = [&](uint32_t psm) { return uint64_t(s.tgt_depth) | uint64_t(s.tgt_bp_block) << 1 | uint64_t(s.tgt_fbw) << 20 | uint64_t(psm) << 40; };
    if (auto it = tmap.find(key(s.tgt_psm)); it != tmap.end()) return it->second;
    if ((gs21 & precompile::kGs21Shuffle) && !s.tgt_depth && (s.tgt_psm == PSMCT16 || s.tgt_psm == PSMCT16S)) if (auto it = tmap.find(key(PSMCT32)); it != tmap.end()) { st.tex_view16_folded++; return it->second; }
    return nullptr;
  }
  // 2.1: the palette slot holding these 512 CLUT halfwords (content-addressed; written before the submit by flush())
  uint32_t pal_slot_of(const uint16_t* hw) {
    const uint64_t h = hw_hash(hw) | 1u;
    if (auto it = pal_by_hash.find(h); it != pal_by_hash.end() && slot_hash[it->second] == h) { slot_used[it->second] = submit_id; st.clut_reused++; return it->second; }
    const uint32_t sl = next_pal_slot();
    std::array<uint16_t, 512> a; std::memcpy(a.data(), hw, 1024); pal_stage.emplace_back(sl, a);
    slot_hash[sl] = h; pal_by_hash[h] = sl; st.clut_gpu++; return sl;
  }
  struct UploadSelection { uint64_t state = 0; TexSel tex; bool valid = false; };
  Gen<UploadSelection> upload_selections;
  uint64_t upload_selection_hits = 0, palette_transform_hits = 0;
  bool select_texture(const DrawCtx& c, Target* cur, TexSel* out) {
    const NimbusGsTexture& t = *c.texture; const Texa ta = texa_of(*c.state);
    static const TexRec none{}; const TexRec* trp = texrecs.find(t.id); const TexRec& tr = trp ? *trp : none;
    const bool indexed = psm_is_indexed(t.psm);
    const bool memo_upload = rows21 && tr.has_src && tr.src.kind == NGS_SRC_UPLOAD && !shuffle_now.on;
    const Test ai_at = test_reg(c.ctx ? c.state->test_2 : c.state->test_1);
    const bool ai_a0_passes = !ai_at.ate || ai_at.atst == 1u ||
                              (ai_at.atst == 2u && 0u < ai_at.aref) || ai_at.atst == 3u ||
                              (ai_at.atst == 4u && ai_at.aref == 0u) ||
                              (ai_at.atst == 5u && ai_at.aref == 0u) ||
                              (ai_at.atst == 7u && ai_at.aref != 0u);
    const bool ai_opaque_draw = (t.tcc == 0u) || (!c.abe() && ai_a0_passes);
    const uint64_t memo_state = mix64(uint64_t(ta.ta0) | uint64_t(ta.ta1) << 8 | uint64_t(ta.aem) << 16 | uint64_t(c.draw->prim_type) << 24 | uint64_t(tex1_reg(c.ctx ? c.state->tex1_2 : c.state->tex1_1).mmag) << 32 |
                                    uint64_t(ai_at.ate && ai_at.atst != 1) << 40 |   // (HD MIPS: an alpha-tested draw's view differs)
                                    (ai.mode != 0u ? ((uint64_t(ai.mode) << 42) | (ai_opaque_draw ? (1ull << 44) : 0ull)) : 0ull),
                                    c.ctx ? c.state->clamp_2 : c.state->clamp_1);
    if (memo_upload) if (const auto* m = upload_selections.find(t.id); m && m->valid && m->state == memo_state) {
      *out = m->tex; upload_selection_hits++; return true;
    }
    auto remember_upload = [&]() { if (memo_upload) { auto& m = upload_selections.put(t.id); m.state = memo_state; m.tex = *out; m.valid = true; } return true; };
    const uint32_t w = std::max<uint32_t>(1, t.w), h = std::max<uint32_t>(1, t.h);
    if (w > 2048 || h > 2048) return false;
    if (shuffle_now.on) {   // 2.1: a shuffle's source, read at the fragment's own pixel (try_shuffle proved the pairing)
      Target* S = shuffle_now.src; out->rt = S; out->tscale = float(S->scale); out->tfmt = shuffle_now.hs;
      out->max_alpha = int(std::max(ta.ta0, ta.ta1)); out->min_alpha = 0;
      if (S->depth) { out->mode = 6; out->dv = S->bview; out->drange = S->psm == PSMZ32 ? 4294967296.0f : 16777216.0f; }
      else { out->mode = 5; if (S == cur) { end_pass(); copy_snap(S, Box{0, 0, int32_t(S->w) - 1, int32_t(S->h) - 1}); S->snap_ok = false; out->f = S->snap_view; st.tex_feedback_copies++; } else out->f = S->view; }
      return true;
    }
    // 2.2 (kGs21DepthAlias): a depth target named as a Z-format texture of the same buffer, read at texel coordinates (texmode 8: the stored
    // Z word as GS bytes; Z16 views are not handled). A depth target can't be sampled while it is the open pass's attachment: that pass ends first.
    if ((gs21 & precompile::kGs21DepthAlias) && tr.has_src && tr.src.kind == NGS_SRC_TARGET && tr.src.tgt_depth && (t.psm == PSMZ32 || t.psm == PSMZ24)) {
      Target* S = target_of_src(tr.src);
      if (S && S->depth && S->bp == t.tbp0_block && S->fbw == t.tbw * 64u && (S->psm == PSMZ32 || S->psm == PSMZ24)) {
        if (pass_z == S || pass_c == S) end_pass();
        out->mode = 8; out->rt = S; out->tscale = float(S->scale); out->dv = S->bview; out->drange = S->psm == PSMZ32 ? 4294967296.0f : 16777216.0f;
        out->tfmt = t.psm == PSMZ24 ? 1u : 0u; out->max_alpha = 255; out->min_alpha = 0; ztex_n++;
        { static const bool dz = NIMBUS_DEVENV("GSCORE_DBG_D2C") != nullptr; static int nz = 0;   // 2.2 dev: what the Z texture read finds
          if (dz && nz < 6) { nz++; std::fprintf(stderr, "[d2c] ztex frame %llu: S id %d bp %u fbw %u psm %x %ux%u scale %u loaded %d wseq %llu (now %llu) | tex %ux%u tbw %u\n", (unsigned long long)frame_no, S->id, S->bp, S->fbw, S->psm, S->w, S->h, S->scale, int(S->loaded), (unsigned long long)S->wseq, (unsigned long long)wseq_ctr, unsigned(t.w), unsigned(t.h), unsigned(t.tbw)); } }
        return true;
      }
    }
    // HD replacement (uploaded textures only; the key is the KEYS-V2 upload hash)
    static const int hd_skip = NIMBUS_DEVENV("GSCORE_HD_SKIP") ? std::atoi(NIMBUS_DEVENV("GSCORE_HD_SKIP")) : 0;   // dev bisect: 1 indexed, 2 CT32, 4 64x64 T8
    const bool hd_skipped = (hd_skip & 1 && indexed) || (hd_skip & 2 && !indexed) || (hd_skip & 4 && t.psm == PSMT8 && t.w == 64 && t.h == 64);
    { static FILE* const kl = [] { const char* e = NIMBUS_DEVENV("GSCORE_HD_KEYLOG"); return e && *e ? std::fopen(e, "w") : nullptr; }();   // dev: every pack key this session would ask for, once (no pack needed)
      if (kl && !(indexed && clut_tainted)) { uint64_t kuh = 0, kchh = 0; char kk[128];
        if (texture_key_ids(t, ta, tr, &kuh, &kchh)) { const uint16_t* khw = (gs21 & precompile::kGs21KeyColours) && tr.base_hw ? tr.base_hw : tr.hw;   // a changed palette: named by the uploaded one
          if (khw != tr.hw && t.psm != PSMCT32) kchh = clut_memo(t, ta, khw).hash;
          const char* tst = "";   // the tint of a changed palette: drawable on the GPU (tint), the same colours (ident), or not (refused: the original is drawn)
          char why[48] = "";
          if (khw != tr.hw && indexed) { const TintE& te = tint_of(t, ta, tr.hw, tr.base_hw); tst = !te.ok ? " tint-refused" : te.ident ? " tint-ident" : " tint";
            if (!te.ok && te.why == 1) std::snprintf(why, sizeof why, " alpha@%u", unsigned(te.wi));
            else if (!te.ok) std::snprintf(why, sizeof why, " fit-%c@%u", "RGB"[te.wch % 3], unsigned(te.wi)); }
          hd_key_string(t, ta, khw, kuh, kchh, kk, sizeof kk); std::string line = std::string(kk) + tst + why;
          if (keylog_seen.insert(line).second) { std::fprintf(kl, "%s f%llu\n", line.c_str(), (unsigned long long)frame_no);
            if (*why) {   // dev: both palettes of a refused tint (entry = 8 hex digits AABBGGRR), uploaded first, on two '#' lines
              const uint32_t cnt = (t.psm == PSMT8 || t.psm == PSMT8H) ? 256u : 16u;
              for (int s = 0; s < 2; s++) { std::fprintf(kl, "# %s", s ? "drawn " : "upload"); for (uint32_t i = 0; i < cnt; i++) std::fprintf(kl, " %08x", clut_entry(t, ta, s ? tr.hw : tr.base_hw, i)); std::fputc('\n', kl); } }
            std::fflush(kl); } } } }
    if ((resolver || pre_on) && tier > 0 && !hd_skipped) {
      if (indexed && clut_tainted) st.hd_tainted_clut++;
      else {
        uint64_t uh = 0, chh = 0;
        // 2.1 (kGs21KeyColours): colour sprites changed this palette (NGS_TEX_BASE). The HD texture is the one named by the palette as uploaded,
        // and the change is drawn on the GPU (hd_tint) when it is one per-channel c * a + b with no alpha change; otherwise the original is drawn
        const TintE* tn = nullptr; const uint16_t* khw = tr.hw;
        if ((gs21 & precompile::kGs21KeyColours) && indexed && tr.base_hw) { tn = &tint_of(t, ta, tr.hw, tr.base_hw); khw = tr.base_hw; }
        if (tn && !tn->ok) st.hd_tint_refused++;
        else if (texture_key_ids(t, ta, tr, &uh, &chh)) {
          if (khw != tr.hw) chh = clut_memo(t, ta, khw).hash;   // the cache entry (and the key) of the uploaded palette
          static const bool hd_a0 = [] { const char* e = NIMBUS_DEVENV("NIMBUS_PS2_HD_A0_RGB"); const bool on = !(e && e[0] == '0'); std::fprintf(stderr, "[gscore] HD alpha-0 RGB restore %s (NIMBUS_PS2_HD_A0_RGB)\n", on ? "on" : "off"); return on; }();
          // 2.1 (SLUS21678): run-time alpha 0 is a slot number there, not Infinite World's opaque mask: the alpha-0 RGB restore put the ORIGINAL picture
          // back over every replaced stage texture. Off for this game; GSCORE_BT3_HD_RGB=0: as before (dev)
          static const bool bt3_hd_rgb = [] { const char* e = NIMBUS_DEVENV("GSCORE_BT3_HD_RGB"); return !(e && e[0] == '0'); }();
          static const int hd_msb = [] { const char* e = NIMBUS_DEVENV("NIMBUS_PS2_HD_ALPHA_MSB"); const int v = e && *e ? std::atoi(e) : 1; std::fprintf(stderr, "[gscore] HD alpha MSB rule %d (NIMBUS_PS2_HD_ALPHA_MSB: 0 off, 1 MSB clamp, 2 original alpha)\n", v); return v; }();
          // GS run 5: with the MSB rule the replacement depends on the decoded original's alpha (TEXA for CT16/CT24 and CT16 CLUTs) -> part of the cache key
          const uint64_t hk = mix64(mix64(mix64(uh, chh), uint64_t(t.w) | uint64_t(t.h) << 16 | uint64_t(t.psm) << 32), (hd_msb || hd_a0 || (gs21 & precompile::kGs21KeyColours)) ? (uint64_t(ta.ta0) | uint64_t(ta.ta1) << 8 | uint64_t(ta.aem) << 16 | 1ull << 24) : 0);   // chh: the FULL CLUT hash
          auto it = hdcache.find(hk);
          if (it == hdcache.end()) {
            char key[128]; key[0] = 0;
            hd_key_string(t, ta, khw, uh, chh, key, sizeof key);   // 2.1: the colours-only CLUT hash for a kGs21KeyColours game
            GsReplacement r;
            static const uint64_t hd_cap = [] { const char* e = NIMBUS_DEVENV("NIMBUS_PS2_HD_UPLOAD_MB"); return uint64_t(e ? std::atoi(e) : 6) << 20; }();
            const bool over = false; (void)hd_cap;   // 2.0 2026-11-11: no per-frame HD budget; the HD texture is made before its first draw
            if (over) { st.hd_deferred++; }
            static const std::string hd_deny = [] { const char* e = NIMBUS_DEVENV("GSCORE_HD_DENY"); std::string v; if (e) { FILE* f = std::fopen(e, "rb"); if (f) { char b[4096]; size_t n; while ((n = std::fread(b, 1, sizeof b, f)) > 0) v.append(b, n); std::fclose(f); } } return v; }();   // dev bisect: keys (one per line) never replaced
            const auto hq0 = std::chrono::steady_clock::now();   // 2.1 dev (GSCORE_DBG_TEXSLOW): where a new HD texture's time goes on this thread
            if (!over && !hd_deny.empty() && hd_deny.find(key) != std::string::npos) { TexEntry miss; it = hdcache.emplace(hk, miss).first; st.hd_denied++; }
            else if (pre_on) {   // Select the baked palette variant first, then the base texture. No decoding is required here.
              const auto* pm = pre_map(tier); TexEntry found; bool var = false;
              if (pm) { char vk[160]; std::snprintf(vk, sizeof vk, "%s@%016llx", key, (unsigned long long)chh); auto pi = pm->find(vk); var = pi != pm->end(); if (!var) pi = pm->find(key);
                if (pi == pm->end()) {   // 2.2 (for the 1.8 / 1.9 packs: Infinite World, Super DBZ): the CLUT-free fallback name, the key without its CLUT field
                  // ("tex1_{W}x{H}_{texels}_{clut}_{psm}" -> "tex1_{W}x{H}_{texels}_{psm}", strip_clut of the PNG path): a palette the pack has no bake of draws the default bake
                  const char* u[5] = {}; int n = 0; for (const char* q = key; *q; q++) if (*q == '_' && n < 5) u[n++] = q;
                  if (n == 4) { char fk[128]; const size_t head = size_t(u[2] - key); if (head + std::strlen(u[3]) < sizeof fk) { std::memcpy(fk, key, head); std::strcpy(fk + head, u[3]); pi = pm->find(fk); if (pi != pm->end()) pre_fallback_hits++; } } }
                if (pi != pm->end()) found = pi->second; }
              if (found.tex) { pre_hits++; if (var) pre_variant_hits++; note_hd_unique(hk); } else pre_misses++;
              { static FILE* const pl = [] { const char* e = NIMBUS_DEVENV("GSCORE_PACK_PRELOAD_LOG"); return e && *e ? std::fopen(e, "w") : nullptr; }();   // dev: what each first draw of a keyed texture found in the stock
                if (pl) { std::fprintf(pl, "%s %016llx %s f%llu\n", key, (unsigned long long)chh, !found.tex ? "MISS" : var ? "variant" : "owner", (unsigned long long)frame_no); std::fflush(pl); } }
              found.used = frame_no; it = hdcache.emplace(hk, std::move(found)).first;
            }
            else if (over) {}
            else if (hd_inflight.count(hk)) st.hd_pending++;
            else if (!nimbus::packs::preload_only() && (hd_prefetch_note(key), resolver(resolver_user, key, tier, &r)) && !r.pending && r.rgba && r.w && r.h && r.w <= max_dim && r.h <= max_dim) {
              if (const char* dd = dbg_hd_dump) {   // dev: original decoded texture (RGBA, GS alpha) next to the key
                std::vector<uint32_t> o; decode_upload_tex(tr, ta, &o); char fn[512]; std::snprintf(fn, sizeof fn, "%s/%s.orig%ux%u.rgba", dd, key, unsigned(t.w), unsigned(t.h));
                if (FILE* f = std::fopen(fn, "wb")) { std::fwrite(o.data(), 4, o.size(), f); std::fclose(f); } }
              // the pack's pixels are fixed up on a worker (hd_fix) and uploaded by hd_drain; the original texture is drawn until then
              if (hd_inflight.size() >= kHdMaxJobs) st.hd_deferred++;
              else {
                static const double dbg_hs = [] { const char* e_ = NIMBUS_DEVENV("GSCORE_DBG_TEXSLOW"); return e_ ? std::atof(e_) : 0.0; }();
                auto hms = [&] { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - hq0).count(); }; const double h_res = hms();
                auto job = std::make_unique<HdJob>(); job->want_mips = hd_mips_on; job->hk = hk; job->w = r.w; job->h = r.h; job->px.assign(r.rgba, r.rgba + size_t(r.w) * r.h * 4); const double h_copy = hms();
                const bool kc = (gs21 & precompile::kGs21KeyColours) != 0;   // 2.1: the replacement takes the original texel's alpha (rule 2)
                if ((hd_msb || hd_a0 || kc) && t.w && t.h) { job->ow = t.w; job->oh = t.h; job->msb = kc ? 2 : hd_msb; job->a0 = hd_a0 && !(kc && bt3_hd_rgb); job->own_alpha = kc && bt3_hd_rgb; TexRec tb = tr; tb.hw = khw; decode_upload_tex(tb, ta, &job->orig); }   // 2.1: the uploaded palette's texels
                const double h_orig = hms(); const uint32_t hw_ = r.w, hh_ = r.h; const uint64_t stock0 = hd_now_stock;
                // 2.0 2026-11-11: fixed up and uploaded here, before this draw (was: a worker + hd_drain, the original drawn meanwhile)
                double h_fix = 0;
                if (hd_mips_on) { job->want_mips = false; hd_fix(*job); h_fix = hms(); hd_upload_now(std::move(job)); } else { hd_fix(*job); h_fix = hms(); hd_upload(std::move(job)); }
                it = hdcache.find(hk);
                if (dbg_hs > 0) { const double h_all = hms(); const bool from_stock = hd_now_stock != stock0;
                  if (h_all >= dbg_hs || !from_stock) std::fprintf(stderr, "[hdslow] f%llu %.1f ms: pack image %.1f copy %.1f original decode %.1f fix-up %.1f texture + upload %.1f | HD %ux%u from %ux%u, %s\n",
                    (unsigned long long)frame_no, h_all, h_res, h_copy - h_res, h_orig - h_copy, h_fix - h_orig, h_all - h_fix, hw_, hh_, unsigned(t.w), unsigned(t.h), from_stock ? "from the stock" : "NOT IN STOCK"); }
              }
            } else if (r.pending) st.hd_pending++;
            else { TexEntry miss; it = hdcache.emplace(hk, miss).first; }
          }
          if (it != hdcache.end() && !it->second.tex) st.hd_misses++;   // per draw (the miss is cached, the count is not)
          if (it != hdcache.end()) it->second.used = frame_no;
          if (it != hdcache.end() && it->second.tex) {
            it->second.used = frame_no; out->mode = 3; out->f = it->second.view; out->hd_linear = true;
            // 2.1 HD MIPS, the PSP renderer's rule (ge_renderer.cpp HD-LIVE-2, REQUIREMENTS s2.2: no mips under alpha test): an alpha-tested draw reads
            // the level-0 view, whatever level the shader asks for (a smaller level blurs the alpha edge the test cuts on)
            if (it->second.mips && it->second.lvl0) { const Test ht = test_reg(c.ctx ? c.state->test_2 : c.state->test_1); if (ht.ate && ht.atst != 1) out->f = it->second.lvl0; }
            if (tn && !tn->ident) { out->tint = true; std::memcpy(out->tint_a, tn->a, sizeof out->tint_a); std::memcpy(out->tint_b, tn->b, sizeof out->tint_b); st.hd_tinted++; }   // 2.1
            // block compression moves single texels a few steps (0x80 decodes to 0x7C..0x83). A pack texture whose BAKED alpha is one
            // value (most opaque textures) is drawn with exactly that value: hd_tint's alpha as 0 * a + value (the colour's part is unchanged)
            if (it->second.const_alpha >= 0) { out->tint = true; out->tint_a[3] = 0.0f; out->tint_b[3] = float(it->second.const_alpha) / 255.0f; }
            const Clamp cl = clamp_reg(c.ctx ? c.state->clamp_2 : c.state->clamp_1); out->hd_repeat = cl.wms == 0 || cl.wmt == 0;
            out->max_alpha = it->second.max_alpha; out->min_alpha = it->second.min_alpha; st.tex_hd++; return remember_upload();
          }
        } else { st.hd_no_key++;
          if (dbg_nokey) { char nk[96]; std::snprintf(nk, sizeof nk, "psm %02x %ux%u src %d flags %x uploads %u", unsigned(t.psm), unsigned(t.w), unsigned(t.h), tr.has_src ? int(tr.src.kind) : -1, tr.has_src ? unsigned(tr.src.flags) : 0u, tr.has_src ? unsigned(tr.src.n_up) : 0u); nokey_hist[nk]++; } }
      }
    }
    // PSMT8H / T4HL / T4HH over a CT32 colour target of the same buffer: the index is the target's alpha byte / nibble, looked up
    // in the CLUT on the GPU (texmode 4, rt_index_texel), at the target's own resolution. The same layout as the target, so no reinterpretation.
    if ((gs21 & precompile::kGs21IndexRead) && tr.has_src && tr.src.kind == NGS_SRC_TARGET && (t.psm == PSMT8H || t.psm == PSMT4HL || t.psm == PSMT4HH)) {
      Target* T = target_of_src(tr.src);
      // the same buffer's 24-bit depth twin (PSMZ24/PSMCT24 at the colour target's bp/fbw) stamps console-side
      // ownership, so the source names the depth target; the index byte lives in the CT32 colour twin (24-bit writes leave byte 3 alone)
      if ((!T || T->depth || T->psm != PSMCT32) && tr.src.tgt_depth && psm_is_24(tr.src.tgt_psm)) {
        auto it = tmap.find(uint64_t(0) | uint64_t(t.tbp0_block) << 1 | uint64_t(t.tbw * 64u) << 20 | uint64_t(PSMCT32) << 40);
        if (it != tmap.end()) T = it->second;
      }
      if (T && !T->depth && T->psm == PSMCT32 && T->bp == t.tbp0_block && T->fbw == t.tbw * 64u) {
        out->mode = 4; out->rt = T; out->tscale = float(T->scale); out->tfmt = t.psm == PSMT8H ? 0u : t.psm == PSMT4HL ? 1u : 2u;
        out->pal_slot = pal_slot_of(tr.hw);
        { const ClutMemoE& e = clut_memo(t, ta, tr.hw); out->max_alpha = e.hi; out->min_alpha = e.lo; }
        if (T == cur) { end_pass(); copy_snap(T, Box{0, 0, int32_t(T->w) - 1, int32_t(T->h) - 1}); T->snap_ok = false; out->f = T->snap_view; st.tex_feedback_copies++; }
        else out->f = T->view;
        st.tex_rt_index++; return true;
      }
    }
    // a render target holding the texels (named by the console side), sampled in place at its scale
    if (tr.has_src && tr.src.kind == NGS_SRC_TARGET && !indexed) {
      Target* T = target_of_src(tr.src);
      if (T && !T->depth && T->bp == t.tbp0_block && T->fbw == t.tbw * 64u && gsu_class(T->psm) == gsu_class(t.psm)) {
        // the TEX0 size is a power of two and may exceed the buffer: fine as long as REGION_CLAMP keeps every fetch inside the target
        const Clamp cl = clamp_reg(c.ctx ? c.state->clamp_2 : c.state->clamp_1);
        const bool wx = w <= T->w || (cl.wms == 2 && cl.maxu < T->w) || uint32_t(tr.src.used_u1) <= T->w + 2u, wy = h <= T->h || (cl.wmt == 2 && cl.maxv < T->h) || uint32_t(tr.src.used_v1) <= T->h + 2u;
        // (a same-layout buffer sampled past its drawn height, 512 tall over 448 lines: the rows below it are not part of the picture; sampling it beats drawing nothing)
        (void)wx; (void)wy;
        {
          out->mode = 2; out->rt = T; out->tscale = float(T->scale);
          out->tfmt = psm_is_24(t.psm) ? 1u : psm_is_16(t.psm) ? 2u : 0u;
          // 2.2 (kGs21NativeRows; RP5 2026-11-15): a target read as a 24-bit texture has no alpha of its own: every texel's alpha is TEXA's TA0 (or 0 by AEM),
          // and a 16-bit one's is TA0 or TA1 (texel(): tfmt 1 / 2). The bound was the unknown 255, so SLES55605's full-screen shadow composite (CT24 read of
          // its 256x256 buffer, As = TA0) took the read-modify-write program twice a frame: two more passes on the frame target, 4.6 ms of 18 on the RP5.
          if (tri22 && out->tfmt == 1u) { out->max_alpha = int(ta.ta0); out->min_alpha = 0; }
          else if (tri22 && out->tfmt == 2u) { out->max_alpha = int(std::max(ta.ta0, ta.ta1)); out->min_alpha = 0; }
          if (T == cur) { // feedback: sample a copy
            if (lv(L_SNAP_CLAMP)) {   // GS run 5 lever 4096: only what the texture can fetch (CLAMP/REGION_CLAMP rect, TEX0 size), +1 for filtering
              Box F{0, 0, int32_t(w) - 1, int32_t(h) - 1};
              if (cl.wms == 2) { F.x0 = int32_t(cl.minu); F.x1 = int32_t(cl.maxu); }
              if (cl.wmt == 2) { F.y0 = int32_t(cl.minv); F.y1 = int32_t(cl.maxv); }
              F.x0 -= 1; F.y0 -= 1; F.x1 += 1; F.y1 += 1;
              F.x0 = std::max(0, F.x0); F.y0 = std::max(0, F.y0); F.x1 = std::min<int32_t>(F.x1, int32_t(T->w) - 1); F.y1 = std::min<int32_t>(F.y1, int32_t(T->h) - 1);
              const bool covered = T->snap_ok && T->snap_box.x0 <= F.x0 && T->snap_box.y0 <= F.y0 && T->snap_box.x1 >= F.x1 && T->snap_box.y1 >= F.y1;
              if (covered && !(T->dirty_any && box_overlap(T->dirty, F))) st.snap_skipped++;   // snapshot still current there: no end_pass, no copy
              else { end_pass(); copy_snap(T, F); T->snap_ok = true; T->snap_box = F; T->dirty_any = false; st.snap_clamped++; st.tex_feedback_copies++; }
              out->f = T->snap_view;
            } else { end_pass(); copy_snap(T, Box{0, 0, int32_t(T->w) - 1, int32_t(T->h) - 1}); out->f = T->snap_view; st.tex_feedback_copies++; }
          } else out->f = T->view;
          st.tex_rt_direct++; return true;
        }
      }
    }
    if (tr.has_src && tr.src.kind == NGS_SRC_UPLOAD) {   // texels from the announced uploads, decoded once per content, expanded to RGBA8 (CLUT applied)
      // As in the native Rust model material, palette fades/tints are uniforms,
      // not a freshly decoded/uploaded texture each time the material changes.
      const TintE* transform = nullptr; TexRec decode = tr;
      const Clamp texcl = clamp_reg(c.ctx ? c.state->clamp_2 : c.state->clamp_1);
      const Tex1 tx1 = tex1_reg(c.ctx ? c.state->tex1_2 : c.state->tex1_1);
      if (rows21 && !exact && indexed && tr.base_hw && c.draw->prim_type == 3 && tx1.mmag == 1 && texcl.wms == texcl.wmt && texcl.wms <= 1) {
        const TintE& fit = tint_of(t, ta, tr.hw, tr.base_hw);
        if (fit.ok) { transform = &fit; decode.hw = tr.base_hw; }
      }
      uint64_t k = mix64(mix64(mix64(t.tbp0_block, t.tbw), mix64(t.psm, w | uint64_t(h) << 16)), indexed ? (clut_memo(t, ta, decode.hw).hash ^ (uint64_t(t.csa) << 40) ^ (uint64_t(t.cpsm) << 48) ^ 0xC1C1ull) : uint64_t(ta.ta0 | ta.ta1 << 8 | ta.aem << 16));
      for (uint32_t q = 0; q < tr.src.n_up && q < 8; q++) { auto u = ups.find(tr.src.up_id[q]); if (u != ups.end()) { const NimbusGsUpload& H = u->second.h;
        k = mix64(k, H.hash ^ (uint64_t(H.dbp_block) << 40) ^ (uint64_t(H.dbw) << 32) ^ (uint64_t(H.dpsm) << 24) ^ (uint64_t(H.x) << 12) ^ H.y); k = mix64(k, uint64_t(H.w) | uint64_t(H.h) << 16); } }
      auto it = tcache.find(k);
      const bool base_tcache_miss = (it == tcache.end());
      std::vector<uint32_t> decoded_px;
      if (base_tcache_miss) {
#ifndef NIMBUS_FINAL_RELEASE
        const auto tt0 = std::chrono::steady_clock::now();
        struct Acc { double& d; std::chrono::steady_clock::time_point t; ~Acc() { d += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count(); } } acc{st.ms_tex_cpu, tt0};
        auto ms_since = [](std::chrono::steady_clock::time_point a_) { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - a_).count(); };
#else
        const int tt0 = 0; auto ms_since = [](int) { return 0.0; };   // no texture CPU timer in a final renderer
#endif
        TexEntry e; e.w = w; e.h = h; e.indexed = false;
        // 2.1 dev (GSCORE_DBG_TEXSLOW=ms): a new texture that takes that long, with where the time went (2026-11-13: the dips on ki effects)
        static const double dbg_ts = [] { const char* e_ = NIMBUS_DEVENV("GSCORE_DBG_TEXSLOW"); return e_ ? std::atof(e_) : 0.0; }();
        decode_upload_tex(decode, ta, &decoded_px); const double d0 = ms_since(tt0);
        int a = 0, lo = 255; for (uint32_t v : decoded_px) { a = std::max(a, int(v >> 24)); lo = std::min(lo, int(v >> 24)); } e.max_alpha = a; e.min_alpha = lo;
        if (tri22 && a > 128 && w >= 16u && h >= 16u) {   // 2.2: where in the texture the alpha is over 0x80 (amax_of: a draw that reads only cells at or under 0x80 blends in hardware)
          const uint32_t cw = (w + 7u) / 8u, chn = (h + 7u) / 8u; e.acell.assign(size_t(cw) * chn, 0);
          for (uint32_t y = 0; y < h; y++) for (uint32_t x = 0; x < w; x++) { uint8_t& m = e.acell[size_t(y / 8u) * cw + x / 8u]; m = std::max(m, uint8_t(decoded_px[size_t(y) * w + x] >> 24)); }
        }
        const double d1 = ms_since(tt0);
        const bool stocked = tpool_take(w, h, &e.tex, &e.view, w * h <= 128u * 128u ? 8u : 4u);
        if (stocked) { st.tex_made++; st.tex_made_px += uint64_t(w) * h; }
        else e.tex = texture(w, h, wgpu::TextureFormat::RGBA8Unorm, wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst, "gscore texture (expanded)");
        const double d2 = ms_since(tt0);
        upload_texture(e.tex, decoded_px.data(), w, h, 4); const double d3 = ms_since(tt0);
        if (!stocked) e.view = e.tex.CreateView();
        const double d4 = ms_since(tt0);
        if (dbg_ts > 0 && d4 >= dbg_ts) std::fprintf(stderr, "[texslow] f%llu %.1f ms: decode %.1f alpha scan %.1f CreateTexture %.1f upload %.1f CreateView %.1f | %ux%u psm %x tbp %u tbw %u uploads %u indexed %d\n",
          (unsigned long long)frame_no, d4, d0, d1 - d0, d2 - d1, d3 - d2, d4 - d3, w, h, unsigned(t.psm), unsigned(t.tbp0_block), unsigned(t.tbw), unsigned(tr.src.n_up), int(indexed));
        it = tcache.emplace(k, e).first; st.tex_cpu_decodes++;
      } else st.tex_cache_hits++;
      it->second.used = frame_no;
      // Live real-time AI upscaling (Scout V2.1 / Worker V2): strictly async swap-in, ZERO end_pass() or inline compute!
      const bool hd_pack_active = pre_on || (resolver != nullptr && tier > 0u);
      if (!hd_pack_active && !exact && ai.mode != 0u && ai.enqueue &&
          w >= 8u && h >= 8u && w <= ai.max_dim && h <= ai.max_dim &&
          uint64_t(w) * h <= ai.max_pixels && w * 4u <= max_dim && h * 4u <= max_dim) {
        const uint64_t ak = mix64(k, (uint64_t(ai.mode) | (ai_opaque_draw ? (1ull << 8) : 0ull)) ^ 0xA1B2C3D4ull);
        auto ait = aicache.find(ak);
        if (ait != aicache.end()) {
          ait->second.used = frame_no;
          out->mode = 3;
          out->f = ait->second.view;
          out->tfmt = 0;
          out->tscale = 1.0f;
          out->rt = nullptr;
          out->te = nullptr;
          out->hd_linear = true;
          out->hd_repeat = (texcl.wms == 0 || texcl.wmt == 0);
          out->tint = false;
          out->tint_a[0] = out->tint_a[1] = out->tint_a[2] = out->tint_a[3] = 1.0f;
          out->tint_b[0] = out->tint_b[1] = out->tint_b[2] = out->tint_b[3] = 0.0f;
          if (transform) {
            out->tint = !transform->ident;
            std::memcpy(out->tint_a, transform->a, sizeof out->tint_a);
            std::memcpy(out->tint_b, transform->b, sizeof out->tint_b);
            const auto& range = clut_memo(t, ta, tr.hw);
            out->max_alpha = range.hi;
            out->min_alpha = range.lo;
            palette_transform_hits++;
          } else {
            out->max_alpha = it->second.max_alpha;
            out->min_alpha = it->second.min_alpha;
          }
          if (ait->second.const_alpha >= 0) {
            out->tint = true;
            const float ca = float(ait->second.const_alpha) / 255.0f;
            out->tint_b[3] = std::clamp(out->tint_a[3] * ca + out->tint_b[3], 0.0f, 1.0f);
            out->tint_a[3] = 0.0f;
          } else if (ait->second.half_alpha) {
            out->tint = true;
            out->tint_a[3] *= (128.0f / 255.0f);
          }
          return remember_upload();
        }
        // Cache miss: draw 1x original immediately and enqueue asynchronously to background AI worker.
        const uint64_t slot_id = uint64_t(t.tbp0_block) | (uint64_t(t.psm) << 24) | (uint64_t(w) << 32) | (uint64_t(h) << 48);
        auto& hist = ai_slot_hist[slot_id];
        if (base_tcache_miss) {
          if (hist.last_key != 0u && k != hist.last_key && frame_no > hist.frame && (frame_no - hist.frame) <= 12u) {
            hist.streak++;
            if (hist.streak >= 2u) hist.stream_until = frame_no + 30u;
          } else if (frame_no > hist.frame && (frame_no - hist.frame) > 12u) {
            hist.streak = 0u;
          }
          if (frame_no > hist.frame || hist.frame == 0u) {
            hist.frame = frame_no;
            hist.last_key = k;
          }
        }
        const uint32_t max_enq = decoded_px.empty() ? 2u : 4u;
        if (frame_no > hist.stream_until && ai_pending.find(ak) == ai_pending.end() &&
            ai_pending.size() < 64u && ai_enqueues_this_frame < max_enq) {
          if (decoded_px.empty()) decode_upload_tex(decode, ta, &decoded_px);
          const int amin = it->second.min_alpha;
          const int amax = it->second.max_alpha;
          const bool const_a = (amin == amax);
          const bool half_a = (!const_a && amax <= 128);
          std::vector<uint8_t> ai_in(size_t(w) * h * 4u);
          uint8_t* dstp = ai_in.data();
          for (size_t i = 0; i < size_t(w) * h; ++i) {
            const uint32_t v = decoded_px[i];
            const uint32_t a8 = (v >> 24) & 255u;
            dstp[i * 4u + 0u] = uint8_t(v & 255u);
            dstp[i * 4u + 1u] = uint8_t((v >> 8) & 255u);
            dstp[i * 4u + 2u] = uint8_t((v >> 16) & 255u);
            dstp[i * 4u + 3u] = const_a ? 255u : (half_a ? uint8_t(std::min<uint32_t>(255u, (a8 * 255u + 64u) / 128u)) : uint8_t(a8));
          }
          const uint32_t fmt_id = ps2_psm_to_format_id(t.psm);
          const uint32_t bu = (texcl.wms == 0) ? 1u : 0u;
          const uint32_t bv = (texcl.wmt == 0) ? 1u : 0u;
          const int32_t ak_ov = ai_opaque_draw ? 0 : -1;
          if (ai.enqueue(ai.user, ak, ai.mode, ai_in.data(), w, h, fmt_id, bu, bv, ak_ov)) {
            ai_pending.emplace(ak, AiPendingMeta{w, h, const_a ? amin : -1, half_a, frame_no});
            ++ai_enqueues_this_frame;
          }
        }
      }
      out->mode = 2; out->f = it->second.view; out->tfmt = 0; out->tscale = 1.0f; out->rt = nullptr; out->max_alpha = it->second.max_alpha; out->min_alpha = it->second.min_alpha; out->te = &it->second;
      if (transform) {
        out->mode = 3; out->hd_repeat = texcl.wms == 0; out->hd_linear = true;
        out->tint = !transform->ident;
        std::memcpy(out->tint_a, transform->a, sizeof out->tint_a); std::memcpy(out->tint_b, transform->b, sizeof out->tint_b);
        const auto& range = clut_memo(t, ta, tr.hw); out->max_alpha = range.hi; out->min_alpha = range.lo;
        palette_transform_hits++;
      }
      return remember_upload();
    }
    // unwritten memory reads as zeros; a render target that cannot be sampled in place yet (reinterpretation) is counted loudly
    if (tr.has_src && tr.src.kind == NGS_SRC_TARGET) { trap("texture over a render target needs reinterpretation (not implemented in the direct core)"); st.tex_gpu_decodes++;
      { static const bool dr = NIMBUS_DEVENV("GSCORE_DBG_REINT") != nullptr; static std::unordered_set<uint64_t> seen; if (dr && seen.insert(mix64(t.tbp0_block | uint64_t(t.psm) << 32, uint64_t(t.w) | uint64_t(t.h) << 16 | uint64_t(tr.src.tgt_bp_block) << 32)).second) std::fprintf(stderr, "[reint] frame %llu tbp %u tbw %u psm %x %ux%u cbp %u over target bp %u fbw %u psm %x depth %u flags %x used %u,%u-%u,%u\n", (unsigned long long)frame_no, t.tbp0_block, unsigned(t.tbw), unsigned(t.psm), unsigned(t.w), unsigned(t.h), t.cbp_block, tr.src.tgt_bp_block, tr.src.tgt_fbw, tr.src.tgt_psm, tr.src.tgt_depth, tr.src.flags, unsigned(tr.src.used_u0), unsigned(tr.src.used_v0), unsigned(tr.src.used_u1), unsigned(tr.src.used_v1)); }
      static const bool dbgt = NIMBUS_DEVENV("GSCORE_DBG_TEX") != nullptr; static int shown = 0;
      if (dbgt && shown++ < 12) { Target* Tq = nullptr; { auto it = tmap.find(uint64_t(tr.src.tgt_depth) | uint64_t(tr.src.tgt_bp_block) << 1 | uint64_t(tr.src.tgt_fbw) << 20 | uint64_t(tr.src.tgt_psm) << 40); if (it != tmap.end()) Tq = it->second; }
        std::fprintf(stderr, "[gscore] RT texture f%llu: tex tbp0 %u tbw %u psm 0x%x %ux%u used %u,%u-%u,%u clamp %llx | src target bp %u fbw %u psm 0x%x depth %u flags %x | found %d%s\n", (unsigned long long)frame_no,
          t.tbp0_block, t.tbw, t.psm, w, h, tr.src.used_u0, tr.src.used_v0, tr.src.used_u1, tr.src.used_v1, (unsigned long long)(c.ctx ? c.state->clamp_2 : c.state->clamp_1), tr.src.tgt_bp_block, tr.src.tgt_fbw, tr.src.tgt_psm, tr.src.tgt_depth, tr.src.flags,
          Tq ? 1 : 0, Tq ? (std::string(" target ") + std::to_string(Tq->w) + "x" + std::to_string(Tq->h) + " bp " + std::to_string(Tq->bp) + " fbw " + std::to_string(Tq->fbw) + " psm " + std::to_string(Tq->psm)).c_str() : ""); } }
    { static const bool dbgn = NIMBUS_DEVENV("GSCORE_DBG_TEX") != nullptr; static int sn = 0; if (dbgn && !(tr.has_src && tr.src.kind == NGS_SRC_TARGET) && sn++ < 24) std::fprintf(stderr, "[gscore] no source f%llu: tex tbp0 %u tbw %u psm 0x%x %ux%u has_src %d kind %u flags %x used %u,%u-%u,%u\n", (unsigned long long)frame_no, t.tbp0_block, t.tbw, t.psm, w, h, int(tr.has_src), tr.src.kind, tr.src.flags, tr.src.used_u0, tr.src.used_v0, tr.src.used_u1, tr.src.used_v1); }
    out->mode = 2; out->f = dummy_f_view; out->tfmt = 0; out->tscale = 1.0f; out->rt = nullptr; out->max_alpha = 0; out->min_alpha = 0;
    return true;
  }
  std::vector<uint8_t> upload_stg; uint64_t hd_bytes_frame = 0;
  // A new HD texture: the pack's pixels get the GS alpha rules on a worker thread, so the first frames of a fight do not pay for it on the GX thread.
  // (1) HD alpha keeps the original texel's alpha MSB -> DATE / alpha tests see what the GS would see. (2) Where the original texel's alpha is 0, RGB comes from the original
  // (bilinear at the scale ratio): IW draws alpha-0 texels OPAQUE (alpha = toon/DATE mask, not coverage) and the pack's fill rewrote that RGB (the 'black toon shading').
  struct HdCol { uint32_t ox, x0, x1, wx; };
  struct HdJob { uint64_t hk = 0; uint32_t w = 0, h = 0, ow = 0, oh = 0; int msb = 0; bool a0 = false, own_alpha = false; std::vector<uint8_t> px; std::vector<uint32_t> orig; int max_alpha = 255, min_alpha = 0; uint64_t changed = 0, a0px = 0;
                 bool want_mips = false, mips_only = false; std::vector<std::vector<uint8_t>> mips; };   // mips_only: the texture is already drawn from level 0 (hd_upload_now); the worker only builds the levels   // 2.1 HD MIPS: levels 1.. (hd_build_mips, on the loader thread)
  // HD mip levels reduce texture bandwidth. In an uncapped 2× RP5 measurement (83.0 fps with the
  // pack off, 30.9..34.9 with it on): an HD texture was one level, and every shader read level 0 (textureSampleLevel 0.0), so a texture drawn
  // smaller than it is read texels far apart for every pixel. SLUS21678's HD textures now carry their whole chain (made here, on the loader
  // thread), are sampled through a mipmapping sampler (smp_hd_*) and the 2.1 shader texts pick the level from the screen-space rate of the
  // texture coordinate (gs_hw_wgsl.hpp hd_lod). Colour is the mean of the four texels weighted by their alpha; alpha is the mean too, except in
  // textures whose alpha carries the game's slot numbers / MSB rule (msb != 0): there it is one of the four (no value the level above lacks).
  // GSCORE_BT3_HD_MIPS=0: one level, as before. The other games' HD textures are untouched.
  bool hd_mips_on = false;
  static uint32_t hd_keep(uint32_t w, uint32_t h) { return uint64_t(w) * h <= 256u * 256u ? 6u : uint64_t(w) * h <= 512u * 512u ? 4u : 2u; }   // HD textures of one size kept ready in the stock
  static void hd_build_mips(HdJob& j) {
    if (nimbus::packs::preload_only()) return;   // per game: no old-route pack stage for a preload-only game (nimbus/pack_preload_only.hpp)
    uint32_t w = j.w, h = j.h; const uint8_t* src = j.px.data();
    while (w > 1 || h > 1) {
      const uint32_t nw = std::max(1u, w / 2), nh = std::max(1u, h / 2); std::vector<uint8_t> d(size_t(nw) * nh * 4);
      for (uint32_t y = 0; y < nh; y++) for (uint32_t x = 0; x < nw; x++) {
        const uint32_t x0 = std::min(2 * x, w - 1), x1 = std::min(2 * x + 1, w - 1), y0 = std::min(2 * y, h - 1), y1 = std::min(2 * y + 1, h - 1);
        const uint8_t* q[4] = {src + (size_t(y0) * w + x0) * 4, src + (size_t(y0) * w + x1) * 4, src + (size_t(y1) * w + x0) * 4, src + (size_t(y1) * w + x1) * 4};
        uint32_t as = 0, c[3] = {0, 0, 0}, cu[3] = {0, 0, 0};
        for (int k = 0; k < 4; k++) { const uint32_t a = q[k][3]; as += a; for (int ch = 0; ch < 3; ch++) { c[ch] += uint32_t(q[k][ch]) * a; cu[ch] += q[k][ch]; } }
        uint8_t* o = d.data() + (size_t(y) * nw + x) * 4;
        for (int ch = 0; ch < 3; ch++) o[ch] = uint8_t(as ? (c[ch] + as / 2) / as : (cu[ch] + 2) / 4);
        o[3] = j.msb ? q[0][3] : uint8_t((as + 2) / 4);
      }
      j.mips.push_back(std::move(d)); src = j.mips.back().data(); w = nw; h = nh;
    }
  }
  static constexpr size_t kHdMaxJobs = 8;
  std::thread hd_th; std::mutex hd_m; std::condition_variable hd_cv; std::deque<std::unique_ptr<HdJob>> hd_in, hd_done; bool hd_quit = false; std::unordered_set<uint64_t> hd_inflight;
  static void hd_fix(HdJob& j) {
    if (nimbus::packs::preload_only()) return;   // per game: no old-route pack stage for a preload-only game (nimbus/pack_preload_only.hpp)
    if (j.ow && j.oh && !j.orig.empty()) {
      const uint32_t ow = j.ow, oh = j.oh; std::vector<HdCol> cols(j.w);   // the source column of an HD column depends only on x
      // 2.1 (SLUS21678, msb 2): the game rewrites the palette alpha of its model and stage textures to slot numbers, so the replacement takes the
      // original texel's alpha. A texture whose alpha range at run time is still the pack's (interface, effects, cut-outs: real alpha) keeps the
      // pack's own alpha with the MSB rule of the other games (msb 1), not the original's blocks.
      if (j.msb == 2 && j.own_alpha) {
        int olo = 255, ohi = 0, hlo = 255, hhi = 0;
        for (const uint32_t v : j.orig) { const int a = int(v >> 24); olo = std::min(olo, a); ohi = std::max(ohi, a); }
        const size_t np = size_t(j.w) * j.h; for (size_t q = 0; q < np; q++) { const int a = j.px[q * 4 + 3]; hlo = std::min(hlo, a); hhi = std::max(hhi, a); }
        if (std::abs(ohi - hhi) <= 8 && std::abs(olo - hlo) <= 8) j.msb = 1;
      }
      for (uint32_t x = 0; x < j.w; x++) { const int64_t fx = (int64_t(x) * 2 + 1) * ow * 128 / j.w - 128; const int32_t x0 = int32_t(std::max<int64_t>(0, fx >> 8));
        cols[x] = HdCol{ std::min<uint32_t>(ow - 1, uint32_t((uint64_t(x) * 2 + 1) * ow / (uint64_t(j.w) * 2))), uint32_t(x0), uint32_t(std::min<int32_t>(int32_t(ow) - 1, x0 + (fx >= 0 ? 1 : 0))), fx < 0 ? 0u : uint32_t(fx & 255) }; }
      for (uint32_t y = 0; y < j.h; y++) {
        const uint32_t oy = std::min<uint32_t>(oh - 1, uint32_t((uint64_t(y) * 2 + 1) * oh / (uint64_t(j.h) * 2)));   // nearest original texel (centre)
        const int64_t fy = (int64_t(y) * 2 + 1) * oh * 128 / j.h - 128; const int32_t y0 = int32_t(std::max<int64_t>(0, fy >> 8)), y1 = std::min<int32_t>(int32_t(oh) - 1, int32_t(std::max<int64_t>(0, fy >> 8) + (fy >= 0 ? 1 : 0)));
        const uint32_t wy = fy < 0 ? 0u : uint32_t(fy & 255);
        for (uint32_t x = 0; x < j.w; x++) {
          const HdCol& col = cols[x]; const uint32_t ov = j.orig[size_t(oy) * ow + col.ox];
          uint8_t* px = &j.px[(size_t(y) * j.w + x) * 4];
          if (j.a0 && (ov >> 24) == 0) {
            const uint32_t c00 = j.orig[size_t(y0) * ow + col.x0], c10 = j.orig[size_t(y0) * ow + col.x1], c01 = j.orig[size_t(y1) * ow + col.x0], c11 = j.orig[size_t(y1) * ow + col.x1];
            for (int ch = 0; ch < 3; ch++) {
              const uint32_t sh = uint32_t(ch) * 8;
              const uint32_t top = ((c00 >> sh) & 255) * (256 - col.wx) + ((c10 >> sh) & 255) * col.wx, bot = ((c01 >> sh) & 255) * (256 - col.wx) + ((c11 >> sh) & 255) * col.wx;
              px[ch] = uint8_t((top * (256 - wy) + bot * wy + 32768) >> 16);
            }
            j.a0px++;
          }
          if (!j.msb) continue;
          const bool om = (ov >> 24) >= 0x80;
          uint8_t& a = px[3];
          if (j.msb == 2) { const uint8_t oa = uint8_t(ov >> 24); if (a != oa) { a = oa; j.changed++; } }
          else if (om && a < 0x80) { a = 0x80; j.changed++; } else if (!om && a >= 0x80) { a = 0x7F; j.changed++; }
        }
      }
    }
    int a = 0, lo = 255; const size_t np = size_t(j.w) * j.h; for (size_t q = 0; q < np; q++) { a = std::max(a, int(j.px[q * 4 + 3])); lo = std::min(lo, int(j.px[q * 4 + 3])); } j.max_alpha = a; j.min_alpha = lo;   // lets As blends stay fixed-function
    if (j.want_mips && j.mips.empty()) hd_build_mips(j);
  }
  void hd_submit(std::unique_ptr<HdJob> j) {
    if (nimbus::packs::preload_only()) return;   // per game: no old-route pack stage for a preload-only game (nimbus/pack_preload_only.hpp)
    if (!hd_th.joinable()) hd_th = std::thread([this] { for (;;) { std::unique_ptr<HdJob> c; { std::unique_lock<std::mutex> lk(hd_m); hd_cv.wait(lk, [this] { return hd_quit || !hd_in.empty(); }); if (hd_quit) return; c = std::move(hd_in.front()); hd_in.pop_front(); } if (c->mips_only) hd_build_mips(*c); else hd_fix(*c); std::lock_guard<std::mutex> lk(hd_m); hd_done.push_back(std::move(c)); } });
    { std::lock_guard<std::mutex> lk(hd_m); hd_in.push_back(std::move(j)); } hd_cv.notify_one();
  }
  // 2.1 2026-11-13 (the pack on is where the dips are, RP5 and laptop; the rule of 2026-11-11 stands: an HD texture is there before its first
  // draw): the texture comes out of the stock (no CreateTexture on this thread: see TEXTURE STOCK), level 0 is uploaded now and drawn through
  // the level-0 view; the worker builds the smaller levels and hd_drain uploads them and switches the entry to the full view.
  uint64_t hd_now_stock = 0, hd_now_made = 0, hd_mips_done = 0;
  void hd_upload_now(std::unique_ptr<HdJob> j) {
    if (nimbus::packs::preload_only()) return;   // per game: no old-route pack stage for a preload-only game (nimbus/pack_preload_only.hpp)
#ifndef NIMBUS_FINAL_RELEASE
    struct HdAcc { double& d; std::chrono::steady_clock::time_point t; ~HdAcc() { d += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count(); } } hd_acc{st.ms_hd, std::chrono::steady_clock::now()}; st.hd_made++;
#endif
    hd_bytes_frame += uint64_t(j->w) * j->h * 4;
    TexEntry e; e.mips = true; e.w = j->w; e.h = j->h; e.max_alpha = j->max_alpha; e.min_alpha = j->min_alpha;
    if (tpool_take(j->w, j->h, &e.tex, &e.full, hd_keep(j->w, j->h), true, &e.lvl0)) { st.tex_made++; st.tex_made_px += uint64_t(j->w) * j->h; hd_now_stock++; }
    else { st.tex_made++; st.tex_made_px += uint64_t(j->w) * j->h; hd_now_made++;
      wgpu::TextureDescriptor td; td.size = {j->w, j->h, 1}; td.format = wgpu::TextureFormat::RGBA8Unorm; td.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst; td.label = "gscore HD texture"; td.mipLevelCount = mip_levels(j->w, j->h);
      e.tex = dev.CreateTexture(&td); e.full = e.tex.CreateView(); wgpu::TextureViewDescriptor vd; vd.baseMipLevel = 0; vd.mipLevelCount = 1; e.lvl0 = e.tex.CreateView(&vd); }
    e.view = e.lvl0;
    upload_texture(e.tex, j->px.data(), j->w, j->h, 4);
    if (j->ow) { st.hd_msb_textures++; if (j->changed) st.hd_msb_fixed_textures++; st.hd_msb_texels += j->changed; st.hd_a0_texels += j->a0px; if (j->a0px) st.hd_a0_textures++; }
    e.used = frame_no; hdcache[j->hk] = e; note_hd_unique(j->hk);
    j->mips_only = true; j->orig.clear(); j->orig.shrink_to_fit(); hd_submit(std::move(j));   // the levels: on the worker, then hd_drain
  }
  void hd_upload_mips(const wgpu::Texture& tex, const HdJob& j) {
    if (nimbus::packs::preload_only()) return;   // per game: no old-route pack stage for a preload-only game (nimbus/pack_preload_only.hpp)
    uint32_t w = j.w, h = j.h;
    for (size_t i = 0; i < j.mips.size(); i++) { w = std::max(1u, w / 2); h = std::max(1u, h / 2); upload_texture(tex, j.mips[i].data(), w, h, 4, uint32_t(i + 1)); hd_bytes_frame += uint64_t(w) * h * 4; }
  }
  void hd_upload(std::unique_ptr<HdJob> j) {   // one finished HD texture becomes a GPU texture now
    if (nimbus::packs::preload_only()) return;   // per game: no old-route pack stage for a preload-only game (nimbus/pack_preload_only.hpp)
#ifndef NIMBUS_FINAL_RELEASE
    struct HdAcc { double& d; std::chrono::steady_clock::time_point t; ~HdAcc() { d += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count(); } } hd_acc{st.ms_hd, std::chrono::steady_clock::now()}; st.hd_made++;
#endif
    hd_bytes_frame += uint64_t(j->w) * j->h * 4;
    TexEntry e; e.mips = !j->mips.empty();
    if (e.mips) { st.tex_made++; st.tex_made_px += uint64_t(j->w) * j->h; wgpu::TextureDescriptor td; td.size = {j->w, j->h, 1}; td.format = wgpu::TextureFormat::RGBA8Unorm; td.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst; td.label = "gscore HD texture"; td.mipLevelCount = mip_levels(j->w, j->h); e.tex = dev.CreateTexture(&td); }
    else e.tex = texture(j->w, j->h, wgpu::TextureFormat::RGBA8Unorm, wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst, "gscore HD texture");
    upload_texture(e.tex, j->px.data(), j->w, j->h, 4); hd_upload_mips(e.tex, *j); e.view = e.tex.CreateView(); e.w = j->w; e.h = j->h; e.max_alpha = j->max_alpha; e.min_alpha = j->min_alpha;
    if (j->ow) { st.hd_msb_textures++; if (j->changed) st.hd_msb_fixed_textures++; st.hd_msb_texels += j->changed; st.hd_a0_texels += j->a0px; if (j->a0px) st.hd_a0_textures++; }
    e.used = frame_no; hdcache.emplace(j->hk, e); note_hd_unique(j->hk); hd_inflight.erase(j->hk);
  }
  // TEXTURE STOCK: a finished HD texture whose stock texture is not there yet (asked for; made by the submit thread) waits here, with the frame it came in
  std::deque<std::pair<uint64_t, std::unique_ptr<HdJob>>> hd_wait;
  void hd_finish(std::unique_ptr<HdJob> j, wgpu::Texture tex, wgpu::TextureView view) {
    if (nimbus::packs::preload_only()) return;   // per game: no old-route pack stage for a preload-only game (nimbus/pack_preload_only.hpp)
#ifndef NIMBUS_FINAL_RELEASE
    struct HdAcc { double& d; std::chrono::steady_clock::time_point t; ~HdAcc() { d += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count(); } } hd_acc{st.ms_hd, std::chrono::steady_clock::now()}; st.hd_made++;
#endif
    hd_bytes_frame += uint64_t(j->w) * j->h * 4; st.tex_made++; st.tex_made_px += uint64_t(j->w) * j->h;
    TexEntry e; e.tex = std::move(tex); e.view = std::move(view); e.mips = !j->mips.empty();
    upload_texture(e.tex, j->px.data(), j->w, j->h, 4); e.w = j->w; e.h = j->h; e.max_alpha = j->max_alpha; e.min_alpha = j->min_alpha;
    hd_upload_mips(e.tex, *j);
    if (j->ow) { st.hd_msb_textures++; if (j->changed) st.hd_msb_fixed_textures++; st.hd_msb_texels += j->changed; st.hd_a0_texels += j->a0px; if (j->a0px) st.hd_a0_textures++; }
    e.used = frame_no; hdcache.emplace(j->hk, e); note_hd_unique(j->hk); hd_inflight.erase(j->hk);
  }
  // finished textures become GPU textures, within the per-frame upload budget
  void hd_drain() {
    if (nimbus::packs::preload_only()) return;   // per game: no old-route pack stage for a preload-only game (nimbus/pack_preload_only.hpp)
    static const uint64_t cap = [] { const char* e = NIMBUS_DEVENV("NIMBUS_PS2_HD_UPLOAD_MB"); return uint64_t(e ? std::atoi(e) : 6) << 20; }();
    for (size_t i = 0; tpool_on && i < hd_wait.size() && (!lv(L_UPLOAD) || hd_bytes_frame < cap);) {
      wgpu::Texture t; wgpu::TextureView v; HdJob& w_ = *hd_wait[i].second;
      if (tpool_take(w_.w, w_.h, &t, &v, 0, !w_.mips.empty())) { hd_finish(std::move(hd_wait[i].second), std::move(t), std::move(v)); hd_wait.erase(hd_wait.begin() + ptrdiff_t(i)); }
      else if (frame_no - hd_wait[i].first > 30u) { std::unique_ptr<HdJob> j = std::move(hd_wait[i].second); hd_wait.erase(hd_wait.begin() + ptrdiff_t(i)); hd_upload(std::move(j)); }   // never came (a dropped packet): made here after all
      else i++;
    }
    while (!lv(L_UPLOAD) || hd_bytes_frame < cap) {
      std::unique_ptr<HdJob> j; { std::lock_guard<std::mutex> lk(hd_m); if (hd_done.empty()) return; j = std::move(hd_done.front()); hd_done.pop_front(); }
      if (j->mips_only) {   // the smaller levels of a texture that is already drawn (hd_upload_now)
        auto it = hdcache.find(j->hk);
        if (it != hdcache.end() && it->second.tex && it->second.mips && it->second.full && it->second.w == j->w && it->second.h == j->h && !j->mips.empty()) { hd_upload_mips(it->second.tex, *j); it->second.view = it->second.full; hd_mips_done++; upload_selections.clear(); }   // (the remembered selections hold the level-0 view)
        continue; }
      if (tpool_on) { wgpu::Texture t; wgpu::TextureView v;
        if (tpool_take(j->w, j->h, &t, &v, 0, !j->mips.empty())) hd_finish(std::move(j), std::move(t), std::move(v));
        else { tpool_ask(j->w, j->h, 1, !j->mips.empty()); tpool_hd_waited++; hd_wait.emplace_back(frame_no, std::move(j)); if (hd_wait.size() > 256) return; }
        continue; }
#ifndef NIMBUS_FINAL_RELEASE
      struct HdAcc { double& d; std::chrono::steady_clock::time_point t; ~HdAcc() { d += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count(); } } hd_acc{st.ms_hd, std::chrono::steady_clock::now()}; st.hd_made++;
#endif
      hd_bytes_frame += uint64_t(j->w) * j->h * 4;
      TexEntry e; e.tex = texture(j->w, j->h, wgpu::TextureFormat::RGBA8Unorm, wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst, "gscore HD texture");
      upload_texture(e.tex, j->px.data(), j->w, j->h, 4); e.view = e.tex.CreateView(); e.w = j->w; e.h = j->h; e.max_alpha = j->max_alpha; e.min_alpha = j->min_alpha;
      if (j->ow) { st.hd_msb_textures++; if (j->changed) st.hd_msb_fixed_textures++; st.hd_msb_texels += j->changed; st.hd_a0_texels += j->a0px; if (j->a0px) st.hd_a0_textures++; }
      e.used = frame_no; hdcache.emplace(j->hk, e); note_hd_unique(j->hk); hd_inflight.erase(j->hk);
    }
  }
  void upload_texture(const wgpu::Texture& tex, const void* data, uint32_t w, uint32_t h, uint32_t bpp, uint32_t level = 0) {
    // rows padded to 256 bytes and the staging size to 4 KiB (1.7 Mesa ANV lesson: odd-sized uploads spin)
    const uint32_t row = (w * bpp + 255u) & ~255u; const size_t bytes = size_t(row) * h, padded = (bytes + 4095) & ~size_t(4095);
    if (sub_on) {   // 2.1 (kGs21SubmitThread): the same staging bytes in the packet's arena; WriteTexture on the submit thread, in queue order
      const size_t at = sub_r.arena(padded); uint8_t* sp = sub_r.cur->bytes.data() + at;
      if (row != w * bpp) std::memset(sp, 0, padded);
      for (uint32_t y = 0; y < h; y++) std::memcpy(sp + size_t(y) * row, static_cast<const uint8_t*>(data) + size_t(y) * w * bpp, size_t(w) * bpp);
      sub_write_texture(tex, wgpu::Origin3D{}, at, bytes, row, w, h, level);
      return;
    }
    std::vector<uint8_t> stg_local; std::vector<uint8_t>& stg = lv(L_UPLOAD) ? upload_stg : stg_local;   // GS run 4: persistent staging
    if (stg.size() < padded) stg.resize(padded);
    if (row != w * bpp) std::memset(stg.data(), 0, padded);
    for (uint32_t y = 0; y < h; y++) std::memcpy(stg.data() + size_t(y) * row, static_cast<const uint8_t*>(data) + size_t(y) * w * bpp, size_t(w) * bpp);
    wgpu::TexelCopyTextureInfo dst{}; dst.texture = tex; dst.mipLevel = level;
    wgpu::TexelCopyBufferLayout lay{}; lay.bytesPerRow = row; lay.rowsPerImage = h;
    wgpu::Extent3D e{w, h, 1};
    queue.WriteTexture(&dst, stg.data(), bytes, &lay, &e);
  }
  // GS run 4: stencil of Z := alpha MSB of colour target T inside b (GS pixels); the rest of the stencil is cleared to 0 (never read).
  void stencil_fill(Target* T, Target* Z, Box b) {
    const int32_t s = int32_t(T->scale);
    b.x0 = std::max(0, b.x0); b.y0 = std::max(0, b.y0); b.x1 = std::min<int32_t>(b.x1, int32_t(std::min(T->w, Z->w)) - 1); b.y1 = std::min<int32_t>(b.y1, int32_t(std::min(T->h, Z->h)) - 1);
    wgpu::RenderPassDepthStencilAttachment da; da.view = Z->view; da.depthLoadOp = wgpu::LoadOp::Load; da.depthStoreOp = wgpu::StoreOp::Store;
    da.stencilLoadOp = wgpu::LoadOp::Clear; da.stencilStoreOp = wgpu::StoreOp::Store; da.stencilClearValue = 0;
    wgpu::RenderPassDescriptor rp{}; rp.colorAttachmentCount = 0; rp.depthStencilAttachment = &da; rp.timestampWrites = gp.pass("stencil fill");
    auto rpe = enc.BeginRenderPass(&rp);
    if (b.x1 >= b.x0 && b.y1 >= b.y0) {
      wgpu::BindGroupEntry e{}; e.binding = 0; e.textureView = T->view;
      wgpu::BindGroupDescriptor bd; bd.layout = p_fill.GetBindGroupLayout(0); bd.entryCount = 1; bd.entries = &e;
      rpe.SetPipeline(p_fill); rpe.SetBindGroup(0, dev.CreateBindGroup(&bd)); rpe.SetStencilReference(1);
      rpe.SetScissorRect(uint32_t(b.x0 * s), uint32_t(b.y0 * s), uint32_t((b.x1 - b.x0 + 1) * s), uint32_t((b.y1 - b.y0 + 1) * s));
      rpe.Draw(3);
    }
    rpe.End(); st.stencil_fills++; st.passes++;
  }
  void copy_snap(Target* T, Box b) {
    const int32_t s = int32_t(T->scale);
    b.x0 = std::max(0, b.x0); b.y0 = std::max(0, b.y0); b.x1 = std::min<int32_t>(b.x1, int32_t(T->w) - 1); b.y1 = std::min<int32_t>(b.y1, int32_t(T->h) - 1);
    if (b.x1 < b.x0 || b.y1 < b.y0) return;
    wgpu::TexelCopyTextureInfo src{}; src.texture = T->tex; src.origin = {uint32_t(b.x0 * s), uint32_t(b.y0 * s), 0};
    wgpu::TexelCopyTextureInfo dst{}; dst.texture = T->snap; dst.origin = src.origin;
    wgpu::Extent3D e{uint32_t((b.x1 - b.x0 + 1) * s), uint32_t((b.y1 - b.y0 + 1) * s), 1};
    enc.CopyTextureToTexture(&src, &dst, &e);
    if (dbg_copies) { dbg_cp_n++; dbg_cp_px += uint64_t(e.width) * e.height; dbg_cp_full += (b.x0 == 0 && b.y0 == 0 && b.x1 == int32_t(T->w) - 1 && b.y1 == int32_t(T->h) - 1) ? 1u : 0u; }
  }
  // 2.1 dev (GSCORE_DBG_COPIES): snapshot copies (count, whole-target ones, pixels at the internal scale) and passes, per frame over 600 frames
  const bool dbg_copies = NIMBUS_DEVENV("GSCORE_DBG_COPIES") != nullptr; uint64_t dbg_cp_n = 0, dbg_cp_px = 0, dbg_cp_full = 0, dbg_cp_passes0 = 0; uint64_t dbg_fl[8] = {}, dbg_sub0 = 0;   // flushes by site: ring, ring2, slots, resolve, rt write, readback

  // ------------------------------------------------------------------ pipelines
  // STUTTER-FP-BEGIN gscore-key (stutter gate c: manifest staleness hash; tests/stutter_gate/fingerprint.py)
  // AOT precompile (plan step 4): what ONE boot pipeline is (gscore/gs_boot.hpp StaticKey -> descriptor). The descriptor points into
  // the GsDesc: keep a GsDesc where it is until its pipeline has been created.
  struct GsDesc { wgpu::VertexAttribute va[7] = {}; wgpu::VertexBufferLayout vl; wgpu::BlendState bs; wgpu::ColorTargetState ct; wgpu::ConstantEntry ce[2];
                  wgpu::FragmentState fs; wgpu::DepthStencilState ds; wgpu::RenderPipelineDescriptor rp; };
  // The colour blend of a tuple (the alpha channel is never blended). dual: the As factor comes from the second source. false = no blending.
  static bool fill_blend(const BlendTuple& t, bool dual, wgpu::BlendState* bs) {
    if (!t.enabled) return false;
    bs->color.operation = t.op == 1 ? wgpu::BlendOperation::Subtract : t.op == 2 ? wgpu::BlendOperation::ReverseSubtract : wgpu::BlendOperation::Add;
    bs->color.srcFactor = to_factor(t.src); bs->color.dstFactor = to_factor(t.dst);
    if (dual) {   // GS run 4: the As factor comes from the second source
      auto ds1 = [](wgpu::BlendFactor f) { return f == wgpu::BlendFactor::SrcAlpha ? wgpu::BlendFactor::Src1Alpha : f == wgpu::BlendFactor::OneMinusSrcAlpha ? wgpu::BlendFactor::OneMinusSrc1Alpha : f; };
      bs->color.srcFactor = ds1(bs->color.srcFactor); bs->color.dstFactor = ds1(bs->color.dstFactor);
    }
    bs->alpha.operation = wgpu::BlendOperation::Add; bs->alpha.srcFactor = wgpu::BlendFactor::One; bs->alpha.dstFactor = wgpu::BlendFactor::Zero;
    // 2.1 (kOneAsBlend, gs_boot.hpp): the main program blending by As with the alpha written: the fragment alpha is the factor, the stored alpha = factor * the blend constant (128/255)
    if (!dual && (t.mask & 8u) && (t.src == F_SRCA || t.src == F_INV_SRCA || t.dst == F_SRCA || t.dst == F_INV_SRCA)) bs->alpha.srcFactor = wgpu::BlendFactor::Constant;
    return true;
  }
  void describe_static(const StaticKey& s, GsDesc& d) const {
    auto& va = d.va;
    va[0].format = wgpu::VertexFormat::Float32x4; va[0].offset = 0; va[0].shaderLocation = 0;
    va[1].format = wgpu::VertexFormat::Float32x4; va[1].offset = 16; va[1].shaderLocation = 1;
    va[2].format = wgpu::VertexFormat::Uint32; va[2].offset = 32; va[2].shaderLocation = 2;
    va[3].format = wgpu::VertexFormat::Uint32; va[3].offset = 36; va[3].shaderLocation = 3;
    va[4].format = wgpu::VertexFormat::Float32x4; va[4].offset = 40; va[4].shaderLocation = 4;
    va[5].format = wgpu::VertexFormat::Float32x4; va[5].offset = 56; va[5].shaderLocation = 5;
    va[6].format = wgpu::VertexFormat::Float32x4; va[6].offset = 72; va[6].shaderLocation = 6;
    d.vl.arrayStride = sizeof(HwVertex); d.vl.attributeCount = 7; d.vl.attributes = va;
    const Program prog = Program(s.program);
    // blend + write mask: per-draw state (NimbusSetColorTargetState) where the device can; else the fixed table entry is baked.
    // The RMW program blends and masks in the shader (the keep mask of Draw.f3.y): never any blend state, every channel written.
    d.ct.format = wgpu::TextureFormat::RGBA8Unorm; d.ct.blend = nullptr; d.ct.writeMask = wgpu::ColorWriteMask::All;
    if (s.blend != kDynamicBlend) {
      const BlendTuple& t = prog == Program::Dual ? kDualBlends[s.blend].t : kMainBlends[s.blend].t;
      d.ct.blend = fill_blend(t, prog == Program::Dual, &d.bs) ? &d.bs : nullptr; d.ct.writeMask = wgpu::ColorWriteMask(t.mask);
    }
    const VariantDef v = variant_def(Variant(s.variant));   // the shader variant: the folded fields and their values
    d.ce[0].key = "SPEC"; d.ce[0].value = double(v.spec); d.ce[1].key = "SMASK"; d.ce[1].value = double(v.smask);
    d.fs.module = prog == Program::Dual ? m_draw_ds : m_draw; d.fs.entryPoint = prog == Program::Rmw ? "fs_rmw" : prog == Program::Dual ? "fs_main_ds" : "fs_main";
    d.fs.targetCount = 1; d.fs.targets = &d.ct; d.fs.constantCount = 2; d.fs.constants = d.ce;
    // depth compare, depth write and the stencil DATE state are per-draw state (apply_dynamic): the values baked here are never used
    auto& ds = d.ds; ds.format = zfmt; ds.depthWriteEnabled = wgpu::OptionalBool::False; ds.depthCompare = wgpu::CompareFunction::Always;
    auto& rp = d.rp; rp.label = "gscore draw"; rp.layout = draw_layout;
    rp.vertex.module = m_draw; rp.vertex.entryPoint = "vs_main"; rp.vertex.bufferCount = 1; rp.vertex.buffers = &d.vl;
    if ((rows21 || tri22) && (v.spec & S_NATIVE_TRI)) {
      va[0].format = wgpu::VertexFormat::Float32x3; va[0].offset = 0;
      va[1].format = wgpu::VertexFormat::Float32x4; va[1].offset = 12;
      va[2].offset = 28; va[3].offset = 32;
      va[4].format = wgpu::VertexFormat::Float32x3; va[4].offset = 36;
      d.vl.arrayStride = sizeof(Bt3TriangleVertex); d.vl.attributeCount = 5;
      rp.vertex.entryPoint = "vs_bt3_triangle";
    }
    if ((rows21 || tri22) && (v.spec & (S_NATIVE_TRI | S_MODEL_FUSED))) { rp.vertex.constantCount = 2; rp.vertex.constants = d.ce; }
    rp.primitive.topology = wgpu::PrimitiveTopology::TriangleList; rp.primitive.cullMode = wgpu::CullMode::None;
    rp.depthStencil = s.has_depth ? &d.ds : nullptr; rp.fragment = &d.fs;
  }
  // The per-draw state of a pass key, set on the open render pass with the Nimbus Dawn setters (a group set on a pass overrides the
  // pipelines' value until the pass ends). ps.dkey = the key last applied in this pass: a group is sent only when it changed.
  void apply_dynamic(uint32_t key) {
    const uint32_t ch = ps.dyn_any ? (key ^ ps.dkey) : ~0u;
    if (key & K_DEPTH) {
      if (ch & K_DEPTHSTATE) {
        static const wgpu::CompareFunction cmp[4] = {wgpu::CompareFunction::Never, wgpu::CompareFunction::Always, wgpu::CompareFunction::GreaterEqual, wgpu::CompareFunction::Greater};
        pass.NimbusSetDepthState(cmp[(key >> K_ZCMP_SHIFT) & 3], (key & K_ZWRITE) ? wgpu::OptionalBool::True : wgpu::OptionalBool::False);
      }
      if (has_ds8 && (ch & K_STENCILSTATE)) {   // GS run 4: DATE as a stencil test (stencil = alpha MSB; reference = DATM)
        wgpu::StencilFaceState f{}; uint32_t m = 0;   // stencil off: compare Always, every operation Keep, masks 0
        if (key & K_STEN) {
          const uint32_t so = (key >> K_SOP_SHIFT) & 3u;
          f.compare = (key & K_SCMP_ALWAYS) ? wgpu::CompareFunction::Always : wgpu::CompareFunction::Equal;
          f.passOp = so == 1 ? wgpu::StencilOperation::IncrementClamp : so == 2 ? wgpu::StencilOperation::DecrementClamp : so == 3 ? wgpu::StencilOperation::Replace : wgpu::StencilOperation::Keep;
          m = 1;
        }
        pass.NimbusSetStencilState(&f, &f, m, m);
      }
    }
    if (caps.dynamic_blend && (ch & (K_BLENDSTATE | K_DS | K_RMW))) {
      if (key & K_RMW) pass.NimbusSetColorTargetState(0, wgpu::ColorWriteMask::All, nullptr);
      else { const BlendTuple t = blend_tuple(key); wgpu::BlendState bs; const bool on = fill_blend(t, (key & K_DS) != 0, &bs); pass.NimbusSetColorTargetState(0, wgpu::ColorWriteMask(t.mask), on ? &bs : nullptr); }
    }
    ps.dkey = key; ps.dyn_any = true;
  }
  // STUTTER-FP-END gscore-key
  // The boot pipeline of a pass (key, shape word): a lookup, never a creation. A miss cannot happen by rule (gs_boot.hpp: rule 1 in
  // draw() sends unlisted blend states to the RMW program; rule 2 falls back to the base variant); if it does, that is a fault in
  // the rule, and the process stops with the state named rather than drawing wrongly or compiling mid-game.
  // 2.0 2026-11-11: BACKGROUND SPECIALISATION. A pass that has no hot-pass row (gs_boot.hpp kExact) draws with its boot
  // pipeline at once; its fully folded pipeline (the whole shape word, as 1.9's specialised shaders and as a row's) is built in the
  // background and replaces the boot one when ready. At most kMaxSpec per session. GSCORE_NO_BG_SPEC=1: off (boot pipelines only).
  // The rows are what play draws with (built at boot, nothing compiles); this is only the net under them for a shape nobody listed.
  struct SpecPipe { wgpu::RenderPipeline p; std::atomic<int> state{0}; };   // 1 building, 2 ready, 3 failed
  std::unordered_map<uint64_t, std::shared_ptr<SpecPipe>> spec_pipes; unsigned spec_started = 0; bool spec_cap_said = false;
  static constexpr unsigned kMaxSpec = 512;
  bool bg_spec = NIMBUS_DEVENV("GSCORE_NO_BG_SPEC") == nullptr;   // (off for a kGs21Rows game: see the constructor)
  const wgpu::RenderPipeline* spec_pipeline(const StaticKey& s, uint32_t spec) {
    // The read-modify-write shader is specialized too (fs_rmw reads the same SPEC / SMASK
    // constants as fs_main). RP5 Infinite World 3x: one full-screen RMW draw (As > 0x80) on the generic shader took about 16 ms of GPU a
    // frame (about 7.8 ns a pixel against about 0.8 on specialised shaders) and held the scene at 45 fps for about 20 s.
    // HOTPASS (2026-11-11): a row's pipeline is folded completely already. Every other pass gets the WHOLE shape word folded, the lean
    // ones too (before: a pass with one gate kept both gates in its shader, and lean passes were never specialised).
    if (!bg_spec || s.variant >= uint8_t(Variant::Exact0)) return nullptr;
    const uint32_t smask = S_ALL;
    const uint64_t k = uint64_t(static_key_id(s)) | (uint64_t(spec & smask) << 32);
    auto it = spec_pipes.find(k);
    if (it != spec_pipes.end()) return it->second->state.load(std::memory_order_acquire) == 2 ? &it->second->p : nullptr;
    if (spec_started >= kMaxSpec) { if (!spec_cap_said) { spec_cap_said = true; std::fprintf(stderr, "[gscore] background specialisation: %u pass shapes reached, later ones keep their boot pipeline\n", kMaxSpec); } return nullptr; }
    spec_started++;
    std::shared_ptr<SpecPipe> sp = std::make_shared<SpecPipe>(); sp->state.store(1); spec_pipes.emplace(k, sp);
    GsDesc d; describe_static(s, d);
    d.ce[0].value = double(spec & smask); d.ce[1].value = double(smask); d.rp.label = "gscore draw (background specialisation)";
    const uint64_t t0 = nimbus::pipes::now_ns();
    // pipes-counted-by: nimbus::pipes::created("bg-spec") in the completion callback below (the one creation the boot lock lets through after boot: allow_background_after_lock, gscore only)
    dev.CreateRenderPipelineAsync(&d.rp, wgpu::CallbackMode::AllowSpontaneous,
      [sp, k, t0](wgpu::CreatePipelineAsyncStatus st, wgpu::RenderPipeline p, wgpu::StringView) {
        if (st == wgpu::CreatePipelineAsyncStatus::Success) { sp->p = std::move(p); nimbus::pipes::created(nimbus::pipes::kGs, "bg-spec", &k, sizeof k, t0, nimbus::pipes::now_ns(), true); sp->state.store(2, std::memory_order_release); }
        else sp->state.store(3, std::memory_order_release);
        sp->state.notify_all();
      });
    return nullptr;
  }
  // HOTPASS: the answer for a (pass key, shape word) that can no longer change is remembered (a hot-pass row; a background pipeline that
  // is ready), so the row search and the map lookup run once per pass shape, not once per draw.
  struct PipeMemo { uint64_t k = ~0ull; const wgpu::RenderPipeline* p = nullptr; bool hot = false; uint64_t sid = 0; };
  // 2.1 dev (GSCORE_DBG_ROWS): passes per hot-pass row and per shape outside the rows (static key id | shape << 32, the bg-spec log's key), for the
  // per-game row harvest; dumped every 3000 frames
  const bool dbg_rows = NIMBUS_DEVENV("GSCORE_DBG_ROWS") != nullptr; std::unordered_map<uint64_t, uint64_t> dbg_row_n;
  const unsigned dbg_rows_every = dbg_rows ? unsigned(std::max(600, std::atoi(NIMBUS_DEVENV("GSCORE_DBG_ROWS")))) : 3000u;   // (GSCORE_DBG_ROWS=N: dumped every N frames; below 600: every 3000... a plain 1 means 3000)
  // Optional approximations for a
  // kGs21NativeRows game. Bits: 1 native glow (kGs22NativeGlow), 4 blends whose
  // factor As / FIX passes 1.0 drawn by the hardware blend (factor held at 1.0) instead of the read-modify-write program, 8 an alpha test that only cuts
  // alpha under a low reference dropped on a blended draw (no discard: early depth stays on). (Bit 2, the work targets every other game frame, was REMOVED on the: it flickered on Android.) Set by the player's options (set_perf: GsRenderOptions::perf_options, the settings menu); 0 = the exact picture.
  uint32_t perf22 = 0, perf_avail22 = 0;
  void set_perf(uint32_t bits) { bits &= perf_avail22; if (bits == perf22) return; perf22 = bits;
    std::fprintf(stderr, "[gscore] performance options: %u (1 native glow, 4 over-1.0 blends by hardware, 8 low alpha test dropped)\n", perf22); }
  uint64_t ate_dropped = 0, ate_soft = 0;
  uint64_t copy22_n = 0;
  uint64_t zero_as_folded = 0;   // 2.4: blends (A - B) * As + Cd with no fragment alpha above 0, drawn as alpha-only writes
  uint64_t yyh_ate_culled = 0;   // 2.4: YYH ATST GREATER 0 + AFAIL KEEP sprites with flat fcol alpha == 0 skipped on CPU
  uint64_t yyh_zero_flat_n = 0;  // 2.4: YYH zero-alpha folded alpha-only draws collapsed to flat untextured row 00000000
  uint64_t yyh_sprite_m3_n = 0;  // 2.4: YYH filtered mode-2 sprites routed to precompiled mode-3 boot rows
  uint64_t st_region_alpha = 0;   // 2.2: draws whose texture alpha bound came from the cells they read
  std::map<std::string, uint64_t> dbg_lean2_why;   // 2.2 dev (GSCORE_DBG_ROWS): why a textured draw did not take a float row
  std::unordered_map<uint64_t, uint64_t> dbg_native_want;   // compact-triangle passes that found no row (shape | program << 32 | depth << 34 | blend << 35): the rows a device class still lacks
  void dbg_rows_dump() {
    std::vector<std::pair<uint64_t, uint64_t>> v(dbg_row_n.begin(), dbg_row_n.end()); std::sort(v.begin(), v.end(), [](auto& x, auto& y) { return x.second > y.second; });
    std::fprintf(stderr, "[rows] frame %llu: %zu shapes\n", (unsigned long long)frame_no, v.size());
    for (auto& e : v) { const uint32_t sid = uint32_t(e.first), spec = uint32_t(e.first >> 32); const unsigned var = (sid >> 3) & 0xFFFFu;   /* 2.2: 16-bit variant */
      std::fprintf(stderr, "[rows] %s key %08x%08x n %llu var %u prog %u depth %u blend %u shape %08x\n", var >= 6u ? "ROW" : "off", __builtin_bswap32(sid), __builtin_bswap32(spec), (unsigned long long)e.second, var, (sid >> 1) & 3u, sid & 1u, (sid >> 19) & 255u, spec); }
    std::vector<std::pair<uint64_t, uint64_t>> w(dbg_native_want.begin(), dbg_native_want.end()); std::sort(w.begin(), w.end(), [](auto& x, auto& y) { return x.second > y.second; });
    for (auto& e : dbg_lean2_why) std::fprintf(stderr, "[rows] TRI %s n %llu\n", e.first.c_str(), (unsigned long long)e.second);
    std::fprintf(stderr, "[rows] full-alpha blends drawn opaque %llu | region alpha bounds used %llu | alpha tests that cannot fail %llu, dropped by option 8 %llu\n", (unsigned long long)copy22_n, (unsigned long long)st_region_alpha, (unsigned long long)ate_dropped, (unsigned long long)ate_soft);
    for (auto& e : w) std::fprintf(stderr, "[rows] WANT shape %08x prog %u depth %u blend %u n %llu\n", uint32_t(e.first), unsigned((e.first >> 32) & 3u), unsigned((e.first >> 34) & 1u), unsigned((e.first >> 35) & 255u), (unsigned long long)e.second); }
  std::array<PipeMemo, 512> pipe_memo;
  struct RowMemo { uint64_t k = 0; bool has = false; }; std::array<RowMemo, 256> row_memo;   // draw(): does a compact-triangle pass have its row
  const wgpu::RenderPipeline& boot_pipeline(uint32_t key, uint32_t spec) {
    const uint64_t mk = uint64_t(key & (K_STATIC | K_BLENDSTATE)) | (uint64_t(spec) << 32);   // what resolve_static reads of the key
    PipeMemo& m = pipe_memo[size_t((mk * 0x9E3779B97F4A7C15ull) >> 55)];
    if (m.k == mk) { (m.hot ? st.pass_hot : st.pass_folded)++; if (dbg_rows) dbg_row_n[m.sid]++; return *m.p; }
    if (spec & S_NATIVE_TRI) {
      const uint8_t prog = uint8_t((key & K_RMW) ? Program::Rmw : (key & K_DS) ? Program::Dual : Program::Main);
      const int blend = caps.dynamic_blend || prog == uint8_t(Program::Rmw) ? int(kDynamicBlend) : blend_index(Program(prog), blend_tuple(key));
      if (blend < 0 || exact_row(prog, (key & K_DEPTH) ? 1 : 0, uint8_t(blend), spec, caps) < 0) spec &= ~S_NATIVE_TRI;
    }
    StaticKey s;
    if (resolve_static(key, spec, caps, &s)) {
      const uint64_t dsid = uint64_t(static_key_id(s)) | (uint64_t(spec) << 32); if (dbg_rows) dbg_row_n[dsid]++;
      if (s.variant >= uint8_t(Variant::Exact0)) {   // a hot-pass row: folded completely, built at boot
        const wgpu::RenderPipeline& p = boot_pipes[boot_slot(s)]; if (p) { st.pass_hot++; m = PipeMemo{mk, &p, true, dsid}; return p; }
      } else {
        if (const wgpu::RenderPipeline* sp = spec_pipeline(s, spec)) { st.pass_folded++; m = PipeMemo{mk, sp, false, dsid}; return *sp; }   // not listed: folded in the background, ready
        const wgpu::RenderPipeline& p = boot_pipes[boot_slot(s)]; if (p) { st.pass_boot++; if (rows21 && !bg_spec) m = PipeMemo{mk, &p, false, dsid}; return p; }   // not listed, not ready yet (or the net is off): one of the six boot variants
      }
    }
    std::fprintf(stderr, "[gscore] FATAL: no boot pipeline for pass key %08x shape %08x (per-draw blend %d, dual %d, stencil %d). The boot set must hold every state by rule (gscore/gs_boot.hpp). Aborting.\n",
                 key, spec, int(caps.dynamic_blend), int(caps.dual), int(caps.stencil));
    std::fflush(stderr); std::abort();
  }

  const wgpu::BindGroup& bg1(const wgpu::TextureView& u, const wgpu::TextureView& f, const wgpu::Sampler& smp, const wgpu::TextureView& dst, const wgpu::TextureView& dep) {
    uint64_t k = mix64(mix64(uint64_t(reinterpret_cast<uintptr_t>(u.Get())), uint64_t(reinterpret_cast<uintptr_t>(f.Get()))),
                       mix64(uint64_t(reinterpret_cast<uintptr_t>(smp.Get())), uint64_t(reinterpret_cast<uintptr_t>(dst.Get()))));
    if (wgsl21) k = mix64(k, uint64_t(reinterpret_cast<uintptr_t>(dep.Get())));   // 2.1 texts: TEXD is part of the group
    if (k == bg1_last_k && bg1_last_gen == bg1_gen && bg1_last) return bg1_last;   // GS run 5 (doc 7 item 11): last result
    if (auto it = bg1_cache.find(k); it != bg1_cache.end()) { it->second.used = frame_no; bg1_last_k = k; bg1_last_gen = bg1_gen; bg1_last = it->second.g; return bg1_last; }
    wgpu::BindGroupEntry e[7] = {};
    e[0].binding = 0; e[0].textureView = u; e[1].binding = 1; e[1].textureView = f; e[2].binding = 2; e[2].sampler = smp; e[3].binding = 3; e[3].textureView = dst;
    e[4].binding = 4; e[4].textureView = dep;   // 2.1 texts: the depth target of a shuffle (texmode 6), else a 1x1 dummy
    wgpu::BindGroupDescriptor bd; bd.layout = bgl1; bd.entryCount = wgsl21 ? 5 : 4; bd.entries = e;
    static const double dbg_bs = [] { const char* e_ = NIMBUS_DEVENV("GSCORE_DBG_TEXSLOW"); return e_ ? std::atof(e_) : 0.0; }(); const auto bt0 = std::chrono::steady_clock::now();
    auto g = dev.CreateBindGroup(&bd); st.bg1_creates++; bg1_cache.emplace(k, Bg1Entry{g, frame_no});
    if (dbg_bs > 0) { const double bm = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - bt0).count(); if (bm >= dbg_bs) std::fprintf(stderr, "[texslow] f%llu CreateBindGroup %.1f ms\n", (unsigned long long)frame_no, bm); } bg1_last_k = k; bg1_last_gen = bg1_gen; bg1_last = g; return bg1_last;
  }
  uint64_t bg1_last_k = 0, bg1_gen = 1, bg1_last_gen = 0; wgpu::BindGroup bg1_last;
  void bg1_clear() { bg1_cache.clear(); bg1_gen++; bg1_last = nullptr; }

  void begin_pass(Target* c, Target* z, const std::string& cat = std::string()) {
    if (pass && pass_c == c && pass_z == z && (!gp.open || gp_natural || cat == pass_cat)) return;   // 2.2 dev: SAGAS_GPU_PROF=2 times the natural passes (no split per draw category)
    if (!hoist_on) end_pass(); else if (hoist_enter(c, z, false)) return;
    pass_cat = cat;
    wgpu::RenderPassColorAttachment ca; ca.view = c->view; ca.loadOp = wgpu::LoadOp::Load; ca.storeOp = wgpu::StoreOp::Store;
    wgpu::RenderPassDepthStencilAttachment da; if (z) { da.view = z->view; da.depthLoadOp = wgpu::LoadOp::Load; da.depthStoreOp = wgpu::StoreOp::Store;
      if (tile && pend_zclear_off == walk_off && pend_zclear_T == c && pend_zclear_Z == z && cur_f) { da.depthLoadOp = wgpu::LoadOp::Clear; da.depthClearValue = pend_zclear_v; tile_zload_cleared++; }   // TILE: the run's first depth use is a fill of the whole target (run_needs_depth)
      pend_zclear_off = ~0u;
      const bool st_always = env_st_always || !lv(L_STENCIL_DISCARD);
      if (has_ds8) { const bool keep = st_always || (sv_valid && z == sv_Z);   // GS run 4: the stencil is only kept for the tracked pair; else clear + discard (tilers)
        da.stencilLoadOp = keep ? wgpu::LoadOp::Load : wgpu::LoadOp::Clear; da.stencilStoreOp = keep ? wgpu::StoreOp::Store : wgpu::StoreOp::Discard; da.stencilClearValue = 0; } }
    wgpu::RenderPassDescriptor rp; rp.colorAttachmentCount = 1; rp.colorAttachments = &ca; rp.depthStencilAttachment = z ? &da : nullptr;
    if (gp.open) { char nm[160]; std::snprintf(nm, sizeof nm, "draw %s %ux%u%s", cat.c_str(), c->w * c->scale, c->h * c->scale, prof_sig ? pass_sig.c_str() : ""); rp.timestampWrites = gp.pass(nm); }
    hoist_mark(c); pass = enc.BeginRenderPass(&rp); pass_c = c; pass_z = z; st.passes++; ps = PassState{}; pd = PendDraw{};
    { static const long dpf = NIMBUS_DEVENV("GSCORE_DBG_PASSES") ? std::atol(NIMBUS_DEVENV("GSCORE_DBG_PASSES")) : -1;   // 2.1 dev: every pass of frames N..N+3
      if (dpf >= 0 && long(frame_no) >= dpf && long(frame_no) < dpf + 4) { if (dbg_pass_open) std::fprintf(stderr, " draws %u\n", dbg_pass_draws);
        std::fprintf(stderr, "[pass] f%llu c bp %u fbw %u psm %x %ux%u s%u z %s%u cat %s%s end@%u", (unsigned long long)frame_no, c->bp, c->fbw, c->psm, c->w * c->scale, c->h * c->scale, c->scale, z ? "bp " : "none ", z ? z->bp : 0u, pass_cat.c_str(), held.on ? " (moved in front of the held frame pass)" : "", dbg_end_line);
        dbg_pass_open = true; dbg_pass_draws = 0; } }
  }

  // GS run 4: the frame clear the game draws (untextured unblended sprite over the whole target, depth ALWAYS) as the pass's LoadOp::Clear:
  // colour, depth and the stencil (= the alpha MSB) get the same values the draw would write, without the full-target load + shading.
  // 2.1 (BT3, GPU): a pass on (c, z) whose depth starts as one value everywhere: the depth half of a full-target sprite that writes depth with
  // ZTST ALWAYS (SLUS21678 lays three of these over the frame before its 2D layers), done by the pass's load operation instead of by
  // rasterising the depth of every pixel. The colour is loaded as usual; the stencil follows begin_pass's rule.
  uint64_t zfills = 0;
  void begin_zclear(Target* c, Target* z, float zv) {
    end_pass(); pass_cat = "zclear";
    wgpu::RenderPassColorAttachment ca; ca.view = c->view; ca.loadOp = wgpu::LoadOp::Load; ca.storeOp = wgpu::StoreOp::Store;
    wgpu::RenderPassDepthStencilAttachment da; da.view = z->view; da.depthLoadOp = wgpu::LoadOp::Clear; da.depthStoreOp = wgpu::StoreOp::Store; da.depthClearValue = zv;
    if (has_ds8) { const bool keep = env_st_always || !lv(L_STENCIL_DISCARD) || (sv_valid && z == sv_Z);
      da.stencilLoadOp = keep ? wgpu::LoadOp::Load : wgpu::LoadOp::Clear; da.stencilStoreOp = keep ? wgpu::StoreOp::Store : wgpu::StoreOp::Discard; da.stencilClearValue = 0; }
    wgpu::RenderPassDescriptor rp; rp.colorAttachmentCount = 1; rp.colorAttachments = &ca; rp.depthStencilAttachment = &da;
    if (gp.open) { char nm[96]; std::snprintf(nm, sizeof nm, "draw zclear %ux%u", c->w * c->scale, c->h * c->scale); rp.timestampWrites = gp.pass(nm); }
    hoist_mark(c); pass = enc.BeginRenderPass(&rp); pass_c = c; pass_z = z; st.passes++; ps = PassState{}; pd = PendDraw{}; zfills++;
    { static const long dpf = NIMBUS_DEVENV("GSCORE_DBG_PASSES") ? std::atol(NIMBUS_DEVENV("GSCORE_DBG_PASSES")) : -1;   // 2.1 dev: every pass of frames N..N+3
      if (dpf >= 0 && long(frame_no) >= dpf && long(frame_no) < dpf + 4) { if (dbg_pass_open) std::fprintf(stderr, " draws %u\n", dbg_pass_draws);
        std::fprintf(stderr, "[pass] f%llu c bp %u fbw %u psm %x %ux%u s%u z bp %u cat %s end@%u", (unsigned long long)frame_no, c->bp, c->fbw, c->psm, c->w * c->scale, c->h * c->scale, c->scale, z->bp, pass_cat.c_str(), dbg_end_line);
        dbg_pass_open = true; dbg_pass_draws = 0; } }
  }
  void begin_clear(Target* c, Target* z, uint32_t rgba, bool zclear, float zv) {
    if (!hoist_on) end_pass(); else hoist_enter(c, z, true);   // (HOIST: never the held pass itself; may give c its second texture)
    pass_cat = "clear";
    wgpu::RenderPassColorAttachment ca; ca.view = c->view; ca.loadOp = wgpu::LoadOp::Clear; ca.storeOp = wgpu::StoreOp::Store;
    ca.clearValue = {double(rgba & 255u) / 255.0, double((rgba >> 8) & 255u) / 255.0, double((rgba >> 16) & 255u) / 255.0, double(rgba >> 24) / 255.0};
    wgpu::RenderPassDepthStencilAttachment da;
    if (z) {
      da.view = z->view; da.depthLoadOp = zclear ? wgpu::LoadOp::Clear : wgpu::LoadOp::Load; da.depthStoreOp = wgpu::StoreOp::Store; da.depthClearValue = zv;
      if (has_ds8) { da.stencilLoadOp = wgpu::LoadOp::Clear; da.stencilStoreOp = wgpu::StoreOp::Store; da.stencilClearValue = (rgba >> 31) & 1u; }
    }
    wgpu::RenderPassDescriptor rp; rp.colorAttachmentCount = 1; rp.colorAttachments = &ca; rp.depthStencilAttachment = z ? &da : nullptr;
    if (gp.open) { char nm[96]; std::snprintf(nm, sizeof nm, "draw clear %ux%u", c->w * c->scale, c->h * c->scale); rp.timestampWrites = gp.pass(nm); }
    hoist_mark(c); pass = enc.BeginRenderPass(&rp); pass_c = c; pass_z = z; st.passes++; ps = PassState{}; pd = PendDraw{};
    { static const long dpf = NIMBUS_DEVENV("GSCORE_DBG_PASSES") ? std::atol(NIMBUS_DEVENV("GSCORE_DBG_PASSES")) : -1;   // 2.1 dev: every pass of frames N..N+3
      if (dpf >= 0 && long(frame_no) >= dpf && long(frame_no) < dpf + 4) { if (dbg_pass_open) std::fprintf(stderr, " draws %u\n", dbg_pass_draws);
        std::fprintf(stderr, "[pass] f%llu c bp %u fbw %u psm %x %ux%u s%u z %s%u cat %s%s end@%u", (unsigned long long)frame_no, c->bp, c->fbw, c->psm, c->w * c->scale, c->h * c->scale, c->scale, z ? "bp " : "none ", z ? z->bp : 0u, pass_cat.c_str(), held.on ? " (moved in front of the held frame pass)" : "", dbg_end_line);
        dbg_pass_open = true; dbg_pass_draws = 0; } }
    if (z && has_ds8) { sv_T = c; sv_Z = z; sv_valid = true; sv_stale = false; } else sv_drop(c);
    st.clears++;
  }

  // ------------------------------------------------------------------ 2.1: shuffles
  // A draw through a 16-bit view (CT16 / CT16S) of a buffer that is a live CT32 colour target, textured with a 16-bit view (CT16 / CT16S / Z16 /
  // Z16S) of a 32-bit colour or depth target, whose sprites pair every written 16-bit pixel with a texel that is a half of the SAME 32-bit pixel
  // (SLUS21678 moves bits 8-15 of the depth into the frame's alpha this way every fight frame). Proven pixel by pixel once per distinct draw
  // (gscore/gs_layout.h, memoised by the draw's buffers and sprites), then drawn as what it is: a move of one 16-bit half between the two
  // 32-bit targets at their own scale (each internal pixel moves its own value), never through a separate 16-bit copy of the buffer. Any
  // other draw through a 16-bit view keeps the ordinary path (its own CT16 target).
  struct ShufflePlan { bool ok = false; uint32_t hs = 0, hd = 0; std::vector<Box> boxes; uint64_t px = 0; };
  std::unordered_map<uint64_t, ShufflePlan> shuffle_plans; std::vector<NimbusGsVertex> shuffle_verts;
  ShufflePlan prove_shuffle(const DrawCtx& c, const Scissor& sc, const Target* D32, const Target* S32) {
    static std::once_flag once; std::call_once(once, [] { gsl_init(); });
    ShufflePlan P; st.shuffle_proofs++;
    const NimbusGsTarget& TG = *c.target; const NimbusGsTexture& t = *c.texture;
    const int ds = gsl_storage(TG.fb_psm), ss = gsl_storage(t.psm), s32 = S32->depth ? GSL_Z32 : GSL_CT32;
    const uint32_t dbw = std::clamp<uint32_t>(TG.fbw, 64u, 2048u) / 64u, tw = std::max<uint32_t>(1, t.w), th = std::max<uint32_t>(1, t.h);
    std::vector<uint8_t> cov(size_t(D32->w) * D32->h, 0); int hs = -1, hd = -1;
    for (uint32_t i = 0; i + 6 <= c.draw->vertex_count; i += 6) {
      const NimbusGsVertex& q = c.verts[i];
      const float x0f = q.sp0[0], y0f = q.sp0[1], x1f = q.sp0[2], y1f = q.sp0[3], s0 = q.sp1[0], t0 = q.sp1[1], s1 = q.sp1[2], t1 = q.sp1[3];   // 1/16 pixel; texels
      if (!(x0f < x1f && y0f < y1f) || std::fmod(x0f, 16.0f) != 0.0f || std::fmod(y0f, 16.0f) != 0.0f || std::fmod(x1f, 16.0f) != 0.0f || std::fmod(y1f, 16.0f) != 0.0f) return P;
      const int32_t X0 = int32_t(x0f) / 16, Y0 = int32_t(y0f) / 16, X1 = int32_t(x1f) / 16, Y1 = int32_t(y1f) / 16;   // pixels [X0, X1) x [Y0, Y1)
      if (s1 - s0 != float(X1 - X0) || t1 - t0 != float(Y1 - Y0) || s0 != std::floor(s0) || t0 != std::floor(t0)) return P;   // one texel per pixel
      for (int32_t y = std::max(Y0, sc.y0); y < Y1 && y <= sc.y1; y++) for (int32_t x = std::max(X0, sc.x0); x < X1 && x <= sc.x1; x++) {
        const int32_t u = int32_t(s0) + (x - X0), v = int32_t(t0) + (y - Y0);
        if (u < 0 || v < 0 || uint32_t(u) >= tw || uint32_t(v) >= th) return P;
        const uint32_t da = gsl_addr(ds, TG.fbp_block, dbw, uint32_t(x), uint32_t(y)), sa = gsl_addr(ss, t.tbp0_block, t.tbw, uint32_t(u), uint32_t(v));
        uint32_t DX, DY, SX, SY;
        if (!gsl_xy32(GSL_CT32, D32->bp, D32->fbw / 64u, D32->h, da, &DX, &DY) || !gsl_xy32(s32, S32->bp, S32->fbw / 64u, S32->h, sa, &SX, &SY)) return P;
        const int h_d = int((da >> 1) & 1u), h_s = int((sa >> 1) & 1u);
        if (DX != SX || DY != SY || (hd >= 0 && hd != h_d) || (hs >= 0 && hs != h_s)) return P;
        hd = h_d; hs = h_s;
        uint8_t& cv = cov[size_t(DY) * D32->w + DX]; if (cv) return P;   // one 32-bit pixel written twice by one draw: the order would matter
        cv = 1; P.px++;
      }
    }
    if (hs < 0) return P;
    // the 32-bit pixels written, as boxes: runs per row, extended down while the next row has the same run
    std::map<std::pair<int32_t, int32_t>, size_t> open, next;
    for (int32_t y = 0; y < int32_t(D32->h); y++) {
      next.clear(); const uint8_t* row = &cov[size_t(y) * D32->w];
      for (int32_t x = 0; x < int32_t(D32->w);) {
        if (!row[x]) { x++; continue; }
        int32_t e = x; while (e < int32_t(D32->w) && row[e]) e++;
        auto it = open.find({x, e});
        if (it != open.end()) { P.boxes[it->second].y1 = y; next[{x, e}] = it->second; }
        else { P.boxes.push_back(Box{x, y, e - 1, y}); next[{x, e}] = P.boxes.size() - 1; }
        x = e;
      }
      open.swap(next);
    }
    st.shuffle_px += P.px; P.ok = true; P.hs = uint32_t(hs); P.hd = uint32_t(hd); return P;
  }
  bool try_shuffle(const DrawCtx& c, const Scissor& sc) {
    const NimbusGsState& S = *c.state; const NimbusGsTarget& TG = *c.target; const NimbusGsTexture& t = *c.texture;
    if ((c.draw->prim_type & 7u) != 6u || !c.fst() || c.abe() || c.fge() || c.aa1()) return false;
    if (!(t.psm == PSMCT16 || t.psm == PSMCT16S || t.psm == PSMZ16 || t.psm == PSMZ16S)) return false;
    const Test test = test_reg(c.ctx ? S.test_2 : S.test_1);
    if ((test.ate && test.atst != 1) || test.date || (test.zte && (test.ztst != 1 || !TG.zmsk))) return false;   // a pure move: no alpha, destination-alpha or depth test, no depth write
    const uint32_t fbw = std::clamp<uint32_t>(TG.fbw, 64u, 2048u);
    auto dit = tmap.find(uint64_t(0) | uint64_t(TG.fbp_block) << 1 | uint64_t(fbw) << 20 | uint64_t(PSMCT32) << 40);
    if (dit == tmap.end()) return false;
    Target* D32 = dit->second;
    const TexRec* tr = texrecs.find(t.id); if (!tr || !tr->has_src || tr->src.kind != NGS_SRC_TARGET) return false;
    Target* S32 = nullptr;
    { const NimbusGsTexSrc& s = tr->src; auto it = tmap.find(uint64_t(s.tgt_depth) | uint64_t(s.tgt_bp_block) << 1 | uint64_t(s.tgt_fbw) << 20 | uint64_t(s.tgt_psm) << 40); if (it != tmap.end()) S32 = it->second; }
    if (!S32 || S32->bp != t.tbp0_block || S32->fbw != t.tbw * 64u || S32->scale != D32->scale || D32->bp % 32u || S32->bp % 32u) return false;
    if (S32->depth ? !(S32->psm == PSMZ32 || S32->psm == PSMZ24) : S32->psm != PSMCT32) return false;
    uint64_t key = mix64(mix64(uint64_t(TG.fbp_block) | uint64_t(fbw) << 16 | uint64_t(TG.fb_psm) << 32, uint64_t(t.tbp0_block) | uint64_t(t.tbw) << 16 | uint64_t(t.psm) << 32),
                         mix64(uint64_t(S32->psm) | uint64_t(S32->depth) << 8 | uint64_t(t.w) << 16 | uint64_t(t.h) << 32, uint64_t(uint32_t(sc.x0)) | uint64_t(uint32_t(sc.y0)) << 16 | uint64_t(uint32_t(sc.x1)) << 32 | uint64_t(uint32_t(sc.y1)) << 48));
    key = mix64(key, uint64_t(D32->h) | uint64_t(S32->h) << 32 | uint64_t(D32->w) << 48);
    for (uint32_t i = 0; i + 6 <= c.draw->vertex_count; i += 6) { const NimbusGsVertex& q = c.verts[i]; uint64_t a, b; std::memcpy(&a, q.sp0, 8); std::memcpy(&b, q.sp0 + 2, 8); key = mix64(mix64(key, a), b); std::memcpy(&a, q.sp1, 8); std::memcpy(&b, q.sp1 + 2, 8); key = mix64(mix64(key, a), b); }
    auto pit = shuffle_plans.find(key);
    if (pit == shuffle_plans.end()) { if (shuffle_plans.size() > 256) shuffle_plans.clear(); pit = shuffle_plans.emplace(key, prove_shuffle(c, sc, D32, S32)).first; }
    const ShufflePlan& P = pit->second;
    if (!P.ok) { st.shuffle_refused++; return false; }
    // the 16-bit view of this buffer is never a separate picture again: the 32-bit target is newer
    if (auto v = tmap.find(uint64_t(0) | uint64_t(TG.fbp_block) << 1 | uint64_t(fbw) << 20 | uint64_t(TG.fb_psm) << 40); v != tmap.end()) { end_pass(); drop_target(v->second); st.view16_dropped++; }
    // the move: the boxes as sprites on the 32-bit target; no depth; the view's FBMSK (RGBA8888 bit positions, as gscore reads it for CT16
    // targets) as a mask of the written 16-bit half, the other half kept
    const uint32_t fm = TG.fbmsk;
    const uint32_t m16 = ((fm >> 3) & 31u) | (((fm >> 11) & 31u) << 5) | (((fm >> 19) & 31u) << 10) | (((fm >> 31) & 1u) << 15);
    std::vector<NimbusGsVertex>& vv = shuffle_verts; vv.clear(); vv.reserve(P.boxes.size() * 6);
    const NimbusGsVertex& q0 = c.verts[0];
    for (const Box& b : P.boxes) {
      NimbusGsVertex o{}; o.pos[3] = 1.0f; o.col = o.fcol = q0.fcol;
      o.sp0[0] = float(b.x0 * 16); o.sp0[1] = float(b.y0 * 16); o.sp0[2] = float((b.x1 + 1) * 16); o.sp0[3] = float((b.y1 + 1) * 16);
      o.sp2[0] = 1.0f; o.sp2[1] = 1.0f; o.sp2[2] = q0.sp2[2]; o.stqf[2] = 1.0f; o.stqf[3] = q0.stqf[3];
      const float xs[6] = {float(b.x0), float(b.x1 + 1), float(b.x0), float(b.x1 + 1), float(b.x1 + 1), float(b.x0)}, ys[6] = {float(b.y0), float(b.y0), float(b.y1 + 1), float(b.y0), float(b.y1 + 1), float(b.y1 + 1)};
      for (int k = 0; k < 6; k++) { NimbusGsVertex w = o; w.pos[0] = xs[k]; w.pos[1] = ys[k]; vv.push_back(w); }
    }
    NimbusGsDraw d2 = *c.draw; d2.prim_type = 6; d2.vertex_count = uint32_t(vv.size());
    NimbusGsTarget t2 = TG; t2.fb_psm = PSMCT32; t2.fbmsk = (m16 << (16u * P.hd)) | (0xFFFFu << (16u * (1u - P.hd))); t2.zmsk = 1;
    // the scissor of the move: the 32-bit target's own rows (a scissor reaching row 2047 made the frame target grow to 512x2048, and every later
    // pass of the frame then worked on 4.5 times its pixels: SLUS21678 fight frames at 28-50 ms of GPU on the mini PC)
    NimbusGsState s2 = S; const uint64_t full_sc = uint64_t(fbw - 1u) << 16 | uint64_t(std::max(D32->h, 1u) - 1u) << 48;
    if (c.ctx) { s2.test_2 &= ~uint64_t(0x10001u); s2.scissor_2 = full_sc; } else { s2.test_1 &= ~uint64_t(0x10001u); s2.scissor_1 = full_sc; }
    DrawCtx c2 = c; c2.draw = &d2; c2.target = &t2; c2.state = &s2; c2.verts = vv.data();
    shuffle_now = ShuffleNow{true, S32, P.hs, P.hd}; st.draws--; st.shuffles++;
    draw(c2);
    shuffle_now = ShuffleNow{};
    return true;
  }

  // ------------------------------------------------------------------ draws
  // (struct Sub: gscore/gs_boot.hpp, with plan_subs(): the one place the sub-passes of a draw are decided)
  struct Prim;
  std::vector<HwVertex> d_verts; std::vector<Prim> d_prims; std::vector<Sub> d_subs; std::vector<uint64_t> d_uoffs;
  std::vector<std::pair<uint32_t, uint32_t>> d_batches; std::vector<const wgpu::RenderPipeline*> d_sp; std::vector<uint32_t> d_sk;
  struct Prim { Poly poly; uint32_t first, count; };
  // Only the normal, host-assembled vertex path is available here.
  static constexpr unsigned active_vu_mode = 0;
  #include "gs_bt3_sweep.hpp"

  void submit_primitive(const DrawCtx& c) {
    if (!sweep_dispatch(c)) draw(c);
  }

  // Compact vertex input is still used by the shared pipeline tables.
  // Room for the whole draw first: a flush between allocations would separate data from its commands.
  uint64_t place_vertices(const NimbusGsVertex* V, uint32_t n, bool native_tri) {
    const uint64_t vertex_stride = native_tri ? sizeof(Bt3TriangleVertex) : sizeof(HwVertex);
    const uint64_t vbytes = uint64_t(n) * vertex_stride;
    if (vbuf.base + vbuf.stage.size() + vbytes + 256 > vbuf.cap || vbuf.stage.size() + vbytes + 256 > kVStage || ubuf.base + ubuf.stage.size() + 16 * (wgsl21 ? 512u : kSlot) > ubuf.cap) { if (dbg_copies) dbg_fl[2]++; flush(); }
    const uint64_t voff = alloc_v(vbytes, vertex_stride);
    if (native_tri) {
      auto* dst = reinterpret_cast<Bt3TriangleVertex*>(vbuf.at(voff));
      for (uint32_t j = 0; j < n; ++j) {
        std::memcpy(dst[j].pos, V[j].pos, sizeof dst[j].pos);
        std::memcpy(dst[j].stqf, V[j].stqf, sizeof dst[j].stqf);
        dst[j].col = V[j].col; dst[j].fcol = V[j].fcol;
        std::memcpy(dst[j].ramp, V[j].sp0, sizeof dst[j].ramp);
      }
    } else std::memcpy(vbuf.at(voff), V, vbytes);
    return voff;
  }
  // 2.1 (kGs21Blur): see blur_step above. true = this draw was a step of a run and is done (drawn as the run's one pass, or skipped as a later step).
  bool try_native_blur(const DrawCtx& c) {
    if (frame_no == blur_frame && walk_off > blur_first_off && walk_off <= blur_last_off) { blur_steps_skipped++; return true; }   // a later step of the run the native pass drew
    float s0 = 0, t0 = 0; const NimbusGsTexture* tx0 = (c.tme() && c.texture) ? c.texture : nullptr;
    if (!cur_f || !blur_step(*c.draw, *c.state, *c.target, tx0, c.verts[0], &s0, &t0)) {
      static const bool dbg = NIMBUS_DEVENV("GSCORE_DBG_BLUR") != nullptr; static int said = 0;   // 2.1 dev: a sprite on a 64-wide page that is not taken as a blur step
      if (dbg && said < 12 && c.target->fbw == 64u && tx0) { said++; const NimbusGsVertex& v = c.verts[0]; const uint32_t x = c.ctx;
        std::fprintf(stderr, "[blur] not a step f%llu: n %u flags %02x T psm %x fbmsk %08x zmsk %d test %llx alpha %llx pabe %d tex psm %x %ux%u tfx %d bp %u/%u tex1 %llx sp0 %g,%g,%g,%g sp1 %g,%g,%g,%g col %08x fcol %08x\n", (unsigned long long)frame_no, c.draw->vertex_count, unsigned(c.draw->flags), unsigned(c.target->fb_psm), unsigned(c.target->fbmsk), int(c.target->zmsk),
          (unsigned long long)(x ? c.state->test_2 : c.state->test_1), (unsigned long long)(x ? c.state->alpha_2 : c.state->alpha_1), int(c.state->pabe & 1), unsigned(tx0->psm), unsigned(tx0->w), unsigned(tx0->h), int(tx0->tfx), tx0->tbp0_block, c.target->fbp_block,
          (unsigned long long)(x ? c.state->tex1_2 : c.state->tex1_1), v.sp0[0], v.sp0[1], v.sp0[2], v.sp0[3], v.sp1[0], v.sp1[1], v.sp1[2], v.sp1[3], v.col, v.fcol); }
      return false; }
    // read on: the steps that follow at once, each from the page the one before wrote
    struct Step { float s, t; uint32_t off; }; Step steps[32]; unsigned ns = 0; steps[ns++] = Step{s0, t0, walk_off};
    { const NimbusGsFrameHeader& f = *cur_f; const auto* base = reinterpret_cast<const uint8_t*>(&f);
      const uint8_t* end = base + ngs_record_offset(&f) + f.record_bytes; const uint8_t* p = base + walk_off;
      ahead_states.next_frame(); ahead_targets.next_frame(); ahead_texs.next_frame(); bool first = true;
      uint32_t want_t = tx0->tbp0_block, want_s = c.target->fbp_block;   // the next step writes the page this one read, from the page this one wrote
      while (p + sizeof(NimbusGsRecord) <= end && ns < 32) {
        NimbusGsRecord rec; std::memcpy(&rec, p, sizeof rec);
        if (rec.bytes < sizeof rec || size_t(end - p) < rec.bytes) break;
        const uint8_t* payload = p + sizeof rec;
        if (rec.kind == NGS_STATE) { NimbusGsState st_; std::memcpy(&st_, payload, sizeof st_); ahead_states.put(st_.id) = st_; }
        else if (rec.kind == NGS_TARGET) { NimbusGsTarget tg; std::memcpy(&tg, payload, sizeof tg); ahead_targets.put(tg.id) = tg; }
        else if (rec.kind == NGS_TEXTURE) { NimbusGsTexture tx; std::memcpy(&tx, payload, sizeof tx); ahead_texs.put(tx.id) = tx; }
        else if (rec.kind == NGS_STATE_EXT || rec.kind == NGS_TEXSRC) {}
        else if (rec.kind == NGS_DRAW) {
          if (first) first = false;
          else {
            NimbusGsDraw d; std::memcpy(&d, payload, sizeof d);
            const NimbusGsState* st_ = ahead_states.find(d.state_id); if (!st_) st_ = states.find(d.state_id);
            const NimbusGsTarget* tg = ahead_targets.find(d.target_id); if (!tg) tg = trecs.find(d.target_id);
            const NimbusGsTexture* tx = d.texture_id != NIMBUS_GS_NONE ? ahead_texs.find(d.texture_id) : nullptr;
            if (!tx && d.texture_id != NIMBUS_GS_NONE) if (const TexRec* tr = texrecs.find(d.texture_id)) tx = &tr->t;
            if (!st_ || !tg || !tx || d.vertex_count != 6) break;
            NimbusGsVertex v; std::memcpy(&v, base + f.blob_offset + d.vtx_blob_off, sizeof v);
            float s1 = 0, t1 = 0;
            if (!blur_step(d, *st_, *tg, tx, v, &s1, &t1) || tg->fbp_block != want_t || tx->tbp0_block != want_s) break;
            steps[ns++] = Step{s1, t1, uint32_t(p - base)}; std::swap(want_t, want_s);
          }
        } else break;   // anything else ends the run
        p += rec.bytes;
      }
    }
    const unsigned m = (ns & 1u) ? ns : ns - 1u;   // an odd count ends in the page this step writes; of an even run the last step is the game's own
    { static const bool dbg = NIMBUS_DEVENV("GSCORE_DBG_BLUR") != nullptr; static int said = 0; if (dbg && said < 8) { said++; std::fprintf(stderr, "[blur] f%llu run of %u steps (taking %u)\n", (unsigned long long)frame_no, ns, m); } }
    if (m < 3) return false;
    BlurKernel kx, ky; for (unsigned i = 0; i < m; i++) { kx.step(steps[i].s); ky.step(steps[i].t); }
    if (kx.w.size() > 16 || ky.w.size() > 16) return false;
    const NimbusGsTarget& TG = *c.target;
    const TexRec* tr = texrecs.find(tx0->id);
    Target* source = tr && tr->has_src && tr->src.kind == NGS_SRC_TARGET ? target_of_src(tr->src) : nullptr;
    if (!source || source->depth || source->w < 64 || source->h < 64) return false;
    Target* dest = get_target(false, TG.fbp_block, TG.fbw, TG.fb_psm, 64);
    if (!dest || dest == source || dest->scale != source->scale || dest->w < 64 || dest->h < 64) return false;
    ensure_valid(source); ensure_valid(dest);
    float u[40] = {}; for (size_t j = 0; j < kx.w.size(); j++) u[j] = float(kx.w[j]); for (size_t j = 0; j < ky.w.size(); j++) u[16 + j] = float(ky.w[j]);
    const float sc_ = float(source->scale);   // (the work pages are 1x; at another scale a tap is still one GS pixel)
    u[32] = float(kx.o) * sc_; u[33] = float(ky.o) * sc_; u[34] = float(kx.w.size()); u[35] = float(ky.w.size());
    u[36] = tx0->tcc ? 1.0f : 0.0f; u[37] = float(64u * source->scale - 1u); u[38] = float(64u * source->scale - 1u);
    const uint64_t o = alloc(ubuf, kSlot, kSlot); std::memcpy(ubuf.at(o), u, sizeof u);
    end_pass();
    begin_pass(dest, nullptr, "native-blur"); pass.SetPipeline(p_blur);
    wgpu::BindGroupEntry e{}; e.binding = 4; e.buffer = ubuf.buf; e.offset = o; e.size = sizeof u;
    wgpu::BindGroupDescriptor bd{}; bd.layout = p_blur.GetBindGroupLayout(0); bd.entryCount = 1; bd.entries = &e; pass.SetBindGroup(0, dev.CreateBindGroup(&bd));
    wgpu::BindGroupEntry t{}; t.binding = 0; t.textureView = source->view;
    bd.layout = p_blur.GetBindGroupLayout(1); bd.entries = &t; pass.SetBindGroup(1, dev.CreateBindGroup(&bd));
    pass.SetScissorRect(0, 0, 64u * dest->scale, 64u * dest->scale);
    pass.Draw(3); end_pass_raw(); dest->snap_ok = false; sv_drop(dest); dest->used_frame = frame_no; source->used_frame = frame_no;
    blur_frame = frame_no; blur_first_off = walk_off; blur_last_off = steps[m - 1].off; blur_native++;
    if (blur_native % 1200u == 1u) std::fprintf(stderr, "[gscore] native glow blur (kGs21Blur): %llu runs as one pass (this one %u steps, %zu x %zu taps), %llu steps skipped\n", (unsigned long long)blur_native, m, kx.w.size(), ky.w.size(), (unsigned long long)blur_steps_skipped);
    return true;
  }
  // 2.2 (kGs22NativeGlow, gs_precompile.hpp): the game's glow chain as two native passes. A step of the chain = one draw of FST sprites that lay a
  // whole work page over another through the bilinear filter (TFX modulate by 0x80 grey, TCC 0, blend Cs*As + Cd*(1-As) with the vertex alpha as As,
  // nothing masked, no test that can fail). Its sprites fall into LAYERS: the sprites of a layer share one map (source = a * (pixel - 0.5) + b, the GS
  // reads a sprite's texel coordinate at the pixel's corner); a later layer lies over the earlier ones by its alpha. The chain is
  //   D1 frame -> A (256)   D2 A -> B (128)   D3 B -> C (64)      one opaque layer each (the shrink)
  //   U1 C -> B in layers   U2 B -> A in layers                   (the spread)
  // Native: pass 1 the frame -> C through the box D1..D3 add up to; pass 2 C -> A through every (U2 layer x U1 layer) pair as one tap, weighted by the
  // two alphas' products; what U1 / U2 leave of the old B / A (the shrink's own results) is read from C at the place the shrink put it. B is not written:
  // nothing but the chain reads it before the next frame writes it again (checked by the pattern: any other draw between the five ends the attempt).
  bool glow22 = false; wgpu::RenderPipeline p_glow22; uint64_t glow22_frame = ~0ull, glow22_native = 0, glow22_skipped = 0, glow22_refused = 0; uint32_t glow22_first_off = 0, glow22_last_off = 0;
  struct GlowLayer { double ax, bx, ay, by, alpha; };
  struct GlowStep { uint32_t t_bp = 0, t_fbw = 0, t_psm = 0, s_bp = 0, dw = 0, dh = 0, off = 0; double sx1 = 0, sy1 = 0, a_out = 1; std::vector<GlowLayer> layers; };
  static bool glow_step(const NimbusGsDraw& d, const NimbusGsState& S, const NimbusGsTarget& TG, const NimbusGsTexture* tx, const NimbusGsVertex* V, GlowStep* o) {
    const uint32_t n = d.vertex_count;
    if ((d.prim_type & 7u) != 6 || n < 6 || n % 6u || n > 6u * 48u || !tx || !((d.flags >> 1) & 1u) || !((d.flags >> 5) & 1u) || !((d.flags >> 3) & 1u) || ((d.flags >> 2) & 1u)) return false;
    const uint32_t ctx = d.context & 1u; const Test t = test_reg(ctx ? S.test_2 : S.test_1); const Alpha al = alpha_reg(ctx ? S.alpha_2 : S.alpha_1); const Tex1 t1 = tex1_reg(ctx ? S.tex1_2 : S.tex1_1);
    if (TG.fb_psm != PSMCT32 || TG.fbmsk != 0u || !TG.zmsk || t.date || (t.zte && t.ztst != 1) || (S.pabe & 1)) return false;
    if (al.a != 0 || al.b != 1 || al.c != 0 || al.d != 1) return false;   // Cs * As + Cd * (1 - As)
    if (tx->psm != PSMCT32 || tx->tfx != 0 || tx->tcc != 0 || t1.mmag != 1 || tx->tbp0_block == TG.fbp_block) return false;
    const uint32_t a8 = V[0].col >> 24;
    if (t.ate) { const uint32_t r = t.aref; const bool pass = t.atst == 1 || (t.atst == 2 && a8 < r) || (t.atst == 3 && a8 <= r) || (t.atst == 4 && a8 == r) || (t.atst == 5 && a8 >= r) || (t.atst == 6 && a8 > r) || (t.atst == 7 && a8 != r); if (!pass) return false; }
    if (a8 == 0 || a8 > 0x80u) return false;
    o->t_bp = TG.fbp_block; o->t_fbw = TG.fbw; o->t_psm = TG.fb_psm; o->s_bp = tx->tbp0_block; o->a_out = double(a8) / 255.0; o->layers.clear(); o->dw = o->dh = 0; o->sx1 = o->sy1 = 0;
    double ax = 0, ay = 0;
    for (uint32_t i = 0; i + 6 <= n; i += 6) {
      const NimbusGsVertex& v = V[i];
      if ((v.col & 0xFFFFFFu) != 0x808080u || (v.col >> 24) != a8) return false;
      const double x0 = v.sp0[0] / 16.0, y0 = v.sp0[1] / 16.0, x1 = v.sp0[2] / 16.0, y1 = v.sp0[3] / 16.0, s0 = v.sp1[0], t0 = v.sp1[1], s1 = v.sp1[2], t1_ = v.sp1[3];
      if (!(x1 > x0) || !(y1 > y0) || !(s1 > s0) || !(t1_ > t0) || x0 < 0 || y0 < 0 || x1 > 1024 || y1 > 1024) return false;
      const double a_x = (s1 - s0) / (x1 - x0), a_y = (t1_ - t0) / (y1 - y0), b_x = s0 - a_x * x0, b_y = t0 - a_y * y0;
      if (i == 0) { ax = a_x; ay = a_y; } else if (std::fabs(a_x - ax) > 1e-3 * ax || std::fabs(a_y - ay) > 1e-3 * ay) return false;   // one scale for the whole draw
      o->dw = std::max(o->dw, uint32_t(std::lround(x1))); o->dh = std::max(o->dh, uint32_t(std::lround(y1))); o->sx1 = std::max(o->sx1, s1); o->sy1 = std::max(o->sy1, t1_);
      bool known = false; for (const GlowLayer& L : o->layers) if (std::fabs(L.bx - b_x) < 1.0 / 64 && std::fabs(L.by - b_y) < 1.0 / 64) { known = true; break; }
      if (!known) { if (o->layers.size() >= 12) return false; o->layers.push_back(GlowLayer{a_x, b_x, a_y, b_y, double(a8) / 128.0}); }
    }
    return o->dw >= 16 && o->dh >= 16 && o->dw <= TG.fbw;
  }
  void glow_pass(Target* dest, Target* source, uint32_t dw, uint32_t dh, const float* u, size_t bytes) {
    const uint64_t o = alloc(ubuf, 576u, kSlot); std::memcpy(ubuf.at(o), u, bytes);
    end_pass();
    begin_pass(dest, nullptr, "native-glow"); pass.SetPipeline(p_glow22);
    wgpu::BindGroupEntry e{}; e.binding = 5; e.buffer = ubuf.buf; e.offset = o; e.size = 576u;
    wgpu::BindGroupDescriptor bd{}; bd.layout = p_glow22.GetBindGroupLayout(0); bd.entryCount = 1; bd.entries = &e; pass.SetBindGroup(0, dev.CreateBindGroup(&bd));
    wgpu::BindGroupEntry t[2] = {}; t[0].binding = 0; t[0].textureView = source->view; t[1].binding = 2; t[1].sampler = smp_linear_clamp;
    bd.layout = p_glow22.GetBindGroupLayout(1); bd.entryCount = 2; bd.entries = t; pass.SetBindGroup(1, dev.CreateBindGroup(&bd));
    pass.SetScissorRect(0, 0, dw * dest->scale, dh * dest->scale);
    pass.Draw(3); end_pass_raw(); dest->snap_ok = false; sv_drop(dest); dest->used_frame = frame_no; source->used_frame = frame_no;
  }
  // true = this draw was a step of a chain and is done (drawn as the chain's two passes, or skipped as a later step)
  bool try_native_glow22(const DrawCtx& c) {
    if (frame_no == glow22_frame && walk_off > glow22_first_off && walk_off <= glow22_last_off) { glow22_skipped++; return true; }
    const NimbusGsTexture* tx0 = (c.tme() && c.texture) ? c.texture : nullptr;
    if (!cur_f || !tx0 || c.target->fbw > 256u || tx0->tbw < 512u) return false;   // (cheap: the chain starts with the frame laid into a work page)
    GlowStep s[5];
    if (!glow_step(*c.draw, *c.state, *c.target, tx0, c.verts, &s[0])) return false;
    s[0].off = walk_off; unsigned ns = 1;
    { const NimbusGsFrameHeader& f = *cur_f; const auto* base = reinterpret_cast<const uint8_t*>(&f);
      const uint8_t* end = base + ngs_record_offset(&f) + f.record_bytes; const uint8_t* p = base + walk_off;
      ahead_states.next_frame(); ahead_targets.next_frame(); ahead_texs.next_frame(); bool first = true;
      while (p + sizeof(NimbusGsRecord) <= end && ns < 5) {
        NimbusGsRecord rec; std::memcpy(&rec, p, sizeof rec);
        if (rec.bytes < sizeof rec || size_t(end - p) < rec.bytes) break;
        const uint8_t* payload = p + sizeof rec;
        if (rec.kind == NGS_STATE) { NimbusGsState st_; std::memcpy(&st_, payload, sizeof st_); ahead_states.put(st_.id) = st_; }
        else if (rec.kind == NGS_TARGET) { NimbusGsTarget tg; std::memcpy(&tg, payload, sizeof tg); ahead_targets.put(tg.id) = tg; }
        else if (rec.kind == NGS_TEXTURE) { NimbusGsTexture tx; std::memcpy(&tx, payload, sizeof tx); ahead_texs.put(tx.id) = tx; }
        else if (rec.kind == NGS_STATE_EXT || rec.kind == NGS_TEXSRC) {}
        else if (rec.kind == NGS_DRAW) {
          if (first) first = false;
          else {
            NimbusGsDraw d; std::memcpy(&d, payload, sizeof d);
            const NimbusGsState* st_ = ahead_states.find(d.state_id); if (!st_) st_ = states.find(d.state_id);
            const NimbusGsTarget* tg = ahead_targets.find(d.target_id); if (!tg) tg = trecs.find(d.target_id);
            const NimbusGsTexture* tx = d.texture_id != NIMBUS_GS_NONE ? ahead_texs.find(d.texture_id) : nullptr;
            if (!tx && d.texture_id != NIMBUS_GS_NONE) if (const TexRec* tr = texrecs.find(d.texture_id)) tx = &tr->t;
            if (!st_ || !tg || !tx || d.vertex_count < 6 || d.vertex_count > 6u * 48u) break;
            glow_verts.resize(d.vertex_count); std::memcpy(glow_verts.data(), base + f.blob_offset + d.vtx_blob_off, size_t(d.vertex_count) * sizeof(NimbusGsVertex));
            if (!glow_step(d, *st_, *tg, tx, glow_verts.data(), &s[ns])) break;
            s[ns].off = uint32_t(p - base); ns++;
          }
        } else break;   // anything else ends the chain
        p += rec.bytes;
      }
    }
    auto opaque1 = [](const GlowStep& g) { return g.layers.size() == 1 && g.layers[0].alpha == 1.0 && g.layers[0].ax > 1.5 && g.layers[0].ay > 1.5; };
    auto spread = [](const GlowStep& g) { return !g.layers.empty() && g.layers[0].ax > 0.4 && g.layers[0].ax < 0.6 && g.layers[0].ay > 0.4 && g.layers[0].ay < 0.6; };
    const bool chain = ns == 5 && opaque1(s[0]) && opaque1(s[1]) && opaque1(s[2]) && spread(s[3]) && spread(s[4]) &&
      s[1].s_bp == s[0].t_bp && s[2].s_bp == s[1].t_bp && s[3].s_bp == s[2].t_bp && s[3].t_bp == s[1].t_bp && s[4].s_bp == s[3].t_bp && s[4].t_bp == s[0].t_bp &&
      s[1].t_bp != s[0].t_bp && s[2].t_bp != s[1].t_bp && s[2].t_bp != s[0].t_bp && s[3].dw == s[1].dw && s[4].dw == s[0].dw && s[3].dh == s[1].dh && s[4].dh == s[0].dh;
    if (!chain) { if (ns > 1 && glow22_refused++ < 4) std::fprintf(stderr, "[gscore] native glow: a chain of %u steps from a frame copy is not the known five (the game's own steps are drawn)\n", ns); return false; }
    const TexRec* tr = texrecs.find(tx0->id);
    Target* F = tr && tr->has_src && tr->src.kind == NGS_SRC_TARGET ? target_of_src(tr->src) : nullptr;
    if (!F || F->depth) return false;
    Target* A = get_target(false, s[0].t_bp, s[0].t_fbw, s[0].t_psm, s[0].dh); Target* C = get_target(false, s[2].t_bp, s[2].t_fbw, s[2].t_psm, s[2].dh);
    if (!A || !C || A == F || C == F || A == C || A->w < s[0].dw || A->h < s[0].dh || C->w < s[2].dw || C->h < s[2].dh) return false;
    ensure_valid(F); ensure_valid(A); ensure_valid(C);
    // pass 1: C <- frame. centre in the frame = R * (centre in C) + O, through D3, D2, D1 (each: source = a * (pixel centre - 0.5) + b)
    const GlowLayer &d1 = s[0].layers[0], &d2 = s[1].layers[0], &d3 = s[2].layers[0];
    auto down = [&](bool y, double cc) { const double a1 = y ? d1.ay : d1.ax, b1 = y ? d1.by : d1.bx, a2 = y ? d2.ay : d2.ax, b2 = y ? d2.by : d2.bx, a3 = y ? d3.ay : d3.ax, b3 = y ? d3.by : d3.bx;
      return a1 * ((a2 * ((a3 * (cc - 0.5) + b3) - 0.5) + b2) - 0.5) + b1; };
    { const double Rx = down(false, 1.0) - down(false, 0.0), Ox = down(false, 0.0), Ry = down(true, 1.0) - down(true, 0.0), Oy = down(true, 0.0);
      float u[144] = {}; u[0] = 16.0f; u[1] = float(s[2].a_out); u[2] = 1.0f / float(C->scale);
      u[4] = float(Rx); u[5] = float(Ry); u[6] = 1.0f / float(F->w); u[7] = 1.0f / float(F->h);
      u[8] = 0.5f; u[9] = 0.5f; u[10] = float(s[0].sx1 - 0.5); u[11] = float(s[0].sy1 - 0.5);
      static const double q[4] = {-0.375, -0.125, 0.125, 0.375};   // the box R wide, read as four bilinear taps an axis
      for (int b = 0; b < 4; b++) for (int a = 0; a < 4; a++) { float* t = u + 12 + 4 * (b * 4 + a); t[0] = float(Ox + q[a] * Rx); t[1] = float(Oy + q[b] * Ry); t[2] = 1.0f / 16.0f; }
      glow_pass(C, F, s[2].dw, s[2].dh, u, sizeof u); }
    // pass 2: A <- C. every (U2 layer, U1 layer) pair is one tap; the rest of U1 / U2 (the old B / A) is read where the shrink put it
    { struct Tap { double x, y, w; }; std::vector<Tap> taps;
      auto weights = [](const GlowStep& g, std::vector<double>* w) { double rest = 1.0; w->assign(g.layers.size(), 0.0); for (size_t m = g.layers.size(); m-- > 0;) { (*w)[m] = g.layers[m].alpha * rest; rest *= 1.0 - g.layers[m].alpha; } return rest; };
      std::vector<double> w1, w2; const double rest1 = weights(s[3], &w1), rest2 = weights(s[4], &w2);
      const double a4x = s[4].layers[0].ax, a4y = s[4].layers[0].ay, a3x = s[3].layers[0].ax, a3y = s[3].layers[0].ay, Rx = a3x * a4x, Ry = a3y * a4y;
      auto add = [&](double x, double y, double w) { if (w <= 0) return; for (Tap& t : taps) if (std::fabs(t.x - x) < 1.0 / 256 && std::fabs(t.y - y) < 1.0 / 256) { t.w += w; return; } taps.push_back(Tap{x, y, w}); };
      // centre in C = R * (centre in A) + offset, for each path
      auto b_of_a = [&](const GlowLayer& L, bool y) { return y ? (L.by - 0.5 * a4y) : (L.bx - 0.5 * a4x); };   // centre in B = a4 * cA + this
      auto c_of_b = [&](const GlowLayer& L, bool y, double ob) { return y ? (a3y * (ob - 0.5) + L.by) : (a3x * (ob - 0.5) + L.bx); };   // centre in C = a3 * (cB) ... with cB = a4 * cA + ob
      const bool inv1 = std::fabs(1.0 / d3.ax - a3x) < 1e-3 && std::fabs(1.0 / d3.ay - a3y) < 1e-3, inv2 = inv1 && std::fabs(1.0 / (d2.ax * d3.ax) - Rx) < 1e-3 && std::fabs(1.0 / (d2.ay * d3.ay) - Ry) < 1e-3;
      for (size_t j = 0; j < s[4].layers.size(); j++) { const double obx = b_of_a(s[4].layers[j], false), oby = b_of_a(s[4].layers[j], true);
        for (size_t i = 0; i < s[3].layers.size(); i++) add(c_of_b(s[3].layers[i], false, obx), c_of_b(s[3].layers[i], true, oby), w2[j] * w1[i]);
        if (inv1) add((obx - d3.bx) / d3.ax + 0.5, (oby - d3.by) / d3.ay + 0.5, w2[j] * rest1); }   // the old B = D2's result: C sits at B = a * (cC - 0.5) + b
      if (inv2) add(((0.0 - d2.bx) / d2.ax + 0.5 - d3.bx) / d3.ax + 0.5, ((0.0 - d2.by) / d2.ay + 0.5 - d3.by) / d3.ay + 0.5, rest2);   // the old A = D1's result
      std::sort(taps.begin(), taps.end(), [](const Tap& a, const Tap& b) { return a.w > b.w; }); if (taps.size() > 32) taps.resize(32);
      double sum = 0; for (const Tap& t : taps) sum += t.w;
      if (taps.empty() || !(sum > 0)) return false;
      float u[144] = {}; u[0] = float(taps.size()); u[1] = float(s[4].a_out); u[2] = 1.0f / float(A->scale);
      u[4] = float(Rx); u[5] = float(Ry); u[6] = 1.0f / float(C->w); u[7] = 1.0f / float(C->h);
      u[8] = 0.5f; u[9] = 0.5f; u[10] = float(s[2].dw) - 0.5f; u[11] = float(s[2].dh) - 0.5f;
      for (size_t k = 0; k < taps.size(); k++) { u[12 + 4 * k] = float(taps[k].x); u[13 + 4 * k] = float(taps[k].y); u[14 + 4 * k] = float(taps[k].w / sum); }
      glow_pass(A, C, s[4].dw, s[4].dh, u, sizeof u);
      glow22_frame = frame_no; glow22_first_off = walk_off; glow22_last_off = s[4].off; glow22_native++;
      if (glow22_native % 1800u == 1u) std::fprintf(stderr, "[gscore] native glow (kGs22NativeGlow): %llu chains as two passes (this one: %zu x %zu layers, %zu taps), %llu steps skipped\n", (unsigned long long)glow22_native, s[4].layers.size(), s[3].layers.size(), taps.size(), (unsigned long long)glow22_skipped); }
    return true;
  }
  std::vector<NimbusGsVertex> glow_verts;
  void draw(const DrawCtx& c) {
    hoist_tick++; hoist_ok = false;
    if(sweep_flat_rect(c))return;
    st.draws++;
    if (blur_on && p_blur && (c.draw->prim_type & 7u) == 6 && try_native_blur(c)) return;
    if ((perf22 & precompile::kPerfNativeGlow) && p_glow22 && (c.draw->prim_type & 7u) == 6 && try_native_glow22(c)) return;   // 2.2: the player's "Native glow" option
    const NimbusGsState& S = *c.state; const NimbusGsTarget& TG = *c.target;
    const Test test = test_reg(c.ctx ? S.test_2 : S.test_1);
    const Alpha al = alpha_reg(c.ctx ? S.alpha_2 : S.alpha_1);
    Scissor sc = scissor_reg(c.ctx ? S.scissor_2 : S.scissor_1);
    const uint32_t fpsm = TG.fb_psm, zpsm = TG.z_psm;
    if (!psm_valid(fpsm) || psm_is_indexed(fpsm) || !psm_valid(zpsm)) { cs.bad_psm++; cs.draws_skipped++; trap("draw into an invalid FRAME/ZBUF PSM"); st.skipped++; return; }
    if (c.tme() && c.texture && !psm_valid(c.texture->psm)) { cs.bad_psm++; cs.draws_skipped++; trap("texture with an invalid PSM"); st.skipped++; return; }
    const Tex1 t1 = tex1_reg(c.ctx ? S.tex1_2 : S.tex1_1);
    if (c.tme() && c.texture && t1.mxl > 0 && t1.mmin >= 2) { cs.mipmap_ignored++; trap("mipmapping (MXL>0): level 0 sampled"); }
    if (S.dthe & 1) { cs.dither_ignored++; trap("DTHE dithering ignored"); }
    if (c.aa1()) { cs.aa1_ignored++; trap("AA1 antialiasing ignored"); }
    if (zpsm == PSMZ32 && test.zte) { cs.z32_precision++; trap("PSMZ32 depth carried as float in the packet (exact only below 2^24)"); }
    if (test.zte && test.ztst == 0) { st.ztst_never++; return; }   // ZTST NEVER: nothing is written
    sc.x1 = std::min(sc.x1, int32_t(std::clamp<uint32_t>(TG.fbw, 64u, 2048u)) - 1); sc.y1 = std::min(sc.y1, 2047);
    if (sc.x1 < sc.x0 || sc.y1 < sc.y0) { st.empty_scissor++; return; }
    const uint32_t prim = c.draw->prim_type & 7u;
    if (prim == 7) { cs.draws_skipped++; trap("PRIM type 7 (reserved)"); st.skipped++; return; }
    if ((gs21 & precompile::kGs21Shuffle) && (fpsm == PSMCT16 || fpsm == PSMCT16S) && c.tme() && c.texture && !shuffle_now.on && try_shuffle(c, sc)) return;   // 2.1: a shuffle, drawn as a move
    bool fog_now = false;   // 2.1 (kGs21Fog): this draw is the depth tone's composite, drawn as the native pass below
    static const bool no_fog = NIMBUS_DEVENV("GSCORE_NO_NATIVE_FOG") != nullptr;   // dev A/B: the game's own depth tone steps
    if (fog21 && p_fog && !no_fog && c.abe() && gsu_class(fpsm) == 1u) {   // StgFog_Draw (third_party/BT3-Decompiled src/battle/stg_ambient.c) by its exact inputs
      const NimbusGsTexture* tx0 = (c.tme() && c.texture) ? c.texture : nullptr;
      if (tx0 && tx0->psm == PSMT8H && tx0->tbp0_block == 0x1C00u && TG.fbmsk == 0x00FFFFFFu && al.a == 0 && al.b == 2 && al.c == 0 && al.d == 1) {   // the table into the frame's alpha
        const TexRec* tr = texrecs.find(tx0->id);
        if (tr && tr->has_hw) { for (unsigned k = 0; k < 256; k++) fog_tab[k] = uint8_t(tr->hw[256 + k] >> 8); fog_have = true; fog_skipped++; return; }
      }
      if (fog_have && tx0 && tx0->psm == PSMCT32 && tx0->tbp0_block == 0x2A00u && TG.fbmsk == 0xFF000000u && al.a == 0 && al.b == 1 && al.c == 1 && al.d == 1) { fog_now = true; fog_have = false; }   // (Cs - Cd) * Ad + Cd
      if (fog_now && !fog_draw) { fog_dropped++; return; }   // the composite
    }
    if (fog21 && p_fog && !no_fog && !fog_draw && fog_have && TG.fbp_block == 0x2A00u && c.tme() && c.texture && c.texture->psm == PSMCT32 && (c.texture->tbp0_block == 0u || c.texture->tbp0_block == 0xE00u)) { fog_dropped++; return; }   // the half-size copy of the frame
    bool ol_now = false;   // 2.1 (kGs21Outline): this draw is the game's outline fill, drawn as the native pass below
    static const bool no_ol = NIMBUS_DEVENV("GSCORE_NO_NATIVE_OUTLINE") != nullptr;   // dev A/B: the game's own outline steps
    { static int seen = 0; const NimbusGsTexture* tq = (c.tme() && c.texture) ? c.texture : nullptr;   // 2.1 dev: why the native outline does or does not take the game's outline steps (once)
      if (((tq && tq->tbp0_block == 0x1C00u && tq->psm == PSMT8H && tq->cbp_block == 0x3E8Cu) || (ol_active && !tq) || (ol_active && tq && tq->tbp0_block == 0x2A00u)) && seen < 12 && NIMBUS_DEVENV("GSCORE_DBG_OUTLINE")) { seen++; std::fprintf(stderr, "[gscore] outline check f%llu: p_outline %d active %d tex %d tbp %#x psm %#x cbp %#x fpsm %#x fbmsk %#x abe %d alpha %u %u %u %u\n", (unsigned long long)frame_no, bool(p_outline), int(ol_active), tq != nullptr, tq ? tq->tbp0_block : 0u, tq ? unsigned(tq->psm) : 0u, tq ? tq->cbp_block : 0u, fpsm, TG.fbmsk, int(c.abe()), unsigned(al.a), unsigned(al.b), unsigned(al.c), unsigned(al.d)); } }
    if ((gs21 & precompile::kGs21Outline) && p_outline && !no_ol) {   // the steps of ObjOutline_Draw (third_party/BT3-Decompiled src/sys/gfx_post.c) by their exact inputs
      const NimbusGsTexture* tx0 = (c.tme() && c.texture) ? c.texture : nullptr;
      if (tx0 && tx0->psm == PSMT8H && tx0->tbp0_block == 0x1C00u && tx0->cbp_block == 0x3E8Cu && psm_is_16(fpsm)) { ol_active = true; ol_skipped++; return; }   // id page through the outline palette into the work page
      if (ol_active && tx0 && tx0->psm == PSMCT16 && tx0->tbp0_block == 0x2A00u && TG.fbmsk == 0x00FFFFFFu) { ol_skipped++; return; }   // work page read back into the frame's alpha
      // review 2 (4D): the sequence's two clears, dead under the native pass: GfxPost_ClearWork (the work page, read only by the steps above) and
      // Gfx_ClearScreen(0xFFFFFF, 0) (the frame's alpha, which the native pass writes 0x80 over)
      if (!tx0 && psm_is_16(fpsm) && TG.fbp_block == 0x2A00u && c.abe() && al.a == 0 && al.b == 1 && al.c == 2 && al.d == 1) { ol_skipped++; return; }
      if (ol_active && !tx0 && TG.fbmsk == 0x00FFFFFFu && gsu_class(fpsm) == 1u) { ol_skipped++; return; }
      if (ol_active && !tx0 && c.abe() && al.a == 2 && al.b == 0 && al.c == 1 && al.d == 1 && TG.fbmsk == 0u && gsu_class(fpsm) == 1u) { ol_now = true; ol_active = false; }   // Cd - 0x64 * Ad
    }

    const unsigned tsc = target_scale_for(false, TG.fbp_block, std::clamp<uint32_t>(TG.fbw, 64u, 2048u));   // GS run 5: the colour target's scale
    const float zmax = zpsm == PSMZ32 ? 4294967295.0f : zpsm == PSMZ24 ? 16777215.0f : 65535.0f;
    const float dscale = zpsm == PSMZ32 ? 1.0f / 4294967296.0f : 1.0f / 16777216.0f;
    // ---- geometry: v3 vertices arrive assembled (3 = triangle list, 6 = sprite quads, 0 = pixel quads); the GPU array is the
    // stream array itself (straight copy); here we only derive the per-primitive boxes for batching/scissor and retag sprite kinds
    auto& verts = d_verts; auto& prims = d_prims; verts.clear(); prims.clear();
    const NimbusGsVertex* V = c.verts; uint32_t n = c.draw->vertex_count;
    if (prim != 3) verts.assign(V, V + n);   // only sprite/point policy edits its copy; triangles go to the ring straight from the stream
    const bool iip = c.iip();
    bool coarse_triangles = false;
    auto expand_triangles = [&]() {
      if (!coarse_triangles) return;
      coarse_triangles = false; prims.clear();

      for (uint32_t i = 2; i < n; i += 3) {
        Prim p; p.first = i - 2; p.count = 3; p.poly.n = 3;
        int64_t minx = INT64_MAX, maxx = INT64_MIN, miny = INT64_MAX, maxy = INT64_MIN;
        for (int k = 0; k < 3; k++) { p.poly.x[k] = fx16(V[i - 2 + k].pos[0]); p.poly.y[k] = fx16(V[i - 2 + k].pos[1]);
          minx = std::min(minx, p.poly.x[k]); maxx = std::max(maxx, p.poly.x[k]); miny = std::min(miny, p.poly.y[k]); maxy = std::max(maxy, p.poly.y[k]); }
        p.poly.box = {int32_t((minx + 15) >> 4), int32_t((miny + 15) >> 4), int32_t(maxx >> 4), int32_t(maxy >> 4)};
        prims.push_back(p);
      }

    };
    if (prim == 3) {
      cs.prims += n / 3;
      if (rows21 && !exact && n >= 3) {
        // Most native draws need only one screen bound. Defer the per-triangle
        // overlap data until an ordered RMW/stencil operation actually needs it.
        float x0 = V[0].pos[0], x1 = x0, y0 = V[0].pos[1], y1 = y0;
        for (uint32_t k = 1; k < n; ++k) { x0 = std::min(x0, V[k].pos[0]); x1 = std::max(x1, V[k].pos[0]); y0 = std::min(y0, V[k].pos[1]); y1 = std::max(y1, V[k].pos[1]); }
        Prim p{}; p.first = 0; p.count = n; p.poly.n = 4;
        const int64_t lx = fx16(x0), hx = fx16(x1), ly = fx16(y0), hy = fx16(y1);
        p.poly.x[0] = p.poly.x[3] = lx; p.poly.x[1] = p.poly.x[2] = hx;
        p.poly.y[0] = p.poly.y[1] = ly; p.poly.y[2] = p.poly.y[3] = hy;
        p.poly.box = {int32_t((lx + 15) >> 4), int32_t((ly + 15) >> 4), int32_t(hx >> 4), int32_t(hy >> 4)};
        prims.push_back(p); coarse_triangles = true;
      } else { coarse_triangles = true; expand_triangles(); }
    } else if (prim == 6) {
      for (uint32_t i = 0; i + 6 <= n; i += 6) {
        const NimbusGsVertex& q = V[i];
        const int64_t x0 = int64_t(q.sp0[0]), y0 = int64_t(q.sp0[1]), x1 = int64_t(q.sp0[2]), y1 = int64_t(q.sp0[3]);
        const int64_t lx = std::min(x0, x1), hx = std::max(x0, x1), ly = std::min(y0, y1), hy = std::max(y0, y1);
        Prim p; p.first = i; p.count = 6; p.poly.n = 4;
        p.poly.x[0] = lx; p.poly.y[0] = ly; p.poly.x[1] = hx; p.poly.y[1] = ly; p.poly.x[2] = hx; p.poly.y[2] = hy; p.poly.x[3] = lx; p.poly.y[3] = hy;
        p.poly.box = Box{int32_t((lx + 15) >> 4), int32_t((ly + 15) >> 4), int32_t((hx + 15) >> 4) - 1, int32_t((hy + 15) >> 4) - 1};
        prims.push_back(p); cs.prims++;
        // renderer policy on its copy: exact UV sprite (kind 3) / per-corner texel coordinates (kind 4, lever 16384)
        const float as = q.sp1[0], at = q.sp1[1], bs = q.sp1[2], bt = q.sp1[3], aq = q.sp2[0], bq = q.sp2[1], bfog = q.sp2[2];
        auto q16 = [](float f) { const double d = double(f) * 16.0; return d == std::floor(d) && std::fabs(d) < 32768.0; };
        bool kind3 = tsc == 1 && c.fst() && q16(as) && q16(at) && q16(bs) && q16(bt);
        if (kind3) for (uint32_t k = i; k < i + 6; k++) verts[k].pos[3] = 3;
        const bool prediv = lv(L_SPRITE_PREDIV) && !exact && !kind3 && c.tme() && c.texture && (c.fst() || aq == bq);
        if (prediv) {
          const double dx = double(x1 - x0), dy = double(y1 - y0), tw = double(std::max<uint32_t>(1, c.texture->w)), th = double(std::max<uint32_t>(1, c.texture->h));
          const double qq = c.fst() ? 1.0 : (aq == 0.0f ? 1.0 : double(aq));
          for (uint32_t k = i; k < i + 6; k++) {
            HwVertex& v = verts[k];
            const double fxr = dx != 0.0 ? (double(v.pos[0]) * 16.0 - double(x0)) / dx : 0.0, fyr = dy != 0.0 ? (double(v.pos[1]) * 16.0 - double(y0)) / dy : 0.0;
            const double ss = double(as) + (double(bs) - double(as)) * fxr, tt = double(at) + (double(bt) - double(at)) * fyr;
            v.stqf[0] = float(c.fst() ? ss : ss / qq * tw); v.stqf[1] = float(c.fst() ? tt : tt / qq * th); v.stqf[2] = 1.0f; v.stqf[3] = bfog; v.pos[3] = 4;
          }
          st.sprites_prediv++;
        }
      }
    } else {   // pixel quads (points / lines rasterised at kick time)
      for (uint32_t i = 0; i + 6 <= n; i += 6) {
        const int32_t px = int32_t(std::floor(V[i].pos[0] + 0.5f)), py = int32_t(std::floor(V[i].pos[1] + 0.5f));
        Prim p; p.first = i; p.count = 6; p.poly.n = 4;
        p.poly.x[0] = fx16(V[i].pos[0]); p.poly.y[0] = fx16(V[i].pos[1]); p.poly.x[1] = p.poly.x[0] + 16; p.poly.y[1] = p.poly.y[0];
        p.poly.x[2] = p.poly.x[0] + 16; p.poly.y[2] = p.poly.y[0] + 16; p.poly.x[3] = p.poly.x[0]; p.poly.y[3] = p.poly.y[0] + 16;
        p.poly.box = Box{px, py, px, py};
        prims.push_back(p); cs.points++; cs.prims++;
      }
    }
    if (prims.empty()) return;
    st.prims += prim == 3 ? n / 3 : prims.size();
    Box ub{INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN};
    for (auto& p : prims) { ub.x0 = std::min(ub.x0, p.poly.box.x0); ub.y0 = std::min(ub.y0, p.poly.box.y0); ub.x1 = std::max(ub.x1, p.poly.box.x1); ub.y1 = std::max(ub.y1, p.poly.box.y1); }
    ub.x0 = std::max(ub.x0, sc.x0); ub.y0 = std::max(ub.y0, sc.y0); ub.x1 = std::min(ub.x1, sc.x1); ub.y1 = std::min(ub.y1, sc.y1);
    if (ub.x1 < ub.x0 || ub.y1 < ub.y0) { st.empty_scissor++; return; }

    // ---- targets
    const bool native_work = rows21 && !exact && TG.fbw < 512u && TG.fbp_block != 0 && TG.fbp_block != 0xE00u && TG.fbp_block != 0x1C00u;
    const uint32_t need_h = uint32_t(native_work ? ub.y1 : std::max(sc.y1, ub.y1)) + 1u;
    Target* T = get_target(false, TG.fbp_block, TG.fbw, fpsm, std::max(need_h, 32u));
    Target* Z = nullptr;
    const bool dead_depth = ((gs21 & precompile::kGs21NoDeadDepth) || native_work || tile || (tri22 && (TG.fbw >= 512u || work_nodepth22))) && test.zte && test.ztst == 1 && TG.zmsk;   // 2.2 tri22: with the look-ahead below (SLES55605's full-screen shadow composite set ZBUF to block 0, ALWAYS, masked: a pass of its own on the frame target, 2.2 ms on the RP5)   // 2.1 (kGs21NoDeadDepth): ALWAYS, no write
    if (test.zte && !dead_depth) Z = get_target(true, TG.zbp_block, TG.fbw, zpsm, T->h, T->scale);
    else if (pass && pass_c == T && pass_z) Z = pass_z;   // keep the open pass: depth attached, test off
    else if (held.on && held.c == T && held.z) Z = held.z;   // HOIST: the same for the frame pass on hold
    else if ((sv_valid || sv_stale) && sv_T == T && sv_Z) Z = sv_Z;      // GS run 4: keep the stencil pair attached (depth test off, no depth write); LiveBuffer: also while its stencil is given up, so a frame clear revalidates it
    else if (tri22 && !tile && (TG.fbw >= 512u || work_nodepth22) && !(pass && pass_c == T)) {   // (2.2 later: the work targets too, see work_nodepth22)   // 2.2: a pass on the frame target starts with a draw that needs no depth: it takes the depth target of the
      NimbusGsTarget nt;                                                        // next draw on this target that does (its OWN ZBUF: SLES55605's shadow composite sets ZBUF to block 0, the characters after it use 7680)
      if (next_depth_target(walk_off, TG.fbp_block, &nt)) Z = get_target(true, nt.zbp_block, nt.fbw, nt.z_psm, T->h, T->scale);
    }
    else if (tile && !native_work && !(pass && pass_c == T) && !(held.on && held.c == T)) {   // TILE: a pass starts here with a draw that needs no depth
      float zv = 0.0f; const int need = run_needs_depth(walk_off, date_buf_key(TG), T->w, T->h, &zv, TG.fbp_block, TG.zbp_block);
      if (need) { Z = get_target(true, TG.zbp_block, TG.fbw, zpsm, T->h, T->scale); tile_depth_ahead++;   // a later draw of this run needs it: one pass with depth, not a colour-only pass and then a second one
        if (need == 2 && Z->w == T->w && Z->h == T->h && Z->scale == T->scale) { pend_zclear_off = walk_off; pend_zclear_v = zv; pend_zclear_T = T; pend_zclear_Z = Z; } }   // ...and its depth is cleared on load (begin_pass)
      else tile_nodepth++;
    }
    if (shuffle_now.on) Z = nullptr;   // 2.1: a shuffle neither tests nor writes depth, and its source may be the depth target itself
    if (Z && Z->h != T->h) { if (Z->h < T->h) grow(Z, T->h); else grow(T, Z->h); }
    if (Z && Z->scale != T->scale) { st.skipped++; return; }   // GS run 5: per-target scale (was: any target != global scale)
    // The Play! mobile clear optimization applies when a full-target draw (a
    // CT32 sprite with FBMSK 0 and unconditional depth writes) overwrites every pixel.
    ensure_valid(T); if (Z) ensure_valid(Z);
    { static const long dpf = NIMBUS_DEVENV("GSCORE_DBG_PASSES") ? std::atol(NIMBUS_DEVENV("GSCORE_DBG_PASSES")) : -1;   // 2.1 dev: every draw of frame N+1 (target, texture, tests, blend, the box it covers)
      if (dpf >= 0 && long(frame_no) == dpf + 1) { const uint64_t al_ = c.ctx ? S.alpha_2 : S.alpha_1;
        std::fprintf(stderr, "\n[draw] T bp %u fbw %u z %s prim %u n %u vu %d tme %d tex bp %d psm %x %ux%u tfx %d tcc %d abe %d alpha %llx fbmsk %08x zte %d ztst %u zmsk %d ate %d date %d box %d,%d-%d,%d fog %d ol %d",
          T->bp, T->fbw, Z ? "y" : "n", prim, n, int(active_vu_mode), int(c.tme()), c.texture ? int(c.texture->tbp0_block) : -1, c.texture ? unsigned(c.texture->psm) : 0u, c.texture ? unsigned(c.texture->w) : 0u, c.texture ? unsigned(c.texture->h) : 0u,
          c.texture ? int(c.texture->tfx) : -1, c.texture ? int(c.texture->tcc) : -1, int(c.abe()), (unsigned long long)al_, unsigned(TG.fbmsk), int(test.zte), unsigned(test.ztst), int(TG.zmsk), int(test.ate), int(test.date), ub.x0, ub.y0, ub.x1, ub.y1, int(fog_now), int(ol_now));
        if (prim == 6 && c.tme() && c.texture && T->fbw <= 256u) { const Clamp cl_ = clamp_reg(c.ctx ? S.clamp_2 : S.clamp_1); const uint64_t t1_ = c.ctx ? S.tex1_2 : S.tex1_1;
          for (uint32_t i = 0; i + 6 <= n && i < 24; i += 6) std::fprintf(stderr, " | spr %g,%g-%g,%g st %g,%g-%g,%g q %g,%g fst %d", V[i].sp0[0] / 16.0, V[i].sp0[1] / 16.0, V[i].sp0[2] / 16.0, V[i].sp0[3] / 16.0, V[i].sp1[0], V[i].sp1[1], V[i].sp1[2], V[i].sp1[3], V[i].sp2[0], V[i].sp2[1], int(c.fst()));
          std::fprintf(stderr, " | wms %u wmt %u tex1 %llx col %08x", cl_.wms, cl_.wmt, (unsigned long long)t1_, V[0].col); }
        if (prim == 6 && !c.tme()) {   // 2.2 dev (UN5 grey HUD boxes): untextured sprites: alpha test, rectangles, vertex colour
          std::fprintf(stderr, " | atst %u aref %u afail %u datm %u", unsigned(test.atst), unsigned(test.aref), unsigned(test.afail), unsigned(test.datm));
          for (uint32_t i = 0; i + 6 <= n && i < 24; i += 6) std::fprintf(stderr, " | spr %g,%g-%g,%g col %08x", V[i].sp0[0] / 16.0, V[i].sp0[1] / 16.0, V[i].sp0[2] / 16.0, V[i].sp0[3] / 16.0, V[i].col); } } }
    if (fog_now) {   // 2.1 (kGs21Fog): the native depth tone over the whole frame target
      Target* I = nullptr; for (auto& tp : targets) if (!tp->depth && tp->bp == 0x1C00u && gsu_class(tp->psm) == 1u && tp->scale == T->scale) { I = tp.get(); break; }
      Target* W = nullptr; if (const TexRec* tr = texrecs.find(c.texture->id); tr && tr->has_src) W = target_of_src(tr->src);
      if (!W) for (auto& tp : targets) if (!tp->depth && tp->bp == 0x2A00u && tp->fbw == 256u && gsu_class(tp->psm) == 1u) { W = tp.get(); break; }
      if (!I || !W || W == T) { fog_miss++; return; }
      PresU u{}; u.r1[0] = float(T->scale); u.r1[1] = 1.0f; u.r1[2] = float(W->w); u.r1[3] = float(W->h);
      const uint64_t o = alloc(ubuf, kSlot, kSlot); std::memcpy(ubuf.at(o), &u, sizeof u);
      const uint64_t ot = alloc(ubuf, kSlot, kSlot); std::memcpy(ubuf.at(ot), fog_tab, sizeof fog_tab);
      if (!rtw_pend.empty()) end_pass();
      if (held.on && held.c == T) hoist_resume();
      I->m_read = W->m_read = hoist_tick;
      const bool fog_join = tile && !caps.dynamic_blend && pass && pass_c == T && !pass_z;   // TILE: the open colour-only pass on the frame target takes it
      if (fog_join) { close_batch(); flush_draw(); tile_joined++; }
      else { end_pass();   // a pass of its own (review 2, 4B)
      if (prof_sig) pass_sig = " [native fog]";
      begin_pass(T, nullptr, "native-fog"); }
      pass.SetPipeline(p_fog);
      wgpu::BindGroupEntry b0[2] = {}; b0[0].binding = 0; b0[0].buffer = ubuf.buf; b0[0].offset = o; b0[0].size = sizeof(PresU); b0[1].binding = 3; b0[1].buffer = ubuf.buf; b0[1].offset = ot; b0[1].size = sizeof fog_tab;
      wgpu::BindGroupDescriptor bd; bd.layout = p_fog.GetBindGroupLayout(0); bd.entryCount = 2; bd.entries = b0; pass.SetBindGroup(0, dev.CreateBindGroup(&bd));
      wgpu::BindGroupEntry t1[3] = {}; t1[0].binding = 0; t1[0].textureView = I->view; t1[1].binding = 1; t1[1].textureView = W->view; t1[2].binding = 2; t1[2].sampler = smp_linear_clamp;
      wgpu::BindGroupDescriptor b1d; b1d.layout = p_fog.GetBindGroupLayout(1); b1d.entryCount = 3; b1d.entries = t1; pass.SetBindGroup(1, dev.CreateBindGroup(&b1d));
      pass.SetScissorRect(0, 0, T->w * T->scale, T->h * T->scale);
      pass.Draw(3, 1, 0, 0);
      if (tile && !caps.dynamic_blend) { ps = PassState{}; pd = PendDraw{}; dbg_pass_draws++; } else end_pass_raw();   // (TILE: left open for the colour-only draws that follow; the cached pass state is forgotten)
      T->snap_ok = false; fog_native++;
      if (fog_native % 600u == 1u) std::fprintf(stderr, "[gscore] native depth tone (kGs21Fog): %llu passes, %llu table steps skipped, %llu without a source\n", (unsigned long long)fog_native, (unsigned long long)fog_skipped, (unsigned long long)fog_miss);
      return;
    }
    if (ol_now) {   // 2.1 (kGs21Outline): the native outline over the whole frame target from the id page at the same scale
      Target* I = nullptr; for (auto& tp : targets) if (!tp->depth && tp->bp == 0x1C00u && gsu_class(tp->psm) == 1u && tp->scale == T->scale) { I = tp.get(); break; }
      if (!I) { ol_noid++; return; }
      PresU u{}; u.r1[0] = float(T->scale); u.r1[1] = 1.0f;
      const uint64_t o = alloc(ubuf, kSlot, kSlot); std::memcpy(ubuf.at(o), &u, sizeof u);
      if (!rtw_pend.empty()) end_pass();
      if (held.on && held.c == T) hoist_resume();
      I->m_read = hoist_tick;
      const bool ol_join = tile && !caps.dynamic_blend && pass && pass_c == T && !pass_z;   // TILE: as the depth tone above
      if (ol_join) { close_batch(); flush_draw(); tile_joined++; }
      else { end_pass();   // review 2 (4B): a pass of its own, never joined to an open one: pending draws and batches are flushed with their own state first
      if (prof_sig) pass_sig = " [native outline]";
      begin_pass(T, nullptr, "native-outline"); }
      pass.SetPipeline(p_outline);
      wgpu::BindGroupEntry b0{}; b0.binding = 0; b0.buffer = ubuf.buf; b0.offset = o; b0.size = sizeof(PresU);
      wgpu::BindGroupDescriptor bd; bd.layout = p_outline.GetBindGroupLayout(0); bd.entryCount = 1; bd.entries = &b0; pass.SetBindGroup(0, dev.CreateBindGroup(&bd));
      wgpu::BindGroupEntry t1e{}; t1e.binding = 0; t1e.textureView = I->view;
      wgpu::BindGroupDescriptor b1d; b1d.layout = p_outline.GetBindGroupLayout(1); b1d.entryCount = 1; b1d.entries = &t1e; pass.SetBindGroup(1, dev.CreateBindGroup(&b1d));
      pass.SetScissorRect(0, 0, T->w * T->scale, T->h * T->scale);
      pass.Draw(3, 1, 0, 0);
      if (tile && !caps.dynamic_blend) { ps = PassState{}; pd = PendDraw{}; dbg_pass_draws++; } else end_pass_raw();
      sv_drop(T); T->snap_ok = false; ol_native++;
      if (ol_native % 600u == 1u) std::fprintf(stderr, "[gscore] native outline (kGs21Outline): %llu passes, %llu game steps skipped, %llu without an id page\n", (unsigned long long)ol_native, (unsigned long long)ol_skipped, (unsigned long long)ol_noid);
      return;
    }

    // ---- texture
    TexSel tx;
    if (c.tme() && c.texture) {
      bool sel_ok; if (!cpu_timing()) sel_ok = select_texture(c, T, &tx); else { const auto sT = std::chrono::steady_clock::now(); sel_ok = select_texture(c, T, &tx); st.ms_select += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - sT).count(); }
      if (!sel_ok) { cs.draws_skipped++; trap("texture larger than 2048 texels"); st.skipped++; return; }
    }
    if (tx.mode == 8 && Z == tx.rt) {   // 2.2 (kGs21DepthAlias): a draw reading the depth it would be attached to (UN5's depth copy: ALWAYS, no write) has no use for it
      if (test.ztst == 1 && TG.zmsk) Z = nullptr; else { trap("a draw reads its own depth target as a Z texture and tests or writes it"); st.skipped++; return; }
    }
    if (hoist_on) {   // HOIST: the frame pass open or on hold (mc, mz); what this draw samples, for the passes that come later
      Target* const mc = held.on ? held.c : pass_c; Target* const mz = held.on ? held.z : pass_z;
      if (T->fbw >= 512u) { if (tx.rt) tx.rt->m_read = hoist_tick; if (shuffle_now.on && shuffle_now.src) shuffle_now.src->m_read = hoist_tick; }   // (any target a frame pass can be on)
      hoist_ok = mc && T != mc && !shuffle_now.on && !(tx.rt && (tx.rt == mc || tx.rt == mz || tx.rt->fbw >= 512u || tx.rt->depth)) &&
                 !(c.tme() && c.texture && (c.texture->tbp0_block == mc->bp || (mz && c.texture->tbp0_block == mz->bp)));
    }
    if (!rtw_pend.empty() && ((tx.rt && rtw_pending_on(tx.rt)) || (shuffle_now.on && shuffle_now.src && rtw_pending_on(shuffle_now.src)) || rtw_pending_on(T))) end_pass();   // TILE: this draw reads (or draws on) a target with a kept write waiting: the write first
    { static const long dbgf = NIMBUS_DEVENV("GSCORE_DBG_FRAME_TEX") ? std::atol(NIMBUS_DEVENV("GSCORE_DBG_FRAME_TEX")) : -1;   // dev: every textured draw of one frame, with what its texture decodes to
      static const long dbgn = NIMBUS_DEVENV("GSCORE_DBG_FRAME_TEX_N") ? std::atol(NIMBUS_DEVENV("GSCORE_DBG_FRAME_TEX_N")) : 1;   // dev: that many frames from it
      if (dbgf >= 0 && long(frame_no) >= dbgf && long(frame_no) < dbgf + dbgn && c.tme() && c.texture) { const NimbusGsTexture& dt = *c.texture; const TexRec* dr = texrecs.find(dt.id); const Texa dta = texa_of(S); std::vector<uint32_t> dpx; double dm[4] = {0, 0, 0, 0}; size_t dz = 0;
        if (dr) { decode_upload_tex(*dr, dta, &dpx); for (uint32_t v : dpx) { for (int k = 0; k < 4; k++) dm[k] += (v >> (8 * k)) & 255u; if (!v) dz++; } }
        const double dn = std::max<double>(1.0, double(dpx.size())); std::fprintf(stderr, "[frametex] f%ld fb%u/%x id%d z%d/%u/%x rt%d/%u/%x/d%d/u%llu ", long(frame_no), T ? T->bp : 0u, T ? T->psm : 0u, T ? T->id : -1, Z ? Z->id : -1, Z ? Z->bp : 0u, Z ? Z->psm : 0u, tx.rt ? tx.rt->id : -1, tx.rt ? tx.rt->bp : 0u, tx.rt ? tx.rt->psm : 0u, tx.rt ? int(tx.rt->depth) : -1, tx.rt ? (unsigned long long)tx.rt->used_frame : 0ull); std::fprintf(stderr, "box %d,%d-%d,%d prims %zu tbp %u tbw %u psm %x %ux%u cbp %u cpsm %u src %d nup %u flags %x mode %d mean %.0f %.0f %.0f a%.0f zero %.0f%%\n", ub.x0, ub.y0, ub.x1, ub.y1, prims.size(), dt.tbp0_block, unsigned(dt.tbw), unsigned(dt.psm), unsigned(dt.w), unsigned(dt.h), dt.cbp_block, unsigned(dt.cpsm), dr && dr->has_src ? int(dr->src.kind) : -1, dr && dr->has_src ? unsigned(dr->src.n_up) : 0u, dr && dr->has_src ? unsigned(dr->src.flags) : 0u, tx.mode, dm[0] / dn, dm[1] / dn, dm[2] / dn, dm[3] / dn, 100.0 * double(dz) / dn); } }
    // validity may have changed (resolves / decodes do not change targets, but a feedback copy ended the pass): re-check cheaply
    ensure_valid(T); if (Z) ensure_valid(Z);
    // YYH effect sprites with ATST GREATER 0 and AFAIL KEEP
    // (neither colour, alpha, nor Z is written on fail), MODULATE + TCC=1, and every sprite vertex's
    // flat fcol alpha == 0 produce fragment alpha (t.w * 0) >> 7 == 0 for any texture texel
    // (original mode 2 or HD pack mode 3). Every fragment fails ATST > 0 and keeps all buffers:
    // skip the draw on CPU (0 pixels rasterised, 0 target dirtied). GSCORE_YYH_ATE_CULL=0 turns it off.
    static const bool yyh_ate_cull_en = [] { const char* e = NIMBUS_DEVENV("GSCORE_YYH_ATE_CULL"); return !e || e[0] != '0'; }();
    if (yyh24 && !exact && yyh_ate_cull_en && prim == 6 && !c.aa1() &&
        test.ate && test.afail == 0 && test.atst == 6 && test.aref == 0 && !(perf22 & 8u) &&
        c.tme() && c.texture && c.texture->tfx == 0 && c.texture->tcc != 0 &&
        (tx.mode == 2 || tx.mode == 3) && !tx.rt && n > 0) {
      bool all_zero = true;
      for (uint32_t i = 0; i < n; i++) if (ch(V[i].fcol, 3) != 0) { all_zero = false; break; }
      if (all_zero) {
        st.draws_noop++; yyh_ate_culled++;
#ifndef NIMBUS_FINAL_RELEASE
        if (yyh_ate_culled % 2000u == 1u) std::fprintf(stderr, "[gscore] YYH all-fail alpha-test sprites culled (ATST>0 KEEP, flat fcol a=0): %llu\n", (unsigned long long)yyh_ate_culled);
#endif
        return;
      }
    }
    if (alias21) { if (Z && p_d2c) depth_from_colour(Z); T->wseq = ++wseq_ctr; if (Z && test.zte && !TG.zmsk) Z->wseq = wseq_ctr; }   // 2.2 (kGs21DepthAlias)
    { static const bool dz = NIMBUS_DEVENV("GSCORE_DBG_D2C") != nullptr; static int nd = 0;   // 2.2 dev: the draws that read a Z texture (where they go, what they write)
      if (dz && tx.mode == 8 && nd < 6) { nd++; std::fprintf(stderr, "[d2c] mode-8 draw frame %llu: T id %d bp %u fbw %u psm %x scale %u | Z %d | prim %u n %u fbmsk %08x tfx %u tcc %u abe %d\n", (unsigned long long)frame_no, T->id, T->bp, T->fbw, T->psm, T->scale, Z ? Z->id : -1, prim, n, unsigned(TG.fbmsk), c.texture ? unsigned(c.texture->tfx) : 9u, c.texture ? unsigned(c.texture->tcc) : 9u, int(c.abe())); } }
    if (T->dirty_any) T->dirty = Box{std::min(T->dirty.x0, ub.x0 - 1), std::min(T->dirty.y0, ub.y0 - 1), std::max(T->dirty.x1, ub.x1 + 1), std::max(T->dirty.y1, ub.y1 + 1)};
    else { T->dirty = Box{ub.x0 - 1, ub.y0 - 1, ub.x1 + 1, ub.y1 + 1}; T->dirty_any = true; }   // GS run 5: snapshot validity (conservative, +1 for scaled coverage)

    // ---- fixed function or RMW
    const uint32_t fmt = psm_is_16(fpsm) ? 2u : psm_is_24(fpsm) ? 1u : 0u;
    const bool fba = (c.ctx ? S.fba_2 : S.fba_1) & 1, colclamp = S.colclamp & 1, abe = c.abe();
    // 2.2 (kGs21DepthAlias, UN5's shadow-volume count): PABE blends only the pixels whose As has bit 7 set. An untextured draw whose every vertex
    // alpha is >= 0x80 blends every pixel, so PABE changes nothing there and the exact fixed-function fold applies. Kept as PABE, the draw went to
    // the read-modify-write program, where overlapping +1 / -1 triangles of one batch read the same snapshot and the count lost updates (the rays).
    const bool pabe = [&] {
      if (!(S.pabe & 1)) return false;
      if (!(gs21 & precompile::kGs21DepthAlias) || c.tme()) return true;
      int vmin = 255; for (uint32_t i = 0; i < n; i++) vmin = std::min(vmin, ch(V[i].col, 3));
      return vmin < 0x80;
    }();
    const uint32_t fbmsk = TG.fbmsk;
    // Native BT3 blending follows the ports' saturating alpha factors. Keep the raw
    // alpha byte in the render target via dual-source output, so object IDs and DATE
    // need no extra R8 attachment. Exact mode and all other games keep the GS equation.
    static const bool native_blend_enabled = [] { const char* e = NIMBUS_DEVENV("GSCORE_BT3_NATIVE_BLEND"); return !e || e[0] != '0'; }();
    const bool native_blend = rows21 && !exact && native_blend_enabled;
    bool rmw = false; int why = -1;
    uint32_t wmask = 15;
    if (fmt == 2) {
      const uint32_t m16 = fbmsk & 0x80F8F8F8u;
      for (int i = 0; i < 3; i++) { const uint32_t b = (m16 >> (8 * i)) & 0xF8u; if (b == 0xF8u) wmask &= ~(1u << i); else if (b) rmw = true; }
      if (rmw) why = 9;
      if (m16 & 0x80000000u) wmask &= ~8u;
    } else {
      for (int i = 0; i < (fmt == 1 ? 3 : 4); i++) { const uint32_t b = (fbmsk >> (8 * i)) & 0xFFu; if (b == 0xFFu) wmask &= ~(1u << i); else if (b && !(i == 0 && b == 1u && fmt == 0)) rmw = true; }   // FBMSK 0x00000001 (Super DBZ, every draw) keeps only red bit 0: at most 1/255, not worth a framebuffer read per draw
      if (rmw) why = 9;
    }
    if (fmt == 1) wmask &= 7u;   // CT24: the upper byte is never written
    // GS run 4: CT24 has no alpha in memory (reads as 0x80): DATE with DATM 0 rejects every pixel, DATM 1 passes every pixel
    if (test.date && fmt == 1) { if (test.datm == 0) { st.date_ct24++; return; } }
    auto amax_of = [&]() {   // largest fragment alpha this draw can produce (vertex alpha x texture max alpha through TFX)
      int vmax = 0; for (uint32_t i = 0; i < n; i++) vmax = std::max(vmax, ch(V[i].col, 3));
      int amax = vmax;
      if (c.tme() && c.texture) {
        const bool tcc = c.texture->tcc != 0; int ta = tx.max_alpha;
        // 2.2 (kGs21NativeRows; RP5 2026-11-15: one 18x30 effect sprite a frame cost two read-modify-write passes, 4.6 ms of 18): a triangle draw
        // reads only the texels inside the hull of its vertices' texel coordinates (+1 for the filter); when every 8x8 cell it can touch holds
        // alpha at or under the bound found there, that is the draw's texture alpha bound. Outside the texture (wrap / clamp): the whole texture's.
        if (tri22 && ta > 128 && tcc && tx.mode == 2 && tx.te && !tx.te->acell.empty() && prim == 3 && n) {
          const float tw = float(tx.te->w), th = float(tx.te->h); float u0 = 1e30f, v0 = 1e30f, u1 = -1e30f, v1 = -1e30f; bool ok = true;
          for (uint32_t i = 0; i < n && ok; i++) {
            float u = V[i].stqf[0], v = V[i].stqf[1];
            if (!c.fst()) { const float q = V[i].stqf[2]; if (!(q > 0.0f)) { ok = false; break; } u = u / q * tw; v = v / q * th; }
            if (!(u == u) || !(v == v)) { ok = false; break; }
            u0 = std::min(u0, u); v0 = std::min(v0, v); u1 = std::max(u1, u); v1 = std::max(v1, v);
          }
          if (ok && u0 >= 1.5f && v0 >= 1.5f && u1 <= tw - 1.5f && v1 <= th - 1.5f) {
            const uint32_t cw = (tx.te->w + 7u) / 8u; int m = 0;
            for (uint32_t y = uint32_t(v0 - 1.5f) / 8u; y <= uint32_t(v1 + 1.5f) / 8u; y++) for (uint32_t x = uint32_t(u0 - 1.5f) / 8u; x <= uint32_t(u1 + 1.5f) / 8u; x++) m = std::max(m, int(tx.te->acell[size_t(y) * cw + x]));
            if (m < ta) { ta = m; st_region_alpha++; }
          }
        }
        switch (c.texture->tfx) { case 0: amax = tcc ? (ta * vmax) >> 7 : vmax; break; case 1: amax = tcc ? ta : vmax; break;
          case 2: amax = tcc ? std::min(255, ta + vmax) : vmax; break; default: amax = tcc ? ta : vmax; break; }
      }
      return amax;
    };
    auto amin_of = [&]() {   // GS run 4: smallest fragment alpha (texture min alpha through TFX); textures sampled from targets: 0
      int vmin = 255; for (uint32_t i = 0; i < n; i++) vmin = std::min(vmin, ch(V[i].col, 3));
      int amin = vmin;
      if (c.tme() && c.texture) {
        // 2.0 2026-11-11 (AMIN): a texture decoded from uploads is mode 2 as well (the direct core, 1.8) and its lowest alpha is known; only a texture sampled
        // from a render target (tx.rt) has none. With the old test every opaque original texture counted as "mixed MSB", so each stencil DATE / maintenance draw
        // took the split and the overlap layers: Infinite World without an HD pack made about 3,300 draw calls a frame instead of about 800 (RP5, run).
        const bool tcc = c.texture->tcc != 0; const int ta = (tx.mode != 2 || !tx.rt) ? tx.min_alpha : 0;
        switch (c.texture->tfx) { case 0: amin = tcc ? (ta * vmin) >> 7 : vmin; break; case 1: amin = tcc ? ta : vmin; break;
          case 2: amin = tcc ? std::min(255, ta + vmin) : vmin; break; default: amin = tcc ? ta : vmin; break; }
      }
      return amin;
    };
    const int sweep_amin=bt3_sweep_on()?amin_of():-1,sweep_amax=bt3_sweep_on()?amax_of():-2;
    const bool sweep_constant=sweep_amin==sweep_amax&&(sweep_amin==0||sweep_amin==128)&&(!c.tme()||!tx.rt||!c.texture->tcc);
    const bool sweep_zero=bt3_sweep_on()&&sweep_constant&&sweep_amin==0&&abe&&!pabe&&al.c==0&&al.d==1&&fmt==0;
    if(sweep_zero){wmask&=~7u;++sweep_identity;}
    const auto sweep_term=[](uint32_t x){return std::min(x,2u);};
    const bool sweep_copy=bt3_sweep_on()&&sweep_constant&&sweep_amin==128&&abe&&!pabe&&al.c==0&&al.a==0&&sweep_term(al.b)==sweep_term(al.d)&&sweep_term(al.b)!=0u&&fmt==0;
    if(sweep_copy)++sweep_opaque;
    bool sweep_test_pass=false;
    if(bt3_sweep_on()&&sweep_constant&&test.ate){const int a=sweep_amin,r=test.aref;switch(test.atst){case 1:sweep_test_pass=true;break;case 2:sweep_test_pass=a<r;break;case 3:sweep_test_pass=a<=r;break;case 4:sweep_test_pass=a==r;break;case 5:sweep_test_pass=a>=r;break;case 6:sweep_test_pass=a>r;break;case 7:sweep_test_pass=a!=r;break;default:break;}if(sweep_test_pass)++sweep_alpha_tests;}
    uint32_t sf = F_ONE, df = F_ZERO, op = 0; bool blend = false, uses_as = false, uses_const = false, xff = false;
    // GS run 4: exact fixed-function forms: no Cd inside (A-B)*C (C = Ad only when A == B). The shader computes S = ((A-B)*C>>7) [+ Cs] in
    // integers; with D = Cd the blend unit adds S (S >= 0) or subtracts -S (S <= 0) with One/One and saturates = COLCLAMP 1 (both exact on
    // UNORM8: k/255 sums); with D != Cd the shader writes the whole GS result unblended (any COLCLAMP/PABE/format). Valid in exact mode too.
    // GS run 4 (ico-pc rd_fx_plan fact): RGB == Cd exactly when D = Cd and (A-B)*C is 0 for every pixel (A and B the same term,
    // or C = FIX = 0), PABE off (PABE with As < 0x80 writes Cs) -> no blend, RGB not written (alpha / Z only); nothing written -> no draw.
    bool fold_id = false;
    // 2.1 (kGs21AlphaOnly): no colour channel written on a CT32 target: no blend (the GS writes As whatever the equation), so none of the blend
    // unit's limits below sends the draw to the read-modify-write program
    // 2.1 (kGs21FixCopy): ((Cs - B) * 0x80 >> 7) + B with B = D (Cd or 0) is Cs exactly for every input (COLCLAMP and PABE cannot change it)
    auto term3 = [](uint32_t x) { return x >= 2 ? 2u : x; };
    const bool fix_copy = (gs21 & precompile::kGs21FixCopy) && abe && !exact && al.c == 2 && al.fix == 0x80 && al.a == 0 && term3(al.b) == term3(al.d) && term3(al.b) != 0u;
    // 2.2 (kGs21NativeRows): a blend (Cs - X) * As + X whose As is exactly 1.0 on every fragment (alpha range 0x80..0x80 through TFX) writes Cs: it is
    // drawn without blending (exact), so the GPU's hidden-surface removal applies to it. SLES55605's stage is drawn with blending on throughout.
    const bool copy22 = tri22 && abe && !pabe && al.c == 0 && al.a == 0 && al.b == al.d && fmt == 0 && !rmw && amin_of() == 128 && amax_of() == 128;
    if (copy22) copy22_n++;
    const bool abe_c = abe && !fix_copy && !sweep_copy && !copy22 && !((gs21 & precompile::kGs21AlphaOnly) && (wmask & 7u) == 0u && fmt == 0 && !exact);
    if (abe_c != abe) { if (fix_copy) st.fix_copy_unblended++; else st.alpha_only_unblended++; }
    if (abe_c && lv(L_FOLD) && al.d == 1 && !pabe) {
      auto term = [](uint32_t x) { return x >= 2 ? 2u : x; };
      if (term(al.a) == term(al.b) || (al.c >= 2 && al.fix == 0)) { fold_id = true; wmask &= ~7u; st.blend_folded++; }
      // 2.4 (YYH RP5 fight dips): C = As and no fragment of the draw has alpha above 0 (vertex alpha 0 through MODULATE, amax_of): (A - B) * 0 is 0
      // on every pixel, so RGB == Cd as above. SLPS25499's additive effect sprites (Cs * As + Cd) come at vertex alpha 0 over whole screens in a hit. Not
      // with AA1 (coverage replaces As) or on a 16-bit target (dithering). The alpha write (As = 0) stays. ON in BATCH1; GSCORE_ZERO_ALPHA_FOLD=0 turns it off (dev A/B)
      static const bool zero_as_fold = [] { const char* e = NIMBUS_DEVENV("GSCORE_ZERO_ALPHA_FOLD"); return !e || e[0] != '0'; }();
      if (!fold_id && zero_as_fold && al.c == 0 && fmt != 2 && !c.aa1() && amax_of() == 0) {
        fold_id = true; wmask &= ~7u; st.blend_folded++; zero_as_folded++;
#ifndef NIMBUS_FINAL_RELEASE
        if (zero_as_folded % 2000u == 1u) std::fprintf(stderr, "[gscore] zero-alpha blends (A - B) * As + Cd, As 0: colour not written: %llu\n", (unsigned long long)zero_as_folded);
#endif
      }
    }
    if (fold_id && wmask == 0 && !(test.zte && !TG.zmsk)) { st.draws_noop++; return; }
    if (abe_c && !fold_id && !no_xff && al.a != 1 && al.b != 1) {
      const bool a_cs = al.a == 0, b_cs = al.b == 0, same = a_cs == b_cs;
      if (al.c != 1 || same) {
        if (al.d != 1) { xff = true; blend = false; }
        else if (colclamp && !pabe && fmt != 2) { xff = true; blend = true; sf = F_ONE; df = F_ONE; op = (a_cs && !b_cs) || same ? 0u : 2u; }
      }
    }
    if (xff) st.xff++;
    if (abe_c && !xff && !fold_id) {
      if (exact || !colclamp || pabe || fmt == 2 || al.c == 1) { rmw = true; why = exact ? 0 : !colclamp ? 1 : pabe ? 2 : fmt == 2 ? 3 : 4; }
      else {
        auto coef = [&](uint32_t sel) { return std::pair<int, int>{int(al.d == sel), int(al.a == sel) - int(al.b == sel)}; };
        const auto cs = coef(0), cd = coef(1);
        auto map = [&](std::pair<int, int> k, uint32_t* f, int* sign) -> bool {
          if (k.first == 0 && k.second == 0) { *f = F_ZERO; *sign = 1; return true; }
          if (k.first == 1 && (k.second == 0 || (native_blend && k.second == 1))) { *f = F_ONE; *sign = 1; return true; }
          if (k.first == 0 && k.second == 1) { *f = al.c == 0 ? F_SRCA : F_CONST; *sign = 1; return true; }
          if (k.first == 0 && k.second == -1) { *f = al.c == 0 ? F_SRCA : F_CONST; *sign = -1; return true; }
          if (k.first == 1 && k.second == -1) { *f = al.c == 0 ? F_INV_SRCA : F_INV_CONST; *sign = 1; return true; }
          return false;
        };
        int ss = 1, ds = 1;
        if (!map(cs, &sf, &ss) || !map(cd, &df, &ds) || (ss < 0 && ds < 0)) { rmw = true; why = 5; }
        else {
          op = (ss > 0 && ds > 0) ? 0u : (ss > 0) ? 1u : 2u;
          uses_as = (cs.second != 0 || cd.second != 0) && al.c == 0;
          uses_const = (cs.second != 0 || cd.second != 0) && al.c == 2;
          if (uses_const && al.fix > 0x80 && !native_blend && !(perf22 & 4u)) { rmw = true; why = 6; }
          if (uses_as && !native_blend && !(perf22 & 4u) && amax_of() > 0x80) { rmw = true; why = 7; }   // the factor As/128 must not exceed 1: bound the fragment alpha
          blend = true;
        }
      }
    }
    // Exact unit-FIX composites: (Cs-0)*128/128+Cd and (0-Cs)*128/128+Cd.
    // The ordinary shader already returns quantized Cs; One/One add/subtract needs
    // neither the per-pixel XFF arithmetic nor a blend-constant update.
    if(bt3_sweep_on()&&!rmw&&abe_c&&!pabe&&colclamp&&fmt==0&&al.c==2&&al.fix==128&&al.d==1&&
       ((al.a==0&&al.b>=2)||(al.a>=2&&al.b==0))){
      if(xff)st.xff--;xff=false;blend=true;sf=df=F_ONE;op=al.a==0?0u:2u;uses_as=uses_const=false;++sweep_composites;
    }
    // AOT precompile, rule 1 (gscore/gs_boot.hpp): on a device without per-draw blend state, a draw with a sub-pass whose blend state +
    // write mask is not in the fixed table takes the read-modify-write program (the exact GS equation in the shader), exactly like the
    // draws the blend unit cannot express. The sub-passes are decided here, once (plan_subs), for this check and for the draw below.
    const bool zwrite = test.zte && !TG.zmsk;
    // 2.2 (kGs21NativeRows): an alpha test no fragment of the draw can fail is no test (exact: the draw's alpha range through TFX is known): no discard
    // in the shader, so early depth and hidden-surface removal stay on. RP5: SLES55605's stage is 227 blended, alpha-tested draws over the whole screen.
    // Performance option 8 (not exact): a GEQUAL / GREATER test against a low reference with AFAIL KEEP on a blended draw is dropped as well.
    bool ate_pass22 = false;
    if (tri22 && test.ate && !sweep_test_pass) {
      const int lo = amin_of(), hi = amax_of(), r = int(test.aref);
      switch (test.atst) { case 1: ate_pass22 = true; break; case 2: ate_pass22 = hi < r; break; case 3: ate_pass22 = hi <= r; break; case 5: ate_pass22 = lo >= r; break; case 6: ate_pass22 = lo > r; break; case 7: ate_pass22 = r < lo || r > hi; break; default: break; }
      if (ate_pass22) ate_dropped++;
      else if ((perf22 & 8u) && abe && test.afail == 0 && (test.atst == 5 || test.atst == 6) && r <= 32) { ate_pass22 = true; ate_soft++; }
    }
    // 2.4: YYH zero-alpha folded draws (wmask == 8, alpha-only, no colour write) where every
    // vertex flat alpha (and vertex alpha for triangles) is 0 write constant alpha 0 (or 0x80 with FBA)
    // regardless of texture. With TEST 0x51001 (ATST NEVER + AFAIL FB_ONLY), every fragment fails and writes
    // FB only (zwrite = false), never discarding; with !ATE or ATST ALWAYS, every fragment passes. Without
    // collapsing to untextured flat no-gate, these fell off the boot rows onto Variant::Generic (var 0 on HD-ON,
    // var 4 on HD-OFF) for 8 full screens per Kuwabara hit. Collapsing to flat untextured no-gate hits the
    // already-precompiled {0x00000000, main, depth 1, blend 5} row in gs_yyh_rows.hpp with 0 texture fetches
    // and Early-Z enabled, 100% bit-exact in RGB, alpha, and Z. GSCORE_YYH_ZERO_FLAT=0 turns it off.
    static const bool yyh_zero_flat_en = [] { const char* e = NIMBUS_DEVENV("GSCORE_YYH_ZERO_FLAT"); return !e || e[0] != '0'; }();
    bool yyh_zero_flat = false;
    bool yyh_zf_zwrite = zwrite;
    if (yyh24 && !exact && yyh_zero_flat_en && fold_id && !rmw && wmask == 8u && fmt == 0 && !c.aa1() &&
        !test.date && !shuffle_now.on && n > 0 && amax_of() == 0 &&
        (!test.ate || test.atst == 1 || (test.atst == 0 && test.afail == 1))) {
      bool all_vzero = true;
      for (uint32_t i = 0; i < n; i++) {
        if (ch(V[i].fcol, 3) != 0 || (prim == 3 && ch(V[i].col, 3) != 0)) { all_vzero = false; break; }
      }
      if (all_vzero) {
        yyh_zero_flat = true;
        if (test.ate && test.atst == 0 && test.afail == 1) yyh_zf_zwrite = false;
        yyh_zero_flat_n++;
#ifndef NIMBUS_FINAL_RELEASE
        if (yyh_zero_flat_n % 2000u == 1u) std::fprintf(stderr, "[gscore] YYH zero-alpha draws collapsed to flat row 00000000: %llu\n", (unsigned long long)yyh_zero_flat_n);
#endif
      }
    }
    SubIn sin; sin.rmw = rmw; sin.blend = blend; sin.uses_as = uses_as; sin.has_dual = has_dual; sin.zwrite = yyh_zero_flat ? yyh_zf_zwrite : zwrite; sin.wmask = wmask; sin.ate = yyh_zero_flat ? false : (test.ate && !sweep_test_pass && !ate_pass22); sin.atst = test.atst; sin.afail = test.afail;
    // 2.1 2026-11-13 (kOneAsBlend): no dual source: one pass where the stored alpha is As itself (no FBA, 32-bit target, not a 16-bit view's half, SrcAlpha / InvSrcAlpha)
    sin.one_as = one_as_on && !has_dual && uses_as && !fba && fmt == 0 && !shuffle_now.on && sf == F_SRCA && df == F_INV_SRCA && op == 0u;
    SubPlan splan = plan_subs(sin);
    if (!rmw && !subs_in_boot_set(splan, Z != nullptr, sf, df, op, caps)) {
      if (xff) st.xff--;
      rmw = true; why = 10; xff = false; sin.rmw = true; splan = plan_subs(sin);
    }
    // 2.1 FETCH: one pass in the open pass instead of a colour pass + an alpha pass (FBA, a 16 / 24-bit target), and instead of a bounded
    // copy of the target for the destination alpha test: the read-modify-write program, which reads the framebuffer on this device.
    bool fetch_conv = false;   // (this draw was a fixed-function draw: its shading may stay the game's native triangle shading, see native_tri)
    if (fetch && !rmw && !exact && (splan.two_pass != 0 || (test.date && fmt != 1))) {
      if (splan.two_pass) fetch_two++; else fetch_date++;
      if (xff) st.xff--;
      rmw = true; xff = false; sin.rmw = true; splan = plan_subs(sin); fetch_conv = true;
    }
    if (fetch && rmw) fetch_rmw++;
    // GS run 4: DATE through the stencil (stencil DATE run, see PBatch) when the draw is not RMW for another reason and a depth-stencil
    // target is attached; otherwise the RMW shader tests the snapshot's alpha.
    const bool native_date = snapshot_date && !exact && test.date && fmt != 1 && !rmw;
    bool sdate = false;
    if (test.date && fmt != 1 && !native_date) {
      if (!rmw && has_ds8 && Z) sdate = true;
      else if (!rmw) { rmw = true; why = 8; }
    }
    // ---- uniforms
    DrawU u{};
    uint32_t fl = 0;
    if (yyh_zero_flat) { tx.mode = 0; tx.tint = false; tx.rt = nullptr; tx.u = nullptr; tx.f = nullptr; }
    if (!yyh_zero_flat && c.tme() && c.texture) fl |= 1u;
    if (!yyh_zero_flat && c.fst()) fl |= 2u;
    if (!yyh_zero_flat && c.fge()) fl |= 4u;
    if (!yyh_zero_flat && iip) fl |= 8u;
    if (!yyh_zero_flat && t1.mmag == 1 && tx.mode != 3) fl |= 16u;
    if (test.date && (rmw || native_date) && fmt != 1) fl |= 32u;
    if (xff) fl |= 2048u;
    Clamp clx = (!yyh_zero_flat && c.tme() && c.texture) ? clamp_reg(c.ctx ? S.clamp_2 : S.clamp_1) : Clamp{};
    const uint32_t ttfx = (!yyh_zero_flat && c.tme() && c.texture) ? uint32_t(c.texture->tfx) : 9u;
    const bool plain_wrap = clx.wms <= 1 && clx.wmt <= 1;
    const bool hw_lin = !yyh_zero_flat && lv(L_HW_LINEAR) && !exact && (T->scale > 1 || tx.tscale > 1.0f) && tx.mode == 2 && tx.tfmt == 0 && (fl & 16u) && plain_wrap;   // GS run 4 lever 3c; 2.3.5 Bug 28: keep REGION_CLAMP / REGION_REPEAT off the plain sampler
    if (hw_lin) { fl |= 16384u; st.tex_hw_linear++; }
    // 2.3.5 Bug 28: PS2 column-strip / page-blit sprites with bilinear filtering (MMAG 1) add +8/16 (+0.5 texel) to both corners so the GS's
    // integer pixel-corner sprite rule lands on texel centres [k0 + 0.5 .. k1 - 0.5]. At scale > 1, GPU fragment centres add another +0.5/scale,
    // pushing the right strip edge past k1 - 0.5 into texel k1 (wrapping 25%/75% of texel 0 onto the strip seam under REPEAT / REGION_REPEAT).
    if (!exact && T->scale > 1 && prim == 6 && n >= 6 && verts[0].pos[3] == 4.0f && c.tme() && c.texture && t1.mmag == 1) {
      const double tw = double(std::max<uint32_t>(1, c.texture->w)), th = double(std::max<uint32_t>(1, c.texture->h));
      const bool rt_scaled = hw_lin && tx.rt && tx.tscale > 1.0f;
      auto half_bias = [](double a, double b) {
        const double a16 = a * 16.0, b16 = b * 16.0, ra = std::round(a16), rb = std::round(b16);
        return std::fabs(a16 - ra) < 1e-2 && std::fabs(b16 - rb) < 1e-2 && (int64_t(ra) & 15) == 8 && (int64_t(rb) & 15) == 8 &&
               ra != rb && (std::llabs(int64_t(rb) - int64_t(ra)) & 31) == 0;
      };
      double umin = 1e30, umax = -1e30, vmin = 1e30, vmax = -1e30;
      for (uint32_t i = 0; i + 6 <= n; i += 6) {
        const NimbusGsVertex& q = V[i];
        const double x0 = double(q.sp0[0]), y0 = double(q.sp0[1]), dx = double(q.sp0[2]) - x0, dy = double(q.sp0[3]) - y0;
        const double qq = c.fst() ? 1.0 : (q.sp2[0] == 0.0f ? 1.0 : double(q.sp2[0]));
        double as_ = c.fst() ? double(q.sp1[0]) : double(q.sp1[0]) / qq * tw, bs_ = c.fst() ? double(q.sp1[2]) : double(q.sp1[2]) / qq * tw;
        double at_ = c.fst() ? double(q.sp1[1]) : double(q.sp1[1]) / qq * th, bt_ = c.fst() ? double(q.sp1[3]) : double(q.sp1[3]) / qq * th;
        bool adj = false;
        if (half_bias(as_, bs_)) { if (rt_scaled) { as_ -= 0.5; bs_ -= 0.5; } else if (as_ < bs_) bs_ -= 1.0; else as_ -= 1.0; adj = true; }
        if (half_bias(at_, bt_)) { if (rt_scaled) { at_ -= 0.5; bt_ -= 0.5; } else if (at_ < bt_) bt_ -= 1.0; else at_ -= 1.0; adj = true; }
        if (adj) {
          for (uint32_t k = i; k < i + 6; k++) {
            HwVertex& v = verts[k];
            const double fxr = dx != 0.0 ? (double(v.pos[0]) * 16.0 - x0) / dx : 0.0, fyr = dy != 0.0 ? (double(v.pos[1]) * 16.0 - y0) / dy : 0.0;
            v.stqf[0] = float(as_ + (bs_ - as_) * fxr); v.stqf[1] = float(at_ + (bt_ - at_) * fyr);
          }
        }
        umin = std::min({umin, as_, bs_}); umax = std::max({umax, as_, bs_});
        vmin = std::min({vmin, at_, bt_}); vmax = std::max({vmax, at_, bt_});
      }
      if (plain_wrap && (clx.wms == 0 || clx.wmt == 0) && umin >= -1e-3 && umax <= tw + 1e-3 && vmin >= -1e-3 && vmax <= th + 1e-3) {
        if (clx.wms == 0) clx.wms = 1;
        if (clx.wmt == 0) clx.wmt = 1;
        tx.hd_repeat = false;
      }
    }
    // YYH filtered mode-2 sprites on RP5 (var 475: 0091021b) keep
    // sample_fixed and 4-tap sample_tex live in the compiled shader binary, whereas mode-3 rows
    // (var 473: 0091030b) can eliminate those lookups at compile time. Under the exact hw_lin predicate on
    // a pre-divided (kind 4) 1-level RGBA8 uploaded sprite with matching wrap modes, mode 3 with !tx.tint
    // executes the exact same 1-tap hardware bilinear sample (u/w, v/h, level 0) on the already-precompiled
    // mode-3 boot row (zero WGSL/table/harvest change). Guarded by exact_row so no sub-pass ever misses the
    // boot set. A/B-tested on RP5 via GSCORE_YYH_SPRITE_M3=0/1.
    static const bool yyh_sprite_m3_en = [] { const char* e = NIMBUS_DEVENV("GSCORE_YYH_SPRITE_M3"); return !e || e[0] != '0'; }();
    bool yyh_sprite_m3 = false;
    if (yyh24 && yyh_sprite_m3_en && hw_lin && !rmw && prim == 6 && n >= 6 &&
        c.tme() && c.texture && !tx.rt && tx.te && !tx.te->mips &&
        tx.te->w == std::max<uint32_t>(1, c.texture->w) && tx.te->h == std::max<uint32_t>(1, c.texture->h) &&
        clx.wms <= 1 && clx.wmt <= 1 && clx.wms == clx.wmt) {
      bool all_kind4 = true;
      for (uint32_t i = 0; i + 6 <= n; i += 6) if (verts[i].pos[3] != 4.0f) { all_kind4 = false; break; }
      if (all_kind4) {
        const uint32_t fl_m3 = fl & ~(16u | 16384u);
        const uint32_t m3_base = (fl_m3 & 31u) | (3u << 8) | ((c.texture->tfx & 3u) << 18) | ((c.texture->tcc ? 1u : 0u) << 20) | ((fmt & 3u) << 21) | (xff ? 1u << 23 : 0u);
        const uint32_t m3_force = (env_keep_gates || (!lv(L_NO_DISCARD) && !(rows21 && !exact))) ? (3u << 16) : 0u;
        bool all_rows = splan.n > 0;
        for (unsigned k = 0; k < splan.n && all_rows; ++k) {
          const Sub& sb = splan.s[k]; if (!sb.wmask && !sb.zwrite) continue;
          const uint32_t key = sub_key(sb, rmw, Z != nullptr, sf, df, op);
          const uint8_t prog = uint8_t(sb.ds ? Program::Dual : Program::Main);
          const int bi = caps.dynamic_blend ? int(kDynamicBlend) : blend_index(Program(prog), blend_tuple(key));
          const bool could_maintain = (sdate || (sv_valid && sv_T == T)) && (sb.wmask & 8u);
          const uint32_t msb = could_maintain && !fba && amin_of() < 128 && amax_of() >= 128 ? 1u : 0u;
          if (bi < 0) { all_rows = false; break; }
          const uint32_t rspec = m3_base | m3_force | (sb.pass_sel != 2 ? 1u << 16 : 0u) | ((msb || native_date) ? 1u << 17 : 0u) | (sb.alpha_only ? 1u << 24 : 0u);
          const uint64_t rk = uint64_t(rspec) | uint64_t(prog) << 32 | uint64_t(Z ? 1u : 0u) << 34 | uint64_t(uint8_t(bi)) << 35 | 1ull << 63;
          RowMemo& rm = row_memo[size_t((rk * 0x9E3779B97F4A7C15ull) >> 56)];
          if (rm.k != rk) { rm.k = rk; rm.has = exact_row(prog, Z ? 1 : 0, uint8_t(bi), rspec, caps) >= 0; }
          if (!rm.has) { all_rows = false; break; }
        }
        if (all_rows) {
          tx.mode = 3; tx.tint = false; tx.hd_repeat = (clx.wms == 0);
          fl = fl_m3;
          yyh_sprite_m3 = true;
          yyh_sprite_m3_n++;
#ifndef NIMBUS_FINAL_RELEASE
          if (yyh_sprite_m3_n % 5000u == 1u) std::fprintf(stderr, "[gscore] YYH filtered mode-2 sprites routed to mode-3 boot rows: %llu\n", (unsigned long long)yyh_sprite_m3_n);
#endif
        }
      }
    }
    if (fba) fl |= 128u;
    if (shuffle_now.on) fl |= 32768u | (shuffle_now.hd ? 65536u : 0u);   // 2.1: the 16-bit view's pixel goes into its half (view16_out)
    if (colclamp) fl |= 256u;
    if (abe) fl |= 512u;
    if (pabe) fl |= 1024u;
    if (tx.mode == 3 && tx.tint) fl |= 131072u;   // 2.1: hd_tint (a, b in f1.xyzw)
    u.f0[0] = fl;
    if (!yyh_zero_flat && c.texture) {
      const NimbusGsTexture& t = *c.texture; const Texa ta = texa_of(S); const Clamp cl = clx;
      u.f0[1] = (t.tfx & 15u) | (t.tcc ? 16u : 0u) | (uint32_t(tx.mode) << 8) | (tx.tfmt << 12);
      u.f0[2] = ta.ta0 | ta.ta1 << 8 | ta.aem << 16;
      u.f0[3] = uint32_t(std::max<uint32_t>(1, t.w)) | uint32_t(std::max<uint32_t>(1, t.h)) << 16;
      u.f1[0] = cl.wms | cl.wmt << 2; u.f1[1] = cl.minu | cl.maxu << 16; u.f1[2] = cl.minv | cl.maxv << 16;
      if (tx.mode == 3 && tx.tint) { u.f1[0] = half2(tx.tint_a[0], tx.tint_a[1]); u.f1[1] = half2(tx.tint_a[2], tx.tint_b[0]); u.f1[2] = half2(tx.tint_b[1], tx.tint_b[2]); }   // 2.1 (mode 3 reads no clamp)
      u.f1[3] = ((tx.mode == 4 || tx.mode == 7) ? tx.pal_slot : pal_cur) | (uint32_t(t.csa) & 31u) << 16 | ((t.cpsm == 0 || t.cpsm == 1) ? 0u : 1u << 24) | ((t.psm == PSMT8 || t.psm == PSMT8H) ? 1u << 25 : 0u);
      if (tx.mode == 3 && tx.tint) u.f1[3] = half2(tx.tint_a[3], tx.tint_b[3]);   // 2.1: the alpha's a, b (mode 3 reads no palette slot)
    }
    u.f2[0] = yyh_zero_flat ? 0u : (test.ate | test.atst << 1 | test.aref << 4); u.f2[2] = test.datm; u.f2[3] = uint32_t(S.fogcol & 0xFFFFFF);
    u.f3[0] = al.a | al.b << 2 | al.c << 4 | al.d << 6 | al.fix << 8; u.f3[2] = fbmsk; u.f3[3] = fmt;
    u.f4[0] = float(T->scale); u.f4[1] = 2.0f / float(T->w * T->scale); u.f4[2] = 2.0f / float(T->h * T->scale); u.f4[3] = tx.tscale;   // GS run 5: the target's own scale
    u.f5[0] = dscale; u.f5[1] = zmax; u.f5[2] = tx.drange; u.f5[3] = 0.0f;
    if (rows21) {
      if (!c.fge()) u.f2[3] = 0;
      if (tx.mode == 2 || (tx.mode == 3 && !tx.tint)) u.f1[3] = 0;
      if ((tx.mode == 2 && tx.tfmt == 0) || tx.mode == 3) u.f0[2] = 0;
      if (tx.mode != 3 && c.texture) {
        if (clx.wms <= 1) u.f1[1] = 0;
        if (clx.wmt <= 1) u.f1[2] = 0;
      }
    }
    // 2026-11-08: lean float fragment variant for the dominant category - textured, hardware-blended, fixed-function
    // triangles on a CT32 target with no fog / alpha test / DATE / MSB gate / PABE / FBA, modulate or decal TFX, plain wrap modes, a
    // hardware-sampled texture (mode 2 expanded or 3 HD): tex * vertex * (255/128) in float, nothing else. GSCORE_NO_LEAN=1 = off.
    static const bool lean_ok = NIMBUS_DEVENV("GSCORE_NO_LEAN") == nullptr;
    // AOT precompile: the lean path is another arithmetic, so a draw is lean only when the lean pipeline of its colour pass is in the boot set
    // (HOTPASS: never for a dual-source pass, lean_in_boot_set: fs_main_ds has no lean path)
    uint32_t lean_key = K_RMW;   // (no colour pass: never lean)
    for (unsigned i = 0; i < splan.n; i++) if (splan.s[i].pass_sel == 2 && !splan.s[i].alpha_only) { lean_key = sub_key(splan.s[i], rmw, Z != nullptr, sf, df, op); break; }
    // 2.2 (2026-11-16, laptop harvest d47): UN5 on a per-draw-blend device took the legacy lean path for 312 draws a fight (shape 02130213: lean WITH
    // gates, which can never be a row); there they now draw as on the phones (the triangle row 04130213, else the shared row 00130213)
    const bool lean = lean_ok && !(tri22 && caps.dynamic_blend) && !exact && c.tme() && c.texture && abe && !c.fge() && !test.ate && !sdate && !native_date && !rmw && !xff && fmt == 0 && !fba && !pabe && colclamp && prim == 3 && !c.aa1() &&
                      (tx.mode == 2 || tx.mode == 3) && !tx.rt && (ttfx == 0 || ttfx == 1) && wmask == 15u && plain_wrap && clx.wms == clx.wmt && lean_in_boot_set(lean_key, caps) &&
                      splan.two_pass == 0 && splan.one_as == 0;   // 2.0 (Mali fix, RG Slide): never the colour pass of a two-pass alpha write. That pass must output the As factor
                      // (D.f3.y == 1, generic path) for the SrcAlpha blend; the lean path outputs the stored alpha, so on a device without dual-source blending
                      // (Mali-G57) every alpha-blended textured draw blended at about half strength. Dual-source devices never took lean for these draws
                      // (fs_main_ds has no lean path), so with this the no-dual device draws the same pictures as the dual-source ones.
    const uint32_t spec = (fl & 31u) | (uint32_t(tx.mode) << 8) | ((u.f0[1] & 3u) << 18) | (((u.f0[1] >> 4) & 1u) << 20) | ((fmt & 3u) << 21) | (xff ? 1u << 23 : 0u);
    // GS run 4: per-sub specialisation: alpha-test gate only for the AFAIL split subs, alpha-only pass bit, MSB gate only for split variants
    const uint32_t spec_force = (env_keep_gates || (!lv(L_NO_DISCARD) && !(rows21 && !exact))) ? (3u << 16) : 0u;   // discard gates compiled in
    static const bool native_tri_enabled = [] { const char* e = NIMBUS_DEVENV("GSCORE_BT3_NATIVE_TRI"); return !e || e[0] != '0'; }();
    const bool fetch_native = fetch_conv && !pabe && fmt == 0 && !shuffle_now.on;   // FETCH: bt3_fetch_pixel (the RMW program's native triangle rows)
    bool native_tri = !yyh_zero_flat && (rows21 || tri22) && native_tri_enabled && !exact && prim == 3 && (!c.fge() || tri22) && (!rmw || fetch_native) && !lean &&   // 2.2 tri22: another game's rows, fog in the pixel
        (!c.tme() || (c.texture && (tx.mode == 2 || tx.mode == 3) && !tx.rt && tx.tfmt == 0 && plain_wrap &&
         clx.wms == clx.wmt && ttfx <= 1));
    if (dbg_rows && tri22) {
      const char* why = native_tri ? "candidate" : lean ? "legacy-lean" : rmw ? "rmw" : prim != 3 ? (prim == 6 ? "sprite" : "prim") : exact ? "exact" : !c.tme() ? "other" : !c.texture ? "no-texture" : !(tx.mode == 2 || tx.mode == 3) ? "texmode" : tx.rt ? "rt" : tx.tfmt != 0 ? "tfmt" : !plain_wrap ? "wrap" : clx.wms != clx.wmt ? "wms!=wmt" : ttfx > 1 ? "tfx" : "other";
      dbg_lean2_why[why]++;
    }
    auto spec_of = [&](uint32_t pass_sel, bool alpha_only, uint32_t msb) { return (native_tri ? S_NATIVE_TRI : 0u) | spec | spec_force | (pass_sel != 2 ? 1u << 16 : 0u) | ((msb || native_date) ? 1u << 17 : 0u) | (alpha_only ? 1u << 24 : 0u) | ((lean && pass_sel == 2 && !alpha_only && !msb) ? 1u << 25 : 0u); };

    // Every sub-pass must agree on vertex layout. A shape without a compact boot
    // row retains the original stream and shader; no late pipeline creation.
    if (native_tri) {
      for (unsigned k = 0; k < splan.n && native_tri; ++k) {
        const Sub& sb = splan.s[k]; if (!sb.wmask && !sb.zwrite) continue;
        const uint32_t key = sub_key(sb, rmw, Z != nullptr, sf, df, op);
        const uint8_t prog = uint8_t(rmw ? Program::Rmw : sb.ds ? Program::Dual : Program::Main);
        const int bi = (caps.dynamic_blend || rmw) ? int(kDynamicBlend) : blend_index(Program(prog), blend_tuple(key));
        const bool could_maintain = (sdate || (sv_valid && sv_T == T)) && (sb.wmask & 8u);
        const uint32_t msb = could_maintain && !fba && amin_of() < 128 && amax_of() >= 128 ? 1u : 0u;
        if (bi < 0) { native_tri = false; break; }
        // the row search once per pass shape, not once per draw (the rows are fixed at boot)
        const uint32_t rspec = spec_of(sb.pass_sel, sb.alpha_only, msb);
        const uint64_t rk = uint64_t(rspec) | uint64_t(prog) << 32 | uint64_t(Z ? 1u : 0u) << 34 | uint64_t(uint8_t(bi)) << 35 | 1ull << 63;
        RowMemo& rm = row_memo[size_t((rk * 0x9E3779B97F4A7C15ull) >> 56)];
        if (rm.k != rk) { rm.k = rk; rm.has = exact_row(prog, Z ? 1 : 0, uint8_t(bi), rspec, caps) >= 0; }
        if (!rm.has) { if (dbg_rows) dbg_native_want[rk & ~(1ull << 63)]++; native_tri = false; }
      }
    }
    const uint64_t vertex_stride = native_tri ? sizeof(Bt3TriangleVertex) : sizeof(HwVertex);

    // ---- sub-passes: alpha-test split (AFAIL), two-pass alpha write (As factor with alpha written): decided above (plan_subs)
    auto& subs = d_subs; subs.assign(splan.s, splan.s + splan.n);
    st.alpha_dual += splan.dual; st.alpha_two_pass += splan.two_pass; one_as_draws += splan.one_as; if (splan.split) st.afail_splits++;
    if (splan.two_pass && one_as_on && !has_dual) { if (fba) one_as_no_fba++; else if (fmt != 0) one_as_no_fmt++; else one_as_no_other++; }
    const bool bc_on = uses_const || splan.one_as != 0; const double bc_val = splan.one_as ? 128.0 / 255.0 : double(al.fix) / 128.0;   // the blend constant of the draw: FIX, or the one-pass As scale
    if (subs.empty()) return;
    rmw ? st.draws_rmw++ : st.draws_ff++;
    if (rmw && why >= 0) st.rmw_why[why]++;
    static const bool dbg_rmw = NIMBUS_DEVENV("GSCORE_DBG_RMW") != nullptr;   // GS run 3 dev: histogram of RMW draw shapes
    if (dbg_rmw && rmw) { int vmax = 0; for (uint32_t i = 0; i < n; i++) vmax = std::max(vmax, ch(V[i].col, 3));
      char b[200]; std::snprintf(b, sizeof b, "fbmsk %08x fmt %d why %d abe %d abcd %u%u%u%u fix %u wmask %x fba %d tme %d tfx %u tcc %u vmax %d tmax %d texmode %d prim %u date %d datm %u zte %d ate %d atst %u afail %u", fbmsk, int(fmt), why, int(abe), al.a, al.b, al.c, al.d, al.fix, wmask, int(fba), int(c.tme() && c.texture), c.texture ? c.texture->tfx : 9u, c.texture ? c.texture->tcc : 9u, vmax, tx.max_alpha, tx.mode, prim, int(test.date), test.datm, int(test.zte), int(test.ate), test.atst, test.afail);
      dbg_hist[b]++; dbg_prims[b] += prims.size(); }
    static const int dbg_skip = NIMBUS_DEVENV("GSCORE_DBG_SKIP") ? std::atoi(NIMBUS_DEVENV("GSCORE_DBG_SKIP")) : 0;   // dev bisect: 1 = no draw encoding, 2 = no RMW draws, 4 = no textured draws
    if ((dbg_skip & 1) || ((dbg_skip & 2) && rmw) || ((dbg_skip & 4) && c.tme())) return;
    { static const long dbg_skip_bp = NIMBUS_DEVENV("GSCORE_DBG_SKIP_BP") ? std::atol(NIMBUS_DEVENV("GSCORE_DBG_SKIP_BP")) : -1;   // 2.2 dev: no draw into the target at this bp
      if (dbg_skip_bp >= 0 && long(T->bp) == dbg_skip_bp) return; }
    { static const long dbg_skip_spec = NIMBUS_DEVENV("GSCORE_DBG_SKIP_SPEC") ? std::strtol(NIMBUS_DEVENV("GSCORE_DBG_SKIP_SPEC"), nullptr, 16) : -1;   // 2.2 dev: no draw of this base shape word (hex: fl & 31 | texmode << 8 | tfx << 18 | tcc << 20 | fmt << 21 | xff << 23)
      static const long dbg_skip_prog = NIMBUS_DEVENV("GSCORE_DBG_SKIP_PROG") ? std::atol(NIMBUS_DEVENV("GSCORE_DBG_SKIP_PROG")) : -1;                           // ... and only of this program (0 main, 1 dual, 2 rmw)
      if (dbg_skip_spec >= 0 && long(spec) == dbg_skip_spec && (dbg_skip_prog < 0 || dbg_skip_prog == (rmw ? 2 : (splan.n && splan.s[0].ds) ? 1 : 0))) return; }

    // ---- vertices
    const uint64_t voff = place_vertices(prim == 3 ? V : verts.data(), n, native_tri);
    auto& uoffs = d_uoffs; uoffs.clear();
    for (auto& sb : subs) {
      DrawU uu = u; uu.f2[1] = sb.pass_sel; if (sb.alpha_only) uu.f0[0] |= 64u; uu.f3[1] = (sb.blend && uses_as) ? 1u : 0u; if (rmw) uu.f3[1] |= ((~sb.wmask) & 15u) << 8; if(bt3_sweep_on()&&!rmw&&(sb.wmask&15u)==8u)uu.f3[1]|=65536u;   /* AOT: the RMW pipeline has no write-mask state; the shader keeps these channels */
      uoffs.push_back(uniform(uu));
    }
    // ---- batches (RMW: no two prims of a batch overlap, each batch reads a fresh snapshot)
    if (coarse_triangles && ((rmw && !fetch) || pb.open)) expand_triangles();   // (FETCH: no overlap test, the pass orders the prims)
    auto& batches = d_batches; batches.clear();   // [first prim, end prim)
    if (!rmw || rmw_defer || fetch) batches.push_back({0, uint32_t(prims.size())});
    else {
      uint32_t b0 = 0; Box bb{INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN};
      for (uint32_t i = 0; i < prims.size(); i++) {
        bool clash = i - b0 >= 1024;
        if (!clash && box_overlap(bb, prims[i].poly.box))
          for (uint32_t j = b0; j < i && !clash; j++) clash = poly_overlap(prims[i].poly, prims[j].poly);
        if (clash) { batches.push_back({b0, i}); b0 = i; bb = Box{INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN}; }
        const Box& p = prims[i].poly.box; bb = {std::min(bb.x0, p.x0), std::min(bb.y0, p.y0), std::max(bb.x1, p.x1), std::max(bb.y1, p.y1)};
      }
      batches.push_back({b0, uint32_t(prims.size())});
      st.rmw_batches += batches.size();
    }
    std::string cat;
    if (gp.open) { static const char* tk[4] = {"ct", "clut", "rt", "hd"}; cat = rmw ? "rmw" : "ff"; cat += (!yyh_zero_flat && c.tme() && c.texture) ? std::string("-") + tk[tx.mode & 3] + ((fl & 16u) ? "+bl" : "") : std::string("-flat");
      if (rmw) { char b[32]; std::snprintf(b, sizeof b, " b%zu", std::min<size_t>(batches.size(), 9)); cat += b; }
      if (prof_sig) { char b[96]; std::snprintf(b, sizeof b, " [fb%u t%d/%x a%llx]", TG.fbp_block, c.tme() && c.texture ? int(c.texture->tbp0_block) : -1, c.tme() && c.texture ? unsigned(c.texture->psm) : 0u, (unsigned long long)(c.ctx ? S.alpha_2 : S.alpha_1)); pass_sig = b; } }
    const wgpu::Sampler& smp = tx.mode == 3 ? ((hd_mips_on && !yyh_sprite_m3) ? (tx.hd_repeat ? smp_hd_repeat : smp_hd_clamp) : (tx.hd_repeat ? smp_linear_repeat : smp_linear_clamp)) : (hw_lin || lean || (tri22 && native_tri && (fl & 16u))) ? ((clx.wms == 0 && !tx.rt) ? smp_linear_repeat : smp_linear_clamp) : smp_nearest;
    const wgpu::TextureView& vu = tx.u ? tx.u : dummy_u_view;
    const wgpu::TextureView& vf = tx.f ? tx.f : dummy_f_view;
    if (native_date) { snapshot_date_mask(T); snapshot_draws++; }
    const wgpu::TextureView& vd = native_date ? T->date_view : (rmw && !fetch) ? T->snap_view : dummy_f_view;   // (FETCH: fs_rmw reads the framebuffer, DST is not read)
    const wgpu::BindGroup& g1 = bg1(vu, vf, smp, vd, tx.dv ? tx.dv : dummy_d_view);   // (dummy_d_view is null with 2.0's texts: not bound)
    const int32_t s = int32_t(T->scale);
    const uint32_t sx = uint32_t(sc.x0 * s), sy = uint32_t(sc.y0 * s);
    const uint32_t sw = std::min<uint32_t>(uint32_t((sc.x1 - sc.x0 + 1) * s), T->w * T->scale - std::min(T->w * T->scale, sx));
    const uint32_t sh = std::min<uint32_t>(uint32_t((sc.y1 - sc.y0 + 1) * s), T->h * T->scale - std::min(T->h * T->scale, sy));
    if (!sw || !sh) { st.empty_scissor++; return; }
    bool writes_alpha = false; for (auto& sb : subs) if (sb.wmask & 8u) writes_alpha = true;
    // STUTTER-FP-BEGIN gscore-key (stutter gate c: manifest staleness hash; tests/stutter_gate/fingerprint.py)
    auto key_of = [&](const Sub& sb) {
      uint32_t key = (rmw ? K_RMW : 0u) | (Z ? K_DEPTH : 0u) | (sb.wmask << K_WMASK_SHIFT);
      if (Z) { const uint32_t zc = test.zte ? (test.ztst == 1 ? 1u : test.ztst == 2 ? 2u : 3u) : 1u; key |= zc << K_ZCMP_SHIFT; if (sb.zwrite) key |= K_ZWRITE; }
      if (sb.blend) key |= K_BLEND | (sf << K_SRC_SHIFT) | (df << K_DST_SHIFT) | (op << K_OP_SHIFT);
      if (sb.ds) key |= K_DS;
      return key;
    };
    // STUTTER-FP-END gscore-key
    // GS run 4: persistent stencil = alpha MSB of the tracked colour target sv_T, in the stencil of its depth target sv_Z. DATE draws test
    // it in the open pass (a fill only when it is not valid); every FF draw on sv_T that writes alpha keeps it current (Replace, compare
    // Always); RMW alpha writers, a reload of either target, or sv_T drawn with another depth target invalidate it.
    bool maintain = false;
    const uint32_t my_ord = date_buf ? (++draw_ord, walk_ord) : ++draw_ord;
    const bool date_live = !date_live_on || [&] { const auto it = date_last.find(date_key(TG)); return it != date_last.end() && it->second > my_ord; }();
    if (!(snapshot_date && !exact) && !sdate && writes_alpha && sv_valid && T == sv_T && !date_live) { sv_valid = false; st.stencil_dead++; sv_stale = date_buf; }   // no later DATE draw reads the stencil this frame
    else if (!(snapshot_date && !exact) && !sdate && writes_alpha && sv_valid && T == sv_T) {
      // mixed-MSB alpha writers need the split + non-overlapping layers (CPU, draw calls); policy knob GSCORE_MAINTAIN_MIXED (1 default:
      // keep the stencil, fewer passes - tilers; 0: invalidate, the next DATE draw refills - fewer draw calls)
      static const bool mixed_ok = [] { const char* e = NIMBUS_DEVENV("GSCORE_MAINTAIN_MIXED"); return !e || e[0] != '0'; }();
      const bool uniform = fba || amin_of() >= 0x80 || amax_of() < 0x80;
      if (lv(L_STENCIL_KEEP) && !rmw && Z == sv_Z && (uniform || mixed_ok)) maintain = true; else { sv_valid = false; st.stencil_invalid++; }
    }
    // GS run 4: frame clear -> LoadOp::Clear (exact: the same colour / depth / stencil values; conditions keep it to a plain full overwrite)
    const bool no_clear = env_no_clear || !lv(L_CLEAR_OP);
    const bool tile_open = tile && ((pass && pass_c == T) || (held.on && held.c == T));   // TILE: the pass on this target is open: a clear by load op would end it
    bool clear_ok = !no_clear && !tile_open && prim == 6 && n == 6 && prims.size() == 1 && !c.tme() && (!abe || fix_copy || sweep_copy) && !c.fge() && !test.date && (!test.ate || test.atst == 1 || sweep_test_pass) && fmt == 0 &&
                    wmask == 15u && !rmw && subs.size() == 1 && subs[0].wmask == 15u && !subs[0].alpha_only && subs[0].pass_sel == 2 &&
                    ub.x0 == 0 && ub.y0 == 0 && ub.x1 == int32_t(T->w) - 1 &&
                    (ub.y1 == int32_t(T->h) - 1 ||
                     // 2.2 (kGs21NativeRows; RP5 2026-11-15): the target is taller than the picture (SLES55605: 512 rows, the game draws 448, so its frame clear was
                     // "not the whole target" on 4 frames of 5: colour and depth loaded, 8 MB, and the clear drawn as a sprite). The rows under the clear have
                     // never been drawn on (drawn_y1) and still hold the zero they were made with: a clear to zero by the load op leaves them as they are.
                     (tri22 && ub.y1 >= T->drawn_y1 && (V[0].fcol | (fba ? 0x80000000u : 0u)) == 0u));
    if (ub.y1 > T->drawn_y1) T->drawn_y1 = ub.y1;
    bool zclear = false;
    if (clear_ok && Z) {
      if (Z->w != T->w || Z->h != T->h) clear_ok = false;
      else if (test.zte) { if (test.ztst == 1 && zwrite) zclear = true; else clear_ok = false; }
    }
    if (clear_ok) {
      if (pb.open) close_batch();
      uint32_t col = V[0].fcol; if (fba) col |= 0x80000000u;   // the kicking vertex colour (v3: fcol on every corner)
      begin_clear(T, Z, col, zclear, verts[0].pos[2]);
    } else
    if (sdate || maintain) {
      if (pb.open) close_batch();
      if (sdate && !(sv_valid && sv_T == T && sv_Z == Z)) {
        end_pass(); stencil_fill(T, Z, Box{0, 0, int32_t(T->w) - 1, int32_t(T->h) - 1}); sv_valid = true; sv_T = T; sv_Z = Z; sv_stale = false;
      }
      // the stencil must follow the alpha MSB this draw writes: uniform MSB (FBA, or the fragment alpha range on one side of 0x80) = one op;
      // mixed = MSB-1 and MSB-0 fragments in two calls with their own op, over runs of prims that do not overlap (no pixel sees them out of order)
      static const bool force_split = NIMBUS_DEVENV("GSCORE_FORCE_MSB_SPLIT") != nullptr;   // gate knob: exercise the MSB split on every stencil draw
      const bool all1 = !force_split && (fba || amin_of() >= 0x80), all0 = !force_split && !fba && amax_of() < 0x80;
      // ops: DATE (compare Equal DATM): 1 increment (0 -> 1), 2 decrement (1 -> 0), 0 keep; maintenance (compare Always): 3 replace with the reference
      const uint32_t up = sdate ? (test.datm == 0 ? 1u : 0u) : 3u, down = sdate ? (test.datm == 1 ? 2u : 0u) : 3u;
      struct Var { size_t sub; uint32_t msb, sop, sref; };
      Var vars[8]; size_t nv = 0;
      const uint32_t dref = test.datm;
      for (size_t k = 0; k < subs.size() && nv + 2 <= 8; k++) {
        if (!subs[k].wmask && !subs[k].zwrite) continue;
        if (!(subs[k].wmask & 8u)) { vars[nv++] = {k, 0, 0, sdate ? dref : ~0u}; continue; }
        if (all1) vars[nv++] = {k, 0, up, sdate ? dref : 1u};
        else if (all0) vars[nv++] = {k, 0, down, sdate ? dref : 0u};
        else { vars[nv++] = {k, 1, up, sdate ? dref : 1u}; vars[nv++] = {k, 2, down, sdate ? dref : 0u}; st.date_split++; }
      }
      bool modifies = false; for (size_t i = 0; i < nv; i++) if (vars[i].sop) modifies = true;
      const bool layered = modifies && nv > 1;
      if (layered && coarse_triangles) expand_triangles();
      uint64_t vo[8]; const wgpu::RenderPipeline* vp[8]; uint32_t vk[8];
      for (size_t i = 0; i < nv; i++) {
        const Sub& sb = subs[vars[i].sub];
        DrawU uu = u; uu.f2[1] = sb.pass_sel; if (sb.alpha_only) uu.f0[0] |= 64u; uu.f3[1] = (sb.blend && uses_as) ? 1u : 0u; if (rmw) uu.f3[1] |= ((~sb.wmask) & 15u) << 8; if(bt3_sweep_on()&&!rmw&&(sb.wmask&15u)==8u)uu.f3[1]|=65536u;   /* AOT: the RMW pipeline has no write-mask state; the shader keeps these channels */
        if (vars[i].msb == 1) uu.f0[0] |= 4096u; else if (vars[i].msb == 2) uu.f0[0] |= 8192u;
        vo[i] = uniform(uu);
        uint32_t key = key_of(sb);
        if (sdate) key |= K_STEN | (vars[i].sop << K_SOP_SHIFT);
        else if (vars[i].sop) key |= K_STEN | K_SCMP_ALWAYS | (vars[i].sop << K_SOP_SHIFT);
        vp[i] = &boot_pipeline(key, spec_of(sb.pass_sel, sb.alpha_only, vars[i].msb)); vk[i] = key;
      }
      seg_buf.clear();
      if (!layered) seg_buf.push_back({0, uint32_t(prims.size())});
      else {
        uint32_t b0 = 0; Box bb{INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN};
        for (uint32_t i = 0; i < prims.size(); i++) {
          bool clash = i - b0 >= 1024;
          if (!clash && box_overlap(bb, prims[i].poly.box))
            for (uint32_t j = b0; j < i && !clash; j++) clash = poly_overlap(prims[i].poly, prims[j].poly);
          if (clash) { seg_buf.push_back({b0, i}); b0 = i; bb = Box{INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN}; }
          const Box& p = prims[i].poly.box; bb = {std::min(bb.x0, p.x0), std::min(bb.y0, p.y0), std::max(bb.x1, p.x1), std::max(bb.y1, p.y1)};
        }
        seg_buf.push_back({b0, uint32_t(prims.size())});
        st.date_layers += seg_buf.size();
      }
      begin_pass(T, Z, cat.empty() ? cat : (sdate ? std::string("date-") : std::string("msb-")) + cat);
      const uint32_t vbase = uint32_t(voff / vertex_stride);
      for (auto& sg : seg_buf) {
        const uint32_t first = vbase + prims[sg.first].first, count = prims[sg.second - 1].first + prims[sg.second - 1].count - prims[sg.first].first;
        for (size_t i = 0; i < nv; i++) emit(*vp[i], vk[i], g1, uint32_t(vo[i]), sx, sy, sw, sh, subs[vars[i].sub].blend && bc_on, bc_val, first, count, vars[i].sref);
      }
      if (sdate) st.date_stencil++; else st.stencil_maint++;
    } else
    if (!fetch && rmw_defer && (rmw || (pb.open && pb.T == T && pb.Z == Z && (pb.mode == 0 || !writes_alpha)))) {   // GS run 3: deferred RMW batch (see close_batch); FF draws on the batch's target join it (GS run 4: a stencil run only takes FF draws that leave the alpha alone)
      if (pb.open && (pb.T != T || pb.Z != Z || (pb.mode != 0 && rmw))) close_batch();
      if (voff % vertex_stride) { std::fprintf(stderr, "[gscore] vertex offset not a multiple of the vertex size\n"); std::abort(); }
      const uint32_t vbase = uint32_t(voff / vertex_stride);
      auto& sp = d_sp; sp.assign(subs.size(), nullptr); auto& sk = d_sk; sk.assign(subs.size(), 0u);
      for (size_t k = 0; k < subs.size(); k++) {
        const Sub& sb = subs[k];
        const uint32_t key = key_of(sb);   // GS run 4 fix (audit): one key builder (K_DS was missing here)
        if (sb.wmask || sb.zwrite) { sp[k] = &boot_pipeline(key, spec_of(sb.pass_sel, sb.alpha_only, 0)); sk[k] = key; }
      }
      auto emit = [&](uint32_t a, uint32_t b) {   // prims [a, b) of this draw into the open batch
        if (a >= b) return;
        const uint32_t first = vbase + prims[a].first, count = prims[b - 1].first + prims[b - 1].count - prims[a].first;
        for (size_t k = 0; k < subs.size(); k++) if (sp[k])
          pb.cmds.push_back(BCmd{sp[k], sk[k], g1, uint32_t(uoffs[k]), first, count, sx, sy, sw, sh, subs[k].blend && bc_on, bc_val});
      };
      uint32_t run0 = 0;
      for (uint32_t i = 0; i < prims.size(); i++) {
        // RMW prims must not overlap anything earlier in the batch (they read the snapshot); FF prims are ordered by the pass itself
        if (pb.open && (pb.polys.size() >= 4096 || (rmw && pb_overlaps(prims[i].poly)))) { emit(run0, i); run0 = i; close_batch(); }
        if (!pb.open) { pb.open = true; pb.T = T; pb.Z = Z; pb.bb = Box{INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN}; pb.cat = cat.empty() ? std::string() : std::string("rmw-batch"); if (prof_sig) pb.sig = pass_sig; }
        pb_add(prims[i].poly);
      }
      emit(run0, uint32_t(prims.size()));
    } else {
    if (pb.open) close_batch();   // GS run 4: direct draws never pass an open batch (its commands are encoded at close)
    // 2.1 (BT3, GPU): one sprite over the whole target, no test that can reject a pixel, depth written with ZTST ALWAYS: every pixel's depth
    // becomes the sprite's. The pass clears the depth to it on load and the sprite's colour part is drawn without a depth write (and not at
    // all when it writes no colour channel). GSCORE_BT3_ZFILL=0: drawn as before.
    static const bool zfill_on = [] { const char* e = NIMBUS_DEVENV("GSCORE_BT3_ZFILL"); return !e || e[0] != '0'; }();
    if (tile_open && zfill_on && !rmw && prim == 6 && n == 6 && prims.size() == 1 && !c.tme() && test.zte && test.ztst == 1 && zwrite && Z) tile_zfill_drawn++;
    if (zfill_on && !tile_open && rows21 && !exact && !rmw && prim == 6 && n == 6 && prims.size() == 1 && !c.tme() && !c.fge() && !test.date && !native_date &&
        (!test.ate || test.atst == 1 || sweep_test_pass) && test.zte && test.ztst == 1 && zwrite && Z && Z->w == T->w && Z->h == T->h && Z->scale == T->scale &&
        ub.x0 == 0 && ub.y0 == 0 && ub.x1 == int32_t(T->w) - 1 && ub.y1 == int32_t(T->h) - 1 && subs.size() == 1 && subs[0].zwrite && batches.size() == 1 && std::isfinite(verts[0].pos[2])) {
      begin_zclear(T, Z, std::clamp(verts[0].pos[2], 0.0f, 1.0f));
      subs[0].zwrite = false;   // (nothing left to draw when the sprite writes no colour channel either)
    }
    for (auto& bt : batches) {
      if (rmw && !fetch) {
        Box bb{INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN};
        for (uint32_t i = bt.first; i < bt.second; i++) { const Box& p = prims[i].poly.box; bb = {std::min(bb.x0, p.x0), std::min(bb.y0, p.y0), std::max(bb.x1, p.x1), std::max(bb.y1, p.y1)}; }
        bb.x0 -= 1; bb.y0 -= 1; bb.x1 += 1; bb.y1 += 1;   // at scale > 1 the GPU coverage of a GS pixel edge can reach one GS pixel further
        end_pass(); copy_snap(T, bb);
      }
      begin_pass(T, Z, cat);
      const uint32_t vbase = uint32_t(voff / vertex_stride);
      for (size_t k = 0; k < subs.size(); k++) {
        const Sub& sb = subs[k];
        const uint32_t key = key_of(sb);   // GS run 4 fix (audit): one key builder (K_DS was missing here)
        if (!sb.wmask && !sb.zwrite) continue;
        emit(boot_pipeline(key, spec_of(sb.pass_sel, sb.alpha_only, 0)), key, g1, uint32_t(uoffs[k]), sx, sy, sw, sh, sb.blend && bc_on, bc_val, vbase + prims[bt.first].first, prims[bt.second - 1].first + prims[bt.second - 1].count - prims[bt.first].first, ~0u);
      }
    }
    }
  }

  // ------------------------------------------------------------------ present
  bool present(bool blank, wgpu::Texture* out, unsigned* ow, unsigned* oh) {
    const DisplayRect& d = display;
    unsigned w = d.valid ? d.w : 640, h = d.valid ? d.h : 448;
    if (!blank && !d.valid) { const bool pe = gp.end_frame(enc); sub_frame_end = sub_on; flush(); if (pe) gp.after_submit(); if (sub_on) { sub_bound(); sub_report(); } return false; }
    const unsigned W = w * scale, H = h * scale;
    // Native ports display the finished colour target directly. The BT3 merge
    // circuits normally read this same buffer one line apart at weight127/128;
    // a native progressive picture does not need that PS2 field-filter copy.
    static const bool direct_enabled = [] { const char* e = NIMBUS_DEVENV("GSCORE_BT3_DIRECT_PRESENT"); return !e || e[0] != '0'; }();
    if (rows21 && sub_on && !exact && direct_enabled && !blank && d.x == 0 && d.y == 0 &&
        (!merge.on || (merge.bp == d.bp && merge.bw == d.bw && merge.psm == d.psm))) {
      for (auto& target : targets) {
        Target* t = target.get();
        if (t->depth || t->bp != d.bp || t->fbw != std::max(1u, d.bw) * 64u || gsu_class(t->psm) != gsu_class(d.psm) ||
            t->w != w || t->h != h || t->scale != scale || !t->loaded) continue;
        // Draw submission and Aurora's present command use the same FIFO worker;
        // the next reuse of this double-buffered target follows its presentation.
        end_pass(); const bool pe = gp.end_frame(enc); sub_frame_end = sub_on; flush();
        if (pe) gp.after_submit(); if (sub_on) { sub_bound(); sub_report(); }
        *out = t->tex; *ow = W; *oh = H; st.present_target++;
        if (++direct_presents == 1u) std::fprintf(stderr, "[gscore] BT3 direct framebuffer presentation active: %ux%u (no intermediate field-filter image)\n", W, H);
        return true;
      }
    }
    pic_slot = (pic_slot + 1) % 3;
    wgpu::Texture& pic = pics[pic_slot];
    if (!pic || pic.GetWidth() != W || pic.GetHeight() != H) pic_views[pic_slot] = nullptr;
    if (!pic || pic.GetWidth() != W || pic.GetHeight() != H)
      pic = texture(W, H, wgpu::TextureFormat::RGBA8Unorm, wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopySrc, "gscore picture");
    end_pass();
    wgpu::RenderPassColorAttachment ca; if (!pic_views[pic_slot]) pic_views[pic_slot] = pic.CreateView(); ca.view = pic_views[pic_slot]; /* GS run 5: cached per slot */ ca.loadOp = wgpu::LoadOp::Clear; ca.storeOp = wgpu::StoreOp::Store; ca.clearValue = {0, 0, 0, 1};
    wgpu::RenderPassDescriptor rp; rp.colorAttachmentCount = 1; rp.colorAttachments = &ca;
    rp.timestampWrites = gp.pass(blank ? "present blank" : "present");
    Target* src = nullptr;
    if (!blank) {   // the render target that holds the display rectangle presents directly (at scale)
      for (int any_scale = 0; any_scale < ((gs21 & precompile::kGs21AnyScale) ? 2 : 1) && !src; any_scale++)   // 2.1: else (the game's choice) one at another scale, sampled nearest
      for (auto& tp : targets) {
        Target* T = tp.get();
        if (T->depth || T->bp != d.bp || T->fbw != std::max(1u, d.bw) * 64u || gsu_class(T->psm) != gsu_class(d.psm)) continue;
        if (d.x + w > T->w || d.y + h > T->h || (!any_scale && T->scale != scale)) continue;
        src = T; if (any_scale) st.present_other_scale++; break;
      }
      static const bool dbgp = NIMBUS_DEVENV("GSCORE_DBG_PRESENT") != nullptr;
      if (dbgp && (frame_no < 6 || frame_no % 200 == 0)) { std::fprintf(stderr, "[gscore] present f%llu display bp %u bw %u psm 0x%x at %u,%u size %ux%u; targets:", (unsigned long long)frame_no, d.bp, d.bw, d.psm, d.x, d.y, w, h);
        for (auto& tp : targets) std::fprintf(stderr, " [%s bp %u fbw %u psm 0x%x %ux%u s%u]", tp->depth ? "Z" : "C", tp->bp, tp->fbw, tp->psm, tp->w, tp->h, tp->scale); std::fprintf(stderr, "\n"); }

      if (!src) { { static const bool dbg = NIMBUS_DEVENV("GSCORE_DBG_RTW") != nullptr; static int n_ = 0;   // 2.1 dev: when and what
          if (dbg && n_++ < 24) { std::fprintf(stderr, "[gscore] present f%llu: no target for display bp %u bw %u psm 0x%x at %u,%u size %ux%u; targets:", (unsigned long long)frame_no, d.bp, d.bw, d.psm, d.x, d.y, w, h);
            for (auto& tp : targets) std::fprintf(stderr, " [%s bp %u fbw %u psm 0x%x %ux%u s%u]", tp->depth ? "Z" : "C", tp->bp, tp->fbw, tp->psm, tp->w, tp->h, tp->scale); std::fprintf(stderr, "\n"); } }
        trap("display address holds no render target at the picture scale (direct core): black"); }
    }
    if (!src) { auto e = enc.BeginRenderPass(&rp); e.End(); }
    else {
      PresU u{}; u.r0[0] = d.x; u.r0[1] = d.y; u.r0[2] = d.psm; u.r0[3] = d.bp | (d.bw << 16); u.r1[0] = float(src->scale); u.r1[1] = float(w); u.r1[2] = float(h);
      u.r1[3] = src->scale == scale ? 0.0f : float(scale) / float(src->scale);   // 2.1: 0 = the same scale (the path before 2.1)
      Target* src2 = src;   // 2.1: the merge circuit's circuit 2 (the same target when both circuits read one buffer; bound either way)
      if (merge.on) {
        Target* m2 = nullptr;
        for (auto& tp : targets) { Target* T = tp.get();
          if (T->depth || T->bp != merge.bp || T->fbw != std::max(1u, merge.bw) * 64u || gsu_class(T->psm) != gsu_class(merge.psm) || T->scale != src->scale) continue;
          if (merge.x + merge.w > T->w || merge.y + merge.h > T->h) continue;
          m2 = T; break; }
        if (m2) { src2 = m2; u.r2[0] = float(merge.dx); u.r2[1] = float(merge.dy); u.r2[2] = merge.alp; u.r2[3] = 1.0f;
                  u.r3[0] = float(merge.x); u.r3[1] = float(merge.y); u.r3[2] = float(merge.w); u.r3[3] = float(merge.h); }
        else trap("merge circuit: circuit 2's buffer is not a render target at the picture's scale: circuit 1 presented");
      }
      const size_t ub = wgsl21 ? sizeof(PresU) : sizeof(PresU20);   // 2.0's present text: 2.0's 32 bytes
      const uint64_t o = alloc(ubuf, kSlot, kSlot); std::memcpy(ubuf.at(o), &u, ub);
      auto e = enc.BeginRenderPass(&rp);
      e.SetPipeline(p_present_tgt);
      wgpu::BindGroupEntry b0{}; b0.binding = 0; b0.buffer = ubuf.buf; b0.offset = o; b0.size = ub;
      wgpu::BindGroupDescriptor bd; bd.layout = p_present_tgt.GetBindGroupLayout(0); bd.entryCount = 1; bd.entries = &b0;
      e.SetBindGroup(0, dev.CreateBindGroup(&bd));
      wgpu::BindGroupEntry t[2] = {}; t[0].binding = 0; t[0].textureView = src->view; t[1].binding = 1; t[1].textureView = src2->view;   // 2.1: SRC2 (circuit 2)
      wgpu::BindGroupDescriptor b1d; b1d.layout = p_present_tgt.GetBindGroupLayout(1); b1d.entryCount = wgsl21 ? 2 : 1; b1d.entries = t; e.SetBindGroup(1, dev.CreateBindGroup(&b1d));
      e.Draw(3); e.End();
      st.present_target++;
    }
    const bool pe = gp.end_frame(enc);
    sub_frame_end = sub_on;   // 2.1: this packet ends a presented frame (sub_bound counts them)
    flush();
    if (pe) gp.after_submit();
    if (sub_on) { sub_bound(); sub_report(); }   // 2.1: at most sub_ahead frames recorded and not yet submitted
    *out = pic; *ow = W; *oh = H;
    return true;
  }

  // ------------------------------------------------------------------ display
  // the behaviours the game opts into (gs_precompile.hpp kGs21*; 0 = 2.0's) and, with kGs21Merge, the merge circuit of this frame:
  // circuit 2's rectangle (its buffer, the origin in it, the size) and where its GS pixel lies against circuit 1's (dx, dy), circuit 1's weight ALP.
  // wgsl21: this renderer was built with the 2.1 shader texts (the game opts into a kGs21Shader behaviour); fixed at construction, before the
  // boot set. Without it every module, layout and bind group is 2.0's.
  uint32_t gs21 = 0; bool wgsl21 = false, outline21 = false, rows21 = false, fog21 = false, yyh24 = false;
  struct Merge { bool on = false; uint32_t bp = 0, bw = 0, psm = 0, x = 0, y = 0, w = 0, h = 0; int32_t dx = 0, dy = 0; float alp = 0; } merge;
  void resolve_display() {
    DisplayRect d; uint64_t pmode = 0, dispfb = 0, dsp = 0;
    merge = Merge{};
    if (have_disp2) {
      pmode = disp2.pmode; const bool en1 = pmode & 1, en2 = (pmode >> 1) & 1;
      if (en1 && en2) {
        const bool mmod = (pmode >> 5) & 1, slbg = (pmode >> 7) & 1;
        if ((gs21 & precompile::kGs21Merge) && mmod && !slbg) {   // the merge circuit as the GS does it (circuit 2 under circuit 1 by ALP)
          const DispFb f1 = dispfb_reg(disp2.dispfb1), f2 = dispfb_reg(disp2.dispfb2); const Display r1 = display_reg(disp2.display1), r2 = display_reg(disp2.display2);
          merge.on = true; merge.bp = f2.fbp * 32u; merge.bw = f2.fbw; merge.psm = f2.psm; merge.x = f2.dbx; merge.y = f2.dby;
          merge.w = (r2.dw + 1) / (r2.magh + 1); merge.h = (r2.dh + 1) / (r2.magv + 1);
          merge.dx = (int32_t(r1.dx) - int32_t(r2.dx)) / int32_t(r1.magh + 1); merge.dy = (int32_t(r1.dy) - int32_t(r2.dy)) / int32_t(r1.magv + 1);
          merge.alp = float((pmode >> 8) & 0xFFu) / 255.0f; st.display_merged++;
        } else { cs.pmode_both++; trap("PMODE with both read circuits enabled (merge circuit): circuit 1 presented"); }
      }
      dispfb = en1 || !en2 ? disp2.dispfb1 : disp2.dispfb2; dsp = en1 || !en2 ? disp2.display1 : disp2.display2;
    } else if (have_disp1) { d.bp = disp1.fbp1_block; d.bw = disp1.fbw1; d.psm = disp1.psm1; d.valid = true; }
    else if (last_dispfb1) dispfb = last_dispfb1;
    if (dispfb) { const DispFb f = dispfb_reg(dispfb); d.bp = f.fbp * 32u; d.bw = f.fbw; d.psm = f.psm; d.x = f.dbx; d.y = f.dby; d.valid = true; }
    if (dsp) { const Display r = display_reg(dsp); d.w = (r.dw + 1) / (r.magh + 1); d.h = r.dh + 1; }
    if (!d.valid && have_last_target) { d.bp = last_target.fbp_block; d.bw = std::max(1u, last_target.fbw / 64u); d.psm = last_target.fb_psm; d.valid = true; }
    if (d.valid) {
      d.w = std::min<uint32_t>(std::max<uint32_t>(d.w, 1), std::max(1u, d.bw) * 64u);
      if (!dsp) d.h = 448;
      d.w = std::min<uint32_t>(d.w, 2048); d.h = std::min<uint32_t>(std::max<uint32_t>(d.h, 1), 2048);
      if (!psm_valid(d.psm) || psm_is_indexed(d.psm)) { cs.bad_psm++; trap("display PSM is not a colour format"); d.psm = PSMCT32; }
      display = d;
      // 2.1 (in-between pictures): the game shows picture n - 1 while it draws n into its other buffer; an in-between picture is shown from
      // the buffer being drawn, and so is the tick's real picture until the game's own flip names it
    }
  }

  // ------------------------------------------------------------------ an upload that landed on a live colour target
  // Guest readback (TRXDIR 1): the region of the render target at SBP, averaged down to one pixel per GS pixel on the GPU, as the guest's bytes.
  // A grab is copied into one of a few staging buffers and mapped without waiting; the console takes the newest finished grab at once. Only a grab that has
  // nothing recent to answer it (a hidden frame: the first of a burst) waits for the GPU.
  struct RbSlot { wgpu::Buffer b; uint64_t size = 0, seq = 0, key = 0, map = 0; uint32_t w = 0, h = 0, rw = 0, rh = 0, bpp = 0, row = 0; std::atomic<int> state{0}; };   // 0 free, 1 with the GPU, 2 ready, 3 failed
  std::array<std::shared_ptr<RbSlot>, 4> rb_slots; std::vector<uint8_t> rb_out; bool rb_have = false, cur_hidden = false; uint64_t rb_seq_out = 0, rb_key_out = 0, cur_seq = 0;
  wgpu::RenderPipeline p_rb; wgpu::Buffer rb_ubo; wgpu::Texture rb_tex; wgpu::TextureView rb_view; uint32_t rb_tw = 0, rb_th = 0;
  void rb_convert(RbSlot& z) {
    rb_out.resize(size_t(z.rw) * z.rh * z.bpp); std::memset(rb_out.data(), 0, rb_out.size());
    const uint8_t* q = static_cast<const uint8_t*>(z.b.GetConstMappedRange(0, z.map)); const uint32_t bpp = z.bpp;
    if (!q) { rb_out.clear(); rb_have = false; return; }
    for (uint32_t y = 0; y < z.h; y++) { const uint8_t* r = q + size_t(y) * z.row; uint8_t* o = rb_out.data() + size_t(y) * z.rw * bpp;
      if (bpp == 4u) std::memcpy(o, r, size_t(z.w) * 4u);
      else if (bpp == 3u) for (uint32_t x = 0; x < z.w; x++) { o[x * 3u] = r[x * 4u]; o[x * 3u + 1u] = r[x * 4u + 1u]; o[x * 3u + 2u] = r[x * 4u + 2u]; }
      else for (uint32_t x = 0; x < z.w; x++) { const uint32_t v = (r[x * 4u] >> 3) | (uint32_t(r[x * 4u + 1u]) >> 3) << 5 | (uint32_t(r[x * 4u + 2u]) >> 3) << 10 | (r[x * 4u + 3u] >= 0x80u ? 0x8000u : 0u); o[x * 2u] = uint8_t(v); o[x * 2u + 1u] = uint8_t(v >> 8); } }
    rb_have = true; rb_seq_out = z.seq; rb_key_out = z.key;
  }
  // finished grabs: the newest becomes the result, every ready buffer goes back to the pool
  void rb_collect() {
    RbSlot* best = nullptr; for (auto& z : rb_slots) { if (z->state.load() == 3) z->state.store(0); else if (z->state.load() == 2 && (!best || z->seq > best->seq)) best = z.get(); }
    if (best && !rb_have) rb_convert(*best);
    for (auto& z : rb_slots) if (z->state.load() == 2) { z->b.Unmap(); z->state.store(0); }
  }
  bool wait_for_readback(const std::shared_ptr<RbSlot>& z) {
    const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (z->state.load() == 1) {
      inst.ProcessEvents();
      if (std::chrono::steady_clock::now() >= limit) {
        z->b.Unmap();
        trap("GS transfer mapping timed out");
        return false;
      }
      std::this_thread::yield();
    }
    return true;
  }
  void rb_read(const NimbusGsRbMark& m) {
    const uint64_t bb = uint64_t(m.bitbltbuf_lo) | uint64_t(m.bitbltbuf_hi) << 32, tp = uint64_t(m.trxpos_lo) | uint64_t(m.trxpos_hi) << 32, tr = uint64_t(m.trxreg_lo) | uint64_t(m.trxreg_hi) << 32;
    const uint32_t sbp = uint32_t(bb & 0x3FFF), sbw = uint32_t((bb >> 16) & 0x3F), spsm = uint32_t((bb >> 24) & 0x3F), sx = uint32_t(tp & 0x7FF), sy = uint32_t((tp >> 16) & 0x7FF), rw = uint32_t(tr & 0xFFF), rh = uint32_t((tr >> 32) & 0xFFF);
    const uint32_t bpp = gsu_bits(spsm) / 8u; const uint64_t key = ngs_rb_key(bb, tp, tr);
    // A failed synchronous read must not be reported as a successful black image.
    if (cur_hidden) { rb_have = false; rb_out.clear(); }
    if (!rw || !rh || !bpp || bpp == 1u) { trap("guest readback: pixel format is not a colour format"); return; }
    Target* T = nullptr; for (auto& t : targets) if (!t->depth && t->bp == sbp && t->fbw == sbw * 64u && gsu_class(t->psm) == gsu_class(spsm)) { if (!T || t->used_frame > T->used_frame) T = t.get(); }
    uint32_t sy_t = sy;   // the first row read, in the target's own rows
    if (!T && (gs21 & precompile::kGs21ReadInside) && gsu_class(spsm) == 1u && sbw) {
      // 2.1 (the game's choice): SBP inside a colour target of the same width, whole page rows below its start (SLUS21678 ScrXfade_Capture
      // reads the frame as two 512x224 halves, the second at FBP + 0x700 = row 224). The rows are the target's rows dy and down.
      const uint32_t prow = sbw * 32u;   // blocks per page row of a 32-bit buffer sbw pages wide (a page is 32 rows)
      for (auto& t : targets) {
        if (t->depth || t->fbw != sbw * 64u || gsu_class(t->psm) != 1u || sbp <= t->bp || (sbp - t->bp) % prow) continue;
        const uint32_t dy = (sbp - t->bp) / prow * 32u; if (dy + sy >= t->h) continue;
        if (!T || t->used_frame > T->used_frame) { T = t.get(); sy_t = dy + sy; }
      }
      if (T) st.rb_inside++;
    }
    if (!T) { trap("guest readback: no render target at that address"); return; }
    const uint32_t w = std::min(rw, T->w > sx ? T->w - sx : 0u), h = std::min(rh, T->h > sy_t ? T->h - sy_t : 0u); if (!w || !h) return;
    const auto rb0 = std::chrono::steady_clock::now();
    end_pass(); { if (dbg_copies) dbg_fl[3]++; flush(); } ensure_valid(T);
    const auto rb1 = std::chrono::steady_clock::now();
    std::shared_ptr<RbSlot> z;
    for (;;) { for (auto& c : rb_slots) if (c->state.load() == 0) { z = c; break; } if (z || !cur_hidden) break; sub_drain(); inst.ProcessEvents(); const bool had = rb_have; rb_have = true; rb_collect(); rb_have = had; }   // rb_have held: the waiting grab's own result must not be replaced (2.1: sub_drain, no-op without the flag: the slots' MapAsync calls are made)
    if (!z) { st.rb_dropped++; return; }   // every staging buffer is still with the GPU: the console keeps the last finished grab
    if (sub_on) {   // 2.1 (kGs21SubmitThread): the grab is recorded for the submit thread; a hidden frame drains it, then waits for the GPU as below
      rb_read_sub(z, T, sx, sy_t, w, h, rw, rh, bpp, key); st.ms_rb_flush += std::chrono::duration<double, std::milli>(rb1 - rb0).count();
      if (!cur_hidden) { sub_handoff(); return; }
#ifndef NIMBUS_FINAL_RELEASE
      const auto rb2 = std::chrono::steady_clock::now();
#endif
      sub_drain();
      if (!wait_for_readback(z)) return;
#ifndef NIMBUS_FINAL_RELEASE
      st.ms_rb_wait += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - rb2).count();
#endif
      if (z->state.load() != 2) { z->state.store(0); trap("guest readback: the GPU buffer could not be mapped"); return; }
      rb_convert(*z); z->b.Unmap(); z->state.store(0); return;
    }
    const uint32_t S = T->scale; wgpu::CommandEncoder e = dev.CreateCommandEncoder(); wgpu::Texture src = T->tex; uint32_t ox = sx * S, oy = sy_t * S;
    if (S > 1) {   // box filter on the GPU: only one GS pixel per sample comes back to the CPU
      rb_prepare(w, h);
      const int32_t u[4] = { int32_t(sx), int32_t(sy_t), int32_t(S), 0 }; queue.WriteBuffer(rb_ubo, 0, u, sizeof u);
      wgpu::BindGroupEntry be[2]; be[0].binding = 0; be[0].textureView = T->view; be[1].binding = 1; be[1].buffer = rb_ubo; be[1].size = 16;
      wgpu::BindGroupDescriptor bd; bd.layout = p_rb.GetBindGroupLayout(0); bd.entryCount = 2; bd.entries = be; wgpu::BindGroup bg = dev.CreateBindGroup(&bd);
      wgpu::RenderPassColorAttachment ca; ca.view = rb_view; ca.loadOp = wgpu::LoadOp::Clear; ca.storeOp = wgpu::StoreOp::Store; wgpu::RenderPassDescriptor pd; pd.colorAttachmentCount = 1; pd.colorAttachments = &ca;
      wgpu::RenderPassEncoder rpe = e.BeginRenderPass(&pd); rpe.SetPipeline(p_rb); rpe.SetBindGroup(0, bg); rpe.Draw(3); rpe.End();
      src = rb_tex; ox = oy = 0;
    }
    const uint32_t row = (w * 4u + 255u) & ~255u; const uint64_t size = uint64_t(row) * h;
    rb_slot_size(*z, size);
    wgpu::TexelCopyTextureInfo from{}; from.texture = src; from.origin = {ox, oy, 0}; wgpu::TexelCopyBufferInfo to{}; to.buffer = z->b; to.layout.bytesPerRow = row; to.layout.rowsPerImage = h;
    wgpu::Extent3D ex{w, h, 1}; e.CopyTextureToBuffer(&from, &to, &ex); wgpu::CommandBuffer cb = e.Finish(); queue.Submit(1, &cb);
    z->seq = cur_seq; z->key = key; z->map = size; z->w = w; z->h = h; z->rw = rw; z->rh = rh; z->bpp = bpp; z->row = row; z->state.store(1);
    z->b.MapAsync(wgpu::MapMode::Read, 0, size, wgpu::CallbackMode::AllowProcessEvents, [z](wgpu::MapAsyncStatus s, wgpu::StringView) { z->state.store(s == wgpu::MapAsyncStatus::Success ? 2 : 3); });
    st.ms_rb_flush += std::chrono::duration<double, std::milli>(rb1 - rb0).count();
    if (!cur_hidden) return;
#ifndef NIMBUS_FINAL_RELEASE
    const auto rb2 = std::chrono::steady_clock::now();
#endif
    if (!wait_for_readback(z)) return;
#ifndef NIMBUS_FINAL_RELEASE
    st.ms_rb_wait += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - rb2).count();
#endif
    if (z->state.load() != 2) { z->state.store(0); trap("guest readback: the GPU buffer could not be mapped"); return; }
    rb_convert(*z); z->b.Unmap(); z->state.store(0);
  }
  // 2.1 (kGs21SubmitThread): rb_read's GPU part as one closure for the submit thread: the same calls in the same order (rb_ubo's write, the box filter
  // pass, the copy, Finish, Submit, MapAsync). The slot's fields and state 1 are set here, before the hand-off; its callback may run on any thread.
  void rb_read_sub(const std::shared_ptr<RbSlot>& z, Target* T, uint32_t sx, uint32_t sy_t, uint32_t w, uint32_t h, uint32_t rw, uint32_t rh, uint32_t bpp, uint64_t key) {
    const uint32_t S = T->scale; if (S > 1) rb_prepare(w, h);
    const uint32_t row = (w * 4u + 255u) & ~255u; const uint64_t size = uint64_t(row) * h;
    rb_slot_size(*z, size);
    z->seq = cur_seq; z->key = key; z->map = size; z->w = w; z->h = h; z->rw = rw; z->rh = rh; z->bpp = bpp; z->row = row; z->state.store(1);
    sub_r.fn([z, S, sx, sy_t, w, h, row, size, tv = T->view, tt = T->tex, rt = rb_tex, rv = rb_view, pr = p_rb, ub = rb_ubo](SubCtx& x, SubPacket&) {
      wgpu::CommandEncoder e = x.dev.CreateCommandEncoder(); wgpu::Texture src = tt; uint32_t ox = sx * S, oy = sy_t * S;
      if (S > 1) {   // box filter on the GPU: only one GS pixel per sample comes back to the CPU
        const int32_t u[4] = { int32_t(sx), int32_t(sy_t), int32_t(S), 0 }; x.queue.WriteBuffer(ub, 0, u, sizeof u);
        wgpu::BindGroupEntry be[2]; be[0].binding = 0; be[0].textureView = tv; be[1].binding = 1; be[1].buffer = ub; be[1].size = 16;
        wgpu::BindGroupDescriptor bd; bd.layout = pr.GetBindGroupLayout(0); bd.entryCount = 2; bd.entries = be; wgpu::BindGroup bg = x.dev.CreateBindGroup(&bd);
        wgpu::RenderPassColorAttachment ca; ca.view = rv; ca.loadOp = wgpu::LoadOp::Clear; ca.storeOp = wgpu::StoreOp::Store; wgpu::RenderPassDescriptor pd; pd.colorAttachmentCount = 1; pd.colorAttachments = &ca;
        wgpu::RenderPassEncoder rpe = e.BeginRenderPass(&pd); rpe.SetPipeline(pr); rpe.SetBindGroup(0, bg); rpe.Draw(3); rpe.End();
        src = rt; ox = oy = 0;
      }
      wgpu::TexelCopyTextureInfo from{}; from.texture = src; from.origin = {ox, oy, 0}; wgpu::TexelCopyBufferInfo to{}; to.buffer = z->b; to.layout.bytesPerRow = row; to.layout.rowsPerImage = h;
      wgpu::Extent3D ex{w, h, 1}; e.CopyTextureToBuffer(&from, &to, &ex); wgpu::CommandBuffer cb = e.Finish(); x.queue.Submit(1, &cb);
      z->b.MapAsync(wgpu::MapMode::Read, 0, size, wgpu::CallbackMode::AllowSpontaneous, [z](wgpu::MapAsyncStatus s, wgpu::StringView) { z->state.store(s == wgpu::MapAsyncStatus::Success ? 2 : 3); });
    });
  }
  // Everything a screen grab needs, made ahead of time (at init for the usual 512x448 grab) so the first grab never compiles or allocates mid-frame.
  void rb_slot_size(RbSlot& z, uint64_t size) { if (z.size < size) { wgpu::BufferDescriptor bd2; bd2.size = size; bd2.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::MapRead; z.b = dev.CreateBuffer(&bd2); z.size = size; } }
  void rb_prepare(uint32_t w, uint32_t h) {
      if (!p_rb) {
        wgpu::ShaderSourceWGSL wg; wg.code = R"WGSL(
struct U { o: vec2<i32>, s: i32, pad: i32 };
@group(0) @binding(0) var t: texture_2d<f32>;
@group(0) @binding(1) var<uniform> u: U;
@vertex fn vs(@builtin(vertex_index) i: u32) -> @builtin(position) vec4<f32> { let x = f32(i32(i & 1u) * 4 - 1); let y = f32(i32(i & 2u) * 2 - 1); return vec4<f32>(x, y, 0.0, 1.0); }
@fragment fn fs(@builtin(position) p: vec4<f32>) -> @location(0) vec4<f32> {
  let b = (vec2<i32>(floor(p.xy)) + u.o) * u.s; var c = vec4<f32>(0.0);
  for (var j = 0; j < u.s; j++) { for (var k = 0; k < u.s; k++) { c += textureLoad(t, b + vec2<i32>(k, j), 0); } }
  return c / f32(u.s * u.s);
})WGSL";
        wgpu::ShaderModuleDescriptor md; md.nextInChain = &wg; wgpu::ShaderModule sm = nimbus::pipes::timed_module(nimbus::pipes::kGs, "gscore", [&] { return dev.CreateShaderModule(&md); });
        wgpu::ColorTargetState ct; ct.format = wgpu::TextureFormat::RGBA8Unorm; wgpu::FragmentState fs; fs.module = sm; fs.entryPoint = "fs"; fs.targetCount = 1; fs.targets = &ct;
        wgpu::RenderPipelineDescriptor rp; rp.vertex.module = sm; rp.vertex.entryPoint = "vs"; rp.fragment = &fs; p_rb = nimbus::pipes::timed(nimbus::pipes::kGs, "readback", nullptr, 0, [&] { return dev.CreateRenderPipeline(&rp); });
        wgpu::BufferDescriptor ud; ud.size = 16; ud.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst; rb_ubo = dev.CreateBuffer(&ud);
      }
      if (rb_tw != w || rb_th != h) { rb_tex = texture(w, h, wgpu::TextureFormat::RGBA8Unorm, wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::CopySrc, "gscore readback"); rb_view = rb_tex.CreateView(); rb_tw = w; rb_th = h; }
  }

  // 2.1 (BT3 lean path): a kept GPU copy of an upload that keeps being applied to the same target (SLUS21678 lays one picture over a work
  // buffer every frame: the same immutable upload, converted pixel by pixel, written through the queue and submitted, every frame). From its
  // third application in a row the write is one texture copy in the command stream: no conversion, no bytes, no extra submit.
  // 2.2 (kGs21RtwContent, SLES55605): the same write matched by content + destination (the upload's id changes each time), kept from the first
  // write, in up to kRtwKeepC slots; without the behaviour (BT3) only the first 8 slots are used and the id rule above holds unchanged.
  struct RtwKeep { uint32_t up_id = 0, bytes = 0; uint64_t hash = 0, tgen = 0, used = 0; Target* T = nullptr; wgpu::Texture tex; uint32_t x = 0, y = 0, w = 0, h = 0;
                   uint32_t dbp = 0, dbw = 0, dpsm = 0; uint16_t ux = 0, uy = 0, uw = 0, uh = 0; };
  static constexpr unsigned kRtwKeepC = 64;
  std::array<RtwKeep, kRtwKeepC> rtw_keep; uint64_t rtw_copies = 0; uint32_t rtw_last_up = 0; uint64_t rtw_last_hash = 0; Target* rtw_last_T = nullptr;
  RtwKeep* rtw_slot(uint32_t up_id, const NimbusGsUpload& H, Target* T, uint32_t x, uint32_t y, uint32_t ow, uint32_t oh) {
    RtwKeep* k = &rtw_keep[0]; const unsigned nk = (gs21 & precompile::kGs21RtwContent) ? kRtwKeepC : 8u;
    for (unsigned i = 0; i < nk; i++) { RtwKeep& q = rtw_keep[i]; if (!q.tex || q.tgen != target_gen) { k = &q; break; } if (q.used < k->used) k = &q; }   // a free or stale slot, else the least recently used
    *k = RtwKeep{}; k->up_id = up_id; k->bytes = H.data_bytes; k->hash = H.hash; k->tgen = target_gen; k->T = T; k->x = x; k->y = y; k->w = ow; k->h = oh; k->used = frame_no;
    k->dbp = H.dbp_block; k->dbw = H.dbw; k->dpsm = H.dpsm; k->ux = H.x; k->uy = H.y; k->uw = H.w; k->uh = H.h;   // 2.2 (kGs21RtwContent)
    k->tex = texture(ow, oh, wgpu::TextureFormat::RGBA8Unorm, wgpu::TextureUsage::CopySrc | wgpu::TextureUsage::CopyDst, "BT3 kept target write");
    return k;
  }
  void rt_write(const NimbusGsRtWrite& w) {
    unhold();
    auto it = ups.find(w.up_id); if (it == ups.end()) { trap("target write names an upload the renderer never received"); return; }
    auto tit = tmap.find(uint64_t(w.tgt_depth) | uint64_t(w.tgt_bp_block) << 1 | uint64_t(w.tgt_fbw) << 20 | uint64_t(w.tgt_psm) << 40);
    const NimbusGsUpload& H = it->second.h; const uint8_t* data = it->second.data.data();
    Target* T;
    if (tit != tmap.end()) T = tit->second;
    else if (!w.tgt_depth && gsu_class(w.tgt_psm)) T = get_target(false, w.tgt_bp_block, w.tgt_fbw, w.tgt_psm, std::max<uint32_t>(448u, H.y + H.h));   // the display buffer before anything was drawn into it
    else { trap("target write: no render target at that address (dropped)"); return; }
    const uint32_t ucls = gsu_class(H.dpsm), tcls = gsu_class(T->psm);
    if (T->depth || !ucls || ucls != tcls) { trap("target write: upload and target pixel layouts differ (dropped)"); return; }
    static const bool rtw_on = [] { const char* e = NIMBUS_DEVENV("GSCORE_BT3_RTW_KEEP"); return !e || e[0] != '0'; }();
    const bool rtwc = (gs21 & precompile::kGs21RtwContent) != 0;   // 2.2: by content + destination
    const bool rtw_ok = (rows21 || rtwc) && !exact && rtw_on;
    const unsigned nk = rtwc ? kRtwKeepC : 8u;
    if (rtw_ok) for (unsigned ki = 0; ki < nk; ki++) if (RtwKeep& k = rtw_keep[ki]; k.tex && k.tgen == target_gen && k.T == T && k.hash == H.hash && k.bytes == H.data_bytes &&
                                                      (rtwc ? (k.dbp == H.dbp_block && k.dbw == H.dbw && k.dpsm == H.dpsm && k.ux == H.x && k.uy == H.y && k.uw == H.w && k.uh == H.h) : k.up_id == w.up_id)) {
      { static const long dpf = NIMBUS_DEVENV("GSCORE_DBG_PASSES") ? std::atol(NIMBUS_DEVENV("GSCORE_DBG_PASSES")) : -1;
        if (dpf >= 0 && long(frame_no) >= dpf && long(frame_no) < dpf + 4) std::fprintf(stderr, "\n[rtw] f%llu kept write -> T bp %u fbw %u %ux%u s%u at %u,%u size %ux%u pass open on it %d", (unsigned long long)frame_no, T->bp, T->fbw, T->w, T->h, T->scale, k.x, k.y, k.w, k.h, int(pass && pass_c == T)); }
      static const bool rtw_defer_on = [] { const char* e = NIMBUS_DEVENV("GSCORE_BT3_RTW_DEFER"); return e && e[0] == '1'; }();   // OFF unless asked for (same build, same day)
      if (((rtw_defer_on && tile && !has_ds8) || rtwc) && pass && pass_c != T && pass_z != T && T->loaded) {   // TILE: the open pass is on another target: the copy waits for its end (2.2 rtwc: on every device; a draw that reads or draws on T, and every pass end, runs it first)
        rtw_pend.push_back(RtwPend{k.tex, T, k.x, k.y, k.w, k.h}); T->snap_ok = false; st.rt_writes++; cs.transfers++; rtw_copies++; tile_rtw_deferred++; k.used = frame_no; return; }
      end_pass(); sv_drop(T); ensure_valid(T);
      wgpu::TexelCopyTextureInfo src{}, dst{}; src.texture = k.tex; dst.texture = T->tex; dst.origin = {k.x, k.y, 0}; wgpu::Extent3D e{k.w, k.h, 1};
      enc.CopyTextureToTexture(&src, &dst, &e);
      T->snap_ok = false; st.rt_writes++; cs.transfers++; rtw_copies++; k.used = frame_no; return;
    }
    const bool rtw_make = rtw_ok && (rtwc || (rtw_last_up == w.up_id && rtw_last_hash == H.hash && rtw_last_T == T));   // the same write as the last one: worth keeping (2.2 rtwc: every write)
    rtw_last_up = w.up_id; rtw_last_hash = H.hash; rtw_last_T = T;
    int32_t x0 = INT32_MAX, y0 = INT32_MAX, x1 = -1, y1 = -1; uint32_t n = 0;
    std::vector<uint32_t> px(size_t(H.w) * H.h, 0), tx(size_t(H.w) * H.h), ty(size_t(H.w) * H.h); std::vector<uint8_t> okv(size_t(H.w) * H.h, 0);   // okv (2.1): the pixel maps into the target
    for (uint32_t v = 0; v < H.h; v++) for (uint32_t u = 0; u < H.w; u++) {
      const uint32_t X = H.x + u, Y = H.y + v; uint32_t TX, TY, raw;
      if (!gsu_fetch(data, H.dpsm, H.x, H.y, H.w, H.h, X, Y, &raw)) continue;
      if (!gsu_map(H.dbp_block, H.dbw, ucls, T->bp, T->fbw / 64u, tcls, X, Y, &TX, &TY)) continue;
      uint32_t c4;
      if (psm_is_16(T->psm)) c4 = (((raw & 31u) << 3)) | (((raw >> 5) & 31u) << 3) << 8 | (((raw >> 10) & 31u) << 3) << 16 | ((raw & 0x8000u) ? 0x80u : 0u) << 24;
      else if (psm_is_24(T->psm)) c4 = (raw & 0xFFFFFFu) | 0x80000000u;
      else c4 = raw;
      const size_t i = size_t(v) * H.w + u; px[i] = c4; tx[i] = TX; ty[i] = TY; okv[i] = 1; n++;
      x0 = std::min<int32_t>(x0, int32_t(TX)); y0 = std::min<int32_t>(y0, int32_t(TY)); x1 = std::max<int32_t>(x1, int32_t(TX)); y1 = std::max<int32_t>(y1, int32_t(TY));
    }
    if (!n || x1 < x0 || y1 < y0) return;
    // rows below the target's height are the memory of the buffer that follows it, when the target's height is whole pages and such
    // a buffer is a target (SLUS21678 frame 1869: a 512x448 picture addressed as rows 448-895 of buffer 0, i.e. buffer 1 at block 3584)
    Target* T2 = nullptr;
    if ((gs21 & precompile::kGs21WriteSplit) && uint32_t(y1) >= T->h && !psm_is_16(T->psm) && T->h % 32u == 0) {
      const uint32_t bp2 = T->bp + (T->h / 32u) * (T->fbw / 64u) * 32u;
      if (auto t2 = tmap.find(uint64_t(0) | uint64_t(bp2) << 1 | uint64_t(T->fbw) << 20 | uint64_t(T->psm) << 40); t2 != tmap.end()) T2 = t2->second;
    }
    auto write_part = [&](Target* TT, uint32_t ylo, uint32_t yhi, uint32_t yoff) -> bool {   // the upload pixels with ylo <= ty < yhi, into TT at ty - yoff
      int32_t a0 = INT32_MAX, b0 = INT32_MAX, a1 = -1, b1 = -1; uint64_t m = 0;
      for (uint32_t i = 0; i < H.w * H.h; i++) { if (!okv[i] || ty[i] < ylo || ty[i] >= yhi) continue;
        m++; a0 = std::min<int32_t>(a0, int32_t(tx[i])); b0 = std::min<int32_t>(b0, int32_t(ty[i] - yoff)); a1 = std::max<int32_t>(a1, int32_t(tx[i])); b1 = std::max<int32_t>(b1, int32_t(ty[i] - yoff)); }
      if (!m) return true;
      const uint32_t pw = uint32_t(a1 - a0 + 1), ph = uint32_t(b1 - b0 + 1);
      if (uint64_t(pw) * ph != m) { trap("target write: upload does not map to a contiguous rectangle of the target (dropped)"); return false; }
      if (uint32_t(a1) >= TT->w || uint32_t(b1) >= TT->h) {
        { static const bool dbg = NIMBUS_DEVENV("GSCORE_DBG_RTW") != nullptr; static int n_ = 0;   // 2.1 dev: which write, which target
          if (dbg && n_++ < 24) std::fprintf(stderr, "[gscore] rt_write beyond f%llu: upload %u dbp %u dbw %u dpsm 0x%x at %u,%u %ux%u -> target bp %u fbw %u psm 0x%x %ux%u, rect %d,%d-%d,%d\n", (unsigned long long)frame_no, H.id, H.dbp_block, H.dbw, H.dpsm, H.x, H.y, H.w, H.h, TT->bp, TT->fbw, TT->psm, TT->w, TT->h, a0, b0, a1, b1); }
        trap("target write: beyond the target (dropped)"); return false; }
      const uint32_t S = TT->scale; const uint32_t ow = pw * S, oh = ph * S;
      std::vector<uint32_t> out(size_t(ow) * oh);
      for (uint32_t i = 0; i < H.w * H.h; i++) { if (!okv[i] || ty[i] < ylo || ty[i] >= yhi) continue;
        const uint32_t dx = (tx[i] - uint32_t(a0)) * S, dy = (ty[i] - yoff - uint32_t(b0)) * S;
        for (uint32_t j = 0; j < S; j++) for (uint32_t k = 0; k < S; k++) out[size_t(dy + j) * ow + dx + k] = px[i]; }
      end_pass(); { if (dbg_copies) dbg_fl[4]++; flush(); }   // everything recorded so far reads / writes the target before this write
      sv_drop(TT); ensure_valid(TT);
      const uint32_t row = (ow * 4 + 255u) & ~255u; const size_t bytes = size_t(row) * oh, padded = (bytes + 4095) & ~size_t(4095);
      if (sub_on) {   // 2.1 (kGs21SubmitThread): the same bytes in the new packet's arena; WriteTexture on the submit thread, after the submit above
        const size_t at = sub_r.arena(padded); uint8_t* sp = sub_r.cur->bytes.data() + at;
        if (row != ow * 4) std::memset(sp, 0, padded);
        for (uint32_t y = 0; y < oh; y++) std::memcpy(sp + size_t(y) * row, out.data() + size_t(y) * ow, size_t(ow) * 4);
        sub_write_texture(TT->tex, wgpu::Origin3D{uint32_t(a0) * S, uint32_t(b0) * S, 0}, at, bytes, row, ow, oh);
        if (rtw_make && !T2) { if (RtwKeep* k = rtw_slot(w.up_id, H, TT, uint32_t(a0) * S, uint32_t(b0) * S, ow, oh)) sub_write_texture(k->tex, wgpu::Origin3D{0, 0, 0}, at, bytes, row, ow, oh); }
        TT->snap_ok = false; st.rt_writes++; cs.transfers++;
        return true;
      }
      std::vector<uint8_t> stg(padded, 0);
      for (uint32_t y = 0; y < oh; y++) std::memcpy(stg.data() + size_t(y) * row, out.data() + size_t(y) * ow, size_t(ow) * 4);
      wgpu::TexelCopyTextureInfo dst{}; dst.texture = TT->tex; dst.origin = {uint32_t(a0) * S, uint32_t(b0) * S, 0};
      wgpu::TexelCopyBufferLayout lay{}; lay.bytesPerRow = row; lay.rowsPerImage = oh; wgpu::Extent3D e{ow, oh, 1};
      queue.WriteTexture(&dst, stg.data(), bytes, &lay, &e);
      if (rtw_make && !T2) { if (RtwKeep* k = rtw_slot(w.up_id, H, TT, uint32_t(a0) * S, uint32_t(b0) * S, ow, oh)) { wgpu::TexelCopyTextureInfo kd{}; kd.texture = k->tex; queue.WriteTexture(&kd, stg.data(), bytes, &lay, &e); } }
      TT->snap_ok = false; st.rt_writes++; cs.transfers++;
      return true;
    };
    if (!T2) { write_part(T, 0u, UINT32_MAX, 0u); return; }
    if (write_part(T, 0u, T->h, 0u)) { write_part(T2, T->h, UINT32_MAX, T->h); st.rt_write_split++; }
  }

  // ------------------------------------------------------------------ the frame walker
  // dev (2.1): GSCORE_DBG_DUMP="field:draw:bp[,...]" writes the colour target at block bp (internal resolution, RGBA8 as stored) after draw
  // record `draw` (0-based count of the frame's NGS_DRAW records, as tools/post.py counts them) of the frame of console field `field`, to
  // /tmp/gsdump-<field>-<draw>-<bp>-<W>x<H>.rgba. Waits for the GPU. Off when unset.
  // GSCORE_DBG_DUMP_DIR=DIR writes there instead of /tmp (Android has no /tmp: the twin's files dir, e.g. /data/user/0/PKG/files).
  struct DbgDump { uint64_t field; uint32_t ord, bp; };
  const std::vector<DbgDump> dbg_dumps = [] { std::vector<DbgDump> v; if (const char* e = NIMBUS_DEVENV("GSCORE_DBG_DUMP")) { const std::string s(e); size_t i = 0;
      while (i < s.size()) { size_t j = s.find(',', i); if (j == std::string::npos) j = s.size(); unsigned long long a = 0; unsigned b = 0, c = 0;
        if (std::sscanf(s.substr(i, j - i).c_str(), "%llu:%u:%u", &a, &b, &c) == 3) v.push_back(DbgDump{a, b, c}); i = j + 1; } } return v; }();
  uint64_t dbg_field = 0; uint32_t dbg_ord = 0;
  static const char* dbg_dump_dir() { static const char* d = [] { const char* e = NIMBUS_DEVENV("GSCORE_DBG_DUMP_DIR"); return (e && *e) ? e : "/tmp"; }(); return d; }
  void dbg_dump(uint32_t bp, uint32_t ord) {
    Target* T = nullptr; for (auto& t : targets) if (!t->depth && t->bp == bp && (!T || t->used_frame > T->used_frame)) T = t.get();
    if (!T) { std::fprintf(stderr, "[gscore] dbg dump: no colour target at block %u\n", bp); return; }
    dbg_dump_t(T, bp, ord);
  }
  void dbg_dump_t(Target* T, uint32_t bp, uint32_t ord) {   // 2.2 dev: the same for a given colour target (GSCORE_DBG_D2C names the colour twin it converts)
    end_pass(); { if (dbg_copies) dbg_fl[5]++; flush(); }
    const uint32_t W = T->w * T->scale, H = T->h * T->scale, row = (W * 4u + 255u) & ~255u;
    wgpu::BufferDescriptor bd; bd.size = uint64_t(row) * H; bd.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::MapRead; wgpu::Buffer b = dev.CreateBuffer(&bd);
    if (sub_on) {   // 2.1 (kGs21SubmitThread): the copy, its submit and the map on the submit thread; drained, then waited for as below
      auto stt = std::make_shared<std::atomic<int>>(1); const uint64_t bsz = bd.size;
      sub_r.fn([b, stt, bsz, W, H, row, tt = T->tex](SubCtx& x, SubPacket&) {
        wgpu::CommandEncoder e = x.dev.CreateCommandEncoder(); wgpu::TexelCopyTextureInfo from{}; from.texture = tt; wgpu::TexelCopyBufferInfo to{}; to.buffer = b; to.layout.bytesPerRow = row; to.layout.rowsPerImage = H;
        wgpu::Extent3D ex{W, H, 1}; e.CopyTextureToBuffer(&from, &to, &ex); wgpu::CommandBuffer cb = e.Finish(); x.queue.Submit(1, &cb);
        b.MapAsync(wgpu::MapMode::Read, 0, bsz, wgpu::CallbackMode::AllowSpontaneous, [stt](wgpu::MapAsyncStatus s2, wgpu::StringView) { stt->store(s2 == wgpu::MapAsyncStatus::Success ? 2 : 3); }); });
      sub_drain();
      while (stt->load() == 1) inst.ProcessEvents();
      if (stt->load() == 2) { char fn[256]; std::snprintf(fn, sizeof fn, "%s/gsdump-%llu-%u-%u-%ux%u.rgba", dbg_dump_dir(), (unsigned long long)dbg_field, ord, bp, W, H);
        if (FILE* fo = std::fopen(fn, "wb")) { const uint8_t* m = static_cast<const uint8_t*>(b.GetConstMappedRange(0, bd.size)); for (uint32_t y = 0; y < H; y++) std::fwrite(m + size_t(y) * row, 1, size_t(W) * 4, fo); std::fclose(fo);
          std::fprintf(stderr, "[gscore] dbg dump %s (target bp %u fbw %u psm 0x%x %ux%u scale %u)\n", fn, T->bp, T->fbw, T->psm, T->w, T->h, T->scale); } }
      b.Unmap(); return;
    }
    wgpu::CommandEncoder e = dev.CreateCommandEncoder(); wgpu::TexelCopyTextureInfo from{}; from.texture = T->tex; wgpu::TexelCopyBufferInfo to{}; to.buffer = b; to.layout.bytesPerRow = row; to.layout.rowsPerImage = H;
    wgpu::Extent3D ex{W, H, 1}; e.CopyTextureToBuffer(&from, &to, &ex); wgpu::CommandBuffer cb = e.Finish(); queue.Submit(1, &cb);
    std::atomic<int> stt{1}; b.MapAsync(wgpu::MapMode::Read, 0, bd.size, wgpu::CallbackMode::AllowProcessEvents, [&stt](wgpu::MapAsyncStatus s2, wgpu::StringView) { stt.store(s2 == wgpu::MapAsyncStatus::Success ? 2 : 3); });
    while (stt.load() == 1) inst.ProcessEvents();
    if (stt.load() == 2) { char fn[256]; std::snprintf(fn, sizeof fn, "%s/gsdump-%llu-%u-%u-%ux%u.rgba", dbg_dump_dir(), (unsigned long long)dbg_field, ord, bp, W, H);
      if (FILE* fo = std::fopen(fn, "wb")) { const uint8_t* m = static_cast<const uint8_t*>(b.GetConstMappedRange(0, bd.size)); for (uint32_t y = 0; y < H; y++) std::fwrite(m + size_t(y) * row, 1, size_t(W) * 4, fo); std::fclose(fo);
        std::fprintf(stderr, "[gscore] dbg dump %s (target bp %u fbw %u psm 0x%x %ux%u scale %u)\n", fn, T->bp, T->fbw, T->psm, T->w, T->h, T->scale); } }
    b.Unmap();
  }
  // GsHw::check_uploads: the record walk of render, with the upload store's changes kept aside instead of made.
  bool check_uploads(const NimbusGsFrameHeader* f, size_t bytes, std::string* why) const {
    if (!gs_validate_bounds(f, bytes)) return false;
    const uint8_t* base = reinterpret_cast<const uint8_t*>(f);
    std::unordered_map<uint32_t, bool> changed;            // this frame's uploads (true) and frees (false) so far, the latest per id
    std::unordered_map<uint32_t, NimbusGsTexSrc> srcs;     // the textures declared so far in this frame, and their sources
    const auto held = [&](uint32_t id) { const auto c = changed.find(id); return c != changed.end() ? c->second : ups.count(id) != 0; };
    const auto refuse = [&](uint32_t r, const char* what, uint32_t id) {
      if (why) *why = "PS2 frame record " + std::to_string(r) + " (" + what + ") names upload " + std::to_string(id) +
                      (changed.count(id) ? ", which an earlier record of this frame freed." : ", which the renderer does not hold (never received, or freed by an earlier frame).");
      return false;
    };
    uint32_t off = ngs_record_offset(f);
    const uint64_t end = uint64_t(off) + f->record_bytes;
    for (uint32_t r = 0; r < f->record_count; r++) {
      if (uint64_t(off) + sizeof(NimbusGsRecord) > end) return false;
      NimbusGsRecord rec; std::memcpy(&rec, base + off, sizeof rec);
      if (rec.bytes < sizeof rec || uint64_t(off) + rec.bytes > end) return false;
      const uint8_t* p = base + off + sizeof rec; const size_t body = rec.bytes - sizeof rec;
      switch (rec.kind) {
        case NGS_UPLOAD: if (body >= sizeof(NimbusGsUpload)) { NimbusGsUpload h; std::memcpy(&h, p, sizeof h); changed[h.id] = true; } break;
        case NGS_UPLOAD_FREE: if (body >= sizeof(NimbusGsUploadFree)) { NimbusGsUploadFree u; std::memcpy(&u, p, sizeof u); changed[u.id] = false; } break;
        case NGS_TEXTURE: if (body >= sizeof(NimbusGsTexture)) { NimbusGsTexture t; std::memcpy(&t, p, sizeof t); srcs[t.id] = NimbusGsTexSrc{}; } break;
        case NGS_TEXSRC: if (body >= sizeof(NimbusGsTexSrc)) {
          NimbusGsTexSrc s; std::memcpy(&s, p, sizeof s);
          if (const auto it = srcs.find(s.texture_id); it != srcs.end()) it->second = s;   // (render ignores a source for a texture not in this frame)
          break; }
        case NGS_RT_WRITE: if (body >= sizeof(NimbusGsRtWrite)) {
          NimbusGsRtWrite w; std::memcpy(&w, p, sizeof w);
          if (!held(w.up_id)) return refuse(r, "a target write", w.up_id);
          break; }
        case NGS_DRAW: if (body >= sizeof(NimbusGsDraw)) {
          NimbusGsDraw d; std::memcpy(&d, p, sizeof d);
          if (d.texture_id == NIMBUS_GS_NONE || !((d.flags >> 1) & 1u)) break;   // untextured (TME clear)
          const auto it = srcs.find(d.texture_id);
          if (it == srcs.end() || it->second.kind != NGS_SRC_UPLOAD) break;
          for (uint32_t k = 0; k < it->second.n_up && k < 8; k++)
            if (!held(it->second.up_id[k])) return refuse(r, "a textured draw", it->second.up_id[k]);
          break; }
        default: break;
      }
      off += rec.bytes;
    }
    return true;
  }
  bool render(const NimbusGsFrameHeader* f, size_t bytes) {
    std::string why;
    // 2.1 (BT3 lean path): the frame comes from the collector in this process, so only its bounds are checked here; the walk below checks each
    // record's size as it reads it. GSCORE_VALIDATE=1 (dev) and every other game: the full validation walk.
    static const bool deep_validate = NIMBUS_DEVENV("GSCORE_VALIDATE") != nullptr;
    if (rows21 && !deep_validate ? !gs_validate_bounds(f, bytes) : !gs_validate(f, bytes, &why)) { cs.invalid_frames++; return false; }
    const uint8_t* base = reinterpret_cast<const uint8_t*>(f); const uint8_t* blob = base + f->blob_offset;
#ifndef NIMBUS_FINAL_RELEASE
    const auto t0 = std::chrono::steady_clock::now();
#endif
    ol_active = false;   // 2.1 (kGs21Outline)
    fog_have = false;   // 2.1 (kGs21Fog)
    if (dbg_rows && frame_no && frame_no % (dbg_rows_every == 600u ? 3000u : dbg_rows_every) == 0u) dbg_rows_dump();
    if (dbg_copies && frame_no && frame_no % 600u == 0u) { std::fprintf(stderr, "[copies] frame %llu: per frame %.1f copies (%.1f whole-target), %.1f MB, %.1f passes\n", (unsigned long long)frame_no, dbg_cp_n / 600.0, dbg_cp_full / 600.0, dbg_cp_px * 4.0 / 600.0 / 1048576.0, (st.passes - dbg_cp_passes0) / 600.0); std::fprintf(stderr, "[copies] flushes per frame: submits %.2f | ring %.2f slots %.2f stage %.2f resolve %.2f rtwrite %.2f readback %.2f\n", (st.submits - dbg_sub0) / 600.0, dbg_fl[0] / 600.0, dbg_fl[1] / 600.0, dbg_fl[2] / 600.0, dbg_fl[3] / 600.0, dbg_fl[4] / 600.0, dbg_fl[5] / 600.0); for (auto& v : dbg_fl) v = 0; dbg_sub0 = st.submits; dbg_cp_n = dbg_cp_px = dbg_cp_full = 0; dbg_cp_passes0 = st.passes; }
    if (hoist_on && frame_no && frame_no % 600u == 0u) std::fprintf(stderr, "[gscore] small passes moved in front of the frame pass: %llu holds, %llu returned to the open pass, %llu ended on hold, %llu second textures\n", (unsigned long long)hoisted, (unsigned long long)hoist_resumed, (unsigned long long)hoist_unheld, (unsigned long long)hoist_renamed);
    if (tile && frame_no && frame_no % 600u == 0u) std::fprintf(stderr, "[gscore] tile pass cuts: passes started without depth %llu, with depth for a later draw %llu, depth fills drawn in the open pass %llu, native effects in the open pass %llu, depth cleared on load for a fill ahead %llu, kept target writes moved to the pass end %llu\n", (unsigned long long)tile_nodepth, (unsigned long long)tile_depth_ahead, (unsigned long long)tile_zfill_drawn, (unsigned long long)tile_joined, (unsigned long long)tile_zload_cleared, (unsigned long long)tile_rtw_deferred);
    if (fetch && frame_no && frame_no % 600u == 0u) std::fprintf(stderr, "[gscore] framebuffer fetch: %llu read-modify-write draws in the open pass (As alpha writes that were two passes %llu, DATE draws that were copies %llu)\n", (unsigned long long)fetch_rmw, (unsigned long long)fetch_two, (unsigned long long)fetch_date);
    if (one_as_on && !has_dual && frame_no && frame_no % 600u == 0u) std::fprintf(stderr, "[gscore] one-pass As write (no dual source): %llu draws in one pass; still two passes: FBA %llu, 16/24-bit target %llu, other %llu\n", (unsigned long long)one_as_draws, (unsigned long long)one_as_no_fba, (unsigned long long)one_as_no_fmt, (unsigned long long)one_as_no_other);
    if (snapshot_date && frame_no && frame_no % 600u == 0u) std::fprintf(stderr, "[gscore] BT3 DATE snapshot: %llu bounded copies for %llu draws\n", (unsigned long long)snapshot_copies, (unsigned long long)snapshot_draws);
    if (stencil_rule == StencilRule::Unset) {   // GsRenderer::set_options always names one (Keep by default); a core configured some other way refuses the frame
      std::fprintf(stderr, "[gscore] a frame arrived before the core was told a stencil rule (GsRenderOptions::stencil_rule): the frame is not drawn\n");
      cs.invalid_frames++; return false;
    }
    cs.frames++; frame_no++; hd_bytes_frame = 0; ai_enqueues_this_frame = 0; cur_hidden = (f->flags & NGS_FRAME_HIDDEN) != 0; cur_seq = f->frame_seq; dbg_field = f->field; dbg_ord = 0;
    cur_f = f;
    date_prescan(*f);
    snapshot_prescan(*f);
    if (!sub_on) inst.ProcessEvents();   // async pipeline callbacks (AllowProcessEvents) when no host loop pumps the instance (2.1: with kGs21SubmitThread the submit thread does, after every submit)
    hd_drain();
    drain_ai_completed();
    if (want_scale != scale) { drop_all_targets(); scale = want_scale; }
    evict();
    gp.begin_frame(enc, frame_no);
    upload_selections.next_frame();
    states.next_frame(); exts.next_frame(); trecs.next_frame(); texrecs.next_frame(); have_disp1 = have_disp2 = false; cm_hw = nullptr;
    uint32_t off = ngs_record_offset(f);
    for (uint32_t r = 0; r < f->record_count; r++) {
      NimbusGsRecord rec; std::memcpy(&rec, base + off, sizeof rec);
      if (rec.bytes < sizeof rec || uint64_t(off) + rec.bytes > f->total_bytes) { cs.invalid_frames++; trap("a record runs past the frame"); break; }
      const uint8_t* p = base + off + sizeof rec; cs.records++;
      // Pending base draws must precede every resource mutation/readback. State and
      // texture declarations only name immutable records and may sit between a pair.
      if ((sweep_pending.live && sweep_pending.has_texture) && (rec.kind == NGS_UPLOAD || rec.kind == NGS_UPLOAD_FREE || rec.kind == NGS_RT_WRITE || rec.kind == NGS_RB_MARK || rec.kind == NGS_TRANSFER || rec.kind == NGS_CLEAR || rec.kind == NGS_CLUT_PASS || rec.kind == NGS_VRAM_IMAGE)) sweep_flush();
      if(sweep_pending.live && (rec.kind==NGS_RT_WRITE||rec.kind==NGS_RB_MARK||rec.kind==NGS_TRANSFER||rec.kind==NGS_CLEAR||rec.kind==NGS_CLUT_PASS||rec.kind==NGS_VRAM_IMAGE))sweep_flush();
      if(sweep_pending.live && sweep_pending.has_texture && (rec.kind==NGS_TEXTURE||rec.kind==NGS_TEXSRC||rec.kind==NGS_TEX_BASE)){uint32_t id;std::memcpy(&id,p,sizeof id);if(id==sweep_pending.texture.id)sweep_flush();}
      switch (rec.kind) {
        case NGS_STATE: { NimbusGsState s2; std::memcpy(&s2, p, sizeof s2); states.put(s2.id) = s2; if (s2.dispfb1) last_dispfb1 = s2.dispfb1; break; }
        case NGS_STATE_EXT: { NimbusGsStateExt e; std::memcpy(&e, p, sizeof e); exts.put(e.state_id) = e; break; }
        case NGS_TARGET: { NimbusGsTarget t; std::memcpy(&t, p, sizeof t); trecs.put(t.id) = t; break; }
        case NGS_TEXTURE: {
          NimbusGsTexture t; std::memcpy(&t, p, sizeof t); if (rows21) if (auto* m = upload_selections.find(t.id)) m->valid = false; TexRec& tr = texrecs.put(t.id); tr = TexRec{}; tr.t = t; cs.textures++;
          const bool has_blob = t.clut_blob_bytes >= 1024 && uint64_t(t.clut_blob_off) + 1024 <= f->blob_bytes;
          if (rows21 && (t.flags & 1u)) {   // protocol 3: a named palette (its bytes come with the name's first record only)
            const uint32_t ep = uint32_t(t.version & 255u);
            if (ep != res_clut_epoch) { for (auto& e : res_cluts) e = ResClut{}; res_clut_epoch = ep; res_clut_held = 0; cm_hw = nullptr; }
            ResClut* e = res_clut(t.clut_hash, has_blob);
            if (e && has_blob && !e->hw_hashed && !e->has_base) std::memcpy(e->hw, blob + t.clut_blob_off, 1024);   // (a second record of the same frame repeats the same bytes)
            if (e) { tr.hw = e->hw; tr.has_hw = true; tr.res = e; cs.clut_loads++; }
            else if (res_clut_missing++ == 0) trap("a texture names a resident palette the renderer never received");
          } else if (has_blob) { tr.hw = reinterpret_cast<const uint16_t*>(blob + t.clut_blob_off); tr.has_hw = true; cs.clut_loads++; }
          break; }
        case NGS_TEXSRC: {
          NimbusGsTexSrc s2; std::memcpy(&s2, p, sizeof s2); if (rows21) if (auto* m = upload_selections.find(s2.texture_id)) m->valid = false;
          TexRec* tr = texrecs.find(s2.texture_id);
          if (!tr) { trap("texture source names a texture record that is not in this frame"); break; }
          const TexRec copy = *tr; TexRec& cur = texrecs.put(s2.texture_id); if (&cur != tr) cur = copy;
          cur.src = s2; cur.has_src = true; break; }
        case NGS_TEX_BASE: {   // 2.1: the palette of that texture as uploaded, before colour sprites drawn over it
          NimbusGsTexBase b; std::memcpy(&b, p, sizeof b); if (rows21) if (auto* m = upload_selections.find(b.texture_id)) m->valid = false; TexRec* tr = texrecs.find(b.texture_id);
          const bool has_blob = b.clut_blob_bytes >= 1024 && uint64_t(b.clut_blob_off) + 1024 <= f->blob_bytes;
          if (tr && rows21 && (b.flags & 1u) && tr->res) {   // protocol 3: the uploaded palette of a named palette, kept with it
            ResClut* e = tr->res;
            if (has_blob && !e->has_base) { std::memcpy(e->base, blob + b.clut_blob_off, 1024); e->has_base = true; }
            if (e->has_base) tr->base_hw = e->base;
          } else if (tr && has_blob) tr->base_hw = reinterpret_cast<const uint16_t*>(blob + b.clut_blob_off);
          break; }
        case NGS_UPLOAD: {
          if (rows21) upload_selections.next_frame();
          NimbusGsUpload h; std::memcpy(&h, p, sizeof h);
          if (uint64_t(h.data_blob_off) + h.data_bytes > f->blob_bytes) { trap("upload data outside the frame blob"); break; }
          UpEntry& e = ups[h.id]; e.h = h; e.data.assign(blob + h.data_blob_off, blob + h.data_blob_off + h.data_bytes); cs.uploads_hashed++; cs.transfer_bytes += h.data_bytes; break; }
        case NGS_UPLOAD_FREE: {
          if (rows21) upload_selections.next_frame(); NimbusGsUploadFree u; std::memcpy(&u, p, sizeof u); ups.erase(u.id); break; }
        case NGS_RT_WRITE: { NimbusGsRtWrite w; std::memcpy(&w, p, sizeof w); rt_write(w); break; }
        case NGS_DISPLAY: std::memcpy(&disp1, p, sizeof disp1); have_disp1 = true; break;
        case NGS_DISPLAY2: std::memcpy(&disp2, p, sizeof disp2); have_disp2 = true; break;
        case NGS_RB_MARK: {
          NimbusGsRbMark m; std::memcpy(&m, p, sizeof m); rb_read(m); break; }
        case NGS_TRANSFER: case NGS_VRAM_IMAGE: case NGS_CLEAR: case NGS_CLUT_PASS: break;   // v3 memory replay / not used by the direct core
        case NGS_DRAW: {
          NimbusGsDraw d; std::memcpy(&d, p, sizeof d); cs.draws++; if (rec.bytes >= 8 + sizeof(NimbusGsDraw)) walk_ord++; walk_off = off;
          const uint32_t my_ord = dbg_ord++;   // dev (GSCORE_DBG_DUMP)
          auto* sp = states.find(d.state_id); auto* tp = trecs.find(d.target_id);
          if (!sp || !tp) { cs.draws_skipped++; trap("draw references an unknown state/target id"); break; }
          DrawCtx c; c.draw = &d; c.state = sp; c.target = tp; c.ctx = d.context & 1u;
          if (d.texture_id != NIMBUS_GS_NONE && ((d.flags >> 1) & 1)) {
            auto* tx = texrecs.find(d.texture_id);
            if (!tx) { cs.draws_skipped++; trap("textured draw references an unknown texture id"); break; }
            c.texture = &tx->t;
          }
          if (auto* e = exts.find(d.state_id)) c.ext = e;
          const uint8_t* vb = blob + d.vtx_blob_off; std::vector<NimbusGsVertex> tmp;
          if (reinterpret_cast<uintptr_t>(vb) & 3u) { tmp.resize(d.vertex_count); std::memcpy(tmp.data(), vb, d.vertex_count * sizeof(NimbusGsVertex)); c.verts = tmp.data(); }
          else c.verts = reinterpret_cast<const NimbusGsVertex*>(vb);
          last_target = *tp; have_last_target = true;
#ifdef NIMBUS_FINAL_RELEASE
          submit_primitive(c);
#else
          if (!cpu_timing() || (++draw_tick & 31u) != 0) submit_primitive(c);
          else { const auto dt0 = std::chrono::steady_clock::now(); submit_primitive(c); st.ms_draw += 32.0 * std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - dt0).count(); }
#endif
          if (!dbg_dumps.empty()) sweep_flush();
          if (!dbg_dumps.empty()) for (const DbgDump& dd : dbg_dumps) if (dd.field == dbg_field && dd.ord == my_ord) dbg_dump(dd.bp, my_ord);
          break; }
        default: cs.unsupported_records++; trap("unknown NGSF record kind"); break;
      }
      off += rec.bytes;
    }
    sweep_flush();
    if (fog21 && frame_no % 600u == 0u) std::fprintf(stderr, "[gscore] distance blur (StgFog_Draw) %s: %llu steps not drawn\n", fog_draw ? "drawn" : "off", (unsigned long long)fog_dropped);
    if(rows21&&frame_no%600u==0u)std::fprintf(stderr,"[gscore] BT3 sweep: rectangles %llu, dead stores %llu (palette %llu scratch %llu), RGB identities %llu, opaque blends %llu, proven alpha tests %llu, unit composites %llu\n",(unsigned long long)sweep_rects,(unsigned long long)sweep_stores,(unsigned long long)sweep_palette_stores,(unsigned long long)sweep_scratch_stores,(unsigned long long)sweep_identity,(unsigned long long)sweep_opaque,(unsigned long long)sweep_alpha_tests,(unsigned long long)sweep_composites);
    if (f->flags & NGS_FRAME_BLANK) cs.blanks++;
    resolve_display();
#ifndef NIMBUS_FINAL_RELEASE
    cs.cpu_ms_last = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
#endif
    return true;
  }

  void evict() {
    // the same policy as the other games. Bind groups age out one by one; textures go least recently used first, under a byte budget. Evicting a texture never clears anything else.
    static constexpr uint32_t kBgRetainFrames = 32, kBgSweepPeriod = 16;
    static constexpr uint64_t kTexBudget = 512ull << 20;
    if (frame_no % kBgSweepPeriod == 0) { for (auto it = bg1_cache.begin(); it != bg1_cache.end();) { if (frame_no - it->second.used > kBgRetainFrames) it = bg1_cache.erase(it); else ++it; } bg1_gen++; bg1_last = nullptr; }
    if (frame_no % 30 != 0) return;
    uint64_t tbytes = 0; for (auto& kv : tcache) tbytes += uint64_t(kv.second.w) * kv.second.h * 4u;
    for (auto it = tcache.begin(); it != tcache.end();) { if (frame_no - it->second.used > 600u) { tbytes -= uint64_t(it->second.w) * it->second.h * 4u; tpool_give(it->second); it = tcache.erase(it); } else ++it; }
    if (tbytes > kTexBudget) {   // unique pictures (movies) must not pile up
      std::vector<std::pair<uint64_t, uint64_t>> byage; byage.reserve(tcache.size());
      for (auto& kv : tcache) if (kv.second.used != frame_no) byage.emplace_back(kv.second.used, kv.first);
      std::sort(byage.begin(), byage.end());
      for (auto& a : byage) { if (tbytes <= kTexBudget) break; auto it = tcache.find(a.second); tbytes -= uint64_t(it->second.w) * it->second.h * 4u; tpool_give(it->second); tcache.erase(it); }
    }
    if (hdcache.size() > 4096) {   // the older half goes, least recently used first; nothing else is touched
      std::vector<uint64_t> uses; uses.reserve(hdcache.size()); for (auto& kv : hdcache) uses.push_back(kv.second.used);
      std::nth_element(uses.begin(), uses.begin() + uses.size() / 2, uses.end()); const uint64_t cut = uses[uses.size() / 2];
      for (auto it = hdcache.begin(); it != hdcache.end();) { if (it->second.used < cut) { tpool_give(it->second); it = hdcache.erase(it); } else ++it; }
    }
    if (!aicache.empty()) {
#if defined(__ANDROID__)
      static constexpr uint64_t kAiBytesBudget = 128ull << 20;
      static constexpr size_t kAiMaxCount = 256u;
#else
      static constexpr uint64_t kAiBytesBudget = 256ull << 20;
      static constexpr size_t kAiMaxCount = 384u;
#endif
      uint64_t abytes = 0;
      for (auto it = aicache.begin(); it != aicache.end();) {
        if (frame_no - it->second.used > 300u) it = aicache.erase(it);
        else { abytes += uint64_t(it->second.w) * it->second.h * 4u; ++it; }
      }
      if (abytes > kAiBytesBudget || aicache.size() > kAiMaxCount) {
        std::vector<std::pair<uint64_t, uint64_t>> byage;
        byage.reserve(aicache.size());
        for (const auto& kv : aicache) if (kv.second.used != frame_no) byage.emplace_back(kv.second.used, kv.first);
        std::sort(byage.begin(), byage.end());
        for (const auto& a : byage) {
          if (abytes <= kAiBytesBudget && aicache.size() <= kAiMaxCount * 3u / 4u) break;
          auto it = aicache.find(a.second);
          if (it != aicache.end()) { abytes -= uint64_t(it->second.w) * it->second.h * 4u; aicache.erase(it); }
        }
      }
    }
    if (ai_slot_hist.size() > 4096u) ai_slot_hist.clear();
    if (tpool_on && frame_no % 600u == 0u) { uint64_t made, ready = 0; { std::lock_guard<std::mutex> lk(tpool->m); made = tpool->made; for (auto& kv : tpool->ready) ready += kv.second.size(); }
      std::fprintf(stderr, "[gscore] texture stock: %llu taken, %llu not in stock (made by the renderer thread), %llu given back by the caches, %llu made by the submit thread, %llu ready, HD textures that waited a frame %llu\n",
        (unsigned long long)tpool_hits, (unsigned long long)tpool_misses, (unsigned long long)tpool_recycled, (unsigned long long)made, (unsigned long long)ready, (unsigned long long)tpool_hd_waited);
      if (hd_mips_on) std::fprintf(stderr, "[gscore] HD textures made at their first draw: %llu from the stock, %llu not in stock (made by the renderer thread), levels uploaded later for %llu\n", (unsigned long long)hd_now_stock, (unsigned long long)hd_now_made, (unsigned long long)hd_mips_done); }
  }
};

GsHw::GsHw(wgpu::Device d, wgpu::Queue q, uint32_t gs21) : I(std::make_unique<Impl>(std::move(d), std::move(q), gs21)) {}
void GsHw::set_depth_blur(bool on) { I->fog_draw = on; }
void GsHw::set_perf_options(uint32_t bits) { I->set_perf(bits); }
void GsHw::set_ai(const GsAiUpscaler& ai) {
  const bool mode_changed = (ai.mode != I->ai.mode || ai.enqueue != I->ai.enqueue || ai.poll != I->ai.poll);
  I->ai = ai;
  if (mode_changed) {
    I->ai_pending.clear();
    if (ai.mode == 0u) I->clear_ai_cache_impl();
    else { I->upload_selections.next_frame(); I->bg1_clear(); }
  }
}
void GsHw::clear_ai_cache() { I->clear_ai_cache_impl(); }
bool GsHw::pack_preload_begin(uint64_t expected_bytes, std::string* message) { return I->pre_begin(expected_bytes, message); }
bool GsHw::pack_preload_texture(const char* name, unsigned tier, const GsPackImage& image, std::string* message) { return I->pre_texture(name, tier, image, message); }
bool GsHw::pack_preload_finish(std::string* message) { return I->pre_finish(message); }
bool GsHw::pack_preloaded() const { return I->pre_on; }
size_t GsHw::pack_preload_count() const { return I->pre.empty() ? 0 : I->pre.begin()->second.size(); }
void GsHw::set_gs21(uint32_t flags) {   // 2.1
  if ((flags & precompile::kGs21Shader) && !I->wgsl21) {   // built with 2.0's texts: the behaviours that need the 2.1 texts cannot run
    std::fprintf(stderr, "[gscore] 2.1 behaviours %#x need the 2.1 shader texts, but this renderer was built with 2.0's (GsRenderer's gs21 at construction): they stay off\n", unsigned(flags & precompile::kGs21Shader));
    flags &= uint32_t(~precompile::kGs21Shader);
  }
  if (flags != I->gs21) std::fprintf(stderr, "[gscore] 2.1 behaviours (the game's choice: gs_precompile.hpp kGameGs21): merge circuit %d, display buffer at another scale %d, shuffles %d, index reads of a colour target %d, split target writes %d, guest readbacks inside a target %d, HD keys by palette colours %d, submit thread %d (mode %d)\n",
                                     int((flags & precompile::kGs21Merge) != 0), int((flags & precompile::kGs21AnyScale) != 0), int((flags & precompile::kGs21Shuffle) != 0), int((flags & precompile::kGs21IndexRead) != 0), int((flags & precompile::kGs21WriteSplit) != 0), int((flags & precompile::kGs21ReadInside) != 0), int((flags & precompile::kGs21KeyColours) != 0),
                                     int((flags & precompile::kGs21SubmitThread) != 0), I->sub_mode);
  I->gs21 = flags;   // (kGs21SubmitThread itself is fixed at construction: sub_mode)
}
// 2.1 (kGs21SubmitThread): the submit thread. Only for a device with Dawn's device lock (ImplicitDeviceSynchronization), the condition the creation
// pool uses too; GSCORE_SUBMIT_INLINE=1 (dev) keeps replaying on the renderer thread. Whatever was recorded before runs first.
void GsHw::set_submit_exec(const GsSubmitExec& exec) {
  if (!I->sub_on) return;
  const char* il = NIMBUS_DEVENV("GSCORE_SUBMIT_INLINE");
  if (exec.enqueue && il && il[0] == '1') { std::fprintf(stderr, "[gscore] submit thread: GSCORE_SUBMIT_INLINE=1 (dev): packets are replayed on the renderer thread\n"); return; }
  if (exec.enqueue && !I->dev.HasFeature(wgpu::FeatureName::ImplicitDeviceSynchronization)) { std::fprintf(stderr, "[gscore] submit thread: the device has no ImplicitDeviceSynchronization: packets are replayed on the renderer thread\n"); return; }
  I->sub_drain();
  I->sub_exec = exec;
  if (exec.enqueue) std::fprintf(stderr, "[gscore] submit thread: the GPU work is replayed and submitted on the given thread (the live renderer: aurora's render worker)\n");
}
void GsHw::drain() { I->sub_drain(); }
GsHw::~GsHw() = default;
void GsHw::configure(unsigned scale, bool exact, unsigned tier, GsTextureResolver r, void* user, StencilRule rule) {
  if (rule != I->stencil_rule) {
    if (I->stencil_rule != StencilRule::Unset) { I->end_pass(); I->sv_valid = false; I->sv_stale = false; }   // another rule mid-session (tools): the tracked stencil is not carried over
    I->stencil_rule = rule; I->date_live_on = rule == StencilRule::Live || rule == StencilRule::LiveBuffer; I->date_buf = rule == StencilRule::LiveBuffer;
    if (rule != StencilRule::Unset && nimbus::diagnostics::verbose) std::fprintf(stderr, "[gscore] stencil rule: %s\n", stencil_rule_name(rule));
  }
  scale = std::clamp(scale, 1u, 8u);
  while (scale > 1 && 2048u * scale > I->max_dim) { scale--; I->st.scale_clamped++; }
  I->want_scale = scale; I->exact = exact; I->tier = tier;
  if (r != I->resolver || user != I->resolver_user) { I->hdcache.clear(); I->hd_seen.clear(); I->st.hd_unique = 0; I->bg1_clear(); }
  I->resolver = r; I->resolver_user = user;
  if (r && tier > 0) I->hd_prefetch_start();
}
unsigned GsHw::scale() const { return I->scale; }
bool GsHw::render(const NimbusGsFrameHeader* f, size_t bytes) { return I->render(f, bytes); }
bool GsHw::check_uploads(const NimbusGsFrameHeader* f, size_t bytes, std::string* why) const { return I->check_uploads(f, bytes, why); }
#ifdef NIMBUS_FINAL_RELEASE
bool GsHw::present(bool blank, wgpu::Texture* out, unsigned* w, unsigned* h) { return I->present(blank, out, w, h); }
#else
bool GsHw::present(bool blank, wgpu::Texture* out, unsigned* w, unsigned* h) { const auto pT = std::chrono::steady_clock::now(); const bool r = I->present(blank, out, w, h); I->st.ms_present += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - pT).count(); return r; }
#endif
bool GsHw::take_readback(std::vector<uint8_t>* out, uint64_t* seq, uint64_t* key) { if (!I->sub_on) I->inst.ProcessEvents(); I->rb_collect(); if (!I->rb_have) return false; I->rb_have = false; out->swap(I->rb_out); *seq = I->rb_seq_out; *key = I->rb_key_out; return true; }   // 2.1: with kGs21SubmitThread the grabs' callbacks are delivered by the submit thread's ProcessEvents
void GsHw::submit() { const bool pe = I->gp.end_frame(I->enc); I->flush(); if (pe) I->gp.after_submit(); }
const GsHwStats& GsHw::stats() const { return I->st; }
const GsStats& GsHw::core_stats() const { return I->cs; }
const DisplayRect& GsHw::display() const { return I->display; }
BootCaps GsHw::boot_caps() const { return I->caps; }
unsigned GsHw::boot_draw_pipelines() const { return I->boot_draw_count; }
double GsHw::boot_ms() const { return I->boot_ms; }
void GsHw::reset() {
  I->sweep_pending.live=false;
  I->end_pass(); I->sub_drain();   // 2.1: no-op without kGs21SubmitThread
  I->sv_valid = false; I->sv_stale = false; I->sv_T = I->sv_Z = nullptr; I->targets.clear(); I->tmap.clear(); I->tcache.clear(); I->hdcache.clear(); I->clear_ai_cache_impl(); I->hd_seen.clear(); I->st.hd_unique = 0; I->bg1_clear();
  I->ups.clear(); I->states.clear(); I->exts.clear(); I->trecs.clear(); I->texrecs.clear(); I->display = DisplayRect{}; I->have_disp1 = I->have_disp2 = I->have_last_target = false;
  I->pal_cur = 0; I->clut_tainted = false; I->slot_hash.fill(0); I->pal_by_hash.clear();
}

}  // namespace nimbus::gscore
