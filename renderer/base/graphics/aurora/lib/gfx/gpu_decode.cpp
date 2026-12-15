// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// GPU vertex decode: the GPU half (graphics/gxcore/include/nimbus/gxcore/gpu_decode.hpp has the block layout).
//
// submit() runs on the GPU thread while a frame is recorded: it copies the plan's decode block into the frame's
// storage upload, writes the per-dispatch parameters into the uniform upload, and records the dispatch on the current
// render pass. encode() runs on the render worker when that pass is encoded: after the frame op's staging copy (so the
// block and the vertex range are on the GPU) and before the render pass, one compute pass writes every vertex the
// pass's dispatches own into the shared vertex buffer.
#include "../../../../include/nimbus/pipeline_events.hpp"  // 2.0 GS B1: every pipeline creation is counted (pipeline_events.hpp)
#include "gpu_decode.hpp"

#include "common.hpp"
#include "../webgpu/gpu.hpp"
#include "../webgpu/gpu_prof.hpp"
#include "nimbus/gxcore/gpu_decode.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

namespace aurora::gfx::gpu_decode {
// A mapped GPU buffer the decode thread fills with one frame's raw bytes (gpu_decode.hpp). State and `used` change under
// g_arenaMutex; `cursor` belongs to the decode thread while the arena is open; `unmapped` / `ptr` to the render worker
// once it is closed.
struct Arena {
  enum class State : uint8_t { Mapping, Free, Open, Closed };
  wgpu::Buffer buffer;
  uint8_t* ptr = nullptr;  // the mapped range (Free / Open)
  uint32_t cursor = 0;     // bytes handed out to batches
  uint32_t used = 0;       // at close: the bytes the frame upload copies
  State state = State::Mapping;
  bool unmapped = false;
};
namespace {
namespace gxc = ::nimbus::gxcore;
using webgpu::g_device;
using webgpu::g_queue;

// One invocation per vertex. Words of the block: see gpu_decode.hpp. Integer components: the value times the exact
// power of two 2^-shift (built from its bit pattern, so no rounding anywhere); f32 components: the bit pattern itself;
// colours: the CPU decoder's bit-replicating widening. Output words land in the compact layout, defaults first, as
// the CPU decoder writes them.
constexpr char kShader[] = R"(
struct Params { table: u32, count: u32, total: u32, pad: u32 }
@group(0) @binding(0) var<uniform> P: Params;
@group(0) @binding(1) var<storage, read> S: array<u32>;
@group(0) @binding(2) var<storage, read_write> V: array<u32>;
@group(0) @binding(3) var<storage, read> R: array<u32>;
@group(0) @binding(4) var<storage, read> M: array<u32>;

// Raw byte addresses with bit 31 set are in R (a batch whose bytes came through a decode arena), with bit 30 in M (the
// GPU's copy of guest RAM, at the guest physical address), the rest in S.
fn rd(a: u32) -> u32 {
  if (a >= 0x80000000u) { return R[(a & 0x7FFFFFFFu) >> 2u]; }
  if (a >= 0x40000000u) { return M[(a & 0x3FFFFFFFu) >> 2u]; }
  return S[a >> 2u];
}
fn b8(a: u32) -> u32 { return (rd(a) >> ((a & 3u) * 8u)) & 0xFFu; }
fn be16(a: u32) -> u32 { return (b8(a) << 8u) | b8(a + 1u); }
fn be24(a: u32) -> u32 { return (b8(a) << 16u) | (b8(a + 1u) << 8u) | b8(a + 2u); }
fn be32(a: u32) -> u32 { return (b8(a) << 24u) | (b8(a + 1u) << 16u) | (b8(a + 2u) << 8u) | b8(a + 3u); }
fn csize(f: u32) -> u32 {
  if (f <= 1u) { return 1u; }
  if (f <= 3u) { return 2u; }
  if (f <= 7u) { return 4u; }
  return 0u;
}
fn comp(a: u32, f: u32, frac: u32, dq: bool) -> u32 {
  var w: i32;
  switch f {
    case 0u: { w = i32(b8(a)); }
    case 1u: { w = (i32(b8(a)) << 24u) >> 24u; }
    case 2u: { w = i32(be16(a)); }
    case 3u: { w = (i32(be16(a)) << 16u) >> 16u; }
    default: {
      if (f < 8u) { return be32(a); }
      return 0u;
    }
  }
  var sh = frac & 31u;
  if (f < 2u && !dq) { sh = 0u; }
  let scale = bitcast<f32>((127u - sh) << 23u);
  return bitcast<u32>(f32(w) * scale);
}
fn x4(v: u32) -> u32 { return (v & 15u) * 17u; }
fn x5(v: u32) -> u32 { return ((v & 31u) << 3u) | ((v & 31u) >> 2u); }
fn x6(v: u32) -> u32 { return ((v & 63u) << 2u) | ((v & 63u) >> 4u); }
fn color(a: u32, f: u32) -> u32 {
  var r = 255u; var g = 255u; var b = 255u; var al = 255u;
  if (f == 0u) {
    let c = be16(a); r = x5(c >> 11u); g = x6(c >> 5u); b = x5(c);
  } else if (f == 3u) {
    let c = be16(a); r = x4(c >> 12u); g = x4(c >> 8u); b = x4(c >> 4u); al = x4(c);
  } else if (f == 4u) {
    let c = be24(a); r = x6(c >> 18u); g = x6(c >> 12u); b = x6(c >> 6u); al = x6(c);
  } else if (f == 1u || f == 2u || f == 5u) {
    r = b8(a); g = b8(a + 1u); b = b8(a + 2u);
    if (f == 5u) { al = b8(a + 3u); }
  }
  return r | (g << 8u) | (b << 16u) | (al << 24u);
}

@compute @workgroup_size(64)
fn main(@builtin(global_invocation_id) gid: vec3u, @builtin(num_workgroups) nwg: vec3u) {
  // One dispatch per batch: the table (4 words per plan: first vertex ordinal, block word, output word, vertex count)
  // finds the plan block that owns this vertex ordinal.
  let g0 = gid.y * nwg.x * 64u + gid.x;
  if (g0 >= P.total) { return; }
  var tlo = 0u;
  var thi = P.count;
  while (thi - tlo > 1u) {
    let tmid = (tlo + thi) / 2u;
    if (S[P.table + tmid * 4u] <= g0) { tlo = tmid; } else { thi = tmid; }
  }
  let T = P.table + tlo * 4u;
  let g = g0 - S[T];
  let B = S[T + 1u];
  let out_base = S[T + 2u];
  let job_count = S[B];
  let jobs = B + S[B + 2u];
  let formats = B + S[B + 3u];
  let arrays = B + S[B + 4u];
  let r5 = S[B + 5u];  // raw: words after the block start, or (bit 31) a byte address in R
  let raw = select((B + r5) * 4u, r5, r5 >= 0x80000000u);
  let stride_words = S[B + 7u] / 4u;
  // the job whose GPU ordinal range holds g
  var lo = 0u;
  var hi = job_count;
  while (hi - lo > 1u) {
    let mid = (lo + hi) / 2u;
    if (S[jobs + mid * 8u] <= g) { lo = mid; } else { hi = mid; }
  }
  let J = jobs + lo * 8u;
  let v = g - S[J];
  let fmt = formats + S[J + 2u] * 148u;
  let aset = arrays + S[J + 3u] * 64u;
  let vs = S[J + 7u] & 0x3FFFFFFFu;
  let dq = (S[J + 7u] >> 31u) != 0u;
  // the stream: in the raw area, or (bit 30) in guest RAM's GPU copy at a guest address (a display list's draw)
  var vbase = raw + S[J + 4u] + v * vs;
  if ((S[J + 7u] & 0x40000000u) != 0u) { vbase = 0x40000000u | (S[J + 4u] + v * vs); }
  let ow = out_base + (S[J + 6u] + v) * stride_words;
  for (var k = 0u; k < stride_words; k++) { V[ow + k] = 0u; }
  V[ow + 3u] = S[J + 5u];
  let tmo = S[fmt + 1u];
  var tm0 = 0u;
  var tm1 = 0u;
  let n = S[fmt];
  for (var i = 0u; i < n; i++) {
    let e = fmt + 4u + i * 6u;
    let w0 = S[e]; let w1 = S[e + 1u]; let w2 = S[e + 2u];
    let kind = w0 & 0xFFu;
    let attr = (w0 >> 8u) & 0xFFu;
    let vt = (w0 >> 16u) & 0xFFu;
    let cf = w0 >> 24u;
    let cnt = w1 & 0xFFu;
    let frac = (w1 >> 8u) & 0xFFu;
    let slot = (w1 >> 16u) & 0xFFu;
    let sa = vbase + (w2 >> 16u);
    if (kind == 0u) { V[ow + 3u] = b8(sa); continue; }
    if (kind == 1u) {
      if (slot < 8u) {
        let sh = (slot % 4u) * 8u;
        let byte = b8(sa) << sh;
        if (slot < 4u) { tm0 = (tm0 & ~(0xFFu << sh)) | byte; } else { tm1 = (tm1 & ~(0xFFu << sh)) | byte; }
      }
      continue;
    }
    var el = sa;
    if (vt != 1u) {
      var idx = b8(sa);
      if (vt != 2u) { idx = be16(sa); }
      let A = aset + attr * 4u;
      if ((S[A + 3u] & 0x80000000u) != 0u) {  // the array in guest RAM's GPU copy: element 0's guest address
        el = 0x40000000u | (S[A] + idx * S[A + 1u]);
      } else {
        el = raw + S[A] + (idx - S[A + 2u]) * S[A + 1u];
      }
    }
    let sz = csize(cf);
    if (kind == 2u) {
      let m = min(cnt, 3u);
      for (var c = 0u; c < m; c++) { V[ow + c] = comp(el + c * sz, cf, frac, dq); }
      if (m == 2u) { V[ow + 2u] = 0u; }
    } else if (kind == 4u) {
      let o = S[e + 3u] & 0xFFFFu;
      if (o != 0xFFFFu) { V[ow + o / 4u] = color(el, cf); }
    } else if (kind == 5u) {
      let o = S[e + 3u] & 0xFFFFu;
      if (o != 0xFFFFu) {
        V[ow + o / 4u] = comp(el, cf, frac, dq);
        var t = 0u;
        if (cnt >= 2u) { t = comp(el + sz, cf, frac, dq); }
        V[ow + o / 4u + 1u] = t;
      }
    } else if (kind == 3u) {
      for (var p = 0u; p < 3u; p++) {
        let w = S[e + 3u + p];
        let o = w & 0xFFFFu;
        if (o != 0xFFFFu) {
          let src = el + (w >> 16u) * sz;
          for (var c = 0u; c < 3u; c++) { V[ow + o / 4u + c] = comp(src + c * sz, cf, frac, true); }
        }
      }
    }
  }
  if (tmo != 0xFFFFFFFFu) { V[ow + tmo / 4u] = tm0; V[ow + tmo / 4u + 1u] = tm1; }
}
)";
static_assert(gxc::kGpuFormatWords == 148u && gxc::kGpuJobWords == 8u && gxc::kGpuArraySetWords == 64u &&
              gxc::kGpuEntryWords == 6u, "the shader's block constants");

struct Params {
  uint32_t table, count, total, pad;
};

// GPU index generation: one invocation per 32-bit word of the shared Uint16 index buffer (two indices). Each index
// position is looked up in the dispatch's plan table (4 words per plan: first index in the buffer, index count, block
// word, vertex bias), then in that plan block's index jobs (gxcore gpu_decode.hpp: first plan index, count, first
// vertex | primitive << 16 | flat << 24, vertex count), and gets the triangle-list index write_topology_indices and the
// flat rotation of materialize_deferred_indices would have written (gxcore plan.cpp gpu_index_value is the CPU copy),
// plus the bias of a merged draw (merge_draw_command). A position no job owns keeps the CPU's index: an invocation
// owns its whole word, so a draw merged at an odd position races with nothing.
constexpr char kIndexShader[] = R"(
struct Params { table: u32, count: u32, total: u32, first: u32 }
@group(0) @binding(0) var<uniform> P: Params;
@group(0) @binding(1) var<storage, read> S: array<u32>;
@group(0) @binding(2) var<storage, read_write> I: array<u32>;

const NONE: u32 = 0x10000u;

fn index_at(p: u32) -> u32 {
  if (P.count == 0u || p < S[P.table]) { return NONE; }
  var lo = 0u;
  var hi = P.count;
  while (hi - lo > 1u) {
    let mid = (lo + hi) / 2u;
    if (S[P.table + mid * 4u] <= p) { lo = mid; } else { hi = mid; }
  }
  let E = P.table + lo * 4u;
  if (p - S[E] >= S[E + 1u]) { return NONE; }
  let local = p - S[E];
  let B = S[E + 2u];
  let nj = S[B + 8u];
  let jobs = B + S[B + 9u];
  if (nj == 0u || local < S[jobs]) { return NONE; }
  var jlo = 0u;
  var jhi = nj;
  while (jhi - jlo > 1u) {
    let mid = (jlo + jhi) / 2u;
    if (S[jobs + mid * 4u] <= local) { jlo = mid; } else { jhi = mid; }
  }
  let J = jobs + jlo * 4u;
  let k = local - S[J];
  let count = S[J + 1u];
  if (k >= count) { return NONE; }
  let w2 = S[J + 2u];
  let first = w2 & 0xFFFFu;
  let prim = (w2 >> 16u) & 0xFFu;
  let n = S[J + 3u];
  var q = k;
  if (((w2 >> 24u) & 1u) != 0u) {  // flat: a complete triangle's corner c takes corner (c + 2) % 3
    let b = k - k % 3u;
    if (b + 2u < count) { q = b + (k % 3u + 2u) % 3u; }
  }
  var v = q;
  if (prim == 0x80u) {
    v = 4u * (q / 6u) + ((0x032210u >> (4u * (q % 6u))) & 0xFu);
  } else if (prim != 0x90u && n >= 3u) {
    let t = q / 3u;
    let c = q % 3u;
    if (prim == 0x98u) {
      let odd = (t & 1u) != 0u;
      if (c == 0u) { v = select(t, t + 1u, odd); } else if (c == 1u) { v = select(t + 1u, t, odd); } else { v = t + 2u; }
    } else if (c == 0u) {
      v = 0u;
    } else {
      v = t + c;
    }
  }
  return (((first + v) & 0xFFFFu) + S[E + 3u]) & 0xFFFFu;
}

@compute @workgroup_size(64)
fn main(@builtin(global_invocation_id) gid: vec3u, @builtin(num_workgroups) nwg: vec3u) {
  let g = gid.y * nwg.x * 64u + gid.x;
  if (g >= P.total) { return; }
  let w = P.first + g;
  if (w >= arrayLength(&I)) { return; }  // a retired (smaller) buffer: only the words it holds
  let a = index_at(2u * w);
  let b = index_at(2u * w + 1u);
  if (a == NONE && b == NONE) { return; }
  var word = 0u;
  if (a == NONE || b == NONE) { word = I[w]; }
  if (a != NONE) { word = (word & 0xFFFF0000u) | a; }
  if (b != NONE) { word = (word & 0x0000FFFFu) | (b << 16u); }
  I[w] = word;
}
)";

std::optional<std::once_flag> g_once{std::in_place};
wgpu::ComputePipeline g_pipeline;
wgpu::BindGroupLayout g_layout;
wgpu::BindGroup g_bindGroup;
WGPUBuffer g_bound[5]{};
// GPU index generation (kIndexShader): its pipeline and bind group (uniform, storage, the index buffer).
std::optional<std::once_flag> g_indexOnce{std::in_place};
wgpu::ComputePipeline g_indexPipeline;
wgpu::BindGroupLayout g_indexLayout;
wgpu::BindGroup g_indexBindGroup;
WGPUBuffer g_indexBound[3]{};
// The GPU's copy of guest RAM (binding 4; gxcore gpu_mirror_*): made at its first update, a 256-byte stub before.
wgpu::Buffer g_mirrorBuffer, g_mirrorStub;

// ---- decode arenas (gpu_decode.hpp) ----
constexpr uint32_t kArenaBytes = 4u << 20;     // one arena; a heavy frame's raw bytes are ~1.6 MB
constexpr uint32_t kArenaMargin = 256u << 10;  // a new batch takes a fresh arena below this much room
constexpr uint32_t kFrameSlots = 6;            // arenas one frame can use (the raw buffer holds this many)
constexpr uint32_t kFirstArenas = 4, kMaxArenas = 16;
// Lock order: Dawn's device lock, then g_arenaMutex - never the other way round. Map callbacks run under Dawn's lock
// and take this one, so nothing may call into Dawn while holding it (that deadlocked the GPU thread's CreateBuffer
// against a map callback on the render worker).
std::mutex g_arenaMutex;                     // arena states, the open arena, the pool
std::vector<std::shared_ptr<Arena>> g_arenas;  // every arena: the pool's reference
std::shared_ptr<Arena> g_openArena;          // the decode thread's current one
std::atomic<uint32_t> g_arenaCount{0};
std::atomic<bool> g_arenaAllowed{false}, g_arenaStarved{false}, g_rawReady{false};
std::atomic<std::thread::id> g_arenaThread{};  // the decode thread (arena_set_allowed): the only one that attaches
wgpu::Buffer g_rawBuffer;
// SAGAS_DECODE_ARENA=1 turns arenas on (default off: on the 5825U / Vega 8 the arena is uncached write-combined memory,
// and the decode thread - on the token-ack path - writing it cost 4% fps at 1x although the GPU thread got 8% faster).
bool arena_on() {
  static const bool on = [] {
    const char* e = std::getenv("SAGAS_DECODE_ARENA");
    return e != nullptr && e[0] == '1' && upload_once_enabled() && !gxc::gpu_decode_verify();
  }();
  return on && g_arenaAllowed.load(std::memory_order_acquire);
}
// GPU thread (submit): the first arenas, and one more whenever the decode thread found none free.
void arena_maintain() {
  const uint32_t n = g_arenaCount.load(std::memory_order_relaxed);
  if (n >= kFirstArenas && (n >= kMaxArenas || !g_arenaStarved.load(std::memory_order_relaxed))) return;
  if (!arena_on()) return;
  // only this thread adds arenas: create them outside the lock, then publish them
  const uint32_t want = std::min(n < kFirstArenas ? kFirstArenas : n + 1u, kMaxArenas);
  g_arenaStarved.store(false, std::memory_order_relaxed);
  std::vector<std::shared_ptr<Arena>> made;
  for (uint32_t i = n; i < want; ++i) {
    const wgpu::BufferDescriptor d{.label = "GPU decode arena",
                                   .usage = wgpu::BufferUsage::MapWrite | wgpu::BufferUsage::CopySrc,
                                   .size = kArenaBytes, .mappedAtCreation = true};
    auto a = std::make_shared<Arena>();
    a->buffer = g_device.CreateBuffer(&d);
    a->ptr = a->buffer ? static_cast<uint8_t*>(a->buffer.GetMappedRange(0, kArenaBytes)) : nullptr;
    if (a->ptr == nullptr) break;
    a->state = Arena::State::Free;
    made.push_back(std::move(a));
  }
  std::lock_guard lock(g_arenaMutex);
  for (auto& a : made) g_arenas.push_back(std::move(a));
  g_arenaCount.store(static_cast<uint32_t>(g_arenas.size()), std::memory_order_relaxed);
}
// Counters, printed every 2 s by the render worker while arenas are in use. One cache line per writing thread, plain
// relaxed stores (a locked add on a line the other threads write cost the GPU thread more than the copy it saves).
struct alignas(64) Counter {
  std::atomic<uint64_t> v{0};
  void bump(uint64_t n = 1) { v.store(v.load(std::memory_order_relaxed) + n, std::memory_order_relaxed); }
};
struct ArenaStats {
  Counter batches, fallbacks;            // GPU thread
  Counter spills;                        // decode thread
  Counter open_at_upload, uploads, bytes;  // render worker
} g_arenaStats;
void arena_stats_tick() {
  static auto since = std::chrono::steady_clock::now();
  static uint64_t last[6]{};
  const auto now = std::chrono::steady_clock::now();
  if (now - since < std::chrono::seconds(2)) return;
  const double secs = std::chrono::duration<double>(now - since).count();
  since = now;
  const Counter* c[6] = {&g_arenaStats.batches, &g_arenaStats.fallbacks, &g_arenaStats.spills,
                         &g_arenaStats.open_at_upload, &g_arenaStats.uploads, &g_arenaStats.bytes};
  unsigned long long d[6];
  for (int i = 0; i < 6; ++i) {
    const uint64_t v = c[i]->v.load(std::memory_order_relaxed);
    d[i] = v - last[i];
    last[i] = v;
  }
  const auto b = d[0], f = d[1], s = d[2], o = d[3], u = d[4], by = d[5];
  if (b + f + s + o == 0u) return;
  std::fprintf(stderr, "[gpu-decode] arenas %.1fs: %llu batches in arenas, %llu copied out (no slot), %llu spilled, "
               "%llu arena uploads (%.1f MB), %llu open at an upload (skipped); %u arenas\n",
               secs, b, f, s, u, by / 1048576.0, o, g_arenaCount.load(std::memory_order_relaxed));
}
void arena_close_locked() {
  if (!g_openArena) return;
  g_openArena->used = g_openArena->cursor;
  g_openArena->state = Arena::State::Closed;
  g_openArena.reset();
}

void create_pipeline() {
  const wgpu::ShaderSourceWGSL wgsl{{.code = kShader}};
  const wgpu::ShaderModuleDescriptor md{.nextInChain = &wgsl, .label = "GPU vertex decode"};
  const auto module = nimbus::pipes::timed_module(nimbus::pipes::kPost, "gpu-decode", [&] { return g_device.CreateShaderModule(&md); });
  const wgpu::BindGroupLayoutEntry entries[5] = {
      {.binding = 0, .visibility = wgpu::ShaderStage::Compute,
       .buffer = {.type = wgpu::BufferBindingType::Uniform, .hasDynamicOffset = true, .minBindingSize = sizeof(Params)}},
      {.binding = 1, .visibility = wgpu::ShaderStage::Compute,
       .buffer = {.type = wgpu::BufferBindingType::ReadOnlyStorage}},
      {.binding = 2, .visibility = wgpu::ShaderStage::Compute, .buffer = {.type = wgpu::BufferBindingType::Storage}},
      {.binding = 3, .visibility = wgpu::ShaderStage::Compute,
       .buffer = {.type = wgpu::BufferBindingType::ReadOnlyStorage}},
      {.binding = 4, .visibility = wgpu::ShaderStage::Compute,
       .buffer = {.type = wgpu::BufferBindingType::ReadOnlyStorage}},
  };
  const wgpu::BindGroupLayoutDescriptor ld{.label = "GPU vertex decode", .entryCount = 5, .entries = entries};
  g_layout = g_device.CreateBindGroupLayout(&ld);
  const wgpu::PipelineLayoutDescriptor pd{.label = "GPU vertex decode", .bindGroupLayoutCount = 1,
                                          .bindGroupLayouts = &g_layout};
  const auto pl = g_device.CreatePipelineLayout(&pd);
  const wgpu::ComputePipelineDescriptor cd{.label = "GPU vertex decode", .layout = pl,
                                           .compute = {.module = module, .entryPoint = "main"}};
  g_pipeline = nimbus::pipes::timed(nimbus::pipes::kPost, "vtx-decode", nullptr, 0, [&] { return g_device.CreateComputePipeline(&cd); });
  // The arenas' raw buffer (binding 3): kFrameSlots arenas per frame, or a stub when arenas are off.
  const uint64_t rawSize = arena_on() ? uint64_t(kFrameSlots) * kArenaBytes : 256u;
  const wgpu::BufferDescriptor rd{.label = "GPU decode raw (arenas)",
                                  .usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst, .size = rawSize};
  g_rawBuffer = g_device.CreateBuffer(&rd);
  g_rawReady.store(rawSize > 256u, std::memory_order_release);
  const wgpu::BufferDescriptor sd{.label = "GPU copy of guest RAM (stub)",
                                  .usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst, .size = 256u};
  g_mirrorStub = g_device.CreateBuffer(&sd);
}

void create_index_pipeline() {
  const wgpu::ShaderSourceWGSL wgsl{{.code = kIndexShader}};
  const wgpu::ShaderModuleDescriptor md{.nextInChain = &wgsl, .label = "GPU index generation"};
  const auto module = nimbus::pipes::timed_module(nimbus::pipes::kPost, "gpu-decode", [&] { return g_device.CreateShaderModule(&md); });
  const wgpu::BindGroupLayoutEntry entries[3] = {
      {.binding = 0, .visibility = wgpu::ShaderStage::Compute,
       .buffer = {.type = wgpu::BufferBindingType::Uniform, .hasDynamicOffset = true, .minBindingSize = sizeof(Params)}},
      {.binding = 1, .visibility = wgpu::ShaderStage::Compute,
       .buffer = {.type = wgpu::BufferBindingType::ReadOnlyStorage}},
      {.binding = 2, .visibility = wgpu::ShaderStage::Compute, .buffer = {.type = wgpu::BufferBindingType::Storage}},
  };
  const wgpu::BindGroupLayoutDescriptor ld{.label = "GPU index generation", .entryCount = 3, .entries = entries};
  g_indexLayout = g_device.CreateBindGroupLayout(&ld);
  const wgpu::PipelineLayoutDescriptor pd{.label = "GPU index generation", .bindGroupLayoutCount = 1,
                                          .bindGroupLayouts = &g_indexLayout};
  const auto pl = g_device.CreatePipelineLayout(&pd);
  const wgpu::ComputePipelineDescriptor cd{.label = "GPU index generation", .layout = pl,
                                           .compute = {.module = module, .entryPoint = "main"}};
  g_indexPipeline = nimbus::pipes::timed(nimbus::pipes::kPost, "idx-gen", nullptr, 0, [&] { return g_device.CreateComputePipeline(&cd); });
}

const wgpu::BindGroup& index_bind_group(const Dispatch& d) {
  const wgpu::Buffer& u = d.uniform ? d.uniform : g_uniformBuffer;
  const wgpu::Buffer& st = d.storage ? d.storage : g_storageBuffer;
  const wgpu::Buffer& ix = d.index ? d.index : g_indexBuffer;
  const WGPUBuffer now[3] = {u.Get(), st.Get(), ix.Get()};
  if (!g_indexBindGroup || std::memcmp(now, g_indexBound, sizeof now) != 0) {
    const wgpu::BindGroupEntry entries[3] = {
        {.binding = 0, .buffer = u, .offset = 0, .size = sizeof(Params)},
        {.binding = 1, .buffer = st, .offset = 0, .size = wgpu::kWholeSize},
        {.binding = 2, .buffer = ix, .offset = 0, .size = wgpu::kWholeSize},
    };
    const wgpu::BindGroupDescriptor bd{.label = "GPU index generation", .layout = g_indexLayout, .entryCount = 3,
                                       .entries = entries};
    g_indexBindGroup = g_device.CreateBindGroup(&bd);
    std::memcpy(g_indexBound, now, sizeof now);
  }
  return g_indexBindGroup;
}

// The shared buffers may be re-created when they grow: rebuild the bind group whenever one of them changed.
const wgpu::BindGroup& bind_group(const Dispatch& d) {
  const wgpu::Buffer& u = d.uniform ? d.uniform : g_uniformBuffer;
  const wgpu::Buffer& st = d.storage ? d.storage : g_storageBuffer;
  const wgpu::Buffer& v = d.vertex ? d.vertex : g_vertexBuffer;
  const wgpu::Buffer& m = g_mirrorBuffer ? g_mirrorBuffer : g_mirrorStub;
  const WGPUBuffer now[5] = {u.Get(), st.Get(), v.Get(), g_rawBuffer.Get(), m.Get()};
  if (!g_bindGroup || std::memcmp(now, g_bound, sizeof now) != 0) {
    const wgpu::BindGroupEntry entries[5] = {
        {.binding = 0, .buffer = u, .offset = 0, .size = sizeof(Params)},
        {.binding = 1, .buffer = st, .offset = 0, .size = wgpu::kWholeSize},
        {.binding = 2, .buffer = v, .offset = 0, .size = wgpu::kWholeSize},
        {.binding = 3, .buffer = g_rawBuffer, .offset = 0, .size = wgpu::kWholeSize},
        {.binding = 4, .buffer = m, .offset = 0, .size = wgpu::kWholeSize},
    };
    const wgpu::BindGroupDescriptor bd{.label = "GPU vertex decode", .layout = g_layout, .entryCount = 5,
                                       .entries = entries};
    g_bindGroup = g_device.CreateBindGroup(&bd);
    std::memcpy(g_bound, now, sizeof now);
  }
  return g_bindGroup;
}
}  // namespace

uint32_t submit(const gxc::GpuDecodeBatch& b, uint32_t vertexByteOffset) {
  if (b.empty() || b.vertex_count == 0u) return UINT32_MAX;
  arena_maintain();
  // Raw bytes in a decode arena: the block only points at them (R space, after the frame upload's arena copy).
  uint32_t rawAddress = 0;
  const uint8_t* rawSrc = b.raw.data();
  if (b.ext != nullptr && b.arena) {
    rawSrc = b.ext;
    const Arena* arena = static_cast<const Arena*>(b.arena.get());
    const uint32_t slot = g_rawReady.load(std::memory_order_acquire) ? register_decode_arena(b.arena, kFrameSlots) : UINT32_MAX;
    if (slot != UINT32_MAX) {
      rawAddress = 0x80000000u | (slot * kArenaBytes + b.ext_offset);
      g_arenaStats.batches.bump();
    } else {
      g_arenaStats.fallbacks.bump();
      // no slot (the frame has kFrameSlots arenas, or the raw buffer is not up yet): take the bytes out of the arena
      // under its lock (a frame upload may be unmapping it) and copy them into the block as a vector batch would
      static thread_local std::vector<uint8_t> bytes;
      std::lock_guard lock(g_arenaMutex);
      if (arena->unmapped) {
        static bool once = (std::fprintf(stderr, "[gpu-decode] arena batch past its upload; vertices skipped\n"), true);
        (void)once;
        return UINT32_MAX;
      }
      bytes.assign(b.ext, b.ext + b.ext_size);
      rawSrc = bytes.data();
    }
  }
  // Header (gxcore gpu_decode.hpp) plus [8] index job count, [9] index jobs word offset (GPU index generation: the
  // index pass reads them; the vertex pass ignores both).
  constexpr uint32_t H = 10u;
  const uint32_t J = static_cast<uint32_t>(b.jobs.size()), F = static_cast<uint32_t>(b.formats.size()),
                 A = static_cast<uint32_t>(b.arrays.size()), X = static_cast<uint32_t>(b.index_jobs.size()),
                 R = rawAddress != 0u ? 0u : static_cast<uint32_t>((b.raw_size() + 3u) / 4u);
  const uint32_t words = H + J + F + A + X + R;
  uint8_t* dst = nullptr;
  const Range block = reserve_storage_raw(size_t(words) * 4u, &dst);
  auto* w = reinterpret_cast<uint32_t*>(dst);
  w[0] = J / gxc::kGpuJobWords;
  w[1] = F / gxc::kGpuFormatWords;
  w[2] = H;
  w[3] = H + J;
  w[4] = H + J + F;
  w[5] = rawAddress != 0u ? rawAddress : H + J + F + A + X;
  w[6] = b.vertex_count;
  w[7] = b.stride;
  w[8] = X / gxc::kGpuIndexJobWords;
  w[9] = H + J + F + A;
  std::memcpy(w + H, b.jobs.data(), size_t(J) * 4u);
  std::memcpy(w + H + J, b.formats.data(), size_t(F) * 4u);
  std::memcpy(w + H + J + F, b.arrays.data(), size_t(A) * 4u);
  std::memcpy(w + H + J + F + A, b.index_jobs.data(), size_t(X) * 4u);
  if (R != 0u) {
    w[words - 1u] = 0u;  // the raw tail's padding bytes
    std::memcpy(w + H + J + F + A + X, rawSrc, b.raw_size());
  }
  add_gpu_decode(block.offset / 4u, vertexByteOffset / 4u, b.vertex_count);
  return block.offset / 4u;
}

// Render worker, at a frame's upload (before its decodes): the guest RAM pages the decode thread staged at the
// presents this frame's batches were decoded after (gxcore gpu_mirror_take), written into the GPU copy. The queue
// orders them after the previous frame's work and before this frame's.
void mirror_upload(uint32_t seq) {
  if (!gxc::gpu_mirror_on() && !g_mirrorBuffer) return;
  static thread_local std::vector<gxc::MirrorUpdate> updates;
  updates.clear();
  gxc::gpu_mirror_take(seq, updates);
  if (updates.empty()) return;
  if (!g_mirrorBuffer) {
    const uint64_t size = (uint64_t(gxc::gpu_mirror_size()) + 255u) & ~uint64_t(255);
    const wgpu::BufferDescriptor d{.label = "GPU copy of guest RAM",
                                   .usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst, .size = size};
    g_mirrorBuffer = g_device.CreateBuffer(&d);
  }
  for (const auto& u : updates) {
    size_t at = 0;
    for (size_t i = 0; i + 1 < u.runs.size(); i += 2) {
      const size_t bytes = size_t(u.runs[i + 1]) * 4096u;
      g_queue.WriteBuffer(g_mirrorBuffer, uint64_t(u.runs[i]) * 4096u, u.bytes.data() + at, bytes);
      at += bytes;
    }
  }
}

void arena_set_allowed(bool allowed) {
  g_arenaThread.store(std::this_thread::get_id(), std::memory_order_relaxed);
  g_arenaAllowed.store(allowed, std::memory_order_release);
  gxc::gpu_decode_set_arena_hooks({.attach = &arena_attach, .done = &arena_batch_done});
}

bool arena_attach(gxc::GpuDecodeBatch& b) {
  if (!arena_on() || std::this_thread::get_id() != g_arenaThread.load(std::memory_order_relaxed)) return false;
  std::lock_guard lock(g_arenaMutex);
  if (g_openArena && kArenaBytes - g_openArena->cursor < kArenaMargin) arena_close_locked();
  if (!g_openArena) {
    for (auto& a : g_arenas)
      if (a->state == Arena::State::Free) {
        a->state = Arena::State::Open;
        a->cursor = a->used = 0;
        g_openArena = a;
        break;
      }
    if (!g_openArena) {
      g_arenaStarved.store(true, std::memory_order_relaxed);
      return false;
    }
  }
  Arena& a = *g_openArena;
  b.ext = a.ptr + a.cursor;
  b.ext_size = 0;
  b.ext_cap = kArenaBytes - a.cursor;
  b.ext_offset = a.cursor;
  b.arena = g_openArena;
  return true;
}

void arena_batch_done(gxc::GpuDecodeBatch& b) {
  if (!b.arena) return;
  if (b.ext == nullptr) {  // spilled to its vector: the region it had stays unused
    b.arena.reset();
    g_arenaStats.spills.bump();
    return;
  }
  auto* a = static_cast<Arena*>(b.arena.get());
  const size_t pad = (4u - (b.ext_size & 3u)) & 3u;
  if (pad != 0u && b.ext_size + pad <= b.ext_cap) std::memset(b.ext + b.ext_size, 0, pad);
  std::lock_guard lock(g_arenaMutex);
  if (a->state == Arena::State::Open) a->cursor = static_cast<uint32_t>(b.ext_offset + b.ext_size + pad);
}

void arena_close() {
  std::lock_guard lock(g_arenaMutex);
  arena_close_locked();
}

void arena_upload(const wgpu::CommandEncoder& cmd, const ArenaList& list) {
  arena_stats_tick();
  const webgpu::gpu_prof::Zone zone{cmd, "GPU decode arena upload"};  // SAGAS_GPU_PROF: the uploads count as GPU time too
  for (const auto& [ref, slot] : list) {
    Arena* a = static_cast<Arena*>(ref.get());
    uint32_t used = 0;
    bool unmap = false;
    {
      std::lock_guard lock(g_arenaMutex);
      if (a->state != Arena::State::Closed) {  // still being written (only an end of frame without a present)
        g_arenaStats.open_at_upload.bump();
        continue;
      }
      used = a->used;
      if (!a->unmapped) {  // marked first: the GPU thread's fallback reads the mapping only while it is not
        a->unmapped = true;
        a->ptr = nullptr;
        unmap = true;
      }
    }
    if (unmap) a->buffer.Unmap();
    g_arenaStats.uploads.bump();
    g_arenaStats.bytes.bump(used);
    if (used != 0u)
      cmd.CopyBufferToBuffer(a->buffer, 0, g_rawBuffer, uint64_t(slot) * kArenaBytes, (uint64_t(used) + 3u) & ~uint64_t(3));
  }
}

void arena_recycle() {
  std::vector<std::shared_ptr<Arena>> remap;
  {
    std::lock_guard lock(g_arenaMutex);
    for (auto& a : g_arenas) {
      if (a->state != Arena::State::Closed || a.use_count() != 1) continue;  // a batch or a frame still holds it
      if (!a->unmapped) {  // its frame never uploaded it (its batches were skipped): still mapped, reuse as is
        a->cursor = a->used = 0;
        a->state = Arena::State::Free;
        continue;
      }
      a->state = Arena::State::Mapping;
      remap.push_back(a);
    }
  }
  for (auto& a : remap) {
    // The map completes once the GPU work that reads the arena (its frame upload's copy) is done.
    a->buffer.MapAsync(wgpu::MapMode::Write, 0, kArenaBytes, wgpu::CallbackMode::AllowSpontaneous,
                       [a](wgpu::MapAsyncStatus status, wgpu::StringView) {
                         auto* ptr = status == wgpu::MapAsyncStatus::Success
                                         ? static_cast<uint8_t*>(a->buffer.GetMappedRange(0, kArenaBytes))
                                         : nullptr;  // (Dawn call before the lock)
                         std::lock_guard lock(g_arenaMutex);
                         if (ptr == nullptr) {
                           a->state = Arena::State::Closed;  // tried again at the next frame
                           return;
                         }
                         a->ptr = ptr;
                         a->unmapped = false;
                         a->cursor = a->used = 0;
                         a->state = a->ptr != nullptr ? Arena::State::Free : Arena::State::Closed;
                       });
  }
}

Dispatch make_dispatch(uint32_t tableWord, uint32_t count, uint32_t total) {
  const Params params{tableWord, count, total, 0u};
  const Range uniform = push_uniform(reinterpret_cast<const uint8_t*>(&params), sizeof params);
  const uint32_t groups = (total + 63u) / 64u;
  Dispatch d;
  d.uniformOffset = uniform.offset;
  d.workgroups = groups <= 65535u ? groups : 65535u;
  d.workgroupsY = groups <= 65535u ? 1u : (groups + 65534u) / 65535u;
  return d;
}

Dispatch make_index_dispatch(uint32_t tableWord, uint32_t count, uint32_t firstWord, uint32_t words) {
  const Params params{tableWord, count, words, firstWord};
  const Range uniform = push_uniform(reinterpret_cast<const uint8_t*>(&params), sizeof params);
  const uint32_t groups = (words + 63u) / 64u;
  Dispatch d;
  d.uniformOffset = uniform.offset;
  d.workgroups = groups <= 65535u ? groups : 65535u;
  d.workgroupsY = groups <= 65535u ? 1u : (groups + 65534u) / 65535u;
  return d;
}

void encode_indices(const wgpu::CommandEncoder& cmd, const std::vector<Dispatch>& list) {
  if (list.empty()) return;
  std::call_once(*g_indexOnce, create_index_pipeline);
  const wgpu::ComputePassDescriptor cpd{.label = "GPU index generation",
                                        .timestampWrites = webgpu::gpu_prof::pass_writes("GPU index generation")};
  const auto pass = cmd.BeginComputePass(&cpd);
  pass.SetPipeline(g_indexPipeline);
  for (const Dispatch& d : list) {
    pass.SetBindGroup(0, index_bind_group(d), 1, &d.uniformOffset);
    pass.DispatchWorkgroups(d.workgroups, d.workgroupsY);
  }
  pass.End();
}

void encode(const wgpu::CommandEncoder& cmd, const std::vector<Dispatch>& list) {
  if (list.empty()) return;
  {  // render worker statistics every 2 s: compute passes and dispatches encoded
    static uint64_t passes = 0, dispatches = 0;
    static auto since = std::chrono::steady_clock::now();
    ++passes;
    dispatches += list.size();
    const auto now = std::chrono::steady_clock::now();
    if (now - since >= std::chrono::seconds(2)) {
      std::fprintf(stderr, "[gpu-decode] render worker %.1fs: %llu compute passes, %llu dispatches\n",
                   std::chrono::duration<double>(now - since).count(), (unsigned long long)passes,
                   (unsigned long long)dispatches);
      passes = dispatches = 0;
      since = now;
    }
  }
  std::call_once(*g_once, create_pipeline);
  const wgpu::ComputePassDescriptor cpd{.label = "GPU vertex decode",
                                        .timestampWrites = webgpu::gpu_prof::pass_writes("GPU vertex decode")};
  const auto pass = cmd.BeginComputePass(&cpd);
  pass.SetPipeline(g_pipeline);
  for (const Dispatch& d : list) {
    pass.SetBindGroup(0, bind_group(d), 1, &d.uniformOffset);
    pass.DispatchWorkgroups(d.workgroups, d.workgroupsY);
  }
  pass.End();
}


bool prepare() {
  // Built under error scopes here instead of at the first dispatch, where a failure would lose that pass's vertices.
  g_device.PushErrorScope(wgpu::ErrorFilter::Validation);
  g_device.PushErrorScope(wgpu::ErrorFilter::Internal);
  std::call_once(*g_once, create_pipeline);
  std::call_once(*g_indexOnce, create_index_pipeline);
  bool ok = true;
  for (int scope = 0; scope < 2; ++scope) {
    const auto done = g_device.PopErrorScope(
        wgpu::CallbackMode::WaitAnyOnly, [&](wgpu::PopErrorScopeStatus status, wgpu::ErrorType type, wgpu::StringView message) {
          if (status == wgpu::PopErrorScopeStatus::Success && type != wgpu::ErrorType::NoError) {
            ok = false;
            std::fprintf(stderr, "[gpu-decode] the device did not take the decode pipelines: %.*s\n", int(message.length),
                         message.data);
          }
        });
    if (webgpu::g_instance.WaitAny(done, 5000000000) != wgpu::WaitStatus::Success) ok = false;
  }
  return ok;
}


void release_device_resources() {
  g_rawReady = false;
  g_arenaAllowed = false;
  g_arenaStarved = false;
  g_arenaThread.store(std::thread::id{});
  // Dawn map completions can take the arena mutex. Release buffer ownership
  // after unlocking it to avoid acquiring the device lock in reverse order.
  std::vector<std::shared_ptr<Arena>> retired;
  std::shared_ptr<Arena> open;
  {
    std::lock_guard lock(g_arenaMutex);
    retired.swap(g_arenas);
    open.swap(g_openArena);
    g_arenaCount = 0;
  }
  g_indexBindGroup = {};
  g_bindGroup = {};
  for (auto& buffer : g_bound) buffer = nullptr;
  for (auto& buffer : g_indexBound) buffer = nullptr;
  g_indexPipeline = {};
  g_indexLayout = {};
  g_pipeline = {};
  g_layout = {};
  g_mirrorBuffer = {};
  g_mirrorStub = {};
  g_rawBuffer = {};
  g_once.emplace();
  g_indexOnce.emplace();
}

}  // namespace aurora::gfx::gpu_decode
