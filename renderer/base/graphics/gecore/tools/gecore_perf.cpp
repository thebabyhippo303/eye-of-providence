// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// gecore_perf (lane RENDER-PERF): timing bench for the gecore WebGPU renderer on real .gecap captures.
//   gecore_perf <capture.gecap> [--scales 1,3,8] [--loops N] [--first A] [--last B] [--digests FILE] [--prof FILE] [--inflight K] [--lock]
//   --lock (AOT precompile): nimbus::pipes::lock() once the renderer exists: any pipeline or shader module the replay would create
//   then aborts the process. One scale only (each scale makes its own renderer).
//   env: GECORE_BACKEND / GECORE_ADAPTER as gecore_replay.
// The capture is replayed through the decoder once (frames kept in memory, batch digests checked). Then, per scale:
//   1. warm-up pass: every frame rendered in order, waiting for the GPU after each one; with --digests the picture of every
//      frame is read back and its xxh64 written ("<scale> <frame> <batch> <image>") - the before/after pixel identity proof;
//   2. --loops serial passes: per frame CPU time of render() (record + encode + submit) and CPU+GPU time (until the queue
//      reports the work done) -> median / p90 / mean; GPU-side time ~= total - cpu;
//   3. one pipelined pass with at most K frames in flight (K=3 like the host's MAX_QUEUED): frames/s throughput.
// --prof FILE: SIGPROF sampler on the render thread's CPU clock (0.25 ms), frame-pointer walk (build with
// -fno-omit-frame-pointer), raw "pc caller1 caller2 ..." lines for prof_symbolize.py. Output-only tool: nothing here
// changes the renderer.
#include "../../../include/nimbus/pipeline_events.hpp"   // --lock
#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <time.h>
#if defined(__linux__)
#define GP_SAMPLER 1
#include <link.h>
#include <pthread.h>
#include <ucontext.h>
#include <unistd.h>
#include <sys/syscall.h>
#endif
#include "gecap.h"
#include "gecore/ge_renderer.hpp"
#include "gecore_gpu_util.hpp"

using Clock = std::chrono::steady_clock;
#ifdef RENDERPERF_PHASES
namespace nimbus::gecore { extern double g_rp_phase[8]; extern wgpu::Buffer g_rp_rb; extern uint32_t g_rp_n, g_rp_cat[256], g_rp_info[256][4]; extern bool g_rp_ts, g_rp_pending; }
static double g_gpu_cat[8], g_gpu_span, g_gpu_frames; static long g_dump_frame = -1, g_frame_ix = 0;
static void collect_ts(GpuCtx& gpu) {   // per-pass GPU time of the frame just waited for
  using namespace nimbus::gecore;
  if (!g_rp_ts || !g_rp_pending) return;
  bool ok = false; const uint32_t n = g_rp_n;
  auto fut = g_rp_rb.MapAsync(wgpu::MapMode::Read, 0, uint64_t(n) * 8, wgpu::CallbackMode::WaitAnyOnly, [&](wgpu::MapAsyncStatus s, wgpu::StringView) { ok = s == wgpu::MapAsyncStatus::Success; });
  if (gpu.instance.WaitAny(fut, 10000000000ull) == wgpu::WaitStatus::Success && ok) {
    const auto* t = static_cast<const uint64_t*>(g_rp_rb.GetConstMappedRange(0, uint64_t(n) * 8));
    uint64_t lo = UINT64_MAX, hi = 0;
    for (uint32_t i = 0; i + 1 < n; i += 2) { if (t[i + 1] >= t[i]) g_gpu_cat[g_rp_cat[i / 2] & 7] += double(t[i + 1] - t[i]) / 1e6; lo = std::min(lo, t[i]); hi = std::max(hi, t[i + 1]); }
    if (hi > lo) g_gpu_span += double(hi - lo) / 1e6; g_gpu_frames++;
    if (g_frame_ix == g_dump_frame) for (uint32_t i = 0; i + 1 < n; i += 2) { const uint32_t* in = g_rp_info[i / 2];
      std::printf("  pass %2u cat %u depth %u load c%u d%u draws %3u  %.3f ms\n", i / 2, g_rp_cat[i / 2], in[1], in[2] & 1, (in[2] >> 1) & 1, in[3], double(t[i + 1] - t[i]) / 1e6); }
    g_rp_rb.Unmap();
  }
  g_rp_pending = false; g_rp_n = 0;
}
#endif
static double ms(Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); }
static double tcpu_ms() { timespec t; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t); return double(t.tv_sec) * 1e3 + double(t.tv_nsec) / 1e6; }

#if GP_SAMPLER
// ---- sampler ----
static constexpr int kDepth = 24;
static constexpr size_t kMaxSamples = 1 << 20;
static uintptr_t* g_samples;               // kMaxSamples * kDepth
static std::atomic<size_t> g_nsamples{0};
static uintptr_t g_stack_lo, g_stack_hi;
static volatile int g_prof_on = 0;
static void on_prof(int, siginfo_t*, void* uc) {
  if (!g_prof_on) return;
  const size_t i = g_nsamples.fetch_add(1); if (i >= kMaxSamples) return;
  uintptr_t* out = g_samples + i * kDepth; std::memset(out, 0, sizeof(uintptr_t) * kDepth);
  const ucontext_t* u = static_cast<const ucontext_t*>(uc);
#if defined(__x86_64__)
  uintptr_t pc = uintptr_t(u->uc_mcontext.gregs[REG_RIP]), fp = uintptr_t(u->uc_mcontext.gregs[REG_RBP]);
#elif defined(__aarch64__)
  uintptr_t pc = uintptr_t(u->uc_mcontext.pc), fp = uintptr_t(u->uc_mcontext.regs[29]);
#else
  uintptr_t pc = 0, fp = 0;
#endif
  out[0] = pc;
  for (int d = 1; d < kDepth; d++) {
    if (fp < g_stack_lo || fp + 16 > g_stack_hi || (fp & 7)) break;
    const uintptr_t* f = reinterpret_cast<const uintptr_t*>(fp);
    const uintptr_t next = f[0], ret = f[1];
    if (!ret) break;
    out[d] = ret;
    if (next <= fp) break;
    fp = next;
  }
}
static timer_t g_timer;
static bool prof_start() {
  pthread_attr_t a; void* lo = nullptr; size_t sz = 0;
  if (pthread_getattr_np(pthread_self(), &a) == 0) { pthread_attr_getstack(&a, &lo, &sz); pthread_attr_destroy(&a); }
  g_stack_lo = uintptr_t(lo); g_stack_hi = uintptr_t(lo) + sz;
  g_samples = static_cast<uintptr_t*>(std::calloc(kMaxSamples * kDepth, sizeof(uintptr_t))); if (!g_samples) return false;
  struct sigaction sa{}; sa.sa_sigaction = on_prof; sa.sa_flags = SA_SIGINFO | SA_RESTART; sigemptyset(&sa.sa_mask); sigaction(SIGPROF, &sa, nullptr);
  clockid_t cid; pthread_getcpuclockid(pthread_self(), &cid);
  struct sigevent se{}; se.sigev_notify = SIGEV_THREAD_ID; se.sigev_signo = SIGPROF; se._sigev_un._tid = pid_t(syscall(SYS_gettid));
  if (timer_create(cid, &se, &g_timer)) return false;
  struct itimerspec it{}; it.it_interval.tv_nsec = 250000; it.it_value.tv_nsec = 250000; timer_settime(g_timer, 0, &it, nullptr);
  return true;
}
static void prof_dump(const char* path) {
  FILE* f = std::fopen(path, "w"); if (!f) return;
  // executable segments with their load bias: vaddr = pc - bias (what a symbolizer wants for PIE objects)
  dl_iterate_phdr([](dl_phdr_info* in, size_t, void* u) -> int {
    FILE* o = static_cast<FILE*>(u);
    for (int k = 0; k < in->dlpi_phnum; k++) { const auto& ph = in->dlpi_phdr[k]; if (ph.p_type != PT_LOAD || !(ph.p_flags & PF_X)) continue;
      static char self[4096]; if (!self[0]) { const ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1); if (n > 0) self[n] = 0; }
      const char* nm = in->dlpi_name && *in->dlpi_name ? in->dlpi_name : self;
      std::fprintf(o, "seg %lx %lx %lx %s\n", (unsigned long)(in->dlpi_addr + ph.p_vaddr), (unsigned long)(in->dlpi_addr + ph.p_vaddr + ph.p_memsz), (unsigned long)in->dlpi_addr, nm); }
    return 0; }, f);
  const size_t n = std::min(g_nsamples.load(), kMaxSamples);
  for (size_t i = 0; i < n; i++) {
    const uintptr_t* s = g_samples + i * kDepth; std::fprintf(f, "s");
    for (int d = 0; d < kDepth && s[d]; d++) std::fprintf(f, " %lx", (unsigned long)s[d]);
    std::fprintf(f, "\n");
  }
  std::fclose(f);
}

#else
static bool prof_start() { return false; }
static void prof_dump(const char*) {}
static volatile int g_prof_on = 0;
static size_t g_nsamples_dummy = 0;
#endif
// RENDER-PERF counters exist only in the patched renderer: a template so the bench also builds against the unpatched one.
template <class S> static void print_renderperf_counters(unsigned scale, const S& st, const S& st0, double n) {
  if constexpr (requires { st.draws_merged; st.interp_memo_hits; st.upload_fallbacks; })
    std::printf("scale %u: RENDER-PERF counters per frame: draws merged %.0f, interpret memo hits %.0f, upload fallbacks total %llu\n", scale,
                double(st.draws_merged - st0.draws_merged) / n, double(st.interp_memo_hits - st0.interp_memo_hits) / n, (unsigned long long)st.upload_fallbacks);
}
struct Summary { double med = 0, p90 = 0, mean = 0, max = 0; };
static Summary summarize(std::vector<double> v) {
  Summary s; if (v.empty()) return s;
  std::sort(v.begin(), v.end());
  s.med = v[v.size() / 2]; s.p90 = v[std::min(v.size() - 1, v.size() * 9 / 10)]; s.max = v.back();
  double sum = 0; for (double x : v) sum += x; s.mean = sum / double(v.size()); return s;
}

static bool wait_done(GpuCtx& gpu) {
  bool done = false;
  auto fut = gpu.queue.OnSubmittedWorkDone(wgpu::CallbackMode::WaitAnyOnly, [&](wgpu::QueueWorkDoneStatus, wgpu::StringView) { done = true; });
  return gpu.instance.WaitAny(fut, 30000000000ull) == wgpu::WaitStatus::Success && done;
}

int main(int argc, char** argv) {
  if (argc < 2) { std::fprintf(stderr, "usage: gecore_perf <capture.gecap> [--scales 1,3,8] [--loops N] [--first A] [--last B] [--digests FILE] [--prof FILE] [--inflight K]\n"); return 1; }
  std::vector<unsigned> scales{1, 3, 8}; unsigned loops = 3, inflight = 3; long first = 0, last = -1; std::string digests, prof, pngdir; std::vector<long> pngframes; bool lock_after_boot = false;
  for (int i = 2; i < argc; i++) {
    auto next = [&]() -> const char* { return i + 1 < argc ? argv[++i] : ""; };
    if (!std::strcmp(argv[i], "--scales")) { scales.clear(); std::string s = next(); size_t p = 0; while (p < s.size()) { scales.push_back(unsigned(std::atoi(s.c_str() + p))); p = s.find(',', p); if (p == std::string::npos) break; p++; } }
    else if (!std::strcmp(argv[i], "--loops")) loops = unsigned(std::atoi(next()));
    else if (!std::strcmp(argv[i], "--inflight")) inflight = std::max(1, std::atoi(next()));
    else if (!std::strcmp(argv[i], "--first")) first = std::atol(next());
    else if (!std::strcmp(argv[i], "--last")) last = std::atol(next());
    else if (!std::strcmp(argv[i], "--digests")) digests = next();
    else if (!std::strcmp(argv[i], "--lock")) lock_after_boot = true;
    else if (!std::strcmp(argv[i], "--prof")) prof = next();
    else if (!std::strcmp(argv[i], "--png")) { pngdir = next(); std::string l = next(); size_t q = 0; while (q < l.size()) { pngframes.push_back(std::atol(l.c_str() + q)); q = l.find(',', q); if (q == std::string::npos) break; q++; } }
#ifdef RENDERPERF_PHASES
    else if (!std::strcmp(argv[i], "--pass-dump")) g_dump_frame = std::atol(next());
#endif
  }
  GecapReader* rd = gecap_reader_open(argv[1]); if (!rd) { std::fprintf(stderr, "cannot open %s\n", argv[1]); return 1; }
  NgeOptions o{}; gecap_reader_options(rd, &o); NgeMem mem = gecap_replay_mem(rd); NgeDecoder* dec = nge_dec_create(&mem, &o);
  struct Fr { void* p; size_t n; uint64_t digest; };
  std::vector<Fr> frames; GecapFrameResult fr; long idx = 0; unsigned mism = 0; size_t total_bytes = 0;
  const auto td0 = Clock::now();
  while (gecap_replay_next(rd, dec, &fr) > 0) {
    if (!fr.match) mism++;
    if (idx >= first && (last < 0 || idx <= last)) { frames.push_back({fr.frame, fr.frame_bytes, fr.digest}); total_bytes += fr.frame_bytes; } else std::free(fr.frame);
    idx++;
  }
  const double dec_ms = ms(td0, Clock::now());
  std::printf("capture %s: %ld frames, %zu used (%.1f MB batches, %.1f KB/frame), batch digest mismatches %u (decoder %.1f ms total)\n", argv[1], idx, frames.size(),
              total_bytes / 1e6, frames.empty() ? 0.0 : total_bytes / 1e3 / double(frames.size()), mism, dec_ms);
  { // batch composition (bytes per record kind, blob bytes by use), averaged over the used frames
    double kb[16] = {0}, kc[16] = {0}, vtx = 0, idx = 0, texb = 0, clutb = 0, blob = 0;
    for (auto& fm : frames) { auto* h = static_cast<const NimbusGeFrameHeader*>(fm.p); blob += h->blob_bytes;
      for (const NimbusGeRecord* r = nimbus_ge_first(h); r; r = nimbus_ge_next(h, r)) { const unsigned k = r->kind < 16 ? r->kind : 15; kb[k] += r->bytes + sizeof *r; kc[k]++;
        if (r->kind == NGE_DRAW) { auto* d = static_cast<const NimbusGeDraw*>(nimbus_ge_payload(r)); vtx += d->vtx_bytes; idx += d->idx_bytes; }
        if (r->kind == NGE_TEXTURE) { auto* t = static_cast<const NimbusGeTexture*>(nimbus_ge_payload(r)); for (int l = 0; l < 8; l++) texb += t->level_blob_bytes[l]; clutb += t->clut_blob_bytes; } } }
    const double n = frames.empty() ? 1 : double(frames.size());
    std::printf("batch per frame: blob %.1f KB (vertex %.1f KB, index %.1f KB, texture levels %.1f KB, clut %.1f KB)", blob / n / 1e3, vtx / n / 1e3, idx / n / 1e3, texb / n / 1e3, clutb / n / 1e3);
    for (int k = 0; k < 16; k++) if (kc[k]) std::printf(" | kind %d: %.0f recs %.1f KB", k, kc[k] / n, kb[k] / n / 1e3);
    std::printf("\n");
  }
#ifdef RENDERPERF_PHASES
  std::memset(nimbus::gecore::g_rp_phase, 0, sizeof nimbus::gecore::g_rp_phase);
#endif
  GpuCtx gpu; if (!gpu_open(gpu)) { std::fprintf(stderr, "no GPU\n"); return 3; }
  std::printf("GPU adapter: %s (%s), group %s\n", gpu.adapter_name.c_str(), gpu.driver.c_str(), gpu_group(gpu).c_str());
  FILE* dg = digests.empty() ? nullptr : std::fopen(digests.c_str(), "w");
  if (!prof.empty() && !prof_start()) std::fprintf(stderr, "profiler did not start\n");
  for (unsigned scale : scales) {
    nimbus::gecore::GeRenderer r(gpu.device, gpu.queue); nimbus::gecore::GeRenderOptions ro; ro.scale = std::clamp(scale, 1u, 8u); r.set_options(ro);
    if (lock_after_boot) { if (scales.size() != 1) { std::fprintf(stderr, "--lock needs exactly one scale\n"); return 1; } nimbus::pipes::lock(); }   // AOT precompile: from here a creation aborts
    // 1. warm-up (+ digests)
    std::vector<double> wcpu;
    for (size_t i = 0; i < frames.size(); i++) {
      const auto a = Clock::now(); r.render(static_cast<const NimbusGeFrameHeader*>(frames[i].p), frames[i].n); wcpu.push_back(ms(a, Clock::now()));
      if (dg) { std::vector<uint8_t> px; unsigned w = 0, h = 0; uint64_t img = 0;
        if (r.read_picture(gpu.instance, &px, &w, &h)) img = nimbus::gecore::ge_image_digest(px.data(), px.size());
        if (!pngdir.empty() && std::find(pngframes.begin(), pngframes.end(), long(i) + first) != pngframes.end()) {
          char nm[512]; std::snprintf(nm, sizeof nm, "%s/s%u_f%zu.png", pngdir.c_str(), scale, i + size_t(first)); write_png(nm, px, w, h); }
        std::fprintf(dg, "%u %zu %016llx %016llx\n", scale, i + size_t(first), (unsigned long long)frames[i].digest, (unsigned long long)img); }
      else wait_done(gpu);
    }
    const auto st0 = r.stats();
    // 2. serial loops
    std::vector<double> cpu, tot, tc; g_prof_on = !prof.empty();
#ifdef RENDERPERF_PHASES
    std::memset(g_gpu_cat, 0, sizeof g_gpu_cat); g_gpu_span = 0; g_gpu_frames = 0; g_frame_ix = 0;
    std::memset(nimbus::gecore::g_rp_phase, 0, sizeof nimbus::gecore::g_rp_phase);
#endif
    for (unsigned l = 0; l < loops; l++) for (auto& f : frames) {
      const double ta = tcpu_ms(); const auto a = Clock::now(); r.render(static_cast<const NimbusGeFrameHeader*>(f.p), f.n); const auto b = Clock::now(); const double tb = tcpu_ms(); wait_done(gpu); const auto c = Clock::now();
#ifdef RENDERPERF_PHASES
      collect_ts(gpu); g_frame_ix++;
#endif
      cpu.push_back(ms(a, b)); tot.push_back(ms(a, c)); tc.push_back(tb - ta);
    }
    g_prof_on = 0;
#ifdef RENDERPERF_PHASES
    { static const char* nm[8] = {"validate", "clear", "prescan", "record", "upload", "encode", "finish", "submit"}; std::printf("scale %u phases (thread cpu ms/frame over serial loops):", scale);
      for (int i = 0; i < 8; i++) std::printf(" %s %.3f", nm[i], nimbus::gecore::g_rp_phase[i] / (double(frames.size()) * loops)); std::printf("\n");
      if (g_gpu_frames) { static const char* cn[8] = {"scaled-target-passes", "1x-target-passes", "scale-blits", "reinterpret", "stencil-sync", "display", "target-init", "?"};
        double sum = 0; std::printf("scale %u GPU ms/frame (timestamps, %.0f frames):", scale, g_gpu_frames);
        for (int i = 0; i < 8; i++) { sum += g_gpu_cat[i]; if (g_gpu_cat[i]) std::printf(" %s %.3f", cn[i], g_gpu_cat[i] / g_gpu_frames); }
        std::printf(" | passes sum %.3f, first-to-last span %.3f, between passes (copies/snapshots/barriers) %.3f\n", sum / g_gpu_frames, g_gpu_span / g_gpu_frames, (g_gpu_span - sum) / g_gpu_frames); } }
#endif
    // 3. pipelined throughput: at most `inflight` frames queued on the GPU
    std::vector<wgpu::Future> futs; const auto p0 = Clock::now();
    for (auto& f : frames) {
      r.render(static_cast<const NimbusGeFrameHeader*>(f.p), f.n);
      futs.push_back(gpu.queue.OnSubmittedWorkDone(wgpu::CallbackMode::WaitAnyOnly, [](wgpu::QueueWorkDoneStatus, wgpu::StringView) {}));
      if (futs.size() >= inflight) { gpu.instance.WaitAny(futs[futs.size() - inflight], 30000000000ull); }
    }
    wait_done(gpu); const double pms = ms(p0, Clock::now());
    const auto& st = r.stats(); const double nf = double(frames.size());
    const auto sc = summarize(cpu), stt = summarize(tot), sw = summarize(wcpu), stc = summarize(tc);
    std::printf("scale %u: frames %zu x %u loops | thread-cpu render() ms med %.3f mean %.3f | wall render() ms med %.3f p90 %.3f mean %.3f max %.3f | cpu+gpu ms med %.3f p90 %.3f mean %.3f max %.3f | pipelined %.1f fps (%.3f ms/frame, inflight %u) | warm-up cpu mean %.3f max %.3f\n",
                scale, frames.size(), loops, stc.med, stc.mean, sc.med, sc.p90, sc.mean, sc.max, stt.med, stt.p90, stt.mean, stt.max, nf * 1000.0 / pms, pms / nf, inflight, sw.mean, sw.max);
    std::printf("scale %u: per frame (steady) draws %.0f vertices %.0f indices %.0f uniform blocks %.0f passes %.0f rmw snaps %.1f rtt snaps %.1f reinterp %.1f(+hits %.1f) syncs %.1f alpha passes %.1f; warm-up uploads %llu pipelines %llu; steady uploads %llu\n",
                scale, double(st.draws - st0.draws) / (nf * (loops + 1)), double(st.vertices - st0.vertices) / (nf * (loops + 1)), double(st.indices - st0.indices) / (nf * (loops + 1)),
                double(st.uniform_blocks - st0.uniform_blocks) / (nf * (loops + 1)), double(st.passes - st0.passes) / (nf * (loops + 1)), double(st.rmw_snapshots - st0.rmw_snapshots) / (nf * (loops + 1)),
                double(st.rtt_snapshots - st0.rtt_snapshots) / (nf * (loops + 1)), double(st.rtt_reinterprets - st0.rtt_reinterprets) / (nf * (loops + 1)),
                double(st.rtt_reinterpret_hits - st0.rtt_reinterpret_hits) / (nf * (loops + 1)), double(st.stencil_syncs - st0.stencil_syncs) / (nf * (loops + 1)),
                double(st.alpha_passes - st0.alpha_passes) / (nf * (loops + 1)), (unsigned long long)st0.texture_uploads, (unsigned long long)st0.pipelines,
                (unsigned long long)(st.texture_uploads - st0.texture_uploads));
    print_renderperf_counters(scale, st, st0, nf * (loops + 1));
    std::fflush(stdout);
  }
  if (dg) std::fclose(dg);
#if GP_SAMPLER
  if (!prof.empty()) { prof_dump(prof.c_str()); std::printf("profile: %zu samples -> %s\n", std::min(g_nsamples.load(), kMaxSamples), prof.c_str()); }
#endif
  if (gpu.errors) std::printf("WebGPU validation errors: %u\n", gpu.errors);
  for (auto& f : frames) std::free(f.p);
  nge_dec_destroy(dec); gecap_reader_close(rd);
  return gpu.errors ? 3 : 0;
}
