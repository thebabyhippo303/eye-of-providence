// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Shared Android touch controls for every game on the shared renderer: one
// system, per-game layout profiles (see platform/android/TOUCH-CONTROLS.md).
// Input feeds the existing pad path (buttons + sticks sampled by the renderer
// into SagasLivePad); nothing here knows about a specific core. Layout edits
// are draft-only until DONE (settled layouts persist through settings.ini).
// Pass 2: DBZ-drawn controls (dragon-ball buttons, capsule pills, scouter
// SELECT/stick gates), per-button pinch sizes, optional GBA analog stick
// (drives the D-pad), sliding/recentring D-pad. No image assets.
// The touch menu uses the same eye as the performance overlay.
// (2) A racing profile (kRaceProfile, input_map.hpp kGameRaceTouch; Ridge Racer 2): proportional steering by thumb displacement, GAS / BRAKE /
// NITRO, VIEW, PAUSE, a small menu set; themed from the game's HUD and its card (kRaceTheme); placed from the display and the game picture's
// shape around the game's HUD (kRaceHud); "player is driving" (renderer export nimbus_psp_graphics_race) switches race and menu controls.
// 2.2 TOUCH: per-game layouts as DATA (touch_layouts.hpp; Naruto Ultimate Ninja 5 first): a game with a row keeps its profile but takes its slots,
// places, sends, labels, theme and feel knobs from the row (apply_layout / place_layout / the layout painter in draw()); every other game runs the
// code it ran before (gameLay == nullptr).
#include <SDL3/SDL_events.h>
#include <imgui.h>
#include "providence_art.hpp"
#include "gamecube_touch.hpp"
#include "stick_tuning.hpp"
#include <array>
#include <cmath>
#include <algorithm>
#include <string>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "psp_input.hpp"
#include "input_map.hpp"   // 2.0 GS B0: the exact game id table
#include "touch_hud_plan.hpp" // 2.0 TOUCH: the racing touch HUD (groups of the game's HUD run, the per-frame plan, the race values)
#include "touch_layouts.hpp"  // 2.2 TOUCH: per-game layouts (data)
#include "input_map.hpp"
namespace nimbus::sagas {
struct AndroidTouch {
 static constexpr int kStick=0,kCStick=1,kDPad=10,kBall=11,kSelect=12,kCount=13;
 // PSP profile only: 9 optional macro buttons after the 13 shared controls (kExtra..kExtra+8).
 static constexpr int kExtra=13,kExtraCount=9,kMaxControls=kCount+kExtraCount;
 // 1.9 INPUT: the graphics (Classic / Remastered) button: its own slot on every profile, after the profile's own slots, so saved layouts keep their indices. It is not part of count(); in_play() covers it.
 // 2.2 MENU (2026-11-15, pad + touch fast-forward): the FAST-FORWARD pill, its own slot after GFX (saved layouts keep their indices; one saved
 // before it has no entry for it and keeps its default). Like GFX it is never sent to the game: live_graphics.cpp reads ff_down() and runs the game
 // fast while it is held (or toggles, as the menu's "Fast-forward key" row says); shown only where the renderer allows fast-forward (ffEnabled).
 static constexpr int kGfx=kMaxControls,kFF=kMaxControls+1,kSlots=kMaxControls+2;
 static constexpr unsigned kGfxBit=0x800000u; // identity only (pill shape), never sent
 static constexpr unsigned kFFBit=0x4000u;    // identity only (pill shape), never sent (no slot has 0x4000 as its identity)
 static inline bool diffNoFF=false;           // TEST ONLY (android_touch_diff_test): no FF slot at all, so every other byte can be compared with older headers
 bool ffEnabled=true,ffActive=false;          // live_graphics.cpp each poll: fast-forward allowed here (settings_menu.hpp ff_allowed()) / running now
 bool ff_live()const{return ffEnabled&&gfxEnabled&&!diffNoFF;}  // shown and pressable outside the editor: allowed, and the touch controls are on (as GFX)
 bool ff_down()const{if(!ff_live())return false;for(const auto& f:fingers)if(f.used&&f.target==kFF&&!f.drag)return true;return false;}
 bool in_play(int i)const{if(i==kFF)return !diffNoFF;return is_race()?(i==kGfx||(i>=0&&i<32&&((kRaceInPlay>>i)&1u))):lay()?(i==kBall||i==kGfx||(i>=0&&i<kSlots&&layRow[size_t(i)]>=0)):(i<count()||i==kGfx);} // 2.2: a game layout plays only its own rows
 static constexpr unsigned kExtraBit0=0x1000000u,kExtraBit8=0x200000u; // extra k<8 carries kExtraBit0<<k, extra 8 carries kExtraBit8 (32-bit safe; never reaches a GC game: only the PSP profile has extras)
 static constexpr unsigned extra_bit(int k){return k<8?kExtraBit0<<k:kExtraBit8<<(k-8);}
 // SELECT carries a sentinel bit so it shares the pill shape/hit maths with
 // START; sample() intercepts target kSelect, so 0x2000 never reaches a game.
 static constexpr unsigned kSelectBit=0x2000;
 static constexpr unsigned kPulseBit=0x10; // GBA Select rides the GC Z bit (host keys_from_pad)
 enum class Action{None,Menu,Graphics,EditToggled};
 struct Finger {SDL_FingerID id=0;bool used=false;int target=-1;float x=0,y=0,startx=0,starty=0,lasty=0,ax=0,ay=0;bool drag=false,floating=false;double down=0;unsigned dbits=0;};
 std::array<Finger,10> fingers{};
 struct Control {float x,y,r;unsigned bit;const char* name;ImU32 color;bool visible=true;};
 // Identity (bit/name/colour) is fixed per index; position/size/visibility
 // come from the active profile table (then the user's settled layout).
 std::array<Control,kSlots> controls{{
  {.13f,.70f,.075f,0,"",IM_COL32(190,190,200,85)}, {.67f,.82f,.050f,0,"C",IM_COL32(250,207,64,105)},
  {.86f,.73f,.060f,0x100,"A",IM_COL32(70,190,125,110)}, {.78f,.84f,.038f,0x200,"B",IM_COL32(220,72,78,110)},
  {.94f,.64f,.038f,0x400,"X",IM_COL32(190,190,200,105)}, {.83f,.59f,.038f,0x800,"Y",IM_COL32(190,190,200,105)},
  {.94f,.47f,.031f,0x10,"Z",IM_COL32(145,119,216,110)}, {.13f,.30f,.036f,0x40,"L",IM_COL32(190,190,200,85)},
  {.86f,.30f,.036f,0x20,"R",IM_COL32(190,190,200,85)}, {.565f,.91f,.028f,0x1000,"START",IM_COL32(190,190,200,90)},
  {.25f,.86f,.058f,0,"+",IM_COL32(165,165,185,85)}, {.05f,.08f,.045f,0,"",IM_COL32(255,169,48,155)},
  {.435f,.91f,.028f,kSelectBit,"SELECT",IM_COL32(60,190,230,100)},
  // PSP macro buttons (psp_input.hpp kMacros order); positions come from the PSP profile row
  {.70f,.84f,.045f,kExtraBit0<<0,"DDS",IM_COL32(100,160,255,110)}, {.60f,.62f,.040f,kExtraBit0<<1,"TPT",IM_COL32(255,196,64,110)},
  {.60f,.78f,.040f,kExtraBit0<<2,"UAB",IM_COL32(70,190,125,110)}, {.68f,.64f,.045f,kExtraBit0<<3,"QUP",IM_COL32(190,190,200,105)},
  {.56f,.46f,.040f,kExtraBit0<<4,"QDN",IM_COL32(190,190,200,105)}, {.47f,.64f,.036f,kExtraBit0<<5,"TNT",IM_COL32(244,114,182,110)},
  {.33f,.62f,.040f,kExtraBit0<<6,"UP",IM_COL32(190,190,200,105)}, {.33f,.80f,.040f,kExtraBit0<<7,"DN",IM_COL32(190,190,200,105)},
  {.47f,.76f,.036f,kExtraBit8,"FUS",IM_COL32(145,119,216,110)},
  {.125f,.08f,.026f,kGfxBit,"GFX",IM_COL32(60,190,230,100)},
  {.125f,.146f,.026f,kFFBit,">>",IM_COL32(60,190,230,100)}
 }};
 // Per-game default geometry: Budokai/Budokai 2 (stick fighter, C-stick unused),
 // Sagas (analog adventure, Z teleport, lock-on L), Supersonic Warriors (D-pad
 // flight, R charge chords), Taiketsu (biggest D-pad, four attack buttons).
 struct Def{float x,y,r;bool vis;};
 static constexpr Def kDefaults[6][kMaxControls]={
  {{.13f,.70f,.075f,1},{.67f,.82f,.050f,0},{.86f,.73f,.060f,1},{.78f,.84f,.040f,1},{.94f,.64f,.040f,1},{.83f,.59f,.040f,1},{.94f,.47f,.031f,1},{.13f,.30f,.036f,1},{.86f,.30f,.036f,1},{.565f,.91f,.028f,1},{.25f,.86f,.058f,1},{.05f,.08f,.045f,1},{.435f,.91f,.028f,0}}, // the GameCube has no Select, GFX does the graphics job: SELECT starts hidden (a saved layout keeps its own flag; the editor can show it)
  {{.14f,.66f,.085f,1},{.67f,.82f,.050f,0},{.87f,.70f,.060f,1},{.79f,.82f,.042f,1},{.945f,.60f,.040f,1},{.845f,.54f,.040f,1},{.95f,.42f,.034f,1},{.10f,.24f,.038f,1},{.90f,.24f,.038f,1},{.565f,.91f,.028f,1},{.235f,.86f,.052f,1},{.05f,.08f,.045f,1},{.435f,.91f,.028f,0}},
  {{.14f,.87f,.060f,0},{.67f,.82f,.050f,0},{.87f,.68f,.058f,1},{.785f,.80f,.046f,1},{.94f,.64f,.038f,0},{.83f,.59f,.038f,0},{.94f,.47f,.031f,0},{.11f,.30f,.040f,1},{.89f,.30f,.040f,1},{.565f,.91f,.028f,1},{.155f,.67f,.110f,1},{.05f,.08f,.045f,1},{.435f,.91f,.028f,1}},
  {{.14f,.87f,.060f,0},{.67f,.82f,.050f,0},{.88f,.66f,.050f,1},{.80f,.79f,.050f,1},{.94f,.64f,.038f,0},{.83f,.59f,.038f,0},{.94f,.47f,.031f,0},{.11f,.28f,.042f,1},{.89f,.28f,.042f,1},{.565f,.91f,.028f,1},{.16f,.655f,.118f,1},{.05f,.08f,.045f,1},{.435f,.91f,.028f,1}},
  // PSP (profile 4; Tenkaichi Tag Team): nub, optional right stick, diamond (Cross/Circle/Square/Triangle on slots 2/3/4/5), Z unused,
  // L/R, START, D-pad, ball, SELECT, then macro buttons DDS TPT UAB QUP QDN TNT UP DN FUS (UAB/QUP/QDN/TNT/FUS off by default). Dash is the plain Cross diamond button.
  // TOUCH17: row = the new default laid out for a 2000x891 phone (place_default() recomputes positions from the real display size; radii are exact).
  {{0.2005f,0.7300f,0.1070f,1},{0.5000f,0.3100f,0.0550f,0},{0.8574f,0.7940f,0.0590f,1},{0.9216f,0.6500f,0.0590f,1},{0.7933f,0.6500f,0.0590f,1},{0.8574f,0.5060f,0.0590f,1},{0.9400f,0.4700f,0.0310f,0},{0.1158f,0.3280f,0.0540f,1},{0.8842f,0.3280f,0.0540f,1},{0.5650f,0.9090f,0.0340f,1},{0.1158f,0.5000f,0.0730f,1},{0.0499f,0.0790f,0.0450f,1},{0.4350f,0.9090f,0.0340f,1},
   {0.9216f,0.4680f,0.0420f,1},{0.7933f,0.4680f,0.0420f,1},{0.4733f,0.4600f,0.0400f,0},{0.5267f,0.4600f,0.0400f,0},{0.4733f,0.5700f,0.0400f,0},{0.5267f,0.5700f,0.0400f,0},{0.1158f,0.6550f,0.0420f,1},{0.1158f,0.8100f,0.0420f,1},{0.5000f,0.6800f,0.0400f,0}},
  // 2.0 TOUCH racing (profile 5): the visibility per slot; positions and sizes are recomputed by place_race() from the display (this row = about the
  // RP5 1920x1080 result). STEER (stick), C-stick unused, GAS / OK (Cross), SHIFT DOWN (Circle, off), BRAKE (Square), BACK (Triangle), Z unused,
  // VIEW (L), NITRO (R), PAUSE / START, D-pad (menus), menu button, SELECT, SHIFT UP (slot 13, sends Triangle, off).
  {{0.1630f,0.8500f,0.2500f,1},{0.5000f,0.3100f,0.0550f,0},{0.6880f,0.5550f,0.0900f,1},{0.6900f,0.4500f,0.0400f,0},{0.6100f,0.4500f,0.0650f,1},{0.1290f,0.6730f,0.0400f,1},{0.9400f,0.4700f,0.0310f,0},{0.7370f,0.2400f,0.0500f,1},{0.7810f,0.4800f,0.0500f,1},{0.7370f,0.3240f,0.0340f,1},{0.0610f,0.6730f,0.0620f,1},{0.2820f,0.0530f,0.0450f,1},{0.1830f,0.6730f,0.0220f,1},
   {0.6880f,0.4100f,0.0400f,0},{0.7933f,0.4680f,0.0420f,0},{0.4733f,0.4600f,0.0400f,0},{0.5267f,0.4600f,0.0400f,0},{0.4733f,0.5700f,0.0400f,0},{0.5267f,0.5700f,0.0400f,0},{0.1158f,0.6550f,0.0420f,0},{0.1158f,0.8100f,0.0420f,0},{0.5000f,0.6800f,0.0400f,0}}
 };
 static constexpr const char* kProfileNames[6]={"Budokai (GameCube)","Sagas (GameCube)","Supersonic Warriors (GBA)","Taiketsu (GBA)","Tenkaichi Tag Team (PSP)","Racing (PSP)"};
 static constexpr int kPspProfile=4,kRaceProfile=5;
 // ---- 2.0 TOUCH racing profile data ----
 static constexpr unsigned kSteerBit=0x10000u; // identity of the steering slider (pill hit shape); never sent: slot 0 is handled by the stick branch of sample()
 static constexpr float kSteerRange=.62f;     // full lock at this fraction of the slider half-length from where the thumb landed
 static constexpr float kSteerAspect=.176f;   // slider half-thickness / half-length
 static constexpr unsigned kRaceInPlay=(1u<<0)|(1u<<2)|(1u<<3)|(1u<<4)|(1u<<5)|(1u<<7)|(1u<<8)|(1u<<9)|(1u<<10)|(1u<<11)|(1u<<12)|(1u<<13);
 static constexpr unsigned kRaceOnly=(1u<<3)|(1u<<4)|(1u<<7)|(1u<<8)|(1u<<13);  // hidden while the player is not driving (when the game state is known)
 static constexpr unsigned kMenuOnly=(1u<<5)|(1u<<10)|(1u<<12)|(1u<<kFF);       // hidden while driving (when known). STEER, GAS/OK, PAUSE/START, menu button, GFX: always. 2.2 MENU: fast-forward is for the menus
 static constexpr const char* kRaceNames[kSlots]={"STEER","","GAS / OK","SHIFT DOWN","BRAKE","BACK","","VIEW","NITRO","PAUSE / START","","","SELECT","SHIFT UP",nullptr,nullptr,nullptr,nullptr,nullptr,nullptr,nullptr,nullptr,nullptr,nullptr};
 static constexpr const char* kBaseNames[kSlots]={"","C","A","B","X","Y","Z","L","R","START","+","","SELECT","DDS","TPT","UAB","QUP","QDN","TNT","UP","DN","FUS","GFX",">>"};
 // Keep controls clear of the racing HUD using its measured screen rectangles.
 struct RaceHud{float tachX0,tachChaseX0,tachY0,mapX0,mapY1,lapX0,nitroY1,posX1,mirrorX0,mirrorX1;};
 static constexpr RaceHud kRaceHud{.7383f,.7466f,.5667f,.7833f,.3796f,.8200f,.5685f,.2492f,.3109f,.6906f};
 // Use the racing profile’s palette for its on-screen indicators.
 // purple, streak blue, nitrous yellow.
 enum RaceCol{kRcNeon,kRcCore,kRcGlass,kRcOrange,kRcOrangeDeep,kRcChkL,kRcChkD,kRcRed,kRcPurple,kRcStreak,kRcNitro,kRcCount};
 static constexpr unsigned char kRaceTheme[kRcCount][3]={{90,210,255},{225,250,255},{8,18,54},{255,150,30},{232,104,14},{250,228,185},{70,35,15},{255,45,85},{150,100,255},{70,160,255},{214,205,40}};
 // The idle menu button combines a minimum opacity, dark disc and light rim.
 struct IconLook{float floor,disc,rim;};
 static constexpr IconLook kIconLooks[3]={{0.f,0.f,0.f},{.82f,.28f,.22f},{.92f,.40f,.35f}};
 int iconLook=1;
 static inline bool diffLegacyLook=false; // TEST ONLY (android_touch_diff_test): draw the 1.9-2.2 Dragon Ball face buttons, Capsule Corp pills, the dragon-ball D-pad centre and stick cap, so every other vertex can be compared with older headers
 static inline bool diffLegacyBall=false; // TEST ONLY (android_touch_diff_test): draw the 1.9 dragon ball so every other vertex can be compared with the pre-2.0 header
 int driving=-1;               // racing: 1 driving, 0 not (menus, countdown, pause, results), -1 unknown (no host race data): both sets shown
 float pictureAspect=480.f/272.f,lastAspect=0.f; // the game picture's shape (host content aspect); the racing layout follows it
 bool raceShift=false;         // racing: show SHIFT UP / DOWN (Controls page switch; manual gearbox)
 // ---- 2.0 TOUCH racing "touch HUD" (layout T1): with the setting on, the racing controls use the T1 geometry and, while a
 // race is on screen with touch shown, the game's own HUD is hidden (renderer side, touchhud::Plan) and drawn here natively: GAS = the rev dial
 // (speed digits, rev rim, gear + AT/MT badge), NITRO = three tank lights, a POS / LAP / TIME / TOTAL / BEST block. A value the host has not proven
 // (race.valid) keeps the game's own art for that element, moved into place (the tach into the GAS dial, the tanks onto NITRO, the blocks into the
 // info area). Digits are drawn as segment shapes (no font atlas).
 bool hudVariant=false;        // the Touch HUD setting (android_touch_race_hud, default on): T1 geometry
 touchhud::RaceInfo race{};    // this frame's race values (live_graphics copies them from the host export)
 float hbX=0,hbY=0,hbW=0,hbH=0;bool hbStrip=false; // the info block (fractions of the display), from place_race_hud()
 bool hud_on()const{return is_race()&&hudVariant&&enabled&&(race.valid&touchhud::kState)&&(race.state&touchhud::kInRace);}
 bool tach_native()const{return (race.valid&(touchhud::kKmh|touchhud::kRpm|touchhud::kGear))==(touchhud::kKmh|touchhud::kRpm|touchhud::kGear);}
 bool nitro_native()const{return (race.valid&touchhud::kNitroV)!=0;}
 // The rev dial's scale: the host's own maximum (CAM rpm_max), else 1.25 x the red line (at least 9000).
 float dial_max()const{if((race.valid&touchhud::kRpm)&&race.rpm_max>0.f)return race.rpm_max;const float red=race.rpm_red>0.f?race.rpm_red:7000.f;return std::max(red*1.25f,9000.f);}
 bool info_native()const{const unsigned m=touchhud::kPositionV|touchhud::kLapMs|touchhud::kTotalMs|touchhud::kRecordMs;return (race.valid&m)==m;}
 // The game picture's rectangle (the renderer presents the PSP picture at its own shape, centred).
 void picture_rect(ImVec2 sz,float& px0,float& py0,float& pw,float& ph)const{const float a=pictureAspect>0.f?pictureAspect:480.f/272.f;
  if(sz.x/sz.y>=a){ph=sz.y;pw=sz.y*a;px0=(sz.x-pw)*.5f;py0=0;}else{pw=sz.x;ph=sz.x/a;px0=0;py0=(sz.y-ph)*.5f;}}
 // This frame's plan for the renderer (LOOK): which groups of the game's HUD run to hide / move / keep.
 touchhud::Plan hud_plan(ImVec2 sz)const{
  touchhud::Plan p;if(!hud_on()||sz.x<=0||sz.y<=0)return p;p.active=1;
  float px0,py0,pw,ph;picture_rect(sz,px0,py0,pw,ph);const float kx=480.f/pw,ky=272.f/ph;
  auto PX=[&](float fx){return (fx*sz.x-px0)*kx;};auto PY=[&](float fy){return (fy*sz.y-py0)*ky;};
  touchhud::move_to(p,touchhud::kMap,.45f,475.f,6.f,1);           // the course map (with its dots): smaller, top right
  touchhud::move_to(p,touchhud::kSplit,.70f,8.f,80.f,0);           // the lap-split popup: left, above the steering
  {const auto& g=controls[2];const float cx=PX(g.x),cy=PY(g.y),r=g.r*sz.y*ky; // GAS
   if(tach_native())p.mode[touchhud::kTach]=touchhud::kHide;
   else{const auto& b=touchhud::kBoxes[touchhud::kTach];const float sc=2.f*r*1.20f/(b.y1-b.y0);p.mode[touchhud::kTach]=touchhud::kMove;p.scale[touchhud::kTach]=sc;
    p.dx[touchhud::kTach]=cx-.5f*(b.x0+b.x1)*sc;p.dy[touchhud::kTach]=cy-.5f*(b.y0+b.y1)*sc;}}
  {const auto& n=controls[8];const float cx=PX(n.x),cy=PY(n.y),rx=1.30f*n.r*sz.y*ky; // NITRO
   if(nitro_native())p.mode[touchhud::kNitro]=touchhud::kHide;
   else{const auto& b=touchhud::kBoxes[touchhud::kNitro];const float sc=1.6f*rx/(b.x1-b.x0);p.mode[touchhud::kNitro]=touchhud::kMove;p.scale[touchhud::kNitro]=sc;
    p.dx[touchhud::kNitro]=cx-.5f*(b.x0+b.x1)*sc;p.dy[touchhud::kNitro]=cy-.5f*(b.y0+b.y1)*sc;}}
  if(info_native()){p.mode[touchhud::kPosition]=p.mode[touchhud::kTimes]=p.mode[touchhud::kLapTime]=touchhud::kHide;}
  else{const float x0=PX(hbX),y0=PY(hbY); // the game's own position / times / lap-time art moved into the info area
   touchhud::move_to(p,touchhud::kPosition,.55f,x0,y0,0);touchhud::move_to(p,touchhud::kTimes,.55f,x0,y0+40.f,0);touchhud::move_to(p,touchhud::kLapTime,.55f,x0+70.f,y0+40.f,0);}
  return p;}
 // Per-control editor size limits (radii, fraction of screen height): pinch
 // resizes ONE control between its own limits; neighbours never scale.
 static constexpr float kMinR[kSlots]={.045f,.035f,.028f,.028f,.024f,.024f,.020f,.024f,.024f,.018f,.040f,.030f,.018f,.028f,.028f,.028f,.028f,.028f,.028f,.028f,.028f,.028f,.018f,.018f};
 static constexpr float kMaxR[kSlots]={.140f,.110f,.110f,.110f,.090f,.090f,.070f,.090f,.090f,.060f,.150f,.090f,.060f,.090f,.090f,.090f,.090f,.090f,.090f,.090f,.090f,.090f,.060f,.060f};
 // TOUCHRESIZE (1.6): the PSP profile (Tenkaichi Tag Team) gets raised editor maxima (kEditMaxR) so big phones/tablets can build large hit areas. The five shipped
 // GC/GBA profiles keep the 1.5 limits above exactly (the 1.5 diff test pins kMinR/kMaxR and the clamping of oddly-shifted saved strings). Minimums are never lowered.
 // Use lim_max()/clamp_lim() (profile-aware); clamp_r() is the 1.5 clamp.
 static constexpr float kEditMaxR[kSlots]={.220f,.170f,.170f,.170f,.140f,.140f,.110f,.140f,.140f,.095f,.240f,.140f,.095f,.140f,.140f,.140f,.140f,.140f,.140f,.140f,.140f,.140f,.095f,.095f};
 static constexpr float kRaceMaxR[kSlots]={.300f,.170f,.170f,.170f,.140f,.140f,.110f,.140f,.140f,.095f,.240f,.140f,.095f,.140f,.140f,.140f,.140f,.140f,.140f,.140f,.140f,.140f,.095f,.095f}; // racing: the steering slider's half-length may reach .30 (2.2 MENU: the last entry of each = the FF pill, as GFX)
 static float clamp_r(int i,float r){return std::clamp(r,kMinR[i],kMaxR[i]);}
 static constexpr float kStep=1.10f;       // +/- panel step: x1.10 / x(1/1.10) of the current radius (symmetric)
 static constexpr float kPinchGain=1.6f;   // pinch: radius = startR * (span/startSpan)^gain, so a comfortable finger spread covers min..max
 static constexpr float kSpanFloor=24.f;   // px: spans below this count as 24 so a tiny start span cannot make the ratio explode (ratio is exactly 1 at pinch start)
 float lim_max(int i)const{return is_race()?kRaceMaxR[i]:is_psp()?kEditMaxR[i]:kMaxR[i];}
 float clamp_lim(int i,float r)const{return std::clamp(r,kMinR[i],lim_max(i));}
 float pinch_radius(int i,float startR,float startSpan,float span)const{
  const float ratio=std::max(span,kSpanFloor)/std::max(startSpan,kSpanFloor);return clamp_lim(i,startR*std::pow(ratio,kPinchGain));}
 // Dragon Ball star count per round button (identity at a glance): A=4 (the
 // four-star ball), B=2, Z=5. X/Y/L/R/START are capsules, SELECT a scouter
 // lens; 0 = no stars. (X/Y entries kept for identity if shapes change.)
 static constexpr int kStars[kSlots]={0,0,4,2,3,1,5,0,0,0,0,4,0,0,0,0,0,0,0,0,0};
 int profile=0;bool is_gba()const{return profile==2||profile==3;}bool is_psp()const{return profile==kPspProfile;}
 bool gamecube()const{return profile==0||profile==1;}
 bool is_race()const{return profile==kRaceProfile;}bool psp_bits()const{return is_psp()||is_race();} // racing feeds the PSP pad too
 // The default PSP layout includes the controls used in Tag Team.
 // 16:9 / 20:9 / 4:3; "autoLayout" = no user layout loaded (fresh install / Reset): positions follow the display. A user's saved layout is plain fractions and is never touched.
 // Face buttons (Cross/Circle/Square/Triangle, slots 2/3/4/5): faceLock = move as one diamond (arm = faceK * button diameter); else each drags on its own.
 bool ps2Trigger=false;                 // 1.9 PLUMB: Super DBZ binds L2 (Dash) and R2 (Homing Attack H) by default (its own Controls screen): the two macro slots 13/14 become L2/R2
 bool pspTT=true;                       // Tag Team: DDS/TPT/UP/DN macros visible by default; other PSP games hide them
 bool faceLock=true;float faceK=1.22f;  // settings: android_touch_face_lock / android_touch_face_spacing (percent)
 bool autoLayout=false;ImVec2 lastSize{0,0};
 bool faceSavePending=false,layoutErasePending=false; // set by DONE; live_graphics persists the face keys / drops the layout key (still the default)
 static constexpr float kFaceKMin=.80f,kFaceKMax=1.60f,kFaceKDefault=1.22f,kFaceRDefault=.059f,kFaceRMin=.035f,kFaceRMax=.090f;
 static bool is_face(int i){return i>=2&&i<=5;}
 bool face_locked()const{return is_psp()&&faceLock&&face_grid();}
 int count()const{return is_race()?kCount+1:is_psp()?kMaxControls:kCount;} // controls in play: 13 shared, +9 PSP macro buttons; racing +1 (SHIFT UP)
 // ---- 2.2 TOUCH: the game's own layout (touch_layouts.hpp), only for ids with a row in kGameLayouts. For every other id gameLay stays null and
 // each function below takes the branch it took before (dpadK holds the shared D-pad numbers, repressSec 0, face_grid() true).
 const touchlayout::GameLayouts* gameLay=nullptr;int layVariant=0,pendingVariant=-1; // pendingVariant: the editor's LAYOUT pill asked for this one (live_graphics persists it)
 const touchlayout::Layout* lay()const{return gameLay&&is_psp()&&layVariant>=0&&layVariant<gameLay->count?gameLay->variants[layVariant]:nullptr;} // the layouts are made for the fighter profile's slots (a QA profile override drops them)
 bool has_variants()const{return lay()&&gameLay->count>1;}
 int clamp_variant(int v)const{return gameLay?std::clamp(v,0,gameLay->count-1):0;}
 const char* layout_key_tag()const{const auto* l=lay();return l?l->key:nullptr;} // the saved-layout key tag: touch_layout_<tag>_<id6>
 bool face_grid()const{const auto* l=lay();return !l||l->faceGrid;}            // false: the layout places the face buttons itself (no locked diamond)
 std::array<signed char,kSlots> layRow{};                                       // the layout row of each slot (-1: none), set by apply_layout()
 float dpadK[4]={.28f,.22f,.16f,.40f};                                          // D-pad engage, release, diagonal assist floor, diagonal assist ratio
 float dpadDiag=0.f;                                                            // cardinal bias: a diagonal needs minor >= dpadDiag x major (0: off, the shared pad)
 float repressSec=0.f;std::array<double,kSlots> repressUntil{};                 // a second finger on a held button: released until repressUntil, then pressed again
 // Identity bits per slot. Non-PSP profiles are unchanged; PSP face buttons use plain round bits (no X/Y capsule hit shape).
 static constexpr unsigned kBaseBit[kCount]={0,0,0x100,0x200,0x400,0x800,0x10,0x40,0x20,0x1000,0,0,kSelectBit};
 static constexpr unsigned kPspFaceBit[4]={0x20000u,0x40000u,0x80000u,0x100000u}; // Cross, Circle, Square, Triangle
 static constexpr unsigned kPspSelectBit=0x400000u; // PSP game Select from the SELECT control (publish_psp); one of the input_map.hpp targets
 const char* profile_name()const{if(gamecube())return "GameCube";if(const auto* l=lay())return l->name;return (is_psp()&&!pspTT)?(ps2Game?"PS2 fighter":"PSP fighter"):kProfileNames[profile];} // 2.2: the PS2 games' own console name (MENU's stale-reference list)
 void apply_defaults(){for(int i=0;i<kCount;i++)controls[i].bit=(psp_bits()&&i>=2&&i<=5)?kPspFaceBit[i-2]:kBaseBit[i];for(int i=0;i<count();i++){controls[i].x=kDefaults[profile][i].x;controls[i].y=kDefaults[profile][i].y;controls[i].r=kDefaults[profile][i].r;controls[i].visible=kDefaults[profile][i].vis;}controls[kBall].visible=true;
  controls[kGfx].x=.125f;controls[kGfx].y=.08f;controls[kGfx].r=.026f;controls[kGfx].visible=true;
  controls[kFF].x=.125f;controls[kFF].y=.146f;controls[kFF].r=.026f;controls[kFF].visible=true; // 2.2 MENU: under GFX (GameCube / GBA); the PSP, PS2 and racing places below
  if(gamecube()){controls[kCStick].visible=true;autoLayout=true;lastSize={0,0};place_gamecube({1920.f,1080.f});}
  if(is_psp()){faceLock=true;faceK=kFaceKDefault;autoLayout=true;lastSize={0,0};
   if(!pspTT)for(int i:{13,14,19,20})controls[i].visible=false; // DDS TPT UP DN are Tag Team actions
   if(ps2Trigger)for(int i:{13,14})controls[i].visible=true;
   place_default({2000.f,891.f});}
  if(is_race()){controls[kStick].bit=kSteerBit;autoLayout=true;lastSize={0,0};lastAspect=0.f;place_race({1920.f,1080.f});}
  if(lay())apply_layout();else{dpadK[0]=.28f;dpadK[1]=.22f;dpadK[2]=.16f;dpadK[3]=.40f;dpadDiag=0.f;repressSec=0.f;}} // 2.2 TOUCH: the game's own layout last
 // 2.2 TOUCH: the game's layout (touch_layouts.hpp): only its rows show, plus the menu button and GFX in their shared places; its sizes, labels and feel.
 // Positions follow the display (place_layout) until the player saves his own (then they are his fractions, as for every game).
 void apply_layout(){
  const auto& L=*lay();layRow.fill(-1);
  for(int i=0;i<kSlots;i++)if(i!=kBall&&i!=kGfx&&i!=kFF){controls[i].visible=false;controls[i].name="";}
  for(int k=0;k<L.count;k++){const auto& s=L.slots[k];if(s.slot<0||s.slot>=kSlots||s.slot==kBall||s.slot==kGfx||s.slot==kFF)continue;layRow[size_t(s.slot)]=(signed char)k;
   auto& c=controls[s.slot];c.r=s.r;c.visible=true;c.name=(s.label&&s.label[0])?s.label:(s.caption?s.caption:"");}
  for(int i=0;i<4;i++)dpadK[i]=L.dpad[i];dpadDiag=L.dpad[4];
  repressSec=L.repressSec;repressUntil.fill(0.);autoLayout=true;lastSize={0,0};place_layout({2000.f,891.f});}
 // Places from the display: x in display heights from the row's edge, y and r fractions of the height; a row with a bar place uses it when the game
 // picture (the layout's shape, centred) leaves side bars at least barMin display heights wide (phones). Menu button and GFX: the shared places.
 void place_layout(ImVec2 s){
  if(s.x<=0||s.y<=0)return;const auto& L=*lay();const float hx=s.y/s.x;
  const float pw=std::min(s.x,s.y*L.pictureAspect),bar=(s.x-pw)*.5f/s.y;
  auto X=[&](touchlayout::Anchor a,float x){return a==touchlayout::kLeft?x*hx:a==touchlayout::kRight?1.f-x*hx:.5f+x*hx;};
  for(int k=0;k<L.count;k++){const auto& r=L.slots[k];if(r.slot<0||r.slot>=kSlots||r.slot==kBall||r.slot==kGfx||r.slot==kFF)continue;auto& c=controls[r.slot];
   const bool b=r.barAnchor!=touchlayout::kNone&&bar>=L.barMin;c.x=b?X(r.barAnchor,r.bx):X(r.anchor,r.x);c.y=b?r.by:r.y;c.r=r.r;}
  controls[kBall].x=.112f*hx;controls[kBall].y=.079f;controls[kBall].r=.045f;controls[kGfx].x=.215f*hx;controls[kGfx].y=.079f;controls[kGfx].r=.026f;
  controls[kFF].x=.112f*hx;controls[kFF].y=.168f;controls[kFF].r=.026f;} // 2.2 MENU: under the menu button (under GFX it would touch Infinite World's L2 and BT3's LOCK)
 // The editor's LAYOUT pill and live_graphics (setting android_touch_layout) switch between a game's layouts; each keeps its own saved layout.
 void set_layout_variant(int v){if(!gameLay)return;v=clamp_variant(v);if(v==layVariant)return;layVariant=v;selected=-1;gesture.active=false;panel=Panel{};fpanel=FPanel{};
  apply_defaults();reset_send();clear();}
 // The PSP default layout. Units: H = display height; x offsets are multiples of H from the left/right edge, y a fraction of H. Left column (L, D-pad, UP, DN) shares one
 // vertical line, R mirrors L, SELECT/START mirror about the centre, the face diamond is exactly symmetric, TPT/DDS sit on its Square/Circle columns.
 void place_default(ImVec2 s){
  if(s.x<=0||s.y<=0)return;const float hx=s.y/s.x;
  auto left=[&](int i,float m,float y,float r){controls[i].x=m*hx;controls[i].y=y;controls[i].r=r;};
  auto right=[&](int i,float m,float y,float r){controls[i].x=1.f-m*hx;controls[i].y=y;controls[i].r=r;};
  controls[kCStick].x=.5f;controls[kCStick].y=.31f;controls[kCStick].r=.055f; // optional right stick (hidden): centre top
  left(kStick,.45f,.73f,.107f);left(7,.26f,.328f,.054f);right(8,.26f,.328f,.054f);
  left(kDPad,.26f,.50f,.073f);left(kBall,.112f,.079f,.045f);left(kGfx,.215f,.079f,.026f);left(kFF,.112f,.168f,.026f); // 2.2 MENU: FF under the menu button, as the game layouts
  controls[9].x=.5f+.146f*hx;controls[9].y=.909f;controls[9].r=.034f;controls[kSelect].x=.5f-.146f*hx;controls[kSelect].y=.909f;controls[kSelect].r=.034f;
  {const float arm0=kFaceKDefault*2.f*kFaceRDefault;right(13,.32f-arm0,.468f,.042f);right(14,.32f+arm0,.468f,.042f);} // DDS on the Circle column, TPT on the Square column (default spacing)
  left(19,.26f,.655f,.042f);left(20,.26f,.81f,.042f);
  { // the five macro buttons hidden by default (UAB QUP QDN TNT FUS) wait in the free centre zone (two columns of 0.12H, three rows) so showing them never collides
   const float cx=.5f; auto mid=[&](int i,float dx,float y){controls[i].x=cx+dx*hx;controls[i].y=y;controls[i].r=.040f;};
   mid(15,-.06f,.46f);mid(16,.06f,.46f);mid(17,-.06f,.57f);mid(18,.06f,.57f);mid(21,0.f,.68f);}
  face_place(1.f-.32f*hx,.65f,kFaceRDefault,faceK,s);
 }
 // Face diamond about (fx,fy) (fractions): Triangle up, Cross down, Square left, Circle right; arm = k * diameter, equal in pixels both ways.
 void face_place(float fx,float fy,float r,float k,ImVec2 s){
  if(s.x<=0||s.y<=0)return;
  const float arm=k*2.f*r,ax=arm*s.y/s.x,mx=r*s.y/s.x;
  fx=std::clamp(fx,ax+mx,std::max(ax+mx,1.f-ax-mx));fy=std::clamp(fy,arm+r,std::max(arm+r,1.f-arm-r));
  controls[2].x=fx;controls[2].y=fy+arm;controls[3].x=fx+ax;controls[3].y=fy;controls[4].x=fx-ax;controls[4].y=fy;controls[5].x=fx;controls[5].y=fy-arm;
  for(int i=2;i<=5;i++)controls[i].r=r;
 }
 void face_centre(float& fx,float& fy,float& fr)const{fx=fy=fr=0;for(int i=2;i<=5;i++){fx+=controls[i].x;fy+=controls[i].y;fr+=controls[i].r;}fx*=.25f;fy*=.25f;fr*=.25f;}
 // Re-grid the four buttons about their centroid (toggle to Locked, spacing/size change).
 void face_regrid(ImVec2 s,float r=-1.f){float fx,fy,fr;face_centre(fx,fy,fr);face_place(fx,fy,r>0?r:fr,faceK,s);}
 // Dimensions stay within thumb reach on phones and on 4:3 handhelds.
 // Keep the center clear. The right column steps around a phone camera.
 void place_gamecube(ImVec2 size){
  const float w=size.x,h=size.y;
  const float unit=std::min(h,w/1.45f);
  const float inset=w>=1.9f*h ? .060f*unit : 0.f;
  auto put=[&](int id,float x,float y,float radius){
   auto& c=controls[id]; c.x=x/w; c.y=y/h; c.r=radius*unit/h;
  };
  auto left=[&](int id,float x,float y,float radius){put(id,x*unit+inset,h-y*unit,radius);};
  auto right=[&](int id,float x,float y,float radius){put(id,w-x*unit-inset,h-y*unit,radius);};
  left(kStick,.168f,.377f,.113f);
  left(kDPad,.133f,.137f,.079f);
  left(7,.144f,.591f,.058f);
  right(kCStick,.525f,.147f,.080f);
  right(2,.250f,.294f,.076f);
  right(3,.356f,.174f,.051f);
  right(4,.103f,.334f,.053f);
  right(5,.282f,.443f,.054f);
  right(6,.344f,.581f,.044f);
  right(8,.168f,.581f,.058f);
  put(9,w*.5f,h-.078f*unit,.037f);
  put(kSelect,w*.5f,h-.176f*unit,.033f);
  put(kBall,.104f*unit,.091f*unit,.047f);
  put(kGfx,.104f*unit,.192f*unit,.031f);
  put(kFF,.104f*unit,.271f*unit,.031f);
 }
 void layout_for(ImVec2 s){
  if((!psp_bits()&&!gamecube())||!autoLayout||s.x<=0||s.y<=0||(s.x==lastSize.x&&s.y==lastSize.y&&(!is_race()||lastAspect==pictureAspect)))return;
  lastSize=s;if(gamecube())place_gamecube(s);else if(is_race()){lastAspect=pictureAspect;place_race(s);}else if(lay())place_layout(s);else place_default(s);
 }
 // ---- 2.0 TOUCH racing layout: from the display size and the game picture's shape, around the game's HUD (kRaceHud). Units: u = display height/1000.
 // A screen with a bottom letterbox bar (the RG Slide) carries the steering, NITRO, BRAKE and GAS in the bar; a full 16:9 screen (the RP5) puts GAS and
 // BRAKE in the free column right of the car's roof, above the rev counter (the car's tail and the rev counter leave no room for a thumb-size GAS at the
 // bottom right), NITRO in the gap between the course map and the rev counter. Menu button and GFX: today's place when a top bar holds them, else the
 // sky gap right of POSITION. The menu set (D-pad, BACK, SELECT) sits in the top bar or above the steering zone.
 void place_race(ImVec2 sz){if(hudVariant)place_race_hud(sz);else place_race_a(sz);}
 // T1 (touch HUD on): the game's HUD is replaced, so the controls take the thumb places: GAS = the rev dial at the bottom-right corner, BRAKE left of
 // it, NITRO (three tank lights) above, menu button / GFX / VIEW / PAUSE in the top row (top bar on a letterboxed screen), the info block under them
 // (one strip in the top bar on a letterboxed screen), the steering as approved, the menu set above the steering.
 void place_race_hud(ImVec2 sz){
  if(sz.x<=0||sz.y<=0)return;
  const float W=sz.x,H=sz.y,u=H/1000.f;float pw,ph,px0,py0;picture_rect(sz,px0,py0,pw,ph);
  const float barT=py0,barB=H-(py0+ph);const bool bar=barB>=80.f*u;
  auto X=[&](float f){return px0+f*pw;};auto Y=[&](float f){return py0+f*ph;};
  auto put=[&](int i,float x,float y,float r){controls[i].x=x/W;controls[i].y=y/H;controls[i].r=r/H;};
  const float gr=105.f*u,gx=W-px0-30.f*u-1.33f*gr,gy=bar?H-1.33f*gr-8.f*u:H-30.f*u-1.33f*gr;put(2,gx,gy,gr);
  const float br=80.f*u,bx=gx-1.33f*gr-br-34.f*u,by=gy+.45f*gr;put(4,bx,by,br);
  const float nr=80.f*u;put(8,gx-.55f*gr,gy-1.33f*gr-.78f*nr-30.f*u,nr);
  put(13,bx+48.f*u,by-br-56.f*u,40.f*u);put(3,bx-48.f*u,by-br-56.f*u,40.f*u);
  const float sl=bar?200.f*u:250.f*u,sy=bar?H-barB*.5f:Y(1.f)-150.f*u;put(kStick,px0+40.f*u+sl,sy,sl);
  const float rb=.045f*H,gh=.026f*H,ty=bar?barT*.5f:.079f*H;put(kBall,.112f*H,ty,rb);put(kGfx,.215f*H,ty,gh);
  const float vr=50.f*u,pr=34.f*u;
  if(bar){put(7,X(.80f),barT*.5f,vr);put(9,X(.91f),barT*.5f,pr);hbStrip=true;hbX=X(.25f)/W;hbW=(X(.73f)-X(.25f))/W;const float hh=std::min(78.f*u,.72f*barT);hbH=hh/H;hbY=(barT*.5f-hh*.5f)/H;}
  else{const float vx=.215f*H+1.75f*gh+24.f*u+1.30f*vr;put(7,vx,ty,vr);put(9,vx+1.30f*vr+20.f*u+1.75f*pr,ty,pr);
   hbStrip=false;hbX=(px0+24.f*u)/W;hbY=(ty+rb+26.f*u)/H;hbW=430.f*u/W;hbH=(3.f*74.f*u+2.f*14.f*u)/H;}
  // 2.2 MENU: FF (menus only): letterboxed, in the bottom bar between the steering and BRAKE (the top bar is full); else the top row after PAUSE
  if(bar)put(kFF,.5f*((px0+40.f*u+2.f*sl)+(bx-br)),sy,gh);else put(kFF,.215f*H+1.75f*gh+24.f*u+2.f*1.30f*vr+20.f*u+2.f*1.75f*pr+20.f*u+1.75f*gh,ty,gh);
  const float dr=62.f*u,stop=sy-sl*kSteerAspect-34.f*u,dtop=bar?py0+30.f*u:hbY*H+hbH*H+30.f*u,cy=std::max(dtop+dr,stop-dr-20.f*u),x0=px0+40.f*u+dr;
  put(kDPad,x0,cy,dr);put(5,x0+dr+20.f*u+40.f*u,cy,40.f*u);put(kSelect,x0+dr+20.f*u+80.f*u+20.f*u+1.75f*22.f*u,cy,22.f*u);
 }
 void place_race_a(ImVec2 sz){
  if(sz.x<=0||sz.y<=0)return;
  const float W=sz.x,H=sz.y,u=H/1000.f,a=pictureAspect>0.f?pictureAspect:480.f/272.f;
  float pw,ph,px0,py0;if(W/H>=a){ph=H;pw=H*a;px0=(W-pw)*.5f;py0=0;}else{pw=W;ph=W/a;px0=0;py0=(H-ph)*.5f;}
  const float barT=py0,barB=H-(py0+ph);const auto& h=kRaceHud;
  auto X=[&](float f){return px0+f*pw;};auto Y=[&](float f){return py0+f*ph;};
  auto put=[&](int i,float x,float y,float r){controls[i].x=x/W;controls[i].y=y/H;controls[i].r=r/H;};
  const bool bar=barB>=80.f*u;
  float gr,gx,gy,br,bx,by,nr=50.f*u,nx,ny;
  if(bar){gr=100.f*u;gx=X(h.tachX0)-16.f*u-gr;gy=H-gr-12.f*u;br=72.f*u;const float d=gr+br+20.f*u;bx=gx-d;by=gy+gr-br-6.f*u;nx=bx-br-1.30f*nr-22.f*u;ny=by;}
  else{gr=90.f*u;gx=X(h.tachChaseX0)-100.f*u;gy=Y(h.tachY0)-12.f*u;br=65.f*u;const float d=gr+br+20.f*u;bx=gx-.80f*d;by=gy-.60f*d;nx=X(h.tachChaseX0)+65.f*u;ny=Y(h.mapY1)+100.f*u;}
  put(2,gx,gy,gr);put(4,bx,by,br);put(8,nx,ny,nr);
  if(bar){put(13,gx,gy-gr-56.f*u,40.f*u);put(3,gx-96.f*u,gy-gr-56.f*u,40.f*u);} // SHIFT UP / DOWN above GAS (off by default)
  else{const float shy=by-br-56.f*u;put(3,bx,shy,40.f*u);put(13,bx+96.f*u,shy,40.f*u);} // 2.0 FIN: on a full 16:9 screen BRAKE sits up-left of GAS, so the pair is a row above BRAKE (at gx-96u SHIFT DOWN lay half under BRAKE: seen on the RP5, gate row O)
  float sl=250.f*u,sy;
  if(bar){const float lim=std::min(nx-1.30f*nr,bx-br)-34.f*u;sl=std::min(sl,(lim-px0-40.f*u)*.5f);sy=H-barB*.5f;}else sy=Y(1.f)-150.f*u;
  put(kStick,px0+40.f*u+sl,sy,sl);
  const float rb=.045f*H,gh=.026f*H;
  if(barT>=2.f*rb+6.f*u){put(kBall,.112f*H,.079f*H,rb);put(kGfx,.215f*H,.079f*H,gh);}
  else{const float bxm=X(.5f*(h.posX1+h.mirrorX0));put(kBall,bxm,py0+8.f*u+rb,rb);put(kGfx,bxm,py0+8.f*u+2.f*rb+12.f*u+gh,gh);}
  const float vr=50.f*u,pr=34.f*u;
  if(barT>=2.f*.78f*vr+10.f*u){put(7,X(.50f),barT*.5f,vr);put(9,X(.62f),barT*.5f,pr);}
  else{const float cx=X(.5f*(h.mirrorX1+h.mapX0)),vy=Y(.24f);put(7,cx,vy,vr);put(9,cx,vy+.78f*vr+pr+18.f*u,pr);}
  // 2.2 MENU: FF (menus only): after PAUSE in the top bar, else under GFX in the sky gap
  if(barT>=2.f*.78f*vr+10.f*u)put(kFF,X(.62f)+1.75f*pr+20.f*u+1.75f*gh,barT*.5f,gh);
  else put(kFF,X(.5f*(h.posX1+h.mirrorX0)),py0+8.f*u+2.f*rb+12.f*u+2.f*gh+12.f*u+gh,gh);
  if(barT>=2.f*.045f*H+6.f*u){const float dr=48.f*u,cy=barT*.5f,x0=.215f*H+1.75f*gh+20.f*u+dr;put(kDPad,x0,cy,dr);put(5,x0+dr+12.f*u+30.f*u,cy,30.f*u);put(kSelect,x0+dr+12.f*u+60.f*u+14.f*u+1.75f*20.f*u,cy,20.f*u);}
  else{const float dr=62.f*u,top=Y(h.nitroY1),bot=sy-sl*kSteerAspect-34.f*u,cy=.5f*(top+bot),x0=px0+40.f*u+dr;put(kDPad,x0,cy,dr);put(5,x0+dr+20.f*u+40.f*u,cy,40.f*u);put(kSelect,x0+dr+20.f*u+80.f*u+20.f*u+1.75f*22.f*u,cy,22.f*u);}
 }
 // Racing: the steering zone = everything left of the slider's right end (+40u, at most 45 % of the width) from 200u above the slider down.
 bool in_steer_zone(float x,float y,ImVec2 s)const{
  if(s.x<=0||s.y<=0)return false;const auto& c=controls[kStick];const float u=1.f/1000.f;
  const float right=std::min(.45f,c.x+c.r*s.y/s.x+40.f*u*s.y/s.x),top=c.y-c.r*kSteerAspect-.20f;
  return x>=0.f&&x<=right&&y>=top&&y<=1.f;}
 void set_profile_for_game(const char* id){
  profile=0;
  if(id&&id[0]){if(!std::strncmp(id,"GZE",3))profile=1;else if(!std::strncmp(id,"AZJ",3))profile=2;else if(!std::strncmp(id,"BDB",3))profile=3;else if(input::game_flags(id)&input::kGameRaceTouch)profile=kRaceProfile;else if((input::game_flags(id)&input::kGamePspTouch)||input::system_of(id)==input::System::PSP)profile=kPspProfile;} // Touch profile for PSP fighters. The positions are user-configurable.
  pspTT=!id||!std::strncmp(id,"ULUS10537",9)||!is_psp(); // PSP games other than Tag Team (Shin Budokai, Another Road) hide the Tag Team macro buttons
  for(int i=0;i<kSlots;i++)controls[i].name=(is_race()&&kRaceNames[i])?kRaceNames[i]:kBaseNames[i]; // racing labels its slots (Controls page, editor)
  ps2Trigger=(id&&!std::strncmp(id,"SLUS21442",9))||(input::game_flags(id)&input::kGamePs2Triggers)!=0;   /* 2.1 GS: a later game is a table flag (input_map.hpp kGamePs2Triggers: Budokai Tenkaichi 3); Super DBZ's own test is left as it was (pinned by the release gate) */if(!is_race()){controls[13].name=ps2Trigger?"L2":"DDS";controls[14].name=ps2Trigger?"R2":"TPT";}
  gameLay=touchlayout::for_game(id);layVariant=0;pendingVariant=-1; // 2.2 TOUCH: the game's own layouts (exact id; only on the PSP / PS2 fighter profile, see lay())
  ps2Game=(input::game_flags(id)&input::kGamePs2)!=0;
  if(ps2Game&&!gameLay&&!is_race()){controls[7].name="L1";controls[8].name="R1";} // 2.2 TOUCH parity pass: a PS2 pad's shoulders are L1 / R1 (Super DBZ showed the PSP's "L" / "R" next to "L2" / "R2")
  apply_defaults();reset_send();clear();   // 2.0 GS B0: table, not the "SLUS" prefix
 }
 AndroidTouch(){reset_send();}
 bool enabled=true;float opacity=.65f;unsigned buttons=0;int sx=0,sy=0,cx=0,cy=0;float scroll=0,touchx=0,touchy=0;bool cancelClick=false;
 bool floatStick=false;     // optional press-in-place main stick + D-pad recentring (settings: android_touch_float); off by default: the controls stay where they are drawn
 bool gbaStick=false;       // GBA: show the main stick, mapped to the D-pad (settings: android_touch_gba_stick)
 // 1.9 INPUT: send[i] = the game input an on-screen button produces (defaults = the button's identity bit; set from the per-game touch map on the Controls page).
 // SELECT is the game's Select on GBA, PSP and PS2 (send 0 on GameCube: tap = graphics, as before). The GFX button is always the graphics switch and sends nothing.
 std::array<unsigned,kSlots> send{};std::array<const char*,kSlots> sendLabel{};
 bool ps2Game=false;
 void reset_send(){for(int i=0;i<kSlots;i++){send[i]=(i==kGfx||i==kFF)?0u:controls[i].bit;sendLabel[i]=nullptr;}send[kSelect]=(is_gba()||ps2Game)?kPulseBit:psp_bits()?kPspSelectBit:0u;
  if(is_race())send[13]=kPspFaceBit[3]; // racing: SHIFT UP (slot 13) is the game's Triangle (TYPE A)
  if(const auto* l=lay())for(int k=0;k<l->count;k++){const auto& s=l->slots[k];if(s.slot>=0&&s.slot<kSlots&&s.slot!=kGfx&&s.slot!=kFF&&s.send)send[s.slot]=s.send;}} // 2.2 TOUCH: the layout's sends (UN5: GUARD = L2, SUB = R2, AWAKEN = R3)
 void map_send(int i,unsigned bits,const char* label){if(i<0||i>=kSlots||i==kGfx||i==kFF||i==kStick||i==kCStick||i==kDPad||i==kBall)return;send[i]=bits;sendLabel[i]=label;}
 bool select_for_game()const{return send[kSelect]!=0;}
 // Effective visibility: the GBA stick toggle shows the main stick on GBA
 // profiles even though the profile/layout hides it. Turn the toggle off to
 // hide it again; the layout's own flag is left untouched.
 bool stick_shown()const{return controls[kStick].visible||(is_gba()&&gbaStick);}
 bool pspRightStick=false;  // PSP: show the right stick; its directions fire the psp::kRightStickMacro macros (settings: android_touch_psp_rstick)
 bool cstick_shown()const{return controls[kCStick].visible||(is_psp()&&pspRightStick);}
 bool shown(int i)const{if(is_race())return race_shown(i);return i==kStick?stick_shown():i==kCStick?cstick_shown():controls[i].visible;}
 bool race_vis(int i)const{return controls[i].visible||(raceShift&&(i==3||i==13));}
 bool race_shown(int i)const{
  if(!race_vis(i))return false;
  if(edit||driving<0||i<0||i>=32)return true;
  // The touch HUD is visible from the local race countdown. The GO counter
  // can still be stopped while the HUD is already on screen.
  const unsigned bit=1u<<i;
  const bool race_controls=driving||hud_on();
  return race_controls?!(kMenuOnly&bit):!(kRaceOnly&bit);
 }
 // Analog -> 8-way D-pad for the GBA stick (nx right+, ny up+, each -1..1
 // after the stick deadzone/gain curve): 0.35 axis gate (the deadzone),
 // diagonal when the minor axis passes 0.20 and 45% of the major axis.
 static unsigned stick_to_dpad_bits(float nx,float ny){
  const float ax=std::abs(nx),ay=std::abs(ny);
  bool h=ax>.35f,v=ay>.35f;
  if(!h&&!v)return 0;
  if(h!=v){const float mn=h?ay:ax,mj=h?ax:ay;if(mn>.20f&&mn>.45f*mj){h=v=true;}}
  unsigned b=0;if(h)b|=nx<0?1u:2u;if(v)b|=ny<0?4u:8u;return b;
 }
 struct DownNote{float x=0,y=0;int target=-9;bool fresh=false;};
 Action pendingAction=Action::None;
 Action consume_action(){Action a=pendingAction;pendingAction=Action::None;return a;}
 DownNote downNote; // TOUCH 2.0 proof aid: the last finger-down (display fractions) and the control it claimed; logged by live_graphics only with the input log on
 double clockEvent=-1,clockImGui=0; // unified clock: SDL finger timestamps reconciled with ImGui time
 void note_time(const SDL_TouchFingerEvent& e){if(e.timestamp){clockEvent=double(e.timestamp)*1e-9;clockImGui=ImGui::GetTime();}}
 double now()const{const double t=ImGui::GetTime();return clockEvent>=0?clockEvent+(t-clockImGui):t;}
 double pulseUntil=-1;
 bool gfxEnabled=true; // the GFX button follows the Touch controls setting only, so handhelds with a built-in pad (touch hidden while it is connected) still have it, like the Dragon Ball menu button
 void configure(bool requested,bool hideWithGamepad,bool gamepadConnected){
  gfxEnabled=requested;
  const bool next=requested&&!(hideWithGamepad&&gamepadConnected);
  if(enabled!=next){clear();enabled=next;}
 }
 void clear(){for(auto& f:fingers)f.used=false;gesture.active=false;buttons=0;sx=sy=cx=cy=0;scroll=0;pulseUntil=-1;if(psp_bits())pspin.clear_source(0);}
 static ImVec2 shape(const Control& c){
  if(c.bit==kSteerBit)return {1.f,kSteerAspect}; // racing steering slider
  if(c.bit==0x400)return {.78f,1.30f};
  if(c.bit==0x800||c.bit==0x40||c.bit==0x20)return {1.30f,.78f};
  if(c.bit==0x1000||c.bit==kSelectBit||c.bit==kGfxBit||c.bit==kFFBit)return {1.75f,1.f};
  return {1.f,1.f};
 }
 static float norm_dist(const Control& c,float x,float y,ImVec2 size){
  auto a=shape(c);float r=c.r*size.y;const float slop=c.bit?1.12f:1.f;
  float dx=(x-c.x)*size.x/(r*a.x*slop),dy=(y-c.y)*size.y/(r*a.y*slop);
  if(c.bit==0x1000||c.bit==kSelectBit||c.bit==kGfxBit||c.bit==kFFBit||c.bit==0x40||c.bit==0x20||c.bit==0x400||c.bit==0x800||c.bit==kSteerBit)return std::max(std::abs(dx),std::abs(dy));
  return std::sqrt(dx*dx+dy*dy);
 }
 static bool hit(const Control& c,float x,float y,ImVec2 size){
  if(size.x<=0||size.y<=0)return false;
  return norm_dist(c,x,y,size)<1.f;
 }
 bool owned(int i)const{for(const auto& f:fingers)if(f.used&&f.target==i)return true;return false;}
 // The control arbiter: one decision per new pointer. The menu button first (menu
 // access even with pads hidden), then SELECT, face/shoulder buttons (nearest
 // wins so overlapping user layouts behave), D-pad (multi-: two thumbs
 // make a diagonal), sticks (single-owner), finally the floating stick claim.
 int claim(float x,float y,ImVec2 size,bool& floating){
  floating=false;
  if(hit(controls[kBall],x,y,size))return kBall;
  if(gfxEnabled&&controls[kGfx].visible&&!owned(kGfx)&&hit(controls[kGfx],x,y,size))return kGfx;
  if(ff_live()&&shown(kFF)&&!owned(kFF)&&hit(controls[kFF],x,y,size))return kFF; // 2.2 MENU: fast-forward (racing: menus only)
  if(!enabled)return -1;
  const bool race=is_race(); // racing: what is drawn (mode + visibility) is what can be pressed
  if((race?shown(kSelect):controls[kSelect].visible)&&!owned(kSelect)&&hit(controls[kSelect],x,y,size))return kSelect;
  int best=-1;float bd=1.f;
  for(int i=2;i<count();i++)if((i<10||i>=kCount)&&(race?shown(i):controls[i].visible)){float d=norm_dist(controls[i],x,y,size);if(d<bd){bd=d;best=i;}}
  if(best>=0)return best;
  if((race?shown(kDPad):controls[kDPad].visible)&&norm_dist(controls[kDPad],x,y,size)<1.2f)return kDPad;
  if(race){if(shown(kStick)&&!owned(kStick)&&in_steer_zone(x,y,size)){floating=true;return kStick;}return -1;}
  for(int i=0;i<2;i++)if(shown(i)&&!owned(i)&&hit(controls[i],x,y,size))return i;
  if(floatStick&&stick_shown()&&!owned(kStick)&&x<.48f&&y>.25f){floating=true;return kStick;}
  return -1;
 }
 bool event(const SDL_TouchFingerEvent& e,bool menu){
  note_time(e);
  if(edit&&!menu){edit_event(e);return false;}
  const ImVec2 size=ImGui::GetIO().DisplaySize;lastSizeHint=size;layout_for(size);Finger* f=nullptr;for(auto& p:fingers)if(p.used&&p.id==e.fingerID){f=&p;break;}
  if(e.type==SDL_EVENT_FINGER_DOWN){
   if(!f)for(auto& p:fingers)if(!p.used){f=&p;break;}
   if(!f)return false; // all slots busy: this pointer stays untracked, its UP is a no-op
   *f={};f->used=true;f->id=e.fingerID;f->x=f->startx=e.x;f->y=f->starty=f->lasty=e.y;f->down=now();
   if(menu){if(hit(controls[kBall],e.x,e.y,size))f->target=kBall;}
   else{bool fl=false;f->target=claim(e.x,e.y,size,fl);f->floating=fl;
    if(f->target==kStick||f->target==kCStick){const auto& c=controls[f->target];
     const bool anchorHere=(f->target==kStick&&(floatStick||is_race())); // racing: steering is measured from where the thumb landed
     f->ax=anchorHere?e.x:c.x;f->ay=anchorHere?e.y:c.y;}
    else if(f->target==kDPad){const auto& c=controls[kDPad]; // press-in-place recentring: a centre plant becomes the pad centre; pressing an arm directly keeps the fixed centre
     bool recentre=false;
     if(floatStick&&size.x>0&&size.y>0&&c.r>0){const float ndx=(e.x-c.x)*size.x/(c.r*size.y),ndy=(e.y-c.y)/c.r;recentre=std::sqrt(ndx*ndx+ndy*ndy)<=.45f;}
     f->floating=recentre;f->ax=recentre?e.x:c.x;f->ay=recentre?e.y:c.y;f->dbits=0;}
    else if(repressSec>0.f&&f->target>=2&&f->target<count()&&f->target!=kDPad&&f->target!=kBall&&f->target!=kSelect) // 2.2 TOUCH: a second finger on a button already held = a new press
     for(const auto& o:fingers)if(&o!=f&&o.used&&o.target==f->target){repressUntil[size_t(f->target)]=now()+repressSec;break;}}
   downNote={e.x,e.y,f->target,true};
  }
  if(!f)return false;
  f->x=e.x;f->y=e.y;
  if(f->target==kBall){float dx=(e.x-f->startx)*size.x,dy=(e.y-f->starty)*size.y,limit=controls[kBall].r*size.y*.55f;if(dx*dx+dy*dy>limit*limit)f->drag=true;}
  if((f->target==kSelect||f->target==kGfx||f->target==kFF)&&size.x>0&&norm_dist(controls[f->target],e.x,e.y,size)>1.6f)f->drag=true; // slid away: not a SELECT / GFX / FF press
  if(menu&&f->target!=kBall&&e.type==SDL_EVENT_FINGER_MOTION){float dx=(e.x-f->startx)*size.x,dy=(e.y-f->starty)*size.y;if(std::abs(dy)>14&&std::abs(dy)>std::abs(dx))f->drag=true;if(f->drag){scroll+=(e.y-f->lasty)*size.y;touchx=e.x*size.x;touchy=e.y*size.y;cancelClick=true;}}
  f->lasty=e.y;
  if(e.type==SDL_EVENT_FINGER_UP||e.type==SDL_EVENT_FINGER_CANCELED){
   const bool up=e.type==SDL_EVENT_FINGER_UP;
   bool toggle=up&&f->target==kBall&&!f->drag&&hit(controls[kBall],e.x,e.y,size);
   if(up&&f->target==kGfx&&!f->drag&&hit(controls[kGfx],e.x,e.y,size))pendingAction=Action::Graphics;
   if(up&&f->target==kSelect&&!f->drag&&hit(controls[kSelect],e.x,e.y,size)){
    if(select_for_game()){if(now()-f->down<.12)pulseUntil=f->down+.12;} // the game's Select: a very short tap still lasts long enough for the game to read it
    else pendingAction=Action::Graphics;
   }
   f->used=false;sample(menu);if(toggle)pendingAction=Action::Menu;return toggle;
  }
  sample(menu);return false;
 }
 // ---- Layout editing (draft until DONE; see TOUCH-CONTROLS.md) ----
 bool edit=false,editDirty=false,layoutSavePending=false;
 struct Snap{float x,y,r;bool vis;};
 std::array<Snap,kSlots> saved{};
 struct Gesture{bool active=false;SDL_FingerID primary=0,secondary=0;bool hasSecondary=false;int control=-1;
  float px=0,py=0,sx2=0,sy2=0,offx=0,offy=0,startSpan=1,startR=.05f,downx=0,downy=0;double down=0;bool pinched=false,moved=false;
  int prevSel=-1; // selection before this gesture's first finger landed on a (different) control
  bool ghost=false,wasSel=false; // ghost: first finger landed on empty space with a control selected (it never drags; a pinch anywhere resizes the selection)
  Snap before{};};
 Gesture gesture;
 // TOUCHRESIZE: select-then-resize. `selected` is the control the SIZE panel and a pinch ANYWHERE act on (-1 = none); edit-mode only, never persisted.
 int selected=-1;
 // Top panel (always visible while editing): SELECTED [-] name+size [+] [HIDE/SHOW] and ALL BUTTONS [-] slider [+].
 enum PanelBtn{kPSelMinus=0,kPSelPlus,kPVis,kPAllMinus,kPAllPlus,kPSlider,kPanelBtns};
 struct Panel{bool active=false;SDL_FingerID id=0;int btn=-1;double next=1e300;float base[kSlots]{};float factor=1.f;};
 Panel panel;
 static constexpr float kRepeatDelay=.40f,kRepeatEvery=.09f; // hold +/- to keep stepping
 static constexpr float kAllMin=.5f,kAllMax=2.f;             // ALL BUTTONS slider range (x factor, log scale, centre = x1.00)
 // Panel geometry (pixels). Buttons are >= 44 px square (about 48 dp on a phone) and the whole strip sits under the DONE/CANCEL/RESET pills.
 static void panel_layout(ImVec2 size,ImVec2 mn[kPanelBtns],ImVec2 mx[kPanelBtns],ImVec2& lblMn,ImVec2& lblMx,ImVec2& allLblMn,ImVec2& allLblMx){
  const float h=std::max(.10f*size.y,48.f),g=.10f*h; // buttons ~48 dp on the handhelds/phones this ships on (RP5 108 px, RG Slide 92 px)
  const float w[11]={h,1.5f*h,h,1.25f*h,.5f*h /*cluster gap*/,.85f*h,h,2.0f*h,h,0,0};
  float total=w[0]+g+w[1]+g+w[2]+g+w[3]+w[4]+w[5]+g+w[6]+g+w[7]+g+w[8];
  const float k=std::min(1.f,.70f*size.x/total); // the strip never reaches the L/R shoulder buttons at x~.11/.89
  float x=(size.x-total*k)*.5f;const float top=size.y*.125f;
  auto put=[&](float ww){float x0=x;x+=ww*k;return x0;};
  float x0;
  x0=put(w[0]);mn[kPSelMinus]={x0,top};mx[kPSelMinus]={x0+w[0]*k,top+h};x+=g*k;
  x0=put(w[1]);lblMn={x0,top};lblMx={x0+w[1]*k,top+h};x+=g*k;
  x0=put(w[2]);mn[kPSelPlus]={x0,top};mx[kPSelPlus]={x0+w[2]*k,top+h};x+=g*k;
  x0=put(w[3]);mn[kPVis]={x0,top};mx[kPVis]={x0+w[3]*k,top+h};x+=w[4]*k;
  x0=put(w[5]);allLblMn={x0,top};allLblMx={x0+w[5]*k,top+h};x+=g*k;
  x0=put(w[6]);mn[kPAllMinus]={x0,top};mx[kPAllMinus]={x0+w[6]*k,top+h};x+=g*k;
  x0=put(w[7]);mn[kPSlider]={x0,top};mx[kPSlider]={x0+w[7]*k,top+h};x+=g*k;
  x0=put(w[8]);mn[kPAllPlus]={x0,top};mx[kPAllPlus]={x0+w[8]*k,top+h};
 }
 static int panel_hit(ImVec2 size,float px,float py){
  ImVec2 mn[kPanelBtns],mx[kPanelBtns],a,b,c,d;panel_layout(size,mn,mx,a,b,c,d);
  for(int i=0;i<kPanelBtns;i++)if(px>=mn[i].x&&px<=mx[i].x&&py>=mn[i].y&&py<=mx[i].y)return i;
  return -1;
 }
 static float slider_factor(ImVec2 size,float px){
  ImVec2 mn[kPanelBtns],mx[kPanelBtns],a,b,c,d;panel_layout(size,mn,mx,a,b,c,d);
  const float t=std::clamp((px-mn[kPSlider].x)/std::max(1.f,mx[kPSlider].x-mn[kPSlider].x),0.f,1.f);
  return std::exp(std::log(kAllMin)+t*(std::log(kAllMax)-std::log(kAllMin)));
 }
 void dirty(){editDirty=true;autoLayout=false;} // a user edit: the layout stops following the display and will be saved
 void set_radius(int i,float r,ImVec2 size){
  if(face_locked()&&is_face(i)){face_regrid(size,clamp_lim(i,r));dirty();return;} // locked grid: one size for the diamond, spacing scales with it
  controls[i].r=clamp_lim(i,r);clamp_control(i,size);dirty();}
 // +/- one step on the selected control (dir>0 grows). Returns true when the radius changed.
 bool step_selected(int dir,ImVec2 size){
  if(selected<0||selected>=kSlots||!in_play(selected))return false;
  const float r0=controls[selected].r;
  set_radius(selected,dir>0?r0*kStep:r0/kStep,size);return controls[selected].r!=r0;
 }
 void step_all(int dir,ImVec2 size){for(int i=0;i<kSlots;i++)if(in_play(i))set_radius(i,dir>0?controls[i].r*kStep:controls[i].r/kStep,size);}
 // ALL BUTTONS: every radius = its grab-time radius x factor, within its own limits (reversible within one drag).
 void scale_all(float factor,ImVec2 size){for(int i=0;i<kSlots;i++)if(in_play(i))set_radius(i,panel.base[i]*factor,size);panel.factor=factor;}
 void select_control(int i){selected=(i>=0&&i<kSlots&&in_play(i))?i:-1;}
 void toggle_selected_visible(){if(selected>=0&&selected<kSlots&&in_play(selected)&&selected!=kBall){controls[selected].visible=!controls[selected].visible;dirty();}}
 // Held +/- repeat; called every drawn frame with the unified clock (tests pass their own time).
 void edit_tick(double t,ImVec2 size){
  if(!edit||!panel.active||panel.btn==kPVis||panel.btn==kPSlider||t<panel.next)return;
  if(panel.btn==kPSelMinus||panel.btn==kPSelPlus)step_selected(panel.btn==kPSelPlus?1:-1,size);else step_all(panel.btn==kPAllPlus?1:-1,size);
  panel.next=t+kRepeatEvery;
 }
 bool savedLock=true,savedAuto=false;float savedK=1.22f;
 void snapshot(){for(int i=0;i<kSlots;i++)saved[i]={controls[i].x,controls[i].y,controls[i].r,controls[i].visible};savedLock=faceLock;savedK=faceK;savedAuto=autoLayout;}
 void restore_snapshot(){for(int i=0;i<kSlots;i++){controls[i].x=saved[i].x;controls[i].y=saved[i].y;controls[i].r=saved[i].r;controls[i].visible=saved[i].vis;}
  faceLock=savedLock;faceK=savedK;autoLayout=savedAuto;if(autoLayout){lastSize={0,0};if(lastSizeHint.x>0)layout_for(lastSizeHint);}}
 ImVec2 lastSizeHint{0,0}; // last display size seen by an event/draw (restore after CANCEL re-lays the default out)
 void begin_edit(){if(edit)return;snapshot();clear();edit=true;editDirty=false;selected=-1;panel=Panel{};pendingAction=Action::EditToggled;}
 void end_edit(bool save){if(!edit)return;if(!save)restore_snapshot();edit=false;gesture.active=false;fpanel=FPanel{};selected=-1;panel=Panel{};clear();
  if(save&&editDirty){if(is_psp())faceSavePending=true;if(autoLayout)layoutErasePending=true;else layoutSavePending=true;} // still the display-following default: nothing to store but the face keys
  editDirty=false;pendingAction=Action::EditToggled;}
 void reset_profile_defaults(){apply_defaults();if(lastSizeHint.x>0)layout_for(lastSizeHint);editDirty=true;}
 // ---- PSP face-button panel (editor): [GRID: LOCKED/SEPARATE] [SPACING slider 0.8x-1.6x] [SIZE slider] ----
 enum FBtn{kFLock=0,kFSpace,kFSize,kFBtns};
 struct FPanel{bool active=false;SDL_FingerID id=0;int btn=-1;};
 FPanel fpanel;
 std::array<Snap,4> faceBefore{};
 static void face_panel_layout(ImVec2 size,ImVec2 mn[kFBtns],ImVec2 mx[kFBtns]){
  const float h=std::max(.085f*size.y,44.f),g=.12f*h,w[3]={2.7f*h,2.8f*h,2.8f*h};
  const float total=w[0]+w[1]+w[2]+2*g,avail=std::max(100.f,size.x-2.f*(.36f*size.y)),k=std::min(1.f,avail/total);
  float x=(size.x-total*k)*.5f;const float top=.272f*size.y;
  for(int i=0;i<3;i++){mn[i]={x,top};mx[i]={x+w[i]*k,top+h};x+=(w[i]+g)*k;}
 }
 static int face_panel_hit(ImVec2 size,float px,float py){
  ImVec2 mn[kFBtns],mx[kFBtns];face_panel_layout(size,mn,mx);
  for(int i=0;i<kFBtns;i++)if(px>=mn[i].x&&px<=mx[i].x&&py>=mn[i].y&&py<=mx[i].y)return i;
  return -1;
 }
 static float face_slider_t(ImVec2 size,int b,float px){ImVec2 mn[kFBtns],mx[kFBtns];face_panel_layout(size,mn,mx);
  const float a=mn[b].x+10.f,z=mx[b].x-10.f;return std::clamp((px-a)/std::max(1.f,z-a),0.f,1.f);}
 void face_panel_drag(int b,float px,ImVec2 size){
  const float t=face_slider_t(size,b,px);
  if(b==kFSpace)set_face_k(kFaceKMin+t*(kFaceKMax-kFaceKMin),size);
  else if(b==kFSize)set_face_r(kFaceRMin+t*(kFaceRMax-kFaceRMin),size);
 }
 void set_face_k(float k,ImVec2 size){faceK=std::clamp(std::round(k*100.f)/100.f,kFaceKMin,kFaceKMax);
  if(faceLock&&face_grid()){if(autoLayout){lastSize={0,0};layout_for(size);}else face_regrid(size);}editDirty=true;} // 2.2 TOUCH: face_grid() false = the layout places the face buttons: the grid settings are kept but move nothing
 void set_face_r(float r,ImVec2 size){if(faceLock&&face_grid()){face_regrid(size,std::clamp(r,kFaceRMin,kFaceRMax));autoLayout=false;}editDirty=true;}
 void set_face_lock(bool on,ImVec2 size){if(on==faceLock)return;faceLock=on;if(on&&face_grid()){if(autoLayout){lastSize={0,0};layout_for(size);}else face_regrid(size);}editDirty=true;}
 float face_r()const{float a,b,r;face_centre(a,b,r);return r;}
 static void pill_rect(int i,ImVec2 size,ImVec2& mn,ImVec2& mx){
  const float cx=size.x*(i==0?.335f:i==1?.5f:.665f),cy=size.y*.065f,hw=size.x*.068f,hh=size.y*.034f;
  mn={cx-hw,cy-hh};mx={cx+hw,cy+hh};
 }
 // 2.2 TOUCH: the editor's LAYOUT pill (games with several layouts only): centred under the banner, where the PSP face panel would be (a layout
 // without a face grid has none), clear of the controls at the sides.
 static void variant_pill_rect(ImVec2 size,ImVec2& mn,ImVec2& mx){
  const float cx=size.x*.5f,cy=size.y*.31f,hw=size.x*.15f,hh=std::max(size.y*.036f,22.f);
  mn={cx-hw,cy-hh};mx={cx+hw,cy+hh};
 }
 void clamp_control(int i,ImVec2 size){
  if(size.x<=0||size.y<=0)return;
  auto& c=controls[i];auto a=shape(c);
  const float mx=c.r*a.x*size.y/size.x,my=c.r*a.y;
  c.x=std::clamp(c.x,mx,1.f-mx);c.y=std::clamp(c.y,my,1.f-my);
 }
 void edit_event(const SDL_TouchFingerEvent& e){
  const ImVec2 size=ImGui::GetIO().DisplaySize;if(size.x<=0||size.y<=0)return;
  lastSizeHint=size;layout_for(size);
  const float px=e.x*size.x,py=e.y*size.y;
  // face-button panel (PSP): a finger that grabbed a face slider keeps it until it lifts
  if(is_psp()&&face_grid()&&fpanel.active&&e.fingerID==fpanel.id){
   if(e.type==SDL_EVENT_FINGER_MOTION)face_panel_drag(fpanel.btn,px,size);
   else if(e.type==SDL_EVENT_FINGER_UP||e.type==SDL_EVENT_FINGER_CANCELED)fpanel.active=false;
   return;
  }
  // a finger that grabbed a panel button / the ALL slider keeps it until it lifts
  if(panel.active&&e.fingerID==panel.id){
   if(e.type==SDL_EVENT_FINGER_MOTION){
    if(panel.btn==kPSlider)scale_all(slider_factor(size,px),size);
    else if(panel_hit(size,px,py)!=panel.btn)panel.next=1e300; // slid off the button: repeat stops
   }else if(e.type==SDL_EVENT_FINGER_UP||e.type==SDL_EVENT_FINGER_CANCELED){panel.active=false;panel.factor=1.f;panel.next=1e300;}
   return;
  }
  if(e.type==SDL_EVENT_FINGER_DOWN){
   if(!gesture.active){
    for(int i=0;i<3;i++){ImVec2 mn,mx;pill_rect(i,size,mn,mx);
     if(px>=mn.x-12.f&&px<=mx.x+12.f&&py>=mn.y-16.f&&py<=mx.y+16.f){if(i==0)end_edit(true);else if(i==1)end_edit(false);else{reset_profile_defaults();}return;}}
    if(has_variants()){ImVec2 mn,mx;variant_pill_rect(size,mn,mx);if(px>=mn.x&&px<=mx.x&&py>=mn.y&&py<=mx.y){pendingVariant=(layVariant+1)%gameLay->count;return;}} // 2.2 TOUCH: LAYOUT pill: the next of the game's layouts (live_graphics switches and persists it)
    if(is_psp()&&face_grid()){const int fb=face_panel_hit(size,px,py);
     if(fb>=0){if(fpanel.active)return;
      if(fb==kFLock)set_face_lock(!faceLock,size);
      else if(faceLock){fpanel=FPanel{};fpanel.active=true;fpanel.id=e.fingerID;fpanel.btn=fb;face_panel_drag(fb,px,size);} // sliders only act in Locked grid
      return;}}
    const int pb=panel_hit(size,px,py);
    if(pb>=0){
     if(panel.active)return; // one panel finger at a time
     panel=Panel{};panel.active=true;panel.id=e.fingerID;panel.btn=pb;
     if(pb==kPSelMinus||pb==kPSelPlus){step_selected(pb==kPSelPlus?1:-1,size);panel.next=now()+kRepeatDelay;}
     else if(pb==kPAllMinus||pb==kPAllPlus){step_all(pb==kPAllPlus?1:-1,size);panel.next=now()+kRepeatDelay;}
     else if(pb==kPVis){toggle_selected_visible();}
     else{for(int i=0;i<kSlots;i++)panel.base[i]=controls[i].r;scale_all(slider_factor(size,px),size);}
     return;
    }
    int best=-1;float bd=1.25f;
    for(int i=0;i<kSlots;i++){if(!in_play(i))continue;float d=norm_dist(controls[i],e.x,e.y,size);if(d<bd){bd=d;best=i;}}
    auto& g=gesture;
    if(best<0){
     if(selected<0)return;
     // empty space with a selection: this finger never drags; a second finger anywhere pinches the selected control; a quick tap deselects
     g={};g.active=true;g.ghost=true;g.primary=e.fingerID;g.control=selected;g.px=g.downx=e.x;g.py=g.downy=e.y;g.down=now();
     g.before={controls[selected].x,controls[selected].y,controls[selected].r,controls[selected].visible};
     return;
    }
    g={};g.active=true;g.primary=e.fingerID;g.control=best;g.px=g.downx=e.x;g.py=g.downy=e.y;
    g.prevSel=selected;g.wasSel=(selected==best);select_control(best); // touching a control selects it at once (drag or hold keeps it selected)
    g.offx=e.x-controls[best].x;g.offy=e.y-controls[best].y;g.down=now();
    g.before={controls[best].x,controls[best].y,controls[best].r,controls[best].visible};
    if(face_locked()&&is_face(best))for(int k=0;k<4;k++)faceBefore[k]={controls[2+k].x,controls[2+k].y,controls[2+k].r,controls[2+k].visible};
    return;
   }
   auto& g=gesture;
   if(!g.hasSecondary&&e.fingerID!=g.primary){
    // pinch join: the second finger may land ANYWHERE (no longer has to be near the control); it just needs a usable span
    const auto& tc=controls[g.control];const float tdx=(e.x-tc.x)*size.x,tdy=(e.y-tc.y)*size.y;
    const bool nearTouched=tc.visible&&std::sqrt(tdx*tdx+tdy*tdy)<=std::max(120.f,tc.r*size.y*3.f); // (a hidden ghost outline under the first finger never counts) classic pinch: both fingers around the control just touched -> that control
    if(!nearTouched&&g.prevSel>=0&&g.prevSel<kSlots&&in_play(g.prevSel)&&g.prevSel!=g.control){ // first finger merely landed on ANOTHER control and the second is far from it: the pinch belongs to the earlier selection; undo that finger's tentative drag
     auto& o=controls[g.control];o.x=g.before.x;o.y=g.before.y;o.r=g.before.r;o.visible=g.before.vis;
     g.control=g.prevSel;g.ghost=true;auto& n=controls[g.control];g.before={n.x,n.y,n.r,n.visible};select_control(g.control);}
    const auto& c=controls[g.control];
    const float span=std::sqrt((e.x-g.px)*(e.x-g.px)*size.x*size.x+(e.y-g.py)*(e.y-g.py)*size.y*size.y);
    if(span>=12.f){g.secondary=e.fingerID;g.hasSecondary=true;g.sx2=e.x;g.sy2=e.y;g.startSpan=span;g.startR=c.r;g.pinched=true;select_control(g.control);}
   }
   return;
  }
  auto& g=gesture;if(!g.active)return;
  if(e.type==SDL_EVENT_FINGER_MOTION){
   if(e.fingerID==g.primary){g.px=e.x;g.py=e.y;}
   else if(g.hasSecondary&&e.fingerID==g.secondary){g.sx2=e.x;g.sy2=e.y;}
   else return;
   if(std::sqrt((g.px-g.downx)*(g.px-g.downx)*size.x*size.x+(g.py-g.downy)*(g.py-g.downy)*size.y*size.y)>=8.f)g.moved=true;
   auto& c=controls[g.control];
   if(g.hasSecondary){
    const float span=std::sqrt((g.sx2-g.px)*(g.sx2-g.px)*size.x*size.x+(g.sy2-g.py)*(g.sy2-g.py)*size.y*size.y);
    if(span>0&&g.startSpan>0){const float nr=pinch_radius(g.control,g.startR,g.startSpan,span);
     if(face_locked()&&is_face(g.control)){face_regrid(size,nr);dirty();}else{c.r=nr;clamp_control(g.control,size);dirty();}} // centre stays put; only the selected control resizes
   }else if(e.fingerID==g.primary&&!g.ghost){
    if(face_locked()&&is_face(g.control)){ // locked grid: the whole diamond moves rigidly with the finger
     float dx=(e.x-g.offx)-faceBefore[g.control-2].x,dy=(e.y-g.offy)-faceBefore[g.control-2].y;
     float lox=-1e9f,hix=1e9f,loy=-1e9f,hiy=1e9f;
     for(int k=0;k<4;k++){const auto& b=faceBefore[k];const float mx=b.r*size.y/size.x,my=b.r;lox=std::max(lox,mx-b.x);hix=std::min(hix,1.f-mx-b.x);loy=std::max(loy,my-b.y);hiy=std::min(hiy,1.f-my-b.y);}
     dx=std::clamp(dx,lox,std::max(lox,hix));dy=std::clamp(dy,loy,std::max(loy,hiy));
     for(int k=0;k<4;k++){controls[2+k].x=faceBefore[k].x+dx;controls[2+k].y=faceBefore[k].y+dy;}
     if(g.moved)dirty();
    }else{c.x=e.x-g.offx;c.y=e.y-g.offy;clamp_control(g.control,size);if(g.moved)dirty();}}
   return;
  }
  if(e.type==SDL_EVENT_FINGER_CANCELED){
   if(e.fingerID==g.primary||(g.hasSecondary&&e.fingerID==g.secondary)){
    auto& c=controls[g.control];c.x=g.before.x;c.y=g.before.y;c.r=g.before.r;c.visible=g.before.vis;
    if(face_locked()&&is_face(g.control))for(int k=0;k<4;k++){controls[2+k].x=faceBefore[k].x;controls[2+k].y=faceBefore[k].y;controls[2+k].r=faceBefore[k].r;}
    g.active=false;}
   return;
  }
  if(e.type==SDL_EVENT_FINGER_UP){
   if(e.fingerID!=g.primary&&!(g.hasSecondary&&e.fingerID==g.secondary))return;
   if(g.hasSecondary){ // one pinch finger lifts: the other keeps dragging (ghost: keeps waiting), re-anchored
    if(e.fingerID==g.primary){g.primary=g.secondary;g.px=g.sx2;g.py=g.sy2;}
    g.hasSecondary=false;g.offx=g.px-controls[g.control].x;g.offy=g.py-controls[g.control].y;return;
   }
   const int ctl=g.control;const bool tap=!g.moved&&!g.pinched&&(now()-g.down)<.6,ghost=g.ghost,wasSel=g.wasSel;
   g.active=false;
   if(tap&&ghost)selected=-1;                              // quick tap on empty space deselects
   else if(tap&&wasSel&&ctl!=kBall){controls[ctl].visible=!controls[ctl].visible;dirty();} // tap the SELECTED control again: show/hide (first tap only selects)
  }
 }
 // Settled-layout persistence ("touch_layout_v1_<GAMEID>" in settings.ini):
 // "2;x,y,r,visible;..." in normalized coordinates, one radius per control
 // (per-button sizes). Version 1 strings load unchanged (same fields) and
 // are rewritten as v2 on the next DONE; radii clamp to each control's
 // editor limits on load. Parse is per-entry forgiving: a bad entry keeps
 // the profile default, never a broken layout.
 std::string serialize()const{
  std::string s="2";char buf[64];
  for(int i=0;i<kSlots;i++){if(!in_play(i))continue;std::snprintf(buf,sizeof buf,";%.4f,%.4f,%.4f,%d",controls[i].x,controls[i].y,controls[i].r,controls[i].visible?1:0);s+=buf;}
  return s;
 }
 bool parse(const std::string& s){
  if(s.empty()||s.size()>2048)return false;
  std::array<Snap,kSlots> next;for(int i=0;i<kSlots;i++)next[i]={controls[i].x,controls[i].y,controls[i].r,controls[i].visible};
  const char* p=s.c_str();if(*p!='1'&&*p!='2')return false;
  int idx=0;bool any=false;const auto advance=[&](int& n){n++;while(n<kSlots&&!in_play(n))n++;}; // in_play order: the profile's slots, then GFX (old layouts simply have no GFX entry)
  while(*p&&idx<kSlots&&in_play(idx)){if(*p==';'){p++;float x,y,r;int v;char* end=nullptr;
    x=std::strtof(p,&end);if(end==p||*end!=',')break;p=end+1;
    y=std::strtof(p,&end);if(end==p||*end!=',')break;p=end+1;
    r=std::strtof(p,&end);if(end==p||*end!=',')break;p=end+1;
    v=int(std::strtol(p,&end,10));if(end==p)break;p=end;
    if(std::isfinite(x)&&std::isfinite(y)&&std::isfinite(r)&&x>=0&&x<=1&&y>=0&&y<=1&&r>=.005f&&r<=.30f&&(v==0||v==1)){next[idx]={x,y,clamp_lim(idx,r),v!=0};any=true;}
    advance(idx);}else p++;}
  if(!any)return false;
  for(int i=0;i<kSlots;i++){controls[i].x=next[i].x;controls[i].y=next[i].y;controls[i].r=next[i].r;controls[i].visible=next[i].vis;}
  controls[kBall].visible=true;return true;
 }
 void sample(bool menu){
  buttons=0;sx=sy=cx=cy=0;
  if(psp_bits())pspin.clear_source(0);
  if(menu||!enabled||edit)return;
  const ImVec2 size=ImGui::GetIO().DisplaySize;if(size.x<=0||size.y<=0)return;
  if(pulseUntil>=0){if(now()<pulseUntil)buttons|=send[kSelect];else pulseUntil=-1;}
  for(auto& f:fingers)if(f.used&&f.target>=0&&f.target<count()&&f.target!=kBall&&(f.target!=kSelect||select_for_game())){
   const auto& c=controls[f.target];
   if(f.target<2){ // sticks, measured from the press-in-place anchor
    float dx=(f.x-f.ax)*size.x/(c.r*size.y),dy=-(f.y-f.ay)*size.y/(c.r*size.y);
    if(is_race()){dx=(f.x-f.ax)*size.x/(c.r*kSteerRange*size.y);dy=driving==0?-(f.y-f.ay)/(c.r*kSteerRange):0.f;} // racing: X only while driving (or unknown); both axes in menus (the game's menus read the nub)
    float length=std::sqrt(dx*dx+dy*dy);
    if(length<=.08f){dx=dy=0;}else{float gain=(std::min(length,1.f)-.08f)/(.92f*length);dx*=gain;dy*=gain;}
    if(f.target==kCStick)apply_touch_cstick_curve(dx,dy);
    int x=int(std::round(dx*127)),y=int(std::round(dy*127));
    if(f.target==0){sx=x;sy=y;if(is_gba()&&gbaStick)buttons|=stick_to_dpad_bits(dx,dy);}else{cx=x;cy=y;} // GBA stick also drives the 8-way pad
   }else if(f.target==kDPad){ // true 8-way from the (possibly recentred) anchor: slide to roll between directions, hysteresis for a clean cardinal return, ORed across fingers
    float dx=(f.x-f.ax)*size.x/(c.r*size.y),dy=-(f.y-f.ay)/c.r;
    const float ax=std::abs(dx),ay=std::abs(dy);
    unsigned bits=0;
    if(ax*ax+ay*ay<=1.55f*1.55f){ // slid far off the pad: released, never stuck; sliding back re-engages
     bool horiz=ax>((f.dbits&3u)?dpadK[1]:dpadK[0]),vert=ay>((f.dbits&12u)?dpadK[1]:dpadK[0]); // .28 engage / .22 release (2.2: dpadK, a game layout may set its own)
     if(horiz!=vert){const float minor=horiz?ay:ax,major=horiz?ax:ay;
      if(minor>dpadK[2]&&minor>dpadK[3]*major){horiz=vert=true;}} // wider diagonal acceptance (.16 / .40)
     if(horiz&&vert&&dpadDiag>0.f){const float lim=dpadDiag*(((f.dbits&3u)&&(f.dbits&12u))?.85f:1.f); // 2.2 TOUCH: a layout's cardinal bias (hysteresis: a diagonal holds to 85 %)
      if(ay<lim*ax)vert=false;else if(ax<lim*ay)horiz=false;}
     if(horiz)bits|=dx<0?1u:2u;
     if(vert)bits|=dy<0?4u:8u;
    }
    f.dbits=bits;buttons|=bits;
   }else if(hit(c,f.x,f.y,size)&&!(repressSec>0.f&&now()<repressUntil[size_t(f.target)]))buttons|=send[f.target]; // 2.2 TOUCH: a layout's re-press gap (repressSec 0 for every other game)
  }
  if(psp_bits())publish_psp();
 }
 // ---- PSP: touch state -> shared macro engine (source 0) ----
 psp::Engine pspin;
 // Touch controls -> PSP mask + held macros + nub analog. Right stick (when
 // shown) goes through the same direction quantiser as the gamepad adapter.
 void publish_psp(){
  std::uint32_t m=0,macros=0;
  if(buttons&0x20000u){m|=psp::CROSS;}if(buttons&0x40000u){m|=psp::CIRCLE;}if(buttons&0x80000u){m|=psp::SQUARE;}if(buttons&0x100000u){m|=psp::TRIANGLE;}
  if(buttons&0x40u){m|=psp::LTRIGGER;}if(buttons&0x20u){m|=psp::RTRIGGER;}if(buttons&0x1000u){m|=psp::START;}if(buttons&kPspSelectBit){m|=psp::SELECT;}
  m|=psp::dir_to_dpad(buttons&0xfu);
  for(int k=0;k<kExtraCount;k++)if(buttons&extra_bit(k))macros|=1u<<k; // extra k == macro k
  if(cstick_shown()&&(cx||cy)){const unsigned d=psp::analog_to_dir(cx/127.f,cy/127.f);for(int k=0;k<4;k++)if(((d>>k)&1u)&&psp::kRightStickMacro[k]>=0)macros|=1u<<psp::kRightStickMacro[k];}
  pspin.set_source(0,m,sx,sy,macros);
 }
 float anim[kSlots]{}; // per-control press ease (two-key: rest <-> pressed, ~120 ms)
 // 2.0 TOUCH: italic segment characters for the touch HUD (0-9, - ' " / : space, R), drawn with convex quads (no font atlas). align 0 left, 1 centre, 2 right.
 static float seg_adv(char ch,float h){return (ch>='0'&&ch<='9')||ch=='-'||ch=='R'?.62f*h:(ch=='\''||ch=='"'||ch==':')?.24f*h:ch=='/'?.40f*h:.30f*h;}
 static void seg_text(ImDrawList* dl,ImVec2 c,float h,const char* s,ImU32 core,ImU32 glow,int align){
  float w=0;for(const char* q=s;*q;q++)w+=seg_adv(*q,h);
  float x=align==1?c.x-w*.5f:align==2?c.x-w:c.x;const float y0=c.y-h*.5f,k=.14f,t=.12f*h,gp=.02f*h,dw=.48f*h;
  static const unsigned char kSeg[10]={0x3f,0x06,0x5b,0x4f,0x66,0x6d,0x7d,0x07,0x7f,0x6f}; // bits a b c d e f g
  for(int pass=glow?0:1;pass<2;pass++){float xx=x;const ImU32 col=pass?core:glow;const float tt=pass?t:t*2.1f; // glow 0: core pass only
   for(const char* q=s;*q;q++){const char ch=*q;
    auto P=[&](float lx,float ly){return ImVec2{xx+lx+k*(h-ly),y0+ly};};
    auto hseg=[&](float x0,float x1,float yy){const float a=x0+gp,b=x1-gp,e=tt*.5f;ImVec2 v[6]={P(a,yy),P(a+e,yy-e),P(b-e,yy-e),P(b,yy),P(b-e,yy+e),P(a+e,yy+e)};dl->AddConvexPolyFilled(v,6,col);};
    auto vseg=[&](float xc,float y0_,float y1){const float a=y0_+gp,b=y1-gp,e=tt*.5f;ImVec2 v[6]={P(xc,a),P(xc+e,a+e),P(xc+e,b-e),P(xc,b),P(xc-e,b-e),P(xc-e,a+e)};dl->AddConvexPolyFilled(v,6,col);};
    unsigned m=0;if(ch>='0'&&ch<='9')m=kSeg[ch-'0'];else if(ch=='-')m=0x40;else if(ch=='R')m=0x33|0x40;
    if(m){const float a=t*.5f,b=dw-t*.5f;
     if(m&1)hseg(a,b,t*.5f);if(m&64)hseg(a,b,h*.5f);if(m&8)hseg(a,b,h-t*.5f);
     if(m&32)vseg(a,t*.5f,h*.5f);if(m&2)vseg(b,t*.5f,h*.5f);if(m&16)vseg(a,h*.5f,h-t*.5f);if(m&4)vseg(b,h*.5f,h-t*.5f);}
    else if(ch=='\''){ImVec2 v[4]={P(.05f*h,0),P(.05f*h+tt,0),P(.05f*h+tt*.6f,.30f*h),P(.05f*h-tt*.2f,.30f*h)};dl->AddConvexPolyFilled(v,4,col);}
    else if(ch=='"'){for(int d=0;d<2;d++){const float o=.02f*h+d*(tt+.05f*h);ImVec2 v[4]={P(o,0),P(o+tt*.8f,0),P(o+tt*.5f,.30f*h),P(o-tt*.2f,.30f*h)};dl->AddConvexPolyFilled(v,4,col);}}
    else if(ch==':'){dl->AddCircleFilled(P(.10f*h,.32f*h),tt*.6f,col,8);dl->AddCircleFilled(P(.10f*h,.72f*h),tt*.6f,col,8);}
    else if(ch=='/'){dl->AddLine(P(.05f*h,h),P(.32f*h,0),col,tt*.8f);}
    xx+=seg_adv(ch,h);}}}
 static void star(ImDrawList* dl,ImVec2 center,float r,ImU32 col=IM_COL32(145,32,22,225)){ImVec2 p[10];for(int i=0;i<10;i++){float a=-1.5707963f+i*.62831853f,k=i%2?.43f:1.f;p[i]={center.x+std::cos(a)*r*k,center.y+std::sin(a)*r*k};}for(int i=0;i<10;i++)dl->AddTriangleFilled(center,p[i],p[(i+1)%10],col);}
 void draw(bool menu){
  // Holding the menu button (no drag) opens layout editing; a tap still toggles the menu.
  if(!edit&&!menu)for(auto& f:fingers)if(f.used&&f.target==kBall&&!f.drag&&(now()-f.down)>=.7){begin_edit();break;}
  auto* dl=ImGui::GetForegroundDrawList();auto size=ImGui::GetIO().DisplaySize;
  if(size.x<=0||size.y<=0)return;
  lastSizeHint=size;layout_for(size);
  const float u=std::max(1.f,size.y/720.f),alpha=std::clamp(opacity,.30f,.90f);
  const float ease=std::min(1.f,std::clamp(ImGui::GetIO().DeltaTime,0.f,.05f)*14.f);
  auto color=[&](int r,int g,int b,int a){return IM_COL32(r,g,b,int(a*alpha));};
  // The shared touch theme uses round buttons with the identity color for the rim and
  // their glyph or letter, one-tone pills, the GameCube's own stick shapes, gold rims, navy backings (the 1.9-2.2 Dragon Ball look only for
  // the differential test: diffLegacyLook).
  const ImU32 rimRest=color(255,210,110,215),rimHot=IM_COL32(255,170,30,int(255*std::max(alpha,.6f)));
  const ImU32 navy=color(10,22,64,210),gold=color(255,190,60,235);
  // One dragon-ball sphere: navy backing, shaded orange body, identity/gold
  // rim, top-left highlight, red stars (label is drawn over it afterwards).
  auto dragon_sphere=[&](ImVec2 sc,float sr,int stars,bool hot,ImU32 identity){
   dl->AddCircleFilled({sc.x,sc.y+2*u},sr+u,navy,40);
   dl->AddCircleFilled(sc,sr,hot?color(255,168,34,240):color(238,138,26,210),40);
   dl->AddCircleFilled({sc.x-sr*.16f,sc.y-sr*.20f},sr*.74f,color(255,198,86,hot?100:62),40);
   dl->AddCircleFilled({sc.x-sr*.34f,sc.y-sr*.40f},std::max(sr*.15f,1.5f),IM_COL32(255,246,205,int(120+80*alpha)),16);
   dl->AddCircle(sc,sr,hot?rimHot:identity,40,(hot?2.4f:1.5f)*u);
   dl->AddCircle(sc,sr*.865f,color(160,74,10,95),40,u);
   static const float offs[6][5][2]={{{0,0}},{{0.f,.36f}},{{-.30f,.30f},{.30f,.30f}},{{0.f,-.38f},{-.34f,.30f},{.34f,.30f}},{{-.30f,-.30f},{.30f,-.30f},{-.30f,.30f},{.30f,.30f}},{{-.36f,-.36f},{.36f,-.36f},{0.f,0.f},{-.36f,.36f},{.36f,.36f}}};
   const ImU32 sc32=IM_COL32(150,30,18,int(225*std::max(alpha,.55f)));
   if(stars>=1&&stars<=5&&sr>=9.f)for(int k=0;k<stars;k++)star(dl,{sc.x+offs[stars][k][0]*sr,sc.y+offs[stars][k][1]*sr},sr*.17f,sc32);
  };
  // 2.2: one plain round button: navy backing, dark glass body (filled with the identity colour while pressed), a soft highlight, the identity rim.
  auto plain_round=[&](ImVec2 sc,float sr,bool hot,ImU32 identity){
   dl->AddCircleFilled({sc.x,sc.y+2*u},sr+u,navy,40);
   dl->AddCircleFilled(sc,sr,hot?((identity&0x00ffffffu)|(ImU32(int(235*std::max(alpha,.6f)))<<24)):color(18,26,52,215),40);
   dl->AddCircleFilled({sc.x-sr*.30f,sc.y-sr*.34f},std::max(sr*.20f,1.5f),color(255,255,255,hot?40:28),20);
   dl->AddCircle(sc,sr,hot?rimHot:identity,40,(hot?2.6f:2.f)*u);};
  // Edit-mode selection ring (cyan, gently pulsing): which control the SIZE panel and a pinch anywhere act on.
  auto sel_ring=[&](int i,ImVec2 sc,float rx,float ry,bool round){
   if(!edit||selected!=i)return;
   const int a=int(150+105*(.5f+.5f*std::sin(float(ImGui::GetTime())*6.f)));const ImU32 col=IM_COL32(120,235,255,a);
   if(round)dl->AddCircle(sc,std::max(rx,ry)+6*u,col,48,3.2f*u);
   else dl->AddRect({sc.x-rx-6*u,sc.y-ry-6*u},{sc.x+rx+6*u,sc.y+ry+6*u},col,8*u,0,3.2f*u);
  };
  if(edit)dl->AddRectFilled({0,0},size,IM_COL32(6,8,24,110));
  // ---- 2.0 TOUCH racing painters: ImGui shapes only, colours from kRaceTheme, alpha from the opacity setting ----
  auto rgb=[&](int k,int a){return color(kRaceTheme[k][0],kRaceTheme[k][1],kRaceTheme[k][2],a);};
  auto glowC=[&](ImVec2 c0,float rr,int k,bool hot){for(int q=3;q>=1;q--){const int a=q==3?28:q==2?55:95;dl->AddCircle(c0,rr+q*1.6f*u,rgb(k,int(a*(hot?1.6f:1.f))),48,1.6f*u);}dl->AddCircle(c0,rr,rgb(k,255),48,(hot?2.6f:1.8f)*u);};
  auto glowR=[&](ImVec2 a0,ImVec2 a1,float rad,int k,bool hot){for(int q=3;q>=1;q--){const int a=q==3?28:q==2?55:95;const float g=q*1.6f*u;dl->AddRect({a0.x-g,a0.y-g},{a1.x+g,a1.y+g},rgb(k,int(a*(hot?1.6f:1.f))),rad+g,0,1.6f*u);}dl->AddRect(a0,a1,rgb(k,255),rad,0,(hot?2.6f:1.8f)*u);};
  auto chequer=[&](ImVec2 c0,float r0,float r1,int n,int a){for(int q=0;q<n;q++){const float b0=6.2831853f*q/n,b1=6.2831853f*(q+1)/n,bm=.5f*(b0+b1);
    auto P=[&](float an,float rr){return ImVec2{c0.x+std::cos(an)*rr,c0.y+std::sin(an)*rr};};const ImU32 col=rgb(q%2?kRcChkD:kRcChkL,a);
    dl->AddQuadFilled(P(b0,r1),P(bm,r1),P(bm,r0),P(b0,r0),col);dl->AddQuadFilled(P(bm,r1),P(b1,r1),P(b1,r0),P(bm,r0),col);}};
  auto rlabel=[&](ImVec2 c0,const char* t,float fs){auto ex=ImGui::GetFont()->CalcTextSizeA(fs,10000,0,t);const ImVec2 at{c0.x-ex.x*.5f,c0.y-ex.y*.5f};
    dl->AddText(ImGui::GetFont(),fs,{at.x+u,at.y+u},color(4,10,30,245),t);dl->AddText(ImGui::GetFont(),fs,at,IM_COL32(255,255,245,int(255*std::max(alpha,.60f))),t);};
  auto emblem=[&](ImVec2 c0,float rr,bool hot){dl->AddCircleFilled({c0.x,c0.y+2*u},rr+u,color(4,8,30,150),32);chequer(c0,rr*.80f,rr,20,230);
    dl->AddCircleFilled(c0,rr*.80f,rgb(hot?kRcOrange:kRcOrangeDeep,hot?235:205),32);dl->AddCircleFilled({c0.x-rr*.18f,c0.y-rr*.22f},rr*.5f,color(255,205,120,70),24);
    dl->AddCircleFilled({c0.x-rr*.32f,c0.y-rr*.38f},std::max(rr*.10f,1.5f),color(255,248,220,200),12);dl->AddCircle(c0,rr,color(255,214,140,230),32,1.3f*u);};
  auto chevron=[&](ImVec2 c0,float w,float h,float t,int dir,ImU32 col){ // dir 0 up, 1 down, 2 left, 3 right; a chevron is concave: two quads
    auto P=[&](float lx,float ly){return dir==0?ImVec2{c0.x+lx,c0.y+ly}:dir==1?ImVec2{c0.x+lx,c0.y-ly}:dir==2?ImVec2{c0.x+ly,c0.y+lx}:ImVec2{c0.x-ly,c0.y+lx};};
    dl->AddQuadFilled(P(-w,h-t*.5f),P(0,-h-t*.5f),P(0,-h+t*.5f),P(-w,h+t*.5f),col);dl->AddQuadFilled(P(0,-h-t*.5f),P(w,h-t*.5f),P(w,h+t*.5f),P(0,-h+t*.5f),col);};
  auto pill=[&](ImVec2 c0,float rx,float ry,int fillK,bool hot,int){const ImVec2 a0{c0.x-rx,c0.y-ry},a1{c0.x+rx,c0.y+ry};
    dl->AddRectFilled({a0.x-u,a0.y+2*u},{a1.x+u,a1.y+3*u},color(4,8,30,110),ry);dl->AddRectFilled(a0,a1,hot?rgb(fillK,200):rgb(kRcGlass,150),ry);return std::pair<ImVec2,ImVec2>{a0,a1};};
  auto disc=[&](ImVec2 c0,float rr,ImU32 fill){dl->AddCircleFilled({c0.x,c0.y+3*u},rr+2*u,color(4,8,30,110),40);dl->AddCircleFilled(c0,rr,fill,40);};
  auto race_paint=[&](int i,ImVec2 p,float r,bool hot,bool held){
   if(i==kStick){ // STEER: horizontal neon track, the game's red/white corner chevrons, full-lock ticks, cyan amount, the card's chequered disc as knob
    const float L=r,th=r*kSteerAspect;const ImVec2 a0{p.x-L,p.y-th},a1{p.x+L,p.y+th};
    dl->AddRectFilled({a0.x-u,a0.y+2*u},{a1.x+u,a1.y+3*u},color(4,8,30,110),th);dl->AddRectFilled(a0,a1,rgb(kRcGlass,140),th);
    for(int sd=-1;sd<=1;sd+=2)for(int k=0;k<3;k++){const float cx=p.x+sd*(L*.30f+k*L*.20f);chevron({cx,p.y},th*.32f,th*.52f,th*.22f,sd<0?2:3,k%2?rgb(kRcRed,150-25*k):color(255,255,245,150-25*k));}
    dl->AddLine({p.x,p.y-th*.8f},{p.x,p.y+th*.8f},rgb(kRcCore,200),2*u);
    for(int sd=-1;sd<=1;sd+=2){const float x=p.x+sd*kSteerRange*L;dl->AddLine({x,p.y-th*.55f},{x,p.y+th*.55f},rgb(kRcNeon,160),1.5f*u);}
    const float v=std::clamp(sx/127.f,-1.f,1.f),kx=p.x+v*kSteerRange*L;
    if(held&&v!=0.f)dl->AddRectFilled({std::min(p.x,kx),p.y-th*.32f},{std::max(p.x,kx),p.y+th*.32f},rgb(kRcNeon,220),th*.2f);
    glowR(a0,a1,th,kRcNeon,held);emblem({kx,p.y},th*1.24f,held);rlabel({p.x,p.y-th*1.62f},"STEER",th*.48f);
    sel_ring(i,p,L,th,false);return;}
   if(i==2&&hud_on()){ // T1: GAS = the rev counter (native) or a ring around the game's own tach moved into it (fallback)
    if(tach_native()){
     const float rpm=std::max(0.f,race.rpm),red=race.rpm_red>0.f?race.rpm_red:7000.f,top=dial_max();
     auto arc=[&](float r0,float r1,float a0,float a1,ImU32 col){if(a1<=a0)return;dl->PathArcTo(p,.5f*(r0+r1),a0,a1,std::max(6,int(28*(a1-a0)/4.712389f)));dl->PathStroke(col,0,r1-r0);}; // segments in proportion to the arc (28 for the whole scale)
     const float A0=2.3561945f,A1=A0+4.712389f; // 135 deg .. 405 deg (y down): a 270-degree scale opening at the bottom
     dl->AddCircleFilled({p.x,p.y+3*u},r*1.30f+2*u,color(4,8,30,90),48);
     arc(r*1.08f,r*1.28f,A0,A1,rgb(kRcGlass,150));
     arc(r*1.11f,r*1.25f,A0,A0+(A1-A0)*std::min(1.f,rpm/top),rpm<red?rgb(kRcNeon,230):color(232,64,28,240));
     arc(r*1.11f,r*1.25f,A0+(A1-A0)*std::min(1.f,red/top),A1,color(232,64,28,90));
     for(int k=0;k<=9;k++){const float a=A0+(A1-A0)*(k*1000.f)/top;if(a>A1)break;dl->AddLine({p.x+std::cos(a)*r*1.27f,p.y+std::sin(a)*r*1.27f},{p.x+std::cos(a)*r*1.33f,p.y+std::sin(a)*r*1.33f},color(235,245,255,200),2*u);}
     chequer(p,r*.90f,r,24,hot?200:140);dl->AddCircleFilled(p,r*.90f,hot?rgb(kRcOrange,225):rgb(kRcGlass,150),40);
     char sp[8];std::snprintf(sp,sizeof sp,"%03d",std::clamp(int(race.kmh),0,999));seg_text(dl,{p.x,p.y-r*.02f},r*.50f,sp,IM_COL32(235,250,255,int(255*std::max(alpha,.85f))),rgb(kRcNeon,110),1);
     rlabel({p.x,p.y+r*.50f},"km/h  GAS",r*.17f);
     const ImVec2 b0{p.x-r*.36f,p.y-r*.80f},b1{p.x+r*.36f,p.y-r*.46f};dl->AddRectFilled(b0,b1,color(20,4,4,200),r*.08f);dl->AddRect(b0,b1,color(232,64,28,255),r*.08f,0,1.5f*u);
     char gs[4];std::snprintf(gs,sizeof gs,"%d",std::clamp(race.gear,-1,9));if(race.gear<0)std::snprintf(gs,sizeof gs,"R");
     seg_text(dl,{p.x-r*.14f,p.y-r*.63f},r*.26f,gs,color(255,120,90,255),color(232,64,28,90),1);
     rlabel({p.x+r*.17f,p.y-r*.63f},(race.valid&touchhud::kTrans)?((race.state&touchhud::kMT)?"MT":"AT"):"",r*.16f);
     glowC(p,r*1.30f,kRcNeon,hot);
    }else{ // the game's own rev counter is moved inside this ring by the renderer: draw only the ring (translucent, the dial shows through)
     dl->AddCircleFilled(p,r*1.10f,hot?rgb(kRcOrange,150):rgb(kRcGlass,70),48);chequer(p,r*1.10f,r*1.22f,36,170);glowC(p,r*1.22f,kRcNeon,hot);rlabel({p.x-r*.62f,p.y+r*1.05f},"GAS",r*.18f);}
    sel_ring(i,p,r,r,true);return;}
   if(i==8&&hud_on()){ // T1: NITRO = the three tanks (native lights) or a frame around the game's own tanks moved onto it (fallback)
    const float rx=r*1.30f,ry=r*.78f;auto ab=pill(p,rx,ry,kRcPurple,hot,kRcPurple);
    if(nitro_native()){const int full=std::clamp(race.nitro_full,0,3);
     for(int k=0;k<3;k++){const float cx=p.x+(k-1)*rx*.62f,cw=rx*.27f,ch=ry*.46f;const bool on=k<full,fill=k==full&&race.nitro_fill>0.f;
      dl->AddRectFilled({cx-cw,p.y-ch-ry*.12f},{cx+cw,p.y+ch-ry*.12f},on?rgb(kRcNitro,235):color(90,80,120,150),ch);
      if(fill)dl->AddRectFilled({cx-cw,p.y-ch-ry*.12f},{cx-cw+2*cw*std::clamp(race.nitro_fill,0.f,1.f),p.y+ch-ry*.12f},color(214,205,40,140),ch);
      dl->AddRect({cx-cw,p.y-ch-ry*.12f},{cx+cw,p.y+ch-ry*.12f},on?color(255,250,180,255):color(150,140,190,200),ch,0,1.3f*u);}
     if(race.state&touchhud::kNitroOn)glowR(ab.first,ab.second,ry,kRcStreak,true);}
    rlabel({p.x,p.y+ry*.62f},"NITRO",ry*.34f);glowR(ab.first,ab.second,ry,kRcPurple,hot);sel_ring(i,p,rx,ry,false);return;}
   if(i==2){ // GAS (OK in menus): the card's orange disc with its chequered ring, chevrons up
    const bool ok=driving==0;dl->AddCircleFilled({p.x,p.y+3*u},r+2*u,color(4,8,30,110),40);chequer(p,r*.86f,r,28,hot?200:150);
    dl->AddCircleFilled(p,r*.86f,hot?rgb(kRcOrange,225):rgb(kRcGlass,120),40);if(!hot)dl->AddCircle(p,r*.86f,rgb(kRcOrange,200),40,2*u);
    if(ok){const float g=r*.30f,t=std::max(2.f*u,r*.09f);dl->AddLine({p.x-g,p.y-g-r*.12f},{p.x+g,p.y+g-r*.12f},color(255,255,245,235),t);dl->AddLine({p.x-g,p.y+g-r*.12f},{p.x+g,p.y-g-r*.12f},color(255,255,245,235),t);rlabel({p.x,p.y+r*.52f},"OK",r*.26f);}
    else{for(int k=0;k<3;k++)chevron({p.x,p.y+r*(.12f-.2f*k)},r*.34f,r*.14f,r*.10f,0,hot?color(255,255,245,230-45*k):rgb(kRcCore,230-45*k));rlabel({p.x,p.y+r*.52f},"GAS",r*.26f);}
    glowC(p,r,kRcNeon,hot);sel_ring(i,p,r,r,true);return;}
   if(i==4){ // BRAKE: the HUD's red ring, a pedal plate
    disc(p,r,hot?rgb(kRcRed,215):rgb(kRcGlass,130));if(!hot)dl->AddCircle(p,r*.86f,rgb(kRcRed,200),40,r*.12f);
    for(int k=-1;k<=1;k+=2)dl->AddRectFilled({p.x-r*.42f,p.y+k*r*.16f-r*.07f-r*.06f},{p.x+r*.42f,p.y+k*r*.16f+r*.07f-r*.06f},color(255,235,240,210),r*.06f);
    rlabel({p.x,p.y+r*.56f},"BRAKE",r*.24f);glowC(p,r,kRcRed,hot);sel_ring(i,p,r,r,true);return;}
   if(i==8){ // NITRO: a capsule like the HUD's nitrous bottles, purple with the card's streaks
    const float rx=r*1.30f,ry=r*.78f;auto ab=pill(p,rx,ry,kRcPurple,hot,kRcPurple);
    for(int k=0;k<3;k++)dl->AddLine({p.x-rx*.85f,p.y+ry*(-.45f+.45f*k)},{p.x-rx*.50f,p.y+ry*(-.45f+.45f*k)},rgb(kRcStreak,160),2*u);
    {const float bxp=p.x+rx*.05f,byp=p.y-ry*.14f,sz=ry*.62f;const ImU32 bc=hot?rgb(kRcNitro,235):color(235,230,140,235);
     dl->AddRectFilled({bxp-sz,byp-sz*.38f},{bxp+sz*.55f,byp+sz*.38f},bc,sz*.38f);dl->AddQuadFilled({bxp+sz*.55f,byp-sz*.18f},{bxp+sz*.85f,byp-sz*.10f},{bxp+sz*.85f,byp+sz*.10f},{bxp+sz*.55f,byp+sz*.18f},bc);dl->AddCircleFilled({bxp+sz*.98f,byp},sz*.16f,bc,12);}
    rlabel({p.x,p.y+ry*.60f},"NITRO",ry*.36f);glowR(ab.first,ab.second,ry,kRcPurple,hot);sel_ring(i,p,rx,ry,false);return;}
   if(i==7){ // VIEW: camera glyph
    const float rx=r*1.30f,ry=r*.78f;auto ab=pill(p,rx,ry,kRcNeon,hot,kRcNeon);const float hh=ry;
    dl->AddRectFilled({p.x-hh*1.55f,p.y-hh*.40f},{p.x-hh*.55f,p.y+hh*.40f},rgb(kRcCore,235),hh*.12f);dl->AddQuadFilled({p.x-hh*.55f,p.y-hh*.10f},{p.x-hh*.25f,p.y-hh*.32f},{p.x-hh*.25f,p.y+hh*.32f},{p.x-hh*.55f,p.y+hh*.10f},rgb(kRcCore,235));
    rlabel({p.x+hh*.55f,p.y},"VIEW",hh*.62f);glowR(ab.first,ab.second,ry,kRcNeon,hot);sel_ring(i,p,rx,ry,false);return;}
   if(i==9||i==kSelect||i==kGfx||i==kFF){ // PAUSE (START in menus), SELECT, GFX, FF (2.2 MENU): neon pills
    const float rx=r*1.75f,ry=r;auto ab=pill(p,rx,ry,i==9?kRcOrange:kRcNeon,hot,kRcNeon);
    if(i==9&&driving!=0){for(int k=-1;k<=1;k+=2)dl->AddRectFilled({p.x+k*ry*.30f-ry*.13f,p.y-ry*.45f},{p.x+k*ry*.30f+ry*.13f,p.y+ry*.45f},color(255,255,245,240),ry*.05f);}
    else rlabel(p,i==9?"START":i==kSelect?"SELECT":i==kFF?">>":"GFX",ry*(i==kSelect?.62f:.78f));
    glowR(ab.first,ab.second,ry,i==9?kRcOrange:kRcNeon,hot);sel_ring(i,p,rx,ry,false);return;}
   if(i==3||i==13||i==5){ // SHIFT DOWN / SHIFT UP / BACK
    const bool back=i==5;disc(p,r,hot?(back?color(90,215,140,200):rgb(kRcNeon,200)):rgb(kRcGlass,140));
    if(back){const float g=r*.40f,t=std::max(2.f*u,r*.10f),yy=p.y-r*.12f;dl->AddTriangle({p.x,yy-g},{p.x-g,yy+g*.8f},{p.x+g,yy+g*.8f},color(90,215,140,255),t);rlabel({p.x,p.y+r*.58f},"BACK",r*.24f);
     for(int q=3;q>=1;q--){const int a=q==3?28:q==2?55:95;dl->AddCircle(p,r+q*1.6f*u,color(90,215,140,int(a*(hot?1.6f:1.f))),48,1.6f*u);}dl->AddCircle(p,r,color(90,215,140,255),48,(hot?2.6f:1.8f)*u);}
    else{chevron({p.x,p.y-r*.10f},r*.34f,r*.16f,r*.11f,i==13?0:1,rgb(kRcCore,235));rlabel({p.x,p.y+r*.50f},"SHIFT",r*.26f);glowC(p,r,kRcNeon,hot);}
    sel_ring(i,p,r,r,true);return;}
   if(i==kDPad){ // menu D-pad: navy glass cross, neon edge, lit arms, the card's disc in the middle
    const float t=r*.34f;dl->AddRectFilled({p.x-t,p.y-r+2*u},{p.x+t,p.y+r+3*u},color(4,8,30,120),3*u);dl->AddRectFilled({p.x-r,p.y-t+2*u},{p.x+r,p.y+t+3*u},color(4,8,30,120),3*u);
    dl->AddRectFilled({p.x-t,p.y-r},{p.x+t,p.y+r},rgb(kRcGlass,160),3*u);dl->AddRectFilled({p.x-r,p.y-t},{p.x+r,p.y+t},rgb(kRcGlass,160),3*u);
    if(buttons&8u)dl->AddRectFilled({p.x-t,p.y-r},{p.x+t,p.y-r*.05f},rgb(kRcNeon,200),3*u);if(buttons&4u)dl->AddRectFilled({p.x-t,p.y+r*.05f},{p.x+t,p.y+r},rgb(kRcNeon,200),3*u);
    if(buttons&1u)dl->AddRectFilled({p.x-r,p.y-t},{p.x-r*.05f,p.y+t},rgb(kRcNeon,200),3*u);if(buttons&2u)dl->AddRectFilled({p.x+r*.05f,p.y-t},{p.x+r,p.y+t},rgb(kRcNeon,200),3*u);
    for(int q=2;q>=1;q--){const float g=q*1.6f*u;const int a=q==2?55:95;dl->AddRect({p.x-t-g,p.y-r-g},{p.x+t+g,p.y+r+g},rgb(kRcNeon,a),3*u+g,0,1.6f*u);dl->AddRect({p.x-r-g,p.y-t-g},{p.x+r+g,p.y+t+g},rgb(kRcNeon,a),3*u+g,0,1.6f*u);}
    dl->AddRect({p.x-t,p.y-r},{p.x+t,p.y+r},rgb(kRcNeon,255),3*u,0,1.8f*u);dl->AddRect({p.x-r,p.y-t},{p.x+r,p.y+t},rgb(kRcNeon,255),3*u,0,1.8f*u);
    const float q=r*.66f,hh=r*.13f;const ImU32 ac=color(255,255,245,220);
    dl->AddTriangleFilled({p.x,p.y-q-hh},{p.x-hh,p.y-q+hh},{p.x+hh,p.y-q+hh},ac);dl->AddTriangleFilled({p.x,p.y+q+hh},{p.x+hh,p.y+q-hh},{p.x-hh,p.y+q-hh},ac);
    dl->AddTriangleFilled({p.x-q-hh,p.y},{p.x-q+hh,p.y+hh},{p.x-q+hh,p.y-hh},ac);dl->AddTriangleFilled({p.x+q+hh,p.y},{p.x+q-hh,p.y-hh},{p.x+q-hh,p.y+hh},ac);
    emblem(p,r*.25f,hot);sel_ring(i,p,r,r,false);return;}
  };
  // ---- 2.2 TOUCH: the per-game layout painter (touch_layouts.hpp Theme; ImGui shapes and the font already in the atlas; alpha from the opacity
  // setting). Charcoal glass bodies with a coloured rim (filled with that colour while pressed), the PlayStation symbol on the face buttons with the
  // action under it, a big D-pad with kunai-tip arrows and a shuriken hub, sticks with a moving cap. Used only by games with a layout row.
  const touchlayout::Layout* LY=lay();
  auto th=[&](int role,int a){const auto& t=LY->theme->rgb[role];return color(t[0],t[1],t[2],a);};
  auto ltext=[&](ImVec2 c0,const char* t,float fs,int a){if(!t||!t[0])return;const auto ex=ImGui::GetFont()->CalcTextSizeA(fs,10000,0,t);const ImVec2 at{c0.x-ex.x*.5f,c0.y-ex.y*.5f};
   const auto& w=LY->theme->rgb[touchlayout::kColText];dl->AddText(ImGui::GetFont(),fs,{at.x+u,at.y+u},IM_COL32(4,4,10,int(235*std::max(alpha,.6f))),t);
   dl->AddText(ImGui::GetFont(),fs,at,IM_COL32(w[0],w[1],w[2],int(a*std::max(alpha,.6f))),t);};
  const float capMin=.021f*size.y; // captions never below 2.1 % of the screen height (about 1.4 mm on a 20:9 phone)
  // 2.2 TOUCH parity pass: a caption may hold PlayStation symbols (bytes 1-4 = Cross, Circle, Square, Triangle; a chord button's "Square+Cross"),
  // drawn as the face buttons' shapes in their theme colours; a caption without them is drawn exactly as before (ltext).
  auto is_sym=[](char ch){return ch>=1&&ch<=4;};
  auto capw=[&](const char* t,float fs){float w=0.f;if(!t)return w;for(const char* s=t;*s;){if(is_sym(*s)){w+=fs*.86f;s++;continue;}const char* e=s;while(*e&&!is_sym(*e))e++;w+=ImGui::GetFont()->CalcTextSizeA(fs,10000,0,s,e).x;s=e;}return w;};
  auto ctext=[&](ImVec2 c0,const char* t,float fs,int a){if(!t||!t[0])return;bool sym=false;for(const char* s=t;*s;s++)sym=sym||is_sym(*s);if(!sym){ltext(c0,t,fs,a);return;}
   const auto& tw=LY->theme->rgb[touchlayout::kColText];const int al=int(a*std::max(alpha,.6f)),sa=int(235*std::max(alpha,.6f));
   const float hgt=ImGui::GetFont()->CalcTextSizeA(fs,10000,0,"X").y;float x=c0.x-capw(t,fs)*.5f;const float y=c0.y-hgt*.5f;
   for(const char* s=t;*s;){
    if(is_sym(*s)){const int k=*s-1;const float g=fs*.30f,lw=std::max(1.4f*u,fs*.11f);const auto& pc=LY->theme->rgb[touchlayout::kColCross+k];
     auto sym1=[&](ImVec2 q,ImU32 cl,float w2){if(k==0){dl->AddLine({q.x-g,q.y-g},{q.x+g,q.y+g},cl,w2);dl->AddLine({q.x-g,q.y+g},{q.x+g,q.y-g},cl,w2);}else if(k==1)dl->AddCircle(q,g,cl,20,w2);
      else if(k==2)dl->AddRect({q.x-g*.9f,q.y-g*.9f},{q.x+g*.9f,q.y+g*.9f},cl,0,0,w2);else dl->AddTriangle({q.x,q.y-g},{q.x-g,q.y+g*.8f},{q.x+g,q.y+g*.8f},cl,w2);};
     const ImVec2 o{x+fs*.43f,c0.y};sym1({o.x+u,o.y+u},IM_COL32(4,4,10,sa),lw+u);sym1(o,IM_COL32(pc[0],pc[1],pc[2],al),lw);x+=fs*.86f;s++;continue;}
    const char* e=s;while(*e&&!is_sym(*e))e++;
    dl->AddText(ImGui::GetFont(),fs,{x+u,y+u},IM_COL32(4,4,10,sa),s,e);dl->AddText(ImGui::GetFont(),fs,{x,y},IM_COL32(tw[0],tw[1],tw[2],al),s,e);
    x+=ImGui::GetFont()->CalcTextSizeA(fs,10000,0,s,e).x;s=e;}};
  auto lay_paint=[&](int i,ImVec2 p,float r,bool hot){
   namespace tl=touchlayout;const int row=layRow[size_t(i)];const tl::Slot* s=row>=0?&LY->slots[row]:nullptr;
   const int role=s?int(s->col):int(tl::kColSys);const char* label=s?s->label:controls[i].name;const char* cap=s?s->caption:"";if(!label)label="";
   if(i==kDPad){ // the big D-pad
    const float t=r*.36f,rr=5*u;const ImU32 glass=th(tl::kColGlass,185),edge=th(role,255),lit=th(role,200);
    dl->AddRectFilled({p.x-t,p.y-r+2*u},{p.x+t,p.y+r+3*u},color(4,4,10,120),rr);dl->AddRectFilled({p.x-r,p.y-t+2*u},{p.x+r,p.y+t+3*u},color(4,4,10,120),rr);
    dl->AddRectFilled({p.x-t,p.y-r},{p.x+t,p.y+r},glass,rr);dl->AddRectFilled({p.x-r,p.y-t},{p.x+r,p.y+t},glass,rr);
    if(buttons&8u)dl->AddRectFilled({p.x-t,p.y-r},{p.x+t,p.y-t},lit,rr);if(buttons&4u)dl->AddRectFilled({p.x-t,p.y+t},{p.x+t,p.y+r},lit,rr);
    if(buttons&1u)dl->AddRectFilled({p.x-r,p.y-t},{p.x-t,p.y+t},lit,rr);if(buttons&2u)dl->AddRectFilled({p.x+t,p.y-t},{p.x+r,p.y+t},lit,rr);
    dl->AddRect({p.x-t,p.y-r},{p.x+t,p.y+r},edge,rr,0,2.2f*u);dl->AddRect({p.x-r,p.y-t},{p.x+r,p.y+t},edge,rr,0,2.2f*u);
    dl->AddRectFilled({p.x-t+1.6f*u,p.y-t+1.6f*u},{p.x+t-1.6f*u,p.y+t-1.6f*u},glass); // the middle square without the crossing edges
    const float q=r*.70f,h=r*.15f;
    auto arrow=[&](unsigned bit,float dx,float dy){const ImVec2 tip{p.x+dx*(q+h),p.y+dy*(q+h)},b{p.x+dx*(q-h),p.y+dy*(q-h)};
     dl->AddTriangleFilled(tip,{b.x+dy*h,b.y+dx*h},{b.x-dy*h,b.y-dx*h},(buttons&bit)?IM_COL32(255,255,250,int(255*std::max(alpha,.7f))):th(tl::kColAccent2,235));};
    arrow(8,0,-1);arrow(4,0,1);arrow(1,-1,0);arrow(2,1,0);
    const float sr=r*.24f;ImVec2 pt[8];for(int k=0;k<8;k++){const float an=.78539816f*k,rk=(k%2)?sr*.36f:sr;pt[k]={p.x+std::cos(an)*rk,p.y+std::sin(an)*rk};}
    for(int k=0;k<8;k++)dl->AddTriangleFilled(p,pt[k],pt[(k+1)%8],th(role,hot?235:190));
    dl->AddCircleFilled(p,sr*.22f,glass,12);
    ctext({p.x,p.y+r*1.12f},cap,std::max(r*.17f,capMin),220);sel_ring(i,p,r,r,false);return;}
   if(i==kStick||i==kCStick){ // a stick: glass gate, rim, a cap that follows the thumb
    dl->AddCircleFilled({p.x,p.y+2*u},r+u,color(4,4,10,110),40);dl->AddCircleFilled(p,r,th(tl::kColGlass,170),40);
    dl->AddCircle(p,r,th(role,hot?255:220),40,(hot?2.8f:2.f)*u);dl->AddCircle(p,r*.62f,th(role,90),40,1.2f*u);
    for(int k=0;k<4;k++){const float an=.78539816f+k*1.5707963f;dl->AddLine({p.x+std::cos(an)*r*.70f,p.y+std::sin(an)*r*.70f},{p.x+std::cos(an)*r*.92f,p.y+std::sin(an)*r*.92f},th(role,170),1.6f*u);}
    const float vx=(i==kStick?sx:cx)/127.f,vy=(i==kStick?sy:cy)/127.f;const ImVec2 k0{p.x+vx*r*.54f,p.y-vy*r*.54f};
    dl->AddCircleFilled({k0.x,k0.y+2*u},r*.44f,color(4,4,10,120),32);dl->AddCircleFilled(k0,r*.42f,th(role,hot?235:175),32);dl->AddCircleFilled({k0.x-r*.12f,k0.y-r*.14f},r*.16f,color(255,255,255,70),16);
    {const float fs=std::max(r*.26f,capMin);ctext({p.x,p.y+r+fs*.75f},cap,fs,220);}sel_ring(i,p,r,r,true);return;}
   const ImVec2 a=shape(controls[i]);const float rx=r*a.x,ry=r*a.y;const bool round=a.x==a.y;
   const ImU32 rim=th(role,255),fill=hot?th(role,215):th(tl::kColGlass,175);
   if(round){dl->AddCircleFilled({p.x,p.y+2*u},r+u,color(4,4,10,110),40);dl->AddCircleFilled(p,r,fill,40);dl->AddCircle(p,r,rim,40,(hot?3.f:2.2f)*u);}
   else{const float rad=std::min(rx,ry);dl->AddRectFilled({p.x-rx-u,p.y-ry+2*u},{p.x+rx+u,p.y+ry+3*u},color(4,4,10,110),rad);dl->AddRectFilled({p.x-rx,p.y-ry},{p.x+rx,p.y+ry},fill,rad);
    dl->AddRect({p.x-rx,p.y-ry},{p.x+rx,p.y+ry},rim,rad,0,(hot?2.6f:2.f)*u);}
   if(is_face(i)&&!label[0]&&!sendLabel[i]){ // the PlayStation symbol (the ougi Command contest shows symbols) and the action under it
    const float g=r*.34f,w=std::max(2.2f*u,r*.11f);const ImU32 gc=hot?IM_COL32(255,255,250,255):rim;const ImVec2 q{p.x,p.y-r*.14f};
    auto glyph=[&](ImVec2 o,ImU32 col,float ww){if(i==2){dl->AddLine({o.x-g,o.y-g},{o.x+g,o.y+g},col,ww);dl->AddLine({o.x-g,o.y+g},{o.x+g,o.y-g},col,ww);}
     else if(i==3)dl->AddCircle(o,g,col,32,ww);else if(i==4)dl->AddRect({o.x-g*.9f,o.y-g*.9f},{o.x+g*.9f,o.y+g*.9f},col,0,0,ww);
     else dl->AddTriangle({o.x,o.y-g},{o.x-g,o.y+g*.8f},{o.x+g,o.y+g*.8f},col,ww);};
    glyph({q.x+u,q.y+u},IM_COL32(4,4,10,200),w+u);glyph(q,gc,w);
    {const float fs=std::max(r*.26f,capMin);const bool in=capw(cap,fs)<=1.55f*r;ctext({p.x,in?p.y+r*.52f:p.y+r+fs*.75f},cap,fs,235);}}
   else{const char* t=sendLabel[i]?sendLabel[i]:label; // a remapped button shows what it sends now (as every profile)
    if(round){const float fs=std::max(r*.26f,capMin);const bool in=capw(cap,fs)<=1.55f*r;
     ltext({p.x,p.y-((cap[0]&&in)?r*.12f:0.f)},t,r*(std::strlen(t)<=3?.55f:.38f),255);ctext({p.x,in?p.y+r*.45f:p.y+r+fs*.75f},cap,fs,220);}
    else{ltext({p.x,p.y},t,ry*(std::strlen(t)<=4?1.f:.80f),255);const float fs=std::max(ry*.62f,capMin);ctext({p.x,p.y+ry+fs*.75f},cap,fs,210);}}
   sel_ring(i,p,round?r:rx,round?r:ry,round);};
  for(int i=0;i<kSlots;i++){
   if(!in_play(i))continue;
   if(i==kFF&&!edit&&!ff_live())continue; // 2.2 MENU: fast-forward only where the renderer allows it
   if(!edit&&menu)continue;
   if(!edit&&!enabled&&i!=kBall&&!(i==kGfx&&gfxEnabled)&&!(i==kFF&&gfxEnabled))continue;
   const auto& c=controls[i];
   if(!edit&&!shown(i))continue;
   bool held=false;const Finger* heldBy=nullptr;
   for(const auto& f:fingers)if(f.used&&f.target==i){held=true;heldBy=&f;break;}
   bool pressed=(i==kSelect||i==kDPad||i==kGfx||!c.bit||send[i]!=c.bit)?held:(buttons&c.bit)!=0;if(i>=kCount)pressed=held; // macro buttons: held while their finger is down (a held chord/sequence is the engine's business)
   anim[i]+=((pressed?1.f:0.f)-anim[i])*ease;
   ImVec2 p{c.x*size.x,c.y*size.y};
   if((i==kStick||i==kCStick)&&heldBy&&!is_race())p={heldBy->ax*size.x,heldBy->ay*size.y}; // floating base follows the thumb (racing: the slider stays put)
   if(i==kDPad&&heldBy&&heldBy->floating)p={heldBy->ax*size.x,heldBy->ay*size.y}; // recentred pad follows its plant point
   float r=c.r*size.y*((i==kDPad||i==kStick||i==kCStick)?1.f:(1.f-.07f*anim[i]));
   if(edit&&!shown(i)){ // ghosted OFF control: tap in edit mode brings it back
    dl->AddCircle(p,std::max(r,10.f),IM_COL32(150,160,180,150),24,1.2f*u);sel_ring(i,p,std::max(r,10.f),std::max(r,10.f),true);
    const char* t=c.name[0]?c.name:(i==kStick?"STICK":"");
    if(t[0]){auto ex=ImGui::GetFont()->CalcTextSizeA(13.f*u,10000,0,t);dl->AddText(ImGui::GetFont(),13.f*u,{p.x-ex.x*.5f,p.y-ex.y*.5f},IM_COL32(180,190,205,190),t);}
    continue;
   }
   if(i==kBall){
    const bool active=held||menu||edit;
    if(diffLegacyBall){ // TEST ONLY: the 1.9 four-star ball, so the diff test can compare every other vertex with the pre-2.0 header
    dl->AddCircleFilled({p.x,p.y+2*u},r+u,IM_COL32(12,10,30,75),40);
    dl->AddCircleFilled(p,r,active?IM_COL32(255,180,57,205):IM_COL32(226,143,34,145),40);
    dl->AddCircleFilled({p.x-r*.14f,p.y-r*.20f},r*.76f,IM_COL32(255,208,96,active?85:48),40);
    dl->AddCircle(p,r,IM_COL32(255,223,132,205),40,1.3f*u);
    dl->AddCircleFilled({p.x-r*.34f,p.y-r*.42f},r*.15f,IM_COL32(255,247,208,135),16);
    for(int k=0;k<4;k++)star(dl,{p.x+(k%2?1:-1)*r*.29f,p.y+(k/2?1:-1)*r*.29f},r*.20f);
    }else{ // The menu key keeps its configurable resting opacity and long press.
     const IconLook& lk=kIconLooks[std::clamp(iconLook,0,2)];
     if(!active){if(lk.disc>0.f){dl->AddCircleFilled(p,r,IM_COL32(8,10,28,int(255*lk.disc*.55f)),40);dl->AddCircleFilled(p,r*.94f,IM_COL32(8,10,28,int(255*lk.disc*.45f)),40);}
      if(lk.rim>0.f)dl->AddCircle(p,r,IM_COL32(235,240,255,int(255*lk.rim)),40,1.3f*u);}
     const float k=active?.95f:std::clamp(std::max(alpha,lk.floor),.30f,.95f);
     eop::art::seal(*dl,p,r*.94f,k);
     if(active)dl->AddCircle(p,r+3*u,eop::art::mint,48,2.4f*u);
    }
    if(held&&!edit){ // long-press progress toward edit mode
     const float prog=heldBy?std::clamp(float((now()-heldBy->down)/.7),0.f,1.f):0;
     if(prog>0.05f)dl->AddCircle(p,r+3*u,rimHot,40,1.4f*u);
    }
    if(edit&&gesture.active&&gesture.control==i)dl->AddCircle(p,r+4*u,rimHot,40,1.6f*u);
    sel_ring(i,p,r,r,true);
    continue;
   }
   if(gamecube()&&!diffLegacyLook){
    using namespace eop;
    gc_touch::Surface pad{*dl,alpha,u};
    const auto a=shape(c);
    const auto heat=i==kFF&&ffActive ? 1.f : anim[i];
    const char* name=sendLabel[i]?sendLabel[i]:c.name;
    if(i==kStick||i==kCStick) {
     const bool cam=i==kCStick;
     pad.stick(p,r,(cam?cx:sx)/127.f,(cam?cy:sy)/127.f,heat,cam);
    } else if(i==kDPad) {
     pad.dpad(p,r,buttons);
    } else if((i==4||i==5)&&name&&std::strlen(name)==1) {
     pad.wing(p,r,i==4,heat,name);
    } else if(i==kFF) {
     pad.fastForward(p,r,heat);
    } else {
     const auto accent=i==2?art::mint:i==3?gc_touch::coral:i==6?gc_touch::orchid:
                       i==9?art::gold:i==kGfx?art::mint:gc_touch::frost;
     pad.key(p,r*a.x,r*a.y,accent,heat,name,i==2||i==3||i==6,i==7||i==8);
    }
    sel_ring(i,p,r*a.x,r*a.y,a.x==a.y&&i!=kDPad);
    continue;
   }
   if(is_race()){race_paint(i,p,r,anim[i]>.4f||(i==kFF&&ffActive),held);if(edit&&gesture.active&&gesture.control==i)dl->AddCircle({c.x*size.x,c.y*size.y},c.r*size.y*1.18f,rimHot,40,1.6f*u);continue;}
   if(LY){lay_paint(i,p,r,anim[i]>.4f||(i==kFF&&ffActive));if(edit&&gesture.active&&gesture.control==i)dl->AddCircle({c.x*size.x,c.y*size.y},c.r*size.y*1.18f,rimHot,40,1.6f*u);continue;} // 2.2 TOUCH
   ImU32 fill=(c.color&0x00ffffffu)|(ImU32(int((pressed?230:145)*alpha))<<24);
   auto a=shape(c);const float rx=r*a.x,ry=r*a.y;
   const bool pill=((i==4||i==5)&&!is_psp())||i==7||i==8||i==9||i==kSelect||i==kGfx||i==kFF;
   const bool hot=anim[i]>.4f||(i==kFF&&ffActive);
   ImU32 rim=hot?rimHot:rimRest;
   if(i==kSelect||i==kGfx||i==kFF){ // scouter glass lens: dark green glass (SELECT) / dark blue glass (GFX, FF), bright rim, scan lines
    const bool g=i==kGfx||i==kFF;
    dl->AddRectFilled({p.x-rx-u,p.y-ry+u},{p.x+rx+u,p.y+ry+3*u},navy,std::min(rx,ry));
    dl->AddRectFilled({p.x-rx,p.y-ry},{p.x+rx,p.y+ry},g?(hot?color(30,110,190,235):color(16,58,120,205)):(hot?color(24,140,74,235):color(14,92,52,205)),std::min(rx,ry));
    dl->AddRectFilled({p.x-rx+3*u,p.y-ry+2.5f*u},{p.x+rx-3*u,p.y-ry+4.5f*u},g?color(180,220,255,70):color(170,255,200,70),2*u);
    for(float fy=-.45f;fy<=.5f;fy+=.45f)dl->AddLine({p.x-rx+4*u,p.y+fy*ry},{p.x+rx-4*u,p.y+fy*ry},g?color(130,190,255,55):color(120,255,170,55),u);
    dl->AddRect({p.x-rx,p.y-ry},{p.x+rx,p.y+ry},hot?rimHot:(g?color(110,190,255,235):color(90,255,150,235)),std::min(rx,ry),0,(hot?2.f:1.3f)*u);
   }else if(pill){ // a pill: one-tone body, top highlight, gold rim (X/Y/L/R/START); the two-tone Capsule Corp half and seam only for the test
    const float rad=std::min(rx,ry);
    dl->AddRectFilled({p.x-rx-u,p.y-ry+u},{p.x+rx+u,p.y+ry+3*u},navy,rad);
    dl->AddRectFilled({p.x-rx,p.y-ry},{p.x+rx,p.y+ry},i==9?(hot?color(255,168,34,240):color(232,138,28,215)):fill,rad);
    if(diffLegacyLook){dl->AddRectFilled({p.x,p.y-ry},{p.x+rx,p.y+ry},color(255,244,214,hot?120:80),rad); // pale capsule half
    dl->AddRectFilled({p.x-1.2f*u,p.y-ry+u},{p.x+1.2f*u,p.y+ry-u},gold,1.2f*u);} // seam band
    dl->AddRectFilled({p.x-rx+3*u,p.y-ry+2*u},{p.x+rx-3*u,p.y-ry+4*u},color(255,255,240,65),2*u);
    dl->AddRect({p.x-rx,p.y-ry},{p.x+rx,p.y+ry},rim,rad,0,(hot?2.f:1.3f)*u);
   }else if(i==kDPad){ // navy cross, gold edge, per-direction orange arm light, a plain centre
    const ImU32 body=hot?color(52,66,118,235):color(36,48,88,215),lit=color(255,150,30,190);
    dl->AddRectFilled({p.x-r*.34f,p.y-r+2*u},{p.x+r*.34f,p.y+r+2*u},navy,3*u);
    dl->AddRectFilled({p.x-r,p.y-r*.34f+2*u},{p.x+r,p.y+r*.34f+2*u},navy,3*u);
    dl->AddRectFilled({p.x-r*.34f,p.y-r},{p.x+r*.34f,p.y+r},body,3*u);
    dl->AddRectFilled({p.x-r,p.y-r*.34f},{p.x+r,p.y+r*.34f},body,3*u);
    if(buttons&8u)dl->AddRectFilled({p.x-r*.34f,p.y-r},{p.x+r*.34f,p.y-r*.05f},lit,3*u);
    if(buttons&4u)dl->AddRectFilled({p.x-r*.34f,p.y+r*.05f},{p.x+r*.34f,p.y+r},lit,3*u);
    if(buttons&1u)dl->AddRectFilled({p.x-r,p.y-r*.34f},{p.x-r*.05f,p.y+r*.34f},lit,3*u);
    if(buttons&2u)dl->AddRectFilled({p.x+r*.05f,p.y-r*.34f},{p.x+r,p.y+r*.34f},lit,3*u);
    dl->AddRect({p.x-r*.34f,p.y-r},{p.x+r*.34f,p.y+r},rim,3*u,0,1.2f*u);
    dl->AddRect({p.x-r,p.y-r*.34f},{p.x+r,p.y+r*.34f},rim,3*u,0,1.2f*u);
    if(diffLegacyLook)dragon_sphere(p,r*.27f,1,hot,gold);else{dl->AddCircleFilled(p,r*.27f,color(18,26,52,225),24);dl->AddCircle(p,r*.27f,hot?rimHot:rimRest,24,1.4f*u);}
    const float q=r*.64f,h=r*.13f;
    auto arm=[&](unsigned bit,ImVec2 t,ImVec2 l,ImVec2 rr2){dl->AddTriangleFilled(t,l,rr2,(buttons&bit)?IM_COL32(255,214,90,int(255*std::max(alpha,.65f))):rimRest);};
    arm(8,{p.x,p.y-q-h},{p.x-h,p.y-q+h},{p.x+h,p.y-q+h});
    arm(4,{p.x,p.y+q+h},{p.x-h,p.y+q-h},{p.x+h,p.y+q-h});
    arm(1,{p.x-q-h,p.y},{p.x-q+h,p.y-h},{p.x-q+h,p.y+h});
    arm(2,{p.x+q+h,p.y},{p.x+q-h,p.y-h},{p.x+q-h,p.y+h});
   }else if(i==kStick||i==kCStick){ // scouter gate: navy octagon/ring, green glass (main) or gold (C) rim, cardinal ticks
    const int seg=i==0?8:40;
    dl->AddCircleFilled({p.x,p.y+2*u},r+u,navy,seg);
    dl->AddCircleFilled(p,r,color(18,28,58,205),seg);
    dl->AddCircleFilled(p,r*.80f,i==0?color(16,80,48,90):color(120,90,20,80),seg);
    dl->AddCircle(p,r,hot?rimHot:(i==0?color(90,255,150,225):gold),seg,(hot?2.2f:1.5f)*u);
    dl->AddCircle(p,r*.80f,color(230,240,255,80),seg,u);
    for(int k=0;k<4;k++){const float an=k*1.5707963f;dl->AddLine({p.x+std::cos(an)*r*.82f,p.y+std::sin(an)*r*.82f},{p.x+std::cos(an)*r*.97f,p.y+std::sin(an)*r*.97f},rimRest,1.4f*u);}
   }else{ // face buttons + Z: plain round buttons with the identity rim colour and their letter / PlayStation symbol
    ImU32 base=c.color;
    if(is_psp()&&i>=2&&i<=5){static const ImU32 sym[4]={IM_COL32(110,150,235,255),IM_COL32(235,80,80,255),IM_COL32(230,130,200,255),IM_COL32(90,215,140,255)};base=sym[i-2];} // PSP symbol colours
    const ImU32 identity=(base&0x00ffffffu)|(ImU32(int(240*std::max(alpha,.6f)))<<24);
    if(diffLegacyLook)dragon_sphere(p,r,is_psp()?0:kStars[i],hot,identity);else plain_round(p,r,hot,identity);
    if(is_psp()&&i>=2&&i<=5&&!sendLabel[i]){ // PlayStation symbol drawn in the identity colour (white on the filled button while pressed; no glyph font needed)
     const float g=r*.46f,th=std::max(2.2f*u,r*.11f);const ImU32 sc2=(base&0x00ffffffu)|(ImU32(255)<<24),dk=IM_COL32(10,22,64,230);
     auto glyph=[&](ImVec2 q,ImU32 col,float w){
      if(i==2){dl->AddLine({q.x-g,q.y-g},{q.x+g,q.y+g},col,w);dl->AddLine({q.x-g,q.y+g},{q.x+g,q.y-g},col,w);}
      else if(i==3)dl->AddCircle(q,g,col,32,w);
      else if(i==4)dl->AddRect({q.x-g*.9f,q.y-g*.9f},{q.x+g*.9f,q.y+g*.9f},col,0,0,w);
      else dl->AddTriangle({q.x,q.y-g},{q.x-g,q.y+g*.8f},{q.x+g,q.y+g*.8f},col,w);};
     glyph({p.x+u,p.y+u},dk,th+u);glyph(p,(hot&&!diffLegacyLook)?IM_COL32(255,255,250,255):sc2,th);}
   }
   if(edit&&gesture.active&&gesture.control==i)dl->AddCircle({c.x*size.x,c.y*size.y},c.r*size.y*1.18f,rimHot,40,1.6f*u);
   sel_ring(i,p,i==kDPad?r:rx,i==kDPad?r:ry,!(pill||i==kDPad));
   if(i==kStick||i==kCStick){ // cap: a plain grey cap (main) / the GameCube's yellow C cap
    float x=(i==0?sx:cx)/127.f,y=(i==0?sy:cy)/127.f;
    ImVec2 cap{p.x+x*r*.54f,p.y-y*r*.54f};
    if(i==0){if(diffLegacyLook)dragon_sphere(cap,r*.43f,0,hot,gold);else{dl->AddCircleFilled({cap.x,cap.y+2*u},r*.44f,navy,32);
     dl->AddCircleFilled(cap,r*.43f,hot?color(226,232,246,245):color(176,186,214,225),32);dl->AddCircleFilled({cap.x-r*.13f,cap.y-r*.15f},r*.28f,color(255,255,255,70),24);
     dl->AddCircle(cap,r*.43f,rim,32,(hot?2.f:1.2f)*u);}}
    else{dl->AddCircleFilled({cap.x,cap.y+2*u},r*.44f,navy,32);
     dl->AddCircleFilled(cap,r*.43f,hot?color(255,226,80,245):color(250,207,64,230),32);
     dl->AddCircleFilled({cap.x-r*.13f,cap.y-r*.15f},r*.28f,color(255,246,190,90),24);
     dl->AddCircle(cap,r*.43f,rim,32,(hot?2.f:1.2f)*u);}
    p=cap;
   }
   if((c.name[0]&&i!=kDPad&&!(is_psp()&&i>=2&&i<=5&&!sendLabel[i]))||sendLabel[i]){
    const char* text=sendLabel[i]?sendLabel[i]:c.name; // remapped: show what the button now sends (the shape keeps its slot)
    float font=((i==9||i==kSelect||i==kGfx||i==kFF)?12.5f:((i>=kCount||sendLabel[i])&&std::strlen(text)>2)?15.f:23.f)*size.y/720.f;auto extent=ImGui::GetFont()->CalcTextSizeA(font,10000,0,text);
    ImVec2 at{p.x-extent.x*.5f,p.y-extent.y*.5f};
    dl->AddText(ImGui::GetFont(),font,{at.x+u,at.y+u},color(10,22,64,245),text);
    dl->AddText(ImGui::GetFont(),font,at,IM_COL32(255,255,245,int(255*std::max(alpha,.60f))),text);
   }
  }
  if(!edit&&!menu&&hud_on()&&info_native()){ // T1 info block (RP5: 3 rows top left; letterboxed: one strip in the top bar)
   auto ms=[](int v,char* o,size_t n){if(v<0)std::snprintf(o,n,"-'--\"---");else std::snprintf(o,n,"%d'%02d\"%03d",v/60000,(v/1000)%60,v%1000);};
   char pos[16],lap[16],lt[16],tt[16],bt[16];std::snprintf(pos,sizeof pos,"%d/%d",race.position,race.cars);
   if(race.valid&touchhud::kLapV){if(race.laps>0)std::snprintf(lap,sizeof lap,"%d/%d",race.lap,race.laps);else std::snprintf(lap,sizeof lap,"%d",race.lap);}else std::snprintf(lap,sizeof lap,"-");
   ms(race.lap_ms,lt,sizeof lt);ms(race.total_ms,tt,sizeof tt);ms(race.record_ms,bt,sizeof bt);
   struct Cell{const char* label;const char* v;bool big;};
   auto cells=[&](ImVec2 a0,ImVec2 a1,std::initializer_list<Cell> cs){const float hh=a1.y-a0.y,ww=(a1.x-a0.x)/float(cs.size());
    dl->AddRectFilled(a0,a1,rgb(kRcGlass,160),hh*.5f);glowR(a0,a1,hh*.5f,kRcNeon,false);int k=0;
    for(const auto& c:cs){const float cx=a0.x+ww*(k+.5f);rlabel({cx,a0.y+hh*.25f},c.label,hh*.22f);
     seg_text(dl,{cx,a0.y+hh*.66f},hh*(c.big?.42f:.32f),c.v,IM_COL32(235,250,255,int(255*std::max(alpha,.85f))),0,1); // no glow pass for the small digits
     if(k)dl->AddLine({a0.x+ww*k,a0.y+hh*.2f},{a0.x+ww*k,a1.y-hh*.2f},rgb(kRcNeon,120),1.5f*u);k++;}};
   const float X0=hbX*size.x,Y0=hbY*size.y,W0=hbW*size.x,H0=hbH*size.y;
   if(hbStrip)cells({X0,Y0},{X0+W0,Y0+H0},{{"POS",pos,true},{"LAP",lap,false},{"TIME",lt,false},{"TOTAL",tt,false},{"BEST",bt,false}});
   else{const float rh=(H0-2.f*14.f*u)/3.f;cells({X0,Y0},{X0+W0,Y0+rh},{{"POS",pos,true},{"LAP",lap,false}});
    cells({X0,Y0+rh+14.f*u},{X0+W0,Y0+2*rh+14.f*u},{{"TIME",lt,false},{"TOTAL",tt,false}});cells({X0,Y0+2*rh+28.f*u},{X0+W0*.5f,Y0+H0},{{"BEST",bt,false}});}
  }
  if(edit){
   static const char* labels[3]={"DONE","CANCEL","RESET LAYOUT"};
   for(int i=0;i<3;i++){ImVec2 mn,mx;pill_rect(i,size,mn,mx);
    dl->AddRectFilled(mn,mx,i==0?IM_COL32(18,80,60,230):IM_COL32(10,22,64,230),8*u);
    dl->AddRect(mn,mx,rimHot,8*u,0,1.4f*u);
    auto ex=ImGui::GetFont()->CalcTextSizeA(15.f*u,10000,0,labels[i]);
    dl->AddText(ImGui::GetFont(),15.f*u,{(mn.x+mx.x-ex.x)*.5f,(mn.y+mx.y-ex.y)*.5f},IM_COL32(255,255,245,255),labels[i]);}
   if(has_variants()){ // 2.2 TOUCH: LAYOUT pill: tap = the game's next layout (each keeps its own saved edits)
    ImVec2 mn,mx;variant_pill_rect(size,mn,mx);dl->AddRectFilled(mn,mx,IM_COL32(10,22,64,235),10*u);dl->AddRect(mn,mx,rimHot,10*u,0,1.6f*u);
    char lb[80];std::snprintf(lb,sizeof lb,"LAYOUT %d/%d: %s   >",layVariant+1,gameLay->count,profile_name());auto ex=ImGui::GetFont()->CalcTextSizeA(15.f*u,10000,0,lb);
    dl->AddText(ImGui::GetFont(),15.f*u,{(mn.x+mx.x-ex.x)*.5f,(mn.y+mx.y-ex.y)*.5f},IM_COL32(255,255,245,255),lb);}
   if(is_psp()&&face_grid()){ // face-button panel
    ImVec2 fmn[kFBtns],fmx[kFBtns];face_panel_layout(size,fmn,fmx);
    dl->AddRectFilled({fmn[0].x-8*u,fmn[0].y-6*u},{fmx[2].x+8*u,fmx[2].y+6*u},IM_COL32(6,12,40,175),10*u);
    auto tc=[&](ImVec2 mn,ImVec2 mx,float fs,const char* t,ImU32 col,float dy=0){auto e2=ImGui::GetFont()->CalcTextSizeA(fs*u,10000,0,t);dl->AddText(ImGui::GetFont(),fs*u,{(mn.x+mx.x-e2.x)*.5f,(mn.y+mx.y-e2.y)*.5f+dy},col,t);};
    dl->AddRectFilled(fmn[0],fmx[0],faceLock?IM_COL32(18,80,60,235):IM_COL32(24,30,52,215),8*u);dl->AddRect(fmn[0],fmx[0],rimHot,8*u,0,1.4f*u);
    const float hh=fmx[0].y-fmn[0].y;
    tc(fmn[0],fmx[0],11.f,"FACE BUTTONS",IM_COL32(255,214,120,255),-.24f*hh);tc(fmn[0],fmx[0],15.f,faceLock?"LOCKED GRID":"SEPARATE",IM_COL32(255,255,245,255),.14f*hh);
    for(int b=kFSpace;b<=kFSize;b++){
     const float t=b==kFSpace?(faceK-kFaceKMin)/(kFaceKMax-kFaceKMin):(face_r()-kFaceRMin)/(kFaceRMax-kFaceRMin);
     const bool dim=!faceLock;const ImVec2 a=fmn[b],z=fmx[b];const float cy=(a.y+z.y)*.5f+.12f*hh;
     dl->AddRectFilled(a,z,IM_COL32(18,30,76,dim?120:225),8*u);dl->AddRect(a,z,dim?IM_COL32(110,120,150,150):rimRest,8*u,0,1.2f*u);
     char lb[40];if(b==kFSpace)std::snprintf(lb,sizeof lb,"SPACING  %.2fx",faceK);else std::snprintf(lb,sizeof lb,"SIZE  %.1f%%",face_r()*100.f);
     tc(a,z,12.f,lb,dim?IM_COL32(150,155,175,200):IM_COL32(255,255,245,255),-.27f*hh);
     const float x0=a.x+10.f,x1=z.x-10.f;
     dl->AddRectFilled({x0,cy-2.5f*u},{x1,cy+2.5f*u},IM_COL32(110,125,170,dim?120:230),2*u);
     dl->AddCircleFilled({x0+(x1-x0)*std::clamp(t,0.f,1.f),cy},hh*.17f,fpanel.active&&fpanel.btn==b?IM_COL32(255,170,40,255):IM_COL32(255,200,90,dim?120:240),20);}
   }
   const char* banner="DRAG: MOVE  -  TAP: SELECT  -  PINCH ANYWHERE or +/-: SIZE  -  TAP SELECTED AGAIN: SHOW/HIDE";
   auto ex=ImGui::GetFont()->CalcTextSizeA(13.f*u,10000,0,banner);
   dl->AddText(ImGui::GetFont(),13.f*u,{(size.x-ex.x)*.5f,size.y*.238f},IM_COL32(120,200,255,235),banner); // under the SIZE panel, between the L/R buttons
   // ---- SIZE panel: selected control (-/+/SHOW-HIDE) and ALL BUTTONS (-/slider/+) ----
   edit_tick(now(),size);
   ImVec2 pmn[kPanelBtns],pmx[kPanelBtns],lmn,lmx,amn,amx;panel_layout(size,pmn,pmx,lmn,lmx,amn,amx);
   const bool has=selected>=0&&selected<kSlots&&in_play(selected);
   auto text_c=[&](ImVec2 mn,ImVec2 mx,float fs,const char* t,ImU32 col,float dy=0){auto e2=ImGui::GetFont()->CalcTextSizeA(fs*u,10000,0,t);dl->AddText(ImGui::GetFont(),fs*u,{(mn.x+mx.x-e2.x)*.5f,(mn.y+mx.y-e2.y)*.5f+dy},col,t);};
   dl->AddRectFilled({pmn[kPSelMinus].x-8*u,pmn[kPSelMinus].y-6*u},{pmx[kPAllPlus].x+8*u,pmx[kPAllPlus].y+6*u},IM_COL32(6,12,40,175),10*u);
   auto button=[&](int b,const char* t,bool on){
    const bool down=panel.active&&panel.btn==b;
    dl->AddRectFilled(pmn[b],pmx[b],down?IM_COL32(255,170,40,235):on?IM_COL32(18,40,100,235):IM_COL32(24,30,52,200),8*u);
    dl->AddRect(pmn[b],pmx[b],on?rimHot:IM_COL32(110,120,150,170),8*u,0,1.4f*u);
    text_c(pmn[b],pmx[b],(t[1]?15.f:26.f),t,on?IM_COL32(255,255,245,255):IM_COL32(150,155,175,200));};
   button(kPSelMinus,"-",has);button(kPSelPlus,"+",has);
   button(kPVis,has&&controls[selected].visible?"HIDE":"SHOW",has&&selected!=kBall);
   button(kPAllMinus,"-",true);button(kPAllPlus,"+",true);
   dl->AddRectFilled(lmn,lmx,IM_COL32(10,22,64,225),8*u);dl->AddRect(lmn,lmx,has?IM_COL32(120,235,255,235):IM_COL32(110,120,150,170),8*u,0,1.4f*u);
   if(has){
    const auto& c=controls[selected];char nm[24],sz[24];
    const char* base=selected==kGfx?"GRAPHICS":selected==kFF?"FAST-FORWARD":c.name[0]?c.name:selected==kStick?"STICK":selected==kCStick?"C-STICK":selected==kDPad?"D-PAD":selected==kBall?"MENU":"?";
    if(selected==kCStick)base="C-STICK";
    if(is_psp()&&is_face(selected)){static const char* pn[4]={"CROSS","CIRCLE","SQUARE","TRIANGLE"};base=pn[selected-2];}
    std::snprintf(nm,sizeof nm,"%s",base);std::snprintf(sz,sizeof sz,"SIZE %.1f%%",c.r*100.f);
    text_c(lmn,lmx,14.f,nm,IM_COL32(255,255,245,255),-.22f*(lmx.y-lmn.y));text_c(lmn,lmx,13.f,sz,IM_COL32(255,214,120,255),.04f*(lmx.y-lmn.y));
    const float t=std::clamp((c.r-kMinR[selected])/(lim_max(selected)-kMinR[selected]),0.f,1.f),bx0=lmn.x+8*u,bx1=lmx.x-8*u,by=lmx.y-9*u;
    dl->AddRectFilled({bx0,by},{bx1,by+4*u},IM_COL32(60,70,110,220),2*u);dl->AddRectFilled({bx0,by},{bx0+(bx1-bx0)*t,by+4*u},IM_COL32(120,235,255,240),2*u);
   }else text_c(lmn,lmx,12.f,"TAP A BUTTON",IM_COL32(150,155,175,220));
   dl->AddRectFilled(amn,amx,IM_COL32(10,22,64,225),8*u);dl->AddRect(amn,amx,rimRest,8*u,0,1.2f*u);
   text_c(amn,amx,12.f,"ALL",IM_COL32(255,255,245,255),-.2f*(amx.y-amn.y));text_c(amn,amx,12.f,"BUTTONS",IM_COL32(255,214,120,255),.18f*(amx.y-amn.y));
   {const ImVec2 a=pmn[kPSlider],b=pmx[kPSlider];const float cy=(a.y+b.y)*.5f;
    dl->AddRectFilled(a,b,IM_COL32(18,30,76,225),8*u);dl->AddRect(a,b,rimRest,8*u,0,1.2f*u);
    dl->AddRectFilled({a.x+12*u,cy-2.5f*u},{b.x-12*u,cy+2.5f*u},IM_COL32(110,125,170,230),2*u);
    const float lo=std::log(kAllMin),hi=std::log(kAllMax),t=(std::log(std::clamp(panel.factor,kAllMin,kAllMax))-lo)/(hi-lo),kx=a.x+12*u+(b.x-a.x-24*u)*t;
    dl->AddLine({(a.x+b.x)*.5f,a.y+8*u},{(a.x+b.x)*.5f,b.y-8*u},IM_COL32(255,255,255,70),1.2f*u); // x1.00 centre mark
    dl->AddCircleFilled({kx,cy},(b.y-a.y)*.30f,panel.active&&panel.btn==kPSlider?IM_COL32(255,170,40,255):IM_COL32(255,200,90,240),24);
    if(panel.active&&panel.btn==kPSlider){char fb[16];std::snprintf(fb,sizeof fb,"x%.2f",panel.factor);auto e3=ImGui::GetFont()->CalcTextSizeA(14.f*u,10000,0,fb);dl->AddText(ImGui::GetFont(),14.f*u,{kx-e3.x*.5f,a.y-e3.y-4*u},IM_COL32(255,236,170,255),fb);}}
  }
 }
};
}
