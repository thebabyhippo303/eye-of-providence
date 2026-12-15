// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// 2.0 GS B1: one place that sees every render/compute pipeline the renderer creates, for every console front end.
//   - created(): called at every creation site with the front end, a kind tag, the site's own key bytes and the creation time
//     (synchronous: the call's own duration; asynchronous: request to completion).
//   - The gate opens when the player gets control (B1: the end of the loading screen). A creation after the gate is a MISS:
//     counted per front end, printed loudly to stderr (native.log), appended to the missed-key file (fed back by B3),
//     and reported in the session summary. Nothing is silently compiled mid-game and forgotten.
//   - NIMBUS_PIPELINE_RECORD=FILE: every creation (before and after the gate) is appended to FILE: the raw material of the
//     per-game manifest (B3).
//   - NIMBUS_PIPELINE_TRACE=FILE (dev): every creation with steady-clock nanoseconds and thread id, to check the counter
//     against an external Vulkan layer by timestamp.
// - AOT: THE BOOT LOCK. Every pipeline and every shader module a game can need is built at boot. lock
//     is called once, after the boot precompile pass and before frame 1; from then on ANY pipeline or shader-module creation is a
//     fatal error: the key is printed and the process aborts. Nothing compiles during play: no fallback, no async build, no skipped
//     draw. There is no switch that turns this off.
// Header-only on purpose: gecore, gscore, aurora and the sagas glue are separate static libraries (and gecore/gscore have
// standalone unit-test builds); the state lives in one function-local static, so there is one instance per shared library.
// Line format of all three files (text, one line per event):
//   nplm1 FRONT KIND KEYHEX MS GATE ASYNC T0_NS T1_NS TID
#include <algorithm>
#include "dev_env.hpp"   // 2.2 NOPROF: the pipeline record / trace switches, NULL in a final release renderer
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace nimbus::pipes {

enum Front : unsigned { kAurora = 0, kGe = 1, kGs = 2, kAgb = 3, kPost = 4, kFronts = 5 };
inline const char* front_name(unsigned f) {
  static const char* const n[kFronts] = {"aurora", "gecore", "gscore", "agb", "post"};
  return f < kFronts ? n[f] : "other";
}
inline uint64_t now_ns() {
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

struct State {
  std::atomic<bool> gate{false};
  std::atomic<uint64_t> gate_ns{0};
  std::atomic<uint64_t> before[kFronts]{}, before_ns[kFronts]{}, miss[kFronts]{}, miss_async[kFronts]{}, miss_ns[kFronts]{}, miss_max_ns[kFronts]{};
  std::atomic<uint64_t> skip_keys[kFronts]{}, skip_draws[kFronts]{};   // 2.0 GS safety net: keys whose draws were skipped while built async
  std::atomic<uint64_t> expected{0};   // pipelines the front ends announced for their pre-gate build (loading-screen progress)
  std::atomic<bool> locked{false};     // AOT: the boot lock (lock()); a creation after it aborts
  std::atomic<uint64_t> lock_ns{0};
  std::atomic<uint64_t> modules[kFronts]{};   // AOT: shader modules created (all of them before the lock)
  std::atomic<uint32_t> bg_allowed{0};   // 2.0 2026-11-11: fronts whose ASYNC background specialisations may complete after the lock (bit per front)
  std::mutex mu;
  bool opened = false;
  FILE* record = nullptr;
  FILE* trace = nullptr;
  FILE* missed = nullptr;
  std::string missed_path;
  bool loud = true;
};
inline State& st() {
  static State s;
  return s;
}

// Caller holds st().mu.
inline void open_files_locked(State& s) {
  if (s.opened) return;
  s.opened = true;
  if (const char* p = NIMBUS_DEVENV("NIMBUS_PIPELINE_RECORD"); p && *p) s.record = std::fopen(p, "a");
  if (const char* p = NIMBUS_DEVENV("NIMBUS_PIPELINE_TRACE"); p && *p) s.trace = std::fopen(p, "w");
  if (const char* p = NIMBUS_DEVENV("NIMBUS_PIPELINE_LOUD"); p && p[0] == '0') s.loud = false;
}

// The game's out/user/pipelines-missed.nplm (set by the glue before the gate opens).
inline void set_missed_path(const std::string& path) {
  auto& s = st();
  std::lock_guard lock(s.mu);
  s.missed_path = path;
}

inline void open_gate() {
  auto& s = st();
  if (s.gate.exchange(true)) return;
  s.gate_ns.store(now_ns());
  std::lock_guard lock(s.mu);
  open_files_locked(s);
  uint64_t n = 0;
  for (unsigned f = 0; f < kFronts; f++) n += s.before[f].load();
  std::fprintf(stderr, "[pipes] gate open: %" PRIu64 " pipelines created before play\n", n);
  if (s.trace) std::fprintf(s.trace, "# gate %" PRIu64 "\n", s.gate_ns.load());
}
inline bool gate_open() { return st().gate.load(std::memory_order_relaxed); }
// Loading-screen progress for the pre-gate build: a front end announces how many pipelines its pool is about to build;
// the loading screen shows (pipelines created before play since the start) / (announced).
inline void expect(uint64_t n) { st().expected.fetch_add(n, std::memory_order_relaxed); }
inline uint64_t expected_total() { return st().expected.load(std::memory_order_relaxed); }
inline uint64_t before_total() {
  uint64_t n = 0;
  for (unsigned f = 0; f < kFronts; f++) n += st().before[f].load(std::memory_order_relaxed);
  return n;
}
// AOT: one front end's own count. The boot-count check of a console's builder uses these, never the totals: other front ends build
// their boot pipelines on other threads at the same time (found on the first real warm launch, 2026-11-10).
inline uint64_t before_front(unsigned f) { return f < kFronts ? st().before[f].load(std::memory_order_relaxed) : 0; }

// ---- AOT: the boot lock ------------------------------------------------------------------------------------------------
// Up to 64 key bytes as hex ("-" for no key). out: 2 * 64 + 1 chars.
inline void key_hex(const void* key, size_t n, char* out) {
  const size_t nb = (key && n) ? (n < 64 ? n : 64) : 0;
  for (size_t i = 0; i < nb; i++) std::snprintf(out + 2 * i, 3, "%02x", static_cast<const unsigned char*>(key)[i]);
  out[2 * nb] = 0;
  if (nb == 0) std::snprintf(out, 2 * 64 + 1, "-");
}
inline bool locked() { return st().locked.load(std::memory_order_acquire); }
// A creation was attempted (or completed) after the lock: print what it was and abort. Never returns.
[[noreturn]] inline void fatal_after_lock(unsigned front, const char* what, const char* kind, const void* key, size_t n) {
  char hex[2 * 64 + 1];
  key_hex(key, n, hex);
  std::fprintf(stderr,
               "[pipes] FATAL: %s creation after the boot lock (%s, %s, key %s). Nothing may compile after boot: this state is missing "
               "from the boot precompile set. Aborting.\n",
               what, front_name(front < kFronts ? front : kPost), kind ? kind : "-", hex);
  std::fflush(stderr);
  std::abort();
}
// Called BEFORE a creation is attempted (Scope, timed, timed_module): after the lock nothing is even started.
inline void guard(unsigned front, const char* what, const char* kind, const void* key, size_t n) {
  if (locked()) fatal_after_lock(front, what, kind, key, n);
}
// Called once by the glue, after the boot precompile pass has finished on every thread and before frame 1.
inline void lock() {
  auto& s = st();
  if (s.locked.exchange(true, std::memory_order_acq_rel)) return;
  s.lock_ns.store(now_ns());
  uint64_t p = 0, m = 0;
  for (unsigned f = 0; f < kFronts; f++) { p += s.before[f].load() + s.miss[f].load(); m += s.modules[f].load(); }
  std::fprintf(stderr, "[pipes] LOCKED: %" PRIu64 " pipelines and %" PRIu64 " shader modules built at boot; any later creation aborts\n", p, m);
  std::fflush(stderr);
}
// A shader module was created (called by timed_module after the creation; a completion after the lock aborts as well).
inline void module_created(unsigned front, const char* label) {
  auto& s = st();
  if (front >= kFronts) front = kPost;
  if (s.locked.load(std::memory_order_acquire)) fatal_after_lock(front, "shader module", label, nullptr, 0);
  s.modules[front].fetch_add(1, std::memory_order_relaxed);
}
// Wrap EVERY shader-module creation: auto m = timed_module(kGe, "PSP GE uber shader", [&] { return dev.CreateShaderModule(&md); });
template <class F>
inline auto timed_module(unsigned f, const char* label, F&& fn) {
  guard(f, "shader module", label, nullptr, 0);
  auto m = fn();
  module_created(f, label);
  return m;
}
inline uint64_t modules_total() { uint64_t n = 0; for (unsigned f = 0; f < kFronts; f++) n += st().modules[f].load(); return n; }
inline uint64_t modules_front(unsigned f) { return f < kFronts ? st().modules[f].load() : 0; }

// A front end may build specialized pipelines asynchronously after the lock.
// For as long as a new pipeline is pending, the
// pass draws with its boot pipeline until the specialised one is ready (never a wait, never a skipped draw); the builds are counted as
// mid-game async creations. Only gscore (PS2) uses it. Synchronous creation after the lock still aborts.
inline void allow_background_after_lock(unsigned front) { if (front < kFronts) st().bg_allowed.fetch_or(1u << front, std::memory_order_relaxed); }
inline void created(unsigned front, const char* kind, const void* key, size_t n, uint64_t t0, uint64_t t1, bool async) {
  auto& s = st();
  if (front >= kFronts) front = kPost;
  if (s.locked.load(std::memory_order_acquire) && !(async && (s.bg_allowed.load(std::memory_order_relaxed) >> front & 1u)))
    fatal_after_lock(front, "pipeline", kind, key, n);   // AOT: sync sites never get here (guard); an async completion does, unless its front may specialise in the background
  const bool after = s.gate.load(std::memory_order_acquire) && t1 >= s.gate_ns.load(std::memory_order_relaxed);
  const uint64_t dt = t1 > t0 ? t1 - t0 : 0;
  if (after) {
    s.miss[front].fetch_add(1, std::memory_order_relaxed);
    if (async) s.miss_async[front].fetch_add(1, std::memory_order_relaxed);
    s.miss_ns[front].fetch_add(dt, std::memory_order_relaxed);
    uint64_t m = s.miss_max_ns[front].load(std::memory_order_relaxed);
    while (dt > m && !s.miss_max_ns[front].compare_exchange_weak(m, dt)) {}
  } else {
    s.before[front].fetch_add(1, std::memory_order_relaxed);
    s.before_ns[front].fetch_add(dt, std::memory_order_relaxed);
  }
  std::lock_guard lock(s.mu);
  open_files_locked(s);
  if (!s.record && !s.trace && !after) return;
  char hex[2 * 64 + 1];
  const size_t nb = n < 64 ? n : 64;  // aurora configs are long: the manifest takes them from pipeline_cache.db; 64 bytes identify them here
  for (size_t i = 0; i < nb; i++) std::snprintf(hex + 2 * i, 3, "%02x", static_cast<const unsigned char*>(key)[i]);
  hex[2 * nb] = 0;
  if (nb == 0) std::snprintf(hex, sizeof hex, "-");
  const uint64_t tid = static_cast<uint64_t>(std::hash<std::thread::id>{}(std::this_thread::get_id()));
  char line[400];
  std::snprintf(line, sizeof line, "nplm1 %s %s %s %.3f %d %d %" PRIu64 " %" PRIu64 " %016" PRIx64 "\n", front_name(front), kind, hex, dt / 1e6,
                after ? 1 : 0, async ? 1 : 0, t0, t1, tid);
  if (s.record) { std::fputs(line, s.record); std::fflush(s.record); }
  if (s.trace) { std::fputs(line, s.trace); std::fflush(s.trace); }
  if (after) {
    if (s.loud) std::fprintf(stderr, "[pipes] MID-GAME %s pipeline %s %s %.1f ms%s (key %s)\n", front_name(front), kind, async ? "built async in" : "blocked", dt / 1e6,
                             async ? " (stand-in drew meanwhile)" : "", hex);
    if (!s.missed && !s.missed_path.empty()) s.missed = std::fopen(s.missed_path.c_str(), "a");
    if (s.missed) { std::fputs(line, s.missed); std::fflush(s.missed); }
  }
}

// 2.0 GS safety net: a front end that has NO pipeline for a draw after the gate builds it asynchronously and skips the
// draw meanwhile instead of compiling on the render thread. Never silent: one LOUD line per key, the exit report counts the keys and
// the skipped draws, and every gate treats a skipped-draw key like a blocked build (FAIL).
inline void skipped_key(unsigned front, const void* key, size_t n) {
  auto& s = st();
  if (front >= kFronts) front = kPost;
  s.skip_keys[front].fetch_add(1, std::memory_order_relaxed);
  char hex[2 * 64 + 1]; const size_t nb = n < 64 ? n : 64;
  for (size_t i = 0; i < nb; i++) std::snprintf(hex + 2 * i, 3, "%02x", static_cast<const unsigned char*>(key)[i]);
  hex[2 * nb] = 0;
  std::lock_guard lock(s.mu);
  std::fprintf(stderr, "[pipes] MID-GAME %s SKIPPED-DRAW key: no pipeline and no stand-in, built async, its draws are skipped until ready (key %s)\n", front_name(front), nb ? hex : "-");
}
inline void skipped_draw(unsigned front) { st().skip_draws[front < kFronts ? front : kPost].fetch_add(1, std::memory_order_relaxed); }
inline uint64_t skipped_keys_total() { uint64_t n = 0; for (unsigned f = 0; f < kFronts; f++) n += st().skip_keys[f].load(); return n; }

// RAII timer for a synchronous creation: Scope sc(kGe, "generic", &key, sizeof key); ... CreateRenderPipeline ...
struct Scope {
  unsigned front; const char* kind; const void* key; size_t n; uint64_t t0;
  Scope(unsigned f, const char* k, const void* kp, size_t kn) : front(f), kind(k), key(kp), n(kn), t0((guard(f, "pipeline", k, kp, kn), now_ns())) {}   // AOT: aborts before the creation when locked
  ~Scope() { created(front, kind, key, n, t0, now_ns(), false); }
  Scope(const Scope&) = delete;
  Scope& operator=(const Scope&) = delete;
};

// Wrap a synchronous creation expression: auto p = timed(kGe, "generic", &key, sizeof key, [&] { return dev.CreateRenderPipeline(&d); });
template <class F>
inline auto timed(unsigned f, const char* kind, const void* key, size_t n, F&& fn) {
  Scope sc(f, kind, key, n);
  return fn();
}

// Pipeline startup can run several synchronous builds on separate
// threads scales (RP5 2.3x on 4, mini PC 3.5x on 4) and beats Dawn's async path. Rule on big.LITTLE (cpu_capacity >= half the
// largest = big): all big cores before the gate (loading screen), big cores minus one after it; else hardware threads minus two;
// 1..8. NIMBUS_PIPELINE_THREADS=N overrides.
inline unsigned build_threads(bool persistent = false) {
  // ruling 2026-11-09 23:5x (RP5 bench: 3 threads 2.17x, 4 threads 2.42x, 7 threads 2.03x): while the loading screen is up (gate
  // closed) the pool uses ALL big cores, the render thread only draws the loading screen; after the gate one big core stays free.
  struct Shape { unsigned big = 0; bool hetero = false; unsigned hw = 1; int forced = 0; };
  static const Shape sh = [] {
    Shape r;
    if (const char* e = NIMBUS_DEVENV("NIMBUS_PIPELINE_THREADS"); e && *e) r.forced = std::clamp(std::atoi(e), 1, 16);
    unsigned caps[64] = {}, ncap = 0, maxcap = 0;
    for (unsigned i = 0; i < 64; i++) {
      char path[96]; std::snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%u/cpu_capacity", i);
      FILE* f = std::fopen(path, "r"); if (!f) break;
      unsigned v = 0; if (std::fscanf(f, "%u", &v) == 1) { caps[ncap++] = v; maxcap = std::max(maxcap, v); }
      std::fclose(f);
    }
    for (unsigned i = 0; i < ncap; i++) if (caps[i] * 2 >= maxcap) r.big++;
    r.hw = std::max(1u, std::thread::hardware_concurrency());
    r.hetero = ncap > 1 && r.big < ncap;
    return r;
  }();
  if (sh.forced) return unsigned(sh.forced);
  const bool loading = !persistent && !gate_open();   // persistent: a pool that outlives the loading screen keeps the post-gate size
  const unsigned t = sh.hetero ? (loading ? sh.big : (sh.big > 1 ? sh.big - 1 : 1)) : (sh.hw > 2 ? sh.hw - 2 : 1);
  return std::clamp(t, 1u, 8u);
}

// Run fn(i) for i in [0, n) on `threads` threads (the caller is one of them). For pipeline creation before play.
template <class F>
inline void parallel_for(size_t n, unsigned threads, F&& fn) {
  std::atomic<size_t> next{0};
  auto work = [&] { for (;;) { const size_t i = next.fetch_add(1); if (i >= n) return; fn(i); } };
  std::vector<std::thread> pool;
  for (unsigned t = 1; t < threads && t < n; t++) pool.emplace_back(work);
  work();
  for (auto& th : pool) th.join();
}

// Totals after the gate (all front ends): count, async count, total ms, worst ms.
inline void miss_totals(uint64_t& count, uint64_t& async, double& ms, double& max_ms) {
  auto& s = st();
  count = async = 0; ms = max_ms = 0;
  for (unsigned f = 0; f < kFronts; f++) {
    count += s.miss[f].load(); async += s.miss_async[f].load(); ms += s.miss_ns[f].load() / 1e6;
    max_ms = std::max(max_ms, s.miss_max_ns[f].load() / 1e6);
  }
}
inline void report(FILE* f) {
  auto& s = st();
  uint64_t c, a; double ms, mx;
  miss_totals(c, a, ms, mx);
  std::fprintf(f, "[pipes] mid-game pipeline creations: %" PRIu64 " (%" PRIu64 " async, %.1f ms total, worst %.1f ms)", c, a, ms, mx);
  for (unsigned i = 0; i < kFronts; i++)
    if (s.miss[i].load() || s.before[i].load())
      std::fprintf(f, "; %s %" PRIu64 " before / %" PRIu64 " after", front_name(i), s.before[i].load(), s.miss[i].load());
  uint64_t sd = 0; for (unsigned i = 0; i < kFronts; i++) sd += s.skip_draws[i].load();
  std::fprintf(f, "; skipped-draw keys %" PRIu64 " (%" PRIu64 " draws)", skipped_keys_total(), sd);   // 2.0 GS safety net: a gate FAILS on keys > 0
  std::fprintf(f, "; shader modules %" PRIu64 "; boot lock %s", modules_total(), s.locked.load() ? "on" : "NOT SET");   // AOT
  std::fprintf(f, "\n");
}

}  // namespace nimbus::pipes
