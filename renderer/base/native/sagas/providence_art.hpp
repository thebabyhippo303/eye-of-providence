// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Shared art for startup, the in-session menu, the touch key and telemetry.
// Draw into the current atlas. No image files, texture registration or extra pass.
#include <imgui.h>
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace eop::art {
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


// At button sizes the radiating lines and double rim of the full scene
// would alias. Keep the gold triangle, ivory lid and turquoise iris.
inline void seal(ImDrawList& dl, ImVec2 c, float radius, float opacity = 1.f) {
  const int a = int(std::clamp(opacity,0.f,1.f)*255.f+.5f);
  if (radius < 1.f || a == 0) return;
  auto tint = [a](ImU32 color) {return (color & ~IM_COL32_A_MASK) | (ImU32(a) << IM_COL32_A_SHIFT);};
  auto pt = [=](float x, float y) {return ImVec2(c.x + x*radius,c.y + y*radius);};
  auto rim = [&](float r, ImU32 color) {
    dl.AddTriangleFilled(pt(0,-.96f*r),pt(.91f*r,.64f*r),pt(-.91f*r,.64f*r),tint(color));
  };
  rim(1.f,gold); rim(.82f,night);
  for (int i=0;i<16;++i) {
    const float x = ((i%8)*.25f-1.f)*(i<8 ? 1.f : -1.f);
    dl.PathLineTo(pt(.51f*x,.12f+(i<8 ? -.255f : .255f)*(1.f-x*x)));
  }
  dl.PathFillConvex(tint(ivory));
  dl.AddCircleFilled(pt(0,.12f),radius*.235f,tint(night),16);
  dl.AddCircleFilled(pt(0,.12f),radius*.185f,tint(mint),16);
  dl.AddCircleFilled(pt(0,.12f),radius*.11f,tint(night),12);
  if (radius>=12) dl.AddCircleFilled(pt(-.07f,.04f),radius*.055f,tint(ivory),8);
}
} // namespace eop::art
