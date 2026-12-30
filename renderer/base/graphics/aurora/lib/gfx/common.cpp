#include <unordered_map>
#include "../../../../include/nimbus/dev_env.hpp"   // 2.2 NOPROF: dev / capture / profiling switches, NULL in a final release renderer
#include "common.hpp"
#include "staging_layout.hpp"

#include <initializer_list>
#include <iterator>
#include <utility>
#include <string_view>
#ifdef AURORA_ENABLE_RMLUI
#include "../rmlui/pipeline.hpp"
#endif
#ifdef AURORA_ENABLE_GXCORE
#include "gxcore_draw.hpp"  // our draw plans
#include "style_clip.hpp"
#include "nimbus/gxcore/gpu_decode.hpp"  // gpu_mirror_gpu_seq
#endif
#include "../gx/pipeline.hpp"
#include "../internal.hpp"
#include "../webgpu/gpu.hpp"
#include "../webgpu/gpu_prof.hpp"
#include "../window.hpp"
#include "clear.hpp"
#include "depth_peek.hpp"
#include "depth_resolve.hpp"
#include "efb_readback.hpp"
#include "gpu_decode.hpp"
#include "pipeline_cache.hpp"
#include "plane_capture.hpp"
#include "render_worker.hpp"
#include "tex_copy_conv.hpp"
#include "tex_gpu_decode.hpp"
#include "ai_upscale.hpp"
#include "tex_palette_conv.hpp"
#include "texture.hpp"
#include "texture_replacement.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <map>
#include <deque>
#include <mutex>
#include <optional>
#include <ranges>
#include <string>
#include <thread>

#include <absl/container/flat_hash_map.h>
#include <magic_enum.hpp>

#include "tracy/Tracy.hpp"

namespace aurora::gfx {
static Module Log("aurora::gfx");

using webgpu::g_device;
using webgpu::g_instance;
using webgpu::g_queue;

#ifdef AURORA_GFX_DEBUG_GROUPS
std::vector<std::string> g_debugGroupStack;
std::vector<std::string> g_debugMarkers;
#endif

static std::string pass_label(std::string_view kind) {
#ifdef AURORA_GFX_DEBUG_GROUPS
  if (!g_debugGroupStack.empty()) {
    return fmt::format("{} ({})", kind, g_debugGroupStack.back());
  }
#endif
  return std::string{kind};
}

constexpr SharedStagingLayout kDefaultStagingLayout{{VertexBufferSize,UniformBufferSize,IndexBufferSize,StorageBufferSize,
                                                    UseTextureBuffer?TextureUploadSize:0}};
static SharedStagingState g_stagingLayout{kDefaultStagingLayout};
bool configure_shared_staging(SharedStagingProfile profile) noexcept { return g_stagingLayout.configure(profile); }
static const SharedStagingLayout& staging_layout() { return g_stagingLayout.layout(); }
// Frames the CPU may record ahead of the GPU: AURORA_FRAME_SLOTS=2..4 (default 2). Arrays are sized for the maximum.
constexpr size_t MaxFrameSlots = 4;
static size_t frame_slot_count() {
  static const size_t n = [] { const char* e = NIMBUS_DEVENV("AURORA_FRAME_SLOTS"); const int v = e ? std::atoi(e) : 2; return size_t(v < 2 ? 2 : v > 4 ? 4 : v); }();
  return n;
}
constexpr size_t StagingBufferCount = MaxFrameSlots + 3;  // array size; staging_count() of them are created and used
static size_t staging_count() { return frame_slot_count() + 3; }

struct StagingHighWater {
  uint32_t verts = 0;
  uint32_t uniforms = 0;
  uint32_t indices = 0;
  uint32_t storage = 0;
  uint32_t textureUpload = 0;
  size_t textureUploadCount = 0;
};

struct ShaderDrawCommand {
  ShaderType type;
  union {
    clear::DrawData clear;
    gx::DrawData gx;
#ifdef AURORA_ENABLE_RMLUI
    rmlui::DrawData rml;
#endif
#ifdef AURORA_ENABLE_GXCORE
    gxcore::PlanDrawCmd gxcoreDraw;  // our draw plans (gxcore_draw.cpp)
#endif
  };
};
enum class CommandType {
  SetViewport,
  SetScissor,
  Draw,
  DebugMarker,
};
struct Command {
  CommandType type;
#ifdef AURORA_GFX_DEBUG_GROUPS
  std::vector<std::string> debugGroupStack;
#endif
  union Data {
    Viewport setViewport;
    ClipRect setScissor;
    ShaderDrawCommand draw;
    size_t debugMarkerIndex;
  } data;
};
} // namespace aurora::gfx

namespace aurora {
// For types that we can't ensure are safe to hash with has_unique_object_representations,
// we create specialized methods to handle them. Note that these are highly dependent on
// the structure definition, which could easily change with Dawn updates.
template <>
inline HashType xxh3_hash(const WGPUBindGroupDescriptor& input, HashType seed) {
  constexpr auto offset = offsetof(WGPUBindGroupDescriptor, layout); // skip nextInChain, label
  const auto hash = xxh3_hash_s(reinterpret_cast<const u8*>(&input) + offset,
                                sizeof(WGPUBindGroupDescriptor) - offset - sizeof(void*) /* skip entries */, seed);
  return xxh3_hash_s(input.entries, sizeof(WGPUBindGroupEntry) * input.entryCount, hash);
}
template <>
inline HashType xxh3_hash(const wgpu::SamplerDescriptor& input, HashType seed) {
  constexpr auto offset = offsetof(wgpu::SamplerDescriptor, addressModeU); // skip nextInChain, label
  return xxh3_hash_s(reinterpret_cast<const u8*>(&input) + offset,
                     sizeof(wgpu::SamplerDescriptor) - offset - 2 /* skip padding */, seed);
}
} // namespace aurora

namespace aurora::gfx {
namespace {
struct CachedBindGroup {
  wgpu::BindGroup bindGroup;
  uint32_t lastUsedFrame = 0;
};

constexpr uint32_t BindGroupCacheRetainFrames = 32;
constexpr uint32_t BindGroupCacheSweepPeriod = 16;
} // namespace

static absl::flat_hash_map<BindGroupRef, CachedBindGroup> g_cachedBindGroups;
static absl::flat_hash_map<SamplerRef, wgpu::Sampler> g_cachedSamplers;

// The four shared GPU buffers every frame's channels are copied into, and their current sizes (they grow when a
// frame outgrows them).
wgpu::Buffer g_vertexBuffer, g_uniformBuffer, g_indexBuffer, g_storageBuffer, g_paletteSlotBuffer;
static uint64_t g_vertexBufferCapacity = staging_layout().sizes[0], g_uniformBufferCapacity = staging_layout().sizes[1],
                g_indexBufferCapacity = staging_layout().sizes[2], g_storageBufferCapacity = staging_layout().sizes[3];
enum class BufferMapState : uint8_t { Unmapped, Mapping, Mapped };
static std::array<wgpu::Buffer, StagingBufferCount> g_stagingBuffers;
static std::array<std::atomic<BufferMapState>, StagingBufferCount> s_mappingStates;
// A map can finish after the window that scheduled it is gone. Protect both
// the generation check and slot release against shutdown resetting the pool.
static std::mutex s_mapCompletionMutex;
static std::atomic<std::uint64_t> s_mapGeneration{0};
static wgpu::Limits g_cachedLimits;
static uint32_t g_frameIndex = UINT32_MAX;
static PipelineRef g_currentPipeline;
wgpu::BindGroupLayout g_staticBindGroupLayout;
wgpu::BindGroup g_staticBindGroup;
wgpu::BindGroupLayout g_uniformBindGroupLayout;
wgpu::BindGroup g_uniformBindGroup;
wgpu::BindGroup g_uniformBindGroupLarge;

// AURORA_UPLOAD_ONCE=1: the frame's vertex/uniform/index/storage bytes go up in one copy per channel, in a command
// buffer submitted just ahead of the frame's own, instead of a copy (and its barrier) before every frame op. Exact:
// the channels are append-only within a frame, so no op ever sees bytes that a later op changes. Texture uploads stay
// per op (a texture may be rewritten mid-frame). (Binding the mapped buffers directly needs BufferMapExtendedUsages,
// which Dawn's Vulkan adapters do not offer; f1/staging-direct-uploadonce.patch has that variant.)
static bool upload_once() noexcept {  // default on (with GPU vertex decode); AURORA_UPLOAD_ONCE=0 turns it off
  static const bool on = !(NIMBUS_DEVENV("AURORA_UPLOAD_ONCE") && NIMBUS_DEVENV("AURORA_UPLOAD_ONCE")[0] == '0');
  return on;
}
struct FramePacket;
static void upload_frame_channels(FramePacket& frame);
bool upload_once_enabled() noexcept { return upload_once(); }

// for imgui debug
AuroraStats g_stats{};
uint32_t g_drawCallCount = 0;
uint32_t g_mergedDrawCallCount = 0;

using CommandList = std::vector<Command>;
struct GpuDecodeEntry {
  uint32_t block, outBase, count;
};
struct GpuIndexEntry {
  uint32_t first, count, block, bias;
};
struct RenderPass {
  std::string label;
  wgpu::TextureView colorView;
  wgpu::TextureView resolveView; // MSAA resolve target; null if msaaSamples == 1
  wgpu::TextureView depthStencilView;
  wgpu::Texture copySourceTexture;
  wgpu::TextureView copySourceView;
  wgpu::TextureView copySourceDepthView;
  wgpu::Extent3D targetSize;
  uint32_t msaaSamples = 1;

  TextureHandle resolveTarget;
  GXTexFmt resolveFormat = GX_TF_RGBA8;
  ClipRect resolveRect;
  bool hasResolveDstOrigin = false;
  uint32_t resolveDstX = 0;
  uint32_t resolveDstY = 0;
  Range resolveUniformRange;
  tex_copy_conv::ConvRequest::CopyFilter copyFilter;  // EFB copy filter: params, uniform block (efb / rect at encode)
  Vec4<float> clearColorValue{0.f, 0.f, 0.f, 0.f};
  float clearDepthValue = gx::UseReversedZ ? 0.f : 1.f;
  wgpu::LoadOp colorLoadOp = wgpu::LoadOp::Undefined;
  wgpu::StoreOp colorStoreOp = wgpu::StoreOp::Store;
  wgpu::LoadOp depthLoadOp = wgpu::LoadOp::Undefined;
  wgpu::StoreOp depthStoreOp = wgpu::StoreOp::Store;
  wgpu::LoadOp stencilLoadOp = wgpu::LoadOp::Undefined;
  wgpu::StoreOp stencilStoreOp = wgpu::StoreOp::Undefined;
  uint32_t stencilClearValue = 0;
  CommandList commands;
  bool clearColor = true;
  bool clearDepth = true;
  bool hasDepth = true;
  bool hasStencil = false;
  bool offscreen = false;
  bool observable = false;
  bool captureDepthSnapshot = false;
  bool capturePlane = false;
  plane_capture::Checkpoint planeCaptureKey{};
  bool sealed = false;
  std::vector<tex_palette_conv::ConvRequest> paletteConvs;
  std::vector<GpuDecodeEntry> decodeEntries;    // vertex decodes of this pass's plans (add_gpu_decode)
  std::vector<gpu_decode::Dispatch> gpuDecodes;  // their one dispatch, built at seal (run before the pass)
  std::vector<GpuIndexEntry> indexEntries;            // GPU index generation of this pass's plans (add_gpu_index)
  std::vector<gpu_decode::Dispatch> gpuIndexDecodes;  // their one dispatch, built at seal (after the vertex decodes)
  std::vector<tex_gpu_decode::Job> texDecodes;
  std::vector<ai_upscale::Job> aiUpscales;  // texture decodes recorded in this pass (run before it, even if skipped)
  tex_gpu_decode::Batch texBatch;                // their one dispatch, built at seal
  bool orderedPixels = false; // a primitive needs to sample the color left by earlier primitives
  bool hasPost = false;  // lighting FX post pass after this pass (split_efb_pass)
  PostPassData post{};
  bool stylePictureEnd = false;
  TextureHandle styleShadow;
  TextureHandle styleShadowMask;
  Range styleShadowCrop;
  ClipRect styleShadowRect{};
  uint32_t profTraits[DrawTraitCount]{};  // SAGAS_GPU_PROF=2: draws with each DrawTrait (note_draw_traits)
  uint32_t profDraws = 0;
};

struct TextureCopy {
  wgpu::TexelCopyTextureInfo src;
  wgpu::TexelCopyTextureInfo dst;
  wgpu::Extent3D size;
};

enum class FrameOpType : uint8_t {
  RenderPass,
  TextureCopy,
};

struct FrameOp {
  FrameOpType type = FrameOpType::RenderPass;
  uint32_t index = 0;
  RenderPass* renderPass = nullptr;
  TextureCopy* textureCopy = nullptr;
  StagingHighWater highWater;
  std::vector<const TextureUpload*> textureUploads;
};

using RenderPassList = std::deque<RenderPass>;
struct StyleHistory {
#ifdef AURORA_ENABLE_GXCORE
  std::vector<gxcore::StyleMaskDraw> styleDraws; // encode-thread-owned; immutable draw ranges, no new uploads
  std::vector<gxcore::StyleMaskDraw> styleClipScratch;
  void clipStyle(ClipRect cleared){
    if(styleDraws.empty())return;
    styleClipScratch.clear();styleClipScratch.reserve(styleDraws.size()+4);
    for(const auto& draw:styleDraws){
      const auto pieces=visual::subtract_clear(draw.scissor,cleared);
      for(unsigned i=0;i<pieces.count;i++){auto kept=draw;kept.scissor=pieces.rects[i];styleClipScratch.push_back(std::move(kept));}
    }
    styleDraws.swap(styleClipScratch);
    styleClipScratch.clear();
  }
#endif
  void resetStyle() {
#ifdef AURORA_ENABLE_GXCORE
    styleDraws.clear();
#endif
  }
};
static StyleHistory g_styleHistory; // encode-thread owned; lifetime is a game picture, not a VI packet

#ifdef AURORA_ENABLE_GXCORE
static void preserve_style_packet(wgpu::CommandEncoder& encoder,const SubDrawArena& arena) {
  uint64_t vertices=0,indices=0,uniforms=LargeUniformSize;bool pending=false;
  for(const auto& item:g_styleHistory.styleDraws)if(!item.snapshot){
    pending=true;const auto& d=item.draw;
    vertices=std::max(vertices,uint64_t(d.vertRange.offset)+d.vertRange.size);
    indices=std::max(indices,uint64_t(d.idxRange.offset)+d.idxRange.size);
    uniforms=std::max(uniforms,uint64_t(d.uniformRange.offset)+(d.largeUniform?LargeUniformSize:gx::MaxUniformSize));
    if(d.tev)uniforms=std::max(uniforms,uint64_t(d.pixelUniformRange.offset)+gx::MaxUniformSize);
  }
  if(!pending)return;
  auto snapshot=std::make_shared<gxcore::StyleSnapshot>();
  auto copy=[&](const wgpu::Buffer& source,uint64_t bytes,wgpu::BufferUsage usage,const char* label){
    bytes=(bytes+3u)&~uint64_t(3u);
    wgpu::BufferDescriptor desc{.label=label,.usage=usage|wgpu::BufferUsage::CopyDst,.size=bytes};
    auto result=webgpu::g_device.CreateBuffer(&desc);encoder.CopyBufferToBuffer(source,0,result,0,bytes);return result;
  };
  snapshot->vertices=copy(g_vertexBuffer,vertices,wgpu::BufferUsage::Vertex,"Pending outline vertices");
  snapshot->indices=copy(g_indexBuffer,indices,wgpu::BufferUsage::Index,"Pending outline indices");
  snapshot->uniforms=copy(g_uniformBuffer,uniforms,wgpu::BufferUsage::Uniform,"Pending outline uniforms");
  auto group=[&](uint64_t size){wgpu::BindGroupEntry entry{.binding=0,.buffer=snapshot->uniforms,.size=size};
    wgpu::BindGroupDescriptor desc{.label="Pending outline uniforms",.layout=g_uniformBindGroupLayout,.entryCount=1,.entries=&entry};return webgpu::g_device.CreateBindGroup(&desc);};
  snapshot->uniformGroup=group(gx::MaxUniformSize);snapshot->largeGroup=group(LargeUniformSize);
  for(auto& item:g_styleHistory.styleDraws)if(!item.snapshot){
    item.snapshot=snapshot;
    if(item.draw.textureBindGroup)item.savedTexture=find_bind_group(item.draw.textureBindGroup);
    for(uint32_t i=0;i<item.draw.subCount;i++)item.savedSubdraws.push_back(arena.at(item.draw.subFirst+i));
  }
}
#endif

struct FramePacket {
  std::vector<uint16_t> mergeIndices;
  SubDrawArena subDraws;               // matrix-palette multi-draw ranges of this frame (push_subdraws)
  RenderPassList renderPasses;
  std::deque<TextureCopy> textureCopies;
  std::deque<FrameOp> ops;
  std::deque<TextureUpload> textureUploads;
  ByteBuffer verts;
  std::vector<uint8_t> vertexShadow;
  ByteBuffer uniforms;
  // compared bytes live in one per-frame arena (offset), not a heap vector per entry
  struct UniformEntry { Range range; uint32_t shadow; };
  std::vector<uint8_t> uniformShadow;
  absl::flat_hash_map<uint64_t,std::vector<UniformEntry>> uniformCache;
  size_t uniformCacheEntries=0, uniformCacheBytes=0;
  // previous block (consecutive repeats are the common case): compared before hashing
  bool lastUniformValid=false; UniformEntry lastUniform{};
  // push_uniform_reads: the previous large block's read bytes (a draw whose read bytes repeat them reuses its range)
  bool lastLargeValid=false; Range lastLarge{}; uint32_t lastLargeEnd=0, lastLargeSkipBegin=0, lastLargeSkipEnd=0;
  std::vector<uint8_t> lastLargeBytes;
  ByteBuffer indices;
  ByteBuffer storage;
  ByteBuffer textureUpload;
  wgpu::CommandEncoder encoder;
  uint64_t frameId = 0;
  uint32_t frameIndex = 0;
  size_t stagingBuffer = 0;
  StagingHighWater copied;
  // AURORA_UPLOAD_ONCE: shared buffers outgrown during this frame. Ops encoded before the growth bound them, so the
  // frame upload fills them too (up to their capacity).
  struct RetiredBuffer {
    wgpu::Buffer buffer;
    uint32_t channel = 0;
    uint64_t capacity = 0;
  };
  std::vector<RetiredBuffer> retired;
  // GPU vertex / texture decodes. Texture scratch rows are allocated per frame (offsets stay valid in one frame-wide
  // compute pass). AURORA_UPLOAD_ONCE: the passes' decodes move here as their ops are encoded and run in one compute
  // pass right after the frame upload (one barrier per frame instead of one per pass).
  uint32_t texScratchBytes = 0;
  std::vector<GpuDecodeEntry> frameDecodeEntries;
  gpu_decode::ArenaList decodeArenas;  // decode arenas this frame's batches read (gpu_decode.hpp)
  uint32_t mirrorSeq = 0;              // presents the GPU thread had processed when the frame began (gpu_mirror_*)
  std::vector<gpu_decode::Dispatch> frameDecodes;
  std::vector<GpuIndexEntry> frameIndexEntries;
  std::vector<gpu_decode::Dispatch> frameIndexDecodes;
  std::vector<tex_gpu_decode::Job> frameTexDecodes;
  std::vector<ai_upscale::Job> frameAiUpscales;
  tex_gpu_decode::Batch frameTexBatch;
  AuroraStats stats{};
};

static std::array<FramePacket, MaxFrameSlots> g_framePackets;
static FramePacket* g_recordingFrame = nullptr;
static size_t g_recordingFrameSlot = 0;
static uint64_t g_nextFrameId = 1;
static render_worker::FrameSlotPool g_frameSlots{frame_slot_count()};
static render_worker::FrameSlotPool g_stagingSlots{staging_count()};
static u32 g_currentRenderPass = UINT32_MAX;
static bool g_inOffscreen = false;
static std::optional<RenderPass> g_suspendedEfbPass;
static Viewport g_suspendedEfbViewport;
static ClipRect g_suspendedEfbScissor;
static webgpu::TextureWithSampler g_offscreenColor;
static webgpu::TextureWithSampler g_offscreenDepth;
static Viewport g_cachedViewport;
static ClipRect g_cachedScissor;
// How far right and down the EFB has been painted: the draws' scissors, in target pixels. The lines a game never paints
// (the EFB has 528, a picture mostly 448 or 480) need not survive a clear of the picture above them (resolve_pass).
// Kept over the last 120 to 240 display copies, so a strip that is only painted now and then still counts.
struct EfbPainted {
  int32_t right = 0, bottom = 0;                // in this span
  int32_t earlierRight = 0, earlierBottom = 0;  // in the span before
  uint32_t copies = 0;
  void draw(const ClipRect& scissor) {
    right = std::max(right, scissor.x + scissor.width);
    bottom = std::max(bottom, scissor.y + scissor.height);
  }
  void displayCopy() {
    if (++copies < 120u) return;
    copies = 0;
    earlierRight = right, earlierBottom = bottom, right = bottom = 0;
  }
  bool within(const ClipRect& rect) const {
    return rect.x <= 0 && rect.y <= 0 && rect.x + rect.width >= std::max(right, earlierRight) &&
           rect.y + rect.height >= std::max(bottom, earlierBottom);
  }
};
static EfbPainted g_efbPainted;
void note_display_copy() { g_efbPainted.displayCopy(); }

using PresentClock = std::chrono::steady_clock;
static constexpr auto PresentFpsWindow = std::chrono::seconds{1};
static std::mutex g_presentStatsMutex;
static std::deque<PresentClock::time_point> g_presentTimes;
static std::atomic_bool g_processEventsQueued = false;
static std::atomic_int64_t g_lastPresentNs = 0;
static std::atomic_int64_t g_presentPeriodNs = 0;
static std::atomic_int64_t g_cpuFrameTimeNs = 0;
static PresentClock::time_point g_cpuFrameStart;
static constexpr auto FrameStartSafetyMargin = std::chrono::milliseconds{2};
static constexpr auto MaxPacingSample = std::chrono::milliseconds{250};
static constexpr uint32_t PacingEmaWeight = 8;

static int64_t timestamp_ns(PresentClock::time_point time) {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(time.time_since_epoch()).count();
}

static int64_t duration_ns(PresentClock::duration duration) {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count();
}

static void update_ema(std::atomic_int64_t& value, int64_t sample) {
  if (sample <= 0 || sample > duration_ns(MaxPacingSample)) {
    return;
  }

  int64_t current = value.load(std::memory_order_acquire);
  while (true) {
    const int64_t next = current == 0 ? sample : current + (sample - current) / static_cast<int64_t>(PacingEmaWeight);
    if (value.compare_exchange_weak(current, next, std::memory_order_acq_rel, std::memory_order_acquire)) {
      return;
    }
  }
}

static void prune_present_times(PresentClock::time_point now) {
  while (!g_presentTimes.empty() && g_presentTimes.front() + PresentFpsWindow < now) {
    g_presentTimes.pop_front();
  }
}

static void process_events() {
  ZoneScopedN("ProcessEvents");
  if (g_instance) {
    g_instance.ProcessEvents();
  }
}

static void enqueue_process_events() {
  if (render_worker::is_worker_thread()) {
    process_events();
    return;
  }

  bool expected = false;
  if (!g_processEventsQueued.compare_exchange_strong(expected, true, std::memory_order_acq_rel,
                                                     std::memory_order_acquire)) {
    return;
  }

  render_worker::enqueue_work([] {
    process_events();
    g_processEventsQueued.store(false, std::memory_order_release);
  });
}

static void wait_for_gpu_progress(std::chrono::nanoseconds sleepDuration) {
  if (render_worker::is_idle()) {
    enqueue_process_events();
  }
  std::this_thread::sleep_for(sleepDuration);
}

static void pace_frame_start() {
  ZoneScopedN("Frame start pacing");
  if (g_frameSlots.free_count() == frame_slot_count()) {
    return;
  }

  const int64_t lastPresentNs = g_lastPresentNs.load(std::memory_order_acquire);
  const int64_t presentPeriodNs = g_presentPeriodNs.load(std::memory_order_acquire);
  const int64_t cpuFrameTimeNs = g_cpuFrameTimeNs.load(std::memory_order_acquire);
  if (lastPresentNs == 0 || presentPeriodNs == 0 || cpuFrameTimeNs == 0) {
    return;
  }

  const int64_t safetyMarginNs = duration_ns(FrameStartSafetyMargin);
  const int64_t targetStartNs = lastPresentNs + presentPeriodNs - cpuFrameTimeNs - safetyMarginNs;
  int64_t nowNs = timestamp_ns(PresentClock::now());
  if (targetStartNs <= nowNs) {
    return;
  }

  const double initialWaitMs = static_cast<double>(targetStartNs - nowNs) / 1'000'000.0;
  TracyPlot("aurora: frameStartPaceWaitMs", initialWaitMs);
  while (nowNs < targetStartNs) {
    const int64_t remainingNs = targetStartNs - nowNs;
    const auto sleepDuration = remainingNs > 1'000'000 ? std::chrono::milliseconds{1}
                                                       : std::chrono::nanoseconds{remainingNs};
    wait_for_gpu_progress(sleepDuration);
    nowNs = timestamp_ns(PresentClock::now());
  }
}

static void map_staging_buffer(size_t slot, bool releaseSlotOnCompletion = false) {
  auto expected = BufferMapState::Unmapped;
  if (!s_mappingStates[slot].compare_exchange_strong(expected, BufferMapState::Mapping, std::memory_order_acq_rel,
                                                     std::memory_order_acquire)) {
    return;
  }

  g_stagingBuffers[slot].MapAsync(
      wgpu::MapMode::Write, 0, staging_layout().bytes(), wgpu::CallbackMode::AllowSpontaneous,
      [slot, releaseSlotOnCompletion, generation = s_mapGeneration.load(std::memory_order_acquire)]
      (wgpu::MapAsyncStatus status, wgpu::StringView message) {
        std::lock_guard guard{s_mapCompletionMutex};
        if (generation != s_mapGeneration.load(std::memory_order_relaxed)) return;
        if (status == wgpu::MapAsyncStatus::CallbackCancelled || status == wgpu::MapAsyncStatus::Aborted) {
          Log.warn("Buffer mapping {}: {}", magic_enum::enum_name(status), message);
          s_mappingStates[slot].store(BufferMapState::Unmapped, std::memory_order_release);
          if (releaseSlotOnCompletion) {
            g_stagingSlots.release(slot);
          }
          return;
        }
        ASSERT(status == wgpu::MapAsyncStatus::Success, "Buffer mapping failed: {} {}", magic_enum::enum_name(status),
               message);
        s_mappingStates[slot].store(BufferMapState::Mapped, std::memory_order_release);
        if (releaseSlotOnCompletion) {
          g_stagingSlots.release(slot);
        }
      });
}

static void set_efb_targets(RenderPass& pass) {
  pass.colorView = webgpu::g_frameBuffer.view;
  pass.resolveView = webgpu::g_graphicsConfig.msaaSamples > 1 ? webgpu::g_frameBufferResolved.view : nullptr;
  pass.depthStencilView = webgpu::g_depthBuffer.view;
  pass.copySourceTexture =
      webgpu::g_graphicsConfig.msaaSamples > 1 ? webgpu::g_frameBufferResolved.texture : webgpu::g_frameBuffer.texture;
  pass.copySourceView =
      webgpu::g_graphicsConfig.msaaSamples > 1 ? webgpu::g_frameBufferResolved.view : webgpu::g_frameBuffer.view;
  pass.copySourceDepthView = webgpu::g_depthBuffer.view;
  pass.targetSize = webgpu::g_frameBuffer.size;
  pass.msaaSamples = webgpu::g_graphicsConfig.msaaSamples;
  pass.hasDepth = true;
  pass.hasStencil = false;
}

struct OffscreenCacheKey {
  uint32_t width;
  uint32_t height;

  bool operator==(const OffscreenCacheKey& rhs) const { return width == rhs.width && height == rhs.height; }
  template <typename H>
  friend H AbslHashValue(H h, const OffscreenCacheKey& key) {
    return H::combine(std::move(h), key.width, key.height);
  }
};
struct OffscreenCacheEntry {
  webgpu::TextureWithSampler color;
  webgpu::TextureWithSampler depth;
};
static absl::flat_hash_map<OffscreenCacheKey, OffscreenCacheEntry> g_offscreenCache;

static FramePacket& current_frame_packet() {
  CHECK(g_recordingFrame != nullptr, "No active frame packet");
  return *g_recordingFrame;
}

static RenderPassList& current_render_passes() { return current_frame_packet().renderPasses; }

static StagingHighWater current_high_water(const FramePacket& frame) noexcept {
  return {
      .verts = static_cast<uint32_t>(frame.verts.size()),
      .uniforms = static_cast<uint32_t>(frame.uniforms.size()),
      .indices = static_cast<uint32_t>(frame.indices.size()),
      .storage = static_cast<uint32_t>(frame.storage.size()),
      .textureUpload = static_cast<uint32_t>(frame.textureUpload.size()),
      .textureUploadCount = frame.textureUploads.size(),
  };
}

static FrameOp capture_frame_op(FramePacket& frame, FrameOpType type, uint32_t index) {
  FrameOp op{
      .type = type,
      .index = index,
      .renderPass =
          type == FrameOpType::RenderPass && index < frame.renderPasses.size() ? &frame.renderPasses[index] : nullptr,
      .textureCopy = type == FrameOpType::TextureCopy && index < frame.textureCopies.size()
                         ? &frame.textureCopies[index]
                         : nullptr,
      .highWater = current_high_water(frame),
  };
  op.textureUploads.reserve(op.highWater.textureUploadCount);
  for (size_t i = 0; i < op.highWater.textureUploadCount; ++i) {
    op.textureUploads.push_back(&frame.textureUploads[i]);
  }
  return op;
}

static void seal_pass(FramePacket& frame, uint32_t passIndex) {
  if (passIndex >= frame.renderPasses.size()) {
    return;
  }
  auto& pass = frame.renderPasses[passIndex];
  if (pass.sealed) {
    return;
  }
  pass.sealed = true;
}

static void encode_op(wgpu::CommandEncoder& cmd, FramePacket& frame, const FrameOp& op);
static void render(wgpu::CommandEncoder& cmd, FramePacket& frame, RenderPass& passInfo, uint32_t passIndex);
static void render_pass(wgpu::RenderPassEncoder& pass, FramePacket& frame, const RenderPass& passInfo,
                        wgpu::CommandEncoder* encoder, const wgpu::RenderPassDescriptor* initial);
static void expire_cached_bind_groups();
static void push_command(CommandType type, const Command::Data& data);

static void enqueue_op(FramePacket& frame, size_t frameSlot, uint32_t opIndex) {
  if (opIndex >= frame.ops.size()) {
    return;
  }
  auto op = frame.ops[opIndex];
  render_worker::enqueue_encode_pass(frame.frameId, opIndex, [frameSlot, op = std::move(op)] {
    if (op.renderPass == nullptr && op.textureCopy == nullptr) {
      return;
    }
    auto& packet = g_framePackets[frameSlot];
    encode_op(packet.encoder, packet, op);
  });
}

// The table of `entries` (4 words each: first vertex ordinal, block word, output word, vertex count) into the frame's
// storage upload and their one dispatch into `out` (GPU thread, before the op that runs it captures its high water).
static void build_gpu_decode(std::vector<GpuDecodeEntry>& entries, std::vector<gpu_decode::Dispatch>& out) {
  if (entries.empty()) return;
  static thread_local std::vector<uint32_t> table;
  table.clear();
  uint32_t ordinal = 0;
  for (const auto& e : entries) {
    table.insert(table.end(), {ordinal, e.block, e.outBase, e.count});
    ordinal += e.count;
  }
  const Range r = push_storage(reinterpret_cast<const uint8_t*>(table.data()), table.size() * 4u);
  out.push_back(gpu_decode::make_dispatch(r.offset / 4u, static_cast<uint32_t>(entries.size()), ordinal));
  entries.clear();
}

// GPU index generation: the table (entries in index-buffer order: the index upload only grows) and one dispatch over
// the index words from the first plan's first index to the last plan's last.
static void build_gpu_index(std::vector<GpuIndexEntry>& entries, std::vector<gpu_decode::Dispatch>& out) {
  if (entries.empty()) return;
  static thread_local std::vector<uint32_t> table;
  table.clear();
  for (const auto& e : entries) table.insert(table.end(), {e.first, e.count, e.block, e.bias});
  const uint32_t firstWord = entries.front().first / 2u;
  const uint32_t endWord = (entries.back().first + entries.back().count + 1u) / 2u;
  const Range r = push_storage(reinterpret_cast<const uint8_t*>(table.data()), table.size() * 4u);
  out.push_back(gpu_decode::make_index_dispatch(r.offset / 4u, static_cast<uint32_t>(entries.size()), firstWord,
                                                endWord - firstWord));
  entries.clear();
}

static void enqueue_pass(FramePacket& frame, size_t frameSlot, uint32_t passIndex) {
  if (passIndex < frame.renderPasses.size() && !frame.renderPasses[passIndex].sealed) {
    auto& pass = frame.renderPasses[passIndex];
    build_gpu_decode(pass.decodeEntries, pass.gpuDecodes);
    build_gpu_index(pass.indexEntries, pass.gpuIndexDecodes);
    if (!pass.texDecodes.empty()) pass.texBatch = tex_gpu_decode::make_batch(pass.texDecodes);
  }
  seal_pass(frame, passIndex);
  const auto opIndex = static_cast<uint32_t>(frame.ops.size());
  frame.ops.emplace_back(capture_frame_op(frame, FrameOpType::RenderPass, passIndex));
  enqueue_op(frame, frameSlot, opIndex);
}

void queue_texture_upload(TextureUpload upload) {
  if (g_currentRenderPass != UINT32_MAX) {
    ASSERT(!current_render_passes()[g_currentRenderPass].sealed,
           "Attempted to append texture upload to sealed render pass {}", g_currentRenderPass);
  }
  current_frame_packet().textureUploads.emplace_back(std::move(upload));
}

void queue_texture_upload_data(const uint8_t* data, uint32_t bytesPerRow, uint32_t rowsPerImage,
                               wgpu::TexelCopyTextureInfo tex, wgpu::Extent3D size) {
  const auto copyBytesPerRow = AURORA_ALIGN(bytesPerRow, 256);
  auto& frame = current_frame_packet();
  if (frame.textureUpload.size() + copyBytesPerRow * rowsPerImage <= staging_layout().sizes[4]) {
    const auto range = push_texture_data(data, bytesPerRow, rowsPerImage);
    const wgpu::TexelCopyBufferLayout layout{
        .offset = range.offset,
        .bytesPerRow = bytesPerRow,
        .rowsPerImage = rowsPerImage,
    };
    queue_texture_upload(TextureUpload{layout, std::move(tex), size});
    return;
  }

  const uint64_t uploadSize = copyBytesPerRow * rowsPerImage;
  const wgpu::BufferDescriptor descriptor{
      .label = "Overflow Texture Upload Buffer",
      .usage = wgpu::BufferUsage::MapWrite | wgpu::BufferUsage::CopySrc,
      .size = uploadSize,
      .mappedAtCreation = true,
  };
  auto buffer = g_device.CreateBuffer(&descriptor);
  auto* dst = static_cast<uint8_t*>(buffer.GetMappedRange(0, uploadSize));
  for (uint32_t row = 0; row < rowsPerImage; ++row) {
    memcpy(dst, data, bytesPerRow);
    data += bytesPerRow;
    dst += copyBytesPerRow;
  }
  buffer.Unmap();

  const wgpu::TexelCopyBufferLayout layout{
      .offset = 0,
      .bytesPerRow = bytesPerRow,
      .rowsPerImage = rowsPerImage,
  };
  queue_texture_upload(TextureUpload{layout, std::move(tex), size, std::move(buffer)});
}

void queue_texture_copy(wgpu::TexelCopyTextureInfo src, wgpu::TexelCopyTextureInfo dst, wgpu::Extent3D size) {
  ZoneScoped;
  auto& frame = current_frame_packet();
  if (g_currentRenderPass != UINT32_MAX) {
    enqueue_pass(frame, g_recordingFrameSlot, g_currentRenderPass);
    g_currentRenderPass = UINT32_MAX;
  }

  const auto copyIndex = static_cast<uint32_t>(frame.textureCopies.size());
  frame.textureCopies.emplace_back(TextureCopy{
      .src = std::move(src),
      .dst = std::move(dst),
      .size = size,
  });
  const auto opIndex = static_cast<uint32_t>(frame.ops.size());
  frame.ops.emplace_back(capture_frame_op(frame, FrameOpType::TextureCopy, copyIndex));
  enqueue_op(frame, g_recordingFrameSlot, opIndex);
}

void begin_color_pass(const ColorPassDescriptor& desc) {
  ZoneScoped;
  auto& frame = current_frame_packet();
  if (g_currentRenderPass != UINT32_MAX) {
    enqueue_pass(frame, g_recordingFrameSlot, g_currentRenderPass);
  }

  RenderPass pass{
      .label = desc.label != nullptr ? desc.label : "",
      .colorView = desc.colorView,
      .resolveView = desc.resolveView,
      .depthStencilView = desc.depthStencilView,
      .targetSize = desc.targetSize,
      .msaaSamples = desc.sampleCount,
      .clearColorValue =
          {
              static_cast<float>(desc.clearColor.r),
              static_cast<float>(desc.clearColor.g),
              static_cast<float>(desc.clearColor.b),
              static_cast<float>(desc.clearColor.a),
          },
      .clearDepthValue = desc.depthClearValue,
      .colorLoadOp = desc.colorLoadOp,
      .colorStoreOp = desc.colorStoreOp,
      .depthLoadOp = desc.depthLoadOp,
      .depthStoreOp = desc.depthStoreOp,
      .stencilLoadOp = desc.stencilLoadOp,
      .stencilStoreOp = desc.stencilStoreOp,
      .stencilClearValue = desc.stencilClearValue,
      .clearColor = desc.colorLoadOp == wgpu::LoadOp::Clear,
      .clearDepth = desc.depthLoadOp == wgpu::LoadOp::Clear,
      .hasDepth = desc.hasDepth,
      .hasStencil = desc.hasStencil,
      .observable = desc.observable,
  };
  pass.commands.reserve(128);
  frame.renderPasses.emplace_back(std::move(pass));
  g_currentRenderPass = static_cast<uint32_t>(frame.renderPasses.size() - 1);

  g_cachedViewport = {0.f, 0.f, static_cast<float>(desc.targetSize.width), static_cast<float>(desc.targetSize.height),
                      0.f, 1.f};
  g_cachedScissor = {0, 0, static_cast<int32_t>(desc.targetSize.width), static_cast<int32_t>(desc.targetSize.height)};
  push_command(CommandType::SetViewport, Command::Data{.setViewport = g_cachedViewport});
  push_command(CommandType::SetScissor, Command::Data{.setScissor = g_cachedScissor});
}

void end_color_pass() {
  ZoneScoped;
  if (g_currentRenderPass == UINT32_MAX) {
    return;
  }
  enqueue_pass(current_frame_packet(), g_recordingFrameSlot, g_currentRenderPass);
  g_currentRenderPass = UINT32_MAX;
}

static inline void push_command(CommandType type, const Command::Data& data) {
  if (g_currentRenderPass == UINT32_MAX)
    UNLIKELY {
      Log.warn("Dropping command {}", magic_enum::enum_name(type));
      return;
    }
  auto& renderPass = current_render_passes()[g_currentRenderPass];
  ASSERT(!renderPass.sealed, "Attempted to append command {} to sealed render pass {}", magic_enum::enum_name(type),
         g_currentRenderPass);
  renderPass.commands.push_back({
      .type = type,
#ifdef AURORA_GFX_DEBUG_GROUPS
      .debugGroupStack = g_debugGroupStack,
#endif
      .data = data,
  });
}

template <>
gx::DrawData* get_last_draw_command() {
  if (g_currentRenderPass >= current_render_passes().size()) {
    return nullptr;
  }
  auto& last = current_render_passes()[g_currentRenderPass].commands.back();
  if (last.type != CommandType::Draw || last.data.draw.type != ShaderType::GX) {
    return nullptr;
  }
  return &last.data.draw.gx;
}

static void push_draw_command(ShaderDrawCommand data) {
  if (!g_inOffscreen && data.type != ShaderType::Clear) g_efbPainted.draw(g_cachedScissor);
  push_command(CommandType::Draw, Command::Data{.draw = data});
  ++g_drawCallCount;
}

Vec2<uint32_t> get_render_target_size() noexcept {
  if (g_currentRenderPass < current_render_passes().size()) {
    const auto& size = current_render_passes()[g_currentRenderPass].targetSize;
    return {size.width, size.height};
  }
  const auto windowSize = window::get_window_size();
  return {windowSize.fb_width, windowSize.fb_height};
}

void set_viewport(const Viewport& cmd) noexcept {
  if (cmd != g_cachedViewport) {
    push_command(CommandType::SetViewport, Command::Data{.setViewport = cmd});
    g_cachedViewport = cmd;
  }
}

void set_scissor(const ClipRect& cmd) noexcept {
  if (cmd != g_cachedScissor) {
    push_command(CommandType::SetScissor, Command::Data{.setScissor = cmd});
    g_cachedScissor = cmd;
  }
}

template <>
void push_draw_command(clear::DrawData data) {
  push_draw_command(ShaderDrawCommand{.type = ShaderType::Clear, .clear = data});
}

template <>
PipelineRef pipeline_ref(const clear::PipelineConfig& config) {
  return find_pipeline(ShaderType::Clear, config, [=] { return create_pipeline(config); });
}

// A plane capture armed for this pass (frame digests, plane_capture.hpp): the pass captures its colour plane and asks
// for the frame's depth snapshot; `depth` also captures this pass's depth.
static void take_plane_capture(RenderPass& pass, bool depth) {
  if (!plane_capture::take_arm(&pass.planeCaptureKey)) return;
  pass.capturePlane = true;
  if (depth) pass.captureDepthSnapshot = true;
  depth_peek::request_plane();
}

void set_copy_filter(const EfbCopyFilterParams& filter) {
  if (g_currentRenderPass != UINT32_MAX && filter.active)
    current_render_passes()[g_currentRenderPass].copyFilter.params = filter;
}

void resolve_pass(TextureHandle texture, ClipRect rect, bool clearColor, bool clearAlpha, bool clearDepth,
                  Vec4<float> clearColorValue, float clearDepthValue, GXTexFmt resolveFormat,
                  const ClipRect* sampleRect, const ClipRect* dstOrigin) {
  const ClipRect sampled = sampleRect ? *sampleRect : rect;
  // Resolve current render pass
  auto& prevPass = current_render_passes()[g_currentRenderPass];
  take_plane_capture(prevPass, true);
  prevPass.resolveTarget = std::move(texture);
  prevPass.resolveRect = sampled;
  prevPass.resolveFormat = resolveFormat;
  prevPass.hasResolveDstOrigin = dstOrigin != nullptr;
  prevPass.resolveDstX = dstOrigin ? static_cast<uint32_t>(std::max(0, dstOrigin->x)) : 0u;
  prevPass.resolveDstY = dstOrigin ? static_cast<uint32_t>(std::max(0, dstOrigin->y)) : 0u;
  // Push UV transform uniform for tex_copy_conv (crop region in UV space)
  const auto srcW = static_cast<float>(prevPass.targetSize.width);
  const auto srcH = static_cast<float>(prevPass.targetSize.height);
  const std::array uvTransform{
      static_cast<float>(sampled.x) / srcW,
      static_cast<float>(sampled.y) / srcH,
      static_cast<float>(sampled.width) / srcW,
      static_cast<float>(sampled.height) / srcH,
  };
  prevPass.resolveUniformRange = push_uniform(uvTransform);
  // A filtered copy also needs its coefficient block.
  const auto& efbSize = prevPass.targetSize;
  if (prevPass.copyFilter.params.active)
    prevPass.copyFilter.uniforms = tex_copy_conv::stage_copy_filter(prevPass.copyFilter.params, efbSize, sampled);
  auto& recording = current_frame_packet();
  enqueue_pass(recording, g_recordingFrameSlot, g_currentRenderPass);

  // Populate new render pass from previous. GX clears only the copy's source rectangle: a copy of the whole target, or
  // of all that is ever painted in it, clears with the new pass's attachments. A partial one (e.g. a strip rendered
  // below the picture and copied to a texture mid-frame) clears with a draw scissored to the rectangle, so the rest of
  // the EFB keeps its pixels. A draw instead of an attachment clear makes a tiled GPU load the old frame first, and an
  // Adreno 650 (driver 512.746) then keeps the old depth in a few 4x4 cells: what a frame draws behind the last one's
  // letters goes missing there.
  const auto msaaSamples = prevPass.msaaSamples;
  const bool wholeTarget = (rect.x <= 0 && rect.y <= 0 && int64_t(rect.x) + rect.width >= int64_t(prevPass.targetSize.width) &&
                            int64_t(rect.y) + rect.height >= int64_t(prevPass.targetSize.height)) ||
                           (!prevPass.offscreen && g_efbPainted.within(rect));
  RenderPass newPass{
      .label = pass_label("EFB"),
      .colorView = prevPass.colorView,
      .resolveView = prevPass.resolveView,
      .depthStencilView = prevPass.depthStencilView,
      .copySourceTexture = prevPass.copySourceTexture,
      .copySourceView = prevPass.copySourceView,
      .copySourceDepthView = prevPass.copySourceDepthView,
      .targetSize = prevPass.targetSize,
      .msaaSamples = msaaSamples,
      .clearColorValue = clearColorValue,
      .clearDepthValue = clearDepthValue,
      .clearColor = wholeTarget && clearColor && clearAlpha,
      .clearDepth = wholeTarget && clearDepth,
      .hasDepth = prevPass.hasDepth,
      .hasStencil = prevPass.hasStencil,
  };
  newPass.commands.reserve(2048);
  auto& passList = current_render_passes();
  passList.push_back(std::move(newPass));
  g_currentRenderPass = static_cast<uint32_t>(passList.size() - 1);

  const bool drawDepth = !wholeTarget && clearDepth;  // a partial depth clear goes with the clear draw
  if ((!passList.back().clearColor && (clearColor || clearAlpha)) || drawDepth) {
    // Clearing only color _or_ alpha, or only the copy's rectangle: a clear draw
    push_draw_command(clear::DrawData{
        .pipeline = pipeline_ref(clear::PipelineConfig{
            .msaaSamples = msaaSamples,
            .clearColor = clearColor,
            .clearAlpha = clearAlpha,
            .clearDepth = drawDepth,  // else depth is cleared via the render attachment (or not at all)
        }),
        .color =
            wgpu::Color{
                .r = clearColorValue.x(),
                .g = clearColorValue.y(),
                .b = clearColorValue.z(),
                .a = clearColorValue.w(),
            },
        .depth = clearDepthValue,
        .rect = wholeTarget ? ClipRect{} : rect,
        .invalidatesStyle = clearColor || drawDepth,
    });
  }
  push_command(CommandType::SetViewport, Command::Data{.setViewport = g_cachedViewport});
  push_command(CommandType::SetScissor, Command::Data{.setScissor = g_cachedScissor});
}

bool split_efb_pass(const PostPassData& post) {
  if (g_currentRenderPass == UINT32_MAX || g_inOffscreen)
    return false;
  auto& prevPass = current_render_passes()[g_currentRenderPass];
  if (prevPass.offscreen || prevPass.sealed || prevPass.resolveTarget ||
      prevPass.colorView.Get() != webgpu::g_frameBuffer.view.Get() ||
      prevPass.depthStencilView.Get() != webgpu::g_depthBuffer.view.Get())
    return false;
  prevPass.hasPost = true;
  prevPass.post = post;
  prevPass.observable = true;  // an EFB pass without a resolve is otherwise skipped at encode
  enqueue_pass(current_frame_packet(), g_recordingFrameSlot, g_currentRenderPass);
  RenderPass newPass{
      .label = pass_label("EFB"),
      .colorView = prevPass.colorView,
      .resolveView = prevPass.resolveView,
      .depthStencilView = prevPass.depthStencilView,
      .copySourceTexture = prevPass.copySourceTexture,
      .copySourceView = prevPass.copySourceView,
      .copySourceDepthView = prevPass.copySourceDepthView,
      .targetSize = prevPass.targetSize,
      .msaaSamples = prevPass.msaaSamples,
      .clearColor = false,
      .clearDepth = false,
      .hasDepth = prevPass.hasDepth,
      .hasStencil = prevPass.hasStencil,
      .offscreen = false,
  };
  newPass.commands.reserve(2048);
  current_render_passes().emplace_back(std::move(newPass));
  g_currentRenderPass = static_cast<uint32_t>(current_render_passes().size() - 1);
  push_command(CommandType::SetViewport, Command::Data{.setViewport = g_cachedViewport});
  push_command(CommandType::SetScissor, Command::Data{.setScissor = g_cachedScissor});
  return true;
}

void end_style_picture() {
  if (g_currentRenderPass != UINT32_MAX) current_render_passes()[g_currentRenderPass].stylePictureEnd = true;
}
bool request_shadow_replay(TextureHandle target, ClipRect source,TextureHandle maskTarget) {
#ifdef AURORA_ENABLE_GXCORE
  auto reject=[&](const char* reason,const Viewport* vp=nullptr){
    static unsigned shown=0;
    if(NIMBUS_DEVENV("NIMBUS_LFX_STATS") && shown++<12)
      std::fprintf(stderr,"[style-shadow-reject] %s copy %d,%d %dx%d viewport %.2f,%.2f %.2fx%.2f mask %d\n",reason,
        source.x,source.y,source.width,source.height,vp?vp->left:0.f,vp?vp->top:0.f,vp?vp->width:0.f,vp?vp->height:0.f,bool(maskTarget));
    return false;
  };
  if(!target || g_currentRenderPass==UINT32_MAX || source.width<=0 || source.height<=0 || g_inOffscreen)return reject("no current EFB pass");
  auto& p=current_render_passes()[g_currentRenderPass];
  Viewport vp{0,0,float(p.targetSize.width),float(p.targetSize.height),0,1}; unsigned draws=0;
  for(const auto& c:p.commands) {
    if(c.type==CommandType::SetViewport)vp=c.data.setViewport;
    if(c.type!=CommandType::Draw || c.data.draw.type==ShaderType::Clear)continue;
    if(c.data.draw.type!=ShaderType::GXCore || vp.width<=0 || vp.height<=0)return reject("draw type or empty viewport",&vp);
    if(c.data.draw.gxcoreDraw.priorChunk)return reject("ordered pixel draw needs its original EFB",&vp);
    const float left=maskTarget?0.f:float(source.x),top=maskTarget?0.f:float(source.y);
    const float right=maskTarget?float(p.targetSize.width):float(source.x+source.width);
    const float bottom=maskTarget?float(p.targetSize.height):float(source.y+source.height);
    // Native viewports may extend past the attachment; rasterization clips them.
    // The full-EFB redraw preserves this, while the compact path needs containment.
    if(!std::isfinite(vp.left) || !std::isfinite(vp.top) || !std::isfinite(vp.width) || !std::isfinite(vp.height))return reject("nonfinite viewport",&vp);
    if(!maskTarget && (vp.left<left-0.01f || vp.top<top-0.01f || vp.left+vp.width>right+0.01f || vp.top+vp.height>bottom+0.01f))return reject("compact viewport outside copy",&vp);
    ++draws;
  }
  if(!draws)return reject("no caster commands");
  if(maskTarget){
    const std::array<float,4> uv{float(source.x)/p.targetSize.width,float(source.y)/p.targetSize.height,
      float(source.width)/p.targetSize.width,float(source.height)/p.targetSize.height};
    p.styleShadowCrop=push_uniform(reinterpret_cast<const uint8_t*>(uv.data()),sizeof uv);
  }
  p.styleShadow=std::move(target);p.styleShadowMask=std::move(maskTarget);p.styleShadowRect=source;p.observable=true;return true;
#else
  (void)target;(void)source;(void)maskTarget;return false;
#endif
}
Viewport current_viewport() noexcept { return g_cachedViewport; }
ClipRect current_scissor() noexcept { return g_cachedScissor; }

bool pass_diagnostics() noexcept { return webgpu::gpu_prof::mode() == 2; }
void note_draw_traits(uint32_t traits) noexcept {
  if (g_currentRenderPass == UINT32_MAX) return;
  auto& pass = current_render_passes()[g_currentRenderPass];
  ++pass.profDraws;
  for (uint32_t i = 0; i < DrawTraitCount; ++i)
    if ((traits & (1u << i)) != 0u) ++pass.profTraits[i];
}

void queue_palette_conv(tex_palette_conv::ConvRequest req) {
  auto& renderPass = current_render_passes()[g_currentRenderPass];
  ASSERT(!renderPass.sealed, "Attempted to append palette conversion to sealed render pass {}", g_currentRenderPass);
  renderPass.paletteConvs.push_back(std::move(req));
}

bool is_offscreen() noexcept { return g_inOffscreen; }
uint32_t current_pass_index() noexcept { return g_currentRenderPass; }

uint32_t get_sample_count() noexcept {
  CHECK(g_currentRenderPass != UINT32_MAX, "get_sample_count called outside of a frame");
  return current_render_passes()[g_currentRenderPass].msaaSamples;
}

void clear_caches() noexcept {
  g_offscreenCache.clear();
  // Surface resize can occur between draws of a still-recording frame. Those
  // commands store bind-group IDs and have not reached the worker yet. Keep
  // their groups alive; the regular age sweep releases unused groups after
  // their frames complete. New attachments produce distinct resource keys.
}

static OffscreenCacheEntry get_offscreen_textures(uint32_t width, uint32_t height) {
  OffscreenCacheKey key{width, height};
  if (const auto it = g_offscreenCache.find(key); it != g_offscreenCache.end()) {
    return it->second;
  }
  const auto colorFormat = webgpu::g_graphicsConfig.surfaceConfiguration.format;
  const wgpu::Extent3D size{width, height, 1};
  const wgpu::TextureDescriptor colorDesc{
      .label = "Offscreen Color",
      .usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopySrc |
               wgpu::TextureUsage::CopyDst,
      .dimension = wgpu::TextureDimension::e2D,
      .size = size,
      .format = colorFormat,
      .mipLevelCount = 1,
      .sampleCount = 1,
  };
  auto colorTexture = g_device.CreateTexture(&colorDesc);
  auto colorView = colorTexture.CreateView();
  webgpu::TextureWithSampler color{
      .texture = std::move(colorTexture),
      .view = std::move(colorView),
      .size = size,
      .format = colorFormat,
  };
  const auto depthFormat = webgpu::g_graphicsConfig.depthFormat;
  const wgpu::TextureDescriptor depthDesc{
      .label = "Offscreen Depth",
      .usage = wgpu::TextureUsage::RenderAttachment,
      .dimension = wgpu::TextureDimension::e2D,
      .size = size,
      .format = depthFormat,
      .mipLevelCount = 1,
      .sampleCount = 1,
  };
  auto depthTexture = g_device.CreateTexture(&depthDesc);
  auto depthView = depthTexture.CreateView();
  webgpu::TextureWithSampler depth{
      .texture = std::move(depthTexture),
      .view = std::move(depthView),
      .size = size,
      .format = depthFormat,
  };
  OffscreenCacheEntry entry{
      .color = std::move(color),
      .depth = std::move(depth),
  };
  auto [insertIt, _] = g_offscreenCache.emplace(key, std::move(entry));
  return insertIt->second;
}

void begin_offscreen(uint32_t width, uint32_t height) {
  ZoneScoped;
  CHECK(g_currentRenderPass != UINT32_MAX, "begin_offscreen called outside of a frame");

  // If the current EFB pass has no resolve target, its output is unobservable.
  // Suspend it so that we can resume it after the offscreen pass.
  if (!g_inOffscreen) {
    auto& currentPass = current_render_passes()[g_currentRenderPass];
    if (!currentPass.resolveTarget) {
      g_suspendedEfbPass = std::move(currentPass);
      current_render_passes().pop_back();
      --g_currentRenderPass;
    } else {
      enqueue_pass(current_frame_packet(), g_recordingFrameSlot, g_currentRenderPass);
    }
    g_suspendedEfbViewport = g_cachedViewport;
    g_suspendedEfbScissor = g_cachedScissor;
  }

  // Create offscreen textures
  auto offscreenEntry = get_offscreen_textures(width, height);
  g_offscreenColor = std::move(offscreenEntry.color);
  g_offscreenDepth = std::move(offscreenEntry.depth);

  // Start a new pass with offscreen targets
  RenderPass newPass{
      .label = pass_label("Offscreen"),
      .colorView = g_offscreenColor.view,
      .depthStencilView = g_offscreenDepth.view,
      .copySourceTexture = g_offscreenColor.texture,
      .copySourceView = g_offscreenColor.view,
      .copySourceDepthView = g_offscreenDepth.view,
      .targetSize = {width, height, 1},
      .msaaSamples = 1,
      .clearColorValue = {0.f, 0.f, 0.f, 0.f},
      .clearDepthValue = gx::UseReversedZ ? 0.f : 1.f,
      .clearColor = true,
      .clearDepth = true,
      .hasDepth = true,
      .hasStencil = false,
      .offscreen = true,
  };
  current_render_passes().emplace_back(std::move(newPass));
  ++g_currentRenderPass;

  g_inOffscreen = true;

  g_cachedViewport = {0.f, 0.f, static_cast<float>(width), static_cast<float>(height), 0.f, 1.f};
  g_cachedScissor = {0, 0, static_cast<int32_t>(width), static_cast<int32_t>(height)};
  push_command(CommandType::SetViewport, Command::Data{.setViewport = g_cachedViewport});
  push_command(CommandType::SetScissor, Command::Data{.setScissor = g_cachedScissor});
}

void end_offscreen() {
  ZoneScoped;
  CHECK(g_inOffscreen, "end_offscreen called without begin_offscreen");

  enqueue_pass(current_frame_packet(), g_recordingFrameSlot, g_currentRenderPass);

  g_inOffscreen = false;
  g_offscreenColor = {};
  g_offscreenDepth = {};

  // Resume suspended EFB pass, or start a new one (load existing content)
  if (g_suspendedEfbPass) {
    current_render_passes().emplace_back(std::move(*g_suspendedEfbPass));
    g_suspendedEfbPass.reset();
  } else {
    auto& pass = current_render_passes().emplace_back();
    pass.label = pass_label("EFB");
    pass.clearColor = false;
    pass.clearDepth = false;
  }
  ++g_currentRenderPass;
  set_efb_targets(current_render_passes()[g_currentRenderPass]);

  g_cachedViewport = g_suspendedEfbViewport;
  g_cachedScissor = g_suspendedEfbScissor;
  push_command(CommandType::SetViewport, Command::Data{.setViewport = g_cachedViewport});
  push_command(CommandType::SetScissor, Command::Data{.setScissor = g_cachedScissor});
}

template <>
void push_draw_command(gx::DrawData data) {
  push_draw_command(ShaderDrawCommand{.type = ShaderType::GX, .gx = data});
}

#ifdef AURORA_ENABLE_RMLUI
template <>
void push_draw_command(rmlui::DrawData data) {
  push_draw_command(ShaderDrawCommand{.type = ShaderType::Rml, .rml = data});
}
#endif

#ifdef AURORA_ENABLE_GXCORE
void gxcore::copy_cpu_indices(uint16_t* dst, const uint16_t* src, size_t count, const gxcore::GpuIndexMerge& gpu,
                              uint32_t bias) {
  const auto put = [&](size_t first, size_t n) {
    if (first >= count) return;
    n = std::min(n, count - first);
    if (bias == 0u) { std::memcpy(dst + first, src + first, n * sizeof(uint16_t)); return; }
    for (size_t i = first; i < first + n; ++i) dst[i] = static_cast<uint16_t>(src[i] + bias);
  };
  if (gpu.cpu == nullptr) { put(0, count); return; }
  for (size_t i = 0; i + 1 < gpu.cpuWords; i += 2) put(gpu.cpu[i], gpu.cpu[i + 1]);
}

bool gxcore::merge_draw_command(const gxcore::PlanDrawCmd& data, const uint16_t* indices, size_t count,
                                const gxcore::GpuIndexMerge* gpu) {
  static const bool enabled = !(NIMBUS_DEVENV("SAGAS_GX_MERGE_DRAWS") && std::string(NIMBUS_DEVENV("SAGAS_GX_MERGE_DRAWS"))=="0");
  if (!enabled || !count || count%3 || g_currentRenderPass>=current_render_passes().size()) return false;
  auto& pass=current_render_passes()[g_currentRenderPass];
  if (pass.sealed || pass.commands.empty()) return false;
  auto& last=pass.commands.back();
  if (last.type!=CommandType::Draw || last.data.draw.type!=ShaderType::GXCore) return false;
  auto& prev=last.data.draw.gxcoreDraw;
  auto& frame=current_frame_packet();
  const size_t stride=data.vertexStride;
  if (prev.subCount || data.subCount) return false;  // matrix-palette draws carry their own index ranges
  if (prev.pipeline!=data.pipeline || prev.stylePipeline!=data.stylePipeline || prev.vertexStride!=data.vertexStride || prev.textureBindGroup!=data.textureBindGroup || prev.tev!=data.tev ||
      prev.uniformRange!=data.uniformRange || prev.pixelUniformRange!=data.pixelUniformRange ||
      prev.indexCount%3 || prev.vertRange.size%stride || data.vertRange.size%stride ||
      uint64_t(prev.vertRange.offset)+prev.vertRange.size!=data.vertRange.offset ||
      uint64_t(prev.idxRange.offset)+prev.idxRange.size!=frame.indices.size()) return false;
  const size_t bias=prev.vertRange.size/stride;
  if (bias+data.vertRange.size/stride>65536) return false;
  if (gpu != nullptr) {
    // GPU index generation: the CPU's indices rebased here, the index pass rebases its own (their largest is below this
    // plan's vertex count, which the check above keeps within 16 bits); the CPU's are checked before anything is pushed
    const auto fits = [&](size_t first, size_t n) {
      for (size_t i = first; i < std::min(count, first + n); ++i) if (size_t(indices[i]) + bias > 65535) return false;
      return true;
    };
    if (gpu->cpu == nullptr ? !fits(0, count) : [&] {
          for (size_t i = 0; i + 1 < gpu->cpuWords; i += 2) if (!fits(gpu->cpu[i], gpu->cpu[i + 1])) return true;
          return false;
        }()) return false;
    uint8_t* dst = nullptr;
    const Range r = reserve_indices_raw(count * sizeof(uint16_t), 2, &dst);
    copy_cpu_indices(reinterpret_cast<uint16_t*>(dst), indices, count, *gpu, static_cast<uint32_t>(bias));
    add_gpu_index(gpu->block, r.offset / 2u, static_cast<uint32_t>(count), static_cast<uint32_t>(bias));
    prev.vertRange.size+=data.vertRange.size;
    prev.idxRange.size+=uint32_t(count*sizeof(uint16_t));
    prev.indexCount+=uint32_t(count);
    ++g_mergedDrawCallCount;
    return true;
  }
  std::vector<uint16_t>& adjusted = frame.mergeIndices;
  adjusted.resize(count);
  for(size_t i=0;i<count;i++){
    if(size_t(indices[i])+bias>65535) return false;
    adjusted[i]=uint16_t(indices[i]+bias);
  }
  push_indices(reinterpret_cast<const uint8_t*>(adjusted.data()),count*sizeof(uint16_t),2);
  prev.vertRange.size+=data.vertRange.size;
  prev.idxRange.size+=uint32_t(count*sizeof(uint16_t));
  prev.indexCount+=uint32_t(count);
  ++g_mergedDrawCallCount;
  return true;
}

void record_gxcore_draw(const gxcore::PlanDrawCmd& draw) {
  if (draw.priorChunk) current_render_passes()[g_currentRenderPass].orderedPixels = true;
  push_draw_command(ShaderDrawCommand{.type = ShaderType::GXCore, .gxcoreDraw = draw});
}

#endif
template <>
PipelineRef pipeline_ref(const gx::PipelineConfig& config) {
  return find_pipeline(ShaderType::GX, config, [=] { return create_pipeline(config); });
}

#ifdef AURORA_ENABLE_RMLUI
template <>
PipelineRef pipeline_ref(const rmlui::PipelineConfig& config) {
  return find_pipeline(ShaderType::Rml, config, [=] { return rmlui::create_pipeline(config); });
}
#endif

static void initialize_shared_staging() {
  // For uniform & storage buffer offset alignments
  g_device.GetLimits(&g_cachedLimits);

  const auto createBuffer = [](wgpu::Buffer& out, wgpu::BufferUsage usage, uint64_t size, const char* label) {
    if (size <= 0) {
      return;
    }
    const wgpu::BufferDescriptor descriptor{
        .label = label,
        .usage = usage,
        .size = size,
    };
    out = g_device.CreateBuffer(&descriptor);
  };
  // each shared buffer starts at its staging channel's size; grow_shared_buffer raises the capacity later
  for (const auto& [capacity, size] : {std::pair{&g_vertexBufferCapacity, uint64_t(staging_layout().sizes[0])},
                                       std::pair{&g_uniformBufferCapacity, uint64_t(staging_layout().sizes[1])},
                                       std::pair{&g_indexBufferCapacity, uint64_t(staging_layout().sizes[2])},
                                       std::pair{&g_storageBufferCapacity, uint64_t(staging_layout().sizes[3])}})
    *capacity = size;
  createBuffer(g_vertexBuffer, wgpu::BufferUsage::Vertex | wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::CopySrc,
               staging_layout().sizes[0], "Shared Vertex Buffer");
  createBuffer(g_uniformBuffer, wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::CopySrc, staging_layout().sizes[1],
               "Shared Uniform Buffer");
  createBuffer(g_indexBuffer, wgpu::BufferUsage::Index | wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::CopySrc, staging_layout().sizes[2],
               "Shared Index Buffer");
  createBuffer(g_storageBuffer, wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst, staging_layout().sizes[3],
               "Shared Storage Buffer");
  {  // matrix-palette slot indices (gxcore_draw.cpp: the palette pipelines' per-instance attribute)
    createBuffer(g_paletteSlotBuffer, wgpu::BufferUsage::Vertex | wgpu::BufferUsage::CopyDst,
                 uint64_t(PaletteSlotCount) * sizeof(uint32_t), "Matrix Palette Slot Buffer");
    uint32_t slots[PaletteSlotCount];
    for (uint32_t i = 0; i < PaletteSlotCount; ++i) slots[i] = i;
    g_queue.WriteBuffer(g_paletteSlotBuffer, 0, slots, sizeof(slots));
  }
  for (size_t i = 0; i < staging_count(); ++i) {
    const auto label = fmt::format("Staging Buffer {}", i);
    createBuffer(g_stagingBuffers[i], wgpu::BufferUsage::MapWrite | wgpu::BufferUsage::CopySrc, staging_layout().bytes(),
                 label.c_str());
  }
  for (auto& state : s_mappingStates) {
    state.store(BufferMapState::Unmapped, std::memory_order_release);
  }
  for (size_t slot = 0; slot < staging_count(); ++slot) {
    map_staging_buffer(slot);
  }

  {
    // (t820) devices without vertex-stage storage buffers (Mali GLES): the bindings get no stage
    wgpu::Limits devLimits{}; wgpu::CompatibilityModeLimits devCompat{}; devLimits.nextInChain = &devCompat;
    g_device.GetLimits(&devLimits);
    const wgpu::ShaderStage staticVis = devCompat.maxStorageBuffersInVertexStage >= 2 ? wgpu::ShaderStage::Vertex : wgpu::ShaderStage::None;
    const std::array layoutEntries{
        // Vertex data buffer
        wgpu::BindGroupLayoutEntry{
            .binding = 0,
            .visibility = staticVis,
            .buffer =
                wgpu::BufferBindingLayout{
                    .type = wgpu::BufferBindingType::ReadOnlyStorage,
                },
        },
        // Storage data buffer
        wgpu::BindGroupLayoutEntry{
            .binding = 1,
            .visibility = staticVis,
            .buffer =
                wgpu::BufferBindingLayout{
                    .type = wgpu::BufferBindingType::ReadOnlyStorage,
                },
        },
    };
    const wgpu::BindGroupLayoutDescriptor layoutDesc{
        .label = "Static bind group layout",
        .entryCount = layoutEntries.size(),
        .entries = layoutEntries.data(),
    };
    g_staticBindGroupLayout = g_device.CreateBindGroupLayout(&layoutDesc);
    const std::array entries{
        wgpu::BindGroupEntry{
            .binding = 0,
            .buffer = g_vertexBuffer,
        },
        wgpu::BindGroupEntry{
            .binding = 1,
            .buffer = g_storageBuffer,
        },
    };
    const wgpu::BindGroupDescriptor bindGroupDescriptor{
        .label = "Static bind group",
        .layout = g_staticBindGroupLayout,
        .entryCount = entries.size(),
        .entries = entries.data(),
    };
    g_staticBindGroup = g_device.CreateBindGroup(&bindGroupDescriptor);
  }

  {
    constexpr std::array layoutEntries{
        // Uniform buffer (dynamic offset)
        wgpu::BindGroupLayoutEntry{
            .binding = 0,
            .visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment,
            .buffer =
                wgpu::BufferBindingLayout{
                    .type = wgpu::BufferBindingType::Uniform,
                    .hasDynamicOffset = true,
                },
        },
    };
    const wgpu::BindGroupLayoutDescriptor layoutDesc{
        .label = "Uniform bind group layout",
        .entryCount = layoutEntries.size(),
        .entries = layoutEntries.data(),
    };
    g_uniformBindGroupLayout = g_device.CreateBindGroupLayout(&layoutDesc);
    const std::array entries{
        wgpu::BindGroupEntry{
            .binding = 0,
            .buffer = g_uniformBuffer,
            .size = gx::MaxUniformSize,
        },
    };
    const wgpu::BindGroupDescriptor descriptor{
        .label = "Uniform bind group",
        .layout = g_uniformBindGroupLayout,
        .entryCount = entries.size(),
        .entries = entries.data(),
    };
    g_uniformBindGroup = g_device.CreateBindGroup(&descriptor);
    const std::array largeEntries{
        wgpu::BindGroupEntry{
            .binding = 0,
            .buffer = g_uniformBuffer,
            .offset = 0,
            .size = LargeUniformSize,
        },
    };
    const wgpu::BindGroupDescriptor largeDescriptor{
        .label = "Uniform bind group (large)", .layout = g_uniformBindGroupLayout, .entryCount = largeEntries.size(), .entries = largeEntries.data()};
    g_uniformBindGroupLarge = g_device.CreateBindGroup(&largeDescriptor);
  }

}

void initialize() {
  const bool staging_started=g_stagingLayout.begin();
  ASSERT(staging_started, "shared staging initialized twice without shutdown");
  g_frameIndex = 0;
  g_processEventsQueued.store(false, std::memory_order_release);
  g_lastPresentNs.store(0, std::memory_order_release);
  g_presentPeriodNs.store(0, std::memory_order_release);
  g_cpuFrameTimeNs.store(0, std::memory_order_release);
  g_cpuFrameStart = {};
  {
    std::lock_guard lock{g_presentStatsMutex};
    g_presentTimes.clear();
  }
  render_worker::initialize();
  // This appears to take a while and blocks the render thread for periods of time
  // render_worker::set_event_pump([] {
  //   if (g_instance) {
  //     g_instance.ProcessEvents();
  //   }
  // });
  depth_peek::initialize();
  tex_copy_conv::initialize();
  tex_palette_conv::initialize();
  texture_replacement::initialize();

  initialize_shared_staging();

  gx::initialize();
#ifdef AURORA_ENABLE_RMLUI
  rmlui::initialize_pipeline();
#endif
  initialize_pipeline_cache();
}

static void shutdown_shared_staging() {
  {
    std::lock_guard guard{s_mapCompletionMutex};
    s_mapGeneration.fetch_add(1, std::memory_order_release);
  }
  g_cachedBindGroups.clear();
  g_cachedSamplers.clear();
  g_vertexBuffer = {};
  g_uniformBuffer = {};
  g_indexBuffer = {};
  g_storageBuffer = {};
  g_paletteSlotBuffer = {};
  g_stagingBuffers.fill({});
  for (auto& packet : g_framePackets) {
    packet = {};
  }
  g_styleHistory.resetStyle();
  g_recordingFrame = nullptr;
  g_currentRenderPass = UINT32_MAX;
  g_offscreenCache.clear();
  g_offscreenColor = {};
  g_offscreenDepth = {};
  g_staticBindGroup = {};
  g_staticBindGroupLayout = {};
  g_uniformBindGroup = {};
  g_uniformBindGroupLarge = {};
  g_uniformBindGroupLayout = {};
  g_inOffscreen = false;
  g_frameIndex = UINT32_MAX;
  g_frameSlots.reset();
  g_stagingSlots.reset();
  for (auto& state : s_mappingStates) {
    state.store(BufferMapState::Unmapped, std::memory_order_release);
  }
  g_stagingLayout.end();
}

void shutdown() {
  render_worker::synchronize();
  render_worker::shutdown();
  plane_capture::set_enabled(false);
  g_processEventsQueued.store(false, std::memory_order_release);
  g_lastPresentNs.store(0, std::memory_order_release);
  g_presentPeriodNs.store(0, std::memory_order_release);
  g_cpuFrameTimeNs.store(0, std::memory_order_release);
  g_cpuFrameStart = {};
  {
    std::lock_guard lock{g_presentStatsMutex};
    g_presentTimes.clear();
  }
  shutdown_pipeline_cache();
  gxcore::release_device_resources();
  gpu_decode::release_device_resources();
  tex_gpu_decode::release_device_resources();
  ai_upscale::release_shared_upscalers();
  depth_peek::shutdown();
  tex_copy_conv::shutdown();
  tex_palette_conv::shutdown();
  texture_replacement::shutdown();
  gx::shutdown();
#ifdef AURORA_ENABLE_RMLUI
  rmlui::shutdown_pipeline();
#endif

  shutdown_shared_staging();
}

static bool wait_for_staging_buffer(size_t slot) {
  ZoneScopedN("Wait for buffer map");
  map_staging_buffer(slot);
  while (true) {
    const auto mappingState = s_mappingStates[slot].load(std::memory_order_acquire);
    if (mappingState == BufferMapState::Mapped) {
      return true;
    }
    if (mappingState == BufferMapState::Unmapped) {
      return false;
    }
    wait_for_gpu_progress(std::chrono::milliseconds{1});
  }
}

static size_t acquire_frame_slot() {
  ZoneScopedN("Acquire frame slot");
  const auto waitStart = PresentClock::now();
  while (true) {
    if (const auto slot = g_frameSlots.try_acquire()) {
      const auto waitDuration = PresentClock::now() - waitStart;
      const double waitMs = std::chrono::duration<double, std::milli>{waitDuration}.count();
      TracyPlot("aurora: frameSlotWaitMs", waitMs);
      return *slot;
    }
    wait_for_gpu_progress(std::chrono::microseconds{100});
  }
}

static std::optional<size_t> acquire_mapped_staging_buffer() {
  ZoneScopedN("Acquire mapped staging buffer");
  while (true) {
    if (auto slot = g_stagingSlots.try_acquire()) {
      if (wait_for_staging_buffer(*slot)) {
        return *slot;
      }
      g_stagingSlots.release(*slot);
      return std::nullopt;
    }
    wait_for_gpu_progress(std::chrono::microseconds{100});
  }
}

static bool g_preserveEfbBetweenFrames=false;
static bool g_hasPreservedEfbFrame=false;
static bool g_xfbCopyToRam=true;
void set_xfb_copy_to_ram(bool enabled){g_xfbCopyToRam=enabled;}
bool xfb_copy_to_ram(){return g_xfbCopyToRam;}
void set_preserve_efb_between_frames(bool preserve){g_preserveEfbBetweenFrames=preserve;g_hasPreservedEfbFrame=false;}
bool preserve_efb_between_frames(){return g_preserveEfbBetweenFrames;}
static void map_frame_channels(FramePacket& frame,const wgpu::Buffer& stagingBuf) {
  size_t bufferOffset = 0;
  const auto mapBuffer = [&](ByteBuffer& buf, uint64_t size) {
    if (size <= 0) {
      return;
    }
    buf = ByteBuffer{static_cast<u8*>(stagingBuf.GetMappedRange(bufferOffset, size)), static_cast<size_t>(size)};
    bufferOffset += size;
  };
  mapBuffer(frame.verts, staging_layout().sizes[0]);
  mapBuffer(frame.uniforms, staging_layout().sizes[1]);
  // Nimbus: the uniform dedup cache holds offsets into THIS frame's uniform buffer; frame packets are reused per slot,
  // so it must start empty every frame (it used to persist and could hand a draw an offset from an earlier frame).
  frame.uniformCache.clear(); frame.uniformShadow.clear(); frame.uniformCacheEntries = 0; frame.uniformCacheBytes = 0;
  frame.subDraws.count = 0;
  // A VI present may split a game picture. Its masks live until the XFB copy.
  frame.lastUniformValid = false;
  frame.lastLargeValid = false;
  mapBuffer(frame.indices, staging_layout().sizes[2]);
  mapBuffer(frame.storage, staging_layout().sizes[3]);
  if constexpr (UseTextureBuffer) {
    mapBuffer(frame.textureUpload, staging_layout().sizes[4]);
  }
}

bool begin_frame() {
  ZoneScoped;
  // pace_frame_start();
  const size_t frameSlot = acquire_frame_slot();
  const auto stagingSlot = acquire_mapped_staging_buffer();
  if (!stagingSlot) {
    g_frameSlots.release(frameSlot);
    return false;
  }

  auto& frame = g_framePackets[frameSlot];
  frame = {};
  frame.frameId = g_nextFrameId++;
  frame.frameIndex = g_frameIndex;
  frame.stagingBuffer = *stagingSlot;
  frame.mirrorSeq = ::nimbus::gxcore::gpu_mirror_gpu_seq();  // the GPU copy of guest RAM this frame's decodes may read
  g_recordingFrame = &frame;
  g_recordingFrameSlot = frameSlot;

  map_frame_channels(frame,g_stagingBuffers[*stagingSlot]);

  g_drawCallCount = 0;
  g_mergedDrawCallCount = 0;
  g_suspendedEfbPass.reset();

  current_render_passes().emplace_back();
  auto& pass = current_render_passes()[0];
  pass.label = pass_label("EFB");
  set_efb_targets(pass);
  if(g_preserveEfbBetweenFrames&&g_hasPreservedEfbFrame){pass.clearColor=false;pass.clearDepth=false;}
  else g_efbPainted={};  // this frame starts with a clean EFB
  g_hasPreservedEfbFrame=true;
  pass.clearColorValue = gx::g_gxState.clearColor;
  pass.clearDepthValue = gx::clear_depth_value();
  g_currentRenderPass = 0;
  // Refresh render viewport/scissor from logical in case FB size changed
  g_cachedViewport = gx::map_logical_viewport(gx::g_gxState.logicalViewport);
  g_cachedScissor = gx::map_logical_scissor(gx::g_gxState.logicalScissor);
  push_command(CommandType::SetViewport, Command::Data{.setViewport = g_cachedViewport});
  push_command(CommandType::SetScissor, Command::Data{.setScissor = g_cachedScissor});
  begin_pipeline_frame();
  render_worker::enqueue_begin_frame(frame.frameId, [frameSlot] {
    static constexpr wgpu::CommandEncoderDescriptor EncoderDescriptor{.label = "Redraw encoder"};
    g_framePackets[frameSlot].encoder = g_device.CreateCommandEncoder(&EncoderDescriptor);
    webgpu::gpu_prof::frame_begin(g_framePackets[frameSlot].encoder);
  });
  g_cpuFrameStart = PresentClock::now();
  return true;
}

void finish() {
  ZoneScoped;
  if (g_recordingFrame == nullptr) {
    return;
  }
  ASSERT(!g_inOffscreen, "finish called while offscreen rendering is active");
  if (g_currentRenderPass != UINT32_MAX) {
    auto& frame = current_frame_packet();
    frame.uniforms.append_zeroes(std::max<size_t>(gx::MaxUniformSize, LargeUniformSize));  // room for the last dynamic offset of either binding size
    auto& pass = frame.renderPasses[g_currentRenderPass];
    pass.observable = true;
    pass.captureDepthSnapshot = true;
    if (plane_capture::capturing()) take_plane_capture(pass, false);
    enqueue_pass(frame, g_recordingFrameSlot, g_currentRenderPass);
    g_currentRenderPass = UINT32_MAX;
  }
}

void end_frame(EndFrameCallback callback) {
  ZoneScoped;
  expire_cached_bind_groups();  // the recording thread owns the bind group cache (no lock; the worker never reads it)
  ASSERT(!g_inOffscreen, "end_frame called while offscreen rendering is active");
  ASSERT(g_currentRenderPass == UINT32_MAX, "end_frame called before finish finalized the current render pass");
  if (g_recordingFrame != nullptr) {  // AURORA_UPLOAD_ONCE: the frame's decodes as one dispatch each after its upload
    build_gpu_decode(g_recordingFrame->frameDecodeEntries, g_recordingFrame->frameDecodes);
    build_gpu_index(g_recordingFrame->frameIndexEntries, g_recordingFrame->frameIndexDecodes);
    if (!g_recordingFrame->frameTexDecodes.empty())
      g_recordingFrame->frameTexBatch = tex_gpu_decode::make_batch(g_recordingFrame->frameTexDecodes);
  }
  if (g_cpuFrameStart.time_since_epoch().count() != 0) {
    const auto cpuFrameTime = PresentClock::now() - g_cpuFrameStart;
    update_ema(g_cpuFrameTimeNs, duration_ns(cpuFrameTime));
    const double cpuFrameTimeMs = std::chrono::duration<double, std::milli>{cpuFrameTime}.count();
    TracyPlot("aurora: cpuFrameTimeMs", cpuFrameTimeMs);
  }
  auto& frame = current_frame_packet();
  frame.stats.drawCallCount = g_drawCallCount;
  frame.stats.mergedDrawCallCount = g_mergedDrawCallCount;
  frame.stats.lastVertSize = frame.verts.size();
  frame.stats.lastUniformSize = frame.uniforms.size();
  frame.stats.lastIndexSize = frame.indices.size();
  frame.stats.lastStorageSize = frame.storage.size();
  frame.stats.lastTextureUploadSize = frame.textureUpload.size();

  const size_t frameSlot = g_recordingFrameSlot;
  const uint64_t frameId = frame.frameId;
  g_currentRenderPass = UINT32_MAX;
  for (auto& array : gx::g_gxState.arrays) {
    array.cachedRange = {};
  }
  end_pipeline_frame();
  ++g_frameIndex;
  g_recordingFrame = nullptr;

#if defined(AURORA_GFX_DEBUG_GROUPS)
  if (!g_debugGroupStack.empty()) {
    for (auto& it : std::ranges::reverse_view(g_debugGroupStack)) {
      Log.warn("Debug group was not popped at end of frame: {}", it);
    }
    g_debugGroupStack.clear();
  }

  if (g_debugMarkers.size() > 0) {
    g_debugMarkers.clear();
  }
#endif

  const size_t stagingSlot = frame.stagingBuffer;
  render_worker::enqueue_end_frame(frameId, [frameSlot, stagingSlot, callback = std::move(callback)]() mutable {
    auto& packet = g_framePackets[frameSlot];
    g_stagingBuffers[stagingSlot].Unmap();
    if (upload_once()) {
      upload_frame_channels(packet);
    }
    s_mappingStates[stagingSlot].store(BufferMapState::Unmapped, std::memory_order_release);
#ifdef AURORA_ENABLE_GXCORE
    preserve_style_packet(packet.encoder, packet.subDraws);
#endif
    auto encoder = std::move(packet.encoder);
    const auto stats = packet.stats;
    packet = {};
    gpu_decode::arena_recycle();  // arenas no frame or batch holds any more map again
    g_stats.drawCallCount = stats.drawCallCount;
    g_stats.mergedDrawCallCount = stats.mergedDrawCallCount;
    g_stats.lastVertSize = stats.lastVertSize;
    g_stats.lastUniformSize = stats.lastUniformSize;
    g_stats.lastIndexSize = stats.lastIndexSize;
    g_stats.lastStorageSize = stats.lastStorageSize;
    g_stats.lastTextureUploadSize = stats.lastTextureUploadSize;
    if (callback) {
      callback(encoder);
    }
    g_frameSlots.release(frameSlot);
    map_staging_buffer(stagingSlot, true);
    process_events();
  });
}

uint32_t current_frame() noexcept { return g_frameIndex; }

// Recording thread only. An entry is dropped 32 frames after its last use: no frame still in flight names it.
static void expire_cached_bind_groups() {
  if (g_cachedBindGroups.empty() || g_frameIndex == UINT32_MAX || g_frameIndex % BindGroupCacheSweepPeriod != 0) {
    return;
  }

  ZoneScoped;
  for (auto it = g_cachedBindGroups.begin(); it != g_cachedBindGroups.end();) {
    if (g_frameIndex - it->second.lastUsedFrame > BindGroupCacheRetainFrames) {
      g_cachedBindGroups.erase(it++);
    } else {
      ++it;
    }
  }
}



// A bind group over buffers from their start: binding i is buffers[i], `size` bytes of it (0: all of it).
static wgpu::BindGroup bind_from_start(const wgpu::BindGroupLayout& layout, const char* label,
                                       std::initializer_list<const wgpu::Buffer*> buffers, uint64_t size = 0) {
  std::array<wgpu::BindGroupEntry, 4> entry{};
  uint32_t n = 0;
  for (const wgpu::Buffer* b : buffers) {
    entry[n].binding = n;
    entry[n].buffer = *b;
    entry[n].offset = 0;
    entry[n].size = size != 0 ? size : wgpu::kWholeSize;
    ++n;
  }
  wgpu::BindGroupDescriptor desc{};
  desc.label = label;
  desc.layout = layout;
  desc.entryCount = n;
  desc.entries = entry.data();
  return g_device.CreateBindGroup(&desc);
}

// The bind groups over the shared buffers, made again when growth replaced one of their buffers: the static group
// (vertex + storage buffer) and the uniform buffer's two windows (regular and large blocks).
static void bind_shared_buffers(bool static_group, bool uniform_groups) {
  if (static_group)
    g_staticBindGroup = bind_from_start(g_staticBindGroupLayout, "Static bind group", {&g_vertexBuffer, &g_storageBuffer});
  if (uniform_groups) {
    g_uniformBindGroup = bind_from_start(g_uniformBindGroupLayout, "Uniform bind group", {&g_uniformBuffer},
                                         gx::MaxUniformSize);
    g_uniformBindGroupLarge = bind_from_start(g_uniformBindGroupLayout, "Uniform bind group (large)",
                                              {&g_uniformBuffer}, LargeUniformSize);
  }
}

// A shared buffer smaller than `needed` is replaced by one of at least twice its capacity (4-byte aligned); work
// recorded earlier keeps the old buffer alive. The bind groups over it are made again.
static void grow_shared_buffer(uint64_t needed, wgpu::Buffer& buffer, uint64_t& capacity, wgpu::BufferUsage usage,
                               std::string_view label, std::string_view channel) {
  if (needed > capacity) {
    const uint64_t grown = AURORA_ALIGN(std::max(needed, 2 * capacity), 4);
    Log.warn("{}: {} bytes needed, buffer of {} replaced by one of {}", channel, needed, capacity, grown);
    wgpu::BufferDescriptor desc{};
    desc.label = {label.data(), label.size()};
    desc.usage = usage;
    desc.size = grown;
    buffer = g_device.CreateBuffer(&desc);
    capacity = grown;
    bind_shared_buffers(&buffer == &g_vertexBuffer || &buffer == &g_storageBuffer, &buffer == &g_uniformBuffer);
  }
}
// The four shared channels: their GPU buffer and its capacity, usage, label and name, where their bytes start in a
// staging buffer, and the frame's host bytes and copied / high-water marks for them.
struct SharedChannel {
  wgpu::Buffer* buffer;
  uint64_t* capacity;
  wgpu::BufferUsage usage;
  const char* label;
  const char* name;
  size_t staging_channel;
  ByteBuffer FramePacket::*host;
  uint32_t StagingHighWater::*mark;
};
static const SharedChannel kSharedChannels[4] = {
    {&g_vertexBuffer, &g_vertexBufferCapacity,
     wgpu::BufferUsage::Vertex | wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::CopySrc, "Shared Vertex Buffer", "verts",
     0, &FramePacket::verts, &StagingHighWater::verts},
    {&g_uniformBuffer, &g_uniformBufferCapacity, wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::CopySrc,
     "Shared Uniform Buffer", "uniforms", 1, &FramePacket::uniforms, &StagingHighWater::uniforms},
    {&g_indexBuffer, &g_indexBufferCapacity, wgpu::BufferUsage::Index | wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::CopySrc, "Shared Index Buffer",
     "indices", 2, &FramePacket::indices, &StagingHighWater::indices},
    {&g_storageBuffer, &g_storageBufferCapacity, wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst,
     "Shared Storage Buffer", "storage", 3, &FramePacket::storage, &StagingHighWater::storage},
};

// Brings channel `ch` of the frame's GPU buffer up to `high` bytes (from what an earlier op of the frame copied): a
// queue write from the host bytes when the channel spilled to the heap, else a buffer copy out of the frame's staging
// buffer in whole 4 KiB blocks (Mesa anv turns a copy size with a large prime factor into a slow 2D blit; the bytes
// past `high` are unused staging).
static void copy_channel(wgpu::CommandEncoder& cmd, FramePacket& frame, const SharedChannel& ch, uint32_t high) {
  uint32_t& done = frame.copied.*ch.mark;
  if (high <= done) return;
  static const bool trace = NIMBUS_DEVENV("AURORA_TRACE_STAGING") != nullptr;
  if (static unsigned traced = 0; trace && traced++ < 400)
    std::fprintf(stderr, "[staging] %s: %u -> %u (%u B)\n", ch.name, done, high, high - done);
  grow_shared_buffer(high, *ch.buffer, *ch.capacity, ch.usage, ch.label, ch.name);
  const ByteBuffer& host = frame.*ch.host;
  const bool spilled = host.is_owned();
  const uint32_t block = spilled ? 4u : 4096u;
  const uint32_t first = done & ~(block - 1u);
  const auto last = static_cast<uint32_t>(std::min<uint64_t>(AURORA_ALIGN(uint64_t(high), block), *ch.capacity));
  if (spilled) {
    if (last > first) g_queue.WriteBuffer(*ch.buffer, first, host.data() + first, last - first);
  } else {
    cmd.CopyBufferToBuffer(g_stagingBuffers[frame.stagingBuffer], staging_layout().offset(ch.staging_channel) + first, *ch.buffer, first,
                           last - first);
  }
  done = high;
}

static void copy_texture_uploads(wgpu::CommandEncoder& cmd, FramePacket& frame, const FrameOp& op);

static bool needs_staging_copy(const FramePacket& frame, const FrameOp& op) {
  const auto& highWater = op.highWater;
  if (highWater.verts > frame.copied.verts || highWater.uniforms > frame.copied.uniforms ||
      highWater.indices > frame.copied.indices || highWater.storage > frame.copied.storage) {
    return true;
  }
  if constexpr (UseTextureBuffer) {
    return op.textureUploads.size() > frame.copied.textureUploadCount;
  }
  return false;
}

static void copy_staging_to_high_water(wgpu::CommandEncoder& cmd, FramePacket& frame, const FrameOp& op) {
  if (!needs_staging_copy(frame, op)) {
    return;
  }
  const auto& highWater = op.highWater;
  // SAGAS_GPU_PROF=2: bytes per channel (vertices, uniforms, indices, storage, texture uploads), every 1500 ops
  if (webgpu::gpu_prof::mode() == 2) {
    static uint64_t bytes[5]{}, ops = 0, uploads = 0;
    bytes[0] += highWater.verts > frame.copied.verts ? highWater.verts - frame.copied.verts : 0;
    bytes[1] += highWater.uniforms > frame.copied.uniforms ? highWater.uniforms - frame.copied.uniforms : 0;
    bytes[2] += highWater.indices > frame.copied.indices ? highWater.indices - frame.copied.indices : 0;
    bytes[3] += highWater.storage > frame.copied.storage ? highWater.storage - frame.copied.storage : 0;
    if constexpr (UseTextureBuffer) {
      bytes[4] += highWater.textureUpload > frame.copied.textureUpload ? highWater.textureUpload - frame.copied.textureUpload : 0;
      uploads += op.textureUploads.size() - std::min<size_t>(op.textureUploads.size(), frame.copied.textureUploadCount);
    }
    if (++ops == 1500) {
      std::fprintf(stderr, "[staging] per 1500 copy ops: verts %.1f MB, uniforms %.1f MB, indices %.1f MB, storage %.1f MB, "
                   "texture uploads %llu (%.1f MB)\n", bytes[0] / 1e6, bytes[1] / 1e6, bytes[2] / 1e6, bytes[3] / 1e6,
                   (unsigned long long)uploads, bytes[4] / 1e6);
      bytes[0] = bytes[1] = bytes[2] = bytes[3] = bytes[4] = 0; ops = 0; uploads = 0;
    }
  }
  {
  const webgpu::gpu_prof::Zone zone{cmd, "Staging buffers"};
  for (const SharedChannel& ch : kSharedChannels) copy_channel(cmd, frame, ch, highWater.*ch.mark);
  }
  copy_texture_uploads(cmd, frame, op);
}

static void copy_texture_uploads(wgpu::CommandEncoder& cmd, FramePacket& frame, const FrameOp& op) {
  const auto& highWater = op.highWater;
  if constexpr (UseTextureBuffer) {
    std::optional<webgpu::gpu_prof::Zone> zone;
    if (op.textureUploads.size() > frame.copied.textureUploadCount) zone.emplace(cmd, "Texture uploads");
    for (size_t i = frame.copied.textureUploadCount; i < op.textureUploads.size(); ++i) {
      const auto& item = *op.textureUploads[i];
      const wgpu::TexelCopyBufferInfo buf{
          .layout =
              wgpu::TexelCopyBufferLayout{
                  .offset = item.buffer ? item.layout.offset : item.layout.offset + staging_layout().offset(4),
                  .bytesPerRow = AURORA_ALIGN(item.layout.bytesPerRow, 256),
                  .rowsPerImage = item.layout.rowsPerImage,
              },
          .buffer = item.buffer ? item.buffer : g_stagingBuffers[frame.stagingBuffer],
      };
      cmd.CopyBufferToTexture(&buf, &item.tex, &item.size);
    }
    frame.copied.textureUpload = highWater.textureUpload;
    frame.copied.textureUploadCount = op.textureUploads.size();
  }
}

// AURORA_UPLOAD_ONCE: a spilled channel can outgrow its shared buffer; grow it before this op's draws bind it, and keep
// the old buffer for the frame upload (the ops before bound it).
static void grow_for_op(FramePacket& frame, const FrameOp& op) {
  const uint32_t high[4] = {op.highWater.verts, op.highWater.uniforms, op.highWater.indices, op.highWater.storage};
  wgpu::Buffer* const bufs[4] = {&g_vertexBuffer, &g_uniformBuffer, &g_indexBuffer, &g_storageBuffer};
  uint64_t* const caps[4] = {&g_vertexBufferCapacity, &g_uniformBufferCapacity, &g_indexBufferCapacity,
                             &g_storageBufferCapacity};
  const wgpu::BufferUsage usages[4] = {
      wgpu::BufferUsage::Storage | wgpu::BufferUsage::Vertex | wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::CopySrc,
      wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::CopySrc, wgpu::BufferUsage::Index | wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::CopySrc,
      wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst};
  static constexpr const char* labels[4] = {"Shared Vertex Buffer", "Shared Uniform Buffer", "Shared Index Buffer",
                                            "Shared Storage Buffer"};
  static constexpr const char* channels[4] = {"verts", "uniforms", "indices", "storage"};
  for (uint32_t ch = 0; ch < 4; ++ch) {
    if (high[ch] > *caps[ch]) {
      frame.retired.push_back({*bufs[ch], ch, *caps[ch]});
      grow_shared_buffer(high[ch], *bufs[ch], *caps[ch], usages[ch], labels[ch], channels[ch]);
    }
  }
}

// AURORA_UPLOAD_ONCE (render worker, end of frame, staging unmapped): every channel's bytes in one copy each (or one
// WriteBuffer when it spilled to the heap), submitted before the frame's command buffer.
static void upload_frame_channels(FramePacket& frame) {
  ByteBuffer* const host[4] = {&frame.verts, &frame.uniforms, &frame.indices, &frame.storage};
  const uint64_t offsets[4] = {staging_layout().offset(0), staging_layout().offset(1), staging_layout().offset(2),
                                          staging_layout().offset(3)};
  wgpu::Buffer* const bufs[4] = {&g_vertexBuffer, &g_uniformBuffer, &g_indexBuffer, &g_storageBuffer};
  const uint64_t caps[4] = {g_vertexBufferCapacity, g_uniformBufferCapacity, g_indexBufferCapacity,
                            g_storageBufferCapacity};
  const auto& staging = g_stagingBuffers[frame.stagingBuffer];
  static constexpr wgpu::CommandEncoderDescriptor EncoderDescriptor{.label = "Frame upload encoder"};
  auto encoder = g_device.CreateCommandEncoder(&EncoderDescriptor);
  bool copies = false;
  {
    const webgpu::gpu_prof::Zone zone{encoder, "Staging buffers"};
    const auto put = [&](const wgpu::Buffer& dst, uint64_t capacity, uint32_t ch) {
      const uint64_t size = host[ch]->size();
      if (size == 0 || !dst) {
        return;
      }
      if (host[ch]->is_owned()) {
        g_queue.WriteBuffer(dst, 0, host[ch]->data(), std::min<uint64_t>(AURORA_ALIGN(size, 4), capacity));
      } else {
        // whole 4 KiB blocks (see copy_channel)
        encoder.CopyBufferToBuffer(staging, offsets[ch], dst, 0, std::min<uint64_t>(AURORA_ALIGN(size, 4096), capacity));
        copies = true;
      }
    };
    for (const auto& r : frame.retired) {
      put(r.buffer, r.capacity, r.channel);
    }
    for (uint32_t ch = 0; ch < 4; ++ch) {
      put(*bufs[ch], caps[ch], ch);
    }
  }
  gpu_decode::mirror_upload(frame.mirrorSeq);  // guest RAM pages this frame's decodes may read in place, before them
  if (!frame.decodeArenas.empty()) {  // decode arenas: their bytes into the raw buffer, before the decodes read them
    gpu_decode::arena_upload(encoder, frame.decodeArenas);
    copies = true;
  }
  if (!frame.frameDecodes.empty() || !frame.frameTexDecodes.empty() || !frame.frameIndexDecodes.empty()) {
    // the frame's GPU decodes, inputs now on the GPU
    const webgpu::gpu_prof::Zone zone{encoder, "GPU decode"};
    tex_gpu_decode::encode(encoder, frame.frameTexBatch, frame.frameTexDecodes);
    gpu_decode::encode(encoder, frame.frameDecodes);
    gpu_decode::encode_indices(encoder, frame.frameIndexDecodes);
    // ops encoded before a mid-frame growth bound the retired vertex / index buffer: it gets the same vertices / indices
    for (const auto& r : frame.retired) {
      if (r.channel == 0u && !frame.frameDecodes.empty()) {
        auto list = frame.frameDecodes;
        for (auto& d : list) d.vertex = r.buffer;
        gpu_decode::encode(encoder, list);
      }
      if (r.channel == 2u && !frame.frameIndexDecodes.empty()) {
        auto list = frame.frameIndexDecodes;
        for (auto& d : list) d.index = r.buffer;
        gpu_decode::encode_indices(encoder, list);
      }
    }
    copies = true;
  }
  if (!frame.frameAiUpscales.empty()) {
    ai_upscale::encode_jobs(encoder, frame.frameAiUpscales);
    copies = true;
  }
  if (copies || webgpu::gpu_prof::mode() != 0) {
    static constexpr wgpu::CommandBufferDescriptor CommandBufferDescriptor{.label = "Frame upload"};
    const auto buffer = encoder.Finish(&CommandBufferDescriptor);
    g_queue.Submit(1, &buffer);
  }
}

static void encode_op(wgpu::CommandEncoder& cmd, FramePacket& frame, const FrameOp& op) {
  if (upload_once()) {
    grow_for_op(frame, op);
    copy_texture_uploads(cmd, frame, op);
  } else {
    copy_staging_to_high_water(cmd, frame, op);
  }
  switch (op.type) {
  case FrameOpType::RenderPass:
    if (op.renderPass != nullptr) {
      render(cmd, frame, *op.renderPass, op.index);
    }
    break;
  case FrameOpType::TextureCopy:
    if (op.textureCopy != nullptr) {
      const webgpu::gpu_prof::Zone zone{cmd, "Texture copy"};
      cmd.CopyTextureToTexture(&op.textureCopy->src, &op.textureCopy->dst, &op.textureCopy->size);
    }
    break;
  }
}

#ifdef AURORA_ENABLE_GXCORE
static void redraw_shadow(wgpu::CommandEncoder& cmd,FramePacket& frame,const RenderPass& source) {
  if(!source.styleShadow)return;
  const auto& target=*source.styleShadow;const auto& rect=source.styleShadowRect;
  const uint32_t samples=source.msaaSamples;
  struct Attachments {wgpu::Texture depth,color;wgpu::TextureView depthView,colorView;};
  static std::unordered_map<uint64_t,Attachments> cache;
  const uint64_t key=uint64_t(target.size.width)|(uint64_t(target.size.height)<<16)|(uint64_t(samples)<<32);
  auto& a=cache[key];
  if(!a.depth) {
    wgpu::TextureDescriptor d{.label="Anime shadow depth",.usage=wgpu::TextureUsage::RenderAttachment,
      .dimension=wgpu::TextureDimension::e2D,.size=target.size,.format=webgpu::g_graphicsConfig.depthFormat,.sampleCount=samples};
    a.depth=webgpu::g_device.CreateTexture(&d);a.depthView=a.depth.CreateView();
    if(samples>1) {d.label="Anime shadow MSAA";d.format=target.format;a.color=webgpu::g_device.CreateTexture(&d);a.colorView=a.color.CreateView();}
  }
  const wgpu::RenderPassColorAttachment color{.view=samples>1?a.colorView:target.attachmentTextureView,
    .resolveTarget=samples>1?target.attachmentTextureView:wgpu::TextureView{},
    .loadOp=wgpu::LoadOp::Clear,.storeOp=wgpu::StoreOp::Store,
    .clearValue=source.styleShadowMask?wgpu::Color{0,0,0,0}:wgpu::Color{1,1,1,1}};
  const wgpu::RenderPassDepthStencilAttachment depth{.view=a.depthView,.depthLoadOp=wgpu::LoadOp::Clear,
    .depthStoreOp=wgpu::StoreOp::Discard,.depthClearValue=gx::UseReversedZ?0.f:1.f};
  const wgpu::RenderPassDescriptor desc{.label="Anime shadow caster redraw",.colorAttachmentCount=1,
    .colorAttachments=&color,.depthStencilAttachment=&depth,
    .timestampWrites=webgpu::gpu_prof::pass_writes("Anime shadow caster redraw")};
  auto pass=cmd.BeginRenderPass(&desc);g_currentPipeline=UINTPTR_MAX;gxcore::begin_pass(pass);
  pass.SetBindGroup(0,g_staticBindGroup);pass.SetBindGroup(2,gx::g_emptyTextureBindGroup);
  const bool fullTarget=bool(source.styleShadowMask);
  const float ox=fullTarget?0.f:float(rect.x),oy=fullTarget?0.f:float(rect.y);
  const float sx=float(target.size.width)/float(fullTarget?source.targetSize.width:rect.width);
  const float sy=float(target.size.height)/float(fullTarget?source.targetSize.height:rect.height);
  for(const auto& c:source.commands) {
    if(c.type==CommandType::SetViewport) {
      const auto& v=c.data.setViewport;
      // Initial unused full-EFB viewport commands may precede the shadow viewport.
      if(!fullTarget && (v.left<float(rect.x)-0.01f || v.top<float(rect.y)-0.01f || v.left+v.width>float(rect.x+rect.width)+0.01f || v.top+v.height>float(rect.y+rect.height)+0.01f))continue;
      pass.SetViewport((v.left-ox)*sx,(v.top-oy)*sy,v.width*sx,v.height*sy,
        gx::UseReversedZ?1.f-v.zfar:v.znear,gx::UseReversedZ?1.f-v.znear:v.zfar);
    } else if(c.type==CommandType::SetScissor) {
      const auto& sc=c.data.setScissor;
      const int64_t x0=std::max<int64_t>(rect.x,sc.x),y0=std::max<int64_t>(rect.y,sc.y);
      const int64_t x1=std::min<int64_t>(int64_t(rect.x)+rect.width,int64_t(sc.x)+sc.width),y1=std::min<int64_t>(int64_t(rect.y)+rect.height,int64_t(sc.y)+sc.height);
      const uint32_t x=uint32_t(std::clamp(std::floor((x0-ox)*sx),0.f,float(target.size.width)));
      const uint32_t y=uint32_t(std::clamp(std::floor((y0-oy)*sy),0.f,float(target.size.height)));
      const uint32_t r=uint32_t(std::clamp(std::ceil((x1-ox)*sx),float(x),float(target.size.width)));
      const uint32_t b=uint32_t(std::clamp(std::ceil((y1-oy)*sy),float(y),float(target.size.height)));
      pass.SetScissorRect(x,y,r-x,b-y);
    } else if(c.type==CommandType::Draw && c.data.draw.type==ShaderType::GXCore)gxcore::render(c.data.draw.gxcoreDraw,pass,frame.subDraws);
  }
  pass.End();
  if(source.styleShadowMask){
    const tex_copy_conv::ConvRequest conversion{
      .fmt=GX_CTF_R4,.srcView=source.styleShadow->sampleTextureView,
      .uniformRange=source.styleShadowCrop,.dst=source.styleShadowMask,
      .sampleFilter=tex_copy_conv::SampleFilter::Linear};
    tex_copy_conv::run(cmd,conversion);
  }
}
#endif
static void render(wgpu::CommandEncoder& cmd, FramePacket& frame, RenderPass& passInfo, uint32_t passIndex) {
  ZoneScoped;
  if (!passInfo.sealed) {
    return;
  }
  if (!passInfo.offscreen && (passInfo.clearColor || passInfo.clearDepth)) g_styleHistory.resetStyle();

  for (const auto& conv : passInfo.paletteConvs) {
    tex_palette_conv::run(cmd, conv);
  }
  tex_gpu_decode::encode(cmd, passInfo.texBatch, passInfo.texDecodes);  // cached textures: needed by later passes too
  if (!passInfo.aiUpscales.empty()) ai_upscale::encode_jobs(cmd, passInfo.aiUpscales);
  if (!passInfo.observable && !passInfo.resolveTarget && !passInfo.offscreen) {
    // Skip intermediate EFB render passes without observable output.
    if (passInfo.stylePictureEnd) g_styleHistory.resetStyle();
    return;
  }
  gpu_decode::encode(cmd, passInfo.gpuDecodes);  // the staging copy for this op is done: inputs and outputs are on the GPU
  gpu_decode::encode_indices(cmd, passInfo.gpuIndexDecodes);

  const std::array attachments{
      wgpu::RenderPassColorAttachment{
          .view = passInfo.colorView,
          .resolveTarget = passInfo.resolveView,
          .loadOp = passInfo.colorLoadOp != wgpu::LoadOp::Undefined
                        ? passInfo.colorLoadOp
                        : (passInfo.clearColor ? wgpu::LoadOp::Clear : wgpu::LoadOp::Load),
          .storeOp = passInfo.orderedPixels ? wgpu::StoreOp::Store : passInfo.colorStoreOp,
          .clearValue =
              {
                  .r = passInfo.clearColorValue.x(),
                  .g = passInfo.clearColorValue.y(),
                  .b = passInfo.clearColorValue.z(),
                  .a = passInfo.clearColorValue.w(),
              },
      },
  };
  wgpu::RenderPassDepthStencilAttachment depthStencilAttachment{};
  const wgpu::RenderPassDepthStencilAttachment* depthStencilAttachmentPtr = nullptr;
  if (passInfo.depthStencilView) {
    depthStencilAttachment = {
        .view = passInfo.depthStencilView,
        .depthLoadOp = passInfo.hasDepth ? (passInfo.depthLoadOp != wgpu::LoadOp::Undefined
                                                ? passInfo.depthLoadOp
                                                : (passInfo.clearDepth ? wgpu::LoadOp::Clear : wgpu::LoadOp::Load))
                                         : wgpu::LoadOp::Undefined,
        .depthStoreOp = passInfo.hasDepth ? (passInfo.orderedPixels ? wgpu::StoreOp::Store : passInfo.depthStoreOp)
                                           : wgpu::StoreOp::Undefined,
        .depthClearValue = passInfo.clearDepthValue,
        .stencilLoadOp = passInfo.hasStencil ? passInfo.stencilLoadOp : wgpu::LoadOp::Undefined,
        .stencilStoreOp = passInfo.hasStencil ? (passInfo.orderedPixels ? wgpu::StoreOp::Store : passInfo.stencilStoreOp)
                                               : wgpu::StoreOp::Undefined,
        .stencilClearValue = passInfo.stencilClearValue,
    };
    depthStencilAttachmentPtr = &depthStencilAttachment;
  }
  const auto label = passInfo.label.empty() ? fmt::format("Render pass {}", passIndex)
                                            : fmt::format("{} {}", passInfo.label, passIndex);
  // SAGAS_GPU_PROF: timed under the pass's role, so the report adds the same kind of pass up across frames (the pass
  // index stays in the debug label), with its draw calls.
  const char* profName = passInfo.offscreen       ? "Offscreen"
                         : passInfo.resolveTarget ? (passInfo.observable ? "EFB->copy+display" : "EFB->copy")
                         : passInfo.observable    ? "EFB->display"
                                                  : "EFB";
  uint32_t profDraws = 0;
  // SAGAS_GPU_PROF=2: the pass under its index ("EFB#3->copy"), its drawn area (union of its scissor rects) and an
  // occlusion query over its draws (samples written / area = overdraw after depth test and discard).
  const bool diag = webgpu::gpu_prof::mode() == 2 && webgpu::gpu_prof::enabled();
  std::string diagName;
  ClipRect bbox{0, 0, 0, 0};
  if (webgpu::gpu_prof::enabled()) {
    bool haveScissor = false;
    int32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    for (const auto& command : passInfo.commands) {
      profDraws += command.type == CommandType::Draw ? 1u : 0u;
      if (diag && command.type == CommandType::SetScissor) {
        const ClipRect& r = command.data.setScissor;
        if (r.width <= 0 || r.height <= 0) continue;
        if (!haveScissor) { x0 = r.x; y0 = r.y; x1 = r.x + r.width; y1 = r.y + r.height; haveScissor = true; }
        else { x0 = std::min(x0, r.x); y0 = std::min(y0, r.y); x1 = std::max(x1, r.x + r.width); y1 = std::max(y1, r.y + r.height); }
      }
    }
    if (diag) {
      if (!haveScissor) { x1 = static_cast<int32_t>(passInfo.targetSize.width); y1 = static_cast<int32_t>(passInfo.targetSize.height); }
      x0 = std::max(x0, 0); y0 = std::max(y0, 0);
      x1 = std::min(x1, static_cast<int32_t>(passInfo.targetSize.width));
      y1 = std::min(y1, static_cast<int32_t>(passInfo.targetSize.height));
      bbox = ClipRect{x0, y0, std::max(0, x1 - x0), std::max(0, y1 - y0)};
      diagName = fmt::format("EFB#{}{}", passIndex, profName + 3);  // "EFB#3->copy"
      if (passInfo.offscreen) diagName = fmt::format("Offscreen#{}", passIndex);
    }
  }
  // An EFB pass with nothing to draw or clear (colour and depth loaded and stored as they are) changes nothing; only its
  // copy / snapshots below read the targets, so it is not encoded. Free on immediate-mode GPUs; on a tiler (Mali)
  // an empty Load/Store pass reads and writes back the whole target. SAGAS_KEEP_EMPTY_PASSES=1 encodes them.
  static const bool keepEmpty = NIMBUS_DEVENV("SAGAS_KEEP_EMPTY_PASSES") && NIMBUS_DEVENV("SAGAS_KEEP_EMPTY_PASSES")[0] == '1';
  bool emptyPass = !keepEmpty && !passInfo.offscreen && !passInfo.hasPost && !passInfo.hasStencil &&
                   passInfo.msaaSamples == 1 && attachments[0].loadOp == wgpu::LoadOp::Load &&
                   attachments[0].storeOp == wgpu::StoreOp::Store &&
                   (depthStencilAttachmentPtr == nullptr || !passInfo.hasDepth ||
                    (depthStencilAttachment.depthLoadOp == wgpu::LoadOp::Load &&
                     depthStencilAttachment.depthStoreOp == wgpu::StoreOp::Store));
  if (emptyPass) {
    for (const auto& command : passInfo.commands) {
      if (command.type == CommandType::Draw) { emptyPass = false; break; }
    }
  }
  const wgpu::PassTimestampWrites* profWrites =
      // A split render pass cannot span a single occlusion or timestamp query.
      (emptyPass || passInfo.orderedPixels) ? nullptr
                : webgpu::gpu_prof::pass_writes(diag ? std::string_view{diagName} : std::string_view{profName}, profDraws);
  uint32_t occIndex = UINT32_MAX;
  if (diag && profWrites != nullptr)
    (void)webgpu::gpu_prof::occlusion_for_last_pass(uint64_t(bbox.width) * uint64_t(bbox.height) *
                                                         std::max<uint32_t>(1u, passInfo.msaaSamples),
                                                     &occIndex);
  const wgpu::RenderPassDescriptor renderPassDescriptor{
      .label = label.c_str(),
      .colorAttachmentCount = attachments.size(),
      .colorAttachments = attachments.data(),
      .depthStencilAttachment = depthStencilAttachmentPtr,
      .occlusionQuerySet = occIndex != UINT32_MAX ? webgpu::gpu_prof::occlusion_set() : wgpu::QuerySet{},
      .timestampWrites = profWrites,
  };

  if (!emptyPass) {
    auto pass = cmd.BeginRenderPass(&renderPassDescriptor);
    if (occIndex != UINT32_MAX) pass.BeginOcclusionQuery(occIndex);
    render_pass(pass, frame, passInfo, &cmd, &renderPassDescriptor);
    if (occIndex != UINT32_MAX) pass.EndOcclusionQuery();
    pass.End();
  }
  if (diag) {  // per pass index, every 300 frames: what the pass is (pairs with the [gpu] EFB#k times)
    struct Info { uint64_t n = 0, draws = 0, traits[DrawTraitCount]{}, clearColor = 0, clearDepth = 0, area = 0, copies = 0;
                  ClipRect bbox{}, copyRect{}; uint32_t copyW = 0, copyH = 0, copyFmt = 0; const char* copyPath = ""; };
    static std::map<uint32_t, Info> infos;
    static uint64_t frames = 0;
    if (passIndex == 0 && ++frames == 300) {
      std::string line = fmt::format("[efb] last 300 frames, target {}x{} msaa {}, per pass index (frames, draws/frame,",
                                     passInfo.targetSize.width, passInfo.targetSize.height, passInfo.msaaSamples);
      line += " traits/frame: alphatest depthout blend zwrite noztest nocolor, clears c/d, drawn bbox, copy):";
      for (const auto& [k, in] : infos) {
        const double f = double(std::max<uint64_t>(in.n, 1));
        line += fmt::format(" | #{} x{} d{:.0f} t{:.0f}/{:.0f}/{:.0f}/{:.0f}/{:.0f}/{:.0f} clr{}/{} bbox {}x{}@{},{}", k, in.n,
                            in.draws / f, in.traits[0] / f, in.traits[1] / f, in.traits[2] / f, in.traits[3] / f,
                            in.traits[4] / f, in.traits[5] / f, in.clearColor, in.clearDepth, in.bbox.width,
                            in.bbox.height, in.bbox.x, in.bbox.y);
        if (in.copies)
          line += fmt::format(" copy {}x{}@{},{} -> {}x{} fmt {} {}", in.copyRect.width, in.copyRect.height, in.copyRect.x,
                              in.copyRect.y, in.copyW, in.copyH, in.copyFmt, in.copyPath);
      }
      std::fprintf(stderr, "%s\n", line.c_str());
      infos.clear();
      frames = 0;
    }
    Info& in = infos[passIndex];
    ++in.n;
    in.draws += passInfo.profDraws;
    for (uint32_t i = 0; i < DrawTraitCount; ++i) in.traits[i] += passInfo.profTraits[i];
    in.clearColor += passInfo.clearColor ? 1u : 0u;
    in.clearDepth += passInfo.clearDepth ? 1u : 0u;
    in.bbox = bbox;
    if (passInfo.resolveTarget) {
      ++in.copies;
      in.copyRect = passInfo.resolveRect;
      in.copyW = passInfo.resolveTarget->size.width;
      in.copyH = passInfo.resolveTarget->size.height;
      in.copyFmt = static_cast<uint32_t>(passInfo.resolveFormat);
      const bool conv = tex_copy_conv::needs_conversion(passInfo.resolveFormat);
      const bool scale = in.copyW != static_cast<uint32_t>(passInfo.resolveRect.width) ||
                         in.copyH != static_cast<uint32_t>(passInfo.resolveRect.height);
      in.copyPath = passInfo.copyFilter.params.active ? "filter" : conv ? "convert" : scale ? "scale" : "copy";
    }
  }

#ifdef AURORA_ENABLE_GXCORE
  redraw_shadow(cmd,frame,passInfo);
#endif
  if (passInfo.capturePlane) {
    const webgpu::gpu_prof::Zone zone{cmd, "Plane capture"};
    plane_capture::encode_color_snapshot(cmd, passInfo.copySourceTexture, passInfo.targetSize, passInfo.planeCaptureKey);
  }
  const bool depthConsumer=passInfo.hasPost || passInfo.captureDepthSnapshot ||
    (passInfo.resolveTarget && gx::is_depth_format(passInfo.resolveFormat));
  const auto sampledDepth=depthConsumer
    ? resolve_depth(cmd,passInfo.copySourceDepthView,passInfo.targetSize,passInfo.msaaSamples)
    : passInfo.copySourceDepthView;
  if(sampledDepth && passInfo.captureDepthSnapshot)
    depth_peek::encode_frame_snapshot(cmd,sampledDepth,passInfo.targetSize,1);
  // Effects and texture copies consume that same single-sample depth view.
#ifdef AURORA_ENABLE_GXCORE
  if (passInfo.hasPost) {
    gxcore::lfx_encode_post(cmd, passInfo.copySourceTexture, passInfo.colorView, sampledDepth,
                            passInfo.targetSize, passInfo.post, g_styleHistory.styleDraws, frame.subDraws,passInfo.resolveView,passInfo.copySourceDepthView);
    // Lighting reads the masks; deferred ink consumes them at picture end.
  }
#endif // Finish scene effects before exposing the EFB to texture-copy consumers.
  if (passInfo.stylePictureEnd) g_styleHistory.resetStyle();
  if (passInfo.resolveTarget) {
    const auto& dstSize = passInfo.resolveTarget->size;
    const bool needsConversion = tex_copy_conv::needs_conversion(passInfo.resolveFormat);
    const bool needsScaling = !passInfo.hasResolveDstOrigin &&
                              (dstSize.width != static_cast<uint32_t>(passInfo.resolveRect.width) ||
                               dstSize.height != static_cast<uint32_t>(passInfo.resolveRect.height));
    const bool isDepth = gx::is_depth_format(passInfo.resolveFormat);
    // Scaled copies sample linearly; 1:1 copies take texels as they are.
    const auto sampling = needsScaling ? tex_copy_conv::SampleFilter::Linear : tex_copy_conv::SampleFilter::Nearest;
    const auto& efbSize = passInfo.targetSize;
    const tex_copy_conv::ConvRequest convReq{
        .fmt = passInfo.resolveFormat,
        .srcView = isDepth ? sampledDepth : passInfo.copySourceView,
        .uniformRange = passInfo.resolveUniformRange,
        .dst = passInfo.resolveTarget,
        .sampleFilter = sampling,
        .copy = {.params = passInfo.copyFilter.params, .uniforms = passInfo.copyFilter.uniforms, .efb = efbSize,
                 .rect = passInfo.resolveRect},
    };
    // Order of preference: the copy-filter shader, a format conversion, a scaling blit, a plain texture copy.
    const bool filtered = passInfo.copyFilter.params.active && tex_copy_conv::encode_copy_filter(cmd, convReq);
    if (!filtered && needsConversion) {
      tex_copy_conv::run(cmd, convReq);
    } else if (!filtered && needsScaling) {
      tex_copy_conv::blit(cmd, convReq);
    } else if (!filtered) {
      const webgpu::gpu_prof::Zone zone{cmd, "EFB copy"};
      const wgpu::TexelCopyTextureInfo src{
          .texture = passInfo.copySourceTexture,
          .origin =
              wgpu::Origin3D{
                  .x = static_cast<uint32_t>(passInfo.resolveRect.x),
                  .y = static_cast<uint32_t>(passInfo.resolveRect.y),
              },
      };
      const wgpu::TexelCopyTextureInfo dst{
          .texture = passInfo.resolveTarget->texture,
          .origin =
              wgpu::Origin3D{
                  .x = passInfo.hasResolveDstOrigin ? passInfo.resolveDstX : 0u,
                  .y = passInfo.hasResolveDstOrigin ? passInfo.resolveDstY : 0u,
              },
      };
      const wgpu::Extent3D size{
          .width = static_cast<uint32_t>(passInfo.resolveRect.width),
          .height = static_cast<uint32_t>(passInfo.resolveRect.height),
          .depthOrArrayLayers = 1,
      };
      cmd.CopyTextureToTexture(&src, &dst, &size);
    }
  }
}

void after_submit() noexcept {
  // readbacks of the frame just submitted, in this order: depth peeks, EFB peeks, plane captures
  using Collect = void (*)();
  static constexpr Collect kCollect[] = {&depth_peek::after_submit, &efb_readback::after_submit,
                                         &plane_capture::after_submit};
  for (const Collect collect : kCollect) collect();
}

void gpu_synchronize() { render_worker::synchronize(); }

void after_present() noexcept {
  const auto now = PresentClock::now();
  const int64_t nowNs = timestamp_ns(now);
  const int64_t previousPresentNs = g_lastPresentNs.exchange(nowNs, std::memory_order_acq_rel);
  if (previousPresentNs != 0) {
    update_ema(g_presentPeriodNs, nowNs - previousPresentNs);
    const double presentPeriodMs =
        static_cast<double>(g_presentPeriodNs.load(std::memory_order_acquire)) / 1'000'000.0;
    TracyPlot("aurora: presentPeriodMs", presentPeriodMs);
  }
  std::lock_guard lock{g_presentStatsMutex};
  g_presentTimes.push_back(now);
  prune_present_times(now);
}

float calculate_fps() noexcept {
  const auto now = PresentClock::now();
  std::lock_guard lock{g_presentStatsMutex};
  prune_present_times(now);
  if (g_presentTimes.size() < 2) {
    return 0.f;
  }

  const auto elapsed = std::chrono::duration<float>(g_presentTimes.back() - g_presentTimes.front()).count();
  if (elapsed <= 0.f) {
    return 0.f;
  }
  return static_cast<float>(g_presentTimes.size() - 1) / elapsed;
}

static void render_pass(wgpu::RenderPassEncoder& pass, FramePacket& frame, const RenderPass& passInfo,
                        wgpu::CommandEncoder* encoder, const wgpu::RenderPassDescriptor* initial) {
  ZoneScoped;
  Viewport styleVp{0.f, 0.f, float(passInfo.targetSize.width), float(passInfo.targetSize.height), 0.f, 1.f};
  ClipRect styleSc{0, 0, int32_t(passInfo.targetSize.width), int32_t(passInfo.targetSize.height)};
  g_currentPipeline = UINTPTR_MAX;
#ifdef AURORA_ENABLE_GXCORE
  gxcore::begin_pass(pass);  // the palette slot buffer bound; SAGAS_BIND_ONCE state is per pass
#endif
#ifdef AURORA_GFX_DEBUG_GROUPS
  std::vector<std::string> lastDebugGroupStack;
#endif

  // Bind static bind group for the whole pass
  pass.SetBindGroup(0, g_staticBindGroup);
  pass.SetBindGroup(2, gx::g_emptyTextureBindGroup);

  for (const auto& cmd : passInfo.commands) {
#ifdef AURORA_GFX_DEBUG_GROUPS
    {
      size_t firstDiff = lastDebugGroupStack.size();
      for (size_t i = 0; i < lastDebugGroupStack.size(); ++i) {
        if (i >= cmd.debugGroupStack.size() || cmd.debugGroupStack[i] != lastDebugGroupStack[i]) {
          firstDiff = i;
          break;
        }
      }
      for (size_t i = firstDiff; i < lastDebugGroupStack.size(); ++i) {
        pass.PopDebugGroup();
      }
      for (size_t i = firstDiff; i < cmd.debugGroupStack.size(); ++i) {
        pass.PushDebugGroup(cmd.debugGroupStack[i].c_str());
      }
      lastDebugGroupStack = cmd.debugGroupStack;
    }
#endif
    switch (cmd.type) {
    case CommandType::SetViewport: {
      const auto& vp = cmd.data.setViewport;
      styleVp = vp;
      const float minDepth = gx::UseReversedZ ? 1.f - vp.zfar : vp.znear;
      const float maxDepth = gx::UseReversedZ ? 1.f - vp.znear : vp.zfar;
      pass.SetViewport(vp.left, vp.top, vp.width, vp.height, minDepth, maxDepth);
    } break;
    case CommandType::SetScissor: {
      const auto& sc = cmd.data.setScissor;
      const auto& size = passInfo.targetSize;
      const auto x = std::clamp(static_cast<uint32_t>(sc.x), 0u, size.width);
      const auto y = std::clamp(static_cast<uint32_t>(sc.y), 0u, size.height);
      const auto w = std::clamp(static_cast<uint32_t>(sc.width), 0u, size.width - x);
      const auto h = std::clamp(static_cast<uint32_t>(sc.height), 0u, size.height - y);
      styleSc={int32_t(x),int32_t(y),int32_t(w),int32_t(h)};
      pass.SetScissorRect(x, y, w, h);
    } break;
    case CommandType::Draw: {
      const auto& draw = cmd.data.draw;
#ifdef AURORA_ENABLE_GXCORE
      // our draw plans keep their pass bindings; any other draw binds its own buffers, so those are forgotten first
      if (draw.type == ShaderType::GXCore) {
        const auto& data = draw.gxcoreDraw;
        bool rendered = false;
        if (!data.priorChunk) {
          rendered = gxcore::render(data, pass, frame.subDraws);
        } else {
          // WebGPU forbids sampling the active attachment. Store it before
          // copying the current scissor to scratch, then resume with Load on
          // color and depth. Keep viewport, scissor and palette slot intact.
          ASSERT(encoder && initial, "Ordered GX operations need the owning command encoder");
          if (!encoder || !initial || styleSc.width <= 0 || styleSc.height <= 0) break;
          ClipRect capture = styleSc;
          const auto& bounds = data.priorBounds;
          if (bounds.x1 > bounds.x0 && bounds.y1 > bounds.y0) {
            const int x0 = std::max<int>(bounds.x0, styleSc.x);
            const int y0 = std::max<int>(bounds.y0, styleSc.y);
            const int x1 = std::min<int>(bounds.x1, styleSc.x + styleSc.width);
            const int y1 = std::min<int>(bounds.y1, styleSc.y + styleSc.height);
            if (x1 <= x0 || y1 <= y0) break;
            capture = {x0, y0, x1 - x0, y1 - y0};
          }
          auto color = initial->colorAttachments[0];
          color.loadOp = wgpu::LoadOp::Load;
          wgpu::RenderPassDepthStencilAttachment depth{};
          if (initial->depthStencilAttachment) {
            depth = *initial->depthStencilAttachment;
            if (passInfo.hasDepth) depth.depthLoadOp = wgpu::LoadOp::Load;
            if (passInfo.hasStencil) depth.stencilLoadOp = wgpu::LoadOp::Load;
          }
          const wgpu::RenderPassDescriptor resume{
              .label = "GX ordered pixel operation",
              .colorAttachmentCount = 1,
              .colorAttachments = &color,
              .depthStencilAttachment = initial->depthStencilAttachment ? &depth : nullptr,
          };
          const auto segment = [&](SubDraw part) {
            const uint32_t end = part.firstIndex + part.indexCount;
            for (; part.firstIndex < end; part.firstIndex += part.indexCount) {
              part.indexCount = std::min(end - part.firstIndex, data.priorChunk);
#ifdef AURORA_GFX_DEBUG_GROUPS
              for (size_t i = 0; i < lastDebugGroupStack.size(); ++i) pass.PopDebugGroup();
#endif
              pass.End();
              const auto prior = gxcore::snapshot_color(*encoder, passInfo.copySourceTexture,
                                                        passInfo.colorView, passInfo.msaaSamples, capture);
              pass = encoder->BeginRenderPass(&resume);
              g_currentPipeline = UINTPTR_MAX;
              gxcore::begin_pass(pass);
#ifdef AURORA_GFX_DEBUG_GROUPS
              for (const auto& label : lastDebugGroupStack) pass.PushDebugGroup(label.c_str());
#endif
              const uint32_t offset = data.tev ? 0 : data.pixelUniformRange.offset;
              pass.SetBindGroup(0, prior, 1, &offset);
              pass.SetBindGroup(2, gx::g_emptyTextureBindGroup);
              pass.SetViewport(styleVp.left, styleVp.top, styleVp.width, styleVp.height,
                               gx::UseReversedZ ? 1.f - styleVp.zfar : styleVp.znear,
                               gx::UseReversedZ ? 1.f - styleVp.znear : styleVp.zfar);
              pass.SetScissorRect(uint32_t(styleSc.x), uint32_t(styleSc.y),
                                  uint32_t(styleSc.width), uint32_t(styleSc.height));
              if (!gxcore::render(data, pass, frame.subDraws, &part)) return false;
            }
            return true;
          };
          if (data.subCount) {
            rendered = true;
            for (uint32_t i = 0; i < data.subCount && rendered; ++i)
              rendered = segment(frame.subDraws.at(data.subFirst + i));
          } else {
            rendered = segment({0, data.indexCount, 0});
          }
          pass.SetBindGroup(0, g_staticBindGroup);
        }
        if (rendered && draw.gxcoreDraw.stylePipeline && !passInfo.offscreen) {
          auto capture = draw.gxcoreDraw;
          capture.pipeline = capture.stylePipeline;
          capture.stylePipeline = 0;
          g_styleHistory.styleDraws.push_back({capture, styleVp, styleSc});
        }
        break;
      }
      if (draw.type != ShaderType::CopyFilter) gxcore::reset_pass_bindings();
#endif
      switch (draw.type) {
      case ShaderType::Clear: {
        ClipRect cleared;
        const bool executed=clear::render(draw.clear, pass, passInfo.targetSize,&cleared);
#ifdef AURORA_ENABLE_GXCORE
        if(executed && draw.clear.invalidatesStyle && !passInfo.offscreen)g_styleHistory.clipStyle(cleared);
#endif
      } break;
      case ShaderType::GX:
        gx::render(draw.gx, pass);
        break;
#ifdef AURORA_ENABLE_RMLUI
      case ShaderType::Rml:
        rmlui::render(draw.rml, pass);
        break;
#endif
      default:  // GXCore above; CopyFilter is a copy pass pipeline, never a draw command
        break;
      }
    } break;
    case CommandType::DebugMarker: {
#if defined(AURORA_GFX_DEBUG_GROUPS)
      pass.InsertDebugMarker(wgpu::StringView(g_debugMarkers[cmd.data.debugMarkerIndex]));
#endif
    } break;
    }
  }

#ifdef AURORA_GFX_DEBUG_GROUPS
  for (size_t i = 0; i < lastDebugGroupStack.size(); ++i) {
    pass.PopDebugGroup();
  }
#endif
}

void render_pass(const wgpu::RenderPassEncoder& pass, u32 idx) {
  auto& frame = current_frame_packet();
  auto current = pass;
  render_pass(current, frame, frame.renderPasses[idx], nullptr, nullptr);
}

bool bind_pipeline(PipelineRef ref, const wgpu::RenderPassEncoder& pass) {
  if (ref == g_currentPipeline) {
    return true;
  }
  wgpu::RenderPipeline pipeline;
  if (!get_pipeline(ref, pipeline)) {
    return false;
  }
  pass.SetPipeline(pipeline);
  g_currentPipeline = ref;
  return true;
}

// Warns once per channel when a frame's staging channel nears its mapped slice (75%) or outgrows it into heap memory.
static void warn_staging_pressure(const ByteBuffer& target, size_t mappedCap, std::string_view name) {
  static constexpr std::string_view kChannels[] = {"verts", "indices", "uniforms", "storage"};
  static uint8_t warned[5][2]{};  // [channel, other][near full, spilled]
  size_t slot = std::size(kChannels);
  for (size_t c = 0; c < std::size(kChannels); ++c)
    if (!name.empty() && kChannels[c][0] == name[0]) slot = c;
  if (target.is_owned()) {
    if (!std::exchange(warned[slot][1], 1))
      Log.warn("{} staging went to heap memory: {} bytes (owned capacity {}; the mapped slice holds {})", name,
               target.size(), target.capacity(), mappedCap);
    return;
  }
  if (mappedCap != 0 && target.size() * 4 >= mappedCap * 3 && !std::exchange(warned[slot][0], 1))
    Log.warn("{} staging at {} of its {} mapped bytes (75% or more)", name, target.size(), mappedCap);
}

// One staging channel of the frame being recorded: its bytes, the size of its mapped slice, its name (diagnostics).
struct Stage {
  ByteBuffer& bytes;
  size_t mapped;
  const char* name;
};
// Puts `length` bytes into `ch` at its next multiple of `alignment` (the gap zero-filled) and returns where: a copy of
// `data`, zeros when there is no data, or - with `out` - uninitialised room the caller fills through *out.
static Range stage(Stage ch, const uint8_t* data, size_t length, size_t alignment, uint8_t** out = nullptr) {
  ByteBuffer& b = ch.bytes;
  const size_t start = alignment != 0 ? AURORA_ALIGN(b.size(), alignment) : b.size();
  if (const size_t gap = start - b.size(); gap != 0) b.append_zeroes(gap);
  if (out != nullptr) {
    *out = length != 0 ? b.append_uninit(length) : b.data() + start;
  } else if (length != 0) {
    if (data != nullptr) b.append(data, length);
    else b.append_zeroes(length);
  }
  warn_staging_pressure(b, ch.mapped, ch.name != nullptr ? ch.name : "");
  return {static_cast<uint32_t>(start), static_cast<uint32_t>(length)};
}

Range push_verts(const uint8_t* data, size_t length, size_t alignment) {
  ZoneScoped;
  auto& frame = current_frame_packet();
  auto& verts = frame.verts;
  // A spill past the mapped slice copies the prefix back out of the MapWrite staging. That read can be slow on
  // discrete GPUs, but no spill has been seen in any run (the slice is sized for the worst frame), so the CPU
  // shadow every push used to keep for it (a second full copy of all vertex data, ~half of the GPU thread's
  // memmove) is gone.
  if (!verts.is_owned()) {
    const size_t begin = alignment ? AURORA_ALIGN(verts.size(), alignment) : verts.size();
    const size_t required = begin + length;
    if (required > verts.capacity()) {
      ByteBuffer owned;
      owned.reserve_extra(std::max(required, verts.capacity() * 2));
      owned.append(verts.data(), verts.size());
      verts = std::move(owned);
    }
  }
  return stage({verts, staging_layout().sizes[0], "verts"}, data, length, alignment);
}

Range reserve_verts_raw(size_t length, size_t alignment, uint8_t** out) {
  auto& verts = current_frame_packet().verts;
  if (!verts.is_owned()) {  // as push_verts: a spill copies the prefix out of the mapped slice
    const size_t begin = alignment ? AURORA_ALIGN(verts.size(), alignment) : verts.size();
    if (begin + length > verts.capacity()) {
      ByteBuffer owned;
      owned.reserve_extra(std::max(begin + length, verts.capacity() * 2));
      owned.append(verts.data(), verts.size());
      verts = std::move(owned);
    }
  }
  return stage({verts, staging_layout().sizes[0], "verts"}, nullptr, length, alignment, out);
}

Range reserve_storage_raw(size_t length, uint8_t** out) {
  return stage({current_frame_packet().storage, staging_layout().sizes[3], "storage"}, nullptr, length,
               g_cachedLimits.minStorageBufferOffsetAlignment, out);
}

uint32_t register_decode_arena(const std::shared_ptr<void>& arena, uint32_t maxSlots) {
  // compared by pointer: the only reference taken is the frame's, once per arena per frame (the count is shared with
  // the decode thread, so every copy moves a cache line between the two)
  auto& list = current_frame_packet().decodeArenas;
  for (size_t i = list.size(); i-- > 0;)
    if (list[i].first.get() == arena.get()) return list[i].second;
  if (list.size() >= maxSlots) return UINT32_MAX;
  const auto slot = static_cast<uint32_t>(list.size());
  list.emplace_back(arena, slot);
  return slot;
}

void add_gpu_index(uint32_t blockWord, uint32_t firstIndex, uint32_t indexCount, uint32_t bias) {
  if (g_currentRenderPass == UINT32_MAX || indexCount == 0u) return;
  if (upload_once()) current_frame_packet().frameIndexEntries.push_back({firstIndex, indexCount, blockWord, bias});
  else current_render_passes()[g_currentRenderPass].indexEntries.push_back({firstIndex, indexCount, blockWord, bias});
}

void add_gpu_decode(uint32_t blockWord, uint32_t outBaseWord, uint32_t vertexCount) {
  if (g_currentRenderPass == UINT32_MAX) return;
  if (upload_once()) current_frame_packet().frameDecodeEntries.push_back({blockWord, outBaseWord, vertexCount});
  else current_render_passes()[g_currentRenderPass].decodeEntries.push_back({blockWord, outBaseWord, vertexCount});
}

bool reserve_tex_decode_scratch(uint32_t bytes, uint32_t* offset) {
  constexpr uint32_t kFrameBudget = 64u << 20;
  if (g_currentRenderPass == UINT32_MAX) return false;
  auto& frame = current_frame_packet();
  if (current_render_passes()[g_currentRenderPass].sealed || bytes > kFrameBudget - frame.texScratchBytes) return false;
  *offset = frame.texScratchBytes;
  frame.texScratchBytes += (bytes + 255u) & ~255u;
  return true;
}

void add_tex_decode(const tex_gpu_decode::Job& job) {
  if (upload_once()) current_frame_packet().frameTexDecodes.push_back(job);
  else current_render_passes()[g_currentRenderPass].texDecodes.push_back(job);
}

void add_ai_upscale(const ai_upscale::Job& job) {
  if (g_recordingFrame == nullptr) return;
  if (upload_once()) current_frame_packet().frameAiUpscales.push_back(job);
  else if (g_currentRenderPass != UINT32_MAX) current_render_passes()[g_currentRenderPass].aiUpscales.push_back(job);
}

uint64_t current_frame_id() {
  return g_recordingFrame != nullptr ? g_recordingFrame->frameId : 0u;
}

Range push_indices(const uint8_t* data, size_t length, size_t alignment) {
  ZoneScoped;
  return stage({current_frame_packet().indices, staging_layout().sizes[2], "indices"}, data, length, alignment);
}

Range reserve_indices_raw(size_t length, size_t alignment, uint8_t** out) {
  return stage({current_frame_packet().indices, staging_layout().sizes[2], "indices"}, nullptr, length, alignment, out);
}

static uint64_t g_uniformReuseHits=0,g_uniformReuseBytes=0;
uint64_t uniform_reuse_hits() noexcept {return g_uniformReuseHits;}
uint64_t uniform_reuse_bytes() noexcept {return g_uniformReuseBytes;}
// Uniform pushes and dedup hits of blocks above 1 KB (the 3.4 KB vertex constants) apart from the small ones (pixel
// constants), so the dedup's worth per kind shows. AURORA_UNIFORM_DEDUP_MAX=<bytes>: blocks larger than that skip the
// dedup (no hash, no shadow copy; the bytes are uploaded again). Default: no limit (as before).
static uint64_t g_uniformLargePushes=0,g_uniformLargeHits=0,g_uniformSmallPushes=0,g_uniformSmallHits=0;
uint64_t uniform_large_pushes() noexcept {return g_uniformLargePushes;}
uint64_t uniform_large_hits() noexcept {return g_uniformLargeHits;}
uint64_t uniform_small_pushes() noexcept {return g_uniformSmallPushes;}
uint64_t uniform_small_hits() noexcept {return g_uniformSmallHits;}
// default 1024 since r44 (mini PC fps 1x +3.1%, exact): the 3.4 KB vertex constants dedup only 19%;
// AURORA_UNIFORM_DEDUP_MAX=0 = no limit (dedup every block, as before), other values = that limit in bytes
static size_t uniform_dedup_max(){static const size_t v=[]{const char* e=NIMBUS_DEVENV("AURORA_UNIFORM_DEDUP_MAX");if(!e||!*e)return size_t(1024);const size_t n=size_t(std::strtoull(e,nullptr,10));return n?n:SIZE_MAX;}();return v;}
Range push_uniform(const uint8_t* data, size_t length) {
  ZoneScoped;
  auto& frame=current_frame_packet();
  const bool large=length>1024;(large?g_uniformLargePushes:g_uniformSmallPushes)++;
  // Offset-based entries survive mapped-buffer spill/reallocation. Full-byte
  // comparison handles hash collisions and preserves exact shader constants.
  if(length&&length<=uniform_dedup_max()){
    if(frame.lastUniformValid&&frame.lastUniform.range.size==length&&
       std::memcmp(frame.uniformShadow.data()+frame.lastUniform.shadow,data,length)==0){++g_uniformReuseHits;g_uniformReuseBytes+=length;(large?g_uniformLargeHits:g_uniformSmallHits)++;return frame.lastUniform.range;}
    const auto hash=xxh3_hash_s(data,length,0);
    const auto it=frame.uniformCache.find(hash);
    if(it!=frame.uniformCache.end())for(const auto& entry:it->second){
      if(entry.range.size==length&&std::memcmp(frame.uniformShadow.data()+entry.shadow,data,length)==0){++g_uniformReuseHits;g_uniformReuseBytes+=length;(large?g_uniformLargeHits:g_uniformSmallHits)++;frame.lastUniform=entry;frame.lastUniformValid=true;return entry.range;}
    }
    const auto range=stage({frame.uniforms, staging_layout().sizes[1], "uniforms"}, data, length, g_cachedLimits.minUniformBufferOffsetAlignment);
    if(frame.uniformCacheEntries<4096 && length <= 16*1024*1024-frame.uniformCacheBytes){
      const uint32_t shadow=static_cast<uint32_t>(frame.uniformShadow.size());
      if(frame.uniformShadow.capacity()<shadow+length)frame.uniformShadow.reserve(std::max<size_t>(shadow+length,std::max<size_t>(1u<<20,frame.uniformShadow.capacity()*2)));
      frame.uniformShadow.insert(frame.uniformShadow.end(),data,data+length);
      frame.uniformCache[hash].push_back({range,shadow});frame.lastUniform={range,shadow};frame.lastUniformValid=true;
      ++frame.uniformCacheEntries;frame.uniformCacheBytes+=length;
    }
    return range;
  }
  return stage({frame.uniforms, staging_layout().sizes[1], "uniforms"}, data, length, g_cachedLimits.minUniformBufferOffsetAlignment);
}

Range push_uniform_reads(const uint8_t* data, size_t length, size_t read_end, size_t skip_begin, size_t skip_end) {
  if (read_end > length) read_end = length;
  if (skip_begin >= skip_end || skip_end > read_end) skip_begin = skip_end = read_end;
  if (length <= uniform_dedup_max() || (read_end == length && skip_begin == skip_end)) return push_uniform(data, length);
  static const bool poison = [] { const char* e = NIMBUS_DEVENV("AURORA_UNIFORM_POISON"); return e != nullptr && e[0] == '1'; }();
  // AURORA_UNIFORM_REUSE=0: no reuse. Otherwise a block whose read bytes equal the previous large block's (same read
  // layout) takes that block's range: the shader reads nothing else. Compared against a CPU copy (the frame's
  // uniform memory may be a mapped write-combined range, slow to read back).
  static const bool reuse = [] { const char* e = NIMBUS_DEVENV("AURORA_UNIFORM_REUSE"); return !(e != nullptr && e[0] == '0'); }();
  auto& frame = current_frame_packet();
  ++g_uniformLargePushes;
  if (reuse && frame.lastLargeValid && frame.lastLarge.size == length && frame.lastLargeEnd == read_end &&
      frame.lastLargeSkipBegin == skip_begin && frame.lastLargeSkipEnd == skip_end &&
      std::memcmp(frame.lastLargeBytes.data(), data, skip_begin) == 0 &&
      std::memcmp(frame.lastLargeBytes.data() + skip_end, data + skip_end, read_end - skip_end) == 0) {
    ++g_uniformReuseHits; g_uniformReuseBytes += length; ++g_uniformLargeHits;
    return frame.lastLarge;
  }
  auto& target = frame.uniforms;
  const size_t alignment = g_cachedLimits.minUniformBufferOffsetAlignment;
  if (alignment != 0) {
    const size_t at = target.size(), aligned = AURORA_ALIGN(at, alignment);
    if (aligned > at) target.append_zeroes(aligned - at);
  }
  const auto begin = target.size();
  uint8_t* dst = target.append_uninit(length);
  std::memcpy(dst, data, skip_begin);
  std::memcpy(dst + skip_end, data + skip_end, read_end - skip_end);
  if (poison) {
    std::memset(dst + skip_begin, 0xFF, skip_end - skip_begin);  // all-ones floats: NaN
    std::memset(dst + read_end, 0xFF, length - read_end);
  }
  warn_staging_pressure(target, staging_layout().sizes[1], "uniforms");
  const Range range{static_cast<uint32_t>(begin), static_cast<uint32_t>(length)};
  if (reuse) {
    frame.lastLargeBytes.assign(data, data + read_end);
    frame.lastLarge = range;
    frame.lastLargeEnd = static_cast<uint32_t>(read_end);
    frame.lastLargeSkipBegin = static_cast<uint32_t>(skip_begin);
    frame.lastLargeSkipEnd = static_cast<uint32_t>(skip_end);
    frame.lastLargeValid = true;
  }
  return range;
}

uint32_t push_subdraws(const SubDraw* subs, uint32_t count) {
  auto& a = current_frame_packet().subDraws;
  constexpr uint32_t K = SubDrawArena::kChunk;
  if (count == 0 || count > K) return UINT32_MAX;
  uint32_t first = a.count;
  if ((first & (K - 1)) + count > K) first = (first + K - 1) & ~(K - 1);  // the run stays in one chunk
  const uint32_t c = first >> SubDrawArena::kChunkBits;
  if (c >= SubDrawArena::kChunks) return UINT32_MAX;
  if (!a.chunks[c]) a.chunks[c] = std::make_unique<SubDraw[]>(K);
  std::copy(subs, subs + count, &a.chunks[c][first & (K - 1)]);
  a.count = first + count;
  return first;
}

Range push_storage(const uint8_t* data, size_t length) {
  ZoneScoped;
  return stage({current_frame_packet().storage, staging_layout().sizes[3], "storage"}, data, length,
               g_cachedLimits.minStorageBufferOffsetAlignment);
}

Range push_texture_data(const uint8_t* data, u32 bytesPerRow, u32 rowsPerImage) {
  // For CopyBufferToTexture, we need an alignment of 256 per row (see Dawn kTextureBytesPerRowAlignment)
  const auto copyBytesPerRow = AURORA_ALIGN(bytesPerRow, 256);
  const auto range =
      stage({current_frame_packet().textureUpload, staging_layout().sizes[4], "texture"}, nullptr, copyBytesPerRow * rowsPerImage, 256);
  u8* dst = current_frame_packet().textureUpload.data() + range.offset;
  for (u32 i = 0; i < rowsPerImage; ++i) {
    memcpy(dst, data, bytesPerRow);
    data += bytesPerRow;
    dst += copyBytesPerRow;
  }
  return range;
}

// The bind group cache belongs to the recording (GPU) thread: no lock. A reference is the cached bind group's handle
// itself, so the render worker uses it without looking anything up (the shared map and its lock were taken by both
// threads for every draw); the cache keeps the object alive until 32 frames after its last use.
BindGroupRef bind_group_ref(const WGPUBindGroupDescriptor& descriptor) {
  const auto id = xxh3_hash(descriptor);
  auto it = g_cachedBindGroups.find(id);
  if (it == g_cachedBindGroups.end()) {
    auto bg = wgpu::BindGroup::Acquire(wgpuDeviceCreateBindGroup(g_device.Get(), &descriptor));
    it = g_cachedBindGroups.emplace(id, CachedBindGroup{
                                           .bindGroup = std::move(bg),
                                           .lastUsedFrame = g_frameIndex,
                                       }).first;
  } else {
    it->second.lastUsedFrame = g_frameIndex;
  }
  return static_cast<BindGroupRef>(reinterpret_cast<std::uintptr_t>(it->second.bindGroup.Get()));
}

wgpu::BindGroup find_bind_group(BindGroupRef id) {
  return wgpu::BindGroup(reinterpret_cast<WGPUBindGroup>(static_cast<std::uintptr_t>(id)));
}

// Recording thread only, like the bind group cache.
wgpu::Sampler sampler_ref(const wgpu::SamplerDescriptor& descriptor) {
  const auto id = xxh3_hash(descriptor);
  auto it = g_cachedSamplers.find(id);
  if (it == g_cachedSamplers.end()) {
    it = g_cachedSamplers.try_emplace(id, g_device.CreateSampler(&descriptor)).first;
  }
  return it->second;
}

uint32_t align_uniform(uint32_t value) { return AURORA_ALIGN(value, g_cachedLimits.minUniformBufferOffsetAlignment); }

void insert_debug_marker(std::string label) {
#if defined(AURORA_GFX_DEBUG_GROUPS)
  auto idx = g_debugMarkers.size();
  g_debugMarkers.emplace_back(std::move(label));
  push_command(CommandType::DebugMarker, {.debugMarkerIndex = idx});
#endif
}

} // namespace aurora::gfx

void aurora::gfx::push_debug_group(std::string label) {
#if defined(AURORA_GFX_DEBUG_GROUPS)
  g_debugGroupStack.push_back(std::move(label));
#endif
}
void push_debug_group(const char* label) {
#ifdef AURORA_GFX_DEBUG_GROUPS
  aurora::gfx::g_debugGroupStack.emplace_back(label);
#endif
}
void pop_debug_group() {
#ifdef AURORA_GFX_DEBUG_GROUPS
  if (aurora::gfx::g_debugGroupStack.empty()) {
    aurora::gfx::Log.error("Debug group stack underflowed!");
    return;
  }

  aurora::gfx::g_debugGroupStack.pop_back();
#endif
}

const AuroraStats* aurora_get_stats() { return &aurora::gfx::g_stats; }
void aurora_pump_framebuffer_readback() {
  aurora::gfx::enqueue_process_events();
}
bool aurora_depth_readback_available() { return aurora::gfx::depth_peek::available(); }
// Depth resolution is deferred until the requested EFB pass has finished drawing.
void aurora_request_depth_readback() { aurora::gfx::depth_peek::request_plane(); }
namespace {
// A finished readback plane for the C API: false when none is ready, else every non-null out-parameter is filled.
template <class Texel, class Fetch>
bool hand_out_plane(Fetch fetch, const Texel** texels, uint32_t* width, uint32_t* height) {
  const Texel* plane = nullptr;
  uint32_t dims[2] = {0, 0};
  if (!fetch(&plane, &dims[0], &dims[1])) return false;
  if (texels) *texels = plane;
  if (width) *width = dims[0];
  if (height) *height = dims[1];
  return true;
}
}  // namespace
bool aurora_take_depth_readback(const uint32_t** out_z24, uint32_t* out_w, uint32_t* out_h) {
  return hand_out_plane<uint32_t>(
      [](const uint32_t** z, uint32_t* w, uint32_t* h) { return aurora::gfx::depth_peek::take_plane(z, w, h); },
      out_z24, out_w, out_h);
}
void aurora_set_continuous_framebuffer_readback(bool always_on) {
  namespace fbrb = aurora::gfx::efb_readback;
  fbrb::set_continuous(always_on);
}
void aurora_request_framebuffer_readback() {
  namespace fbrb = aurora::gfx::efb_readback;
  fbrb::request_grab();
}
bool aurora_peek_framebuffer_readback(const uint8_t** out_rgba, uint32_t* out_w, uint32_t* out_h) {
  return hand_out_plane<uint8_t>(
      [](const uint8_t** px, uint32_t* w, uint32_t* h) { return aurora::gfx::efb_readback::peek(px, w, h); },
      out_rgba, out_w, out_h);
}
bool aurora_take_framebuffer_readback(const uint8_t** out_rgba, uint32_t* out_w, uint32_t* out_h) {
  return hand_out_plane<uint8_t>(
      [](const uint8_t** px, uint32_t* w, uint32_t* h) { return aurora::gfx::efb_readback::take(px, w, h); },
      out_rgba, out_w, out_h);
}
float aurora_get_fps() { return aurora::gfx::calculate_fps(); }
