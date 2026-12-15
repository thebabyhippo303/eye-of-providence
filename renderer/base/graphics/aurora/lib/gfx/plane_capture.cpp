// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
//
// plane_capture.hpp. Keep the dimensions of the captured source, including scaled targets. Map
// callbacks may run inline inside MapAsync or ProcessEvents, so neither is called with the lock held; the depth plane
// is copied out of depth_peek before the lock is taken. Copy bytes that arrive before their checkpoint's plane set
// wait and are attached once it exists, each used once.
#include "plane_capture.hpp"

#include "../webgpu/gpu.hpp"
#include "depth_peek.hpp"
#include "efb_readback.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <mutex>
#include <utility>

namespace aurora::gfx::plane_capture {
namespace {

// One colour copy on its way back.
struct Snapshot {
  enum class Stage : uint8_t { Encoded, Mapping, Done };
  uint64_t id = 0;
  Checkpoint key;
  wgpu::Buffer staging;
  uint32_t w = 0, h = 0, pitch = 0;
  bool bgra = false, ok = false;
  Stage stage = Stage::Encoded;
  std::vector<uint8_t> rgba;  // tight rows once ok
};

struct EarlyBytes {
  Checkpoint key;
  std::vector<uint8_t> bytes;
};

struct Capture {
  std::mutex lock;
  bool armed = false, taken_any = false;
  Checkpoint armed_key, taken_key;
  uint64_t next_id = 1;
  std::deque<Snapshot> snapshots;
  std::vector<PlaneSet> built;  // finished, waiting for early copy bytes
  std::vector<PlaneSet> ready;  // handed out by take_completed
  std::vector<EarlyBytes> early;
};

std::atomic_bool g_on{false};

Capture& cap() {
  static Capture c;
  return c;
}

bool same(const Checkpoint& x, const Checkpoint& y) {
  return x.frame_end == y.frame_end && x.f == y.f && x.n == y.n && x.o == y.o;
}

// 1 RGBA8, 2 BGRA8 (red and blue swap on the way out); 0 for a format that cannot be read back as rows.
int byte_order(wgpu::TextureFormat f) {
  using F = wgpu::TextureFormat;
  if (f == F::RGBA8Unorm || f == F::RGBA8UnormSrgb) return 1;
  if (f == F::BGRA8Unorm || f == F::BGRA8UnormSrgb) return 2;
  return 0;
}

// Lock held: the first waiting copy bytes of set.key go to the set.
void attach_early_bytes(Capture& c, PlaneSet& set) {
  const auto hit = std::find_if(c.early.begin(), c.early.end(), [&](const EarlyBytes& e) { return same(e.key, set.key); });
  if (hit == c.early.end()) return;
  set.copy_bytes = std::move(hit->bytes);
  set.has_copy_bytes = true;
  c.early.erase(hit);
}

// Lock held.
void publish_built(Capture& c) {
  for (PlaneSet& set : c.built) {
    attach_early_bytes(c, set);
    c.ready.push_back(std::move(set));
  }
  c.built.clear();
}

// Lock held: finished snapshots at the front of the queue become plane sets, in queue order.
void collect_finished(Capture& c) {
  while (!c.snapshots.empty() && c.snapshots.front().stage == Snapshot::Stage::Done) {
    Snapshot snap = std::move(c.snapshots.front());
    c.snapshots.pop_front();
    PlaneSet out;
    out.key = snap.key;
    if (snap.ok) {
      // The mapped rows are already tightly packed RGBA. Cropping to the
      // native extent would hash only the top-left quarter at 2x resolution.
      out.color = std::move(snap.rgba);
      out.color_w = snap.w;
      out.color_h = snap.h;
      out.has_color = true;
    }
    c.built.push_back(std::move(out));
  }
  publish_built(c);
}

void on_mapped(uint64_t id, wgpu::MapAsyncStatus status) {
  Capture& c = cap();
  std::lock_guard hold{c.lock};
  const auto at = std::find_if(c.snapshots.begin(), c.snapshots.end(), [id](const Snapshot& s) { return s.id == id; });
  if (at == c.snapshots.end()) return;
  Snapshot& snap = *at;
  snap.stage = Snapshot::Stage::Done;
  if (status == wgpu::MapAsyncStatus::Success && snap.staging) {
    const auto* rows = static_cast<const uint8_t*>(snap.staging.GetConstMappedRange(0, size_t{snap.pitch} * snap.h));
    if (rows != nullptr) {
      const size_t row = size_t{snap.w} * 4u;
      snap.rgba.resize(row * snap.h);
      for (uint32_t y = 0; y < snap.h; ++y) {
        uint8_t* const dst = snap.rgba.data() + row * y;
        std::memcpy(dst, rows + size_t{snap.pitch} * y, row);
        if (snap.bgra)
          for (size_t i = 0; i < row; i += 4u) std::swap(dst[i], dst[i + 2u]);
      }
      snap.ok = true;
      snap.staging.Unmap();
    }
  }
  snap.staging = nullptr;
  collect_finished(c);
}

}  // namespace

void set_enabled(bool on) {
  if (g_on.exchange(on, std::memory_order_acq_rel) == on || on) return;
  // Called after the render worker stops. Keep next_id monotonic so that a
  // late map from this session cannot resolve a new session's checkpoint.
  std::deque<Snapshot> pending;
  Capture& c = cap();
  {
    std::lock_guard hold{c.lock};
    c.armed = c.taken_any = false;
    pending.swap(c.snapshots);
    c.built.clear();
    c.ready.clear();
    c.early.clear();
  }
  // Releasing a buffer can invoke its map callback. Do that outside the lock.
}

bool capturing() noexcept { return g_on.load(std::memory_order_acquire); }

void arm(const Checkpoint& key) {
  if (!capturing()) return;
  {
    Capture& c = cap();
    std::lock_guard hold{c.lock};
    c.armed_key = key;
    c.armed = true;
  }
  efb_readback::request_grab();  // the frame's colour and depth are read back for it
  depth_peek::request_plane();
}

bool take_arm(Checkpoint* key) {
  Capture& c = cap();
  std::lock_guard hold{c.lock};
  if (!c.armed) return false;
  if (key != nullptr) *key = c.armed_key;
  c.taken_key = c.armed_key;
  c.taken_any = true;
  c.armed = false;
  return true;
}

bool last_taken_key(Checkpoint* key) {
  Capture& c = cap();
  std::lock_guard hold{c.lock};
  if (c.taken_any && key != nullptr) *key = c.taken_key;
  return c.taken_any;
}

void encode_color_snapshot(const wgpu::CommandEncoder& encoder, const wgpu::Texture& color, wgpu::Extent3D extent,
                           const Checkpoint& key) {
  if (!capturing() || !color || !webgpu::g_device || extent.width == 0 || extent.height == 0) return;
  const wgpu::TextureFormat format = webgpu::present_source().format;  // what the colour target is presented as
  const int order = byte_order(format);
  if (order == 0) return;
  const uint32_t w = extent.width, h = extent.height;
  const uint32_t pitch = (w * 4u + 255u) & ~255u;  // texture-to-buffer copies need 256-byte row alignment
  wgpu::BufferDescriptor buffer_desc{};
  buffer_desc.label = "Plane grab colour";
  buffer_desc.size = uint64_t{pitch} * h;
  buffer_desc.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::MapRead;
  wgpu::Buffer buffer = webgpu::g_device.CreateBuffer(&buffer_desc);
  if (!buffer) return;
  wgpu::TexelCopyTextureInfo from{};
  from.texture = color;
  wgpu::TexelCopyBufferInfo to{};
  to.buffer = buffer;
  to.layout.bytesPerRow = pitch;
  to.layout.rowsPerImage = h;
  wgpu::Extent3D size{};
  size.width = w;
  size.height = h;
  size.depthOrArrayLayers = 1;
  encoder.CopyTextureToBuffer(&from, &to, &size);

  Capture& c = cap();
  std::lock_guard hold{c.lock};
  Snapshot snap;
  snap.id = c.next_id++;
  snap.key = key;
  snap.staging = std::move(buffer);
  snap.w = w;
  snap.h = h;
  snap.pitch = pitch;
  snap.bgra = order == 2;
  c.snapshots.push_back(std::move(snap));
}

void after_submit() {
  if (!capturing()) return;
  struct Start {
    uint64_t id;
    wgpu::Buffer buffer;
    uint64_t bytes;
  };
  std::vector<Start> starts;
  {
    Capture& c = cap();
    std::lock_guard hold{c.lock};
    for (Snapshot& snap : c.snapshots) {
      if (snap.stage != Snapshot::Stage::Encoded || !snap.staging) continue;
      snap.stage = Snapshot::Stage::Mapping;
      starts.push_back({snap.id, snap.staging, uint64_t{snap.pitch} * snap.h});
    }
  }
  for (const Start& s : starts)
    s.buffer.MapAsync(wgpu::MapMode::Read, 0, s.bytes, wgpu::CallbackMode::AllowSpontaneous,
                      [id = s.id](wgpu::MapAsyncStatus status, wgpu::StringView) { on_mapped(id, status); });
}

bool poll() {
  if (capturing() && webgpu::g_instance) webgpu::g_instance.ProcessEvents();  // map callbacks run from here
  if (!capturing()) return true;
  Capture& c = cap();
  std::lock_guard hold{c.lock};
  publish_built(c);
  return std::all_of(c.snapshots.begin(), c.snapshots.end(),
                     [](const Snapshot& s) { return s.stage == Snapshot::Stage::Done; });
}

void record_copy_bytes(const Checkpoint& key, const uint8_t* data, size_t size) {
  if (!capturing() || data == nullptr || size == 0) return;
  Capture& c = cap();
  std::lock_guard hold{c.lock};
  for (std::vector<PlaneSet>* sets : {&c.built, &c.ready})
    for (PlaneSet& set : *sets)
      if (!set.has_copy_bytes && same(set.key, key)) {
        set.copy_bytes.assign(data, data + size);
        set.has_copy_bytes = true;
        return;
      }
  c.early.push_back({key, std::vector<uint8_t>(data, data + size)});
}

std::vector<PlaneSet> take_completed() {
  std::vector<uint32_t> z;  // the newest depth plane, copied out before this unit's lock
  uint32_t zw = 0, zh = 0;
  if (const uint32_t* plane = nullptr; depth_peek::take_plane(&plane, &zw, &zh) && plane != nullptr && zw != 0 && zh != 0)
    z.assign(plane, plane + size_t{zw} * zh);
  Capture& c = cap();
  std::lock_guard hold{c.lock};
  publish_built(c);
  if (!z.empty()) {
    for (auto& value : z) value &= 0x00FFFFFFu;
    for (PlaneSet& set : c.ready) {
      if (set.has_depth) continue;
      set.depth = z;
      set.depth_w = zw;
      set.depth_h = zh;
      set.has_depth = true;
    }
  }
  for (PlaneSet& set : c.ready) attach_early_bytes(c, set);
  return std::exchange(c.ready, {});
}

}  // namespace aurora::gfx::plane_capture
