// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>

namespace aurora::gfx::visual {
template<class Rect> struct RectParts {std::array<Rect,4> rects{};unsigned count=0;};
// Disjoint rectangles retain precisely the coverage outside an executed clear.
// Wide endpoint arithmetic also handles a clear extending beyond the scissor.
template<class Rect> RectParts<Rect> subtract_clear(Rect area,Rect clear) {
  RectParts<Rect> out;
  if(area.width<=0 || area.height<=0)return out;
  const int64_t ax=area.x,ay=area.y,ar=ax+area.width,ab=ay+area.height;
  const int64_t x=std::max<int64_t>(ax,clear.x),y=std::max<int64_t>(ay,clear.y);
  const int64_t r=std::min<int64_t>(ar,int64_t(clear.x)+std::max(0,clear.width));
  const int64_t b=std::min<int64_t>(ab,int64_t(clear.y)+std::max(0,clear.height));
  if(x>=r || y>=b){out.rects[0]=area;out.count=1;return out;}
  auto append=[&](int64_t l,int64_t t,int64_t right,int64_t bottom){
    if(l<right && t<bottom)out.rects[out.count++]={int32_t(l),int32_t(t),int32_t(right-l),int32_t(bottom-t)};
  };
  append(ax,ay,ar,y);append(ax,b,ar,ab);append(ax,y,x,b);append(r,y,ar,b);
  return out;
}
} // namespace aurora::gfx::visual
