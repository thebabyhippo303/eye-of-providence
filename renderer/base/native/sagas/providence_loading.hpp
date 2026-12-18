// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "providence_art.hpp"
#include <cfloat>
#include <cstddef>
#include <cstdio>
#include <string_view>

namespace eop::loading {
using art::gold;
using art::ivory;
using art::mint;
using art::track;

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
  art::lake(dl,d,horizon,t);
  art::eye(dl, {cx,horizon*.64f}, std::min(horizon/238.f,d.x/345.f), t);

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
      art::star(dl,{x1,(top+bottom)*.5f},px*.34f,ivory);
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
