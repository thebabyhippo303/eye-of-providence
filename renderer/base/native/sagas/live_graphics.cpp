// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#include "../../include/nimbus/pipeline_events.hpp"  // 2.0 GS B1: every pipeline creation is counted (pipeline_events.hpp)
#include "../../include/nimbus/dev_env.hpp"   // 2.2 NOPROF: capture / profiling switches (NULL) and LIVE.json compiled out of a final release renderer
#include "../../include/nimbus/precompile_registry.hpp"
#if EOP_NIMBUS_PROFILES
#include "nimbus_boot_fingerprint.h"
#endif
#include "connection_overlay.hpp"
#include "dev_vpads.hpp"   // 2.2 LOCALPLAY: DEV-only virtual gamepads (NIMBUS_DEVENV; nothing in a final renderer)
#include "local2.hpp"   // 2.2 LOCALPLAY: LOCAL 2 PLAYERS pad assignment, background controller input, split windows
#include <cstring>
#include <cstdio>
#include <cstdlib>
#if defined(__linux__) || defined(__ANDROID__)
#include <sched.h>
#include <time.h>   // 2.2 MENU: clock_gettime (CLOCK_THREAD_CPUTIME_ID) for the background-wake probe
#include <sys/resource.h>
#include <unistd.h>
#endif

// PERF (RP5, 2026-11-06): optional thread placement. NIMBUS_PIN_<NAME>="cpu[,nice]" pins the named thread to one CPU and sets its nice
// value (Snapdragon 865: cpu7 prime, cpu4-6 big, cpu0-3 little). Unset = scheduler default. Diagnostics only until measured.
#if !(defined(NIMBUS_PSP_GE) && NIMBUS_PSP_GE)
static constexpr bool psp_active=false;   // PSP GE off: the HUD frame counter test folds away
#endif
static void nimbus_pin_thread_from_env(const char* var) {
#if defined(__linux__) || defined(__ANDROID__)
  const char* v = std::getenv(var); if (!v || !*v) return;
  int cpu = -1, nice_v = 1000; sscanf(v, "%d,%d", &cpu, &nice_v);
  if (cpu >= 0) { cpu_set_t set; CPU_ZERO(&set); CPU_SET(cpu, &set); sched_setaffinity(0, sizeof set, &set); }
  if (nice_v != 1000) setpriority(PRIO_PROCESS, (id_t)gettid(), nice_v);
  std::fprintf(stderr, "[pin] %s -> cpu %d nice %d\n", var, cpu, nice_v == 1000 ? 0 : nice_v);
#else
  (void)var;
#endif
}
#if defined(__ANDROID__)
#include "android_touch.hpp"
#endif
#include "touch_hud_plan.hpp"   // 2.0 TOUCH: the touch HUD plan (read by the PSP renderer, LOOK) and the host's race values
#include <nimbus/gxcore/stylize.hpp>
namespace aurora::input { int pad_motor_command(std::uint32_t player, std::uint32_t cmd, std::uint32_t strength_pct, bool force_device) noexcept; }
// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// Graphics-only experimental bridge. CPU/audio/input/disc remain in the host.
// NIMBUS_GX_NO_FIFO=1 (Direct GX step 12, CMake option NIMBUS_GX_NO_FIFO): the build has no FIFO decoder. Every GX call
// arrives as a typed record; gather-pipe bytes (raw frames, NGX_FIFO_BYTES records, a lifted draw the CP state sizes
// differently) are dropped and counted as FIFO bytes, so the FIFO-zero gate fails on any. Display lists keep their
// one-time conversion into resident typed form (game data in guest RAM, recorded at first use per list version).
#ifndef NIMBUS_GX_NO_FIFO
#define NIMBUS_GX_NO_FIFO 0
#endif
#include "nimbus/gxcore/gpu_decode.hpp"
#include "native_draw.hpp"
#include "agb_compositor.h"
#include "psp_graphics_hooks.hpp"  // lane GECORE: PSP GE path hooks (macros empty unless NIMBUS_PSP_GE)
#include "ps2_graphics_hooks.hpp"  // lane GS (1.8): PS2 GS path hooks (macros empty unless NIMBUS_PS2_GS)
#line 18
#include "shown_frames.hpp"
#include "spsc_ring.hpp"
#include "movie_player.hpp"
#include "dynamic_resolution.hpp"
#include "webgpu/gpu.hpp"
#include "gfx/staging_layout.hpp"
#include "webgpu/gpu_prof.hpp"
#include "native_mesh_api.h"
#include "draw_api.h"
#include "native_mesh_cache.hpp"
#if defined(_WIN32)
#include "host.h" // platform/windows/compat: native module/path/wait boundary
#else
#include <dlfcn.h>
#endif
#include <pthread.h>
#include <nimbus/aurora_recomp/retail_gx_frontend.hpp>
#include "gfx/depth_peek.hpp"
#include "gfx/gpu_decode.hpp"
#include "gfx/gxcore_draw.hpp"
#include "gfx/ai_upscale.hpp"
#include "gfx/pipeline_cache.hpp"
#include "gfx/png_io.hpp"
#include "gfx/plane_capture.hpp"
#include "window.hpp"
#include <SDL3/SDL_surface.h>
#include <SDL3/SDL_video.h>
#include <SDL3/SDL_init.h>   // 2.2 LOCALPLAY: SDL_InitSubSystem for the split-window size
#include <condition_variable>
#include <thread>
#include <deque>
#include "gfx/xfb_present.hpp"
#include "compat/vi/vi_internal.hpp"
#include <nimbus/gxcore/gp_state_dump.hpp>
#include <aurora/aurora.h>
#include <aurora/event.h>
#include <aurora/gfx.h>
#include <atomic>
#if !defined(_WIN32)
#include <linux/futex.h>
#include <sys/syscall.h>
#include <sys/mman.h>
#include <unistd.h>
#endif
#include <SDL3/SDL_atomic.h>
#include <algorithm>
#include <map>
#include <set>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <fstream>
#include <sstream>
#include <variant>
#include <optional>
#include <cmath>
#include <imgui.h>
#include "live_io.h"
#include "performance_hud.hpp"
#include "session_diagnostics.hpp"
#include <xxhash.h>
#include <mutex>
#if !defined(_WIN32)
#include <sys/utsname.h>
#endif
#include "settings_menu.hpp"
#include "providence_loading.hpp"
#include "decode_select.hpp"
#include <aurora/compat/controller.h>
#include <SDL3/SDL_keyboard.h>
#include <SDL3/SDL_gamepad.h>
#if !defined(_WIN32)
static void nimbus_host_wake32(uint32_t* p) { syscall(SYS_futex,p,FUTEX_WAKE_PRIVATE,1,nullptr,nullptr,0); }
static void nimbus_host_wait32(uint32_t* p,uint32_t value,const timespec* ts) { syscall(SYS_futex,p,FUTEX_WAIT_PRIVATE,value,ts,nullptr,0); }
#endif
static const char* graphics_backend_name(AuroraBackend b) {
 return b==BACKEND_D3D12?"d3d12":b==BACKEND_D3D11?"d3d11":b==BACKEND_OPENGL?"gl":b==BACKEND_OPENGLES?"gles":"vulkan";
}
namespace s=nimbus::sagas;namespace ar=nimbus::aurora_recomp;namespace gc=nimbus::gxcore;
// Pause policy differs by window system.
// on Android the game pauses whenever its window is not the focused one (Home, another app, the notification shade, a dialog or a call over it);
// desktops keep running when another window has the focus, as before.
#if defined(__ANDROID__)
static constexpr bool kPauseOnFocusLost=true;
#else
static constexpr bool kPauseOnFocusLost=false;
#endif
void sagas_audio_set_background(bool on);   // the audio sink below: device paused + queue cleared while the game is in the background
#if defined(__ANDROID__)
// Handle requests from the Android activity (JNI through
// android_main.cpp) and the hook that brings the Nimbus library to the front. 1 = end this game (the launcher's END AND PLAY: the same clean end as
// the menu's QUIT), 2 = Back (the "Leave the game?" question).
static std::atomic<int> g_android_req{0};
static std::atomic<void(*)()> g_android_library{nullptr};
extern "C" __attribute__((visibility("default"))) void sagas_gx_android_end_session(){g_android_req.fetch_or(1,std::memory_order_acq_rel);}
extern "C" __attribute__((visibility("default"))) void sagas_gx_android_back(){g_android_req.fetch_or(2,std::memory_order_acq_rel);}
extern "C" __attribute__((visibility("default"))) void sagas_gx_android_set_library_hook(void(*f)()){g_android_library.store(f,std::memory_order_release);}
#endif
namespace {
struct Copy {gc::EfbCopyCommand command;};
struct Present {std::uint32_t address;};
// A raw console snapshot queued by the host thread; the GX thread resolves it into a scene (agb_capture_scene) so the host thread
// only copies memory. The memory block is shared across spans/frames with the same epoch (the capture adopts it as the scene's block).
struct AgbRawSnapshot {std::shared_ptr<std::vector<uint32_t>> block;std::vector<uint8_t> io;uint64_t memory_epoch=0,tick=0;uint64_t versions[26];bool have_versions=false;uint16_t first=0,count=0;NimbusAgbTileResolver resolver=nullptr;void* user=nullptr;unsigned tier=0;unsigned console=0;};   /* console: 2.2 LOCALPLAY, the GBA LOCAL SHARED-SCREEN VS console (0 = the only / first one) */
struct AgbSceneJob {std::shared_ptr<s::AgbGpuScene> scene;std::shared_ptr<AgbRawSnapshot> raw;};
struct StyleReset {}; // ordered with draw/copy work; never handled on the host callback thread
using Job=std::variant<s::PreparedDraw,Copy,Present,StyleReset,AgbSceneJob NIMBUS_PSP_JOB_ALT NIMBUS_PS2_JOB_ALT>;
// Time a renderer thread spends waiting for work. Each thread points this at
// its own counter; the HUD derives per-thread load from the counters.
// Statistics counters written by one thread and read by the status writer:
// a relaxed load+store avoids a locked read-modify-write per command.
// Diagnostic counters (LIVE.json) count only with SAGAS_GX_STATS=1: release play skips the per-command stores.
static const bool g_gx_stats=NIMBUS_DEVENV("SAGAS_GX_STATS")&&NIMBUS_DEVENV("SAGAS_GX_STATS")[0]=='1';
template<class T>static inline void bump(std::atomic<T>& a,T n=1){if(g_gx_stats)a.store(a.load(std::memory_order_relaxed)+n,std::memory_order_relaxed);}
// A wait in progress is visible to the sampler (wait_start), so a thread
// blocked for seconds (e.g. while paused) reads as idle, not busy.
struct IdleMeter{std::atomic<std::uint64_t> idle_ns{0},wait_start{0};
 static std::uint64_t now_ns(){return std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());}
 std::uint64_t sample(){std::uint64_t ws=wait_start.load();const std::uint64_t t=now_ns();if(ws&&wait_start.compare_exchange_strong(ws,t))idle_ns+=t-ws;return idle_ns.load();}};
// The waiting thread passes its own meter (nullptr: a thread nobody samples, e.g. the planner worker).
struct IdleScope{IdleMeter* m;explicit IdleScope(IdleMeter* meter):m(meter){if(m)m->wait_start=IdleMeter::now_ns();}
 ~IdleScope(){if(!m)return;const std::uint64_t ws=m->wait_start.exchange(0);if(ws){const std::uint64_t t=IdleMeter::now_ns();if(t>ws)m->idle_ns+=t-ws;}}};
#if defined(__ANDROID__)&&!defined(NIMBUS_FINAL_RELEASE)
// 2.2 MENU (d50 device slot, 2026-11-16): the background-wake timing probe. While the game is away the render loop wakes about 20 times a
// second; under the notification shade each wake cost ~3.6 ms of CPU against 0.2 ms at Home (RP5, Supersonic Warriors, d50). Per wake it takes
// the loop thread's own CPU time spent in the event pump (aurora_update), in handling the events the pump returned, and in the rest of the poll
// block, and the thread's whole CPU time over the line's span. One "[bg-probe]" line a second while away (every 10 s after the first 30 lines),
// one when the game is back. Dev and test renderers only, and only with SAGAS_BG_PROBE=1 (the master dev build sets it); a final release
// renderer has none of it (NIMBUS_FINAL_RELEASE).
struct BgProbe{
 bool on=[]{const char* v=NIMBUS_DEVENV("SAGAS_BG_PROBE");return v&&v[0]=='1';}();
 static double cpu_ms(){timespec ts{};clock_gettime(CLOCK_THREAD_CPUTIME_ID,&ts);return double(ts.tv_sec)*1e3+double(ts.tv_nsec)/1e6;}
 double a=0,b=0,c=0,d=0;bool measured=false;   // this wake: thread CPU at the pump's start, after the pump, after its events, after the poll block
 double pump=0,ev=0,rest=0,pump_max=0,ev_max=0,rest_max=0,cpu_at_line=0;unsigned wakes=0,lines=0;bool away=false;
 std::chrono::steady_clock::time_point line_t{};
 void reset(){pump=ev=rest=pump_max=ev_max=rest_max=0;wakes=0;cpu_at_line=cpu_ms();}
 void print(const char* tag){const double dt=std::chrono::duration<double>(std::chrono::steady_clock::now()-line_t).count(),all=cpu_ms()-cpu_at_line;const double w=wakes?double(wakes):1.0;
  std::fprintf(stderr,"[bg-probe] %s %.1f s: %u wakes; CPU per wake (ms): pump %.3f (max %.3f), events %.3f (max %.3f), rest %.3f (max %.3f); loop thread %.1f ms = %.2f %% of a core\n",
   tag,dt,wakes,pump/w,pump_max,ev/w,ev_max,rest/w,rest_max,all,dt>0?all/(dt*10.0):0.0);}
 void wake(){const auto now=std::chrono::steady_clock::now();   // the loop is about to sleep in the background
  if(!away){away=true;line_t=now;lines=0;reset();measured=false;std::fprintf(stderr,"[bg-probe] away: the loop sleeps 50 ms per wake\n");return;}
  if(measured){const double p=b-a,e=c-b,r=d-c;pump+=p;ev+=e;rest+=r;pump_max=std::max(pump_max,p);ev_max=std::max(ev_max,e);rest_max=std::max(rest_max,r);wakes++;measured=false;}
  if(std::chrono::duration<double>(now-line_t).count()>=(lines<30?1.0:10.0)){print("away");line_t=now;lines++;reset();}}
 void back(){if(!away)return;away=false;print("back");}
};
#define NIMBUS_BG_PROBE(x) do{if(bg_probe.on){x;}}while(0)
#else
#define NIMBUS_BG_PROBE(x) do{}while(0)
#endif
#ifdef __ANDROID__
// One first-open per private :game process. Keep completion separate from either
// renderer session: the marker is valid only after both cache namespaces are warm.
static const char* first_open_profile=nullptr;
static std::function<bool(uint64_t)> finish_profile;
#endif
struct Live:s::NativePlanSink {
 std::atomic<unsigned> agb_tier{0};std::atomic<uint64_t> agb_capture_ns{0},agb_capture_spans{0}; /* GX-thread capture cost (per-second profile line) */std::shared_ptr<std::vector<uint32_t>> agb_raw_block;uint64_t agb_raw_epoch=0; /* host thread: the last copied memory block by epoch */std::unique_ptr<s::AgbSceneCaptureCache> agb_capture_cache;s::AgbCompositor agb_compositor;bool agb_active=false;/* 2.2 LOCALPLAY (GBA side by side): console 2 of a LOCAL SHARED-SCREEN VS session, its own capture cache, memory block and compositor; the picture is both consoles side by side */std::unique_ptr<s::AgbSceneCaptureCache> agb2_capture_cache;std::shared_ptr<std::vector<uint32_t>> agb2_raw_block;uint64_t agb2_raw_epoch=0;std::unique_ptr<s::AgbCompositor> agb2_compositor;bool agb2_active=false;std::uint64_t agb2_revision=0;std::shared_ptr<s::AgbGpuScene> agb2_pending;std::vector<std::shared_ptr<s::AgbGpuScene>> agb2_spans;aurora::webgpu::TextureWithSampler agb2_last,agb_sbs;std::uint64_t agb_revision=0,agb_presented_revision=0;std::shared_ptr<s::AgbGpuScene> agb_pending;std::vector<std::shared_ptr<s::AgbGpuScene>> agb_spans;NIMBUS_PSP_LIVE_MEMBERS NIMBUS_PS2_LIVE_MEMBERS
 std::atomic<std::uint32_t> gc_rumble_want[4]{};
 std::atomic<bool> gc_rumble_pulse[4]{};
 std::uint32_t gc_rumble_sent[4]={0,0,0,0};
 std::uint32_t gc_rumble_strength[4]={100,100,100,100};
 bool gc_rumble_dev[4]={false,false,false,false};
 int gc_rumble_backend[4]={0,0,0,0};
 std::chrono::steady_clock::time_point gc_rumble_at[4]{};
 std::chrono::steady_clock::time_point gc_rumble_started[4]{};
 void gc_rumble_tick(bool force_stop=false){
  const bool enabled=!force_stop&&!menu.open&&!controls.paused&&s::g_rumble_enabled.load(std::memory_order_relaxed)!=0;
  const std::uint32_t strength=enabled?std::uint32_t(std::clamp(s::g_rumble_strength.load(std::memory_order_relaxed),0,100)):0u;
  const bool force_dev=s::g_rumble_device.load(std::memory_order_relaxed)!=0;
  const auto now=std::chrono::steady_clock::now();
  for(std::uint32_t port=0;port<4;++port){
   const std::uint32_t raw=gc_rumble_want[port].load(std::memory_order_relaxed);
   const bool pulsed=gc_rumble_pulse[port].exchange(false,std::memory_order_acq_rel);
   std::uint32_t want=0u;
   if(enabled&&strength>0u){
    if(raw==1u||(pulsed&&gc_rumble_sent[port]!=1u)){want=1u;}
    else if(gc_rumble_sent[port]==1u&&(now-gc_rumble_started[port])<std::chrono::milliseconds(45)){want=1u;}
    else{want=raw;}
   }
   const bool active=(want==1u);
   const auto refresh_ms=(gc_rumble_backend[port]==2)?std::chrono::milliseconds(20000):std::chrono::milliseconds(1000);
   const bool keepalive=active&&(gc_rumble_sent[port]==1u)&&(now-gc_rumble_at[port])>=refresh_ms;
   if(want==gc_rumble_sent[port]&&strength==gc_rumble_strength[port]&&force_dev==gc_rumble_dev[port]&&!keepalive)continue;
   if(active&&gc_rumble_sent[port]!=1u)gc_rumble_started[port]=now;
   gc_rumble_sent[port]=want;gc_rumble_strength[port]=strength;gc_rumble_dev[port]=force_dev;gc_rumble_at[port]=now;
   const int sent=aurora::input::pad_motor_command(port,want,strength,force_dev);
   gc_rumble_backend[port]=active?sent:0;
   static const bool log_rumble=[]{const char* e=std::getenv("NIMBUS_GC_RUMBLE_LOG");return e&&e[0]=='1';}();
   if(log_rumble)std::fprintf(stderr,"[gc-rumble] port %u cmd %u str %u%% dev %d -> %s%s\n",port,want,strength,force_dev?1:0,sent==2?"device":sent==1?"controller":"none",!enabled?" (off/menu/pause)":keepalive?" (keepalive)":pulsed&&raw!=1u?" (pulse-hold)":"");
  }
 }
 std::atomic<std::uint64_t> fast_appends=0,snapshot_ns=0,fifo_draw_commands=0,gpu_submit_ns=0,merged_draws=0,native_direct_draws=0,native_direct_bytes=0,native_owned_bytes=0,native_plan_batches=0,native_plan_merges=0;
 std::optional<s::PreparedDraw> pending_native;
 // GX-thread working state, passed explicitly (no thread_local): the texel cache of captured batches and the
 // matrix snapshot used when a rebatched header is re-armed.
 s::TexelCache texels,decode_texels;s::PlanPool plan_pool;  // plan_pool: GPU thread gives, GX thread takes
 static s::PlanPool* pool_of(Live& l){static const bool on=!(std::getenv("SAGAS_PLAN_POOL")&&std::getenv("SAGAS_PLAN_POOL")[0]=='0');return on?&l.plan_pool:nullptr;}
ar::ConsumedDraw matrix_scratch;  // texels: GX thread; decode_texels: decode thread
 s::BatchSizeHint batch_hint;
 gc::DecodeScratch decode_scratch,gpu_scratch;  // decode thread / GPU thread (PreparedDraw::finish)
 // Set after a direct draw lands in pending_native; any other command clears it.
 // While set, GX state is exactly what the pending plan was built from.
 bool fast_armed=false;std::uint32_t fast_pn_matrix=0;
 // Array bindings for fast appends. Any state command ends the batch and
 // disarms the fast path, so they are rebuilt once per (re)arm, not per draw.
 gc::DrawGeometry fast_geometry{};
 void arm_fast(std::uint32_t pn_matrix){
  fast_pn_matrix=pn_matrix;fast_armed=pending_native.has_value();if(!fast_armed)return;
  const auto& st=frontend.state();fast_geometry=gc::DrawGeometry{};
  for(unsigned a=0;a<16;a++){
   const auto& arr=st.cp.array[a];if(!arr.has_base||!arr.has_stride)continue;
   const std::uint32_t offset=arr.base&0x1fffffffu;if(offset>=ram_size)continue;
   fast_geometry.arrays[a]={ram+offset,ram_size-offset,arr.stride};
  }
  fast_geometry.arrays_stamp=++array_stamp;  // new bindings
 }
 std::uint64_t array_stamp=0;  // DrawGeometry::arrays_stamp of fast_geometry: bumped whenever its arrays change
 std::uint64_t cur_range_key=0;  // DrawGeometry::range_key of the draw being fed (a resident list's draw; else 0)
 bool fast_append(std::uint8_t command,std::uint16_t count,std::span<const std::uint8_t> vertices){
  if(!fast_armed||!pending_native)return false;
  gc::DrawGeometry& g=fast_geometry;
  g.primitive=command&0xf8u;g.vtx_fmt=command&7u;g.vertex_count=count;g.current_pn_matrix=fast_pn_matrix;g.payload=vertices.data();g.payload_size=vertices.size();
  g.range_key=cur_range_key;
  // a display list's draw: its vertex bytes are in guest RAM (the GPU decode may read them in the GPU's copy of it)
  g.payload_phys=(vertices.data()>=ram&&vertices.data()+vertices.size()<=ram+ram_size)?std::uint32_t(vertices.data()-ram):gc::kMirrorNone;
  // Deferred decode reads guest arrays on the GPU thread, so sync commands must
  // wait for it. The native stream decodes on its own GX thread instead and
  // acknowledges syncs immediately, as the hardware would.
  static const bool defer=!(std::getenv("SAGAS_DEFER_DECODE")&&std::string(std::getenv("SAGAS_DEFER_DECODE"))=="0");
  if(defer)return sink.defer_direct_geometry(pending_native->plan(),g,pending_native->deferred_tail(&batch_hint));
  return sink.append_direct_geometry(pending_native->plan(),g);
 }
 // Matrix-palette multi-draw (SAGAS_PALETTE=1; LEADS.md "matrix-palette multi-draw"): a matrix-only rebatch appends
 // the draw to the held batch in a new palette slot instead of starting a new batch. The slot's position rows go to
 // transformmatrices[3*slot..]; the vertex shader picks them by instance_index (firstInstance = slot per sub-draw).
 // Only when transformmatrices is otherwise unused and the draws differ in nothing but their position rows.
 // default on since r44 (mini PC fps 1x +21%/+3.5% mode 2, 5x +16%; exact on both machines); SAGAS_PALETTE=0 = off
 static bool palette_on(){static const bool on=!(std::getenv("SAGAS_PALETTE")&&std::getenv("SAGAS_PALETTE")[0]=='0');return on;}
 std::atomic<std::uint64_t> palette_appends=0,palette_batches=0,palette_batches_pn=0,palette_reject[5]{},palette_reject_ready[8]{},palette_reject_key[3]{};
 gc::VertexShaderConstants palette_tmp{};
 static bool uses_normals(const gc::ShaderKey& k){
  if(k.lit_valid)return true;
  for(unsigned i=0;i<k.num_tex_gens&&i<gc::kMaxTexGens;i++){const auto& t=k.tex_gens[i];if(t.texgentype==1||t.sourcerow==1||t.sourcerow==3||t.sourcerow==4)return true;}
  return false;}
 bool palette_append(std::uint8_t command,std::uint16_t count,std::span<const std::uint8_t> vertices){
  auto& hp=held->plan();const auto& k=hp.pipeline.shader;
  if(const int why=held->palette_why();why){bump(palette_reject_ready[std::min(why,7)]);bump(palette_reject[0]);return false;}
  // dual-tex reads posttransformmatrices (separate; post-matrix writes end the batch: not matrix_only), so it is fine.
  // Per-vertex PNMTXIDX draws use palette mode 2 (a full 64-row XF snapshot per slot, SAGAS_PALETTE_PN=0 turns it off).
  static const bool pn_on=!(std::getenv("SAGAS_PALETTE_PN")&&std::getenv("SAGAS_PALETTE_PN")[0]=='0');
  const bool indexed=k.has_pos_mtx_idx!=0;
  if(k.has_tex_mtx_idx||(indexed&&!pn_on)){bump(palette_reject_key[indexed?0:1]);bump(palette_reject[0]);return false;}
  if(hp.palette_slots>=(indexed?gc::kMatrixPaletteBigSlots:gc::kMatrixPaletteSlots)){bump(palette_reject[1]);return false;}
  ar::ConsumedDraw& scratch=matrix_scratch;frontend.snapshot_matrices(scratch);
  gc::load_matrix_constants(palette_tmp,scratch);gc::load_texgen_matrices(palette_tmp,k,scratch,nullptr);
  // mode 2 carries each slot's normal rows; mode 1 needs them equal when the shader uses normals
  if(!indexed&&uses_normals(k)&&std::memcmp(palette_tmp.posnormalmatrix[3],hp.constants.posnormalmatrix[3],sizeof(float)*12)!=0){bump(palette_reject[2]);return false;}
  const std::size_t tex_rows=std::size_t(std::min<unsigned>(k.num_tex_gens,gc::kMaxTexGens))*3;
  if(tex_rows&&std::memcmp(palette_tmp.texmatrices,hp.constants.texmatrices,sizeof(float)*4*tex_rows)!=0){bump(palette_reject[3]);return false;}
  if(hp.palette_slots==0){  // convert: the held batch's own draws become slot 0
   if(indexed){hp.pipeline.shader.litchan[0].matrix_palette=2;hp.palette_rows.assign(&hp.constants.transformmatrices[0][0],&hp.constants.transformmatrices[0][0]+64*4);
    hp.palette_rows.insert(hp.palette_rows.end(),&hp.constants.posnormalmatrix[3][0],&hp.constants.posnormalmatrix[3][0]+12);hp.palette_rows.resize(std::size_t(gc::kMatrixPaletteRowsPerSlot)*4,0.f);}
   else{hp.pipeline.shader.litchan[0].matrix_palette=1;std::memcpy(hp.constants.transformmatrices[0],hp.constants.posnormalmatrix[0],sizeof(float)*12);}
   hp.palette_slots=1;bump(palette_batches);if(indexed)bump(palette_batches_pn);}
  const std::uint32_t slot=hp.palette_slots++;
  if(indexed){  // the draw's whole XF matrix memory; row 63 is never loaded from XF (load_matrix_constants), as in a rebatch
   std::memcpy(palette_tmp.transformmatrices[63],hp.constants.transformmatrices[63],sizeof(float)*4);
   hp.palette_rows.insert(hp.palette_rows.end(),&palette_tmp.transformmatrices[0][0],&palette_tmp.transformmatrices[0][0]+64*4);
   hp.palette_rows.insert(hp.palette_rows.end(),&palette_tmp.posnormalmatrix[3][0],&palette_tmp.posnormalmatrix[3][0]+12);
   hp.palette_rows.resize(std::size_t(hp.palette_slots)*gc::kMatrixPaletteRowsPerSlot*4,0.f);}
  else std::memcpy(hp.constants.transformmatrices[3*slot],palette_tmp.posnormalmatrix[0],sizeof(float)*12);
  pending_native.emplace(std::move(*held));held.reset();
  arm_fast(held_pn);fast_geometry.palette_slot=slot;
  if(fast_append(command,count,vertices)){bump(palette_appends);fast_geometry.palette_slot=slot;return true;}
  // the draw did not take the fast path: keep the batch (the unused slot is harmless) and let the caller start over
  held.emplace(std::move(*pending_native));pending_native.reset();fast_armed=false;bump(palette_reject[4]);return false;
 }
 // Matrix-only rebatch: 60%+ of batches end only because the game loads a new
 // position/texture matrix between meshes. The batch that follows has the same
 // pipeline, textures, samplers and constants except those matrix rows, so it
 // starts as a header copy of the previous batch with the matrices reloaded,
 // instead of a full draw plan (build_direct_draw + build_draw_plan + capture).
 // Any other state write in between (non-redundant BP/CP, XF registers,
 // lights...) or a different vertex format / PN matrix index takes the full path.
 std::optional<s::PreparedDraw> rebatch;bool rebatch_clean=false;std::uint32_t rebatch_pn=0,rebatch_vtx_fmt=~0u,batch_vtx_fmt=~0u;
 // Lazy rebatch (default; SAGAS_LAZY_REBATCH=0 = the eager header copy above): a batch that ends on a matrix-only
 // command is held back instead of being copied at once. The next draw either rebatches (copies the header now,
 // sends the held batch, starts the copy) or any other command sends the held batch with no copy at all: 41% of
 // the eager 7 KB copies were thrown away because a state write came before the next draw. Nothing else is sent
 // while a batch is held, so the GPU order is unchanged.
 std::optional<s::PreparedDraw> held;std::uint32_t held_pn=0,held_vtx_fmt=~0u;
 // Plan cache (SAGAS_PLAN_CACHE=1): 75% of a frame's full plans repeat the state of an earlier one (the [reuse]
 // census, heavy fight). A full draw whose state - every input its plan takes but its own geometry and the matrix
 // rows a rebatch reloads - equals a cached batch's starts from that batch's header copy with the matrices reloaded,
 // as a rebatch does, instead of a new snapshot, plan and capture. The hash only picks the candidate: the key bytes
 // are compared whole (palette bytes included). Entries last until the next present, EFB copy or stream reset.
 // Measured (v2p, 2026-10-25): exact (gate, train-rec2, heavy fight, all effects; with CPU decode even the plan
 // digest is unchanged) at 70% hits, but the GX thread costs 14% MORE per frame: the key (~4.5 KB copied + hashed
 // per full draw, 12.8%) and the hit's 7 KB header copy into a cold pooled plan (9.2%) outweigh the 23% of full-draw
 // cost saved. Off by default until batches stop carrying a whole DrawPlan each (shared plan header). Headers keep their textures deferred, so every batch made from one still
 // captures and checks its texels on the decode thread.
 static bool plan_cache_on(){static const bool on=std::getenv("SAGAS_PLAN_CACHE")&&std::getenv("SAGAS_PLAN_CACHE")[0]=='1';return on;}
 struct PlanCacheEntry{std::uint64_t hash=0;std::uint32_t tag=0;std::vector<std::uint8_t> key;std::optional<s::PreparedDraw> header;};
 static constexpr std::size_t kPlanCacheEntries=96;
 std::vector<PlanCacheEntry> plan_cache;std::size_t plan_cache_used=0;
 std::vector<std::uint8_t> plan_key;std::uint64_t plan_key_hash=0;std::uint32_t plan_key_tag=0;bool plan_key_ready=false,opened_by_full=false;
 std::uint64_t plan_cache_hits=0,plan_cache_misses=0,plan_cache_inserts=0;
 void plan_cache_clear(){for(std::size_t i=0;i<plan_cache_used;i++)plan_cache[i].header.reset();plan_cache_used=0;}
 std::chrono::steady_clock::time_point plan_cache_t=std::chrono::steady_clock::now();
 void plan_cache_frame(){
  if(plan_cache_used&&plan_cache_why_on())why_clears[2]++;
  plan_cache_clear();
  if(!plan_cache_on())return;
  const auto now=std::chrono::steady_clock::now();
  if(now-plan_cache_t>=std::chrono::seconds(1)){
   std::fprintf(stderr,"[plan-cache] 1s: %llu hits, %llu misses, %llu inserts\n",(unsigned long long)plan_cache_hits,(unsigned long long)plan_cache_misses,(unsigned long long)plan_cache_inserts);
   if(plan_cache_why_on()){std::string t;for(auto& [k,v]:why_tally){t+=" "+k+"="+std::to_string(v)+";";}
    std::fprintf(stderr,"[plan-cache] why: clears copy=%llu tex=%llu present=%llu reset=%llu; closest entry differs in:%s\n",(unsigned long long)why_clears[0],(unsigned long long)why_clears[1],(unsigned long long)why_clears[2],(unsigned long long)why_clears[3],t.c_str());
    why_tally.clear();for(auto& c:why_clears)c=0;}
   plan_cache_hits=plan_cache_misses=plan_cache_inserts=0;plan_cache_t=now;}
 }
 // SAGAS_PLAN_CACHE_WHY=1 (diagnostic): on a miss, the cached entry closest to the key (fewest differing parts)
 // and which parts differ, tallied and printed with the [plan-cache] line. Parts: BP regs by 16-register block,
 // the rest by field.
 static bool plan_cache_why_on(){static const bool on=NIMBUS_DEVENV("SAGAS_PLAN_CACHE_WHY")&&NIMBUS_DEVENV("SAGAS_PLAN_CACHE_WHY")[0]=='1';return on;}
 std::map<std::string,std::uint64_t> why_tally;std::uint64_t why_clears[4]{};  // clears: copy, texture/TLUT, present, reset
 std::vector<std::pair<std::size_t,std::string>> why_parts;  // [offset, name) of each key part
 void plan_key_why(std::size_t total){
  if(!why_parts.empty())return;
  // layout of append_state_bytes + append_plan_key + build_plan_key
  std::size_t o=0;auto part=[&](std::size_t n,std::string name){why_parts.push_back({o,name});o+=n;};
  for(unsigned b=0;b<16;b++){char nm[24];std::snprintf(nm,sizeof nm,"bp %02x-%02x",b*16,b*16+15);part(64,nm);}
  for(unsigned b=0;b<16;b++){char nm[24];std::snprintf(nm,sizeof nm,"bpvalid %02x-%02x",b*16,b*16+15);part(16,nm);}
  part(64,"tev colours");part(64,"konst colours");part(8,"vcd");part(3,"vcd/zfreeze flags");part(96,"vat");part(8,"vat valid");
  part(36,"cached nbt");part(16,"zslope");part(8,"cull/arrays");part(80,"texture");part(8*80,"texmaps");
  part(36,"xf flags/pn/fmt");part(24,"viewport");part(24,"projection");part(512,"lights");part(16,"light mask");part(36,"chan regs");
  part(256,"xf regs");part(8,"xf reg mask");part(1024,"post matrices");part(64,"post mask");
  if(o!=total){std::fprintf(stderr,"[plan-cache] why: key layout %zu != %zu bytes, diagnostic off\n",o,total);why_parts.clear();why_parts.push_back({0,"?"});return;}
  why_parts.push_back({o,"palettes"});
 }
 void plan_cache_why_miss(){
  if(why_parts.size()<2)return;
  int best=-1;std::size_t best_diff=SIZE_MAX;std::vector<int> diff,best_set;
  for(std::size_t i=0;i<plan_cache_used;i++){
   const auto& e=plan_cache[i];if(e.tag!=plan_key_tag)continue;
   diff.clear();
   for(std::size_t j=0;j<why_parts.size();j++){const std::size_t a=why_parts[j].first;
    if(j+1==why_parts.size()){if(e.key.size()!=plan_key.size()||std::memcmp(e.key.data()+a,plan_key.data()+a,plan_key.size()-a)!=0)diff.push_back(int(j));continue;}
    const std::size_t b=why_parts[j+1].first;
    if(e.key.size()<b||std::memcmp(e.key.data()+a,plan_key.data()+a,b-a)!=0)diff.push_back(int(j));}
   if(diff.size()<best_diff){best_diff=diff.size();best=int(i);best_set=diff;}
  }
  if(best<0){why_tally["(no entry with the same format / PN)"]++;return;}
  if(best_diff>3){why_tally["(4+ parts differ)"]++;return;}
  for(int j:best_set)why_tally[why_parts[std::size_t(j)].second]++;
 }
 void build_plan_key(std::uint8_t opcode){
  auto& k=plan_key;k.clear();
  sink.append_plan_key(k);
  const auto& st=frontend.state();
  const auto put=[&](const void* d,std::size_t n){const auto* b=static_cast<const std::uint8_t*>(d);k.insert(k.end(),b,b+n);};
  const std::uint32_t w[9]={st.xf.has_viewport,st.xf.has_projection,st.xf.projection_kind,st.xf.chan_written,st.xf.has_dualtex,st.xf.dualtex,
                            st.cp.pn_matrix,st.cp.matidx_a,std::uint32_t(opcode&7u)};
  put(w,sizeof w);put(st.xf.viewport,sizeof st.xf.viewport);put(st.xf.projection,sizeof st.xf.projection);
  put(st.xf.light,sizeof st.xf.light);put(st.xf.light_written,sizeof st.xf.light_written);put(st.xf.chan,sizeof st.xf.chan);
  put(st.xf.regs,sizeof st.xf.regs);put(&st.xf.regs_written,sizeof st.xf.regs_written);
  put(st.xf.post,sizeof st.xf.post);put(st.xf.post_written,sizeof st.xf.post_written);
  if(plan_cache_why_on())plan_key_why(k.size());
  sink.append_palette_key(k);  // variable length, last
  plan_key_tag=(std::uint32_t(opcode)&7u)|(st.cp.pn_matrix<<3);
  plan_key_hash=XXH3_64bits(k.data(),k.size());
 }
 // A full direct draw from a cached batch: -1 = none cached (the key is kept for plan_cache_remember), else feed's
 // result.
 int plan_cache_draw(std::uint8_t op,std::uint16_t count,std::span<const std::uint8_t> verts){
  const std::uint32_t n=3u+std::uint32_t(verts.size());const std::uint32_t prim=op&0xf8u;
  if(prim==0xA8u||prim==0xB0u||prim==0xB8u||pending_native||held)return -1;  // lines / points (CPU expansion); an open batch the full plan may join
  build_plan_key(op);plan_key_ready=true;
  for(std::size_t i=0;i<plan_cache_used;i++){
   auto& e=plan_cache[i];
   if(e.hash!=plan_key_hash||e.tag!=plan_key_tag||!e.header||e.key!=plan_key)continue;
   std::optional<s::PreparedDraw> copy=e.header->header_copy(pool_of(*this));
   if(!copy)break;
   pending_native.emplace(std::move(*copy));
   ar::ConsumedDraw& scratch=matrix_scratch;frontend.snapshot_matrices(scratch);
   auto& plan=pending_native->plan();gc::load_matrix_constants(plan.constants,scratch);gc::load_texgen_matrices(plan.constants,plan.pipeline.shader,scratch,nullptr);
   const auto& st=frontend.state();
   arm_fast(st.cp.pn_matrix);
   if(fast_append(op,count,verts)){
    // the widescreen vote the full plan casts (plan.cpp), from the same projection and viewport
    if(st.xf.projection_kind==0u&&st.xf.has_viewport){static const float none[6]{};gc::vote_widescreen(st.xf.has_projection?st.xf.projection:none,st.xf.viewport);}
    plan_key_ready=false;plan_cache_hits++;bump(native_direct_draws);bump(native_direct_bytes,std::uint64_t(n));batch_vtx_fmt=op&7u;return failed?0:1;}
   pending_native.reset();fast_armed=false;break;
  }
  plan_cache_misses++;if(plan_cache_why_on())plan_cache_why_miss();return -1;
 }
 // After a full direct draw that opened a batch: its header goes in the cache under the key worked out before it.
 void plan_cache_remember(){
  plan_key_ready=false;
  if(!opened_by_full||!pending_native||plan_cache_used>=kPlanCacheEntries)return;
  std::optional<s::PreparedDraw> copy=pending_native->header_copy(pool_of(*this));
  if(!copy)return;
  if(plan_cache.size()<=plan_cache_used)plan_cache.emplace_back();
  auto& e=plan_cache[plan_cache_used++];e.hash=plan_key_hash;e.tag=plan_key_tag;e.key.assign(plan_key.begin(),plan_key.end());e.header=std::move(copy);
  plan_cache_inserts++;
 }
 static bool lazy_rebatch(){static const bool on=!(std::getenv("SAGAS_LAZY_REBATCH")&&std::string(std::getenv("SAGAS_LAZY_REBATCH"))=="0");return on;}
 bool push_held(){if(!held)return true;auto owned=std::move(*held);held.reset();if(!push(std::move(owned),&gx_idle_ns))return false;bump(native_plan_batches);return true;}
 std::atomic<std::uint64_t> rebatched=0,rebatch_dirty[6]{},rebatch_try[4]{},rebatch_dirty_bp[256]{},rebatch_dirty_cp[256]{};
 std::string top_regs(){std::uint64_t bp[256],cp[256];for(unsigned i=0;i<256;i++){bp[i]=rebatch_dirty_bp[i];cp[i]=rebatch_dirty_cp[i];}
  std::string o=",\"rebatch_dirty_regs\":\"";for(int k=0;k<16;k++){unsigned b=0,c=0;for(unsigned i=0;i<256;i++){if(bp[i]>bp[b])b=i;if(cp[i]>cp[c])c=i;}
  char t[48];if(bp[b]>=cp[c]&&bp[b]){std::snprintf(t,sizeof t,"bp%02x:%llu ",b,(unsigned long long)bp[b]);o+=t;bp[b]=0;}
  else if(cp[c]){std::snprintf(t,sizeof t,"cp%02x:%llu ",c,(unsigned long long)cp[c]);o+=t;cp[c]=0;}}
  return o+"\"";}
 static bool matrix_only(const std::uint8_t* p,std::uint32_t n){
  // XF position/texture matrix memory 0x000-0x0FF and normal matrices 0x400-0x45F
  // (both reloaded by load_matrix_constants), written directly or by the
  // indexed loads (0x20 position, 0x28 normal, 0x30 texture).
  auto inside=[](std::uint32_t a,std::uint32_t c){return a+c<=0x100u||(a>=0x400u&&a+c<=0x460u);};
  if(n>=9&&p[0]==0x10){const std::uint32_t h=be32(p+1);return inside(h&0xffffu,((h>>16)&0xffffu)+1u);}
  if(n==5&&(p[0]==0x20||p[0]==0x28||p[0]==0x30)){const std::uint32_t v=be32(p+1);return inside(v&0xfffu,((v>>12)&0xfu)+1u);}
  return false;
 }
 // keep_header: the flushing command is matrix-only, so the next draw may reuse this batch's header (rebatch).
 // Any other flush (draw, token, copy, present, other BP/CP/XF) would discard the 7 KB header copy at once.
 bool flush_native(bool keep_header=false){fast_armed=false;
  static const bool rb=!(std::getenv("SAGAS_REBATCH")&&std::string(std::getenv("SAGAS_REBATCH"))=="0");
  if(!pending_native){if(keep_header)return true;if(held)bump(rebatch_try[0]);return push_held();}  // a held batch waits only for the next draw
  if(rb&&lazy_rebatch()){
   if(!push_held())return false;  // (a batch is open, so none is held; kept for safety)
   pending_native->teach(batch_hint);
   if(keep_header){held.emplace(std::move(*pending_native));pending_native.reset();held_pn=fast_pn_matrix;held_vtx_fmt=batch_vtx_fmt;return true;}
   auto owned=std::move(*pending_native);pending_native.reset();if(!push(std::move(owned),&gx_idle_ns))return false;bump(native_plan_batches);return true;}
  if(!keep_header){rebatch.reset();rebatch_clean=false;}
  else if(rb){rebatch=pending_native->header_copy(pool_of(*this));rebatch_pn=fast_pn_matrix;rebatch_vtx_fmt=batch_vtx_fmt;rebatch_clean=rebatch.has_value();}pending_native->teach(batch_hint);auto owned=std::move(*pending_native);pending_native.reset();if(!push(std::move(owned),&gx_idle_ns))return false;bump(native_plan_batches);return true;}
 std::atomic<SagasLiveInput> input_callback=nullptr;NIMBUS_PSP_LIVE_INPUT_MEMBERS
 std::atomic<SagasHotkeyCallback> hotkey_cb=nullptr;void* hotkey_user=nullptr;
 unsigned internal_scale=1;std::uint32_t last_present_addr=0;std::chrono::steady_clock::time_point last_present{};
 SagasControls controls{1.0,0,0,0,{0}};s::SettingsMenu menu;
 bool visual_game_ready=false;bool cel_spares_alpha_obj=false;  // BDBE70: alpha-blended sprites (the floor shadows under the fighters) are not cel-banded or inked
 void configure_game_visuals(){
  if(visual_game_ready || !ram || ram_size<6)return;
  /* PLUMB 1.7: PSP ids are 9 chars ("ULUS10537" / "ULUS10234" share the first 6, "ULUS10"); compare the full id for them. Every other id (the five older games: GD7E70, GZ3E70, GZEE70, AZJE70, BDBE70) keeps the 6-byte read. */
  // 2.0 GS B0: 9 characters for the PSP rows of the exact id table (input_map.hpp), not for every "ULUS" id: Ridge Racer 2 is UCES00422.
  const std::size_t idn=(ram_size>=9&&(nimbus::sagas::input::game_flags(std::string(reinterpret_cast<const char*>(ram),9).c_str())&nimbus::sagas::input::kGamePsp))?9u:6u;
  const std::string_view game(reinterpret_cast<const char*>(ram),idn);
  if(!std::all_of(game.begin(),game.end(),[](unsigned char c){return (c>='A'&&c<='Z')||(c>='0'&&c<='9');}))return;
  const bool native=s::game_has_native_cel(game);
  menu.native_cel.store(native,std::memory_order_relaxed);
  const bool host_cel=s::game_has_host_cel(game);
  menu.host_cel.store(host_cel,std::memory_order_relaxed);
  cel_spares_alpha_obj=(game=="BDBE70");
  // No cel_level seed here: this runs before SettingsMenu::init loads settings.ini, so a
  // materialized value could not see the legacy "cel" key and would survive the merge.
  // Readers resolve the level dynamically (SettingsMenu::cel_level) until the user picks one.
  if(host_cel&&!menu.settings.values.contains("agb_scale"))menu.settings.set("agb_scale",3);
  gc::set_added_cel_allowed(!native&&!host_cel);
  visual_game_ready=true;
  std::fprintf(stderr,"[visual-game] %.*s added cel %s; original game shading preserved\n",(int)idn,game.data(),native?"disabled":"available");
 }
 // SAGAS_BENCH_CTL=FILE selects a control file polled on the present thread, where
 // the settings menu runs; every NEW line is one command: "scale N" (the menu's Internal resolution item, same path),
 // "load PATH" (the menu's load request: the host loads that state), "mark TEXT" (a "[bench] mark TEXT" line in the
 // log, so one continuous run can be sliced into measurement windows). Off without the variable.
 std::string bench_ctl_path;std::streamoff bench_ctl_off=0;unsigned bench_ctl_tick=0;int bench_ctl_state=-1;
 void bench_ctl_poll(){
  if(bench_ctl_state<0){const char* e=NIMBUS_DEVENV("SAGAS_BENCH_CTL");bench_ctl_path=e?e:"";bench_ctl_state=bench_ctl_path.empty()?0:1;
   if(bench_ctl_state)std::fprintf(stderr,"[bench] ctl %s\n",bench_ctl_path.c_str());}
  if(!bench_ctl_state||(++bench_ctl_tick&15u)!=0u)return;
  std::ifstream f(bench_ctl_path,std::ios::binary);
  if(!f){if(bench_ctl_state!=2){bench_ctl_state=2;std::fprintf(stderr,"[bench] ctl cannot open %s\n",bench_ctl_path.c_str());}return;}
  bench_ctl_state=1;
  f.seekg(0,std::ios::end);const std::streamoff size=f.tellg();if(size<=bench_ctl_off)return;
  f.seekg(bench_ctl_off);std::string rest(size_t(size-bench_ctl_off),'\0');f.read(&rest[0],std::streamsize(rest.size()));
  size_t pos=0;
  for(;;){const size_t nl=rest.find('\n',pos);if(nl==std::string::npos)break;   // only whole lines; a partial tail waits
   std::string line=rest.substr(pos,nl-pos);pos=nl+1;
   std::istringstream ls(line);std::string cmd;ls>>cmd;
   if(cmd=="scale"){unsigned k=1;ls>>k;menu.set_scale(k);std::fprintf(stderr,"[bench] scale %u\n",k);}
   else if(cmd=="load"){std::string q;std::getline(ls,q);const size_t b=q.find_first_not_of(' ');q=b==std::string::npos?std::string():q.substr(b);
    std::snprintf(controls.load_path,sizeof controls.load_path,"%s",q.c_str());controls.load_request=1;std::fprintf(stderr,"[bench] load %s\n",q.c_str());}
   else if(cmd=="fx"){std::string kind;float x=0.5f,y=0.5f,power=0.5f;ls>>kind>>x>>y>>power;
    aurora::gfx::gxcore::style_event(kind=="impact",x,y,power);std::fprintf(stderr,"[visual] scripted %s accent\n",kind.c_str());}
   else if(cmd=="mark"){std::string t;std::getline(ls,t);std::fprintf(stderr,"[bench] mark%s\n",t.c_str());}
   else if(!cmd.empty())std::fprintf(stderr,"[bench] unknown command: %s\n",line.c_str());
  }
  bench_ctl_off+=std::streamoff(pos);
 }
 std::atomic<std::uint64_t> core_frame_count=0;std::uint64_t sample_core_frames=0;double core_fps=0;
 s::PerformanceHud hud;std::atomic<double> max_speed=0;
 IdleMeter gx_idle_ns,decode_idle_ns,gpu_idle_ns;double load_gx_thread=0,load_decode=0;  // the two halves of load_gx (LIVE.json)
 std::uint64_t sample_gx_idle=0,sample_decode_idle=0,sample_gpu_idle=0;double load_gx=-1,load_gpu=-1;
 std::atomic<double> host_cpu_busy{-1},host_gpu_wait{-1};  // CPU thread's own busy share, and how long it blocked on the GPU
 std::atomic<double> game_fps=0,game_vps=0,game_speed=-1;
 // HUD fps = game frames per second, game-agnostic, no fallback: a present counts its own buffer's new display
 // copies (shown_frames.hpp). Every new picture on screen arrives through exactly one EFB->XFB copy to the buffer
 // being shown. Single-buffer games never flip the XFB address (Sagas 00664aa0, Budokai 2 00674fc0), and Sagas makes
 // extra display copies to buffers that are never shown (~1.4x high when every present with any new copy counted),
 // so neither flips nor any-copy counts. Tokens cannot do it either (Budokai 2 emits several per frame with a
 // constant value). Interpolation is safe: its in-between pictures issue no copies of their own.
 std::uint64_t presented_xfb=0;std::atomic<std::uint64_t> draw_done_frames=0;std::uint64_t sample_done=0;double done_fps=0;
 std::atomic<std::uint64_t> xfb_flips=0;std::uint64_t sample_flips=0;
 s::ShownFrameCounter shown_frames;  // GPU thread only, like xfb_frames/presented_xfb above
 std::uint64_t game_frames=0,sample_game=0;double shown_fps=0;
 double present_hz=0,xfb_fps=0,interp_fps=0;std::uint64_t sample_ip=0;std::uint64_t sample_frames=0,sample_xfb=0,xfb_frames=0;
 std::chrono::steady_clock::time_point sample_time=std::chrono::steady_clock::now();
 bool hud_enabled=!(NIMBUS_DEVENV("SAGAS_GX_HUD")&&std::string(NIMBUS_DEVENV("SAGAS_GX_HUD"))=="0");
 void overlay(){
  diag_frame();
  menu.state_status_tick();   // 2.2 MENU B19: a served save-state request's status line as a toast
  gc::set_stylize_suppressed(menu.classic_look());
  gc::set_stylize(menu.cel_shading()?1:0,menu.anime_fx()?1:0);  // F1 > Video (NIMBUS_CEL/NIMBUS_AFX override)
  aurora::gfx::gxcore::set_anime_accents(menu.anime_lines(),menu.anime_impact(),menu.anime_flash_cap());
  aurora::gfx::gxcore::set_lighting_fx(menu.lfx_shadows(),menu.lfx_kilight());  // F1 > Video > Lighting (NIMBUS_LFX_* override)
  aurora::gfx::gxcore::set_world_fx(menu.wfx_group(),menu.wfx_features(),menu.wfx_clouds());  // F1 > Video > World FX (NIMBUS_WFX* override)
  const auto now=std::chrono::steady_clock::now();
  const double elapsed=std::chrono::duration<double>(now-sample_time).count();
  if(elapsed>=0.5){present_hz=double(frames.load()-sample_frames)/elapsed;xfb_fps=double(xfb_frames-sample_xfb)/elapsed;const auto count=core_frame_count.load();core_fps=count>=sample_core_frames?double(count-sample_core_frames)/elapsed:0;sample_core_frames=count;sample_xfb=xfb_frames;{const auto done=draw_done_frames.load();{const auto fl=xfb_flips.load();const double flip_fps=double(fl-sample_flips)/elapsed;sample_flips=fl;done_fps=flip_fps>0?flip_fps:double(done-sample_done)/elapsed;}sample_done=done;}sample_frames=frames.load();shown_fps=double(game_frames-sample_game)/elapsed;sample_game=game_frames;sample_time=now;
   interp_fps=double(ip_pictures-sample_ip)/elapsed;sample_ip=ip_pictures;
   const double wall=elapsed*1e9;
   auto busy=[&](IdleMeter& idle,std::uint64_t& last){const auto v=idle.sample();const double b=1.0-double(v-last)/wall;last=v;return std::clamp(b,0.0,1.0);};
   const double gx=busy(gx_idle_ns,sample_gx_idle),dec=busy(decode_idle_ns,sample_decode_idle);
   load_gx=stream_started?std::max(gx,dec):dec;load_gx_thread=gx;load_decode=dec;load_gpu=busy(gpu_idle_ns,sample_gpu_idle);
   const double gpu_blocked=host_gpu_wait.load();if(gpu_blocked>=0)load_gpu=std::max(load_gpu,gpu_blocked);
#if defined(__ANDROID__)
   {static const bool load_log=NIMBUS_DEVENV("NIMBUS_LOAD_LOG")&&NIMBUS_DEVENV("NIMBUS_LOAD_LOG")[0]=='1';if(load_log)std::fprintf(stderr,"[load] gx=%.3f decode=%.3f gpu=%.3f\n",gx,dec,load_gpu);}
#endif
   decode_auto_step();
   ip_pace_sample(metrics().fps,load_gpu);
   menu.bench.sample(metrics(),menu.open);}
  // F3 hides the overlay only; the menu and its messages still draw.
  if(hud_enabled && !menu.open && (hud.quick_fps || hud.has_rows())
#if defined(__ANDROID__)
   &&!touch.edit
#endif
  ){hud.load_settings(output+"/user");hud.game_id=menu.game_id_text();hud.game_aspect=menu.content_aspect.load(std::memory_order_relaxed);hud.picture_aspect=(local2_side_by_side()||s::local2_player())?hud.game_aspect:0.f;/* 2.2 LOCALPLAY: only a two-console session (one picture of both, or the two PSP windows) moves the card */hud.draw(metrics());}
#if defined(__ANDROID__)
  menu.touch_scroll=touch.scroll;menu.touch_x=touch.touchx;menu.touch_y=touch.touchy;menu.touch_cancel=touch.cancelClick;touch.scroll=0;touch.cancelClick=false;
#endif
  if(menu.multiplayer_now()&&!fast_forward&&controls.speed!=1.0)controls.speed=1.0;   // 100 % in multiplayer (a saved single-player speed never carries into a session)
  bench_ctl_poll();menu.update_aspect();NIMBUS_PSP_TEXT_MENU_SYNC menu.draw(metrics());NIMBUS_PSP_TEXT_MENU_SYNC update_pause();
#if defined(__ANDROID__)
  { static const bool touch_draw=!(std::getenv("NIMBUS_TOUCH_DRAW")&&std::getenv("NIMBUS_TOUCH_DRAW")[0]=='0'); if(touch_draw)touch.draw(menu.open); }   // NIMBUS_TOUCH_DRAW=0: perf A/B (controller play)
  if(!touch.edit)
#endif
  s::draw_connection_notice(nimbus_connection_notice(menu.netplay.active(),menu.netplay.last.state,controls.paused));
 }
 // The host reports the game CPU thread's headroom; the renderer threads'
 // loads give theirs. The maximum speed is the slowest stage's.
 s::HudMetrics metrics(){
  s::HudMetrics m;m.fps=shown_fps;m.target_fps=menu.hud_target_fps();m.vi_rate=present_hz;
  const double rate=game_speed.load();
  m.speed_reported=rate>=0;m.speed=std::max(0.0,rate);
  {const double hfps=game_fps.load();if(!fast_forward&&controls.speed==1.0&&m.speed>0.0&&m.speed<0.85&&hfps>0.0&&m.fps>hfps*1.25)m.fps=hfps;}
  if(NpStats ns;np_stats.take(ns))menu.netplay.note(ns);   // one relaxed load per frame when nothing arrived
  if(menu.netplay.active()){m.np_active=true;const NpStats& L=menu.netplay.last;m.np_ping=L.ping_ms;m.np_p95=L.ping_p95_ms;m.np_delay=L.delay_fields;
    m.np_via[0]=0;if(!std::strcmp(L.path,"relay")){if(L.relay_ms>=0)std::snprintf(m.np_via,sizeof m.np_via,"via %s %.0f ms",L.relay_name[0]?L.relay_name:"relay",L.relay_ms);else std::snprintf(m.np_via,sizeof m.np_via,"via %s",L.relay_name[0]?L.relay_name:"relay");}
    else if(!std::strcmp(L.path,"direct")||!std::strcmp(L.path,"punched")){if(L.relay_name[0])std::snprintf(m.np_via,sizeof m.np_via,"%s (direct)",L.relay_name);else std::snprintf(m.np_via,sizeof m.np_via,"direct");}   /* every game names the server city, also once the connection has gone direct */
    if(L.slot_count>2){char t[8];std::snprintf(t,sizeof t,"  %dP",L.slot_count);std::strncat(m.np_via,t,sizeof m.np_via-std::strlen(m.np_via)-1);}}   // HUD: path / relay city / seats (NpStats v4)
  const double cpu_busy=host_cpu_busy.load();const double cpu_max=max_speed.load();
  m.load_cpu=cpu_busy>=0?std::clamp(cpu_busy,0.0,1.0):(cpu_max>0&&m.speed>0?std::min(1.0,m.speed/cpu_max):-1);m.load_gx=load_gx;m.load_gpu=load_gpu;
  double best=cpu_max;
  for(const double l:{load_gx,load_gpu})if(l>0.01&&m.speed>0){const double stage=m.speed/l;best=best>0?std::min(best,stage):stage;}
  if((fast_forward||controls.speed==0.0)&&m.speed>0.0)best=m.speed;
  m.max_speed=best;m.paused=controls.paused!=0;m.interp_fps=ip_active?interp_fps:-1;return m;
 }
 // Menu and hotkeys; true when the key was used (not passed to the game).
 bool user_paused=false,fast_forward=false,surface_paused=false;double ff_saved_speed=1.0;
#if defined(__ANDROID__)&&!defined(NIMBUS_FINAL_RELEASE)
 BgProbe bg_probe;   // 2.2 MENU: the background-wake timing probe (dev / test renderers, SAGAS_BG_PROBE=1)
#endif
 std::uint64_t menu_redraws=0,menu_partial_flushes=0;
 // Multiplayer: the menu (F1 / the dragon ball) never pauses a netplay session, only single player; a paused
 // side stalls the others (Tag Team 1v1 crashed when one side paused from the menu). The menu still opens over the running game.
 void update_pause(){menu.key_paused=user_paused;controls.paused=surface_paused||user_paused||(menu.open&&menu.settings.get("pause_in_menu",1)&&!menu.netplay.active())
#if defined(__ANDROID__)
  ||(touch.edit&&!menu.netplay.active())
#endif
  ;}
 void set_fast_forward(bool on){if(on==fast_forward)return;fast_forward=on;if(on){ff_saved_speed=controls.speed;controls.speed=0;}else controls.speed=ff_saved_speed;}
 bool handle_key(const SDL_KeyboardEvent& k){
  const bool down=k.type==SDL_EVENT_KEY_DOWN;
  if(menu.open&&down&&menu.on_key(int(k.scancode)))return true;
  const std::string action=menu.hotkey_action(int(k.scancode));
  if(k.key==SDLK_ESCAPE||action=="menu"){if(down&&!k.repeat){
#if defined(__ANDROID__)
   if(touch.edit){touch.end_edit(false);touch.consume_action();update_pause();menu.show_toast("Touch layout cancelled");return true;}
#endif
   menu.toggle();update_pause();}return true;}
  // Hotkeys other than fast-forward act once, on the press: a held or stuck key (auto-repeat) must not fire them again, and a
  // release must not fire them at all (a repeating F5 used to request a save state every 30 ms).
  if(!action.empty()&&action!="fast_forward"&&(!down||k.repeat))return true;
  if(action=="fast_forward"){if(menu.settings.get("fast_forward_toggle",0)){if(down&&!k.repeat)set_fast_forward(!fast_forward);}else set_fast_forward(down);return true;}
  if(!down)return false;
  if(action=="pause"){user_paused=!user_paused;update_pause();return true;}
#if defined(__ANDROID__)
  if(action=="fullscreen")return true;   /* Android stays full screen */
#endif
  if(action=="fullscreen"){const int f=!menu.settings.get("fullscreen",0);menu.settings.set("fullscreen",f);aurora::window::set_fullscreen(f!=0);return true;}
  if(action=="overlay"){hud.toggle(hud_enabled);return true;}
  if(action=="classic"){menu.toggle_classic();return true;}
  if(k.scancode==SDL_SCANCODE_F9&&!k.repeat){
   namespace ai=aurora::gfx::ai_upscale;
   if(menu.hd_pack_loaded_now()){ai::set_hd_pack_loaded(true);menu.show_toast("AI upscaling is locked off while an HD texture pack is loaded");return true;}
   if(!menu.live_ai_supported()){menu.show_toast("Live AI upscaling is available on GameCube, PSP, and PS2");return true;}
   const ai::AiMode cur=ai::effective_mode();
   ai::AiMode next=ai::AiMode::Off;
   if(cur==ai::AiMode::Off)next=ai::available(ai::AiMode::Scout)?ai::AiMode::Scout:(ai::available(ai::AiMode::Worker)?ai::AiMode::Worker:ai::AiMode::Off);
   else if(cur==ai::AiMode::Scout)next=ai::available(ai::AiMode::Worker)?ai::AiMode::Worker:ai::AiMode::Off;
   else next=ai::AiMode::Off;
   menu.look=s::SettingsMenu::Look::Settings;
   menu.settings.set("ai_mode",int(next));
   ai::set_mode(next);
   menu.flush_ai_caches();
   menu.show_toast(std::string("AI - ")+ai::mode_name(ai::effective_mode()));
   return true;}
  if(action=="texture_pack"){menu.look=s::SettingsMenu::Look::Settings;const bool on=!aurora::gfx::gxcore::texture_pack_enabled();menu.settings.set("texture_pack",on?1:0);aurora::gfx::gxcore::set_texture_pack_enabled(on);menu.show_toast("Textures - "+menu.graphics_summary());return true;}
  if(action=="save_state"||action=="load_state"){   // 2.2 MENU B19 (2026-11-16): a request only where a host answers it, never in a multiplayer session (no stray flags)
   if(!menu.states_work()){menu.show_toast(menu.states_console()?"Save states are off while playing with others":"This game has no save states");return true;}
   if(action=="save_state")controls.save_request=1;else{controls.load_path[0]=0;controls.load_request=1;}
   menu.state_request_sent();   // the host's status line becomes a toast (saved / refused / failed ...)
   return true;}
  return false;
 }
 // Controller hotkeys (any controller): the menu button opens/closes the menu; the swap button flips
 // Classic/Remastered when released, unless Start was pressed while it was held (then it opened the menu).
 bool swap_held=false,swap_combo=false;
 void handle_pad_button(const SDL_GamepadButtonEvent& e){
  const bool down=e.type==SDL_EVENT_GAMEPAD_BUTTON_DOWN;const auto b=SDL_GamepadButton(e.button);
  if(menu.open&&menu.pad_nav_locked()){if(down)menu.on_pad_button(b);return;}
  const auto menu_button=menu.pad_hotkey("padkey:menu"),swap_button=menu.pad_hotkey("padkey:classic");
  const auto now=std::chrono::steady_clock::now();
  if(b==SDL_GAMEPAD_BUTTON_BACK)chord_back=down;if(b==SDL_GAMEPAD_BUTTON_START)chord_start=down;
  if(chord_back&&chord_start){if(!chord_on){chord_on=true;chord_fired=false;chord_t=now;}}else chord_on=false;
  ff_pad_event(b,down,swap_button);   // 2.2 MENU: the controller's fast-forward (before the menu / swap buttons return)
  if(b!=SDL_GAMEPAD_BUTTON_INVALID&&b==menu_button){if(down){menu_down=true;menu_hold_done=false;menu_down_t=now;}else{if(menu_down&&!menu_hold_done){
#if defined(__ANDROID__)
   if(touch.edit){touch.end_edit(false);touch.consume_action();update_pause();menu.show_toast("Touch layout cancelled");menu_down=false;return;}
#endif
   menu.toggle();update_pause();}menu_down=false;}return;}
  if(b!=SDL_GAMEPAD_BUTTON_INVALID&&b==swap_button){if(down){swap_held=true;swap_combo=ff_pad_in;}else{if(swap_held&&!swap_combo&&!menu.open)menu.toggle_classic();swap_held=false;}return;}   // 2.2 MENU: pressed into a held fast-forward chord = a combo (no Classic flip)
 }
 // 2.2 MENU (2026-11-15, pad + touch fast-forward): the controller's Back + RB (or the one button bound on the SHORTCUTS page,
 // settings_menu.hpp ff_pad_mode) and the touch pill (android_touch.hpp ff_down) drive the key's fast-forward (set_fast_forward), with the key's
 // "While held / Toggle on press" choice; never where the menu's one rule says no (ff_allowed: fixed game speed, netplay, a two-console LOCAL 2
 // window), never with the menu open. Both chord buttons still reach the game, as with the menu chord.
 bool ff_rb=false,ff_btn=false,ff_pad_in=false,ff_in_prev=false;
 void ff_pad_event(SDL_GamepadButton b,bool down,SDL_GamepadButton swap_button){
  const int m=menu.ff_pad_mode();
  if(b==SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)ff_rb=down;
  if(m==2&&b==menu.ff_pad_button())ff_btn=down;
  const bool chord=m==1&&chord_back&&ff_rb;
  if(chord&&swap_button==SDL_GAMEPAD_BUTTON_BACK)swap_combo=true;   // GameCube: Back is the Classic button; used in the chord it must not flip Classic when released
  ff_pad_in=chord||(m==2&&ff_btn);}
 // 2.2 MENU (pause and resume rule 3): leaving the game can swallow the release of a held button or key, so the held pad / key state is let go when the
 // game is paused by the system: a fast-forward that was held ends; one switched on with "Toggle on press" (fast_forward_toggle) stays as it was.
 void release_held_inputs(){chord_back=chord_start=chord_on=chord_fired=false;menu_down=menu_hold_done=false;swap_held=swap_combo=false;ff_rb=ff_btn=ff_pad_in=ff_in_prev=false;
  if(fast_forward&&!menu.settings.get("fast_forward_toggle",0))set_fast_forward(false);}
 void ff_input_tick(){
  const bool allowed=menu.ff_allowed();
#if defined(__ANDROID__)
  touch.ffEnabled=allowed;touch.ffActive=fast_forward;const bool touchIn=touch.ff_down();
#else
  const bool touchIn=false;
#endif
  if(!allowed){ff_in_prev=false;if(fast_forward)set_fast_forward(false);return;}   // a session that fixes the speed (or starts netplay) ends a running fast-forward
  const bool in=!menu.open&&(ff_pad_in||touchIn);
  if(in==ff_in_prev)return;ff_in_prev=in;
  if(menu.settings.get("fast_forward_toggle",0)){if(in)set_fast_forward(!fast_forward);}else set_fast_forward(in);}
 // 1.9 INPUT: Guide tap = menu, Guide held half a second = Classic/Remastered (a button no game uses). The Back+Start menu chord for controllers without Guide is instant on GameCube (no game Select to disturb);
 // on GBA, PSP and PS2 it needs a one-second hold and neither button is eaten: both keep reaching the game until the menu opens.
 bool chord_back=false,chord_start=false,chord_on=false,chord_fired=false,menu_down=false,menu_hold_done=false;std::chrono::steady_clock::time_point chord_t{},menu_down_t{};
 bool trig_menu_prev=false,trig_classic_prev=false;
 void pad_hold_tick(){const auto now=std::chrono::steady_clock::now();
  const auto ax_menu=menu.pad_hotkey_axis("padkey:menu");
  const auto ax_classic=menu.pad_hotkey_axis("padkey:classic");
  const auto ax_ff=menu.pad_hotkey_axis("padkey:fast_forward");
  auto trig_down=[](SDL_GamepadAxis ax)->bool{
   if(ax==SDL_GAMEPAD_AXIS_INVALID)return false;
   for(u32 pt=0;pt<4;pt++)if(PADGetIndexForPort(pt)>=0&&PADGetNativeAxisValue(pt,int(ax))>=16384)return true;
   return false;
  };
  const bool tm=trig_down(ax_menu),tc=trig_down(ax_classic),tf=trig_down(ax_ff);
  if(menu.open&&menu.pad_nav_locked()){chord_on=false;menu_down=false;trig_menu_prev=tm;trig_classic_prev=tc;ff_input_tick();return;}
  if(ax_menu!=SDL_GAMEPAD_AXIS_INVALID&&tm!=trig_menu_prev){
   trig_menu_prev=tm;
   if(tm){menu_down=true;menu_hold_done=false;menu_down_t=now;}
   else{if(menu_down&&!menu_hold_done){menu.toggle();update_pause();}menu_down=false;}
  }else if(ax_menu==SDL_GAMEPAD_AXIS_INVALID){trig_menu_prev=false;}
  if(ax_classic!=SDL_GAMEPAD_AXIS_INVALID&&tc!=trig_classic_prev){
   trig_classic_prev=tc;
   if(!tc&&!menu.open)menu.toggle_classic();
  }else if(ax_classic==SDL_GAMEPAD_AXIS_INVALID){trig_classic_prev=false;}
  if(ax_ff!=SDL_GAMEPAD_AXIS_INVALID){ff_pad_in=tf;}
  if(chord_on&&!chord_fired&&menu.settings.get("pad_combo_menu",1)&&std::chrono::duration<double>(now-chord_t).count()>=(s::input::has_select(menu.input_system())?1.0:0.0)){chord_fired=true;swap_combo=true;menu.toggle();update_pause();}
  if(menu_down&&!menu_hold_done&&std::chrono::duration<double>(now-menu_down_t).count()>=.5){menu_hold_done=true;if(!menu.open)menu.toggle_classic();}
  ff_input_tick();   // 2.2 MENU: pad + touch fast-forward, every poll (4 ms)
 }
#if defined(__ANDROID__)
 int touch_map_rev=-1;
 void apply_touch_map(){touch_map_rev=menu.input_rev;touch.reset_send();const auto sys=menu.input_system();
  const s::input::TouchBindings bindings(sys, menu.game_id_text());
  for(int i=2;i<s::AndroidTouch::kSlots;i++)
   if(const auto* t=bindings.get(menu.settings.values, i))touch.map_send(i,t->send,t->label);
 }
#endif
 // Keyboard bindings and controller choices saved by the menu.
 void apply_saved_input(){
  for(const auto& [key,value]:menu.settings.values){
   if(key.size()<6||key.rfind("pad",0)!=0||key[4]!=':')continue;const unsigned port=unsigned(key[3]-'1');const std::string what=key.substr(5);if(port>3)continue;
   if(what=="device"){if(value=="keyboard"){PADClearPort(0);PADSetKeyboardActive(0,true);}else if(value=="none")PADClearPort(port);
    else for(u32 i=0;i<PADCount();i++)if(const char* n=PADGetNameForControllerIndex(i);n&&value==n){PADSetPortForIndex(i,port);break;}continue;}
   const SDL_Scancode sc=SDL_GetScancodeFromName(value.c_str());if(sc==SDL_SCANCODE_UNKNOWN)continue;
   for(PADButton b:s::SettingsMenu::kButtons)if(what==s::SettingsMenu::button_label(b))PADSetKeyButtonBinding(port,{int(sc),b});
   for(PADAxis a:s::SettingsMenu::kAxes){char label[64];std::snprintf(label,sizeof label,"%s %s",s::SettingsMenu::axis_label(a),PADGetAxisDirectionLabel(a)?PADGetAxisDirectionLabel(a):"");if(what==label)PADSetKeyAxisBinding(port,{int(sc),a,100});}
  }
 }
 void init_input(){
  s::dev_vpads_start();PADInit();PADStatus initial[4]{};PADRead(initial);
  // Existing Sagas keyboard defaults. Read saved single-key bindings when present.
  struct Button{const char* name;const char* key;PADButton button;};
  const Button buttons[]={{"Buttons/A","X",PAD_BUTTON_A},{"Buttons/B","Z",PAD_BUTTON_B},{"Buttons/X","C",PAD_BUTTON_X},{"Buttons/Y","S",PAD_BUTTON_Y},{"Buttons/Z","D",PAD_TRIGGER_Z},{"Buttons/Start","Return",PAD_BUTTON_START},{"Triggers/L","Q",PAD_TRIGGER_L},{"Triggers/R","W",PAD_TRIGGER_R},{"D-Pad/Up","T",PAD_BUTTON_UP},{"D-Pad/Down","G",PAD_BUTTON_DOWN},{"D-Pad/Left","F",PAD_BUTTON_LEFT},{"D-Pad/Right","H",PAD_BUTTON_RIGHT}};
  auto key_for=[&](const char* name,const char* fallback){
   const char* path=std::getenv("SAGAS_GX_INPUT_CONFIG");if(!path)return std::string(fallback);
   std::ifstream file(path);std::string line;bool section=false;
   while(std::getline(file,line)){
    if(!line.empty()&&line[0]=='['){section=line=="[GCPad1]";continue;}if(!section)continue;
    auto equal=line.find('=');if(equal==std::string::npos)continue;
    auto key=line.substr(0,equal);while(!key.empty()&&key.back()==' ')key.pop_back();if(key!=name)continue;
    auto value=line.substr(equal+1);auto first=value.find_first_not_of(" ");if(first==std::string::npos)return std::string();value.erase(0,first);
    while(!value.empty()&&(value.back()==' '||value.back()=='\r'))value.pop_back();
    if(value.size()>=2&&value.front()=='`'&&value.back()=='`')value=value.substr(1,value.size()-2);
    return value;
   }return std::string(fallback);
  };
  for(const auto& b:buttons){auto name=key_for(b.name,b.key);PADSetKeyButtonBinding(0,{int(SDL_GetScancodeFromName(name.c_str())),b.button});}
  struct Axis{const char* name;const char* key;PADAxis axis;};
  const Axis axes[]={{"Main Stick/Up","Up",PAD_AXIS_LEFT_Y_POS},{"Main Stick/Down","Down",PAD_AXIS_LEFT_Y_NEG},{"Main Stick/Right","Right",PAD_AXIS_LEFT_X_POS},{"Main Stick/Left","Left",PAD_AXIS_LEFT_X_NEG},{"C-Stick/Up","I",PAD_AXIS_RIGHT_Y_POS},{"C-Stick/Down","K",PAD_AXIS_RIGHT_Y_NEG},{"C-Stick/Right","L",PAD_AXIS_RIGHT_X_POS},{"C-Stick/Left","J",PAD_AXIS_RIGHT_X_NEG},{"Triggers/L","Q",PAD_AXIS_TRIGGER_L},{"Triggers/R","W",PAD_AXIS_TRIGGER_R}};
  for(const auto& a:axes){auto name=key_for(a.name,a.key);PADSetKeyAxisBinding(0,{int(SDL_GetScancodeFromName(name.c_str())),a.axis,100});}
  PADSetKeyboardActive(0,true);
 }
 // 2.2 LOCALPLAY: LOCAL 2 PLAYERS in one window (GameCube, GBA, PS2): pad 1 = player 1, pad 2 = player 2, and with exactly one
 // controller connected (on port 1) the keyboard is player 2 instead of sharing port 1 with that pad. Only when NIMBUS_LOCAL_2P=both.
 int l2_kb_port=0;
 void local2_keyboard(){
  const int want=PADCount()==1&&PADGetIndexForPort(0)>=0?1:0;if(want==l2_kb_port)return;
  u32 nb=0,na=0;PADKeyButtonBinding* b=PADGetKeyButtonBindings(u32(l2_kb_port),&nb);PADKeyAxisBinding* a=PADGetKeyAxisBindings(u32(l2_kb_port),&na);
  if(!b||!a)return;std::vector<PADKeyButtonBinding> bv(b,b+nb);std::vector<PADKeyAxisBinding> av(a,a+na);
  for(const auto& x:bv)PADSetKeyButtonBinding(u32(want),x);for(const auto& x:av)PADSetKeyAxisBinding(u32(want),x);
  PADSetKeyboardActive(u32(want),true);PADSetKeyboardActive(u32(l2_kb_port),false);
  std::fprintf(stderr,"[input] local 2 players: the keyboard is player %d (%u controller%s connected)\n",want+1,unsigned(PADCount()),PADCount()==1?"":"s");l2_kb_port=want;
 }
 void poll_input(){
  static auto last=std::chrono::steady_clock::now();const auto now=std::chrono::steady_clock::now();if(now-last<std::chrono::milliseconds(8))return;last=now;
  auto callback=input_callback.load();if(!callback)return;if(s::local2_shared())local2_keyboard();PADStatus pads[4]{};PADRead(pads);
  // Keys and buttons used in the settings menu (Return = START, arrows, X = A...)
  // must not reach the game: neutral input while it is open, and buttons still
  // held when it closes stay masked until released.
  const bool menu_open=menu.open;
#if defined(__ANDROID__)
  if(!touch_ready){ // once: per-game profile + the user's settled layout (TOUCH-CONTROLS.md)
   touch_ready=true;
   const char* gid=std::getenv("NIMBUS_GAME_ID");
   const std::string id=gid&&*gid?gid:std::string(controls.game_id,strnlen(controls.game_id,sizeof controls.game_id));
   touch.hudVariant=menu.settings.get("android_touch_race_hud",1)!=0; // 2.0 TOUCH: the Touch HUD setting picks the racing layout (T1 when on)
   touch.set_profile_for_game(id.c_str());
   touch.set_layout_variant(menu.settings.get("android_touch_layout",0)); // 2.2 TOUCH: a game with several layouts (touch_layouts.hpp) starts on the one the player chose (no-op for every other game)
   if(const char* tp=std::getenv("NIMBUS_TOUCH_PROFILE");tp&&*tp){ // QA override (MainActivity touch_profile extra)
    if(!std::strcmp(tp,"sagas"))touch.profile=1;else if(!std::strcmp(tp,"gba"))touch.profile=id.rfind("BDB",0)==0?3:2;else touch.profile=0;
    touch.apply_defaults();touch.reset_send();}
   std::string id6=id.substr(0,6);for(char& ch:id6)if(!((ch>='A'&&ch<='Z')||(ch>='0'&&ch<='9')))ch='_';
   touch_layout_id6=id6.empty()?std::string("default"):id6;
   touch_layout_key=touch.layout_key_tag()?std::string("touch_layout_")+touch.layout_key_tag()+"_"+touch_layout_id6: // 2.2 TOUCH: a game layout's own key (touch_layout_<tag>_<id6>; nothing saved under another profile loads into it)
    std::string(touch.is_race()?(touch.hudVariant?"touch_layout_racehud1_":"touch_layout_race1_"):"touch_layout_v1_")+touch_layout_id6; // 2.0 TOUCH: the racing profile's own key (a layout saved under the PSP profile never loads into it)
   const std::string stored=menu.settings.get(touch_layout_key,std::string());
   if(!stored.empty()){touch.parse(stored);touch.autoLayout=false;} // a user's saved layout is plain fractions, never recomputed
   if(touch.is_psp()){ // TOUCH17: face-button mode per game profile; no key + saved layout = the user's old buttons stay Separate; fresh install = Locked grid
    const int lk=menu.settings.get("android_touch_face_lock",-1),sp=menu.settings.get("android_touch_face_spacing",0);
    touch.faceLock=lk>=0?lk!=0:stored.empty();
    if(sp>=80&&sp<=160)touch.faceK=sp/100.f;
    touch.lastSize={0,0};}
   menu.touch_profile=touch.profile_name();
   apply_touch_map();menu.touch_slots.clear(); // 1.9 INPUT: the Controls page's table of on-screen buttons
   for(int i:{2,3,4,5,6,7,8,9,int(s::AndroidTouch::kSelect),13,14,15,16,17,18,19,20,21})if(i<touch.count()&&touch.in_play(i)){
    if((touch.is_psp()&&i==6)||(touch.is_gba()&&i>=4&&i<=6)||(touch.ps2Game&&!touch.lay()&&i>=(touch.ps2Trigger?15:13)))continue;
    static const char* pspface[4]={"Cross","Circle","Square","Triangle"};const auto& c=touch.controls[i];
    std::string nm=(touch.is_psp()&&i>=2&&i<=5)?pspface[i-2]:c.name;
    if(!touch.ps2Game&&!touch.is_race()&&!touch.lay()&&i>=s::AndroidTouch::kExtra){
     const int mac=i-s::AndroidTouch::kExtra;
     for(const auto& a:s::psp::kActions)if(a.macro==mac){nm=menu.psp_action_label(a);break;}}
    if(!nm.empty())menu.touch_slots.push_back({i,nm});}
   if(const char* te=std::getenv("NIMBUS_TOUCH_EDIT");te&&te[0]=='1')touch.begin_edit(); // QA: start in the layout editor
  }
  if(menu_open&&touch.edit){touch.end_edit(false);touch.consume_action();}
  if(menu_open!=touch_was_open){touch_was_open=menu_open;touch.clear();} // a held button must not resurrect after the menu
  if(menu.edit_touch_request){menu.edit_touch_request=false;touch.begin_edit();}
  if(menu.reset_touch_request){menu.reset_touch_request=false;touch.apply_defaults();menu.settings.values.erase(touch_layout_key);menu.settings.values.erase("android_touch_face_lock");menu.settings.values.erase("android_touch_face_spacing");menu.settings.save();menu.show_toast("Touch layout reset");}
  if(touch.layoutErasePending){touch.layoutErasePending=false;menu.settings.values.erase(touch_layout_key);menu.settings.save();}
  if(touch.is_psp()){ // TOUCH17: face-button settings (Controls page / editor): lock + spacing apply live; the menu shows the effective values
   if(touch.faceSavePending){touch.faceSavePending=false;menu.settings.set("android_touch_face_lock",touch.faceLock?1:0);menu.settings.set("android_touch_face_spacing",int(std::lround(touch.faceK*100.f)));}
   if(!touch.edit){const ImVec2 ds=ImGui::GetIO().DisplaySize;
    const int lk=menu.settings.get("android_touch_face_lock",-1),sp=menu.settings.get("android_touch_face_spacing",0);
    if(lk>=0&&(lk!=0)!=touch.faceLock){touch.set_face_lock(lk!=0,ds);touch.editDirty=false;if(!touch.autoLayout)touch.layoutSavePending=true;}
    if(sp>=80&&sp<=160&&sp!=int(std::lround(touch.faceK*100.f))){touch.set_face_k(sp/100.f,ds);touch.editDirty=false;if(!touch.autoLayout)touch.layoutSavePending=true;}}
   menu.touch_face_lock=touch.face_grid()?(touch.faceLock?1:0):-1;menu.touch_face_spacing=int(std::lround(touch.faceK*100.f));} // 2.2 TOUCH: -1 = the game's layout places its face buttons (no grid; the Controls page may hide the grid rows)
  if(touch.layoutSavePending){touch.layoutSavePending=false;menu.settings.set(touch_layout_key,touch.serialize());menu.show_toast("Touch layout saved");}
  if(touch.edit!=touch_was_edit){touch_was_edit=touch.edit;update_pause();if(touch.edit)menu.show_toast("Edit touch layout - DONE saves");}
  touch.floatStick=menu.settings.get("android_touch_float",0)!=0;
  touch.gbaStick=menu.settings.get("android_touch_gba_stick",0)!=0;
  touch.configure(menu.settings.get("android_touch",1)!=0,
                  menu.settings.get("android_touch_hide_gamepad",1)!=0,SDL_HasGamepad());
  touch.opacity=std::clamp(menu.settings.get("android_touch_opacity",65),30,90)/100.f;
  if(touch.is_race()){ // 2.0 TOUCH racing: game state, picture shape, shift buttons; a still-default layout is not stored (as the PSP profile)
   touch.driving=psp_race_driving.load(std::memory_order_relaxed);
   {const float ca=menu.content_aspect.load(std::memory_order_relaxed);if(ca>0.f)touch.pictureAspect=ca;}
   {namespace th=s::touchhud;s::touchhud::RaceInfo ri;{std::lock_guard<std::mutex> g(psp_race_m);ri=psp_race_info;}
    if(ri.size==0){const int fl=psp_race_flags.load(std::memory_order_relaxed); // no versioned values yet: what the race export already tells
     ri={};if(fl>=0){ri.size=sizeof ri;ri.version=1;ri.valid=th::kState|th::kTrans;ri.state=((fl&1)?th::kInRace:0u)|((fl&2)?th::kMT:0u)|(touch.driving>0?th::kDriving:0u);
      if(fl&1){ri.valid|=th::kKmh;ri.kmh=psp_race_kmh.load(std::memory_order_relaxed);}}}
    touch.race=ri;
    const bool mtKnown=(ri.valid&th::kTrans)&&(ri.valid&th::kState)&&(ri.state&th::kInRace);
    touch.raceShift=menu.settings.get("android_touch_race_shift",0)!=0||(mtKnown&&(ri.state&th::kMT)); // shift buttons shown by the setting, or automatically for a manual car
    const bool hv=menu.settings.get("android_touch_race_hud",1)!=0;
    if(hv!=touch.hudVariant&&!touch.edit){ // the Touch HUD setting changed: the other layout variant, with its own saved layout
     touch.hudVariant=hv;touch.apply_defaults();touch.lastSize={0,0};
     touch_layout_key=std::string(hv?"touch_layout_racehud1_":"touch_layout_race1_")+touch_layout_id6;
     const std::string st=menu.settings.get(touch_layout_key,std::string());if(!st.empty()){touch.parse(st);touch.autoLayout=false;}}
    {const auto plan=touch.hud_plan(ImGui::GetIO().DisplaySize);{std::lock_guard<std::mutex> g(psp_touch_hud_m);psp_touch_hud_plan=plan;}psp_touch_hud.store(s::touchhud::pack(plan),std::memory_order_relaxed);}} // into LOOK2's member: nonzero = active; bits 1.. = per-group modes (touchhud::pack)
   if(touch.layoutErasePending){touch.layoutErasePending=false;menu.settings.values.erase(touch_layout_key);menu.settings.save();}}
  if(touch.has_variants()){ // 2.2 TOUCH: a game with several layouts (touch_layouts.hpp): setting android_touch_layout picks one (the editor's LAYOUT pill sets it); each keeps its own saved layout
   if(touch.pendingVariant>=0){menu.settings.set("android_touch_layout",touch.pendingVariant);touch.pendingVariant=-1;}
   const int lv=touch.clamp_variant(menu.settings.get("android_touch_layout",0));
   if(lv!=touch.layVariant){touch.set_layout_variant(lv);touch_layout_key=std::string("touch_layout_")+touch.layout_key_tag()+"_"+touch_layout_id6;
    const std::string st=menu.settings.get(touch_layout_key,std::string());if(!st.empty()){touch.parse(st);touch.autoLayout=false;}
    if(touch.edit)touch.snapshot();menu.touch_profile=touch.profile_name();apply_touch_map();menu.show_toast(std::string("Touch layout: ")+touch.profile_name());}}
  if(touch_map_rev!=menu.input_rev)apply_touch_map();
  NIMBUS_PSP_TOUCH_SAMPLE(touch.sample(menu_open||menu.end_on))   // 2.2 MENU: the session-end card is modal on the PSP pad / touch path too (the common pad path masks its OK buttons below)
#endif
  NIMBUS_PSP_POLL(menu_open||menu.end_on)for(unsigned i=0;i<4;i++){const auto& p=pads[i];
   std::uint16_t buttons=std::uint16_t(p.button|menu.pad_extra_bits(i));std::int8_t sx=p.stickX,sy=p.stickY,cx=p.substickX,cy=p.substickY;std::uint8_t tl=p.triggerLeft,tr=p.triggerRight;
   s::apply_stick_tuning(menu.stick_tuning_for(i,false),sx,sy,cx,cy);
#if defined(__ANDROID__)
   if(i==0){{unsigned tb=touch.buttons;NIMBUS_PS2_TOUCH_BITS(tb) buttons|=std::uint16_t(tb);}
    if(touch.sx||touch.sy){sx=touch.sx;sy=touch.sy;}
    if(touch.cx||touch.cy){std::int8_t dsx=0,dsy=0,tcx=touch.cx,tcy=touch.cy;auto tt=menu.stick_tuning_for(0,true);tt.swap_sticks=false;s::apply_stick_tuning(tt,dsx,dsy,tcx,tcy);cx=tcx;cy=tcy;}
    if(touch.buttons&0x40)tl=255;if(touch.buttons&0x20)tr=255;}
#endif
   menu.live_pad_preview[i]={sx,sy,cx,cy,tl,tr,buttons,p.err};
   if(menu_open){input_mask[i]=buttons;buttons=0;sx=sy=cx=cy=0;tl=tr=0;}
   else{if(menu.end_on)input_mask[i]|=buttons&std::uint16_t(PAD_BUTTON_A|PAD_BUTTON_B|PAD_BUTTON_START);   // 2.2 MENU: the session-end card takes only its OK buttons, held ones until released
    input_mask[i]&=buttons;buttons&=std::uint16_t(~input_mask[i]);}
   SagasLivePad state{i,buttons,sx,sy,cx,cy,tl,tr,p.err};
   {static std::uint64_t last_in[4]={~0ull,~0ull,~0ull,~0ull};const std::uint64_t key=std::uint64_t(buttons)|(std::uint64_t(std::uint8_t(sx))<<16)|(std::uint64_t(std::uint8_t(sy))<<24)|(std::uint64_t(std::uint8_t(cx))<<32)|(std::uint64_t(std::uint8_t(cy))<<40);if(s::input::input_log()&&key!=last_in[i]){std::fprintf(stderr,"[input] port %u pad bits 0x%04x stick %d,%d cstick %d,%d err %d\n",i,unsigned(buttons),int(sx),int(sy),int(cx),int(cy),int(p.err));last_in[i]=key;}}
#if defined(__ANDROID__)
   if(i==0)state.error=0;
#endif
   callback(&state);}
 }
 std::uint16_t input_mask[4]{};
 s::NativeMeshCache mesh_cache;std::mutex mesh_mutex;std::deque<SagasNativeMesh> mesh_descriptors;
 void* module=nullptr;SagasSetNativeMeshPublisher set_publisher=nullptr;
 std::atomic<std::uint64_t> mesh_published=0,mesh_overflow=0,mesh_matched=0,mesh_mismatch=0;
 static int publish_mesh(void* user,const SagasNativeMesh* mesh){
  if(!mesh||mesh->abi_size!=sizeof(SagasNativeMesh)||mesh->abi_version!=SAGAS_NATIVE_MESH_ABI)return 0;
  auto& l=*static_cast<Live*>(user);std::lock_guard lock(l.mesh_mutex);
  if(l.mesh_descriptors.size()>=16384){l.mesh_overflow++;return 0;}
  l.mesh_descriptors.push_back(*mesh);l.mesh_published++;return 1;
 }
 void attach_mesh_module(){
  const char* enabled=std::getenv("SAGAS_DIRECT_MESH"),*path=std::getenv("SAGAS_MESH_MODULE");
  if(!enabled||enabled[0]!='1'||!path)return;
  module=dlopen(path,RTLD_NOW|RTLD_NOLOAD|RTLD_LOCAL);
  if(module)set_publisher=reinterpret_cast<SagasSetNativeMeshPublisher>(dlsym(module,"sagas_set_native_mesh_publisher"));
  if(set_publisher){set_publisher(this,&Live::publish_mesh);std::fprintf(stderr,"GX native DrawMesh publisher attached\n");}
  else std::fprintf(stderr,"GX native DrawMesh publisher unavailable; compatibility only\n");
 }
 int native_list(std::uint32_t address,std::span<const std::uint8_t> bytes){
  if(!set_publisher||failed)return 0;
  SagasNativeMesh mesh{};{
   std::lock_guard lock(mesh_mutex);
   auto it=std::find_if(mesh_descriptors.begin(),mesh_descriptors.end(),[&](const SagasNativeMesh& m){return (m.list_address&0x1fffffe0u)==(address&0x1fffffe0u)&&(m.list_size&~31u)==bytes.size();});
   if(it==mesh_descriptors.end())return 0;
   mesh=*it;mesh_descriptors.erase(mesh_descriptors.begin(),std::next(it));
  }
  const auto& state=frontend.state();
  if(!(mesh.flags&0x20u)||!state.cp.array[0].has_base||(state.cp.array[0].base&0x1fffffffu)!=(mesh.positions&0x1fffffffu)||
     (state.cp.array[4].has_base&&(state.cp.array[4].base&0x1fffffffu)!=(mesh.texcoords&0x1fffffffu))){mesh_mismatch++;return 0;}
  mesh_matched++;int result=mesh_cache.submit(frontend,sink,bytes);
  if(result==1)sink.end_frame();
  else if(result<0){fail_at(130);wake_all_queues();}
  return result;
 }

 const std::uint8_t* ram;std::uint32_t ram_size;std::string output,backend;
 std::string shader_cache_root;   // AOT first launch: the folder holding the per-console shared caches and precompiled.json ("" = this session uses its own <output>/cache)
 NimbusGuestMap resolver{};ar::RetailGxFrontend frontend;gc::PlanningSink sink;
 std::mutex mutex;std::condition_variable initialized;  // start-up only (ready)
 bool ready=false;std::atomic<bool> closing=false,failed=false;
 // 2.2 MENU (network state transitions, the accepted plan): the end of a session the player did not choose stays on screen until OK. end_phase: 0 playing,
 // 1 the host is closing (the render loop decides whether a notice is due), 2 holding the close until OK, 3 released.
 bool np_was_active=false,np_away_silence=false;std::mutex end_m;std::condition_variable end_cv;int end_phase=0;
 void end_notice_watch(){
  if(menu.netplay.active()){np_was_active=true;if(surface_paused&&std::strstr(menu.netplay.last.state,"lost"))np_away_silence=true;return;}
  if(!np_was_active)return;np_was_active=false;
  const char* st=menu.netplay.last.state;const bool bad=!std::strncmp(st,"DESYNC",6)||!std::strcmp(st,"ended")||!std::strcmp(st,"refused")||std::strstr(st,"lost")!=nullptr;
  const bool away=np_away_silence;np_away_silence=false;
  if(!bad||menu.quit_request||away)return;   // never after the player's own QUIT / END AND PLAY, nor for a silence that began while this game was away
  menu.end_title=s::local2_player()?"Local 2 players session ended":"Online session ended";
  menu.end_reason=s::NetplayView::mask_addresses(menu.netplay.last.message[0]?menu.netplay.last.message:st);menu.end_on=true;menu.end_ok=false;
  std::fprintf(stderr,"SAGAS GX: session ended (%s): %s; shown until OK\n",st,menu.end_reason.c_str());}
 void end_release(){{std::lock_guard l(end_m);end_phase=3;}end_cv.notify_all();}
 // --- Session diagnostics (dev builds, NIMBUS_DIAGNOSTICS=1): see session_diagnostics.hpp.
 s::SessionDiagnostics diag;s::Latest<SagasHostStats> host_stats;  // CPU thread -> diagnostics, once a second
#if defined(__ANDROID__)
 s::AndroidTouch touch;
 bool touch_ready=false,touch_was_open=false,touch_was_edit=false;std::string touch_layout_key;
#endif
 // 2.0 TOUCH: the PSP host's race metrics (CAM: nimbus_psp_graphics_race, once per sealed frame): driving -1 = never reported (older host / other
 // game). The touch overlay reads driving (racing profile: race vs menu controls); kmh / top are kept for the look (LOOK).
 std::atomic<int> psp_race_driving{-1};std::atomic<float> psp_race_kmh{0.f},psp_race_top{0.f};
 std::atomic<int> psp_race_flags{-1};   // CAM: bit 0 a race is built, bit 1 the player's car is MT (-1: never reported)
 std::mutex psp_race_m;s::touchhud::RaceInfo psp_race_info{}; // CAM's versioned race values (nimbus_psp_graphics_race_info); size 0 = never received
 std::mutex psp_touch_hud_m;s::touchhud::Plan psp_touch_hud_plan{}; // 2.0 TOUCH -> LOOK: this frame's plan for the game's HUD run (inactive = the game's HUD exactly)
 std::string touch_layout_id6;
 std::atomic<int> psp_touch_hud{0};   // LOOK2 (2.0): 1 = the touch layer shows its own race HUD this frame: the game's HUD art is hidden / relocated (TOUCH stores, LOOK reads)
 s::Latest<NpStats> np_stats;  // Nimbus Netplay: CPU thread -> HUD ping row + F1 Network page, once a second (sagas_gx_netplay_stats)
 std::chrono::steady_clock::time_point diag_tick{};unsigned diag_prev_scale=0;int diag_prev_look=-1;int diag_prev_tex=-1;
 std::uint64_t diag_prev_uploads=0,diag_prev_compiles=0;
 static std::string json_str(const std::string& v){std::string r="\"";for(char c:v){if(c=='"'||c=='\\')r+='\\';if((unsigned char)c>=0x20)r+=c;}return r+"\"";}
 void diag_begin(){
  const char* on=NIMBUS_DEVENV("NIMBUS_DIAGNOSTICS");if(!on||on[0]!='1')return;
  auto env=[](const char* k){const char* v=std::getenv(k);return std::string(v?v:"");};
  const char* rd=NIMBUS_DEVENV("NIMBUS_REPORT_DIR");std::string dir=rd?rd:"";if(dir.empty())dir=output+"/nimbus-reports";
  std::string cpu,os;{std::ifstream c("/proc/cpuinfo");std::string l;while(std::getline(c,l))if(l.rfind("model name",0)==0){cpu=l.substr(l.find(':')+2);break;}}
  {std::ifstream r("/etc/os-release");std::string l;while(std::getline(r,l))if(l.rfind("PRETTY_NAME=",0)==0){os=l.substr(12);if(os.size()>1&&os.front()=='"')os=os.substr(1,os.size()-2);}}
  std::uint64_t ram=0;{std::ifstream m("/proc/meminfo");std::string k;std::uint64_t v;std::string u;while(m>>k>>v>>u)if(k=="MemTotal:"){ram=v>>10;break;}}
#if defined(_WIN32)
  os="Windows"; MEMORYSTATUSEX memory{};memory.dwLength=sizeof memory;
  if(GlobalMemoryStatusEx(&memory))ram=memory.ullTotalPhys>>20;
  const std::string kernel="Windows NT";
#else
  utsname un{};uname(&un);const std::string kernel=un.release;
#endif
  const auto& ai=aurora::webgpu::g_adapterInfo;
  auto sv=[](wgpu::StringView v){return v.data?std::string(v.data,v.length==wgpu::kStrlen?std::strlen(v.data):v.length):std::string();};
  const auto ws=aurora::window::get_window_size();
  std::string build="\"core\":"+json_str(env("NIMBUS_CORE_VERSION"))+",\"renderer\":"+json_str(env("NIMBUS_RENDERER_VERSION"))+",\"built\":"+json_str(env("NIMBUS_BUILD_DATE"))+
   ",\"game\":"+json_str(env("NIMBUS_GAME_TITLE"))+",\"game_id\":"+json_str(env("NIMBUS_GAME_ID"));
  std::string sys="\"cpu\":"+json_str(cpu)+",\"cpu_threads\":"+std::to_string(std::thread::hardware_concurrency())+",\"ram_mb\":"+std::to_string(ram)+
   ",\"os\":"+json_str(os)+",\"kernel\":"+json_str(kernel)+",\"gpu\":"+json_str(sv(ai.device))+",\"gpu_vendor\":"+json_str(sv(ai.vendor))+
   ",\"gpu_driver\":"+json_str(sv(ai.description))+",\"api\":"+json_str(backend)+",\"window\":\""+std::to_string(ws.native_fb_width)+"x"+std::to_string(ws.native_fb_height)+"\"";
  const auto pack=aurora::gfx::gxcore::texture_pack_info();
  std::string set="\"internal_scale\":"+std::to_string(internal_scale)+",\"texture_pack\":"+json_str(pack.textures?pack.root:"")+
   ",\"texture_pack_on\":"+(aurora::gfx::gxcore::texture_pack_enabled()?"true":"false")+",\"speed\":"+std::to_string(controls.speed)+
   ",\"vsync\":"+std::to_string(menu.settings.get("vsync",0))+",\"msaa\":"+std::to_string(menu.settings.get("msaa",1));
  diag.begin(dir,build,sys,set);menu.diag_path=diag.path();
  std::fprintf(stderr,"[gx] session diagnostics: %s\n",diag.path().c_str());
 }
 std::uint64_t diag_prev_busy=UINT64_MAX;  // gpu_prof::busy_ns_total at the last sample
 void diag_frame(){if(!diag.enabled())return;diag.set_suppress(menu.open||controls.paused);diag.frame();
  const auto now=std::chrono::steady_clock::now();if(now-diag_tick<std::chrono::seconds(1))return;diag_tick=now;
  if(SagasHostStats hs;host_stats.take(hs)){s::DiagHost h;h.emu_seconds=hs.emu_seconds;h.speed=hs.speed;
    h.cpu_busy=hs.cpu_busy;h.gpu_wait=hs.gpu_wait;h.idle_skip=hs.idle_skip;h.field=hs.field;h.rec_segment=hs.rec_segment;h.scene=std::string(hs.scene,strnlen(hs.scene,sizeof hs.scene));diag.host(h);}
  if(internal_scale!=diag_prev_scale){if(diag_prev_scale)diag.event("resolution",std::to_string(internal_scale)+"x");diag_prev_scale=internal_scale;}
  const int look=int(menu.look);if(look!=diag_prev_look){if(diag_prev_look>=0)diag.event("look",look==1?"classic":look==2?"remastered":"settings");diag_prev_look=look;}
  const int tex=aurora::gfx::gxcore::texture_pack_enabled()?1:0;if(tex!=diag_prev_tex){if(diag_prev_tex>=0)diag.event("texture_pack",tex?"on":"off");diag_prev_tex=tex;}
  if(controls.load_request)diag.event("state_load",controls.load_path[0]?controls.load_path:"latest");
  const auto& ts=aurora::gfx::gxcore::texture_cache_tally();std::uint64_t comp=0,comp_async=0;double cms=0,cmax=0;nimbus::pipes::miss_totals(comp,comp_async,cms,cmax);(void)comp_async;(void)cmax;   // 2.0 GS B1: every creation site after the gate, all front ends
  const auto m=metrics();diag.set_target_speed(controls.speed);
  // GPU busy ms in this second when SAGAS_GPU_PROF times frames (feeds the "GPU (rendering)" slowdown label), else -1
  const std::uint64_t busy=aurora::webgpu::gpu_prof::busy_ns_total();
  const double busy_ms=busy==UINT64_MAX||diag_prev_busy==UINT64_MAX?-1.0:double(busy-diag_prev_busy)/1e6;diag_prev_busy=busy;
  diag.sample(m.speed,m.fps,present_hz,m.max_speed,m.load_cpu,m.load_gx,m.load_gpu,menu.open,controls.paused!=0,
   std::uint32_t(ts.uploads-diag_prev_uploads),std::uint32_t(comp-diag_prev_compiles),internal_scale,ts.resident_bytes,busy_ms);
  diag_prev_uploads=ts.uploads;diag_prev_compiles=comp;
 }
 // SAGAS_PLAN_DIGEST=1: an order-sensitive hash of every draw plan the GPU thread submits (geometry, indices, pipeline,
 // constants, viewport, scissors, textures by address/size/format, samplers; no host pointers). Under a deterministic
 // replay the draw sequence is fixed, so two renderer builds are output-identical exactly when their digests match.
 bool plan_digest_on=NIMBUS_DEVENV("SAGAS_PLAN_DIGEST")&&NIMBUS_DEVENV("SAGAS_PLAN_DIGEST")[0]=='1';
 // Cel shading, step 1 (NIMBUS_CELSHADE_FOR_OPUS.md): which GPU batches the "character" heuristic would tag, counted
 // per criterion so a wrong assumption shows (e.g. CPU-skinned characters have no per-vertex PNMTXIDX).
 // NIMBUS_CEL_STATS=1 only; nothing else changes.
 bool cel_stats_on=NIMBUS_DEVENV("NIMBUS_CEL_STATS")&&NIMBUS_DEVENV("NIMBUS_CEL_STATS")[0]=='1';
 struct CelStats{std::uint64_t batches=0,verts=0,lit=0,lit_nrm=0,persp=0,zupd=0,opaque=0,pnmtx=0,cand=0,cand_verts=0,cand_pnmtx=0,cand_tex=0,tagged=0,tagged_verts=0,fx_a=0,fx_b=0;}cel;
 // blend (src,dst,enable) histogram over all batches and over PNMTXIDX batches; lit/textured among PNMTXIDX ones
 std::map<std::uint32_t,std::uint64_t> cel_blend_all,cel_blend_pn;std::uint64_t cel_pn_lit=0,cel_pn_tex=0,cel_pn_persp_z=0,cel_pn_verts=0;
 void cel_dump(){
  auto fmt=[](const std::map<std::uint32_t,std::uint64_t>& m,std::uint64_t n){std::string r;std::vector<std::pair<std::uint64_t,std::uint32_t>> v;for(auto& [k,c]:m)v.push_back({c,k});std::sort(v.rbegin(),v.rend());
   for(std::size_t i=0;i<v.size()&&i<6;i++){char b[64];std::snprintf(b,sizeof b," en%u:src%u/dst%u %.1f%%",(v[i].second>>16)&1,(v[i].second>>8)&255,v[i].second&255,n?100.0*v[i].first/n:0.0);r+=b;}return r;};
  std::fprintf(stderr,"[cel] blend all:%s\n[cel] blend PNMTXIDX:%s | PNMTXIDX batches %llu: lit %.1f%%, textured %.1f%%, perspective+z-update %.1f%%, %.1f%% of all vertices\n",
   fmt(cel_blend_all,cel.batches).c_str(),fmt(cel_blend_pn,cel.pnmtx).c_str(),(unsigned long long)cel.pnmtx,cel.pnmtx?100.0*cel_pn_lit/cel.pnmtx:0.0,cel.pnmtx?100.0*cel_pn_tex/cel.pnmtx:0.0,cel.pnmtx?100.0*cel_pn_persp_z/cel.pnmtx:0.0,cel.verts?100.0*cel_pn_verts/cel.verts:0.0);}
 void cel_count(const gc::DrawPlan& p){
  const auto& k=p.pipeline.shader;const auto& pk=p.pipeline;
  {const std::uint32_t bk=(std::uint32_t(pk.blend_enable&1)<<16)|(std::uint32_t(pk.src_factor)<<8)|pk.dst_factor;cel_blend_all[bk]++;
   if(k.has_pos_mtx_idx){cel_blend_pn[bk]++;cel_pn_lit+=k.lit_valid!=0;cel_pn_tex+=p.primary.valid;cel_pn_verts+=p.vertex_count;cel_pn_persp_z+=ip_perspective(p.constants)&&pk.depth_update;}}
  const bool lit=k.lit_valid&&k.num_color_chans,nrm=k.has_vertex_normal,persp=ip_perspective(p.constants),zupd=pk.depth_test&&pk.depth_update,
   opaque=!pk.blend_enable&&!k.flat_shading;
  cel.batches++;cel.verts+=p.vertex_count;if(k.litchan[0].cel){cel.tagged++;cel.tagged_verts+=p.vertex_count;}if(k.litchan[1].cel){if(k.litchan[1].cel&0x40)cel.fx_b++;else cel.fx_a++;
   // first sighting of each FX pipeline signature (to separate sky / smoke / effects)
   static std::set<std::uint64_t> seen;const std::uint64_t sig=(std::uint64_t(k.litchan[1].cel)<<48)|(std::uint64_t(pk.depth_func)<<40)|(std::uint64_t(pk.cull_mode)<<32)|(std::uint64_t(k.num_tev_stages)<<24)|(std::uint64_t(k.num_tex_gens)<<16)|(std::uint64_t(k.has_color0)<<8)|k.alpha_comp0;
   if(seen.insert(sig).second&&seen.size()<64){float sx=0,sy=0;std::fprintf(stderr,"[afx-sig] batch %llu cls %s zfunc %u cull %u tev %u texgens %u color0 %u acomp %u/%u verts %u proj33 %.3f tex_tf %u\n",(unsigned long long)cel.batches,(k.litchan[1].cel&0x40)?"B":"A",pk.depth_func,pk.cull_mode,k.num_tev_stages,k.num_tex_gens,k.has_color0,k.alpha_comp0,k.alpha_comp1,p.vertex_count,p.constants.projection[2][3],(unsigned)k.tex_gens[0].projection);(void)sx;(void)sy;}}cel.lit+=lit;cel.lit_nrm+=lit&&nrm;cel.persp+=persp;cel.zupd+=zupd;cel.opaque+=opaque;cel.pnmtx+=k.has_pos_mtx_idx!=0;
  if(lit&&nrm&&persp&&zupd&&opaque){cel.cand++;cel.cand_verts+=p.vertex_count;cel.cand_pnmtx+=k.has_pos_mtx_idx!=0;cel.cand_tex+=p.primary.valid;}
  if(cel.batches%1000000==0)cel_dump();
  if(cel.batches%200000==0)std::fprintf(stderr,"[cel] batches %llu: lit %.1f%%, lit+normals %.1f%%, perspective %.1f%%, z-update %.1f%%, opaque %.1f%%, PNMTXIDX %.1f%% | candidates %.1f%% of batches, %.1f%% of vertices (PNMTXIDX %.1f%%, textured %.1f%% of them) | NIMBUS_CEL tagged %.1f%% of batches, %.1f%% of vertices | NIMBUS_AFX class A %.2f%%, B %.2f%% of batches\n",
   (unsigned long long)cel.batches,100.0*cel.lit/cel.batches,100.0*cel.lit_nrm/cel.batches,100.0*cel.persp/cel.batches,100.0*cel.zupd/cel.batches,100.0*cel.opaque/cel.batches,100.0*cel.pnmtx/cel.batches,
   100.0*cel.cand/cel.batches,cel.verts?100.0*cel.cand_verts/cel.verts:0.0,cel.cand?100.0*cel.cand_pnmtx/cel.cand:0.0,cel.cand?100.0*cel.cand_tex/cel.cand:0.0,100.0*cel.tagged/cel.batches,cel.verts?100.0*cel.tagged_verts/cel.verts:0.0,100.0*cel.fx_a/cel.batches,100.0*cel.fx_b/cel.batches);}
 // SAGAS_FRAME_DIGEST=1 (replays): the EFB colour just before every display (XFB) copy is read back (aurora plane
 // capture) and hashed in frame order - the pixel-level exactness test for renderer changes that alter the draw plans
 // themselves (batching, shaders), which the plan digest cannot judge. GPU thread only.
// HD movies (GPU thread): the decoded frame the game is on replaces its picture at present (movie_player.hpp).
 s::MoviePlayer movies;wgpu::Texture movie_tex,movie_y,movie_u,movie_v;wgpu::TextureView movie_view;std::uint32_t movie_w=0,movie_h=0;int movie_frame=-1;bool movie_on=false;
 wgpu::RenderPipeline movie_pipe;wgpu::BindGroup movie_bind;wgpu::Sampler movie_samp;
 // BT.709 limited range YUV -> RGBA (the integer constants of the old CPU path / 256); luma per texel, chroma bilinear.
 static constexpr const char* kMovieWgsl=
#if defined(__ANDROID__)
 // 2.2 MOVIE (Android, 2026-11-16): the pass writes the picture at the screen's size (movie_fit), so luma is sampled through uv like chroma
 R"(
@group(0) @binding(0) var ty: texture_2d<f32>;
@group(0) @binding(1) var tu: texture_2d<f32>;
@group(0) @binding(2) var tv: texture_2d<f32>;
@group(0) @binding(3) var smp: sampler;
struct VO { @builtin(position) pos: vec4f, @location(0) uv: vec2f };
@vertex fn vs(@builtin(vertex_index) i: u32) -> VO {
  let p = vec2f(f32((i << 1u) & 2u), f32(i & 2u));
  var o: VO; o.pos = vec4f(p * 2.0 - 1.0, 0.0, 1.0); o.uv = vec2f(p.x, 1.0 - p.y); return o;
}
@fragment fn fs(in: VO) -> @location(0) vec4f {
  let y = textureSample(ty, smp, in.uv).r * 255.0 - 16.0;
  let u = textureSample(tu, smp, in.uv).r * 255.0 - 128.0;
  let v = textureSample(tv, smp, in.uv).r * 255.0 - 128.0;
  let c = 1.1640625 * y;
  let rgb = vec3f(c + 1.79296875 * v, c - 0.21484375 * u - 0.53125 * v, c + 2.11328125 * u) / 255.0;
  return vec4f(clamp(rgb, vec3f(0.0), vec3f(1.0)), 1.0);
}
)";
#else
 R"(
@group(0) @binding(0) var ty: texture_2d<f32>;
@group(0) @binding(1) var tu: texture_2d<f32>;
@group(0) @binding(2) var tv: texture_2d<f32>;
@group(0) @binding(3) var smp: sampler;
struct VO { @builtin(position) pos: vec4f, @location(0) uv: vec2f };
@vertex fn vs(@builtin(vertex_index) i: u32) -> VO {
  let p = vec2f(f32((i << 1u) & 2u), f32(i & 2u));
  var o: VO; o.pos = vec4f(p * 2.0 - 1.0, 0.0, 1.0); o.uv = vec2f(p.x, 1.0 - p.y); return o;
}
@fragment fn fs(in: VO) -> @location(0) vec4f {
  let y = textureLoad(ty, vec2i(in.pos.xy), 0).r * 255.0 - 16.0;
  let u = textureSample(tu, smp, in.uv).r * 255.0 - 128.0;
  let v = textureSample(tv, smp, in.uv).r * 255.0 - 128.0;
  let c = 1.1640625 * y;
  let rgb = vec3f(c + 1.79296875 * v, c - 0.21484375 * u - 0.53125 * v, c + 2.11328125 * u) / 255.0;
  return vec4f(clamp(rgb, vec3f(0.0), vec3f(1.0)), 1.0);
}
)";
#endif
 // AOT precompile: the movie pipeline and its shader module belong to every game's boot set: created by
 // pre_gate() before the lock. (They used to be created at the first movie frame, in the middle of play.)
 void movie_prepare(){
  auto& dev=aurora::webgpu::g_device;if(movie_pipe||!dev)return;
  wgpu::ShaderSourceWGSL src;src.code=kMovieWgsl;const wgpu::ShaderModuleDescriptor md{.nextInChain=&src,.label="HD movie YUV"};const auto mod=nimbus::pipes::timed_module(nimbus::pipes::kPost, "movie", [&] { return dev.CreateShaderModule(&md); });
  const wgpu::ColorTargetState target{.format=wgpu::TextureFormat::RGBA8Unorm};
  const wgpu::FragmentState frag{.module=mod,.entryPoint="fs",.targetCount=1,.targets=&target};
  const wgpu::RenderPipelineDescriptor pd{.label="HD movie YUV",.vertex={.module=mod,.entryPoint="vs"},.primitive={.topology=wgpu::PrimitiveTopology::TriangleList},.fragment=&frag};
  movie_pipe=nimbus::pipes::timed(nimbus::pipes::kPost, "movie", nullptr, 0, [&] { return dev.CreateRenderPipeline(&pd); });
  const wgpu::SamplerDescriptor sd{.label="HD movie chroma",.magFilter=wgpu::FilterMode::Linear,.minFilter=wgpu::FilterMode::Linear};movie_samp=dev.CreateSampler(&sd);}
 // 2.2 MOVIE (Android only, 2026-11-16, RG Slide: the full-size pass cost it the game's full speed): the YUV->RGBA pass writes the source
 // fitted into the native framebuffer (aspect kept, never larger than the source); the present shrinks the picture to the screen anyway, so the
 // result is the same single bilinear minification. Desktop: the source size, as before.
 static void movie_fit(std::uint32_t w,std::uint32_t h,std::uint32_t& ow,std::uint32_t& oh){
  ow=w;oh=h;
#if defined(__ANDROID__)
  const auto ws=aurora::window::get_window_size();const std::uint32_t fw=ws.native_fb_width,fh=ws.native_fb_height;
  if(fw&&fh&&(w>fw||h>fh)){if(std::uint64_t(w)*fh>std::uint64_t(h)*fw){ow=fw;oh=std::max<std::uint32_t>(1,std::uint32_t(std::uint64_t(h)*fw/w));}else{oh=fh;ow=std::max<std::uint32_t>(1,std::uint32_t(std::uint64_t(w)*fh/h));}}
#endif
 }
 std::uint32_t movie_ow=0,movie_oh=0;
 void movie_textures(std::uint32_t w,std::uint32_t h){
  auto& dev=aurora::webgpu::g_device;
  auto tex=[&](std::uint32_t tw,std::uint32_t th,wgpu::TextureFormat f,wgpu::TextureUsage u,const char* label){const wgpu::TextureDescriptor td{.label=label,.usage=u,.dimension=wgpu::TextureDimension::e2D,.size={tw,th,1},.format=f,.mipLevelCount=1,.sampleCount=1};return dev.CreateTexture(&td);};
  const auto plane=wgpu::TextureUsage::TextureBinding|wgpu::TextureUsage::CopyDst;
  movie_y=tex(w,h,wgpu::TextureFormat::R8Unorm,plane,"HD movie Y");movie_u=tex((w+1)/2,(h+1)/2,wgpu::TextureFormat::R8Unorm,plane,"HD movie U");movie_v=tex((w+1)/2,(h+1)/2,wgpu::TextureFormat::R8Unorm,plane,"HD movie V");
  movie_fit(w,h,movie_ow,movie_oh);
  movie_tex=tex(movie_ow,movie_oh,wgpu::TextureFormat::RGBA8Unorm,wgpu::TextureUsage::TextureBinding|wgpu::TextureUsage::RenderAttachment,"HD movie frame");movie_view=movie_tex.CreateView();
  movie_prepare();   // a no-op after boot (pre_gate created it); a creation here after the lock would abort
  const wgpu::BindGroupEntry ent[4]={{.binding=0,.textureView=movie_y.CreateView()},{.binding=1,.textureView=movie_u.CreateView()},{.binding=2,.textureView=movie_v.CreateView()},{.binding=3,.sampler=movie_samp}};
  const wgpu::BindGroupDescriptor bd{.label="HD movie YUV",.layout=movie_pipe.GetBindGroupLayout(0),.entryCount=4,.entries=ent};movie_bind=dev.CreateBindGroup(&bd);
  movie_w=w;movie_h=h;movie_frame=-1;}
 void update_movie_override(){
  if(!movies.movies())return;
  menu.movie_pack=movies.movies();const bool on=menu.hd_movies();movies.set_enabled(on);
  s::MoviePlayer::Planes pl;
  if(!on||!movies.current(&pl)){if(movie_on){if(aurora::webgpu::present_override().texture.Get()==movie_tex.Get())aurora::webgpu::set_present_override({});movie_on=false;}return;}   /* 2.2 MOVIE: clear only our own frame (PSP / PS2 have just set the console picture) */
  {std::uint32_t ow,oh;movie_fit(pl.width,pl.height,ow,oh);if(!movie_tex||movie_w!=pl.width||movie_h!=pl.height||movie_ow!=ow||movie_oh!=oh)movie_textures(pl.width,pl.height);}
  if(pl.frame!=movie_frame){
   auto& q=aurora::webgpu::g_queue;const std::uint32_t w=pl.width,h=pl.height,cw=(w+1)/2,ch=(h+1)/2;
   auto put=[&](const wgpu::Texture& t,const std::uint8_t* px,std::uint32_t tw,std::uint32_t th){const wgpu::TexelCopyTextureInfo dst{.texture=t,.mipLevel=0,.origin={0,0,0},.aspect=wgpu::TextureAspect::All};
    const wgpu::TexelCopyBufferLayout layout{.offset=0,.bytesPerRow=tw,.rowsPerImage=th};const wgpu::Extent3D ext{tw,th,1};q.WriteTexture(&dst,px,std::size_t(tw)*th,&layout,&ext);};
   put(movie_y,pl.y,w,h);put(movie_u,pl.u,cw,ch);put(movie_v,pl.v,cw,ch);
   const wgpu::RenderPassColorAttachment att{.view=movie_view,.loadOp=wgpu::LoadOp::Clear,.storeOp=wgpu::StoreOp::Store,.clearValue={0,0,0,1}};
   const wgpu::RenderPassDescriptor rp{.label="HD movie YUV",.colorAttachmentCount=1,.colorAttachments=&att};
   auto enc=aurora::webgpu::g_device.CreateCommandEncoder();auto pass=enc.BeginRenderPass(&rp);pass.SetPipeline(movie_pipe);pass.SetBindGroup(0,movie_bind);pass.Draw(3);pass.End();
   const auto cb=enc.Finish();q.Submit(1,&cb);movie_frame=pl.frame;
   static const bool trace=NIMBUS_DEVENV("SAGAS_TRACE_MOVIES")!=nullptr;static unsigned shown=0;
   if(trace&&++shown%60==1)std::fprintf(stderr,"[movies] HD frame %d shown (%u HD frames so far)\n",pl.frame,shown);}
  aurora::webgpu::set_present_override({.texture=movie_tex,.view=movie_view,.size={movie_ow,movie_oh,1},.format=wgpu::TextureFormat::RGBA8Unorm,.sampler=aurora::webgpu::present_source().sampler});
  movie_on=true;
 }
 // Frame interpolation ("60 fps look", SAGAS_INTERP=1 or the Video setting; GPU thread). After the idea of
 // CubeEvil4 (Andiweli, github.com/Andiweli/CubeEvil4-Android, MIT): a 30 fps game shows each picture for two VI
 // fields. With this on, a new picture's draws and copies are held; at its present the frame is first drawn with
 // every 3D draw's matrices (position/normal rows, projection, XF matrix rows) halfway between the previous
 // picture's matching draw and its own, and shown at once; the real picture is drawn next and shown on the
 // following field. Draws match by signature (pipeline, counts, textures), taking the first unused one in order
 // when it lies near, else the nearest of the first eight. A camera cut (few draws matched, or most of them turned
 // more than ~20 degrees) shows no in-between picture. The game, the GX stream and the digests are untouched.
 struct IpRec{std::uint64_t sig=0;float t[3]{};bool persp=false;gc::VertexShaderConstants k{};std::size_t vtx_at=0,vtx_n=0;std::uint32_t stride=0;bool compact=false;};
 gc::PlanVertices ip_vtx_blend;std::vector<float> ip_vtx_prev,ip_vtx_cur;std::uint64_t ip_vertex_blends=0;
 std::vector<Job> ip_frame;std::vector<IpRec> ip_prev,ip_cur;std::vector<std::uint8_t> ip_used;std::vector<std::uint64_t> ip_sigs;std::vector<int> ip_match_of;
 std::unordered_map<std::uint64_t,std::vector<std::uint32_t>> ip_by_sig;
 bool ip_pending=false;std::uint32_t ip_pending_addr=0;int ip_fast=0;
 // Pacing follows the simulation clock, as in ZeldaWWHDRecomp. Every 0.5 s
 // sample (overlay) with the GPU thread nearly saturated or the game below its frame rate counts as overloaded; 3 of
 // the last 8 pause the in-between pictures for a hold (3 s, doubled after a relapse within 10 s of resuming, at most
 // 60 s). A single hitch does not count. SAGAS_INTERP_PACING=0 turns it off.
 unsigned ip_load_bits=0;double ip_pause_until=0,ip_resumed_at=-1e9,ip_hold=3.0;bool ip_paused=false;
 static double ip_now(){return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();}
 void ip_pace_sample(double game_fps,double gpu_load){
  static const bool on=!(std::getenv("SAGAS_INTERP_PACING")&&std::getenv("SAGAS_INTERP_PACING")[0]=='0');
  if(!on||!ip_active)return;const double t=ip_now();
  if(ip_paused){if(t>=ip_pause_until){ip_paused=false;ip_resumed_at=t;ip_load_bits=0;std::fprintf(stderr,"[interp-pace] in-between pictures back\n");}return;}
  const double target=menu.target_fps();
  const bool over=gpu_load>0.92||(game_fps>1&&game_fps<0.93*target);
  ip_load_bits=((ip_load_bits<<1)|(over?1u:0u))&0xFFu;
  if(__builtin_popcount(ip_load_bits)>=3){
   ip_hold=t-ip_resumed_at<10.0?std::min(60.0,ip_hold*2):3.0;ip_paused=true;ip_pause_until=t+ip_hold;ip_load_bits=0;
   std::fprintf(stderr,"[interp-pace] paused for %.0f s (game %.1f fps of %.0f, GPU thread %.0f%% busy)\n",ip_hold,game_fps,target,gpu_load*100);}
 }
 std::uint64_t ip_pictures=0,ip_cuts=0,ip_draws=0,ip_matched=0;
 static float ip_env(const char* n,float d){const char* e=std::getenv(n);return e&&*e?float(std::atof(e)):d;}
 bool ip_enabled(){static const int env=std::getenv("SAGAS_INTERP")?std::atoi(std::getenv("SAGAS_INTERP")):-1;return env>=0?env!=0:menu.frame_interp();}
 static std::uint64_t ip_signature(const gc::DrawPlan& p){
  XXH3_state_t* st=XXH3_createState();XXH3_64bits_reset(st);
  XXH3_64bits_update(st,&p.pipeline,sizeof p.pipeline);
  const std::uint64_t n[4]={p.vertex_count,p.indices.size(),p.vertex_stride,std::uint64_t(p.texmap_mask)<<1|p.primary.valid};XXH3_64bits_update(st,n,sizeof n);
  if(p.primary.valid)XXH3_64bits_update(st,&p.primary.address,4);
  for(unsigned i=0;i<8;i++)if(p.texmap_mask&(1u<<i))XXH3_64bits_update(st,&p.textures[i].address,4);
  const std::uint64_t h=XXH3_64bits_digest(st);XXH3_freeState(st);return h;}
 static bool ip_perspective(const gc::VertexShaderConstants& k){return k.projection[3][3]==0.f&&k.projection[3][2]!=0.f;}
 int ip_match(std::uint64_t sig,const gc::VertexShaderConstants& k){
  auto it=ip_by_sig.find(sig);if(it==ip_by_sig.end())return -1;
  static const float frac=ip_env("SAGAS_INTERP_NEAR_FRAC",0.25f),abs_=ip_env("SAGAS_INTERP_NEAR",400.f);
  const float t[3]={k.posnormalmatrix[0][3],k.posnormalmatrix[1][3],k.posnormalmatrix[2][3]};
  const float limit=frac*std::sqrt(t[0]*t[0]+t[1]*t[1]+t[2]*t[2])+abs_;
  int best=-1;float best_d=0.f;unsigned looked=0;
  for(const auto i:it->second){if(ip_used[i])continue;const auto& r=ip_prev[i];
   const float dx=r.t[0]-t[0],dy=r.t[1]-t[1],dz=r.t[2]-t[2],d=std::sqrt(dx*dx+dy*dy+dz*dz);
   if(looked++==0&&d<=limit){best=int(i);break;}
   if(d<=limit&&(best<0||d<best_d)){best=int(i);best_d=d;}
   if(looked>=8)break;}
  if(best>=0)ip_used[std::size_t(best)]=1;return best;}
 static bool ip_turned(const gc::VertexShaderConstants& a,const gc::VertexShaderConstants& b){  // a position row turned > ~20 degrees
  for(int r=0;r<3;r++){const float* x=a.posnormalmatrix[r];const float* y=b.posnormalmatrix[r];
   const float lx=std::sqrt(x[0]*x[0]+x[1]*x[1]+x[2]*x[2]),ly=std::sqrt(y[0]*y[0]+y[1]*y[1]+y[2]*y[2]);
   if(lx>0.f&&ly>0.f&&(x[0]*y[0]+x[1]*y[1]+x[2]*y[2])/(lx*ly)<0.94f)return true;}
  return false;}
 static void ip_lerp(float* dst,const float* a,std::size_t n,float s){for(std::size_t i=0;i<n;i++)dst[i]=a[i]+(dst[i]-a[i])*s;}
 // The in-between picture of ip_frame (false: a cut or nothing to place between; nothing drawn).
 bool ip_draw_between(){
  if(ip_prev.empty())return false;
  ip_by_sig.clear();for(std::uint32_t i=0;i<ip_prev.size();i++)ip_by_sig[ip_prev[i].sig].push_back(i);
  ip_used.assign(ip_prev.size(),0);ip_sigs.clear();ip_match_of.clear();
  unsigned d3=0,matched=0,turned=0;
  for(auto& j:ip_frame)if(auto* d=std::get_if<s::PreparedDraw>(&j)){
   const auto& p=d->plan();const auto sig=ip_signature(p);ip_sigs.push_back(sig);int m=-1;
   if(ip_perspective(p.constants)){d3++;m=ip_match(sig,p.constants);if(m>=0){matched++;if(ip_turned(ip_prev[std::size_t(m)].k,p.constants))turned++;}}
   ip_match_of.push_back(m);}
  ip_draws+=d3;ip_matched+=matched;
  if(!d3||matched*2<d3||turned*10>matched*3){ip_cuts++;return false;}
  static const float s_=std::clamp(ip_env("SAGAS_INTERP_T",0.5f),0.f,1.f);
  aurora::gfx::gxcore::lfx_set_in_between(true);  // lighting FX: lights keep their tracking state on this picture
  std::size_t k=0;gc::VertexShaderConstants saved;
  for(auto& j:ip_frame){
   if(auto* d=std::get_if<s::PreparedDraw>(&j)){auto& p=d->plan();const int m=ip_match_of[k++];
    if(m<0){aurora::gfx::gxcore::record_plan_draw(p);continue;}
    const auto& a=ip_prev[std::size_t(m)].k;saved=p.constants;
    ip_lerp(&p.constants.posnormalmatrix[0][0],&a.posnormalmatrix[0][0],6*4,s_);
    ip_lerp(&p.constants.projection[0][0],&a.projection[0][0],4*4,s_);
    ip_lerp(&p.constants.transformmatrices[0][0],&a.transformmatrices[0][0],64*4,s_);
    // vertices the game moved itself (CPU skinning): positions and normals between the two pictures
    const auto& ra=ip_prev[std::size_t(m)];bool swapped=false;
    if(ra.vtx_n&&ra.vtx_n==p.vertices.size()&&ra.stride==p.vertex_stride&&ra.compact==p.compact_vertices&&p.vertex_stride>=12&&
       std::memcmp(ip_vtx_prev.data()+ra.vtx_at,p.vertices.data(),ra.vtx_n*4)!=0){
     static const float vmax=ip_env("SAGAS_INTERP_VMAX",1500.f);
     const std::size_t step=p.vertex_stride/4,n=p.vertex_count;
     const int nrm=p.compact_vertices?gc::compact_vertex_layout(p.pipeline.shader).normal:int(gc::kVertexNormalOffset);
     const float* va=ip_vtx_prev.data()+ra.vtx_at;float max_distance=0.f;
     ip_vtx_blend.assign(p.vertices.begin(),p.vertices.end());
     for(std::size_t v=0;v<n&&max_distance<=vmax;v++){float* b=ip_vtx_blend.data()+v*step;const float* x=va+v*step;
      for(int c=0;c<3;c++){max_distance=std::max(max_distance,std::fabs(b[c]-x[c]));b[c]=x[c]+(b[c]-x[c])*s_;}
      if(nrm>=0)for(int c=0;c<3;c++){float& q=b[nrm/4+c];q=x[nrm/4+c]+(q-x[nrm/4+c])*s_;}}
     if(max_distance<=vmax){p.vertices.swap(ip_vtx_blend);swapped=true;ip_vertex_blends++;}}
    aurora::gfx::gxcore::record_plan_draw(p);p.constants=saved;if(swapped)p.vertices.swap(ip_vtx_blend);}
   else if(auto* c=std::get_if<Copy>(&j))aurora::gfx::gxcore::apply_efb_copy(c->command);}
  aurora::gfx::gxcore::lfx_set_in_between(false);
  ip_pictures++;
  if(ip_pictures%300==1)std::fprintf(stderr,"[interp] %llu in-between pictures, %llu cuts; 3D draws %llu, matched %.1f%%, vertex blends %llu\n",(unsigned long long)ip_pictures,(unsigned long long)ip_cuts,(unsigned long long)ip_draws,ip_draws?100.0*ip_matched/ip_draws:0.0,(unsigned long long)ip_vertex_blends);
  return true;}
 bool ip_active=false;
 void hud_probe(const gc::DrawPlan& p){
  static const bool enabled=NIMBUS_DEVENV("NIMBUS_HUD_PROBE")!=nullptr;
  static const uint64_t start=[] {const char* v=NIMBUS_DEVENV("NIMBUS_HUD_PROBE_START");return v?std::strtoull(v,nullptr,10):300ull;}();
  static uint64_t target=UINT64_MAX;static unsigned captured=0;
  const auto frame=frames.load();
  if(!enabled || frame<start || captured>=256 || p.constants.projection[3][3]==0.f)return;
  if(target==UINT64_MAX)target=frame;
  if(frame!=target)return;
  const std::string stem=output+"/hud-"+std::to_string(captured++);
  if(auto* f=std::fopen((stem+".json").c_str(),"w")){gc::dump_plan_line(f,p,{.frame_index=uint32_t(frame),.draw_index=captured-1});std::fclose(f);}
  if(auto* f=std::fopen((stem+".vertices").c_str(),"wb")){std::fwrite(p.vertices.data(),sizeof(float),p.vertices.size(),f);std::fclose(f);}
  if(auto* f=std::fopen((stem+".indices").c_str(),"wb")){std::fwrite(p.indices.data(),sizeof(uint16_t),p.indices.size(),f);std::fclose(f);}
 }
 // GX thread: a queued raw snapshot becomes a scene here (the resolver and the capture cache are only ever used on this thread).
 std::shared_ptr<s::AgbGpuScene> agb_resolve_raw(const AgbRawSnapshot& raw){return agb_resolve_raw_into(raw,raw.console?agb2_capture_cache:agb_capture_cache);}
 std::shared_ptr<s::AgbGpuScene> agb_resolve_raw_into(const AgbRawSnapshot& raw,std::unique_ptr<s::AgbSceneCaptureCache>& agb_capture_cache){
  if(!raw.block||raw.block->size()<0x18800/4)return {};
  if(!agb_capture_cache)agb_capture_cache=std::make_unique<s::AgbSceneCaptureCache>();
  agb_capture_cache->tier(raw.tier);
  if(raw.memory_epoch&&agb_capture_cache->memory()!=raw.block)agb_capture_cache->memory(raw.block,raw.memory_epoch); // adopt the host's copy: no second copy
  const auto* bytes=reinterpret_cast<const uint8_t*>(raw.block->data());
  NimbusAgbGraphicsSnapshot s{bytes,bytes+0x18000,bytes+0x18400,raw.io.data(),0x18000,1024,1024,raw.io.size(),raw.tick,raw.first,raw.count};
  const auto t0=std::chrono::steady_clock::now();
  auto scene=s::agb_capture_scene(s,raw.resolver,raw.user,agb_capture_cache.get(),raw.memory_epoch,raw.have_versions?raw.versions:nullptr);
  agb_capture_ns.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-t0).count()),std::memory_order_relaxed);agb_capture_spans.fetch_add(1,std::memory_order_relaxed);
  if(!scene){static int shown=0;if(shown++<3)std::fprintf(stderr,"[agb] capture rejected a span (lines %u+%u)\n",raw.first,raw.count);}
  return scene;
 }
 // Host thread: copy the console's memory (shared by epoch), registers and page versions; the GX thread resolves it.
 bool stream_agb_raw(const NimbusAgbGraphicsSnapshot* snapshot,uint64_t memory_epoch,const uint64_t* page_versions,NimbusAgbTileResolver resolver,void* user,unsigned console=0){
  auto& agb_raw_block=console?this->agb2_raw_block:this->agb_raw_block;auto& agb_raw_epoch=console?this->agb2_raw_epoch:this->agb_raw_epoch;
  if(!snapshot||!snapshot->vram||snapshot->vram_bytes<0x18000||!snapshot->palette||snapshot->palette_bytes<1024||!snapshot->oam||snapshot->oam_bytes<1024||!snapshot->io||snapshot->io_bytes<0x60)return false;
  auto raw=std::make_shared<AgbRawSnapshot>();
  if(memory_epoch&&agb_raw_block&&agb_raw_epoch==memory_epoch)raw->block=agb_raw_block;
  else{auto block=std::make_shared<std::vector<uint32_t>>(0x18800/4);auto* b=reinterpret_cast<uint8_t*>(block->data());std::memcpy(b,snapshot->vram,0x18000);std::memcpy(b+0x18000,snapshot->palette,1024);std::memcpy(b+0x18400,snapshot->oam,1024);raw->block=block;if(memory_epoch){agb_raw_block=block;agb_raw_epoch=memory_epoch;}}
  raw->io.assign(snapshot->io,snapshot->io+snapshot->io_bytes);raw->memory_epoch=memory_epoch;raw->tick=snapshot->machine_tick;raw->first=snapshot->first_line;raw->count=snapshot->line_count;
  if(page_versions){std::memcpy(raw->versions,page_versions,sizeof raw->versions);raw->have_versions=true;}
  raw->resolver=resolver;raw->user=user;raw->tier=agb_tier.load(std::memory_order_relaxed);raw->console=console;
  if(failed)return false;
  if(!stream_started.load(std::memory_order_relaxed))start_stream();
  gx_publish();push_marker({fifo_written,0,false,nullptr,std::move(raw)});wake_gx();return !failed;
 }
 void agb_flush(){agb_flush_into(agb_compositor,agb_pending,agb_spans,agb_revision);}
 // 2.2 LOCALPLAY (GO 2026-11-15): GBA LOCAL SHARED-SCREEN VS shows BOTH consoles side by side (the host submits console 2
 // through nimbus_agb_graphics_scene4). Console 2 keeps its last complete frame; the present copies console 1 | console 2 into one picture.
 void agb2_flush(){if(!agb2_compositor)agb2_compositor=std::make_unique<s::AgbCompositor>();agb_flush_into(*agb2_compositor,agb2_pending,agb2_spans,agb2_revision);if(agb2_compositor->complete())agb2_last=agb2_compositor->picture();}
 void agb_present_side_by_side(){present_side_by_side(agb_compositor.picture(),agb2_last);}
 bool local2_side_by_side()const{return agb2_active NIMBUS_PSP2_ACTIVE_OR;}   // 2.2 LOCALPLAY: this window shows two consoles
 // 2.2 LOCALPLAY: both consoles of a one-window LOCAL 2 PLAYERS session in one picture: console 1 | divider | console 2, top-aligned, at the internal
 // resolution of the pictures (same sampler as the single picture, so the filtering and HD tier rules are the single console's). The window's
 // present scales it to the largest size that fits, aspect kept and centred (the content aspect follows the composed size, divider included).
 void present_side_by_side(const aurora::webgpu::TextureWithSampler& a,const aurora::webgpu::TextureWithSampler& b){
  if(!a.texture||!b.texture||a.format!=b.format){aurora::webgpu::set_present_override(a);return;}
  const unsigned gap=std::max(2u,a.size.height/68u);   // the divider: a black column of 1/68 of the picture height (4 px at 272, 2 at 160), never drawn into: textures start cleared
  const unsigned w=a.size.width+gap+b.size.width,h=std::max(a.size.height,b.size.height);
  if(!agb_sbs.texture||agb_sbs.size.width!=w||agb_sbs.size.height!=h||agb_sbs.format!=a.format){
   const wgpu::TextureDescriptor d{.label="local 2 players side by side",.usage=wgpu::TextureUsage::TextureBinding|wgpu::TextureUsage::CopyDst|wgpu::TextureUsage::CopySrc|wgpu::TextureUsage::RenderAttachment,.dimension=wgpu::TextureDimension::e2D,.size={w,h,1},.format=a.format};
   agb_sbs={};agb_sbs.texture=aurora::webgpu::g_device.CreateTexture(&d);agb_sbs.view=agb_sbs.texture.CreateView();agb_sbs.size={w,h,1};agb_sbs.format=a.format;
   menu.content_aspect.store(float(w)/float(h),std::memory_order_relaxed);}   // the window keeps the composed picture's shape
  agb_sbs.sampler=a.sampler;
  auto enc=aurora::webgpu::g_device.CreateCommandEncoder();
  {const wgpu::TexelCopyTextureInfo src{.texture=a.texture};const wgpu::TexelCopyTextureInfo dst{.texture=agb_sbs.texture};const wgpu::Extent3D e{a.size.width,a.size.height,1};enc.CopyTextureToTexture(&src,&dst,&e);}
  {const wgpu::TexelCopyTextureInfo src{.texture=b.texture};const wgpu::TexelCopyTextureInfo dst{.texture=agb_sbs.texture,.origin={a.size.width+gap,0,0}};const wgpu::Extent3D e{b.size.width,b.size.height,1};enc.CopyTextureToTexture(&src,&dst,&e);}
  auto cmd=enc.Finish();aurora::webgpu::g_queue.Submit(1,&cmd);aurora::webgpu::set_present_override(agb_sbs);
 }
 void agb_flush_into(s::AgbCompositor& agb_compositor,std::shared_ptr<s::AgbGpuScene>& agb_pending,std::vector<std::shared_ptr<s::AgbGpuScene>>& agb_spans,std::uint64_t& agb_revision){
  if(agb_pending)agb_spans.push_back(std::move(agb_pending));
  if(agb_spans.empty())return;
  const auto t_build=std::chrono::steady_clock::now();
  auto frame=s::agb_build_frame(agb_spans);
  if(!frame){static int reported=0;if(reported++<2){std::fprintf(stderr,"[agb] frame rejected: %zu spans\n",agb_spans.size());unsigned at=0;for(auto& sp:agb_spans){if(!sp){std::fprintf(stderr,"  null span\n");continue;}std::fprintf(stderr,"  span first %u count %u words %zu memory %zu epoch %llx w11 %u w13 %u hc %u ht %u bins %u\n",sp->first,sp->count,sp->words.size(),sp->memory?sp->memory->size():0,(unsigned long long)sp->memory_epoch,sp->words[11],sp->words[13],sp->words[4],sp->words[5],sp->words[10]);if(++at>6)break;}}agb_spans.clear();fail_at(__LINE__);return;}
  agb_spans.clear();
  const bool classic=menu.look==s::SettingsMenu::Look::Classic;
  const unsigned scale=classic?1u:unsigned(std::clamp(menu.settings.get("agb_scale",3),1,8));
  const unsigned cel_level_now=!classic?unsigned(menu.cel_level()):0u;const unsigned cel=cel_level_now?(cel_level_now|(cel_spares_alpha_obj?256u:0u)):0u;  // cel bands apply at every scale (the lift grades the no-map path too); Classic keeps the original picture
  agb_tier.store(classic?1u:menu.agb_texture_tier(),std::memory_order_relaxed); // the pack's materials follow the texture tier (Auto = internal resolution)
  {static bool armed=false;if(!armed&&(NIMBUS_DEVENV("SAGAS_AGB_PROF")||menu.settings.get("agb_prof",0))){agb_compositor.profile(true);armed=true;std::fprintf(stderr,"[agb-prof] pass timing %s\n",agb_compositor.profiling()?"on":"unavailable (no timestamp queries)");}}
  const auto t_render=std::chrono::steady_clock::now();
  if(!agb_compositor.render(*frame,scale,cel,cel!=0,!classic&&menu.settings.get("texture_pack",1)!=0))fail_at(__LINE__);else agb_revision++;
  {static bool prof=false;static bool checked=false;if(!checked){checked=true;prof=NIMBUS_DEVENV("SAGAS_AGB_PROF")||menu.settings.get("agb_prof",0);s::AgbCompositor::cpu_profile(prof);}
   if(prof){static unsigned n=0;static double build_ms=0,render_ms=0,span_n=0;static size_t mat_n=0;static auto last=std::chrono::steady_clock::now();const auto now=std::chrono::steady_clock::now();
    build_ms+=std::chrono::duration<double,std::milli>(t_render-t_build).count();render_ms+=std::chrono::duration<double,std::milli>(now-t_render).count();span_n+=double(agb_spans.size());mat_n+=frame->materials.size();n++;
    if(now-last>=std::chrono::seconds(1)){const uint64_t cns=agb_capture_ns.exchange(0,std::memory_order_relaxed),cspans=agb_capture_spans.exchange(0,std::memory_order_relaxed);std::fprintf(stderr,"[agb-prof] %ux: %u frames/s, GX thread per frame: build %.2f ms, render(encode+submit) %.2f ms; capture (GX thread) %.2f ms/frame over %.0f spans/frame, materials/frame %zu, material words resident %zu\n",scale,n,build_ms/n,render_ms/n,double(cns)/1e6/n,double(cspans)/n,mat_n/n,agb_compositor.resident_material_words());n=0;build_ms=render_ms=span_n=0;mat_n=0;last=now;}}
   if(agb_compositor.profiling()){static unsigned m=0;if(++m%60==0){double ms[5];if(agb_compositor.read_times(ms))std::fprintf(stderr,"[agb-prof] gpu passes: bg resolve %.2f ms, bg %.2f ms, obj %.2f ms, window %.2f ms, compose %.2f ms\n",ms[0],ms[1],ms[2],ms[3],ms[4]);}}}
  agb_pending.reset();
 }
 void draw_real(s::PreparedDraw& d){
    // 2.0 GS B0: dev switch only (SAGAS_MENU_DRAWS=1). 1.9 appended 300 draw plans (~2.2 MB) to out/menu-draws.jsonl in every GameCube session.
    {static const bool menu_draws=[]{const char* e=NIMBUS_DEVENV("SAGAS_MENU_DRAWS");return e&&e[0]=='1';}();if(menu_draws&&frames>600&&diagnostic_draws++<300){auto* f=std::fopen((output+"/menu-draws.jsonl").c_str(),"a");if(f){gc::dump_plan_line(f,d.plan(),{});std::fclose(f);}}}
const auto start=std::chrono::steady_clock::now();if(!d.finish(gpu_scratch)){fail_at(205);}else{hud_probe(d.plan());if(plan_digest_on)digest_plan(d.plan());{static const bool probe=NIMBUS_DEVENV("NIMBUS_CEL_PROBE");static int shown=0;if(probe&&d.plan().pipeline.shader.litchan[0].cel&&shown++<8)std::fprintf(stderr,"[cel-probe] submit: cel=%u palette=%u subdraws=%zu\n",d.plan().pipeline.shader.litchan[0].cel,d.plan().pipeline.shader.litchan[0].matrix_palette,d.plan().subdraws.size());}if(cel_stats_on)cel_count(d.plan());if(ip_recording)ip_record(d.plan());if(!aurora::gfx::gxcore::record_plan_draw(d.plan()))fail_at(205);else draws++;if(pool_of(*this))plan_pool.give(d.release_plan());}gpu_submit_ns+=std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-start).count();
 }
 void copy_real(Copy& c){
  auto* copy=&c;
  plan_log_copy(copy->command);
  if(frame_digest_on && copy->command.format == 0xf){
   if(!frame_digest_seq) aurora::gfx::plane_capture::set_enabled(true);
   const std::uint32_t seq=frame_digest_seq++;
   if(seq % frame_digest_every == 0u) aurora::gfx::plane_capture::arm({seq,0,0,false});
  }
  aurora::gfx::gxcore::apply_efb_copy(copy->command);copies++;if(copy->command.format==0xf){last_copy=copy->command.dest_address;xfb_frames++;shown_frames.copy(copy->command.dest_address);}}
 // NIMBUS_FRAME_TIME_LOG=file (diagnosis): the time of every presented picture (steady clock, ns), written at exit.
 const char* ft_path=NIMBUS_DEVENV("NIMBUS_FRAME_TIME_LOG");std::vector<std::pair<std::uint64_t,std::uint64_t>> ft_log;
 void present_picture(std::uint32_t addr,bool& in_frame){if(ft_path)ft_log.push_back({frames.load(),IdleMeter::now_ns()});if(frame_digest_on)frame_digest_collect(false);aurora::gfx::gxcore::vtx_reuse_frame();aurora::gfx::gxcore::tex_upload_frame();
    if(xfb_frames!=presented_xfb){presented_xfb=xfb_frames;draw_done_frames++;}if((addr&0x1fffffffu)!=last_present_addr)xfb_flips++;
    if(agb_active){if(agb_revision!=agb_presented_revision){game_frames++;agb_presented_revision=agb_revision;}}else if(!psp_active&&shown_frames.present(addr))game_frames++;aurora::vi::set_next_xfb(addr&0x1fffffffu);last_present_addr=addr&0x1fffffffu;last_present=std::chrono::steady_clock::now();aurora::vi::show_queued_xfb();aurora::vi::set_output_blanked(false);if(agb_active){if(!agb_compositor.complete()){fail_at(__LINE__);return;}if(agb2_active&&agb2_last.texture)agb_present_side_by_side();else aurora::webgpu::set_present_override(agb_compositor.picture());}gc_rumble_tick();NIMBUS_PSP_PRESENT NIMBUS_PS2_PRESENT update_movie_override(); dynres_step();   /* 2.2 MOVIE: after the console pictures, so an HD movie frame wins on every console (PSP / PS2 set their picture every present) */overlay();merged_draws+=aurora::gfx::g_mergedDrawCallCount;aurora_end_frame();in_frame=false;frames++;
#ifndef NIMBUS_FINAL_RELEASE   // 2.2 NOPROF: LIVE.json (dev tools read it) is not written by a final release renderer
    if(frames%30==0)status("running");
#endif
    }
 bool ip_recording=false;
 void ip_record(const gc::DrawPlan& p){IpRec r;r.sig=ip_signature(p);r.k=p.constants;for(int c=0;c<3;c++)r.t[c]=p.constants.posnormalmatrix[c][3];r.persp=ip_perspective(p.constants);
  if(r.persp&&p.vertices.size()<=(1u<<18)){r.vtx_at=ip_vtx_cur.size();r.vtx_n=p.vertices.size();r.stride=p.vertex_stride;r.compact=p.compact_vertices;ip_vtx_cur.insert(ip_vtx_cur.end(),p.vertices.begin(),p.vertices.end());}
  ip_cur.push_back(r);}
 void ip_real_pass(){
  ip_cur.clear();ip_vtx_cur.clear();ip_recording=true;
  for(auto& j:ip_frame){if(auto* d=std::get_if<s::PreparedDraw>(&j))draw_real(*d);else if(auto* c=std::get_if<Copy>(&j))copy_real(*c);}
  ip_recording=false;ip_prev.swap(ip_cur);ip_vtx_prev.swap(ip_vtx_cur);ip_frame.clear();}
 // A present with interpolation on (or still holding pictures): one picture per VI field.
 void ip_present(std::uint32_t addr,bool& in_frame){
  if(ip_frame.empty()){if(ip_pending){ip_pending=false;ip_fast=0;}present_picture(addr,in_frame);return;}  // repeat field: the held real picture
  if(ip_pending){  // the game is faster than 30 fps: the held picture now, no in-between pictures
   ip_pending=false;present_picture(ip_pending_addr,in_frame);ip_fast=std::min(ip_fast+1,8);
   if(!aurora_begin_frame()){fail_at(202);return;}in_frame=true;}
  if(ip_active&&ip_fast<2&&!ip_paused&&ip_draw_between()){
   present_picture(addr,in_frame);if(!aurora_begin_frame()){fail_at(202);return;}in_frame=true;
   ip_real_pass();ip_pending=true;ip_pending_addr=addr;}
  else{ip_real_pass();present_picture(addr,in_frame);}
 }
 // GPU vertex decode: the decoder is chosen once, not during play (decode_select.hpp). The choice moves work between the CPU
 // threads and the GPU; the two decoders produce the same vertices (SAGAS_GPU_DECODE=2 verifies it), but a frame that depends on
 // when the game's own writes are seen can differ between runs of the CPU decoder (Budokai 1 -1030a, frames 18775-18781).
 //  - Start-up: stored answers (user/decode-probe.txt, per internal scale, valid for this GPU, driver files and renderer
 //    build) are used as they are. Without one for the scale in use, a short test runs on the loading screen (a synthetic
 //    frame timed with each decoder, DecodeBench) and its answer is stored. A scale chosen later in F1 that has no answer
 //    is tested the same way, once. F1 > Video > Vertex decoding: Auto / GPU / CPU, and "Measure again".
 //  - A change of decoder (a setting, a new answer, the test hook) is requested here and applied by the decode thread at its
 //    next present, in stream order (decode_boundary): every draw before that present was decided under the old decoder,
 //    every draw after it under the new one.
 //  - SAGAS_GPU_DECODE=0 / 1 / 2 pins the decoder for the run and is not touched (benchmarks and gates).
 bool gpu_decode_unusable=false;  // the device did not take the decode shaders (run(): CPU decode only)
 s::DecodeSelect dsel;bool dsel_ready=false;
 bool decode_gpu=true;                // the decoder asked for last (GPU thread)
 bool decode_started=false;           // decode_init has chosen the first decoder
 std::atomic<int> decode_want{-1};    // asked for, not yet applied by the decode thread: 1 GPU, 0 CPU
 bool decode_measuring=false,decode_measure_wanted=false,decode_startup_test=false;
 int decode_mode_seen=-1;unsigned decode_scale_seen=0;std::string loading_note;
 bool decode_async_switch=false;      // NIMBUS_DECODE_ASYNC_SWITCH=1 (diagnosis): flip on the GPU thread at once, as the old probe did
 std::vector<std::pair<std::uint64_t,char>> decode_hook;std::size_t decode_hook_next=0;  // NIMBUS_DECODE_SCHEDULE (test hook)
 unsigned decode_scale_key(){return internal_scale;}
 bool decode_igpu()const{return aurora::webgpu::g_adapterInfo.adapterType==wgpu::AdapterType::IntegratedGPU;}
 // Applies the decoder now: only where the decode thread is not running draws (start-up) or from decode_boundary.
 void decode_apply(bool gpu){decode_gpu=gpu;gc::gpu_decode_set_block(gc::kGpuDecodeBlockLoad,!gpu);}
 // The decode thread, at a present (stream order): the requested decoder takes over. Nothing else needs resetting: a run that switched
 // every 250 presented frames for a whole recording gave the frames of the pinned decoders, with and without a reset of the
 // GPU path's caches and the GPU copy of guest RAM.
 void decode_boundary(){
  const int w=decode_want.exchange(-1,std::memory_order_acq_rel);if(w<0)return;
  gc::gpu_decode_set_block(gc::kGpuDecodeBlockLoad,w==0);
 }
 // The GPU thread asks for a decoder (applied at the decode thread's next present).
 void decode_request(bool gpu,const char* why){
  if(gpu==decode_gpu&&decode_want.load()<0)return;
  decode_gpu=gpu;
  if(decode_async_switch)gc::gpu_decode_set_block(gc::kGpuDecodeBlockLoad,!gpu);else decode_want.store(gpu?1:0,std::memory_order_release);
  std::fprintf(stderr,"[gx] vertex decode: %s decoder from the next frame (%s)\n",gpu?"GPU":"CPU",why);
 }
 // What the settings and the stored answers say for the scale in use. Auto without an answer: at start-up the GPU decoder, except
 // on an integrated GPU at 3x and up (the GPU limits the game there) - what Auto did before it was measured; later (a new
 // resolution, measured next) the decoder in use stays until the answer is there.
 bool decode_wanted_gpu(const s::DecodeAnswer** shown=nullptr){
  const int mode=menu.settings.get("decode",0);
  const s::DecodeAnswer* a=dsel_ready?dsel.find(decode_scale_key()):nullptr;if(shown)*shown=a;
  if(mode==s::DecodeSelect::Gpu)return true;if(mode==s::DecodeSelect::Cpu)return false;
  if(a)return a->gpu;
  if(decode_started)return decode_gpu;
  return !(decode_igpu()&&decode_scale_key()>=3);
 }
 void decode_resolve(const char* why){if(!gc::gpu_decode_auto()||gpu_decode_unusable)return;decode_request(decode_wanted_gpu(),why);}
 void decode_status(){  // the F1 text
  const s::DecodeAnswer* a=nullptr;const bool gpu=decode_wanted_gpu(&a);
  menu.decode_ui.pinned=!gc::gpu_decode_auto();
  menu.decode_ui.info=s::DecodeSelect::describe(menu.settings.get("decode",0),s::DecodeSelect::env_pin(),!gpu_decode_unusable,a,decode_scale_key(),decode_measuring,
   decode_measure_wanted&&!a&&menu.settings.get("decode",0)==s::DecodeSelect::Auto,gpu);
 }
 std::string decode_key_text(){
  const auto& ai=aurora::webgpu::g_adapterInfo;
  std::string t="adapter="+std::string(std::string_view{ai.device})+"|"+std::string(std::string_view{ai.description})+"|"+std::to_string(ai.vendorID)+":"+std::to_string(ai.deviceID);
  t+="|backend="+backend+"|files="+gpu_fingerprint()+"|"+s::DecodeSelect::build_id();return t;}
 void decode_init(const std::string& user){
  decode_async_switch=std::getenv("NIMBUS_DECODE_ASYNC_SWITCH")&&std::getenv("NIMBUS_DECODE_ASYNC_SWITCH")[0]=='1';
  if(const char* h=std::getenv("NIMBUS_DECODE_SCHEDULE")){  // "300:c,600:g,900:a,1200:m,1500:4" - at presented frame N: set the F1 option to CPU / GPU / Auto, press Measure again, or pick internal scale 4
   std::istringstream in(h);std::string tok;while(std::getline(in,tok,',')){const auto c=tok.find(':');if(c==std::string::npos||c+1>=tok.size())continue;decode_hook.push_back({std::strtoull(tok.c_str(),nullptr,10),tok[c+1]});}}
  if(!gc::gpu_decode_auto()){
   std::fprintf(stderr,"[gx] vertex decode: pinned by SAGAS_GPU_DECODE=%s for this run; no test, no switching\n",std::getenv("SAGAS_GPU_DECODE"));decode_status();return;}  // F1 shows the option disabled, with the reason
  if(gpu_decode_unusable){decode_status();return;}
  dsel.load(user,decode_key_text());dsel_ready=true;decode_scale_seen=decode_scale_key();decode_mode_seen=menu.settings.get("decode",0);
  const s::DecodeAnswer* a=dsel.find(decode_scale_key());
  if(dsel.dropped_old_answers())std::fprintf(stderr,"[gx] vertex decode: the stored answers were made for another GPU, driver, renderer build or settings; testing again\n");
  decode_apply(decode_wanted_gpu());decode_started=true;
  if(a)std::fprintf(stderr,"[gx] vertex decode: stored answer for %ux (GPU %.2f ms vs CPU %.2f ms per frame, %s): %s decoder; no test (%s)\n",
   a->scale,a->gpu_ms,a->cpu_ms,a->gpu?"GPU decoder":"CPU decoder",decode_gpu?"GPU":"CPU",dsel.path().c_str());
  else if(!decode_test_applies())std::fprintf(stderr,"[gx] vertex decode: not a GameCube game; no test\n");
  else if(decode_mode_seen==s::DecodeSelect::Auto){decode_startup_test=true;decode_measure_wanted=true;
   std::fprintf(stderr,"[gx] vertex decode: no stored answer for %ux on this GPU (%.*s); testing on the loading screen (about a second, once)\n",
    decode_scale_key(),int(aurora::webgpu::g_adapterInfo.device.length),aurora::webgpu::g_adapterInfo.device.data);}
  else std::fprintf(stderr,"[gx] vertex decode: F1 setting is %s; no test\n",decode_mode_seen==s::DecodeSelect::Gpu?"GPU":"CPU");
  decode_status();
 }
 // The test (GPU thread, between frames): a synthetic frame timed with each decoder at the internal resolution in use.
 // ui draws the screen the player looks at meanwhile (the loading screen, or the menu).
 // The test times GX vertex decoding, which only GameCube games use: a PSP, PS2 or GBA game never runs it (it cost
 // every such game about a second on its first start and created a GX pipeline those games never draw with).
 static bool decode_test_applies(){
  static const bool on=[]{const char* g=std::getenv("NIMBUS_GAME_ID");if(!g||!*g)return true;const auto sys=nimbus::sagas::input::system_of(g);
   return !(sys==nimbus::sagas::input::System::PSP||sys==nimbus::sagas::input::System::PS2||sys==nimbus::sagas::input::System::GBA);}();return on;}
 void decode_measure(const std::function<void()>& ui){
  decode_measure_wanted=false;decode_startup_test=false;
  if(!decode_test_applies())return;
  if(!dsel_ready||gpu_decode_unusable)return;
  const unsigned sc=decode_scale_key();decode_measuring=true;decode_status();
  std::fprintf(stderr,"[gx] vertex decode test at %ux: timing a synthetic frame with each decoder...\n",sc);
  s::DecodeBench bench;
  const auto r=bench.run([&]{return aurora_begin_frame();},[&]{ui();aurora_end_frame();});
  decode_measuring=false;loading_note.clear();
  aurora::gfx::set_preserve_efb_between_frames(true);  // the next pass clears the EFB as the very first one did (the test's pixels and depth leave nothing behind)
  if(!r.ok){
   std::fprintf(stderr,"[gx] vertex decode test at %ux failed (%s); keeping the %s decoder, not stored, tested again at the next start\n",sc,r.why.c_str(),decode_gpu?"GPU":"CPU");decode_status();return;}
  const s::DecodeAnswer a{sc,r.gpu_ms,r.cpu_ms,r.rec_cpu_ms,s::DecodeSelect::pick_gpu(r.gpu_ms,r.cpu_ms,r.rec_cpu_ms)};
  std::fprintf(stderr,"[gx] vertex decode test at %ux: GPU %.2f ms vs CPU %.2f ms per frame -> %s decoder (%u batches, %u of them on the GPU decode; GX %.2f, decode GPU %.2f / CPU %.2f, render GPU %.2f / CPU %.2f ms; %u frames, %.2f s; per run GPU/CPU %s)\n",
   sc,r.gpu_ms,r.cpu_ms,a.gpu?"GPU":"CPU",r.batches,r.gpu_pieces,r.gx_ms,r.dec_gpu_ms,r.dec_cpu_ms,r.rec_gpu_ms,r.rec_cpu_ms,r.frames,r.seconds,r.reps.c_str());
  dsel.put(a);std::fprintf(stderr,"[gx] vertex decode: answer for %ux stored in %s\n",sc,dsel.path().c_str());
  decode_resolve("measured");decode_status();
 }
 // Start-up: on the loading screen, before the host is released (the game has drawn nothing yet).
 void decode_startup(const std::function<void()>& ui){if(decode_startup_test&&decode_measure_wanted){loading_note="Measuring vertex decoding on first launch";decode_measure([&]{ui();});}}
 // Every presented picture (GPU thread, overlay): the F1 setting, the resolution, the Measure again button, the test hook.
 void decode_auto_step(){
  if(!dsel_ready||decode_measuring)return;
  if(decode_hook_next<decode_hook.size()&&frames.load()>=decode_hook[decode_hook_next].first){  // the hook does what the F1 menu does
   const char c=decode_hook[decode_hook_next++].second;
   if(c=='g')menu.settings.set("decode",1);else if(c=='c')menu.settings.set("decode",2);else if(c=='a')menu.settings.set("decode",0);else if(c=='m')menu.decode_ui.measure_request=true;else if(c>='1'&&c<='6')menu.set_scale(unsigned(c-'0'));
   std::fprintf(stderr,"[gx] vertex decode: test hook '%c' at presented frame %llu\n",c,(unsigned long long)frames.load());}
  const int mode=menu.settings.get("decode",0);
  if(mode!=decode_mode_seen){decode_mode_seen=mode;decode_resolve("F1 setting");decode_status();}
  const unsigned sc=decode_scale_key();
  if(sc!=decode_scale_seen){decode_scale_seen=sc;
   if(mode==s::DecodeSelect::Auto&&!dsel.find(sc)&&!menu.dynamic_resolution())decode_measure_wanted=true;
   decode_resolve("resolution changed");decode_status();}
  if(menu.decode_ui.measure_request){menu.decode_ui.measure_request=false;decode_measure_wanted=true;decode_status();}
 }
 // Dynamic resolution (Video setting; GPU thread, once per presented picture): dynamic_resolution.hpp decides from
 // the game frame rate and the time this thread spent blocked on the GPU (wall - waiting for work - own CPU time).
 s::DynamicResolution dynres;bool dr_on=false;std::uint64_t dr_wall0=0,dr_idle0=0,dr_cpu0=0;double dr_blocked_s=0;
 static std::uint64_t thread_cpu_ns(){timespec t{};clock_gettime(CLOCK_THREAD_CPUTIME_ID,&t);return std::uint64_t(t.tv_sec)*1000000000ull+std::uint64_t(t.tv_nsec);}
 void dynres_step(){
  if(!menu.dynamic_resolution()){if(dr_on){dr_on=false;menu.apply_scale(menu.scale_setting());}return;}
  const std::uint64_t wall=IdleMeter::now_ns(),idle=gpu_idle_ns.idle_ns.load(),cpu=thread_cpu_ns();
  const double t=wall/1e9;const int top=int(menu.scale_setting());
  if(!dr_on||dynres.top()!=top){dynres.start(top,t);dr_on=true;dr_blocked_s=0;menu.apply_scale(unsigned(top));dr_wall0=wall;dr_idle0=idle;dr_cpu0=cpu;return;}
  const double dw=double(wall-dr_wall0),di=double(idle-dr_idle0),dc=double(cpu-dr_cpu0);
  dr_blocked_s+=std::max(0.0,dw-di-dc)/1e9;dr_wall0=wall;dr_idle0=idle;dr_cpu0=cpu;
  std::string why;const double level=dynres.update(t,xfb_flips.load(),dr_blocked_s,menu.target_fps(),!menu.open&&!controls.paused,&why);
  if(!why.empty())std::fprintf(stderr,"[gx] %s\n",why.c_str());
  menu.apply_efb_scale(level);}
 bool msaa_migrated=false;
 bool backend_reset=false;  // an old build's saved "backend" choice was set back to Auto (2.2: no toast and no menu row any more; the key stays harmless)
 bool frame_digest_on=NIMBUS_DEVENV("SAGAS_FRAME_DIGEST")&&NIMBUS_DEVENV("SAGAS_FRAME_DIGEST")[0]=='1';
 std::uint32_t frame_digest_seq=0;std::vector<std::pair<std::uint32_t,std::uint64_t>> frame_hashes;
 // Read the diagnostic interval once per session. Frames between samples
 // still advance the checkpoint number.
 const std::uint32_t frame_digest_every=[] {
  const char* e=NIMBUS_DEVENV("SAGAS_FRAME_DIGEST_EVERY");
  const long n=e ? std::strtol(e,nullptr,10) : 1;
  return n > 1 && std::uint64_t(n) <= UINT32_MAX ? std::uint32_t(n) : 1u;
 }();
 long d_from=-1,d_to=-1,d_step=1;
 bool d_init=false;
 void frame_digest_collect(bool drain){
  namespace pc=aurora::gfx::plane_capture;
  for(int i=0;i<(drain?2000:1);i++){const bool idle=pc::poll();for(auto& set:pc::take_completed())if(set.has_color){frame_hashes.push_back({set.key.f,XXH3_64bits(set.color.data(),set.color.size())});
    // SAGAS_FRAME_DUMP=N or A-B/S (frames A..B every S): raw RGBA to SAGAS_FRAME_DUMP_PATH (may hold %ld = frame number)
    if(!d_init){d_init=true;if(const char* e=NIMBUS_DEVENV("SAGAS_FRAME_DUMP")){char* q;d_from=std::strtol(e,&q,10);d_to=d_from;if(*q=='-')d_to=std::strtol(q+1,&q,10);if(*q=='/')d_step=std::max(1L,std::strtol(q+1,&q,10));}}
    const long fno=long(set.key.f);
    if(d_from>=0&&fno>=d_from&&fno<=d_to&&(fno-d_from)%d_step==0){const char* pat=NIMBUS_DEVENV("SAGAS_FRAME_DUMP_PATH")?NIMBUS_DEVENV("SAGAS_FRAME_DUMP_PATH"):"frame-%ld.rgba";char path[1024];std::snprintf(path,sizeof path,pat,fno);
     if(FILE* df=std::fopen(path,"wb")){std::fprintf(stderr,"[gx] frame %ld dumped: %ux%u\n",fno,set.color_w,set.color_h);std::fwrite(set.color.data(),1,set.color.size(),df);std::fclose(df);}}}
   if(!drain||idle)break;std::this_thread::sleep_for(std::chrono::milliseconds(1));}
 }
 std::uint64_t frame_digest(){std::sort(frame_hashes.begin(),frame_hashes.end());XXH3_state_t* st=XXH3_createState();XXH3_64bits_reset(st);
  for(const auto& [f,h]:frame_hashes){XXH3_64bits_update(st,&f,sizeof f);XXH3_64bits_update(st,&h,sizeof h);}const std::uint64_t d=XXH3_64bits_digest(st);XXH3_freeState(st);return d;}
 std::uint64_t plan_digest=0,plan_digest_draws=0;
 // SAGAS_PLAN_LOG=FILE (with SAGAS_PLAN_DIGEST=1): one line per draw ("D") and EFB copy ("C") in GPU order, with a
 // hash per plan part, so the logs of two renderers on one replay diff to the first draw and part that differ.
 // SAGAS_PLAN_LOG_DUMP=N also writes draw N's pipeline key, constants and pixel constants as hex.
 std::FILE* plan_log=[]{const char* f=NIMBUS_DEVENV("SAGAS_PLAN_LOG");return f&&*f?std::fopen(f,"w"):nullptr;}();
 long long plan_log_dump=[]{const char* d=NIMBUS_DEVENV("SAGAS_PLAN_LOG_DUMP");return d&&*d?std::atoll(d):-1ll;}();
 unsigned long long plan_log_draws=0,plan_log_copies=0;
 static unsigned long long plan_hash(const void* d,std::size_t n){return n?(unsigned long long)XXH3_64bits(d,n):0ull;}
 void plan_log_hex(const char* tag,const void* d,std::size_t n){
  std::fprintf(plan_log,"  %s %zu:",tag,n);const auto* b=static_cast<const std::uint8_t*>(d);
  for(std::size_t i=0;i<n;i++)std::fprintf(plan_log,"%s%02x",i%32==0?"\n   ":"",b[i]);std::fprintf(plan_log,"\n");}
 void plan_log_draw(const gc::DrawPlan& p){
  if(!plan_log)return;
  const unsigned long long n=plan_log_draws++;
  XXH3_state_t* t=XXH3_createState();XXH3_64bits_reset(t);
  auto add=[&](const void* d,std::size_t k){if(k)XXH3_64bits_update(t,d,k);};
  add(&p.primary.valid,1);add(&p.primary.address,sizeof p.primary.address);add(&p.primary.size,sizeof p.primary.size);add(&p.primary.format,sizeof p.primary.format);
  add(&p.primary.width,sizeof p.primary.width);add(&p.primary.height,sizeof p.primary.height);add(&p.texmap_mask,sizeof p.texmap_mask);
  const unsigned long long tex=XXH3_64bits_digest(t);XXH3_freeState(t);
  std::fprintf(plan_log,"D %llu f=%llu n=%u s=%u cv=%u v=%016llx i=%016llx pl=%016llx c=%016llx pc=%016llx vp=%016llx sc=%u/%016llx tx=%016llx sm=%016llx\n",
   n,(unsigned long long)frames.load(),unsigned(p.vertex_count),unsigned(p.vertex_stride),unsigned(p.compact_vertices),
   p.gpu_decode?plan_hash(p.gpu_decode->raw.data(),p.gpu_decode->raw.size()):plan_hash(p.vertices.data(),p.vertices.size()*sizeof(float)),plan_hash(digest_indices(p),p.indices.size()*2),
   plan_hash(&p.pipeline,sizeof p.pipeline),plan_hash(&p.constants,sizeof p.constants),plan_hash(&p.pixel_constants,sizeof p.pixel_constants),
   plan_hash(p.viewport,sizeof p.viewport),unsigned(p.scissor_rect_count),plan_hash(p.scissor_rects,sizeof(p.scissor_rects[0])*p.scissor_rect_count),
   tex,plan_hash(&p.primary.sampler,sizeof p.primary.sampler));
  if((long long)n==plan_log_dump){plan_log_hex("pipeline",&p.pipeline,sizeof p.pipeline);plan_log_hex("constants",&p.constants,sizeof p.constants);
   plan_log_hex("pixel_constants",&p.pixel_constants,sizeof p.pixel_constants);plan_log_hex("viewport",p.viewport,sizeof p.viewport);
   plan_log_hex("vertices",p.vertices.data(),std::min<std::size_t>(p.vertices.size()*sizeof(float),512));
   std::fprintf(plan_log,"  tex has=%d addr=%08x size=%u fmt=%u %ux%u mask=%x\n",int(p.primary.valid),unsigned(p.primary.address),unsigned(p.primary.size),unsigned(p.primary.format),unsigned(p.primary.width),unsigned(p.primary.height),unsigned(p.texmap_mask));
   for(unsigned i=0;i<8;i++){const auto& t=p.textures[i];if(t.valid)std::fprintf(plan_log,"  tex[%u] addr=%08x size=%u fmt=%u %ux%u tlut=%d %08x fmt=%u n=%u\n",i,unsigned(t.address),unsigned(t.size),unsigned(t.format),unsigned(t.width),unsigned(t.height),int(t.has_tlut),unsigned(t.tlut_address),unsigned(t.tlut_format),unsigned(t.tlut_entries));}}
 }
 void plan_log_copy(const gc::EfbCopyCommand& k){
  if(!plan_log)return;
  std::fprintf(plan_log,"C %llu f=%llu dest=%08x bytes=%u fmt=%x src=%u,%u %ux%u clear=%d half=%d xfb=%d int=%d gamma=%u\n",
   plan_log_copies++,(unsigned long long)frames.load(),k.dest_address,k.byte_size,k.format,k.src_x,k.src_y,k.width,k.height,
   int(k.clear),int(k.half_scale),int(k.copy_to_xfb),int(k.is_intensity),unsigned(k.gamma));
 }
 // SAGAS_REUSE_STATS=1 (diagnostic only, no effect on output): of the full plans (draws after a state change), how
 // many repeat the state of an earlier full plan in the same frame - everything but the geometry and the matrix rows
 // a rebatch reloads. Sizes a plan-reuse cache. Printed once a second as [reuse].
 static bool reuse_stats_on(){static const bool on=NIMBUS_DEVENV("SAGAS_REUSE_STATS")&&NIMBUS_DEVENV("SAGAS_REUSE_STATS")[0]=='1';return on;}
 struct ReuseStats{std::unordered_map<std::uint64_t,std::uint32_t> seen;std::uint64_t plans=0,merged=0,repeat=0,repeat_prev=0,frames=0,distinct=0,last_sig=0;
  std::chrono::steady_clock::time_point t=std::chrono::steady_clock::now();}reuse;
 static std::uint64_t reuse_sig(const gc::DrawPlan& p){
  XXH3_state_t* st=XXH3_createState();XXH3_64bits_reset(st);
  auto add=[&](const void* d,std::size_t n){if(n)XXH3_64bits_update(st,d,n);};
  add(&p.pipeline,sizeof p.pipeline);add(&p.pixel_constants,sizeof p.pixel_constants);
  const auto* k=reinterpret_cast<const std::uint8_t*>(&p.constants);
  add(k+offsetof(gc::VertexShaderConstants,projection),offsetof(gc::VertexShaderConstants,texmatrices)-offsetof(gc::VertexShaderConstants,projection));
  add(k+offsetof(gc::VertexShaderConstants,lights),sizeof(gc::VertexShaderConstants)-offsetof(gc::VertexShaderConstants,lights));
  add(p.viewport,sizeof p.viewport);add(&p.scissor_rect_count,1);add(p.scissor_rects,sizeof(p.scissor_rects[0])*p.scissor_rect_count);
  add(&p.primary.valid,1);add(&p.primary.address,4);add(&p.primary.size,4);add(&p.primary.format,4);add(&p.primary.width,4);add(&p.primary.height,4);
  add(&p.texmap_mask,4);add(p.textures,sizeof p.textures);add(&p.primary.sampler,sizeof p.primary.sampler);add(p.samplers,sizeof p.samplers);
  add(p.tmem,sizeof p.tmem);add(p.texcoords,sizeof p.texcoords);add(&p.efb_pixel_format,1);add(&p.efb_z_format,1);add(&p.early_ztest,1);
  add(&p.zslope_valid,1);add(&p.vertex_stride,4);add(&p.compact_vertices,1);
  const std::uint64_t h=XXH3_64bits_digest(st);XXH3_freeState(st);return h;
 }
 void reuse_note(const gc::DrawPlan& p){
  const std::uint64_t sig=reuse_sig(p);reuse.plans++;
  auto [it,fresh]=reuse.seen.try_emplace(sig,0u);if(fresh)reuse.distinct++;else reuse.repeat++;
  if(!fresh&&sig==reuse.last_sig)reuse.repeat_prev++;reuse.last_sig=sig;
 }
 void reuse_frame(){
  reuse.frames++;reuse.seen.clear();reuse.last_sig=0;
  const auto now=std::chrono::steady_clock::now();
  if(now-reuse.t>=std::chrono::seconds(1)){
   const double f=reuse.frames?double(reuse.frames):1.;
   std::fprintf(stderr,"[reuse] %.0f frames: per frame %.1f full plans, %.1f merged into the open batch, %.1f repeat an earlier full plan's state (%.1f the one just before), %.1f distinct\n",
                f,reuse.plans/f,reuse.merged/f,reuse.repeat/f,reuse.repeat_prev/f,reuse.distinct/f);
   reuse.plans=reuse.merged=reuse.repeat=reuse.repeat_prev=reuse.frames=reuse.distinct=0;reuse.t=now;}
 }
 // The plan's indices as drawn: a GPU piece's room (GPU index generation) filled by the index pass's formula, so plan
 // digests compare with SAGAS_GPU_INDICES=0 (the CPU's own indices).
 static const std::uint16_t* digest_indices(const gc::DrawPlan& p){
  if(!p.gpu_decode||p.gpu_decode->index_jobs.empty())return p.indices.data();
  static thread_local gc::PlanIndices full;full.assign(p.indices.begin(),p.indices.end());gc::gpu_index_emulate(*p.gpu_decode,full.data());return full.data();}
 void digest_plan(const gc::DrawPlan& p){
  XXH3_state_t* st=XXH3_createState();XXH3_64bits_reset(st);
  auto add=[&](const void* d,std::size_t n){if(n)XXH3_64bits_update(st,d,n);};
  add(&plan_digest,8);
  if(p.gpu_decode){const auto& g=*p.gpu_decode;add(g.jobs.data(),g.jobs.size()*4);add(g.formats.data(),g.formats.size()*4);add(g.raw.data(),g.raw.size());}
  else add(p.vertices.data(),p.vertices.size()*sizeof(float));
  add(digest_indices(p),p.indices.size()*2);
  add(&p.vertex_count,4);add(&p.vertex_stride,4);add(&p.compact_vertices,1);
  add(&p.pipeline,sizeof p.pipeline);add(&p.constants,sizeof p.constants);add(&p.pixel_constants,sizeof p.pixel_constants);
  add(p.viewport,sizeof p.viewport);add(&p.scissor_rect_count,sizeof p.scissor_rect_count);add(p.scissor_rects,sizeof(p.scissor_rects[0])*p.scissor_rect_count);
  add(&p.primary.valid,1);add(&p.primary.address,sizeof p.primary.address);add(&p.primary.size,sizeof p.primary.size);add(&p.primary.format,sizeof p.primary.format);
  add(&p.primary.width,sizeof p.primary.width);add(&p.primary.height,sizeof p.primary.height);add(&p.primary.sampler,sizeof p.primary.sampler);add(&p.texmap_mask,sizeof p.texmap_mask);
  plan_log_draw(p);
  plan_digest=XXH3_64bits_digest(st);XXH3_freeState(st);plan_digest_draws++;
 }
 void fail_at(int line){
  bool already_failed;{std::lock_guard lock(loading_mutex);already_failed=failed.exchange(true);}
  loading_cv.notify_all(); // same mutex as wait_loading: no lost failure wake-up
  if(!already_failed)std::fprintf(stderr,"SAGAS GX failed (live_graphics.cpp:%d)\n",line);
  end_release();   // 2.2 MENU: a held close goes on
}
 // --- Loading screen. A host that opens the renderer before the game code is unpacked and loaded (open with no
 // RAM; attach_ram later) reports its steps (sagas_gx_loading_progress) and then waits (sagas_gx_loading_wait)
 // until every pipeline from the player's cache and the bundled seed is compiled, so none compiles in the middle of
 // the game (each compile holds Dawn's device lock and stalls the frame). SAGAS_LOADING=0 skips the wait.
 bool loading_enabled=false,loading_hidden=false;std::atomic<bool> host_waiting{false},loading_done{false},loading_cancel{false};
 std::mutex loading_mutex;std::condition_variable loading_cv;std::string load_label;double load_fraction=-1;
 void set_loading(const char* label,double fraction){std::lock_guard lock(loading_mutex);load_label=label?label:"";load_fraction=fraction;}
 bool wait_loading(){host_waiting=true;std::unique_lock lock(loading_mutex);loading_cv.wait(lock,[&]{return loading_done.load()||failed.load()||loading_cancel.load();});return !failed.load()&&!loading_cancel.load();}
 void finish_loading(){{std::lock_guard lock(loading_mutex);loading_done=true;}loading_cv.notify_all();}
 // 2.0 GS B2: work that must be done before play (the pipeline counter's gate). GameCube games: every post-FX composite variant
 // the settings can reach (a variant met unbuilt was skipped: a picture without the pass).
 // Runs `build` on a worker while this thread keeps drawing the loading screen with "Preparing shaders N / M" (pipelines created
 // before play / announced by the front ends). Only where the device is thread-safe (ImplicitDeviceSynchronization, the same
 // condition the creation pool uses); otherwise in one go on this thread.
 template<class F> void build_behind_loading(const char* label,F&& build){
  if(!(aurora::webgpu::g_device&&aurora::webgpu::g_device.HasFeature(wgpu::FeatureName::ImplicitDeviceSynchronization))){build();return;}
  const std::uint64_t base=nimbus::pipes::before_total(),exp0=nimbus::pipes::expected_total();std::atomic<bool> built{false};
  std::thread worker([&]{build();built.store(true,std::memory_order_release);});
  while(!built.load(std::memory_order_acquire)){
   for(const auto* event=aurora_update();event&&event->type!=AURORA_NONE;event++){}
   const std::uint64_t total=nimbus::pipes::expected_total()-exp0,done=std::min<std::uint64_t>(nimbus::pipes::before_total()-base,total);
   if(aurora_begin_frame()){draw_loading(label,-1.0,std::size_t(done),std::size_t(total),0,0);aurora_end_frame();}
   std::this_thread::sleep_for(std::chrono::milliseconds(33));}
  worker.join();}
 // ---- AOT first launch: the app's FIRST-OPEN INITIALISATION ----------------------------------------------------
 // A renderer session started with NIMBUS_PRECOMPILE_ALL=1 and no game (the launcher does this once after an install or an update,
 // behind this loading screen and its progress bar) builds EVERY console's boot set into that console's shared pipeline cache
 // (<NIMBUS_SHADER_CACHE_DIR or output/shader-cache>/<psp|ps2|gba|gc>/dawn_cache.db), so that the first start of any game, also one
 // the player never opened, is a warm start: no shader compiles when a match is joined. The pipelines every game shares (created
 // at renderer start-up, the movie pass, the UI) are created once and written into each console's cache (cache_capture).
 // The session then reports "loading done" and waits to be closed. Nothing is locked: no game runs in this session.
 // The Dawn cache's own counts: "0 stored" at the lock = nothing new was compiled in this start (a fully warm start).
 static void cache_report(const char* when){std::uint64_t h=0,m=0,st=0;aurora::webgpu::cache_counts(h,m,st);
  std::fprintf(stderr,"[pipes] pipeline cache %s: %llu rows loaded, %llu not found, %llu stored (compiled in this start)\n",when,static_cast<unsigned long long>(h),static_cast<unsigned long long>(m),static_cast<unsigned long long>(st));}
#if EOP_NIMBUS_PROFILES
 // ---- the first-open marker <shader-cache>/precompiled.json --------------------------------------------------------------------------
 // "boot_set": NIMBUS_BOOT_SET_FINGERPRINT of the renderer that ran the pass (the key fingerprints of all four consoles' boot sets +
 // the Dawn library). Another renderer or Dawn build has another value: the pass is due again (sagas_gx_precompile_due); the old
 // rows are simply never asked for again and leave the cache by age. "adapter" / "backend": the GPU, its driver and the backend the
 // pass ran on. A game start on the SAME backend that finds another adapter text (a driver update, another GPU) removes the marker,
 // so the launcher runs the pass again at its next open; that game start itself just builds its set behind the loading screen.
 static std::string marker_field(const std::string& text,const char* key){
  const std::string k=std::string("\"")+key+"\": \"";const auto a=text.find(k);if(a==std::string::npos)return {};
  const auto b=text.find('"',a+k.size());return b==std::string::npos?std::string():text.substr(a+k.size(),b-a-k.size());}
 static std::string marker_read(const std::string& root){std::string t;if(FILE* f=std::fopen((root+"/precompiled.json").c_str(),"rb")){char buf[2048];const std::size_t n=std::fread(buf,1,sizeof buf,f);std::fclose(f);t.assign(buf,n);}return t;}
 static std::string adapter_text(){const auto& ai=aurora::webgpu::g_adapterInfo;
  std::string t=std::string(std::string_view{ai.device})+"|"+std::string(std::string_view{ai.description})+"|"+std::to_string(ai.vendorID)+":"+std::to_string(ai.deviceID);
  for(char& c:t)if(c=='"'||c=='\\'||static_cast<unsigned char>(c)<32)c=' ';return t;}
 void marker_check_adapter(){   // a game start, at the boot lock
  if(shader_cache_root.empty())return;const std::string m=marker_read(shader_cache_root);if(m.empty())return;
  if(marker_field(m,"boot_set")!=NIMBUS_BOOT_SET_FINGERPRINT||marker_field(m,"backend")!=backend)return;   // another build: due anyway; another backend: not comparable
  if(marker_field(m,"adapter")==adapter_text())return;
  std::error_code ec;std::filesystem::remove(shader_cache_root+"/precompiled.json",ec);
  std::fprintf(stderr,"[precompile] the first-open caches were made for another GPU or driver (%s): marker removed, the pass runs again at the next app open\n",marker_field(m,"adapter").c_str());}
 struct PrecompileRow{nimbus::precompile::Console console;const char* dir;};
 static constexpr PrecompileRow kPrecompileRows[]={
  {nimbus::precompile::Console::PSP,"psp"},
  {nimbus::precompile::Console::PS2,"ps2"},
  {nimbus::precompile::Console::GBA,"gba"}};
 static bool precompile_all_mode(){static const bool on=[]{const char* e=std::getenv("NIMBUS_PRECOMPILE_ALL");return e&&e[0]=='1';}();return on;}
 std::string precompile_root()const{const char* e=std::getenv("NIMBUS_SHADER_CACHE_DIR");return e&&*e?std::string(e):output+"/shader-cache";}
 static const PrecompileRow* precompile_first(){for(const auto& r:kPrecompileRows)if(nimbus::precompile::boot_set(r.console).build)return &r;return nullptr;}
 void precompile_all(){
  const auto t0=std::chrono::steady_clock::now();const std::string root=precompile_root();
  const auto old_marker=marker_read(root);
  const bool bleach_only=marker_field(old_marker,"boot_set")==NIMBUS_BOOT_SET_FINGERPRINT &&
#ifdef __ANDROID__
    marker_field(old_marker,"device_profiles")=="1" &&
#endif
    marker_field(old_marker,"adapter")==adapter_text() && marker_field(old_marker,"backend")==backend &&
    (marker_field(old_marker,"NPHG00087")!=NIMBUS_BLEACH_BOOT_FINGERPRINT || marker_field(old_marker,"SLPS25499")!=NIMBUS_YYH_BOOT_FINGERPRINT);
  // "bleach_only" now means: only the games with a key of their own changed (NPHG00087's PSP rows; 2.4 SLPS25499's PS2 rows,
  // gscore/gs_yyh_rows.hpp); the pass rebuilds just those games' sets
  const bool own_bleach=marker_field(old_marker,"NPHG00087")!=NIMBUS_BLEACH_BOOT_FINGERPRINT, own_yyh=marker_field(old_marker,"SLPS25499")!=NIMBUS_YYH_BOOT_FINGERPRINT;
  // shared pipelines of every game: renderer start-up made its own (captured since the cache opened); now, in the order a game start
  // makes them: the vertex decode test on the loading screen (its synthetic frame creates one pipeline), the movie pass, the UI's
  decode_startup([&]{draw_loading("Preparing shaders (first start)",-1,0,0,0,0);});
  movie_prepare();if(aurora_begin_frame()){draw_loading("Preparing shaders (first start)",-1,0,0,0,0);aurora_end_frame();}
  aurora::webgpu::cache_capture(false);
  unsigned consoles=0;std::string names;const std::uint64_t p0=nimbus::pipes::before_total();
  for(const auto& r:kPrecompileRows){
   if(!nimbus::precompile::boot_set(r.console).build || (bleach_only && !((own_bleach && r.console==nimbus::precompile::Console::PSP) || (own_yyh && r.console==nimbus::precompile::Console::PS2))))continue;
   const std::string dir=root+"/"+r.dir;std::error_code ec;std::filesystem::create_directories(dir,ec);
   if(&r!=precompile_first()){aurora::webgpu::cache_switch_dir(dir.c_str());aurora::webgpu::cache_capture_write();}   // (the first console's cache has been open since start-up)
   const auto c0=std::chrono::steady_clock::now();const std::uint64_t q0=nimbus::pipes::before_total();unsigned ngames=0;
   // Each registered profile builds on a new front end and reuses its console cache.
   for(const auto& game:nimbus::precompile::kAllGames){
    if(game.console!=r.console)continue;
    if(bleach_only && !((own_bleach && game.id=="NPHG00087") || (own_yyh && game.id=="SLPS25499")))continue;
#ifdef __ANDROID__
    // The normal BT3 device requests FramebufferFetch on no-dual adapters. Its cache
    // namespace includes that feature. Android builds this row on its own device below.
    if(game.id=="SLUS21678"&&!aurora::webgpu::g_graphicsConfig.dualSourceBlending){
     first_open_profile="SLUS21678";continue;
    }
#endif
    const std::string id(game.id);ngames++;
    build_behind_loading("Preparing shaders (first start)",[&]{
#if defined(NIMBUS_PSP_GE) && NIMBUS_PSP_GE
     if(r.console==nimbus::precompile::Console::PSP){nimbus::sagas::PspBootArgs boot{&psp_graphics,id.c_str()};nimbus::precompile::build_boot_set_for(nimbus::precompile::Console::PSP,id,&boot);}
#endif
#if defined(NIMBUS_PS2_GS) && NIMBUS_PS2_GS
     if(r.console==nimbus::precompile::Console::PS2){nimbus::sagas::Ps2BootArgs boot{&ps2_graphics,id.c_str()};nimbus::precompile::build_boot_set_for(nimbus::precompile::Console::PS2,id,&boot);}
#endif
     if(r.console==nimbus::precompile::Console::GBA)nimbus::precompile::build_boot_set_for(nimbus::precompile::Console::GBA,id,&agb_compositor);
     });
    // the front end is not needed any more (its rows are in the cache): release it here, on this thread, while the window exists
    // (a front end that never showed a frame is not released by the session's shutdown, and would drop the device after the window)
#if defined(NIMBUS_PSP_GE) && NIMBUS_PSP_GE
    if(r.console==nimbus::precompile::Console::PSP)psp_graphics.reset();
#endif
#if defined(NIMBUS_PS2_GS) && NIMBUS_PS2_GS
    if(r.console==nimbus::precompile::Console::PS2)ps2_graphics.reset();
#endif
    if(r.console==nimbus::precompile::Console::GBA)agb_compositor.reset();
   }
   std::fprintf(stderr,"[precompile] first-open: %s: %u games, %llu pipelines in %.0f ms -> %s\n",r.dir,ngames,static_cast<unsigned long long>(nimbus::pipes::before_total()-q0),
    std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-c0).count(),dir.c_str());
   cache_report(r.dir);consoles++;names+=names.empty()?"":" ";names+=r.dir;}
  const auto finish=[=,api=backend,adapter=adapter_text(),total=nimbus::pipes::before_total()](uint64_t extra){
   const double ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-t0).count();
   const std::string path=root+"/precompiled.json",tmp=path+".tmp";FILE* f=std::fopen(tmp.c_str(),"w");if(!f)return false;
   const char* rid=std::getenv("NIMBUS_RENDERER_ID");
   int n=std::fprintf(f,"{\n  \"format\": \"nimbus.precompiled.v1\",\n  \"device_profiles\": \"1\",\n  \"boot_set\": \"%s\",\n  \"NPHG00087\": \"%s\",\n  \"SLPS25499\": \"%s\",\n  \"adapter\": \"%s\",\n  \"backend\": \"%s\",\n  \"renderer_id\": \"%s\",\n  \"consoles\": \"%s\",\n  \"pipelines_at_end\": %llu,\n  \"ms\": %.0f\n}\n",
    NIMBUS_BOOT_SET_FINGERPRINT,NIMBUS_BLEACH_BOOT_FINGERPRINT,NIMBUS_YYH_BOOT_FINGERPRINT,adapter.c_str(),api.c_str(),rid?rid:"",names.c_str(),static_cast<unsigned long long>(total+extra),ms);
   if(std::fclose(f)||n<0||std::rename(tmp.c_str(),path.c_str()))return false;
   std::fprintf(stderr,"[precompile] first-open done: %u consoles (%s), %llu pipelines built, %.0f ms, caches under %s\n",consoles,names.c_str(),
    static_cast<unsigned long long>(total-p0+extra),ms,root.c_str());return true;};
#ifdef __ANDROID__
  if(first_open_profile){finish_profile=finish;return;}
#endif
  if(!finish(0))fail_at(__LINE__);
 }
#endif  // EOP_NIMBUS_PROFILES
 void pre_gate(){
  const char* g=std::getenv("NIMBUS_GAME_ID");
  const std::string id=g&&*g?std::string(g):std::string(controls.game_id,strnlen(controls.game_id,sizeof controls.game_id));
  const auto sys=nimbus::sagas::input::system_of(id.c_str());
  // 2.0 GS B3: each console's front end builds its whole pipeline list (manifest + this device's list) on the creation pool, here,
  // before play: PSP gecore, PS2 gscore, the GBA layers. GameCube: aurora's warm-up waited on the loading screen; the post-FX below.
  const auto t0=std::chrono::steady_clock::now();
  auto build=[&]{
   movie_prepare();   // AOT precompile: shared boot pipeline of every game (the HD movie pass)
#if defined(NIMBUS_PSP_GE) && NIMBUS_PSP_GE
   if(sys==nimbus::sagas::input::System::PSP){nimbus::sagas::PspBootArgs boot{&psp_graphics,id.c_str()};nimbus::precompile::build_boot_set_for(nimbus::precompile::Console::PSP,id,&boot);}
   if(sys==nimbus::sagas::input::System::PSP){NIMBUS_PSP2_START(id.c_str())}   // 2.2 LOCALPLAY: console 2's renderer + view link of a one-window LOCAL 2 PLAYERS session (NIMBUS_PSP_LOCAL2_VIEW), before the boot lock
#endif
#if defined(NIMBUS_PS2_GS) && NIMBUS_PS2_GS
   if(sys==nimbus::sagas::input::System::PS2){nimbus::sagas::Ps2BootArgs boot{&ps2_graphics,id.c_str()};nimbus::precompile::build_boot_set_for(nimbus::precompile::Console::PS2,id,&boot);ps2_graphics.preload_pack();}
#endif
   if(sys==nimbus::sagas::input::System::GBA)nimbus::precompile::build_boot_set_for(nimbus::precompile::Console::GBA,id,&agb_compositor);
   /* 2.2 LOCALPLAY (GBA side by side): console 2's compositor builds its set here too, before the boot lock (the GBA host says NIMBUS_AGB_SIDE_BY_SIDE=1 for a local shared screen) */
   if(sys==nimbus::sagas::input::System::GBA){const char* sb=std::getenv("NIMBUS_AGB_SIDE_BY_SIDE");if(sb&&sb[0]=='1'){if(!agb2_compositor)agb2_compositor=std::make_unique<s::AgbCompositor>();nimbus::precompile::build_boot_set_for(nimbus::precompile::Console::GBA,id,agb2_compositor.get());}}};
  // 2.0 GS (RP5 test3: 7.6 s of a still picture on a first launch): the build runs on a worker while this thread keeps drawing the
  // loading screen with "Preparing shaders N / M" (pipelines created before play / announced by the front ends). Only where the device is
  // thread-safe (ImplicitDeviceSynchronization, the same condition the creation pool uses); otherwise as before, in one go.
  if(sys!=nimbus::sagas::input::System::GC)build_behind_loading("",build);
  else build();
#if defined(NIMBUS_PSP_GE) && NIMBUS_PSP_GE
  if(sys==nimbus::sagas::input::System::PSP){
   // Order 3: one decision, by game id. Only NPJH50107 and, 2.3, NPHG00087 preload at this barrier.
   // ULUS10537, ULUS10234, ULUS10081 and UCES00422 do not call set_resolver or
   // prepare_packs here. Their first frame uses main's lazy open and PACK-CACHE.
   bool ready=true;
   if(id=="NPJH50107"||id=="NPHG00087"){
    psp_graphics.set_resolver(psp_resolver.load(std::memory_order_relaxed),psp_resolver_user.load(std::memory_order_relaxed));
    build_behind_loading("Preparing textures",[&]{ready=psp_graphics.prepare_packs(id.c_str());});
   }
   if(!ready){psp_pack_load_failed.store(true,std::memory_order_release);fail_at(__LINE__);return;}
  }
#endif
  // ImGui's backend creates its pipeline in the first frame it draws: draw one loading frame here (GameCube games already drew theirs)
  if(sys!=nimbus::sagas::input::System::GC&&aurora_begin_frame()){draw_loading("",-1,0,0,0,0);aurora_end_frame();}
  if(sys!=nimbus::sagas::input::System::GC)std::fprintf(stderr,"[pipes] front end prepared before play in %.0f ms (%u build threads)\n",std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-t0).count(),nimbus::pipes::build_threads());
  if(sys==nimbus::sagas::input::System::GC){
   // the effect settings reach lfx once per frame in overlay(); push them now (menu.init has loaded settings.ini) so the prewarm sees them
   gc::set_stylize_suppressed(menu.classic_look());gc::set_stylize(menu.cel_shading()?1:0,menu.anime_fx()?1:0);
   aurora::gfx::gxcore::set_anime_accents(menu.anime_lines(),menu.anime_impact(),menu.anime_flash_cap());
   aurora::gfx::gxcore::set_lighting_fx(menu.lfx_shadows(),menu.lfx_kilight());
   aurora::gfx::gxcore::set_world_fx(menu.wfx_group(),menu.wfx_features(),menu.wfx_clouds());
   aurora::gfx::gxcore::lfx::prewarm_post_pipes();}
 }
 // Only registered profiles with a matched console builder lock pipelines.
 std::string session_game_id()const{const char* g=std::getenv("NIMBUS_GAME_ID");return g&&*g?std::string(g):std::string(controls.game_id,strnlen(controls.game_id,sizeof controls.game_id));}
 void boot_lock(){
#if EOP_NIMBUS_PROFILES
  const auto id=session_game_id();
  if(!nimbus::precompile::locks(id))return;
  nimbus::pipes::lock();
  cache_report("at the boot lock");
  marker_check_adapter();
#endif
 }
 void loading_phase(){
  const char* off=std::getenv("SAGAS_LOADING");
  loading_hidden = off && off[0]=='0';
#if EOP_NIMBUS_PROFILES
  if(precompile_all_mode()){precompile_all();finish_loading();return;}
#endif
  if (!loading_enabled || loading_hidden) {
   // Both GX examples supply RAM up front. Present the scene even on a
   // warm start where there is no vertex-decoder benchmark to draw it.
   auto startup = [&]{ draw_loading("",-1,0,0,0,0); };
   if (!loading_hidden && aurora_begin_frame()) { startup(); aurora_end_frame(); }
   decode_startup(startup);
   pre_gate();
   if (failed) return;
   nimbus::pipes::open_gate();
   boot_lock();
   finish_loading();
   return;
  }
  const auto start=std::chrono::steady_clock::now();std::size_t done=0,total=0,tex_done=0,tex_total=0;
  bool tex_started=false,tex_ready=false;  // the preload starts once the host is done (it may unpack the pack first)
  while(!failed&&!loading_cancel){
   for(const auto* event=aurora_update();event&&event->type!=AURORA_NONE;event++)if(event->type==AURORA_EXIT)fail_at(__LINE__);
   if(failed)break;
   aurora::gfx::pipeline_warmup_progress(done,total);
   std::string label;double frac;{std::lock_guard lock(loading_mutex);label=load_label;frac=load_fraction;}
   if((host_waiting.load()&&done>=total&&tex_ready)||std::chrono::steady_clock::now()-start>std::chrono::minutes(5)){
    decode_startup([&]{draw_loading(label,frac,done,total,tex_done,tex_total);});  // the vertex decoder test, once (decode_select.hpp), while the game is not running yet
    break;}
   // Texture uploads are staged into the current frame's packet: preload inside a frame.
   if(aurora_begin_frame()){
    if(!tex_started&&host_waiting.load()){aurora::gfx::gxcore::texture_pack_preload_start();tex_started=true;}
    if(tex_started&&!tex_ready)tex_ready=aurora::gfx::gxcore::texture_pack_preload_step(tex_done,tex_total,96ull<<20);
    draw_loading(label,frac,done,total,tex_done,tex_total);aurora_end_frame();}
   std::this_thread::sleep_for(std::chrono::milliseconds(16));
  }
  std::fprintf(stderr,"[gx] loading screen %.1f s, %zu/%zu cached pipelines ready, %zu/%zu HD textures preloaded\n",
   std::chrono::duration<double>(std::chrono::steady_clock::now()-start).count(),done,total,tex_done,tex_total);
  pre_gate();
  if(failed)return;
  nimbus::pipes::open_gate();   // 2.0 GS B1: play starts here (B3 moves every front end's warm-up before it)
  boot_lock();                  // Only an opted-in startup profile can lock pipeline creation.
  finish_loading();
 }
 void draw_loading(const std::string& label,double frac,std::size_t done,std::size_t total,std::size_t tex_done,std::size_t tex_total){
  if (loading_hidden) return;
  const bool ready = loading_enabled && host_waiting.load();
  const std::string_view status = ready ? "Host ready" : std::string_view(label);
  const eop::loading::Progress state{status, ready ? 1.0 : frac, done, total, tex_done, tex_total, loading_note};
  const ImVec2 d = ImGui::GetIO().DisplaySize;
  const float scale = std::min(d.x/640.f,d.y/480.f);
  eop::loading::draw(*ImGui::GetBackgroundDrawList(), d,
      s::nui::font(s::nui::kBold,32.f*scale), s::nui::font(s::nui::kReg,std::max(12.f,16.f*scale)),
      state, float(ImGui::GetTime()));
 }
 // Jobs pushed but not finished by the GPU thread (deferred vertex decode
 // reads guest arrays until then). drained wakes wait_drained().
 // Deep enough to ride out a synchronous pipeline compile without stalling
 // the GX thread (and the game's draw-sync watchdog behind it).
 static constexpr std::size_t kJobQueue=4096;
 // Decode thread -> GPU thread: a lock-free SPSC ring (spsc_ring.hpp). The decode thread stages its hand-offs and
 // publishes them in batches (publish_gpu); the GPU thread sleeps on a futex only while the ring is empty (4 ms at most,
 // to keep the menu live) and the decode thread only while it is full. outstanding: jobs pushed, not yet finished by the
 // GPU thread (the save-state sync waits for 0).
 s::SpscRing<Job,kJobQueue> gpu_ring;
 std::atomic<std::size_t> outstanding{0};s::Event drained_ev;
 bool wait_drained(){while(!drained_ev.wait([&]{return failed||closing||outstanding.load(std::memory_order_acquire)==0;})){}return !failed;}
 void job_done(){if(outstanding.fetch_sub(1,std::memory_order_acq_rel)==1)drained_ev.notify();}
 void wake_all_queues(){gpu_ring.not_empty.notify();gpu_ring.not_full.notify();drained_ev.notify();dec_ring.not_empty.notify();dec_ring.not_full.notify();decode_idle_ev.notify();}
 std::thread gpu;std::unique_ptr<s::NativeDrawQueue> planner;
 std::atomic<std::uint64_t> draws=0,frames=0,copies=0,bytes=0;unsigned diagnostic_draws=0,diagnostic_presents=0;std::uint32_t last_copy=0;
 // Guest RAM by physical address for the renderer's XFB paths (a CPU-written XFB shown from RAM; a display copy
 // written back to RAM): this session's RAM, read at the time of the call (attach_ram may set it after the open).
 static bool guest_ram_at(void* user,std::uint32_t physical,std::uint32_t size,const void** data,std::uint32_t* available){
  const auto* l=static_cast<const Live*>(user);const std::uint32_t p=physical&0x1fffffffu;
  if(!l->ram||size==0u||p>=l->ram_size)return false;*data=l->ram+p;*available=l->ram_size-p;return true;}
 explicit Live(const std::uint8_t* r,std::uint32_t n,const char* dir,const char* api):ram(r),ram_size(n),output(dir),backend(api),frontend(make_resolver()) {
  aurora::gfx::gxcore::set_guest_ram(&Live::guest_ram_at,this);
  // Loading-screen startup creates this object before RAM/boot. Keep added cel
  // off until the disc header is ready; direct-stream attachment resolves it
  // before the first game draw, independently of environment title labels.
  gc::set_added_cel_allowed(false);
  configure_game_visuals();
  loading_enabled=r==nullptr;  // the host loads the game behind a loading screen (sagas_gx_graphics_attach_ram)
  frontend.restart_packet_numbering();frontend.set_record_fifo_bytes(NIMBUS_DEVENV("SAGAS_GX_RECORD_FIFO")!=nullptr);sink.set_guest_resolver(&resolver);
  sink.set_compact_vertices(!(std::getenv("SAGAS_COMPACT_VERTICES")&&std::string(std::getenv("SAGAS_COMPACT_VERTICES"))=="0"));
  sink.set_owned_plan_observer([](gc::DrawPlan&& plan,void* u){
   auto& l=*static_cast<Live*>(u);
   static const bool batch=native_batch();
   if(batch&&l.pending_native&&l.pending_native->try_append(plan,l.texels)){l.native_plan_merges++;return;}
   if(!l.flush_native()){l.fail_at(156);return;}
   const auto start=std::chrono::steady_clock::now();
   static const bool defer_texels=!(std::getenv("SAGAS_DEFER_TEXELS")&&std::getenv("SAGAS_DEFER_TEXELS")[0]=='0');  // texel copies on the decode thread
   auto owned=s::PreparedDraw::capture(std::move(plan),l.texels,defer_texels,pool_of(l));
   l.snapshot_ns+=std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-start).count();
   if(!owned){l.fail_at(160);return;}
   l.native_owned_bytes+=owned->owned_resource_bytes();
   l.pending_native.emplace(std::move(*owned));l.opened_by_full=true;
   if(!batch&&!l.flush_native())l.fail_at(163);
  },this);
  // F2 (default): the sink builds each plan straight into a pooled heap plan and hands over the pointer: no copy.
  // SAGAS_PLAN_IN_PLACE=0: F2-lite instead, the plan built on the stack and copied once into the pool slot (the owned
  // observer above). Mini / laptop GX cycles (C16, 1x): in place -3% / -8% vs F2-lite.
  if(!(std::getenv("SAGAS_PLAN_IN_PLACE")&&std::getenv("SAGAS_PLAN_IN_PLACE")[0]=='0'))sink.set_pooled_plan_observer([](std::unique_ptr<gc::DrawPlan>& plan,void* u){
   auto& l=*static_cast<Live*>(u);
   static const bool batch=native_batch();
   if(reuse_stats_on())l.reuse_note(*plan);
   if(batch&&l.pending_native&&l.pending_native->try_append(*plan,l.texels)){l.native_plan_merges++;if(reuse_stats_on())l.reuse.merged++;return;}  // the sink keeps the plan
   if(!l.flush_native()){l.fail_at(156);return;}
   const auto start=std::chrono::steady_clock::now();
   static const bool defer_texels=!(std::getenv("SAGAS_DEFER_TEXELS")&&std::getenv("SAGAS_DEFER_TEXELS")[0]=='0');
   auto owned=s::PreparedDraw::capture(std::move(plan),l.texels,defer_texels);
   l.snapshot_ns+=std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-start).count();
   if(!owned){l.fail_at(160);return;}
   l.native_owned_bytes+=owned->owned_resource_bytes();
   l.pending_native.emplace(std::move(*owned));l.opened_by_full=true;
   if(!batch&&!l.flush_native())l.fail_at(163);
  },[](void* u)->std::unique_ptr<gc::DrawPlan>{auto* pool=pool_of(*static_cast<Live*>(u));return pool?pool->take():nullptr;},this);
  if(std::getenv("SAGAS_NATIVE_PLAN_WORKER")&&std::string(std::getenv("SAGAS_NATIVE_PLAN_WORKER"))=="1"){
   sink.set_pooled_plan_observer(nullptr,nullptr,nullptr);
   sink.set_owned_plan_observer(nullptr,nullptr);
   sink.set_snapshot_observer([](const gc::GxCoreState& state,const ar::ConsumedDraw& draw,void* u){auto& l=*static_cast<Live*>(u);const auto start=std::chrono::steady_clock::now();auto owned=s::NativeDraw::capture(state,draw);l.snapshot_ns+=std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-start).count();if(!l.planner->submit(std::move(owned)))l.fail_at(167);},this);
  }
  sink.set_copy_observer([](const gc::EfbCopyCommand& c,void* u){auto& l=*static_cast<Live*>(u);if(!l.planner->drain()||!l.flush_native()||!l.push(Copy{c},&l.gx_idle_ns))l.fail_at(169);},this);
  planner=std::make_unique<s::NativeDrawQueue>(*this,8);gpu=std::thread([this]{run();});decoder=std::thread([this]{decode_main();});
  std::unique_lock lock(mutex);initialized.wait(lock,[&]{return ready;});lock.unlock();attach_mesh_module();
 }
 NimbusGuestMap make_resolver(){nimbus_guest_map_init(&resolver,[](void* u,u32 address,u32 size,NimbusGuestSpace space,NimbusGuestUse kind,NimbusHostRange* out){auto& l=*static_cast<Live*>(u);u32 offset=nimbus_gxs_physical(address);if(offset>=l.ram_size||size>l.ram_size-offset)return false;*out={.data=const_cast<std::uint8_t*>(l.ram+offset),.address=address,.size=size,.available=l.ram_size-offset,.space=space,.resource=kind};return true;},this);resolver.flat_ram=&ram;resolver.flat_size=&ram_size;return resolver;}
 bool submit_plan(s::PreparedDraw d)override{return push(std::move(d),nullptr);}  // planner worker thread
 // Stage 1 (GX thread) -> decode worker -> stage 2 (GPU thread), in order, through two lock-free SPSC rings
 // (spsc_ring.hpp): no mutex on either hand-off, and a thread sleeps on a futex only while its ring is empty or full.
 // The decode worker finishes deferred vertex decodes, the only step that reads guest arrays after the GX thread moved
 // on; syncs wait only for it.
 // decode_outstanding: jobs not yet handed to the GPU queue (save-state sync waits for 0).
 // decode_pending: jobs that may still read guest RAM - a draw until finish() returns, nothing else - so a PE
 // token / draw-done ack can wait only for those, not for GPU-queue space (default; SAGAS_TOKEN_EARLY=0 = old full wait).
 s::SpscRing<Job,kJobQueue> dec_ring;
 std::atomic<std::size_t> decode_outstanding{0},decode_pending{0};std::atomic<bool> decode_stop{false};std::thread decoder;
 s::Event decode_idle_ev;  // decode_pending or decode_outstanding reached 0 (wait_decoded sleeps on it)
 static bool token_early(){static const bool on=!(std::getenv("SAGAS_TOKEN_EARLY")&&std::getenv("SAGAS_TOKEN_EARLY")[0]=='0');return on;}  // default since r17 (A/B: 5x 106 -> 116 fps, 1x +2%); SAGAS_TOKEN_EARLY=0 = full hand-off wait
 // Thread-local command batches: the GX thread stages its jobs in the ring and publishes a batch with one store -
 // every wake_batch() draws, at once for copies and presents, and at syncs and when it runs out of input
 // (kick_decode) - so the decode thread is woken (only if asleep) once per batch, not per job (it was ~100k futex wakes
 // a second, ~5% of the GX thread). SAGAS_DECODE_WAKE_BATCH=1 = every push. The decode thread batches its hand-offs to
 // the GPU thread the same way (publish_gpu). With the planner worker (SAGAS_NATIVE_PLAN_WORKER=1) two threads take
 // turns producing (the GX thread drains the planner before it pushes), so every push publishes.
 std::size_t decode_unpublished=0;  // GX thread (the producing thread)
 static std::size_t wake_batch(){static const std::size_t n=[]{const char* e=std::getenv("SAGAS_DECODE_WAKE_BATCH");
#if defined(__ANDROID__)
   const int v=e?std::atoi(e):16;
#else
   const int v=e?std::atoi(e):4;
#endif
   return std::size_t(v>0?v:1);}();return n;}
 static bool plan_worker_mode(){static const bool on=std::getenv("SAGAS_NATIVE_PLAN_WORKER")&&std::string(std::getenv("SAGAS_NATIVE_PLAN_WORKER"))=="1";return on;}
 void publish_decode(){const std::size_t n=dec_ring.staged();decode_unpublished=0;dec_ring.publish();decode_pushed.fetch_add(n,std::memory_order_release);}
 template<class T>bool push(T&& job,IdleMeter* meter){
  // room: the ring has space and the jobs not yet handed to the GPU queue are under the run-ahead cap (S1:
  // backpressure lands here, timed as gx_push_block, instead of on the token acks)
  const auto room=[&]{return failed||decode_stop||(!dec_ring.full()&&decode_outstanding.load(std::memory_order_acquire)<decode_ahead());};
  if(!room()){
   publish_decode();  // the staged batch first: the decode thread frees room only by working on it
   // resume once the run-ahead is ahead_slack() under the cap: one wake per ahead_slack() hand-offs, not one per job
   const auto low=[&]{return failed||decode_stop||(!dec_ring.full()&&decode_outstanding.load(std::memory_order_acquire)+ahead_slack()<=decode_ahead());};
   // A full ring is the pipeline behind, not the GX thread with nothing to do: count it as load, not idle.
   const auto b=std::chrono::steady_clock::now();while(!dec_ring.not_full.wait(low)){}
   (void)meter;
   gx_push_block_ns.fetch_add(std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-b).count()),std::memory_order_relaxed);}
  if(failed||decode_stop)return false;
  if constexpr(std::is_same_v<std::decay_t<T>,s::PreparedDraw>)job.set_texel_epoch(texel_epoch.load(std::memory_order_relaxed));
  decode_outstanding.fetch_add(1,std::memory_order_relaxed);decode_pending.fetch_add(1,std::memory_order_relaxed);
  dec_ring.emplace(std::forward<T>(job));
  if constexpr(std::is_same_v<std::decay_t<T>,Present>)texel_epoch.fetch_add(1,std::memory_order_relaxed);  // a frame ends an epoch
  if(plan_worker_mode()||!std::is_same_v<std::decay_t<T>,s::PreparedDraw>||++decode_unpublished>=wake_batch())publish_decode();
  return true;
 }
 void kick_decode(){
  // S1: a hand-off waiting for GPU space is interrupted only by a waiting sync (its jobs take their phase 1 first);
  // v4u woke it for every 4 pushes, which cost the decode thread ~35% and the GX thread ~18% more CPU at 6x
  if(decode_gpu_wait.load()&&sync_waiting.load())wake_decode_gpu_wait();
  if(!plan_worker_mode()&&dec_ring.staged())publish_decode();}
 // S1 (ack by snapshot): opt-in since v4z (SAGAS_ACK_SNAPSHOT=1). Measured at 6x on the laptop it moved the wait instead
 // of removing it and cost the decode thread 35-100% more CPU, eager (v4r-v4v) and lazy (v4x/v4y) alike: snapshotting a
 // CPU piece's spans costs ~37% of decoding it and leaves the later decode cache-cold. S1c (sync help) replaces it.
 // Off with decode helpers, SAGAS_DECODE_ALL_FIRST=1, GPU-decode verify mode and SAGAS_GEO_RESIDENT=1.
 bool ack_snapshot_on(){static const bool on=(std::getenv("SAGAS_ACK_SNAPSHOT")&&std::getenv("SAGAS_ACK_SNAPSHOT")[0]=='1')&&
   decode_helper_count()==0&&!(std::getenv("SAGAS_DECODE_ALL_FIRST")&&std::getenv("SAGAS_DECODE_ALL_FIRST")[0]=='1')&&gc::deferred_snapshot_supported();return on;}
 // Run-ahead cap: jobs queued for or held by the decode thread but not yet in the GPU queue (SAGAS_DECODE_AHEAD,
 // default 2 x kJobQueue: the most the one-step loop could hold, so it never binds there).
 static std::size_t decode_ahead(){static const std::size_t n=[]{const char* e=std::getenv("SAGAS_DECODE_AHEAD");const long v=e?std::atol(e):0;return std::size_t(v>0?v:long(2*kJobQueue));}();return n;}
 static std::size_t ahead_slack(){return std::min<std::size_t>(kJobQueue/8,decode_ahead()/4);}
 // a hand-off: one job fewer ahead of the GPU queue; wakes wait_decoded at 0 and a push() blocked on the run-ahead cap
 // once it is ahead_slack() under the cap
 void handed(){const std::size_t o=decode_outstanding.fetch_sub(1,std::memory_order_acq_rel)-1;
  if(o==0)decode_idle_ev.notify();
  if(o+ahead_slack()==decode_ahead())dec_ring.not_full.notify();}
 // n jobs no longer read guest RAM; wakes wait_decoded when none does
 void pending_done(std::size_t n=1){if(decode_pending.fetch_sub(n,std::memory_order_acq_rel)==n)decode_idle_ev.notify();}
 std::atomic<bool> decode_gpu_wait{false};      // S1: the decode thread waits for GPU-queue space (new jobs wake it too)
 std::atomic<std::uint64_t> decode_pushed{0};   // jobs published to the decode queue so far
 // Texel epoch (TexelCache::get): batches queued between two syncs (wait_decoded) and presents share one; a texture
 // checked for one of them is not sampled again for the others. Bumped by the GX thread (stream_sync: the host's
 // thread while the GX thread is idle), read when a batch is queued.
 std::atomic<std::uint64_t> texel_epoch{1};
 std::atomic<std::uint64_t> gx_push_block_ns{0};  // NIMBUS_TOKEN_STATS: GX thread blocked in push()
 std::atomic<std::uint64_t> ring_full_ns{0},ring_full_waits{0};  // NIMBUS_TOKEN_STATS: CPU thread waiting for ring space
 void wake_decode_gpu_wait(){gpu_ring.not_full.notify();}
 // S1c (sync help, v4z): the GX thread, waiting at a sync for the guest reads of the draws queued before it, decodes
 // queued draws itself instead of sleeping - claimed one batch at a time from the back of the queue (PreparedDraw::
 // claim), CPU decode only, its own decode scratch and its own texel cache (no lock) - while the decode thread works
 // from the front and still hands every job to the GPU queue in order (it waits for a batch the GX thread is still
 // decoding). The sync is acknowledged at the same point as before (every queued draw decoded), only sooner, with no
 // copies and no extra thread. Not while GPU decode is on (its arenas and the GPU copy of guest RAM need stream order on
 // the decode thread). SAGAS_SYNC_HELP=0 turns it off; off with S1, decode helpers, SAGAS_DECODE_ALL_FIRST, verify mode,
 // SAGAS_GEO_RESIDENT and the planner worker (the GX thread must be the ring's producer to scan it).
 bool sync_help_on(){static const bool on=!(std::getenv("SAGAS_SYNC_HELP")&&std::getenv("SAGAS_SYNC_HELP")[0]=='0')&&!ack_snapshot_on()&&
   decode_helper_count()==0&&!(std::getenv("SAGAS_DECODE_ALL_FIRST")&&std::getenv("SAGAS_DECODE_ALL_FIRST")[0]=='1')&&gc::deferred_snapshot_supported()&&!plan_worker_mode();return on;}
 gc::DecodeScratch help_scratch;                 // GX thread: decode scratch for the draws it decodes at syncs
 std::atomic<std::uint64_t> gx_help_ns{0},gx_help_draws{0};  // NIMBUS_TOKEN_STATS / [s1c]
 // The newest unclaimed draw still queued for the decode thread (scanning back to the first one it has claimed),
 // claimed for the GX thread. The GX thread produces the ring, so the range from the tail to its staged end is its own
 // to read: slots the decode thread has popped keep their moved-from (claimed) objects until the GX thread reuses them.
 s::PreparedDraw* help_pick(){
  const std::uint64_t lo=dec_ring.tail();
  for(std::uint64_t pos=dec_ring.staged_end();pos>lo;){
   --pos;
   if(auto* d=std::get_if<s::PreparedDraw>(dec_ring.slot(pos))){
    const std::uint8_t st=d->claim_state();
    if(st==1)return nullptr;  // the decode thread has reached this point: everything before it is its own
    if(st==0&&d->claim(2))return d;}}
  return nullptr;}
 void help_at_sync(){
  const auto t0=std::chrono::steady_clock::now();std::uint64_t n=0;
  for(;;){
   if(failed||decode_stop||decode_pending.load(std::memory_order_acquire)==0||gc::gpu_decode_enabled())break;
   s::PreparedDraw* d=help_pick();
   if(!d)break;
   const bool ok=d->capture_textures(texels)&&d->finish(help_scratch,false);  // the GX thread's own texel cache
   d->claim_done();
   if(!ok){fail_at(__LINE__);break;}
   n++;
   pending_done();
  }
  if(n){gx_help_draws.fetch_add(n,std::memory_order_relaxed);
   gx_help_ns.fetch_add(std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-t0).count()),std::memory_order_relaxed);}
  static auto last=std::chrono::steady_clock::now();static std::uint64_t shown=0;
  const auto now=std::chrono::steady_clock::now();
  if(now-last>=std::chrono::seconds(2)){const std::uint64_t all=gx_help_draws.load(std::memory_order_relaxed);
   if(all!=shown)std::fprintf(stderr,"[s1c] %.1fs: %llu draw batches decoded by the GX thread while it waited at syncs\n",std::chrono::duration<double>(now-last).count(),(unsigned long long)(all-shown));
   shown=all;last=now;}
 }
 // guest_only: wait only until nothing still reads guest RAM (token / draw-done acks); else for the full hand-off.
 bool wait_decoded(bool guest_only=false){
  const bool early=guest_only&&token_early();
  if(early)sync_waiting.store(true);  // S1: the decode thread puts phase 1 first meanwhile (seq_cst: pairs with decode_gpu_wait)
  kick_decode();
  if(early&&sync_help_on())help_at_sync();  // S1c: decode queued draws while waiting
  // Waiting here means decode or the GPU queue is behind. That is GX load, not an idle GX thread.
  {const auto done=[&]{return failed||decode_stop||(early?decode_pending.load(std::memory_order_acquire)==0:decode_outstanding.load(std::memory_order_acquire)==0);};
   while(!decode_idle_ev.wait(done)){}}
  if(early)sync_waiting.store(false);
  texel_epoch.fetch_add(1,std::memory_order_relaxed);  // every queued draw has read guest RAM: the ack may let the game rewrite it
  return !failed;}
 std::atomic<bool> sync_waiting{false};  // the GX thread waits for a sync's guest reads (wait_decoded(true))
 // decode thread: wait for queued jobs; false when stopping with none left
 bool decode_wait_input(){
  publish_gpu();  // nothing staged for the GPU thread while this thread sleeps
  IdleScope idle(&decode_idle_ns);
  while(!dec_ring.not_empty.wait([&]{return decode_stop||failed||!dec_ring.empty();})){}
  return !dec_ring.empty()&&!failed;}
 void decode_main(){
  pthread_setname_np(pthread_self(),"sagas-decode");nimbus_pin_thread_from_env("NIMBUS_PIN_DECODE");
  // Decode arenas need batches built in stream order on this thread (a present closes the open one): not with helper
  // threads or SAGAS_DECODE_ALL_FIRST, which finish draws past a present before the loop reaches it.
  aurora::gfx::gpu_decode::arena_set_allowed(decode_helper_count()==0&&!(std::getenv("SAGAS_DECODE_ALL_FIRST")&&std::getenv("SAGAS_DECODE_ALL_FIRST")[0]=='1'));
  if(ack_snapshot_on()){std::fprintf(stderr,"[gx] S1: syncs are acknowledged once queued draws have taken their guest reads (SAGAS_ACK_SNAPSHOT=1)\n");decode_main_s1();return;}
  const bool help=sync_help_on();
  if(help)std::fprintf(stderr,"[gx] S1c: the GX thread decodes queued draws while it waits at a sync (SAGAS_SYNC_HELP=0: off)\n");
  // SAGAS_DECODE_ALL_FIRST=1: finish the whole take's guest reads before handing any of it to the GPU queue, then
  // release all of its pending counts at once. push_gpu blocks while the GPU queue is full; before, every draw behind
  // that point stayed "pending" (still reading guest RAM, as far as token acks knew) although it was decoded or
  // decodable: on the 5825U / Vega 8 that GPU backpressure, not decode work, was the ~250 ms/s token drain.
  static const bool all_first=std::getenv("SAGAS_DECODE_ALL_FIRST")&&std::getenv("SAGAS_DECODE_ALL_FIRST")[0]=='1';
  for(;;){
   if(!decode_wait_input())break;
   // The take: every job published so far, processed in place in the ring (S1c's help scans the same slots); a job's
   // slot goes back to the GX thread after its hand-off.
   const std::uint64_t first=dec_ring.tail(),end=dec_ring.published();
   gc::gpu_mirror_batch_start();  // every job of this take was queued before now: its first mirror lookup scans for writes
   // SAGAS_DECODE_HELPERS=N: the take's guest-reading work (texel capture + vertex decode, 95% of this thread) is
   // shared with N helper threads before the in-order hand-off below. Every PE token / draw-done waits for this
   // drain (wait_decoded), and that wait stalled the GX thread ~28% and the CPU thread ~20% (heavy scene, 5825U).
   // Decode is a pure function of guest RAM per draw, so the output does not depend on which thread decodes it.
   const bool pre=parallel_decode(first,end);
   bool released=false,stop=false;
   if(all_first){
    if(!pre)for(std::uint64_t pos=first;pos<end&&!stop;++pos)
     if(auto* d=std::get_if<s::PreparedDraw>(dec_ring.slot(pos));d&&(!d->capture_textures(decode_texels)||!d->finish(decode_scratch))){fail_at(__LINE__);stop=true;}
    if(stop)break;
    pending_done(std::size_t(end-first));
    released=true;
   }
   for(std::uint64_t pos=first;pos<end;++pos){
    Job& job=*dec_ring.slot(pos);
    if(!released){
     bool mine=true;  // decoded here (or nothing to decode): its pending count is released here
     if(auto* d=std::get_if<s::PreparedDraw>(&job);d&&!pre){
      if(help&&!d->claim(1)){  // S1c: the GX thread took it at a sync and releases its pending count; wait until decoded
       mine=false;while(d->claim_state()!=3&&!failed)std::this_thread::yield();
       if(failed){stop=true;break;}}
      else if(!d->capture_textures(decode_texels)||!d->finish(decode_scratch)){fail_at(__LINE__);stop=true;break;}
     }
     if(mine)pending_done();  // guest RAM no longer read
    }
    if(std::holds_alternative<Present>(job)){gc::geo_census_frame();aurora::gfx::gpu_decode::arena_close();decode_boundary();gc::gpu_mirror_present();}  // frame boundary in stream order (SAGAS_GEO_CENSUS; the open decode arena; the next frame's pages of the GPU copy of guest RAM)
    if(!push_gpu(std::move(job))){stop=true;break;}
    handed();
    dec_ring.pop();  // the slot back to the GX thread (wakes a push() waiting for room)
   }
   publish_gpu();
   if(stop||failed)break;
  }
  publish_gpu();
  decode_outstanding.store(0);decode_pending.store(0);decode_idle_ev.notify();
 }
  // S1 decode loop (lazy since v4x). A job normally takes the one-step path - texel capture + finish, its pending
 // count, the hand-off - exactly as with S1 off, so S1 adds no work while no sync waits. When a sync waits (a token or
 // draw-done ack in wait_decoded), every job queued before it takes phase 1 at once (PreparedDraw::snapshot: every
 // guest read; Present: the mirror / arena / census steps, in stream order) and releases its pending count, so the
 // ack waits for no vertex decode and no GPU-queue space. Those jobs then run phase 2 (PreparedDraw::complete) and go
 // to the GPU queue in stream order before any later job. A hand-off blocked on a full GPU queue wakes only for a
 // waiting sync. v4r-v4v ran phase 1 for every job as soon as it was queued and woke the blocked hand-off for every
 // 4 pushes: at 6x that cost the decode thread 35-65% and the GX thread up to 18% more CPU and moved the wait into
 // push() instead of removing it.
 struct Ready{Job job;bool completed=false;};
 enum class Hand{done,full,stop};
 // local: the decode thread holds taken jobs that have no phase 1 yet (a waiting sync needs them too); seen: the
 // queue's published end when this thread last took from it
 Hand push_gpu_s1(Job& job,std::uint64_t seen,bool local){
  if(gpu_ring.full()){
   publish_gpu();
   const auto sync_work=[&]{return sync_waiting.load()&&(local||dec_ring.published()!=seen);};
   if(sync_work())return Hand::full;  // phase 1 for the sync first, then the hand-off
   decode_gpu_wait.store(true);  // seq_cst: pairs with sync_waiting (kick_decode)
   const auto b=std::chrono::steady_clock::now();
   {IdleScope idle(&decode_idle_ns);while(!gpu_ring.not_full.wait([&]{return failed||closing||!gpu_ring.full()||sync_work();})){}}
   decode_gpu_wait.store(false);
   push_block_ns.fetch_add(std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-b).count()),std::memory_order_relaxed);
   if(failed||closing)return Hand::stop;
   if(gpu_ring.full())return Hand::full;  // woken by a sync: its jobs' phase 1 first
  }
  if(failed||closing)return Hand::stop;
  outstanding.fetch_add(1,std::memory_order_relaxed);gpu_ring.emplace(std::move(job));
  if(++gpu_unpublished>=wake_batch())publish_gpu();
  return Hand::done;
 }
 void decode_main_s1(){
  std::deque<Ready> ready;  // phase 1 done for a sync; phase 2 and the hand-off pending (stream order)
  std::deque<Job> batch;    // taken from the ring (moved out), no phase 1 yet (stream order, after ready)
  std::uint64_t seen=0;     // the ring's published end when it was last taken
  // the published jobs onto the end of batch (waiting for one if wait); false: stop now
  const auto take=[&](bool wait)->bool{
   if(wait&&!decode_wait_input())return false;
   if(failed)return false;
   const std::uint64_t end=dec_ring.published();
   for(std::uint64_t pos=dec_ring.tail();pos<end;++pos){batch.push_back(std::move(*dec_ring.slot(pos)));dec_ring.pop();}
   seen=end;
   gc::gpu_mirror_batch_start();  // every job taken now was queued before now
   return true;};
  for(;;){
   // a sync waits: every job without its guest reads, taken or still queued, takes them now
   if(sync_waiting.load()&&(!batch.empty()||dec_ring.published()!=seen)){
    if(!take(false))break;
    bool ok=true;
    for(;!batch.empty();batch.pop_front()){
     Job& job=batch.front();
     if(auto* d=std::get_if<s::PreparedDraw>(&job);d&&!d->snapshot(decode_texels,decode_scratch)){fail_at(__LINE__);ok=false;break;}
     if(std::holds_alternative<Present>(job)){gc::geo_census_frame();aurora::gfx::gpu_decode::arena_close();decode_boundary();gc::gpu_mirror_present();}  // in phase-1 order, as in the one-step loop
     pending_done();  // its guest reads are taken
     ready.push_back(Ready{std::move(job)});
    }
    if(!ok)break;
    continue;
   }
   if(!ready.empty()){  // jobs whose phase 1 ran for a sync: phase 2 and the hand-off, in order, before any later job
    Ready& r=ready.front();
    if(!r.completed){if(auto* d=std::get_if<s::PreparedDraw>(&r.job);d&&!d->complete(decode_scratch)){fail_at(__LINE__);break;}r.completed=true;}
    const Hand h=push_gpu_s1(r.job,seen,!batch.empty());
    if(h==Hand::stop)break;
    if(h==Hand::done){ready.pop_front();handed();}
    continue;  // Hand::full: a sync woke the wait
   }
   if(batch.empty()&&!take(true))break;
   if(batch.empty())continue;
   // one-step path: exactly the loop with S1 off
   Job job=std::move(batch.front());batch.pop_front();
   if(auto* d=std::get_if<s::PreparedDraw>(&job);d&&(!d->capture_textures(decode_texels)||!d->finish(decode_scratch))){fail_at(__LINE__);break;}
   pending_done();  // guest RAM no longer read
   if(std::holds_alternative<Present>(job)){gc::geo_census_frame();aurora::gfx::gpu_decode::arena_close();decode_boundary();gc::gpu_mirror_present();}
   const Hand h=push_gpu_s1(job,seen,!batch.empty());
   if(h==Hand::stop)break;
   if(h==Hand::done)handed();
   else ready.push_back(Ready{std::move(job),true});  // a sync woke the wait: this job is handed off after its phase 1
  }
  publish_gpu();
  decode_outstanding.store(0);decode_pending.store(0);decode_idle_ev.notify();
 }
 // ---- parallel decode (SAGAS_DECODE_HELPERS): lock-free start / finish counters, each helper its own texel cache ----
 static unsigned decode_helper_count(){static const unsigned n=[]{const char* e=std::getenv("SAGAS_DECODE_HELPERS");const int v=e?std::atoi(e):0;return unsigned(v>0?(v>7?7:v):0);}();return n;}
 std::vector<s::PreparedDraw*> pd_jobs;std::atomic<std::size_t> pd_next{0},pd_left{0};std::atomic<unsigned> pd_active{0};
 std::atomic<std::uint64_t> pd_gen{0};std::atomic<bool> pd_fail{false},pd_stop{false};std::vector<std::thread> pd_threads;
 s::Event pd_go_ev,pd_done_ev;
 bool pd_work(gc::DecodeScratch& scratch,s::TexelCache& cache){  // claim draws until none are left; false if one failed
  bool ok=true;
  for(std::size_t i;(i=pd_next.fetch_add(1,std::memory_order_relaxed))<pd_jobs.size();){
   s::PreparedDraw* d=pd_jobs[i];
   if(!d->capture_textures(cache)||!d->finish(scratch)){ok=false;pd_fail.store(true,std::memory_order_relaxed);}
   if(pd_left.fetch_sub(1,std::memory_order_acq_rel)==1)pd_done_ev.notify();
  }
  return ok;
 }
 // pd_gen: even = a take's draws are ready in pd_jobs, odd = the decode thread is refilling pd_jobs (no helper inside).
 void pd_main(unsigned k){
  char name[16];std::snprintf(name,sizeof name,"sagas-decode%u",k+1);pthread_setname_np(pthread_self(),name);
  gc::DecodeScratch scratch;s::TexelCache cache;std::uint64_t seen=0;
  for(;;){
   const auto go=[&]{const std::uint64_t g=pd_gen.load(std::memory_order_acquire);return pd_stop.load()||(g!=seen&&(g&1u)==0u);};
   while(!pd_go_ev.wait(go)){}
   if(pd_stop.load())return;
   seen=pd_gen.load(std::memory_order_acquire);
   pd_active.fetch_add(1,std::memory_order_seq_cst);
   if((seen&1u)==0u&&pd_gen.load(std::memory_order_seq_cst)==seen)pd_work(scratch,cache);  // a ready take, not refilled since
   if(pd_active.fetch_sub(1,std::memory_order_acq_rel)==1)pd_done_ev.notify();
  }
 }
 bool parallel_decode(std::uint64_t first,std::uint64_t end){
  const unsigned h=decode_helper_count();if(!h)return false;
  std::size_t draws=0;for(std::uint64_t pos=first;pos<end;++pos)if(std::holds_alternative<s::PreparedDraw>(*dec_ring.slot(pos)))draws++;
  if(draws<2)return false;  // nothing to share: the plain loop does it
  if(pd_threads.empty())for(unsigned k=0;k<h;k++)pd_threads.emplace_back([this,k]{pd_main(k);});
  pd_gen.fetch_add(1,std::memory_order_seq_cst);  // odd: refilling; a helper that saw the last take leaves at once
  while(!pd_done_ev.wait([&]{return pd_active.load(std::memory_order_seq_cst)==0;})){}
  pd_jobs.clear();for(std::uint64_t pos=first;pos<end;++pos)if(auto* d=std::get_if<s::PreparedDraw>(dec_ring.slot(pos)))pd_jobs.push_back(d);
  pd_next.store(0,std::memory_order_relaxed);pd_left.store(pd_jobs.size(),std::memory_order_relaxed);pd_fail.store(false,std::memory_order_relaxed);
  pd_gen.fetch_add(1,std::memory_order_release);pd_go_ev.notify();  // even: ready
  pd_work(decode_scratch,decode_texels);
  // every draw done, and no helper still inside pd_work (it reads pd_jobs, which the next take refills)
  while(!pd_done_ev.wait([&]{return pd_left.load(std::memory_order_acquire)==0&&pd_active.load(std::memory_order_acquire)==0;})){}
  if(pd_fail.load()){fail_at(__LINE__);return false;}
  return true;
 }
 void pd_shutdown(){pd_stop.store(true);pd_go_ev.notify();for(auto& t:pd_threads)if(t.joinable())t.join();pd_threads.clear();}
 std::atomic<std::uint64_t> push_block_ns{0};  // NIMBUS_TOKEN_STATS: decode thread blocked on GPU-queue space
 std::size_t gpu_unpublished=0;  // decode thread: hand-offs staged in the GPU ring
 void publish_gpu(){if(gpu_unpublished){gpu_unpublished=0;gpu_ring.publish();}}
 template<class T>bool push_gpu(T&& job){
  if(gpu_ring.full()){
   publish_gpu();
   const auto b=std::chrono::steady_clock::now();
   {IdleScope idle(&decode_idle_ns);while(!gpu_ring.not_full.wait([&]{return failed||closing||!gpu_ring.full();})){}}
   push_block_ns.fetch_add(std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-b).count()),std::memory_order_relaxed);}
  if(failed||closing)return false;
  outstanding.fetch_add(1,std::memory_order_relaxed);
  gpu_ring.emplace(std::forward<T>(job));
  if(++gpu_unpublished>=wake_batch())publish_gpu();
  return true;}
#ifndef NIMBUS_FINAL_RELEASE   // 2.2 NOPROF: the LIVE.json status file (about 120 counters, every 30 frames): dev / test renderers only
 void status(const char* reason){const auto& ts=aurora::gfx::gxcore::texture_cache_tally();const auto ps=planner->stats();std::ofstream f(output+"/LIVE.json");f<<"{\"stream_pending\":"<<stream_pending<<",\"stream_pending_op\":"<<stream_pending_op<<",\"stream_resets\":"<<stream_resets<<",\"tokens_signaled\":"<<tokens_signaled<<",\"last_token\":"<<last_token<<",\"stream_bytes\":"<<stream_bytes<<",\"stream_commands\":"<<stream_commands<<",\"stream_dl_calls\":"<<stream_dl_calls<<",\"stream_unknown\":"<<stream_unknown<<",\"op_nop\":"<<opcode_counts[0]<<",\"op_cp\":"<<opcode_counts[1]<<",\"op_xf\":"<<opcode_counts[2]<<",\"op_xf_indexed\":"<<opcode_counts[3]<<",\"op_call_dl\":"<<opcode_counts[4]<<",\"op_bp\":"<<opcode_counts[5]<<",\"op_draw\":"<<opcode_counts[6]<<",\"op_other\":"<<opcode_counts[7]<<",\"redundant_bp\":"<<redundant_bp<<",\"redundant_cp\":"<<redundant_cp<<",\"redundant_xf\":"<<redundant_xf<<",\"batch_ends_bp\":"<<batch_ends_bp<<",\"batch_ends_cp\":"<<batch_ends_cp<<",\"batch_ends_xf\":"<<batch_ends_xf<<",\"batch_ends_other\":"<<batch_ends_other<<",\"batch_ends_xf_pos\":"<<batch_ends_xf_class[0]<<",\"batch_ends_xf_tex\":"<<batch_ends_xf_class[1]<<",\"batch_ends_xf_nrm\":"<<batch_ends_xf_class[2]<<",\"batch_ends_xf_dual\":"<<batch_ends_xf_class[3]<<",\"batch_ends_xf_light\":"<<batch_ends_xf_class[4]<<",\"batch_ends_xf_reg\":"<<batch_ends_xf_class[5]<<",\"rebatched\":"<<rebatched<<",\"palette_batches\":"<<palette_batches<<",\"palette_batches_pn\":"<<palette_batches_pn<<",\"palette_appends\":"<<palette_appends<<",\"palette_reject\":["<<palette_reject[0]<<","<<palette_reject[1]<<","<<palette_reject[2]<<","<<palette_reject[3]<<","<<palette_reject[4]<<"]"<<",\"palette_reject_ready\":["<<palette_reject_ready[1]<<","<<palette_reject_ready[2]<<","<<palette_reject_ready[3]<<","<<palette_reject_ready[4]<<","<<palette_reject_ready[5]<<"],\"palette_reject_key\":["<<palette_reject_key[0]<<","<<palette_reject_key[1]<<","<<palette_reject_key[2]<<"]"<<",\"rebatch_dirty\":["<<rebatch_dirty[0]<<","<<rebatch_dirty[1]<<","<<rebatch_dirty[2]<<","<<rebatch_dirty[3]<<","<<rebatch_dirty[4]<<","<<rebatch_dirty[5]<<"],\"rebatch_try\":["<<rebatch_try[0]<<","<<rebatch_try[1]<<","<<rebatch_try[2]<<","<<rebatch_try[3]<<"]"<<top_regs()<<",\"fast_appends\":"<<fast_appends<<",\"native_plan_batches\":"<<native_plan_batches<<",\"native_plan_merges\":"<<native_plan_merges<<",\"native_direct_draws\":"<<native_direct_draws<<",\"native_direct_bytes\":"<<native_direct_bytes<<",\"merged_draws\":"<<merged_draws<<",\"uniform_reuse_hits\":"<<aurora::gfx::uniform_reuse_hits()<<",\"uniform_reuse_bytes_saved\":"<<aurora::gfx::uniform_reuse_bytes()<<",\"uniform_large_pushes\":"<<aurora::gfx::uniform_large_pushes()<<",\"uniform_large_hits\":"<<aurora::gfx::uniform_large_hits()<<",\"uniform_small_pushes\":"<<aurora::gfx::uniform_small_pushes()<<",\"uniform_small_hits\":"<<aurora::gfx::uniform_small_hits()<<",\"snapshot_ns\":"<<snapshot_ns<<",\"owned_snapshot_bytes\":"<<(ps.owned_bytes+native_owned_bytes.load())<<",\"planning_ns\":"<<ps.planning_ns<<",\"producer_wait_ns\":"<<ps.producer_wait_ns<<",\"gpu_queue_wait_ns\":"<<ps.submission_ns<<",\"gpu_submit_ns\":"<<gpu_submit_ns<<",\"fifo_draw_commands\":"<<fifo_draw_commands<<",\"texture_uploads\":"<<ts.uploads<<",\"texture_hits\":"<<ts.hits<<",\"texture_cache_entries\":"<<ts.entries<<",\"texture_cache_bytes\":"<<ts.resident_bytes<<",\"texture_evictions\":"<<ts.evictions<<",\"xfb_frames\":"<<xfb_frames<<",\"draw_done_frames\":"<<draw_done_frames<<",\"game_fps\":"<<shown_fps<<",\"game_vps\":"<<game_vps<<",\"speed_ratio\":"<<game_speed<<",\"max_speed\":"<<metrics().max_speed<<",\"load_cpu\":"<<metrics().load_cpu<<",\"load_gx\":"<<load_gx<<",\"load_gx_thread\":"<<load_gx_thread<<",\"load_decode\":"<<load_decode<<",\"load_gpu\":"<<load_gpu<<",\"gx_present_hz\":"<<present_hz<<",\"backend\":\""<<backend<<"\",\"draws\":"<<draws<<",\"frames\":"<<frames<<",\"copies\":"<<copies<<",\"fifo_bridge_bytes\":"<<bytes<<",\"failed\":"<<(failed?"true":"false")<<",\"menu_open\":"<<(menu.open?"true":"false")<<",\"paused\":"<<(controls.paused?"true":"false")<<",\"menu_redraws\":"<<menu_redraws<<",\"menu_partial_flushes\":"<<menu_partial_flushes<<",\"status\":\""<<reason<<"\",\"native_fifo_bypass\":false,\"mesh_published\":"<<mesh_published<<",\"mesh_matched\":"<<mesh_matched<<",\"mesh_binding_mismatch\":"<<mesh_mismatch<<",\"mesh_overflow\":"<<mesh_overflow<<",\"native_lists\":"<<mesh_cache.stats.lists<<",\"native_primitives\":"<<mesh_cache.stats.primitives<<",\"native_geometry_fifo_bytes_bypassed\":"<<mesh_cache.stats.bytes_bypassed<<",\"mesh_cache_hits\":"<<mesh_cache.stats.hits<<",\"mesh_cache_misses\":"<<mesh_cache.stats.misses<<",\"mesh_rejected\":"<<mesh_cache.stats.rejected<<"}\n";}
#else
 void status(const char*){}   // a final release renderer writes no LIVE.json
#endif
 // Auto: Vulkan everywhere. It used to pick OpenGL on Intel GPUs ("faster there with Mesa"), but on the Meteor Lake
 // laptop Vulkan reached 189 fps uncapped while GL stays at 60 (its present path keeps vsync), since r42 GL aborted at
 // start (24 KiB palette uniform vs the 16 KiB compatibility-mode default, fixed in r70), and GL/GLES still fail a draw
 // capture ~61 s into the gate recording (live_graphics.cpp:160, also in r33). GL/GLES stay selectable by hand.
 // Auto backend (the menu's Auto with Vulkan asked for - the host's default): Vulkan when Dawn finds a GPU Vulkan adapter
 // here, else desktop OpenGL - an older GPU whose kernel driver has no Vulkan (a GCN 1.0 card on the radeon driver, the
 // R7 250). Decided before the window and the GL driver load, so the OpenGL settings below apply (aurora's own
 // fallback after a failed Vulkan start would skip them). The answer is kept in user/vulkan-probe.txt with a fingerprint
 // of the GPUs, their kernel drivers and the installed Vulkan drivers: Dawn is asked again only when that changes (the
 // ask costs 20-150 ms). A Vulkan start that fell back, or crashed or hung (its marker user/vulkan-start.txt is still
 // there at the next start), keeps OpenGL for that fingerprint.
 static bool vulkan_adapter(){
  const wgpu::InstanceFeatureName need[]{wgpu::InstanceFeatureName::TimedWaitAny};
  const wgpu::InstanceDescriptor id{.requiredFeatureCount=1,.requiredFeatures=need};
  const wgpu::Instance inst=wgpu::CreateInstance(&id);if(!inst)return false;
  const wgpu::RequestAdapterOptions o{.featureLevel=wgpu::FeatureLevel::Compatibility,.powerPreference=wgpu::PowerPreference::HighPerformance,.backendType=wgpu::BackendType::Vulkan};
  wgpu::Adapter a;
  const auto fut=inst.RequestAdapter(&o,wgpu::CallbackMode::WaitAnyOnly,[&](wgpu::RequestAdapterStatus s,wgpu::Adapter got,wgpu::StringView){if(s==wgpu::RequestAdapterStatus::Success)a=std::move(got);});
  if(inst.WaitAny(fut,5000000000)!=wgpu::WaitStatus::Success||!a)return false;
  wgpu::AdapterInfo info;a.GetInfo(&info);return info.backendType==wgpu::BackendType::Vulkan&&info.adapterType!=wgpu::AdapterType::CPU;}
 // A CPU adapter is never a Nimbus device: it is refused, with no switch to allow it.
 static std::string gpu_fingerprint(){
  namespace fs=std::filesystem;std::error_code ec;std::vector<std::string> parts;
  for(const auto& e:fs::directory_iterator("/sys/class/drm",ec)){const auto name=e.path().filename().string();if(name.rfind("renderD",0)!=0)continue;
   std::string s=name+":"+fs::read_symlink(e.path()/"device"/"driver",ec).filename().string();
   for(const char* k:{"vendor","device"}){std::ifstream f(e.path()/"device"/k);std::string v;f>>v;s+=":"+v;}
   parts.push_back(s);}
  const char* xdg=std::getenv("XDG_DATA_HOME");const char* home=std::getenv("HOME");
  const std::string user_icd=xdg&&*xdg?std::string(xdg)+"/vulkan/icd.d":home&&*home?std::string(home)+"/.local/share/vulkan/icd.d":std::string();
  for(const std::string& d:{std::string("/usr/share/vulkan/icd.d"),std::string("/etc/vulkan/icd.d"),user_icd})if(!d.empty())
   for(const auto& e:fs::directory_iterator(d,ec)){const auto w=fs::last_write_time(e.path(),ec);parts.push_back(e.path().string()+"@"+std::to_string(static_cast<long long>(ec?0:w.time_since_epoch().count())));}
  std::sort(parts.begin(),parts.end());std::string f;for(const auto& s:parts)f+=s+";";return f;}
 static void keep_backend_answer(const std::string& user,const std::string& fp){std::ofstream f(user+"/vulkan-probe.txt");f<<fp<<"\nvulkan\n";}
 // Only a "vulkan" answer is kept across starts. A machine without a GPU Vulkan adapter probes again every start
 // (1-150 ms): a cached "gl" would outlive a driver install, and worse - 2026-10-27, this laptop: a run that could not
 // open a window at all (no X cookie) left the start marker, the next start read "Vulkan did not start last time",
 // cached OpenGL for the GPU, and every run after that drew the game through Dawn's GL backend on Intel, which
 // breaks the characters. Now a marker means "try Vulkan once more"; only two unfinished Vulkan starts in a row with
 // a GPU Vulkan adapter still present give OpenGL, and only for that start.
 unsigned vk_start_fails=0;
 AuroraBackend auto_backend(const std::string& user){
#if 1   // Use Vulkan for the desktop graphics backend.
  (void)user;
  return BACKEND_VULKAN;
#else   // the 1.9 rule (Vulkan, else OpenGL), kept for the 2.x work
  const std::string fp=gpu_fingerprint();std::error_code ec;
  {std::ifstream f(user+"/vulkan-start.txt");if(f){int n=0;f>>n;vk_start_fails=unsigned(std::max(n,1));}}
  std::filesystem::remove(user+"/vulkan-start.txt",ec);
  if(vk_start_fails==0){std::ifstream f(user+"/vulkan-probe.txt");std::string kept,answer;
   if(std::getline(f,kept)&&std::getline(f,answer)&&kept==fp&&answer=="vulkan")return BACKEND_VULKAN;}
  const bool vk=vulkan_adapter();
  if(vk&&vk_start_fails<2){
   if(vk_start_fails)std::fprintf(stderr,"SAGAS GX: the last Vulkan start did not finish; trying Vulkan once more\n");
   keep_backend_answer(user,fp);return BACKEND_VULKAN;}
  std::fprintf(stderr,vk?"SAGAS GX: Vulkan did not finish starting twice in a row; running on OpenGL this time\n":"SAGAS GX: no GPU Vulkan adapter here; running on OpenGL\n");
  vk_start_fails=0;return BACKEND_OPENGL;
#endif
 }
 void run(){
  setenv("AURORA_SYNC_PIPELINES","1",1);
  std::filesystem::create_directories(output+"/user");std::filesystem::create_directories(output+"/cache");
  nimbus::pipes::set_missed_path(output+"/user/pipelines-missed.nplm");   // 2.0 GS B1: keys built after the gate (fed back by B3)
  setenv("NIMBUS_PS2_PIPELINE_LIST",(output+"/user/ps2_pipelines.bin").c_str(),0);   // 2.0 GS B2: the PS2 warm list persists like the PSP one (no host set it; an explicit value wins)
  // The windowed host can share a Dawn cache database per
  // console, shared by all of its games, so a game that was never started boots warm once its console's boot set was built by any
  // game of that console (or by the app's first-open precompile). In the app's layout <root>/games/<GAME_ID>[/out] it is
  // <root>/shader-cache/<gc|gba|psp|ps2>; NIMBUS_SHADER_CACHE_DIR=<dir> names the parent instead. A run with any other output
  // folder (tools, tests) keeps its own <output>/cache, so a first and a second launch can still be measured in isolation.
  auto user=output+"/user",cache=output+"/cache";
  {const char* g=std::getenv("NIMBUS_GAME_ID");const std::string id=g&&*g?std::string(g):std::string(controls.game_id,strnlen(controls.game_id,sizeof controls.game_id));
   if(const nimbus::precompile::Game* game=nimbus::precompile::find_game(id);game&&nimbus::precompile::locked_console(game->console)){   // (a GameCube game keeps its own <output>/cache, with the rows it learned, exactly as in 1.9)
    static const char* const names[4]={"gc","gba","psp","ps2"};const std::string con=names[static_cast<unsigned>(game->console)&3u];std::string shared;
    if(const char* e=std::getenv("NIMBUS_SHADER_CACHE_DIR");e&&*e)shared=std::string(e)+"/"+con;
    else{std::filesystem::path q=std::filesystem::path(output).lexically_normal();
     for(int depth=0;depth<4&&!q.empty()&&q.has_parent_path()&&q!=q.parent_path();depth++,q=q.parent_path())
      if(q.filename()==id&&q.parent_path().filename()=="games"){shared=(q.parent_path().parent_path()/"shader-cache"/con).string();break;}}
    if(!shared.empty()){std::error_code ec;std::filesystem::create_directories(shared,ec);if(!ec){cache=shared;shader_cache_root=std::filesystem::path(shared).parent_path().string();std::fprintf(stderr,"[pipes] pipeline cache: %s (shared by every %s game)\n",cache.c_str(),con.c_str());}}}}
#if EOP_NIMBUS_PROFILES
  if(precompile_all_mode()){   // AOT first launch: start in the first console's cache and keep the rows of the shared start-up pipelines
   shader_cache_root.clear();   // (the marker is this session's to write, not to check)
   if(const PrecompileRow* first=precompile_first()){cache=precompile_root()+"/"+first->dir;std::error_code ec;std::filesystem::create_directories(cache,ec);}
   aurora::webgpu::cache_capture(true);}
#endif
  AuroraConfig c{};bool auto_vulkan=false;
  static const std::string window_title=[]{
   const char* t=std::getenv("NIMBUS_GAME_TITLE");
   return (t&&*t) ? std::string("Eye of Providence - ")+t : std::string("Eye of Providence");
  }();
  c.appName=window_title.c_str();
  // SAGAS_RESOURCES: folder of the bundled pipeline seed (initial_pipeline_cache.db), set by the host.
  if(const char* res=std::getenv("SAGAS_RESOURCES");res&&*res)c.resourcesPath=res;
  else if(const char* man=std::getenv("NIMBUS_PIPELINE_MANIFEST");man&&*man)c.resourcesPath=man;   // 2.0 GS B3: the game's manifest folder holds the aurora seed (initial_pipeline_cache.db), gecore.bin and gscore.bin
  c.userPath=user.c_str();c.cachePath=cache.c_str();c.desiredBackend=BACKEND_VULKAN;if(backend=="gl"||backend=="gles")std::fprintf(stderr,"Eye of Providence: requested %s, using the Vulkan backend\n",backend.c_str());   /* AOT: "d3d12" is no longer a backend (refused). 2.0: neither is OpenGL / OpenGL ES */c.msaa=1;c.maxTextureAnisotropy=1;c.windowWidth=640;c.windowHeight=480;c.windowPosX=-1;c.windowPosY=-1;{const char* w=std::getenv("SAGAS_WINDOW");unsigned ww=0,wh=0;int wx=-1,wy=-1;if(w&&std::sscanf(w,"%ux%u+%d+%d",&ww,&wh,&wx,&wy)>=2&&ww>=160&&wh>=120){c.windowWidth=ww;c.windowHeight=wh;if(wx>=0&&wy>=0){c.windowPosX=wx;c.windowPosY=wy;}}}c.logLevel=LOG_INFO;c.pauseOnFocusLost=kPauseOnFocusLost;c.vsync=false;
#if defined(NIMBUS_PSP_GE) && NIMBUS_PSP_GE && !defined(__ANDROID__)
  if(!std::getenv("SAGAS_WINDOW")&&s::input::system_of(std::getenv("NIMBUS_GAME_ID"))==s::input::System::PSP&&SDL_InitSubSystem(SDL_INIT_VIDEO)){   // a PSP picture is wide and small: not the GameCube's 640x480
   SDL_Rect r{};if(SDL_GetDisplayUsableBounds(SDL_GetPrimaryDisplay(),&r))if(const int k=s::psp::window_scale(r.w,r.h)){c.windowWidth=unsigned(480*k);c.windowHeight=unsigned(272*k);}
   SDL_QuitSubSystem(SDL_INIT_VIDEO);}
#endif
  if(s::local2_mode()){c.allowJoystickBackgroundEvents=true;   // 2.2 LOCALPLAY: both players' pads reach the game whichever window has focus (LOCAL 2 PLAYERS only)
#if !defined(__ANDROID__)
   if(const char* w=std::getenv("SAGAS_WINDOW");w&&!std::strncmp(w,"split:",6)&&s::local2_player()){   // two-console session: window 1 left half, window 2 right half
    if(SDL_InitSubSystem(SDL_INIT_VIDEO)){SDL_Rect r{};if(SDL_GetDisplayUsableBounds(SDL_GetPrimaryDisplay(),&r)&&r.w>=320&&r.h>=240){
      c.windowWidth=unsigned(r.w/2);c.windowHeight=unsigned(r.h);c.windowPosX=r.x+(s::local2_player()==2?r.w/2:0);c.windowPosY=r.y;}SDL_QuitSubSystem(SDL_INIT_VIDEO);}}
#endif
  }
  // Next-launch menu settings.
  {s::Settings pre;pre.load(user);c.vsync=pre.get("vsync",0)!=0;const int saved_msaa=pre.get("msaa",1);c.msaa=saved_msaa<=1?1:4;
   if(saved_msaa!=int(c.msaa)){pre.set("msaa",int(c.msaa));msaa_migrated=true;}c.maxTextureAnisotropy=std::uint16_t(std::max(1,pre.get("anisotropy",1)));
   // A backend picked in the menu that crashed or hung while starting last time (its start marker is still
   // there): back to Auto, so the game always starts again.
   const std::string trial=user+"/backend-start.txt";
   if(std::filesystem::exists(trial)){std::error_code ec;std::filesystem::remove(trial,ec);
    if(pre.get("backend",0)!=0){std::fprintf(stderr,"SAGAS GX: graphics backend %d did not start last time; back to Auto\n",pre.get("backend",0));pre.set("backend",0);backend_reset=true;}}
#if defined(__ANDROID__)
   c.startFullscreen=true;   /* handhelds always run full screen (system bars hidden); the desktop Fullscreen setting does not apply */
#else
   c.startFullscreen=pre.get("fullscreen",0)!=0;
#endif
   int b=pre.get("backend",0);
   if(b==2||b==3){b=0;pre.set("backend",0);backend_reset=true;}   // 2.0: a saved OpenGL / OpenGL ES choice goes back to Auto on every platform (Vulkan only)
   if(b==4){b=0;pre.set("backend",0);backend_reset=true;}   // AOT precompile: a saved Direct3D 12 choice goes back to Auto (Direct3D is refused)
   if(b!=0)if(FILE* f=std::fopen(trial.c_str(),"w")){std::fprintf(f,"%d\n",b);std::fclose(f);}if(b==1)c.desiredBackend=BACKEND_VULKAN;
   else if(c.desiredBackend==BACKEND_VULKAN){c.desiredBackend=auto_backend(user);auto_vulkan=c.desiredBackend==BACKEND_VULKAN;}
   backend=graphics_backend_name(c.desiredBackend);
   internal_scale=unsigned(std::clamp(pre.get("scale",1),1,6));}
  // Mesa crashes linking GL programs from a warm program-binary cache
  // (native/sagas/README.md): keep both caches off for GL/GLES unless the
  // user chose otherwise. Must precede driver load.
  // Dawn's GL backend cannot create an EGL surface for a native Wayland window: run GL
  // through XWayland unless the user picked a video driver.
  if((c.desiredBackend==BACKEND_OPENGL||c.desiredBackend==BACKEND_OPENGLES)&&getenv("WAYLAND_DISPLAY")&&getenv("DISPLAY")&&!getenv("SDL_VIDEO_DRIVER"))setenv("SDL_VIDEO_DRIVER","x11",0);
  if(c.desiredBackend==BACKEND_OPENGL||c.desiredBackend==BACKEND_OPENGLES){setenv("MESA_SHADER_CACHE_DISABLE","true",0);setenv("AURORA_DISABLE_GL_PROGRAM_BINARY_CACHE","1",0);}
  if(auto_vulkan)if(FILE* f=std::fopen((user+"/vulkan-start.txt").c_str(),"w")){std::fprintf(f,"%u\n",vk_start_fails+1);std::fclose(f);}  // unfinished-start count
  // PSP supplies its own GE picture. The shared GX channels only serve the
  // frontend here; larger actual work still uses the existing spill/grow path.
  const char* const staging_game_env=std::getenv("NIMBUS_GAME_ID");
  const std::string staging_game_id=staging_game_env&&*staging_game_env?std::string(staging_game_env)
      :std::string(controls.game_id,strnlen(controls.game_id,sizeof controls.game_id));
  const auto staging_profile=nimbus::sagas::input::system_of(staging_game_id.c_str())==nimbus::sagas::input::System::PSP
      ?aurora::gfx::SharedStagingProfile::ExternalPicture:aurora::gfx::SharedStagingProfile::Default;
  if(!aurora::gfx::configure_shared_staging(staging_profile)){fail_at(__LINE__);return;}
  char name[]="sagas-gx-graphics";char* argv[]={name,nullptr};auto info=aurora_initialize(1,argv,&c);
  if(info.backend!=c.desiredBackend){  // the chosen backend is not available here: keep the one that started, setting back to Auto
   if(info.backend==BACKEND_NULL||info.backend==BACKEND_AUTO)fail_at(181);
   std::fprintf(stderr,"SAGAS GX: the requested graphics backend did not start; running on %s, setting back to Auto\n",info.backend==BACKEND_VULKAN?"Vulkan":info.backend==BACKEND_OPENGL?"OpenGL":info.backend==BACKEND_OPENGLES?"OpenGL ES":"another backend");
   {s::Settings pre;pre.load(user);if(pre.get("backend",0)!=0){pre.set("backend",0);backend_reset=true;}}
   c.desiredBackend=info.backend;backend=graphics_backend_name(c.desiredBackend);}
  {std::error_code ec;std::filesystem::remove(user+"/backend-start.txt",ec);std::filesystem::remove(user+"/vulkan-start.txt",ec);}
  // App icon (one-file builds: NIMBUS_ICON, a PNG the host unpacked) for the window, taskbar and dock.
  if(const char* ip=std::getenv("NIMBUS_ICON");ip&&*ip){
   if(auto img=aurora::gfx::png::load_png_file(ip);img&&img->format==wgpu::TextureFormat::RGBA8Unorm&&img->data.size()>=std::size_t(img->width)*img->height*4){
    if(SDL_Surface* sf=SDL_CreateSurfaceFrom(int(img->width),int(img->height),SDL_PIXELFORMAT_RGBA32,img->data.data(),int(img->width*4))){
     SDL_SetWindowIcon(aurora::window::get_sdl_window(),sf);SDL_DestroySurface(sf);}}}
  // GPU vertex decode needs the device to take its compute pipelines (built here, at startup): a device that does not
  // (an old GL driver) decodes on the CPU, which gives the same frames.
  if(!(std::getenv("SAGAS_GPU_DECODE")&&std::getenv("SAGAS_GPU_DECODE")[0]=='0')&&!aurora::gfx::gpu_decode::prepare()){
   std::fprintf(stderr,"SAGAS GX: this GPU did not take the vertex decode shaders; decoding on the CPU\n");gc::gpu_decode_set_block(gc::kGpuDecodeBlockDevice,true);gpu_decode_unusable=true;}
#if !EOP_NIMBUS_PROFILES
  // A standalone host owns the entire picture. Explicit performance.ini
  // settings still enable any of these diagnostics.
  hud.fps = hud.speed = hud.maximum = hud.load = false;
#endif
  hud.load_settings(user);menu.on_ai_cache_flush=[this]{
#if defined(NIMBUS_PSP_GE) && NIMBUS_PSP_GE
   psp_graphics.clear_ai_cache();
   psp_graphics2.clear_ai_cache();
#endif
#if defined(NIMBUS_PS2_GS) && NIMBUS_PS2_GS
   ps2_graphics.clear_ai_cache();
#endif
  };menu.init(output,graphics_backend_name(c.desiredBackend),&controls,&hud,&internal_scale);NIMBUS_PSP_TEXT_SETTINGS_READY NIMBUS_PS2_SETTINGS_READY if(msaa_migrated)menu.show_toast("Antialiasing updated to a supported setting");   /* 2.2 MENU: no graphics-backend toast: there is no backend choice (Vulkan only); backend_reset only cleans an old key */if(const char* mv=std::getenv("NIMBUS_MOVIES");mv&&*mv)movies.load_pack(mv);pthread_setname_np(pthread_self(),"sagas-gpu");nimbus_pin_thread_from_env("NIMBUS_PIN_GPU");
  {std::lock_guard lock(mutex);ready=true;}initialized.notify_one();
  init_input();apply_saved_input();
  // Internal resolution: the EFB renders at 640x480 times this factor; GX
  // viewports, scissors and copies map from logical 640x480 coordinates.
  {const char* e=std::getenv("SAGAS_GX_SCALE");internal_scale=e?std::clamp(std::atoi(e),1,8):internal_scale;}menu.apply_textures();
  aurora_lock_efb_size(640u*internal_scale,528u*internal_scale);aurora::gfx::set_preserve_efb_between_frames(true);
  // Sagas presents from the GPU XFB copy; RAM XFB bytes only on request.
  aurora::gfx::set_xfb_copy_to_ram(std::getenv("SAGAS_XFB_TO_RAM")&&std::getenv("SAGAS_XFB_TO_RAM")[0]=='1');bool in_frame=false;
  decode_init(user);
  loading_phase();
  diag_begin();
  auto next_poll=std::chrono::steady_clock::time_point{};
  while(!failed){
   const auto now=std::chrono::steady_clock::now();
   if(now>=next_poll){
    NIMBUS_BG_PROBE(bg_probe.a=BgProbe::cpu_ms());
    const auto* event=aurora_update();NIMBUS_BG_PROBE(bg_probe.b=BgProbe::cpu_ms());for(;event&&event->type!=AURORA_NONE;event++){if(event->type==AURORA_EXIT)fail_at(191);
#if defined(__ANDROID__)
     else if(event->type==AURORA_PAUSED||event->type==AURORA_UNPAUSED){surface_paused=event->type==AURORA_PAUSED;if(surface_paused){touch.clear();release_held_inputs();}sagas_audio_set_background(surface_paused);update_pause();continue;}
     else if(event->type==AURORA_SDL_EVENT&&(event->sdl.type==SDL_EVENT_FINGER_DOWN||event->sdl.type==SDL_EVENT_FINGER_MOTION||event->sdl.type==SDL_EVENT_FINGER_UP||event->sdl.type==SDL_EVENT_FINGER_CANCELED)){const bool menuToggle=touch.event(event->sdl.tfinger,menu.open);if(touch.downNote.fresh){touch.downNote.fresh=false;if(s::input::input_log()){const ImVec2 ds=ImGui::GetIO().DisplaySize;std::fprintf(stderr,"[input] finger down %.0f,%.0f px of %.0fx%.0f -> control %d\n",touch.downNote.x*ds.x,touch.downNote.y*ds.y,ds.x,ds.y,touch.downNote.target);}}const auto act=touch.consume_action();if(act==s::AndroidTouch::Action::Graphics){menu.cycle_graphics();if(s::input::input_log())std::fprintf(stderr,"[input] look -> %s (GFX touch)\n",menu.graphics_summary().c_str());}if(act==s::AndroidTouch::Action::EditToggled)update_pause();if(menuToggle){touch.clear();menu.toggle();update_pause();}continue;}
#endif
     else if(menu.end_on&&event->type==AURORA_SDL_EVENT&&((event->sdl.type==SDL_EVENT_GAMEPAD_BUTTON_DOWN&&(event->sdl.gbutton.button==SDL_GAMEPAD_BUTTON_SOUTH||event->sdl.gbutton.button==SDL_GAMEPAD_BUTTON_EAST||event->sdl.gbutton.button==SDL_GAMEPAD_BUTTON_START))||
             (event->sdl.type==SDL_EVENT_KEY_DOWN&&!event->sdl.key.repeat&&(event->sdl.key.key==SDLK_RETURN||event->sdl.key.key==SDLK_KP_ENTER||event->sdl.key.key==SDLK_ESCAPE||event->sdl.key.key==SDLK_SPACE)))){menu.end_ok=true;continue;}   // 2.2 MENU: OK on the session-end card
     else if(event->type==AURORA_SDL_EVENT&&(event->sdl.type==SDL_EVENT_GAMEPAD_BUTTON_DOWN||event->sdl.type==SDL_EVENT_GAMEPAD_BUTTON_UP)){handle_pad_button(event->sdl.gbutton);continue;}
     NIMBUS_PSP_TYPING_EVENT(*event)
     else if(event->type==AURORA_SDL_EVENT&&(event->sdl.type==SDL_EVENT_KEY_DOWN||event->sdl.type==SDL_EVENT_KEY_UP)&&!event->sdl.key.repeat&&handle_key(event->sdl.key))continue;
     else if(event->type==AURORA_SDL_EVENT&&event->sdl.type==SDL_EVENT_KEY_DOWN&&!event->sdl.key.repeat){auto cb=hotkey_cb.load();if(cb)cb(hotkey_user,int(event->sdl.key.key),int(event->sdl.key.mod));}}
    NIMBUS_BG_PROBE(bg_probe.c=BgProbe::cpu_ms());
    pad_hold_tick();poll_input();next_poll=now+std::chrono::milliseconds(4);
#if defined(__ANDROID__)
    if(const int r=g_android_req.exchange(0,std::memory_order_acq_rel)){   // 2.2 MENU: the launcher's END AND PLAY (1), Android's Back (2)
     if(r&1){menu.quit_request=true;std::fprintf(stderr,"SAGAS GX: ended from the launcher (END AND PLAY)\n");}
     if((r&2)&&!menu.quit_request){
      if(touch.edit){touch.end_edit(false);touch.consume_action();update_pause();menu.show_toast("Touch layout cancelled");}
      else{if(!menu.open){menu.toggle();update_pause();}s::nui::M().want_leave=true;}}}
    if(menu.library_request){menu.library_request=false;if(!(menu.netplay.active()&&!s::local2_player())){if(touch.edit){touch.end_edit(false);touch.consume_action();}if(menu.open){menu.toggle();update_pause();}   // LIBRARY: the menu closes, the game pauses with its window
     if(auto f=g_android_library.load(std::memory_order_acquire))f();std::fprintf(stderr,"Eye of Providence: returning to the library with the game paused\n");}}
#endif
    if(NpStats ns;np_stats.take(ns))menu.netplay.note(ns);   // 2.2 MENU: the session-end notice reads the latest state every poll, not only per drawn frame
    end_notice_watch();
    {int ph;{std::lock_guard l(end_m);ph=end_phase;}
     if(ph==1){menu.end_game_on=false;{std::lock_guard l(end_m);end_phase=menu.end_on?2:3;}end_cv.notify_all();}   // the host is closing: hold only for a notice
     if(menu.end_ok){menu.end_ok=false;menu.end_on=false;menu.end_game_on=true;if(ph==2)end_release();}}
    NIMBUS_BG_PROBE(bg_probe.d=BgProbe::cpu_ms();bg_probe.measured=true);
   }
   if(surface_paused&&!closing&&!failed){NIMBUS_BG_PROBE(bg_probe.wake());std::this_thread::sleep_for(std::chrono::milliseconds(50));continue;}   // 2.2 MENU (pause and resume rule 1): in the background the loop wakes 20 times a second, not 250
   NIMBUS_BG_PROBE(bg_probe.back());
   if(menu.quit_request&&!failed.exchange(true)){std::fprintf(stderr,"SAGAS GX: quit from the menu\n");end_release();}  // host sees closed(); also wake a close held for the session-end notice
   if(failed)break;
   if(decode_measure_wanted&&!in_frame&&!decode_measuring)decode_measure([&]{if(last_present_addr){aurora::vi::set_next_xfb(last_present_addr);aurora::vi::show_queued_xfb();}menu.draw(metrics());});  // Measure again / a resolution without an answer: between frames
   if(NpStats ns;np_stats.take(ns))menu.netplay.note(ns);
   if(gpu_ring.empty()){
    {IdleScope idle(&gpu_idle_ns);gpu_ring.not_empty.wait([&]{return closing||failed||!gpu_ring.empty();},NIMBUS_PS2_IDLE_WAIT(4000000));}gc_rumble_tick();NIMBUS_PS2_IDLE
    NIMBUS_PSP2_SERVICE   /* 2.2 LOCALPLAY: console 2's frames of a one-window LOCAL 2 PLAYERS session (none otherwise) */
    if(gpu_ring.empty()){if(closing||failed)break;
     // Pausing may strand an unfinished game frame: no Present job can arrive while the CPU is paused.
     // Submit that packet with the menu over the last complete XFB. EFB colour/depth are preserved by
     // begin_frame(), so queued game draws can resume from the same pixels after the menu closes.
     if((menu.open||controls.paused||menu.end_on||(menu.netplay.active()&&std::strcmp(menu.netplay.last.state,"running")))&&std::chrono::steady_clock::now()-last_present>std::chrono::milliseconds(16)){
      const bool partial=in_frame;
      if(in_frame||aurora_begin_frame()){
       if(last_present_addr)aurora::vi::set_next_xfb(last_present_addr);
       aurora::vi::show_queued_xfb();overlay();aurora_end_frame();in_frame=false;
       ++menu_redraws;if(partial)++menu_partial_flushes;
       status("paused redraw");
      }
      last_present=std::chrono::steady_clock::now();
     }
     continue;}
   }
#if defined(__ANDROID__)
   // Surface destruction can race the event poll. Keep the next job queued when
   // begin_frame reports a temporarily unavailable Android surface.
   if(!in_frame&&!std::holds_alternative<StyleReset>(gpu_ring.front())){
    if(!aurora_begin_frame()){
     if(aurora::window::is_paused()||!aurora::window::is_presentable()){
      std::this_thread::sleep_for(std::chrono::milliseconds(4));continue;
     }
     fail_at(202);break;
    }
    in_frame=true;
   }
#endif
   std::optional<Job> next;next.emplace(std::move(gpu_ring.front()));gpu_ring.pop();  // the slot back to the decode thread
   if(std::holds_alternative<StyleReset>(*next)) {
    agb_pending.reset();agb_spans.clear();
    // Held interpolation draws have not necessarily initialized style history yet.
    ip_frame.clear(); ip_prev.clear(); ip_cur.clear(); ip_vtx_prev.clear(); ip_vtx_cur.clear(); ip_pending=false;
    // Decide here, after all earlier jobs: GX can be ahead of the first styled draw.
    if(!aurora::gfx::gxcore::visual_fx_needs_reset()){job_done();continue;}
    // Retire the old picture before recording new-state draws.
    if(in_frame){aurora::gfx::end_style_picture();aurora_end_frame();in_frame=false;}
    aurora::gfx::gxcore::reset_visual_fx();
    job_done();continue;
   }
   if(!in_frame){if(!aurora_begin_frame()){fail_at(202);break;}in_frame=true;}
   if(agb_active&&!std::holds_alternative<AgbSceneJob>(*next))agb_flush();
   if(auto* d=std::get_if<s::PreparedDraw>(&*next)){
    if(ip_active){if(!d->finish(gpu_scratch))fail_at(205);else ip_frame.push_back(std::move(*next));}
    else draw_real(*d);}
   NIMBUS_PSP_GX_BRANCH NIMBUS_PS2_GX_BRANCH else if(auto* agb=std::get_if<AgbSceneJob>(&*next)){
    agb_active=true;ip_active=false;ip_frame.clear();ip_pending=false;
    if(agb->raw&&!agb->scene)agb->scene=agb_resolve_raw(*agb->raw);
    if(!agb->scene)continue;
    if(agb->raw&&agb->raw->console){agb2_active=true;if(agb->raw->first==0&&(agb2_pending||!agb2_spans.empty()))agb2_flush();/* console 2 has no present of its own: a span from line 0 starts its next frame, so the previous one is finished here (two frames in one build are rejected) */if(agb2_pending&&s::agb_merge_scenes(*agb2_pending,*agb->scene)){}else{if(agb2_pending)agb2_spans.push_back(std::move(agb2_pending));agb2_pending=std::move(agb->scene);}if(agb->raw->first+agb->raw->count>=160)agb2_flush();/* console 2 runs interleaved with console 1 (the pair's line window), so its frame is finished by its own last line, never by console 1's present */continue;}   /* 2.2 LOCALPLAY: console 2 */
    if(agb_pending&&s::agb_merge_scenes(*agb_pending,*agb->scene)){}else{if(agb_pending)agb_spans.push_back(std::move(agb_pending));agb_pending=std::move(agb->scene);}
   }
   else if(auto* copy=std::get_if<Copy>(&*next)){if(ip_active)ip_frame.push_back(std::move(*next));else copy_real(*copy);}
   else{auto addr=std::get<Present>(*next).address;
    if(ip_active||ip_pending||!ip_frame.empty())ip_present(addr,in_frame);else present_picture(addr,in_frame);
    gc::gpu_mirror_gpu_present();  // frames begun from here on may read the pages the decode thread staged at this present
    ip_active=!agb_active&&ip_enabled();if(!ip_active&&ip_frame.empty()&&!ip_pending)ip_prev.clear();
    gc::gpu_decode_set_block(gc::kGpuDecodeBlockInterp,ip_active||!ip_frame.empty()||ip_pending);}  // interpolation blends CPU vertices
    // (no resolution cutoff: the probe, decode_auto_step, picks the decoder at every internal resolution)
   job_done();
  }
  if(in_frame)aurora_end_frame();
  if(ft_path)if(FILE* lf=std::fopen(ft_path,"w")){for(const auto& [f,ns]:ft_log)std::fprintf(lf,"%llu %llu\n",(unsigned long long)f,(unsigned long long)ns);std::fclose(lf);}
  if(census_on())census_print();
  if(plan_digest_on)std::fprintf(stderr,"[gx] plan digest: %llu draws, %016llx\n",(unsigned long long)plan_digest_draws,(unsigned long long)plan_digest);
  if(frame_digest_on){
   // A queued display copy may not have reached the render worker when
   // poll() first sees an empty readback queue. Seal that last copy first.
   aurora::gfx::gpu_synchronize();
   frame_digest_collect(true);
   std::fprintf(stderr,"[gx] frame digest: %zu of %u frames, %016llx\n",frame_hashes.size(),frame_digest_seq,(unsigned long long)frame_digest());
   if(const char* lp=NIMBUS_DEVENV("SAGAS_FRAME_DIGEST_LOG"))if(FILE* lf=std::fopen(lp,"w")){for(const auto& [f,h]:frame_hashes)std::fprintf(lf,"%u %016llx\n",f,(unsigned long long)h);std::fclose(lf);}}
  {std::uint64_t n=0,na=0;double ms=0,mx=0;nimbus::pipes::miss_totals(n,na,ms,mx);std::fprintf(stderr,"[gx] mid-game shader compiles: %llu (%.1f ms total)\n",(unsigned long long)n,ms);   // 2.0 GS B1: all front ends (1.9 counted aurora only)
   nimbus::pipes::report(stderr);nimbus::precompile::write_boot_record();   /* AOT: the real-boot record (only when NIMBUS_BOOT_RECORD_DIR is set) */std::uint64_t an=0;double ams=0;aurora::gfx::pipeline_on_demand_stats(an,ams);std::fprintf(stderr,"[gx] aurora on-demand builds (1.9 counter): %llu (%.1f ms)\n",(unsigned long long)an,ams);}
  std::fprintf(stderr,"[gx] thread arena segments made: %zu (1 MiB each)\n",s::ThreadArena::segments_made().load(std::memory_order_relaxed));
  if(diag.enabled()){diag.finish();std::fprintf(stderr,"[gx] session diagnostics saved: %s\n",diag.path().c_str());}
  status(failed?"graphics stopped":"closed");gc_rumble_tick(true);NIMBUS_PSP_SHUTDOWN NIMBUS_PS2_SHUTDOWN if(agb_active){agb_pending.reset();agb_spans.clear();aurora::webgpu::set_present_override({});agb_compositor.reset();}if(agb2_compositor){agb2_pending.reset();agb2_spans.clear();agb2_last={};agb_sbs={};agb2_compositor.reset();}aurora_shutdown();wake_all_queues();
 }
 // --- Native GX stream: gather-pipe bytes straight from the game CPU thread.
 // No host command processor, FIFO or decoder is involved. One GX thread
 // splits commands, expands display lists and feeds them in stream order.
 SagasGxTokenCallback token_cb=nullptr;SagasGxFinishCallback finish_cb=nullptr;void* sync_user=nullptr;
 static constexpr std::size_t kRing=32u<<20;
 // 2 MiB-aligned, with transparent huge pages asked for: the CPU and GX threads both walk the whole ring.
 struct RingFree{void operator()(std::uint8_t* p)const{std::free(p);}};
 static std::uint8_t* ring_alloc(){
#if defined(_WIN32)
  // malloc/free remain paired. Windows huge-page allocation is not required
  // for correctness and must not be confused with Linux MADV_HUGEPAGE.
  return static_cast<std::uint8_t*>(std::malloc(kRing));
#else
  auto* p=static_cast<std::uint8_t*>(std::aligned_alloc(std::size_t(2)<<20,kRing));
  if(!p)p=static_cast<std::uint8_t*>(std::malloc(kRing));else madvise(p,kRing,MADV_HUGEPAGE);return p;
#endif
 }
 std::unique_ptr<std::uint8_t[],RingFree> ring{ring_alloc()};
 alignas(64) std::atomic<std::uint64_t> ring_head{0};
 alignas(64) std::atomic<std::uint64_t> ring_tail{0};
 // Markers apply at a stream byte position: present an XFB, or (reset) drop
 // whatever partial command precedes it, e.g. across a savestate load.
 struct Marker{std::uint64_t at;std::uint32_t address;bool reset=false;std::shared_ptr<s::AgbGpuScene> agb_scene{};std::shared_ptr<AgbRawSnapshot> agb_raw{};NIMBUS_PSP_MARKER_FIELD NIMBUS_PS2_MARKER_FIELD};
 s::MpmcRing<Marker,1024> markers;  // CPU thread -> GX thread, lock-free (one per present / reset)
 std::optional<Marker> held_marker;  // GX thread: the oldest marker, taken from the queue and not yet applied
 void push_marker(const Marker& m){while(!markers.try_push(m)){if(failed)return;wake_gx();std::this_thread::yield();}marker_seq.fetch_add(1);}  // failed: the GX thread has stopped popping, so a full ring would never drain (as in ring_frame)
 std::thread stream_thread;std::atomic<bool> stream_stop{false},stream_started{false};
 std::atomic<std::uint64_t> tokens_signaled=0,last_token=0,stream_resets=0,stream_pending=0,stream_pending_op=0;
 std::atomic<std::uint64_t> stream_bytes=0,stream_commands=0,stream_dl_calls=0,stream_unknown=0;
 // --- Ring frames (Direct GX R2): {u32 kind, u32 bytes} + payload, padded to 8 bytes (kRing is a multiple of 8, so a
 // header never wraps; a payload may). RAW: legacy FIFO bytes (commands may split across frames). TYPED: a published
 // NimbusGxStream chunk {u32 ncmds, u32 nwords} + NimbusGxCmd[ncmds] + u32[nwords]. Written by the CPU thread only.
 // TYPED_RES (C18B): a chunk the CPU thread wrote in place, in ring memory it had reserved (never wrapping):
 // {u32 ncmds, u32 nwords, u32 cap, u32 0} + NimbusGxCmd[cap] (ncmds used) + u32[nwords]. PAD: skip to the ring's start.
 enum:std::uint32_t{FRAME_RAW=1,FRAME_TYPED=2,FRAME_TYPED_RES=3,FRAME_PAD=4};
 struct Part{const void* p;std::size_t n;};
 void ring_put(std::uint64_t& head,const void* src,std::size_t n){
  const std::size_t at=head&(kRing-1),first=std::min<std::size_t>(n,kRing-at);
  std::memcpy(ring.get()+at,src,first);if(first<n)std::memcpy(ring.get(),static_cast<const std::uint8_t*>(src)+first,n-first);head+=n;}
 void ring_get(std::uint64_t at,void* dst,std::size_t n)const{
  const std::size_t o=at&(kRing-1),first=std::min<std::size_t>(n,kRing-o);
  std::memcpy(dst,ring.get()+o,first);if(first<n)std::memcpy(static_cast<std::uint8_t*>(dst)+first,ring.get(),n-first);}
 // Room for `total` bytes at head (CPU thread): against a cached tail, reloaded only when that looks short - the
 // tail's cache line is the GX thread's, so most publishes then never touch it.
 std::uint64_t tail_cache=0;
 bool ring_room(std::uint64_t head,std::size_t total){
  if(head+total-tail_cache<=kRing)return true;
  tail_cache=ring_tail.load(std::memory_order_acquire);return head+total-tail_cache<=kRing;}
 void ring_frame(std::uint32_t kind,std::initializer_list<Part> parts){
  if(!stream_started.load(std::memory_order_relaxed))start_stream();
  std::size_t n=0;for(const Part& q:parts)n+=q.n;
  const std::size_t total=8u+((n+7u)&~std::size_t(7));
  if(total>kRing||n>0xFFFFFFFFu){fail_at(__LINE__);return;}
  std::uint64_t head=ring_head.load(std::memory_order_relaxed);
  if(!ring_room(head,total)){  // ring full: the CPU thread waits for the GX thread
   const auto b=std::chrono::steady_clock::now();ring_full_waits.fetch_add(1,std::memory_order_relaxed);
   while(!ring_room(head,total)){if(failed)return;std::this_thread::yield();}
   ring_full_ns.fetch_add(std::uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-b).count()),std::memory_order_relaxed);}
  const std::uint32_t h[2]={kind,std::uint32_t(n)};const std::uint64_t end=head+total;
  ring_put(head,h,8);for(const Part& q:parts)if(q.n)ring_put(head,q.p,q.n);
  ring_head.store(end,std::memory_order_release);
  wake_gx();
 }
 std::uint64_t fifo_written=0;  // CPU thread: FIFO-equivalent bytes handed to the ring (marker positions)
 void stream_write(const std::uint8_t* p,std::uint32_t n){
  if(gxs){gx_publish();ngx_invalidate(gxs);}  // in order behind the typed records; the bytes are unseen state
  ring_frame(FRAME_RAW,{{p,n}});fifo_written+=n;
 }
 // --- The typed stream (draw_api.h), one per renderer, CPU thread only. Records collect in a chunk; publish
 // (the host's flush, a full chunk, the legacy entries) writes the chunk as one TYPED frame.
 NimbusGxStream* gxs=nullptr;std::vector<NimbusGxCmd> gxs_cmds;std::vector<std::uint32_t> gxs_words;
 NimbusGxTap gxs_tap=nullptr;void* gxs_tap_user=nullptr;std::uint64_t gxs_published=0;  // stream position published so far
 static constexpr std::size_t kChunkCmds=8192,kChunkWords=std::size_t(1)<<18;
 static bool skip_redundant_on(){static const bool on=!(std::getenv("SAGAS_SKIP_REDUNDANT")&&std::string(std::getenv("SAGAS_SKIP_REDUNDANT"))=="0");return on;}
 static void stream_init(NimbusGxStream* s,std::vector<NimbusGxCmd>& cmds,std::vector<std::uint32_t>& words){
  s->cmd=s->cmd_begin=cmds.data();s->cmd_end=s->cmd_begin+cmds.size();s->pay=s->pay_begin=words.data();s->pay_end=s->pay_begin+words.size();}
 static NimbusGxStream* stream_new(Live* l,void (*need)(NimbusGxStream*,std::uint32_t)){
  auto* s=static_cast<NimbusGxStream*>(std::calloc(1,sizeof(NimbusGxStream)));if(!s)return nullptr;
  // Producer suppression (NIMBUS_GX_DEDUP=1; needs the renderer's own skip on): off by default - it saved 0.04% of the
  // records (every display-list call drops its shadow) and cost the CPU thread its shadow upkeep on every record.
  static const bool dd=std::getenv("NIMBUS_GX_DEDUP")&&std::getenv("NIMBUS_GX_DEDUP")[0]=='1';
  s->gen=1;s->dedup=dd&&skip_redundant_on()?1u:0u;s->need=need;s->renderer=l;return s;}
 NimbusGxStream* gx_attach(){
  configure_game_visuals(); // The host has finished booting the disc header.
  if(!gxs){gxs_cmds.resize(kChunkCmds);gxs_words.resize(kChunkWords);gxs=stream_new(this,&gx_need);if(gxs)stream_lazy(gxs);}
  return gxs;}
 // C18B: chunks in the ring. A new chunk starts empty with no room (stream_lazy), so its first record asks for room
 // (gx_need) and gets a reservation at ring_head: the CPU thread writes its records there and a publish only writes
 // the header and moves ring_head - no copy. A chunk that outgrows its reservation moves to the heap chunk and
 // leaves as a copied TYPED frame, as before (later reservations are larger). Publish points do not change.
 // NIMBUS_GX_RING_RES=0: every chunk on the heap.
 static bool res_enabled(){static const bool on=!(std::getenv("NIMBUS_GX_RING_RES")&&std::getenv("NIMBUS_GX_RING_RES")[0]=='0');return on;}
 bool res_on=false;std::uint64_t res_at=0;std::uint32_t res_cap=256,res_words=8192;
 void stream_lazy(NimbusGxStream* s){s->cmd=s->cmd_begin=s->cmd_end=gxs_cmds.data();s->pay=s->pay_begin=s->pay_end=gxs_words.data();}
 void heap_chunk(std::uint32_t words){if(words>gxs_words.size())gxs_words.resize(words);stream_init(gxs,gxs_cmds,gxs_words);}
 // A reservation at ring_head (after a PAD frame when the ring's end is too close); false when the ring has no room
 // now (the chunk then goes to the heap: the CPU thread never waits for a reservation).
 bool res_take(std::uint32_t words){
  if(!res_enabled())return false;
  if(!stream_started.load(std::memory_order_relaxed))start_stream();
  while(res_words<words&&res_words<kChunkWords)res_words*=2;
  if(res_words<words)return false;
  const std::size_t need=24u+std::size_t(res_cap)*sizeof(NimbusGxCmd)+4u*std::size_t(res_words);
  std::uint64_t head=ring_head.load(std::memory_order_relaxed);
  const std::size_t at=head&(kRing-1),pad=at+need>kRing?kRing-at:0;
  if(!ring_room(head,pad+need))return false;
  if(pad){const std::uint32_t h[2]={FRAME_PAD,std::uint32_t(pad-8)};std::memcpy(ring.get()+at,h,8);head+=pad;
   ring_head.store(head,std::memory_order_release);}  // the GX thread skips it (nothing to wake it for)
  res_at=head;res_on=true;
  std::uint8_t* const b=ring.get()+(head&(kRing-1));NimbusGxStream* const s=gxs;
  s->cmd=s->cmd_begin=reinterpret_cast<NimbusGxCmd*>(b+24);s->cmd_end=s->cmd_begin+res_cap;
  s->pay=s->pay_begin=reinterpret_cast<std::uint32_t*>(b+24+std::size_t(res_cap)*sizeof(NimbusGxCmd));s->pay_end=s->pay_begin+res_words;
  return true;}
 // The chunk outgrew its reservation: its records move to the heap chunk and it goes on there.
 void res_spill(std::uint32_t words){
  NimbusGxStream* const s=gxs;const std::size_t nc=std::size_t(s->cmd-s->cmd_begin),nw=std::size_t(s->pay-s->pay_begin);
  if(gxs_cmds.size()<nc+1)gxs_cmds.resize(std::max(gxs_cmds.size()*2,nc+1));
  if(gxs_words.size()<nw+words)gxs_words.resize(std::max(gxs_words.size()*2,nw+words));
  std::memcpy(gxs_cmds.data(),s->cmd_begin,nc*sizeof(NimbusGxCmd));std::memcpy(gxs_words.data(),s->pay_begin,nw*4u);
  if(nc+1>res_cap&&res_cap<kChunkCmds)res_cap*=2;
  if(nw+words>res_words&&res_words<kChunkWords)res_words*=2;
  res_on=false;stream_init(s,gxs_cmds,gxs_words);s->cmd=s->cmd_begin+nc;s->pay=s->pay_begin+nw;}
 void gx_detach(){if(!gxs)return;gx_publish();std::free(gxs);gxs=nullptr;}
 // A full chunk grows (records keep their place): publication stays at the host's flush points, so deterministic
 // replay sees each batch where the byte path did. Past kChunkMax it is published (a ring frame must fit the ring).
 static constexpr std::size_t kChunkMax=std::size_t(16)<<20;
 static void gx_need(NimbusGxStream* s,std::uint32_t words){auto* l=static_cast<Live*>(s->renderer);
  const std::size_t nc=std::size_t(s->cmd-s->cmd_begin),nw=std::size_t(s->pay-s->pay_begin);
  if(l->res_on){l->res_spill(words);return;}
  if(nc==0&&nw==0){if(!l->res_take(words))l->heap_chunk(words);return;}  // a new chunk: in the ring if there is room
  if((nc+1)*sizeof(NimbusGxCmd)+(nw+words)*4u>kChunkMax){l->gx_publish_chunk();l->heap_chunk(words);return;}
  if(nc+1>l->gxs_cmds.size())l->gxs_cmds.resize(l->gxs_cmds.size()*2);
  if(nw+words>l->gxs_words.size())l->gxs_words.resize(std::max(l->gxs_words.size()*2,nw+words));
  stream_init(s,l->gxs_cmds,l->gxs_words);s->cmd=s->cmd_begin+nc;s->pay=s->pay_begin+nw;}
 void gx_publish_chunk(){
  NimbusGxStream* s=gxs;const std::uint32_t nc=std::uint32_t(s->cmd-s->cmd_begin),nw=std::uint32_t(s->pay-s->pay_begin);
  if(!nc&&!nw)return;
  if(gxs_tap)gxs_tap(gxs_tap_user,fifo_written,s->cmd_begin,nc,s->pay_begin,nw);
  // the bytes these records stand for: the stream's position less what is still owed to the next record
  const std::uint64_t at=s->fifo_pos-s->delta,pos=at-gxs_published;gxs_published=at;
  if(res_on){  // written in place: the header, then ring_head past what it used (unused room goes back to the ring)
   const std::size_t n=16u+std::size_t(res_cap)*sizeof(NimbusGxCmd)+4u*std::size_t(nw),total=8u+((n+7u)&~std::size_t(7));
   const std::uint32_t h[6]={FRAME_TYPED_RES,std::uint32_t(n),nc,nw,res_cap,0u};
   std::memcpy(ring.get()+(res_at&(kRing-1)),h,sizeof h);
   ring_head.store(res_at+total,std::memory_order_release);res_on=false;wake_gx();
  }else{
   const std::uint32_t h[2]={nc,nw};
   ring_frame(FRAME_TYPED,{{h,8},{s->cmd_begin,sizeof(NimbusGxCmd)*nc},{s->pay_begin,4u*std::size_t(nw)}});
  }
  fifo_written+=pos;stream_lazy(s);
 }
 void gx_publish(){if(!gxs)return;if(gxs->delta)(void)ngx__put(gxs,NGX_NOP,0,0);gx_publish_chunk();}
 // GX thread sleep/wake (Dekker-style: the consumer publishes gx_sleeping and
 // re-checks for work; a producer publishes work and then checks gx_sleeping).
 // A wake costs a syscall only when the GX thread is actually asleep.
 alignas(64) std::atomic<std::uint32_t> gx_sleeping{0};alignas(64) std::atomic<std::uint32_t> gx_wake{0};std::atomic<std::uint32_t> marker_seq{0};std::uint32_t marker_seen=0;  // markers pushed / last count the GX loop looked at
 void wake_gx(){std::atomic_thread_fence(std::memory_order_seq_cst);
  if(gx_sleeping.load(std::memory_order_relaxed)){gx_wake.fetch_add(1,std::memory_order_release);nimbus_host_wake32(reinterpret_cast<std::uint32_t*>(&gx_wake));}}
 void gx_idle_wait(int idle){
  if(idle<=8){for(int i=0;i<32;i++)SDL_CPUPauseInstruction();return;}  // ~10 us of spinning first
  const std::uint32_t seq=gx_wake.load(std::memory_order_acquire);
  gx_sleeping.store(1,std::memory_order_relaxed);std::atomic_thread_fence(std::memory_order_seq_cst);
  if(ring_head.load(std::memory_order_acquire)==ring_tail.load(std::memory_order_relaxed)&&marker_seq.load(std::memory_order_relaxed)==marker_seen&&!stream_stop.load(std::memory_order_relaxed)){
   const timespec ts{0,5000000};nimbus_host_wait32(reinterpret_cast<std::uint32_t*>(&gx_wake),seq,&ts);}
  gx_sleeping.store(0,std::memory_order_relaxed);
 }
 // Markers sit at FIFO-equivalent positions (fifo_written), always on a frame boundary: the stream publishes first.
 void stream_present(std::uint32_t address){
  if(!stream_started.load(std::memory_order_relaxed))start_stream();
  gx_publish();
  push_marker({fifo_written,address});
  wake_gx();
 }
 bool stream_agb_scene(std::shared_ptr<s::AgbGpuScene> scene){
  if(!scene||failed)return false;
  if(!stream_started.load(std::memory_order_relaxed))start_stream();
  gx_publish();push_marker({fifo_written,0,false,std::move(scene)});wake_gx();return !failed;
 }
 void stream_reset(){
  if(!stream_started.load(std::memory_order_relaxed))start_stream();
  if(gxs){gx_publish();ngx_invalidate(gxs);}
  push_marker({fifo_written,0,true});
  wake_gx();
 }
 void start_stream(){bool expected=false;if(stream_started.compare_exchange_strong(expected,true))stream_thread=std::thread([this]{stream_main();});}
 static std::uint32_t be32(const std::uint8_t* p){return (std::uint32_t(p[0])<<24)|(std::uint32_t(p[1])<<16)|(std::uint32_t(p[2])<<8)|p[3];}
 // Size of the command at p, 0 when more bytes are needed.
 std::size_t command_size(const std::uint8_t* p,std::size_t n){
  const std::uint8_t op=p[0];
  if(op>=0x80&&op<=0xbf){if(n<3)return 0;const std::uint32_t count=(std::uint32_t(p[1])<<8)|p[2];const std::uint32_t vs=frontend.draw_vertex_size(op&7u);if(!vs&&count)return SIZE_MAX;return 3u+std::size_t(count)*vs;}
  switch(op){
  case 0x00:case 0x44:case 0x48:return 1;
  case 0x08:return 6;
  case 0x10:{if(n<5)return 0;return 5u+4u*(((be32(p+1)>>16)&15u)+1u);}
  case 0x20:case 0x28:case 0x30:case 0x38:return 5;
  case 0x40:return 9;
  case 0x61:return 5;
  default:return SIZE_MAX;
  }
 }
 // The common case of feed() for a draw: a batch is open and armed, so each check feed() makes before fast_append is
 // a no-op for it (no redundancy, shadow, sync, flush or rebatch work applies to a draw). Kept out of feed(), which
 // reserves a large frame and runs those checks for every command. false: feed() handles it. SAGAS_FAST_DRAW=0 = off.
 bool fast_draw(const std::uint8_t* p,std::size_t n){
  if(n<3)return false;
  return fast_draw(p[0],std::uint16_t((unsigned(p[1])<<8)|p[2]),{p+3,n-3});
 }
 bool fast_draw(std::uint8_t op,std::uint16_t count,std::span<const std::uint8_t> verts){
  static const bool on=!(std::getenv("SAGAS_FAST_DRAW")&&std::getenv("SAGAS_FAST_DRAW")[0]=='0')&&
                       !(std::getenv("SAGAS_NATIVE_GEOMETRY")&&std::string(std::getenv("SAGAS_NATIVE_GEOMETRY"))=="0")&&
                       !(std::getenv("SAGAS_FAST_APPEND")&&std::string(std::getenv("SAGAS_FAST_APPEND"))=="0");
  if(!on||failed||!pending_native||!fast_armed)return false;
  const std::size_t n=3+verts.size();
  if(!fast_append(op,count,verts))return false;
  if(census_on()){const std::uint8_t h[3]={op,std::uint8_t(count>>8),std::uint8_t(count)};census_cmd(h,3,false,verts.data(),std::uint32_t(verts.size()));}
  bump(fifo_draw_commands);bump(bytes,std::uint64_t(n));bump(opcode_counts[6]);
  bump(fast_appends);bump(native_direct_draws);bump(native_direct_bytes,std::uint64_t(n));
  return true;
 }
 std::uint64_t cmd_end_offset=0;  // stream offset past the current top-level command
#if !NIMBUS_GX_NO_FIFO
 // Feed every complete command in [p,p+n); returns bytes consumed.
 // stop: return at the first command boundary at or past this position.
 std::size_t feed_stream(const std::uint8_t* p,std::size_t n,bool in_display_list,std::uint64_t base=0,std::size_t stop=SIZE_MAX){
  std::size_t pos=0;std::uint64_t ncmd=0;  // counted locally, one shared-counter write per call
  struct Flush{std::uint64_t& n;std::atomic<std::uint64_t>& a;~Flush(){if(n)bump(a,n);}}flush{ncmd,stream_commands};
  while(pos<n&&pos<stop&&!failed){
   std::size_t size=command_size(p+pos,n-pos);
   if(size==0||(size!=SIZE_MAX&&pos+size>n))break;
   if(!in_display_list&&typed_only_on()&&!conv_pos_set){conv_stream();conv_pos=base+pos;conv_pos_set=true;}
   if(size==SIZE_MAX){stream_unknown++;if(!in_display_list&&typed_only_on())ngx_account(conv,1);pos++;continue;}
   const std::uint8_t* c=p+pos;
   if(!in_display_list){cmd_end_offset=base+pos+size;fifo_top+=size;fifo_top_cls[cmd_class(c[0])]+=size;if(census_on())fifo_top_detail(c,size);}else if(dl_plain_depth)fifo_dl_plain+=size;
   if(!in_display_list&&typed_only_on()){if(!convert_cmd(c,std::uint32_t(size)))break;pos+=size;continue;}
   if(c[0]==0x40){
    if(!in_display_list)feed_call_dl(be32(c+1),be32(c+5));
   }else if(c[0]!=0x00){++ncmd;if((c[0]&0xC0u)==0x80u&&fast_draw(c,size)){}else if(!feed(c,std::uint32_t(size)))break;}
   pos+=size;
  }
  return pos;
 }
#endif
 // --- Typed consumer (Direct GX R2). A record runs as the FIFO command it stands for, through the same feed_* entry
 // as the byte path's decoded command. `pos` is the stream's FIFO-equivalent position: it advances by each record's
 // fifo_delta, and a record's command ends at pos + fifo_delta (token offsets). Records only come at command
 // boundaries; one arriving with a partial FIFO command pending is counted (typed_mid_command).
 std::atomic<std::uint64_t> typed_records=0,typed_mid_command=0,typed_bad=0,typed_pos_mismatch=0;
 std::uint64_t typed_draws=0,typed_draw_bytes=0,typed_draw_mismatch=0;  // GX thread: NGX_DRAW records (C6)
 std::uint64_t typed_records_local=0;  // GX thread: counted per record, added to typed_records once per frame
 static std::uint32_t own_size(const NimbusGxCmd& c){
  switch(c.type){case NGX_NOP:return 0;case NGX_BP:return 5;case NGX_CP:return 6;case NGX_XF:return 5u+4u*c.d;case NGX_XF_INDEXED:return 5;
  case NGX_DRAW:return 3u+c.b;case NGX_CALL_DL:return 9;case NGX_INVALIDATE_VTX:return 1;case NGX_FIFO_BYTES:return c.a;default:return 0xFFFFFFFFu;}}
 // false: the renderer failed (or the record is malformed); the frame stops.
 bool run_record(const NimbusGxCmd& c,const std::uint32_t* words,std::uint32_t nw,std::uint64_t& pos,bool converter=false){
  const std::uint32_t own=own_size(c);
  const std::uint64_t pay_words=c.type==NGX_XF?c.d:c.type==NGX_DRAW?(std::uint64_t(c.b)+3u)/4u:c.type==NGX_FIFO_BYTES?(std::uint64_t(c.a)+3u)/4u:0u;
  if(own==0xFFFFFFFFu||c.fifo_delta<own||c.e+pay_words>nw||(c.type==NGX_XF&&(c.d==0||c.d>16))){typed_bad++;fail_at(__LINE__);return false;}
  ++typed_records_local;
  const std::uint32_t owed=c.fifo_delta-own;const std::size_t pending=sbuf.size()-sstart;
  if(!converter&&pending&&(c.type!=NGX_FIFO_BYTES||owed)){typed_mid_command++;
   // NIMBUS_GX_MIDCMD_LOG=N: the first N records that came while a FIFO command was still partial (its bytes so far)
   static const long midlog=NIMBUS_DEVENV("NIMBUS_GX_MIDCMD_LOG")?std::atol(NIMBUS_DEVENV("NIMBUS_GX_MIDCMD_LOG")):0;static long midn=0;
   if(midn<midlog){++midn;std::string hx;char h[4];for(std::size_t i=sstart;i<sbuf.size()&&i<sstart+24;i++){std::snprintf(h,sizeof h,"%02x",sbuf[i]);hx+=h;}
    std::fprintf(stderr,"[gx] mid-command %ld: record type %u a=%08x b=%08x c=%08x delta %u at %llu; pending %zu B: %s\n",midn,unsigned(c.type),c.a,c.b,c.c,c.fifo_delta,(unsigned long long)pos,pending,hx.c_str());}}
  const std::uint32_t* w=words+c.e;
#if NIMBUS_GX_NO_FIFO
  if(c.type==NGX_FIFO_BYTES){fifo_top+=c.a;fifo_dropped+=c.a;pos+=c.fifo_delta;return true;}  // no FIFO decoder: dropped
#else
  if(c.type==NGX_FIFO_BYTES){pos+=owed;feed_raw_bytes(reinterpret_cast<const std::uint8_t*>(w),c.a,pos);return !failed;}
#endif
  cmd_end_offset=pos+c.fifo_delta;bool ok=true;
  switch(c.type){
  case NGX_NOP:break;
  case NGX_BP:bump(stream_commands);ok=feed_bp(std::uint8_t(c.a),c.b);break;
  case NGX_CP:bump(stream_commands);ok=feed_cp(std::uint8_t(c.a),c.b);break;
  case NGX_XF:bump(stream_commands);ok=feed_xf(std::uint16_t(c.a),w,c.d);break;
  case NGX_XF_INDEXED:bump(stream_commands);ok=feed_xf_indexed(std::uint8_t(c.a),c.b);break;
  case NGX_DRAW:{  // Direct GX C6: a lifted GXBegin draw, sized by the producer from __GXData's VCD / VAT
   const std::uint8_t op=std::uint8_t(c.a);const std::uint32_t vs=frontend.draw_vertex_size(op&7u);
   ++typed_draws;typed_draw_bytes+=3u+c.b;
   if(std::uint64_t(vs)*(c.c&0xFFFFu)!=c.b){  // the CP state here sizes it differently: the bytes as the FIFO carries them
#if NIMBUS_GX_NO_FIFO
    ++typed_draw_mismatch;fifo_top+=3u+c.b;fifo_dropped+=3u+c.b;pos+=c.fifo_delta;return true;}  // (no FIFO decoder)
#else
    ++typed_draw_mismatch;std::vector<std::uint8_t> b(3u+c.b);b[0]=op;b[1]=std::uint8_t(c.c>>8);b[2]=std::uint8_t(c.c);
    std::memcpy(b.data()+3,w,c.b);pos+=owed;feed_raw_bytes(b.data(),std::uint32_t(b.size()),pos);return !failed;}
#endif
   bump(stream_commands);ok=feed_draw(op,std::uint16_t(c.c),{reinterpret_cast<const std::uint8_t*>(w),c.b});break;}
  case NGX_CALL_DL:ok=feed_call_dl(c.a,c.b);break;
  case NGX_INVALIDATE_VTX:bump(stream_commands);ok=feed_invalidate_vtx();break;
  default:break;
  }
  pos+=c.fifo_delta;
  return ok&&!failed;
 }
 // More than half of a typical game's records write a BP or CP register the value it already holds (every GXSetVtxAttrFmt
 // sends all its VATs again). run_record + feed_cmd skip those too, after decoding them into a command; this sees them
 // in the record itself. Same conditions, same counters, same stream position: only pure state registers, a full write
 // mask, no partial FIFO command waiting.
 bool skip_repeat(const NimbusGxCmd& c,std::uint64_t& pos){
  std::uint32_t own;
  if(c.type==NGX_CP){const unsigned r=c.a&0xFFu;if(!sh_cp_valid[r]||sh_cp[r]!=c.b)return false;own=6u;}
  else if(c.type==NGX_BP){const unsigned r=c.a&0xFFu;if(r==0xFEu||sh_bp_mask!=0xffffffu||!sh_bp_valid[r]||sh_bp[r]!=(c.b&0xFFFFFFu)||bp_trigger(std::uint8_t(r)))return false;own=5u;}
  else return false;
  if(c.fifo_delta<own||sbuf.size()!=sstart||failed)return false;
  ++typed_records_local;bump(stream_commands);if(own==6u)bump(redundant_cp);else bump(redundant_bp);bump(bytes,std::uint64_t(own));
  pos+=c.fifo_delta;cmd_end_offset=pos;
  return true;
 }
 static bool quick_skip_on(){static const bool on=[]{const char* e=std::getenv("SAGAS_SKIP_REDUNDANT");return !(e&&std::string(e)=="0")&&!census_on();}();return on;}
 // C18B: a chunk the CPU thread wrote in place: {nc, nw, cap, 0} + NimbusGxCmd[cap] (nc used) + u32[nw]
 void run_typed_res(const std::uint8_t* f,std::size_t n){
  std::uint32_t hd[4]={0,0,0,0};if(n>=16)std::memcpy(hd,f,16);
  const std::uint32_t nc=hd[0],nw=hd[1],cap=hd[2];
  if(n<16||nc>cap||16u+sizeof(NimbusGxCmd)*std::uint64_t(cap)+4u*std::uint64_t(nw)!=n){typed_bad++;fail_at(__LINE__);return;}
  const auto* cmds=reinterpret_cast<const NimbusGxCmd*>(f+16);
  const auto* words=reinterpret_cast<const std::uint32_t*>(f+16+sizeof(NimbusGxCmd)*std::size_t(cap));
  const bool quick=quick_skip_on();
  for(std::uint32_t i=0;i<nc;i++){if(quick&&skip_repeat(cmds[i],fifo_consumed))continue;if(!run_record(cmds[i],words,nw,fifo_consumed))break;}
  typed_records.fetch_add(typed_records_local,std::memory_order_relaxed);typed_records_local=0;
 }
 void run_typed(const std::uint8_t* f,std::size_t n){
  std::uint32_t nc=0,nw=0;if(n>=8){std::memcpy(&nc,f,4);std::memcpy(&nw,f+4,4);}
  if(n<8||8u+sizeof(NimbusGxCmd)*std::uint64_t(nc)+4u*std::uint64_t(nw)!=n){typed_bad++;fail_at(__LINE__);return;}
  const auto* cmds=reinterpret_cast<const NimbusGxCmd*>(f+8);const auto* words=reinterpret_cast<const std::uint32_t*>(f+8+sizeof(NimbusGxCmd)*std::size_t(nc));
  const bool quick=quick_skip_on();
  for(std::uint32_t i=0;i<nc;i++){if(quick&&skip_repeat(cmds[i],fifo_consumed))continue;if(!run_record(cmds[i],words,nw,fifo_consumed))break;}
  typed_records.fetch_add(typed_records_local,std::memory_order_relaxed);typed_records_local=0;
 }
#if NIMBUS_GX_NO_FIFO
 static bool typed_only_on(){return false;}  // (no FIFO decoder: no FIFO-to-typed converter either)
 NimbusGxStream* conv=nullptr;
#else
 // FIFO bytes inside a typed frame: behind any partial command, parsed as far as whole commands go.
 void feed_raw_bytes(const std::uint8_t* q,std::uint32_t n,std::uint64_t& pos){
  auto& buf=sbuf;auto& start=sstart;
  if(start>0&&start==buf.size()){buf.clear();start=0;}else if(start>(1u<<20)){buf.erase(buf.begin(),buf.begin()+std::ptrdiff_t(start));start=0;}
  buf.insert(buf.end(),q,q+n);
  const std::size_t used=feed_stream(buf.data()+start,buf.size()-start,false,pos);start+=used;pos+=used;
 }
 // NIMBUS_GX_TYPED_ONLY=1 (Direct GX R3, test): every top-level FIFO command is turned into typed records by a
 // producer stream (dedup as the host's would be) and only those records are applied - frames come from the typed
 // consumer. The positions the records carry are checked against the FIFO path's at every PE token / draw done
 // (typed_pos_mismatch). Display-list contents are not converted: CALL_DL records, the list from guest RAM, as on
 // the typed path proper.
 static bool typed_only_on(){static const bool on=std::getenv("NIMBUS_GX_TYPED_ONLY")&&std::getenv("NIMBUS_GX_TYPED_ONLY")[0]=='1';return on;}
 NimbusGxStream* conv=nullptr;std::vector<NimbusGxCmd> conv_cmds;std::vector<std::uint32_t> conv_words;std::uint64_t conv_pos=0;bool conv_pos_set=false;
 static void conv_need(NimbusGxStream* s,std::uint32_t words){auto* l=static_cast<Live*>(s->renderer);
  if(words>l->conv_words.size()){l->conv_words.resize(words);}l->conv_run();stream_init(s,l->conv_cmds,l->conv_words);}
 NimbusGxStream* conv_stream(){if(!conv){conv_cmds.resize(64);conv_words.resize(4096);conv=stream_new(this,&conv_need);stream_init(conv,conv_cmds,conv_words);}return conv;}
 void conv_run(){
  NimbusGxStream* s=conv;const std::uint32_t nc=std::uint32_t(s->cmd-s->cmd_begin),nw=std::uint32_t(s->pay-s->pay_begin);
  struct Count{Live& l;~Count(){l.typed_records.fetch_add(l.typed_records_local,std::memory_order_relaxed);l.typed_records_local=0;}}count{*this};
  for(std::uint32_t i=0;i<nc&&!failed;i++){const NimbusGxCmd& c=s->cmd_begin[i];
   // a token / draw done must end where the FIFO path says it does
   const bool sync=c.type==NGX_BP&&(c.a==0x45||c.a==0x47||c.a==0x48);const std::uint64_t fifo_end=cmd_end_offset;
   if(!run_record(c,s->pay_begin,nw,conv_pos,true))break;
   if(sync&&conv_pos!=fifo_end){if(typed_pos_mismatch++<4)std::fprintf(stderr,"[gx] typed position %llu != FIFO %llu (BP %02x)\n",(unsigned long long)conv_pos,(unsigned long long)fifo_end,c.a);}
  }
  s->cmd=s->cmd_begin;s->pay=s->pay_begin;
 }
 // One whole top-level command (it ends at cmd_end_offset).
 bool convert_cmd(const std::uint8_t* c,std::uint32_t n){
  NimbusGxStream* s=conv_stream();
  const std::uint8_t op=c[0];
  if(op==0x00){ngx_account(s,1);return true;}
  if(n==5&&op==0x61)ngx_bp(s,c[1],be24(c+2));
  else if(n==6&&op==0x08)ngx_cp(s,c[1],be32(c+2));
  else if(n==9&&op==0x40)ngx_call_dl(s,be32(c+1),be32(c+5));
  else if(n==5&&(op==0x20||op==0x28||op==0x30||op==0x38))ngx_xf_indexed(s,op,be32(c+1));
  else if(n==1&&op==0x48)ngx_invalidate_vtx(s);
  else if(n>=3&&op>=0x80&&op<=0xbf)ngx_draw(s,op,(unsigned(c[1])<<8)|c[2],c+3,n-3);
  else if(n>=9&&op==0x10&&!(be32(c+1)&0xFFF00000u)&&n==5u+4u*(((be32(c+1)>>16)&15u)+1u)){
   const std::uint32_t h=be32(c+1),k=((h>>16)&15u)+1u;std::uint32_t w[16];for(std::uint32_t i=0;i<k;i++)w[i]=be32(c+5+4*i);ngx_xf(s,h&0xffffu,w,k);}
  else{  // no typed form: the command's bytes through the byte path, accounted in the stream
   conv_run();conv_pos+=s->delta+n;s->delta=0;ngx_invalidate(s);return feed(c,n);}
  conv_run();
  return !failed;
 }
#endif
 // --- Resident display lists (SAGAS_RESIDENT_DL=0 off, =2 also prints [resident-dl] every 2 s). 79% of the bytes the
 // GX thread feeds come from display lists, and the same lists are called again and again. A list's first call (at
 // its address) runs as before while recording where each command starts and how long it is. A later call whose bytes
 // equal the recorded copy (compared whole: games rebuild lists in place) and whose draws' vertex formats have the
 // same vertex sizes (they size the draw commands) replays the recorded commands - the same fast_draw / feed calls on
 // the same bytes in guest RAM, without command_size and the parse loop. A list that writes the vertex descriptor or
 // attribute tables itself (CP 0x50-0x9F: the sizes of its later draws follow from them) is keyed on the whole VCD /
 // VAT state it was entered with instead. Never cached: lists with an unknown opcode, a partial tail or a renderer
 // failure; lists over 1 MiB. The cache is dropped whole past 64 MiB.
 struct DlEntryCp{std::uint32_t vcd[2];std::uint32_t vat[24];std::uint8_t valid[26];};  // the VCD / VAT a list was entered with
 static void dl_entry_cp(const NimbusGxShadow& st,DlEntryCp& out){
  std::memset(&out,0,sizeof out);out.vcd[0]=st.cp.vcd[0];out.vcd[1]=st.cp.vcd[1];out.valid[0]=st.cp.vcd_set[0];out.valid[1]=st.cp.vcd_set[1];
  for(unsigned f=0;f<8;f++){out.vat[f]=st.cp.vat[0][f];out.vat[8+f]=st.cp.vat[1][f];out.vat[16+f]=st.cp.vat[2][f];
   out.valid[2+f]=st.cp.vat_set[0][f];out.valid[10+f]=st.cp.vat_set[1][f];out.valid[18+f]=st.cp.vat_set[2][f];}
 }
 // A recorded command, decoded once (Direct GX: replays apply it without parsing its bytes again). off / size: where it
 // sits in the list; words: its XF words (host order) in the list's word store.
 struct DlCmd{std::uint8_t kind,op,reg;std::uint16_t addr,count;std::uint32_t value,words_at,words_n,off,size;};
 std::uint64_t dl_versions=0;  // recorded list versions (ResidentDl::version: never reused)
 struct ResidentDl{std::uint32_t length=0;std::uint32_t fmt_mask=0;std::uint32_t vsize[8]{};bool writes_cp=false;DlEntryCp entry{};std::uint64_t version=0;
  std::vector<std::uint8_t> bytes;std::vector<DlCmd> cmds;std::vector<std::uint32_t> words;bool ok=false;};
 // Up to four variants per address: the same list is called under different vertex formats (a variant per entry state).
 struct DlSlot{ResidentDl v[4];unsigned next=0;};
 // A called list is fed from a stable copy, never from guest RAM: the GX thread lags behind the CPU in live play, and a
 // game that rebuilds a list in place each frame (Budokai 2) can be half-way through writing it when the GX thread
 // arrives (an "unknown FIFO opcode" closed the window, play 2026-10-31). The copy is walked whole first; a torn
 // copy is read again after a short wait, a list that never parses is dropped with a warning (never a renderer failure).
 // The copy lives in the resident entry (deferred vertex decodes read it); the bytes an entry gives up wait in a
 // graveyard until the next sync has finished those decodes.
 std::vector<std::uint8_t> dl_stage;std::deque<std::vector<std::uint8_t>> dl_graveyard;std::size_t dl_graveyard_bytes=0;
 std::uint64_t dl_torn=0,dl_unstable=0,dl_dropped=0;std::chrono::steady_clock::time_point dl_warn_t{};
 bool dl_fail_pending=false;std::uint8_t dl_fail_op=0;const char* dl_fail_why=nullptr;  // a frontend rejection inside a list (feed_cmd)
 bool dl_stage_list(std::uint32_t address,std::uint32_t length){
  static std::vector<std::uint8_t> again;
  for(int t=0;;t++){dl_stage.assign(ram+address,ram+address+length);again.assign(ram+address,ram+address+length);
   if(std::memcmp(dl_stage.data(),again.data(),length)==0)return true;  // the two reads agree: the list was still while it was copied
   if(t>=4){dl_unstable++;return true;}  // still changing under us: feed the last copy (a bad command inside it drops the list below)
   dl_torn++;std::this_thread::sleep_for(std::chrono::microseconds(50));}
 }
 void dl_retire_bytes(std::vector<std::uint8_t>& b){if(b.empty())return;dl_graveyard_bytes+=b.size();dl_graveyard.emplace_back(std::move(b));b.clear();}
 std::unordered_map<std::uint32_t,DlSlot> resident_dls;std::size_t resident_dl_bytes=0;
 std::uint64_t dl_hits=0,dl_misses=0,dl_records=0,dl_new=0,dl_bytes_changed=0,dl_state_changed=0,dl_uncacheable=0;std::chrono::steady_clock::time_point dl_stats_t=std::chrono::steady_clock::now();
 static int resident_dl_mode(){static const int m=[]{const char* e=std::getenv("SAGAS_RESIDENT_DL");return e&&*e?std::atoi(e):1;}();return m;}
 // A hit runs the recorded commands, never bytes from guest RAM, so it needs no stable copy: one comparison against RAM
 // instead of two copies and two comparisons. A list being rewritten compares unequal and takes the staged path.
 bool dl_fast_hit(std::uint32_t address,std::uint32_t length,const std::uint8_t* rp){
  const auto it=resident_dls.find(address);if(it==resident_dls.end())return false;
  const DlSlot& slot=it->second;DlEntryCp now;bool now_ready=false;
  for(unsigned i=0;i<4;i++){const ResidentDl& e=slot.v[i];
   if(!e.ok||e.length!=length)continue;
   bool same=true;
   if(e.writes_cp){if(!now_ready){dl_entry_cp(frontend.state(),now);now_ready=true;}same=std::memcmp(&now,&e.entry,sizeof now)==0;}
   else for(std::uint32_t m=e.fmt_mask,f=0;m&&same;m>>=1,f++)if(m&1u)same=frontend.draw_vertex_size(std::uint8_t(f))==e.vsize[f];
   if(same&&std::memcmp(e.bytes.data(),rp,length)==0){dl_hits++;replay_display_list(e,rp);return true;}
  }
  return false;
 }
 void call_display_list(std::uint32_t address,std::uint32_t length){
  struct Depth{unsigned& d;Depth(unsigned& x):d(x){d++;}~Depth(){d--;}}depth{dl_depth};
  const std::uint8_t* const rp=ram+address;  // vertex spans point here (the decoder's in-place mirror reads, as before)
  if(length<=(1u<<20)&&resident_dl_mode()!=0&&dl_fast_hit(address,length,rp))return;
  if(!dl_stage_list(address,length))return;
  const std::uint8_t* p=dl_stage.data();        // the stable copy: command structure and the hit check
#if !NIMBUS_GX_NO_FIFO  // (without a FIFO decoder every list is converted: big or uncached ones each call)
  if(resident_dl_mode()==0||length>(1u<<20)){dl_plain_depth++;feed_stream(p,length,true);dl_plain_depth--;return;}
#endif
  if(resident_dl_mode()==2){const auto now=std::chrono::steady_clock::now();
   if(now-dl_stats_t>=std::chrono::seconds(2)){std::fprintf(stderr,"[resident-dl] 2s: %llu hits, %llu misses (new %llu, bytes changed %llu, entry state %llu, not cacheable %llu), %llu recorded, %llu torn reads, %llu unstable, %llu dropped; %zu lists, %zu KB\n",
     (unsigned long long)dl_hits,(unsigned long long)dl_misses,(unsigned long long)dl_new,(unsigned long long)dl_bytes_changed,(unsigned long long)dl_state_changed,
     (unsigned long long)dl_uncacheable,(unsigned long long)dl_records,(unsigned long long)dl_torn,(unsigned long long)dl_unstable,(unsigned long long)dl_dropped,resident_dls.size(),resident_dl_bytes/1024);
    dl_hits=dl_misses=dl_records=dl_new=dl_bytes_changed=dl_state_changed=dl_uncacheable=0;dl_stats_t=now;}}
  DlSlot* slot=nullptr;int reuse=-1;
  if(auto it=resident_dls.find(address);it!=resident_dls.end()){
   slot=&it->second;bool any=false,state_miss=false;DlEntryCp now;bool now_ready=false;
   for(unsigned i=0;i<4;i++){const ResidentDl& e=slot->v[i];
    if(!e.ok||e.length!=length)continue;
    any=true;bool same=true;
    if(e.writes_cp){if(!now_ready){dl_entry_cp(frontend.state(),now);now_ready=true;}same=std::memcmp(&now,&e.entry,sizeof now)==0;}
    else for(std::uint32_t m=e.fmt_mask,f=0;m&&same;m>>=1,f++)if(m&1u)same=frontend.draw_vertex_size(std::uint8_t(f))==e.vsize[f];
    if(!same){state_miss=true;continue;}
    if(std::memcmp(e.bytes.data(),p,length)==0){dl_hits++;replay_display_list(e,rp);return;}
    reuse=int(i);  // same entry state, new bytes: this variant is re-recorded
   }
   if(!any)dl_uncacheable++;else if(state_miss)dl_state_changed++;else dl_bytes_changed++;
  }else dl_new++;
  dl_misses++;
  if(resident_dl_bytes>(64u<<20)||dl_graveyard_bytes>(128u<<20)){  // decodes may still read the entries' bytes: finish them first
   flush_native();wait_decoded(true);dl_graveyard.clear();dl_graveyard_bytes=0;
   if(resident_dl_bytes>(64u<<20)){resident_dls.clear();resident_dl_bytes=0;slot=nullptr;reuse=-1;}}
  if(slot==nullptr)slot=&resident_dls[address];
  // the variant to (re)record: a free one, else round robin
  unsigned k=reuse>=0?unsigned(reuse):4u;if(k==4)for(unsigned i=0;i<4;i++)if(!slot->v[i].ok){k=i;break;}
  if(k==4){k=slot->next;slot->next=(slot->next+1)&3u;}
  record_display_list(slot->v[k],p,length,rp);
 }
 // feed_stream's loop for a list (in_display_list), recording the commands it feeds
 void record_display_list(ResidentDl& e,const std::uint8_t* p,std::uint32_t n,const std::uint8_t* rp){  // p: the stable copy; rp: the list in guest RAM (vertex spans)
  resident_dl_bytes-=e.bytes.size();dl_retire_bytes(e.bytes);
  e.bytes.assign(p,p+n);resident_dl_bytes+=n;p=e.bytes.data();  // the stable copy the commands below point into
  e.ok=false;e.cmds.clear();e.words.clear();e.fmt_mask=0;e.writes_cp=false;dl_entry_cp(frontend.state(),e.entry);
  bool cacheable=true;std::size_t pos=0;std::uint64_t ncmd=0;
  struct Flush{std::uint64_t& n;std::atomic<std::uint64_t>& a;~Flush(){if(n)bump(a,n);}}flush{ncmd,stream_commands};
  while(pos<n&&!failed){
   const std::size_t size=command_size(p+pos,n-pos);
   if(size==0||(size!=SIZE_MAX&&pos+size>n)){cacheable=false;break;}
   if(size!=SIZE_MAX)fifo_dl_convert+=size;
   if(size==SIZE_MAX){stream_unknown++;pos++;cacheable=false;continue;}
   const std::uint8_t* c=p+pos;
   if(c[0]!=0x40&&c[0]!=0x00){  // a call inside a list is not followed (as before)
    if(c[0]==0x08&&size==6&&c[1]>=0x50&&c[1]<0xA0)e.writes_cp=true;
    if((c[0]&0xC0u)==0x80u){const unsigned f=c[0]&7u;e.fmt_mask|=1u<<f;e.vsize[f]=frontend.draw_vertex_size(std::uint8_t(f));}
    {const GxCmd g=decode(c,std::uint32_t(size),dl_words);DlCmd d{g.kind,g.op,g.reg,g.addr,g.count,g.value,std::uint32_t(e.words.size()),g.words_n,std::uint32_t(pos),std::uint32_t(size)};
     if(g.kind==K_XF)e.words.insert(e.words.end(),g.words,g.words+g.words_n);
     e.cmds.push_back(d);}
    ++ncmd;if((c[0]&0xC0u)==0x80u&&fast_draw(c[0],std::uint16_t((std::uint32_t(c[1])<<8)|c[2]),{rp+pos+3,size-3u})){}else if(!feed(c,std::uint32_t(size))){
    if(dl_fail_pending){dl_fail_pending=false;dl_dropped++;const auto now=std::chrono::steady_clock::now();
     if(now-dl_warn_t>=std::chrono::seconds(1)){dl_warn_t=now;
      std::fprintf(stderr,"[gx] display list (%u bytes) dropped at +%zu: %s (opcode %u); the game was rewriting it (%llu dropped, %llu torn reads, %llu unstable so far)\n",
       n,pos,dl_fail_why?dl_fail_why:"rejected",unsigned(dl_fail_op),(unsigned long long)dl_dropped,(unsigned long long)dl_torn,(unsigned long long)dl_unstable);}}
    cacheable=false;break;}
   }
   pos+=size;
  }
  if(cacheable&&!failed&&pos==n){e.length=n;e.ok=true;dl_records++;e.version=++dl_versions;}
  else{e.cmds.clear();e.words.clear();}  // (the bytes stay: decodes of this call may still read them)
 }
 // The recorded commands as decoded then (the list's bytes equal the recorded copy, so their values are the same):
 // the same fast_draw / feed_cmd calls the byte path makes, without command_size or decoding. SAGAS_DL_TYPED=0: the
 // byte path (each command decoded from its bytes again; counted as dl replay in the FIFO-zero line).
 static bool dl_typed_on(){static const bool on=!(std::getenv("SAGAS_DL_TYPED")&&std::getenv("SAGAS_DL_TYPED")[0]=='0');return on;}
 // A list's state commands mostly repeat what the registers already hold: feed_cmd's redundant-write rule, applied here so a
 // repeat costs a compare instead of a GxCmd and a call. Stats and census runs take feed_cmd's path, which counts them.
 static bool dl_skip_on(){static const bool on=!g_gx_stats&&!census_on()&&!(std::getenv("SAGAS_SKIP_REDUNDANT")&&std::string(std::getenv("SAGAS_SKIP_REDUNDANT"))=="0");return on;}
 bool dl_repeat(const DlCmd& d,const ResidentDl& e)const{
  switch(d.kind){
  case K_CP:return sh_cp_valid[d.reg]&&sh_cp[d.reg]==d.value;
  case K_BP:return d.reg!=0xFE&&sh_bp_mask==0xffffffu&&sh_bp_valid[d.reg]&&sh_bp[d.reg]==d.value&&!bp_trigger(d.reg);
  case K_XF:{const std::uint32_t* w=e.words.data()+d.words_at;
   for(std::uint32_t i=0;i<d.words_n;i++)if(d.addr+i>=kXf||!sh_xf_valid[d.addr+i]||sh_xf[d.addr+i]!=w[i])return false;return true;}
  default:return false;
  }
 }
 void replay_display_list(const ResidentDl& e,const std::uint8_t* p){
  std::uint64_t ncmd=0;
  struct Flush{std::uint64_t& n;std::atomic<std::uint64_t>& a;~Flush(){if(n)bump(a,n);}}flush{ncmd,stream_commands};
  const DlCmd* c=e.cmds.data();const std::size_t m=e.cmds.size();const bool typed=dl_typed_on(),skip=dl_skip_on();
  std::uint64_t ndraw=0;  // draws of the list so far (its draws are numbered 1, 2, ... in every call of the version)
  for(std::size_t i=0;i<m&&!failed;i++){
   const DlCmd& d=c[i];const std::uint8_t* q=p+d.off;++ncmd;
   if(!typed){fifo_dl_replay+=d.size;if((q[0]&0xC0u)==0x80u&&fast_draw(q,d.size)){}else if(!feed(q,d.size))break;continue;}
   if(skip&&dl_repeat(d,e))continue;
   // the draw's decoded form may be kept under (list version, draw number): its bytes are the recorded ones
   struct Key{std::uint64_t& k;Key(std::uint64_t& x,std::uint64_t v):k(x){k=v;}~Key(){k=0;}}key{cur_range_key,d.kind==K_DRAW?(e.version<<24)|(++ndraw):0};
   if(d.kind==K_DRAW){const std::span<const std::uint8_t> v{q+3,d.size-3u};if(fast_draw(d.op,d.count,v))continue;}
   GxCmd g;g.kind=d.kind;g.op=d.op;g.reg=d.reg;g.addr=d.addr;g.value=d.value;g.count=d.count;g.size=d.size;g.raw=q;
   if(d.kind==K_XF){g.words=e.words.data()+d.words_at;g.words_n=d.words_n;}
   if(d.kind==K_DRAW)g.verts={q+3,d.size-3u};
   if(!feed_cmd(g))break;
  }
 }
 std::vector<std::uint8_t> sbuf;std::size_t sstart=0;  // GX thread: bytes not yet fed
 std::uint64_t fifo_consumed=0;  // GX thread: FIFO-equivalent position fed so far
 std::vector<std::uint8_t> typed_frame;  // GX thread: the TYPED frame being run, copied out of the ring
 bool stall_dumped=false;
 // --- Save states. A shadow of every BP/CP/XF register the game wrote
 // (display lists included) is turned into a command stream that recreates
 // the GPU state after a load; side-effect writes (copies, tokens, draw done)
 // are not replayed. Updated on the GX thread, read when the stream is idle.
 std::uint32_t sh_bp[256]{},sh_cp[256]{},sh_bp_mask=0xffffffu;bool sh_bp_valid[256]{},sh_cp_valid[256]{};
 static constexpr unsigned kXf=0x1100;std::uint32_t sh_xf[kXf]{};bool sh_xf_valid[kXf]{};
 void shadow(const std::uint8_t* p,std::uint32_t n){
  if(n==5&&p[0]==0x61){const unsigned reg=p[1];const std::uint32_t v=(std::uint32_t(p[2])<<16)|(std::uint32_t(p[3])<<8)|p[4];
   if(reg==0xFE){sh_bp_mask=v;return;}
   sh_bp[reg]=(sh_bp[reg]&~sh_bp_mask)|(v&sh_bp_mask);sh_bp_valid[reg]=true;sh_bp_mask=0xffffffu;return;}
  if(n==6&&p[0]==0x08){sh_cp[p[1]]=be32(p+2);sh_cp_valid[p[1]]=true;return;}
  if(n>=5&&p[0]==0x10){const std::uint32_t h=be32(p+1);const unsigned count=((h>>16)&0xffffu)+1u,addr=h&0xffffu;
   for(unsigned i=0;i<count&&5u+4u*i+4u<=n;i++)if(addr+i<kXf){sh_xf[addr+i]=be32(p+5+4*i);sh_xf_valid[addr+i]=true;}return;}
  if(n==5&&(p[0]==0x20||p[0]==0x28||p[0]==0x30||p[0]==0x38)){
   const std::uint32_t v=be32(p+1);const unsigned index=v>>16,addr=v&0xfffu,count=((v>>12)&0xfu)+1u,attr=12u+(p[0]-0x20u)/8u;
   const std::uint32_t base=sh_cp[0xA0+attr]&0x1fffffffu,stride=sh_cp[0xB0+attr];const std::uint64_t at=std::uint64_t(base)+std::uint64_t(index)*stride;
   for(unsigned i=0;i<count;i++)if(addr+i<kXf&&at+4*i+4<=ram_size){sh_xf[addr+i]=be32(ram+at+4*i);sh_xf_valid[addr+i]=true;}}
 }
 // Blocks until the GX thread has fed every written byte (a trailing partial
 // command may remain) and the decode stage is idle.
 void stream_sync(){
  gx_publish();
  if(!stream_started.load())return;
  for(int i=0;i<200000&&!failed;i++){
   if(ring_tail.load(std::memory_order_acquire)==ring_head.load(std::memory_order_acquire)&&stream_idle.load(std::memory_order_acquire))break;
   std::this_thread::sleep_for(std::chrono::microseconds(50));
  }
  wait_decoded();
 }
 std::atomic<bool> stream_idle{true};
 std::vector<std::uint8_t> state_stream(){
  std::vector<std::uint8_t> o;auto u32=[&](std::uint32_t v){o.push_back(v>>24);o.push_back(v>>16);o.push_back(v>>8);o.push_back(v);};
  for(unsigned r=0;r<256;r++)if(sh_cp_valid[r]){o.push_back(0x08);o.push_back(r);u32(sh_cp[r]);}
  for(unsigned a=0;a<kXf;){
   if(!sh_xf_valid[a]){a++;continue;}
   unsigned n=0;while(n<16&&a+n<kXf&&sh_xf_valid[a+n])n++;
   o.push_back(0x10);u32(((n-1)<<16)|a);for(unsigned i=0;i<n;i++)u32(sh_xf[a+i]);a+=n;
  }
  for(unsigned r=0;r<256;r++){
   if(!sh_bp_valid[r]||r==0x45||r==0x47||r==0x48||r==0x52||r==0x66||r==0xFE)continue;
   o.push_back(0x61);o.push_back(r);o.push_back(sh_bp[r]>>16);o.push_back(sh_bp[r]>>8);o.push_back(sh_bp[r]);
  }
  // A command the game was part-way through writing continues after a load.
  o.insert(o.end(),sbuf.begin()+std::ptrdiff_t(sstart),sbuf.end());
  return o;
 }
 void dump_stall(const std::uint8_t* p,std::size_t n,std::uint64_t at){
  const auto& st=frontend.state();const unsigned fmt=p[0]&7u;
  std::fprintf(stderr,"SAGAS GX stall at stream offset %llu: %zu bytes pending, op=%02x count=%u vertex_size=%u vcd=%08x/%08x(%d%d) vat[%u]=%08x/%08x/%08x(%d%d%d)\n",
   (unsigned long long)at,n,p[0],n>=3?(unsigned(p[1])<<8|p[2]):0,frontend.draw_vertex_size(fmt),st.cp.vcd[0],st.cp.vcd[1],st.cp.vcd_set[0],st.cp.vcd_set[1],fmt,
   st.cp.vat[0][fmt],st.cp.vat[1][fmt],st.cp.vat[2][fmt],st.cp.vat_set[0][fmt],st.cp.vat_set[1][fmt],st.cp.vat_set[2][fmt]);
  if(auto* f=std::fopen((output+"/stall.bin").c_str(),"wb")){std::fwrite(p,1,n,f);std::fclose(f);}
 }
 void stream_main(){
  auto& buf=sbuf;auto& start=sstart;int idle=0;pthread_setname_np(pthread_self(),"sagas-gx");nimbus_pin_thread_from_env("NIMBUS_PIN_GX");
  while(!stream_stop.load(std::memory_order_relaxed)&&!failed){
   const std::uint64_t head=ring_head.load(std::memory_order_acquire);std::uint64_t tail=ring_tail.load(std::memory_order_relaxed);
   const bool got=head!=tail;
   if(got){
    stream_idle.store(false,std::memory_order_release);idle=0;
    while(tail!=head&&!failed){
     std::uint32_t h[2];ring_get(tail,h,8);const std::size_t n=h[1],total=8u+((n+7u)&~std::size_t(7));
     if(h[0]==FRAME_RAW){
#if NIMBUS_GX_NO_FIFO
      fifo_top+=n;fifo_dropped+=n;fifo_consumed+=n;  // no FIFO decoder: dropped and counted; the position moves on
      tail+=total;ring_tail.store(tail,std::memory_order_release);stream_bytes+=n;continue;
#endif
      if(start>0&&start==buf.size()){buf.clear();start=0;}
      else if(start>(1u<<20)){buf.erase(buf.begin(),buf.begin()+std::ptrdiff_t(start));start=0;}
      const std::size_t had=buf.size();buf.resize(had+n);ring_get(tail+8,buf.data()+had,n);
      tail+=total;ring_tail.store(tail,std::memory_order_release);stream_bytes+=n;continue;
     }
     if(h[0]==FRAME_PAD){tail+=total;ring_tail.store(tail,std::memory_order_release);continue;}  // C18B: on at the ring's start
     if(h[0]!=FRAME_TYPED&&h[0]!=FRAME_TYPED_RES){typed_bad++;fail_at(__LINE__);break;}
     // the bytes and markers before it (nothing to do - no lock - unless raw bytes wait or a marker may apply)
     if(start<buf.size()||markers_hint||marker_seq.load(std::memory_order_acquire)!=marker_seen)feed_markers();
     const std::size_t o=(tail+8)&(kRing-1);
     if(h[0]==FRAME_TYPED_RES){if(o+n<=kRing)run_typed_res(ring.get()+o,n);else{typed_bad++;fail_at(__LINE__);break;}}  // never wraps
     else if(o+n<=kRing){run_typed(ring.get()+o,n);}  // in place: the producer cannot reuse it before ring_tail moves
     else{typed_frame.resize(n);ring_get(tail+8,typed_frame.data(),n);run_typed(typed_frame.data(),n);}
     tail+=total;ring_tail.store(tail,std::memory_order_release);
    }
   }
   feed_markers();
   stream_idle.store(!got,std::memory_order_release);
   if(!got){if(idle==0)kick_decode();IdleScope wait(&gx_idle_ns);gx_idle_wait(++idle);
    // Diagnostics: a partial command that never completes stalls the stream.
    if(idle==8000&&buf.size()>start&&!stall_dumped){stall_dumped=true;dump_stall(buf.data()+start,buf.size()-start,fifo_consumed);}}
  }
 }
 // Feed the RAW bytes up to the next marker, then apply it once every byte written before it is consumed (a reset
 // applies even if a partial command is pending).
 void feed_markers(){
   auto& buf=sbuf;auto& start=sstart;std::uint64_t& consumed=fifo_consumed;
   marker_seen=marker_seq.load(std::memory_order_acquire);
   for(;;){
    if(!held_marker){Marker m;if(markers.try_pop(m))held_marker=m;}
    const std::optional<Marker> next=held_marker;
    // A reset drops bytes at its exact position. A present applies at the
    // first command boundary at or past its position: the VI can latch it
    // while the CPU is mid-way through writing a command, and stopping inside
    // that command would wait forever for its end.
    const std::uint64_t avail=consumed+(buf.size()-start);
    const std::uint64_t limit=next&&next->reset?next->at:avail;
    const std::uint64_t end=std::max(consumed,std::min<std::uint64_t>(limit,avail));
    const std::size_t span=std::size_t(end-consumed);
    const std::size_t stop=next&&!next->reset?std::size_t(next->at>consumed?next->at-consumed:0):SIZE_MAX;
#if NIMBUS_GX_NO_FIFO
    (void)span;(void)stop;const std::size_t used=0;  // (no FIFO bytes are ever buffered)
#else
    const std::size_t used=feed_stream(buf.data()+start,span,false,consumed,stop);
#endif
    start+=used;consumed+=used;
    stream_pending=buf.size()-start;stream_pending_op=stream_pending?buf[start]:0;
    if(!next)break;
    if(next->reset&&next->at<=consumed+(buf.size()-start)){
     const std::size_t drop=next->at>consumed?std::size_t(next->at-consumed):0;start+=drop;consumed+=drop;stream_resets++;plan_cache_clear();
     // Carry every reset in stream order; the GPU owner decides whether style history exists.
     sink.end_frame();
     if(!planner->drain()||!flush_native()||!push(StyleReset{},&gx_idle_ns)){fail_at(__LINE__);return;}
#if !NIMBUS_GX_NO_FIFO
     if(conv){ngx_invalidate(conv);conv->delta=0;conv_pos_set=false;}
#endif
    }else if(next->reset||next->at>consumed)break;
    held_marker.reset();
    NIMBUS_PSP_DECODE_BRANCH NIMBUS_PS2_DECODE_BRANCH if(next->agb_scene||next->agb_raw){
     sink.end_frame();if(!planner->drain()||!flush_native()||!push(AgbSceneJob{next->agb_scene,next->agb_raw},&gx_idle_ns)){fail_at(__LINE__);return;}
    }else if(!next->reset)present(next->address);
   }
   markers_hint=held_marker.has_value()||!markers.empty_approx();
 }
 bool markers_hint=false;  // GX thread: a marker was still queued when feed_markers last returned
 bool present(std::uint32_t address){frames_presented++;if(reuse_stats_on())reuse_frame();plan_cache_frame();sink.end_frame();return planner->drain()&&flush_native()&&push(Present{address},&gx_idle_ns);}
 std::atomic<std::uint64_t> opcode_counts[8]{};  // NOP, CP, XF, XF-indexed, CALL_DL, BP, draw, other
 // NIMBUS_GX_CENSUS=1 (Direct GX R0, diagnostic; GX thread only): every command taken, by class (as opcode_counts) and by
 // origin - the top-level stream or a display list - and whether the redundancy filter dropped it, with bytes; plus the
 // effective command digest: XXH3 over every command that survives the filter, in order, a PE token / draw done also
 // with its stream offset. It is defined on the command, not on its transport (FIFO bytes or typed records), so the
 // typed path must reproduce it. NIMBUS_GX_DRAW_LOG=FILE: one line per draw (origin, opcode, count, XXH3 of its vertices).
 static bool census_on(){static const bool on=NIMBUS_DEVENV("NIMBUS_GX_CENSUS")&&NIMBUS_DEVENV("NIMBUS_GX_CENSUS")[0]=='1';return on;}
 unsigned dl_depth=0;  // > 0 while a display list's commands are fed
 unsigned dl_plain_depth=0;  // > 0 while a list is parsed without the resident cache
 struct Census{std::uint64_t cmds[2][8]{},redundant[2][8]{},bytes[2][8]{},dl_calls=0,survived=0;}census;
 // FIFO-zero counts (Direct GX step 12; always kept, GX thread): bytes the renderer parsed as FIFO commands. top: the
 // top-level stream (gather-pipe bytes, FIFO_BYTES records); dl_convert: a display list's first parse (recording it,
 // once per list version); dl_replay: a resident list's commands decoded again from their bytes at a later call;
 // dl_plain: lists parsed without the resident cache (too big, cache off, not cacheable).
 // fifo_dropped (NIMBUS_GX_NO_FIFO builds): FIFO bytes that came and were dropped (also counted in fifo_top).
 std::uint64_t fifo_top=0,fifo_dl_convert=0,fifo_dl_replay=0,fifo_dl_plain=0,frames_presented=0,fifo_dropped=0,fifo_top_cls[8]{};
 // NIMBUS_GX_CENSUS: the top-level FIFO bytes still parsed, by what they set (the GX calls not yet sent as records):
 // XF by matrix range / register, BP and CP by register, draws by opcode (primitive | VAT).
 std::uint64_t fifo_xf_rng[5]{},fifo_xf_reg[256]{},fifo_bp_reg[256]{},fifo_cp_reg[256]{},fifo_draw_op[256]{};
 void fifo_top_detail(const std::uint8_t* c,std::size_t size){
  if(c[0]==0x10&&size>=5){const unsigned a=(unsigned(c[3])<<8)|c[4];
   if(a<0x78)fifo_xf_rng[0]+=size;else if(a<0x100)fifo_xf_rng[1]+=size;else if(a>=0x400&&a<0x460)fifo_xf_rng[2]+=size;
   else if(a>=0x500&&a<0x600)fifo_xf_rng[3]+=size;else if(a>=0x600&&a<0x680)fifo_xf_rng[4]+=size;else if(a>=0x1000&&a<0x1100)fifo_xf_reg[a-0x1000]+=size;}
  else if(c[0]==0x61&&size>=2)fifo_bp_reg[c[1]]+=size;else if(c[0]==0x08&&size>=2)fifo_cp_reg[c[1]]+=size;
  else if((c[0]&0x80u)!=0u)fifo_draw_op[c[0]]+=size;
 }
 static void fifo_top_print(const char* what,const std::uint64_t* v,unsigned n,const char* fmt){
  std::vector<std::pair<std::uint64_t,unsigned>> s;for(unsigned i=0;i<n;i++)if(v[i])s.emplace_back(v[i],i);
  std::sort(s.rbegin(),s.rend());std::string line;char b[48];
  for(std::size_t i=0;i<s.size()&&i<14;i++){std::snprintf(b,sizeof b,fmt,s[i].second);line+=" ";line+=b;line+="="+std::to_string(s[i].first)+"B";}
  if(!line.empty())std::fprintf(stderr,"[gx] census fifo-parse top-level %s:%s\n",what,line.c_str());
 }
 XXH3_state_t* cmd_digest=nullptr;FILE* draw_log=nullptr;
 static unsigned cmd_class(std::uint8_t op){return op==0?0:op==0x08?1:op==0x10?2:(op>=0x20&&op<=0x38)?3:op==0x40?4:op==0x61?5:(op>=0x80&&op<=0xbf)?6:7;}
 // A command's FIFO bytes: p[0, hn) then (a draw's vertices, kept apart) tail[0, tn). The digest is the same either way.
 void census_cmd(const std::uint8_t* p,std::uint32_t hn,bool redundant,const std::uint8_t* tail=nullptr,std::uint32_t tn=0){
  const std::uint32_t n=hn+tn;
  const unsigned lv=dl_depth?1u:0u,k=cmd_class(p[0]);census.cmds[lv][k]++;census.bytes[lv][k]+=n;
  if(redundant){census.redundant[lv][k]++;return;}
  if(!cmd_digest){cmd_digest=XXH3_createState();XXH3_64bits_reset(cmd_digest);
   if(const char* f=NIMBUS_DEVENV("NIMBUS_GX_DRAW_LOG"))draw_log=std::fopen(f,"w");}
  XXH3_64bits_update(cmd_digest,p,hn);if(tn)XXH3_64bits_update(cmd_digest,tail,tn);census.survived++;
  if(n==5&&p[0]==0x61&&(p[1]==0x45||p[1]==0x47||p[1]==0x48))XXH3_64bits_update(cmd_digest,&cmd_end_offset,sizeof cmd_end_offset);
  if(draw_log&&k==6&&n>=3)std::fprintf(draw_log,"%u %02x %u %016llx\n",lv,p[0],(unsigned(p[1])<<8)|p[2],(unsigned long long)(tail?XXH3_64bits(tail,tn):XXH3_64bits(p+3,hn-3)));
 }
 void census_print(){
  static const char* const name[8]={"nop","cp","xf","xf-idx","call-dl","bp","draw","other"};
  std::fprintf(stderr,"[gx] command digest: %llu commands, %016llx\n",(unsigned long long)census.survived,(unsigned long long)(cmd_digest?XXH3_64bits_digest(cmd_digest):0));
  for(unsigned lv=0;lv<2;lv++){std::string line;
   for(unsigned k=0;k<8;k++)if(census.cmds[lv][k])line+=" "+std::string(name[k])+"="+std::to_string(census.cmds[lv][k])+"/"+std::to_string(census.redundant[lv][k])+"r/"+std::to_string(census.bytes[lv][k])+"B";
   std::fprintf(stderr,"[gx] census %s:%s\n",lv?"in-dl":"top-level",line.c_str());}
  std::fprintf(stderr,"[gx] census dl calls: %llu\n",(unsigned long long)census.dl_calls);
  {const double f=frames_presented?double(frames_presented):1.0;
   std::fprintf(stderr,"[gx] census fifo-parse: top-level %llu B (%.0f B/frame), dl replay %llu B (%.0f B/frame), dl plain %llu B (%.0f B/frame); one-time dl conversion %llu B; %llu frames\n",
    (unsigned long long)fifo_top,fifo_top/f,(unsigned long long)fifo_dl_replay,fifo_dl_replay/f,(unsigned long long)fifo_dl_plain,fifo_dl_plain/f,
    (unsigned long long)fifo_dl_convert,(unsigned long long)frames_presented);
   static const char* const cls[8]={"nop","cp","xf","xf-idx","call-dl","bp","draw","other"};std::string line;
   for(unsigned k=0;k<8;k++)if(fifo_top_cls[k])line+=" "+std::string(cls[k])+"="+std::to_string(fifo_top_cls[k])+"B";
   std::fprintf(stderr,"[gx] census fifo-parse top-level by class:%s\n",line.c_str());
   {static const char* const rn[5]={"posmtx","texmtx","nrmmtx","dualtexmtx","light"};std::string l2;
    for(unsigned k=0;k<5;k++)if(fifo_xf_rng[k])l2+=" "+std::string(rn[k])+"="+std::to_string(fifo_xf_rng[k])+"B";
    if(!l2.empty())std::fprintf(stderr,"[gx] census fifo-parse top-level xf memory:%s\n",l2.c_str());}
   fifo_top_print("xf registers",fifo_xf_reg,256,"%03x");fifo_top_print("bp registers",fifo_bp_reg,256,"%02x");
   fifo_top_print("cp registers",fifo_cp_reg,256,"%02x");fifo_top_print("draws (opcode)",fifo_draw_op,256,"%02x");}
  if(typed_records||typed_only_on())std::fprintf(stderr,"[gx] typed: %llu records (%llu suppressed by the producer), %llu mid-command, %llu malformed, %llu position mismatches%s\n",
   (unsigned long long)typed_records.load(),(unsigned long long)(conv?conv->suppressed:0),(unsigned long long)typed_mid_command.load(),(unsigned long long)typed_bad.load(),
   (unsigned long long)typed_pos_mismatch.load(),typed_only_on()?" [TYPED_ONLY]":"");
  if(NIMBUS_GX_NO_FIFO)std::fprintf(stderr,"[gx] FIFO decoder: not in this build (NIMBUS_GX_NO_FIFO); %llu FIFO bytes came and were dropped\n",
   (unsigned long long)fifo_dropped);
  if(typed_draws)std::fprintf(stderr,"[gx] typed draws: %llu (%llu FIFO-equivalent bytes), %llu sized differently from the CP state (went the FIFO path)\n",
   (unsigned long long)typed_draws,(unsigned long long)typed_draw_bytes,(unsigned long long)typed_draw_mismatch);
  if(draw_log)std::fclose(draw_log);
 }
 // Diagnostics: state writes that repeat the register's current value, and
 // batch flushes per opcode class (what ends native batches).
 std::atomic<std::uint64_t> batch_ends_xf_class[6]{};  // posmtx 0-0x77, texmtx -0x3ff, normal, dualtex, light, regs
 std::atomic<std::uint64_t> redundant_bp=0,redundant_cp=0,redundant_xf=0,batch_ends_bp=0,batch_ends_cp=0,batch_ends_xf=0,batch_ends_other=0;
 // BP registers whose write is an action, not just state: draw done, PE tokens,
 // EFB copy, TMEM preload / TLUT load, texture invalidate, perf metric, PE irq.
 static bool bp_trigger(unsigned reg){return reg==0x44||reg==0x45||reg==0x46||reg==0x47||reg==0x48||reg==0x52||(reg>=0x60&&reg<=0x67)||reg==0xFE;}
 // BP writes that change nothing a draw is planned or rendered from, so they leave the open batch open: the write mask
 // (0xFE: it only shapes the next BP write, which ends the batch itself when it changes state) and IND_IMASK (0x0F:
 // stored, but no plan, copy, frontend or sink code reads it - every BP read in gxcore/plan.cpp is listed in the
 // plan-cache key notes). Heavy fight: 0xFE ~240 k and 0x0F ~148 k writes a second, all through the packet path.
 static bool bp_batch_neutral(const std::uint8_t* p,std::uint32_t n){return n==5&&p[0]==0x61&&(p[1]==0x0F||p[1]==0xFE);}
 bool redundant_write(const std::uint8_t* p,std::uint32_t n)const{
  if(n==5&&p[0]==0x61){const unsigned reg=p[1];if(reg==0xFE||sh_bp_mask!=0xffffffu||!sh_bp_valid[reg])return false;
   return sh_bp[reg]==((std::uint32_t(p[2])<<16)|(std::uint32_t(p[3])<<8)|p[4]);}
  if(n==6&&p[0]==0x08)return sh_cp_valid[p[1]]&&sh_cp[p[1]]==be32(p+2);
  if(n>=9&&p[0]==0x10){const std::uint32_t h=be32(p+1);const unsigned count=((h>>16)&0xffffu)+1u,addr=h&0xffffu;
   if(5u+4u*count>n)return false;
   for(unsigned i=0;i<count;i++)if(addr+i>=kXf||!sh_xf_valid[addr+i]||sh_xf[addr+i]!=be32(p+5+4*i))return false;
   return true;}
  return false;
 }
 // The full (non-appending) direct draw, out of line: its 5 KB ConsumedDraw made feed() reserve a frame
 // that the stack-clash probes touched page by page on every one of ~160k commands per emulated second.
 // -1 = not a direct draw after all (the frontend takes it), else feed's result.
 static bool native_batch(){static const bool on=!(std::getenv("SAGAS_NATIVE_BATCH")&&std::string(std::getenv("SAGAS_NATIVE_BATCH"))=="0");return on;}
 // F1 (LEADS.md, B1 follow-up): how a full plan's first draw is decoded. Default (F1b): here, straight into the compact
 // layout (no fixed-layout decode + repack; exact: same plan digest). SAGAS_DEFER_FIRST=1: deferred like the batch's
 // later draws (state-only plan, the draw goes through fast_append, decoded on the decode thread; needs native
 // batching) - fewer GX instructions, but the decode thread then finishes those draws before each token ack (sync
 // waits 14 -> 42 ms/s on the mini) and it lost fps. SAGAS_DEFER_FIRST=0: the old fixed layout + repack.
 static gc::PlanGeometry first_geometry(){static const gc::PlanGeometry g=[]{const char* e=std::getenv("SAGAS_DEFER_FIRST");
   if(e&&e[0]=='0')return gc::PlanGeometry::Fixed;if(e&&e[0]=='1'&&native_batch())return gc::PlanGeometry::Deferred;
   return gc::PlanGeometry::Compact;}();return g;}
 std::vector<std::uint8_t> payload_scratch;  // GX thread: full_direct_draw's vertex payload buffer, kept between draws
 __attribute__((noinline)) int full_direct_draw(std::uint8_t op,std::uint16_t count,std::span<const std::uint8_t> verts){
  const std::uint32_t n=3u+std::uint32_t(verts.size());
  ar::ConsumedDraw geometry;
  // The payload copy reuses one buffer (its capacity) instead of a new allocation per draw; nothing reads it after
  // the submit below, as before when the buffer died with `geometry`.
  geometry.vertex_payload.swap(payload_scratch);
  struct Keep{std::vector<std::uint8_t>& from;std::vector<std::uint8_t>& to;~Keep(){to.swap(from);to.clear();}}keep{geometry.vertex_payload,payload_scratch};
  if(!frontend.build_direct_draw(op,count,verts,geometry))return -1;
  const bool deferred=sink.submit_direct_draw(geometry,first_geometry());batch_vtx_fmt=geometry.vtx_fmt;bump(native_direct_draws);bump(native_direct_bytes,std::uint64_t(n));
  arm_fast(geometry.current_pn_matrix);
  // The state-only plan holds no copy of this draw: it must join the batch now (as an eager plan's decode failure
  // would, a failure stops the renderer).
  if(deferred&&!failed){if(!fast_append(op,count,verts))fail_at(__LINE__);else pending_native->set_first_deferred();}
  return failed?0:1;
 }
 // SAGAS_PACKET_STATS=1 (diagnostic): commands that still take the packet path (frontend.write_and_flush), by class -
 // BP register, CP register, XF address range, draws, other - printed every 2 s as [packet-path].
 static bool packet_stats_on(){static const bool on=NIMBUS_DEVENV("SAGAS_PACKET_STATS")&&NIMBUS_DEVENV("SAGAS_PACKET_STATS")[0]=='1';return on;}
 std::map<std::string,std::uint64_t> packet_tally;std::uint64_t packet_total=0;std::chrono::steady_clock::time_point packet_t=std::chrono::steady_clock::now();
 void packet_note(const std::uint8_t* p,std::uint32_t n){
  char k[48];
  if(n==5&&p[0]==0x61)std::snprintf(k,sizeof k,"BP %02x",p[1]);
  else if(n==6&&p[0]==0x08)std::snprintf(k,sizeof k,"CP %02x",p[1]);
  else if(n>=5&&p[0]==0x10){const unsigned a=be32(p+1)&0xffffu;std::snprintf(k,sizeof k,"XF %s",a<0x78?"posmtx":a<0x100?"texmtx":a<0x400?"0x100-3ff":a<0x460?"nrmmtx":a<0x500?"0x460-4ff":a<0x600?"postmtx":a<0x680?"light":a<0x1000?"0x680-fff":a<0x1018?"reg 1000-1017":a<0x1020?"reg viewport/matidx":a<0x1028?"reg projection":a<0x1040?"reg 1028-103f":a<0x1058?"reg texgen":"reg other");}
  else if(n==5&&p[0]>=0x20&&p[0]<=0x38)std::snprintf(k,sizeof k,"XF indexed %02x",p[0]);
  else if(p[0]>=0x80&&p[0]<=0xbf)std::snprintf(k,sizeof k,"draw %02x",p[0]&0xf8u);
  else std::snprintf(k,sizeof k,"other %02x",p[0]);
  packet_tally[k]++;packet_total++;
  const auto now=std::chrono::steady_clock::now();
  if(now-packet_t>=std::chrono::seconds(2)){
   std::vector<std::pair<std::uint64_t,std::string>> v;for(auto& [name,c]:packet_tally)v.push_back({c,name});
   std::sort(v.rbegin(),v.rend());std::string line;
   for(std::size_t i=0;i<v.size()&&i<16;i++)line+=" "+v[i].second+"="+std::to_string(v[i].first)+";";
   std::fprintf(stderr,"[packet-path] 2s: %llu commands:%s\n",(unsigned long long)packet_total,line.c_str());
   packet_tally.clear();packet_total=0;packet_t=now;}
 }
 // --- GxStage (Direct GX R1). Every command the GX thread applies goes through feed_cmd as one decoded GxCmd: the
 // byte path (feed) decodes FIFO bytes into it, typed records fill it from values (feed_bp / feed_cp / feed_xf /
 // feed_xf_indexed / feed_draw / feed_invalidate_vtx / feed_call_dl). Both run the same steps on the same values, so
 // they are exact by construction. RAW: a command with no typed form (an XF header with bits above the count field,
 // 1-byte opcodes other than 0x48): its bytes take the byte forms of each step, as before.
 enum:std::uint8_t{K_BP,K_CP,K_XF,K_XFI,K_DRAW,K_INV,K_RAW};
 struct GxCmd{std::uint8_t kind=K_RAW,op=0,reg=0;std::uint16_t addr=0;std::uint32_t value=0,words_n=0;const std::uint32_t* words=nullptr;
  std::uint16_t count=0;std::span<const std::uint8_t> verts{};const std::uint8_t* raw=nullptr;std::uint32_t size=0;};  // size: the FIFO bytes it stands for
 static std::uint32_t be24(const std::uint8_t* p){return (std::uint32_t(p[0])<<16)|(std::uint32_t(p[1])<<8)|p[2];}
 // A command's FIFO bytes (diagnostics, and the packet path's fallback for RAW): head + optional draw vertices.
 static std::uint32_t encode_head(const GxCmd& c,std::uint8_t* b){
  switch(c.kind){
  case K_BP:b[0]=0x61;b[1]=c.reg;b[2]=std::uint8_t(c.value>>16);b[3]=std::uint8_t(c.value>>8);b[4]=std::uint8_t(c.value);return 5;
  case K_CP:b[0]=0x08;b[1]=c.reg;for(int i=0;i<4;i++)b[2+i]=std::uint8_t(c.value>>(24-8*i));return 6;
  case K_XF:{const std::uint32_t h=((c.words_n-1u)<<16)|c.addr;b[0]=0x10;for(int i=0;i<4;i++)b[1+i]=std::uint8_t(h>>(24-8*i));
   for(std::uint32_t w=0;w<c.words_n;w++)for(int i=0;i<4;i++)b[5+4*w+i]=std::uint8_t(c.words[w]>>(24-8*i));return 5u+4u*c.words_n;}
  case K_XFI:b[0]=c.op;for(int i=0;i<4;i++)b[1+i]=std::uint8_t(c.value>>(24-8*i));return 5;
  case K_DRAW:b[0]=c.op;b[1]=std::uint8_t(c.count>>8);b[2]=std::uint8_t(c.count);return 3;
  case K_INV:b[0]=0x48;return 1;
  default:return 0;
  }
 }
 static bool mtx_inside(std::uint32_t a,std::uint32_t c){return a+c<=0x100u||(a>=0x400u&&a+c<=0x460u);}  // as matrix_only
 bool redundant_cmd(const GxCmd& c)const{
  switch(c.kind){
  case K_BP:if(c.reg==0xFE||sh_bp_mask!=0xffffffu||!sh_bp_valid[c.reg])return false;return sh_bp[c.reg]==c.value;
  case K_CP:return sh_cp_valid[c.reg]&&sh_cp[c.reg]==c.value;
  case K_XF:for(std::uint32_t i=0;i<c.words_n;i++)if(c.addr+i>=kXf||!sh_xf_valid[c.addr+i]||sh_xf[c.addr+i]!=c.words[i])return false;return true;
  case K_RAW:return redundant_write(c.raw,c.size);
  default:return false;
  }
 }
 void shadow_cmd(const GxCmd& c){
  switch(c.kind){
  case K_BP:{const unsigned reg=c.reg;if(reg==0xFE){sh_bp_mask=c.value;return;}
   sh_bp[reg]=(sh_bp[reg]&~sh_bp_mask)|(c.value&sh_bp_mask);sh_bp_valid[reg]=true;sh_bp_mask=0xffffffu;return;}
  case K_CP:sh_cp[c.reg]=c.value;sh_cp_valid[c.reg]=true;return;
  case K_XF:for(std::uint32_t i=0;i<c.words_n;i++)if(c.addr+i<kXf){sh_xf[c.addr+i]=c.words[i];sh_xf_valid[c.addr+i]=true;}return;
  case K_XFI:{const std::uint32_t v=c.value;const unsigned index=v>>16,addr=v&0xfffu,count=((v>>12)&0xfu)+1u,attr=12u+(c.op-0x20u)/8u;
   const std::uint32_t base=sh_cp[0xA0+attr]&0x1fffffffu,stride=sh_cp[0xB0+attr];const std::uint64_t at=std::uint64_t(base)+std::uint64_t(index)*stride;
   for(unsigned i=0;i<count;i++)if(addr+i<kXf&&at+4*i+4<=ram_size){sh_xf[addr+i]=be32(ram+at+4*i);sh_xf_valid[addr+i]=true;}return;}
  case K_RAW:shadow(c.raw,c.size);return;
  default:return;
  }
 }
 void census_gx(const GxCmd& c,bool redundant){
  if(c.kind==K_RAW){census_cmd(c.raw,c.size,redundant);return;}
  std::uint8_t b[5+4*16];const std::uint32_t hn=encode_head(c,b);
  census_cmd(b,hn,redundant,c.kind==K_DRAW?c.verts.data():nullptr,c.kind==K_DRAW?std::uint32_t(c.verts.size()):0u);
 }
 void packet_note_gx(const GxCmd& c){
  if(c.kind==K_RAW){packet_note(c.raw,c.size);return;}
  std::uint8_t b[5+4*16];const std::uint32_t hn=encode_head(c,b);packet_note(b,c.kind==K_DRAW?c.size:hn);  // packet_note reads the head only
 }
 // The byte path: one whole command's FIFO bytes, decoded.
 std::uint32_t dl_words[16];  // decode()'s XF words while a list is recorded
 // One whole command's FIFO bytes as a GxCmd (XF words into w, host order).
 static GxCmd decode(const std::uint8_t* p,std::uint32_t n,std::uint32_t* w){
  GxCmd c;c.op=n?p[0]:0;c.raw=p;c.size=n;
  if(n==5&&p[0]==0x61){c.kind=K_BP;c.reg=p[1];c.value=be24(p+2);}
  else if(n==6&&p[0]==0x08){c.kind=K_CP;c.reg=p[1];c.value=be32(p+2);}
  else if(n>=9&&p[0]==0x10){const std::uint32_t h=be32(p+1);
   if(!(h&0xFFF00000u)&&n==5u+4u*(((h>>16)&15u)+1u)){c.kind=K_XF;c.addr=std::uint16_t(h);c.words_n=((h>>16)&15u)+1u;
    for(std::uint32_t i=0;i<c.words_n;i++)w[i]=be32(p+5+4*i);c.words=w;}
   else c.addr=std::uint16_t(h);}  // RAW (its address still classes it in the counters)
  else if(n==5&&(p[0]==0x20||p[0]==0x28||p[0]==0x30||p[0]==0x38)){c.kind=K_XFI;c.value=be32(p+1);}
  else if(n>=3&&p[0]>=0x80&&p[0]<=0xbf){c.kind=K_DRAW;c.count=std::uint16_t((unsigned(p[1])<<8)|p[2]);c.verts={p+3,n-3};}
  else if(n==1&&p[0]==0x48)c.kind=K_INV;
  return c;
 }
 bool feed(const std::uint8_t* p,std::uint32_t n){if(failed)return false;
  std::uint32_t w[16];return feed_cmd(decode(p,n,w));
 }
 // Typed entries. XF words are host order, 1-16 of them; a draw's vertices are its FIFO vertex bytes.
 bool feed_bp(std::uint8_t reg,std::uint32_t v24){GxCmd c;c.kind=K_BP;c.op=0x61;c.reg=reg;c.value=v24&0xFFFFFFu;c.size=5;return feed_cmd(c);}
 bool feed_cp(std::uint8_t reg,std::uint32_t v){GxCmd c;c.kind=K_CP;c.op=0x08;c.reg=reg;c.value=v;c.size=6;return feed_cmd(c);}
 bool feed_xf(std::uint16_t addr,const std::uint32_t* words,std::uint32_t n){if(n==0||n>16){fail_at(__LINE__);return false;}
  GxCmd c;c.kind=K_XF;c.op=0x10;c.addr=addr;c.words=words;c.words_n=n;c.size=5u+4u*n;return feed_cmd(c);}
 bool feed_xf_indexed(std::uint8_t op,std::uint32_t word){GxCmd c;c.kind=K_XFI;c.op=op;c.value=word;c.size=5;return feed_cmd(c);}
 bool feed_invalidate_vtx(){GxCmd c;c.kind=K_INV;c.op=0x48;c.size=1;return feed_cmd(c);}
 // A top-level draw, sized as the stream splitter sizes one (that derives the format's layout quietly), then the
 // fast path and feed_cmd, as feed_stream runs it.
 bool feed_draw(std::uint8_t op,std::uint16_t count,std::span<const std::uint8_t> verts){
  (void)frontend.draw_vertex_size(op&7u);
  if(fast_draw(op,count,verts))return true;
  GxCmd c;c.kind=K_DRAW;c.op=op;c.count=count;c.verts=verts;c.size=3u+std::uint32_t(verts.size());return feed_cmd(c);}
 bool feed_call_dl(std::uint32_t addr,std::uint32_t len){const std::uint32_t address=addr&0x1fffffffu;
  if(census_on()){std::uint8_t b[9]={0x40};for(int i=0;i<4;i++){b[1+i]=std::uint8_t(addr>>(24-8*i));b[5+i]=std::uint8_t(len>>(24-8*i));}census_cmd(b,9,false);census.dl_calls++;}
  if(address<ram_size&&len<=ram_size-address){bump(stream_dl_calls);call_display_list(address,len);}return !failed;}
 // What a batch's header reads of the vertex format is what the vertex carries: the VCD, and the NBT flags of VAT A. Scales, component formats and
 // counts are per draw: every deferred draw records the VAT it was written in and is walked by it. Budokai 1 rewrites VAT A before nearly every
 // mesh, with only the scales changing, and those writes were 85% of what ended its batches. SAGAS_VAT_KEEP=0: every write ends the batch.
 bool vat_keeps_batch(const GxCmd& c)const{
  static const bool on=!(std::getenv("SAGAS_VAT_KEEP")&&std::getenv("SAGAS_VAT_KEEP")[0]=='0');
  if(!on||c.kind!=K_CP||c.reg<0x70||c.reg>=0xA0)return false;
  return c.reg>=0x80||(sh_cp_valid[c.reg]&&((sh_cp[c.reg]^c.value)&0x80000200u)==0u);
 }
 bool feed_cmd(const GxCmd& c){if(failed)return false;
  const std::uint32_t n=c.size;const std::uint8_t op=c.op;const bool draw=c.kind==K_DRAW;
  // A write that repeats a pure state register's current value changes nothing:
  // skip it before it ends the open batch or goes through the frontend (the hardware
  // state is the same either way). Trigger registers always run.
  if(n&&redundant_cmd(c)){
   if(op==0x61)bump(redundant_bp);else if(op==0x08)bump(redundant_cp);else bump(redundant_xf);
   static const bool skip=!(std::getenv("SAGAS_SKIP_REDUNDANT")&&std::string(std::getenv("SAGAS_SKIP_REDUNDANT"))=="0");
   if(skip&&!(op==0x61&&bp_trigger(c.reg))){if(census_on())census_gx(c,true);bump(bytes,std::uint64_t(n));return true;}
  }
  if(n&&census_on())census_gx(c,false);
  const bool neutral=c.kind==K_BP&&(c.reg==0x0F||c.reg==0xFE);
  const bool cp_array=c.kind==K_CP&&c.reg>=0xA0&&c.reg<0xC0;
  const bool cp_vat=vat_keeps_batch(c);  // (against the value it replaces: before shadow_cmd)
  if(n&&pending_native&&!neutral&&!draw&&!cp_array&&!cp_vat){if(op==0x61)bump(batch_ends_bp);else if(op==0x08)bump(batch_ends_cp);else if(op==0x10){bump(batch_ends_xf);const unsigned a=c.addr;bump(batch_ends_xf_class[a<0x78?0:a<0x400?1:a<0x500?2:a<0x600?3:a<0x1000?4:5]);}else bump(batch_ends_other);}
  shadow_cmd(c);if(draw)bump(fifo_draw_commands);bump(bytes,std::uint64_t(n));
  // (tokens and draw done do not end them either: no plan reads their registers, and headers hold no vertex memory)
  // EFB copies end the cached states. Texture / TLUT loads and invalidates do not (the game issues one before nearly
  // every draw): headers keep their textures deferred, so each batch still captures and checks its texels, and the
  // key carries the bound palettes' bytes.
  if(plan_cache_used&&c.kind==K_BP&&c.reg==0x52){if(plan_cache_why_on())why_clears[0]++;plan_cache_clear();}
  if(n)bump(opcode_counts[op==0?0:op==0x08?1:op==0x10?2:(op>=0x20&&op<=0x38)?3:op==0x40?4:op==0x61?5:(op>=0x80&&op<=0xbf)?6:7]);
  // Draw done (BP 0x45) and PE tokens (0x47/0x48) let the game reuse vertex
  // memory. Deferred decodes still read it, so finish them before the host
  // acknowledges the sync.
  if(c.kind==K_BP&&(c.reg==0x45||c.reg==0x47||c.reg==0x48)){
   // NIMBUS_TOKEN_STATS=1: per-second time the GX thread spends at syncs in flush_native vs wait_decoded (the CPU thread
   // waits on these tokens; diagnostic only, no effect on output)
   static const bool tstats=NIMBUS_DEVENV("NIMBUS_TOKEN_STATS")!=nullptr;
   const auto t0=tstats?std::chrono::steady_clock::now():std::chrono::steady_clock::time_point{};
   if(!flush_native())return false;
   const auto t1=tstats?std::chrono::steady_clock::now():t0;
   std::size_t s_dq=0,s_pend=0,s_gq=0;  // queue depths when the wait starts
   if(tstats){s_dq=std::size_t(dec_ring.published()-dec_ring.tail());s_pend=decode_pending.load();s_gq=std::size_t(gpu_ring.published()-gpu_ring.tail());}
   // Guest arrays are only read up to the decode worker; textures are owned.
   if(!wait_decoded(true))return false;
   dl_graveyard.clear();dl_graveyard_bytes=0;  // the decodes that could read retired list bytes are done
   if(tstats){
    static std::uint64_t n_sync=0,flush_ns=0,wait_ns=0,dq_sum=0,gq_sum=0,pend_sum=0;static auto last=std::chrono::steady_clock::now();
    const auto t2=std::chrono::steady_clock::now();n_sync++;
    dq_sum+=s_dq;pend_sum+=s_pend;gq_sum+=s_gq;
    flush_ns+=std::chrono::duration_cast<std::chrono::nanoseconds>(t1-t0).count();wait_ns+=std::chrono::duration_cast<std::chrono::nanoseconds>(t2-t1).count();
    if(t2-last>=std::chrono::seconds(1)){const double pb=push_block_ns.exchange(0)/1e6;
     // the whole wait chain (S1 must remove waits, not move them): GX thread blocked in push() (decode queue full or
     // run-ahead cap), GX thread idle (no input), CPU thread waiting for ring space; the CPU thread's token waits are
     // the host's gpuwait
     const double gpb=gx_push_block_ns.exchange(0)/1e6,rf=ring_full_ns.exchange(0)/1e6;const std::uint64_t rfn=ring_full_waits.exchange(0);
     static std::uint64_t gx_idle_last=0;const std::uint64_t gi=gx_idle_ns.sample();const double gxi=(gi-gx_idle_last)/1e6;gx_idle_last=gi;
     const double gh=gx_help_ns.exchange(0)/1e6;  // S1c: part of decode_wait the GX thread spent decoding
     const double win=std::chrono::duration<double>(t2-last).count();
     std::fprintf(stderr,"[tokstat] syncs=%llu flush=%.1fms decode_wait=%.1fms gx_help=%.1fms push_block=%.1fms gx_push_block=%.1fms gx_idle=%.1fms ring_full=%llu/%.1fms window=%.2fs at_wait_start: decodeq=%.1f pending=%.1f gpuq=%.1f\n",(unsigned long long)n_sync,flush_ns/1e6,wait_ns/1e6,gh,pb,gpb,gxi,(unsigned long long)rfn,rf,win,n_sync?double(dq_sum)/n_sync:0.,n_sync?double(pend_sum)/n_sync:0.,n_sync?double(gq_sum)/n_sync:0.);n_sync=flush_ns=wait_ns=dq_sum=gq_sum=pend_sum=0;last=t2;}
   }
   const std::uint32_t value=c.value;
   if(c.reg==0x45){if((value&0xff)==0x02&&finish_cb)finish_cb(sync_user);}
   else{tokens_signaled++;last_token=value&0xffffu;if(token_cb)token_cb(sync_user,value&0xffffu,c.reg==0x48,cmd_end_offset);}
  }
  // Vertex array pointers change before nearly every mesh. Deferred draws
  // record their own array bindings, so the open batch stays open and the
  // write skips the packet pipeline.
  if(cp_array&&frontend.set_cp_array_register(c.reg,c.value)){
   if(fast_armed){const unsigned a=c.reg&15u;const auto& arr=frontend.state().cp.array[a];fast_geometry.arrays[a]={};
    if(arr.has_base&&arr.has_stride){const std::uint32_t offset=arr.base&0x1fffffffu;if(offset<ram_size)fast_geometry.arrays[a]={ram+offset,ram_size-offset,arr.stride};}
    fast_geometry.arrays_stamp=++array_stamp;}
   return true;
  }
  if(cp_vat){ar::RenderStatePacket st{};bool has=false;
   if(frontend.load_cp_value(c.reg,c.value,&st,&has)){if(has)sink.apply_direct_state(st);return !failed;}}
  // the command decides it: worked out once for the three uses below
  const bool mtx_only=c.kind==K_XF?mtx_inside(c.addr,c.words_n):c.kind==K_XFI?(op!=0x38&&mtx_inside(c.value&0xfffu,((c.value>>12)&0xfu)+1u)):c.kind==K_RAW?matrix_only(c.raw,n):false;
  if(n&&!neutral&&!draw&&!flush_native(mtx_only))return false;
  if(rebatch_clean&&n&&!neutral&&!draw&&!mtx_only){rebatch_clean=false;
   const unsigned k=op==0x61?0:op==0x08?1:op==0x10?(c.addr<0x1000?2:3):(op>=0x20&&op<=0x38)?4:5;bump(rebatch_dirty[k]);
   if(op==0x61)bump(rebatch_dirty_bp[c.reg]);else if(op==0x08)bump(rebatch_dirty_cp[c.reg]);}
  static const bool direct=!(std::getenv("SAGAS_NATIVE_GEOMETRY")&&std::string(std::getenv("SAGAS_NATIVE_GEOMETRY"))=="0");
  if(direct&&draw){
   const std::uint16_t count=c.count;const std::span<const std::uint8_t> v=c.verts;const std::uint8_t fmt=op&7u;
   static const bool fast=!(std::getenv("SAGAS_FAST_APPEND")&&std::string(std::getenv("SAGAS_FAST_APPEND"))=="0");
   if(fast&&!pending_native&&held){
    const bool same=held_vtx_fmt==fmt&&frontend.state().cp.pn_matrix==held_pn;
    bump(rebatch_try[same?3:held_vtx_fmt!=fmt?1:2]);
    if(same&&palette_on()&&!ip_active&&palette_append(op,count,v)){bump(rebatched);bump(fast_appends);bump(native_direct_draws);bump(native_direct_bytes,std::uint64_t(n));batch_vtx_fmt=fmt;return !failed;}
    std::optional<s::PreparedDraw> copy;if(same)copy=held->header_copy(pool_of(*this));
    if(!push_held())return false;
    if(copy){
     pending_native.emplace(std::move(*copy));
     ar::ConsumedDraw& scratch=matrix_scratch;frontend.snapshot_matrices(scratch);
     auto& plan=pending_native->plan();gc::load_matrix_constants(plan.constants,scratch);gc::load_texgen_matrices(plan.constants,plan.pipeline.shader,scratch,nullptr);
     arm_fast(held_pn);
     if(fast_append(op,count,v)){bump(rebatched);bump(fast_appends);bump(native_direct_draws);bump(native_direct_bytes,std::uint64_t(n));batch_vtx_fmt=fmt;return !failed;}
     pending_native.reset();fast_armed=false;
    }
   }
   if(fast&&!pending_native&&rebatch){bump(rebatch_try[rebatch_clean?(rebatch_vtx_fmt!=fmt?1:frontend.state().cp.pn_matrix!=rebatch_pn?2:3):0]);}
   if(fast&&!pending_native&&rebatch&&rebatch_clean&&rebatch_vtx_fmt==fmt&&frontend.state().cp.pn_matrix==rebatch_pn){
    pending_native.emplace(std::move(*rebatch));rebatch.reset();rebatch_clean=false;
    ar::ConsumedDraw& scratch=matrix_scratch;frontend.snapshot_matrices(scratch);
    auto& plan=pending_native->plan();gc::load_matrix_constants(plan.constants,scratch);gc::load_texgen_matrices(plan.constants,plan.pipeline.shader,scratch,nullptr);
    arm_fast(rebatch_pn);
    if(fast_append(op,count,v)){bump(rebatched);bump(fast_appends);bump(native_direct_draws);bump(native_direct_bytes,std::uint64_t(n));batch_vtx_fmt=fmt;return !failed;}
    pending_native.reset();fast_armed=false;
   }
   if(fast&&fast_append(op,count,v)){bump(fast_appends);bump(native_direct_draws);bump(native_direct_bytes,std::uint64_t(n));return !failed;}
   if(fast&&plan_cache_on()){const int r=plan_cache_draw(op,count,v);if(r>=0)return r!=0;}
   opened_by_full=false;int r=full_direct_draw(op,count,v);
   if(plan_key_ready){if(r==1&&!failed)plan_cache_remember();else plan_key_ready=false;}
   if(r>=0)return r!=0;
  }
  fast_armed=false;
  static const bool xf_direct=!(std::getenv("SAGAS_XF_DIRECT")&&std::getenv("SAGAS_XF_DIRECT")[0]=='0');
  if(xf_direct&&mtx_only){  // matrix loads skip the packet path
   const bool done=c.kind==K_XF?frontend.load_xf_words_direct(c.addr,c.words_n,c.words):c.kind==K_XFI?frontend.load_xf_indexed_direct(op,c.value):frontend.load_xf_direct(c.raw,n);
   if(done)return !failed;}
  // BP-DIRECT: pure-state BP writes (not triggers, textures, EFB-copy setup, genMode or the mask) skip the trace event /
  // render packet round trip; the register goes to the frontend state and the sink's GxCoreState directly.
  // SAGAS_BP_DIRECT=0 = every BP write through the frontend.
  static const bool bp_direct=!(std::getenv("SAGAS_BP_DIRECT")&&std::getenv("SAGAS_BP_DIRECT")[0]=='0');
  if(bp_direct&&c.kind==K_BP&&c.reg==0xFE){std::uint32_t mask=0;  // the write mask: stored for the next BP write
   if(frontend.load_bp_mask_value(c.value,&mask)){sink.apply_direct_state({.kind=ar::RenderStateKind::BpReg,.index=0xFE,.value=mask});return !failed;}}
  if(bp_direct&&c.kind==K_BP&&!bp_trigger(c.reg)){std::uint32_t value=0;
   if(frontend.load_bp_value(c.reg,c.value,&value)){sink.apply_direct_state({.kind=ar::RenderStateKind::BpReg,.index=c.reg,.value=value});return !failed;}}
  // CP-DIRECT: matrix index / VCD / VAT writes likewise (the array registers were handled above). SAGAS_CP_DIRECT=0 = off.
  static const bool cp_direct=!(std::getenv("SAGAS_CP_DIRECT")&&std::getenv("SAGAS_CP_DIRECT")[0]=='0');
  if(cp_direct&&c.kind==K_CP){ar::RenderStatePacket st{};bool has=false;
   if(frontend.load_cp_value(c.reg,c.value,&st,&has)){if(has)sink.apply_direct_state(st);return !failed;}}
  if(packet_stats_on())packet_note_gx(c);
  bool ok=false;
  switch(c.kind){
  case K_BP:ok=frontend.apply_bp(c.reg,c.value,&sink);break;
  case K_CP:ok=frontend.apply_cp(c.reg,c.value,&sink);break;
  case K_XF:ok=frontend.apply_xf(c.addr,c.words_n,c.words,&sink);break;
  case K_XFI:ok=frontend.apply_xf_indexed(op,c.value,&sink);break;
  case K_DRAW:ok=frontend.apply_draw(op,c.count,c.verts,&sink);break;
  case K_INV:ok=frontend.apply_invalidate_vtx(&sink);break;
  default:ok=frontend.write_and_flush({c.raw,n},&sink);break;
  }
  if(!ok){
   if(dl_depth>0){dl_fail_pending=true;dl_fail_op=frontend.last_error_opcode();dl_fail_why=frontend.last_error();return false;}  // a list the game is rewriting: dropped by its caller
   std::fprintf(stderr,"SAGAS GX frontend: %s opcode=%u\n",frontend.last_error()?frontend.last_error():"sink rejection",frontend.last_error_opcode());fail_at(319);wake_all_queues();return false;}return !failed;}
 ~Live(){
  aurora::gfx::gxcore::set_guest_ram(nullptr,nullptr);
  // 2.2 MENU: the host is closing. The render loop decides within a second whether a session-end notice is due; if so the close waits here for OK, the
  // window closing (AURORA_EXIT) or a render failure. Android ending the app (onDestroy, killProcess) or the system killing :game ends it as before.
  {std::unique_lock l(end_m);end_phase=1;end_cv.notify_all();end_cv.wait_for(l,std::chrono::seconds(1),[&]{return end_phase!=1||failed.load();});
   if(end_phase==2)end_cv.wait(l,[&]{return end_phase==3||failed.load();});}
  loading_cancel=true;loading_cv.notify_all();gx_detach();if(conv)std::free(conv);stream_stop=true;gx_wake.fetch_add(1);nimbus_host_wake32(reinterpret_cast<std::uint32_t*>(&gx_wake));if(stream_thread.joinable())stream_thread.join();decode_stop=true;wake_all_queues();if(decoder.joinable())decoder.join();pd_shutdown();if(set_publisher)set_publisher(nullptr,nullptr);if(module)dlclose(module);planner->close();closing=true;wake_all_queues();if(gpu.joinable())gpu.join();}
};
}
extern "C" void sagas_gx_set_movie_pack(void* g,const char* dir){if(dir&&*dir)static_cast<Live*>(g)->movies.load_pack(dir);}  // HD movie pack folder (one-file builds unpack it)
extern "C" void sagas_gx_movie_frame(void* g,const char* name,int frame){NIMBUS_PS2_MOVIE_CALL(static_cast<Live*>(g),0,name,frame) static_cast<Live*>(g)->movies.set_frame(name,frame);}  // host: the game shows this movie frame (NULL: none); 2.4: a PS2 host's call waits for its picture (ps2_graphics_hooks.hpp)
extern "C" void sagas_gx_movie_prepare(void* g,const char* name){NIMBUS_PS2_MOVIE_CALL(static_cast<Live*>(g),1,name,0) static_cast<Live*>(g)->movies.prepare(name);}  // 2.2 MOVIE: host: the game opened this movie (decoding starts before its frame 0; optional)
extern "C" __attribute__((visibility("default"))) void nimbus_psp_graphics_movie(void* opaque,unsigned long long frame_seq,const char* name,int frame,uint32_t buffer_addr){if(!opaque)return;(void)frame_seq;(void)buffer_addr;static_cast<Live*>(opaque)->movies.set_frame(name,frame);}  // 2.2 MOVIE: the PSP host's movie call (nimbushost_psp_gfx.c; never exported before, so Ridge Racer 2's HD movies never showed)
extern "C" void sagas_gx_set_texture_pack(void* g,const char* dir){(void)g;aurora::gfx::gxcore::set_texture_pack_root(dir?dir:"");}
extern "C" void sagas_gx_host_stats(void* g,const SagasHostStats* st){auto* l=static_cast<Live*>(g);l->host_stats.publish(*st);if(st){l->host_cpu_busy=st->cpu_busy;l->host_gpu_wait=st->gpu_wait;}}
extern "C" void sagas_gx_netplay_stats(void* g,const NpStats* st){static_cast<Live*>(g)->np_stats.publish(*st);}   // Nimbus Netplay (NpStats v1), once a second from the CPU thread
extern "C" void sagas_gx_graphics_attach_ram(void* g,const void* ram,unsigned size){auto* l=static_cast<Live*>(g);l->ram=static_cast<const std::uint8_t*>(ram);l->ram_size=size;}
// Direct GX P3: the host's guest RAM write tracking (draw_api.h); with it the GPU decode reads arrays and display
// list streams in a GPU copy of guest RAM instead of copying them per batch (gxcore gpu_mirror_*).
extern "C" void sagas_gx_ram_tracker(void* g,const NimbusRamTracker* t){auto* l=static_cast<Live*>(g);if(!t||!l->ram)return;
 gc::RamTrackerFns f;f.user=t->user;f.arm=t->arm;f.dirty=t->dirty;gc::gpu_mirror_attach(l->ram,l->ram_size,f);}
extern "C" void sagas_gx_loading_progress(void* g,const char* label,double fraction){static_cast<Live*>(g)->set_loading(label,fraction);}
extern "C" int sagas_gx_loading_wait(void* g){return static_cast<Live*>(g)->wait_loading()?1:0;}
#ifdef __ANDROID__
// First-open watchdog: sample compiler progress, not loading-screen frames.
extern "C" __attribute__((visibility("default"))) uint64_t sagas_gx_first_open_count(){return nimbus::pipes::before_total();}
extern "C" __attribute__((visibility("default"))) const char* sagas_gx_first_open_profile(){return first_open_profile;}
extern "C" __attribute__((visibility("default"))) int sagas_gx_first_open_commit(uint64_t count){return finish_profile&&count&&finish_profile(count);}
extern "C" __attribute__((visibility("default"))) uint64_t sagas_gx_first_open_gs_count(){return nimbus::pipes::before_front(nimbus::pipes::kGs);}
#endif
// AOT first launch: 1 = the first-open initialisation is due for this shader-cache folder (no marker, or it was written by another
// renderer / Dawn build); 0 = the caches there were filled by this build. No session is needed; the launchers call it at start.
extern "C" __attribute__((visibility("default"))) int sagas_gx_precompile_due(const char* shader_cache_dir){
#if !EOP_NIMBUS_PROFILES
 (void)shader_cache_dir;
 return 0;
#else
 if(!shader_cache_dir||!*shader_cache_dir)return 1;
 const auto marker=Live::marker_read(shader_cache_dir);
#ifdef __ANDROID__
 if(Live::marker_field(marker,"device_profiles")!="1")return 1;
#endif
 return Live::marker_field(marker,"boot_set")==NIMBUS_BOOT_SET_FINGERPRINT && Live::marker_field(marker,"NPHG00087")==NIMBUS_BLEACH_BOOT_FINGERPRINT && Live::marker_field(marker,"SLPS25499")==NIMBUS_YYH_BOOT_FINGERPRINT?0:1;
#endif
}
extern "C" void* sagas_gx_graphics_open(const void* ram,unsigned size,const char* output,const char* backend){try{return new Live(static_cast<const std::uint8_t*>(ram),size,output,backend);}catch(const std::exception& e){std::fprintf(stderr,"GX graphics open: %s\n",e.what());return nullptr;}}
extern "C" int sagas_gx_graphics_feed(void* opaque,const void* bytes,unsigned size){try{return static_cast<Live*>(opaque)->feed(static_cast<const std::uint8_t*>(bytes),size);}catch(...){return 0;}}
extern "C" void sagas_gx_graphics_close(void* opaque){delete static_cast<Live*>(opaque);}

extern "C" int sagas_gx_graphics_present(void* opaque,unsigned address){return static_cast<Live*>(opaque)->present(address);}

// Native GX stream entry points. write/present are called on the game CPU
// thread in program order; sync callbacks fire on the GX thread once the
// renderer has consumed the draw-done/token command.
extern "C" void sagas_gx_stream_write(void* opaque,const void* bytes,unsigned size){static_cast<Live*>(opaque)->stream_write(static_cast<const std::uint8_t*>(bytes),size);}
// Direct GX ABI v2 (draw_api.h).
extern "C" __attribute__((visibility("default"))) const NimbusGxApi* nimbus_gx_api(uint32_t version){
 static const NimbusGxApi api={NIMBUS_GX_API_VERSION,sizeof(NimbusGxApi),
  [](void* g)->NimbusGxStream*{return static_cast<Live*>(g)->gx_attach();},
  [](void* g){static_cast<Live*>(g)->gx_detach();},
  [](NimbusGxStream* s){static_cast<Live*>(s->renderer)->gx_publish();},
  [](NimbusGxStream* s,NimbusGxTap tap,void* user){auto* l=static_cast<Live*>(s->renderer);l->gxs_tap=tap;l->gxs_tap_user=user;},
  [](NimbusGxStream* s){ngx_invalidate(s);}};
 return version==NIMBUS_GX_API_VERSION?&api:nullptr;}
extern "C" __attribute__((visibility("default"))) int nimbus_agb_graphics_scene(void* opaque,const NimbusAgbGraphicsSnapshot* snapshot,NimbusAgbTileResolver resolver,void* user){
 if(!opaque||!snapshot)return 0;
 try{auto* l=static_cast<Live*>(opaque);if(!l->agb_capture_cache)l->agb_capture_cache=std::make_unique<s::AgbSceneCaptureCache>();l->agb_capture_cache->tier(l->agb_tier.load(std::memory_order_relaxed));return l->stream_agb_scene(s::agb_capture_scene(*snapshot,resolver,user,l->agb_capture_cache.get()))?1:0;}catch(...){return 0;}
}
// Same, with the host's memory epoch (its VRAM/palette/OAM page versions): spans of one frame with an unchanged epoch share one
// captured memory block instead of copying 100 KB each (raster-effect frames submit one span per scanline).
extern "C" __attribute__((visibility("default"))) int nimbus_agb_graphics_scene2(void* opaque,const NimbusAgbGraphicsSnapshot* snapshot,uint64_t memory_epoch,NimbusAgbTileResolver resolver,void* user){
 if(!opaque||!snapshot)return 0;
 try{auto* l=static_cast<Live*>(opaque);if(!l->agb_capture_cache)l->agb_capture_cache=std::make_unique<s::AgbSceneCaptureCache>();l->agb_capture_cache->tier(l->agb_tier.load(std::memory_order_relaxed));const auto t0=std::chrono::steady_clock::now();auto scene=s::agb_capture_scene(*snapshot,resolver,user,l->agb_capture_cache.get(),memory_epoch);l->agb_capture_ns.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-t0).count()),std::memory_order_relaxed);l->agb_capture_spans.fetch_add(1,std::memory_order_relaxed);return l->stream_agb_scene(std::move(scene))?1:0;}catch(...){return 0;}
}
// Same, plus the VRAM+palette epoch: background materials resolved under it are reused while only OAM/registers change.
extern "C" __attribute__((visibility("default"))) int nimbus_agb_graphics_scene3(void* opaque,const NimbusAgbGraphicsSnapshot* snapshot,uint64_t memory_epoch,const uint64_t* page_versions,NimbusAgbTileResolver resolver,void* user){
 if(!opaque||!snapshot)return 0;
 try{auto* l=static_cast<Live*>(opaque);return l->stream_agb_raw(snapshot,memory_epoch,page_versions,resolver,user)?1:0;}catch(...){return 0;}
}
// 2.2 LOCALPLAY: scene3 for one console of a GBA LOCAL SHARED-SCREEN VS session (console 0 = the first, 1 = the second): both pictures are shown side by side.
extern "C" __attribute__((visibility("default"))) int nimbus_agb_graphics_scene4(void* opaque,unsigned console,const NimbusAgbGraphicsSnapshot* snapshot,uint64_t memory_epoch,const uint64_t* page_versions,NimbusAgbTileResolver resolver,void* user){
 if(!opaque||!snapshot||console>1)return 0;
 try{auto* l=static_cast<Live*>(opaque);return l->stream_agb_raw(snapshot,memory_epoch,page_versions,resolver,user,console)?1:0;}catch(...){return 0;}
}
extern "C" void sagas_gx_stream_reset(void* opaque){static_cast<Live*>(opaque)->stream_reset();}
extern "C" void sagas_gx_stream_present(void* opaque,unsigned address){static_cast<Live*>(opaque)->stream_present(address);}
extern "C" void sagas_gx_stream_set_sync(void* opaque,SagasGxTokenCallback token,SagasGxFinishCallback finish,void* user){auto& l=*static_cast<Live*>(opaque);l.token_cb=token;l.finish_cb=finish;l.sync_user=user;}

extern "C" int sagas_gx_graphics_native_list(void* opaque,unsigned address,const void* bytes,unsigned size){try{return static_cast<Live*>(opaque)->native_list(address,{static_cast<const std::uint8_t*>(bytes),size});}catch(...){return -1;}}

// Host runtime metrics are sampled separately from GX presentations. A 30 FPS
// scene can be full speed even when VI/presentation runs at 60 Hz.
extern "C" void sagas_gx_graphics_metrics(void* opaque,double fps,double vps,double speed){
 auto& l=*static_cast<Live*>(opaque);
 if(std::isfinite(fps)&&fps>=0)l.game_fps=fps;
 if(std::isfinite(vps)&&vps>=0)l.game_vps=vps;
 if(std::isfinite(speed)&&speed>=0)l.game_speed=speed;
}

extern "C" void sagas_gx_graphics_set_input(void* opaque,SagasLiveInput callback){static_cast<Live*>(opaque)->input_callback=callback;}
extern "C" __attribute__((visibility("default"))) void sagas_gx_pad_rumble(void* opaque,int port,unsigned cmd){
 if(!opaque||port<0||port>3)return;
 auto* l=static_cast<Live*>(opaque);
 const std::uint32_t c=cmd<=2u?std::uint32_t(cmd):0u;
 l->gc_rumble_want[port].store(c,std::memory_order_relaxed);
 if(c==1u)l->gc_rumble_pulse[port].store(true,std::memory_order_release);
}
extern "C" void sagas_gx_graphics_content_aspect(void* opaque,unsigned width,unsigned height){
 if(!opaque)return;float aspect=width&&height?float(width)/float(height):0.f;
 if(aspect!=0.f&&(aspect<0.25f||aspect>4.f))return;
 static_cast<Live*>(opaque)->menu.content_aspect.store(aspect,std::memory_order_relaxed);
}
extern "C" void sagas_gx_graphics_frame_count(void* opaque,unsigned long long count){static_cast<Live*>(opaque)->core_frame_count=count;}

extern "C" void sagas_gx_graphics_max_speed(void* opaque,double speed){if(std::isfinite(speed)&&speed>=0)static_cast<Live*>(opaque)->max_speed=speed;}
extern "C" void sagas_gx_graphics_target_fps(void* opaque,double fps){
 if(!opaque||!std::isfinite(fps)||(fps!=0.0&&(fps<15.0||fps>240.0)))return;
 auto& m=static_cast<Live*>(opaque)->menu;
 m.host_target_fps.store(fps,std::memory_order_relaxed);
 m.apply_frame_rate();
}
// Save states: wait for the GX stream to drain, then serialize the GPU state
// as a command stream (returns its size; copies when cap is large enough).
extern "C" void sagas_gx_stream_sync(void* opaque){static_cast<Live*>(opaque)->stream_sync();}
// GXPeekZ for hosts (0.1.3): the latest depth snapshot at EFB (x, y); each call arms the next snapshot.
extern "C" int sagas_gx_efb_peek_z(void* opaque,unsigned x,unsigned y,unsigned* z){
 (void)opaque;namespace dp=aurora::gfx::depth_peek;
 if(!z||!dp::available())return 0;
 dp::request_snapshot();
 std::uint32_t v=0;if(!dp::read_latest(static_cast<std::uint16_t>(x),static_cast<std::uint16_t>(y),v))return 0;
 *z=v;return 1;}
// 1 once the window was closed or the renderer stopped, so the host can shut down cleanly (card, profile)
extern "C" int sagas_gx_graphics_closed(void* opaque){return static_cast<Live*>(opaque)->failed.load()?1:0;}
extern "C" unsigned long sagas_gx_state_save(void* opaque,void* out,unsigned long cap){
 auto bytes=static_cast<Live*>(opaque)->state_stream();if(out&&cap>=bytes.size())std::memcpy(out,bytes.data(),bytes.size());return bytes.size();}
extern "C" void sagas_gx_graphics_set_hotkey(void* opaque,SagasHotkeyCallback callback,void* user){auto& l=*static_cast<Live*>(opaque);l.hotkey_user=user;l.hotkey_cb=callback;}
extern "C" SagasControls* sagas_gx_graphics_controls(void* opaque){return &static_cast<Live*>(opaque)->controls;}
//  the size of the controls block this renderer owns, so a host reads a field only when the block reaches it
// (look_abi / look / chase_cam at 560..571 need 576). An older renderer has no such export: the host must then read nothing past 560.
extern "C" unsigned sagas_gx_graphics_controls_size(void){return unsigned(sizeof(SagasControls));}
// --- Audio output. The host pushes the AI DMA blocks (what the DSP plays) and
// decoded DTK disc audio here; SDL resamples to the device. Big-endian s16
// stereo stored right channel first (GameCube AI order). Blocks are dropped
// while more than ~150 ms is queued (fast-forward / uncapped runs).
#include <SDL3/SDL_audio.h>
#include <SDL3/SDL_init.h>
namespace {
struct AudioOut{
 std::mutex m;SDL_AudioStream* stream[2]{};unsigned rate[2]{};bool failed=false;
 bool bg=false;unsigned fade_pos[2]{},fade_len[2]{};   // 2.2 MENU (pause and resume rules 1 and 3): in the background; the fade-in after a return
 std::vector<std::int16_t> pcm;  // conversion buffer, guarded by m
 float ratio[2]{1.f,1.f};        // sagas_gx_audio_ratio
 std::chrono::steady_clock::time_point retry_at[2]{};   // a device that would not open again after a return: tried again once a second (the first open failing still ends audio)
 SDL_AudioStream* get(int ch,unsigned hz){
  if(failed||bg)return nullptr;   // in the background no device is opened (see background())
  if(stream[ch]&&rate[ch]==hz)return stream[ch];
  if(!stream[ch]&&rate[ch]&&std::chrono::steady_clock::now()<retry_at[ch])return nullptr;
  if(!SDL_WasInit(SDL_INIT_AUDIO)&&!SDL_InitSubSystem(SDL_INIT_AUDIO)){std::fprintf(stderr,"SAGAS audio: %s\n",SDL_GetError());failed=true;return nullptr;}
  if(stream[ch]){SDL_DestroyAudioStream(stream[ch]);stream[ch]=nullptr;}
  const SDL_AudioSpec spec{SDL_AUDIO_S16LE,2,int(hz)};
  stream[ch]=SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK,&spec,nullptr,nullptr);
  if(!stream[ch]){std::fprintf(stderr,"SAGAS audio: %s\n",SDL_GetError());if(rate[ch]&&rate[ch]==hz){retry_at[ch]=std::chrono::steady_clock::now()+std::chrono::seconds(1);return nullptr;}failed=true;return nullptr;}
  if(ratio[ch]!=1.f)SDL_SetAudioStreamFrequencyRatio(stream[ch],ratio[ch]);
  rate[ch]=hz;SDL_ResumeAudioStreamDevice(stream[ch]);return stream[ch];
 }
 // Background (2.2 MENU, pause and resume rule 1, d50 device slot): the sink's device streams are CLOSED. Pausing them was not enough: SDL3 pauses
 // only the logical device and keeps the physical one playing silence (SDL_audio.c, the paused logical device's memset), so the Android AAudio
 // stream stayed "started" and its thread kept waking while the game was away (RP5 d50: state:started, 1.6 % CPU). With the last logical device
 // closed SDL closes the physical device (SDL_CloseAudioDevice). Back in front, the first block opens the device again (get) with an empty queue
 // and the first 10 ms fade in from silence, so nothing old plays and there is no click.
 void background(bool on){std::lock_guard lock(m);if(on==bg)return;bg=on;
  for(int ch=0;ch<2;ch++){
   if(on){if(stream[ch]){SDL_DestroyAudioStream(stream[ch]);stream[ch]=nullptr;}}
   else{fade_pos[ch]=0;fade_len[ch]=rate[ch]/100u;retry_at[ch]={};}}}
};
AudioOut& audio_out(){static AudioOut a;return a;}
}
void sagas_audio_set_background(bool on){audio_out().background(on);}
// channel 0: AI DMA (DSP mix), 1: DTK stream. `be_rl`: frames of big-endian
// (right, left) s16 pairs; `volume` 0..255 per side (AI volume register).
// PSP audio pacing (2026-11-06): the host regulates on the sink's REAL queue instead of a wall-clock model (which both dropped blocks and starved the device).
extern "C" int sagas_gx_audio_queued_ms(int channel,unsigned rate){
 if(channel<0||channel>1||!rate)return -1;auto& a=audio_out();std::lock_guard lock(a.m);if(a.bg)return -1;SDL_AudioStream* s=a.get(channel,rate);if(!s)return -1;   // in the background: unknown (no device is open)
 const int q=SDL_GetAudioStreamQueued(s);return q<0?-1:int((long long)q*1000/(long long)(rate*4u));}
// A sound card never runs at exactly the game's speed. A host that watches the queue can play a channel a hair faster or slower (1 = as
// pushed, at most 2 % either way), so the queue neither runs dry nor grows. Returns 1 when the ratio was taken.
extern "C" int sagas_gx_audio_ratio(int channel,float ratio){
 if(channel<0||channel>1||!(ratio>=.98f&&ratio<=1.02f))return 0;auto& a=audio_out();std::lock_guard lock(a.m);
 if(a.ratio[channel]==ratio)return 1;a.ratio[channel]=ratio;
 return !a.stream[channel]||SDL_SetAudioStreamFrequencyRatio(a.stream[channel],ratio)?1:0;}
extern "C" void sagas_gx_audio_push(void* opaque,int channel,const unsigned char* be_rl,unsigned frames,unsigned rate,unsigned volume_l,unsigned volume_r){
 (void)opaque;if(!frames||channel<0||channel>1)return;
 static const bool off=std::getenv("SAGAS_AUDIO")&&std::string(std::getenv("SAGAS_AUDIO"))=="0";if(off)return;
 const int master=nimbus::sagas::g_audio_volume.load(std::memory_order_relaxed);volume_l=volume_l*unsigned(master)/100u;volume_r=volume_r*unsigned(master)/100u;
 auto& a=audio_out();std::lock_guard lock(a.m);
 if(a.bg)return;   // in the background nothing is queued (the hosts are paused; a block that still arrives is dropped)
 SDL_AudioStream* s=a.get(channel,rate);if(!s)return;
 if(SDL_GetAudioStreamQueued(s)>int(rate*4u*150u/1000u))return;
 auto& pcm=a.pcm;pcm.resize(std::size_t(frames)*2);
 unsigned& fp=a.fade_pos[channel];const unsigned fl=a.fade_len[channel];
 for(unsigned i=0;i<frames;i++){
  const std::int16_t r=std::int16_t((be_rl[4*i]<<8)|be_rl[4*i+1]),l=std::int16_t((be_rl[4*i+2]<<8)|be_rl[4*i+3]);
  int ol=int(l)*int(volume_l)/255,orr=int(r)*int(volume_r)/255;
  if(fp<fl){ol=int((long long)ol*fp/fl);orr=int((long long)orr*fp/fl);++fp;}   // the fade-in after a return from the background
  pcm[2*i]=std::int16_t(ol);pcm[2*i+1]=std::int16_t(orr);
 }
 SDL_PutAudioStreamData(s,pcm.data(),int(pcm.size()*2));
}

#if defined(__ANDROID__)
extern "C" __attribute__((visibility("default"))) void sagas_gx_android_surface_ready(int ready) {
  aurora::window::set_surface_ready(ready != 0);
}
#endif
#if defined(NIMBUS_PSP_GE) && NIMBUS_PSP_GE
// lane GECORE: PSP host entry points (psp_graphics.h, part 1); resolved with dlsym like nimbus_agb_graphics_scene3.
extern "C" __attribute__((visibility("default"))) int nimbus_psp_graphics_frame(void* opaque,const NimbusGeFrameRef* ref){
 if(!opaque||!ref||!ref->frame)return 0;
 try{return static_cast<Live*>(opaque)->stream_psp(ref)?1:0;}catch(...){return 0;}
}
extern "C" __attribute__((visibility("default"))) void nimbus_psp_graphics_set_texture_resolver(void* opaque,NimbusPspGfxTextureResolver fn,void* user){
 if(!opaque)return;auto* l=static_cast<Live*>(opaque);l->psp_resolver_user.store(user,std::memory_order_relaxed);l->psp_resolver.store(fn,std::memory_order_relaxed);
}
// lane HOST-GFX: picture grab and stats for the PSP host (output only). Arm BEFORE submitting the frame whose picture is wanted.
extern "C" __attribute__((visibility("default"))) void nimbus_psp_graphics_grab_arm(void* opaque){
 if(!opaque)return;auto& g=static_cast<Live*>(opaque)->psp_grab;std::lock_guard<std::mutex> lk(g.m);if(nimbus::gecore::ge_display_audit_enabled())std::fprintf(stderr,"[gecapture-arm] rendered %llu oldstate %d\n",(unsigned long long)g.rendered,g.state);g.arm_next();
}
extern "C" __attribute__((visibility("default"))) int nimbus_psp_graphics_grab_arm_field(void* opaque,uint64_t actual_field){
 if(!opaque)return 0;auto& g=static_cast<Live*>(opaque)->psp_grab;std::lock_guard<std::mutex> lk(g.m);
 const int oldstate=g.state;const bool accepted=g.arm_field(actual_field);
 if(nimbus::gecore::ge_display_audit_enabled())std::fprintf(stderr,"[gecapture-arm-field] expected %llu rendered %llu oldstate %d accepted %u\n",(unsigned long long)actual_field,(unsigned long long)g.rendered,oldstate,unsigned(accepted));
 return accepted?1:0;
}
extern "C" __attribute__((visibility("default"))) int nimbus_psp_graphics_grab_get(void* opaque,unsigned char* out,size_t cap,unsigned* w,unsigned* h,unsigned timeout_ms){
 if(!opaque)return 0;auto& g=static_cast<Live*>(opaque)->psp_grab;std::unique_lock<std::mutex> lk(g.m);
 if(nimbus::gecore::ge_display_audit_enabled())std::fprintf(stderr,"[gecapture-get-begin] rendered %llu state %d\n",(unsigned long long)g.rendered,g.state);
 g.cv.wait_for(lk,std::chrono::milliseconds(timeout_ms),[&]{return g.state>=2;});
 const bool ok=g.state==2&&g.rgba.size()<=cap;if(ok){std::memcpy(out,g.rgba.data(),g.rgba.size());if(w)*w=g.w;if(h)*h=g.h;}
 if(nimbus::gecore::ge_display_audit_enabled())std::fprintf(stderr,"[gecapture-get-end] rendered %llu state %d ok %u size %ux%u\n",(unsigned long long)g.rendered,g.state,unsigned(ok),g.w,g.h);
 if(g.state>=2)g.state=0;return ok?1:0;
}
// lane HOST-APPLY: the live PSP pad of this field (keyboard + gamepad + Android touch through the shared macro engine). Call exactly once per emulated
// field. out = 8 bytes laid out as NimbusPspPad. Returns 0 until the window input has been polled at least once (then *out is left untouched).
extern "C" __attribute__((visibility("default"))) int nimbus_psp_graphics_pad_field(void* opaque,void* out){
 if(!opaque||!out)return 0;auto* l=static_cast<Live*>(opaque);if(!l->psp_in_seen)return 0;
 std::lock_guard<std::mutex> lock(l->psp_in_mutex);const s::psp::Pad p=l->psp_engine().next_field();std::memcpy(out,&p,sizeof p);
 {static std::uint32_t last_in=0xFFFFFFFFu;if(s::input::input_log()&&p.buttons!=last_in){std::fprintf(stderr,"[input] psp pad bits 0x%04x\n",p.buttons);last_in=p.buttons;}}return 1;
}
// Typing on a real keyboard into a name field of the PSP (psp_typing.hpp). Call once per emulated field; `open`: such a field is open now. Returns how many
// UTF-16 code units were typed since the last call (8 = Backspace, 13 = Enter), at most `cap`; the rest waits. While a field is open the keyboard types
// and presses no PSP buttons, except that the arrow keys still move the PSP's own keyboard.
extern "C" __attribute__((visibility("default"))) int nimbus_psp_graphics_typing(void* opaque,int open,std::uint16_t* out,unsigned cap){
 return opaque?int(static_cast<Live*>(opaque)->psp_typing.exchange(open!=0,out,cap)):0;}
// 2.0 TOUCH (CAM's host hook, nimbushost_psp_gfx.h): the race metrics of the frame the host is about to hand over. Read only; never in a state or digest.
extern "C" __attribute__((visibility("default"))) void nimbus_psp_graphics_race(void* opaque,unsigned long long frame_seq,float kmh,int driving,float top_kmh,int flags){
 if(!opaque)return;auto* l=static_cast<Live*>(opaque);(void)frame_seq;
 l->psp_race_kmh.store(kmh,std::memory_order_relaxed);l->psp_race_top.store(top_kmh,std::memory_order_relaxed);l->psp_race_driving.store(driving?1:0,std::memory_order_relaxed);
 l->psp_race_flags.store(flags,std::memory_order_relaxed);
}
// 2.0 TOUCH (agreed with CAM, runtime/nimbus-cpu-psp/include/nimbus_psp_race_info.h layout): the versioned race values of the frame the host is about
// to hand over. The renderer copies min(size, its own size) bytes; a value is used only with its valid bit. Read only; never in a state or digest.
extern "C" __attribute__((visibility("default"))) void nimbus_psp_graphics_race_info(void* opaque,unsigned long long frame_seq,const void* info){
 if(!opaque||!info)return;auto* l=static_cast<Live*>(opaque);(void)frame_seq;s::touchhud::RaceInfo r{};std::uint32_t size=0;std::memcpy(&size,info,sizeof size);
 std::memcpy(&r,info,std::min<std::size_t>(size,sizeof r));if(r.size<16)return;r.size=sizeof r;
 std::lock_guard<std::mutex> g(l->psp_race_m);l->psp_race_info=r;
}
// Optional host/core text bridge. Host reports capability; only the menu owner
// reads SettingsStore and publishes the requested locale. No text/pack pointers cross.
extern "C" __attribute__((visibility("default"))) int nimbus_psp_graphics_text_language(void* opaque,int builtin_catalog_available){
 if(!opaque)return -1;auto* live=static_cast<Live*>(opaque);
 live->psp_builtin_catalog_available.store(builtin_catalog_available!=0,std::memory_order_release);
 if(!live->psp_text_language_initialized.load(std::memory_order_acquire))return -1;
 return live->psp_text_language_requested.load(std::memory_order_acquire);
}
// Fatal pack-load status is distinct from a user closing the window.
extern "C" __attribute__((visibility("default"))) int nimbus_psp_graphics_pack_failed(void* opaque){
 return opaque && static_cast<Live*>(opaque)->psp_pack_load_failed.load(std::memory_order_acquire) ? 1 : 0;
}
extern "C" __attribute__((visibility("default"))) int nimbus_psp_graphics_info(void* opaque,NimbusPspGfxStats* out,unsigned long long* rendered){
 if(!opaque)return 0;auto& g=static_cast<Live*>(opaque)->psp_grab;std::lock_guard<std::mutex> lk(g.m);if(out)*out=g.stats;if(rendered)*rendered=g.rendered;return 1;
}
#endif
#if defined(NIMBUS_PS2_GS) && NIMBUS_PS2_GS
// lane GS (1.8): PS2 host entry points (ps2_graphics.h, part 1); resolved with dlsym like nimbus_psp_graphics_frame.
extern "C" __attribute__((visibility("default"))) int nimbus_ps2_graphics_frame(void* opaque,const NimbusGsFrameRef* ref){
 if(!opaque||!ref||!ref->frame)return 0;
 try{return static_cast<Live*>(opaque)->stream_ps2(ref)?1:0;}catch(...){return 0;}
}
extern "C" __attribute__((visibility("default"))) void nimbus_ps2_graphics_set_texture_resolver(void* opaque,NimbusPs2GfxTextureResolver fn,void* user){
 if(!opaque)return;auto* l=static_cast<Live*>(opaque);l->ps2_resolver_user.store(user,std::memory_order_relaxed);l->ps2_resolver.store(fn,std::memory_order_relaxed);
}
extern "C" __attribute__((visibility("default"))) void nimbus_ps2_graphics_grab_arm(void* opaque){
 if(!opaque)return;auto& g=static_cast<Live*>(opaque)->ps2_grab;std::lock_guard<std::mutex> lk(g.m);g.state=1;
}
extern "C" __attribute__((visibility("default"))) int nimbus_ps2_graphics_grab_get(void* opaque,unsigned char* out,size_t cap,unsigned* w,unsigned* h,unsigned timeout_ms){
 if(!opaque)return 0;auto& g=static_cast<Live*>(opaque)->ps2_grab;std::unique_lock<std::mutex> lk(g.m);
 g.cv.wait_for(lk,std::chrono::milliseconds(timeout_ms),[&]{return g.state>=2;});
 const bool ok=g.state==2&&g.rgba.size()<=cap;if(ok){std::memcpy(out,g.rgba.data(),g.rgba.size());if(w)*w=g.w;if(h)*h=g.h;}
 if(g.state>=2)g.state=0;return ok?1:0;
}
extern "C" __attribute__((visibility("default"))) int nimbus_ps2_graphics_info(void* opaque,NimbusPs2GfxStats* out,unsigned long long* rendered){
 if(!opaque)return 0;auto& g=static_cast<Live*>(opaque)->ps2_grab;std::lock_guard<std::mutex> lk(g.m);if(out)*out=g.stats;if(rendered)*rendered=g.rendered;return 1;
}
// DualShock 2 motors (host-n6/nimbushost_ps2_gfx.h: CORE run 5): small = the high-frequency motor (0 / 0xFF), big = the low-frequency motor
// (0..255), port 0 / 1. The host's call only records what the game wants; the renderer thread applies it (ps2_rumble_tick in
// ps2_graphics_hooks.hpp, through the GameCube pad path's own rules: aurora::input::pad_motor_levels; off while the menu is open or the game is paused).
extern "C" __attribute__((visibility("default"))) void nimbus_ps2_pad_rumble(void* opaque,int port,unsigned small,unsigned big){
 if(!opaque||port<0||port>1)return;
 static_cast<Live*>(opaque)->ps2_rumble_want[port].store((big&0xffu)|((small?1u:0u)<<8),std::memory_order_relaxed);
}
#endif
