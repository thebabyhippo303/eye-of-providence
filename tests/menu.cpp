// SPDX-License-Identifier: GPL-3.0-only
// Exercise the actual menu art, controls and performance HUD without a window.
#include "../renderer/base/native/sagas/performance_hud.hpp"
#include "../renderer/base/native/sagas/rumble_settings.hpp"
#include <cstdio>
#include <cstdlib>
#include <string_view>

namespace {
using namespace nimbus::sagas;
namespace ui = nimbus::sagas::nui;

void check(bool value, const char* what) {
  if (!value) {
    std::fprintf(stderr, "EoP UI: %s\n", what);
    std::exit(1);
  }
}

void check_art(const ImDrawList& list, ImVec2 display, bool hud) {
  bool gold = false, mint = false, ivory = false;
  for (const auto& v : list.VtxBuffer) {
    check(std::isfinite(v.pos.x) && std::isfinite(v.pos.y), "invalid art geometry");
    if (hud) {
      check(v.pos.x >= 0 && v.pos.y >= 0 && v.pos.x <= display.x && v.pos.y <= display.y,
            "performance overlay outside window");
    }
    gold |= v.col == eop::art::gold;
    mint |= v.col == eop::art::mint;
    ivory |= v.col == eop::art::ivory;
    check(v.col != IM_COL32(255,146,32,255), "launcher orange in session UI");
  }
  check(gold && mint && ivory, "missing eye colors");
  check(list.VtxBuffer.Size < 32768, "art exceeds draw budget");
}

void menu(ImVec2 display, int percent, bool touch) {
  auto& state = ui::S();
  state.s = ui::menu_scale(display,percent);
  state.touch = touch;
  state.density = touch ? 2.625f : 1.f;
  ImGui::GetIO().DisplaySize = display;
  ImGui::NewFrame();
  auto* dl = ImGui::GetBackgroundDrawList();
  const auto layout = ui::layout(display,9);
  check(layout.rail > 0 && layout.rail < display.x*.33f, "rail blocks controls");
  check(layout.top + layout.bottom + ui::row_h(true) < display.y, "page hidden");
  check(layout.hero + layout.tab < display.y, "no room for navigation");
  check(layout.tab >= ui::min_touch(), "touch target too small");
  if (percent == 100 && display.x >= display.y && !touch)
    check(!layout.icons, "unexpected compact rail");
  ui::panorama(dl,display,layout);
  check_art(*dl,display,false);
  const float left = layout.rail + layout.inset;
  ImGui::SetNextWindowPos({left,layout.top});
  ImGui::SetNextWindowSize({display.x-left,display.y-layout.top-layout.bottom});
  ImGui::Begin("##page",nullptr,ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings);
  state.colw = ImGui::GetContentRegionAvail().x;
  state.colx = ImGui::GetCursorPosX();
  bool flag=true;
  int speed=100;
  ui::head("SPEED");
  ui::slider_row("##speed",ui::kIcGauge,"Game speed","100% is normal speed",&speed,0,400,"%d%%");
  ui::toggle_row("##pause",ui::kIcPause,"Pause in menu",nullptr,&flag);
  check(speed==100 && flag, "painting changed a setting");
  const std::string label = ui::fit(ui::kBold,ui::kTitle,"Répéter le réglage",ui::U(55));
  check(ui::text_w(ui::kBold,ui::kTitle,label.c_str()) <= ui::U(55)+1, "clipped text");
  ImGui::End();
  ImGui::Render();
}

void overlay(ImVec2 display, int corner, float size, bool touch) {
  ui::S().touch=touch;
  ImGui::GetIO().DisplaySize=display;
  ImGui::NewFrame();
  auto* dl=ImGui::GetBackgroundDrawList();
  PerformanceHud hud;
  hud.fps=hud.maximum=hud.speed=hud.load=false;
  hud.corner=corner;
  hud.size=size;
  HudMetrics m;
  m.fps=59.94;
  hud.draw(m);
  check(dl->VtxBuffer.empty(),"standalone overlay visible before opt-in");
  bool enabled=true;
  hud.toggle(enabled);
  check(enabled && hud.quick_fps && !hud.has_rows(),"F3 changed saved preferences");
  hud.draw(m);
  check_art(*dl,display,true);
  check(dl->VtxBuffer.Size < 512,"quick readout too expensive");
  const auto count=dl->VtxBuffer.Size;
  hud.toggle(enabled);
  hud.draw(m);
  check(dl->VtxBuffer.Size==count,"F3 did not hide quick readout");
  hud.fps=hud.speed=hud.maximum=hud.load=hud.frametime=hud.vi=hud.resolution=true;
  hud.res_text="1920x1440";
  m.target_fps=(corner%3)==0?60.0:(corner%3)==1?30.0:0.0;
  m.speed_reported=true;
  m.speed=1;
  m.max_speed=1.47;
  m.vi_rate=59.94;
  m.interp_fps=30;
  m.np_active=true;
  m.np_ping=43;
  m.np_p95=87;
  m.np_delay=2;
  m.load_cpu=.98;
  m.load_gx=.71;
  m.load_gpu=.25;
  hud.draw(m);
  check_art(*dl,display,true);
  check(dl->VtxBuffer.Size>count && hud.size==size && !hud.fit_pass,"overlay fit leaked into settings");
  hud.toggle(enabled);
  check(!enabled && hud.has_rows(),"configured overlay did not switch off");
  hud.toggle(enabled);
  check(enabled && !hud.quick_fps,"configured overlay did not switch on");
  ImGui::Render();
}
} // namespace

int main() {
  ImGui::CreateContext();
  auto& io=ImGui::GetIO();
  io.IniFilename=nullptr;
  io.Fonts->AddFontDefault();
  ui::build_fonts(*io.Fonts,1.f);
  ui::build_fonts(*io.Fonts,2.f);
  check(io.Fonts->Build(),"font atlas");
  check(PerformanceHud::normalize_renderer_label("/opt/eop/lib/libsagas_live_graphics.so") == "LIBSAGAS_LIVE_GRAPHICS",
        "linux renderer stem");
  check(PerformanceHud::normalize_renderer_label("C:\\Users\\test\\bin\\libsagas_live_graphics.dll") == "LIBSAGAS_LIVE_GRAPHICS",
        "windows renderer backslash dll stem");
  check(PerformanceHud::normalize_renderer_label("C:/Users/test/bin/sagas_live_graphics.DLL") == "SAGAS_LIVE_GRAPHICS",
        "windows renderer slash dll stem");
  check(PerformanceHud::is_standard_renderer_label(
            PerformanceHud::normalize_renderer_label("C:\\eop\\bin\\libsagas_live_graphics.dll")),
        "standard windows dll hidden");
  check(!PerformanceHud::is_standard_renderer_label(
            PerformanceHud::normalize_renderer_label("C:\\eop\\bin\\v5r-nofifo.dll")),
        "custom windows dll shown");
  check(nimbus::sagas::g_rumble_enabled.load() == 1, "rumble enabled default");
  check(nimbus::sagas::g_rumble_strength.load() == 33, "rumble strength default");
  check(nimbus::sagas::g_rumble_device.load() == 0, "rumble device default");
  for (ImVec2 d : {ImVec2(640,480),ImVec2(1280,720),ImVec2(720,1280),ImVec2(2560,1080)}) {
    for (bool touch : {false,true}) {
      for (int percent : {75,100,200}) menu(d,percent,touch);
      for (int corner=0;corner<4;++corner)
        for (float s : {.5f,1.f,3.f}) overlay(d,corner,s,touch);
    }
  }
  ImGui::DestroyContext();
}
