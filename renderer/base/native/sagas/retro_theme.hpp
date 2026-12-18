// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// retro_theme.hpp: the 7x12 bitmap face (DejaVu Sans Mono Bold, Bitstream Vera licence, see retro_font.inc) in the font atlas, the
// palette roles and load bars of the performance overlay
// (performance_hud.hpp). The game menu draws its section heads and the game's name in the same face (nimbus_ui.hpp pix).
// 2.2 (MENU lane: the menu fits the launcher and the game-agnostic brand): the 1.x "retro CRT" menu look that
// lived here is gone with the menu that used it (the DRAGON BALL Z title sprite, the dragon-ball check boxes and bullets, the ki gauges,
// the scanline overlay, the old widgets); the menu's look is now nimbus_ui.hpp. What is left draws exactly as before.
//
// One "retro pixel" (rp) is 2k screen pixels, k being the font scale (1 = the 2x pixel font: 14 x 24 pixels a letter).
// The colours are the palette roles of settings_menu.hpp (Roles below holds their defaults; a game's theme.ini can override any of them).
#include <imgui.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
namespace nimbus::sagas::retro {
#include "retro_font.inc"

// --- palette roles (defaults = the 1.x launcher theme) ---------------------------------------------------------------
struct Roles {
 unsigned bg=0x0a1640,panel=0x06102e,popup=0x081538,border=0xffaa1e,text=0xe6f0ff,muted=0x78a0c8,frame=0x050c2a,hover=0x14307a,
  active=0x1a3d96,button=0x122c6c,button_hover=0x1c46a8,accent=0x3cbee6,accent_dark=0x14507a,grab=0xff8c14,scroll=0x050c28,
  title=0xfff078,error=0xff5046;
};
inline const Roles*& roles_slot(){static const Roles* p=nullptr;return p;}
inline const Roles& roles(){static const Roles def;const Roles* p=roles_slot();return p?*p:def;}

inline ImU32 col(unsigned rgb,float a=1.f){return IM_COL32((rgb>>16)&255,(rgb>>8)&255,rgb&255,int(std::clamp(a,0.f,1.f)*255.f+0.5f));}

// --- state -----------------------------------------------------------------------------------------------------------
struct State {
 float k=1.f,u=2.f;                 // font scale, screen pixels per retro pixel (2k)
 ImFont* font=nullptr;
 int glyph_id[95]{};
 bool ready=false;
};
inline State& S(){static State s;return s;}
inline float U(){return S().u;}

// --- atlas: the bitmap font ------------------------------------------------------------------------------------------
// Adds the retro font (ASCII 32..126, 14 x 24 pixels a letter) to the atlas, builds it and fills the pixels. Call once, after the
// other fonts were added and before the first frame. Returns the font (null on failure).
inline ImFont* build_font(ImFontAtlas& a){
 State& s=S();if(s.font)return s.font;
 static const ImWchar one[]={0x20,0x20,0};
 ImFontConfig cfg;cfg.SizePixels=24.f;cfg.GlyphRanges=one;cfg.OversampleH=cfg.OversampleV=1;cfg.PixelSnapH=true;
 std::snprintf(cfg.Name,sizeof cfg.Name,"Nimbus retro 7x12");
 ImFont* font=a.AddFontDefault(&cfg);if(!font)return nullptr;
 for(int c=32;c<=126;c++)s.glyph_id[c-32]=a.AddCustomRectFontGlyph(font,ImWchar(c),14,24,14.f,ImVec2(0,0));
 if(a.TexDesiredWidth<1024)a.TexDesiredWidth=1024;
 unsigned char* pix=nullptr;int aw=0,ah=0;a.GetTexDataAsRGBA32(&pix,&aw,&ah);if(!pix)return nullptr;
 uint32_t* px=reinterpret_cast<uint32_t*>(pix);
 for(int c=32;c<=126;c++){const ImFontAtlasCustomRect* r=a.GetCustomRectByIndex(s.glyph_id[c-32]);if(!r||!r->IsPacked())return nullptr;
  for(int row=0;row<12;row++)for(int b=0;b<7;b++){const bool on=kFont7x12[c-32][row]&(0x80>>b);
   for(int j=0;j<2;j++)for(int i=0;i<2;i++)px[size_t(r->Y+2*row+j)*aw+r->X+2*b+i]=on?0xffffffffu:0u;}}
 s.font=font;s.ready=true;return font;
}

// --- performance overlay (HUD) helpers -------------------------------------------------------------------------------
// A load bar: a dark track and a fill in the colour of the load.
inline void ki_bar(ImDrawList* dl,ImVec2 a,float w,float h,double v,ImU32 c,float u){
 const ImVec2 b(a.x+w,a.y+h);
 dl->AddRectFilled(a,b,IM_COL32(255,255,255,24));dl->AddRect(a,b,col(roles().border,0.5f),0,0,std::max(1.f,u*0.5f));
 // A few chunks under-read a high load (the step was wider than the track). Fill the fraction of the track.
 const float inset=std::min(std::max(u*0.5f,1.f),std::max(1.f,h*0.3f));
 const float x0=a.x+inset,x1=b.x-inset,y0=a.y+inset,y1=b.y-inset;
 const float fw=(x1-x0)*float(std::clamp(v,0.0,1.0));
 if(fw>0.5f&&y1>y0)dl->AddRectFilled(ImVec2(x0,y0),ImVec2(x0+fw,y1),c);
}
}
