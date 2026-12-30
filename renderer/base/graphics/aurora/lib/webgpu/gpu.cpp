#include "../../../../include/nimbus/pipeline_events.hpp"  // 2.0 GS B1: every pipeline creation is counted (pipeline_events.hpp)
#include "../../../../include/nimbus/dev_env.hpp"   // 2.2 NOPROF: dev / capture / profiling switches, NULL in a final release renderer
#include "gpu.hpp"

#include <algorithm>
#if defined(__linux__) || defined(__ANDROID__)
#include <dlfcn.h>
#if defined(__ANDROID__)
#include <SDL3/SDL_video.h>
#include <SDL3/SDL_properties.h>
#endif
#endif
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <aurora/aurora.h>
#include <aurora/gfx.h>
#include <magic_enum.hpp>
#include <webgpu/webgpu_cpp.h>

#include "../gfx/common.hpp"
#include "../gfx/render_worker.hpp"
#include "../internal.hpp"
#include "../window.hpp"
#include "gpu_prof.hpp"

#ifdef WEBGPU_DAWN
#include "../dawn/BackendBinding.hpp"
#include "../dawn/TracyPlatform.hpp"
#include <dawn/native/DawnNative.h>
#endif

#if defined(_WIN32) && defined(WEBGPU_DAWN) && defined(AURORA_DAWN_C_ABI_ONLY)
#include <windows.h>
// Dawn's native descriptor constructor uses the MSVC C++ ABI. This POD mirrors
// the pinned Dawn descriptor's binary layout while calling only the C ABI.
struct NimbusDawnInstanceDescriptor {
  WGPUChainedStruct chain;
  uint32_t pathCount;
  const char* const* paths;
  void* platform;
  uint32_t validation;
  bool capture;
  WGPULoggingCallbackInfo logging;
};
static_assert(sizeof(NimbusDawnInstanceDescriptor) == 80, "Pinned Windows MSVC Dawn descriptor ABI changed");
static_assert(offsetof(NimbusDawnInstanceDescriptor, paths)==24 && offsetof(NimbusDawnInstanceDescriptor, validation)==40 && offsetof(NimbusDawnInstanceDescriptor, logging)==48, "Pinned Dawn descriptor offsets changed");
#endif

namespace aurora::gx {
void clear_copy_texture_cache() noexcept;
} // namespace aurora::gx
namespace aurora::gfx {
void clear_offscreen_cache();
} // namespace aurora::gfx

namespace aurora::webgpu {
static Module Log("aurora::gpu");

wgpu::Device g_device;
wgpu::Queue g_queue;
wgpu::Surface g_surface;
wgpu::BackendType g_backendType;
GraphicsConfig g_graphicsConfig;
TextureWithSampler g_frameBuffer;
TextureWithSampler g_frameBufferResolved;
TextureWithSampler g_depthBuffer;

// EFB -> XFB copy pipeline
static wgpu::BindGroupLayout g_CopyBindGroupLayout;
wgpu::RenderPipeline g_CopyPipeline;
wgpu::RenderPipeline g_GradedCopyPipeline;
wgpu::RenderPipeline g_CopyCropPipeline; wgpu::BindGroup g_CropBindGroup; static wgpu::Buffer g_CropUniformBuffer;   // LOOK (2.0)
wgpu::BindGroupLayout g_GradeBindGroupLayout;
wgpu::Buffer g_GradeUniformBuffer;
wgpu::BindGroup g_GradeBindGroup;
WGPUTextureView g_GradeLut = nullptr;
float g_GradeParams[4]{};
bool g_GradeOn = false;
wgpu::RenderPipeline g_CopyPremultipliedAlphaPipeline;
wgpu::BindGroup g_CopyBindGroup;
static AuroraSampler g_Resampler = SAMPLER_BILINEAR;
static wgpu::BindGroupLayout g_ResampleBindGroupLayout;
static wgpu::RenderPipeline g_ResamplePipeline;
static wgpu::Buffer g_ResampleUniformBuffer;
static TextureWithSampler g_resampledFrameBuffer;

static wgpu::Adapter g_adapter;
wgpu::Instance g_instance;
wgpu::AdapterInfo g_adapterInfo;
static wgpu::SurfaceCapabilities g_surfaceCapabilities;
bool g_hasCoreFeatures = false;
bool g_bcTexturesSupported = false;
bool g_astcTexturesSupported = false;
bool g_textureComponentSwizzleSupported = false;
static std::atomic_bool g_initialized = false;

namespace {

AuroraLogLevel wgpu_log_level(wgpu::LoggingType type) {
  switch (type) {
  case wgpu::LoggingType::Verbose:
    return LOG_DEBUG;
  case wgpu::LoggingType::Info:
    return LOG_INFO;
  case wgpu::LoggingType::Warning:
    return LOG_WARNING;
  case wgpu::LoggingType::Error:
    return LOG_ERROR;
  default:
    return LOG_FATAL;
  }
}

void wgpu_log(wgpu::LoggingType type, wgpu::StringView message) {
  Log.report(wgpu_log_level(type), "WebGPU message: {}", message);
}

struct ResampleUniformBlock {
  uint32_t samplerMode = 0;
  float frameWidth = 0.f;
  float frameHeight = 0.f;
};

constexpr std::string_view resampleShaderSource = R"(
struct Uniforms {
    sampler_mode: u32,
    frame_width: f32,
    frame_height: f32,
};

struct VertexOutput {
    @builtin(position) position: vec4<f32>,
    @location(0) uv: vec2<f32>,
};

@group(0) @binding(0) var<uniform> uniforms: Uniforms;
@group(0) @binding(1) var s: sampler;
@group(0) @binding(2) var t: texture_2d<f32>;

var<private> pos: array<vec2<f32>, 3> = array<vec2<f32>, 3>(
    vec2(-1.0, 1.0),
    vec2(-1.0, -3.0),
    vec2(3.0, 1.0),
);
var<private> uvs: array<vec2<f32>, 3> = array<vec2<f32>, 3>(
    vec2(0.0, 0.0),
    vec2(0.0, 2.0),
    vec2(2.0, 0.0),
);

@vertex
fn vs_main(@builtin(vertex_index) vtxIdx: u32) -> VertexOutput {
    var out: VertexOutput;
    out.position = vec4<f32>(pos[vtxIdx], 0.0, 1.0);
    out.uv = uvs[vtxIdx];
    return out;
}

// BEGIN AREA SAMPLER REGION

fn sample_by_pixel(pixel: vec2<i32>) -> vec4<f32> {
    let source_dims = textureDimensions(t);
    let max_coord = vec2<i32>(source_dims) - vec2<i32>(1, 1);
    let coord = clamp(pixel, vec2<i32>(0, 0), max_coord);
    return textureLoad(t, coord, 0);
}

fn sample_area(frag_position: vec4<f32>) -> vec4<f32> {
    let source_size = vec2<f32>(textureDimensions(t));
    let target_size = max(vec2<f32>(uniforms.frame_width, uniforms.frame_height), vec2<f32>(1.0, 1.0));

    let source_min = clamp((frag_position.xy - vec2<f32>(0.5, 0.5)) / target_size,
                           vec2<f32>(0.0, 0.0), vec2<f32>(1.0, 1.0)) * source_size;
    let source_max = clamp((frag_position.xy + vec2<f32>(0.5, 0.5)) / target_size,
                           vec2<f32>(0.0, 0.0), vec2<f32>(1.0, 1.0)) * source_size;

    let first_pixel = vec2<i32>(floor(source_min));
    let last_pixel = vec2<i32>(ceil(source_max));
    let max_iterations: i32 = 16;

    var avg_color = vec4<f32>(0.0, 0.0, 0.0, 0.0);
    var total_weight = 0.0;

    for (var iy: i32 = 0; iy < max_iterations; iy = iy + 1) {
        let source_y = first_pixel.y + iy;
        if (source_y < last_pixel.y) {
            let y0 = f32(source_y);
            let weight_y = max(min(source_max.y, y0 + 1.0) - max(source_min.y, y0), 0.0);

            for (var ix: i32 = 0; ix < max_iterations; ix = ix + 1) {
                let source_x = first_pixel.x + ix;
                if (source_x < last_pixel.x) {
                    let x0 = f32(source_x);
                    let weight_x = max(min(source_max.x, x0 + 1.0) - max(source_min.x, x0), 0.0);
                    let weight = weight_x * weight_y;
                    avg_color += weight * sample_by_pixel(vec2<i32>(source_x, source_y));
                    total_weight += weight;
                }
            }
        }
    }

    return avg_color / max(total_weight, 0.000001);
}

// END AREA SAMPLER REGION

@fragment
fn fs_main(in: VertexOutput) -> @location(0) vec4<f32> {
    var color = textureSample(t, s, in.uv);
    if (uniforms.sampler_mode == 1u) {
        color = sample_area(in.position);
    }
    return vec4(color.rgb, 1.0);
}
)"sv;

// After a present on GL/GLES: set the EGL swap interval of the presenting surface to the vsync setting (0 uncapped),
// which Dawn's EGL swap chain does not do. Needs Dawn's context current on this thread; tried after every present until
// it works (or 240 tries), and again whenever the vsync setting changes. Covers drivers without an env override
// (Android GLES). libEGL is found among the already loaded libraries (Dawn loads it).
#if defined(__ANDROID__)
// (t820 patch_gl_interval.py) the window Dawn presents to: swap interval straight on the ANativeWindow.
int android_set_swap_interval(int interval) {
  SDL_Window* w = window::get_sdl_window();
  if (!w) return -1;
  void* nw = SDL_GetPointerProperty(SDL_GetWindowProperties(w), SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, nullptr);
  if (!nw) return -1;
  using SetSI = int32_t (*)(void*, int32_t);
  static const SetSI set_si = [] {
    void* h = dlopen("libnativewindow.so", RTLD_NOW);
    return h ? reinterpret_cast<SetSI>(dlsym(h, "ANativeWindow_setSwapInterval")) : SetSI{};
  }();
  if (set_si) return set_si(nw, interval);
  struct NativeWindowAbi {   // system/window.h: android_native_base_t, then the window fields
    int magic, version; void* reserved[4]; void (*incRef)(void*); void (*decRef)(void*);
    uint32_t flags; int minSwapInterval, maxSwapInterval; float xdpi, ydpi; intptr_t oem[4];
    int (*setSwapInterval)(void*, int);
  };
  auto* abi = static_cast<NativeWindowAbi*>(nw);
  constexpr int kMagic = ('_' << 24) | ('w' << 16) | ('n' << 8) | 'd';
  if (abi->magic != kMagic || !abi->setSwapInterval) return -1;
  return abi->setSwapInterval(nw, interval);
}
#endif
void gl_after_present_impl() {
#if defined(__linux__) || defined(__ANDROID__)
  if (g_backendType != wgpu::BackendType::OpenGL && g_backendType != wgpu::BackendType::OpenGLES) {
    return;
  }
  const int want = g_config.vsync ? 1 : 0;
#if defined(__ANDROID__)
  {  // (t820) Dawn's EGL context is not current here: set the interval on the window itself
    static int android_applied = -1, presents = 0;
    if (want != android_applied || ++presents >= 600) {
      presents = 0;
      const int r = android_set_swap_interval(want);
      if (r == 0 && want != android_applied) Log.info("swap interval {} on the Android window (vsync {})", want, want ? "on" : "off");
      else if (r != 0 && want != android_applied) Log.warn("swap interval {} on the Android window failed ({})", want, r);
      if (r == 0) android_applied = want;
    }
    return;
  }
#endif
  // Linux: nothing to do here. The EGL swap interval is set by Dawn's swap chain from the present mode
  // (best_present_mode); an eglSwapInterval from this thread could not work: Dawn leaves no context current.
  (void)want;
#endif
}

wgpu::PresentMode best_present_mode(bool vsync) {
  const auto supports = [](const wgpu::PresentMode candidate) {
    for (size_t i = 0; i < g_surfaceCapabilities.presentModeCount; ++i) {
      if (g_surfaceCapabilities.presentModes[i] == candidate) {
        return true;
      }
    }
    return false;
  };
  // Dawn's EGL swap chain (OpenGL / OpenGL ES) sets the EGL swap interval when the surface is configured: 0 for
  // Immediate, 1 for every other mode (SwapChainEGL::Initialize). So on those backends Immediate is the uncapped
  // mode and Fifo the vsync mode; Mailbox would keep the display rate. The vsync setting reconfigures the surface
  // (window.cpp), so a change applies through the same path at run time.
  const bool egl = g_backendType == wgpu::BackendType::OpenGL || g_backendType == wgpu::BackendType::OpenGLES;
  // PERF diagnostics (2026-11-05): AURORA_PRESENT_MODE=immediate|mailbox|fifo forces the mode when the surface supports it.
  if (const char* e = NIMBUS_DEVENV("AURORA_PRESENT_MODE")) {
    const std::string m = e;
    const wgpu::PresentMode want = m == "immediate" ? wgpu::PresentMode::Immediate : m == "mailbox" ? wgpu::PresentMode::Mailbox : wgpu::PresentMode::Fifo;
    if (supports(want)) return want;
  }
  if (vsync) {
    if (!egl && supports(wgpu::PresentMode::FifoRelaxed)) {
      return wgpu::PresentMode::FifoRelaxed;
    }
  } else {
    if (egl && supports(wgpu::PresentMode::Immediate)) {
      return wgpu::PresentMode::Immediate;
    }
#if defined(_WIN32)
    // 2.4: on Windows the vsync-off default is FIFO, windowed and fullscreen. Mailbox there is composited by
    // DWM ("Composed: Copy with GPU GDI"), which drops about a third of the pictures a game makes: PresentMon on the RTX 5070, shipped
    // 2.3.5 UN5 fight 43.8 displayed/s fullscreen and 38.5 windowed of ~60 made, Tag Team 16.8 / 18.3 of 29.97;
    // FIFO took Independent Flip and displayed every picture. The vsync menu option keeps its meaning (on: FifoRelaxed above).
    if (supports(wgpu::PresentMode::Fifo)) {
      return wgpu::PresentMode::Fifo;
    }
#endif
    // Dawn only disables CAMetalLayer displaySyncEnabled for Immediate on Metal
    if (g_backendType != wgpu::BackendType::Metal && supports(wgpu::PresentMode::Mailbox)) {
      return wgpu::PresentMode::Mailbox;
    }
    if (supports(wgpu::PresentMode::Immediate)) {
      return wgpu::PresentMode::Immediate;
    }
  }
  return wgpu::PresentMode::Fifo;
}

wgpu::TextureFormat to_linear(wgpu::TextureFormat format) {
  if (format == wgpu::TextureFormat::RGBA8UnormSrgb) {
    return wgpu::TextureFormat::RGBA8Unorm;
  }
  if (format == wgpu::TextureFormat::BGRA8UnormSrgb) {
    return wgpu::TextureFormat::BGRA8Unorm;
  }
  return format;
}

wgpu::TextureFormat best_surface_format() {
  if (g_surfaceCapabilities.formatCount == 0) {
    return wgpu::TextureFormat::Undefined;
  }
  for (size_t i = 0; i < g_surfaceCapabilities.formatCount; ++i) {
    const auto format = to_linear(g_surfaceCapabilities.formats[i]);
    if (format == wgpu::TextureFormat::RGBA8Unorm || format == wgpu::TextureFormat::BGRA8Unorm) {
      return format;
    }
  }
  return g_surfaceCapabilities.formats[0];
}

uint32_t sampler_mode(AuroraSampler sampler) noexcept {
  switch (sampler) {
  case SAMPLER_AREA:
    return 1;
  case SAMPLER_BILINEAR:
  default:
    return 0;
  }
}

uint32_t viewport_extent(float value) noexcept {
  return std::max(1u, static_cast<uint32_t>(std::lround(std::max(value, 1.f))));
}

} // namespace

void gl_after_present() { gl_after_present_impl(); }

TextureWithSampler create_render_texture(uint32_t width, uint32_t height, bool multisampled) {
  const wgpu::Extent3D size{
      .width = width,
      .height = height,
      .depthOrArrayLayers = 1,
  };
  const auto format = g_graphicsConfig.surfaceConfiguration.format;
  uint32_t sampleCount = 1;
  if (multisampled) {
    sampleCount = g_graphicsConfig.msaaSamples;
  }
  if (width == 0 || height == 0) {
    Log.fatal("Invalid render texture size! {}x{}, multisampled {}, format {}", width, height,
              static_cast<uint32_t>(format), multisampled);
  }
  const wgpu::TextureDescriptor textureDescriptor{
      .label = "Render texture",
      .usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopySrc |
               wgpu::TextureUsage::CopyDst,
      .dimension = wgpu::TextureDimension::e2D,
      .size = size,
      .format = format,
      .mipLevelCount = 1,
      .sampleCount = sampleCount,
  };
  auto texture = g_device.CreateTexture(&textureDescriptor);

  constexpr wgpu::TextureViewDescriptor viewDescriptor{
      .label = "Render texture view",
      .dimension = wgpu::TextureViewDimension::e2D,
  };
  auto view = texture.CreateView(&viewDescriptor);

  constexpr wgpu::SamplerDescriptor samplerDescriptor{
      .label = "Render sampler",
      .addressModeU = wgpu::AddressMode::ClampToEdge,
      .addressModeV = wgpu::AddressMode::ClampToEdge,
      .addressModeW = wgpu::AddressMode::ClampToEdge,
      .magFilter = wgpu::FilterMode::Linear,
      .minFilter = wgpu::FilterMode::Linear,
      .mipmapFilter = wgpu::MipmapFilterMode::Linear,
      .lodMinClamp = 0.f,
      .lodMaxClamp = 1000.f,
      .maxAnisotropy = 1,
  };
  auto sampler = g_device.CreateSampler(&samplerDescriptor);

  return {
      .texture = std::move(texture),
      .view = std::move(view),
      .size = size,
      .format = format,
      .sampler = std::move(sampler),
  };
}

const TextureWithSampler& present_source() noexcept {
  return g_graphicsConfig.msaaSamples > 1 ? g_frameBufferResolved : g_frameBuffer;
}

void set_resampler(AuroraSampler sampler) noexcept {
  switch (sampler) {
  case SAMPLER_AREA:
  case SAMPLER_BILINEAR:
    g_Resampler = sampler;
    return;
  default:
    g_Resampler = SAMPLER_BILINEAR;
    return;
  }
}

AuroraSampler get_resampler() noexcept { return g_Resampler; }

static TextureWithSampler g_presentOverride;
void set_present_override(const TextureWithSampler& source) noexcept { g_presentOverride = source; }
TextureWithSampler present_override() noexcept { return g_presentOverride; }

Viewport calculate_present_viewport(uint32_t surface_width, uint32_t surface_height, uint32_t content_width,
                                    uint32_t content_height) noexcept {
  if (surface_width == 0 || surface_height == 0 || content_width == 0 || content_height == 0) {
    return {};
  }

  uint32_t viewport_width = surface_width;
  uint32_t viewport_height = std::min<uint32_t>(
      surface_height, std::max<uint32_t>(1u, static_cast<uint32_t>(std::lround(static_cast<double>(viewport_width) *
                                                                               static_cast<double>(content_height) /
                                                                               static_cast<double>(content_width)))));
  if (viewport_height == surface_height) {
    viewport_width = std::min<uint32_t>(
        surface_width, std::max<uint32_t>(1u, static_cast<uint32_t>(std::lround(static_cast<double>(viewport_height) *
                                                                                static_cast<double>(content_width) /
                                                                                static_cast<double>(content_height)))));
  }

  return {
      .left = static_cast<float>((surface_width - viewport_width) / 2),
      .top = static_cast<float>((surface_height - viewport_height) / 2),
      .width = static_cast<float>(viewport_width),
      .height = static_cast<float>(viewport_height),
      .znear = 0.f,
      .zfar = 1.f,
  };
}

static TextureWithSampler create_depth_texture(uint32_t width, uint32_t height) {
  const wgpu::Extent3D size{
      .width = width,
      .height = height,
      .depthOrArrayLayers = 1,
  };
  const auto format = g_graphicsConfig.depthFormat;
  const wgpu::TextureDescriptor textureDescriptor{
      .label = "Depth texture",
      .usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding,
      .dimension = wgpu::TextureDimension::e2D,
      .size = size,
      .format = format,
      .mipLevelCount = 1,
      .sampleCount = g_graphicsConfig.msaaSamples,
  };
  auto texture = g_device.CreateTexture(&textureDescriptor);

  const wgpu::TextureViewDescriptor viewDescriptor{
      .label = "Depth texture view",
      .dimension = wgpu::TextureViewDimension::e2D,
  };
  auto view = texture.CreateView(&viewDescriptor);

  const wgpu::SamplerDescriptor samplerDescriptor{
      .label = "Depth sampler",
      .addressModeU = wgpu::AddressMode::ClampToEdge,
      .addressModeV = wgpu::AddressMode::ClampToEdge,
      .addressModeW = wgpu::AddressMode::ClampToEdge,
      .magFilter = wgpu::FilterMode::Linear,
      .minFilter = wgpu::FilterMode::Linear,
      .mipmapFilter = wgpu::MipmapFilterMode::Linear,
      .lodMinClamp = 0.f,
      .lodMaxClamp = 1000.f,
      .maxAnisotropy = 1,
  };
  auto sampler = g_device.CreateSampler(&samplerDescriptor);

  return {
      .texture = std::move(texture),
      .view = std::move(view),
      .size = size,
      .format = format,
      .sampler = std::move(sampler),
  };
}

void create_copy_pipeline() {
  wgpu::ShaderSourceWGSL sourceDescriptor{};
  // Desktop GL (Dawn + Mesa): the blit to the window's default framebuffer
  // applies a linear->sRGB encode, which washes the picture out. Decode here
  // so the two cancel. AURORA_GL_SRGB_FIX=0 disables it.
  const char* fixEnv = NIMBUS_DEVENV("AURORA_GL_SRGB_FIX");
#if defined(__ANDROID__)
  // 2.2.1 Android hotfix 2: Android's OpenGL ES presents the picture as it is (no encode at the end), so the decode only darkened it
  // A second decode darkens HUD colors. Android keeps the original values.
  (void)fixEnv;
  const bool glDecode = false;
#else
  const bool glDecode = (g_backendType == wgpu::BackendType::OpenGL || g_backendType == wgpu::BackendType::OpenGLES) &&
                        !(fixEnv && fixEnv[0] == '0');
#endif
  static std::string copyShader;
  copyShader = std::string(glDecode ? "const kDecode: bool = true;\n" : "const kDecode: bool = false;\n") + R"""(
fn decode(c: vec3<f32>) -> vec3<f32> {
    if (!kDecode) { return c; }
    return select(pow((c + 0.055) / 1.055, vec3(2.4)), c / 12.92, c <= vec3(0.04045));
}
@group(0) @binding(0)
var efb_sampler: sampler;
@group(0) @binding(1)
var efb_texture: texture_2d<f32>;

struct VertexOutput {
    @builtin(position) pos: vec4<f32>,
    @location(0) uv: vec2<f32>,
};

var<private> pos: array<vec2<f32>, 3> = array<vec2<f32>, 3>(
    vec2(-1.0, 1.0),
    vec2(-1.0, -3.0),
    vec2(3.0, 1.0),
);
var<private> uvs: array<vec2<f32>, 3> = array<vec2<f32>, 3>(
    vec2(0.0, 0.0),
    vec2(0.0, 2.0),
    vec2(2.0, 0.0),
);

@vertex
fn vs_main(@builtin(vertex_index) vtxIdx: u32) -> VertexOutput {
    var out: VertexOutput;
    out.pos = vec4<f32>(pos[vtxIdx], 0.0, 1.0);
    out.uv = uvs[vtxIdx];
    return out;
}

@fragment
fn fs_opaque(in: VertexOutput) -> @location(0) vec4<f32> {
    let color = textureSample(efb_texture, efb_sampler, in.uv);
    return vec4(decode(color.rgb), 1.0);
}
// The world-FX colour grade at the present (window resolution, free): the composite's LUT term, moved here 2026-10-31.
// grade: x strength, y saturation, z contrast, w split toning.
struct Grade { grade: vec4<f32> };
@group(1) @binding(0) var<uniform> grade_u: Grade;
@group(1) @binding(1) var grade_sampler: sampler;
@group(1) @binding(2) var grade_lut: texture_3d<f32>;
@fragment
fn fs_graded(in: VertexOutput) -> @location(0) vec4<f32> {
    let c = decode(textureSample(efb_texture, efb_sampler, in.uv).rgb);
    let g = grade_u.grade;
    let y = dot(c, vec3(0.299, 0.587, 0.114));
    var graded = mix(vec3(y), c, g.y);
    graded = (graded - 0.5) * (1.0 + g.z) + 0.5;
    graded += g.w * (vec3(-0.2, 0.0, 0.45) * (1.0 - smoothstep(0.1, 0.6, y)) + vec3(0.4, 0.12, -0.15) * smoothstep(0.45, 0.95, y));
    let mapped = textureSampleLevel(grade_lut, grade_sampler, clamp(graded, vec3(0.0), vec3(1.0)) * (15.0 / 16.0) + 0.5 / 16.0, 0.0).rgb;
    return vec4(mix(c, mapped, g.x), 1.0);
}

@fragment
fn fs_premultiplied_alpha(in: VertexOutput) -> @location(0) vec4<f32> {
    let color = textureSample(efb_texture, efb_sampler, in.uv);
    return vec4(decode(color.rgb), color.a);
}
)""";
  sourceDescriptor.code = copyShader.c_str();
  const wgpu::ShaderModuleDescriptor moduleDescriptor{
      .nextInChain = &sourceDescriptor,
      .label = "XFB Copy Module",
  };
  auto module = nimbus::pipes::timed_module(nimbus::pipes::kPost, "present", [&] { return g_device.CreateShaderModule(&moduleDescriptor); });
  const std::array bindGroupLayoutEntries{
      wgpu::BindGroupLayoutEntry{
          .binding = 0,
          .visibility = wgpu::ShaderStage::Fragment,
          .sampler =
              wgpu::SamplerBindingLayout{
                  .type = wgpu::SamplerBindingType::Filtering,
              },
      },
      wgpu::BindGroupLayoutEntry{
          .binding = 1,
          .visibility = wgpu::ShaderStage::Fragment,
          .texture =
              wgpu::TextureBindingLayout{
                  .sampleType = wgpu::TextureSampleType::Float,
                  .viewDimension = wgpu::TextureViewDimension::e2D,
              },
      },
  };
  const wgpu::BindGroupLayoutDescriptor bindGroupLayoutDescriptor{
      .entryCount = bindGroupLayoutEntries.size(),
      .entries = bindGroupLayoutEntries.data(),
  };
  g_CopyBindGroupLayout = g_device.CreateBindGroupLayout(&bindGroupLayoutDescriptor);
  const wgpu::PipelineLayoutDescriptor layoutDescriptor{
      .bindGroupLayoutCount = 1,
      .bindGroupLayouts = &g_CopyBindGroupLayout,
  };
  auto pipelineLayout = g_device.CreatePipelineLayout(&layoutDescriptor);

  const auto make_copy_pipeline = [&](const char* label, const char* fragmentEntryPoint,
                                      const wgpu::BlendState* blend) {
    const std::array colorTargets{wgpu::ColorTargetState{
        .format = g_graphicsConfig.surfaceConfiguration.format,
        .blend = blend,
        .writeMask = wgpu::ColorWriteMask::All,
    }};
    const wgpu::FragmentState fragmentState{
        .module = module,
        .entryPoint = fragmentEntryPoint,
        .targetCount = colorTargets.size(),
        .targets = colorTargets.data(),
    };
    const wgpu::RenderPipelineDescriptor pipelineDescriptor{
        .label = label,
        .layout = pipelineLayout,
        .vertex =
            wgpu::VertexState{
                .module = module,
                .entryPoint = "vs_main",
            },
        .primitive =
            wgpu::PrimitiveState{
                .topology = wgpu::PrimitiveTopology::TriangleList,
            },
        .multisample =
            wgpu::MultisampleState{
                .count = 1,
                .mask = UINT32_MAX,
            },
        .fragment = &fragmentState,
    };
    return nimbus::pipes::timed(nimbus::pipes::kPost, "present-copy", nullptr, 0, [&] { return g_device.CreateRenderPipeline(&pipelineDescriptor); });
  };
  g_CopyPipeline = make_copy_pipeline("XFB Copy Pipeline", "fs_opaque", nullptr);
  {  // the graded copy: the same module with a second bind group (grade params, sampler, 3D LUT)
    const std::array gradeEntries{
        wgpu::BindGroupLayoutEntry{.binding = 0, .visibility = wgpu::ShaderStage::Fragment, .buffer = {.type = wgpu::BufferBindingType::Uniform, .minBindingSize = 16}},
        wgpu::BindGroupLayoutEntry{.binding = 1, .visibility = wgpu::ShaderStage::Fragment, .sampler = {.type = wgpu::SamplerBindingType::Filtering}},
        wgpu::BindGroupLayoutEntry{.binding = 2, .visibility = wgpu::ShaderStage::Fragment, .texture = {.sampleType = wgpu::TextureSampleType::Float, .viewDimension = wgpu::TextureViewDimension::e3D}},
    };
    const wgpu::BindGroupLayoutDescriptor gbld{.label = "XFB grade", .entryCount = gradeEntries.size(), .entries = gradeEntries.data()};
    g_GradeBindGroupLayout = g_device.CreateBindGroupLayout(&gbld);
    const std::array layouts{g_CopyBindGroupLayout, g_GradeBindGroupLayout};
    const wgpu::PipelineLayoutDescriptor gpld{.label = "XFB graded copy", .bindGroupLayoutCount = layouts.size(), .bindGroupLayouts = layouts.data()};
    const auto gradeLayout = g_device.CreatePipelineLayout(&gpld);
    const std::array colorTargets{wgpu::ColorTargetState{.format = g_graphicsConfig.surfaceConfiguration.format, .writeMask = wgpu::ColorWriteMask::All}};
    const wgpu::FragmentState fragmentState{.module = module, .entryPoint = "fs_graded", .targetCount = colorTargets.size(), .targets = colorTargets.data()};
    wgpu::RenderPipelineDescriptor pd;
    pd.label = "XFB Graded Copy Pipeline"; pd.layout = gradeLayout; pd.fragment = &fragmentState;
    pd.vertex.module = module; pd.vertex.entryPoint = "vs_main";
    pd.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
    pd.multisample.count = 1; pd.multisample.mask = UINT32_MAX;
    g_GradedCopyPipeline = nimbus::pipes::timed(nimbus::pipes::kPost, "graded-copy", nullptr, 0, [&] { return g_device.CreateRenderPipeline(&pd); });
    const wgpu::BufferDescriptor ubd{.label = "XFB grade params", .usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst, .size = 16};
    g_GradeUniformBuffer = g_device.CreateBuffer(&ubd);
  }
  {  // LOOK (2.0): a picture that sits in the top-left part of a larger texture (gecore's look picture has the game target's size and grid).
     // Its own small module, so the copy module above is unchanged; used only when an override's crop is not full.
    static std::string cropShader;
    cropShader = std::string(glDecode ? "const kDecode: bool = true;\n" : "const kDecode: bool = false;\n") + R"""(
fn decode(c: vec3<f32>) -> vec3<f32> {
    if (!kDecode) { return c; }
    return select(pow((c + 0.055) / 1.055, vec3(2.4)), c / 12.92, c <= vec3(0.04045));
}
@group(0) @binding(0) var efb_sampler: sampler;
@group(0) @binding(1) var efb_texture: texture_2d<f32>;
@group(1) @binding(0) var<uniform> crop: vec4<f32>;
struct VertexOutput { @builtin(position) pos: vec4<f32>, @location(0) uv: vec2<f32> };
var<private> pos: array<vec2<f32>, 3> = array<vec2<f32>, 3>(vec2(-1.0, 1.0), vec2(-1.0, -3.0), vec2(3.0, 1.0));
var<private> uvs: array<vec2<f32>, 3> = array<vec2<f32>, 3>(vec2(0.0, 0.0), vec2(0.0, 2.0), vec2(2.0, 0.0));
@vertex fn vs_main(@builtin(vertex_index) vtxIdx: u32) -> VertexOutput {
    var out: VertexOutput; out.pos = vec4<f32>(pos[vtxIdx], 0.0, 1.0); out.uv = uvs[vtxIdx]; return out;
}
@fragment fn fs_crop(in: VertexOutput) -> @location(0) vec4<f32> {
    let half = 0.5 / vec2<f32>(textureDimensions(efb_texture));
    let uv = clamp(crop.xy + in.uv * crop.zw, crop.xy + half, crop.xy + crop.zw - half);
    return vec4(decode(textureSample(efb_texture, efb_sampler, uv).rgb), 1.0);
}
)""";
    wgpu::ShaderSourceWGSL csrc{}; csrc.code = cropShader.c_str();
    const wgpu::ShaderModuleDescriptor cmd{.nextInChain = &csrc, .label = "XFB Crop Copy Module"};
    const auto cmodule = nimbus::pipes::timed_module(nimbus::pipes::kPost, "present", [&] { return g_device.CreateShaderModule(&cmd); });
    const wgpu::BindGroupLayoutEntry ce{.binding = 0, .visibility = wgpu::ShaderStage::Fragment, .buffer = {.type = wgpu::BufferBindingType::Uniform, .minBindingSize = 16}};
    const wgpu::BindGroupLayoutDescriptor cbld{.label = "XFB crop", .entryCount = 1, .entries = &ce};
    const auto cropLayout = g_device.CreateBindGroupLayout(&cbld);
    const std::array layouts{g_CopyBindGroupLayout, cropLayout};
    const wgpu::PipelineLayoutDescriptor cpld{.label = "XFB crop copy", .bindGroupLayoutCount = layouts.size(), .bindGroupLayouts = layouts.data()};
    const auto cpl = g_device.CreatePipelineLayout(&cpld);
    const std::array colorTargets{wgpu::ColorTargetState{.format = g_graphicsConfig.surfaceConfiguration.format, .writeMask = wgpu::ColorWriteMask::All}};
    const wgpu::FragmentState fragmentState{.module = cmodule, .entryPoint = "fs_crop", .targetCount = colorTargets.size(), .targets = colorTargets.data()};
    wgpu::RenderPipelineDescriptor pd;
    pd.label = "XFB Crop Copy Pipeline"; pd.layout = cpl; pd.fragment = &fragmentState;
    pd.vertex.module = cmodule; pd.vertex.entryPoint = "vs_main";
    pd.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
    pd.multisample.count = 1; pd.multisample.mask = UINT32_MAX;
    g_CopyCropPipeline = nimbus::pipes::timed(nimbus::pipes::kPost, "copy-crop", nullptr, 0, [&] { return g_device.CreateRenderPipeline(&pd); });
    const wgpu::BufferDescriptor ubd{.label = "XFB crop rect", .usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst, .size = 16};
    g_CropUniformBuffer = g_device.CreateBuffer(&ubd);
    const wgpu::BindGroupEntry be{.binding = 0, .buffer = g_CropUniformBuffer, .size = 16};
    const wgpu::BindGroupDescriptor bgd{.label = "XFB crop", .layout = cropLayout, .entryCount = 1, .entries = &be};
    g_CropBindGroup = g_device.CreateBindGroup(&bgd);
  }

  const wgpu::BlendState premultipliedAlphaBlend{
      .color =
          {
              .operation = wgpu::BlendOperation::Add,
              .srcFactor = wgpu::BlendFactor::One,
              .dstFactor = wgpu::BlendFactor::OneMinusSrcAlpha,
          },
      .alpha =
          {
              .operation = wgpu::BlendOperation::Add,
              .srcFactor = wgpu::BlendFactor::One,
              .dstFactor = wgpu::BlendFactor::OneMinusSrcAlpha,
          },
  };
  g_CopyPremultipliedAlphaPipeline =
      make_copy_pipeline("XFB Premultiplied Alpha Copy Pipeline", "fs_premultiplied_alpha", &premultipliedAlphaBlend);
}

void create_resample_pipeline() {
  wgpu::ShaderSourceWGSL sourceDescriptor{};
  sourceDescriptor.code = resampleShaderSource;
  const wgpu::ShaderModuleDescriptor moduleDescriptor{
      .nextInChain = &sourceDescriptor,
      .label = "Present Resample Module",
  };
  auto module = nimbus::pipes::timed_module(nimbus::pipes::kPost, "present", [&] { return g_device.CreateShaderModule(&moduleDescriptor); });
  const std::array colorTargets{wgpu::ColorTargetState{
      .format = g_graphicsConfig.surfaceConfiguration.format,
      .writeMask = wgpu::ColorWriteMask::All,
  }};
  const wgpu::FragmentState fragmentState{
      .module = module,
      .entryPoint = "fs_main",
      .targetCount = colorTargets.size(),
      .targets = colorTargets.data(),
  };
  const std::array bindGroupLayoutEntries{
      wgpu::BindGroupLayoutEntry{
          .binding = 0,
          .visibility = wgpu::ShaderStage::Fragment,
          .buffer =
              wgpu::BufferBindingLayout{
                  .type = wgpu::BufferBindingType::Uniform,
              },
      },
      wgpu::BindGroupLayoutEntry{
          .binding = 1,
          .visibility = wgpu::ShaderStage::Fragment,
          .sampler =
              wgpu::SamplerBindingLayout{
                  .type = wgpu::SamplerBindingType::Filtering,
              },
      },
      wgpu::BindGroupLayoutEntry{
          .binding = 2,
          .visibility = wgpu::ShaderStage::Fragment,
          .texture =
              wgpu::TextureBindingLayout{
                  .sampleType = wgpu::TextureSampleType::Float,
                  .viewDimension = wgpu::TextureViewDimension::e2D,
              },
      },
  };
  const wgpu::BindGroupLayoutDescriptor bindGroupLayoutDescriptor{
      .entryCount = bindGroupLayoutEntries.size(),
      .entries = bindGroupLayoutEntries.data(),
  };
  g_ResampleBindGroupLayout = g_device.CreateBindGroupLayout(&bindGroupLayoutDescriptor);
  const wgpu::PipelineLayoutDescriptor layoutDescriptor{
      .bindGroupLayoutCount = 1,
      .bindGroupLayouts = &g_ResampleBindGroupLayout,
  };
  auto pipelineLayout = g_device.CreatePipelineLayout(&layoutDescriptor);
  const wgpu::RenderPipelineDescriptor pipelineDescriptor{
      .label = "Present Resample Pipeline",
      .layout = pipelineLayout,
      .vertex =
          wgpu::VertexState{
              .module = module,
              .entryPoint = "vs_main",
          },
      .primitive =
          wgpu::PrimitiveState{
              .topology = wgpu::PrimitiveTopology::TriangleList,
          },
      .multisample =
          wgpu::MultisampleState{
              .count = 1,
              .mask = UINT32_MAX,
          },
      .fragment = &fragmentState,
  };
  g_ResamplePipeline = nimbus::pipes::timed(nimbus::pipes::kPost, "resample", nullptr, 0, [&] { return g_device.CreateRenderPipeline(&pipelineDescriptor); });

  const wgpu::BufferDescriptor uniformBufferDescriptor{
      .label = "Present Resample Uniform Buffer",
      .usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::Uniform,
      .size = AURORA_ALIGN(sizeof(ResampleUniformBlock), 16),
  };
  g_ResampleUniformBuffer = g_device.CreateBuffer(&uniformBufferDescriptor);
}

// The present's colour grade: on with a LUT view + sampler + params (strength, saturation, contrast, split), off with no view.
void set_present_grade(const wgpu::TextureView& lut, const wgpu::Sampler& sampler, const float params[4]) {
  if (!lut || !g_GradedCopyPipeline) { g_GradeOn = false; return; }
  if (g_GradeLut != lut.Get() || !g_GradeBindGroup) {
    const std::array entries{wgpu::BindGroupEntry{.binding = 0, .buffer = g_GradeUniformBuffer, .size = 16},
                             wgpu::BindGroupEntry{.binding = 1, .sampler = sampler}, wgpu::BindGroupEntry{.binding = 2, .textureView = lut}};
    const wgpu::BindGroupDescriptor bgd{.label = "XFB grade", .layout = g_GradeBindGroupLayout, .entryCount = entries.size(), .entries = entries.data()};
    g_GradeBindGroup = g_device.CreateBindGroup(&bgd);
    g_GradeLut = lut.Get();
  }
  if (!std::equal(params, params + 4, g_GradeParams)) { std::copy_n(params, 4, g_GradeParams); g_queue.WriteBuffer(g_GradeUniformBuffer, 0, g_GradeParams, sizeof g_GradeParams); }
  g_GradeOn = true;
}
bool present_grade_on() noexcept { return g_GradeOn; }
void set_present_crop(const float crop[4]) { if (g_CropUniformBuffer) g_queue.WriteBuffer(g_CropUniformBuffer, 0, crop, 16); }   // LOOK (2.0)
wgpu::BindGroup create_copy_bind_group(const TextureWithSampler& source) {
  const std::array bindGroupEntries{
      wgpu::BindGroupEntry{
          .binding = 0,
          .sampler = source.sampler,
      },
      wgpu::BindGroupEntry{
          .binding = 1,
          .textureView = source.view,
      },
  };
  wgpu::BindGroupDescriptor group{};
  group.layout = g_CopyBindGroupLayout;
  group.entries = bindGroupEntries.data();
  group.entryCount = bindGroupEntries.size();
  return g_device.CreateBindGroup(&group);
}

const TextureWithSampler& resample_present_source(const wgpu::CommandEncoder& encoder, const Viewport& viewport) {
  // The presented picture rescaled to the viewport's whole-pixel size (target re-made when size or format change).
  const auto& source = present_source();
  const uint32_t width = viewport_extent(viewport.width), height = viewport_extent(viewport.height);
  if (!g_resampledFrameBuffer.view || g_resampledFrameBuffer.size.width != width ||
      g_resampledFrameBuffer.size.height != height || g_resampledFrameBuffer.format != source.format) {
    g_resampledFrameBuffer = create_render_texture(width, height, false);
  }

  const ResampleUniformBlock uniform{
      .samplerMode = sampler_mode(g_Resampler),
      .frameWidth = static_cast<float>(width),
      .frameHeight = static_cast<float>(height),
  };
  ASSERT(gfx::render_worker::is_worker_thread(), "Present resample queue write must run on the render worker");
  g_queue.WriteBuffer(g_ResampleUniformBuffer, 0, &uniform, sizeof(uniform));

  const std::array bindGroupEntries{
      wgpu::BindGroupEntry{
          .binding = 0,
          .buffer = g_ResampleUniformBuffer,
          .size = AURORA_ALIGN(sizeof(ResampleUniformBlock), 16),
      },
      wgpu::BindGroupEntry{
          .binding = 1,
          .sampler = source.sampler,
      },
      wgpu::BindGroupEntry{
          .binding = 2,
          .textureView = source.view,
      },
  };
  const wgpu::BindGroupDescriptor bindGroupDescriptor{
      .layout = g_ResampleBindGroupLayout,
      .entryCount = bindGroupEntries.size(),
      .entries = bindGroupEntries.data(),
  };
  const auto bindGroup = g_device.CreateBindGroup(&bindGroupDescriptor);

  const std::array attachments{
      wgpu::RenderPassColorAttachment{
          .view = g_resampledFrameBuffer.view,
          .loadOp = wgpu::LoadOp::Clear,
          .storeOp = wgpu::StoreOp::Store,
      },
  };
  const wgpu::RenderPassDescriptor renderPassDescriptor{
      .label = "Present resample render pass",
      .colorAttachmentCount = attachments.size(),
      .colorAttachments = attachments.data(),
      .timestampWrites = gpu_prof::pass_writes("Present resample"),
  };
  const auto pass = encoder.BeginRenderPass(&renderPassDescriptor);
  pass.SetPipeline(g_ResamplePipeline);
  pass.SetBindGroup(0, bindGroup, 0, nullptr);
  pass.SetViewport(0.f, 0.f, static_cast<float>(width), static_cast<float>(height), 0.f, 1.f);
  pass.Draw(3);
  pass.End();

  return g_resampledFrameBuffer;
}

static wgpu::BackendType to_wgpu_backend(AuroraBackend backend) {
  switch (backend) {
  case BACKEND_WEBGPU:
    return wgpu::BackendType::WebGPU;
  case BACKEND_D3D11:
    return wgpu::BackendType::D3D11;
  case BACKEND_D3D12:
    return wgpu::BackendType::D3D12;
  case BACKEND_METAL:
    return wgpu::BackendType::Metal;
  case BACKEND_VULKAN:
    return wgpu::BackendType::Vulkan;
  case BACKEND_OPENGL:
    return wgpu::BackendType::OpenGL;
  case BACKEND_OPENGLES:
    return wgpu::BackendType::OpenGLES;
  default:
    return wgpu::BackendType::Null;
  }
}

static void release_surface_locked() noexcept {
  if (g_surface) {
    g_surface.Unconfigure();
  }
  g_surface = {};
}

static bool create_surface() {
  SDL_Window* window = window::get_sdl_window();
  if (window == nullptr) {
    Log.error("Failed to create surface: no window");
    return false;
  }
  window::SurfaceLock surfaceLock;
  const auto chainedDescriptor = utils::SetupWindowAndGetSurfaceDescriptor(window);
  if (!chainedDescriptor) {
    Log.error("Failed to create surface descriptor for current window");
    return false;
  }
  const wgpu::SurfaceDescriptor surfaceDescriptor{
      .nextInChain = chainedDescriptor.get(),
      .label = "Surface",
  };
  release_surface_locked();
  g_surface = g_instance.CreateSurface(&surfaceDescriptor);
  if (!g_surface) {
    Log.error("Failed to create surface");
    return false;
  }
  return true;
}

bool initialize(AuroraBackend auroraBackend) {
  if (!g_instance) {
    Log.info("Creating WebGPU instance");
    const std::array requiredInstanceFeatures{
        wgpu::InstanceFeatureName::TimedWaitAny,
    };
    wgpu::InstanceDescriptor instanceDescriptor{
        .requiredFeatureCount = requiredInstanceFeatures.size(),
        .requiredFeatures = requiredInstanceFeatures.data(),
    };
// A packaged MSVC Dawn DLL exposes a stable C WebGPU ABI, not MinGW's
    // C++ constructor ABI. Keep the optional native logging/Tracy descriptor
    // only when the compiler ABI matches; device creation uses the same C API.
#if defined(WEBGPU_DAWN) && !defined(AURORA_DAWN_C_ABI_ONLY)
    dawn::native::DawnInstanceDescriptor dawnInstanceDescriptor;
    dawnInstanceDescriptor.backendValidationLevel = dawn::native::BackendValidationLevel::Disabled;
    dawnInstanceDescriptor.SetLoggingCallback(wgpu_log);
#ifdef TRACY_ENABLE
    dawnInstanceDescriptor.platform = tracy_dawn_platform();
#endif
    instanceDescriptor.nextInChain = &dawnInstanceDescriptor;
#endif
#if defined(_WIN32) && defined(WEBGPU_DAWN) && defined(AURORA_DAWN_C_ABI_ONLY)
    // Dawn concatenates each directory and DLL name. Use the OS directory,
    // not a redistributed Vulkan loader or an untrusted current directory.
    char systemDir[MAX_PATH]{};
    std::string systemPath;
    const char* systemPaths[1]{};
    NimbusDawnInstanceDescriptor nativeDesc{};
    const UINT systemLength=GetSystemDirectoryA(systemDir, MAX_PATH);
    if (systemLength>0 && systemLength<MAX_PATH) {
      systemPath = std::string(systemDir) + "\\";
      systemPaths[0] = systemPath.c_str();
      nativeDesc.chain.next = const_cast<WGPUChainedStruct*>(reinterpret_cast<const WGPUChainedStruct*>(instanceDescriptor.nextInChain));
      nativeDesc.chain.sType = WGPUSType_DawnInstanceDescriptor;
      nativeDesc.pathCount = 1;
      nativeDesc.paths = systemPaths;
      nativeDesc.validation = 2; // dawn::native::BackendValidationLevel::Disabled
      instanceDescriptor.nextInChain = reinterpret_cast<const wgpu::ChainedStruct*>(&nativeDesc);
    }
#endif
    g_instance = wgpu::CreateInstance(&instanceDescriptor);
    if (!g_instance) {
      Log.error("Failed to create WebGPU instance");
      return false;
    }
  }
  const wgpu::BackendType backend = to_wgpu_backend(auroraBackend);
  Log.info("Attempting to initialize {}", magic_enum::enum_name(backend));
#if 0
  // D3D12's debug layer is very slow
  g_dawnInstance->EnableBackendValidation(backend != WGPUBackendType::D3D12);
#endif

  if (!create_surface()) {
    return false;
  }
  {
    // 2.1 (SLUS21678 only, 2026-11-13): Dawn lists an experimental feature (FramebufferFetch, asked for below for that game on a device
    // without dual-source blending) only on an adapter that was asked for with allow_unsafe_apis. The device has always had that toggle;
    // every other game's adapter request is unchanged.
    static const char* const kBt3AdapterToggles[] = {"allow_unsafe_apis"};
    wgpu::DawnTogglesDescriptor bt3AdapterToggles;
    bt3AdapterToggles.enabledToggleCount = 1;
    bt3AdapterToggles.enabledToggles = kBt3AdapterToggles;
    bool bt3FetchAdapter = false;
#ifdef NIMBUS_PS2_GS
    {
      const char* gid = std::getenv("NIMBUS_GAME_ID");
      const char* sw = NIMBUS_DEVENV("GSCORE_BT3_FETCH");
      bt3FetchAdapter = gid && std::string_view(gid) == "SLUS21678" && !(sw && sw[0] == '0');
    }
#endif
    const wgpu::RequestAdapterOptions options{
        .nextInChain = bt3FetchAdapter ? &bt3AdapterToggles : nullptr,
        .featureLevel = wgpu::FeatureLevel::Compatibility,
        .powerPreference = wgpu::PowerPreference::HighPerformance,
        .backendType = backend,
        .compatibleSurface = g_surface,
    };
    Log.info("Requesting adapter\n  Feature level: {}\n  Power preference: {}\n  Backend: {}\n  Compatible surface: {}",
             magic_enum::enum_name(options.featureLevel), magic_enum::enum_name(options.powerPreference),
             magic_enum::enum_name(options.backendType), static_cast<bool>(options.compatibleSurface));
    bool requestAdapterCallbackCompleted = false;
    wgpu::RequestAdapterStatus requestAdapterStatus = wgpu::RequestAdapterStatus::CallbackCancelled;
    std::string requestAdapterMessage;
    const auto future = g_instance.RequestAdapter(
        &options, wgpu::CallbackMode::WaitAnyOnly,
        [&](wgpu::RequestAdapterStatus status, wgpu::Adapter adapter, wgpu::StringView message) {
          requestAdapterCallbackCompleted = true;
          requestAdapterStatus = status;
          requestAdapterMessage = std::string{std::string_view{message}};
          if (status == wgpu::RequestAdapterStatus::Success) {
            g_adapter = std::move(adapter);
          } else {
            Log.warn("Adapter request failed: {}: {}", magic_enum::enum_name(status), message);
          }
        });
    const auto status = g_instance.WaitAny(future, 5000000000);
    if (status != wgpu::WaitStatus::Success) {
      if (requestAdapterCallbackCompleted) {
        Log.error("Failed to create adapter: wait status {}, request status {}, message: {}",
                  magic_enum::enum_name(status), magic_enum::enum_name(requestAdapterStatus), requestAdapterMessage);
      } else {
        Log.error("Failed to create adapter: wait status {}, request callback did not complete",
                  magic_enum::enum_name(status));
      }
      return false;
    }
    if (!g_adapter) {
      if (requestAdapterCallbackCompleted) {
        Log.error("Failed to create adapter: request status {}, message: {}",
                  magic_enum::enum_name(requestAdapterStatus), requestAdapterMessage);
      } else {
        Log.error("Failed to create adapter: request callback did not complete");
      }
      return false;
    }
  }
  g_adapter.GetInfo(&g_adapterInfo);
  auto adapterName = g_adapterInfo.device;
  if (adapterName.IsUndefined()) {
    adapterName = wgpu::StringView("Unknown");
  }
  if (g_adapterInfo.adapterType == wgpu::AdapterType::CPU && backend != wgpu::BackendType::Null) {
    Log.warn("Ignoring CPU adapter: {}", adapterName);
    g_adapterInfo = {};
    g_adapter = {};
    return false;
  }
  // AOT precompile (plan step 2.6): every game draws with a small fixed pipeline set built at boot and sets depth, stencil, cull,
  // front face and topology per draw through the Nimbus Dawn's render pass setters (NimbusSet*State). A backend without them cannot
  // run Nimbus and is refused here: Direct3D 11 / 12 never offer them (Vulkan and OpenGL only), and a
  // Vulkan driver needs VK_EXT_extended_dynamic_state.
#ifdef NIMBUS_TEST_REFUSE_VULKAN   // test builds only (never a release): behave like a phone whose Vulkan driver lacks the state, to exercise the OpenGL ES fallback
  const bool testRefuse = backend == wgpu::BackendType::Vulkan;
#else
  const bool testRefuse = false;
#endif
  if (backend != wgpu::BackendType::Null && (testRefuse || !g_adapter.HasFeature(wgpu::FeatureName::NimbusDynamicRenderState))) {
    Log.error("Refusing {} on {}: it has no per-draw render state. "
              "Eye of Providence needs Vulkan with VK_EXT_extended_dynamic_state.",
              magic_enum::enum_name(g_adapterInfo.backendType), adapterName);
    g_adapterInfo = {};
    g_adapter = {};
    return false;
  }
  auto description = g_adapterInfo.description;
  if (description.IsUndefined()) {
    description = wgpu::StringView("Unknown");
  }
  g_backendType = g_adapterInfo.backendType;
  const auto backendName = magic_enum::enum_name(g_backendType);
  Log.info("Graphics adapter information\n  API: {}\n  Device: {} ({})\n  Driver: {}", backendName, adapterName,
           magic_enum::enum_name(g_adapterInfo.adapterType), description);

  {
    wgpu::Limits supportedLimits{};
    wgpu::CompatibilityModeLimits supportedCompat{};  // (t820) the adapter's per-stage storage limits
    supportedLimits.nextInChain = &supportedCompat;
    g_adapter.GetLimits(&supportedLimits);
    supportedLimits.nextInChain = nullptr;
    wgpu::CompatibilityModeLimits compatibilityModeLimits{wgpu::CompatibilityModeLimits::Init{
        .maxStorageBuffersInVertexStage = std::min<uint32_t>(2, supportedCompat.maxStorageBuffersInVertexStage),
        .maxStorageBuffersInFragmentStage = std::min<uint32_t>(2, supportedCompat.maxStorageBuffersInFragmentStage),
    }};
    const wgpu::Limits requiredLimits{
        .nextInChain = &compatibilityModeLimits,
        // Use "best" supported limits
        .maxTextureDimension1D = supportedLimits.maxTextureDimension1D == 0 ? WGPU_LIMIT_U32_UNDEFINED
                                                                            : supportedLimits.maxTextureDimension1D,
        .maxTextureDimension2D = supportedLimits.maxTextureDimension2D == 0 ? WGPU_LIMIT_U32_UNDEFINED
                                                                            : supportedLimits.maxTextureDimension2D,
        .maxTextureDimension3D = supportedLimits.maxTextureDimension3D == 0 ? WGPU_LIMIT_U32_UNDEFINED
                                                                            : supportedLimits.maxTextureDimension3D,
        .maxTextureArrayLayers = supportedLimits.maxTextureArrayLayers == 0 ? WGPU_LIMIT_U32_UNDEFINED
                                                                            : supportedLimits.maxTextureArrayLayers,
        .maxStorageBuffersPerShaderStage =
            supportedLimits.maxStorageBuffersPerShaderStage == 0
                ? 2u
                : std::min<uint32_t>(8u, std::max<uint32_t>(2u, supportedLimits.maxStorageBuffersPerShaderStage)),
        // The adapter's own limit: compatibility mode (GLES) defaults to 16 KiB, below the 24 KiB "large" uniform
        // binding of palette mode 2 (gfx/common.hpp LargeUniformSize), and device creation then aborts even where the
        // adapter supports 64 KiB.
        .maxUniformBufferBindingSize = supportedLimits.maxUniformBufferBindingSize == 0
                                           ? WGPU_LIMIT_U64_UNDEFINED
                                           : supportedLimits.maxUniformBufferBindingSize,
        .minUniformBufferOffsetAlignment =
            supportedLimits.minUniformBufferOffsetAlignment < 64 ? 64 : supportedLimits.minUniformBufferOffsetAlignment,
        .minStorageBufferOffsetAlignment =
            supportedLimits.minStorageBufferOffsetAlignment < 16 ? 16 : supportedLimits.minStorageBufferOffsetAlignment,
        .maxComputeWorkgroupStorageSize = supportedLimits.maxComputeWorkgroupStorageSize == 0
                                              ? WGPU_LIMIT_U32_UNDEFINED
                                              : supportedLimits.maxComputeWorkgroupStorageSize,
    };
    Log.info(
        "Using limits:"
        "\n  maxTextureDimension1D: {}"
        "\n  maxTextureDimension2D: {}"
        "\n  maxTextureDimension3D: {}"
        "\n  maxTextureArrayLayers: {}"
        "\n  maxStorageBuffersPerShaderStage: {}"
        "\n  maxUniformBufferBindingSize: {}"
        "\n  minUniformBufferOffsetAlignment: {}"
        "\n  minStorageBufferOffsetAlignment: {}",
        requiredLimits.maxTextureDimension1D, requiredLimits.maxTextureDimension2D,
        requiredLimits.maxTextureDimension3D, requiredLimits.maxTextureArrayLayers,
        requiredLimits.maxStorageBuffersPerShaderStage, requiredLimits.maxUniformBufferBindingSize,
        requiredLimits.minUniformBufferOffsetAlignment,
        requiredLimits.minStorageBufferOffsetAlignment);
    std::vector<wgpu::FeatureName> requiredFeatures;
    g_hasCoreFeatures = false;
    g_bcTexturesSupported = false;
    g_astcTexturesSupported = false;
    g_textureComponentSwizzleSupported = false;
    bool dualSourceBlending = false;
    wgpu::SupportedFeatures supportedFeatures;
    g_adapter.GetFeatures(&supportedFeatures);
    static const bool listFeatures = NIMBUS_DEVENV("SAGAS_LIST_FEATURES") && NIMBUS_DEVENV("SAGAS_LIST_FEATURES")[0] == '1';
    for (size_t i = 0; i < supportedFeatures.featureCount; ++i) {
      const auto feature = supportedFeatures.features[i];
      if (listFeatures) {  // SAGAS_LIST_FEATURES=1: every feature the adapter offers
        std::fprintf(stderr, "[features] %.*s (0x%x)\n", int(magic_enum::enum_name(feature).size()),
                     magic_enum::enum_name(feature).data(), unsigned(feature));
      }
      bool wanted = false;  // the optional features the renderer turns on when the adapter has them
      switch (feature) {
      case wgpu::FeatureName::NimbusDynamicRenderState:  // AOT: per-draw depth / stencil / cull / topology (required; checked above)
      case wgpu::FeatureName::NimbusDynamicBlendState:   // AOT: per-draw blend and write mask, where the driver has it
      case wgpu::FeatureName::CoreFeaturesAndLimits:
      case wgpu::FeatureName::DualSourceBlending:
      case wgpu::FeatureName::TextureComponentSwizzle:
      case wgpu::FeatureName::TextureCompressionASTC:
      case wgpu::FeatureName::ShaderF16:
      case wgpu::FeatureName::TextureCompressionBC: wanted = true; break;
#ifdef NIMBUS_PS2_GS
      case wgpu::FeatureName::Depth32FloatStencil8: wanted = true; break;  // PS2 GS path: DATE via stencil (PS2 builds only)
      // 2.1 (SLUS21678 only, 2026-11-13, RG Slide / Mali-G57): the fragment shader reads the pixel it draws over (Dawn FramebufferFetch;
      // Vulkan: VK_EXT_rasterization_order_attachment_access), so a device WITHOUT dual-source blending draws the game's alpha writes,
      // its read-modify-write draws and its destination-alpha tests in the open pass (gscore gs_hw.cpp "fetch"). Asked for only by that
      // game on such a device: every other game's device, and this game's on a dual-source device, is created exactly as before.
      // GSCORE_BT3_FETCH=0: never; =1: also on a dual-source adapter (tests of the no-dual class on a desktop).
      case wgpu::FeatureName::FramebufferFetch: {
        const char* gid = std::getenv("NIMBUS_GAME_ID");
        const char* sw = NIMBUS_DEVENV("GSCORE_BT3_FETCH");
        const bool no_dual = !g_adapter.HasFeature(wgpu::FeatureName::DualSourceBlending) || NIMBUS_DEVENV("AURORA_DISABLE_DUAL_SOURCE_BLENDING");
        wanted = gid && std::string_view(gid) == "SLUS21678" && !(sw && sw[0] == '0') && (no_dual || (sw && sw[0] == '1'));
        break;
      }
#endif
      default: break;
      }
      if (wanted) {
        if (feature == wgpu::FeatureName::DualSourceBlending && NIMBUS_DEVENV("AURORA_DISABLE_DUAL_SOURCE_BLENDING")) {
          continue;
        }
        if (feature == wgpu::FeatureName::CoreFeaturesAndLimits) {
          g_hasCoreFeatures = true;
        } else if (feature == wgpu::FeatureName::TextureCompressionBC) {
          g_bcTexturesSupported = true;
        } else if (feature == wgpu::FeatureName::TextureCompressionASTC) {
          g_astcTexturesSupported = true;
        } else if (feature == wgpu::FeatureName::TextureComponentSwizzle) {
          g_textureComponentSwizzleSupported = true;
        }
        dualSourceBlending = dualSourceBlending || feature == wgpu::FeatureName::DualSourceBlending;
        requiredFeatures.push_back(feature);
      }
      // Request Dawn's device-level lock when the adapter supports it, since readback/capture helpers can access
      // the device across threads while the render worker is active.
      const bool device_lock = feature == wgpu::FeatureName::ImplicitDeviceSynchronization;
      // GPU pass timings: Tracy builds, or SAGAS_GPU_PROF=1 / 2 (text report, gpu_prof.cpp)
#ifdef TRACY_ENABLE
      const bool wants_timestamps = true;
#elif defined(NIMBUS_FINAL_RELEASE)   // 2.2 NOPROF: a final release renderer never asks for GPU timestamps (no pass is ever timed)
      const bool wants_timestamps = false;
#else
      const char* const prof = NIMBUS_DEVENV("SAGAS_GPU_PROF");
      const bool wants_timestamps = prof != nullptr && (prof[0] == '1' || prof[0] == '2');
#endif
      if (device_lock || (wants_timestamps && feature == wgpu::FeatureName::TimestampQuery))
        requiredFeatures.push_back(feature);
    }
    // The device is created with exactly the whitelisted features.
    std::string featureList;
    for (auto featureName : requiredFeatures) {
      featureList += "\n  ";
      featureList += magic_enum::enum_name(featureName);
    }
    Log.info("Enabling features: {}", featureList);
#ifdef WEBGPU_DAWN
    wgpu::DawnCacheDeviceDescriptor cacheDescriptor({
        .isolationKey = nullptr,
        .loadDataFunction = load_from_cache,
        .storeDataFunction = store_to_cache,
        .functionUserdata = nullptr,
    });

    constexpr std::array enableToggles{
#if _WIN32
        "use_dxc",
#ifndef NDEBUG
        "emit_hlsl_debug_symbols",
#endif
#endif
#ifdef NDEBUG
        // Keep Dawn validation active while qualifying native Sagas draws.
        "disable_robustness",
#endif
#ifndef ANDROID
        "use_user_defined_labels_in_backend",
#endif
        "allow_unsafe_apis",
        "disable_symbol_renaming",
        "enable_immediate_error_handling",
        "gl_allow_context_on_multi_threads",
        // AOT: Vulkan sets cull / depth / stencil / topology as dynamic state (VK_EXT_extended_dynamic_state). The Nimbus
        // render state features need it; other backends ignore it.
        "vulkan_use_extended_dynamic_state",
    };
    constexpr std::array disableToggles{
        "timestamp_quantization",
    };
    // Dawn's skip_validation: no WebGPU validation of each command (render worker and GPU thread). On by default in
    // release builds since v2s (2026-10-25: gate frames identical; mini heavy fight render thread -11%, GPU thread
    // -3% per frame); SAGAS_DAWN_SKIP_VALIDATION=0 validates again (and =1 skips it in a debug build too).
    std::vector<const char*> enabledToggles(enableToggles.begin(), enableToggles.end());
    {
#ifdef NDEBUG
      bool skip = true;
#else
      bool skip = false;
#endif
      if (const char* sv = NIMBUS_DEVENV("SAGAS_DAWN_SKIP_VALIDATION"); sv && (sv[0] == '0' || sv[0] == '1'))
        skip = sv[0] == '1';
      if (skip)
        enabledToggles.push_back("skip_validation");
    }
    // SAGAS_DAWN_TOGGLES=a,b / SAGAS_DAWN_TOGGLES_OFF=c,d: extra Dawn toggles to enable / disable for one run (dump_shaders,
    // disable_robustness, ...). A toggle named in the OFF list is dropped from the enabled list, so the built-in
    // defaults above can be switched off without a rebuild. Logged below with the backend.
    std::vector<const char*> disabledToggles(disableToggles.begin(), disableToggles.end());
    {
      static std::vector<std::string> extra;  // the descriptor keeps pointers into these
      auto split = [](const char* v, std::vector<std::string>& out) {
        if (v == nullptr) return;
        for (std::string_view sv(v); !sv.empty();) {
          const size_t c = sv.find(',');
          const std::string_view t = sv.substr(0, c);
          if (!t.empty()) out.emplace_back(t);
          if (c == std::string_view::npos) break;
          sv.remove_prefix(c + 1);
        }
      };
      std::vector<std::string> on, off;
      split(NIMBUS_DEVENV("SAGAS_DAWN_TOGGLES"), on);
      split(NIMBUS_DEVENV("SAGAS_DAWN_TOGGLES_OFF"), off);
      extra.clear();
      extra.reserve(on.size() + off.size());
      for (const auto& t : on) { extra.push_back(t); enabledToggles.push_back(extra.back().c_str()); }
      for (const auto& t : off) {
        std::erase_if(enabledToggles, [&](const char* e) { return t == e; });
        extra.push_back(t); disabledToggles.push_back(extra.back().c_str());
      }
      if (!on.empty() || !off.empty()) {
        std::string msg = "Dawn toggles from the environment: on [";
        for (const auto& t : on) { msg += t; msg += ' '; }
        msg += "] off [";
        for (const auto& t : off) { msg += t; msg += ' '; }
        msg += ']';
        Log.info("{}", msg);
      }
    }
    wgpu::DawnTogglesDescriptor togglesDescriptor(wgpu::DawnTogglesDescriptor::Init{
        .nextInChain = &cacheDescriptor,
        .enabledToggleCount = enabledToggles.size(),
        .enabledToggles = enabledToggles.data(),
        .disabledToggleCount = disabledToggles.size(),
        .disabledToggles = disabledToggles.data(),
    });
#endif
    wgpu::DeviceDescriptor deviceDescriptor({
#ifdef WEBGPU_DAWN
        .nextInChain = &togglesDescriptor,
#endif
        .requiredFeatureCount = requiredFeatures.size(),
        .requiredFeatures = requiredFeatures.data(),
        .requiredLimits = &requiredLimits,
    });
    deviceDescriptor.SetUncapturedErrorCallback(
        [](const wgpu::Device& device, wgpu::ErrorType type, wgpu::StringView message) {
          if (g_initialized) {
            FATAL("WebGPU error {}: {}", underlying(type), message);
          } else {
            Log.warn("WebGPU error {}: {}", underlying(type), message);
          }
        });
    deviceDescriptor.SetDeviceLostCallback(
        wgpu::CallbackMode::AllowSpontaneous,
        [](const wgpu::Device& device, wgpu::DeviceLostReason reason, wgpu::StringView message) {
          if (!g_initialized && reason == wgpu::DeviceLostReason::Destroyed) return;
          if (g_initialized) {
            FATAL("Device lost: {}", message);
          } else {
            Log.warn("Device lost: {}", message);
          }
        });
    const auto future =
        g_adapter.RequestDevice(&deviceDescriptor, wgpu::CallbackMode::WaitAnyOnly,
                                [](wgpu::RequestDeviceStatus status, wgpu::Device device, wgpu::StringView message) {
                                  if (status == wgpu::RequestDeviceStatus::Success) {
                                    g_device = std::move(device);
                                  } else {
                                    Log.warn("Device request failed: {}", message);
                                  }
                                });
    const auto status = g_instance.WaitAny(future, 5000000000);
    if (status != wgpu::WaitStatus::Success) {
      Log.error("Failed to create device: {}", magic_enum::enum_name(status));
      return false;
    }
    if (!g_device) {
      return false;
    }
    g_device.SetLoggingCallback(wgpu_log);
  }
  g_queue = g_device.GetQueue();

  const wgpu::Status status = g_surface.GetCapabilities(g_adapter, &g_surfaceCapabilities);
  if (status != wgpu::Status::Success) {
    Log.error("Failed to get surface capabilities: {}", magic_enum::enum_name(status));
    return false;
  }
  if (g_surfaceCapabilities.formatCount == 0) {
    Log.error("Surface has no formats");
    return false;
  }
  if (g_surfaceCapabilities.presentModeCount == 0) {
    Log.error("Surface has no present modes");
    return false;
  }
  auto surfaceFormat = best_surface_format();
  auto presentMode = best_present_mode(g_config.vsync);
  Log.info("Using surface format {}, present mode {}", magic_enum::enum_name(surfaceFormat),
           magic_enum::enum_name(presentMode));
  const auto size = window::get_window_size();
  // Snapshot the surface setup the rest of the renderer reads: the
  // chosen format and present mode at the window's native size.
  g_graphicsConfig = GraphicsConfig{
      .surfaceConfiguration =
          wgpu::SurfaceConfiguration{
              .format = surfaceFormat,
              .usage = wgpu::TextureUsage::RenderAttachment,
              .width = size.native_fb_width,
              .height = size.native_fb_height,
              .presentMode = presentMode,
          },
      .depthFormat = wgpu::TextureFormat::Depth32Float,
      .msaaSamples = g_config.msaa,
      .textureAnisotropy = g_config.maxTextureAnisotropy,
      .dualSourceBlending = g_device.HasFeature(wgpu::FeatureName::DualSourceBlending),
      .dynamicRenderState = g_device.HasFeature(wgpu::FeatureName::NimbusDynamicRenderState),
      .dynamicBlend = g_device.HasFeature(wgpu::FeatureName::NimbusDynamicBlendState),
  };
  Log.info("Per-draw render state: {}; per-draw blend and write mask: {}", g_graphicsConfig.dynamicRenderState ? "yes" : "NO",
           g_graphicsConfig.dynamicBlend ? "yes" : "no (they stay in the pipelines)");
  // The present pipelines come first: every frame ends through the
  // copy (and usually the resample) pipeline, so they must exist
  // before the first swapchain resize presents anything.
  create_copy_pipeline();
  create_resample_pipeline();
  gpu_prof::initialize();
  resize_swapchain(size.fb_width, size.fb_height, size.native_fb_width, size.native_fb_height, true);
  g_initialized = true;
  return true;
}

void shutdown() {
  g_initialized = false;
  gfx::gpu_synchronize();
  gpu_prof::shutdown();
  g_CopyBindGroupLayout = {};
  g_CopyPipeline = {};
  g_CopyCropPipeline = {}; g_CropBindGroup = {}; g_CropUniformBuffer = {};   // LOOK
  g_GradedCopyPipeline = {}; g_GradeBindGroupLayout = {}; g_GradeUniformBuffer = {}; g_GradeBindGroup = {}; g_GradeLut = nullptr;
  g_CopyPremultipliedAlphaPipeline = {};
  g_CopyBindGroup = {};
  g_ResampleBindGroupLayout = {};
  g_ResamplePipeline = {};
  g_ResampleUniformBuffer = {};
  g_resampledFrameBuffer = {};
  g_frameBuffer = {};
  g_frameBufferResolved = {};
  g_depthBuffer = {};
  g_queue = {};
  g_surface = {};
  g_device = {};
  g_adapter = {};
  g_instance = {};
  cache_shutdown();
}

void release_surface() noexcept {
  gfx::gpu_synchronize();
  {
    window::SurfaceLock surfaceLock;
    release_surface_locked();
  }
}

static void resize_swapchain_internal(uint32_t width, uint32_t height, uint32_t nativeWidth, uint32_t nativeHeight,
                                      bool force) {
  if (!g_surface || !g_device || width == 0 || height == 0 || nativeHeight == 0 || nativeWidth == 0) {
    return;
  }
  const bool surfaceChanged = g_graphicsConfig.surfaceConfiguration.width != nativeWidth ||
                              g_graphicsConfig.surfaceConfiguration.height != nativeHeight;
  // The EFB targets follow the internal resolution (window::get_window_size locks their size), not the window. A
  // forced refresh (vsync change, a suboptimal or outdated surface) or a window resize at the same EFB size keeps
  // them, with their contents and the EFB copies taken from them: re-making them there replaced the EFB from the
  // window thread mid-frame (a monitor-less mini PC refreshed 7 times in a 10 s replay and its frame digests moved).
  const bool targetsChanged = !g_frameBuffer.texture || g_frameBuffer.size.width != width ||
                              g_frameBuffer.size.height != height ||
                              g_frameBuffer.format != g_graphicsConfig.surfaceConfiguration.format;
  if (!force && !surfaceChanged && !targetsChanged) {
    return;
  }
  if (targetsChanged) {
    gx::clear_copy_texture_cache();
    gfx::clear_caches();
  }
  g_graphicsConfig.surfaceConfiguration.width = nativeWidth;
  g_graphicsConfig.surfaceConfiguration.height = nativeHeight;
  auto surfaceConfiguration = g_graphicsConfig.surfaceConfiguration;
  surfaceConfiguration.device = g_device;
  {
    window::SurfaceLock surfaceLock;
    g_surface.Configure(&surfaceConfiguration);
  }
  if (!targetsChanged) {
    return;
  }
  g_frameBuffer = create_render_texture(width, height, true);
  g_frameBufferResolved = create_render_texture(width, height, false);
  g_depthBuffer = create_depth_texture(width, height);
  g_CopyBindGroup = create_copy_bind_group(present_source());
}

bool refresh_surface(bool recreate) {
  gfx::gpu_synchronize();
  if (!g_instance || !g_device) {
    return false;
  }
  if (!window::is_presentable()) {
    {
      window::SurfaceLock surfaceLock;
      release_surface_locked();
    }
    return false;
  }
  if ((!g_surface || recreate) && !create_surface()) {
    return false;
  }
  uint32_t width = g_graphicsConfig.surfaceConfiguration.width;
  uint32_t height = g_graphicsConfig.surfaceConfiguration.height;
  uint32_t nativeWidth = width;
  uint32_t nativeHeight = height;
  if (window::get_sdl_window() != nullptr) {
    const auto size = window::get_window_size();
    width = size.fb_width;
    height = size.fb_height;
    nativeWidth = size.native_fb_width;
    nativeHeight = size.native_fb_height;
  }
  if (width != 0 && height != 0) {
    resize_swapchain_internal(width, height, nativeWidth, nativeHeight, true);
  }
  return true;
}

void resize_swapchain(uint32_t width, uint32_t height, uint32_t nativeWidth, uint32_t nativeHeight, bool force) {
  gfx::gpu_synchronize();
  resize_swapchain_internal(width, height, nativeWidth, nativeHeight, force);
}
} // namespace aurora::webgpu

void aurora_enable_vsync(const bool enabled) {
  aurora::webgpu::g_graphicsConfig.surfaceConfiguration.presentMode = aurora::webgpu::best_present_mode(enabled);
  aurora::window::push_custom_event(aurora::window::CustomEvent::RefreshSurface);
}
