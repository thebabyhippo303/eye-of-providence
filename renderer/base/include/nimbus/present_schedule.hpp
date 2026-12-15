// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// 2.4 (option B): scheduled present for paced console pictures on Android.
//
// The PS2 host paces fields on its own clock (59.94 Hz, nimbushost_ps2_gfx.c) and the renderer presented each picture as soon as it was
// drawn. On a 120 Hz panel (RP5) a picture shows for 2 refreshes only while it reaches SurfaceFlinger inside its slot: with ~2 ms of hand-off
// and render jitter, and the 59.94 clock sliding across the 60 Hz slot grid, 4.4% of the pictures of a 3-minute YYH fight were shown one
// refresh late (25 ms, then an 8.3 ms catch-up: SurfaceFlinger trace of development build, 1% low 40 fps although every picture was made).
// Here the renderer keeps the game's own clock and schedules each present: the arrivals of the pictures drive a slowly corrected grid at the
// measured picture period (59.94, 50 or 29.97 Hz pictures alike), each picture is due one period after its grid time (one picture of buffer
// absorbs the jitter), and the present waits for the first display refresh at or after that time (Choreographer vsync). The 59.94 vs 60 Hz
// difference becomes one picture held one refresh longer about every 500 pictures, not clusters of late pictures. Audio is untouched.
// Engaged only while the pictures arrive at a steady period (paced play): uncapped runs, fast-forward, menus and in-between pictures present
// at once as before. Android only. NIMBUS_PRESENT_SCHEDULE=0: present at once (dev A/B; NIMBUS_DEVENV, not read in a final renderer).
#pragma once
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <time.h>
#include "dev_env.hpp"
#if defined(__ANDROID__)
#include <android/looper.h>
#include <dlfcn.h>
#include <pthread.h>
#endif

namespace nimbus::present {

inline int64_t mono_ns() { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return int64_t(t.tv_sec) * 1000000000LL + t.tv_nsec; }

inline bool schedule_enabled() {
#if defined(__ANDROID__)
  static const bool on = [] { const char* e = NIMBUS_DEVENV("NIMBUS_PRESENT_SCHEDULE"); return !e || e[0] != '0'; }();
  return on;
#else
  return false;
#endif
}

// The earliest display time (CLOCK_MONOTONIC ns) of the picture now being drawn on the GX thread; 0 = present at once. Set by the console
// path before it draws, taken (and cleared) by the present.
inline std::atomic<int64_t> g_not_before{0};
inline void set_not_before(int64_t ns) { g_not_before.store(ns, std::memory_order_relaxed); }

// The picture grid, fed with each picture's arrival time (the moment the host handed it over). GX thread only.
struct PictureGrid {
  int64_t last_arrive = 0, ideal = 0;
  double period = 0;   // ns, the measured picture period
  int steady = 0;      // arrivals within 35% of the period since the last cadence change
  int bad = 0;         // consecutive arrivals outside it
  // Returns the picture's due time (ideal grid time + one period), or 0 while the arrivals are not steady.
  int64_t due(int64_t arrive) {
    const int64_t iv = last_arrive ? arrive - last_arrive : 0; last_arrive = arrive;
    if (iv <= 0 || iv > 100000000) { steady = 0; period = 0; ideal = arrive; return 0; }   // first picture, or a pause / stall
    if (period == 0) period = double(iv);
    if (double(iv) > period * 0.65 && double(iv) < period * 1.35) { bad = 0; steady = steady < 100000 ? steady + 1 : steady; period += (double(iv) - period) / 64.0; }
    else if (++bad >= 3) { bad = 0; steady = 0; period = double(iv); ideal = arrive; return 0; }   // three in a row: a new cadence (uncapped, catch-up, stall): follow it, present at once
    // (one or two odd intervals are jitter: the grid keeps its period)
    if (steady < 30 || period < 15000000.0) { ideal = arrive; return 0; }   // not settled yet, or faster than ~66 pictures/s (uncapped): at once
    ideal += int64_t(period);
    const int64_t err = arrive - ideal;
    if (err > 8000000 || err < -8000000) ideal = arrive;   // more than ~half a picture off: re-anchor on the arrival
    else ideal += err / 32;                                  // otherwise follow the host clock slowly (no jitter passes through)
    return ideal + int64_t(period);
  }
};
inline PictureGrid& grid() { static PictureGrid g; return g; }

#if defined(__ANDROID__)
// Display refreshes from the Choreographer, on a thread of its own with a looper.
struct VsyncClock { std::atomic<int64_t> last{0}, period{0}; void* choreographer = nullptr; void (*post64)(void*, void (*)(int64_t, void*), void*) = nullptr; };
inline VsyncClock& vsync() { static VsyncClock v; return v; }
inline void vsync_frame(int64_t t, void*) {
  VsyncClock& v = vsync(); const int64_t prev = v.last.load(std::memory_order_relaxed), p = v.period.load(std::memory_order_relaxed);
  if (prev && t > prev) { const int64_t d = t - prev; if (!p) v.period.store(d, std::memory_order_relaxed); else if (d < p + p / 2) v.period.store(p + (d - p) / 16, std::memory_order_relaxed); }
  v.last.store(t, std::memory_order_relaxed);
  v.post64(v.choreographer, &vsync_frame, nullptr);
}
inline void* vsync_thread(void*) {
  VsyncClock& v = vsync();
  auto get = reinterpret_cast<void* (*)()>(dlsym(RTLD_DEFAULT, "AChoreographer_getInstance"));
  v.post64 = reinterpret_cast<void (*)(void*, void (*)(int64_t, void*), void*)>(dlsym(RTLD_DEFAULT, "AChoreographer_postFrameCallback64"));   // API 29
  if (!get || !v.post64) return nullptr;
  ALooper_prepare(0);
  v.choreographer = get(); if (!v.choreographer) return nullptr;
  v.post64(v.choreographer, &vsync_frame, nullptr);
  for (;;) ALooper_pollOnce(-1, nullptr, nullptr, nullptr);
}
inline void start_vsync() { static const bool started = [] { pthread_t t; if (pthread_create(&t, nullptr, &vsync_thread, nullptr) != 0) return false; pthread_detach(t); return true; }(); (void)started; }
#endif

// On the presenting thread, just before the window-system present: wait for the refresh the picture is due at.
// 2.4: handed over half a
// refresh before the slot, a picture's buffer was ready a median 11.1 ms before it was shown and SurfaceFlinger took only buffers ready ~9.3 ms
// before; the late ones were ready 9.3 ms before the refresh they missed (1.8 ms of margin, 10% of the others had almost none). Now handed over a
// whole refresh before the slot (never within a quarter refresh of the previous picture's slot: a 60 Hz panel), and the slot keeps the cadence:
// the next one is the previous slot plus the pictures' refresh count unless the due time is more than half a refresh past it (the one held
// refresh every ~500 pictures), so refresh-clock jitter at a slot boundary cannot alternate the choice.
inline void wait_for_slot() {
#if defined(__ANDROID__)
  static int64_t prev_slot = 0, prev_due = 0;
  const int64_t due = g_not_before.exchange(0, std::memory_order_relaxed);
  if (!due || !schedule_enabled()) { prev_slot = 0; return; }
  start_vsync();
  const VsyncClock& v = vsync(); const int64_t last = v.last.load(std::memory_order_relaxed), p = v.period.load(std::memory_order_relaxed);
  if (!last || p < 2000000 || p > 50000000) { prev_slot = 0; return; }   // no refresh clock yet
  const int64_t now = mono_ns();
  int64_t slot = due <= last ? last : last + ((due - last + p - 1) / p) * p;            // the first refresh at or after the due time
  if (prev_slot && due > prev_due && due - prev_due < 50000000) {
    const int64_t k = (due - prev_due + p / 2) / p;                                     // the pictures' refresh count (2 for 59.94 on 120 Hz)
    int64_t nominal = prev_slot + k * p;
    nominal = nominal >= last ? last + ((nominal - last + p / 2) / p) * p : last - ((last - nominal + p / 2) / p) * p;   // on the current refresh grid
    if (due - nominal <= p / 2 && due - nominal > -p) slot = nominal;                  // keep the cadence (due up to half a refresh past it)
  }
  const int64_t at = prev_slot && prev_slot + p / 4 > slot - p ? prev_slot + p / 4 : slot - p;   // hand over a refresh before it
  prev_slot = slot; prev_due = due;
  if (at <= now || at - now > 40000000) return;                                         // late (present now) or implausibly far ahead
  timespec ts{time_t(at / 1000000000LL), long(at % 1000000000LL)};
  while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {}
#endif
}

}  // namespace nimbus::present
