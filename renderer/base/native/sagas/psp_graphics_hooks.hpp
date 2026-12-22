// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// PSP GE path hooks for live_graphics.cpp (lane GECORE). Every hook is a macro placed on an EXISTING line of
// live_graphics.cpp, and the one include of this header is followed by a #line directive, so with NIMBUS_PSP_GE undefined
// (the default build, NIMBUS_ENABLE_PSP_GE=OFF) the translation unit is token-for-token and line-for-line the original:
// the five shipped games' renderer is byte-identical (checked: NOTES-GECORE.md "Shipped renderer unchanged").
#if defined(NIMBUS_PSP_GE) && NIMBUS_PSP_GE
#include "psp_graphics.hpp"
#include "local2.hpp"   // 2.2 LOCALPLAY: which pad this window reads in a two-console LOCAL 2 PLAYERS session
#include "psp_local2_view.hpp"   // 2.2 LOCALPLAY: console 2 of a ONE-WINDOW LOCAL 2 PLAYERS session (Android): its picture and pad in this window
#include "psp_input.hpp"   // HOST-APPLY: psp::Engine / desktop_feed (android_touch.hpp includes it on Android only)
#include "psp_typing.hpp"   // typing on a real keyboard into the PSP's name fields
#include <SDL3/SDL_init.h>
namespace aurora::input { SDL_JoystickID add_controller(SDL_JoystickID which) noexcept; }
// OUTLINE default: full internal resolution on desktop; 2x on Android (RP5 on screen 2026-11-06: ink mask 4x 65 fps, 2x 92, off 98)
#if defined(__ANDROID__)
#ifndef NIMBUS_PSP_OUTLINE_DEFAULT
#define NIMBUS_PSP_OUTLINE_DEFAULT 2
#endif
#else
#ifndef NIMBUS_PSP_OUTLINE_DEFAULT
#define NIMBUS_PSP_OUTLINE_DEFAULT 8
#endif
#endif
// Job variant alternative (GX ring).
#define NIMBUS_PSP_JOB_ALT ,::nimbus::sagas::PspFrameJob
// Marker field (host thread -> decode thread).
#define NIMBUS_PSP_MARKER_FIELD std::shared_ptr<::nimbus::sagas::PspFrame> psp{};
// Live members: the GX-thread renderer, its present state, the host-thread entry and the GX-thread job handler.
#define NIMBUS_PSP_LIVE_MEMBERS \
  ::nimbus::sagas::PspGraphics psp_graphics; ::nimbus::sagas::PspGrab psp_grab; bool psp_active = false; std::atomic<bool> psp_pack_load_failed{false}; \
  std::atomic<bool> psp_builtin_catalog_available{false},psp_text_language_initialized{false}; std::atomic<int> psp_text_language_requested{0}; \
  static int psp_adapter_default_scale() { const auto& d = aurora::webgpu::g_adapterInfo.device; return ::nimbus::sagas::psp_default_scale(d.data ? std::string_view(d.data, d.length == WGPU_STRLEN ? std::strlen(d.data) : d.length) : std::string_view()); } \
  void psp_text_menu_sync(bool settings_ready=false) { if(settings_ready) menu.psp_default_scale=psp_adapter_default_scale(); menu.psp_builtin_catalog_available=psp_builtin_catalog_available.load(std::memory_order_acquire); if(!settings_ready&&!psp_text_language_initialized.load(std::memory_order_relaxed))return; psp_text_language_requested.store(menu.settings.get("text_language",NIMBUS_PSP_TEXT_LANGUAGE_DEFAULT)==1?1:0,std::memory_order_release); if(settings_ready)psp_text_language_initialized.store(true,std::memory_order_release); } \
  ::nimbus::sagas::PspGraphics psp_graphics2; ::nimbus::sagas::PspLocal2View psp2_view; /* 2.2 LOCALPLAY: console 2 of a one-window LOCAL 2 PLAYERS session */ \
  void psp2_start(const char* id) { /* pre_gate, before the boot lock: console 2's renderer builds its own boot set, then the link opens */ \
    const char* v = std::getenv("NIMBUS_PSP_LOCAL2_VIEW"); if (!v || !*v || psp2_view.active()) return; \
    psp_graphics2.set_counts_done(false); { ::nimbus::sagas::PspBootArgs boot2{&psp_graphics2, id}; ::nimbus::precompile::build_boot_set_for(::nimbus::precompile::Console::PSP, id, &boot2); } \
    psp2_view.wake = [this] { gpu_ring.not_empty.notify(); }; \
    psp2_view.pad_source = [this](std::uint8_t out[8]) { psp2_pad(out); }; \
    psp2_view.state_source = [this] { Nl2vState st{}; st.speed = controls.speed; st.paused = controls.paused; st.look_abi = controls.look_abi; st.look = controls.look; st.chase_cam = controls.chase_cam; return st; }; \
    if (psp2_view.start(v)) menu.content_aspect.store(960.f / 272.f, std::memory_order_relaxed); } /* both consoles side by side: one picture 960x272 */ \
  void psp2_render(const std::shared_ptr<::nimbus::sagas::PspFrame>& f) { /* GX thread: console 2's frame, the settings of console 1's menu */ \
    const bool classic = menu.look == s::SettingsMenu::Look::Classic; \
    const unsigned scale = classic ? 1u : unsigned(std::clamp(menu.settings.get("psp_scale", psp_adapter_default_scale()), 1, 8)); \
    const int tier_setting = menu.settings.get("texture_tier", 0); \
    const unsigned tier = classic || !menu.settings.get("texture_pack", 1) ? 0u : (tier_setting > 0 ? unsigned(tier_setting) : scale); \
    psp_graphics2.set_resolver(psp_resolver.load(std::memory_order_relaxed), psp_resolver_user.load(std::memory_order_relaxed)); \
    const unsigned outline = classic ? 0u : unsigned(std::clamp(menu.settings.get("psp_outline", NIMBUS_PSP_OUTLINE_DEFAULT), 0, 8)); \
    psp_graphics2.set_look(classic ? 0 : menu.enhanced_look() ? 2 : 1, menu.settings.get("look_strength", 2), menu.settings.get("look_lite", 0)); \
    { float kmh = 0.f, top = 0.f; int drv = -1; psp2_view.race(&kmh, &drv, &top); psp_graphics2.set_race(kmh, drv, top); } \
    const int iw = menu.settings.get("psp_ink_width", 0); \
    psp_graphics2.render(*f, scale, tier, outline, iw > 0 ? unsigned(std::clamp(iw, 1, 8)) : std::max(1u, (scale * 2 + 1) / 3), !classic && menu.psp_listed() && menu.settings.get("psp_shadows", 1) != 0, !classic && menu.settings.get("psp_ki", menu.psp_listed()) != 0); } \
  void psp2_service() { if (!psp2_view.active()) return; for (int n = 0; n < 4; n++) { auto f = psp2_view.pop(); if (!f) break; psp2_render(f); f.reset(); psp2_view.rendered(); } } \
  std::atomic<NimbusPspGfxTextureResolver> psp_resolver{nullptr}; std::atomic<void*> psp_resolver_user{nullptr}; \
  bool stream_psp(const NimbusGeFrameRef* ref) { \
    if (!ref || !ref->frame || failed) return false; \
    auto frame = std::make_shared<::nimbus::sagas::PspFrame>(*ref); \
    if (!stream_started.load(std::memory_order_relaxed)) start_stream(); \
    gx_publish(); Marker m{fifo_written, 0}; m.psp = std::move(frame); push_marker(m); wake_gx(); return !failed; } \
  void psp_render(::nimbus::sagas::PspFrameJob& job) { \
    psp_active = true; menu.host_psp.store(true, std::memory_order_relaxed); ip_active = false; ip_frame.clear(); ip_pending = false; \
    if (!job.frame) return; \
    const uint64_t demo_field = job.frame->ref.frame ? job.frame->ref.frame->field : 0; const uint64_t demo_seq=job.frame->ref.frame?job.frame->ref.frame->frame_seq:0; /* DEMO-4VIEW: env-gated look schedule + capture */ \
    const bool classic = ::nimbus::sagas::psp_demo_look_classic(demo_field, menu.look == s::SettingsMenu::Look::Classic); \
    const unsigned scale = classic ? 1u : unsigned(std::clamp(menu.settings.get("psp_scale", psp_adapter_default_scale()), 1, 8)); \
    const int tier_setting = menu.settings.get("texture_tier", 0); \
    const unsigned tier = classic || !menu.settings.get("texture_pack", 1) ? 0u : (tier_setting > 0 ? unsigned(tier_setting) : scale); \
    psp_graphics.set_resolver(psp_resolver.load(std::memory_order_relaxed), psp_resolver_user.load(std::memory_order_relaxed)); \
    const unsigned outline = classic ? 0u : unsigned(std::clamp(menu.settings.get("psp_outline", NIMBUS_PSP_OUTLINE_DEFAULT), 0, 8)); /* OUTLINE: ink-outline scale cap (0 = original 1x mask) */ \
    psp_graphics.set_look(classic ? 0 : menu.enhanced_look() ? 2 : 1, menu.settings.get("look_strength", 2), menu.settings.get("look_lite", 0));   /* LOOK (2.0): game_looks.hpp profile */ \
    psp_graphics.set_text_language(menu.settings.get("text_language", NIMBUS_PSP_TEXT_LANGUAGE_DEFAULT)); \
    psp_graphics.set_race(psp_race_kmh.load(std::memory_order_relaxed), psp_race_driving.load(std::memory_order_relaxed), psp_race_top.load(std::memory_order_relaxed));   /* LOOK2: race export values (TOUCH's members) */ \
    { std::lock_guard<std::mutex> lk_th(psp_touch_hud_m); psp_graphics.set_touch_hud(psp_touch_hud.load(std::memory_order_relaxed), psp_touch_hud_plan); }   /* LOOK2: touch HUD (TOUCH's plan) */ \
    { const int lvl = classic ? 0 : menu.enhanced_look() ? 2 : 1; controls.look = lvl; /* 2.0 CAM/LOOK controls fields (CAM-LOG 02:03): written every PSP frame */ \
      controls.chase_cam = menu.chase_cam_game() ? std::clamp(menu.settings.get("chase_cam", 2), 1, 3) : 0; controls.look_abi = 0x4E4C4B31; } \
    { const int iw = menu.settings.get("psp_ink_width", 0); if(!psp_graphics.render(*job.frame, scale, tier, outline, iw > 0 ? unsigned(std::clamp(iw, 1, 8)) : std::max(1u, (scale * 2 + 1) / 3), !classic && menu.psp_listed() && menu.settings.get("psp_shadows", 1) != 0, !classic && menu.settings.get("psp_ki", menu.psp_listed()) != 0)){if(psp_graphics.pack_failed())psp_pack_load_failed.store(true,std::memory_order_release);fail_at(__LINE__);return;} ::nimbus::sagas::psp_demo_capture(psp_graphics, demo_field); }   /* SHADOW + KI toggles (TTT only) */   /* ink width: 0 = the game's own (one PSP pixel = `scale` internal pixels) */ job.frame.reset(); \
    { std::lock_guard<std::mutex> lk(psp_grab.m); psp_graphics.stats(&psp_grab.stats); psp_grab.rendered++; \
      const auto grab_action=psp_grab.select(demo_field); \
      if(::nimbus::gecore::ge_display_audit(demo_field))std::fprintf(stderr,"[gecapture-serve] field %llu seq %llu rendered %llu state %d bound %u expected %llu action %u\n",(unsigned long long)demo_field,(unsigned long long)demo_seq,(unsigned long long)psp_grab.rendered,psp_grab.state,unsigned(psp_grab.field_bound),(unsigned long long)psp_grab.expected_field,unsigned(grab_action)); \
      if(grab_action==::nimbus::sagas::PspGrabRequest::Action::Read){psp_grab.state=psp_graphics.read(&psp_grab.rgba,&psp_grab.w,&psp_grab.h)?2:3;psp_grab.cv.notify_all();} \
      else if(grab_action==::nimbus::sagas::PspGrabRequest::Action::Missed)psp_grab.cv.notify_all(); } }
// lane HOST-APPLY: PSP pad source (placed in the same LIVE_MEMBERS line as above via NIMBUS_PSP_LIVE_INPUT_MEMBERS, itself used on the input_callback line).
// One s::psp::Engine (psp_input.hpp, shared with touch and the desktop adapter): desktop keyboard + gamepad feed source 1 (desktop_feed); on Android the
// touch layer's own engine (touch.pspin, source 0) is used. The PSP host calls nimbus_psp_graphics_pad_field() exactly once per emulated field.
#define NIMBUS_PSP_LIVE_INPUT_MEMBERS \
  std::mutex psp_in_mutex; s::psp::Engine psp_in_engine; s::psp::DesktopState psp_in_state; std::atomic<bool> psp_in_seen{false}; \
  s::psp::Engine psp_in_engine2; s::psp::DesktopState psp_in_state2; /* 2.2 LOCALPLAY: player 2 of a one-window LOCAL 2 PLAYERS session (console 2, psp2_view) */ \
  s::psp::Engine& psp_engine() { NIMBUS_PSP_ENGINE_RETURN } \
  s::psp::Typing psp_typing; bool psp_text_on = false;   /* nimbus_psp_graphics_typing(): an open name field of the PSP takes the keyboard */ \
  void psp_text_tick() { /* the window system sends text only while it is asked to; Android's own keyboard is never brought up for it */ \
    SDL_Window* const win = aurora::window::get_sdl_window(); if (!win) return; \
    const bool want = psp_typing.open() && !menu.open && NIMBUS_PSP_HAS_KEYBOARD; \
    if (want && !SDL_TextInputActive(win)) { int w = 0, h = 0; SDL_GetWindowSize(win, &w, &h); const SDL_Rect field{w / 20, h / 8, w * 9 / 10, h / 5}; \
      SDL_SetTextInputArea(win, &field, 0); psp_text_on = SDL_StartTextInput(win); } \
    else if (!want && psp_text_on) { psp_text_on = false; SDL_StopTextInput(win); } } \
  bool psp_typing_event(const AuroraEvent& e) { /* true: the key was typed, nothing else may act on it */ \
    if (menu.open || e.type != AURORA_SDL_EVENT) return false; \
    if (e.sdl.type == SDL_EVENT_TEXT_INPUT) psp_typing.text(e.sdl.text.text); \
    return (e.sdl.type == SDL_EVENT_KEY_DOWN || e.sdl.type == SDL_EVENT_KEY_UP) && psp_typing.key(int(e.sdl.key.scancode), e.sdl.type == SDL_EVENT_KEY_DOWN, e.sdl.key.repeat); } \
  void psp2_pad(std::uint8_t out[8]) { std::lock_guard<std::mutex> lock(psp_in_mutex); if (!psp_in_seen) return; const s::psp::Pad p = psp_in_engine2.next_field(); std::memcpy(out, &p, sizeof p); } \
  void psp_poll(bool menu_open) { \
    std::uint32_t down = 0, down2 = 0; int axis[6] = {0, 0, 0, 0, 0, 0}, axis2[6] = {0, 0, 0, 0, 0, 0}; bool have_pad = false, have_pad2 = false; int count = 0; SDL_JoystickID* ids = SDL_GetGamepads(&count); \
    const int l2p = ::nimbus::sagas::local2_player(); /* 2.2 LOCALPLAY: 0 = normal; 1 / 2 = this window is that player of a two-console LOCAL 2 PLAYERS session */ \
    const bool view = psp2_view.active(); /* one window, both consoles: this window also reads player 2 (console 2 asks for its pad over the view link) */ \
    SDL_Gamepad* pads[8] = {}; int npads = 0; \
    const bool pad_init = (SDL_WasInit(SDL_INIT_GAMEPAD) & SDL_INIT_GAMEPAD) != 0; \
    if (ids) { for (int i = 0; i < count && npads < 8; i++) { SDL_Gamepad* g = SDL_GetGamepadFromID(ids[i]); if (!g && pad_init) { aurora::input::add_controller(ids[i]); g = SDL_GetGamepadFromID(ids[i]); } if (g) pads[npads++] = g; } SDL_free(ids); } \
    int i1 = l2p == 2 ? 1 : 0, i2 = -1; /* player 2's window of a two-window session reads the SECOND pad */ \
    if (view) { i1 = 0; i2 = 1; \
      if (NIMBUS_PSP_TOUCH_IS_PLAYER1 && count == 1) { i1 = -1; i2 = 0; } } /* Android: touch is player 1, so one pad plays player 2 */ \
    auto read_pad = [](SDL_Gamepad* g, std::uint32_t& d, int* ax) { for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT && b < 32; b++) if (SDL_GetGamepadButton(g, SDL_GamepadButton(b))) d |= 1u << b; \
      for (int a = 0; a < 6; a++) { const int v = SDL_GetGamepadAxis(g, SDL_GamepadAxis(a)); if (std::abs(v) > std::abs(ax[a])) ax[a] = v; } }; \
    if (!view && l2p == 0) { for (int k = 0; k < npads; k++) { have_pad = true; read_pad(pads[k], down, axis); } } \
    else { if (i1 >= 0 && i1 < npads) { have_pad = true; read_pad(pads[i1], down, axis); } \
      if (i2 >= 0 && i2 < npads) { have_pad2 = true; read_pad(pads[i2], down2, axis2); } } \
    bool keys[512] = {}, keys2[512] = {}; int nk = 0; const bool* ks = SDL_GetKeyboardState(&nk); \
    const bool use_keys = view ? (NIMBUS_PSP_TOUCH_IS_PLAYER1 || count != 1) : (l2p == 0 || (l2p == 1 ? count != 1 : count == 1)); /* LOCAL 2: the keyboard is player 1, or player 2 when only one pad is connected */ \
    const bool use_keys2 = view && !NIMBUS_PSP_TOUCH_IS_PLAYER1 && count == 1; \
    if (ks && use_keys) for (int i = 0; i < nk && i < 512; i++) keys[i] = ks[i]; \
    if (ks && use_keys2) for (int i = 0; i < nk && i < 512; i++) keys2[i] = ks[i]; \
    psp_text_tick(); psp_typing.filter(use_keys2 ? keys2 : keys); /* what is typed presses no buttons */ \
    std::lock_guard<std::mutex> lock(psp_in_mutex); \
    psp_engine().set_nav(menu.settings.get("psp_stick_nav", 1) != 0); /* TOUCH17: ask the host to turn the stick into D-pad presses outside fights (touch + every pad, all platforms) */ \
    if (view) psp_in_engine2.set_nav(menu.settings.get("psp_stick_nav", 1) != 0); \
    if (menu_open) { psp_engine().clear_source(1); if (view) psp_in_engine2.clear_source(1); } /* menu keys must not reach the game */ \
    else { s::psp::desktop_feed(psp_engine(), psp_in_state, down, have_pad ? axis : nullptr, keys, menu.psp_bindings()); \
      if (view) s::psp::desktop_feed(psp_in_engine2, psp_in_state2, down2, have_pad2 ? axis2 : nullptr, keys2, menu.psp_bindings()); } \
    psp_in_seen = true; }
#if defined(__ANDROID__)
#define NIMBUS_PSP_ENGINE_RETURN return touch.pspin;
#define NIMBUS_PSP_TOUCH_IS_PLAYER1 true
#define NIMBUS_PSP_HAS_KEYBOARD SDL_HasKeyboard()
#else
#define NIMBUS_PSP_ENGINE_RETURN return psp_in_engine;
#define NIMBUS_PSP_TOUCH_IS_PLAYER1 false
#define NIMBUS_PSP_HAS_KEYBOARD true
#endif
#define NIMBUS_PSP_POLL(menu_open) psp_poll(menu_open);
#define NIMBUS_PSP_TYPING_EVENT(event) else if (psp_typing_event(event)) continue;
#define NIMBUS_PSP_TOUCH_SAMPLE(expr) { std::lock_guard<std::mutex> lock(psp_in_mutex); expr; }
// Decode thread: forward a PSP marker as a GX job (before the GBA branch, same ordering rules).
#define NIMBUS_PSP_DECODE_BRANCH \
  if (next->psp) { sink.end_frame(); ::nimbus::sagas::PspGraphics::predecode(*next->psp); if (!planner->drain() || !flush_native() || !push(::nimbus::sagas::PspFrameJob{std::move(next->psp)}, &gx_idle_ns)) { fail_at(__LINE__); return; } } else
// GX thread: handle the job (an `else if` placed before the GBA branch).
#define NIMBUS_PSP_GX_BRANCH else if (auto* psp_job = std::get_if<::nimbus::sagas::PspFrameJob>(&*next)) { psp_render(*psp_job); }
// present_picture: the PSP picture replaces the game's frame, exactly where the GBA compositor plugs in.
#define NIMBUS_PSP_PRESENT \
  if (psp_active) { auto pic = psp_graphics.picture(); if (pic.texture) { auto pic2 = psp2_view.active() ? psp_graphics2.picture() : aurora::webgpu::TextureWithSampler{}; \
      if (pic2.texture) present_side_by_side(pic, pic2); else aurora::webgpu::set_present_override(pic); } /* 2.2 LOCALPLAY: one window, console 1 | console 2 */ \
    game_frames++; /* HUD FPS: one rendered PSP frame per present (repeat fields never reach the renderer) */ }
// 2.2 LOCALPLAY: GX loop, every pass: console 2's queued frames of a one-window LOCAL 2 PLAYERS session (no-op otherwise).
#define NIMBUS_PSP2_SERVICE psp2_service();
// 2.2 LOCALPLAY: pre_gate (before the boot lock), the PSP game's id: console 2's renderer and the view link when NIMBUS_PSP_LOCAL2_VIEW is set.
#define NIMBUS_PSP2_START(id) psp2_start(id);
#define NIMBUS_PSP2_ACTIVE_OR ||psp2_view.active()
// Shutdown.
// Menu owner sync also runs on paused redraws; the host touches atomics only.
#define NIMBUS_PSP_TEXT_MENU_SYNC psp_text_menu_sync();
#define NIMBUS_PSP_TEXT_SETTINGS_READY psp_text_menu_sync(true);
#define NIMBUS_PSP_SHUTDOWN psp2_view.stop(); psp_graphics2.reset(); if (psp_active) { aurora::webgpu::set_present_override({}); } psp_graphics.reset(); psp_active = false;   /* unconditional, as psp_graphics2: a renderer prepared at boot holds a device reference that must go before aurora_shutdown() closes the window (see NIMBUS_PS2_SHUTDOWN) */
#else
#define NIMBUS_PSP_JOB_ALT
#define NIMBUS_PSP_MARKER_FIELD
#define NIMBUS_PSP_LIVE_MEMBERS
#define NIMBUS_PSP_LIVE_INPUT_MEMBERS
#define NIMBUS_PSP_POLL(menu_open)
#define NIMBUS_PSP_TYPING_EVENT(event)
#define NIMBUS_PSP_TOUCH_SAMPLE(expr) expr;
#define NIMBUS_PSP_DECODE_BRANCH
#define NIMBUS_PSP_GX_BRANCH
#define NIMBUS_PSP_PRESENT
#define NIMBUS_PSP_TEXT_MENU_SYNC
#define NIMBUS_PSP_TEXT_SETTINGS_READY
#define NIMBUS_PSP_SHUTDOWN
#define NIMBUS_PSP2_SERVICE
#define NIMBUS_PSP2_START(id)
#define NIMBUS_PSP2_ACTIVE_OR
#endif
