// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Eye of Providence's twilight lake (examples/scene.cpp), drawn directly with
// the UI atlas. Startup needs neither a scene packet nor a second GPU context.
#include <imgui.h>
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string_view>

namespace eop::loading {
constexpr float tau = 6.28318530718f;
constexpr ImU32 gold = IM_COL32(255, 210, 142, 255);
constexpr ImU32 ivory = IM_COL32(255, 241, 207, 255);
constexpr ImU32 night = IM_COL32(9, 14, 37, 255);
constexpr ImU32 mint = IM_COL32(122, 235, 218, 255);
constexpr ImU32 track = IM_COL32(48, 58, 84, 255);

inline void star(ImDrawList& dl, ImVec2 p, float r, ImU32 color) {
  dl.AddQuadFilled({p.x, p.y-r}, {p.x+r*.22f, p.y}, {p.x, p.y+r}, {p.x-r*.22f, p.y}, color);
  dl.AddQuadFilled({p.x-r*.74f, p.y}, {p.x, p.y-r*.16f}, {p.x+r*.74f, p.y}, {p.x, p.y+r*.16f}, color);
}

inline void lake(ImDrawList& dl, ImVec2 d, float horizon, float t) {
  const float mid = d.x * .5f;
  auto gradient = [&](float a, float b, ImU32 top, ImU32 bottom) {
    dl.AddRectFilledMultiColor({0,a}, {d.x,b}, top,top,bottom,bottom);
  };
  constexpr ImU32 dusk = IM_COL32(74, 60, 119, 255);
  gradient(0, horizon*.62f, night, dusk);
  gradient(horizon*.62f, horizon, dusk, IM_COL32(255, 146, 110, 255));
  gradient(horizon, horizon*1.28f, IM_COL32(101, 69, 124, 255), night);
  dl.AddRectFilled({0,horizon*1.28f}, d, night);

  // Re-seed per frame so the sky and peaks stay still as the light changes.
  std::uint32_t seed = 42;
  auto random = [&] {
    seed = seed * 1664525u + 1013904223u;
    return float(seed >> 8) / 16777216.f;
  };
  for (int i=0; i<144; ++i) {
    const ImVec2 p{random()*d.x, random()*horizon*.84f};
    const float glow = .68f + .32f*std::sin(t*1.6f + i*7.f);
    if (i%12 == 0) star(dl, p, horizon*.017f*glow, ivory);
    else {
      const float r = std::max(.5f, horizon*.003f*glow);
      dl.AddRectFilled({p.x-r,p.y-r}, {p.x+r,p.y+r}, IM_COL32(255,222,189,int(205*glow)));
    }
  }

  constexpr ImU32 peaks[] = {IM_COL32(191,106,132,255), IM_COL32(120,69,115,255),
                              IM_COL32(66,46,95,255), IM_COL32(29,26,64,255)};
  const ImDrawListFlags saved = dl.Flags;
  dl.Flags &= ~ImDrawListFlags_AntiAliasedFill; // adjacent triangles share edges
  for (int layer=0; layer<4; ++layer) {
    ImVec2 last{};
    for (int i=0; i<=64; ++i) {
      const float x = d.x*i/64.f, edge = std::abs(x-mid)/mid;
      const float h = (.08f + edge*(.34f+.17f*random()+.07f*std::sin(i*.65f+layer))) * (1.f-.22f*layer);
      const ImVec2 p{x,horizon*(1.f-h)};
      if (i) dl.AddQuadFilled(last, p, {x,horizon}, {last.x,horizon}, peaks[layer]);
      last = p;
    }
  }
  dl.Flags = saved;
  for (int i=0; i<94; ++i) {
    const float v = random(), x = mid + (random()-.5f)*(.24f+v*.74f)*horizon;
    const float y = horizon*(1.005f+.239f*v*v);
    const float len = (.009f + random()*.055f)*horizon;
    const int alpha = int((1-v*v)*(.74f+.25f*std::sin(t*2+i))*255);
    dl.AddLine({x-len,y}, {x+len,y}, i%4 ? IM_COL32(245,131,146,alpha) : IM_COL32(255,216,154,alpha),
               std::max(1.f,horizon*.004f));
  }
  // Foreground headlands and a silhouette of pines on each shore.
  for (int side : {-1,1}) {
    for (int i=0; i<60; ++i) {
      const float u = i/60.f, x = mid*(1.f+side*(1.f-u*.74f));
      const float y = horizon*(1.03f+.26f*u+.04f*random());
      const float r = horizon*(1.f-u)*(.045f+.12f*random());
      dl.AddRectFilled({x-mid*.015f,y}, {x+mid*.015f,d.y}, night);
      for (int k=0; k<3; ++k) {
        const float b = y+r*(.06f-.22f*k), w = r*(.21f-.04f*k);
        dl.AddTriangleFilled({x-w,b},{x,b-r*.57f},{x+w,b},night);
      }
    }
  }
}

inline void eye(ImDrawList& dl, ImVec2 center, float s, float t) {
  auto p = [&](float x, float y) { return ImVec2{center.x+x*s,center.y+y*s}; };
  auto orbit = [&](float angle, float radius) { return p(std::cos(angle)*radius,std::sin(angle)*radius); };
  constexpr ImU32 ink = IM_COL32(18, 25, 57, 255);
  for (int i=0; i<120; ++i) {
    const float a = tau*i/120.f;
    if (std::sin(a) > .57f) continue;
    const float r = i%5 ? 111.f+3.f*std::sin(6*a-t) : 129.f;
    dl.AddLine(orbit(a,92),orbit(a,r),i%5 ? IM_COL32(236,155,152,190) : gold, (i%5 ? .68f : 1.45f)*s);
    if (i%15==0) star(dl,orbit(a,135),4*s,ivory);
  }
  auto triangle = [&](float r, ImU32 color) {
    dl.AddTriangleFilled(p(0,-r),p(.8660254f*r,r*.5f),p(-.8660254f*r,r*.5f),color);
  };
  triangle(124,gold); triangle(119,night); triangle(114,gold); triangle(110,ink);
  dl.AddCircleFilled(p(0,-71),7*s,gold,32);
  dl.AddCircleFilled(p(0,-74),6.5f*s,ink,32);
  for (int i=-8; i<=8; ++i) {
    const float a = tau*(.75f+i*.025f);
    dl.AddLine(orbit(a,37),orbit(a,i%2 ? 42 : 47),gold,s);
  }
  auto lid = [&](float w, float h, ImU32 color) {
    for (int i=0; i<64; ++i) {
      const float u = (i%32)/16.f-1, x = i<32 ? u : -u;
      dl.PathLineTo(p(x*w,(i<32 ? -h : h)*(1-x*x)));
    }
    dl.PathFillConvex(color);
  };
  lid(65,31,gold); lid(60,27,ivory);
  dl.AddCircleFilled(center,27*s,night,64);
  dl.AddCircleFilled(center,23*s,IM_COL32(22,140,148,255),64);
  dl.AddCircle(center,22*s,mint,64,s*1.2f);
  for (int i=0; i<40; ++i) {
    const float a = tau*i/40.f+t*.08f;
    dl.AddLine(orbit(a,14),orbit(a,i%2 ? 19 : 21),i%2 ? mint : IM_COL32(4,75,102,255),s);
  }
  dl.AddCircleFilled(center,13*s,night,48);
  dl.AddCircleFilled(p(-7,-8),4.6f*s,IM_COL32_WHITE,24);
  dl.AddCircleFilled(p(8,6),1.9f*s,IM_COL32_WHITE,16);
  star(dl,p(0,43),7*s,gold);
}

struct Progress {
  std::string_view label;
  double fraction; // a negative or unavailable value means indeterminate
  std::size_t shaders, shader_count, textures, texture_count;
  std::string_view note;
};

inline void draw(ImDrawList& dl, ImVec2 d, ImFont* title, ImFont* body, const Progress& load, float t) {
  if (!(d.x>0 && d.y>0)) return;
  const float cx = d.x*.5f;
  const float scale = std::min(d.x/640.f, d.y/480.f);
  const int rows = 1 + (load.shader_count!=0) + (load.texture_count!=0);
  const float px = std::min(std::max(12.f,16.f*scale), std::min(d.y/18.f,d.x/21.f));
  const float pitch = px*2.48f;
  const float block = (rows-1)*pitch + (load.note.empty() ? 0.f : px*1.75f);
  const float first = std::min(d.y*.785f, d.y-px*2.55f-block);
  const float word_y = std::min(d.y*.65f,first-px*2.45f);
  const float horizon = word_y*.766f;
  lake(dl,d,horizon,t);
  eye(dl, {cx,horizon*.64f}, std::min(horizon/238.f,d.x/345.f), t);

  // Track the wordmark by glyph so its width stays consistent at any DPI.
  constexpr std::string_view name = "EYE OF PROVIDENCE";
  const float size = std::min(px*1.95f, d.x/12.6f), tracking = size*.115f;
  const float width = title->CalcTextSizeA(size,FLT_MAX,0,name.data()).x + (name.size()-1)*tracking;
  float x = cx-width*.5f;
  for (const char& c : name) {
    dl.AddText(title,size,{std::round(x),std::round(word_y-size*.52f)},ivory,&c,&c+1);
    x += title->CalcTextSizeA(size,FLT_MAX,0,&c,&c+1).x + tracking;
  }
  const float span = std::min(d.x*.79f,px*24.f), left = cx-span*.5f, right = cx+span*.5f;
  auto text = [&](std::string_view label, float x0, float cy, float available, ImU32 color) {
    // Bound even a multi-line or very long host message to its own column.
    label = label.substr(0,label.find_first_of("\r\n"));
    if (available<=0 || label.empty()) return;
    const char* end = label.data()+label.size();
    const char* shown = end;
    body->CalcTextSizeA(px,available,0,label.data(),end,&shown);
    const float top = std::round(cy-px*.52f);
    if (shown<end) {
      const float ellipsis = body->CalcTextSizeA(px,FLT_MAX,0,"...").x;
      const float width = body->CalcTextSizeA(px,available-ellipsis,0,label.data(),end,&shown).x;
      dl.AddText(body,px,{std::round(x0+width),top},color,"...");
    }
    dl.AddText(body,px,{std::round(x0),top},color,label.data(),shown);
  };
  float y = first;
  auto meter = [&](std::string_view label, double fraction, ImU32 color,
                   std::size_t done=0, std::size_t total=0) {
    char value[96]{};
    const bool known = std::isfinite(fraction) && fraction>=0;
    const float f = known ? float(std::min(1.0,fraction)) : 0.f;
    if (total) std::snprintf(value,sizeof value,"%zu / %zu",done,total);
    else if (known) std::snprintf(value,sizeof value,"%.0f%%",100*f);
    // Large counters must leave space for the stage name on small windows.
    if (total && body->CalcTextSizeA(px,FLT_MAX,0,value).x > span*.48f)
      std::snprintf(value,sizeof value,"%.0f%%",100*f);
    const float value_w = body->CalcTextSizeA(px,FLT_MAX,0,value).x;
    text(label,left,y,span-value_w-px,IM_COL32(222,230,246,255));
    text(value,right-value_w,y,value_w+1,color);
    const float top = std::round(y+px*.92f), bottom = top+std::max(2.f,std::round(px*.20f));
    dl.AddRectFilled({left,top},{right,bottom},track);
    const float sweep = known ? 0.f : .38f*(1.f-std::cos(t*3.f));
    if (!known || f>0) {
      const float x0 = left+span*sweep, x1 = left+span*(known ? f : sweep+.24f);
      dl.AddRectFilled({x0,top},{x1,bottom},color);
      star(dl,{x1,(top+bottom)*.5f},px*.34f,ivory);
    }
    y += pitch;
  };
  meter(load.label.empty() ? "Initializing renderer" : load.label,load.fraction,mint);
  if (load.shader_count)
    meter("Preparing shaders",double(load.shaders)/load.shader_count,gold,load.shaders,load.shader_count);
  if (load.texture_count)
    meter("Loading HD textures",double(load.textures)/load.texture_count,mint,load.textures,load.texture_count);
  if (!load.note.empty()) text(load.note,left,y,span,IM_COL32(182,193,222,255));
}
} // namespace eop::loading
