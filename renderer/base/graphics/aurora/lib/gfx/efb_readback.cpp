// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
//
// efb_readback.hpp. One grab is in flight at a time: a request that arrives meanwhile stays armed for a later
// after_submit(). The staged copy and the finished frame are guarded by one lock; the arming flags are atomics, since
// the map callback may run on any thread. after_submit() runs on the submit thread only.

#include "efb_readback.hpp"

#include "common.hpp"
#include "../webgpu/gpu.hpp"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <utility>
#include <vector>

namespace aurora::gfx::efb_readback {
namespace {

Module Log("nimbus::gfx::readback");

// A copy on its way back: the staging buffer and the source geometry (rows `pitch` bytes apart, BGRA or RGBA).
struct Staged {
  wgpu::Buffer buffer;
  uint32_t width = 0, height = 0, pitch = 0;
  bool bgra = false;
};
// The newest finished frame; `fresh` until take() hands it out.
struct Frame {
  std::vector<uint8_t> rgba;
  uint32_t width = 0, height = 0;
  bool fresh = false;
};
struct Grabber {
  std::mutex lock;  // staged, spare, frame
  Staged staged;
  // The last grab's staging buffer, unmapped, kept for the next grab of the same size: frame digests and continuous
  // grabs read back every frame, and a fresh buffer each time sent the render worker into the kernel's GPU allocator
  // for seconds on the mini (seen stalling the GPU thread's frame slots, and through them the token acks).
  wgpu::Buffer spare;
  uint64_t spare_bytes = 0;
  Frame frame;
  std::atomic<bool> in_flight{false};  // a copy is submitted or mapping
  std::atomic<bool> armed{false};      // one grab requested
  std::atomic<bool> every_frame{false};
  std::atomic<bool> format_warned{false};
};
Grabber g;

// The byte order of an 8-bit four-channel surface: 1 RGBA, 2 BGRA; 0 for anything that cannot be handed out as rows.
int byte_order(wgpu::TextureFormat f) {
  using F = wgpu::TextureFormat;
  if (f == F::RGBA8Unorm || f == F::RGBA8UnormSrgb) return 1;
  if (f == F::BGRA8Unorm || f == F::BGRA8UnormSrgb) return 2;
  return 0;
}

// The mapped staging rows as the finished frame: pitch padding dropped, BGRA turned into RGBA.
void keep_rows(const uint8_t* mapped, const Staged& from, Frame& out) {
  const size_t row = size_t{from.width} * 4u;
  out.rgba.resize(row * from.height);
  for (uint32_t y = 0; y < from.height; ++y) {
    uint8_t* const dst = out.rgba.data() + row * y;
    std::memcpy(dst, mapped + size_t{from.pitch} * y, row);
    if (from.bgra)
      for (size_t i = 0; i < row; i += 4u) std::swap(dst[i], dst[i + 2u]);
  }
  out.width = from.width;
  out.height = from.height;
  out.fresh = true;
}

// The staging buffer mapped (or failed to). May run on any thread, also inline inside MapAsync.
void on_mapped(wgpu::MapAsyncStatus status) {
  std::lock_guard hold{g.lock};
  const bool mapped_ok = status == wgpu::MapAsyncStatus::Success;
  if (mapped_ok && g.staged.buffer) {
    const size_t bytes = size_t{g.staged.pitch} * g.staged.height;
    if (const auto* rows = static_cast<const uint8_t*>(g.staged.buffer.GetConstMappedRange(0, bytes)))
      keep_rows(rows, g.staged, g.frame);
    g.staged.buffer.Unmap();
    g.spare = std::move(g.staged.buffer);  // unmapped: the next grab of this size reuses it
    g.spare_bytes = bytes;
  } else if (!mapped_ok && status != wgpu::MapAsyncStatus::CallbackCancelled &&
             status != wgpu::MapAsyncStatus::Aborted) {
    Log.warn("efb readback: map failed, status {}", static_cast<unsigned>(status));
  }
  g.staged.buffer = {};
  g.in_flight = false;
}

bool hand_out(bool consume, const uint8_t** rgba, uint32_t* width, uint32_t* height) {
  std::lock_guard hold{g.lock};
  Frame& f = g.frame;
  const bool have = consume ? f.fresh : !f.rgba.empty() && f.width != 0 && f.height != 0;
  if (!have) return false;
  if (rgba != nullptr) *rgba = f.rgba.data();
  if (width != nullptr) *width = f.width;
  if (height != nullptr) *height = f.height;
  if (consume) f.fresh = false;
  return true;
}

}  // namespace

void request_grab() noexcept { g.armed.store(true, std::memory_order_release); }

void set_continuous(bool on) noexcept {
  g.every_frame.store(on, std::memory_order_release);
  if (on) request_grab();
}

void keep_continuous() noexcept {
  if (!is_continuous()) set_continuous(true);
}

bool is_continuous() noexcept { return g.every_frame.load(std::memory_order_acquire); }

void after_submit() {
  const bool wanted = g.every_frame.load(std::memory_order_acquire) || g.armed.load(std::memory_order_acquire);
  if (!wanted || g.in_flight || !webgpu::g_device || !webgpu::g_queue) return;  // nobody waits, or one is in flight
  const auto& shown = webgpu::present_source();
  if (!shown.texture || shown.size.width == 0 || shown.size.height == 0) return;
  const int order = byte_order(shown.format);
  if (order == 0) {
    if (!g.format_warned.exchange(true, std::memory_order_acq_rel))
      Log.warn("efb readback: present format {} cannot be read back", static_cast<unsigned>(shown.format));
    g.armed.store(false, std::memory_order_release);
    return;
  }
  const uint32_t w = shown.size.width, h = shown.size.height;
  const uint32_t pitch = (w * 4u + 255u) & ~255u;  // texture-to-buffer copies need 256-byte row alignment
  const uint64_t bytes = uint64_t{pitch} * h;
  // No Dawn call under g.lock: the map callback (on_mapped) runs under Dawn's device lock - from another thread's Tick
  // too - and takes g.lock, so creating, encoding and submitting while holding it could deadlock against that thread
  // (the same inversion stalled depth_peek). Nothing else starts a grab meanwhile: in_flight is clear only here.
  wgpu::Buffer staging;  // the previous grab's buffer, unmapped, when the size matches
  { std::lock_guard hold{g.lock}; staging = g.spare_bytes == bytes ? std::move(g.spare) : wgpu::Buffer{}; g.spare = {}; }
  {
    wgpu::BufferDescriptor buffer_desc{};
    buffer_desc.label = "efb readback staging";
    buffer_desc.size = bytes;
    buffer_desc.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::MapRead;
    if (!staging) staging = webgpu::g_device.CreateBuffer(&buffer_desc);
    if (!staging) return;
    wgpu::CommandEncoderDescriptor encoder_desc{};
    encoder_desc.label = "efb readback encoder";
    wgpu::CommandEncoder encoder = webgpu::g_device.CreateCommandEncoder(&encoder_desc);
    if (!encoder) return;
    wgpu::TexelCopyTextureInfo from{};  // mip 0, origin 0
    from.texture = shown.texture;
    wgpu::TexelCopyBufferInfo to{};
    to.buffer = staging;
    to.layout.bytesPerRow = pitch;
    to.layout.rowsPerImage = h;
    wgpu::Extent3D extent{};
    extent.width = w;
    extent.height = h;
    extent.depthOrArrayLayers = 1;
    encoder.CopyTextureToBuffer(&from, &to, &extent);
    wgpu::CommandBufferDescriptor commands_desc{};
    commands_desc.label = "efb readback commands";
    const wgpu::CommandBuffer commands = encoder.Finish(&commands_desc);
    webgpu::g_queue.Submit(1, &commands);
  }
  { std::lock_guard hold{g.lock}; g.staged = Staged{staging, w, h, pitch, order == 2}; g.in_flight = true; }
  // AllowSpontaneous may call on_mapped inline, so the lock is not held across MapAsync; `staging` keeps the buffer
  // alive through the registration.
  constexpr auto landed = [](wgpu::MapAsyncStatus status, wgpu::StringView) { on_mapped(status); };
  staging.MapAsync(wgpu::MapMode::Read, 0, bytes, wgpu::CallbackMode::AllowSpontaneous, landed);
  // Continuous mode arms the next frame again; a one-shot request is spent once its copy is submitted.
  g.armed.store(g.every_frame.load(std::memory_order_acquire), std::memory_order_release);
}

bool take(const uint8_t** rgba, uint32_t* width, uint32_t* height) { return hand_out(true, rgba, width, height); }

bool peek(const uint8_t** rgba, uint32_t* width, uint32_t* height) { return hand_out(false, rgba, width, height); }

}  // namespace aurora::gfx::efb_readback
