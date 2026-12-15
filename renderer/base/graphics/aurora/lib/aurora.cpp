#include <aurora/aurora.h>

#ifdef AURORA_ENABLE_GX
#include "gfx/common.hpp"
#include "gfx/render_worker.hpp"
#include "gfx/texture.hpp"
#include "gfx/xfb_present.hpp"
#include "imgui.hpp"
#include "compat/vi/vi_internal.hpp"
#include "webgpu/gpu.hpp"
#include "webgpu/gpu_prof.hpp"
#include <webgpu/webgpu_cpp.h>
#endif

#ifdef AURORA_ENABLE_RMLUI
#include "rmlui.hpp"
#endif

#include "input.hpp"
#include "internal.hpp"
#include "window.hpp"

#include <SDL3/SDL_filesystem.h>
#include <SDL3/SDL_messagebox.h>
#include <magic_enum.hpp>

#include "system_info.hpp"
#include "tracy/Tracy.hpp"
#include "../../../include/nimbus/present_schedule.hpp"   // 2.4 (B): scheduled present of paced console pictures (Android)

namespace aurora {
AuroraConfig g_config;
uint32_t g_sdlCustomEventsStart;
char g_gameName[4];

namespace {
Module Log("aurora");

#ifdef AURORA_ENABLE_GX
// GPU
using webgpu::g_device;
using webgpu::g_queue;
using webgpu::g_surface;

uint32_t clamp_scissor_coord(double value, uint32_t maximum) noexcept {
  if (!std::isfinite(value)) {
    return 0;
  }
  return static_cast<uint32_t>(std::clamp(value, 0.0, static_cast<double>(maximum)));
}

void set_present_viewport(const wgpu::RenderPassEncoder& pass, const gfx::Viewport& viewport, uint32_t surfaceWidth,
                          uint32_t surfaceHeight) noexcept {
  pass.SetViewport(viewport.left, viewport.top, viewport.width, viewport.height, viewport.znear, viewport.zfar);
  const auto scissorX = clamp_scissor_coord(std::floor(viewport.left), surfaceWidth);
  const auto scissorY = clamp_scissor_coord(std::floor(viewport.top), surfaceHeight);
  const auto scissorRight = clamp_scissor_coord(std::ceil(viewport.left + viewport.width), surfaceWidth);
  const auto scissorBottom = clamp_scissor_coord(std::ceil(viewport.top + viewport.height), surfaceHeight);
  pass.SetScissorRect(scissorX, scissorY, scissorRight - scissorX, scissorBottom - scissorY);
}
#endif

#ifdef AURORA_ENABLE_GX
constexpr std::array PreferredBackendOrder{
#ifdef ENABLE_BACKEND_WEBGPU
    BACKEND_WEBGPU,
#endif
// The default desktop backend is Vulkan. The PS2 and PSP pipelines require
// per-draw state. The Direct3D backends here cannot supply those extensions,
// and the desktop OpenGL driver can fail to link the PSP program.
// Initialization reports an error if a suitable backend is unavailable.

#ifdef DAWN_ENABLE_BACKEND_METAL
    BACKEND_METAL,
#endif
#ifdef DAWN_ENABLE_BACKEND_VULKAN
    BACKEND_VULKAN,
#endif
// #ifdef DAWN_ENABLE_BACKEND_DESKTOP_GL
//     BACKEND_OPENGL,
// #endif
// #ifdef DAWN_ENABLE_BACKEND_OPENGLES   (2.0: Vulkan only, see above)
//     BACKEND_OPENGLES,
// #endif
#ifdef DAWN_ENABLE_BACKEND_NULL
    BACKEND_NULL,
#endif
};
#else
constexpr std::array<AuroraBackend, 0> PreferredBackendOrder{};
#endif

bool g_initialFrame = false;

AuroraInfo initialize(int argc, char* argv[], const AuroraConfig& config) noexcept {
  g_config = config;
  Log.info("Aurora initializing");
  log_system_information();
  if (g_config.appName == nullptr) {
    g_config.appName = "Aurora";
  } else {
    g_config.appName = strdup(g_config.appName);
  }
  if (g_config.userPath == nullptr) {
    g_config.userPath = SDL_GetPrefPath(nullptr, g_config.appName);
  } else {
    g_config.userPath = strdup(g_config.userPath);
  }
  if (g_config.cachePath == nullptr) {
    g_config.cachePath = SDL_GetPrefPath(nullptr, g_config.appName);
  } else {
    g_config.cachePath = strdup(g_config.cachePath);
  }
  if (g_config.resourcesPath == nullptr) {
    g_config.resourcesPath = SDL_GetBasePath();
  } else {
    g_config.resourcesPath = strdup(g_config.resourcesPath);
  }
  if (g_config.msaa == 0) {
    g_config.msaa = 1;
  }
  if (g_config.maxTextureAnisotropy == 0) {
    g_config.maxTextureAnisotropy = 16;
  }
  ASSERT(window::initialize(), "Error initializing window");

  g_sdlCustomEventsStart = SDL_RegisterEvents(2);
  ASSERT(g_sdlCustomEventsStart, "Failed to allocate user events: {}", SDL_GetError());
  ASSERT(window::initialize_event_watch(), "Error initializing SDL event watch");

#ifdef AURORA_ENABLE_GX
  /* Attempt to create a window using the calling application's desired backend */
  AuroraBackend selectedBackend = config.desiredBackend;
  bool windowCreated = false;
  if (selectedBackend != BACKEND_AUTO && window::create_window(selectedBackend)) {
    if (webgpu::initialize(selectedBackend)) {
      windowCreated = true;
    } else {
      window::destroy_window();
    }
  }

#if defined(__ANDROID__) && defined(DAWN_ENABLE_BACKEND_OPENGLES)
  // Some older Android Vulkan drivers lack extended dynamic state.
  // Try OpenGL ES on Android only when Vulkan cannot supply it.
  // The Vulkan path remains the first choice.

  if (!windowCreated && (selectedBackend == BACKEND_VULKAN || selectedBackend == BACKEND_AUTO)) {
    Log.warn("Vulkan cannot run Nimbus on this device: trying OpenGL ES");
    selectedBackend = BACKEND_OPENGLES;
    if (window::create_window(selectedBackend)) {
      if (webgpu::initialize(selectedBackend)) {
        windowCreated = true;
      } else {
        window::destroy_window();
      }
    }
  }
#endif

  if (!windowCreated && config.desiredBackend != BACKEND_VULKAN) {
    for (const auto backendType : PreferredBackendOrder) {
      selectedBackend = backendType;
      if (!window::create_window(selectedBackend)) {
        continue;
      }
      if (webgpu::initialize(selectedBackend)) {
        windowCreated = true;
        break;
      } else {
        window::destroy_window();
      }
    }
  }

  if (!windowCreated) {
    // AOT precompile: no backend that can run Nimbus started (webgpu::initialize logged why for each one tried).
    static const char* const kNoBackend =
        "Nimbus could not start graphics on this device.\n\n"
        "It needs a graphics driver with Vulkan and the extension VK_EXT_extended_dynamic_state"
        ". OpenGL and Direct3D are not supported.\n\nUpdate the graphics driver and start the game again.";
    Log.error("{}", kNoBackend);
#if !defined(__ANDROID__)
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Nimbus", kNoBackend, nullptr);
#endif
  }
  ASSERT(windowCreated, "Error creating window: {}", SDL_GetError());

  // Initialize SDL_Renderer for ImGui when we can't use a Dawn backend
  if (webgpu::g_backendType == wgpu::BackendType::Null) {
    ASSERT(window::create_renderer(), "Failed to initialize SDL renderer: {}", SDL_GetError());
  }
#else
  AuroraBackend selectedBackend = BACKEND_NULL;
  ASSERT(window::create_window(BACKEND_NULL), "Error creating window: {}", SDL_GetError());
  ASSERT(window::create_renderer(), "Failed to initialize SDL renderer: {}", SDL_GetError());
#endif

  window::show_window();

#ifdef AURORA_ENABLE_GX
  gfx::initialize();

  imgui::create_context();
#endif
  const auto size = window::get_window_size();
  Log.info("Using framebuffer size {}x{} scale {}", size.fb_width, size.fb_height, size.scale);
#ifdef AURORA_ENABLE_GX
  if (g_config.imGuiInitCallback != nullptr) {
    g_config.imGuiInitCallback(&size);
  }
  imgui::initialize();
#endif

#ifdef AURORA_ENABLE_RMLUI
  rmlui::initialize(size);
#endif

  g_initialFrame = true;
  g_config.desiredBackend = selectedBackend;
  return {
      .backend = selectedBackend,
      .userPath = g_config.userPath,
      .cachePath = g_config.cachePath,
      .window = window::get_sdl_window(),
      .windowSize = size,
  };
}

void shutdown() noexcept {
#ifdef AURORA_ENABLE_GX
  gfx::render_worker::synchronize();
#ifdef AURORA_ENABLE_RMLUI
  rmlui::shutdown();
#endif
  imgui::shutdown();
  gfx::shutdown();
  webgpu::shutdown();
#endif
  input::shutdown();
  window::shutdown();
}

const AuroraEvent* update() noexcept {
  ZoneScoped;
  if (g_initialFrame) {
    g_initialFrame = false;
    input::initialize();
  }
  return window::poll_events();
}

bool begin_frame() noexcept {
  ZoneScoped;
#ifdef AURORA_ENABLE_GX
  {
    if (!window::is_presentable()) {
      webgpu::release_surface();
      return false;
    }
    if (window::is_paused()) {
      return false;
    }
    if (!g_surface) {
      webgpu::refresh_surface(true);
      if (!g_surface) {
        return false;
      }
    }
  }

  imgui::new_frame(window::get_window_size());
  if (!gfx::begin_frame()) {
    return false;
  }
#endif
  return true;
}

void end_frame() noexcept {
  ZoneScoped;
#ifdef AURORA_ENABLE_GX
  gfx::finish();
  auto imguiDrawData = imgui::freeze();

  // The game's XFB, when VI is driving the display: the texture a display
  // copy produced at the current XFB address, or its RAM conversion. A
  // black XFB (or none) leaves the normal present path in charge.
  const gfx::TextureHandle* xfbFound = nullptr;
  if (!vi::output_blanked()) {
    xfbFound = gfx::gxcore::lookup_xfb_texture(vi::current_xfb());
  }
  const webgpu::TextureWithSampler overrideSrc = webgpu::present_override();  // HD movie frame, if any
  uint32_t contentW = overrideSrc.texture ? overrideSrc.size.width
                                          : xfbFound != nullptr && *xfbFound && (*xfbFound)->texture ? (*xfbFound)->size.width : webgpu::present_source().size.width;
  uint32_t contentH = overrideSrc.texture ? overrideSrc.size.height
                                          : xfbFound != nullptr && *xfbFound && (*xfbFound)->texture ? (*xfbFound)->size.height : webgpu::present_source().size.height;
  // The shape of the picture. A console always outputs a 4:3 frame, whatever the size of the buffer scanned out:
  // Budokai 1's 640x224, Budokai 2's 512x224 and Sagas's 640x480 all fill the same 4:3 television, so the buffer's
  // own width and height say nothing about the shape. Only content the console drew (an XFB, the EFB, an HD movie
  // frame that replaces it) is a 4:3 frame; it is scaled to the viewport by the copy pass. Widescreen (aspect > 0):
  // the 16:9 view a game squeezed into its 4:3 frame is shown at that shape; stretch (aspect < 0): the window's.
  const auto& surface = webgpu::g_graphicsConfig.surfaceConfiguration;
  const float aspect = window::present_aspect();
  if (aspect < 0.f) {
    contentW = surface.width;
    contentH = surface.height;
  } else if (aspect > 0.f && contentH > 0u) {
    contentW = std::max<uint32_t>(1u, static_cast<uint32_t>(std::lround(static_cast<double>(contentH) * aspect)));
  } else if (contentW > 0u && contentH > 0u) {
    contentW = 4u;  // only the ratio matters to the viewport, and 4:3 exactly fills a 4:3 window (no rounding band)
    contentH = 3u;
  }
  const auto viewport = webgpu::calculate_present_viewport(surface.width, surface.height, contentW, contentH);

  wgpu::BindGroup rmlBindGroup;
  bool rmlOverlay = false;
#if AURORA_ENABLE_RMLUI
  if (rmlui::is_initialized()) {
    auto rmlFrame = rmlui::record_frame(viewport);
    rmlBindGroup = std::move(rmlFrame.bindGroup);
    rmlOverlay = rmlFrame.overlay;
  }
#endif

  gfx::TextureHandle xfbHandle;
  if (xfbFound != nullptr) {
    xfbHandle = *xfbFound;
  }
  gfx::end_frame([rmlBindGroup = std::move(rmlBindGroup), rmlOverlay, viewport,
                  imguiDrawData,
                  xfbHandle = std::move(xfbHandle), overrideSrc](wgpu::CommandEncoder& encoder) {
    wgpu::Texture currentTexture;
    wgpu::TextureView currentView;
    auto surfaceStatus = wgpu::SurfaceGetCurrentTextureStatus::Error;
    // SAGAS_NO_PRESENT=1 (benchmarks only): render the present blit and overlay into an offscreen texture of the
    // swapchain's size and format instead of acquiring and presenting. All CPU, GX, decode and GPU work stays; only
    // the hand-off to the window system goes. For a private Xvfb without DRI3 the Vulkan present is Mesa's software
    // copy, which blocked the GPU thread and backed up the whole pipeline (not what a real display costs).
    static const bool noPresent = std::getenv("SAGAS_NO_PRESENT") && std::getenv("SAGAS_NO_PRESENT")[0] == '1';
    if (noPresent) {
      static wgpu::Texture offscreen;
      static uint32_t ow = 0, oh = 0;
      const auto& sc = webgpu::g_graphicsConfig.surfaceConfiguration;
      if (sc.width && sc.height) {
        if (!offscreen || ow != sc.width || oh != sc.height) {
          const wgpu::TextureDescriptor desc{.label = "No-present target", .usage = wgpu::TextureUsage::RenderAttachment,
                                             .size = {sc.width, sc.height, 1}, .format = sc.format};
          offscreen = g_device.CreateTexture(&desc); ow = sc.width; oh = sc.height;
        }
        currentTexture = offscreen;
        currentView = currentTexture.CreateView();
        surfaceStatus = wgpu::SurfaceGetCurrentTextureStatus::SuccessOptimal;
      }
    } else {
      window::SurfaceLock surfaceLock;
      if (window::is_presentable() && g_surface) {
        ZoneScopedN("Acquire texture");
        wgpu::SurfaceTexture surfaceTexture;
        g_surface.GetCurrentTexture(&surfaceTexture);
        surfaceStatus = surfaceTexture.status;
        if (surfaceStatus == wgpu::SurfaceGetCurrentTextureStatus::SuccessOptimal) {
          currentTexture = std::move(surfaceTexture.texture);
          currentView = currentTexture.CreateView();
        }
      }
    }

    const bool canPresent = currentTexture && currentView;
    if (canPresent) {
      wgpu::BindGroup presentBindGroup;
      if (rmlBindGroup && !rmlOverlay) {
        presentBindGroup = rmlBindGroup;
      } else if (overrideSrc.texture) {
        presentBindGroup = webgpu::create_copy_bind_group(overrideSrc);
      } else if (xfbHandle && xfbHandle->texture) {
        // Present the XFB texture directly, sampled with the present source's sampler.
        const auto& xfb = *xfbHandle;
        presentBindGroup = webgpu::create_copy_bind_group(webgpu::TextureWithSampler{
            xfb.texture, xfb.sampleTextureView, xfb.size, xfb.format, webgpu::present_source().sampler});
      } else {
        const auto& resampledSource = webgpu::resample_present_source(encoder, viewport);
        presentBindGroup = webgpu::create_copy_bind_group(resampledSource);
      }
      {
        const std::array attachments{
            wgpu::RenderPassColorAttachment{
                .view = currentView,
                .loadOp = wgpu::LoadOp::Clear,
                .storeOp = wgpu::StoreOp::Store,
            },
        };
        const wgpu::RenderPassDescriptor renderPassDescriptor{
            .label = "Present blit",
            .colorAttachmentCount = attachments.size(),
            .colorAttachments = attachments.data(),
            .timestampWrites = webgpu::gpu_prof::pass_writes("Present blit"),
        };
        const auto pass = encoder.BeginRenderPass(&renderPassDescriptor);
        pass.SetLabel("Present blit");
        // the world-FX colour grade applies to the game picture (XFB or resampled EFB), not to a menu page or an HD movie frame
        const bool graded = !overrideSrc.texture && !(rmlBindGroup && !rmlOverlay) && webgpu::present_grade_on() &&
                            webgpu::g_GradedCopyPipeline && webgpu::g_GradeBindGroup;
        // LOOK (2.0): a cropped override (gecore look picture) uses the crop copy; every full override / XFB / EFB keeps the plain copy
        const bool cropped = !graded && overrideSrc.texture && !(rmlBindGroup && !rmlOverlay) && webgpu::g_CopyCropPipeline && webgpu::g_CropBindGroup &&
                             (overrideSrc.crop[0] != 0.f || overrideSrc.crop[1] != 0.f || overrideSrc.crop[2] != 1.f || overrideSrc.crop[3] != 1.f);
        if (cropped) webgpu::set_present_crop(overrideSrc.crop);
        pass.SetPipeline(graded ? webgpu::g_GradedCopyPipeline : cropped ? webgpu::g_CopyCropPipeline : webgpu::g_CopyPipeline);
        pass.SetBindGroup(0, presentBindGroup, 0, nullptr);
        if (graded) pass.SetBindGroup(1, webgpu::g_GradeBindGroup, 0, nullptr);
        if (cropped) pass.SetBindGroup(1, webgpu::g_CropBindGroup, 0, nullptr);
        set_present_viewport(pass, viewport, webgpu::g_graphicsConfig.surfaceConfiguration.width,
                             webgpu::g_graphicsConfig.surfaceConfiguration.height);

        pass.Draw(3);
        if (rmlBindGroup && rmlOverlay) {
          pass.SetPipeline(webgpu::g_CopyPremultipliedAlphaPipeline);
          pass.SetBindGroup(0, rmlBindGroup, 0, nullptr);
          pass.Draw(3);
        }
        pass.End();
      }
      {
        const std::array attachments{
            wgpu::RenderPassColorAttachment{
                .view = currentView,
                .loadOp = wgpu::LoadOp::Load,
                .storeOp = wgpu::StoreOp::Store,
            },
        };
        const wgpu::RenderPassDescriptor renderPassDescriptor{
            .label = "ImGui render pass",
            .colorAttachmentCount = attachments.size(),
            .colorAttachments = attachments.data(),
            .timestampWrites = webgpu::gpu_prof::pass_writes("ImGui"),
        };
        const auto pass = encoder.BeginRenderPass(&renderPassDescriptor);
        pass.SetViewport(0.f, 0.f, static_cast<float>(webgpu::g_graphicsConfig.surfaceConfiguration.width),
                         static_cast<float>(webgpu::g_graphicsConfig.surfaceConfiguration.height), 0.f, 1.f);
        imgui::render(pass, imguiDrawData);
        pass.End();
      }
    } else {
      Log.info("Skipping present; window not presentable");
    }
    webgpu::gpu_prof::frame_end(encoder);
    const wgpu::CommandBufferDescriptor cmdBufDescriptor{.label = "Redraw command buffer"};
    const auto buffer = encoder.Finish(&cmdBufDescriptor);
    {
      ZoneScopedN("Queue Submit");
      g_queue.Submit(1, &buffer);
    }
    webgpu::gpu_prof::after_submit();
    if (canPresent && noPresent) {
      gfx::after_present();  // the frame's bookkeeping, without the window-system hand-off
    } else if (canPresent && g_surface) {
      ZoneScopedN("Present");
      wgpu::ConvertibleStatus status = wgpu::Status::Error;
      nimbus::present::wait_for_slot();   // 2.4: a paced picture waits for the refresh it is due at (Android; no-op otherwise), before the surface lock
      {
        window::SurfaceLock surfaceLock;
        if (window::is_presentable()) {
          status = g_surface.Present();
        }
      }
      if (status) {
        webgpu::gl_after_present();
        gfx::after_present();
      } else {
        Log.warn("Surface present failed");
        webgpu::release_surface();
      }
    } else if (g_surface) {
      switch (surfaceStatus) {
      case wgpu::SurfaceGetCurrentTextureStatus::Timeout:
        Log.warn("Surface texture acquisition timed out");
        break;
      case wgpu::SurfaceGetCurrentTextureStatus::SuccessSuboptimal:
      case wgpu::SurfaceGetCurrentTextureStatus::Outdated:
        Log.info("Surface texture is {}, reconfiguring swapchain", magic_enum::enum_name(surfaceStatus));
        window::push_custom_event(window::CustomEvent::RefreshSurface);
        break;
      case wgpu::SurfaceGetCurrentTextureStatus::Lost:
        Log.warn("Surface texture is {}, releasing surface", magic_enum::enum_name(surfaceStatus));
        webgpu::release_surface();
        break;
      case wgpu::SurfaceGetCurrentTextureStatus::Error:
        Log.warn("Surface texture is {}, dropping surface", magic_enum::enum_name(surfaceStatus));
        g_surface = {};
        break;
      default:
        if (!window::is_presentable()) {
          webgpu::release_surface();
        } else {
          Log.error("Failed to get surface texture: {}", magic_enum::enum_name(surfaceStatus));
        }
        break;
      }
    }
    gfx::after_submit();

    TracyPlotConfig("aurora: lastVertSize", tracy::PlotFormatType::Memory, false, true, 0);
    TracyPlotConfig("aurora: lastUniformSize", tracy::PlotFormatType::Memory, false, true, 0);
    TracyPlotConfig("aurora: lastIndexSize", tracy::PlotFormatType::Memory, false, true, 0);
    TracyPlotConfig("aurora: lastStorageSize", tracy::PlotFormatType::Memory, false, true, 0);
    TracyPlotConfig("aurora: lastTextureUploadSize", tracy::PlotFormatType::Memory, false, true, 0);

    TracyPlot("aurora: queuedPipelines", static_cast<int64_t>(gfx::g_stats.queuedPipelines));
    TracyPlot("aurora: createdPipelines", static_cast<int64_t>(gfx::g_stats.createdPipelines));
    TracyPlot("aurora: drawCallCount", static_cast<int64_t>(gfx::g_stats.drawCallCount));
    TracyPlot("aurora: mergedDrawCallCount", static_cast<int64_t>(gfx::g_stats.mergedDrawCallCount));
    TracyPlot("aurora: lastVertSize", static_cast<int64_t>(gfx::g_stats.lastVertSize));
    TracyPlot("aurora: lastUniformSize", static_cast<int64_t>(gfx::g_stats.lastUniformSize));
    TracyPlot("aurora: lastIndexSize", static_cast<int64_t>(gfx::g_stats.lastIndexSize));
    TracyPlot("aurora: lastStorageSize", static_cast<int64_t>(gfx::g_stats.lastStorageSize));
    TracyPlot("aurora: lastTextureUploadSize", static_cast<int64_t>(gfx::g_stats.lastTextureUploadSize));
  });

#endif
}
} // namespace
} // namespace aurora

// C API bindings
AuroraInfo aurora_initialize(int argc, char* argv[], const AuroraConfig* config) {
  return aurora::initialize(argc, argv, *config);
}
void aurora_shutdown() { aurora::shutdown(); }
const AuroraEvent* aurora_update() { return aurora::update(); }
bool aurora_begin_frame() { return aurora::begin_frame(); }
void aurora_end_frame() { aurora::end_frame(); }
AuroraBackend aurora_get_backend() { return aurora::g_config.desiredBackend; }
const AuroraBackend* aurora_get_available_backends(size_t* count) {
  if (count != nullptr) {
    *count = aurora::PreferredBackendOrder.size();
  }
  return aurora::PreferredBackendOrder.data();
}
void aurora_set_log_level(AuroraLogLevel level) { aurora::g_config.logLevel = level; }
void aurora_set_pause_on_focus_lost(bool value) { aurora::g_config.pauseOnFocusLost = value; }
void aurora_set_background_input(bool value) {
  aurora::g_config.allowJoystickBackgroundEvents = value;
  aurora::window::set_background_input(value);
}
void aurora_set_resampler(AuroraSampler sampler) {
#ifdef AURORA_ENABLE_GX
  aurora::webgpu::set_resampler(sampler);
#else
  (void)sampler;
#endif
}
void aurora_lock_efb_size(uint32_t width, uint32_t height) {
  aurora::window::lock_efb_size(width, height);
}
