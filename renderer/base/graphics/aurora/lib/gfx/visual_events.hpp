// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <unordered_map>

namespace aurora::gfx::gxcore::visual {
struct Accent {
  float x=0.5f,y=0.5f,lines=0.f,impact=0.f,age=0.f,duration=8.f;
};
// Events are presentation only. No guest hit-stop, physics or game clock changes.
// Real scene pictures advance the envelope; interpolated pictures reuse it.
class Events {
  struct SourceHistory { uint64_t frame=0; bool bright=false, impact=false; };
  std::unordered_map<uint64_t,SourceHistory> seen_;
  uint64_t frame_=0,born_=0,last_=0;
  bool have_=false;
  Accent live_,candidate_;
  float score_=0.f;
  std::chrono::steady_clock::time_point lastFlash_{};
public:
  void reset() {seen_.clear();frame_=born_=last_=0;have_=false;live_={};candidate_={};score_=0.f;lastFlash_={};}
  void begin(uint64_t frame) {frame_=frame;score_=0.f;candidate_={};}
  void source(uint64_t id, unsigned role, float energy, float radius, float x, float y) {
    if(!std::isfinite(energy) || !std::isfinite(radius)) return;
    auto& history=seen_[id];
    const bool wasBright=history.bright && history.frame+2>=frame_;
    const bool bright=energy>=(wasBright?0.06f:0.10f) && radius>=(wasBright?0.75f:1.f);
    const bool wasImpact=history.impact && history.frame+2>=frame_;
    const bool impact=bright && (role==6u || (radius>=(wasImpact?2.4f:3.f) && energy>=(wasImpact?0.23f:0.35f)));
    const bool impactOnset=impact && !wasImpact;
    const bool appeared=(bright && !wasBright) || impactOnset;
    history={frame_,bright,impact};
    // Prime history after a load instead of flashing for an already-present aura.
    if(frame_<3 || !appeared) return;
    const float score=energy*radius;
    const float priority=score+(impactOnset?1.f:0.f);
    if(priority<=score_) return;
    score_=priority;candidate_.x=std::clamp(x,0.05f,0.95f);candidate_.y=std::clamp(y,0.05f,0.95f);
    candidate_.lines=std::clamp(score*0.15f,0.f,1.f);
    // Explicit impact textures can qualify small hits; large new energetic sources cover explosions.
    candidate_.impact=impactOnset?std::clamp(score*0.10f,0.f,1.f):0.f;
  }
  void finish(float duration, unsigned cooldown, float cap) {
    if(score_>0.f && (candidate_.impact>0.f || !have_ || frame_>=last_+cooldown)) {
      const auto now=std::chrono::steady_clock::now();
      if(now-lastFlash_<std::chrono::milliseconds(500)) candidate_.impact=0.f;
      candidate_.impact=std::min(candidate_.impact,std::clamp(cap,0.f,0.4f));
      if(candidate_.impact>0.f) lastFlash_=now;
      live_=candidate_;live_.duration=std::clamp(duration,2.f,15.f);born_=last_=frame_;have_=true;
    }
    if(seen_.size()>4096) {
      for(auto i=seen_.begin();i!=seen_.end();) if(i->second.frame+120<frame_)i=seen_.erase(i);else ++i;
    }
  }
  Accent sample(float frame) const {
    if(!have_) return {};
    Accent a=live_;a.age=std::max(0.f,frame-float(born_));
    a.lines*=std::max(0.f,1.f-a.age/std::max(a.duration,1.f));
    a.impact*=std::max(0.f,1.f-a.age/3.f);
    return a;
  }
  void inject(bool impact,float x,float y,float strength,float cap) {
    if(!std::isfinite(x)||!std::isfinite(y)||!std::isfinite(strength))return;
    candidate_={};candidate_.x=std::clamp(x,0.f,1.f);candidate_.y=std::clamp(y,0.f,1.f);
    candidate_.lines=std::clamp(strength,0.f,1.f);candidate_.impact=impact?candidate_.lines:0.f;
    score_=1.f;finish(8.f,15u,cap);
  }
};
} // namespace aurora::gfx::gxcore::visual
