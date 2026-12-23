// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
//
// Lock-free hand-offs between renderer threads (shared by aurora and the Sagas renderer): a single-producer single-consumer ring and the event a side sleeps
// on when it has to wait. Neither side takes a lock. The producer constructs items in their slots and makes them
// visible with one release store of the head; the consumer reads up to the head and frees slots with one release
// store of the tail. A thread sleeps (futex) only when the ring is empty or full, and the other side makes the wake
// system call only when a sleeper announced itself, so a busy hand-off costs a few atomic operations per item.
#pragma once

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0602
#endif
#include <windows.h>
#else
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include <atomic>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <memory>
#include <new>
#include <utility>

namespace nimbus::lockfree {

// An eventcount: wait(ready) returns once ready() holds; notify() after a change that can make it hold. The waiter
// announces itself, rechecks, and sleeps on the epoch; notify() wakes only when someone announced, so it is a fence and
// a load when nobody waits. Any number of waiters; ready() reads atomics only.
class Event {
public:
  // Sleeps at most timeout_ns (< 0: no limit); returns ready() at the end.
  template <class Ready> bool wait(Ready ready, std::int64_t timeout_ns = -1) {
    if (ready()) return true;
    waiters_.fetch_add(1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_seq_cst);  // pairs with notify(): announce, then recheck
    // Acquire: ready() has to look after this read. An ARM processor may otherwise do it before: it finds nothing, then
    // reads the epoch of the notify() that came in between, and sleeps on that one. Nobody wakes it any more.
    const std::uint32_t epoch = epoch_.load(std::memory_order_acquire);
    if (!ready()) futex_wait(epoch, timeout_ns);
    waiters_.fetch_sub(1, std::memory_order_relaxed);
    return ready();
  }
  void notify() {
    std::atomic_thread_fence(std::memory_order_seq_cst);  // the change, then the check for sleepers
    if (waiters_.load(std::memory_order_relaxed) == 0u) return;
    epoch_.fetch_add(1, std::memory_order_relaxed);
#if defined(_WIN32)
    WakeByAddressAll(&epoch_);
#else
    syscall(SYS_futex, reinterpret_cast<std::uint32_t*>(&epoch_), FUTEX_WAKE_PRIVATE, INT_MAX, nullptr, nullptr, 0);
#endif
  }

private:
  void futex_wait(std::uint32_t epoch, std::int64_t timeout_ns) {
#if defined(_WIN32)
    DWORD timeout = INFINITE;
    if (timeout_ns >= 0) {
      const auto ms = static_cast<std::uint64_t>(timeout_ns) / 1000000u + (timeout_ns % 1000000 != 0);
      timeout = ms >= INFINITE ? INFINITE - 1 : static_cast<DWORD>(ms);
    }
    static_assert(sizeof(epoch_) == sizeof(epoch));
    WaitOnAddress(&epoch_, &epoch, sizeof(epoch), timeout);
#else
    timespec ts{};
    timespec* limit = nullptr;
    if (timeout_ns >= 0) {
      ts.tv_sec = static_cast<time_t>(timeout_ns / 1000000000);
      ts.tv_nsec = static_cast<long>(timeout_ns % 1000000000);
      limit = &ts;
    }
    syscall(SYS_futex, reinterpret_cast<std::uint32_t*>(&epoch_), FUTEX_WAIT_PRIVATE, epoch, limit, nullptr, 0);
#endif
  }
  alignas(64) std::atomic<std::uint32_t> epoch_{0};
  std::atomic<std::uint32_t> waiters_{0};
};

// Single producer, single consumer, N slots (a power of two). Items stay constructed in their slots after the
// consumer moves out of them, until the producer reuses the slot: a reader of a slot just below the tail sees a
// moved-from object, never freed memory (the producer thread may scan the queued range - see slot()).
template <class T, std::size_t N>
class SpscRing {
  static_assert(N != 0u && (N & (N - 1u)) == 0u, "SpscRing: N must be a power of two");

public:
  SpscRing() : slots_(new Slot[N]), live_(new bool[N]()) {}
  ~SpscRing() {
    for (std::size_t i = 0; i < N; ++i)
      if (live_[i]) item(i)->~T();
  }
  SpscRing(const SpscRing&) = delete;
  SpscRing& operator=(const SpscRing&) = delete;

  static constexpr std::size_t capacity() { return N; }

  // ---- producer ----
  // Staged items (emplaced, not yet published) count: the ring is full when they and the queued ones fill it.
  bool full() {
    const std::uint64_t h = pending_;
    if (h - tail_cache_ < N) return false;
    tail_cache_ = tail_.load(std::memory_order_acquire);
    return h - tail_cache_ >= N;
  }
  std::size_t staged() const { return static_cast<std::size_t>(pending_ - head_.load(std::memory_order_relaxed)); }
  // Constructs an item at the head (the caller checked full()); visible to the consumer after publish() - the
  // producer's thread-local batch until then.
  template <class U> void emplace(U&& value) {
    const std::uint64_t h = pending_;
    const std::size_t i = static_cast<std::size_t>(h & (N - 1u));
    if (live_[i]) item(i)->~T();
    ::new (static_cast<void*>(item(i))) T(std::forward<U>(value));
    live_[i] = true;
    pending_ = h + 1u;
  }
  // Makes every emplaced item visible and wakes a sleeping consumer.
  void publish() {
    head_.store(pending_, std::memory_order_release);
    not_empty.notify();
  }
  template <class U> void push(U&& value) {
    emplace(std::forward<U>(value));
    publish();
  }
  std::uint64_t head() const { return head_.load(std::memory_order_relaxed); }
  std::uint64_t staged_end() const { return pending_; }  // producer: the end of its queued and staged items

  // ---- consumer ----
  // The cached head is only a lower bound: a consumer that takes up to published() moves the tail past it, so the head
  // is reloaded whenever the tail is not below it (an "unequal" test kept reporting items that were already taken: the
  // decode thread then spun without sleeping and never saw its stop flag - v5p).
  bool empty() {
    const std::uint64_t t = tail_.load(std::memory_order_relaxed);
    if (t < head_cache_) return false;
    head_cache_ = head_.load(std::memory_order_acquire);
    return t == head_cache_;
  }
  T& front() { return *item(static_cast<std::size_t>(tail_.load(std::memory_order_relaxed) & (N - 1u))); }
  // Frees the front slot (its object stays, moved-from, until reused) and wakes a sleeping producer.
  void pop() {
    tail_.store(tail_.load(std::memory_order_relaxed) + 1u, std::memory_order_release);
    not_full.notify();
  }
  std::uint64_t tail() const { return tail_.load(std::memory_order_acquire); }
  std::uint64_t published() const { return head_.load(std::memory_order_acquire); }

  // The item at absolute position `pos` (tail <= pos < head for a queued one).
  T* slot(std::uint64_t pos) { return item(static_cast<std::size_t>(pos & (N - 1u))); }

  Event not_empty, not_full;  // the consumer sleeps on not_empty, the producer on not_full

private:
  struct Slot {
    alignas(T) unsigned char bytes[sizeof(T)];
  };
  T* item(std::size_t i) { return std::launder(reinterpret_cast<T*>(slots_[i].bytes)); }

  alignas(64) std::atomic<std::uint64_t> head_{0};  // written by the producer
  std::uint64_t pending_ = 0;                       // producer: emplaced, not yet published
  std::uint64_t tail_cache_ = 0;                    // producer's last view of the tail
  alignas(64) std::atomic<std::uint64_t> tail_{0};  // written by the consumer
  std::uint64_t head_cache_ = 0;                    // consumer's last view of the head
  alignas(64) std::unique_ptr<Slot[]> slots_;
  std::unique_ptr<bool[]> live_;
};

// Bounded multi-producer multi-consumer queue, lock-free (one compare-exchange per operation, per-slot sequence
// numbers): for hand-offs with more than one producer or consumer (object pools, the render worker's queue). N is a
// power of two. try_push / try_pop never block and wake nobody; a user that sleeps on not_empty / not_full is woken
// by the other side calling notify() on it after its push / pop.
template <class T, std::size_t N>
class MpmcRing {
  static_assert(N >= 2u && (N & (N - 1u)) == 0u, "MpmcRing: N must be a power of two");

public:
  MpmcRing() : cells_(new Cell[N]) {
    for (std::size_t i = 0; i < N; ++i) cells_[i].seq.store(i, std::memory_order_relaxed);
  }
  ~MpmcRing() {
    T v;
    while (try_pop(v)) {
    }
  }
  MpmcRing(const MpmcRing&) = delete;
  MpmcRing& operator=(const MpmcRing&) = delete;

  template <class U> bool try_push(U&& value) {
    std::size_t pos = enq_.load(std::memory_order_relaxed);
    for (;;) {
      Cell& c = cells_[pos & (N - 1u)];
      const std::size_t seq = c.seq.load(std::memory_order_acquire);
      const auto dif = static_cast<std::intptr_t>(seq) - static_cast<std::intptr_t>(pos);
      if (dif == 0) {
        if (enq_.compare_exchange_weak(pos, pos + 1u, std::memory_order_relaxed)) {
          ::new (static_cast<void*>(c.bytes)) T(std::forward<U>(value));
          c.seq.store(pos + 1u, std::memory_order_release);
          return true;
        }
      } else if (dif < 0) {
        return false;  // full
      } else {
        pos = enq_.load(std::memory_order_relaxed);
      }
    }
  }
  bool try_pop(T& out) {
    std::size_t pos = deq_.load(std::memory_order_relaxed);
    for (;;) {
      Cell& c = cells_[pos & (N - 1u)];
      const std::size_t seq = c.seq.load(std::memory_order_acquire);
      const auto dif = static_cast<std::intptr_t>(seq) - static_cast<std::intptr_t>(pos + 1u);
      if (dif == 0) {
        if (deq_.compare_exchange_weak(pos, pos + 1u, std::memory_order_relaxed)) {
          T* item = std::launder(reinterpret_cast<T*>(c.bytes));
          out = std::move(*item);
          item->~T();
          c.seq.store(pos + N, std::memory_order_release);
          return true;
        }
      } else if (dif < 0) {
        return false;  // empty
      } else {
        pos = deq_.load(std::memory_order_relaxed);
      }
    }
  }
  bool empty_approx() const { return deq_.load(std::memory_order_acquire) == enq_.load(std::memory_order_acquire); }
  std::size_t size_approx() const {
    return enq_.load(std::memory_order_acquire) - deq_.load(std::memory_order_acquire);
  }

  Event not_empty, not_full;

private:
  struct Cell {
    std::atomic<std::size_t> seq{0};
    alignas(T) unsigned char bytes[sizeof(T)];
  };
  std::unique_ptr<Cell[]> cells_;
  alignas(64) std::atomic<std::size_t> enq_{0};
  alignas(64) std::atomic<std::size_t> deq_{0};
};

// Unbounded hand-off from any number of producers to one consumer: push() links a node onto a list with one
// compare-exchange; take_all() detaches the whole list with one exchange and hands its items over oldest first. Never
// waits and never drops: for low-rate hand-offs (an item a frame) whose producer must not block.
template <class T>
class Mailbox {
public:
  Mailbox() = default;
  Mailbox(const Mailbox&) = delete;
  Mailbox& operator=(const Mailbox&) = delete;
  ~Mailbox() {
    for (Node* n = head_.exchange(nullptr, std::memory_order_acquire); n != nullptr;) {
      Node* next = n->next;
      delete n;
      n = next;
    }
  }
  void push(T value) {
    Node* n = new Node{std::move(value), head_.load(std::memory_order_relaxed)};
    while (!head_.compare_exchange_weak(n->next, n, std::memory_order_release, std::memory_order_relaxed)) {
    }
  }
  // Consumer: fn(T&&) for every item pushed so far, oldest first.
  template <class Fn> void take_all(Fn&& fn) {
    Node* n = head_.exchange(nullptr, std::memory_order_acquire);
    Node* oldest = nullptr;  // the list is newest first: reverse it
    while (n != nullptr) {
      Node* next = n->next;
      n->next = oldest;
      oldest = n;
      n = next;
    }
    while (oldest != nullptr) {
      Node* next = oldest->next;
      fn(std::move(oldest->value));
      delete oldest;
      oldest = next;
    }
  }

private:
  struct Node {
    T value;
    Node* next;
  };
  alignas(64) std::atomic<Node*> head_{nullptr};
};

// One writer hands the newest value to one reader (a triple buffer): the writer never waits, the reader takes the
// newest complete value or learns nothing new arrived; no lock on either side. The three buffers are always split one
// each between the writer, the reader and the middle slot, which carries a "new" bit.
template <class T>
class Latest {
public:
  // Writer: the value becomes the newest.
  void publish(const T& value) {
    buf_[back_] = value;
    back_ = mid_.exchange(back_ | kNew, std::memory_order_acq_rel) & kIndex;
  }
  // Reader: true, with the value in `out`, when a value arrived since the last take.
  bool take(T& out) {
    if ((mid_.load(std::memory_order_relaxed) & kNew) == 0u) return false;
    front_ = mid_.exchange(front_, std::memory_order_acq_rel) & kIndex;
    out = buf_[front_];
    return true;
  }

private:
  static constexpr std::uint32_t kIndex = 3u, kNew = 4u;
  T buf_[3]{};
  std::uint32_t back_ = 0;   // writer's buffer
  std::uint32_t front_ = 1;  // reader's buffer
  alignas(64) std::atomic<std::uint32_t> mid_{2};
};

}  // namespace nimbus::lockfree
