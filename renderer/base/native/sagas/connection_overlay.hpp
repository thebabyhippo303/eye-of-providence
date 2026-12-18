// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "connection_overlay.h"
#include <imgui.h>
#include "providence_art.hpp"
#include <algorithm>
#include <cmath>
namespace nimbus::sagas {
inline void draw_connection_notice(NimbusConnectionNotice n) {
 if(n.icon==NIMBUS_CONNECTION_NONE)return;
 const ImVec2 display=ImGui::GetIO().DisplaySize;
 const float scale=std::clamp(display.y/720.f,.75f,1.7f), h=20.f*scale, pad=10.f*scale;
 const float font=16.f*scale;
 const ImVec2 text=ImGui::GetFont()->CalcTextSizeA(font,10000.f,0.f,n.label);
 const float width=h+pad*3+text.x,height=std::max(h,text.y)+pad*2;
 const ImVec2 p{(display.x-width)*.5f,20.f*scale},c{p.x+pad+h*.5f,p.y+height*.5f};
 ImDrawList* dl=ImGui::GetForegroundDrawList();
 const ImU32 color=n.icon==NIMBUS_CONNECTION_DROP?IM_COL32(255,151,143,255):n.icon==NIMBUS_CONNECTION_SYNC?eop::art::mint:eop::art::gold;
 dl->AddRectFilled(p,{p.x+width,p.y+height},IM_COL32(9,14,37,235),7.f*scale);
 const float r=h*.45f,t=2.5f*scale;
 if(n.icon==NIMBUS_CONNECTION_PAUSE){
  dl->AddRectFilled({c.x-r*.65f,c.y-r},{c.x-r*.2f,c.y+r},color);
  dl->AddRectFilled({c.x+r*.2f,c.y-r},{c.x+r*.65f,c.y+r},color);
 }else if(n.icon==NIMBUS_CONNECTION_DROP){
  dl->AddLine({c.x-r,c.y+r*.55f},{c.x-r*.25f,c.y-r*.2f},color,t);
  dl->AddLine({c.x+r*.25f,c.y+r*.2f},{c.x+r,c.y-r*.55f},color,t);
  dl->AddLine({c.x-r*.6f,c.y-r},{c.x+r*.6f,c.y+r},color,t);
 }else if(n.icon==NIMBUS_CONNECTION_SYNC){
  const float a=float(ImGui::GetTime())*2.f;
  for(int i=0;i<2;++i){float b=a+i*3.14159265f;dl->PathArcTo(c,r,b,b+2.4f,16);dl->PathStroke(color,0,t);
   ImVec2 e{c.x+std::cos(b+2.4f)*r,c.y+std::sin(b+2.4f)*r};
   dl->AddTriangleFilled(e,{e.x+std::cos(b+1.6f)*r*.6f,e.y+std::sin(b+1.6f)*r*.6f},{e.x+std::cos(b+.1f)*r*.6f,e.y+std::sin(b+.1f)*r*.6f},color);}
 }else{dl->AddCircle(c,r,color,20,t);dl->AddLine(c,{c.x,c.y-r*.6f},color,t);dl->AddLine(c,{c.x+r*.45f,c.y},color,t);}
 dl->AddText(ImGui::GetFont(),font,{p.x+h+pad*2,p.y+(height-text.y)*.5f},IM_COL32(245,247,250,255),n.label);
}
}
