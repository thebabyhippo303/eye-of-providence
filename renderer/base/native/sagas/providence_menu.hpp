// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// F1 / Escape, controller menu or the touch eye. Keep the page numbers,
// host actions and saved keys in SettingsMenu independent of presentation.
// Arrow keys and the D-pad move, A / Enter selects, B / Backspace returns,
// and the shoulder buttons or brackets change pages.
#include "providence_ui.hpp"
#include "pause_notice.hpp"
#include "../../include/nimbus/dev_env.hpp"   // 2.2 NOPROF: the stills switches below, NULL in a final release renderer
#include "local2.hpp"   // 2.2: local2_player() for the quit dialog's wording (a LOCAL 2 PLAYERS window is not online)
#include <SDL3/SDL_video.h>
namespace nimbus::sagas {
namespace nui {
// Pages in rail order. `old` = the page number of the earlier menus (SettingsMenu::page, SAGAS_MENU_OPEN, scripts), kept as its meaning.
struct PageDef { int old; const char* name; int icon; };
inline constexpr PageDef kPages[] = {{0, "Video", kIcDisplay}, {9, "AI", kIcSpark}, {1, "Performance", kIcGauge}, {5, "Audio", kIcSpeaker}, {3, "Controls", kIcPad},
                                     {4, "Shortcuts", kIcKeys}, {2, "Saves", kIcSave}, {6, "Cheats", kIcCode}, {7, "Online", kIcOnline}, {8, "About", kIcInfo}};
inline constexpr int kPageCount = int(sizeof kPages / sizeof kPages[0]);
struct MenuState { bool popup_prev = false, focus_rail = false, want_quit = false, want_leave = false; };   // want_leave: 2.2 MENU, the Back question (Android)
inline MenuState& M() { static MenuState s; return s; }
inline bool any_popup() { return ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel); }
}  // namespace nui

// All bakes precede the first frame. Each window owns a fresh ImGui atlas.
inline void providence_menu_init(SettingsMenu& m) {
  using namespace nui;
  S() = {};
  M() = {};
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
  if (atlas.Fonts.empty()) atlas.AddFontDefault();
  const int ms = m.settings.get("menu_scale", 100);
  build_fonts(atlas, menu_scale(d0, ms));
  // Startup and the menu share the same regular and bold text faces.
  bake(atlas, kBold, 48.f);
  bake(atlas, kReg, 24.f);
  if (did) if (const SDL_DisplayMode* dm = SDL_GetCurrentDisplayMode(did); dm && dm->w > 64 && dm->h > 64 && (std::abs(dm->w - int(d0.x)) > 32 || std::abs(dm->h - int(d0.y)) > 32)) build_fonts(atlas, menu_scale(ImVec2(float(dm->w), float(dm->h)), ms));
  if (atlas.TexDesiredWidth < 2048 && menu_scale(d0, ms) > 2.6f) atlas.TexDesiredWidth = 2048;   // a 4K screen: a wider atlas instead of a very tall one
  std::fprintf(stderr, "[menu] Eye of Providence: scale %.2f, %zu + %zu text sizes, touch %d density %.2f\n", double(menu_scale(d0, ms)), st.face[0].size(), st.face[1].size(), int(st.touch), double(st.density));
}

namespace nui {
inline const char* console_label(input::System s) {
  switch (s) { case input::System::GBA: return "GBA"; case input::System::PSP: return "PSP"; case input::System::PS2: return "PS2"; default: return "GAMECUBE"; }
}
inline void draw_topbar(SettingsMenu& m, ImDrawList* dl, ImVec2 d, const MenuLayout& l,
                        const PageDef& page) {
  const float left=l.rail+l.inset, cy=l.top*.5f;
  const float available=d.x-left-l.inset;
  const bool narrow=available<U(530);
  const float bh=std::max(U(36),min_touch()), gap=U(9);
  float right=d.x-l.inset;
  auto control=[&](const char* id, const char* label, float width, int ic, bool primary, bool danger) {
    right-=U(width);
    ImGui::SetCursorScreenPos({right,cy-bh*.5f});
    const bool hit=button(id,label,{U(width),bh},primary,ic,danger);
    right-=gap;
    return hit;
  };
  if(control("##resume","RESUME",narrow?74:105,kIcPlay,true,false))m.toggle();
  if(control("##quit","QUIT",narrow?51:78,kIcPower,false,true))M().want_quit=true;
#if defined(__ANDROID__)
  // Never background a live online peer while its lockstep partners wait.
  if(!(m.netplay.active()&&!local2_player()) &&
     control("##library","LIBRARY",narrow?72:100,kIcGrid,false,false))m.library_request=true;
#endif
  const char* system=console_label(m.input_system());
  const float title=right-left < U(169) ? 19.f : 26.f;
  const float name_end=text_fit(dl,kBold,title,left,cy+U(9),page.name,right-left,C(kIvory));
  const bool online=m.netplay.active(),paused=m.controls && m.controls->paused;
  const char* state=online ? (local2_player()?"LOCAL 2":"ONLINE") : paused?"PAUSED":"RUNNING";
  const unsigned accent=online||!paused?kMint:kGold;
  float x=tracked(dl,kSmall,1.35f,left,cy-U(16),system,C(kMint));
  const char* game=std::getenv("NIMBUS_GAME_TITLE");
  if (game && *game && right-x>U(82)) {
    eop::art::star(*dl,{x+U(12),cy-U(16)},U(3.8f),C(kGold));
    text_fit(dl,kReg,kSub,x+U(24),cy-U(16),game,right-x-U(28),C(kText2));
  }
  const float status_width=tracking_width(kSmall,1.f,state);
  if(right-name_end>status_width+U(44)) {
    const float x0=right-status_width-U(13);
    dot(dl,{x0-U(10),cy},U(3),accent);
    tracked(dl,kSmall,1.f,x0,cy,state,C(accent));
  }
  dl->AddLine({left,l.top-1},{d.x-l.inset,l.top-1},C(kLine));
}

inline void draw_hints(SettingsMenu& m, ImDrawList* dl, ImVec2 d, float bottom) {
  if(bottom<=0)return;
  dl->AddRectFilled({0,d.y-bottom},d,C(kDeep));
  dl->AddLine({0,d.y-bottom},{d.x,d.y-bottom},C(kLine));
  const float cy=d.y-bottom*.5f;
  float x=U(18);
  const std::string hk=upper(m.hotkey_name("hotkey:menu","F1"));
  const bool short_form=d.x<U(735);
  x=hint(dl,x,cy,"A","ENTER","Choose");
  x=hint(dl,x,cy,"B","BACKSPACE","Back");
  x=hint(dl,x,cy,"LB RB","[  ]","Pages");
  if (!short_form) x=hint(dl,x,cy,"LEFT RIGHT","LEFT RIGHT","Change value");
  if (x<d.x-U(88))hint(dl,x,cy,"MENU",short_form?"ESC":(hk+" / ESC").c_str(),"Resume");
}

// Android's Back button offers continuing, returning to the library (the game stays paused in
// the background, RESUME on its card continues it) or quit (the game ends). The menu's QUIT keeps its own two-way question (draw_quit).
inline void draw_leave(SettingsMenu& m, ImVec2 D) {
  State& st = S(); MenuState& ms = M();
  if (ms.want_leave) { ImGui::OpenPopup("##eop-leave"); ms.want_leave = false; }
  const float w = std::min(D.x - U(40), U(520)); ImGui::SetNextWindowPos(ImVec2(D.x * 0.5f, D.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f)); ImGui::SetNextWindowSize(ImVec2(w, 0));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, U(9)); ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, std::max(1.f, U(1.5f))); ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(U(24), U(22)));
  ImGui::PushStyleColor(ImGuiCol_PopupBg, V(kSurf)); ImGui::PushStyleColor(ImGuiCol_Border, V(kGold, 0.75f)); ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, V(kDim, kDimAlpha));
  if (ImGui::BeginPopupModal("##eop-leave", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize)) {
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
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, U(9)); ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, std::max(1.f, U(1.5f))); ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(U(24), U(22)));
  ImGui::PushStyleColor(ImGuiCol_WindowBg, V(kSurf)); ImGui::PushStyleColor(ImGuiCol_Border, V(kGold, 0.75f));
  if (ImGui::Begin("##eop-end", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoNav)) {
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
  if (ms.want_quit) { ImGui::OpenPopup("##eop-quit"); ms.want_quit = false; }
  const float w = std::min(D.x - U(40), U(440)); ImGui::SetNextWindowPos(ImVec2(D.x * 0.5f, D.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f)); ImGui::SetNextWindowSize(ImVec2(w, 0));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, U(9)); ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, std::max(1.f, U(1.5f))); ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(U(24), U(22)));
  ImGui::PushStyleColor(ImGuiCol_PopupBg, V(kSurf)); ImGui::PushStyleColor(ImGuiCol_Border, V(kGold, 0.75f)); ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, V(kDim, kDimAlpha));
  if (ImGui::BeginPopupModal("##eop-quit", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize)) {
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
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(U(8), U(3))); ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, std::max(3.f, U(4))); ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarRounding, U(2));
  ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.f); ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, U(10)); ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(U(10), U(8)));
  const int n_vars = 9;
  ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0)); ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, ImVec4(0, 0, 0, 0)); ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, V(kMint, 0.52f));
  ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, V(kText3, 0.8f)); ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabActive, V(kText2, 0.9f)); ImGui::PushStyleColor(ImGuiCol_Text, V(kText));
  ImGui::PushStyleColor(ImGuiCol_FrameBg, V(kDeep, 0.95f)); ImGui::PushStyleColor(ImGuiCol_Border, V(kLine, 0.9f)); ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
  const int n_cols = 9;
  ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always); ImGui::SetNextWindowSize(D, ImGuiCond_Always);
  if (m.focus_menu || just_opened) { ImGui::SetNextWindowFocus(); m.focus_menu = false; ms.focus_rail = true; }
  const ImGuiWindowFlags wf = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoCollapse |
                              ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoBackground;
  if (ImGui::Begin("##eop-menu", nullptr, wf)) {
#if defined(__ANDROID__)
    if (m.touch_cancel) ImGui::ClearActiveID();   // a swipe that started on a row scrolls; it never presses the row
#endif
    ImDrawList* dl = ImGui::GetWindowDrawList();
    // which pages this game has (SettingsMenu::page_listed: only what its console reads)
    if (m.force_tab >= 0) { m.page = std::clamp(m.force_tab, 0, 9); m.force_tab = -1; }
    int vis[kPageCount], nvis = 0;
    for (int i = 0; i < kPageCount; i++) if (m.page_listed(kPages[i].old)) vis[nvis++] = i;
    int cur = 0; { bool found = false; for (int j = 0; j < nvis; j++) if (kPages[vis[j]].old == m.page) { cur = j; found = true; } if (!found) m.page = kPages[vis[0]].old; }
    const bool popup_now = any_popup();
    if (!popup_now && !ms.popup_prev && !m.pad_nav_locked()) {
      int step = 0; const bool typing = io.WantTextInput;   // "[" and "]" turn the pages on a keyboard
      if (ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) || (!typing && ImGui::IsKeyPressed(ImGuiKey_LeftBracket, false))) step = -1;
      if (ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) || (!typing && ImGui::IsKeyPressed(ImGuiKey_RightBracket, false))) step = 1;
      if (step) { cur = (cur + nvis + step) % nvis; m.page = kPages[vis[cur]].old; ms.focus_rail = true; }
    }
    const MenuLayout l=layout(D,nvis);
    panorama(dl,D,l);
    const float left=U(10), width=l.rail-2*left;
    const float rail_y=l.hero+U(7), rail_h=std::max(U(32),D.y-l.bottom-rail_y-U(5));
    ImGui::SetCursorScreenPos({left,rail_y});
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,{0,0});
    ImGui::BeginChild("##rail",{width,rail_h},ImGuiChildFlags_NavFlattened,
                      ImGuiWindowFlags_NoBackground|ImGuiWindowFlags_NoScrollbar);
#if defined(__ANDROID__)
    m.touch_scroll_child();
#endif
    ImDrawList* rail=ImGui::GetWindowDrawList();
    for (int j=0;j<nvis;++j) {
      const int i=vis[j];
      ImGui::PushID(i);
      const ImVec2 pos=ImGui::GetCursorScreenPos();
      const ImVec2 end{pos.x+width,pos.y+l.tab};
      if (ImGui::InvisibleButton("##pg",{width,l.tab},ImGuiButtonFlags_EnableNav)) {
        if (m.page != kPages[i].old && !m.binding.empty()) { m.show_toast("Binding cancelled"); m.finish_pad_bind(); }
        m.page=kPages[i].old; cur=j;
      }
      const bool selected=j==cur;
      if (ms.focus_rail && selected) {
        ImGui::SetKeyboardFocusHere(-1);
        if(pos.y<rail_y || end.y>rail_y+rail_h)ImGui::SetScrollHereY(.5f);
        ms.focus_rail=false;
      }
      const bool foc=focus_visible(), hot=ImGui::IsItemHovered()||foc;
      if (ImGui::IsRectVisible(pos,end)) {
        const float cy=pos.y+l.tab*.5f, x=pos.x, pad=U(1);
        const ImVec2 a{x,pos.y+pad}, b{end.x,end.y-pad};
        if(selected) {
          rr(rail,a,b,U(5),C(0x22304D));
          rail->AddRectFilled({x,cy-U(10)},{x+U(2),cy+U(10)},C(kGold));
          if(!l.icons)eop::art::star(*rail,{b.x-U(16),cy},U(5),C(kGold));
        } else if(hot) rr(rail,a,b,U(5),C(kSurf2,.73f));
        if(foc)focus_ring(rail,a,b,U(5));
        const float ix=l.icons ? x+width*.5f : x+U(21);
        icon(rail,kPages[i].icon,{ix,cy},U(16),C(selected?kGold:hot?kMint:kText3));
        if(!l.icons)text(rail,kBold,14.f,x+U(41),cy,kPages[i].name,C(selected?kIvory:hot?kText:kText2));
      }
      ImGui::PopID();
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    draw_topbar(m,dl,D,l,kPages[vis[cur]]);
    const float px0=l.rail+l.inset-U(4), pw=D.x-px0-l.inset+U(16),
                ph=std::max(U(32),D.y-l.top-l.bottom);
    ImGui::SetCursorScreenPos({px0,l.top});
    ImGui::PushID(m.page);
    ImGui::BeginChild("##page", ImVec2(pw, ph), ImGuiChildFlags_NavFlattened, ImGuiWindowFlags_NoBackground);
#if defined(__ANDROID__)
    m.touch_scroll_child();
#endif
    { const float sb = ImGui::GetStyle().ScrollbarSize + U(6), avail = pw - sb; st.colw = std::min(avail-U(8), U(890)); st.colx = std::max(0.f, (avail - st.colw) * 0.5f);
      gap(5);
      switch (m.page) {
        case 0: m.page_video(); break;
        case 1: m.page_performance(hm); break;
        case 2: m.page_saves(); break;
        case 3: m.page_controls(); break;
        case 4: m.page_shortcuts(); break;
        case 5: m.page_audio(); break;
        case 6: m.page_cheats(); break;
        case 7: m.netplay.page(m.input_system() == input::System::PSP, m.game_id_text() == "UCES00422"); break;
        case 8: m.page_about(); break;
        case 9: m.page_ai(); break;
        default: m.page_about(); break;
      }
      gap(28); }
    ImGui::EndChild();
    ImGui::PopID();
    draw_hints(m,dl,D,l.bottom);
    draw_quit(m, D);
    draw_leave(m, D);   // 2.2 MENU: the Back question (Android; nothing opens it elsewhere)
    // B / Backspace: from the page back to the rail, from the rail back to the game (a list or the question closes first: ImGui does that)
    if (!popup_now && !ms.popup_prev && !m.pad_nav_locked() && (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || (!io.WantTextInput && ImGui::IsKeyPressed(ImGuiKey_Backspace, false))) && !ImGui::IsAnyItemActive()) {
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
inline void providence_menu_frame(SettingsMenu& m, const HudMetrics& hm) {
  using namespace nui;
  State& st = S(); const ImVec2 D = ImGui::GetIO().DisplaySize;
  if (m.hud && m.hud->resolution) m.hud->res_text = m.resolution_text();   // the performance overlay's Res row (drawn the next frame)
  if (D.x<=0 || D.y<=0) return;
  st.s=menu_scale(D,m.settings.get("menu_scale",100));
  const auto now = std::chrono::steady_clock::now();
  if (!m.toast.empty() && now <= m.toast_until) {
    const float left = std::chrono::duration<float>(m.toast_until - now).count(); toast(ImGui::GetForegroundDrawList(), m.toast.c_str(), D, std::min(1.f, left / 0.3f));
  } else {   // a message comes first; the pause notice returns after it
    toast(ImGui::GetForegroundDrawList(), pause_notice(m.key_paused, m.open || m.end_on, m.netplay.active(), m.hotkey_name("hotkey:pause", "P")).c_str(), D, 1.f);
  }
  const bool just_opened = m.open && !m.was_open; m.was_open = m.open;
  if (m.end_on) draw_end(m, D);   // 2.2 MENU: the session-end reason, until OK (over the menu too)
  if (!m.open) return;
  draw_menu(m, hm, just_opened);
}
}  // namespace nimbus::sagas
