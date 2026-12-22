// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// F3 toggles the rows configured in Performance. On a fresh standalone
// install it can also show FPS without changing performance.ini. The eye
// and meter marks share the startup art, with no additional GPU resources.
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
#include <cstring>
#include <fstream>
#include <string>
#include "providence_ui.hpp"     // menu fonts and palette
namespace nimbus::sagas {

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
 double fps=0,target_fps=0,speed=0,max_speed=0,vi_rate=0;bool paused=false,speed_reported=false;
 double load_cpu=-1,load_gx=-1,load_gpu=-1;
 double interp_fps=-1;  // in-between pictures per second while frame interpolation is on (-1: off)
 // Netplay (sagas_gx_netplay_stats): a session is on; its ping and input delay. Off: the row is not drawn.
 bool np_active=false;double np_ping=-1,np_p95=-1;int np_delay=0;char np_via[56]{};   // np_via: "via Kansas City 41 ms" / "direct" / "4P" tail
};

struct PerformanceHud {
 bool fps=true,speed=true,maximum=true,load=true,frametime=false,vi=false,resolution=false,loaded=false;
 bool quick_fps=false;
 bool has_rows() const {return fps||speed||maximum||frametime||vi||resolution||load;}
 void toggle(bool& enabled) {
  if(has_rows()) {enabled=!enabled;return;}
  quick_fps=!(enabled&&quick_fps);
  enabled=true;
 }
 bool fit_pass=false;   // 2.2 LOCALPLAY: drawing the card a second time, scaled down to fit a bar
 float picture_aspect=0.f;   // 2.2 LOCALPLAY: the shape of the game picture in the window (0 = unknown): the card moves off the picture when the other bar has room
 float game_aspect=0.f;std::string game_id;   // per-game corner keep-out (map / radar / timer)
 float size=1.f;int corner=1;std::string path;
 std::string res_text;    // the internal resolution now ("1920x1344"), written by the menu every frame while the Res row is on
 void load_settings(const std::string& user){
  if(loaded)return;loaded=true;std::fprintf(stderr,"[hud] %s\n",kRendererFinalMarker);path=settings_dir(user)+"/performance.ini";std::ifstream in(path);std::string line;
  while(std::getline(in,line)){auto p=line.find('=');if(p==std::string::npos)continue;auto key=line.substr(0,p);int value=0;try{value=std::stoi(line.substr(p+1));}catch(...){continue;}
   if(key=="fps")fps=value!=0;else if(key=="speed")speed=value!=0;else if(key=="maximum")maximum=value!=0;else if(key=="load")load=value!=0;else if(key=="frametime")frametime=value!=0;else if(key=="vi")vi=value!=0;else if(key=="resolution")resolution=value!=0;else if(key=="size")size=std::clamp(value,50,300)/100.f;else if(key=="corner")corner=std::clamp(value,0,3);
  }
 }
 void save(){std::ofstream out(path);out<<"fps="<<fps<<"\nspeed="<<speed<<"\nmaximum="<<maximum<<"\nload="<<load<<"\nframetime="<<frametime<<"\nvi="<<vi<<"\nresolution="<<resolution<<"\nsize="<<int(std::lround(size*100))<<"\ncorner="<<corner<<'\n';}

 // Keep the existing good / fair / poor thresholds.
 static unsigned grade(double v,double good,double fair){return v>=good?nui::kGreen:v>=fair?nui::kGold:nui::kRed;}
 static unsigned load_rgb(double v){return v<0.6?nui::kGreen:v<0.85?nui::kGold:nui::kRed;}

 // Benchmarks name the CPU core under test (SAGAS_HUD_CORE, set by run.sh / abc.sh); otherwise the core this build runs (NIMBUS_CORE_VERSION from
 // the host: build-info label or the core folder name, e.g. "C15B (2a24f10b)" -> "C15B"), so the overlay always says which core is playing.
 static const std::string& core_label(){static const std::string s=[]{
   const char* b=std::getenv("SAGAS_HUD_CORE");if(b&&*b)return std::string(b);
   const char* v=std::getenv("NIMBUS_CORE_VERSION");if(!v||!*v)return std::string();
   std::string t(v);if(auto sp=t.find(" (");sp!=std::string::npos)t.resize(sp);
   for(auto& ch:t)ch=char(std::toupper((unsigned char)ch));return t;}();return s;}
 // Normalizes a module path into an uppercase stem so standard library names
 // (libsagas_live_graphics.so / .dll / .dylib) match uniformly across platforms.
 static std::string normalize_renderer_label(std::string t){
  if(auto sl=t.find_last_of("/\\");sl!=std::string::npos)t.erase(0,sl+1);
  for(auto& ch:t)ch=char(std::toupper((unsigned char)ch));
  for(const char* ext:{".SO",".DLL",".DYLIB"}){
   const size_t elen=std::strlen(ext);
   if(t.size()>elen&&t.compare(t.size()-elen,elen,ext)==0){t.resize(t.size()-elen);break;}
  }
  return t;
 }
 static bool is_standard_renderer_label(const std::string& label){
  return label=="LIBSAGAS_LIVE_GRAPHICS"||label=="SAGAS_LIVE_GRAPHICS";
 }
 // The renderer drawing, like the core: benchmarks name the build under test (SAGAS_HUD_RENDERER, set by the nimbus-bench runners); otherwise the
 // package's label (NIMBUS_RENDERER_VERSION, as the menu's About page shows); otherwise this library's own file name with links resolved
 // (backend-v2-newest.so -> V5R-NOFIFO), so the overlay always says which renderer is playing.
 static const std::string& renderer_label(){static const std::string s=[]{
   const char* b=std::getenv("SAGAS_HUD_RENDERER");if(b&&*b)return std::string(b);
   if(const char* v=std::getenv("NIMBUS_RENDERER_VERSION");v&&*v){
    std::string t(v);if(auto sp=t.find(" (");sp!=std::string::npos)t.resize(sp);
    for(auto& ch:t)ch=char(std::toupper((unsigned char)ch));
    return t;
   }
   std::string t;
   void(*self)()=[]{};Dl_info info{};
   if(dladdr(reinterpret_cast<void*>(self),&info)&&info.dli_fname&&*info.dli_fname){
    char real[PATH_MAX];
#if defined(_WIN32)
    t=nimbus_host_fullpath(info.dli_fname,real,sizeof real)?real:info.dli_fname;
#else
    t=realpath(info.dli_fname,real)?real:info.dli_fname;
#endif
    t=normalize_renderer_label(std::move(t));
   }
   return t;}();return s;}

 // Draw from live host samples. Unreported values are distinct from measured zero.
 void draw(const HudMetrics& m){
  const bool loads=load;   // 2.2: CPU, GX and GPU are always three rows while the load bars are on ("--" until measured)
  if(!has_rows()&&!quick_fps)return;
  const ImVec2 D=ImGui::GetIO().DisplaySize;if(D.x<1.f||D.y<1.f)return;
  // Overlay scale is independent of menu text size.
  const float s=nui::pick_scale(D,100)*size;auto u=[s](float dp){return dp*s;};
  const float pv=std::max(8.f,std::round(nui::kTitle*nui::kEm*s)),pl=std::max(7.f,std::round(nui::kSub*nui::kEm*s));
  ImFont* fv=nui::font(nui::kBold,pv);ImFont* fl=nui::font(nui::kReg,pl);
  // The title already identifies the standard library. Keep a custom build
  // label and an explicit benchmark label verbatim in a development build.
  const bool show_core=kHudBuildIdentity&&!core_label().empty();
  const bool show_renderer=kHudBuildIdentity&&!renderer_label().empty()&&
     !is_standard_renderer_label(renderer_label());
  const bool simple=!show_core&&!show_renderer&&!m.np_active&&!loads&&!maximum&&!frametime&&
                    !vi&&!resolution&&m.interp_fps<0&&!(fps&&speed);

  struct Row{const char* name;char value[120];unsigned rgb;};Row rows[11];int n=0;
  auto row=[&](const char* name,unsigned rgb)->char*{Row& r=rows[n++];r.name=name;r.rgb=rgb;r.value[0]=0;return r.value;};
  if(show_core)std::snprintf(row("Core",nui::kMint),120,"%s",core_label().c_str());
  if(show_renderer)std::snprintf(row("Renderer",nui::kMint),120,"%s",renderer_label().c_str());
  if(m.np_active){   // online session: "47 ms (p95 121)  delay 4  via Kansas City 41 ms", graded by the p95 (green < 60 ms, gold < 120)
   const double g=m.np_p95>=0?m.np_p95:m.np_ping;char* v=row("Ping",g<0?nui::kText3:g<60?nui::kGreen:g<120?nui::kGold:nui::kRed);
   if(m.np_ping>=0){char p95[32]="";if(m.np_p95>=0)std::snprintf(p95,sizeof p95," (p95 %.0f)",m.np_p95);std::snprintf(v,120,"%.0f ms%s  delay %d%s%s",m.np_ping,p95,m.np_delay,m.np_via[0]?"  ":"",m.np_via);}
   else std::snprintf(v,120,"--  delay %d%s%s",m.np_delay,m.np_via[0]?"  ":"",m.np_via);}
  if(fps||(quick_fps&&!has_rows())){
   if(!simple&&m.target_fps>0.0){
    const unsigned fc=m.fps>0.0?grade(m.fps,0.95*m.target_fps,0.80*m.target_fps):nui::kIvory;
    std::snprintf(row("FPS",fc),120,"%.1f / %.0f",m.fps,m.target_fps);
   } else {
    std::snprintf(row("FPS",nui::kIvory),120,"%.1f",m.fps);
   }
   if(m.interp_fps>=0){std::snprintf(row("Interp",nui::kMint),120,"+%.1f",m.interp_fps);std::snprintf(row("Shown",nui::kText),120,"%.1f",m.fps+m.interp_fps);}}   // frame interpolation: in-between pictures, and game + in-between
  if(frametime)std::snprintf(row("Frame",nui::kText),120,"%.1f ms",m.fps>0?1000/m.fps:0);
  if(speed){
   if(m.paused)std::snprintf(row("Speed",nui::kGold),120,"Paused");
   else if(!m.speed_reported)std::snprintf(row("Speed",nui::kText3),120,"--");
   else std::snprintf(row("Speed",grade(m.speed,0.97,0.85)),120,"%.0f%%",100*m.speed);
  }
  if(maximum){if(m.max_speed>0)std::snprintf(row("Max",grade(m.max_speed,1.5,1.05)),120,"%.0f%%",100*m.max_speed);else std::snprintf(row("Max",nui::kText3),120,"--");}
  if(vi)std::snprintf(row("Hz",nui::kText),120,"%.2f",m.vi_rate);   // pictures sent to the screen a second (the 1.x "VI" row)
  if(resolution)std::snprintf(row("Res",nui::kText),120,"%s",res_text.empty()?"--":res_text.c_str());
  const float gap=u(10), padx=u(11), pady=u(simple?5:8), pitch=u(20), barw=u(62), barh=std::max(1.f,u(3));
  const float lead=simple?u(22):0.f, header=simple?0.f:u(26);
  const float title_px=std::max(7.f,std::round(13.f*s));
  ImFont* title=nui::font(nui::kBold,title_px);
  constexpr const char* brand="EYE OF PROVIDENCE";
  const float title_width=simple?0.f:title->CalcTextSizeA(title_px,FLT_MAX,0,brand).x+u(26);
  float nw=0,vw=fv->CalcTextSizeA(pv,FLT_MAX,0.f,"0000%").x;
  for(int i=0;i<n;++i){
    nw=std::max(nw,fl->CalcTextSizeA(pl,FLT_MAX,0.f,rows[i].name).x);
    vw=std::max(vw,fv->CalcTextSizeA(pv,FLT_MAX,0.f,rows[i].value).x);
  }
  const float pw=fv->CalcTextSizeA(pv,FLT_MAX,0.f,"100%").x;
  if(loads){nw=std::max(nw,fl->CalcTextSizeA(pl,FLT_MAX,0.f,"GPU").x);vw=std::max(vw,barw+gap+pw);}
  const float w=std::ceil(2*padx+std::max(title_width,lead+nw+gap+vw));
  const float h=std::ceil(2*pady+header+pitch*float(n)+(loads?(n?u(8):0.f)+pitch*3:0.f));
  // Fit an enlarged panel or lengthy netplay label without changing the
  // user's stored size. Use one bounded retry for the screen or a letterbox.
  const float limit_y=nui::S().touch?D.y*.38f:D.y;
  if(!fit_pass){
   const float k=std::min(D.x/(w+u(20)),limit_y/(h+u(20)));
   if(k<1.f){
    const float keep=size;size*=std::max(.15f,k*.98f);fit_pass=true;
    draw(m);fit_pass=false;size=keep;return;
   }
  }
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
  ax=std::clamp(ax,0.f,std::max(0.f,D.x-w));
  ay=std::clamp(ay,0.f,std::max(0.f,D.y-h));
  const ImVec2 a(std::round(ax),std::round(ay)),b(a.x+w,a.y+h);
  ImDrawList* dl=ImGui::GetBackgroundDrawList();
  const float radius=std::min(u(6),10.f);
  nui::rr2(dl,a,b,radius,nui::kBg1,nui::kBg0,.93f);
  nui::stroke(dl,a,b,radius,u(.85f),nui::C(nui::kGold,.59f));
  const float xn=a.x+padx, xr=b.x-padx;
  float cy=a.y+pady+header+pitch*.5f;
  const float emblem_y=simple?cy:a.y+pady+u(9);
  eop::art::seal(*dl,{xn+u(8),emblem_y},u(9.5f));
  if(!simple) {
   nui::text_px(dl,nui::kBold,title_px,xn+u(24),emblem_y,brand,eop::art::ivory);
   const float line=a.y+pady+u(21);
   dl->AddLine({xn,line},{xr,line},nui::C(nui::kGold,.48f));
  }
  auto put=[&](ImFont* f,float px,float x,const char* t,unsigned rgb){
   dl->AddText(f,px,{std::round(x),std::round(cy-px*.524f)},nui::C(rgb),t);
  };
  auto value=[&](const char* v,unsigned rgb){
   put(fv,pv,xr-fv->CalcTextSizeA(pv,FLT_MAX,0,v).x,v,rgb);
  };
  for(int i=0;i<n;++i) {
   put(fl,pl,xn+lead,rows[i].name,nui::kText2);
   value(rows[i].value,rows[i].rgb);
   cy+=pitch;
  }
  if(loads){
   if(n){
    const float y=std::round(cy-pitch*.5f+u(3));
    dl->AddLine({xn,y},{xr,y},nui::C(nui::kLine));cy+=u(8);
   }
   const double busy[]={m.load_cpu,m.load_gx,m.load_gpu};
   constexpr const char* names[]={"CPU","GX","GPU"};
   const float bx=xn+nw+gap, end=xr-pw-gap;
   for(int i=0;i<3;++i){
    put(fl,pl,xn, names[i],nui::kText2);
    const float by=std::round(cy-barh*.5f);
    dl->AddRectFilled({bx,by},{end,by+barh},eop::art::track);
    if(busy[i]>=0){
     const double v=std::clamp(busy[i],0.0,1.0);
     if(v>.004) {
      const float x=bx+(end-bx)*float(v);
      dl->AddRectFilled({bx,by},{x,by+barh},nui::C(load_rgb(v)));
      eop::art::star(*dl,{x,by+barh*.5f},u(3.8f),eop::art::ivory);
     }
     char percent[16];std::snprintf(percent,sizeof percent,"%.0f%%",100*v);value(percent,nui::kText);
    } else value("--",nui::kText3);
    cy+=pitch;
   }
  }
 }
};
}
