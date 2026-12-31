// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// PS2 GS path hooks for live_graphics.cpp (lane GS, Nimbus 1.8). Same scheme as psp_graphics_hooks.hpp: every hook is a macro
// appended to an EXISTING line of live_graphics.cpp next to its PSP twin, and the one include line of this header sits before the
// existing `#line` directive, so with NIMBUS_PS2_GS undefined (NIMBUS_ENABLE_PS2_GS=OFF, the default) the translation unit is
// the existing stream contract.
#if defined(NIMBUS_PS2_GS) && NIMBUS_PS2_GS
#include "ps2_graphics.hpp"
#include "../../include/nimbus/present_schedule.hpp"   // 2.4: scheduled present on Android
#include "psp_scale_menu.h"   // 2.4 post-harvest: the Bug-38 Mali adapter rule, shared with PSP (no copy)
namespace aurora::input { int pad_motor_levels(std::uint32_t player, std::uint32_t big, bool small_on, std::uint32_t strength_pct, bool force_device) noexcept; }   // aurora/lib/compat/pad/pad.cpp (declared here: input.hpp needs include paths this target does not have)
#define NIMBUS_PS2_JOB_ALT ,::nimbus::sagas::Ps2FrameJob
#define NIMBUS_PS2_MARKER_FIELD std::shared_ptr<::nimbus::sagas::Ps2Frame> ps2{};
#define NIMBUS_PS2_LIVE_MEMBERS \
  ::nimbus::sagas::Ps2Graphics ps2_graphics; ::nimbus::sagas::Ps2Grab ps2_grab; bool ps2_active = false; \
  /* DualShock 2 motors (nimbus_ps2_pad_rumble): what the game wants per port (big 0..255 | small << 8), written by the host thread, and what was \
     last sent. ps2_rumble_tick (renderer thread, every present and every idle turn) sends a change through the GameCube pad path's own rules \
     (aurora::input::pad_motor_levels beside PADControlMotor). While the in-game menu is open or the game is paused the motors are off, and \
     come back with the game. */ \
  std::atomic<std::uint32_t> ps2_rumble_want[2]{}; std::uint32_t ps2_rumble_sent[2] = {0, 0}; std::uint32_t ps2_rumble_strength[2] = {100, 100}; bool ps2_rumble_dev[2] = {false, false}; int ps2_rumble_backend[2] = {0, 0}; std::chrono::steady_clock::time_point ps2_rumble_at[2]{}; \
  void ps2_rumble_tick(bool force_stop = false) { \
    const bool enabled = !force_stop && !menu.open && !controls.paused && ::nimbus::sagas::g_rumble_enabled.load(std::memory_order_relaxed) != 0; \
    const std::uint32_t strength = enabled ? std::uint32_t(std::clamp(::nimbus::sagas::g_rumble_strength.load(std::memory_order_relaxed), 0, 100)) : 0u; \
    const bool force_dev = ::nimbus::sagas::g_rumble_device.load(std::memory_order_relaxed) != 0; \
    const auto now = std::chrono::steady_clock::now(); \
    for (std::uint32_t port = 0; port < 2; ++port) { \
      const std::uint32_t want = (enabled && strength > 0u) ? ps2_rumble_want[port].load(std::memory_order_relaxed) : 0u; \
      const auto refresh_ms = (ps2_rumble_backend[port] == 2) ? std::chrono::milliseconds(20000) : std::chrono::milliseconds(1000); \
      const bool keepalive = want != 0u && ps2_rumble_sent[port] != 0u && (now - ps2_rumble_at[port]) >= refresh_ms; \
      if (want == ps2_rumble_sent[port] && strength == ps2_rumble_strength[port] && force_dev == ps2_rumble_dev[port] && !keepalive) continue; \
      ps2_rumble_sent[port] = want; ps2_rumble_strength[port] = strength; ps2_rumble_dev[port] = force_dev; ps2_rumble_at[port] = now; \
      const int sent = aurora::input::pad_motor_levels(port, want & 0xffu, (want >> 8) != 0, strength, force_dev); \
      ps2_rumble_backend[port] = want != 0u ? sent : 0; \
      if (const char* e = NIMBUS_DEVENV("NIMBUS_PS2_RUMBLE_LOG"); e && e[0] == '1') std::fprintf(stderr, "[ps2-rumble] port %u big %u small %u str %u%% -> %s%s\n", port, want & 0xffu, want >> 8, strength, sent == 2 ? "the device's motor" : sent == 1 ? "the controller" : "no controller with motors", !enabled ? " (off/menu/pause)" : ""); \
    } } \
  std::atomic<NimbusPs2GfxTextureResolver> ps2_resolver{nullptr}; std::atomic<void*> ps2_resolver_user{nullptr}; \
  /* Movie calls travel in the same stream as pictures. The host reports a field’s \
     movie frame (sagas_gx_movie_frame) and a movie's opening (sagas_gx_movie_prepare) on its own thread before it queues that field's \
     picture, and may run up to 3 fields ahead of the GX thread (nimbushost_ps2_gfx.c wait_rendered), so applying them at once put the \
     MoviePlayer up to 3 fields ahead of the screen: an HD frame skipped when two reports came between two presents, the end call cut the \
     last frame (Windows VOL10_02 928/929, ICATCH 239/240), and a new movie's prepare could end the old one before its last picture. Now each \
     call waits for the next picture stream_ps2 queues and is tagged with that picture's own sequence number (carried IN the picture); \
     ps2_render applies, in order, every call tagged at or before the picture it draws, so a refused or dropped picture delays its calls to \
     the next drawn one and never shifts later ones. A prepare made while no movie is on and no call is queued goes to the player at once \
     (delaying it can cost 33 to 50 ms of its lead). With no queued commands, nothing can \
     run after it out of order. The GX thread applies its calls under ps2_mv_m, so that check sees no call taken but not yet applied. */ \
  struct Ps2FrameSeq : ::nimbus::sagas::Ps2Frame { explicit Ps2FrameSeq(const NimbusGsFrameRef& r) : ::nimbus::sagas::Ps2Frame(r) {} std::uint64_t seq = 0; }; \
  struct Ps2MovieCall { std::uint64_t seq; int kind; bool none; std::string name; int frame; };   /* kind 0 = set_frame, 1 = prepare */ \
  std::mutex ps2_mv_m; std::vector<Ps2MovieCall> ps2_mv_pending; std::deque<Ps2MovieCall> ps2_mv_q; std::uint64_t ps2_stream_seq = 0; \
  std::atomic<bool> ps2_streaming{false}; \
  bool ps2_movie_hold(int kind, const char* name, int frame) {   /* host thread: true = held for the next queued picture */ \
    if (!ps2_streaming.load(std::memory_order_acquire)) return false; \
    std::lock_guard<std::mutex> lk(ps2_mv_m); \
    if (kind == 1 && ps2_mv_pending.empty() && ps2_mv_q.empty() && movies.idle()) { movies.prepare(name); return true; }   /* idle: the full lead */ \
    ps2_mv_pending.push_back(Ps2MovieCall{0, kind, !name, name ? name : "", frame}); return true; } \
  void ps2_movie_apply(std::uint64_t seq) {   /* GX thread, before the picture tagged `seq` is drawn (under ps2_mv_m: see ps2_movie_hold) */ \
    std::lock_guard<std::mutex> lk(ps2_mv_m); \
    for (; !ps2_mv_q.empty() && ps2_mv_q.front().seq <= seq; ps2_mv_q.pop_front()) { const Ps2MovieCall& c = ps2_mv_q.front(); \
      if (c.kind == 1) movies.prepare(c.name.c_str()); else movies.set_frame(c.none ? nullptr : c.name.c_str(), c.frame); } } \
  bool stream_ps2(const NimbusGsFrameRef* ref) { \
    if (!ref || !ref->frame || failed) return false; \
    auto frame = std::make_shared<Ps2FrameSeq>(*ref); \
    frame->arrive_ns = ::nimbus::present::mono_ns();   /* 2.4: the picture grid of the scheduled present (present_schedule.hpp) */ \
    if (!stream_started.load(std::memory_order_relaxed)) start_stream(); \
    { std::lock_guard<std::mutex> lk(ps2_mv_m); frame->seq = ++ps2_stream_seq; \
      for (auto& c : ps2_mv_pending) { c.seq = frame->seq; ps2_mv_q.push_back(std::move(c)); } ps2_mv_pending.clear(); } \
    ps2_streaming.store(true, std::memory_order_release); \
    gx_publish(); Marker m{fifo_written, 0}; m.ps2 = std::move(frame); push_marker(m); wake_gx(); return !failed; } \
  static int ps2_adapter_default_scale() { const auto& d = aurora::webgpu::g_adapterInfo.device; return ::nimbus::sagas::psp_default_scale(d.data ? std::string_view(d.data, d.length == WGPU_STRLEN ? std::strlen(d.data) : d.length) : std::string_view()); } \
  void ps2_render(::nimbus::sagas::Ps2FrameJob& job) { \
    ps2_active = true; menu.host_ps2.store(true, std::memory_order_relaxed); ip_active = false; ip_frame.clear(); ip_pending = false; \
    if (!job.frame) return; \
    ps2_movie_apply(static_cast<Ps2FrameSeq*>(job.frame.get())->seq);   /* the movie calls tagged with this picture (stream_ps2 makes every job's frame a Ps2FrameSeq) */ \
    const bool classic = menu.look == s::SettingsMenu::Look::Classic; \
    const unsigned scale = classic ? 1u : unsigned(std::clamp(menu.settings.get("ps2_scale", ps2_adapter_default_scale()), 1, 8)); \
    const int tier_setting = menu.settings.get("texture_tier", 0); \
    const unsigned tier = classic || !menu.settings.get("texture_pack", 1) ? 0u : (tier_setting > 0 ? unsigned(tier_setting) : scale); \
    ps2_graphics.set_resolver(ps2_resolver.load(std::memory_order_relaxed), ps2_resolver_user.load(std::memory_order_relaxed)); \
    ps2_graphics.set_depth_blur(menu.settings.get("ps2_depth_blur", NIMBUS_PS2_DEPTH_BLUR_DEFAULT) != 0); \
    ps2_graphics.set_perf_options(menu.settings.get("ps2_perf_native_glow", 0) != 0, menu.settings.get("ps2_perf_fast_bright", 0) != 0, menu.settings.get("ps2_perf_fast_cutout", 0) != 0);   /* the performance options, default off */ \
    menu.ps2_perf_avail.store(ps2_graphics.perf_options_available(), std::memory_order_relaxed); \
    if (!(job.frame->ref.frame && (job.frame->ref.frame->flags & NGS_FRAME_HIDDEN))) {   /* 2.4: the present waits for the refresh this picture is due at; never with in-between pictures */ \
      const bool sched = ::nimbus::present::schedule_enabled(); \
      ::nimbus::present::set_not_before(sched ? ::nimbus::present::grid().due(job.frame->arrive_ns) : 0); } \
    ps2_graphics.render(*job.frame, scale, tier); job.frame.reset(); \
    menu.ps2_pack_loaded.store(ps2_graphics.pack_loaded(), std::memory_order_relaxed); menu.ps2_pack_keys.store(ps2_graphics.pack_keys(), std::memory_order_relaxed); menu.ps2_pack_hits.store(ps2_graphics.pack_replaced(), std::memory_order_relaxed); \
    { std::lock_guard<std::mutex> lk(ps2_grab.m); ps2_graphics.stats(&ps2_grab.stats); ps2_grab.rendered++; \
      if (ps2_grab.state == 1) { ps2_grab.state = ps2_graphics.read(&ps2_grab.rgba, &ps2_grab.w, &ps2_grab.h) ? 2 : 3; ps2_grab.cv.notify_all(); } } }
// Decode thread: forward a PS2 marker as a GX job (chained after the PSP branch, before the GBA branch).
#define NIMBUS_PS2_DECODE_BRANCH \
  if (next->ps2) { sink.end_frame(); if (!planner->drain() || !flush_native() || !push(::nimbus::sagas::Ps2FrameJob{std::move(next->ps2)}, &gx_idle_ns)) { fail_at(__LINE__); return; } } else
#define NIMBUS_PS2_GX_BRANCH else if (auto* ps2_job = std::get_if<::nimbus::sagas::Ps2FrameJob>(&*next)) { ps2_render(*ps2_job); }
#define NIMBUS_PS2_SETTINGS_READY menu.ps2_default_scale = ps2_adapter_default_scale();
#define NIMBUS_PS2_MOVIE_CALL(live, kind, name, frame) if ((live)->ps2_movie_hold((kind), (name), (frame))) return;   /* a PS2 host's movie call waits for its picture */
#define NIMBUS_PS2_PRESENT \
  ps2_rumble_tick(); \
  if (ps2_active) { auto pic = ps2_graphics.picture(); if (pic.texture) aurora::webgpu::set_present_override(pic); if (ps2_graphics.new_picture()) game_frames++; }   /* 2.1: HUD FPS = new pictures (a field that only re-shows the picture is not a frame) */
// Android touch: the PSP touch profile sends its face buttons as bits above 16 (android_touch.hpp kPspFaceBit); a PS2 game reads the 16-bit pad, Cross/Circle/Square/Triangle = A/B/X/Y
#define NIMBUS_PS2_TOUCH_BITS(b) if (ps2_active) { if ((b) & 0x20000u) (b) |= 0x100u; if ((b) & 0x40000u) (b) |= 0x200u; if ((b) & 0x80000u) (b) |= 0x400u; if ((b) & 0x100000u) (b) |= 0x800u; if ((b) & 0x1000000u) (b) |= 0x2000u; if ((b) & 0x2000000u) (b) |= 0x4000u; }   /* 1.9 PLUMB: touch extras 13/14 = L2/R2 (hidden unless a game shows them) */
// Unconditional (reset() is null-safe): prepare() builds the renderer at boot, before any frame makes ps2_active true, and the renderer keeps its own
// device reference. Left for ~Live, that last reference is dropped AFTER aurora_shutdown() closed the window's X connection, and the Vulkan
// driver's swapchain destroy then writes to the freed connection ("double free or corruption" on Mesa: a game closed before its first picture).
#define NIMBUS_PS2_SHUTDOWN ps2_rumble_tick(true); if (ps2_active) { aurora::webgpu::set_present_override({}); } ps2_graphics.reset(); ps2_active = false;
#define NIMBUS_PS2_IDLE_WAIT(ns) ns
#define NIMBUS_PS2_IDLE ps2_rumble_tick();
#else
#define NIMBUS_PS2_IDLE_WAIT(ns) ns
#define NIMBUS_PS2_IDLE
#define NIMBUS_PS2_JOB_ALT
#define NIMBUS_PS2_MARKER_FIELD
#define NIMBUS_PS2_LIVE_MEMBERS
#define NIMBUS_PS2_DECODE_BRANCH
#define NIMBUS_PS2_GX_BRANCH
#define NIMBUS_PS2_PRESENT
#define NIMBUS_PS2_SHUTDOWN
#define NIMBUS_PS2_SETTINGS_READY
#define NIMBUS_PS2_MOVIE_CALL(live, kind, name, frame)
#define NIMBUS_PS2_TOUCH_BITS(b)
#endif
