#pragma once

#include "../internal.hpp"
#include "../webgpu/gpu.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <type_traits>
#include <utility>

#include <aurora/gfx.h>
#include <aurora/math.hpp>
#include <aurora/compat/graphics/constants.h>
#include <webgpu/webgpu_cpp.h>
#define XXH_STATIC_LINKING_ONLY
#include <xxhash.h>

namespace aurora {
#if INTPTR_MAX == INT32_MAX
using HashType = XXH32_hash_t;
#else
using HashType = XXH64_hash_t;
#endif
static inline HashType xxh3_hash_s(const void* input, size_t len, HashType seed = 0) {
  return static_cast<HashType>(XXH3_64bits_withSeed(input, len, seed));
}
template <typename T>
static inline HashType xxh3_hash(const T& input, HashType seed = 0) {
  // Validate that the type has no padding bytes, which can easily cause
  // hash mismatches. This also disallows floats, but that's okay for us.
  static_assert(std::has_unique_object_representations_v<T>);
  return xxh3_hash_s(&input, sizeof(T), seed);
}

class Hasher {
public:
  explicit Hasher(const XXH64_hash_t seed = 0) {
    XXH3_INITSTATE(&state);
    XXH3_64bits_reset_withSeed(&state, seed);
  }

  void update(const void* data, const size_t size) { XXH3_64bits_update(&state, data, size); }

  template <typename T>
  void update(const T& data) {
    static_assert(std::has_unique_object_representations_v<T>);
    update(&data, sizeof(T));
  }

  [[nodiscard]] XXH64_hash_t digest() const { return XXH3_64bits_digest(&state); }

private:
  XXH3_state_t state;
};

class ByteBuffer {
public:
  ByteBuffer() noexcept = default;
  explicit ByteBuffer(size_t size) noexcept
  : m_data(static_cast<uint8_t*>(calloc(1, size))), m_length(size), m_capacity(size) {}
  explicit ByteBuffer(uint8_t* data, size_t size) noexcept : m_data(data), m_capacity(size), m_owned(false) {}
  ~ByteBuffer() noexcept {
    if (m_data != nullptr && m_owned) {
      free(m_data);
    }
  }
  ByteBuffer(ByteBuffer&& rhs) noexcept
  : m_data(rhs.m_data), m_length(rhs.m_length), m_capacity(rhs.m_capacity), m_owned(rhs.m_owned) {
    rhs.m_data = nullptr;
    rhs.m_length = 0;
    rhs.m_capacity = 0;
    rhs.m_owned = true;
  }
  ByteBuffer& operator=(ByteBuffer&& rhs) noexcept {
    if (m_data != nullptr && m_owned) {
      free(m_data);
    }
    m_data = rhs.m_data;
    m_length = rhs.m_length;
    m_capacity = rhs.m_capacity;
    m_owned = rhs.m_owned;
    rhs.m_data = nullptr;
    rhs.m_length = 0;
    rhs.m_capacity = 0;
    rhs.m_owned = true;
    return *this;
  }
  ByteBuffer(ByteBuffer const&) = delete;
  ByteBuffer& operator=(ByteBuffer const&) = delete;
  operator ArrayRef<uint8_t>() const noexcept { return {m_data, m_length}; }

  [[nodiscard]] uint8_t* data() noexcept { return m_data; }
  [[nodiscard]] const uint8_t* data() const noexcept { return m_data; }
  [[nodiscard]] size_t size() const noexcept { return m_length; }
  [[nodiscard]] bool empty() const noexcept { return m_length == 0; }

  void append(const void* data, size_t size) {
    resize(m_length + size, false);
    memcpy(m_data + m_length, data, size);
    m_length += size;
  }

  template <typename T>
  void append(const T& obj) {
    append(&obj, sizeof(T));
  }

  void append_zeroes(size_t size) {
    resize(m_length + size, true);
    m_length += size;
  }

  // Grows by `size` bytes without filling them (the caller writes every byte) and returns where they start.
  uint8_t* append_uninit(size_t size) {
    resize(m_length + size, false);
    uint8_t* at = m_data + m_length;
    m_length += size;
    return at;
  }

  void release() {
    if (m_data != nullptr && m_owned) {
      free(m_data);
    }
    m_data = nullptr;
    m_length = 0;
    m_capacity = 0;
    m_owned = true;
  }

  void clear() {
    m_length = 0;
  }

  // An owned copy of the contents.
  ByteBuffer clone() const {
    ByteBuffer copy{m_length};
    std::memcpy(copy.data(), m_data, m_length);
    return copy;
  }
  void reserve_extra(size_t size) { resize(m_length + size, true); }
  [[nodiscard]] bool is_owned() const noexcept { return m_owned; }
  [[nodiscard]] size_t capacity() const noexcept { return m_capacity; }

private:
  uint8_t* m_data = nullptr;
  size_t m_length = 0;
  size_t m_capacity = 0;
  bool m_owned = true;

  void resize(size_t size, bool zeroed) {
    if (size == 0) {
      clear();
    } else if (m_data == nullptr) {
      if (zeroed) {
        m_data = static_cast<uint8_t*>(calloc(1, size));
      } else {
        m_data = static_cast<uint8_t*>(malloc(size));
      }
      m_owned = true;
    } else if (size > m_capacity) {
      const size_t newCap = std::max(size, m_capacity * 2);
      uint8_t* grown = nullptr;
      if (!m_owned) {
        // borrowed bytes: the first heap copy takes them over (and owns the buffer from now on)
        grown = static_cast<uint8_t*>(malloc(newCap));
        if (!grown) abort();
        if (m_length != 0) memcpy(grown, m_data, m_length);
        if (zeroed && newCap > m_length) memset(grown + m_length, 0, newCap - m_length);
        m_owned = grown != nullptr;  // always: a failed allocation aborted
      } else {
        grown = static_cast<uint8_t*>(realloc(m_data, newCap));
        if (!grown) {
          abort();
        }
        if (zeroed && newCap > m_capacity) {
          memset(grown + m_capacity, 0, newCap - m_capacity);
        }
      }
      m_data = grown;
      m_capacity = newCap;
      return;
    } else {
      return;
    }
    m_capacity = size;
  }
};
} // namespace aurora

namespace aurora::gfx {
inline constexpr bool UseTextureBuffer = true;
inline constexpr uint64_t UniformBufferSize = 48 * 1024 * 1024;
inline constexpr uint64_t VertexBufferSize = 32 * 1024 * 1024;
inline constexpr uint64_t IndexBufferSize = 16 * 1024 * 1024;
inline constexpr uint64_t StorageBufferSize = 16 * 1024 * 1024;
// matrix-palette slot buffer (gxcore_draw.cpp begin_pass): u32 slot indices 0..PaletteSlotCount-1, stepped per instance
inline constexpr uint32_t PaletteSlotCount = 256;
inline constexpr uint64_t TextureUploadSize = 32 * 1024 * 1024;

extern AuroraStats g_stats;
extern uint32_t g_drawCallCount;
extern uint32_t g_mergedDrawCallCount;
extern wgpu::Buffer g_vertexBuffer;
extern wgpu::Buffer g_uniformBuffer;
extern wgpu::Buffer g_indexBuffer;
extern wgpu::Buffer g_storageBuffer;
extern wgpu::Buffer g_paletteSlotBuffer;
extern wgpu::BindGroupLayout g_staticBindGroupLayout;
extern wgpu::BindGroup g_staticBindGroup;
extern wgpu::BindGroupLayout g_uniformBindGroupLayout;
extern wgpu::BindGroup g_uniformBindGroup;
// A second view of the uniform buffer with a larger binding: gxcore matrix-palette (PNMTXIDX) draws, whose constants
// block carries 16 palette slots of 68 rows after VertexShaderConstants.
inline constexpr uint32_t LargeUniformSize = 24576;  // 3376 + 16 slots x 68 rows x 16 B = 20784, rounded up
extern wgpu::BindGroup g_uniformBindGroupLarge;

using BindGroupRef = HashType;
using PipelineRef = HashType;
using SamplerRef = HashType;
using ShaderRef = HashType;
struct Range {
  uint32_t offset = 0;
  uint32_t size = 0;

  bool operator==(const Range& rhs) const { return memcmp(this, &rhs, sizeof(*this)) == 0; }
  bool operator!=(const Range& rhs) const { return !(*this == rhs); }
};

struct ClipRect {
  int32_t x;
  int32_t y;
  int32_t width;
  int32_t height;

  bool operator==(const ClipRect& rhs) const { return memcmp(this, &rhs, sizeof(*this)) == 0; }
  bool operator!=(const ClipRect& rhs) const { return !(*this == rhs); }
};

using webgpu::Viewport;

struct TextureRef;
using TextureHandle = std::shared_ptr<TextureRef>;
using EndFrameCallback = std::function<void(wgpu::CommandEncoder&)>;

enum class ShaderType : uint8_t {
  Clear = 0,
  GX = 1,
  Rml = 2,
  GXCore = 3,      // our plans' draw pipelines (gxcore_draw.cpp)
  CopyFilter = 4,  // EFB copy filter (tex_copy_conv): cached, seeded and pre-compiled like GXCore
};

void initialize();
void shutdown();

// Live asynchronous GX: VI frame boundaries do not clear the EFB.
void set_preserve_efb_between_frames(bool preserve);
bool preserve_efb_between_frames();
// Display copies also YUYV-encode the frame into guest RAM (real XFB bytes),
// which costs a full framebuffer GPU->CPU readback per copy. Presentation uses
// the GPU copy either way; a client whose game never reads XFB RAM turns this
// off (no XFB copy to RAM).
void set_xfb_copy_to_ram(bool enabled);
bool xfb_copy_to_ram();
bool begin_frame();
void finish();
void end_frame(EndFrameCallback callback);
uint32_t current_frame() noexcept;
void render_pass(const wgpu::RenderPassEncoder& pass, uint32_t idx);
void after_submit() noexcept;
void gpu_synchronize();
void after_present() noexcept;
float calculate_fps() noexcept;
// Copy-filter switches handed to resolve_pass. Defaults: inactive, all switches off, unit gamma, zero filter rows.
struct EfbCopyFilterParams final {
  bool active{}, is_depth_copy{}, is_intensity{}, scale_by_half{};
  bool all_copy_filter_coefs_needed{}, copy_filter_can_overflow{}, apply_gamma{}, efb_has_alpha{};
  bool clamp_top{}, clamp_bottom{};
  float gamma_rcp{1.0f};
  std::uint32_t filter_row[3]{};
  std::uint32_t door_step{};  // core::screen_door_step: the picture has a screen-door mask the copy has to blend
};
// sampleRect (optional): the EFB rectangle the destination texture maps onto, when it differs from the copied
// rectangle `rect` (a placed copy, gxcore_draw.cpp); the EFB clear after the copy always takes `rect`.
// dstOrigin (optional): destination texel origin (x, y) inside `texture` when compositing a sub-rectangle
// (e.g. a split-screen GXCopyTex into a wider placed copy sharing the same row stride).
void resolve_pass(TextureHandle texture, ClipRect rect, bool clearColor, bool clearAlpha, bool clearDepth,
                  Vec4<float> clearColorValue, float clearDepthValue, GXTexFmt resolveFormat = GX_TF_RGBA8,
                  const ClipRect* sampleRect = nullptr, const ClipRect* dstOrigin = nullptr);
// A display copy was made: how much of the EFB counts as painted is kept over the last few seconds of them.
void note_display_copy();
// The current EFB pass's next resolve_pass applies the EFB copy filter `filter` (GX copies, gxcore_draw.cpp; an
// inactive filter leaves the copy unfiltered).
void set_copy_filter(const EfbCopyFilterParams& filter);

// Lighting FX post pass (gxcore_draw.cpp, LIGHTING_FX_STATUS.md): data staged on the record thread (push_uniform)
// for a pass encoded right after the current EFB pass ends. It reads the EFB depth as a texture and blends into the
// EFB colour; the EFB pass then resumes, loading colour and depth (one extra render-pass break).
struct PostPassData {
  Range uniforms;     // the post pass's uniform block in the frame's uniform buffer
  uint32_t count = 0; // instances (ki lights)
  uint32_t mode = 0;  // low byte: 1 ki lights, 8 debug views; bits 8+: world FX composite features (WorldFx >> 0)
};
// End the current EFB pass at this point (no resolve) with `post` encoded after it, and resume the EFB in a new pass.
// False (nothing changed) when the current pass is not the single-sample EFB.
bool split_efb_pass(const PostPassData& post);
// Clear encode-side style capture after the current display copy, including pictures with no post work.
void end_style_picture();
// Redraw only a validated shadow-copy pass into a larger display-only texture.
bool request_shadow_replay(TextureHandle target, ClipRect source,TextureHandle maskTarget={});
// The render-target-space viewport the next draw uses (the last set_viewport).
Viewport current_viewport() noexcept;
ClipRect current_scissor() noexcept;

struct ColorPassDescriptor {
  const char* label = nullptr;
  wgpu::TextureView colorView;
  wgpu::TextureView resolveView;
  wgpu::TextureView depthStencilView;
  wgpu::Extent3D targetSize;
  uint32_t sampleCount = 1;
  wgpu::LoadOp colorLoadOp = wgpu::LoadOp::Clear;
  wgpu::StoreOp colorStoreOp = wgpu::StoreOp::Store;
  wgpu::Color clearColor{0.f, 0.f, 0.f, 0.f};
  bool hasDepth = false;
  wgpu::LoadOp depthLoadOp = wgpu::LoadOp::Undefined;
  wgpu::StoreOp depthStoreOp = wgpu::StoreOp::Undefined;
  float depthClearValue = 0.f;
  bool hasStencil = false;
  wgpu::LoadOp stencilLoadOp = wgpu::LoadOp::Undefined;
  wgpu::StoreOp stencilStoreOp = wgpu::StoreOp::Undefined;
  uint32_t stencilClearValue = 0;
  bool observable = true;
};

void begin_color_pass(const ColorPassDescriptor& desc);
void end_color_pass();
void queue_texture_copy(wgpu::TexelCopyTextureInfo src, wgpu::TexelCopyTextureInfo dst, wgpu::Extent3D size);

void begin_offscreen(uint32_t width, uint32_t height);
void end_offscreen();
bool is_offscreen() noexcept;
uint32_t get_sample_count() noexcept;
uint32_t current_pass_index() noexcept;  // record thread: index of the open render pass (UINT32_MAX outside a frame)
void clear_caches() noexcept;

namespace tex_palette_conv {
struct ConvRequest;
} // namespace tex_palette_conv
void queue_palette_conv(tex_palette_conv::ConvRequest req);

Range push_verts(const uint8_t* data, size_t length, size_t alignment);
// GPU vertex decode (gpu_decode.cpp): reserve unfilled bytes in the frame's vertex / storage uploads (*out = where to
// write them), and record a decode dispatch on the render pass being recorded.
Range reserve_verts_raw(size_t length, size_t alignment, uint8_t** out);
Range reserve_storage_raw(size_t length, uint8_t** out);
// One plan's decode: block at storage word `blockWord`, output at vertex word `outBaseWord`, `vertexCount` vertices.
// Collected per pass (or per frame with AURORA_UPLOAD_ONCE) and run as one dispatch.
void add_gpu_decode(uint32_t blockWord, uint32_t outBaseWord, uint32_t vertexCount);
// GPU index generation: the plan whose block sits at storage word `blockWord` has index jobs; its indices occupy
// `indexCount` positions of the frame's index buffer from `firstIndex` (16-bit units), each job's indices get `bias`
// added (a merged draw's rebase). Collected and dispatched like add_gpu_decode, after it.
void add_gpu_index(uint32_t blockWord, uint32_t firstIndex, uint32_t indexCount, uint32_t bias);
// Unfilled room in the frame's index upload (*out = where to write the CPU's part of it).
Range reserve_indices_raw(size_t length, size_t alignment, uint8_t** out);
namespace gpu_decode {
struct Arena;
}
// GPU thread, while recording: the slot of decode arena `arena` in this frame's raw buffer (registered on first use;
// UINT32_MAX once the frame holds `maxSlots`). The frame upload copies each registered arena into its slot.
uint32_t register_decode_arena(const std::shared_ptr<void>& arena, uint32_t maxSlots);  // an Arena (the batch's own ref)
bool upload_once_enabled() noexcept;  // AURORA_UPLOAD_ONCE
// GPU texture decode (tex_gpu_decode.cpp): scratch rows for one decode on the current render pass (false: no open
// pass, or the pass's scratch budget is spent), then the job itself.
namespace tex_gpu_decode {
struct Job;
}
bool reserve_tex_decode_scratch(uint32_t bytes, uint32_t* offset);
void add_tex_decode(const tex_gpu_decode::Job& job);
namespace ai_upscale { struct Job; }
void add_ai_upscale(const ai_upscale::Job& job);
uint64_t current_frame_id();
template <typename T>
static Range push_verts(ArrayRef<T> data, size_t alignment) {
  return push_verts(reinterpret_cast<const uint8_t*>(data.data()), data.size() * sizeof(T), alignment);
}
Range push_indices(const uint8_t* data, size_t length, size_t alignment);
template <typename T>
static Range push_indices(ArrayRef<T> data, size_t alignment) {
  return push_indices(reinterpret_cast<const uint8_t*>(data.data()), data.size() * sizeof(T), alignment);
}
Range push_uniform(const uint8_t* data, size_t length);
// A uniform block of `length` bytes of which the shader reads only [0, read_end) less [skip_begin, skip_end): the
// whole range is reserved (same offsets and sizes as push_uniform) but only the read bytes are copied. No dedup (for
// blocks over the dedup size). AURORA_UNIFORM_POISON=1 fills the unread bytes with NaN (a check that they are unread).
Range push_uniform_reads(const uint8_t* data, size_t length, size_t read_end, size_t skip_begin, size_t skip_end);
// Cumulative counters; read on the recording thread.
// Matrix-palette multi-draw: one recorded draw (one pipeline, bind groups and uniform block) issued as several
// DrawIndexed calls, each with its own index range and firstInstance (the palette slot the vertex shader reads
// through instance_index). Stored per frame; a draw refers to them by (first, count).
struct SubDraw { uint32_t firstIndex; uint32_t indexCount; uint32_t firstInstance; };
// (t820 patch_subdraws.py) storage that never moves: the encode worker reads a frame's entries while the
// recording thread appends more (a std::vector reallocated under it). A run of one draw stays in one chunk.
struct SubDrawArena {
  static constexpr uint32_t kChunkBits = 12, kChunk = 1u << kChunkBits, kChunks = 1024;
  std::array<std::unique_ptr<SubDraw[]>, kChunks> chunks;
  uint32_t count = 0;
  const SubDraw& at(uint32_t i) const { return chunks[i >> kChunkBits][i & (kChunk - 1)]; }
};
uint32_t push_subdraws(const SubDraw* subs, uint32_t count);  // recording thread; returns the first entry's index
                                                              // (UINT32_MAX: no room, draw without sub-draws)
uint64_t uniform_reuse_hits() noexcept;
uint64_t uniform_reuse_bytes() noexcept;
uint64_t uniform_large_pushes() noexcept;  // blocks > 1 KB (vertex constants)
uint64_t uniform_large_hits() noexcept;
uint64_t uniform_small_pushes() noexcept;
uint64_t uniform_small_hits() noexcept;
template <typename T>
static Range push_uniform(const T& data) {
  return push_uniform(reinterpret_cast<const uint8_t*>(&data), sizeof(T));
}
Range push_storage(const uint8_t* data, size_t length);
template <typename T>
static Range push_storage(ArrayRef<T> data) {
  return push_storage(reinterpret_cast<const uint8_t*>(data.data()), data.size() * sizeof(T));
}
template <typename T>
static Range push_storage(const T& data) {
  return push_storage(reinterpret_cast<const uint8_t*>(&data), sizeof(T));
}
Range push_texture_data(const uint8_t* data, uint32_t bytesPerRow, uint32_t rowsPerImage);

template <typename State>
const State& get_state();
template <typename DrawData>
void push_draw_command(DrawData data);
#ifdef AURORA_ENABLE_GXCORE
namespace gxcore {
struct PlanDrawCmd;
}
// GPU thread: one of our draw plans' draws (gxcore_draw.cpp) into the current pass.
void record_gxcore_draw(const gxcore::PlanDrawCmd& draw);
#endif
// SAGAS_GPU_PROF=2 pass diagnostics: count one draw's traits on the current render pass (record thread).
enum DrawTrait : uint32_t {
  DrawTraitAlphaTest = 1u << 0,   // fragment shader discards (alpha test not constant-pass)
  DrawTraitDepthOut = 1u << 1,    // fragment shader writes depth (late Z)
  DrawTraitBlend = 1u << 2,
  DrawTraitDepthWrite = 1u << 3,
  DrawTraitNoDepthTest = 1u << 4,
  DrawTraitNoColor = 1u << 5,     // colour and alpha writes off (depth/stencil-only)
};
constexpr uint32_t DrawTraitCount = 6;
bool pass_diagnostics() noexcept;
void note_draw_traits(uint32_t traits) noexcept;
template <typename DrawData>
DrawData* get_last_draw_command();

template <typename PipelineConfig>
PipelineRef pipeline_ref(const PipelineConfig& config);
bool bind_pipeline(PipelineRef ref, const wgpu::RenderPassEncoder& pass);

BindGroupRef bind_group_ref(const WGPUBindGroupDescriptor& descriptor);
wgpu::BindGroup find_bind_group(BindGroupRef id);

wgpu::Sampler sampler_ref(const wgpu::SamplerDescriptor& descriptor);

uint32_t align_uniform(uint32_t value);

Vec2<uint32_t> get_render_target_size() noexcept;
void set_viewport(const Viewport& viewport) noexcept;
void set_scissor(const ClipRect& scissor) noexcept;

void push_debug_group(std::string label);
void insert_debug_marker(std::string label);
} // namespace aurora::gfx
