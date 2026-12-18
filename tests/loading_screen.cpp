// SPDX-License-Identifier: GPL-3.0-only
// Exercise the actual startup draw list without a window, GPU or external assets.
#include "../renderer/base/native/sagas/providence_loading.hpp"
#include <cstdlib>
#include <limits>

namespace {
void check(bool ok, const char* message) {
  if (!ok) {
    std::fprintf(stderr, "EOP loading screen: %s\n", message);
    std::exit(1);
  }
}

struct Bar { float left, right, y; };

void frame(ImVec2 size, double fraction, bool multiple) {
  ImGui::GetIO().DisplaySize = size;
  ImGui::NewFrame();
  ImDrawList& list = *ImGui::GetBackgroundDrawList();
  ImFont* font = ImGui::GetFont();
  eop::loading::Progress p{"Loading geometry", fraction, 0,0,0,0,{}};
  if (multiple) p = {"Host ready",1.,7,10,5,20,"Preparing the first frame"};
  eop::loading::draw(list,size,font,font,p,.5f);
  ImGui::Render();
  check(!list.VtxBuffer.empty() && list.VtxBuffer.Size<65536, "invalid vertex count");

  // Each track and its optional fill use four vertices apiece. Check their
  // relative widths so the artwork is free to animate.
  Bar tracks[3]{}, fills[3]{};
  int n=0, m=0;
  float min_x=size.x, max_x=0;
  for (int i=0;i<list.VtxBuffer.Size;++i) {
    const auto& v=list.VtxBuffer[i];
    check(std::isfinite(v.pos.x) && std::isfinite(v.pos.y), "non-finite coordinate");
    if (v.col==eop::loading::ivory && std::abs(v.pos.y-153)<2 &&
        std::abs(v.pos.x-320)<63) {
      min_x=std::min(min_x,v.pos.x);
      max_x=std::max(max_x,v.pos.x);
    }
    if (v.col!=eop::loading::track) continue;
    check(n<3 && i+3<list.VtxBuffer.Size,"invalid progress track");
    const auto* a=&v;
    tracks[n++]={v.pos.x,a[1].pos.x,v.pos.y};
    if (i+7<list.VtxBuffer.Size && (a[4].col==eop::loading::mint || a[4].col==eop::loading::gold))
      fills[m++]={a[4].pos.x,a[5].pos.x,a[4].pos.y};
    i+=3;
  }
  if (size.x==640 && size.y==480 && !multiple)
    check(min_x<270 && max_x>370,"expected both sides of the eye");
  check(n==(multiple ? 3 : 1),"missing progress track");
  check(m==(multiple ? 3 : fraction==0 ? 0 : 1),"missing or spurious progress fill");
  for (int i=0;i<n;++i) {
    const Bar& b=tracks[i];
    check(b.left>0 && b.right<size.x && b.y<size.y && (!i || b.y>tracks[i-1].y),"overlapping or clipped tracks");
    if (i>=m) continue;
    const Bar& fill=fills[i];
    const double expected=multiple ? (i==0 ? 1. : i==1 ? .7 : .25)
        : !std::isfinite(fraction) || fraction<0 ? .24 : std::min(1.,fraction);
    check(fill.y==b.y && fill.left>=b.left-.01 && fill.right<=b.right+.01,"fill outside track");
    check(std::abs((fill.right-fill.left)/(b.right-b.left)-expected)<.001,"incorrect progress ratio");
  }
}
} // namespace

int main() {
  ImGui::CreateContext();
  auto& io=ImGui::GetIO();
  io.IniFilename=nullptr;
  io.Fonts->AddFontDefault();
  check(io.Fonts->Build(),"could not build font atlas");
  for (ImVec2 d : {ImVec2(160,120),ImVec2(640,480),ImVec2(1280,720),ImVec2(480,720)}) {
    for (double f : {-1.,0.,.37,1.,1.2,std::numeric_limits<double>::quiet_NaN()}) frame(d,f,false);
    frame(d,1,true);
  }
  ImGui::DestroyContext();
}
