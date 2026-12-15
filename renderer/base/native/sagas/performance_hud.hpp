// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// performance_hud.hpp: the performance overlay of every game (F3 shows or hides it; the game menu's Performance page sets what it shows).
// Show CPU, GPU and GX measurements in the game
// menu's launcher look (nimbus_ui.hpp: the launcher's palette, the Lato faces already in the atlas, a stat card with rounded corners) instead
// of the 1.x 7x12 retro panel. Everything the overlay showed is still there, from the same metrics (HudMetrics, filled by live_graphics.cpp
// metrics()), behind the same switches and saved keys (<user>/performance.ini: fps speed maximum load frametime vi resolution size corner):
// the build identity (Core / Renderer, test and dev builds only), the online Ping row, FPS (with Interp / Shown while frame interpolation
// is on), Frame time, Speed (or Paused), Max speed, the screen rate (the old "VI" row), the internal resolution (it printed a constant
// "640x480"; now the real one, which the menu computes per console) and the CPU / GX / GPU load bars, which are now always three rows
// ("--" until a load is measured). No window: one card drawn into ImGui's background draw list, below the menu and every ImGui window as
// the old window was; no pipeline, shader, texture or font of its own. The 1.x F3 settings window (unreachable since 1.9: live_graphics.cpp
// sets f3_settings = false) and the 2.0 NIMBUS_UI2 dev hooks are gone.
#include <cstdlib>
#include <climits>
#if defined(_WIN32)
#include "host.h" // platform/windows/compat: native module/path/wait boundary
#else
#include <dlfcn.h>
#endif
#include <imgui.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <string>
#include "retro_theme.hpp"   // hud.font: the 7x12 face the loading screen draws with (live_graphics.cpp draw_loading); set by the menu's init
#include "nimbus_ui.hpp"     // the look: the launcher's palette, faces and shapes
namespace nimbus::sagas {
#include "hud_font.inc"      // Roboto Medium: init_font()'s face, the loading screen's fallback when the 7x12 face cannot be built

// the folder of the game menu's settings.ini and of performance.ini. NIMBUS_SETTINGS_DIR is set only by the start code of a GBA
// game on the unlocked single-player save (that session has an output folder of its own, because the pinned GBA host keeps its working save at
// <out>/save.sav): the player's settings stay one file for both saves. Unset, on every other start: <output>/user as before.
inline std::string settings_dir(const std::string& user){const char* d=std::getenv("NIMBUS_SETTINGS_DIR");return d&&*d?std::string(d):user;}

// final release renderers (CMake NIMBUS_FINAL_RELEASE=ON, set by the release chain) draw no Core / Renderer
// identity lines; test and dev builds keep them. The marker string lets the release gate read which kind a packaged library is.
#if defined(NIMBUS_FINAL_RELEASE) && NIMBUS_FINAL_RELEASE
inline constexpr bool kHudBuildIdentity=false;
inline constexpr const char kRendererFinalMarker[]="NIMBUS_RENDERER_FINAL=1";   // printed once per launch (load_settings)
#else
inline constexpr bool kHudBuildIdentity=true;
inline constexpr const char kRendererFinalMarker[]="NIMBUS_RENDERER_FINAL=0";
#endif

// What the overlay shows. Loads are busy fractions of wall time (0..1, or <0
// when unknown) for the game CPU thread, the GX command thread and the GPU
// submission thread. max_speed is the game speed the slowest of them could
// sustain if pacing were off.
struct HudMetrics {
 double fps=0,speed=0,max_speed=0,vi_rate=0;bool paused=false;
 double load_cpu=-1,load_gx=-1,load_gpu=-1;
 double interp_fps=-1;  // in-between pictures per second while frame interpolation is on (-1: off)
 // Nimbus Netplay (sagas_gx_netplay_stats): a session is on; its ping and input delay. Off: the row is not drawn.
 bool np_active=false;double np_ping=-1,np_p95=-1;int np_delay=0;char np_via[56]{};   // np_via: "via Kansas City 41 ms" / "direct" / "4P" tail
};

struct PerformanceHud {
 bool fps=true,speed=true,maximum=true,load=true,frametime=false,vi=false,resolution=false,loaded=false;
 bool f3_settings=true;   // kept for live_graphics.cpp, which sets it false at start (the 1.x F3 settings window it switched is gone)
 bool fit_pass=false;   // 2.2 LOCALPLAY: drawing the card a second time, scaled down to fit a bar
 float picture_aspect=0.f;   // 2.2 LOCALPLAY: the shape of the game picture in the window (0 = unknown): the card moves off the picture when the other bar has room
 float game_aspect=0.f;std::string game_id;   // per-game corner keep-out (map / radar / timer)
 float size=1.f;int corner=1;std::string path;ImFont* font=nullptr;
 std::string res_text;    // the internal resolution now ("1920x1344"), written by the menu every frame while the Res row is on
 static constexpr float kFontPx=32.f;   // the size init_font() bakes Roboto at (live_graphics.cpp's loading screen scales from it)

 // Call once the ImGui context exists, before the first frame builds the atlas.
 void init_font(){
  if(font)return;
  auto& fonts=*ImGui::GetIO().Fonts;
  if(fonts.Fonts.empty())fonts.AddFontDefault();  // keep the default UI font first
  ImFontConfig cfg;cfg.FontDataOwnedByAtlas=false;cfg.OversampleH=2;cfg.OversampleV=2;
  std::snprintf(cfg.Name,sizeof cfg.Name,"Roboto Medium (HUD)");
  font=fonts.AddFontFromMemoryTTF(const_cast<unsigned char*>(kHudFontTtf),int(sizeof kHudFontTtf),kFontPx,&cfg);
 }
 void load_settings(const std::string& user){
  if(loaded)return;loaded=true;std::fprintf(stderr,"[hud] %s\n",kRendererFinalMarker);path=settings_dir(user)+"/performance.ini";std::ifstream in(path);std::string line;
  while(std::getline(in,line)){auto p=line.find('=');if(p==std::string::npos)continue;auto key=line.substr(0,p);int value=0;try{value=std::stoi(line.substr(p+1));}catch(...){continue;}
   if(key=="fps")fps=value!=0;else if(key=="speed")speed=value!=0;else if(key=="maximum")maximum=value!=0;else if(key=="load")load=value!=0;else if(key=="frametime")frametime=value!=0;else if(key=="vi")vi=value!=0;else if(key=="resolution")resolution=value!=0;else if(key=="size")size=std::clamp(value,50,300)/100.f;else if(key=="corner")corner=std::clamp(value,0,3);
  }
 }
 void save(){std::ofstream out(path);out<<"fps="<<fps<<"\nspeed="<<speed<<"\nmaximum="<<maximum<<"\nload="<<load<<"\nframetime="<<frametime<<"\nvi="<<vi<<"\nresolution="<<resolution<<"\nsize="<<int(std::lround(size*100))<<"\ncorner="<<corner<<'\n';}

 // The launcher's good / fair / poor colours (the thresholds are the 1.x overlay's).
 static unsigned grade(double v,double good,double fair){return v>=good?nui::kGreen:v>=fair?nui::kKi2:nui::kRed;}
 static unsigned load_rgb(double v){return v<0.6?nui::kGreen:v<0.85?nui::kKi2:nui::kRed;}

 // Benchmarks name the CPU core under test (SAGAS_HUD_CORE, set by run.sh / abc.sh); otherwise the core this build runs (NIMBUS_CORE_VERSION from
 // the host: build-info label or the core folder name, e.g. "C15B (2a24f10b)" -> "C15B"), so the overlay always says which core is playing.
 static const std::string& core_label(){static const std::string s=[]{
   const char* b=std::getenv("SAGAS_HUD_CORE");if(b&&*b)return std::string(b);
   const char* v=std::getenv("NIMBUS_CORE_VERSION");if(!v||!*v)return std::string();
   std::string t(v);if(auto sp=t.find(" (");sp!=std::string::npos)t.resize(sp);
   for(auto& ch:t)ch=char(std::toupper((unsigned char)ch));return t;}();return s;}
 // The renderer drawing, like the core: benchmarks name the build under test (SAGAS_HUD_RENDERER, set by the nimbus-bench runners); otherwise the
 // package's label (NIMBUS_RENDERER_VERSION, as the menu's About page shows); otherwise this library's own file name with links resolved
 // (backend-v2-newest.so -> V5R-NOFIFO), so the overlay always says which renderer is playing.
 static const std::string& renderer_label(){static const std::string s=[]{
   const char* b=std::getenv("SAGAS_HUD_RENDERER");if(b&&*b)return std::string(b);
   std::string t;
   if(const char* v=std::getenv("NIMBUS_RENDERER_VERSION");v&&*v){t=v;if(auto sp=t.find(" (");sp!=std::string::npos)t.resize(sp);}
   else{void(*self)()=[]{};Dl_info info{};
    if(dladdr(reinterpret_cast<void*>(self),&info)&&info.dli_fname&&*info.dli_fname){
     char real[PATH_MAX];
#if defined(_WIN32)
     t=nimbus_host_fullpath(info.dli_fname,real,sizeof real)?real:info.dli_fname;
#else
     t=realpath(info.dli_fname,real)?real:info.dli_fname;
#endif
     if(auto sl=t.rfind('/');sl!=std::string::npos)t.erase(0,sl+1);
     if(t.size()>3&&t.compare(t.size()-3,3,".so")==0)t.resize(t.size()-3);}}
   for(auto& ch:t)ch=char(std::toupper((unsigned char)ch));return t;}();return s;}

 // Once a frame while the overlay is on (live_graphics.cpp overlay(); F3 hides it there).
 void draw(const HudMetrics& m){
  const bool loads=load;   // 2.2: CPU, GX and GPU are always three rows while the load bars are on ("--" until measured)
  if(!(fps||speed||maximum||frametime||vi||resolution||loads))return;
  const ImVec2 D=ImGui::GetIO().DisplaySize;if(D.x<1.f||D.y<1.f)return;
  // Sizes in the launcher's dp at this window (its own rule, not the menu's text size setting) times the overlay size setting (50-300 %)
  const float s=nui::pick_scale(D,100)*size;auto u=[s](float dp){return dp*s;};
  const float pv=std::max(8.f,std::round(nui::kTitle*nui::kEm*s)),pl=std::max(7.f,std::round(nui::kSub*nui::kEm*s));   // values: bold 15 dp (a launcher row title); names: regular 12.5 dp
  ImFont* fv=nui::font(nui::kBold,pv);ImFont* fl=nui::font(nui::kReg,pl);
  // The rows, top to bottom as before: the build identity (test and dev builds), the online row, then the figures that are switched on
  struct Row{const char* name;char value[120];unsigned rgb;};Row rows[11];int n=0;
  auto row=[&](const char* name,unsigned rgb)->char*{Row& r=rows[n++];r.name=name;r.rgb=rgb;r.value[0]=0;return r.value;};
  if(kHudBuildIdentity&&!core_label().empty())std::snprintf(row("Core",nui::kCyan),120,"%s",core_label().c_str());
  if(kHudBuildIdentity&&!renderer_label().empty())std::snprintf(row("Renderer",nui::kCyan),120,"%s",renderer_label().c_str());
  if(m.np_active){   // online session: "47 ms (p95 121)  delay 4  via Kansas City 41 ms", graded by the p95 (green < 60 ms, gold < 120)
   const double g=m.np_p95>=0?m.np_p95:m.np_ping;char* v=row("Ping",g<0?nui::kText3:g<60?nui::kGreen:g<120?nui::kKi2:nui::kRed);
   if(m.np_ping>=0){char p95[32]="";if(m.np_p95>=0)std::snprintf(p95,sizeof p95," (p95 %.0f)",m.np_p95);std::snprintf(v,120,"%.0f ms%s  delay %d%s%s",m.np_ping,p95,m.np_delay,m.np_via[0]?"  ":"",m.np_via);}
   else std::snprintf(v,120,"--  delay %d%s%s",m.np_delay,m.np_via[0]?"  ":"",m.np_via);}
  if(fps){std::snprintf(row("FPS",nui::kText),120,"%.1f",m.fps);
   if(m.interp_fps>=0){std::snprintf(row("Interp",nui::kCyan),120,"+%.1f",m.interp_fps);std::snprintf(row("Shown",nui::kText),120,"%.1f",m.fps+m.interp_fps);}}   // frame interpolation: in-between pictures, and game + in-between
  if(frametime)std::snprintf(row("Frame",nui::kText),120,"%.1f ms",m.fps>0?1000/m.fps:0);
  if(speed){if(m.paused)std::snprintf(row("Speed",nui::kText3),120,"Paused");else std::snprintf(row("Speed",grade(m.speed,0.97,0.85)),120,"%.0f%%",100*m.speed);}
  if(maximum){if(m.max_speed>0)std::snprintf(row("Max",grade(m.max_speed,1.5,1.05)),120,"%.0f%%",100*m.max_speed);else std::snprintf(row("Max",nui::kText3),120,"--");}
  if(vi)std::snprintf(row("Hz",nui::kText),120,"%.2f",m.vi_rate);   // pictures sent to the screen a second (the 1.x "VI" row)
  if(resolution)std::snprintf(row("Res",nui::kText),120,"%s",res_text.empty()?"--":res_text.c_str());
  // Columns: the widest name, then the widest value (at least "0000%", so the card does not jump as figures change); the load rows put a bar
  // between the name and its percentage
  const float gap=u(12),padx=u(12),pady=u(8),pitch=u(21),barw=u(64),barh=u(7);
  float nw=0,vw=fv->CalcTextSizeA(pv,FLT_MAX,0.f,"0000%").x;
  for(int i=0;i<n;i++){nw=std::max(nw,fl->CalcTextSizeA(pl,FLT_MAX,0.f,rows[i].name).x);vw=std::max(vw,fv->CalcTextSizeA(pv,FLT_MAX,0.f,rows[i].value).x);}
  const float pw=fv->CalcTextSizeA(pv,FLT_MAX,0.f,"100%").x;
  if(loads){nw=std::max(nw,fl->CalcTextSizeA(pl,FLT_MAX,0.f,"CPU").x);vw=std::max(vw,barw+gap+pw);}
  const float w=std::round(padx+nw+gap+vw+padx),h=std::round(pady*2+pitch*float(n)+(loads?(n?u(9):0.f)+pitch*3:0.f));
  if(nui::S().touch&&!fit_pass&&h>D.y*0.38f){const float k=(D.y*0.38f)/h;if(k>=0.30f&&k<1.f){const float keep=size;size*=k;fit_pass=true;draw(m);fit_pass=false;size=keep;return;}}
  const bool left=corner==0||corner==2,bottom=corner>=2;const float margin=u(10);
  float ax=left?margin:D.x-margin-w,ay=bottom?D.y-margin-h:margin;
  if(picture_aspect>0.f&&D.x>0.f&&D.y>0.f){   // 2.2 LOCALPLAY: the picture is letterboxed (aspect kept, centred): keep the card off it where there is room
   const float pw=std::min(D.x,D.y*picture_aspect),ph=pw/picture_aspect,bar=(D.y-ph)*0.5f,side=(D.x-pw)*0.5f;
   if(side<w+margin*2.f&&bar<h+margin*2.f){   // at the chosen corner the card would cover the picture
    if(bar>=h+2.f)ay=bottom?D.y-bar+(bar-h)*0.5f:(bar-h)*0.5f;        // the bar is tall enough with a smaller margin: centred in it
    else if(side>=w+2.f)ax=left?(side-w)*0.5f:D.x-side+(side-w)*0.5f;   // or the side band is wide enough
    else if(!fit_pass){const float k=std::max((bar-4.f)/h,(side-4.f)/w);   // or the card fits a bar at a smaller size (down to 45 %): drawn again at that size
     if(k>=0.45f&&k<1.f){const float keep=size;size*=k;fit_pass=true;draw(m);fit_pass=false;size=keep;return;}}}}
  if(picture_aspect<=0.f&&!game_id.empty()&&D.x>0.f&&D.y>0.f){
   struct KeepOut{const char* id;float x0,y0,x1,y1;};
   static constexpr KeepOut kKeepOut[]={{"UCES00422",374/480.f,4/272.f,479/480.f,104/272.f},{"NPJH50107",368/480.f,0.f,480/480.f,124/272.f}};
   const float asp=game_aspect>0.f?game_aspect:4.f/3.f;
   float gpw=D.x,gph=D.y;if(gpw/gph>asp)gpw=gph*asp;else gph=gpw/asp;
   const float gpx=(D.x-gpw)*0.5f,gpy=(D.y-gph)*0.5f;
   for(const KeepOut& ko:kKeepOut){if(game_id!=ko.id)continue;
    const float kx0=gpx+ko.x0*gpw,ky0=gpy+ko.y0*gph,kx1=gpx+ko.x1*gpw,ky1=gpy+ko.y1*gph;
    if(ax<kx1+margin&&ax+w>kx0-margin&&ay<ky1&&ay+h>ky0)ax=std::clamp(left?kx1+margin:kx0-margin-w,margin,std::max(margin,D.x-margin-w));}}
  const ImVec2 a(std::round(ax),std::round(ay)),b(a.x+w,a.y+h);
  ImDrawList* dl=ImGui::GetBackgroundDrawList();   // below the menu and every ImGui window, above the game picture (as the 1.x window was)
  const float rad=std::min(u(8),10.f);   // at most 10 px: the corners stay a few vertices at any window size (the draw costs what the 1.x panel did)
  dl->AddRectFilled(a,b,nui::C(nui::kSurf,0.88f),rad);   // the launcher's stat card (SURF, rounded); one shape, no border: the draw stays as light as the 1.x panel
  const float xn=a.x+padx,xr=b.x-padx;float cy=a.y+pady+pitch*0.5f;
  auto put=[&](ImFont* f,float px,float x,const char* t,unsigned rgb,float alpha=1.f){dl->AddText(f,px,ImVec2(std::round(x),std::round(cy-px*0.524f)),nui::C(rgb,alpha),t);};
  for(int i=0;i<n;i++){put(fl,pl,xn,rows[i].name,nui::kText2);put(fv,pv,xr-fv->CalcTextSizeA(pv,FLT_MAX,0.f,rows[i].value).x,rows[i].value,rows[i].rgb);cy+=pitch;}
  if(loads){
   if(n){const float ly=std::round(cy-pitch*0.5f+u(4));dl->AddRectFilled(ImVec2(xn,ly),ImVec2(xr,ly+std::max(1.f,u(1))),nui::C(nui::kLine,0.7f));cy+=u(9);}
   const double v3[3]={m.load_cpu,m.load_gx,m.load_gpu};static const char* const names[3]={"CPU","GX","GPU"};char t[16];
   const float bx=xr-pw-gap-barw;
   for(int i=0;i<3;i++){
    put(fl,pl,xn,names[i],nui::kText2);
    const float by=std::round(cy-barh*0.5f);dl->AddRectFilled(ImVec2(bx,by),ImVec2(bx+barw,by+barh),nui::C(nui::kOff));   // square bars: 4 vertices each (a rounded one is ~30)
    if(v3[i]>=0){const double v=std::clamp(v3[i],0.0,1.0);const unsigned c=load_rgb(v);
     if(v>0.004)dl->AddRectFilled(ImVec2(bx,by),ImVec2(std::round(bx+barw*float(v)),by+barh),nui::C(c));
     std::snprintf(t,sizeof t,"%.0f%%",100*v);put(fv,pv,xr-fv->CalcTextSizeA(pv,FLT_MAX,0.f,t).x,t,nui::kText);}
    else put(fv,pv,xr-fv->CalcTextSizeA(pv,FLT_MAX,0.f,"--").x,"--",nui::kText3);
    cy+=pitch;}}
 }
};
}
