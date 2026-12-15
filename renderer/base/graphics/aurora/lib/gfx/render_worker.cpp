#include "render_worker.hpp"

#include <algorithm>
#ifdef __linux__
#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <unistd.h>
#include <cstdio>
#include <cstdlib>
#endif
#include <atomic>
#include <chrono>

#include <tracy/Tracy.hpp>

namespace aurora::gfx::render_worker {
namespace {
constexpr size_t QueueCapacity = 256;
constexpr auto IdlePumpInterval = std::chrono::milliseconds{1};

BoundedQueue g_queue{QueueCapacity};
std::thread g_thread;
std::atomic_bool g_running = false;
std::atomic_size_t g_pendingItems = 0;
std::thread::id g_workerThreadId;

void complete_sync(const std::shared_ptr<SyncState>& sync) {
  if (!sync) {
    return;
  }
  ZoneScoped;
  sync->complete.store(true, std::memory_order_release);
  sync->complete.notify_all();
}

void worker_main() {
#ifdef TRACY_ENABLE
  tracy::SetThreadName("Aurora render worker");
#endif
#ifdef __linux__
  // its own name in top/perf/threads.sh (it inherited "sagas-host" and was taken for a second game thread)
  pthread_setname_np(pthread_self(), "sagas-render");
  if (const char* v = std::getenv("NIMBUS_PIN_RENDER")) { int cpu = -1, nv = 1000; std::sscanf(v, "%d,%d", &cpu, &nv); if (cpu >= 0) { cpu_set_t set; CPU_ZERO(&set); CPU_SET(cpu, &set); sched_setaffinity(0, sizeof set, &set); } if (nv != 1000) setpriority(PRIO_PROCESS, (id_t)gettid(), nv); }   // PERF: optional placement (see live_graphics.cpp nimbus_pin_thread_from_env)
#endif
  g_workerThreadId = std::this_thread::get_id();

  while (true) {
    bool closed = false;
    auto item = g_queue.pop_for(IdlePumpInterval, closed);
    if (!item) {
      if (closed) {
        break;
      }
      continue;
    }

    if (item->work) {
      ZoneScopedN("QueueItem work");
      item->work();
    }
    complete_sync(item->sync);
    g_pendingItems.fetch_sub(1, std::memory_order_acq_rel);
    if (item->type == ItemType::Shutdown) {
      break;
    }
  }

  g_workerThreadId = {};
}

void enqueue(QueueItem item) {
  ZoneScoped;
  if (is_worker_thread()) {
    if (item.work) {
      item.work();
    }
    complete_sync(item.sync);
    return;
  }

  if (!g_running.load(std::memory_order_acquire)) {
    if (item.work) {
      item.work();
    }
    complete_sync(item.sync);
    return;
  }

  g_pendingItems.fetch_add(1, std::memory_order_acq_rel);
  if (!g_queue.push(std::move(item))) {
    g_pendingItems.fetch_sub(1, std::memory_order_acq_rel);
  }
}
} // namespace

BoundedQueue::BoundedQueue(size_t capacity) : m_capacity(std::min(capacity, kSlots)) {}

bool BoundedQueue::push(QueueItem item) {
  ZoneScoped;
  for (;;) {
    if (m_closed.load(std::memory_order_acquire)) {
      return false;
    }
    if (m_ring.size_approx() < m_capacity && m_ring.try_push(std::move(item))) {  // (a failed push leaves item intact)
      m_ring.not_empty.notify();
      return true;
    }
    m_ring.not_full.wait([&] { return m_closed.load(std::memory_order_acquire) || m_ring.size_approx() < m_capacity; });
  }
}

std::optional<QueueItem> BoundedQueue::pop_for(std::chrono::milliseconds timeout, bool& closed) {
  QueueItem item;
  if (!m_ring.try_pop(item)) {
    m_ring.not_empty.wait([&] { return m_closed.load(std::memory_order_acquire) || !m_ring.empty_approx(); },
                          std::chrono::duration_cast<std::chrono::nanoseconds>(timeout).count());
    if (!m_ring.try_pop(item)) {
      closed = m_closed.load(std::memory_order_acquire) && m_ring.empty_approx();
      return std::nullopt;
    }
  }
  closed = false;
  m_ring.not_full.notify();
  return item;
}

void BoundedQueue::close() {
  m_closed.store(true, std::memory_order_release);
  m_ring.not_empty.notify();
  m_ring.not_full.notify();
}

void BoundedQueue::reset() {
  QueueItem item;
  while (m_ring.try_pop(item)) {
  }
  m_closed.store(false, std::memory_order_release);
  m_ring.not_full.notify();
}

size_t BoundedQueue::size() const { return m_ring.size_approx(); }

FrameSlotPool::FrameSlotPool(size_t slotCount)
    : m_all(slotCount >= 32 ? 0xFFFFFFFFu : (1u << slotCount) - 1u), m_free(m_all) {}

std::optional<size_t> FrameSlotPool::take_free() {
  uint32_t mask = m_free.load(std::memory_order_acquire);
  while (mask != 0u) {
    const uint32_t bit = mask & (~mask + 1u);  // the lowest free slot
    if (m_free.compare_exchange_weak(mask, mask & ~bit, std::memory_order_acq_rel, std::memory_order_acquire)) {
      return static_cast<size_t>(__builtin_ctz(bit));
    }
  }
  return std::nullopt;
}

size_t FrameSlotPool::acquire() {
  for (;;) {
    if (const auto slot = take_free()) {
      return *slot;
    }
    m_released.wait([&] { return m_free.load(std::memory_order_acquire) != 0u; });
  }
}

std::optional<size_t> FrameSlotPool::try_acquire() { return take_free(); }

void FrameSlotPool::release(size_t slot) {
  if (slot < 32u && ((m_all >> slot) & 1u) != 0u) {
    m_free.fetch_or(1u << slot, std::memory_order_acq_rel);
  }
  m_released.notify();
}

void FrameSlotPool::reset() {
  m_free.store(m_all, std::memory_order_release);
  m_released.notify();
}

size_t FrameSlotPool::free_count() const {
  return static_cast<size_t>(__builtin_popcount(m_free.load(std::memory_order_acquire)));
}

void initialize() {
  if (g_running.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  g_queue.reset();
  g_pendingItems.store(0, std::memory_order_release);
  g_thread = std::thread(worker_main);
}

void shutdown() {
  if (!g_running.load(std::memory_order_acquire)) {
    return;
  }
  enqueue({
      .type = ItemType::Shutdown,
  });
  if (g_thread.joinable()) {
    g_thread.join();
  }
  g_running.store(false, std::memory_order_release);
  g_queue.close();
  g_queue.reset();
  g_pendingItems.store(0, std::memory_order_release);
}

void enqueue_begin_frame(uint64_t frameId, WorkCallback work) {
  enqueue({
      .type = ItemType::BeginFrame,
      .frameId = frameId,
      .work = std::move(work),
  });
}

void enqueue_encode_pass(uint64_t frameId, uint32_t passIndex, WorkCallback work) {
  enqueue({
      .type = ItemType::EncodePass,
      .frameId = frameId,
      .passIndex = passIndex,
      .work = std::move(work),
  });
}

void enqueue_end_frame(uint64_t frameId, WorkCallback work) {
  enqueue({
      .type = ItemType::EndFrame,
      .frameId = frameId,
      .work = std::move(work),
  });
}

void enqueue_work(WorkCallback work) {
  enqueue({
      .type = ItemType::Sync,
      .work = std::move(work),
  });
}

void synchronize() {
  if (is_worker_thread()) {
    return;
  }

  ZoneScoped;
  auto sync = std::make_shared<SyncState>();
  enqueue({
      .type = ItemType::Sync,
      .sync = sync,
  });
  sync->complete.wait(false, std::memory_order_acquire);
}

bool is_worker_thread() noexcept { return g_workerThreadId == std::this_thread::get_id(); }

bool is_idle() noexcept { return g_pendingItems.load(std::memory_order_acquire) == 0; }

} // namespace aurora::gfx::render_worker
