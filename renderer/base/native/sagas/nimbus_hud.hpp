// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// nimbus_hud.hpp (2.0, MENU lane): the performance HUD in the launcher's chip / card look (nimbus_ui.hpp), the same rows,
// names, units and meanings for every game on every console, with one multiplayer block shown only in a session.
// Included at the end of settings_menu.hpp (it needs PerformanceHud, HudMetrics, NetplayView and SettingsMenu).
//
// What is shown comes from the settings the old overlay already stores (user/performance.ini: fps, speed, maximum, load,
// frametime, vi, size, corner; nothing is renamed):
//   compact pill   when only FPS and / or Speed are switched on:  "(dot) 60 FPS  100%"  (+ the ping in a session)
//   detailed card  otherwise: FPS, frame time, speed, max speed, three load bars, then the multiplayer block.
// Final builds (NIMBUS_FINAL_RELEASE, kHudBuildIdentity false) draw no core / renderer identity lines, as before.
//
// Cost: drawn straight into ImGui's background draw list (no window); no allocation per frame (fixed buffers; the two
// identity strings are made once); no pipeline, texture or font is created here.
#include "nimbus_ui.hpp"
#include "../../include/nimbus/dev_env.hpp"   // 2.2 NOPROF: NIMBUS_HUD_DEMO_NP (dev layout demo), NULL in a final release renderer
#include "connection_overlay.h"   // which session notice is showing at the top centre (the HUD steps under it instead of into it)
namespace nimbus::sagas {
namespace nui {
inline const NetplayView*& hud_netplay() { static const NetplayView* p = nullptr; return p; }
inline const SettingsMenu*& hud_menu() { static const SettingsMenu* p = nullptr; return p; }
// dev builds: the core and renderer under test, as the old overlay names them (benchmark labels first, then the
// package's labels, then this library's file name). Made once.
struct HudIdentity { std::string core, renderer; };
inline const HudIdentity& hud_identity() {
  static const HudIdentity id = [] {
    HudIdentity r;
    if (!kHudBuildIdentity) return r;
    auto upper = [](std::string s) { for (auto& ch : s) ch = char(std::toupper((unsigned char)ch)); return s; };
    auto cut = [](std::string s) { if (auto sp = s.find(" ("); sp != std::string::npos) s.resize(sp); return s; };
    if (const char* b = std::getenv("SAGAS_HUD_CORE"); b && *b) r.core = b;
    else if (const char* v = std::getenv("NIMBUS_CORE_VERSION"); v && *v) r.core = upper(cut(v));
    if (const char* b = std::getenv("SAGAS_HUD_RENDERER"); b && *b) r.renderer = b;
    else if (const char* v = std::getenv("NIMBUS_RENDERER_VERSION"); v && *v) r.renderer = upper(cut(v));
    else {
      void (*self)() = [] {}; Dl_info info{};
      if (dladdr(reinterpret_cast<void*>(self), &info) && info.dli_fname && *info.dli_fname) {
        char real[PATH_MAX]; std::string s;
#if defined(_WIN32)
        s = nimbus_host_fullpath(info.dli_fname, real, sizeof real) ? real : info.dli_fname;
#else
        s = realpath(info.dli_fname, real) ? real : info.dli_fname;
#endif
        if (auto sl = s.find_last_of("/\\"); sl != std::string::npos) s.erase(0, sl + 1);
        if (s.size() > 3 && s.compare(s.size() - 3, 3, ".so") == 0) s.resize(s.size() - 3);
        r.renderer = upper(s);
      }
    }
    if (r.core.size() > 22) r.core.resize(22);        // a hash-long label must not make the card as wide as the screen
    if (r.renderer.size() > 22) r.renderer.resize(22);
    return r;
  }();
  return id;
}
// Where the HUD must not sit: parts of a game's own picture that carry its map or gauges near a corner, as fractions of
// the game picture. One row per game (to move into the game table with the next renderer; announced to GS and TOUCH).
// Ridge Racer 2: the course map, (374,4)-(479,104) of 480x272 (TOUCH's measured box; the touch HUD's small map lies inside it).
struct HudKeepOut { const char* id; float x0, y0, x1, y1; };
inline constexpr HudKeepOut kHudKeepOut[] = {
  {"UCES00422", 374 / 480.f, 4 / 272.f, 479 / 480.f, 104 / 272.f},
  {"NPJH50107", 368 / 480.f, 0 / 272.f, 480 / 480.f, 124 / 272.f},
};
// The HUD box of this size for this corner, moved sideways (towards the middle) off any keep-out area of the running game.
inline ImVec2 hud_place(ImVec2 D, float W, float H, int corner, float margin) {
  const bool left = corner == 0 || corner == 2, bottom = corner >= 2;
  float x = left ? margin : D.x - margin - W; const float y = bottom ? D.y - margin - H : margin;
  const SettingsMenu* sm = hud_menu(); if (!sm) return ImVec2(x, y);
  const std::string id = sm->game_id_text(); if (id.empty()) return ImVec2(x, y);
  float asp = sm->content_aspect.load(std::memory_order_relaxed); if (asp <= 0.f) asp = 4.f / 3.f;
  float pw = D.x, ph = D.y; if (pw / ph > asp) pw = ph * asp; else ph = pw / asp;
  const float px = (D.x - pw) * 0.5f, py = (D.y - ph) * 0.5f;
  for (const HudKeepOut& k : kHudKeepOut) {
    if (id != k.id) continue;
    const float kx0 = px + k.x0 * pw, ky0 = py + k.y0 * ph, kx1 = px + k.x1 * pw, ky1 = py + k.y1 * ph;
    if (x < kx1 + margin && x + W > kx0 - margin && y < ky1 && y + H > ky0) x = left ? kx1 + margin : kx0 - margin - W;
  }
  x = std::clamp(x, margin, std::max(margin, D.x - margin - W));
  // a session notice ("Waiting for players", "Synchronizing" ...) owns the top centre while it shows (connection_overlay.hpp's box)
  float yy = y;
  if (!bottom && sm->netplay.active() && nimbus_connection_notice(1, sm->netplay.last.state, sm->controls && sm->controls->paused).icon != NIMBUS_CONNECTION_NONE) {
    const float sc = std::clamp(D.y / 720.f, .75f, 1.7f), nb = 20.f * sc + 46.f * sc, nhw = 190.f * sc;   // the notice: 20 px down, about 40 px high, at most about 380 px wide (scaled)
    if (x < D.x * 0.5f + nhw && x + W > D.x * 0.5f - nhw && y < nb) yy = nb + margin * 0.5f;
  }
  return ImVec2(x, yy);
}
inline unsigned grade_speed(double v) { return v >= 0.97 ? kGreen : v >= 0.85 ? kKi2 : kRed; }
inline unsigned grade_max(double v) { return v >= 1.5 ? kGreen : v >= 1.05 ? kKi2 : kRed; }
inline unsigned grade_load(double v) { return v < 0.6 ? kGreen : v < 0.85 ? kKi2 : kRed; }
inline unsigned grade_ping(double ms) { return ms < 0 ? kText3 : ms < 60 ? kGreen : ms < 120 ? kKi2 : kRed; }
#if !(defined(NIMBUS_FINAL_RELEASE) && NIMBUS_FINAL_RELEASE)
// Dev builds only: NIMBUS_HUD_DEMO_NP=<seats> fills the multiplayer block with made-up numbers, to look at its layout
// without a session. The block then carries the word DEMO. Never compiled into a final build.
inline bool hud_demo_np(NpStats& n) {
  static const int seats = [] { const char* e = NIMBUS_DEVENV("NIMBUS_HUD_DEMO_NP"); return e ? std::clamp(std::atoi(e), 0, 8) : 0; }();
  if (seats < 2) return false;
  n = NpStats{}; n.active = 1; n.is_host = 0; n.delay_fields = 4; n.peers = seats; n.ping_ms = 47; n.ping_p95_ms = 71; n.slot = 1; n.slot_count = seats;
  std::snprintf(n.state, sizeof n.state, "running"); std::snprintf(n.path, sizeof n.path, "relay"); n.relay_ms = 21; std::snprintf(n.relay_name, sizeof n.relay_name, "Kansas City");
  const double pings[4] = {47, -1, 63, 118}; for (int i = 0; i < 4 && i < seats; i++) { n.peer_ping_ms[i] = pings[i]; std::snprintf(n.peer_states[i], sizeof n.peer_states[i], "ok"); }
  return true;
}
#else
inline bool hud_demo_np(NpStats&) { return false; }
#endif
}  // namespace nui

inline void nimbus_hud_draw(PerformanceHud& h, const HudMetrics& m) {
  using namespace nui;
  const ImVec2 D = ImGui::GetIO().DisplaySize; if (D.x <= 0 || D.y <= 0) return;
  if (const SettingsMenu* sm = hud_menu(); sm && sm->open) return;   // the menu covers the screen and has its own state chip
  const bool loads = h.load && (m.load_cpu >= 0 || m.load_gx >= 0 || m.load_gpu >= 0);
  if (!(h.fps || h.speed || h.maximum || h.frametime || h.vi || loads)) return;
  ImDrawList* dl = ImGui::GetBackgroundDrawList();
  const float u = pick_scale(D, 100) * std::clamp(h.size, 0.5f, 3.f);   // pixels per dp of the HUD (the overlay size setting)
  const float lab = std::max(6.f, float(int(kHudLabel * u * kEm))), val = std::max(6.f, float(int(kHudValue * u * kEm)));   // the two baked sizes (nimbus_ui2_init)
  const float margin = std::round(10 * u);
  // the session, if any (one relaxed read of the menu's cached copy; nothing is fetched here)
  NpStats np{}; bool in_np = false, demo = false;
  if (hud_demo_np(np)) in_np = demo = true;
  else if (const NetplayView* v = hud_netplay(); v && v->active()) { np = v->last; in_np = true; }
  char t[96];

  // ---- compact: one pill
  if (!h.maximum && !loads && !h.frametime && !h.vi) {
    char a[24] = "", b[24] = "", c[24] = "";
    if (h.fps) std::snprintf(a, sizeof a, "%.0f FPS", m.fps);
    if (h.speed) { if (m.paused) std::snprintf(b, sizeof b, "PAUSED"); else std::snprintf(b, sizeof b, "%.0f%%", 100 * m.speed); }
    if (in_np) { if (np.ping_ms >= 0) std::snprintf(c, sizeof c, "%.0f ms", np.ping_ms); else std::snprintf(c, sizeof c, "-- ms"); }
    const float g = 8 * u, hh = std::round(24 * u), dotw = 20 * u;
    float w = 12 * u + dotw; for (const char* s : {a, b, c}) if (*s) w += text_w_px(kBold, val, s) + g; w += 3 * u;
    const ImVec2 at = hud_place(D, w, hh, h.corner, margin); const float x = at.x, y = at.y, cy = y + hh * 0.5f;
    rr(dl, ImVec2(x, y), ImVec2(x + w, y + hh), hh * 0.5f, C(kBar, 0.78f)); stroke(dl, ImVec2(x, y), ImVec2(x + w, y + hh), hh * 0.5f, u, C(kLine, 0.55f));
    dot(dl, ImVec2(x + 13 * u, cy), 3.5f * u, m.paused ? kText3 : grade_speed(m.speed));
    float tx = x + 12 * u + dotw - 4 * u;
    if (*a) tx = text_px(dl, kBold, val, tx, cy, a, C(kText)) + g;
    if (*b) tx = text_px(dl, kBold, val, tx, cy, b, C(m.paused ? kText2 : grade_speed(m.speed))) + g;
    if (*c) text_px(dl, kBold, val, tx, cy, c, C(grade_ping(np.ping_p95_ms >= 0 ? np.ping_p95_ms : np.ping_ms)));
    return;
  }

  // ---- detailed: a card of rows. Collected first (fixed storage), then measured and drawn.
  struct Row { const char* label; char value[64]; unsigned rgb; double bar; int kind; };   // kind 0 text, 1 bar, 2 rule, 3 small line, 4 head with dot
  Row rows[24]; int n = 0;
  auto add = [&](const char* label, const char* value, unsigned rgb, int kind = 0, double bar = -1) {
    if (n >= 24) return; Row& r = rows[n++]; r.label = label; std::snprintf(r.value, sizeof r.value, "%s", value); r.rgb = rgb; r.kind = kind; r.bar = bar;
  };
  const HudIdentity& id = hud_identity();
  if (!id.core.empty()) add("CORE", id.core.c_str(), kCyan, 3);
  if (!id.renderer.empty()) add("RENDERER", id.renderer.c_str(), kCyan, 3);
  if (h.fps) {
    std::snprintf(t, sizeof t, "%.1f", m.fps); add("FPS", t, kText);
    if (m.interp_fps >= 0) { std::snprintf(t, sizeof t, "+%.1f", m.interp_fps); add("IN-BETWEEN", t, kCyan); std::snprintf(t, sizeof t, "%.1f", m.fps + m.interp_fps); add("SHOWN", t, kText); }
  }
  if (h.frametime) { std::snprintf(t, sizeof t, "%.1f ms", m.fps > 0 ? 1000 / m.fps : 0); add("FRAME TIME", t, kText); }
  if (h.speed) { if (m.paused) add("SPEED", "PAUSED", kText2); else { std::snprintf(t, sizeof t, "%.0f%%", 100 * m.speed); add("SPEED", t, grade_speed(m.speed)); } }
  if (h.maximum) { if (m.max_speed > 0) { std::snprintf(t, sizeof t, "%.0f%%", 100 * m.max_speed); add("MAX SPEED", t, grade_max(m.max_speed)); } else add("MAX SPEED", "--", kText3); }
  if (h.vi) { std::snprintf(t, sizeof t, "%.1f Hz", m.vi_rate); add("SCREEN", t, kText); }
  if (loads) {
    add("", "", 0, 2);
    auto bar = [&](const char* name, double v) { if (v < 0) return; v = std::clamp(v, 0.0, 1.0); std::snprintf(t, sizeof t, "%.0f%%", 100 * v); add(name, t, kText, 1, v); };
    bar("GAME", m.load_cpu); bar("RENDER", m.load_gx); bar("GPU", m.load_gpu);
  }
  if (in_np) {
    add("", "", 0, 2);
    const bool running = !std::strcmp(np.state, "running");
    const bool bad = !std::strncmp(np.state, "DESYNC", 6) || !std::strcmp(np.state, "ended") || !std::strcmp(np.state, "refused") || std::strstr(np.state, "lost");
    const int seats = np.slot_count > 0 ? np.slot_count : std::max(2, np.peers);
    if (np.slot_count > 0) std::snprintf(t, sizeof t, "P%d OF %d", np.slot + 1, seats); else std::snprintf(t, sizeof t, "%s", np.is_host ? "HOST" : "GUEST");
    add(demo ? "ONLINE DEMO" : "ONLINE", t, running ? kGreen : bad ? kRed : kKi2, 4);
    if (!running && np.state[0]) { char s[40]; std::snprintf(s, sizeof s, "%s", np.state); for (char* p = s; *p; p++) *p = char(std::toupper((unsigned char)*p)); add("STATE", s, bad ? kRed : kKi2); }
    if (np.ping_ms >= 0) { if (np.ping_p95_ms >= 0) std::snprintf(t, sizeof t, "%.0f ms (peak %.0f)", np.ping_ms, np.ping_p95_ms); else std::snprintf(t, sizeof t, "%.0f ms", np.ping_ms); } else std::snprintf(t, sizeof t, "--");
    add("PING", t, grade_ping(np.ping_p95_ms >= 0 ? np.ping_p95_ms : np.ping_ms));
    // input delay: only where the session applies one (the PSP games relay the game's own traffic and apply none: inventory 7.4)
    { const SettingsMenu* sm = hud_menu(); const bool psp = sm && sm->input_system() == input::System::PSP;
      if (!psp) { std::snprintf(t, sizeof t, "%.0f ms", np.delay_fields * 16.68); add("INPUT DELAY", t, kText); } }
    if (!std::strcmp(np.path, "relay")) std::snprintf(t, sizeof t, "%s", np.relay_name[0] ? np.relay_name : "Relay");
    else if (!std::strcmp(np.path, "direct") || !std::strcmp(np.path, "punched")) std::snprintf(t, sizeof t, "Direct");
    else t[0] = 0;
    if (t[0]) add("ROUTE", t, kText);
    if (seats > 2) {   // the other seats' pings in seat order (no names, no addresses)
      int o = 0; t[0] = 0;
      for (int i = 0; i < 4 && i < seats; i++) { if (i == np.slot) continue;
        if (np.peer_ping_ms[i] >= 0) o += std::snprintf(t + o, sizeof t - size_t(o), "%sP%d %.0f", o ? "  " : "", i + 1, np.peer_ping_ms[i]);
        else o += std::snprintf(t + o, sizeof t - size_t(o), "%sP%d --", o ? "  " : "", i + 1);
        if (o >= int(sizeof t) - 12) break; }
      if (t[0]) add("OTHERS (ms)", t, kText2);
    }
  }
  if (!n) return;
  // measure
  const float padx = 9 * u, pady = 6 * u, rh = std::round(15.5f * u), small_h = std::round(13 * u), rule_h = std::round(7 * u), gap = 9 * u, bar_w = std::round(46 * u);
  float lw = 0, vw = text_w_px(kBold, val, "0000%"), hsum = 0; bool any_bar = false;
  for (int i = 0; i < n; i++) { const Row& r = rows[i];
    if (r.kind == 2) { hsum += rule_h; continue; }
    if (r.kind == 3) { hsum += small_h; continue; }
    hsum += rh; if (r.kind == 1) any_bar = true; }
  for (int i = 0; i < n; i++) { const Row& r = rows[i]; if (r.kind == 2 || r.kind == 3) continue;
    lw = std::max(lw, text_w_px(kBold, lab, r.label) + (r.kind == 4 ? 12 * u : 0));
    if (r.kind == 1) continue; }
  float w = 0;
  for (int i = 0; i < n; i++) { const Row& r = rows[i];
    if (r.kind == 0 || r.kind == 4) w = std::max(w, lw + gap + text_w_px(kBold, val, r.value));
    else if (r.kind == 1) w = std::max(w, lw + gap + bar_w + gap + vw);
    else if (r.kind == 3) w = std::max(w, text_w_px(kBold, lab, r.label) + 6 * u + text_w_px(kBold, lab, r.value)); }
  w = std::max(w, lw + gap + vw); (void)any_bar;
  const float W = std::round(w + 2 * padx), H = std::round(hsum + 2 * pady);
  const ImVec2 at = hud_place(D, W, H, h.corner, margin); const float x = at.x, y = at.y;
  rr(dl, ImVec2(x, y), ImVec2(x + W, y + H), 10 * u, C(kBar, 0.80f)); stroke(dl, ImVec2(x, y), ImVec2(x + W, y + H), 10 * u, u, C(kLine, 0.55f));
  float cy = y + pady; const float x0 = x + padx, x1 = x + W - padx;
  for (int i = 0; i < n; i++) { const Row& r = rows[i];
    if (r.kind == 2) { dl->AddRectFilled(ImVec2(x0, cy + rule_h * 0.5f - u * 0.5f), ImVec2(x1, cy + rule_h * 0.5f + u * 0.5f), C(kLine, 0.7f)); cy += rule_h; continue; }
    if (r.kind == 3) { text_px(dl, kBold, lab, x0, cy + small_h * 0.5f, r.label, C(kText3)); text_px(dl, kBold, lab, x1 - text_w_px(kBold, lab, r.value), cy + small_h * 0.5f, r.value, C(r.rgb, 0.9f)); cy += small_h; continue; }
    const float my = cy + rh * 0.5f; float lx = x0;
    if (r.kind == 4) { dot(dl, ImVec2(x0 + 4 * u, my), 3.2f * u, r.rgb); lx += 12 * u; }
    text_px(dl, kBold, lab, lx, my, r.label, C(r.kind == 4 ? kText : kText2));
    if (r.kind == 1) {
      const float bx = x0 + lw + gap, bh = std::round(4.5f * u);
      rr(dl, ImVec2(bx, my - bh * 0.5f), ImVec2(bx + bar_w, my + bh * 0.5f), bh * 0.5f, C(0xFFFFFF, 0.14f));
      if (r.bar > 0.004) rr(dl, ImVec2(bx, my - bh * 0.5f), ImVec2(bx + std::max(bh, bar_w * float(r.bar)), my + bh * 0.5f), bh * 0.5f, C(grade_load(r.bar)));
    }
    text_px(dl, kBold, val, x1 - text_w_px(kBold, val, r.value), my, r.value, C(r.kind == 4 ? kText2 : r.rgb));
    cy += rh;
  }
}
}  // namespace nimbus::sagas
