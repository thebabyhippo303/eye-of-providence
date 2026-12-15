#include <cstdlib>
#include "../../../../include/nimbus/dev_env.hpp"   // 2.2 NOPROF: dev / capture / profiling switches, NULL in a final release renderer
#include <cstdio>
#include <unordered_map>
#include "gpu_prof.hpp"

#include "../internal.hpp"
#include "gpu.hpp"

#include <tracy/Tracy.hpp>

#ifndef NIMBUS_FINAL_RELEASE  // SAGAS: also without Tracy, for the SAGAS_GPU_PROF=1 text report (the device only has timestamps then); 2.2 NOPROF: a final release renderer builds the empty profiler below (no timestamps, no queries, no report)

#include <tracy/TracyC.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <chrono>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <magic_enum.hpp>

namespace aurora::webgpu::gpu_prof {
namespace {
Module Log("aurora::webgpu::gpu_prof");

// Each zone consumes a begin/end timestamp pair.
// The last pair is reserved for the frame zone.
constexpr uint32_t MaxZones = 255;
constexpr uint32_t QueryCount = MaxZones * 2 + 2;
constexpr uint32_t FrameBeginQuery = MaxZones * 2;
constexpr uint32_t FrameEndQuery = MaxZones * 2 + 1;
constexpr uint64_t TimestampBytes = QueryCount * sizeof(uint64_t);
// SAGAS_GPU_PROF=2: one occlusion query per EFB pass, resolved after the timestamps (256-byte aligned offset).
constexpr uint32_t MaxOcclusion = 64;
constexpr uint64_t OcclusionOffset = (TimestampBytes + 255u) & ~uint64_t(255u);
constexpr uint64_t ReadbackSize = OcclusionOffset + MaxOcclusion * sizeof(uint64_t);
// Frames in flight that can be timed. A frame whose readback slot is still busy is not timed at all; with 4 slots a
// GPU-bound run (frames queued deep) lost most frames, and mostly the heavy game frames (SAGAS_GPU_PROF report).
constexpr size_t RingDepth = 16;
constexpr uint8_t ContextId = 0;
constexpr uint64_t SaneFrameGapNs = UINT64_C(5'000'000'000);

enum class EventKind : uint8_t {
  ZoneBegin,
  PassBegin,
  End,
};

struct Event {
  const char* name; // static lifetime; nullptr for End
  uint32_t query;
  EventKind kind;
  uint32_t draws = 0;  // render passes: draw calls encoded (pass_writes)
  uint32_t occ = UINT32_MAX;  // SAGAS_GPU_PROF=2: occlusion query index of the pass
  uint64_t area = 0;          // and its drawn area (pixels)
};

enum class SlotState : uint8_t {
  Free,
  Recording,
  InFlight,
  Mapped,
  Failed,
};

struct Slot {
  wgpu::Buffer readback;
  std::vector<Event> events;
  uint32_t passCount = 0;
  int64_t submitNs = 0;
  std::atomic<SlotState> state{SlotState::Free};
};

struct TimestampBounds {
  uint64_t begin = 0;
  uint64_t end = 0;

  bool valid() const { return begin != 0 && end > begin; }
};

bool g_enabled = false;
bool g_timestampsEnabled = false;
wgpu::QuerySet g_querySet;
wgpu::Buffer g_resolveBuffer;
wgpu::QuerySet g_occlusionSet;  // SAGAS_GPU_PROF=2
uint32_t g_occlusionCount = 0;  // queries used by the frame being recorded
const int g_mode = [] { const char* e = NIMBUS_DEVENV("SAGAS_GPU_PROF"); return e == nullptr ? 0 : e[0] == '2' ? 2 : e[0] == '1' ? 1 : 0; }();
std::array<Slot, RingDepth> g_slots;
size_t g_recordSlot = 0;
size_t g_emitSlot = 0;
bool g_frameActive = false;
bool g_framePending = false;
uint32_t g_zoneCount = 0;

// SAGAS_GPU_PROF coverage counters (render worker thread)
uint64_t g_framesSkippedBusy = 0;  // frame_begin found its readback slot still in flight
uint64_t g_zoneOverflow = 0;       // more than MaxZones zones in a frame
std::atomic<uint64_t> g_busyTotalNs{0};  // busy_ns_total()

bool g_contextEmitted = false;
uint16_t g_queryId = 0;
uint64_t g_lastEmittedTs = 0;
uint64_t g_lastFrameEnd = 0;

int64_t now_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// Tracy keeps references to zone names; intern them for static lifetime.
const char* intern_name(std::string_view name) {
  static absl::flat_hash_map<std::string, const char*> names;
  const auto it = names.find(name);
  if (it != names.end()) {
    return it->second;
  }
  char* stable = new char[name.size() + 1];
  std::memcpy(stable, name.data(), name.size());
  stable[name.size()] = '\0';
  names.emplace(name, stable);
  return stable;
}

// tracy::GpuContextType not exposed through TracyC.h
uint8_t tracy_context_type(wgpu::BackendType backend) {
  switch (backend) {
  case wgpu::BackendType::OpenGL:
  case wgpu::BackendType::OpenGLES:
    return 1; // OpenGl
  case wgpu::BackendType::Vulkan:
    return 2; // Vulkan
  case wgpu::BackendType::D3D12:
    return 4; // Direct3D12
  case wgpu::BackendType::D3D11:
    return 5; // Direct3D11
  case wgpu::BackendType::Metal:
    return 6; // Metal
  default:
    return 7; // Custom
  }
}

#ifdef TRACY_ENABLE
void emit_context(const Slot& slot, uint64_t frameBegin) {
  // Tracy has no notion of WebGPU's opaque timestamp epoch, so the context
  // anchor pairs a GPU timestamp with "now" at emission. Shift the timestamp
  // by the time elapsed since this frame was submitted, so the frame zone
  // lands at the submit point on the timeline instead of trailing it by the
  // readback latency. Residual error is the GPU's submit-to-execute delay.
  const int64_t anchor = static_cast<int64_t>(frameBegin) + (now_ns() - slot.submitNs);
  ___tracy_emit_gpu_new_context_serial({
      .gpuTime = anchor,
      .period = 1.0f,
      .context = ContextId,
      .flags = 0,
      .type = tracy_context_type(g_backendType),
  });
  const std::string name =
      fmt::format("{} ({})", std::string_view{g_adapterInfo.device}, magic_enum::enum_name(g_backendType));
  ___tracy_emit_gpu_context_name_serial({
      .context = ContextId,
      .name = name.c_str(),
      .len = static_cast<uint16_t>(std::min<size_t>(name.size(), UINT16_MAX)),
  });
}

void emit_zone_begin(const char* name, uint64_t gpuNs) {
  const uint64_t srcloc = ___tracy_alloc_srcloc_name(0, "aurora", 6, "gpu_prof", 8, name, std::strlen(name), 0);
  const uint16_t queryId = g_queryId++;
  ___tracy_emit_gpu_zone_begin_alloc_serial({.srcloc = srcloc, .queryId = queryId, .context = ContextId});
  ___tracy_emit_gpu_time_serial({.gpuTime = int64_t(gpuNs), .queryId = queryId, .context = ContextId});
}

void emit_zone_end(uint64_t gpuNs) {
  const uint16_t queryId = g_queryId++;
  ___tracy_emit_gpu_zone_end_serial({.queryId = queryId, .context = ContextId});
  ___tracy_emit_gpu_time_serial({.gpuTime = int64_t(gpuNs), .queryId = queryId, .context = ContextId});
}

#endif

TimestampBounds event_bounds(const Slot& slot, const uint64_t* ts) {
  TimestampBounds bounds;
  for (const auto& event : slot.events) {
    const uint64_t t = ts[event.query];
    if (t == 0) {
      continue;
    }
    if (bounds.begin == 0 || t < bounds.begin) {
      bounds.begin = t;
    }
    if (t > bounds.end) {
      bounds.end = t;
    }
  }
  return bounds;
}

void emit_frame(Slot& slot) {
  const auto* ts = static_cast<const uint64_t*>(slot.readback.GetConstMappedRange(0, ReadbackSize));
  if (ts == nullptr) {
    return;
  }

  // Prefer recorded work bounds. Some backends expose encoder timestamps but
  // report startup/epoch values that are not stable enough to anchor Tracy's
  // GPU context, while pass timestamps are already what the emitted zones use.
  const TimestampBounds zoneBounds = event_bounds(slot, ts);
  uint64_t frameBegin = zoneBounds.begin;
  uint64_t frameEnd = zoneBounds.end;
  if (!zoneBounds.valid() && g_timestampsEnabled) {
    frameBegin = ts[FrameBeginQuery];
    frameEnd = ts[FrameEndQuery];
  }
  if (frameBegin == 0 || frameEnd <= frameBegin) {
    return;
  }

  // SAGAS_GPU_PROF=1 text report, every 300 timed frames. A frame with EFB draws is a game frame; the others only
  // re-present (the host presents each XFB/VI field, ~2 per game frame at 30 fps). Per name: ms per game frame (or per
  // present-only frame), calls and draws per frame. "busy" sums top-level GPU intervals (no gaps); "GPU ms/s" is the
  // timed frames' busy time per wall second (lower bound when frames were skipped). Taken before the Tracy-only
  // timeline checks below, which drop frames that overlap the previous one.
  {  // busy accounting on every timed frame (the decode probe reads busy_ns_total); the text report only with SAGAS_GPU_PROF
    const auto* occ = reinterpret_cast<const uint64_t*>(reinterpret_cast<const uint8_t*>(ts) + OcclusionOffset);
    struct Acc { uint64_t ns = 0, n = 0, draws = 0, samples = 0, area = 0; };
    struct Kind { std::unordered_map<std::string, Acc> acc; uint64_t frames = 0, span_ns = 0, busy_ns = 0, draws = 0; };
    static Kind kinds[2];  // [0] game frames, [1] present-only frames
    static uint64_t timed = 0, unwritten = 0, skipped0 = 0, overflow0 = 0;
    static int64_t window_start = now_ns();
    bool game = false;
    for (const auto& event : slot.events)
      if (event.kind == EventKind::PassBegin && event.draws > 0) game = true;
    Kind& k = kinds[game ? 0 : 1];
    std::vector<std::pair<const Event*, uint64_t>> stack;
    uint64_t busy = 0, top_begin = 0;
    for (const auto& event : slot.events) {
      const uint64_t t = ts[event.query];
      if (event.kind == EventKind::End) {
        if (stack.empty()) continue;
        const auto [ev, b] = stack.back();
        stack.pop_back();
        if (b == 0 || t <= b) { ++unwritten; continue; }
        auto& a = k.acc[ev->name ? ev->name : "?"];
        a.ns += t - b; a.n++; a.draws += ev->draws; k.draws += ev->draws;
        if (ev->occ != UINT32_MAX) { a.samples += occ[ev->occ]; a.area += ev->area; }
        if (stack.empty() && top_begin != 0 && t > top_begin) busy += t - top_begin;
      } else {
        if (stack.empty()) top_begin = t;
        stack.push_back({&event, t});
      }
    }
    k.frames++; k.span_ns += frameEnd - frameBegin; k.busy_ns += busy;
    g_busyTotalNs.fetch_add(busy, std::memory_order_relaxed);
    if (++timed == 300) {
     if (g_mode != 0) {
      const double wall_s = double(now_ns() - window_start) / 1e9;
      const double busy_ms = double(kinds[0].busy_ns + kinds[1].busy_ns) / 1e6;
      std::fprintf(stderr, "[gpu] %llu frames timed: %llu game, %llu present-only; not timed: %llu (readback slots busy), "
                   "%llu zone overflows; %llu unwritten zones | game frame %.2f ms busy (%.2f first-to-last), "
                   "present-only %.2f ms | GPU %.0f ms/s busy over %.3f s\n",
                   (unsigned long long)timed, (unsigned long long)kinds[0].frames, (unsigned long long)kinds[1].frames,
                   (unsigned long long)(g_framesSkippedBusy - skipped0), (unsigned long long)(g_zoneOverflow - overflow0),
                   (unsigned long long)unwritten,
                   kinds[0].frames ? kinds[0].busy_ns / 1e6 / kinds[0].frames : 0.0,
                   kinds[0].frames ? kinds[0].span_ns / 1e6 / kinds[0].frames : 0.0,
                   kinds[1].frames ? kinds[1].busy_ns / 1e6 / kinds[1].frames : 0.0,
                   wall_s > 0 ? busy_ms / wall_s : 0.0, wall_s);
      for (int q = 0; q < 2; ++q) {
        Kind& kk = kinds[q];
        if (kk.frames == 0) continue;
        std::vector<std::pair<std::string, Acc>> v(kk.acc.begin(), kk.acc.end());
        std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second.ns > b.second.ns; });
        std::string line;
        char buf[200];
        for (size_t i = 0; i < v.size() && i < 24; ++i) {
          const double f = double(kk.frames);
          if (v[i].second.area)  // SAGAS_GPU_PROF=2: samples written per drawn pixel (overdraw, after depth/discard)
            std::snprintf(buf, sizeof buf, " %s %.3fms x%.2f d%.0f od%.2f(%.2fMpx);", v[i].first.c_str(),
                          v[i].second.ns / 1e6 / f, v[i].second.n / f, v[i].second.draws / f,
                          double(v[i].second.samples) / double(v[i].second.area), v[i].second.area / 1e6 / f);
          else if (v[i].second.draws)
            std::snprintf(buf, sizeof buf, " %s %.3fms x%.2f d%.0f;", v[i].first.c_str(), v[i].second.ns / 1e6 / f,
                          v[i].second.n / f, v[i].second.draws / f);
          else
            std::snprintf(buf, sizeof buf, " %s %.3fms x%.2f;", v[i].first.c_str(), v[i].second.ns / 1e6 / f,
                          v[i].second.n / f);
          line += buf;
        }
        std::fprintf(stderr, "[gpu] per %s frame (ms, calls, draws):%s\n", q == 0 ? "game" : "present-only",
                     line.c_str());
      }
      kinds[0] = Kind{}; kinds[1] = Kind{};
     }
      timed = 0; unwritten = 0; skipped0 = g_framesSkippedBusy; overflow0 = g_zoneOverflow; window_start = now_ns();
    }
  }

  const uint64_t lastFrameEnd = std::exchange(g_lastFrameEnd, frameEnd);
  if (lastFrameEnd != 0) {
    if (frameBegin < lastFrameEnd) {
      if (frameEnd <= lastFrameEnd || frameEnd - lastFrameEnd >= SaneFrameGapNs) {
        return;
      }
      // Some Dawn/Metal timestamp query begins can remain pinned to an old
      // value while end timestamps advance normally. Use consecutive frame
      // ends to keep Tracy's timeline monotonic in that case.
      frameBegin = lastFrameEnd;
    } else if (frameBegin - lastFrameEnd >= SaneFrameGapNs) {
      return;
    }
  }

#ifndef TRACY_ENABLE
  (void)lastFrameEnd;
  return;
#else
  if (!TracyIsConnected) {
    return;
  }

  if (!g_contextEmitted) {
    if (lastFrameEnd == 0) {
      return;
    }
    emit_context(slot, frameBegin);
    g_contextEmitted = true;
  }

  // Tracy requires GPU zones within a context to be properly nested in
  // time, and treats large backward jumps as timer wraparound. The recorded
  // events mirror encode order, which matches GPU execution order. Clamp
  // to keep the stream monotonic.
  uint64_t prev = std::max(g_lastEmittedTs, frameBegin);
  const uint64_t endBound = std::max(frameEnd, prev);
  const auto clamped = [&prev, endBound](uint64_t t) {
    prev = std::min(std::max(t, prev), endBound);
    return prev;
  };

  emit_zone_begin(intern_name("Frame"), clamped(frameBegin));
  uint32_t depth = 0;
  uint64_t topLevelEnd = prev;
  uint64_t idleNs = 0;
  // Zones whose timestamps were never written resolve to 0 (e.g. Metal
  // cannot sample encoder-level timestamps); drop those to keep the stream
  // balanced.
  std::bitset<MaxZones> dropped;
  for (const auto& event : slot.events) {
    if (event.kind == EventKind::End) {
      if (dropped[event.query / 2]) {
        continue;
      }
      const uint64_t t = clamped(ts[event.query]);
      emit_zone_end(t);
      if (--depth == 0) {
        topLevelEnd = t;
      }
    } else {
      if (ts[event.query] == 0 && ts[event.query + 1] == 0) {
        dropped[event.query / 2] = true;
        continue;
      }
      const uint64_t t = clamped(ts[event.query]);
      if (depth++ == 0 && t > topLevelEnd) {
        idleNs += t - topLevelEnd;
      }
      emit_zone_begin(event.name, t);
    }
  }
  const uint64_t end = clamped(frameEnd);
  if (end > topLevelEnd) {
    idleNs += end - topLevelEnd;
  }
  emit_zone_end(end);
  g_lastEmittedTs = prev;

  TracyPlot("aurora: gpuFrameMs", double(frameEnd - frameBegin) * 1e-6);
  TracyPlot("aurora: gpuIdleMs", double(idleNs) * 1e-6);
  TracyPlot("aurora: gpuPasses", int64_t(slot.passCount));
#endif
}

Slot& record_slot() { return g_slots[g_recordSlot]; }

uint32_t alloc_zone() {
  if (!g_frameActive) {
    return UINT32_MAX;
  }
  if (g_zoneCount >= MaxZones) {
    ++g_zoneOverflow;
    return UINT32_MAX;
  }
  return g_zoneCount++;
}
} // namespace

void initialize() {
  g_enabled = g_device.HasFeature(wgpu::FeatureName::TimestampQuery);
  if (!g_enabled) {
    Log.info("Timestamp queries unsupported; GPU profiling disabled");
    return;
  }
  g_timestampsEnabled = true; // TODO: check if allow_unsafe_apis enabled?
  constexpr wgpu::QuerySetDescriptor querySetDescriptor{
      .label = "GPU profiler timestamps",
      .type = wgpu::QueryType::Timestamp,
      .count = QueryCount,
  };
  g_querySet = g_device.CreateQuerySet(&querySetDescriptor);
  constexpr wgpu::BufferDescriptor resolveDescriptor{
      .label = "GPU profiler resolve",
      .usage = wgpu::BufferUsage::QueryResolve | wgpu::BufferUsage::CopySrc,
      .size = ReadbackSize,
  };
  g_resolveBuffer = g_device.CreateBuffer(&resolveDescriptor);
  if (g_mode == 2) {
    constexpr wgpu::QuerySetDescriptor occlusionDescriptor{
        .label = "GPU profiler occlusion",
        .type = wgpu::QueryType::Occlusion,
        .count = MaxOcclusion,
    };
    g_occlusionSet = g_device.CreateQuerySet(&occlusionDescriptor);
  }
  constexpr wgpu::BufferDescriptor readbackDescriptor{
      .label = "GPU profiler readback",
      .usage = wgpu::BufferUsage::MapRead | wgpu::BufferUsage::CopyDst,
      .size = ReadbackSize,
  };
  for (auto& slot : g_slots) {
    slot.readback = g_device.CreateBuffer(&readbackDescriptor);
    slot.events.reserve(MaxZones * 2);
    slot.state = SlotState::Free;
  }
  g_recordSlot = 0;
  g_emitSlot = 0;
  g_framePending = false;
  TracyPlotConfig("aurora: gpuFrameMs", tracy::PlotFormatType::Number, false, true, 0);
  TracyPlotConfig("aurora: gpuIdleMs", tracy::PlotFormatType::Number, false, true, 0);
  TracyPlotConfig("aurora: gpuPasses", tracy::PlotFormatType::Number, true, true, 0);
  Log.info("GPU profiling enabled ({} zones max)", MaxZones);
}

void shutdown() {
  g_querySet = {};
  g_resolveBuffer = {};
  g_occlusionSet = {};
  for (auto& slot : g_slots) {
    slot.readback = {};
    slot.events.clear();
    slot.passCount = 0;
    slot.state = SlotState::Free;
  }
  g_enabled = false;
  g_timestampsEnabled = false;
  g_frameActive = false;
  g_framePending = false;
}

void frame_begin(const wgpu::CommandEncoder& encoder) {
  if (!g_enabled) {
    return;
  }
  auto& slot = record_slot();
  if (slot.state != SlotState::Free) {
    g_frameActive = false;
    ++g_framesSkippedBusy;
    return;
  }
  slot.state = SlotState::Recording;
  slot.events.clear();
  slot.passCount = 0;
  g_zoneCount = 0;
  g_occlusionCount = 0;
  g_frameActive = true;
  if (g_timestampsEnabled) {
    encoder.WriteTimestamp(g_querySet, FrameBeginQuery);
  }
}

void frame_end(const wgpu::CommandEncoder& encoder) {
  if (!g_enabled || !g_frameActive) {
    return;
  }
  g_frameActive = false;
  auto& slot = record_slot();
  if (slot.events.empty() && !g_timestampsEnabled) {
    slot.state = SlotState::Free;
    return;
  }
  if (g_timestampsEnabled) {
    encoder.WriteTimestamp(g_querySet, FrameEndQuery);
  }
  encoder.ResolveQuerySet(g_querySet, 0, QueryCount, g_resolveBuffer, 0);
  if (g_occlusionSet && g_occlusionCount > 0)
    encoder.ResolveQuerySet(g_occlusionSet, 0, g_occlusionCount, g_resolveBuffer, OcclusionOffset);
  encoder.CopyBufferToBuffer(g_resolveBuffer, 0, slot.readback, 0, ReadbackSize);
  g_framePending = true;
}

void after_submit() {
  if (!g_enabled) {
    return;
  }
  if (g_framePending) {
    g_framePending = false;
    auto& slot = record_slot();
    slot.submitNs = now_ns();
    slot.state = SlotState::InFlight;
    slot.readback.MapAsync(wgpu::MapMode::Read, 0, ReadbackSize, wgpu::CallbackMode::AllowSpontaneous,
                           [&slot](wgpu::MapAsyncStatus status, wgpu::StringView) {
                             slot.state =
                                 status == wgpu::MapAsyncStatus::Success ? SlotState::Mapped : SlotState::Failed;
                           });
    g_recordSlot = (g_recordSlot + 1) % RingDepth;
  }
  {
    ZoneScopedN("ProcessEvents");
    g_instance.ProcessEvents();
  }
  while (true) {
    auto& slot = g_slots[g_emitSlot];
    const auto state = slot.state.load(std::memory_order_acquire);
    if (state == SlotState::Mapped) {
      emit_frame(slot);
      slot.readback.Unmap();
    } else if (state != SlotState::Failed) {
      break;
    }
    slot.state.store(SlotState::Free, std::memory_order_release);
    g_emitSlot = (g_emitSlot + 1) % RingDepth;
  }
}

bool enabled() { return g_enabled && g_frameActive; }
int mode() { return g_enabled ? g_mode : 0; }
uint64_t busy_ns_total() { return g_enabled ? g_busyTotalNs.load(std::memory_order_relaxed) : UINT64_MAX; }  // UINT64_MAX: no timestamps on this device
const wgpu::QuerySet& occlusion_set() { return g_occlusionSet; }
bool occlusion_for_last_pass(uint64_t area, uint32_t* index) {
  *index = UINT32_MAX;
  if (!g_occlusionSet || !g_frameActive || g_occlusionCount >= MaxOcclusion) return false;
  auto& events = record_slot().events;
  if (events.size() < 2 || events[events.size() - 2].kind != EventKind::PassBegin) return false;
  auto& begin = events[events.size() - 2];
  begin.occ = g_occlusionCount;
  begin.area = area;
  *index = g_occlusionCount++;
  return true;
}

const wgpu::PassTimestampWrites* pass_writes(std::string_view name, uint32_t draws) {
  const uint32_t index = alloc_zone();
  if (index == UINT32_MAX) {
    return nullptr;
  }
  auto& slot = record_slot();
  slot.events.push_back({intern_name(name), index * 2, EventKind::PassBegin, draws});
  slot.events.push_back({nullptr, index * 2 + 1, EventKind::End});
  ++slot.passCount;

  static std::array<wgpu::PassTimestampWrites, 4> writes;
  static size_t writesIndex = 0;
  auto& out = writes[writesIndex++ % writes.size()];
  out = {
      .querySet = g_querySet,
      .beginningOfPassWriteIndex = index * 2,
      .endOfPassWriteIndex = index * 2 + 1,
  };
  return &out;
}

Zone::Zone(const wgpu::CommandEncoder& encoder, std::string_view name) {
  if (!g_timestampsEnabled) {
    return;
  }
  const uint32_t index = alloc_zone();
  if (index == UINT32_MAX) {
    return;
  }
  record_slot().events.push_back({intern_name(name), index * 2, EventKind::ZoneBegin});
  encoder.WriteTimestamp(g_querySet, index * 2);
  m_encoder = &encoder;
  m_endQuery = index * 2 + 1;
}

Zone::~Zone() {
  if (m_encoder == nullptr) {
    return;
  }
  record_slot().events.push_back({nullptr, m_endQuery, EventKind::End});
  m_encoder->WriteTimestamp(g_querySet, m_endQuery);
}

} // namespace aurora::webgpu::gpu_prof

#else

namespace aurora::webgpu::gpu_prof {
void initialize() {}
void shutdown() {}
void frame_begin(const wgpu::CommandEncoder&) {}
void frame_end(const wgpu::CommandEncoder&) {}
void after_submit() {}
bool enabled() { return false; }
int mode() { return 0; }
uint64_t busy_ns_total() { return UINT64_MAX; }
bool occlusion_for_last_pass(uint64_t, uint32_t* index) { *index = UINT32_MAX; return false; }
const wgpu::QuerySet& occlusion_set() { static const wgpu::QuerySet none; return none; }
const wgpu::PassTimestampWrites* pass_writes(std::string_view, uint32_t) { return nullptr; }
Zone::Zone(const wgpu::CommandEncoder&, std::string_view) {}
Zone::~Zone() = default;
} // namespace aurora::webgpu::gpu_prof

#endif
