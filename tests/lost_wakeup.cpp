// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
//
// Two threads take turns through lockfree::Event, the way the renderer's threads hand work to each other. A wake-up that
// gets lost leaves both of them asleep, and no turn passes any more. x86 processors never lose one; ARM processors did
// when wait() read the epoch without acquire. lost_wakeup [seconds]
#include <nimbus/lockfree.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>

int main(int argc, char** argv) {
  using namespace std::chrono_literals;
  using Clock = std::chrono::steady_clock;
  const double seconds = argc > 1 ? std::atof(argv[1]) : 2.0;
  struct alignas(64) Count {
    std::atomic<std::uint64_t> n{0};
  };
  Count given, taken;
  nimbus::lockfree::Event more, done;
  std::atomic<bool> stop{false};

  std::thread giver([&] {
    for (std::uint64_t n = 1; !stop; ++n) {
      given.n.store(n, std::memory_order_release);
      more.notify();
      while (!done.wait([&] { return stop || taken.n.load(std::memory_order_acquire) >= n; })) {
      }
    }
  });
  std::thread taker([&] {
    for (std::uint64_t n = 1; !stop; ++n) {
      while (!more.wait([&] { return stop || given.n.load(std::memory_order_acquire) >= n; })) {
      }
      taken.n.store(n, std::memory_order_release);
      done.notify();
    }
  });

  const auto end = Clock::now() + std::chrono::duration<double>(seconds);
  auto moved = Clock::now();
  std::uint64_t last = 0;
  while (Clock::now() < end) {
    std::this_thread::sleep_for(50ms);
    const std::uint64_t now = taken.n.load(std::memory_order_relaxed);
    if (now != last) {
      last = now;
      moved = Clock::now();
    } else if (Clock::now() - moved > 5s) {
      std::fprintf(stderr, "lost_wakeup: both threads sleep after %llu turns\n", static_cast<unsigned long long>(now));
      std::_Exit(1);
    }
  }
  stop = true;
  more.notify();
  done.notify();
  giver.join();
  taker.join();
  std::printf("lost_wakeup: %llu turns\n", static_cast<unsigned long long>(last));
  return last != 0 ? 0 : 1;
}
