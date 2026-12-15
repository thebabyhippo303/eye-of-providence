#pragma once

#include <aurora/aurora.h>
#include <aurora/math.hpp>

#include "wgpu.hpp"

#include <array>
#include <cstdint>

struct SDL_Window;

namespace aurora::webgpu {
struct GraphicsConfig {
  wgpu::SurfaceConfiguration surfaceConfiguration;
  wgpu::TextureFormat depthFormat;
  uint32_t msaaSamples;
  uint16_t textureAnisotropy;
  // The adapter was created with dual-source blending, so shaders may
  // emit a constant destination alpha through a second blend source.
  bool dualSourceBlending;
  // AOT precompile (Nimbus Dawn "nimbus2"): fixed-function state is set per draw on the render pass (NimbusSet*State).
  // dynamicRenderState: depth, stencil, cull, front face and topology. True on every device that starts, except the Null backend.
  // dynamicBlend: blend enable / equation and colour write mask too. Vulkan needs VK_EXT_extended_dynamic_state3 for it: false on
  // the RP5's Adreno 650 driver (measured 2026-11-10), where blend and write mask stay in the pipelines.
  bool dynamicRenderState;
  bool dynamicBlend;
};
struct TextureWithSampler {
  wgpu::Texture texture;
  wgpu::TextureView view;
  wgpu::Extent3D size;
  wgpu::TextureFormat format;
  wgpu::Sampler sampler;
  float crop[4] = {0.f, 0.f, 1.f, 1.f};   // LOOK (2.0): uv rect of the picture inside the texture (full = today's present, same pipeline)
};
struct Viewport {
  float left;
  float top;
  float width;
  float height;
  float znear;
  float zfar;

  bool operator==(const Viewport& rhs) const {
    return left == rhs.left && top == rhs.top && width == rhs.width && height == rhs.height && znear == rhs.znear &&
           zfar == rhs.zfar;
  }
  bool operator!=(const Viewport& rhs) const { return !(*this == rhs); }
};

extern wgpu::Device g_device;
extern wgpu::Queue g_queue;
extern wgpu::Surface g_surface;
extern wgpu::BackendType g_backendType;
void gl_after_present();  // GL/GLES: EGL swap interval = vsync setting (gpu.cpp)
extern GraphicsConfig g_graphicsConfig;
extern TextureWithSampler g_frameBuffer;
extern TextureWithSampler g_frameBufferResolved;
extern TextureWithSampler g_depthBuffer;
extern wgpu::RenderPipeline g_CopyPipeline;
extern wgpu::RenderPipeline g_GradedCopyPipeline;  // the XFB copy with the world-FX colour grade (set_present_grade)
extern wgpu::BindGroup g_GradeBindGroup;
void set_present_grade(const wgpu::TextureView& lut, const wgpu::Sampler& sampler, const float params[4]);
bool present_grade_on() noexcept;
extern wgpu::RenderPipeline g_CopyCropPipeline;   // LOOK (2.0): present copy of a cropped picture (gecore look picture); used only when crop is not full
extern wgpu::BindGroup g_CropBindGroup;
void set_present_crop(const float crop[4]);
extern wgpu::RenderPipeline g_CopyPremultipliedAlphaPipeline;
extern wgpu::BindGroup g_CopyBindGroup;
extern wgpu::Instance g_instance;
extern wgpu::AdapterInfo g_adapterInfo;
extern bool g_hasCoreFeatures;
extern bool g_bcTexturesSupported;
extern bool g_astcTexturesSupported;
extern bool g_textureComponentSwizzleSupported;

bool initialize(AuroraBackend backend);
void shutdown();
void release_surface() noexcept;
bool refresh_surface(bool recreate = true);
void resize_swapchain(uint32_t width, uint32_t height, uint32_t nativeWidth, uint32_t nativeHeight, bool force = false);
TextureWithSampler create_render_texture(uint32_t width, uint32_t height, bool multisampled);
const TextureWithSampler& present_source() noexcept;
wgpu::BindGroup create_copy_bind_group(const TextureWithSampler& source);
// A picture shown instead of the game's frame at the next presents (HD movie replacement); texture == nullptr = none.
// Set from the thread that calls aurora_end_frame.
void set_present_override(const TextureWithSampler& source) noexcept;
TextureWithSampler present_override() noexcept;
void set_resampler(AuroraSampler sampler) noexcept;
AuroraSampler get_resampler() noexcept;
void draw_clear(const wgpu::RenderPassEncoder& pass, bool clearColor, bool clearAlpha, bool clearDepth,
                const Vec4<float>& clearColorValue, float clearDepthValue);
// Where the content goes inside the surface, and the content resampled to that size.
Viewport calculate_present_viewport(uint32_t surface_width, uint32_t surface_height, uint32_t content_width,
                                    uint32_t content_height) noexcept;
const TextureWithSampler& resample_present_source(const wgpu::CommandEncoder& encoder, const Viewport& viewport);

size_t load_from_cache(void const* key, size_t keySize, void* value, size_t valueSize, void* userdata);
void store_to_cache(void const* key, size_t keySize, void const* value, size_t valueSize, void* userdata);
void cache_prune();
void cache_shutdown();
// AOT first launch: the app's first-open precompile fills every console's shared cache in ONE session.
// cache_switch_dir: closes the open database; the next load / store opens <dir>/dawn_cache.db.
// cache_capture(true): rows loaded or stored from now on are also kept in memory (the pipelines every console's games share are
// created once per session, but each console's cache must hold them); cache_capture_write() stores the kept rows into the
// current database; cache_capture(false) stops keeping new rows (the kept ones stay for cache_capture_write).
void cache_switch_dir(const char* dir);
void cache_capture(bool on);
void cache_capture_write();
// Rows Dawn loaded (hits), asked for and did not find (misses) and stored since the session began: a start with 0 stores compiled
// nothing new (a fully warm start). Printed at the boot lock by the glue.
void cache_counts(uint64_t& hits, uint64_t& misses, uint64_t& stores);

} // namespace aurora::webgpu
