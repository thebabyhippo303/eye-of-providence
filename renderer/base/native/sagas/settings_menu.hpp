// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// The Eye of Providence menu (F1 / Escape, the controller menu button, the eye on touch): one menu for every game on Linux, Windows
// and Android, in the Eye of Providence style (providence_ui.hpp; the frame around the pages is providence_menu.hpp, included at the end of this file).
// This struct is the MODEL: every stored key, its default and every side effect of a change live here, and each page_* function says what
// the page holds for the running game. A row is shown only where its console (and, for a few rows, the game itself: input_map.hpp) reads
// it. Hide controls that have no effect on the active platform or profile.
// Persist settings in <output>/user/settings.ini, one folder per game.
// The following applies to controls that require restarting the renderer.
// rows marked NEXT LAUNCH are read when the renderer starts.
#ifndef NIMBUS_PSP_OUTLINE_DEFAULT
#if defined(__ANDROID__)
#define NIMBUS_PSP_OUTLINE_DEFAULT 2
#else
#define NIMBUS_PSP_OUTLINE_DEFAULT 8
#endif
#endif
#include "psp_input.hpp"
#include "../../include/nimbus/dev_env.hpp"   // 2.2 NOPROF: the two debug logs (aspect, PS2 pad bits) are dev switches, NULL in a final release renderer
#include "input_map.hpp"
#include "touch_layouts.hpp"
#include "stick_tuning.hpp"     // 2.2 TOUCH lane's per-game touch layouts (data; the Controls page offers a game's layouts by name)
#include <imgui.h>
#include <fstream>
#include <filesystem>
#include <functional>
#include <imgui_internal.h>   // b13: every platform (the chase-camera stepper's key ownership); was Android-only
#include <aurora/aurora.h>
#include <aurora/imgui.h>
#include "window.hpp"
#include "gfx/ai_upscale.hpp"
#include "gfx/gxcore_draw.hpp"
#include "gfx/png_io.hpp"
#include "live_io.h"
#include "game_visuals.hpp"
#include "game_looks.hpp"   // LOOK (2.0): per-game look profiles
#include "performance_hud.hpp"
#include "decode_option_ui.hpp"   // DecodeUi: what the renderer measured for the vertex decoding row (GameCube)
#include "providence_ui.hpp"          // shared controls and typography
#include "netplay_ui.hpp"
#include "local2.hpp"             // 2.2 MENU: fast-forward is off in a window of a two-console LOCAL 2 PLAYERS pair (ff_allowed)
#include "state_files.hpp"        // the list on the Save states page
#include "psp_texpack_status.h"
#include "psp_scale_menu.h"   // HD-LIVE-2: PSP pack status for the Textures page (header only; the snapshot is filled by psp_graphics.cpp)
#include <aurora/compat/controller.h>
#include <SDL3/SDL_keyboard.h>
#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_scancode.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <cstring>
#include <sstream>
#include <vector>
namespace nimbus::sagas {
// Master volume 0..100 applied to every audio stream of the game; set by the Audio page.
inline std::atomic<int> g_audio_volume{100};
// Controller & device rumble settings applied by gc_rumble_tick() and ps2_rumble_tick(); set by Controls page.
inline std::atomic<int> g_rumble_enabled{1};
inline std::atomic<int> g_rumble_strength{100};
inline std::atomic<int> g_rumble_device{0};

struct Settings {
 std::map<std::string,std::string> values;std::string path;
 void load(const std::string& user){path=user+"/settings.ini";std::ifstream in(path);std::string line;
  while(std::getline(in,line)){auto p=line.find('=');if(p!=std::string::npos)values[line.substr(0,p)]=line.substr(p+1);}}
 void save()const{std::ofstream out(path);for(const auto& [k,v]:values)out<<k<<'='<<v<<'\n';}
 int get(const std::string& k,int def)const{auto it=values.find(k);if(it==values.end())return def;try{return std::stoi(it->second);}catch(...){return def;}}
 std::string get(const std::string& k,const std::string& def)const{auto it=values.find(k);return it==values.end()?def:it->second;}
 void set(const std::string& k,int v){values[k]=std::to_string(v);if(k=="texture_pack")values["texture_pack_user_off"]=v==0?"1":"0";save();}
 void set(const std::string& k,const std::string& v){values[k]=v;save();}
};

// Benchmark recorder: per-second samples of the HUD metrics plus marks, saved
// as JSON (schema sagas.standalone-benchmark.v1) under <output>/benchmarks.
struct BenchmarkRecorder {
 struct Sample{double t,fps,speed,max,cpu,gx,gpu;bool menu;};
 bool active=false;std::vector<Sample> samples;std::vector<std::pair<double,std::string>> marks;
 std::chrono::steady_clock::time_point start;std::string last_saved,started_utc;
 static std::string utc(){char b[32];std::time_t t=std::time(nullptr);std::strftime(b,sizeof b,"%Y-%m-%dT%H:%M:%SZ",std::gmtime(&t));return b;}
 double now()const{return std::chrono::duration<double>(std::chrono::steady_clock::now()-start).count();}
 void begin(){active=true;samples.clear();marks.clear();start=std::chrono::steady_clock::now();started_utc=utc();}
 void sample(const HudMetrics& m,bool menu){if(active)samples.push_back({now(),m.fps,m.speed,m.max_speed,m.load_cpu,m.load_gx,m.load_gpu,menu});}
 void mark(){if(active)marks.push_back({now(),"slowdown"});}
 std::string stop(const std::string& dir,const Settings& settings,const std::string& backend){
  if(!active)return {};active=false;std::filesystem::create_directories(dir);
  char name[64];std::time_t t=std::time(nullptr);std::strftime(name,sizeof name,"EoP-Benchmark-%Y%m%d-%H%M%S.json",std::localtime(&t));
  const std::string path=dir+"/"+name;std::ofstream o(path);
  // a load is -1 until its stage has reported (CPU headroom needs the host's first second);
  // average each load over the samples that have it, or the -1s pull the means down.
  double fps=0,speed=0,min_speed=1e9,maxs=0,cpu=0,gx=0,gpu=0;int n=0,ncpu=0,ngx=0,ngpu=0,nmax=0;
  for(const auto& s:samples){if(s.menu||s.speed<=0)continue;fps+=s.fps;speed+=s.speed;min_speed=std::min(min_speed,s.speed);
   if(s.max>0){maxs+=s.max;nmax++;}if(s.cpu>=0){cpu+=s.cpu;ncpu++;}if(s.gx>=0){gx+=s.gx;ngx++;}if(s.gpu>=0){gpu+=s.gpu;ngpu++;}n++;}
  if(ncpu)cpu=cpu/ncpu*n;if(ngx)gx=gx/ngx*n;if(ngpu)gpu=gpu/ngpu*n;if(nmax)maxs=maxs/nmax*n;
  std::string cpu_model;{std::ifstream c("/proc/cpuinfo");std::string l;while(std::getline(c,l))if(l.rfind("model name",0)==0){cpu_model=l.substr(l.find(':')+2);break;}}
  auto esc=[](std::string s){std::string r;for(char c:s){if(c=='"'||c=='\\')r+='\\';r+=c;}return r;};
  o<<"{\"schema\":\"sagas.standalone-benchmark.v1\",\"started_utc\":\""<<started_utc<<"\",\"saved_utc\":\""<<utc()<<"\",\"backend\":\""<<backend<<"\",\"cpu\":\""<<esc(cpu_model)<<"\",\"settings\":{";
  bool first=true;for(const auto& [k,v]:settings.values){o<<(first?"":",")<<'"'<<esc(k)<<"\":\""<<esc(v)<<'"';first=false;}
  o<<"},\"summary\":{\"samples\":"<<n;
  if(n)o<<",\"fps_mean\":"<<fps/n<<",\"speed_mean\":"<<speed/n<<",\"speed_min\":"<<min_speed<<",\"max_mean\":"<<maxs/n<<",\"load_cpu_mean\":"<<cpu/n<<",\"load_gx_mean\":"<<gx/n<<",\"load_gpu_mean\":"<<gpu/n;
  o<<"},\"marks\":[";for(size_t i=0;i<marks.size();i++)o<<(i?",":"")<<"{\"t\":"<<marks[i].first<<",\"event\":\""<<marks[i].second<<"\"}";
  o<<"],\"samples\":[";for(size_t i=0;i<samples.size();i++){const auto& s=samples[i];
   o<<(i?",":"")<<"{\"t\":"<<s.t<<",\"fps\":"<<s.fps<<",\"speed\":"<<s.speed<<",\"max\":"<<s.max<<",\"cpu\":"<<s.cpu<<",\"gx\":"<<s.gx<<",\"gpu\":"<<s.gpu<<",\"menu\":"<<(s.menu?"true":"false")<<"}";}
  o<<"]}\n";last_saved=path;return path;
 }
};

struct SettingsMenu;void providence_menu_init(SettingsMenu&);void providence_menu_frame(SettingsMenu&,const HudMetrics&);   // providence_menu.hpp (included after this struct)
struct SettingsMenu {
 const bool fixed_game_speed=[] {
  const char* value=std::getenv("NIMBUS_FIXED_GAME_SPEED");
  return value&&value[0]=='1';
 }();
 // 2.2 MENU (network state transitions, the accepted plan): a session that was running ended for a reason the player did not choose: the reason stays on
 // screen until OK (end_ok); the render loop sets them (live_graphics.cpp end_notice_watch)
 bool end_on=false,end_ok=false,end_game_on=true;std::string end_title,end_reason;
 bool open=false,quit_request=false,library_request=false;/* library_request: 2.2 MENU (Android): LIBRARY in the menu or in the Back question */Settings settings;BenchmarkRecorder bench;SagasControls* controls=nullptr;
 PerformanceHud* hud=nullptr;unsigned* internal_scale=nullptr;std::string output,backend;

 static bool env_pack_set(const char* k){const char* v=std::getenv(k);return v&&*v&&std::strcmp(v,"none")!=0;}
 static bool env_pack_linked(){return env_pack_set("NIMBUS_PS2_TEX_PACK")||env_pack_set("NIMBUS_PSP_TEX_PACK")||env_pack_set("NIMBUS_AGB_PACK")||env_pack_set("SAGAS_TEXTURE_PACK")||env_pack_set("GC_TEX_PACK")||env_pack_set("SAGAS_TEX_PACK");}
 void init(const std::string& out,const std::string& api,SagasControls* c,PerformanceHud* h,unsigned* scale){
  output=out;backend=api;controls=c;hud=h;internal_scale=scale;settings.load(settings_dir(output+"/user"));
  if(env_pack_linked()&&settings.get("texture_pack",1)==0&&settings.get("texture_pack_user_off",0)==0)settings.set("texture_pack",1);
  load_save_choice();
  providence_menu_init(*this);
  controls->speed=fixed_game_speed?1.0:settings.get("speed",100)/100.0;apply_volume();apply_rumble();
  // SAGAS_SPEED=<percent> (0 = unlimited): benchmark override for this run only, not saved.
  if(const char* e=std::getenv("SAGAS_SPEED");e&&!fixed_game_speed)controls->speed=std::max(0,std::atoi(e))/100.0;apply_textures();apply_ai_mode();apply_aspect();apply_frame_rate();controls->cheats_enabled=settings.get("cheats_enabled",0);
  // SAGAS_MENU_OPEN=<page 0-9, the numbers of page_listed>: start with the menu open (screenshots/tests).
  if(const char* e=NIMBUS_DEVENV("SAGAS_MENU_OPEN")){open=true;force_tab=std::atoi(e);toggle_nav(true);}
 }
 int force_tab=-1;
 void toggle_nav(bool on){ImGuiIO& io=ImGui::GetIO();if(on){io.ConfigFlags|=ImGuiConfigFlags_NavEnableGamepad|ImGuiConfigFlags_NavEnableKeyboard;focus_menu=true;}
  else io.ConfigFlags&=~(ImGuiConfigFlags_NavEnableGamepad|ImGuiConfigFlags_NavEnableKeyboard);}
 bool bind_release_wait=false;int bind_nav_grace_frames=0;bool bind_was_locked=false;int bind_key_scancode=0;int bind_release_port=0;int bind_prev_page=-1;std::chrono::steady_clock::time_point bind_release_start{};
 bool pad_nav_locked()const{return !binding.empty()||bind_release_wait||bind_nav_grace_frames>0;}
 bool all_pad_controls_at_rest()const{
  // Safety net: never lock menu navigation for more than 3 seconds regardless of worn sticks/pedals.
  if(std::chrono::duration<double>(std::chrono::steady_clock::now()-bind_release_start).count()>=3.0)return true;
  if(bind_key_scancode>0){
   int nk=0;const bool* kb=SDL_GetKeyboardState(&nk);
   if(kb&&bind_key_scancode<nk&&kb[bind_key_scancode])return false;
  }
  const u32 port=(PADGetIndexForPort(bind_release_port)>=0)?u32(bind_release_port):0u;
  const s32 idx=PADGetIndexForPort(port);
  if(idx>=0){
   if(SDL_Gamepad* g=PADGetSDLGamepadForIndex(u32(idx))){
    for(int b=0;b<SDL_GAMEPAD_BUTTON_COUNT;b++){if(SDL_GetGamepadButton(g,SDL_GamepadButton(b)))return false;}
    for(int a=0;a<SDL_GAMEPAD_AXIS_COUNT;a++){
     const bool trig=(a==SDL_GAMEPAD_AXIS_LEFT_TRIGGER||a==SDL_GAMEPAD_AXIS_RIGHT_TRIGGER);
     const int v=PADGetNativeAxisValue(port,a);
     const bool past=trig?(v>=8000):(std::abs(v)>=12000);
     if(past&&std::abs(v-bind_axis_base[a])>=8000)return false;
    }
   }
  }
  return true;
 }
 void finish_key_bind(int sc){bind_key_scancode=sc;finish_pad_bind();}
 void finish_pad_bind(){binding.clear();bind_release_wait=true;bind_nav_grace_frames=2;bind_deferred_btns=0;bind_release_port=ctl_port;bind_release_start=std::chrono::steady_clock::now();}
 void toggle(){open=!open;if(!open){binding.clear();bind_release_wait=false;bind_nav_grace_frames=0;bind_was_locked=false;bind_deferred_btns=0;bind_key_scancode=0;bind_prev_page=-1;}if(controls)controls->paused=open&&settings.get("pause_in_menu",1)&&!netplay.active();   // netplay: the menu never pauses (live_graphics update_pause)
  // Controller navigation only while the menu is up (the game owns the pad otherwise).
  toggle_nav(open);esc_close=false;}
 // Once a frame (live_graphics.cpp overlay): the toast, then the menu when it is open (providence_menu.hpp).
 void draw(const HudMetrics& m){
  if(open){
   if(!binding.empty()){
    if(bind_prev_page>=0&&page!=bind_prev_page){show_toast("Binding cancelled");finish_pad_bind();}
    else if(std::chrono::duration<double>(std::chrono::steady_clock::now()-bind_start).count()>=8.0){show_toast("Binding cancelled");finish_pad_bind();}
   }
   bind_prev_page=page;
   if(bind_release_wait&&all_pad_controls_at_rest()){bind_release_wait=false;bind_key_scancode=0;}
   if(!bind_release_wait&&binding.empty()&&bind_nav_grace_frames>0)bind_nav_grace_frames--;
   ImGuiIO& io=ImGui::GetIO();
   const bool locked=pad_nav_locked();
   if(locked){io.ConfigFlags&=~(ImGuiConfigFlags_NavEnableGamepad|ImGuiConfigFlags_NavEnableKeyboard);bind_was_locked=true;}
   else{io.ConfigFlags|=ImGuiConfigFlags_NavEnableGamepad|ImGuiConfigFlags_NavEnableKeyboard;
    if(bind_was_locked){bind_was_locked=false;ImGui::SetNavCursorVisible(true);}}}
  providence_menu_frame(*this,m);}
 bool focus_menu=false,was_open=false,esc_close=false;   // was_open: the menu's state last frame; esc_close: Esc asked a list or the quit question to close (on_key)
 void set_scale(unsigned k){k=std::clamp(k,1u,6u);look=Look::Settings;apply_scale(k);settings.set("scale",int(k));apply_textures();}
 // The EFB is the console's 640 x 528 (Budokai renders its shadow maps below row 480), the VI shows 640 x 480 of it.
 void apply_scale(unsigned k){*internal_scale=k;efb_scale=k;aurora_lock_efb_size(640u*k,528u*k);}
 // Fractional internal resolution (dynamic resolution): the EFB at scale s (even sizes); the integer level (texture
 // tiers, labels) is s rounded up.
 double efb_scale=1.0;
 void apply_efb_scale(double s){s=std::max(1.0,s);if(std::fabs(s-efb_scale)<1e-6)return;efb_scale=s;*internal_scale=unsigned(std::ceil(s-1e-6));
  aurora_lock_efb_size(2u*unsigned(std::lround(320.0*s)),2u*unsigned(std::lround(240.0*s)));}
 // Classic / Remastered swap (one key or button flips the whole look while playing, nothing is saved):
 // Classic = 1x internal resolution with the original textures; Remastered = the Video settings (internal resolution,
 // textures, texture tier). Settings = whatever the Video page says (the start state). (An older "highest native
 // resolution" Remastered side is gone: it overrode the user's own resolution and confused the swap message.)
 enum class Look{Settings,Classic,Remastered};Look look=Look::Settings;
 // What is on screen now (internal resolution and the textures in use), for toasts and the Video page: read back
 // from the renderer, not from the saved settings, so it is right whatever changed it (swap, F6, Video page).
 std::string graphics_summary()const{namespace gx=aurora::gfx::gxcore;const auto info=gx::texture_pack_info();
  auto ai_live_label=[]()->const char*{
   const auto am=aurora::gfx::ai_upscale::effective_mode();
   if(am==aurora::gfx::ai_upscale::AiMode::Scout)return "APIS Scout V2.1 4x (live)";
   if(am==aurora::gfx::ai_upscale::AiMode::Worker)return "APIS Worker V2 4x (live)";
   return nullptr;};
  if(host_psp.load(std::memory_order_relaxed)){   // PSP game (2026-11-06: 'reports 640x480 no pack'): its own scale (psp_scale, Classic = 1x) and its own pack status, not the GameCube renderer's
   const int n=look==Look::Classic?1:std::clamp(settings.get("psp_scale",psp_default_scale),1,8);const auto ps=nimbus::sagas::psp_texpack_status();
   std::string t=std::to_string(n)+"x ("+std::to_string(480*n)+"x"+std::to_string(272*n)+"), ";
   if(look==Look::Classic||(ps.loaded&&!settings.get("texture_pack",1)))return t+"original textures"+(ps.loaded?" (pack off)":"");
   if(!ps.loaded){if(const char* ai=ai_live_label())return t+ai;return t+"original textures (no pack loaded)";}
   const int ts=settings.get("texture_tier",0),want=ts>0?ts:n;int used=want;if(!ps.tiers.empty()){used=0;for(unsigned x:ps.tiers)if(int(x)<=want)used=int(x);if(!used)used=int(ps.tiers.front());}
   return t+"HD pack "+(ts>0?std::to_string(used)+"x":"auto ("+std::to_string(used)+"x)")+", "+std::to_string(ps.hits)+" replaced";}
  if(host_ps2.load(std::memory_order_relaxed)){   // PS2 game ('says no pack loaded'): its own scale (ps2_scale, Classic = 1x) and the pack its renderer really opened, not the GameCube renderer's
   const int n=look==Look::Classic?1:std::clamp(settings.get("ps2_scale",ps2_default_scale),1,8);const bool have=ps2_pack_loaded.load(std::memory_order_relaxed);
   std::string t=std::to_string(n)+"x ("+std::to_string(640*n)+"x"+std::to_string(448*n)+"), ";
   if(look==Look::Classic||(have&&!settings.get("texture_pack",1)))return t+"original textures"+(have?" (pack off)":"");
   if(!have){if(const char* ai=ai_live_label())return t+ai;return t+"original textures (no pack loaded)";}
   const int ts=settings.get("texture_tier",0);return t+"HD pack loaded "+(ts>0?std::to_string(ts)+"x":"auto ("+std::to_string(n)+"x)")+", "+std::to_string(ps2_pack_hits.load(std::memory_order_relaxed))+" replaced";}
  if(host_cel){int n=look==Look::Classic?1:settings.get("agb_scale",3);const char* p=std::getenv("NIMBUS_AGB_PACK");return std::to_string(n)+"x ("+std::to_string(n*240)+"x"+std::to_string(n*160)+"), "+(look!=Look::Classic&&p&&*p&&settings.get("texture_pack",1)?"HD pack":"original textures");}
  const unsigned k=internal_scale?*internal_scale:1u;std::string t=std::to_string(k)+"x ("+std::to_string(640u*k)+"x"+std::to_string(480u*k)+"), ";
  if(info.textures==0){
   if(const char* ai=ai_live_label())return t+ai;
   return t+"original textures (no pack loaded)";}
  if(!gx::texture_pack_enabled())return t+"original textures";
  if(info.tiers.empty())return t+"HD textures";
  int used=0;for(int x:info.tiers)if(x<=gx::texture_pack_tier())used=x;if(!used)used=info.tiers.front();
  return t+"HD textures "+std::to_string(used)+"x";}
 void set_look(Look l){namespace gx=aurora::gfx::gxcore;look=l;
  if(l==Look::Classic){apply_scale(1);gx::set_texture_pack_enabled(false);apply_ai_mode();}
  else{apply_scale(unsigned(std::clamp(settings.get("scale",int(*internal_scale)),1,6)));apply_textures();apply_ai_mode();}
  apply_aspect();apply_frame_rate();
  const bool fps60=native_fps()<45.0&&settings.get("frame_rate",0)==1;
  if(l!=Look::Settings)show_toast(std::string(l==Look::Classic?"Classic":"Remastered")+" graphics - "+graphics_summary()+(l==Look::Classic?classic_extra():fps60?", 60 fps":""));}
 // The internal resolution now, for the performance overlay's Res row ("1920x1344"): the same per-console reading as graphics_summary().
 std::string resolution_text()const{int k=1;unsigned w=640,h=480;
  if(host_psp.load(std::memory_order_relaxed)){k=look==Look::Classic?1:std::clamp(settings.get("psp_scale",psp_default_scale),1,8);w=480;h=272;}
  else if(host_ps2.load(std::memory_order_relaxed)){k=look==Look::Classic?1:std::clamp(settings.get("ps2_scale",ps2_default_scale),1,8);w=640;h=448;}
  else if(host_cel){k=look==Look::Classic?1:std::clamp(settings.get("agb_scale",3),1,8);w=240;h=160;}
  else k=int(internal_scale?*internal_scale:1u);
  char b[48];std::snprintf(b,sizeof b,"%ux%u",w*unsigned(k),h*unsigned(k));return b;}
 // Classic mode includes the following console-specific behavior beyond 1× and original textures.
 // GameCube: 4:3 and the stock 30 fps / CPU clock (apply_frame_rate). GBA, PSP and PS2: the host fixes the picture shape (content_aspect: 240x160,
 // 480x272, 4:3) and reads neither frame_rate nor cpu_clock, so the game keeps its own frame rate.
 const char* classic_extra()const{
  if(host_cel)return ", 240x160 picture, the game's own frame rate";
  switch(input_system()){case input::System::PSP:return ", 480x272 picture (the PSP's own wide screen), the game's own frame rate";
   case input::System::PS2:return ", 4:3, the game's own frame rate";case input::System::GBA:return ", 240x160 picture, the game's own frame rate";default:return native_fps()>=45.0?", 4:3, 60 fps":", 4:3, 30 fps";}}
 void toggle_classic(){set_look(look==Look::Classic?Look::Remastered:Look::Classic);if(input::input_log())std::fprintf(stderr,"[input] look -> %s\n",look==Look::Classic?"classic":"remastered");}
 // SELECT touch button: cycle the user-facing graphics presets in game. Every
 // step goes through the Video page's own keys and set_look(), so the menu
 // always shows the truth afterwards. GBA: Classic -> cel 3 -> 7 -> 11 ->
 // Classic (cel applies live in agb_flush). GameCube: Classic -> Remastered
 // (your Video settings) -> Enhanced (settings + cel/anime FX/HD textures on,
 // where the game allows them) -> Classic. See TOUCH-CONTROLS.md.
 void cycle_graphics(){
  if(host_cel){
   if(look==Look::Classic){settings.set("cel_level",3);set_look(Look::Remastered);}
   else if(int c=cel_level();c<3)settings.set("cel_level",3);
   else if(c<7)settings.set("cel_level",7);
   else if(c<11)settings.set("cel_level",11);
   else {set_look(Look::Classic);return;}
   show_toast("Graphics - "+graphics_summary()+", cel "+std::to_string(cel_level()));return;
  }
  const auto s=sys();
  if(s!=input::System::GC&&!(look_profile()&&look_profile()->enhanced_look)){toggle_classic();return;}
  const bool fx=native_cel.load()?settings.get("afx",0)!=0:(cel_shading()||settings.get("cel",0)!=0)&&settings.get("afx",0)!=0;
  if(look==Look::Classic){set_look(Look::Remastered);return;}
  if(!fx){
   if(!native_cel.load())settings.set("cel",1);
   settings.set("afx",1);settings.set("texture_pack",1);look=Look::Remastered;apply_textures();
   if(const auto* lp=look_profile()){show_toast("Enhanced graphics - "+graphics_summary()+", "+game_look_enhanced_text(*lp));return;}   // LOOK
   show_toast("Enhanced graphics - "+graphics_summary());return;
  }
  if(look_profile())settings.set("afx",0);   // LOOK: leaving Enhanced clears it, so the next Remastered step is the plain Remastered look
  else if(s==input::System::GC){if(!native_cel.load())settings.set("cel",0);settings.set("afx",0);}
  set_look(Look::Classic);
 }
 // Aspect ratio ("aspect": 0 Auto, 1 4:3, 2 16:9, 3 stretch). Widescreen cheats/settings make the game draw a 16:9
 // view squeezed into its 4:3 frame; 16:9 shows it at the right shape. Auto follows the game's own projections
 // (gxcore widescreen_votes) and switches after a few frames that agree, so menus and cut-ins do not flicker it.
 // Classic is the whole original console: 30 fps and the stock CPU clock too; any other look uses the settings.
 void apply_frame_rate(){if(!controls)return;if(host_cel){controls->frame_rate=0;controls->cpu_clock=0;return;}if(look==Look::Classic){controls->frame_rate=0;controls->cpu_clock=100;return;}
  controls->frame_rate=(native_fps()<45.0&&settings.get("frame_rate",0)==1)?60:0;controls->cpu_clock=settings.get("cpu_clock",0);}
 bool auto_wide=false;int auto_streak=0;
 // HD movie pack loaded (renderer sets it); the replacement shows when on and the look is not Classic.
 // Dynamic resolution (live_graphics.cpp dynres_step, dynamic_resolution.hpp): never above the chosen level; not in Classic.
 // Dynamic resolution resizes the GameCube EFB (live_graphics.cpp dynres_step); the GBA, PSP and PS2 pictures do not come from it, so it is a
 // GameCube setting only (2.2: it ran and did nothing on the GBA games, where it defaulted on).
 bool dynamic_resolution(){return look!=Look::Classic&&settings.get("dyn_res",0)!=0&&sys()==input::System::GC;}   // per presented picture: the console test only runs when the setting is on
 unsigned scale_setting(){if(host_cel)return unsigned(std::clamp((settings.get("agb_scale",3)+2)/3,1,3));return unsigned(std::clamp(settings.get("scale",int(internal_scale?*internal_scale:1u)),1,6));}
 // AGB cel strength 0..11 from "cel_level", migrating the legacy boolean "cel" (game_visuals.hpp).
 int cel_level()const{return resolve_cel_level(settings.values.contains("cel_level"),settings.get("cel_level",0),settings.values.contains("cel"),settings.get("cel",0));}
 std::atomic<double> host_target_fps{0.0};
 double known_native_fps()const{
  if(host_cel)return 16777216.0/280896.0;
  const double h=host_target_fps.load(std::memory_order_relaxed);
  if(h>=15.0&&h<=240.0)return h;
  for(const char* k:{"EOP_TARGET_FPS","NIMBUS_TARGET_FPS"}){
   if(const char* e=std::getenv(k);e&&*e){const double v=std::atof(e);if(v>=15.0&&v<=240.0)return v;}}
  const std::string id=game_id_text();
  if(id=="GZEE70")return 30.0;
  return 0.0;
 }
 double native_fps()const{
  const double k=known_native_fps();
  return k>0.0?k:60.0;
 }
 double hud_target_fps()const{
  const double base=known_native_fps();
  if(base<=0.0)return 0.0;
  if(!host_cel&&look!=Look::Classic&&base<45.0&&settings.get("frame_rate",0)==1)return 60.0;
  return base;
 }
 double target_fps()const{
  const double base=native_fps();
  if(!host_cel&&look!=Look::Classic&&base<45.0&&settings.get("frame_rate",0)==1)return 60.0;
  return base;
 }
 // Frame interpolation (live_graphics.cpp ip_*): an in-between picture for every 30 fps picture; never in Classic.
 bool frame_interp(){return !host_cel&&look!=Look::Classic&&settings.get("frame_interp",0)!=0;}
 // Stylized looks (gxcore set_stylize, applied every frame): cel-shaded fighters, anime-style effects; never in Classic.
 bool classic_look() const {return look==Look::Classic;}
 std::atomic<bool> native_cel{false};
 std::atomic<bool> host_cel{false}; // GBA fighter styling is performed by its picture producer, not the full-screen GX quad.
 // Each PS2 frame describes the available performance options as a bit mask.
 // Bit i enables the control for option i on the current renderer path.
 // Start with all approximations off.
 static constexpr const char* kPs2PerfKeys[4]={"ps2_perf_native_glow",nullptr,"ps2_perf_fast_bright","ps2_perf_fast_cutout"};   // index = the option's bit; [1] ("every other frame") was removed on the (flicker on Android)
 std::atomic<unsigned> ps2_perf_avail{0};
 std::atomic<bool> host_ps2{false},ps2_pack_loaded{false};std::atomic<std::uint64_t> ps2_pack_hits{0},ps2_pack_keys{0}; // set by each PS2 frame (ps2_render): its resolution row and pack state
 int psp_default_scale=3; // 2.3.5 Bug 38: 2x on Mali adapters (RG Slide), 3x on Adreno / desktop
 int ps2_default_scale=3; // 2.4 post-harvest: same Mali 2x / Adreno+desktop 3x rule for ps2_scale (synced once at settings-ready, NIMBUS_PS2_SETTINGS_READY)
#if defined(NIMBUS_PSP_GE) && NIMBUS_PSP_GE
 bool psp_builtin_catalog_available=false; // menu copies the host/core capability; never a texture-pack status
 // If the host provides a built-in English catalog, allow a language switch.
 // English is the default for that profile. Original selects the disc language.
 // The menu and frame reader must use the same initial setting.
#define NIMBUS_PSP_TEXT_LANGUAGE_DEFAULT 1
 std::atomic<bool> host_psp{false}; // set by the first PSP frame (psp_render); shows the PSP resolution entry, hides the GameCube one
#else
 struct HostPspOff{constexpr bool load(std::memory_order)const noexcept{return false;}};static constexpr HostPspOff host_psp{}; // PSP GE off: every host_psp test folds to false (no layout change)
#endif
 bool cel_shading(){return !native_cel&&!host_cel&&look!=Look::Classic&&settings.get("cel",0)!=0;}
 bool anime_fx(){return look!=Look::Classic&&settings.get("afx",0)!=0;}
 // LOOK (2.0): a PSP game with a look profile (game_looks.hpp): Enhanced = not Classic and "afx" on (the key the GFX cycle's Enhanced step sets).
 const GameLookRow* look_profile()const{return host_psp.load(std::memory_order_relaxed)?game_look(game_id_text().c_str()):nullptr;}
 bool enhanced_look(){return look_profile()&&look!=Look::Classic&&settings.get("afx",0)!=0;}
 // 2.0: the game takes the Enhanced chase camera choice (input_map.hpp kGameChaseCam; NIMBUS_GAME_ID first, as psp_game() reads it)
 bool chase_cam_game(){return (input::game_flags(game_id_text().c_str())&input::kGameChaseCam)!=0;}
 bool anime_lines(){return anime_fx()&&settings.get("afx_lines",0)!=0;}
 bool anime_impact(){return anime_fx()&&settings.get("afx_impact",0)!=0;}
 float anime_flash_cap(){return float(std::clamp(settings.get("afx_flash_max",25),0,40))*0.01f;}
 // Lighting FX (gxcore_draw.cpp lfx, applied every frame): hard-edged game shadows, ki-lit surroundings; never in Classic.
 int lfx_shadows(){return look!=Look::Classic?std::clamp(settings.get("lfx_shadows",0),0,2):0;}
 int lfx_kilight(){return look!=Look::Classic&&settings.get("lfx_kilight",0)!=0?1:0;}
 // World FX (gxcore_draw.cpp, WORLD_FX_STATUS.md): the group toggle "wfx", a preset "wfx_preset" (1 handheld, 2 desktop,
 // 3 high; picking one writes the feature keys, which stay individually switchable) and one key per feature.
 bool wfx_group(){return look!=Look::Classic&&settings.get("wfx",0)!=0;}
 uint32_t wfx_features(){uint32_t f=0;for(int i=0;i<10;i++)if(settings.get(aurora::gfx::gxcore::kWorldFxKeys[i],0)!=0)f|=1u<<i;return f;}
 int wfx_clouds(){return std::clamp(settings.get("wfx_clouds",0),1,3);}
 void wfx_apply_preset(int p){if(p<1||p>3)return;namespace gx=aurora::gfx::gxcore;
  for(int i=0;i<10;i++)settings.set(gx::kWorldFxKeys[i],(gx::kWorldFxPreset[p]>>i)&1u?(i==2?gx::kWorldFxPresetClouds[p]:1):0);}
 std::size_t movie_pack=0;bool hd_movies(){return movie_pack&&look!=Look::Classic&&settings.get("hd_movies",1)!=0;}
 std::atomic<float> content_aspect{0.f}; // Host-supplied native image proportions; 0 keeps the GameCube behavior.
 int applied_agb_scale=-1;
 void apply_agb_resolution(){if(!host_cel)return;int classic=look==Look::Classic;if(settings.get("agb_classic",-1)!=classic)settings.set("agb_classic",classic);int n=classic?1:std::clamp(settings.get("agb_scale",3),1,8);if(n!=applied_agb_scale){apply_scale(unsigned(std::clamp((n+2)/3,1,3)));applied_agb_scale=n;}}
 void apply_aspect(){const float native=content_aspect.load(std::memory_order_relaxed);if(native>0.f){aurora::window::set_present_aspect(native);return;}const int m=settings.get("aspect",0);
  if(look==Look::Classic){aurora::window::set_present_aspect(0.f);return;}  // the original look is 4:3 like the console
  aurora::window::set_present_aspect(m==2||(m==0&&auto_wide)?16.f/9.f:m==3?-1.f:0.f);}
 void update_aspect(){  // once a frame
  apply_agb_resolution();
  aurora::gfx::ai_upscale::set_hd_pack_loaded(hd_pack_loaded_now());
  if(content_aspect.load(std::memory_order_relaxed)>0.f){apply_aspect();apply_frame_rate();return;}
  auto& v=nimbus::gxcore::widescreen_votes();const std::uint32_t w=v.wide.exchange(0),n=v.normal.exchange(0);
  static const bool dbg=NIMBUS_DEVENV("SAGAS_ASPECT_DEBUG")!=nullptr;static std::uint32_t dw=0,dn=0,df=0;
  if(dbg){dw+=w;dn+=n;if(++df==60){std::fprintf(stderr,"[aspect] last 60 frames: %u wide, %u 4:3 votes\n",dw,dn);dw=dn=df=0;}}
  apply_aspect();apply_frame_rate();  // every frame: follows look changes made anywhere (swap, Video page edits leaving the swap)
  if(settings.get("aspect",0)!=0||w+n==0)return;
  if((w>n)==auto_wide){auto_streak=0;return;}
  if(++auto_streak<3)return;
  auto_wide=!auto_wide;auto_streak=0;apply_aspect();if(look!=Look::Classic)show_toast(auto_wide?"Widescreen detected - showing 16:9":"Back to 4:3");}
 // Short message in the top centre (look swaps, binding results, the menu's own confirmations); drawn even with the menu closed (providence_menu_frame).
 std::string toast;std::chrono::steady_clock::time_point toast_until{};
 bool key_paused=false;   // the Pause key holds the game: a notice stays on the screen until it goes on (pause_notice.hpp)
 void show_toast(const std::string& t){toast=t;toast_until=std::chrono::steady_clock::now()+std::chrono::milliseconds(2500);std::fprintf(stderr,"[menu] %s\n",t.c_str());}
 // Upscaled texture pack: on/off ("texture_pack") and resolution tier ("texture_tier": 0 = follow the internal
 // resolution, else 2/3/4/6...). A tiered pack picks the largest tier not above the wanted one.
 int texture_tier_wanted()const{const int t=settings.get("texture_tier",0);return t>0?t:int(internal_scale?*internal_scale:1);}
 void apply_textures(){namespace gx=aurora::gfx::gxcore;gx::set_texture_pack_enabled(settings.get("texture_pack",1)!=0);gx::set_texture_pack_tier(texture_tier_wanted());}
 bool hd_pack_loaded_now()const{
  const auto s=sys();
  if(s==input::System::PSP){
#if defined(NIMBUS_PSP_GE) && NIMBUS_PSP_GE
   return nimbus::sagas::psp_texpack_status().loaded;
#else
   return false;
#endif
  }
  if(s==input::System::PS2)return ps2_pack_loaded.load(std::memory_order_relaxed);
  if(s==input::System::GBA){const char* p=std::getenv("NIMBUS_AGB_PACK");return p&&*p&&std::strcmp(p,"none")!=0&&agb_pack_scale()>0u;}
  return aurora::gfx::gxcore::has_texture_pack()||aurora::gfx::gxcore::texture_pack_info().textures>0;
 }
 std::function<void()> on_ai_cache_flush;
 void flush_ai_caches(){aurora::gfx::gxcore::flush_texture_cache();if(on_ai_cache_flush)on_ai_cache_flush();}
 bool live_ai_supported()const{
  const auto s=sys();
  if(s==input::System::GC)return true;
#if defined(NIMBUS_PSP_GE) && NIMBUS_PSP_GE
  if(s==input::System::PSP)return true;
#endif
#if defined(NIMBUS_PS2_GS) && NIMBUS_PS2_GS
  if(s==input::System::PS2)return true;
#endif
  return false;
 }
 void apply_ai_mode(){
  namespace ai=aurora::gfx::ai_upscale;
  const bool pack=hd_pack_loaded_now();
  ai::set_hd_pack_loaded(pack);
  const bool ai_ok=live_ai_supported();
  const int saved=std::clamp(settings.get("ai_mode",0),0,2);
  ai::AiMode want=(!ai_ok||look==Look::Classic||pack)?ai::AiMode::Off:ai::AiMode(saved);
  const ai::AiMode prev=ai::effective_mode();
  if(!ai::set_mode(want))want=ai::AiMode::Off;
  if(ai::effective_mode()!=prev)flush_ai_caches();
 }
 // ---- AI (Live Real-Time Upscaling: Scout V2.1 / Worker V2, mutually exclusive, locked off when an HD pack is loaded) ----
 void page_ai(){
  using namespace nui;
  namespace ai=aurora::gfx::ai_upscale;
  const bool pack=hd_pack_loaded_now();
  ai::set_hd_pack_loaded(pack);
  const bool ai_ok=live_ai_supported();
  head("LIVE AI UPSCALING");
  if(pack)note("Locked off because an HD texture pack is already loaded for this game. Unlink the HD texture pack in the launcher and restart to use live AI upscaling.",kGold);
  else if(!ai_ok)note("Live AI upscaling runs on GameCube, PSP, and PS2. GBA games use the built-in HD cel renderer and GBA asset packs.");
  else note("Mutually exclusive real-time 4x texture upscalers. Both start off and stay off whenever an HD texture pack is loaded.");
  const bool scout_avail=ai::available(ai::AiMode::Scout);
  const bool worker_avail=ai::available(ai::AiMode::Worker);
  const ai::AiMode eff=(ai_ok&&!pack)?ai::effective_mode():ai::AiMode::Off;
  bool scout_on=(eff==ai::AiMode::Scout);
  bool worker_on=(eff==ai::AiMode::Worker);
  const bool scout_dis=pack||!ai_ok||!scout_avail;
  const bool worker_dis=pack||!ai_ok||!worker_avail;
  const char* scout_sub=pack?"Locked off while an HD texture pack is loaded"
   :!ai_ok?"Available on GameCube, PSP, and PS2"
   :!scout_avail?"Scout V2.1 weights are not available in this build"
   :"Lightweight real-time 4x (~380K weights) for handhelds, iGPUs, and everyday GPUs";
  const char* worker_sub=pack?"Locked off while an HD texture pack is loaded"
   :!ai_ok?"Available on GameCube, PSP, and PS2"
   :!worker_avail?"Worker V2 weights are not available in this build"
   :"Higher-quality real-time 4x (~4.09M weights) for fast discrete GPUs (e.g. RTX 5070)";
  if(toggle_row("##ai_scout",kIcSpark,"APIS Scout V2.1 (4x)",scout_sub,&scout_on,kNow,scout_dis)){
   const ai::AiMode next=scout_on?ai::AiMode::Scout:ai::AiMode::Off;
   settings.set("ai_mode",int(next));
   if(look==Look::Classic&&next!=ai::AiMode::Off)look=Look::Settings;
   const bool ok=ai::set_mode(look==Look::Classic?ai::AiMode::Off:next);
   flush_ai_caches();
   show_toast(ok?std::string("AI - ")+ai::mode_name(ai::effective_mode()):"Could not enable APIS Scout V2.1");
  }
  if(toggle_row("##ai_worker",kIcBolt,"APIS Worker V2 (4x)",worker_sub,&worker_on,kNow,worker_dis)){
   const ai::AiMode next=worker_on?ai::AiMode::Worker:ai::AiMode::Off;
   settings.set("ai_mode",int(next));
   if(look==Look::Classic&&next!=ai::AiMode::Off)look=Look::Settings;
   const bool ok=ai::set_mode(look==Look::Classic?ai::AiMode::Off:next);
   flush_ai_caches();
   show_toast(ok?std::string("AI - ")+ai::mode_name(ai::effective_mode()):"Could not enable APIS Worker V2");
  }
  const char* active_str=pack?"Off (HD pack loaded)"
   :!ai_ok?"Unavailable on this console"
   :(look==Look::Classic&&settings.get("ai_mode",0)!=0)?"Off (Classic graphics)"
   :ai::mode_name(eff);
  const Stat st[]={{"Active AI",active_str}};
  stat_card(st,1);
  if(ai_ok&&!pack&&!nui::S().touch)note("F9 cycles Off, Scout V2.1, Worker V2, and Off while you play.",kText3);
 }
 // GBA: the linked asset pack has one size (its map header's scale, 1-8); the picked tier never exceeds it, Auto follows the internal resolution.
 // The linked pack's tier folders (1x..8x holding map.nagbmap or pack.bin), or the one map/pack in the folder: scales, ascending.
 const std::vector<unsigned>& agb_pack_tiers()const{static std::vector<unsigned> cached;static bool done=false;if(done)return cached;done=true;const char* p=std::getenv("NIMBUS_AGB_PACK");if(!p||!*p||!std::strcmp(p,"none"))return cached;
  auto scale_of=[](const std::filesystem::path& f){std::ifstream in(f,std::ios::binary);char h[12]{};if(!in.read(h,12))return 0u;if(std::memcmp(h,"NAGBMAP1",8)&&std::memcmp(h,"NIMHDP1\0",8)&&std::memcmp(h,"NIMHDP2\0",8))return 0u;const unsigned v=uint8_t(h[8])|unsigned(uint8_t(h[9]))<<8;return v>=1&&v<=8?v:0u;};
  auto file_in=[&](const std::filesystem::path& d,unsigned& s){std::error_code ec;for(const char* n:{"map.nagbmap","pack.bin"})if(std::filesystem::is_regular_file(d/n,ec)){s=scale_of(d/n);return s!=0;}return false;};
  std::filesystem::path root(p);unsigned s=0;if(file_in(root,s)){cached.push_back(s);return cached;}
  for(unsigned n=1;n<=8;n++)if(file_in(root/(std::to_string(n)+"x"),s))cached.push_back(s);std::sort(cached.begin(),cached.end());return cached;}
 unsigned agb_pack_scale()const{const auto& t=agb_pack_tiers();return t.empty()?0u:t.back();}
 // The tier folder a wanted scale uses: the largest not above it, else the smallest (the renderer downsamples that one).
 unsigned agb_pack_folder(unsigned wanted)const{const auto& t=agb_pack_tiers();if(t.empty())return 0;unsigned pick=t.front();for(unsigned s:t)if(s<=wanted)pick=s;return pick;}
 unsigned agb_texture_tier()const{const unsigned pack=agb_pack_scale();if(!pack)return 0;const int t=settings.get("texture_tier",0);const unsigned want=t>0?unsigned(t):unsigned(std::clamp(settings.get("agb_scale",3),1,8));return std::min(want,pack);}

 // Show only the settings read by the selected console. Any row that nothing
 // reads for the running game is not shown; its key stays in settings.ini untouched.
 NetplayView netplay;  // Nimbus Netplay: stats from the host (live_graphics metrics()), the Online page
 int page=0;
 // A game of the table (input_map.hpp). The looks and shortcuts made for those games start switched off in any other: it is drawn as it is.
 bool psp_listed()const{return input::game_flags(game_id_text().c_str())!=0;}
 bool psp_game()const{return input_system()==input::System::PSP;} // 1.9 INPUT: the PSP host sets NIMBUS_GAME_ID, it never fills the 8-byte game_id. 2.0 GS B0: exact id table (input_map.hpp), no "ULUS" prefix
 // 1.9 INPUT: which console's buttons this game has (the host sets NIMBUS_GAME_ID; GameCube hosts only fill controls->game_id).
 std::string game_id_text()const{if(const char* e=std::getenv("NIMBUS_GAME_ID");e&&*e)return e;return controls?std::string(controls->game_id,strnlen(controls->game_id,sizeof controls->game_id)):std::string();}
 input::System input_system()const{return input::system_of(game_id_text().c_str());}
 // The console the menu shows rows for: by the game's id (the one game table), and while a game has not told its id yet, by the frames it sends.
 input::System sys()const{const std::string id=game_id_text();if(!id.empty())return input::system_of(id.c_str());
  return host_psp.load(std::memory_order_relaxed)?input::System::PSP:host_ps2.load(std::memory_order_relaxed)?input::System::PS2:host_cel.load()?input::System::GBA:input::System::GC;}
 bool speed_works()const{return !fixed_game_speed;}   // ctl->speed: every host (2.2 CORE: the PS2 host reads controls+0 as the PSP host does, nimbushost_ps2_gfx.c); a host that fixes the speed says so (NIMBUS_FIXED_GAME_SPEED)
 // 2.2 MENU (2026-11-15): one rule for the fast-forward key, the controller shortcut and the touch pill: a speed that can change, no netplay
 // session (the consoles run in step), not a window of a two-console LOCAL 2 PLAYERS pair (local2.hpp).
 // Speed changes are available during single-player sessions.
 // Lock speed to 100 percent and disable fast-forward for network and local multiplayer.
 // Keep the locked control visible so a saved single-player preference is not lost.
 bool multiplayer_now()const{return fixed_game_speed||netplay.active()||local2_player()!=0||local2_shared();}
 bool ff_allowed()const{return speed_works()&&!multiplayer_now();}
 // 2.2 MENU B19 (2026-11-16): save states. states_console: the console's host answers save_request / load_request (nimbushost-ee.c,
 // nimbushost-agb-native.c, nimbushost-psp.c with nimbushost_psp_menu_state.h, nimbushost-ps2.c with nimbushost_ps2_menu_state.h; PSP and PS2
 // since 2.2). states_work: usable now, never in a multiplayer session: there every console's menu says "Save states are off
 // while playing with others" instead of offering buttons a host refuses, and F5 / F7 set nothing (live_graphics.cpp handle_key).
 bool states_console()const{const auto s=sys();return s==input::System::GC||s==input::System::GBA||s==input::System::PSP||s==input::System::PS2;}
 bool states_work()const{return states_console()&&!multiplayer_now();}
 // 2.2 MENU B19 (2026-11-16: a refused or failed state request tells the player, every console, never a silent button): each host writes ONE
 // line to <state folder>/.state-status after serving a request of this menu, "<stamp> <kind> <file>" (PSP / PS2: nimbushost_menu_state_maker.h
 // nms_status; nimbushost-ee.c and nimbushost-agb-native.c menu_state_status). state_request_sent() keeps the line as it was; state_status_tick(),
 // every drawn frame, shows a new line as a toast (up to 15 s after the request; a host without the line shows nothing more, as before).
 std::filesystem::path state_folder()const{
#ifdef _WIN32
  if(const wchar_t* wd=_wgetenv(L"NIMBUS_STATE_DIR");wd&&*wd)return std::filesystem::path(wd);
#endif
  const char* sd=std::getenv("NIMBUS_STATE_DIR");return sd&&*sd?utf8_path(sd):std::filesystem::path("user/states");}
 std::string state_status_line()const{std::ifstream in(state_folder()/".state-status");std::string l;std::getline(in,l);return l;}
 std::chrono::steady_clock::time_point state_wait_until{},state_next_poll{};std::string state_status_before;
 void state_request_sent(){state_status_before=state_status_line();state_wait_until=std::chrono::steady_clock::now()+std::chrono::seconds(15);state_next_poll={};}
 void state_status_tick(){
  const auto now=std::chrono::steady_clock::now();if(now>state_wait_until||now<state_next_poll)return;state_next_poll=now+std::chrono::milliseconds(250);
  const std::string l=state_status_line();if(l.empty()||l==state_status_before)return;state_wait_until={};
  std::istringstream in(l);std::string stamp,kind;in>>stamp>>kind;
  if(kind=="saved")show_toast("Save state saved");else if(kind=="loaded")show_toast("Save state loaded");
  else if(kind=="refused")show_toast("This save state was made by another version and can't be loaded");
  else if(kind=="damaged")show_toast("This save state could not be loaded");else if(kind=="none")show_toast("No save states yet");
  else if(kind=="off")show_toast("Save states are off while playing with others");else if(kind=="failed")show_toast("The save state could not be saved");
  else if(kind=="recording")show_toast("Save states are off while the game is recorded or replayed");else if(kind=="unsupported")show_toast("This game has no save states");}
 bool cheats_work()const{return sys()==input::System::GC;}   // cheats_enabled / cheats_gen: nimbushost-ee.c only
 // The pages of the menu by their numbers (providence_menu.hpp kPages): 2 Save states and 6 Cheats exist only where the console has them.
 bool page_listed(int i)const{return i==2?(states_console()||!save_choice.file.empty()):i==6?cheats_work():true;}   // 2 SAVES: the single-player save (every game started by Nimbus) and the save states (every console)
 // ----: the single-player save. The start code (platform/linux|windows/bootstrap.cpp, Android android_main.cpp)
 // hands the game the file that holds the choice (NIMBUS_SAVE_CHOICE_FILE, in the game's own data folder, 5.1) and NIMBUS_SAVE_UNLOCKED=0 when
 // the game has no provided unlocked save, and reads the choice at the NEXT single-player start, never during a game. Multiplayer (Quick
 // Match, host, join, lobby, party, room, LOCAL 2 PLAYERS) always starts on the provided unlocked save whatever it says. The key:
 // single_player_save accepts own or unlocked. The default is own.
 struct SaveChoice{std::string file;bool unlocked_available=true;int value=0;};   // value 0 = own, 1 = unlocked
 SaveChoice save_choice;
 // a UTF-8 string as a path (std::filesystem::u8path is deprecated in C++20, which every platform builds the renderer with)
 static std::filesystem::path utf8_path(const std::string& s){return std::filesystem::path(std::u8string(s.begin(),s.end()));}
 void load_save_choice(){
  const char* f=std::getenv("NIMBUS_SAVE_CHOICE_FILE");save_choice.file=f&&*f?f:"";const char* u=std::getenv("NIMBUS_SAVE_UNLOCKED");save_choice.unlocked_available=!(u&&u[0]=='0');
  save_choice.value=0;if(save_choice.file.empty())return;std::ifstream in(utf8_path(save_choice.file));std::string line;
  while(std::getline(in,line)){const auto p=line.find('=');if(p!=std::string::npos&&line.substr(0,p)=="single_player_save")save_choice.value=line.compare(p+1,8,"unlocked")==0?1:0;}}
 bool store_save_choice(int v){   // written whole through a temp file and a rename: a crash never leaves half a file
  if(save_choice.file.empty())return false;const auto path=utf8_path(save_choice.file);auto tmp=path;tmp+=".tmp";std::error_code ec;
  std::filesystem::create_directories(path.parent_path(),ec);
  {std::ofstream o(tmp,std::ios::binary|std::ios::trunc);if(!o)return false;o<<"# The save a single-player start uses (own = your save, unlocked = the provided unlocked save); multiplayer always uses the unlocked save\n"
   <<"single_player_save="<<(v?"unlocked":"own")<<"\n";if(!o.good())return false;}
  std::filesystem::rename(tmp,path,ec);if(ec){std::filesystem::remove(path,ec);std::filesystem::rename(tmp,path,ec);}
  if(ec)return false;save_choice.value=v;return true;}

 // ---- the rows (providence_ui.hpp draws them; these keep the stored keys). A label may end in " (next launch)" (the NEXT LAUNCH chip) and may
 // carry its one-line description after " - ".
 struct RowLabel{std::string title,sub;nui::When when=nui::kNow;};
 static RowLabel parse_label(const char* label,const char* sub){
  RowLabel r;std::string s=label?label:"";const std::string nl=" (next launch)";
  if(s.size()>nl.size()&&s.compare(s.size()-nl.size(),nl.size(),nl)==0){s.resize(s.size()-nl.size());r.when=nui::kNextLaunch;}
  if(sub){r.title=s;r.sub=sub;return r;}
  if(const auto k=s.find(" - ");k!=std::string::npos){r.title=s.substr(0,k);r.sub=s.substr(k+3);}else r.title=s;
  return r;}
 bool combo(const char* label,const std::string& key,const nui::Items& items,int def,const char* sub=nullptr,int ic=nui::kNone,nui::When when=nui::kNow,bool disabled=false){
  RowLabel l=parse_label(label,sub);if(when!=nui::kNow)l.when=when;
  int v=settings.get(key,def);
  if(nui::choice_row(key.c_str(),ic,l.title.c_str(),l.sub.c_str(),items,&v,l.when,disabled)){settings.set(key,v);return true;}
  return false;
 }
 bool check(const char* label,const std::string& key,int def,const char* sub=nullptr,int ic=nui::kNone,nui::When when=nui::kNow,bool disabled=false){
  RowLabel l=parse_label(label,sub);if(when!=nui::kNow)l.when=when;bool v=settings.get(key,def)!=0;
  if(nui::toggle_row(key.c_str(),ic,l.title.c_str(),l.sub.c_str(),&v,l.when,disabled)){settings.set(key,v?1:0);return true;}
  return false;
 }
 bool slider(const char* label,const std::string& key,int lo,int hi,int def,const char* fmt,const char* sub,int ic,int key_step=1){
  int v=std::clamp(settings.get(key,def),lo,hi);if(nui::slider_row(key.c_str(),ic,label,sub,&v,lo,hi,fmt,key_step)){settings.set(key,v);return true;}return false;
 }
 // b13: "LABEL  < v >". Activate (tap, click, A / Enter) = next value, wrapping; while the row has focus, left / right step without wrapping.
 bool stepper(const char* label,const std::string& key,int lo,int hi,int def,const char* sub,nui::When when){
  int v=std::clamp(settings.get(key,def),lo,hi);if(nui::stepper_row(key.c_str(),nui::kIcCamera,label,sub,&v,lo,hi,when)){settings.set(key,v);return true;}return false;
 }
 const char* pack_slot()const{return sys()==input::System::GBA?"HD asset pack":"HD textures";}
 std::string link_hint()const{return std::string("Set the game's ")+pack_slot()+" in the host and restart the game.";}

 // ---- VIDEO ---------------------------------------------------------------------------------------------------------------------
 DecodeUi decode_ui;  // vertex decoding (GameCube): what the renderer measured (live_graphics.cpp decode_status)
 void page_video(){
  using namespace nui;const auto s=sys();const bool gc=s==input::System::GC,gba=s==input::System::GBA,psp=s==input::System::PSP,ps2=s==input::System::PS2;
  const unsigned flags=input::game_flags(game_id_text().c_str());const char* kRes="A sharper picture costs more GPU time";
  head("PICTURE");
  const int k=settings.get("scale",int(*internal_scale));
  if(psp){
#if defined(__ANDROID__)
   const bool handheld=true;   // HD-LIVE-2: handhelds offer 1x-5x (RENDER-PERF r4); a saved 6x-8x stays listed with a warning
#else
   const bool handheld=false;
#endif
   const auto sc=nimbus::sagas::psp_scale_items(handheld,settings.get("psp_scale",psp_default_scale));nui::Items sci;for(const auto& q:sc)sci.push_back({q.first,q.second.c_str()});
   if(combo("Internal resolution","psp_scale",sci,psp_default_scale,kRes,kIcGrid))look=Look::Settings;
#if defined(NIMBUS_PSP_GE) && NIMBUS_PSP_GE
   // 1.7 / 1.8: Ink outlines, Ink width and Shadows are Tag Team's own effects (Another Road and Shin Budokai render byte-identical frames with
   // them, Ridge Racer 2 has none): the game table's kGameTagTeamLook says where they show. Energy effects (psp_ki) change the auras of the three
   // fighters; a game with a look profile (Ridge Racer 2) has the Enhanced look instead.
   if(flags&input::kGameTagTeamLook){
    if(combo("Ink outlines","psp_outline",{{0,"Original - 480 x 272 mask"},{2,"Smooth 2x"},{3,"Smooth 3x"},{4,"Smooth 4x"},{8,"Full - the internal resolution"}},NIMBUS_PSP_OUTLINE_DEFAULT,"How finely the character outlines are drawn",kIcPen))look=Look::Settings;
    combo("Ink width","psp_ink_width",{{0,"Original - one pixel of the game's own picture"},{1,"1 px - hairline"},{2,"2 px"},{3,"3 px"},{4,"4 px"},{6,"6 px"},{8,"8 px"}},0,"Thickness of the character outlines",kIcPen);
    combo("Shadows","psp_shadows",{{1,"Enhanced - a sharp silhouette"},{0,"Original - the game's own"}},1,"Character shadows on the ground",kIcDrop);}
   if(const auto* lp=look_profile()){
    {std::string sub=game_look_enhanced_text(*lp);if(!sub.empty())sub[0]=char(std::toupper((unsigned char)sub[0]));check("Enhanced look","afx",0,sub.c_str(),kIcSpark);}   // LOOK: profile games: the Enhanced look instead of the energy effects row
    // 2.0 (CAM's Enhanced chase camera): only a game with kGameChaseCam, only in the Enhanced look; key chase_cam (default 2);
    // The chase camera stepper takes effect on the next field.
    if(chase_cam_game()&&enhanced_look())stepper("Chase camera","chase_cam",1,3,2,"The third-person camera of the Enhanced look",settings.get("pause_in_menu",1)?kOnResume:kNow);}
   else combo("Energy effects","psp_ki",{{1,"Anime - hot core, banding, bright rim"},{0,"Original"}},int(psp_listed()),"How auras and energy attacks are drawn",kIcSpark);
  // The GAME TEXT toggle (the GvG branch's "Text language" section: it was lost when that branch merged the rewritten menu, ced12a69; restored here in the
  // new menu's form, at the END of the PSP picture rows: first on the page, one press with the menu open flipped it). Shown only for a game whose core carries the built-in catalog; the shared menu = Linux, Windows and Android.
   if(psp_builtin_catalog_available){
   if(combo("Game text","text_language",{{1,"English"},{0,"Original"}},NIMBUS_PSP_TEXT_LANGUAGE_DEFAULT,"The language of the game's own text; it does not depend on HD textures",kIcPen))
    show_toast(settings.get("text_language",NIMBUS_PSP_TEXT_LANGUAGE_DEFAULT)==1?"Game text - English":"Game text - Original");}
#endif
  }
  else if(ps2){   // the PS2 renderer reads ps2_scale, never the GameCube "scale"
#if defined(__ANDROID__)
   combo("Internal resolution","ps2_scale",{{1,"1x - 640 x 448"},{2,"2x - 1280 x 896"},{3,"3x - 1920 x 1344"},{4,"4x - 2560 x 1792"},{5,"5x - 3200 x 2240"}},ps2_default_scale,kRes,kIcGrid);
#else
   combo("Internal resolution","ps2_scale",{{1,"1x - 640 x 448"},{2,"2x - 1280 x 896"},{3,"3x - 1920 x 1344"},{4,"4x - 2560 x 1792"},{5,"5x - 3200 x 2240"},{6,"6x - 3840 x 2688"},{7,"7x - 4480 x 3136"},{8,"8x - 5120 x 3584"}},ps2_default_scale,kRes,kIcGrid);
#endif
   if(flags&input::kGameDepthBlur)check("Distance blur","ps2_depth_blur",NIMBUS_PS2_DEPTH_BLUR_DEFAULT,"The game's own blur of far scenery, as on the console",kIcDrop);   // Off by default on desktop and on by default on Android.
  }
  else if(gba){if(combo("Internal resolution","agb_scale",{{1,"1x - 240 x 160 (original)"},{2,"2x - 480 x 320"},{3,"3x - 720 x 480"},{4,"4x - 960 x 640"},{6,"6x - 1440 x 960"},{8,"8x - 1920 x 1280"}},3,kRes,kIcGrid)){look=Look::Settings;apply_agb_resolution();}
   combo("Cel shading","cel_level",{{0,"Off"},{1,"1 - subtle"},{2,"2"},{3,"3 - standard"},{4,"4"},{5,"5"},{6,"6"},{7,"7 - strong"},{8,"8"},{9,"9"},{10,"10"},{11,"11 - strongest"}},cel_level(),"Colour bands on the characters and darker outlines",kIcPen);}
  else if(combo("Internal resolution","scale",{{1,"1x - 640 x 480 (original)"},{2,"2x - 1280 x 960"},{3,"3x - 1920 x 1440"},{4,"4x - 2560 x 1920"},{5,"5x - 3200 x 2400"},{6,"6x - 3840 x 2880"}},k,kRes,kIcGrid))set_scale(unsigned(settings.get("scale",1)));
  if(gc){   // the GameCube picture's own rows (its EFB, gxcore and aurora; none of the other consoles' paths reads them)
   if(check("Dynamic resolution","dyn_res",0,"Lowers the resolution while the GPU cannot keep up; the choice above is the highest",kIcGauge)&&!dynamic_resolution())apply_scale(scale_setting());
   if(dynamic_resolution()){char b[64];std::snprintf(b,sizeof b,"Dynamic resolution is at %.2fx now.",efb_scale);note(b);}
   if(content_aspect.load(std::memory_order_relaxed)<=0.f&&combo("Aspect ratio","aspect",{{0,"Auto - 16:9 when the game draws widescreen"},{1,"4:3 - original"},{2,"16:9 - widescreen"},{3,"Stretch to the window"}},0,
    settings.get("aspect",0)==0?(auto_wide?"Auto: the game is drawing 16:9 now":"Auto: the game is drawing 4:3 now"):"The shape of the picture",kIcWindow))apply_aspect();
   check("Frame interpolation","frame_interp",0,"Experimental: an in-between picture for every game picture",kIcFilm);
  }
  if(movie_pack)check("HD movies","hd_movies",1,"Upscaled movies; Classic graphics show the original ones",kIcFilm);   // every console with a linked movie pack (Sagas, Ridge Racer 2: live_graphics.cpp update_movie_override)
  if(gc){
   head("EFFECTS");
   if(native_cel)note("This game's own cel shading is kept as it is.");
   else check("Cel shading","cel",0,"Sculpted shadows and selective ink on the characters",kIcPen);   // was unreachable in the 1.x page (a dead else); the GFX button sets the same key
   check("Anime effects","afx",0,"Coloured energy, see-through auras and soft smoke",kIcSpark);
   combo("Shadows","lfx_shadows",{{0,"Original"},{1,"Hard-edged"},{2,"Sharper - characters redrawn into the shadow"}},0,"How the game's shadows are drawn",kIcDrop);
   check("Speed lines","afx_lines",0,"Bursts on energetic effects (with Anime effects)",kIcBolt,kNow,!anime_fx());
   check("Impact accents","afx_impact",0,"Short flashes on hits (with Anime effects)",kIcBolt,kNow,!anime_fx());
   slider("Impact brightness","afx_flash_max",0,40,25,"%d%%","0 switches the flash off",kIcSun);
   check("Energy lighting","lfx_kilight",0,"Coloured light from energy effects on the surroundings",kIcSun);
   check("World effects","wfx",0,"Stylised sky, water, haze and light for the surroundings",kIcLayers);
   if(settings.get("wfx",0)){
    if(combo("World effects preset","wfx_preset",{{0,"Custom"},{1,"Handheld - light"},{2,"Desktop"},{3,"High - adds contact shading and reflections"}},0,"Sets the switches below; each stays changeable",kIcLayers))wfx_apply_preset(settings.get("wfx_preset",0));
    auto feat=[&](const char* label,const char* key,const char* sub){if(check(label,key,0,sub))settings.set("wfx_preset",0);};
    feat("Painted sky","wfx_sky","A flat gradient sky");
    if(combo("Clouds","wfx_clouds",{{0,"Off"},{1,"1 layer"},{2,"2 layers"},{3,"3 layers"}},0,""))settings.set("wfx_preset",0);
    feat("Stylised water","wfx_water","Scrolling highlight bands and a rim");
    feat("Colour grade","wfx_lut","");
    feat("Painted depth haze","wfx_haze","");
    feat("Banded fog","wfx_fogbands","");
    feat("Sun shafts","wfx_sunshafts","");
    feat("Heat haze","wfx_heathaze","Around energy effects");
    feat("Contact shading","wfx_ssao","Soft shade where surfaces meet");
    feat("Reflections","wfx_ssr_water","On water and wet ground");}
  }
  textures_section();
  head("CLASSIC AND REMASTERED");
  {bool classic=look==Look::Classic;
   if(toggle_row("##classic",kIcEye,"Classic graphics","The game as it first looked",&classic))set_look(classic?Look::Classic:Look::Remastered);
   const Stat st[]={{"On screen now",graphics_summary()+(look==Look::Classic?"  (Classic)":look==Look::Remastered?"  (Remastered)":"")}};stat_card(st,1);
   note(std::string("Classic is 1x with the game's own textures")+classic_extra()+". Switch while you play: "+hotkey_name("hotkey:classic","F2")+" on a keyboard, "+pad_key_name("padkey:classic")+" on a controller"
    +(nui::S().touch?", GFX on the touch screen":"")+". The switch is not saved; changing a setting above leaves it.");}
  head("DISPLAY");
#if !defined(__ANDROID__)
  if(check("Full screen","fullscreen",0,nullptr,kIcWindow))aurora::window::set_fullscreen(settings.get("fullscreen",0)!=0);   /* desktop only: Android always runs full screen (1.7) */
#endif
  check("Vertical sync (next launch)","vsync",0,"Waits for the screen's refresh: no tearing, a little more delay",kIcSync);
  // 2.2 (stale rows are removed): no graphics API choice. Every game runs on Vulkan (2.0); a key saved by an older build is
  // set back to Auto at the next start (live_graphics.cpp), so an old settings.ini stays harmless.
  if(gc){combo("Antialiasing (next launch)","msaa",{{1,"Off"},{4,"4x MSAA"}},1,"Smooths the edges of 3D shapes",kIcGrid);
   combo("Anisotropic filtering (next launch)","anisotropy",{{1,"1x"},{2,"2x"},{4,"4x"},{8,"8x"},{16,"16x"}},1,"Sharper textures seen at a slant",kIcLayers);
   head("ADVANCED");
   {int mode=std::clamp(settings.get("decode",0),0,2);
    if(choice_row("decode",kIcChip,"Vertex decoding",decode_ui.pinned?"Fixed for this run":"Where the game's shapes are prepared",{{0,"Auto - measured at start-up"},{1,"GPU"},{2,"CPU"}},&mode,kNow,decode_ui.pinned))settings.set("decode",mode);
    if(action_row("##measure",kIcClock,"Measure again","The game stops for about a second",nullptr,true,false,decode_ui.pinned))decode_ui.measure_request=true;
    if(!decode_ui.info.empty())note(decode_ui.info,kText3);}}
  note("Settings apply at once unless a row says NEXT LAUNCH.",kText3);
 }
 // The HD textures of the game's console: its own switch, its sizes and what its renderer really loaded.
 void textures_section(){
  using namespace nui;namespace gx=aurora::gfx::gxcore;const auto s=sys();const bool classic=look==Look::Classic;
  head("TEXTURES");
  static const nui::Items kTier8{{0,"Auto - match the internal resolution"},{1,"1x"},{2,"2x"},{3,"3x"},{4,"4x"},{5,"5x"},{6,"6x"},{7,"7x"},{8,"8x"}};
  const char* kTexSub="Original textures or the HD pack supplied by the host";const char* kSizeSub="Which size of the pack's textures to use";
  if(s==input::System::PSP){
#if defined(NIMBUS_PSP_GE) && NIMBUS_PSP_GE
   const auto ps=nimbus::sagas::psp_texpack_status();const char* pe=std::getenv("NIMBUS_PSP_TEX_PACK");
   const bool configured=ps.configured||(!ps.tried&&pe&&*pe&&std::strcmp(pe,"none")!=0);
   if(!configured){note("No HD pack is linked for this game. "+link_hint());return;}
   if(combo("Textures","texture_pack",{{0,"Original - the game's own"},{1,"HD pack"}},1,kTexSub,kIcPack))look=Look::Settings;
   if(settings.get("texture_pack",1)&&combo("HD pack size","texture_tier",kTier8,0,kSizeSub,kIcLayers))look=Look::Settings;
   std::string line;unsigned col=kText2;   // HD-LIVE-2: the pack's state in plain words (the reason a pack was refused is shown, not only logged)
   if(!ps.tried)line="HD pack linked. It loads when the game starts drawing.";
   else if(!ps.loaded){line="The HD pack could not be used: "+ps.message+". The game draws its own textures.";col=kDangerText;}
   else{std::string tiers;for(unsigned t:ps.tiers)tiers+=(tiers.empty()?"":", ")+std::to_string(t)+"x";
    line="HD pack loaded: "+std::to_string(ps.keys)+" textures ("+tiers+"). In use now: "+std::to_string(ps.hits)+".";
    if(ps.cache_state==1){const unsigned pct=ps.cache_total?unsigned(uint64_t(ps.cache_done)*100/ps.cache_total):0;line+=" Preparing the pack: "+std::to_string(pct)+"% (once; HD textures appear as they are ready).";}   // PACK-CACHE
    else if(ps.cache_state==3)line+=" The pack is read as you play.";
    if(ps.decode_failures)line+=" Unreadable: "+std::to_string(ps.decode_failures)+".";}
   if(classic)line+=" Classic graphics show the game's own textures.";
   note(line,col);
#endif
   return;
  }
  if(s==input::System::GBA){
   const char* pack=std::getenv("NIMBUS_AGB_PACK");const bool linked=pack&&*pack&&std::strcmp(pack,"none");
   const unsigned ps=linked?agb_pack_scale():0u;
   if(!linked||!ps){note("No HD pack is linked for this game. "+link_hint());return;}
   if(combo("Textures","texture_pack",{{0,"Original - the game's own"},{1,"HD pack"}},1,kTexSub,kIcPack)){look=Look::Settings;apply_textures();}
   if(settings.get("texture_pack",1)){   // every tier is selectable (1x-4x, further up to the pack's own size) or Auto; a tier above the pack's size uses the pack as linked
    nui::Items items{{0,"Auto - match the internal resolution"}};static const char* const names[]={"1x","2x","3x","4x","5x","6x","7x","8x"};
    for(unsigned t=1;t<=std::max(4u,ps);t++)items.push_back({int(t),names[t-1]});
    if(combo("HD pack size","texture_tier",items,0,kSizeSub,kIcLayers))look=Look::Settings;}
   const unsigned used=agb_texture_tier(),folder=agb_pack_folder(used);
   std::string line="HD pack linked. In use now: the "+std::to_string(used)+"x textures"+(folder>used?" (made smaller from "+std::to_string(folder)+"x).":".");
   if(classic)line+=" Classic graphics show the game's own textures.";
   note(line);return;
  }
  if(s==input::System::PS2){   // the PS2 pack is the renderer's own (ps2_pack_loaded), not the GameCube pack table (every PS2 game: before 2.2 only BT3 had this branch)
   const char* pack=std::getenv("NIMBUS_PS2_TEX_PACK");const bool configured=ps2_pack_loaded.load(std::memory_order_relaxed)||(pack&&*pack&&std::strcmp(pack,"none")!=0);
   if(!configured){note("No HD pack is linked for this game. "+link_hint());return;}
   if(combo("Textures","texture_pack",{{0,"Original - the game's own"},{1,"HD pack"}},1,kTexSub,kIcPack))look=Look::Settings;
   if(settings.get("texture_pack",1)&&combo("HD pack size","texture_tier",kTier8,0,kSizeSub,kIcLayers))look=Look::Settings;
   const auto pk=ps2_pack_keys.load(std::memory_order_relaxed),ph=ps2_pack_hits.load(std::memory_order_relaxed);
   std::string line=ps2_pack_loaded.load(std::memory_order_relaxed)?(pk?"HD pack loaded: "+std::to_string(pk)+" textures. In use so far: "+std::to_string(ph)+".":"HD pack loaded. Textures in use so far: "+std::to_string(ph)+"."):"No HD pack is loaded for this game. "+link_hint();
   if(classic)line+=" Classic graphics show the game's own textures.";
   note(line);return;
  }
  const auto info=gx::texture_pack_info();
  if(info.textures==0){note("No HD pack is linked for this game. "+link_hint());return;}
  if(combo("Textures","texture_pack",{{0,"Original - the game's own"},{1,"HD pack"}},1,kTexSub,kIcPack)){look=Look::Settings;apply_textures();}
  std::string line="HD pack loaded: "+std::to_string(info.textures)+" textures";
  if(!info.tiers.empty()){
   nui::Items items{{0,"Auto - match the internal resolution"}};static std::vector<std::string> names;names.clear();names.reserve(info.tiers.size());
   for(int t:info.tiers)names.push_back(std::to_string(t)+"x");
   for(size_t i=0;i<info.tiers.size();i++)items.push_back({info.tiers[i],names[i].c_str()});
   if(combo("HD pack size","texture_tier",items,0,kSizeSub,kIcLayers)){look=Look::Settings;apply_textures();}
   int used=0;for(int t:info.tiers)if(t<=texture_tier_wanted())used=t;if(!used)used=info.tiers.front();
   line+=". In use now: the "+std::to_string(used)+"x textures";}
  note(line+(nui::S().touch?std::string("."):". "+hotkey_name("hotkey:texture_pack","F6")+" switches HD textures on and off while you play."));   // 2.2 MENU: no key named on a touch device (as the overlay note)
 }

 // ---- PERFORMANCE ---------------------------------------------------------------------------------------------------------------
 void page_performance(const HudMetrics& m){
  using namespace nui;const auto s=sys();(void)m;
  head("SPEED");
  if(multiplayer_now()){int pct=100;   // shown, locked at 100 % (the hosts also ignore a speed request during a session)
   slider_row("##speedlocked",kIcGauge,"Game speed",local2_player()||local2_shared()?"Locked at 100% in local 2 players":"Locked at 100% while playing online",&pct,0,400,"%d%%",5,kNow,true);
   note("Every game in a session runs at the same speed, so the game speed and fast-forward stay off until it ends.",kText3);}
  else if(speed_works()){int pct=int(std::lround(controls->speed*100));
   if(slider_row("speed",kIcGauge,"Game speed","100% is normal speed. Set 0 to run uncapped.",&pct,0,400,"%d%%",5)){controls->speed=pct/100.0;settings.set("speed",pct);}}
  check("Pause while this menu is open","pause_in_menu",1,"An online session never pauses",kIcPause);
  if(s==input::System::GBA)note("The game runs at its own 59.73 frames a second.");
  if(s==input::System::GC){   // frame_rate / cpu_clock: the GameCube host
   if(native_fps()<45.0){
    if(combo("Frame rate","frame_rate",{{0,"30 fps - original"},{1,"60 fps - experimental"}},0,"60 fps is experimental and can double CPU and GPU work.",kIcFilm))apply_frame_rate();
   } else {
    char fn[64];std::snprintf(fn,sizeof fn,"The game runs at its own %.0f frames a second.",native_fps());note(fn);
   }
   if(combo("CPU clock","cpu_clock",{{0,native_fps()<45.0?"Auto - stock at 30 fps, 500% at 60 fps":"Auto - stock 100%"},{100,"100% - stock"},{200,"200%"},{300,"300%"},{500,"500%"}},0,"Changes CPU timing while keeping the same game speed.",kIcChip))apply_frame_rate();}
  if(const unsigned av=ps2_perf_avail.load(std::memory_order_relaxed);s==input::System::PS2&&av){   // the performance options, default off = the exact picture
   head("FASTER PICTURE");
#if defined(__ANDROID__)
   {int on=0,n=0;for(int i=0;i<4;i++)if((av&(1u<<i))&&kPs2PerfKeys[i]){n++;on+=settings.get(kPs2PerfKeys[i],0)!=0;}int v=on==0?0:on==n?1:2;   // On = all of them, Off = none, any mix = Custom (choosing Custom changes nothing)
    if(choice_row("##ps2perfmode",kIcBolt,"Performance mode","Sets the options below together: faster on slower devices, the picture differs slightly",{{0,"Off"},{1,"On"},{2,"Custom"}},&v)&&v!=2)
     for(int i=0;i<4;i++)if((av&(1u<<i))&&kPs2PerfKeys[i])settings.set(kPs2PerfKeys[i],v);}
#endif
   if(av&1u)check("Native glow","ps2_perf_native_glow",0,"The glow in two passes instead of five: faster; its softness may differ slightly",kIcSpark);
   if(av&4u)check("Fast bright blends","ps2_perf_fast_bright",0,"Faster; the brightest flashes stop at plain white",kIcSpark);
   if(av&8u)check("Fast cut-out edges","ps2_perf_fast_cutout",0,"Faster; the edges of hair and leaves can look a little harder",kIcDrop);
   note("All off is the exact picture.",kText3);}
  head("PERFORMANCE OVERLAY");
  note(S().touch?std::string("It shows over the game while you play; switch every row off to hide it."):hotkey_name("hotkey:overlay","F3")+" shows or hides these rows. With none selected it shows FPS only.",kText3);
  {bool c=false;
   c|=toggle_row("##hfps",kIcGauge,"FPS","Pictures the game draws each second",&hud->fps);
   c|=toggle_row("##hspeed",kIcGauge,"Speed","How fast the game runs against its own clock",&hud->speed);
   c|=toggle_row("##hmax",kIcGauge,"Max speed","How fast it could run: the headroom",&hud->maximum);
   c|=toggle_row("##hload",kIcChip,"Load bars","How busy the game, the renderer and the GPU are",&hud->load);
   c|=toggle_row("##hft",kIcClock,"Frame time","Milliseconds per picture",&hud->frametime);
   c|=toggle_row("##hvi",kIcWindow,"Screen rate","Pictures sent to the screen each second (Hz)",&hud->vi);   // 2.2: keys vi / resolution had no switch since the 1.x F3 window went
   c|=toggle_row("##hres",kIcGrid,"Internal resolution","The size the game is drawn at (Res)",&hud->resolution);
   int sz=int(std::lround(hud->size*100));if(slider_row("##hsize",kIcWindow,"Overlay size","",&sz,50,300,"%d%%",10)){hud->size=float(sz)/100.f;c=true;}
   if(choice_row("##hcorner",kIcWindow,"Overlay corner","",{{0,"Top left"},{1,"Top right"},{2,"Bottom left"},{3,"Bottom right"}},&hud->corner))c=true;
   if(c){hud->quick_fps=false;hud->save();}}
  head("BENCHMARK");
  note(std::string("Start, play the part you want to measure")+(states_work()?" (or load a save state)":"")+", then Stop and save. Mark a slowdown when it happens. Time with this menu open is not counted.");
  if(!bench.active){if(action_row("##bstart",kIcPlay,"Start benchmark","Records speed and loads every second")){bench.begin();show_toast("Benchmark recording");}}
  else{char b[96];std::snprintf(b,sizeof b,"RECORDING %.0f S, %zu SAMPLES",bench.now(),bench.samples.size());
   if(action_row("##bstop",kIcSave,"Stop and save","Writes a JSON report in the benchmarks folder",b,true,false,false,kGold))show_toast("Saved "+bench.stop(output+"/benchmarks",settings,backend));
   if(action_row("##bmark",kIcBolt,"Mark slowdown","A mark in the report at this moment")){bench.mark();show_toast("Slowdown marked");}}
  if(!bench.active&&!bench.last_saved.empty()){const Stat st[]={{"Last report",bench.last_saved}};stat_card(st,1);
   if(action_row("##bcopy",kIcCopy,"Copy the report's path",nullptr)){ImGui::SetClipboardText(bench.last_saved.c_str());show_toast("Copied");}}
 }

 // ---- AUDIO ---------------------------------------------------------------------------------------------------------------------
 void apply_volume(){g_audio_volume.store(settings.get("audio_mute",0)?0:std::clamp(settings.get("audio_volume",100),0,100));}
 void apply_rumble(){
  g_rumble_enabled.store(settings.get("rumble",1)?1:0,std::memory_order_relaxed);
  g_rumble_strength.store(std::clamp(settings.get("rumble_strength",100),0,100),std::memory_order_relaxed);
  g_rumble_device.store(settings.get("rumble_device",0)?1:0,std::memory_order_relaxed);
 }
 void page_audio(){
  using namespace nui;
  head("SOUND");
  if(slider("Volume","audio_volume",0,100,100,"%d%%","Music and sound effects of the game",kIcSpeaker,5))apply_volume();
  if(check("Mute","audio_mute",0,nullptr,kIcSpeaker))apply_volume();
  note("The game's sound plays through this device's default output. Changes apply at once and are kept.");
 }

 // ---- ABOUT ---------------------------------------------------------------------------------------------------------------------
 // Versions of this build (set by the host from the one-file build's build-info, or the core folder name in dev runs). Read once.
 std::string ver_core,ver_renderer,ver_built;
 std::string diag_path;  // session diagnostics report (dev builds), set by the renderer
 bool show_licenses=false;std::string license_text;
 void load_versions(){
  auto env=[](const char* k,const char* d){const char* v=std::getenv(k);return std::string(v&&*v?v:d);};
  ver_core=env("NIMBUS_CORE_VERSION","Not reported by host");
#if defined(EOP_RENDERER_VERSION)
  ver_renderer=env("NIMBUS_RENDERER_VERSION","Eye of Providence " EOP_RENDERER_VERSION);
#else
  ver_renderer=env("NIMBUS_RENDERER_VERSION","Eye of Providence");
#endif
  ver_built=env("NIMBUS_BUILD_DATE","");
 }
 static std::string pack_name(std::string r){while(!r.empty()&&(r.back()=='/'||r.back()=='\\'))r.pop_back();const auto c=r.find_last_of("/\\");return c==std::string::npos?r:r.substr(c+1);}   // finals: the pack's folder name, not its path
 // The HD pack of the game's console, as the About page names it (before 2.2 it read the GameCube table for every game: "none" on PSP, PS2 and GBA).
 std::string pack_about()const{
  const auto s=sys();auto shown=[](const std::string& p){return kHudBuildIdentity?p:pack_name(p);};
  if(s==input::System::PS2)return ps2_pack_loaded.load(std::memory_order_relaxed)?"Loaded":"None";
  if(s==input::System::GBA){const char* p=std::getenv("NIMBUS_AGB_PACK");return p&&*p&&std::strcmp(p,"none")?shown(p):std::string("None");}
#if defined(NIMBUS_PSP_GE) && NIMBUS_PSP_GE
  if(s==input::System::PSP){const auto ps=nimbus::sagas::psp_texpack_status();return ps.configured?shown(ps.path)+(ps.loaded?"":" (not loaded)"):std::string("None");}
#endif
  namespace gx=aurora::gfx::gxcore;const auto info=gx::texture_pack_info();return info.textures?shown(info.root):std::string("None");}
 void page_about(){
  using namespace nui;
  if(ver_core.empty())load_versions();
  const char* title=std::getenv("NIMBUS_GAME_TITLE");
  const std::string t=title&&*title?title:"Eye of Providence";
  head("SESSION");
  {State& st=S();ImGui::SetCursorPosX(st.colx);const ImVec2 p=ImGui::GetCursorScreenPos();text_fit(DL(),kBold,kTitle*1.3f,p.x+U(4),p.y+U(14),t.c_str(),st.colw,C(kText));ImGui::Dummy(ImVec2(st.colw,U(30)));}
  if(title&&*title)note("Rendered by Eye of Providence.");
  {std::vector<Stat> rows;
   // Final builds omit the renderer and core build identifiers
   // rows and name the texture pack by its folder name, not its path; test and dev builds keep everything
   if(kHudBuildIdentity){rows.push_back({"CPU core",ver_core});rows.push_back({"Renderer",ver_renderer});if(!ver_built.empty())rows.push_back({"Build date",ver_built});}
   rows.push_back({"Console",nui::upper(sys()==input::System::GBA?"GBA":sys()==input::System::PSP?"PSP":sys()==input::System::PS2?"PS2":"GameCube")});
   rows.push_back({"Graphics API",backend=="vulkan"?std::string("Vulkan"):backend});
   rows.push_back({"HD pack",pack_about()});
   stat_card(rows.data(),int(rows.size()));}
  head("LICENSES AND DIAGNOSTICS");
  if(action_row("##lic",kIcList,"Third-party licenses","The licenses of the open-source parts of this build",nullptr,true))show_licenses=!show_licenses;
  if(show_licenses){
   if(license_text.empty()){const char* path=std::getenv("NIMBUS_NOTICES_FILE");std::ifstream file(utf8_path(path?path:"THIRD_PARTY_NOTICES.txt"),std::ios::binary);if(file){std::string chunk(4096,'\0');while(file&&license_text.size()<(2u<<20)){file.read(chunk.data(),chunk.size());license_text.append(chunk.data(),size_t(file.gcount()));}}else license_text="License information is included with the download.";}
   State& st=S();ImGui::SetCursorPosX(st.colx);
   ImGui::PushStyleColor(ImGuiCol_ChildBg,V(kSurf,0.8f));ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding,U(12));ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,ImVec2(U(12),U(10)));
   ImGui::BeginChild("##licenses",ImVec2(st.colw,U(220)),ImGuiChildFlags_AlwaysUseWindowPadding);
#if defined(__ANDROID__)
   touch_scroll_child();
#endif
   ImGui::PushStyleColor(ImGuiCol_Text,V(kText2));ImGui::PushTextWrapPos(0);ImGui::TextUnformatted(license_text.c_str());ImGui::PopTextWrapPos();ImGui::PopStyleColor();
   ImGui::EndChild();ImGui::PopStyleVar(2);ImGui::PopStyleColor();}
  if(action_row("##ver",kIcCopy,"Copy version info","For a report: the game, the build and the graphics API",nullptr,false)){std::string v=kHudBuildIdentity?"core "+ver_core+" | renderer "+ver_renderer+(ver_built.empty()?"":" | built "+ver_built)+" | "+backend:t+" | "+backend;ImGui::SetClipboardText(v.c_str());show_toast("Version info copied");}   // finals: only what the page shows
  if(!diag_path.empty()){head("SESSION DIAGNOSTICS");note("This dev build records how the game runs while you play (speed, frame times, thread loads, hitches, scenes) to a report next to the game. Upload the folder for tuning.");
   const Stat st[]={{"Report",diag_path}};stat_card(st,1);if(action_row("##diag",kIcCopy,"Copy the report's path",nullptr)){ImGui::SetClipboardText(diag_path.c_str());show_toast("Copied");}}
  note("Interface type from Lato by Lukasz Dziedzic, SIL Open Font License 1.1.",kText3);
 }

 // ---- CHEATS (GameCube: Action Replay). The menu owns user/cheats/<GAMEID>.ini (INI sections); the host reloads it when cheats_gen changes
 // and writes <GAMEID>.status (one "name<TAB>status" line per cheat).
 struct CheatEntry{std::string name;std::vector<std::string> lines;bool on=false;std::string status;};
 std::vector<CheatEntry> cheat_list;std::string cheat_id;std::chrono::steady_clock::time_point cheat_status_read{};
 char cheat_name[96]{},cheat_code[8192]{};int cheat_edit=-1;std::string cheat_msg;
 static std::string trim_s(std::string x){const auto a=x.find_first_not_of(" \t\r\n");if(a==std::string::npos)return {};const auto b=x.find_last_not_of(" \t\r\n");return x.substr(a,b-a+1);}
 // 1 = decrypted "XXXXXXXX YYYYYYYY", 2 = encrypted "XXXX-XXXX-XXXXX", 3 = note (*...), 0 = not a code line
 static int cheat_line_kind(const std::string& l){
  if(!l.empty()&&l[0]=='*')return 3;
  std::string c;for(char ch:l)if(!std::isspace((unsigned char)ch))c+=ch;
  auto hex=[](const std::string& x){for(char ch:x)if(!std::isxdigit((unsigned char)ch))return false;return true;};
  if(c.size()==16&&hex(c))return 1;
  if(c.size()==15&&c[4]=='-'&&c[9]=='-'){for(size_t i=0;i<c.size();i++)if(i!=4&&i!=9&&!std::isalnum((unsigned char)c[i]))return 0;return 2;}
  return 0;
 }
 std::string cheat_path(const char* ext)const{return "user/cheats/"+cheat_id+ext;}
 void cheats_load_file(){
  cheat_list.clear();std::ifstream in(utf8_path(cheat_path(".ini")));std::string line;int sect=0;std::vector<std::string> enabled;
  while(std::getline(in,line)){line=trim_s(line);if(line.empty()||line[0]=='#'||line[0]==';')continue;
   if(line[0]=='['){sect=line.rfind("[ActionReplay]",0)==0?1:line.rfind("[ActionReplay_Enabled]",0)==0?2:0;continue;}
   if(sect==1){if(line[0]=='$')cheat_list.push_back({trim_s(line.substr(1)),{},false,{}});else if(!cheat_list.empty())cheat_list.back().lines.push_back(line);}
   else if(sect==2&&line[0]=='$')enabled.push_back(trim_s(line.substr(1)));}
  for(auto& c:cheat_list)for(auto& e:enabled)if(e==c.name)c.on=true;
 }
 // Written whole through a temp file and a rename, as store_save_choice does. When that fails, the page goes back to the list that is stored.
 bool cheats_save_file(){
  const auto path=utf8_path(cheat_path(".ini"));auto tmp=path;tmp+=".tmp";std::error_code ec;std::filesystem::create_directories(path.parent_path(),ec);
  bool ok=false;
  {std::ofstream o(tmp,std::ios::binary|std::ios::trunc);
   o<<"# Cheats for "<<cheat_id<<" (Action Replay). Edited from the game menu; INI sections.\n[ActionReplay]\n";
   for(auto& c:cheat_list){o<<'$'<<c.name<<'\n';for(auto& l:c.lines)o<<l<<'\n';}
   o<<"[ActionReplay_Enabled]\n";for(auto& c:cheat_list)if(c.on)o<<'$'<<c.name<<'\n';
   o.close();ok=o.good();}
  if(ok){std::filesystem::rename(tmp,path,ec);if(ec){std::filesystem::remove(path,ec);std::filesystem::rename(tmp,path,ec);}ok=!ec;}
  if(!ok){std::filesystem::remove(tmp,ec);cheats_load_file();cheat_msg="The cheat list could not be saved, so nothing was changed. Is the disk full or the folder write-protected?";return false;}
  controls->cheats_gen=controls->cheats_gen+1;return true;
 }
 void cheats_read_status(){
  std::ifstream in(utf8_path(cheat_path(".status")));std::string line;
  for(auto& c:cheat_list)c.status.clear();
  while(std::getline(in,line)){const auto t=line.find('\t');if(t==std::string::npos)continue;const std::string n=line.substr(0,t);
   for(auto& c:cheat_list)if(c.name==n)c.status=line.substr(t+1);}
 }
 std::string unique_name(std::string n,int except)const{n=trim_s(n);if(n.empty())n="Cheat";std::string base=n;
  for(int k=2;;k++){bool dup=false;for(int i=0;i<(int)cheat_list.size();i++)if(i!=except&&cheat_list[i].name==n)dup=true;if(!dup)return n;n=base+" ("+std::to_string(k)+")";}}
 // The add/edit box: code lines; "$Name" lines start further cheats (pasted cheat lists). Returns an error or "".
 std::string cheats_commit(){
  std::vector<CheatEntry> add;CheatEntry cur{trim_s(cheat_name),{},true,{}};std::istringstream in(cheat_code);std::string line;int ln=0;
  while(std::getline(in,line)){ln++;line=trim_s(line);if(line.empty())continue;
   if(line[0]=='$'){if(!cur.lines.empty()||!cur.name.empty())add.push_back(cur);cur={trim_s(line.substr(1)),{},true,{}};continue;}
   if(line[0]=='['||line[0]=='#')continue;
   if(!cheat_line_kind(line))return "Line "+std::to_string(ln)+" is not an Action Replay code: \""+line.substr(0,40)+"\"";
   cur.lines.push_back(line);}
  if(!cur.lines.empty())add.push_back(cur);
  add.erase(std::remove_if(add.begin(),add.end(),[](const CheatEntry& c){return c.lines.empty();}),add.end());
  if(add.empty())return "Paste at least one code line.";
  if(cheat_edit>=0&&cheat_edit<(int)cheat_list.size()){auto& c=cheat_list[cheat_edit];c.lines=add[0].lines;c.name=unique_name(add[0].name,cheat_edit);add.erase(add.begin());}
  for(auto& c:add){c.name=unique_name(c.name,-1);cheat_list.push_back(c);}
  if(!cheats_save_file())return cheat_msg;   // what was typed stays in the box
  cheat_edit=-1;cheat_name[0]=0;cheat_code[0]=0;return {};
 }
 void page_cheats(){
  using namespace nui;
  const std::string id(controls->game_id,strnlen(controls->game_id,sizeof controls->game_id));
  head("CHEATS");
  if(id.empty()){note("The game is still starting. Its cheats appear here once it has booted.");return;}
  if(id!=cheat_id){cheat_id=id;cheats_load_file();cheats_read_status();}
  bool master=settings.get("cheats_enabled",0)!=0;
  if(multiplayer_now())note("Cheats are off while playing with others. Your list and this switch are kept for playing alone.");
  if(toggle_row("##cheats_on",kIcCode,"Cheats",multiplayer_now()?"Not used while playing with others":master?"On: the checked cheats change the game every frame":"Off: the original game; your list is kept",&master)){settings.set("cheats_enabled",master?1:0);controls->cheats_enabled=master?1:0;}
  if(std::chrono::steady_clock::now()-cheat_status_read>std::chrono::seconds(1)){cheats_read_status();cheat_status_read=std::chrono::steady_clock::now();}
  int remove=-1;
  for(int i=0;i<(int)cheat_list.size();i++){auto& c=cheat_list[i];ImGui::PushID(i);
   const bool bad=c.status.rfind("not applied",0)==0;
   const Pill pills[]={{c.on?"ON":"OFF",c.on},{"EDIT"},{"DELETE"}};
   const int hit=pill_row("##cheat",kNone,c.name.c_str(),c.status.c_str(),pills,3,bad);
   if(hit==0){c.on=!c.on;cheat_msg.clear();if(!cheats_save_file()){ImGui::PopID();break;}}   // the list was read again: `c` is gone
   if(hit==1){cheat_edit=i;std::snprintf(cheat_name,sizeof cheat_name,"%s",c.name.c_str());std::string t;for(auto& l:c.lines)t+=l+"\n";std::snprintf(cheat_code,sizeof cheat_code,"%s",t.c_str());cheat_msg.clear();}
   if(hit==2)remove=i;
   ImGui::PopID();}
  if(remove>=0){cheat_list.erase(cheat_list.begin()+remove);if(cheat_edit==remove)cheat_edit=-1;cheat_msg.clear();cheats_save_file();}
  if(cheat_list.empty())note("No cheats yet: add one below.");
  head(cheat_edit>=0?"EDIT A CHEAT":"ADD A CHEAT");
  note("Paste Action Replay codes, one per line: encrypted (XXXX-XXXX-XXXXX) or decrypted (XXXXXXXX YYYYYYYY). A list with $Name lines adds one cheat per name. Codes that change game data work; codes that patch the game's program code cannot run here and are marked in red.");
  if(text_field("##cname","NAME",cheat_name,sizeof cheat_name,cheat_edit>=0?nullptr:"e.g. Unlimited Health"))cheat_msg.clear();
  if(text_field("##code","CODES",cheat_code,sizeof cheat_code,nullptr,3.6f))cheat_msg.clear();
  {int ok=0,bad=0;std::istringstream in(cheat_code);std::string l;while(std::getline(in,l)){l=trim_s(l);if(l.empty()||l[0]=='$'||l[0]=='['||l[0]=='#')continue;cheat_line_kind(l)?ok++:bad++;}
   if(ok||bad){char b[96];std::snprintf(b,sizeof b,bad?"%d code lines, %d not recognised":"%d code lines recognised",ok,bad);note(b,bad?kDangerText:kGreen);}}
  {const Btn b[]={{"##cadd",cheat_edit>=0?"SAVE CHANGES":"ADD CHEAT",true,kIcPlus},{"##ccancel","CANCEL",false,kIcX,false,cheat_edit<0}};
   const int hit=button_line(b,cheat_edit>=0?2:1);
   if(hit==0){cheat_msg=cheats_commit();if(cheat_msg.empty())show_toast("Cheats saved");}
   if(hit==1){cheat_edit=-1;cheat_name[0]=0;cheat_code[0]=0;cheat_msg.clear();}}
  if(!cheat_msg.empty())note(cheat_msg,kDangerText);
  note("File: user/cheats/"+cheat_id+".ini",kText3);
 }

 // ---- SAVE STATES (every console since 2.2: the hosts that answer save_request / load_request, states_console) -------------------
 void page_saves(){
  using namespace nui;
  if(!save_choice.file.empty()){   // on every game's SAVES page, the same row and words
   head("SINGLE-PLAYER SAVE");
   int v=save_choice.unlocked_available?save_choice.value:0;
   if(choice_row("##single_player_save",kIcSave,"Single-player save",save_choice.unlocked_available?"Online and party play always use the unlocked save":"This game has no unlocked save in this release: it starts on your save",
                 {{0,"My save"},{1,"Everything unlocked"}},&v,kNextLaunch,!save_choice.unlocked_available)&&v!=save_choice.value){
    if(store_save_choice(v))show_toast(v?"Next single-player start: everything unlocked":"Next single-player start: your save");else show_toast("Could not store the choice");}
   if(save_choice.unlocked_available)   // (a game without a provided save: the row's own line says it all)
    note(std::string("My save: the game starts on your own save and writes back to it. Everything unlocked: a separate copy of the provided save; yours is kept as it is and is there again when you switch back.")+
         (states_console()?" Save states stay with the save they were made on.":""));}
  if(!states_console())return;
  head("SAVE STATES");
  if(!states_work()){note("Save states are off while playing with others.");return;}   // 2.2 MENU B19 (2026-11-16): instead of buttons a host refuses
  note(std::string("A save state keeps the whole game exactly as it is now. ")+(nui::S().touch?std::string("SAVE STATE NOW saves one, LOAD THE NEWEST loads the newest"):hotkey_name("hotkey:save_state","F5")+" saves one, "+hotkey_name("hotkey:load_state","F7")+" loads the newest")+
       ". The game's own saves are separate and always kept.");   // 2.2 MENU: on a touch device the two buttons below, not keys
  {const Btn b[]={{"##ssave","SAVE STATE NOW",true,kIcSave},{"##sload","LOAD THE NEWEST",false,kIcRestore}};const int hit=button_line(b,2);
   if(hit==0){controls->save_request=1;state_request_sent();show_toast("Save state requested");}
   if(hit==1){controls->load_path[0]=0;controls->load_request=1;state_request_sent();show_toast("Loading the newest save state");toggle();}}
  const auto files=state_files(state_folder(),game_id_text());   // state_folder: NIMBUS_STATE_DIR, set by the start or by the host, else user/states
  head("SAVED",files.empty()?nullptr:(std::to_string(files.size())+(files.size()==1?" STATE":" STATES")).c_str());
  auto utf8=[](const std::filesystem::path& p){const auto bytes=p.u8string();return std::string(reinterpret_cast<const char*>(bytes.data()),bytes.size());};
  for(const auto& f:files){const auto path=utf8(f.path);const auto& label=f.label;ImGui::PushID(path.c_str());
   if(action_row("##st",kIcSave,label.c_str(),nullptr,"LOAD")){std::snprintf(controls->load_path,sizeof controls->load_path,"%s",path.c_str());controls->load_request=1;state_request_sent();show_toast("Loading "+label);toggle();}
   ImGui::PopID();}
  if(files.empty())note("No save states yet.");
 }

 // ---- CONTROLS: per-port device, press-to-bind, deadzones, invert/sensitivity, live stick monitor ---------------------------
 int ctl_port=0;std::string binding;bool binding_axis=false;PADButton bind_button=0;PADAxis bind_axis=0;std::chrono::steady_clock::time_point bind_start;
 std::array<int,SDL_GAMEPAD_AXIS_COUNT> bind_axis_base{};
 std::uint64_t bind_buttons_held=0;
 std::uint64_t bind_deferred_btns=0;
 LivePadPreview live_pad_preview[4]{};
 std::string port_key(unsigned port,const char* suffix)const{return "pad"+std::to_string(port+1)+":"+suffix;}
 StickTuning stick_tuning_for(unsigned port,bool touch_cstick=false)const{
  StickTuning t{};
  t.inv_lx=settings.get(port_key(port,"inv_lx"),0)!=0;
  t.inv_ly=settings.get(port_key(port,"inv_ly"),0)!=0;
  t.inv_rx=settings.get(port_key(port,"inv_rx"),0)!=0;
  t.inv_ry=settings.get(port_key(port,"inv_ry"),0)!=0;
  t.swap_sticks=settings.get(port_key(port,"swap_sticks"),0)!=0;
  t.right_sens=touch_cstick?std::clamp(settings.get("android_touch_cstick_sens",2),1,10)
                           :std::clamp(settings.get(port_key(port,"rs_sens"),3),1,10);
  return t;
 }
 void capture_bind_baseline(){
  ImGui::GetIO().ConfigFlags&=~(ImGuiConfigFlags_NavEnableGamepad|ImGuiConfigFlags_NavEnableKeyboard);
  bind_axis_base.fill(0);
  bind_buttons_held=0;
  bind_deferred_btns=0;
  const s32 idx=PADGetIndexForPort(ctl_port);
  if(idx<0)return;
  if(SDL_Gamepad* g=PADGetSDLGamepadForIndex(u32(idx))){
   for(int i=0;i<SDL_GAMEPAD_AXIS_COUNT;i++)bind_axis_base[i]=PADGetNativeAxisValue(ctl_port,i);
   const int nb=std::min<int>(SDL_GAMEPAD_BUTTON_COUNT,64);
   for(int b=0;b<nb;b++)if(SDL_GetGamepadButton(g,SDL_GamepadButton(b)))bind_buttons_held|=(1ull<<b);
  }
 }
 s32 poll_pressed_button_after_release(){
  const s32 idx=PADGetIndexForPort(ctl_port);
  if(idx<0)return -1;
  SDL_Gamepad* g=PADGetSDLGamepadForIndex(u32(idx));
  if(!g)return -1;
  const int nb=std::min<int>(SDL_GAMEPAD_BUTTON_COUNT,64);
  for(int b=0;b<nb;b++){
   const bool down=SDL_GetGamepadButton(g,SDL_GamepadButton(b));
   const std::uint64_t bit=1ull<<b;
   const bool is_chord_btn=(b==SDL_GAMEPAD_BUTTON_BACK||b==SDL_GAMEPAD_BUTTON_START);
   if(!down){
    bind_buttons_held&=~bit;
    if(is_chord_btn&&(bind_deferred_btns&bit)!=0){bind_deferred_btns&=~bit;return b;}
   }else if((bind_buttons_held&bit)==0){
    if(is_chord_btn){bind_deferred_btns|=bit;}
    else{return b;}
   }
  }
  return -1;
 }
 PADSignedNativeAxis poll_pulled_axis_from_baseline(){
  const s32 idx=PADGetIndexForPort(ctl_port);
  if(idx<0)return {-1,AXIS_SIGN_POSITIVE};
  SDL_Gamepad* g=PADGetSDLGamepadForIndex(u32(idx));
  if(!g)return PADGetNativeAxisPulled(ctl_port);
  PADSignedNativeAxis best{-1,AXIS_SIGN_POSITIVE};
  int bestScore=0;
  for(int i=0;i<SDL_GAMEPAD_AXIS_COUNT;i++){
   const int cur=PADGetNativeAxisValue(ctl_port,i);
   const bool trig=(i==SDL_GAMEPAD_AXIS_LEFT_TRIGGER||i==SDL_GAMEPAD_AXIS_RIGHT_TRIGGER);
   aurora::pad::update_bind_axis_baseline(bind_axis_base[i],cur,trig);
   const int delta=cur-bind_axis_base[i];
   if(trig){
    if(cur>=16384&&delta>=8000&&delta>bestScore){bestScore=delta;best={i,AXIS_SIGN_POSITIVE};}
   }else{
    if(std::abs(cur)>=16384&&std::abs(delta)>=14000&&std::abs(delta)>bestScore){
     bestScore=std::abs(delta);
     best={i,cur<0?AXIS_SIGN_NEGATIVE:AXIS_SIGN_POSITIVE};
    }
   }
  }
  return best;
 }
 void draw_live_stick_monitor(unsigned port,input::System s){
  const auto& lp=live_pad_preview[port<4?port:0];
  ImDrawList* dl=ImGui::GetWindowDrawList();
  const float colw=nui::S().colw>0.f?nui::S().colw:ImGui::GetContentRegionAvail().x;
  const float h=nui::U(58.f),r=nui::U(21.f),pad=nui::U(12.f),gap=nui::U(10.f);
  ImGui::SetCursorPosX(nui::S().colx);
  ImGui::Dummy(ImVec2(colw,h));
  const ImVec2 p0=ImGui::GetItemRectMin(),p1=ImGui::GetItemRectMax();
  const float avail=p1.x-p0.x;
  dl->AddRectFilled(p0,p1,IM_COL32(18,22,34,190),nui::U(7.f));
  dl->AddRect(p0,p1,IM_COL32(95,112,150,90),nui::U(7.f));
  auto draw_pad=[&](float cx,float cy,int vx,int vy,const char* title,float textY){
   dl->AddCircleFilled(ImVec2(cx,cy),r,IM_COL32(10,13,22,220),32);
   dl->AddCircle(ImVec2(cx,cy),r,IM_COL32(115,138,180,140),32,std::max(1.f,nui::U(1.1f)));
   dl->AddLine(ImVec2(cx-r,cy),ImVec2(cx+r,cy),IM_COL32(90,105,135,70),1.f);
   dl->AddLine(ImVec2(cx,cy-r),ImVec2(cx,cy+r),IM_COL32(90,105,135,70),1.f);
   const float reach=std::max(2.f,r-nui::U(3.f));
   const float px=cx+(vx/127.f)*reach,py=cy-(vy/127.f)*reach;
   dl->AddLine(ImVec2(cx,cy),ImVec2(px,py),IM_COL32(120,210,255,180),std::max(1.2f,nui::U(1.5f)));
   dl->AddCircleFilled(ImVec2(px,py),std::max(2.5f,nui::U(3.2f)),IM_COL32(255,210,95,255),16);
   char buf[48];std::snprintf(buf,sizeof buf,"%s (%d, %d)",title,vx,vy);
   nui::text(dl,nui::kReg,nui::kSub,cx+r+gap,textY,buf,IM_COL32(226,232,244,240));
  };
  const float midY=p0.y+h*0.5f;
  const float lx=p0.x+pad+r;
  draw_pad(lx,midY,int(lp.sx),int(lp.sy),"Left",midY-nui::U(9.f));
  if(s!=input::System::GBA)draw_pad(p0.x+avail*0.52f+r,midY,int(lp.cx),int(lp.cy),s==input::System::GC?"C-stick":"Right",midY);
  char tbuf[64];std::snprintf(tbuf,sizeof tbuf,"L: %3u   R: %3u",unsigned(lp.tl),unsigned(lp.tr));
  nui::text(dl,nui::kReg,nui::kSub,lx+r+gap,midY+nui::U(9.f),tbuf,IM_COL32(160,178,208,220));
 }
 static constexpr PADButton kButtons[]={PAD_BUTTON_A,PAD_BUTTON_B,PAD_BUTTON_X,PAD_BUTTON_Y,PAD_TRIGGER_Z,PAD_BUTTON_START,PAD_TRIGGER_L,PAD_TRIGGER_R,PAD_BUTTON_UP,PAD_BUTTON_DOWN,PAD_BUTTON_LEFT,PAD_BUTTON_RIGHT};
 static constexpr PADAxis kAxes[]={PAD_AXIS_LEFT_Y_POS,PAD_AXIS_LEFT_Y_NEG,PAD_AXIS_LEFT_X_NEG,PAD_AXIS_LEFT_X_POS,PAD_AXIS_RIGHT_Y_POS,PAD_AXIS_RIGHT_Y_NEG,PAD_AXIS_RIGHT_X_NEG,PAD_AXIS_RIGHT_X_POS,PAD_AXIS_TRIGGER_L,PAD_AXIS_TRIGGER_R};
 static const char* button_label(PADButton b){const char* n=PADGetButtonName(b);return n?n:"?";}
 static const char* axis_label(PADAxis a){const char* n=PADGetAxisName(a);return n?n:"?";}
 // Called for every key press while the menu is open; true when consumed.
 bool on_key(int scancode){
  if(binding.empty()){
   // Esc closes an open list or the quit question first (the menu frame closes it), then the menu (live_graphics.cpp handle_key)
   if(scancode==SDL_SCANCODE_ESCAPE&&open&&ImGui::IsPopupOpen("",ImGuiPopupFlags_AnyPopupId|ImGuiPopupFlags_AnyPopupLevel)){esc_close=true;return true;}
   return false;}
  if(scancode==SDL_SCANCODE_ESCAPE){finish_key_bind(scancode);return true;}
  const std::string name=SDL_GetScancodeName(SDL_Scancode(scancode));
  if(binding.rfind("padkey:",0)==0)return true;  // waiting for a controller button
  if(binding.rfind("hotkey:",0)==0){settings.set(binding,name);finish_key_bind(scancode);return true;}
  if(input_key_binding()){settings.set(binding,name);input_rev++;finish_key_bind(scancode);return true;}
  if(input_pad_binding())return true;  // waiting for a controller button
  if(!binding_axis)PADSetKeyButtonBinding(ctl_port,{scancode,bind_button});else PADSetKeyAxisBinding(ctl_port,{scancode,bind_axis,100});
  settings.set("pad"+std::to_string(ctl_port+1)+":"+binding,name);finish_key_bind(scancode);return true;
 }
 // Controller press-to-bind is polled each frame.
 std::string find_swap_partner_for_button(u32 nextBtn,PADButton targetBtn)const{
  u32 nb=0,na=0;const PADButtonMapping* bm=PADGetButtonMappings(ctl_port,&nb);const PADAxisMapping* am=PADGetAxisMappings(ctl_port,&na);
  for(u32 i=0;i<nb;i++)if(bm[i].padButton!=targetBtn&&bm[i].nativeButton==nextBtn){
   const char* d=input::pad_row_label(sys(),bm[i].padButton,button_label(bm[i].padButton));
   return d?pad_display(bm[i].padButton,d):std::string(button_label(bm[i].padButton));}
  const bool isAx=PADNativeButtonIsAxis(nextBtn);const PADSignedNativeAxis ax=isAx?PADDecodeAxisFromButton(nextBtn):PADSignedNativeAxis{-1,AXIS_SIGN_POSITIVE};
  for(u32 i=0;i<na;i++){
   if((targetBtn==PAD_TRIGGER_L&&am[i].padAxis==PAD_AXIS_TRIGGER_L)||(targetBtn==PAD_TRIGGER_R&&am[i].padAxis==PAD_AXIS_TRIGGER_R))continue;
   const bool match=isAx?(am[i].nativeAxis.nativeAxis==ax.nativeAxis&&am[i].nativeAxis.sign==ax.sign):(am[i].nativeAxis.nativeAxis<0&&am[i].nativeButton==s32(nextBtn));
   if(match)return axis_display(am[i].padAxis);}
  return {};
 }
 std::string find_swap_partner_for_axis(PADSignedNativeAxis nextAx,s32 nextBtn,PADAxis targetAx)const{
  u32 nb=0,na=0;const PADButtonMapping* bm=PADGetButtonMappings(ctl_port,&nb);const PADAxisMapping* am=PADGetAxisMappings(ctl_port,&na);
  const bool isAx=nextAx.nativeAxis>=0;
  for(u32 i=0;i<na;i++){
   if(am[i].padAxis==targetAx)continue;
   const bool match=isAx?(am[i].nativeAxis.nativeAxis==nextAx.nativeAxis&&am[i].nativeAxis.sign==nextAx.sign):(am[i].nativeAxis.nativeAxis<0&&am[i].nativeButton==nextBtn);
   if(match)return axis_display(am[i].padAxis);}
  const u32 asBtn=isAx?PADEncodeAxisAsButton(nextAx.nativeAxis,nextAx.sign):u32(nextBtn);
  for(u32 i=0;i<nb;i++){
   if((targetAx==PAD_AXIS_TRIGGER_L&&bm[i].padButton==PAD_TRIGGER_L)||(targetAx==PAD_AXIS_TRIGGER_R&&bm[i].padButton==PAD_TRIGGER_R))continue;
   if(bm[i].nativeButton==asBtn){
    const char* d=input::pad_row_label(sys(),bm[i].padButton,button_label(bm[i].padButton));
    return d?pad_display(bm[i].padButton,d):std::string(button_label(bm[i].padButton));}}
  return {};
 }
 void poll_controller_binding(){
  if(input_pad_binding()){poll_source_axis();return;}
  if(binding.empty()||binding.rfind("hotkey:",0)==0||binding.rfind("padkey:",0)==0||input_key_binding()||PADGetIndexForPort(ctl_port)<0)return;
  if(std::chrono::steady_clock::now()-bind_start<std::chrono::milliseconds(100))return;  // brief bounce guard; held-button latch prevents A-open capture
  {const double elapsed=std::chrono::duration<double>(std::chrono::steady_clock::now()-bind_start).count();
   if(elapsed>=8.0){show_toast("Binding cancelled");finish_pad_bind();return;}
   const s32 idx=PADGetIndexForPort(ctl_port);
   if(idx>=0){if(SDL_Gamepad* g=PADGetSDLGamepadForIndex(u32(idx))){
    if(SDL_GetGamepadButton(g,SDL_GAMEPAD_BUTTON_BACK)&&SDL_GetGamepadButton(g,SDL_GAMEPAD_BUTTON_START)){
     show_toast("Binding cancelled");finish_pad_bind();return;}}}}
  if(!binding_axis){
   const s32 b=poll_pressed_button_after_release();
   if(b>=0){
    const std::string sw=find_swap_partner_for_button(u32(b),bind_button);
    PADSetButtonMapping(ctl_port,{u32(b),bind_button});PADSerializeMappings();
    show_toast("Bound "+binding_label+" to "+std::string(pad_button_label(SDL_GamepadButton(b)))+(sw.empty()?"":" (swapped with "+sw+")"));
    finish_pad_bind();return;}
   const PADSignedNativeAxis ax=poll_pulled_axis_from_baseline();
   if(ax.nativeAxis>=0){
    const u32 enc=PADEncodeAxisAsButton(ax.nativeAxis,ax.sign);
    const std::string sw=find_swap_partner_for_button(enc,bind_button);
    PADSetButtonMapping(ctl_port,{enc,bind_button});PADSerializeMappings();
    const char* an=PADGetNativeAxisName(ax);
    show_toast("Bound "+binding_label+" to "+std::string(an?an:"axis")+(sw.empty()?"":" (swapped with "+sw+")"));
    finish_pad_bind();}
  }else{
   const PADSignedNativeAxis ax=poll_pulled_axis_from_baseline();
   if(ax.nativeAxis>=0){
    const std::string sw=find_swap_partner_for_axis(ax,-1,bind_axis);
    PADSetAxisMapping(ctl_port,{ax,-1,bind_axis});PADSerializeMappings();
    const char* an=PADGetNativeAxisName(ax);
    show_toast("Bound "+binding_label+" to "+std::string(an?an:"axis")+(sw.empty()?"":" (swapped with "+sw+")"));
    finish_pad_bind();}
   else{
    const s32 b=poll_pressed_button_after_release();
    if(b>=0){
     const std::string sw=find_swap_partner_for_axis({-1,AXIS_SIGN_POSITIVE},b,bind_axis);
     PADSetAxisMapping(ctl_port,{{-1,AXIS_SIGN_POSITIVE},b,bind_axis});PADSerializeMappings();
     show_toast("Bound "+binding_label+" to "+std::string(pad_button_label(SDL_GamepadButton(b)))+(sw.empty()?"":" (swapped with "+sw+")"));
     finish_pad_bind();}}
  }
 }
 // The ports a console has for the PAD rows (the GBA: two linked consoles in local play; the PS2: its two ports; the GameCube: four)
 int port_count()const{return sys()==input::System::GC?4:2;}
 // A PAD axis as a player reads it; the stored key keeps the GameCube-shaped name ("Left X+ Right"), so older bindings stay valid.
 std::string axis_display(PADAxis a)const{const auto s=sys();const bool right=a==PAD_AXIS_RIGHT_X_POS||a==PAD_AXIS_RIGHT_X_NEG||a==PAD_AXIS_RIGHT_Y_POS||a==PAD_AXIS_RIGHT_Y_NEG;
  if(a==PAD_AXIS_TRIGGER_L)return s==input::System::PS2?"L2 (trigger)":"L trigger";if(a==PAD_AXIS_TRIGGER_R)return s==input::System::PS2?"R2 (trigger)":"R trigger";
  const char* d=PADGetAxisDirectionLabel(a);std::string dir=d?d:"";for(auto& c:dir)c=char(std::tolower((unsigned char)c));
  return std::string(right?(s==input::System::GC?"C-stick ":"Right stick "):"Left stick ")+dir;}
 std::string pad_display(PADButton b,const char* label)const{std::string n=label?label:"";if(n=="Up"||n=="Down"||n=="Left"||n=="Right")return "D-pad "+std::string(1,char(std::tolower((unsigned char)n[0])))+n.substr(1);return n;}
 void page_controls(){
  using namespace nui;const auto s=sys();
  if(S().touch)touch_section();   // Android (and desktop stills with NIMBUS_UI_TOUCH=1): the on-screen controls
  const bool stick_nav=psp_game()&&(input::game_flags(game_id_text().c_str())&input::kGamePspTouch);
  if(!psp_game()||stick_nav)head("CONTROLLER");
  if(stick_nav)check("Stick also moves through menus","psp_stick_nav",1,"The game's own menus read only the D-pad; play is never affected",kIcPad);   // the host's per-game table (nimbushost_psp_nav.h) has the three PSP fighters
  poll_controller_binding();
  if(psp_game()){psp_controls_table();return;}   // the PSP path reads its own table (psp_input.hpp), not the GameCube-shaped PAD rows
  {const int np=port_count();if(ctl_port>=np)ctl_port=0;static const char* const pn[4]={"1","2","3","4"};
   const int hit=segment_row("##ports",kIcPad,"Port","The controller port the rows below set",pn,np,ctl_port);if(hit>=0&&hit!=ctl_port){ctl_port=hit;binding.clear();}}
  const s32 index=PADGetIndexForPort(ctl_port);const bool keyboard=index<0&&ctl_port==0;
  {nui::Items items;static std::vector<std::string> names;names.clear();names.reserve(PADCount()+1);
   items.push_back({-1,ctl_port==0?"Keyboard":"None"});
   for(u32 i=0;i<PADCount();i++){const char* n=PADGetNameForControllerIndex(i);names.push_back(n?n:"Controller");}
   for(u32 i=0;i<PADCount();i++)items.push_back({int(i),names[i].c_str()});
   int cur=index;
   if(choice_row("##device",kIcPad,"Input device",nullptr,items,&cur)){
    if(cur<0){if(ctl_port==0){PADClearPort(0);PADSetKeyboardActive(0,true);settings.set("pad1:device","keyboard");}else{PADClearPort(ctl_port);settings.set("pad"+std::to_string(ctl_port+1)+":device","none");}}
    else{const char* n=PADGetNameForControllerIndex(u32(cur));PADSetPortForIndex(u32(cur),u32(ctl_port));if(ctl_port==0)PADSetKeyboardActive(0,false);settings.set("pad"+std::to_string(ctl_port+1)+":device",n?n:"controller");}}}
  if(PADCount()==0)note("No controller is connected. Plug one in (Xbox, PlayStation, Switch and most others work); it appears here.");
  if(s==input::System::GC||s==input::System::PS2){
   head("RUMBLE");
   if(check("Rumble","rumble",1,"Controller and handheld vibration when the game requests rumble",kIcPad))apply_rumble();
   if(settings.get("rumble",1)){
    if(slider("Rumble strength","rumble_strength",10,100,100,"%d%%","Strength of controller and handheld vibration",kIcPad,10))apply_rumble();
#if defined(__ANDROID__)
    if(check("Use device vibration","rumble_device",0,"Route player 1 rumble to the handheld or phone motor instead of the gamepad driver",kIcPad))apply_rumble();
#endif
   }
  }
  if(index<0&&!keyboard){note("This port has no controller.");return;}
  head("STICKS");
  draw_live_stick_monitor(u32(ctl_port),s);
  if(!keyboard){if(PADDeadZones* dz=PADGetDeadZones(ctl_port)){int st=(dz->stickDeadZone*100+16383)/32767,cs=(dz->substickDeadZone*100+16383)/32767;
    if(slider_row("##dz1",kIcPad,"Left stick deadzone","How far the stick moves before the game sees it",&st,0,60,"%d%%")){dz->useDeadzones=true;dz->stickDeadZone=u16(st*32767/100);PADSerializeMappings();}
    if(s!=input::System::GBA&&slider_row("##dz2",kIcPad,s==input::System::GC?"C-stick deadzone":"Right stick deadzone",nullptr,&cs,0,60,"%d%%")){dz->useDeadzones=true;dz->substickDeadZone=u16(cs*32767/100);PADSerializeMappings();}}}
  if(s!=input::System::GBA){
   slider(s==input::System::GC?"C-stick sensitivity":"Right stick sensitivity",port_key(u32(ctl_port),"rs_sens"),1,10,3,"%d / 10","3 is stock 1:1; 1-2 slower, 4-10 faster ramp",kIcPad);
  }
  check("Invert left stick X",port_key(u32(ctl_port),"inv_lx"),0,nullptr,kIcPad);
  check("Invert left stick Y",port_key(u32(ctl_port),"inv_ly"),0,nullptr,kIcPad);
  if(s!=input::System::GBA){
   check(s==input::System::GC?"Invert C-stick X":"Invert right stick X",port_key(u32(ctl_port),"inv_rx"),0,nullptr,kIcPad);
   check(s==input::System::GC?"Invert C-stick Y":"Invert right stick Y",port_key(u32(ctl_port),"inv_ry"),0,nullptr,kIcPad);
   check(s==input::System::GC?"Swap left stick and C-stick":"Swap left and right sticks",port_key(u32(ctl_port),"swap_sticks"),0,nullptr,kIcPad);
  }
  if(!binding.empty()){const int rem=std::max(1,int(std::ceil(8.0-std::chrono::duration<double>(std::chrono::steady_clock::now()-bind_start).count())));note((keyboard?"Press a key for ":"Press a button, trigger or stick for ")+(binding_label.empty()?binding:binding_label)+(keyboard?std::string(cancel_hint()):(std::string(" (Back+Start")+(nui::S().touch?", tap again":" or Esc")+" cancels · "+std::to_string(rem)+"s)")),kGold);}
  head("BUTTONS");
  u32 nb=0,na=0,kb=0,ka=0;PADButtonMapping* bm=keyboard?nullptr:PADGetButtonMappings(ctl_port,&nb);PADAxisMapping* am=keyboard?nullptr:PADGetAxisMappings(ctl_port,&na);
  PADKeyButtonBinding* kbm=keyboard?PADGetKeyButtonBindings(0,&kb):nullptr;PADKeyAxisBinding* kam=keyboard?PADGetKeyAxisBindings(0,&ka):nullptr;
  auto row=[&](const char* name,const std::string& display,const std::string& bound,bool axis,PADButton b,PADAxis a){   // name = the saved key (GameCube names, so old bindings stay valid); display = this console's name for it
   const bool waiting=binding==name;const Pill p{waiting?"PRESS...":bound.c_str(),waiting};
   if(pill_row(name,kNone,display.c_str(),nullptr,&p,1)==0){if(waiting&&clicked()){finish_pad_bind();return;}binding=name;binding_label=display;binding_axis=axis;bind_button=b;bind_axis=a;bind_start=std::chrono::steady_clock::now();capture_bind_baseline();}};
  for(PADButton b:kButtons){std::string bound="-";
   bool emulated_trig=false;PADAxis emulated_axis=0;
   if(keyboard){for(u32 i=0;i<kb;i++)if(kbm[i].padButton==b&&kbm[i].scancode>=0)bound=SDL_GetScancodeName(SDL_Scancode(kbm[i].scancode));}
   else{for(u32 i=0;i<nb;i++)if(bm[i].padButton==b&&bm[i].nativeButton!=PAD_NATIVE_BUTTON_INVALID){bound=native_btn_display(bm[i].nativeButton);}
    if(bound=="-"&&s!=input::System::PS2&&(b==PAD_TRIGGER_L||b==PAD_TRIGGER_R))if(const PADDeadZones* dz=PADGetDeadZones(ctl_port);dz&&dz->emulateTriggers){
     emulated_trig=true;emulated_axis=(b==PAD_TRIGGER_L?PAD_AXIS_TRIGGER_L:PAD_AXIS_TRIGGER_R);
     for(u32 i=0;i<na;i++)if(am[i].padAxis==emulated_axis&&(am[i].nativeAxis.nativeAxis>=0||am[i].nativeButton>=0)){bound=am[i].nativeAxis.nativeAxis>=0?(PADGetNativeAxisName(am[i].nativeAxis)?PADGetNativeAxisName(am[i].nativeAxis):"?"):native_btn_display(u32(am[i].nativeButton));}}}
   {const char* display=input::pad_row_label(s,b,button_label(b));if(display)row(button_label(b),pad_display(b,display),bound,emulated_trig,emulated_trig?0:b,emulated_axis);}}
  for(PADAxis a:kAxes){std::string bound="-";
   if(keyboard){for(u32 i=0;i<ka;i++)if(kam[i].padAxis==a&&kam[i].scancode>=0)bound=SDL_GetScancodeName(SDL_Scancode(kam[i].scancode));}
   else for(u32 i=0;i<na;i++)if(am[i].padAxis==a&&(am[i].nativeAxis.nativeAxis>=0||am[i].nativeButton>=0)){bound=am[i].nativeAxis.nativeAxis>=0?(PADGetNativeAxisName(am[i].nativeAxis)?PADGetNativeAxisName(am[i].nativeAxis):"?"):native_btn_display(u32(am[i].nativeButton));}
   if(s==input::System::GBA&&(a==PAD_AXIS_RIGHT_X_POS||a==PAD_AXIS_RIGHT_X_NEG||a==PAD_AXIS_RIGHT_Y_POS||a==PAD_AXIS_RIGHT_Y_NEG))continue;   // the GBA has no second stick
   char label[64];std::snprintf(label,sizeof label,"%s %s",axis_label(a),PADGetAxisDirectionLabel(a)?PADGetAxisDirectionLabel(a):"");row(label,axis_display(a),bound,true,0,a);}
  extra_rows(keyboard);
  if(action_row("##restore",kIcRestore,"Restore the defaults for this device",nullptr,nullptr,false)){erase_input_keys(keyboard?"extra:key:":"extra:pad:");
   for(const char* suf:{"inv_lx","inv_ly","inv_rx","inv_ry","swap_sticks","rs_sens"})settings.values.erase(port_key(u32(ctl_port),suf));
   settings.save();
   if(keyboard){for(auto it=settings.values.begin();it!=settings.values.end();)it=it->first.rfind("pad1:",0)==0&&it->first!="pad1:device"?settings.values.erase(it):std::next(it);settings.save();show_toast("Keyboard defaults apply at the next launch");}
   else{PADRestoreDefaultMapping(ctl_port);PADSerializeMappings();show_toast("Controller defaults restored");}}
 }
 // --- Shortcuts (hotkeys) ---
 struct Hotkey{const char* key;const char* label;const char* def;};
 static constexpr Hotkey kHotkeys[]={{"hotkey:menu","Menu","F1"},{"hotkey:classic","Classic / Remastered","F2"},{"hotkey:pause","Pause","P"},{"hotkey:fullscreen","Full screen","F11"},{"hotkey:fast_forward","Fast-forward","Tab"},{"hotkey:overlay","Performance overlay","F3"},{"hotkey:save_state","Save state","F5"},{"hotkey:load_state","Load the newest state","F7"},{"hotkey:texture_pack","HD textures on / off","F6"}};
 std::string hotkey_name(const char* key,const char* def)const{return settings.get(key,std::string(def));}
 // Returns the action for a key press outside binding mode ("" if none).
 std::string hotkey_action(int scancode)const{const std::string name=SDL_GetScancodeName(SDL_Scancode(scancode));
  for(const auto& h:kHotkeys){
   if(!ff_allowed()&&std::strcmp(h.key,"hotkey:fast_forward")==0)continue;   // 2.2 MENU: the same rule as the controller and the touch pill
   if(name==hotkey_name(h.key,h.def))return h.key+7;
  }
  return {};
 }
 // Which shortcut rows the game has (the same console facts as the pages; hotkey_action itself is unchanged).
 bool hotkey_shown(const char* key)const{
  if(!std::strcmp(key,"hotkey:fast_forward"))return speed_works();
  if(!std::strcmp(key,"hotkey:save_state")||!std::strcmp(key,"hotkey:load_state"))return states_console();
#if defined(__ANDROID__)
  if(!std::strcmp(key,"hotkey:fullscreen"))return false;   /* Android stays full screen (live_graphics.cpp handle_key) */
#endif
  return true;}
 // Controller hotkeys (any connected controller): SDL gamepad button names in "padkey:*". Holding the swap button and
 // pressing Start also opens the menu, for controllers whose Guide/Home button the system keeps.
 struct PadHotkey{const char* key;const char* label;SDL_GamepadButton def;};
 static constexpr PadHotkey kPadHotkeys[]={{"padkey:menu","Menu button",SDL_GAMEPAD_BUTTON_GUIDE},{"padkey:classic","Classic / Remastered button",SDL_GAMEPAD_BUTTON_BACK},
  {"padkey:fast_forward","Fast-forward button",SDL_GAMEPAD_BUTTON_INVALID}};   // 2.2 MENU: default = Back + RB together (ff_pad_mode), the menu chord's family
 // A single controller button cannot be reserved for fast-forward in every game.
 // PSP maps every button, both stick presses and both triggers, psp_input.hpp kGamepadMap; PS2 games use R3 and L3 + R3), so the default is a
 // chord like the menu's Back + Start: Back + RB held = fast-forward while held (or toggle, the "Fast-forward key" row); both still reach the game.
 // "padkey:fast_forward" empty = that chord (1), "none" = off (0), an SDL button name = that one button (2).
 static SDL_GamepadAxis trigger_from_string(const std::string& v){
  if(v=="lefttrigger")return SDL_GAMEPAD_AXIS_LEFT_TRIGGER;
  if(v=="righttrigger")return SDL_GAMEPAD_AXIS_RIGHT_TRIGGER;
  return SDL_GAMEPAD_AXIS_INVALID;
 }
 SDL_GamepadAxis pad_hotkey_axis(const char* key)const{return trigger_from_string(settings.get(key,std::string()));}
 int ff_pad_mode()const{const std::string v=settings.get("padkey:fast_forward",std::string());if(v.empty())return 1;if(v=="none")return 0;if(trigger_from_string(v)!=SDL_GAMEPAD_AXIS_INVALID)return 2;return SDL_GetGamepadButtonFromString(v.c_str())==SDL_GAMEPAD_BUTTON_INVALID?1:2;}
 SDL_GamepadButton ff_pad_button()const{return ff_pad_mode()==2?SDL_GetGamepadButtonFromString(settings.get("padkey:fast_forward",std::string()).c_str()):SDL_GAMEPAD_BUTTON_INVALID;}
 SDL_GamepadButton pad_hotkey(const char* key)const{for(const auto& h:kPadHotkeys)if(!std::strcmp(h.key,key)){const std::string v=settings.get(key,std::string());
   // 1.9 INPUT: on the consoles with a real Select button (GBA, PSP, PS2) Back belongs to the game: the swap defaults to the extra button (Share / Capture); GameCube keeps Back
   const SDL_GamepadButton def=!std::strcmp(key,"padkey:classic")&&input::has_select(input_system())?SDL_GAMEPAD_BUTTON_MISC1:h.def;
   if(v=="none"||trigger_from_string(v)!=SDL_GAMEPAD_AXIS_INVALID)return SDL_GAMEPAD_BUTTON_INVALID;
   if(v.empty())return def;const SDL_GamepadButton b=SDL_GetGamepadButtonFromString(v.c_str());return b==SDL_GAMEPAD_BUTTON_INVALID?def:b;}
  return SDL_GAMEPAD_BUTTON_INVALID;}
 // A controller button as the launcher's hint bar names it (A B X Y by position, LB RB); the stored value stays SDL's own name or number.
 static const char* pad_button_label(SDL_GamepadButton b){switch(b){case SDL_GAMEPAD_BUTTON_GUIDE:return "Guide / Home";case SDL_GAMEPAD_BUTTON_BACK:return "Back / View / Select";
  case SDL_GAMEPAD_BUTTON_START:return "Start / Menu";case SDL_GAMEPAD_BUTTON_MISC1:return "Share / Capture";case SDL_GAMEPAD_BUTTON_INVALID:return "none";
  case SDL_GAMEPAD_BUTTON_SOUTH:return "A";case SDL_GAMEPAD_BUTTON_EAST:return "B";case SDL_GAMEPAD_BUTTON_WEST:return "X";case SDL_GAMEPAD_BUTTON_NORTH:return "Y";
  case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER:return "LB";case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER:return "RB";case SDL_GAMEPAD_BUTTON_LEFT_STICK:return "Left stick press";case SDL_GAMEPAD_BUTTON_RIGHT_STICK:return "Right stick press";
  case SDL_GAMEPAD_BUTTON_DPAD_UP:return "D-pad up";case SDL_GAMEPAD_BUTTON_DPAD_DOWN:return "D-pad down";case SDL_GAMEPAD_BUTTON_DPAD_LEFT:return "D-pad left";case SDL_GAMEPAD_BUTTON_DPAD_RIGHT:return "D-pad right";
  default:{const char* n=SDL_GetGamepadStringForButton(b);return n?n:"?";}}}
 static std::string native_btn_display(u32 nb){
  if(nb==PAD_NATIVE_BUTTON_INVALID)return "-";
  if(PADNativeButtonIsAxis(nb)){const char* n=PADGetNativeButtonName(nb);return n?n:"?";}
  return pad_button_label(SDL_GamepadButton(nb));
 }
 std::string pad_key_name(const char* key)const{if(!std::strcmp(key,"padkey:fast_forward")&&ff_pad_mode()==1)return "Back + RB";const auto ax=pad_hotkey_axis(key);if(ax==SDL_GAMEPAD_AXIS_LEFT_TRIGGER)return "Left Trigger";if(ax==SDL_GAMEPAD_AXIS_RIGHT_TRIGGER)return "Right Trigger";return pad_button_label(pad_hotkey(key));}
 // A controller button press while binding a controller hotkey; true when consumed.
 void poll_padkey_binding(){
  if(binding.rfind("padkey:",0)!=0)return;
  const double elapsed=std::chrono::duration<double>(std::chrono::steady_clock::now()-bind_start).count();
  if(elapsed<0.10)return;
  if(elapsed>=8.0){show_toast("Binding cancelled");finish_pad_bind();return;}
  // Use ctl_port if connected, else port 0.
  const u32 port=(PADGetIndexForPort(ctl_port)>=0)?u32(ctl_port):0u;
  const s32 idx=PADGetIndexForPort(port);
  if(idx<0)return;
  if(SDL_Gamepad* g=PADGetSDLGamepadForIndex(u32(idx))){
   if(SDL_GetGamepadButton(g,SDL_GAMEPAD_BUTTON_BACK)&&SDL_GetGamepadButton(g,SDL_GAMEPAD_BUTTON_START)){
    show_toast("Binding cancelled");finish_pad_bind();return;}
  }
  const int saved_port=ctl_port;ctl_port=int(port);
  const s32 b=poll_pressed_button_after_release();
  if(b>=0){
   const char* n=SDL_GetGamepadStringForButton(SDL_GamepadButton(b));
   if(n){settings.set(binding,n);show_toast(std::string("Bound to ")+pad_button_label(SDL_GamepadButton(b)));}
   ctl_port=saved_port;finish_pad_bind();return;}
  const PADSignedNativeAxis ax=poll_pulled_axis_from_baseline();
  ctl_port=saved_port;
  if(ax.nativeAxis==SDL_GAMEPAD_AXIS_LEFT_TRIGGER||ax.nativeAxis==SDL_GAMEPAD_AXIS_RIGHT_TRIGGER){
   const char* val=(ax.nativeAxis==SDL_GAMEPAD_AXIS_LEFT_TRIGGER)?"lefttrigger":"righttrigger";
   const char* lbl=(ax.nativeAxis==SDL_GAMEPAD_AXIS_LEFT_TRIGGER)?"Left Trigger":"Right Trigger";
   settings.set(binding,val);show_toast(std::string("Bound to ")+lbl);finish_pad_bind();}
 }
 bool on_pad_button(SDL_GamepadButton b){
  if(input_pad_binding()){if(std::chrono::steady_clock::now()-bind_start<std::chrono::milliseconds(300))return true;settings.set(binding,int(b));input_rev++;show_toast(std::string("Bound to ")+pad_source_name(int(b)));finish_pad_bind();return true;}
  if(binding.rfind("padkey:",0)==0)return true;  // handled via poll_padkey_binding() with Back+Start cancel, 8s timeout, and LT/RT support
  return false;
 }
 // --- 1.9 INPUT: rebinding beyond the GameCube-shaped PAD rows. Saved per game in settings.ini (the "user" folder is per game on every platform) as plain keys, restored by erasing them. ---
 int input_rev=0;  // bumped on every rebind so the live input path re-reads the tables
 bool input_key_binding()const{return binding.rfind("pspmap:key:",0)==0||binding.rfind("extra:key:",0)==0;}
 bool input_pad_binding()const{return binding.rfind("pspmap:pad:",0)==0||binding.rfind("extra:pad:",0)==0;}
 void start_bind(std::string b){binding=std::move(b);bind_start=std::chrono::steady_clock::now();ImGui::GetIO().ConfigFlags&=~(ImGuiConfigFlags_NavEnableGamepad|ImGuiConfigFlags_NavEnableKeyboard);}
 // 2.2: a binding pill clicked or tapped again stops the wait (a phone has no Esc key); a controller's A or a key on it still binds as before.
 static bool clicked(){return ImGui::IsMouseReleased(ImGuiMouseButton_Left);}
 static const char* cancel_hint(){return nui::S().touch?" (tap it again to cancel)":" (Esc cancels)";}
 std::string binding_label;   // what the PAD row being bound is called on screen (binding holds its saved name)
 // Name of a controller input in the rebinding tables.
 static const char* pad_source_name(int p){if(p<0)return "-";if(const char* n=input::pad_source_axis_name(p))return n;return pad_button_label(SDL_GamepadButton(p));}
 // A trigger or right-stick direction pulled while binding a controller input (buttons arrive through on_pad_button).
 void poll_source_axis(){if(std::chrono::steady_clock::now()-bind_start<std::chrono::milliseconds(300))return;
  int n=0;SDL_JoystickID* ids=SDL_GetGamepads(&n);SDL_Gamepad* g=ids&&n>0?SDL_GetGamepadFromID(ids[0]):nullptr;if(ids)SDL_free(ids);if(!g)return;
  const int lt=SDL_GetGamepadAxis(g,SDL_GAMEPAD_AXIS_LEFT_TRIGGER),rt=SDL_GetGamepadAxis(g,SDL_GAMEPAD_AXIS_RIGHT_TRIGGER),rx=SDL_GetGamepadAxis(g,SDL_GAMEPAD_AXIS_RIGHTX),ry=SDL_GetGamepadAxis(g,SDL_GAMEPAD_AXIS_RIGHTY);
  int src=-1;if(lt>16000)src=input::kPadLT;else if(rt>16000)src=input::kPadRT;else if(rx<-24000)src=input::kPadRSLeft;else if(rx>24000)src=input::kPadRSRight;else if(ry>24000)src=input::kPadRSDown;else if(ry<-24000)src=input::kPadRSUp;
  if(src>=0){settings.set(binding,src);input_rev++;show_toast(std::string("Bound to ")+pad_source_name(src));finish_pad_bind();}}
 void erase_input_keys(const char* prefix){const std::string pre(prefix);for(auto it=settings.values.begin();it!=settings.values.end();)if(it->first.rfind(pre,0)==0)it=settings.values.erase(it);else ++it;settings.save();input_rev++;}
 void binding_hint(){if(input_key_binding())nui::note(std::string("Press a key")+cancel_hint(),nui::kGold);else if(input_pad_binding())nui::note(std::string("Press a controller button, trigger or right-stick direction")+cancel_hint(),nui::kGold);}
 // The PSP rebinding table: every game button and macro, keyboard and controller. Defaults = the documented CONTROLS.md layout.
 psp::Bindings psp_b;int psp_rev=-1;
 const psp::Bindings& psp_bindings(){if(psp_rev==input_rev)return psp_b;psp_rev=input_rev;psp_b=psp::Bindings{};
  // The shortcuts are the moves of the games they were made for (input_map.hpp's table). In any other PSP game they would press its buttons by
  // surprise: there they start without a key or button, and each can be given one on this page.
  if(!psp_listed())for(std::size_t i=0;i<psp::kActions.size();i++)if(psp::kActions[i].macro>=0){psp_b.key[i]=0;psp_b.pad[i]=-1;}
  for(std::size_t i=0;i<psp::kActions.size();i++){const std::string id=psp::kActions[i].id;
   if(const auto it=settings.values.find("pspmap:key:"+id);it!=settings.values.end()){const SDL_Scancode sc=SDL_GetScancodeFromName(it->second.c_str());psp_b.key[i]=sc==SDL_SCANCODE_UNKNOWN?0:int(sc);}
   if(settings.values.count("pspmap:pad:"+id))psp_b.pad[i]=settings.get("pspmap:pad:"+id,-1);}
  return psp_b;}
 // The macros of the PSP table are Tag Team's moves (psp_input.hpp, verified against its Battle Guide); in any other game the same rows are
 // named by the buttons they press, so a racing game does not list "Dragon Dash" (2.2: before, every PSP game showed Tag Team's names).
 const char* psp_action_label(const psp::Action& a)const{
  if(a.nub>=1&&a.nub<=4){static const char* const kStick[]={"","Analog stick up (keyboard)","Analog stick left (keyboard)","Analog stick down (keyboard)","Analog stick right (keyboard)"};return kStick[a.nub];}   // 2.2: "Nub" was PSP slang; the note above says "analog stick"
  if(a.macro<0||(input::game_flags(game_id_text().c_str())&input::kGameTagTeamLook))return a.label;
  switch(a.macro){case psp::kMacroDragonDash:return "L + Cross (shortcut)";case psp::kMacroTransport:return "Circle + Triangle (shortcut)";case psp::kMacroUnion:return "L + Circle (shortcut)";
   case psp::kMacroQuickUp:return "L + D-pad up (shortcut)";case psp::kMacroQuickDown:return "L + D-pad down (shortcut)";case psp::kMacroTaunt:return "L twice (shortcut)";
   case psp::kMacroHoverUp:return "D-pad up (second button)";case psp::kMacroHoverDown:return "D-pad down (second button)";case psp::kMacroFuse:return "L + Select (shortcut)";
   case psp::kMacroTarget:return "R tap (shortcut)";default:return a.label;}}
 void psp_controls_table(){using namespace nui;const auto& b=psp_bindings();
  head("BUTTONS");binding_hint();
  note("Which key and which controller button press each game button, for this game only (left: keyboard, right: controller). The left stick of a controller and W A S D on a keyboard are the analog stick.");
  for(std::size_t i=0;i<psp::kActions.size();i++){const auto& a=psp::kActions[i];const std::string id=a.id,kk="pspmap:key:"+id,pk="pspmap:pad:"+id;
   const std::string key_name=b.key[i]>0?SDL_GetScancodeName(SDL_Scancode(b.key[i])):"-";const std::string pad_name=a.nub?"Left stick":pad_source_name(b.pad[i]);
   const bool wk=binding==kk,wp=binding==pk;
   const Pill pills[]={{wk?"PRESS A KEY":key_name.c_str(),wk,false,true,104.f},{"",false,true},{wp?"PRESS":pad_name.c_str(),wp,false,!a.nub,150.f},{"",false,true,!a.nub}};
   std::string lab=psp_action_label(a);if(lab.rfind("D-pad ",0)==0&&lab.size()>6)lab[6]=char(std::tolower((unsigned char)lab[6]));
   const int hit=pill_row(a.id,kNone,lab.c_str(),nullptr,pills,4);
   if(hit==0){if(wk&&clicked())binding.clear();else start_bind(kk);}
   if(hit==1){settings.set(kk,std::string("none"));input_rev++;}
   if(hit==2){if(wp&&clicked())binding.clear();else start_bind(pk);}
   if(hit==3){settings.set(pk,-1);input_rev++;}}
  if(action_row("##pspdef",kIcRestore,"Restore the default controls for this game",nullptr,nullptr,false)){erase_input_keys("pspmap:");binding.clear();show_toast("Default controls restored");}
 }
 // The extra rows under the PAD rows (PS2 L2/R2/L3/R3 and the Back button as Select on GBA and PS2), per game.
 struct ExtraSlot{int pad=-1;int key=0;};std::vector<ExtraSlot> extra_cache;int extra_rev=-1;
 void extra_rows(bool keyboard){using namespace nui;int n=0;const input::ExtraInput* xs=input::extras(sys(),n);if(!n)return;
  for(int i=0;i<n;i++){const auto& x=xs[i];const std::string id=x.id,bk=(keyboard?"extra:key:":"extra:pad:")+id;
   const std::string keyv=settings.get("extra:key:"+id,std::string(x.key));const int padv=settings.get("extra:pad:"+id,x.pad);
   const std::string v=keyboard?(keyv.empty()||keyv=="none"?"-":keyv):pad_source_name(padv);const bool w=binding==bk;
   const Pill pills[]={{w?"PRESS...":v.c_str(),w},{"",false,true}};
   const int hit=pill_row(x.id,kNone,x.label,nullptr,pills,2);
   if(hit==0){if(w&&clicked())binding.clear();else start_bind(bk);}
   if(hit==1){if(keyboard)settings.set("extra:key:"+id,std::string("none"));else settings.set("extra:pad:"+id,-1);input_rev++;}}
 }
 // Extra pad inputs of one port, called by the input path every poll: extra bits to OR into the game's 16-bit pad word.
 std::uint16_t pad_extra_bits(unsigned port){int n=0;const input::ExtraInput* xs=input::extras(input_system(),n);if(!n)return 0;
  if(extra_rev!=input_rev||int(extra_cache.size())!=n){extra_rev=input_rev;extra_cache.assign(std::size_t(n),{});for(int i=0;i<n;i++){const std::string id=xs[i].id;
    extra_cache[std::size_t(i)].pad=settings.get("extra:pad:"+id,xs[i].pad);const std::string keyv=settings.get("extra:key:"+id,std::string(xs[i].key));if(!keyv.empty()&&keyv!="none"){const SDL_Scancode sc=SDL_GetScancodeFromName(keyv.c_str());if(sc!=SDL_SCANCODE_UNKNOWN)extra_cache[std::size_t(i)].key=int(sc);}}}
  std::uint16_t b=0;int count=0;SDL_JoystickID* ids=SDL_GetGamepads(&count);SDL_Gamepad* g=nullptr;
  if(ids){for(int k=0;k<count;k++){SDL_Gamepad* p=SDL_GetGamepadFromID(ids[k]);if(!p)continue;const int pl=SDL_GetGamepadPlayerIndex(p);if(pl>=0?unsigned(pl)!=port:unsigned(k)!=port)continue;g=p;break;}SDL_free(ids);}
  const bool* ks=port==0?SDL_GetKeyboardState(nullptr):nullptr;
  for(int i=0;i<n;i++){const ExtraSlot& e=extra_cache[std::size_t(i)];bool on=false;
   if(g&&e.pad>=0){if(e.pad<SDL_GAMEPAD_BUTTON_COUNT)on=SDL_GetGamepadButton(g,SDL_GamepadButton(e.pad));else if(e.pad==input::kPadLT)on=SDL_GetGamepadAxis(g,SDL_GAMEPAD_AXIS_LEFT_TRIGGER)>24576;else if(e.pad==input::kPadRT)on=SDL_GetGamepadAxis(g,SDL_GAMEPAD_AXIS_RIGHT_TRIGGER)>24576;}
   if(!on&&ks&&e.key>0)on=ks[e.key];
   if(on)b|=xs[i].bit;}
  {static const bool lg=[]{const char* e=NIMBUS_DEVENV("NIMBUS_PS2_PAD_LOG");return e&&e[0]=='1';}();static std::uint16_t last[4]={0xFFFF,0xFFFF,0xFFFF,0xFFFF};if(lg&&port<4&&b!=last[port]){std::fprintf(stderr,"[input] extra bits port %u = 0x%04x\n",port,unsigned(b));last[port]=b;}}
  return b;}
 // --- the touch layer (Android): the renderer owns AndroidTouch (TOUCH-CONTROLS.md); this page raises requests and mirrors its values ---
 float touch_scroll=0,touch_x=0,touch_y=0;bool touch_cancel=false;
 bool touch_scrolled=false;
 // Touch-layout editing bridge: the Controls page raises a request, the renderer runs the editor over the game.
 bool edit_touch_request=false,reset_touch_request=false;std::string touch_profile;
 int touch_face_lock=1,touch_face_spacing=122; // TOUCH17: effective PSP face-button mode (1 = Locked grid) and spacing percent, mirrored from the touch layer each frame
 std::vector<std::pair<int,std::string>> touch_slots;   // the touch buttons of this game and what each sends: live_graphics fills it when the profile is set and re-applies the map when input_rev moves
#if defined(__ANDROID__)
 void touch_scroll_child(){
  if(!touch_scroll||touch_scrolled)return;
  ImGuiWindow* target=ImGui::GetCurrentContext()->HoveredWindow;
  while(target&&target->ScrollMax.y<=0)target=target->ParentWindow;
  if(target){ImGui::SetScrollY(target,std::clamp(target->Scroll.y-touch_scroll,0.f,target->ScrollMax.y));touch_scrolled=true;}
 }
#endif
 void touch_section(){
  using namespace nui;const auto s=sys();
  head("TOUCH CONTROLS");
  check("Touch controls","android_touch",1,"The buttons on the screen",kIcTouch);
  // 2.2 TOUCH N1: a game with several touch layouts (touch_layouts.hpp, TOUCH lane) offers them by name; the renderer switches live
  // (live_graphics.cpp reads android_touch_layout every frame; the layout editor's LAYOUT pill sets the same key)
  if(const auto* gl=touchlayout::for_game(game_id_text().c_str());gl&&gl->count>1){nui::Items items;for(int i=0;i<gl->count;i++)items.push_back({i,gl->variants[i]->name});
   combo("Touch layout","android_touch_layout",items,0,"Where the buttons sit for this game; each layout keeps its own edits",kIcGrid);}
  check("Hide them when a controller is connected","android_touch_hide_gamepad",1,nullptr,kIcPad);
  slider("Opacity","android_touch_opacity",30,90,65,"%d%%","How solid the buttons are drawn",kIcEye,5);
  check("Floating stick and D-pad","android_touch_float",0,"They centre where your thumb lands; off: fixed where they are drawn",kIcHand);
  if(s!=input::System::GBA)slider(s==input::System::GC?"Touch C-stick sensitivity":"Touch right stick sensitivity","android_touch_cstick_sens",1,10,2,"%d / 10","Separate from physical controller (2 is gentle default; 3 is stock 1:1)",kIcTouch);
  if(s==input::System::GBA)check("Analog stick","android_touch_gba_stick",0,"A stick that moves the D-pad; both work together",kIcPad);
  // TOUCH17: face buttons (X / Triangle / Square / Circle): one diamond on a grid with a spacing slider, or separate; the same settings the editor
  // shows. PSP and PS2 fighters share these controls except where a custom
  // layout that places its own face buttons (2.2 TOUCH N2: live_graphics.cpp mirrors touch_face_lock = -1 for it, e.g. UN5's Ninja Arc)
  if((input::game_flags(game_id_text().c_str())&input::kGamePspTouch)&&touch_face_lock!=-1){
   static const char* const fm[2]={"LOCKED GRID","SEPARATE"};const int hit=segment_row("##face",kIcGrid,"Face buttons","One diamond, or four buttons placed one by one",fm,2,touch_face_lock?0:1);
   if(hit==0){settings.set("android_touch_face_lock",1);touch_face_lock=1;}if(hit==1){settings.set("android_touch_face_lock",0);touch_face_lock=0;}
   {int value=touch_face_spacing;if(slider_row("##facesp",kIcGrid,"Face button spacing","Times the button size",&value,80,160,"%d%%",5))settings.set("android_touch_face_spacing",value);}}
  if(action_row("##tedit",kIcPen,"Edit the touch layout","Drag to move, pinch one button to resize it, tap to show or hide; DONE saves")){edit_touch_request=true;toggle();}
  if(action_row("##treset",kIcRestore,"Reset the touch layout",nullptr,nullptr,false))reset_touch_request=true;
  note(std::string("Tap the eye to open the menu. Hold it to edit the layout. ")+
   (s==input::System::GBA?"GFX steps through Classic graphics and three cel shading levels; SELECT is the game's Select button.":
    s==input::System::GC?"GFX steps through Classic, Remastered and Enhanced graphics. SELECT starts hidden (this console has no Select button); shown in the editor it also switches graphics.":
    "GFX switches Classic and Remastered graphics (and the Enhanced look where the game has one); SELECT is the game's Select button."));
  touch_map_section();
 }
 // The touch buttons of this game and what each sends (one choice per button).
 void touch_map_section(){using namespace nui;if(touch_slots.empty())return;const input::System sys_=sys();
  head("TOUCH BUTTONS");note("What each button on the screen sends in this game. Hidden buttons can be shown in the layout editor.");
  if(touch_profile=="Racing (PSP)"){ // 2.0 TOUCH racing profile
   note("The racing buttons follow the game's own control TYPE A (OPTIONS > CONTROLS, the game's default): GAS = Cross, BRAKE = Square, NITRO = R, VIEW = L, SHIFT UP / DOWN = Triangle / Circle. If you choose TYPE B to E in the game, set each button below to the game button that TYPE uses.");
   check("Shift buttons","android_touch_race_shift",0,"For a manual gearbox; they show by themselves for a manual car",kIcPad);
   check("Touch HUD","android_touch_race_hud",1,"Replaces the game's race display with one built into the touch controls",kIcGauge);}
  int n=0;const input::TouchTarget* ts=input::touch_targets(sys_,n);
  const input::TouchBindings bindings(sys_, game_id_text());
  for(const auto& [slot,name]:touch_slots){
   const input::TouchTarget* now=bindings.get(settings.values,slot);
   nui::Items items{{-1,"Default"}};for(int i=0;i<n;i++)items.push_back({i,ts[i].label});int v=now?int(now-ts):-1;
   char id[32];std::snprintf(id,sizeof id,"##tm%d",slot);
   if(choice_row(id,kIcTouch,name.c_str(),nullptr,items,&v)){
    bindings.set(settings.values,slot,v<0?nullptr:ts[v].id);
    settings.save();input_rev++;
   }
  }
  if(action_row("##tmreset",kIcRestore,"Restore the touch buttons",nullptr,nullptr,false)){
   if(sys_==input::System::GC){
    for(const auto& row:touch_slots)bindings.set(settings.values,row.first,nullptr);
    settings.save();input_rev++;
   }else erase_input_keys("touchmap:");
   show_toast("Touch buttons restored");
  }
 }
 void page_shortcuts(){
  using namespace nui;const auto s=sys();
  head("KEYBOARD");
  if(!binding.empty()&&binding.rfind("hotkey:",0)==0)note(std::string("Press a key")+cancel_hint(),kGold);
  for(const auto& h:kHotkeys){if(!hotkey_shown(h.key))continue;
   const bool w=binding==h.key;const std::string v=hotkey_name(h.key,h.def);const Pill p{w?"PRESS A KEY":v.c_str(),w};
   const char* sub=!std::strcmp(h.key,"hotkey:menu")?"Escape also opens and closes it":!std::strcmp(h.key,"hotkey:fast_forward")?(settings.get("fast_forward_toggle",0)?"Press to switch it on or off":"Runs fast while held"):nullptr;
   if(pill_row(h.key,kIcKeys,h.label,sub,&p,1)==0){if(w&&clicked())finish_pad_bind();else{start_bind(h.key);}}}
  head("CONTROLLER");
  poll_padkey_binding();
  if(!binding.empty()&&binding.rfind("padkey:",0)==0){const int rem=std::max(1,int(std::ceil(8.0-std::chrono::duration<double>(std::chrono::steady_clock::now()-bind_start).count())));note(std::string("Press a controller button or trigger (Back+Start")+(nui::S().touch?", tap again":" or Esc")+" cancels · "+std::to_string(rem)+"s)",kGold);}
  for(const auto& h:kPadHotkeys){const bool ff=!std::strcmp(h.key,"padkey:fast_forward");if(ff&&!speed_works())continue;   // 2.2 MENU: the fast-forward row where the speed can change
   const bool w=binding==h.key;const std::string v=pad_key_name(h.key);const bool chord=ff&&ff_pad_mode()!=1;const Pill pills[]={{w?"PRESS A BUTTON":v.c_str(),w},{"",false,true},{"Back + RB",false}};
   const char* sub=!std::strcmp(h.key,"padkey:menu")?"Hold it half a second to switch Classic / Remastered":!ff?nullptr:ff_pad_mode()==0?"Off (the key and the touch button still work)":
    settings.get("fast_forward_toggle",0)?(ff_pad_mode()==1?"Press both together to switch it on or off; both still reach the game":"Press to switch it on or off"):(ff_pad_mode()==1?"Hold both together to run fast; both still reach the game":"Runs fast while held");
   const int hit=pill_row(h.key,ff?kIcBolt:kIcPad,h.label,sub,pills,chord?3:2);
   if(hit==0){if(w&&clicked())finish_pad_bind();else{start_bind(h.key);const int sp=ctl_port;if(PADGetIndexForPort(ctl_port)<0)ctl_port=0;capture_bind_baseline();ctl_port=sp;}}if(hit==1)settings.set(h.key,"none");
   if(hit==2){settings.values.erase(h.key);settings.save();show_toast("Fast-forward button: Back + RB");}}   // 2.2 MENU: back to the default chord
  check("Back + Start opens this menu","pad_combo_menu",1,input::has_select(s)?"Hold both for one second (for controllers without a Guide button); both still reach the game":"For controllers without a Guide button",kIcPad);
  if(speed_works())combo("Fast-forward key","fast_forward_toggle",{{0,"While held"},{1,"Toggle on press"}},0,"The key, the controller button and the touch button",kIcBolt);
  head("MENU");
  slider("Menu text size","menu_scale",75,200,100,"%d%%","Sizes the whole menu; sharpest at the next launch",kIcWindow,5);
  note("In this menu: D-pad or stick to move, A to choose, B to go back, LB and RB for pages; arrows, Enter, Backspace and [ ] on a keyboard. A button used here should not also be a game button on the Controls page.",kText3);
 }
};
}
#include "providence_menu.hpp"   // the frame of the menu: top bar, rail, page column, hint bar, quit question, toast
