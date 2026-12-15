// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Reuse the shared renderer's object-pool hand-off (native_draw.hpp: PlanPool / GeometryPool).
// Decode leases one frame; the last GX-side owner returns its vector capacities.
// A frame still referenced by either thread cannot be reused. Cached storage is bounded;
// a full/over-budget return frees its CPU buffers, never waits and never drops a game frame.
#include "gecore/ge_renderer.hpp"
#include "spsc_ring.hpp"
#include <atomic>
#include <cstddef>
#include <memory>
#include <utility>

namespace nimbus::sagas {
class PspPredecodePool : public std::enable_shared_from_this<PspPredecodePool> {
 public:
  static constexpr std::size_t kMaxRetainedBytes = 64u << 20;
  explicit PspPredecodePool(std::size_t byte_limit = kMaxRetainedBytes) : byte_limit_(byte_limit) {}
  ~PspPredecodePool() {
    Entry entry;
    while (free_.try_pop(entry)) delete entry.frame;
  }
  PspPredecodePool(const PspPredecodePool&) = delete;
  PspPredecodePool& operator=(const PspPredecodePool&) = delete;

  // Construct the pool with make_shared: leases keep it alive across shutdown.
  std::shared_ptr<gecore::GePreFrame> take() {
    auto owner = shared_from_this();
    Entry entry;
    std::unique_ptr<gecore::GePreFrame> frame;
    if (free_.try_pop(entry)) {
      retained_bytes_.fetch_sub(entry.bytes, std::memory_order_relaxed);
      frame.reset(entry.frame);
    } else {
      frame = std::make_unique<gecore::GePreFrame>();
    }
    return {frame.release(), [owner = std::move(owner)](gecore::GePreFrame* returned) noexcept {
      owner->give(std::unique_ptr<gecore::GePreFrame>(returned));
    }};
  }
  std::size_t retained_bytes() const { return retained_bytes_.load(std::memory_order_relaxed); }

 private:
  struct Entry { gecore::GePreFrame* frame = nullptr; std::size_t bytes = 0; };
  static std::size_t capacity_bytes(const gecore::GePreFrame& frame) {
    return frame.verts.capacity() * sizeof(gecore::GeVertex) +
           frame.indices.capacity() * sizeof(std::uint32_t) +
           frame.draws.capacity() * sizeof(gecore::GePreDraw);
  }
  void give(std::unique_ptr<gecore::GePreFrame> frame) noexcept {
    const auto bytes = capacity_bytes(*frame);
    frame->verts.clear(); frame->indices.clear(); frame->draws.clear(); frame->validated = false;
    if (bytes > byte_limit_) return;
    auto retained = retained_bytes_.load(std::memory_order_relaxed);
    do {
      if (retained > byte_limit_ - bytes) return;
    } while (!retained_bytes_.compare_exchange_weak(retained, retained + bytes, std::memory_order_relaxed));
    const Entry entry{frame.release(), bytes};
    if (!free_.try_push(entry)) {
      retained_bytes_.fetch_sub(bytes, std::memory_order_relaxed);
      delete entry.frame;
    }
  }
  const std::size_t byte_limit_;
  std::atomic<std::size_t> retained_bytes_{0};
  MpmcRing<Entry, 4> free_;
};
} // namespace nimbus::sagas
