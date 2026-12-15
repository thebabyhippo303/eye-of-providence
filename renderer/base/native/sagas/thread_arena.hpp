// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
//
// Per-thread bump arenas for the renderer's per-batch objects (plan resources, batch pieces, decode-batch control
// blocks). An allocation is a bump in the calling thread's current segment; a release - from whichever thread drops
// the object, usually the GPU thread - only counts that segment's live allocations down. The owning thread reuses a
// segment once every object in it is gone (its batches' frame has retired): memory is released in bulk, and no free
// crosses threads through the heap (jemalloc's cross-thread frees were 1-3% of the GPU thread). Segments are 1 MiB and
// aligned to 1 MiB, so a release finds its segment from the pointer alone.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <vector>

namespace nimbus::sagas {

class ThreadArena {
public:
  static constexpr std::size_t kSegmentBytes = std::size_t(1) << 20;
  static constexpr std::size_t kLargeBytes = kSegmentBytes / 8;  // larger requests go to the heap

  // The calling thread's arena (made on first use; never destroyed, as objects may outlive their thread).
  static ThreadArena& local() {
    thread_local ThreadArena* arena = new ThreadArena;
    return *arena;
  }

  void* allocate(std::size_t bytes, std::size_t align) {
    Segment* s = current_;
    std::size_t at = s != nullptr ? (s->used + align - 1u) & ~(align - 1u) : 0u;
    if (s == nullptr || at + bytes > kSegmentBytes) {
      s = next_segment();
      at = (s->used + align - 1u) & ~(align - 1u);
    }
    s->used = at + bytes;
    s->live.fetch_add(1, std::memory_order_relaxed);
    return reinterpret_cast<unsigned char*>(s) + at;
  }

  // Segments made so far, all threads (a segment pinned by a long-lived object shows up here as growth).
  static std::atomic<std::size_t>& segments_made() {
    static std::atomic<std::size_t> n{0};
    return n;
  }

  // Any thread: one object from an arena segment is gone.
  static void release(void* p) {
    auto* s = reinterpret_cast<Segment*>(reinterpret_cast<std::uintptr_t>(p) & ~(kSegmentBytes - 1u));
    s->live.fetch_sub(1, std::memory_order_release);
  }

private:
  struct alignas(64) Segment {
    std::atomic<std::uint32_t> live{0};  // allocations not yet released (any thread decrements)
    std::size_t used = 0;                // owner only
    bool current = false;                // only: the segment being filled
  };
  static constexpr std::size_t kHeader = (sizeof(Segment) + 63u) & ~std::size_t(63);

  // A segment with every object released, else a new one; the old current one is left to drain.
  Segment* next_segment() {
    if (current_ != nullptr) current_->current = false;
    current_ = nullptr;
    for (Segment* s : segments_)
      if (!s->current && s->live.load(std::memory_order_acquire) == 0u) {
        s->used = kHeader;
        s->current = true;
        current_ = s;
        return s;
      }
#if defined(_WIN32)
    void* mem = ::operator new(kSegmentBytes, std::align_val_t(kSegmentBytes), std::nothrow);
#else
    void* mem = std::aligned_alloc(kSegmentBytes, kSegmentBytes);
#endif
    if (mem == nullptr) throw std::bad_alloc();
    segments_made().fetch_add(1, std::memory_order_relaxed);
    auto* s = ::new (mem) Segment;
    s->used = kHeader;
    s->current = true;
    segments_.push_back(s);
    current_ = s;
    return s;
  }

  Segment* current_ = nullptr;
  std::vector<Segment*> segments_;
};

// Allocator over the calling thread's arena (large requests: the heap). Stateless: any instance frees any block.
template <class T>
struct ArenaAllocator {
  using value_type = T;
  ArenaAllocator() noexcept = default;
  template <class U> ArenaAllocator(const ArenaAllocator<U>&) noexcept {}
  T* allocate(std::size_t n) {
    const std::size_t bytes = n * sizeof(T);
    if (bytes > ThreadArena::kLargeBytes || alignof(T) > 64u)
      return static_cast<T*>(::operator new(bytes, std::align_val_t(alignof(T))));
    return static_cast<T*>(ThreadArena::local().allocate(bytes, alignof(T) < 8u ? 8u : alignof(T)));
  }
  void deallocate(T* p, std::size_t n) noexcept {
    const std::size_t bytes = n * sizeof(T);
    if (bytes > ThreadArena::kLargeBytes || alignof(T) > 64u) {
#if defined(_WIN32)
      ::operator delete(p, std::align_val_t(alignof(T)));
#else
      ::operator delete(p, bytes, std::align_val_t(alignof(T)));
#endif
      return;
    }
    ThreadArena::release(p);
  }
  template <class U> bool operator==(const ArenaAllocator<U>&) const noexcept { return true; }
  template <class U> bool operator!=(const ArenaAllocator<U>&) const noexcept { return false; }
};

}  // namespace nimbus::sagas
