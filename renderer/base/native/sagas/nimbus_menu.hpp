// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// nimbus_menu.hpp: the frame of the in-game Nimbus menu (F1 / Esc, the controller's menu button, the Nimbus mark on touch), ONE layout
// for every game on Linux, Windows and Android. 2.0 MENU lane (first look), finished in 2.2. Included at the end
// of settings_menu.hpp: SettingsMenu is the model and says what each page holds (stored keys, defaults and every side effect are its own);
// this file draws the frame around the pages and routes input. The look is nimbus_ui.hpp (the launcher's).
//
// The frame: the launcher's night sky over the game picture; a top bar with Nimbus's mark and the NIMBUS wordmark, the game's name, the
// console and state chips and the QUIT and RESUME buttons (the same place on every platform; finger-sized on touch); a rail of page pills
// at the left (the launcher's tab pill, standing); the page as a centred column of rows; the button-hint bar at the bottom (hidden on touch
// until a controller is used, as the launcher does).
// Input: pointer and touch through ImGui (a swipe scrolls: AndroidTouch's scroll, settings_menu.hpp touch_scroll_child); keys / pad:
// D-pad or arrows move, A / Enter choose, B / Backspace go back (page -> rail -> the game), LB / RB or [ / ] turn the pages, left / right
// change the focused value, Esc closes a list or the question first, then the menu (SettingsMenu::on_key).
#include "nimbus_ui.hpp"
#include "../../include/nimbus/dev_env.hpp"   // 2.2 NOPROF: the stills switches below, NULL in a final release renderer
#include "local2.hpp"   // 2.2: local2_player() for the quit dialog's wording (a LOCAL 2 PLAYERS window is not online)
#include <SDL3/SDL_video.h>
namespace nimbus::sagas {
namespace nui {
// Pages in rail order. `old` = the page number of the earlier menus (SettingsMenu::page, SAGAS_MENU_OPEN, scripts), kept as its meaning.
struct PageDef { int old; const char* name; int icon; };
inline constexpr PageDef kPages[] = {{0, "VIDEO", kIcDisplay}, {1, "PERFORMANCE", kIcGauge}, {5, "AUDIO", kIcSpeaker}, {3, "CONTROLS", kIcPad},
                                     {4, "SHORTCUTS", kIcKeys}, {2, "SAVES", kIcSave}, {6, "CHEATS", kIcCode}, {7, "ONLINE", kIcOnline}, {8, "ABOUT", kIcInfo}};
inline constexpr int kPageCount = int(sizeof kPages / sizeof kPages[0]);
struct MenuState { bool popup_prev = false, focus_rail = false, want_quit = false, want_leave = false; };   // want_leave: 2.2 MENU, the Back question (Android)
inline MenuState& M() { static MenuState s; return s; }
inline bool any_popup() { return ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel); }
}  // namespace nui

// Once, from SettingsMenu::init, BEFORE the retro font builds the atlas (adding a face afterwards would throw the built atlas away): the
// text faces for the window as it opens and for the full screen.
inline void nimbus_menu_init(SettingsMenu& m) {
  using namespace nui;
  // Every new window owns a fresh ImGui context and atlas. Discard the
  // old context's font pointers before the first request for a cached face.
  S() = {};
  retro::S() = {};
  State& st = S(); ImFontAtlas& atlas = *ImGui::GetIO().Fonts;
#if defined(__ANDROID__)
  st.touch = true;
#else
  if (const char* e = NIMBUS_DEVENV("NIMBUS_UI_TOUCH"); e && e[0] == '1') st.touch = true;   // dev stills only: a desktop window laid out like a phone
#endif
  SDL_Window* win = aurora::window::get_sdl_window(); const SDL_DisplayID did = win ? SDL_GetDisplayForWindow(win) : 0;
#if defined(__ANDROID__)
  if (did) { const float d = SDL_GetDisplayContentScale(did); if (d > 0.5f && d < 8.f) st.density = d; }
#else
  if (st.touch) { const char* e = NIMBUS_DEVENV("NIMBUS_UI_DENSITY"); st.density = e ? std::clamp(float(std::atof(e)), 1.f, 5.f) : 2.625f; }   // a phone's density class, for the stills
#endif
  const auto ws = aurora::window::get_window_size();
  ImVec2 d0(float(ws.native_fb_width ? ws.native_fb_width : ws.fb_width ? ws.fb_width : ws.width), float(ws.native_fb_height ? ws.native_fb_height : ws.fb_height ? ws.fb_height : ws.height));
  if (d0.x < 64 || d0.y < 64) d0 = ImVec2(1280, 720);
  const int ms = m.settings.get("menu_scale", 100);
  build_fonts(atlas, pick_scale(d0, ms));
  // The EOP wordmark needs a full alphabet. The menu display face has only six glyphs.
  bake(atlas, kBold, 48.f);
  bake(atlas, kReg, 24.f);
  if (did) if (const SDL_DisplayMode* dm = SDL_GetCurrentDisplayMode(did); dm && dm->w > 64 && dm->h > 64 && (std::abs(dm->w - int(d0.x)) > 32 || std::abs(dm->h - int(d0.y)) > 32)) build_fonts(atlas, pick_scale(ImVec2(float(dm->w), float(dm->h)), ms));
  if (atlas.TexDesiredWidth < 2048 && pick_scale(d0, ms) > 2.6f) atlas.TexDesiredWidth = 2048;   // a 4K screen: a wider atlas instead of a very tall one
  st.ready = true;
  std::fprintf(stderr, "[menu] Nimbus menu: scale %.2f, %zu + %zu + %zu text sizes, touch %d density %.2f\n", double(pick_scale(d0, ms)), st.face[0].size(), st.face[1].size(), st.face[2].size(), int(st.touch), double(st.density));
}

namespace nui {
inline const char* console_label(input::System s) {
  switch (s) { case input::System::GBA: return "GBA"; case input::System::PSP: return "PSP"; case input::System::PS2: return "PS2"; default: return "GAMECUBE"; }
}
inline unsigned console_chip(input::System s) {
  switch (s) { case input::System::GBA: return kPlatGbaChip; case input::System::PSP: return kPlatPspChip; case input::System::PS2: return kPlatPs2Chip; default: return kPlatGcChip; }
}
inline float topbar_h() { return S().touch ? std::max(U(56), min_touch() + U(12)) : U(56); }
// The top bar; returns its height. RESUME and QUIT are ImGui items of the menu window (drawn here, at the right end).
inline float draw_topbar(SettingsMenu& m, ImDrawList* dl, ImVec2 D) {
  State& st = S(); const float bh = topbar_h(), cy = bh * 0.5f;
  dl->AddRectFilled(ImVec2(0, 0), ImVec2(D.x, bh), C(kBar, kBarAlpha)); dl->AddRectFilled(ImVec2(0, bh - std::max(1.f, U(1))), ImVec2(D.x, bh), C(kLine, 0.6f));
  // right end first: RESUME (primary), QUIT, then the chips
  const float bhh = std::max(U(38), min_touch()), rw = U(128), qw = U(88), g = U(8);
  float rx = D.x - U(16) - rw;
  ImGui::SetCursorScreenPos(ImVec2(rx, cy - bhh * 0.5f)); if (button("##resume", "RESUME", ImVec2(rw, bhh), true, kIcPlay)) m.toggle();
  rx -= g + qw; ImGui::SetCursorScreenPos(ImVec2(rx, cy - bhh * 0.5f)); if (button("##quit", "QUIT", ImVec2(qw, bhh), false, kIcPower, true)) M().want_quit = true;
#if defined(__ANDROID__)
  // Return to the library while the game stays paused in the background. Its library
  // card then says RUNNING and RESUME brings it back to the same frame. Android only: a desktop launcher waits for its game's window to close.
  // 2.3.5 Bug 32: hide LIBRARY during live online sessions so backgrounding one peer cannot freeze the lockstep match for everyone else.
  if (!(m.netplay.active() && !local2_player())) { const float lw = U(112); rx -= g + lw; ImGui::SetCursorScreenPos(ImVec2(rx, cy - bhh * 0.5f)); if (button("##library", "LIBRARY", ImVec2(lw, bhh), false, kIcGrid)) m.library_request = true; }
#endif
  rx -= U(14);
  { const bool np = m.netplay.active(), paused = m.controls && m.controls->paused;
    const char* s = np ? (local2_player() ? "LOCAL 2" : "ONLINE") : paused ? "PAUSED" : "RUNNING";   /* 2.2 MENU: a LOCAL 2 PLAYERS window is not online */ const float w = text_w(kBold, kSmall, s) + U(28);
    if (rx - w > D.x * 0.45f) { rx -= w; rr(dl, ImVec2(rx, cy - U(13)), ImVec2(rx + w, cy + U(13)), U(13), C(kSurf, 0.9f)); dot(dl, ImVec2(rx + U(12), cy), U(3.5f), np || !paused ? kGreen : kWarn); text(dl, kBold, kSmall, rx + U(20), cy, s, C(kText2)); rx -= U(8); } }
  { const char* s = console_label(m.input_system()); const float w = chip_w(s, false);
    if (rx - w > D.x * 0.4f) { rx -= w; chip(dl, rx, cy, s, 0xF2F6FFu, console_chip(m.input_system()), 0.95f, false); rx -= U(8); } }
  // left: the mark, the wordmark, the game's name in the pixel face where the launcher carries its tag
  float x = U(16);
  if (st.mark) { const float ms = U(40); dl->AddImage(st.mark, ImVec2(x, cy - ms * 0.5f), ImVec2(x + ms, cy + ms * 0.5f)); x += ms + U(6); }
  x += wordmark(dl, x, cy) + U(14);
  { const char* env = std::getenv("NIMBUS_GAME_TITLE"); std::string t = upper(env && *env ? env : ""); const int k = st.s >= 1.9f ? 2 : 1; const float room = rx - x - U(12);
    if (!t.empty() && pix_w(t.c_str(), k) > room) {   // too long for this window: cut at a word where it can, and say so with "..."
      std::string cut = t; while (!cut.empty() && pix_w((cut + "...").c_str(), k) > room) { const size_t sp = cut.find_last_of(' '); cut.resize(sp != std::string::npos && sp > 0 ? sp : cut.size() - 1); while (!cut.empty() && (cut.back() == ' ' || cut.back() == ':')) cut.pop_back(); }
      t = cut.empty() ? std::string() : cut + "..."; }
    if (!t.empty()) pix(dl, x, cy - 12.f * float(k) * 0.5f, t.c_str(), k, C(kCyan, 0.9f)); }
  return bh;
}
inline void draw_hints(SettingsMenu& m, ImDrawList* dl, ImVec2 D, float bot) {
  dl->AddRectFilled(ImVec2(0, D.y - bot), D, C(kBar, 0.5f));
  const float cy = D.y - bot * 0.5f; float x = U(20);
  const std::string hk = upper(m.hotkey_name("hotkey:menu", "F1"));
  x = hint(dl, x, cy, "A", "ENTER", "Choose");
  x = hint(dl, x, cy, "B", "BACKSPACE", "Back");
  x = hint(dl, x, cy, "LB RB", "[  ]", "Pages");
  x = hint(dl, x, cy, "LEFT RIGHT", "LEFT RIGHT", "Change a value");
  hint(dl, x, cy, "MENU", (hk + " / ESC").c_str(), "Resume");
}
// Android's Back button offers continuing, returning to the library (the game stays paused in
// the background, RESUME on its card continues it) or quit (the game ends). The menu's QUIT keeps its own two-way question (draw_quit).
inline void draw_leave(SettingsMenu& m, ImVec2 D) {
  State& st = S(); MenuState& ms = M();
  if (ms.want_leave) { ImGui::OpenPopup("##nimbus-leave"); ms.want_leave = false; }
  const float w = std::min(D.x - U(40), U(520)); ImGui::SetNextWindowPos(ImVec2(D.x * 0.5f, D.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f)); ImGui::SetNextWindowSize(ImVec2(w, 0));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, U(18)); ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, std::max(1.f, U(1.5f))); ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(U(24), U(22)));
  ImGui::PushStyleColor(ImGuiCol_PopupBg, V(kSurf)); ImGui::PushStyleColor(ImGuiCol_Border, V(kRed, 0.9f)); ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, V(kDim, kDimAlpha));
  if (ImGui::BeginPopupModal("##nimbus-leave", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize)) {
    const bool online_session = m.netplay.active() && !local2_player();
    const float cw = ImGui::GetContentRegionAvail().x, keep_x = st.colx, keep_w = st.colw; st.colx = ImGui::GetCursorPosX(); st.colw = cw;
    { const ImVec2 p = ImGui::GetCursorScreenPos(); text(DL(), kBold, kTitle * 1.3f, p.x, p.y + U(12), "Leave the game?", C(kText)); ImGui::Dummy(ImVec2(cw, U(28))); }
    note(local2_player() ? "LIBRARY keeps it paused: RESUME on its card continues it. QUIT ends the local 2 players session: anything since your last save in the game is lost." :
         online_session ? "You leave the online session, and anything since your last save in the game is lost." :
         "LIBRARY keeps it paused: RESUME on its card continues it. QUIT ends it: anything since your last save in the game is lost.");
    gap(10);
    const float bw = online_session ? (cw - U(8)) * 0.5f : (cw - U(16)) / 3.f, bh = std::max(U(46), min_touch()); ImGui::SetCursorPosX(st.colx);
    if (button("##leavekeep", "KEEP PLAYING", ImVec2(bw, bh), true)) ImGui::CloseCurrentPopup();
    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere(-1);
    if (!online_session) {
      ImGui::SameLine(0, U(8));
      if (button("##leavelib", "LIBRARY", ImVec2(bw, bh), false, kIcGrid)) { m.library_request = true; ImGui::CloseCurrentPopup(); }
    }
    ImGui::SameLine(0, U(8));
    if (button("##leavequit", "QUIT", ImVec2(bw, bh), false, kIcPower, true)) { m.quit_request = true; ImGui::CloseCurrentPopup(); }
    if (m.esc_close) { ImGui::CloseCurrentPopup(); m.esc_close = false; }
    st.colx = keep_x; st.colw = keep_w;
    ImGui::EndPopup();
  }
  ImGui::PopStyleColor(3); ImGui::PopStyleVar(3);
}
// 2.2 MENU (network state transitions: "a message that stays on screen says why"): the end of an online / local-link session the player did not choose,
// over the game until OK. A / B / Start, Enter / Esc / Space are answered by the render loop (live_graphics.cpp); this OK button takes the mouse and a tap.
inline void draw_end(SettingsMenu& m, ImVec2 D) {
  State& st = S();
  const float w = std::min(D.x - U(40), U(560)); ImGui::SetNextWindowPos(ImVec2(D.x * 0.5f, D.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f)); ImGui::SetNextWindowSize(ImVec2(w, 0));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, U(18)); ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, std::max(1.f, U(1.5f))); ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(U(24), U(22)));
  ImGui::PushStyleColor(ImGuiCol_WindowBg, V(kSurf)); ImGui::PushStyleColor(ImGuiCol_Border, V(kRed, 0.9f));
  if (ImGui::Begin("##nimbus-end", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoNav)) {
    const float cw = ImGui::GetContentRegionAvail().x, keep_x = st.colx, keep_w = st.colw; st.colx = ImGui::GetCursorPosX(); st.colw = cw;
    { const ImVec2 p = ImGui::GetCursorScreenPos(); text(DL(), kBold, kTitle * 1.3f, p.x, p.y + U(12), m.end_title.c_str(), C(kText)); ImGui::Dummy(ImVec2(cw, U(28))); }
    note(m.end_reason);
    note(m.end_game_on ? "The game goes on here; OK closes this message." : "The game closes when you press OK.", kText3);
    gap(10);
    const float bw = U(150), bh = std::max(U(46), min_touch()); ImGui::SetCursorPosX(st.colx + cw - bw);
    if (button("##endok", "OK", ImVec2(bw, bh), true)) m.end_ok = true;
    st.colx = keep_x; st.colw = keep_w;
  }
  ImGui::End();
  ImGui::PopStyleColor(2); ImGui::PopStyleVar(3);
}
// the quit question (launcher u_overlay_modal): the same words on every platform
inline void draw_quit(SettingsMenu& m, ImVec2 D) {
  State& st = S(); MenuState& ms = M();
  if (ms.want_quit) { ImGui::OpenPopup("##nimbus-quit"); ms.want_quit = false; }
  const float w = std::min(D.x - U(40), U(440)); ImGui::SetNextWindowPos(ImVec2(D.x * 0.5f, D.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f)); ImGui::SetNextWindowSize(ImVec2(w, 0));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, U(18)); ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, std::max(1.f, U(1.5f))); ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(U(24), U(22)));
  ImGui::PushStyleColor(ImGuiCol_PopupBg, V(kSurf)); ImGui::PushStyleColor(ImGuiCol_Border, V(kRed, 0.9f)); ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, V(kDim, kDimAlpha));
  if (ImGui::BeginPopupModal("##nimbus-quit", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize)) {
    const float cw = ImGui::GetContentRegionAvail().x, keep_x = st.colx, keep_w = st.colw; st.colx = ImGui::GetCursorPosX(); st.colw = cw;
    { const ImVec2 p = ImGui::GetCursorScreenPos(); text(DL(), kBold, kTitle * 1.3f, p.x, p.y + U(12), "Quit the game?", C(kText)); ImGui::Dummy(ImVec2(cw, U(28))); }
    note(local2_player() ? "You leave the local 2 players session, and anything since your last save in the game is lost." :   // 2.2 (LOCALPLAY item 2): the PSP two-window link is not online
         m.netplay.active() ? "You leave the online session, and anything since your last save in the game is lost." : "Anything since your last save in the game is lost.");
    gap(10);
    const float bw = (cw - U(8)) * 0.5f, bh = std::max(U(46), min_touch()); ImGui::SetCursorPosX(st.colx);
    if (button("##keep", "KEEP PLAYING", ImVec2(bw, bh), true)) ImGui::CloseCurrentPopup();
    if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere(-1);
    ImGui::SameLine(0, U(8));
    if (button("##quitnow", "QUIT", ImVec2(bw, bh), false, kIcPower, true)) { m.quit_request = true; ImGui::CloseCurrentPopup(); }
    if (m.esc_close) { ImGui::CloseCurrentPopup(); m.esc_close = false; }   // Esc (SettingsMenu::on_key): the question closes first
    st.colx = keep_x; st.colw = keep_w;
    ImGui::EndPopup();
  }
  ImGui::PopStyleColor(3); ImGui::PopStyleVar(3);
}

inline void draw_menu(SettingsMenu& m, const HudMetrics& hm, bool just_opened) {
  State& st = S(); MenuState& ms = M(); ImGuiIO& io = ImGui::GetIO(); const ImVec2 D = io.DisplaySize;
  ImGuiContext& g = *ImGui::GetCurrentContext();
  if (g.NavInputSource == ImGuiInputSource_Gamepad) st.pad = true; else if (g.NavInputSource == ImGuiInputSource_Keyboard && io.NavVisible) st.pad = false;
  ImFont* base = font(kReg, line_px(kSub)); ImGui::PushFont(base);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0)); ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.f); ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.f);
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(U(8), U(8))); ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, std::max(3.f, U(4))); ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarRounding, U(2));
  ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.f); ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, U(10)); ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(U(10), U(8)));
  const int n_vars = 9;
  ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0)); ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, ImVec4(0, 0, 0, 0)); ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, V(kText3, 0.5f));
  ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, V(kText3, 0.8f)); ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabActive, V(kText2, 0.9f)); ImGui::PushStyleColor(ImGuiCol_Text, V(kText));
  ImGui::PushStyleColor(ImGuiCol_FrameBg, V(kDeep, 0.95f)); ImGui::PushStyleColor(ImGuiCol_Border, V(kLine, 0.9f)); ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
  const int n_cols = 9;
  ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always); ImGui::SetNextWindowSize(D, ImGuiCond_Always);
  if (m.focus_menu || just_opened) { ImGui::SetNextWindowFocus(); m.focus_menu = false; ms.focus_rail = true; }
  const ImGuiWindowFlags wf = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoCollapse |
                              ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoBackground;
  if (ImGui::Begin("##nimbus-menu", nullptr, wf)) {
#if defined(__ANDROID__)
    if (m.touch_cancel) ImGui::ClearActiveID();   // a swipe that started on a row scrolls; it never presses the row
#endif
    ImDrawList* dl = ImGui::GetWindowDrawList();
    backdrop(dl, D, 0.97f);
    const float top = draw_topbar(m, dl, D), bot = (st.touch && !st.pad) ? U(8) : U(36);
    // which pages this game has (SettingsMenu::page_listed: only what its console reads)
    if (m.force_tab >= 0) { m.page = std::clamp(m.force_tab, 0, 8); m.force_tab = -1; }
    int vis[kPageCount], nvis = 0;
    for (int i = 0; i < kPageCount; i++) if (m.page_listed(kPages[i].old)) vis[nvis++] = i;
    int cur = 0; { bool found = false; for (int j = 0; j < nvis; j++) if (kPages[vis[j]].old == m.page) { cur = j; found = true; } if (!found) m.page = kPages[vis[0]].old; }
    const bool popup_now = any_popup();
    if (!popup_now && !ms.popup_prev && m.binding.empty()) {
      int step = 0; const bool typing = io.WantTextInput;   // "[" and "]" turn the pages on a keyboard
      if (ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) || (!typing && ImGui::IsKeyPressed(ImGuiKey_LeftBracket, false))) step = -1;
      if (ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) || (!typing && ImGui::IsKeyPressed(ImGuiKey_RightBracket, false))) step = 1;
      if (step) { cur = (cur + nvis + step) % nvis; m.page = kPages[vis[cur]].old; ms.focus_rail = true; }
    }
    // the rail
    const float rx0 = U(16), rw = std::min(U(196), D.x * 0.3f), ry0 = top + U(12), rail_h = std::max(U(60), D.y - bot - U(10) - ry0);
    ImGui::SetCursorScreenPos(ImVec2(rx0, ry0));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, U(4)));
    ImGui::BeginChild("##rail", ImVec2(rw, rail_h), ImGuiChildFlags_NavFlattened, ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar);
#if defined(__ANDROID__)
    m.touch_scroll_child();
#endif
    { ImDrawList* rdl = ImGui::GetWindowDrawList(); float h = std::max(U(42), min_touch());
      // every page in view where it fits (a 20:9 phone at 1080 px: up to nine pages at 42 dp or more); a shorter screen scrolls the rail
      if (nvis > 1 && nvis * h + (nvis - 1) * U(4) > rail_h) h = std::max(U(42), (rail_h - (nvis - 1) * U(4)) / nvis);
      for (int j = 0; j < nvis; j++) { const int i = vis[j];
        ImGui::PushID(i); const ImVec2 p = ImGui::GetCursorScreenPos(), q(p.x + rw, p.y + h); const bool sel = j == cur;
        if (ImGui::InvisibleButton("##pg", ImVec2(rw, h), ImGuiButtonFlags_EnableNav)) { m.page = kPages[i].old; cur = j; }
        if (ms.focus_rail && sel) { ImGui::SetKeyboardFocusHere(-1); ms.focus_rail = false; }
        const bool foc = focus_visible(), hot = ImGui::IsItemHovered() || foc;
        if (ImGui::IsRectVisible(p, q)) {
          const float vh = std::min(h, U(42)), vy = p.y + (h - vh) * 0.5f; const ImVec2 pa(p.x, vy), qa(q.x, vy + vh);   // the pill keeps the launcher's size; the row around it is the finger target
          if (sel) rr2(rdl, pa, qa, vh * 0.5f, kKi2, kKi); else if (hot) rr(rdl, pa, qa, vh * 0.5f, C(kSurf2));
          if (foc) focus_ring(rdl, pa, qa, vh * 0.5f);
          const unsigned fg = sel ? kInk : hot ? kText : kText2;
          icon(rdl, kPages[i].icon, ImVec2(p.x + U(24), p.y + h * 0.5f), U(16), C(fg)); text(rdl, kBold, kMid, p.x + U(44), p.y + h * 0.5f, kPages[i].name, C(fg));
        }
        ImGui::PopID();
      } }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    // the page: a centred column (launcher u_page_stack: at most 760 dp wide)
    const float px0 = rx0 + rw + U(20), pw = D.x - px0 - U(12), ph = D.y - top - bot;
    ImGui::SetCursorScreenPos(ImVec2(px0, top));
    ImGui::PushID(m.page);
    ImGui::BeginChild("##page", ImVec2(pw, ph), ImGuiChildFlags_NavFlattened, ImGuiWindowFlags_NoBackground);
#if defined(__ANDROID__)
    m.touch_scroll_child();
#endif
    { const float sb = ImGui::GetStyle().ScrollbarSize + U(6), avail = pw - sb; st.colw = std::min(avail, U(760)); st.colx = std::max(0.f, (avail - st.colw) * 0.5f);
      gap(12);
      switch (m.page) {
        case 0: m.page_video(); break;
        case 1: m.page_performance(hm); break;
        case 2: m.page_saves(); break;
        case 3: m.page_controls(); break;
        case 4: m.page_shortcuts(); break;
        case 5: m.page_audio(); break;
        case 6: m.page_cheats(); break;
        case 7: m.netplay.page(m.input_system() == input::System::PSP, m.game_id_text() == "UCES00422"); break;
        default: m.page_about(); break;
      }
      gap(28); }
    ImGui::EndChild();
    ImGui::PopID();
    if (!(st.touch && !st.pad)) draw_hints(m, dl, D, bot);
    draw_quit(m, D);
    draw_leave(m, D);   // 2.2 MENU: the Back question (Android; nothing opens it elsewhere)
    // B / Backspace: from the page back to the rail, from the rail back to the game (a list or the question closes first: ImGui does that)
    if (!popup_now && !ms.popup_prev && m.binding.empty() && (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || (!io.WantTextInput && ImGui::IsKeyPressed(ImGuiKey_Backspace, false))) && !ImGui::IsAnyItemActive()) {
      const ImGuiWindow* nw = g.NavWindow; const bool in_page = nw && std::strstr(nw->Name, "##page") != nullptr;
      if (in_page) ms.focus_rail = true; else m.toggle();
    }
    if (m.esc_close) { ImGui::ClosePopupsExceptModals(); m.esc_close = false; }   // Esc on a list (SettingsMenu::on_key); the question closed itself above
    ms.popup_prev = popup_now;
  }
  ImGui::End();
  ImGui::PopStyleColor(n_cols); ImGui::PopStyleVar(n_vars); ImGui::PopFont();
#if defined(__ANDROID__)
  m.touch_scroll = 0; m.touch_cancel = false; m.touch_scrolled = false;
#endif
}
}  // namespace nui

// Once a frame: the toast, then the menu when it is open.
inline void nimbus_menu_frame(SettingsMenu& m, const HudMetrics& hm) {
  using namespace nui;
  State& st = S(); const ImVec2 D = ImGui::GetIO().DisplaySize;
  if (m.hud && m.hud->resolution) m.hud->res_text = m.resolution_text();   // the performance overlay's Res row (drawn the next frame)
  st.s = pick_scale(D, m.settings.get("menu_scale", 100));
  if (!m.toast.empty()) {
    const auto now = std::chrono::steady_clock::now();
    if (now <= m.toast_until) { const float left = std::chrono::duration<float>(m.toast_until - now).count(); toast(ImGui::GetForegroundDrawList(), m.toast.c_str(), D, std::min(1.f, left / 0.3f)); }
  }
  const bool just_opened = m.open && !m.was_open; m.was_open = m.open;
  if (m.end_on) draw_end(m, D);   // 2.2 MENU: the session-end reason, until OK (over the menu too)
  if (!m.open) return;
  draw_menu(m, hm, just_opened);
}
}  // namespace nimbus::sagas
