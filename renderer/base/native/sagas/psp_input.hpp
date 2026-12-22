// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Shared PSP touch and desktop gamepad/keyboard input.
// This header is independent of ImGui and SDL except for
// the optional SDL mapping table at the bottom (plain ints, no SDL types).
//
// One macro engine serves every source. A macro is either
//   * Hold:     a chord OR-ed into the pad for as long as any source holds it, or
//   * Sequence: a list of {mask, fields} steps started by a press edge and
//               played one step per emulated FIELD (never wall clock). A
//               mask of 0 is a gap. A press while the sequence runs is ignored.
// next_field() is called exactly once per emulated field by the host and
// returns the pad for that field, so the same source states and the same
// field count give the same guest pad mask on every platform.
#include <array>
#include <cstdint>
#include <algorithm>
namespace nimbus::sagas::psp {
// sceCtrl button bits (host-n6/nimbus_psp_machine.h; HOME is never passed).
enum : std::uint32_t {
 SELECT=0x1,START=0x8,UP=0x10,RIGHT=0x20,DOWN=0x40,LEFT=0x80,
 LTRIGGER=0x100,RTRIGGER=0x200,TRIANGLE=0x1000,CIRCLE=0x2000,CROSS=0x4000,SQUARE=0x8000,
 kAllButtons=SELECT|START|UP|RIGHT|DOWN|LEFT|LTRIGGER|RTRIGGER|TRIANGLE|CIRCLE|CROSS|SQUARE};
// Layout-identical to NimbusPspPad (8 bytes, also the netplay wire unit).
struct Pad {std::uint32_t buttons=0;std::uint8_t lx=128,ly=128,flags=0,reserved=0;};
static_assert(sizeof(Pad)==8,"Pad must match NimbusPspPad");
inline bool operator==(const Pad& a,const Pad& b){return a.buttons==b.buttons&&a.lx==b.lx&&a.ly==b.ly&&a.flags==b.flags;}

struct Step {std::uint32_t mask;std::uint16_t fields;};
struct Macro {
 const char* name;        // on-screen label (<=3 chars so it fits a round button)
 const char* what;        // one-line meaning (CONTROLS.md)
 bool hold;               // true: chord while held; false: sequence on press edge
 std::uint32_t chord;     // hold macros
 std::array<Step,4> steps;// sequence macros (fields==0 ends the list)
};
enum MacroId : int {
 kMacroDragonDash=0,kMacroTransport,kMacroUnion,kMacroQuickUp,kMacroQuickDown,kMacroTaunt,
 kMacroHoverUp,kMacroHoverDown,kMacroFuse,kMacroTarget,kMacroSelectTap,kMacroCount};
// Rows are verified against the game's Training > Battle Guide (controls-verify/
// CONTROLS-VERIFIED.md) except TGT, which stays an unverified placeholder.
// There is no Dash macro: dash is plain Cross. The table is data: change a row, not code.
inline constexpr std::array<Macro,kMacroCount> kMacros{{
 {"DDS","Dragon Dash: L+Cross (player holds a nub direction)",true,LTRIGGER|CROSS,{}},
 {"TPT","Instant transport: Circle+Triangle",true,CIRCLE|TRIANGLE,{}},
 {"UAB","Union ability: L+Circle (player holds nub down)",true,LTRIGGER|CIRCLE,{}},
 {"QUP","Quick ascend: L+D-pad Up",true,LTRIGGER|UP,{}},
 {"QDN","Quick descend: L+D-pad Down",true,LTRIGGER|DOWN,{}},
 // Taunt = double-tap L. Fixed timing in emulated fields (never wall clock): L 4 fields, gap 4, L 4 (12 fields, ~200 ms at 60 Hz).
 {"TNT","Taunt: L double tap (4/4/4 fields)",false,0,{{{LTRIGGER,4},{0,4},{LTRIGGER,4},{0,0}}}},
 {"UP","Hover up / ascend: D-pad Up",true,UP,{}},
 {"DN","Hover down / descend: D-pad Down",true,DOWN,{}},
 {"FUS","Fusion: L+Select (player adds nub up for Potara)",true,LTRIGGER|SELECT,{}},
 {"TGT","Switch target: R tap (UNVERIFIED placeholder; the guide shows no target-switch button)",false,0,{{{RTRIGGER,3},{0,0},{0,0},{0,0}}}},
 {"SEL","Select tap",false,0,{{{SELECT,4},{0,0},{0,0},{0,0}}}},
}};
// Right-stick option: direction bit (1 left, 2 right, 4 down, 8 up; the touch
// D-pad convention) -> macro, or -1. Order of this table: left,right,down,up.
inline constexpr std::array<int,4> kRightStickMacro{{-1,kMacroTarget,kMacroHoverDown,kMacroHoverUp}};

// Edge/zone quantiser for analog inputs used by both touch and gamepad.
// nx right+, ny up+, both -1..1. Same thresholds as the GBA stick->D-pad.
inline unsigned analog_to_dir(float nx,float ny){
 const float ax=nx<0?-nx:nx,ay=ny<0?-ny:ny;
 bool h=ax>.35f,v=ay>.35f;
 if(!h&&!v)return 0;
 if(h!=v){const float mn=h?ay:ax,mj=h?ax:ay;if(mn>.20f&&mn>.45f*mj)h=v=true;}
 unsigned b=0;if(h)b|=nx<0?1u:2u;if(v)b|=ny<0?4u:8u;return b;
}
// dir bits (1 L,2 R,4 D,8 U) -> PSP d-pad bits.
inline std::uint32_t dir_to_dpad(unsigned d){
 std::uint32_t m=0;if(d&1)m|=LEFT;if(d&2)m|=RIGHT;if(d&4)m|=DOWN;if(d&8)m|=UP;return m;
}
// Analog -127..127 (up+) -> PSP 0..255 (128 centre, y down). 0 maps to exactly 128.
inline std::uint8_t axis_x(int v){return std::uint8_t(std::clamp(128+v,0,255));}
inline std::uint8_t axis_y(int v){return std::uint8_t(std::clamp(128-v,0,255));}

class Engine {
 public:
  static constexpr int kSources=2; // 0 touch, 1 gamepad/keyboard
  struct Source {std::uint32_t buttons=0;int sx=0,sy=0;std::uint32_t macros=0;};
  void set_source(int s,std::uint32_t buttons,int sx,int sy,std::uint32_t heldMacros){
   Source& n=src_[s];
   const std::uint32_t rise=heldMacros&~n.macros;
   n.buttons=buttons&kAllButtons;n.sx=std::clamp(sx,-127,127);n.sy=std::clamp(sy,-127,127);n.macros=heldMacros;
   for(int m=0;m<kMacroCount;m++)if((rise>>m)&1u&&!kMacros[m].hold)trigger(m);
  }
  void clear_source(int s){set_source(s,0,0,0,0);}
  void trigger(int m){if(m<0||m>=kMacroCount||kMacros[m].hold)return;State& st=seq_[m];if(st.active)return;st.active=true;st.step=0;st.left=kMacros[m].steps[0].fields;}
  bool running(int m)const{return seq_[m].active;}
  // One call per emulated field. Pad of THIS field, then sequences advance.
  Pad next_field(){
   Pad p;std::uint32_t b=0;int sx=0,sy=0;std::uint32_t held=0;
   for(const Source& s:src_){b|=s.buttons;held|=s.macros;
    if((s.sx*s.sx+s.sy*s.sy)>(sx*sx+sy*sy)){sx=s.sx;sy=s.sy;}} // strongest deflection wins; ties keep source 0
   for(int m=0;m<kMacroCount;m++){
    if(kMacros[m].hold){if((held>>m)&1u)b|=kMacros[m].chord;}
    else if(seq_[m].active){b|=kMacros[m].steps[seq_[m].step].mask;}
   }
   p.buttons=b;p.lx=axis_x(sx);p.ly=axis_y(sy);p.flags=navOn_?kPadFlagStickNav:0;
   for(int m=0;m<kMacroCount;m++)if(!kMacros[m].hold&&seq_[m].active){
    State& st=seq_[m];if(st.left>0)st.left--;
    if(st.left==0){st.step++;if(st.step>=4||kMacros[m].steps[st.step].fields==0)st.active=false;else st.left=kMacros[m].steps[st.step].fields;}}
   return p;
  }
  void reset(){src_={};seq_={};}
  // TOUCH17: "stick also navigates menus". The renderer only REQUESTS it (Pad.flags bit0 = kPadFlagStickNav); the HOST turns the stick into D-pad presses (with key
  // repeat in emulated fields) when its per-game guard says no fight is running (host-n6/nimbushost_psp_nav.h) and clears the flag before the guest sees the pad.
  static constexpr std::uint8_t kPadFlagStickNav=1;
  void set_nav(bool on){navOn_=on;}
 private:
  struct State {bool active=false;int step=0,left=0;};
  std::array<Source,kSources> src_{};
  std::array<State,kMacroCount> seq_{};
  bool navOn_=false;
};

// ---- Desktop defaults (documented in CONTROLS.md) -------------------------
// Plain integers so this header needs no SDL: values are the SDL3 gamepad
// button / axis numbers (SDL_GamepadButton, SDL_GamepadAxis) and the keyboard
// rows use SDL3 scancode numbers; the host adapter feeds them to Engine.
// SDL3: SOUTH=0 EAST=1 WEST=2 NORTH=3 BACK=4 GUIDE=5 START=6 LSTICK=7 RSTICK=8
//       LSHOULDER=9 RSHOULDER=10 DPAD_UP=11 DOWN=12 LEFT=13 RIGHT=14.
struct PadBinding {int button;std::uint32_t psp;int macro;}; // psp mask or macro (-1)
inline constexpr std::array<PadBinding,15> kGamepadMap{{
 {0,CROSS,-1},{1,CIRCLE,-1},{2,SQUARE,-1},{3,TRIANGLE,-1},
 {4,SELECT,-1},{6,START,-1},{9,LTRIGGER,-1},{10,RTRIGGER,-1},
 {11,UP,-1},{12,DOWN,-1},{13,LEFT,-1},{14,RIGHT,-1},
 {7,0,kMacroTaunt},    // left stick click: taunt (L double tap)
 {8,0,kMacroUnion},    // right stick click: union ability (L+Circle)
 {5,0,-1}}};           // guide: menu, never passed to the game
// Analog triggers (SDL axis 4 = LEFT_TRIGGER, 5 = RIGHT_TRIGGER, 0..32767):
// past kTriggerOn they hold the macro, below kTriggerOff they release (hysteresis).
inline constexpr int kTriggerOn=16000,kTriggerOff=9000;
inline constexpr int kLeftTriggerMacro=kMacroDragonDash,kRightTriggerMacro=kMacroTransport; // L2 = L+Cross, R2 = Circle+Triangle
// Right stick (SDL axes 2,3) goes through analog_to_dir() and kRightStickMacro.
// Left stick (axes 0,1) is the PSP nub, 16-bit -> -127..127.
inline int stick_axis_to_127(int v16){const int v=int((std::int64_t(v16)*127)/32767);return std::clamp(v,-127,127);} // integer maths: same on every platform
// The window a PSP game opens in: its 480x272 picture times the largest whole number that leaves room around it on the screen (four fifths of
// it), at least twice its size where that fits at all. 0: the screen is too small, the usual window stays.
inline constexpr int window_scale(int screen_w,int screen_h){
 int k=2;if(screen_w<480*k||screen_h<272*k)return 0;
 while(480*(k+1)*5<=screen_w*4&&272*(k+1)*5<=screen_h*4)k++;return k;}
struct KeyBinding {int scancode;std::uint32_t psp;int macro;};
// SDL3 scancodes: G=10 H=11 A=4 D=7 S=22 W=26 I=12 J=13 K=14 L=15 U=24 O=18 Q=20 E=8 F=9 R=21 V=25
// RETURN=40 BACKSPACE=42 RSHIFT=229 TAB=43 SPACE=44 arrows RIGHT=79 LEFT=80 DOWN=81 UP=82 Z=29 X=27 C=6
// Keyboard: WASD = nub (handled separately), arrows = D-pad, J/K/U/I = Square/Cross/Triangle/Circle layout.
inline constexpr std::array<KeyBinding,23> kKeyMap{{
 {13,SQUARE,-1},{14,CROSS,-1},{24,TRIANGLE,-1},{12,CIRCLE,-1},
 {20,LTRIGGER,-1},{8,RTRIGGER,-1},{40,START,-1},{42,SELECT,-1}, // Select = Backspace (1.9: one key, one job; Tab is the Fast-forward hotkey)

 {82,UP,-1},{81,DOWN,-1},{80,LEFT,-1},{79,RIGHT,-1},
 {29,0,kMacroDragonDash},{27,0,kMacroTransport},{6,0,kMacroUnion},{25,0,kMacroTaunt},
 {10,0,kMacroQuickUp},{11,0,kMacroQuickDown},{21,0,kMacroTarget},{9,0,kMacroFuse},{18,0,kMacroHoverUp},{15,0,kMacroHoverDown},{0,0,-1}}};
inline constexpr int kKeyNubUp=26,kKeyNubLeft=4,kKeyNubDown=22,kKeyNubRight=7; // W A S D -> +-127 (diagonals not normalised: 127,127 like a real nub corner)
// Shared desktop adapter: gamepad (bit i of padDown = SDL button i, axis[0..5] =
// LX LY RX RY LT RT as SDL reports them) plus a 512-entry keyboard scancode
// array (nullptr = no keyboard) -> Engine source 1. Pure function of its inputs
// and the trigger hysteresis latches in DesktopState (no clock).
struct DesktopState {bool lt=false,rt=false;};
// 1.9 INPUT lane: the rebinding table (Controls page). One row per game action; the defaults are exactly kGamepadMap / kKeyMap / the trigger and right-stick macros / WASD above
// (psp_controls_test checks that). pad = SDL gamepad button number, input::kPad* for a trigger or right-stick direction, -1 none; key = SDL scancode, 0 none. nub rows move the left analog from the keyboard (1 up, 2 left, 3 down, 4 right).
struct Action {const char* id;const char* label;std::uint32_t psp;int macro;int nub;int key;int pad;};
inline constexpr std::array<Action,26> kActions{{
 {"Cross","Cross",CROSS,-1,0,14,0},{"Circle","Circle",CIRCLE,-1,0,12,1},{"Square","Square",SQUARE,-1,0,13,2},{"Triangle","Triangle",TRIANGLE,-1,0,24,3},
 {"L","L",LTRIGGER,-1,0,20,9},{"R","R",RTRIGGER,-1,0,8,10},{"Start","Start",START,-1,0,40,6},{"Select","Select",SELECT,-1,0,42,4},
 {"Up","D-pad Up",UP,-1,0,82,11},{"Down","D-pad Down",DOWN,-1,0,81,12},{"Left","D-pad Left",LEFT,-1,0,80,13},{"Right","D-pad Right",RIGHT,-1,0,79,14},
 {"DDS","Dragon Dash (DDS)",0,kMacroDragonDash,0,29,100},{"TPT","Instant Transport (TPT)",0,kMacroTransport,0,27,101},{"UAB","Union Ability (UAB)",0,kMacroUnion,0,6,8},{"TNT","Taunt (TNT)",0,kMacroTaunt,0,25,7},
 {"QUP","Quick Ascend (QUP)",0,kMacroQuickUp,0,10,-1},{"QDN","Quick Descend (QDN)",0,kMacroQuickDown,0,11,-1},{"UP","Hover Up (UP)",0,kMacroHoverUp,0,18,105},{"DN","Hover Down (DN)",0,kMacroHoverDown,0,15,104},
 {"FUS","Fusion (FUS)",0,kMacroFuse,0,9,-1},{"TGT","Switch Target (TGT)",0,kMacroTarget,0,21,103},
 {"NubUp","Nub Up (keyboard)",0,-1,1,26,-1},{"NubLeft","Nub Left (keyboard)",0,-1,2,4,-1},{"NubDown","Nub Down (keyboard)",0,-1,3,22,-1},{"NubRight","Nub Right (keyboard)",0,-1,4,7,-1}}};
struct Bindings {std::array<int,kActions.size()> key{},pad{};constexpr Bindings(){for(std::size_t i=0;i<kActions.size();i++){key[i]=kActions[i].key;pad[i]=kActions[i].pad;}}};
inline constexpr Bindings kDefaultBindings{};
inline void desktop_feed(Engine& e,DesktopState& st,std::uint32_t padDown,const int axis[6],const bool* keys,const Bindings& bind=kDefaultBindings){
 std::uint32_t b=0,macros=0;int sx=0,sy=0;
 if(axis){
  sx=stick_axis_to_127(axis[0]);sy=-stick_axis_to_127(axis[1]); // SDL Y is down+; engine wants up+
  const unsigned rs=analog_to_dir(stick_axis_to_127(axis[2])/127.f,-stick_axis_to_127(axis[3])/127.f); // the right stick's direction bits: 1 left, 2 right, 4 down, 8 up
  st.lt=axis[4]>=kTriggerOn||(st.lt&&axis[4]>kTriggerOff);
  st.rt=axis[5]>=kTriggerOn||(st.rt&&axis[5]>kTriggerOff);
  for(std::size_t i=0;i<kActions.size();i++){const int p=bind.pad[i];bool on=false;
   if(p>=0&&p<32)on=(padDown>>p)&1u;else if(p==100)on=st.lt;else if(p==101)on=st.rt;else if(p>=102&&p<=105)on=(rs>>(p-102))&1u;
   if(on){b|=kActions[i].psp;if(kActions[i].macro>=0)macros|=1u<<kActions[i].macro;}}
 }
 if(keys){
  for(std::size_t i=0;i<kActions.size();i++){const int k=bind.key[i];if(k<=0||k>=512||!keys[k])continue;b|=kActions[i].psp;if(kActions[i].macro>=0)macros|=1u<<kActions[i].macro;
   if(kActions[i].nub==1)sy+=127;else if(kActions[i].nub==2)sx-=127;else if(kActions[i].nub==3)sy-=127;else if(kActions[i].nub==4)sx+=127;}
 }
 e.set_source(1,b,sx,sy,macros);
}
}
