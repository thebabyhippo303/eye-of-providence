// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#include "../../graphics/aurora/lib/gfx/style_clip.hpp"
#include <cassert>
#include <cstdint>
#include <cstdio>
struct Rect{int32_t x,y,width,height;};
static bool contains(Rect r,int x,int y){return x>=r.x && y>=r.y && int64_t(x)<int64_t(r.x)+r.width && int64_t(y)<int64_t(r.y)+r.height;}
int main(){
  const Rect original{0,0,8,8};
  for(int x=-4;x<=12;x++)for(int y=-4;y<=12;y++)for(int w=0;w<=12;w++)for(int h=0;h<=12;h++){
    const Rect cleared{x,y,w,h};const auto pieces=aurora::gfx::visual::subtract_clear(original,cleared);
    assert(pieces.count<=4);
    for(int py=-1;py<=8;py++)for(int px=-1;px<=8;px++){
      unsigned coverage=0;for(unsigned i=0;i<pieces.count;i++)coverage+=contains(pieces.rects[i],px,py);
      assert(coverage==unsigned(contains(original,px,py)&&!contains(cleared,px,py)));
    }
  }
  const auto a=aurora::gfx::visual::subtract_clear(original,Rect{2,-4,2,20});
  for(int y=0;y<8;y++)for(int x=0;x<8;x++){
    unsigned coverage=0;
    for(unsigned i=0;i<a.count;i++){
      const auto b=aurora::gfx::visual::subtract_clear(a.rects[i],Rect{-4,3,20,2});
      for(unsigned j=0;j<b.count;j++)coverage+=contains(b.rects[j],x,y);
    }
    assert(coverage==unsigned((x<2||x>=4)&&(y<3||y>=5)));
  }
  std::puts("Partial-clear mask coverage, non-overlap, borders and repeated clears: PASS");
}
