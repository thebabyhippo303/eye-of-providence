// SPDX-License-Identifier: GPL-3.0-only
#if defined(__GNUC__)
#pragma GCC visibility push(default)
#endif
#include <providence/eop.h>
#include <providence/gx_copy.h>
#if defined(__GNUC__)
#pragma GCC visibility pop
#endif
#include "eop_queue.hpp"
#include "eop_error.h"
#include "eop_gs_transfer.hpp"
#include <stdexcept>
#include "eop_validation.hpp"
#include "eop_backend.hpp"
#include "../renderer/base/include/nimbus/renderer_diagnostics.hpp"
#include <dawn/native/DawnNative.h>
#include <gecore/ge_renderer.hpp>
#include <gscore/gs_renderer.hpp>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace {
namespace gs = nimbus::gscore;
namespace ge = nimbus::gecore;
constexpr unsigned wait_ms = 10000;
thread_local char last_error[384]{};

int fail(const char* message) {
  std::snprintf(last_error, sizeof last_error, "%s", message);
  return 0;
}

int fail_terminal(const char* failure) {
  std::snprintf(last_error, sizeof last_error, "The Vulkan device failed in this context (%s); it can draw no more: "
                "close it and open another.", failure && *failure ? failure : "no detail");
  return 0;
}

// Request a surface-independent device. Never attach to a launcher's window,
// consume game settings, or select a software adapter.
struct GPU : eop::Gpu {
  // An error no frame's scope captured (device loss, out of memory, an internal error, or a call outside a submit):
  // the context can draw no more. A frame's own validation errors are scoped in eop_submit and refuse that frame only.
  std::atomic_flag recording_failure = ATOMIC_FLAG_INIT;
  std::atomic<bool> failed{false};
  char failure[160]{};
  EopCache cache{};
  ~GPU() { eop::release(instance, adapter, device, queue); }

  bool open(const EopCache* host_cache) {
    const auto timed = wgpu::InstanceFeatureName::TimedWaitAny;
    dawn::native::DawnInstanceDescriptor logging;
    if (!nimbus::diagnostics::verbose)
      logging.SetLoggingCallback([](wgpu::LoggingType, wgpu::StringView) {});
    wgpu::InstanceDescriptor desc{};
    desc.nextInChain = &logging;
    desc.requiredFeatureCount = 1;
    desc.requiredFeatures = &timed;
    dawn::native::Instance native(&desc);
    instance = wgpu::Instance(native.Get());
    if (!instance) return fail("Cannot initialize the Dawn WebGPU instance.");

    // A Vulkan loader can enumerate a CPU implementation before a hardware GPU.
    // Check capabilities on each actual adapter, independent of loader order.
    wgpu::RequestAdapterOptions options{};
    options.backendType = wgpu::BackendType::Vulkan;
    options.powerPreference = wgpu::PowerPreference::HighPerformance;
    bool saw_cpu = false, saw_hardware = false;
    for (const auto& candidate : native.EnumerateAdapters(&options)) {
      wgpu::Adapter current(candidate.Get());
      wgpu::AdapterInfo info;
      if (!current || current.GetInfo(&info) != wgpu::Status::Success) continue;
      if (info.adapterType == wgpu::AdapterType::CPU) {
        saw_cpu = true;
        continue;
      }
      saw_hardware = true;
      if (!current.HasFeature(wgpu::FeatureName::NimbusDynamicRenderState)) continue;
      adapter = std::move(current);
      break;
    }
    if (!adapter) {
      if (saw_hardware) return fail("No hardware adapter supports the required dynamic render state.");
      if (saw_cpu) return fail("Rendering requires a hardware Vulkan adapter. Only CPU adapters were found.");
      return fail("No supported Vulkan adapter. Check the hardware driver and device access.");
    }

    std::vector<wgpu::FeatureName> features{wgpu::FeatureName::NimbusDynamicRenderState};
    for (auto feature : {wgpu::FeatureName::NimbusDynamicBlendState, wgpu::FeatureName::DualSourceBlending,
                         wgpu::FeatureName::ImplicitDeviceSynchronization}) {
      if (adapter.HasFeature(feature)) features.push_back(feature);
    }
    wgpu::DeviceDescriptor dd{};
    dd.requiredFeatures = features.data();
    dd.requiredFeatureCount = features.size();
    const char* toggles[] = {"vulkan_use_extended_dynamic_state"};
    wgpu::DawnTogglesDescriptor enable{};
    enable.enabledToggles = toggles;
    enable.enabledToggleCount = 1;
    wgpu::DawnCacheDeviceDescriptor blobs{};
    if (host_cache && (host_cache->load || host_cache->store)) {
      cache = *host_cache;  // Host need not retain the descriptor.
      blobs.functionUserdata = cache.user;
      blobs.loadDataFunction = cache.load;
      blobs.storeDataFunction = cache.store;
      enable.nextInChain = &blobs;
    }
    dd.nextInChain = &enable;
    dd.SetUncapturedErrorCallback([](const wgpu::Device&, wgpu::ErrorType,
                                     wgpu::StringView message, GPU* gpu) {
      if (!gpu->recording_failure.test_and_set()) {
        eop::first_line(gpu->failure, message);
        gpu->failed.store(true, std::memory_order_release);
      }
    }, this);
    auto requested = std::make_shared<wgpu::Device>();
    auto future = adapter.RequestDevice(&dd, wgpu::CallbackMode::WaitAnyOnly,
        [requested](wgpu::RequestDeviceStatus s, wgpu::Device value, wgpu::StringView) {
          if (s == wgpu::RequestDeviceStatus::Success) *requested = std::move(value);
        });
    if (instance.WaitAny(future, 5000000000ull) != wgpu::WaitStatus::Success || !*requested)
      return fail("Dawn could not open a Vulkan device with the required features.");
    device = std::move(*requested);
    queue = device.GetQueue();
    return queue ? true : fail("Dawn did not provide a command queue.");
  }
};

template<class T>
bool check_frame(const void* data, size_t bytes, uint32_t magic, unsigned version) {
  if (!data || bytes < sizeof(T) || bytes > UINT32_MAX) return false;
  T h;
  std::memcpy(&h, data, sizeof h);
  if (h.magic != magic || h.version != version || h.header_bytes != sizeof(T) ||
      h.total_bytes != bytes || h.record_bytes > bytes - sizeof(T) ||
      h.blob_offset > bytes || h.blob_bytes > bytes - h.blob_offset)
    return false;
  if constexpr (std::is_same_v<T, NimbusGsFrameHeader>) {
    // The GS producer writes the blob directly after the header and appends
    // records at the next 16-byte boundary. Other producers put records first.
    // Widen before rounding, even when the packet length is near UINT32_MAX.
    if (h.blob_offset == sizeof(T)) {
      const uint64_t aligned = (uint64_t(h.blob_bytes) + 15u) & ~uint64_t(15u);
      return aligned <= bytes - sizeof(T) - h.record_bytes;
    }
  }
  return h.blob_offset >= sizeof(T) + h.record_bytes;
}
}  // namespace

struct EopContext {
  GPU gpu;
  std::vector<uint64_t> storage;
  std::unique_ptr<gs::GsRenderer> raster;
  std::unique_ptr<ge::GeRenderer> portable;
  std::unique_ptr<eop::Backend> backend;
  // A fixed-size compositor knows its dimensions before it has a picture.
  bool backend_has_picture = false;
  bool gc = false;
  std::shared_ptr<eop::GsConnection> gs_link;
  // The GPU refused the last frame after it may have drawn part of it: no picture until a frame is accepted.
  bool picture_refused = false;

  ~EopContext() {
    gs_link.reset();
    // Finish while the pipelines, textures and device are still alive.
    if (gpu.queue && !eop::drain(gpu.instance, gpu.queue, wait_ms))
      fail("The Vulkan queue did not finish during shutdown.");
    backend.reset();
    raster.reset();
    portable.reset();
  }
};

extern "C" int eop_internal_error(const char* reason) {
  if (reason) return fail(reason);
  last_error[0] = 0;
  return 0;
}

extern "C" unsigned eop_api_version() { return EOP_API_VERSION; }
extern "C" const char* eop_last_error() { return last_error; }

extern "C" EopContext* eop_open(const char* console, unsigned scale) {
  return eop_open_cached(console, scale, nullptr);
}

static EopContext* open_context(const char* console, unsigned scale, const EopCache* cache,
                                const eop::GcOptions* gc_options) {
  static_assert(std::endian::native == std::endian::little);
  nimbus::diagnostics::PublicCall diagnostics;
  last_error[0] = '\0';
  const bool ps2 = console && std::strcmp(console, "ps2") == 0;
  const bool psp = console && std::strcmp(console, "psp") == 0;
  using Factory = std::unique_ptr<eop::Backend> (*)(const eop::Gpu&, unsigned, std::string&);
  Factory factory = nullptr;
#if defined(EOP_OFFSCREEN_GC)
  if (console && !std::strcmp(console, "gc")) factory = eop::make_gc;
#endif
#if defined(EOP_OFFSCREEN_GBA)
  if (console && !std::strcmp(console, "gba")) factory = eop::make_gba;
#endif
  if (!ps2 && !psp && !factory) {
    fail("Unsupported console for this build.");
    return nullptr;
  }
  if (scale < 1 || scale > 8) {
    fail("Scale must be between 1 and 8.");
    return nullptr;
  }
  try {
    auto ctx = std::make_unique<EopContext>();
    auto& gpu = ctx->gpu;
    if (!gpu.open(cache)) return nullptr;
    if (factory) {
      std::string error;
      ctx->gc = std::strcmp(console, "gc") == 0;
#if defined(EOP_OFFSCREEN_GC)
      if (gc_options) ctx->backend = eop::make_gc(gpu, scale, *gc_options, error);
      else
#endif
        ctx->backend = factory(gpu, scale, error);
      if (!ctx->backend) {
        fail(error.empty() ? "Could not initialize the requested console." : error.c_str());
        return nullptr;
      }
    } else if (ps2) {
      ctx->raster = std::make_unique<gs::GsRenderer>(gpu.device, gpu.queue, 0, gs::StencilRule::Keep);
      gs::GsRenderOptions options{};
      options.scale = scale;
      options.stencil_rule = gs::StencilRule::Keep;
      ctx->raster->set_options(options);
    } else {
      ctx->portable = std::make_unique<ge::GeRenderer>(gpu.device, gpu.queue);
      ge::GeRenderOptions options{};
      options.scale = scale;
      // The console's picture: none of the game renderer's looks (eop.h: no game rules unless a host asks for a profile).
      options.ki_style = false;          // additive textured draws as blended, without the hot core, bands and rim
      options.shadow_enhanced = false;   // small 4444 targets sampled as stored
      options.display_aa = false;        // the shown target copied as it is at every scale
      ctx->portable->set_options(options);
    }
    if (gpu.failed) {
      fail("The graphics driver rejected renderer initialization.");
      return nullptr;
    }
    return ctx.release();
  } catch (...) {
    fail("Could not construct the renderer.");
    return nullptr;
  }
}

extern "C" EopContext* eop_open_cached(const char* console, unsigned scale, const EopCache* cache) {
  return open_context(console, scale, cache, nullptr);
}

extern "C" EopContext* eop_gc_open(unsigned scale, unsigned flags, const EopCache* cache) {
  if (flags & ~(EOP_GC_GPU_TEXTURES | EOP_GC_COMPACT_VERTICES | EOP_GC_ROUND_BLENDS)) {
    fail("Unknown GameCube rendering options.");
    return nullptr;
  }
  eop::GcOptions opts;
  opts.gpu_texture_decode = (flags & EOP_GC_GPU_TEXTURES) != 0;
  opts.compact_vertices = (flags & EOP_GC_COMPACT_VERTICES) != 0;
  opts.efb_requantize = (flags & EOP_GC_ROUND_BLENDS) != 0;
  return open_context("gc", scale, cache, &opts);
}

extern "C" int eop_submit(EopContext* ctx, const void* bytes, size_t size) {
  nimbus::diagnostics::PublicCall diagnostics;
  last_error[0] = '\0';
  if (!ctx) return fail("No renderer context.");
  if (!bytes || !size || size > UINT32_MAX) return fail("Missing or oversized packet.");
  bool valid = ctx->backend || (ctx->raster
      ? check_frame<NimbusGsFrameHeader>(bytes, size, NIMBUS_GS_FRAME_MAGIC, NIMBUS_GS_STREAM_VERSION_3)
      : check_frame<NimbusGeFrameHeader>(bytes, size, NIMBUS_GE_FRAME_MAGIC, NIMBUS_GE_STREAM_VERSION));
  if (!valid) return fail("Truncated frame or incorrect console, version, or packet size.");
  if (ctx->gpu.failed) return fail_terminal(ctx->gpu.failure);
  try {
    ctx->storage.resize((size + 7) / 8);
    std::memcpy(ctx->storage.data(), bytes, size);
    auto* data = ctx->storage.data();
    std::string error;
    // A PS2 frame must hold every upload it names where it names it; one that does not is refused here, before any GPU work, rather
    // than drawn with black texels. The renderer's uploads stay as they were.
    if (ctx->raster && !ctx->raster->check_uploads(reinterpret_cast<const NimbusGsFrameHeader*>(data), size, &error))
      return fail(error.c_str());
    // Every GPU call of this frame runs in a validation scope: an error the device reports refuses this frame and
    // leaves the context usable (device loss and out-of-memory stay uncaptured, and terminal).
    auto& gpu = ctx->gpu;
    const auto status = eop::checked_frame(gpu.instance, gpu.device, uint64_t(wait_ms) * 1000000ull, [&] {
      return ctx->backend ? ctx->backend->submit(data, size, error) : ctx->raster
          ? ctx->raster->render(reinterpret_cast<const NimbusGsFrameHeader*>(data), size)
          : ctx->portable->render(reinterpret_cast<const NimbusGeFrameHeader*>(data), size);
    });
    gpu.instance.ProcessEvents();
    if (gpu.failed) return fail_terminal(gpu.failure);
    if (!status.answered || status.threw || status.invalid) {
      ctx->picture_refused = true;
      if (!status.answered) return fail("The GPU did not report whether it accepted the frame.");
      if (status.threw) return fail("Could not submit the frame.");
      const std::string why = std::string("The GPU refused the frame's commands: ") +
                              (status.reason[0] ? status.reason : "validation error");
      return fail(why.c_str());
    }
    const bool ok = status.encoded;
    if (ok) {
      ctx->picture_refused = false;
      if (ctx->backend) ctx->backend_has_picture = true;
    }
    return ok ? 1 : fail(error.empty() ? "The renderer rejected the frame records." : error.c_str());
  } catch (...) {
    return fail("Could not submit the frame.");
  }
}

extern "C" int eop_wait(EopContext* ctx, unsigned timeout_ms) {
  nimbus::diagnostics::PublicCall diagnostics;
  last_error[0] = '\0';
  if (!ctx) return fail("No renderer context.");
  try {
    auto& gpu = ctx->gpu;
    if (gpu.failed) return fail_terminal(gpu.failure);
    const bool drained = eop::drain(gpu.instance, gpu.queue, timeout_ms);
    if (gpu.failed) return fail_terminal(gpu.failure);
    return drained ? 1 : fail("Timed out waiting for the GPU to finish the submitted frames.");
  } catch (...) {
    return fail("Could not wait for the GPU.");
  }
}

extern "C" int eop_read_rgba8(EopContext* ctx, void* dst, size_t cap, unsigned* w, unsigned* h) {
  nimbus::diagnostics::PublicCall diagnostics;
  last_error[0] = '\0';
  if (w) *w = 0;
  if (h) *h = 0;
  if (!ctx || !w || !h) return fail("A context and both dimension outputs are required.");
  if (!eop_wait(ctx, wait_ms)) return 0;
  if (ctx->picture_refused)
    return fail("The GPU refused the last frame, which may have drawn part of the picture: none until a frame is accepted.");
  const bool shown = ctx->backend ? ctx->backend_has_picture : ctx->raster ? bool(ctx->raster->picture()) : bool(ctx->portable->picture());
  if (!shown) return fail("No displayed frame is available.");
  *w = ctx->backend ? ctx->backend->width() : ctx->raster ? ctx->raster->picture_width() : ctx->portable->picture_width();
  *h = ctx->backend ? ctx->backend->height() : ctx->raster ? ctx->raster->picture_height() : ctx->portable->picture_height();
  if (!*w || !*h || *w > SIZE_MAX / 4 / *h) return fail("Invalid picture dimensions.");
  if (!dst || !cap) return 1;
  size_t required = size_t(*w) * *h * 4;
  if (cap < required) return fail("The RGBA output buffer is too small.");
  try {
    auto& instance = ctx->gpu.instance;
    if (ctx->portable) {
      const bool copied = ctx->portable->read_picture_opaque(instance, dst, cap);
      if (ctx->gpu.failed) return fail_terminal(ctx->gpu.failure);
      return copied ? 1 : fail("GPU readback did not return the expected portable picture.");
    }
    std::vector<uint8_t> rgba;
    unsigned width = *w, height = *h;
    std::string error;
    bool ok = ctx->backend ? ctx->backend->read_rgba8(rgba, error)
                           : ctx->raster->read_picture(instance, &rgba, &width, &height);
    if (ctx->gpu.failed) return fail_terminal(ctx->gpu.failure);
    if (!ok || width != *w || height != *h || rgba.size() != required)
      return fail(error.empty() ? "GPU readback did not return the expected picture." : error.c_str());
    for (size_t i = 3; i < rgba.size(); i += 4) rgba[i] = 255;
    std::memcpy(dst, rgba.data(), rgba.size());
    return 1;
  } catch (...) {
    return fail("Failed to read RGBA pixels.");
  }
}

namespace {
bool valid_gc_context(EopContext* ctx) {
  last_error[0] = '\0';
  if (!ctx || !ctx->gc || !ctx->backend) return fail("A GameCube context is required.");
  if (ctx->gpu.failed) return fail_terminal(ctx->gpu.failure);
  return true;
}
}  // namespace

extern "C" int eop_gc_capture_copies(EopContext* ctx, unsigned flags) {
  nimbus::diagnostics::PublicCall diagnostics;
  if (!valid_gc_context(ctx)) return 0;
  try {
    std::string why;
    if (!ctx->backend->capture_copies(flags, why)) return fail(why.c_str());
    return 1;
  } catch (...) {
    return fail("Could not select GX copy capture.");
  }
}

extern "C" int eop_gc_copy_count(EopContext* ctx) {
  nimbus::diagnostics::PublicCall diagnostics;
  if (!valid_gc_context(ctx)) return -1;
  try {
    return static_cast<int>(ctx->backend->copy_count());
  } catch (...) {
    fail("Could not count captured GX copies.");
    return -1;
  }
}

extern "C" int eop_gc_read_copy(EopContext* ctx, unsigned index, EopGcCopyInfo* info,
                                void* dst, size_t capacity, size_t* bytes) {
  nimbus::diagnostics::PublicCall diagnostics;
  if (info) *info = {};
  if (bytes) *bytes = 0;
  if (!valid_gc_context(ctx)) return 0;
  if (!info || !bytes) return fail("GX readback needs both descriptor and size outputs.");
  if (dst && capacity && !eop_wait(ctx, wait_ms)) return 0;
  try {
    std::string why;
    const bool ok = ctx->backend->read_copy(index, *info, dst, capacity, *bytes, why);
    if (ctx->gpu.failed) return fail_terminal(ctx->gpu.failure);
    return ok ? 1 : fail(why.empty() ? "Could not read the captured GX copy." : why.c_str());
  } catch (...) {
    return fail("Could not read the captured GX copy.");
  }
}

std::weak_ptr<eop::GsConnection> eop::gs_connection(EopContext* ctx) {
  if (!ctx || !ctx->raster) return {};
  if (!ctx->gs_link) ctx->gs_link = std::make_shared<GsConnection>(GsConnection{ctx});
  return ctx->gs_link;
}

void eop::gs_download(const GsConnection& link, const std::vector<uint8_t>& hidden,
                      uint64_t frame, uint64_t key, std::vector<uint8_t>& pixels) {
  if (!eop_submit(link.context, hidden.data(), hidden.size()) || !eop_wait(link.context, wait_ms))
    throw std::runtime_error(eop_last_error());
  std::vector<uint8_t> bytes;
  uint64_t seq = 0, address = 0;
  if (!link.context->raster->take_readback(&bytes, &seq, &address) ||
      seq != frame || address != key || bytes.size() != pixels.size())
    throw std::runtime_error("The GS renderer did not return the requested region.");
  pixels.swap(bytes);
}

extern "C" void eop_close(EopContext* ctx) {
  nimbus::diagnostics::PublicCall diagnostics;
  last_error[0] = '\0';
  delete ctx;
}
