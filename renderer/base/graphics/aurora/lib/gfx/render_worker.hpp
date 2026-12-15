#pragma once

#include <nimbus/lockfree.hpp>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace aurora::gfx::render_worker {

enum class ItemType : uint8_t {
  BeginFrame,
  EncodePass,
  EndFrame,
  Sync,
  Shutdown,
};

using WorkCallback = std::function<void()>;

struct SyncState {
  std::atomic<bool> complete{false};  // set and woken by the worker (futex wait, no lock)
};

struct QueueItem {
  ItemType type = ItemType::Sync;
  uint64_t frameId = 0;
  uint32_t passIndex = 0;
  WorkCallback work;
  std::shared_ptr<SyncState> sync;
};

// The render worker's queue: a lock-free bounded ring (nimbus/lockfree.hpp; any thread may enqueue, the worker
// dequeues). A side sleeps on a futex only while the ring is empty / full.
class BoundedQueue {
public:
  explicit BoundedQueue(size_t capacity);

  bool push(QueueItem item);
  std::optional<QueueItem> pop_for(std::chrono::milliseconds timeout, bool& closed);
  void close();
  void reset();
  [[nodiscard]] size_t size() const;

private:
  static constexpr size_t kSlots = 256;
  size_t m_capacity = 0;
  nimbus::lockfree::MpmcRing<QueueItem, kSlots> m_ring;
  std::atomic<bool> m_closed{false};
};

// Frame slots as a bit mask (at most 32): acquire / release are atomic operations; acquire sleeps on a futex only
// while every slot is in use.
class FrameSlotPool {
public:
  explicit FrameSlotPool(size_t slotCount);

  size_t acquire();
  std::optional<size_t> try_acquire();
  void release(size_t slot);
  void reset();
  [[nodiscard]] size_t free_count() const;

private:
  std::optional<size_t> take_free();
  uint32_t m_all = 0;
  std::atomic<uint32_t> m_free{0};
  nimbus::lockfree::Event m_released;
};

void initialize();
void shutdown();

void enqueue_begin_frame(uint64_t frameId, WorkCallback work);
void enqueue_encode_pass(uint64_t frameId, uint32_t passIndex, WorkCallback work);
void enqueue_end_frame(uint64_t frameId, WorkCallback work);
void enqueue_work(WorkCallback work);
void synchronize();

bool is_worker_thread() noexcept;
bool is_idle() noexcept;

} // namespace aurora::gfx::render_worker
