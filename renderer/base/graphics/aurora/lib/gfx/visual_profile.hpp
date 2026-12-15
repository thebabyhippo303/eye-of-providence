// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>
#include <xxhash.h>

namespace aurora::gfx::gxcore::visual {
enum class Surface { Auto, Water, Sky, Reflective, Ignore };
struct Material { Surface surface = Surface::Auto; float reflection = 0.45f; };
struct Values {
  std::array<float,4> haze{35.f,180.f,3.f,0.35f};
  std::array<float,4> hazeColor{-1.f,-1.f,-1.f,0.f};
  std::array<float,4> sun{0.25f,1.f,0.93f,0.80f};
  std::array<float,4> sunDirection{-0.45f,0.5f,-0.74f,0.f};
  std::array<float,4> ao{0.8f,0.28f,0.04f,1.f}; // radius, strength, bias, reserved
  std::array<float,4> reflection{0.48f,40.f,0.16f,0.22f}; // strength, distance, roughness, thickness
  std::array<float,4> grade{0.65f,1.12f,0.18f,0.025f}; // strength, saturation, contrast, split tint
  std::array<float,4> accents{0.4f,0.25f,8.f,18.f}; // lines, impact, line frames, cooldown frames
  unsigned shadowSize = 512;
};
struct Stage {
  std::string name;
  Values values;
  std::vector<uint64_t> anchors;
  std::unordered_map<uint64_t,Material> materials;
};

// Content-key profiles avoid binding an effect to a recycled guest address.
// Stage changes require three real scene pictures; interpolation never votes.
class Profiles {
  std::vector<Stage> stages_{{"default",{},{},{}}};
  std::unordered_map<size_t,unsigned> votes_;
  size_t active_ = 0, pending_ = 0;
  unsigned streak_ = 0, absent_ = 0;
  static bool numbers(std::string value, std::array<float,4>& dst) {
    std::replace(value.begin(),value.end(),',',' ');
    std::istringstream in(value); auto next=dst;
    for (float& v:next) if (!(in>>v) || !std::isfinite(v)) return false;
    dst=next; return true;
  }
  static std::string trim(std::string s) {
    const auto a=s.find_first_not_of(" \t\r\n");
    return a==std::string::npos?std::string{}:s.substr(a,s.find_last_not_of(" \t\r\n")-a+1);
  }
  static void bounds(Values& v) {
    v.haze[0]=std::max(0.f,v.haze[0]); v.haze[1]=std::max(v.haze[0]+1.f,v.haze[1]);
    v.haze[2]=std::clamp(v.haze[2],1.f,8.f); v.haze[3]=std::clamp(v.haze[3],0.f,0.9f);
    v.ao[0]=std::clamp(v.ao[0],0.05f,4.f); v.ao[1]=std::clamp(v.ao[1],0.f,0.7f); v.ao[2]=std::clamp(v.ao[2],0.005f,0.4f);
    v.reflection[0]=std::clamp(v.reflection[0],0.f,0.9f); v.reflection[1]=std::clamp(v.reflection[1],1.f,100.f);
    v.reflection[2]=std::clamp(v.reflection[2],0.f,1.f); v.reflection[3]=std::clamp(v.reflection[3],0.02f,2.f);
    v.grade[0]=std::clamp(v.grade[0],0.f,1.f); v.grade[1]=std::clamp(v.grade[1],0.f,2.f);
    v.grade[2]=std::clamp(v.grade[2],0.f,0.5f); v.grade[3]=std::clamp(v.grade[3],0.f,0.1f);
    v.accents[0]=std::clamp(v.accents[0],0.f,1.f); v.accents[1]=std::clamp(v.accents[1],0.f,0.4f);
    v.accents[2]=std::clamp(v.accents[2],2.f,15.f); v.accents[3]=std::clamp(v.accents[3],15.f,120.f);
    for(float& x:v.sun)x=std::clamp(x,0.f,1.f);
    for(int i=0;i<3;i++) {v.sunDirection[i]=std::clamp(v.sunDirection[i],-1.f,1.f);v.hazeColor[i]=std::clamp(v.hazeColor[i],-1.f,1.f);}
    const float n=std::sqrt(v.sunDirection[0]*v.sunDirection[0]+v.sunDirection[1]*v.sunDirection[1]+v.sunDirection[2]*v.sunDirection[2]);
    if(n<1e-6f)v.sunDirection={-0.45f,0.5f,-0.74f,0.f};else for(int i=0;i<3;i++)v.sunDirection[i]/=n;
    v.shadowSize=std::clamp(v.shadowSize,128u,2048u);
  }
public:
  Profiles() {
    const char* path=std::getenv("NIMBUS_WORLD_PROFILE");
    if (!path || !*path) return;
    std::ifstream file(path);
    if (!file) { std::fprintf(stderr,"[world-profile] cannot read %s\n",path); return; }
    size_t current=0; std::string line;
    while (std::getline(file,line)) {
      if (const auto n=line.find('#');n!=std::string::npos) line.resize(n);
      line=trim(line); if (line.empty()) continue;
      if (line.front()=='[' && line.back()==']') {
        const auto name=trim(line.substr(1,line.size()-2));
        if (name=="default") current=0;
        else { stages_.push_back(Stage{name,stages_[0].values,{},{}}); current=stages_.size()-1; }
        continue;
      }
      const auto eq=line.find('='); if (eq==std::string::npos) continue;
      const auto key=trim(line.substr(0,eq)); const auto val=trim(line.substr(eq+1));
      auto& s=stages_[current];
      if (key=="anchor") { s.anchors.push_back(XXH64(val.data(),val.size(),0)); continue; }
      if (key.rfind("tex1_",0)==0) {
        std::string words=val;std::replace(words.begin(),words.end(),',',' ');std::istringstream row(words);
        std::string role; Material m; row>>role;
        if (role=="water") m.surface=Surface::Water;
        else if (role=="sky") m.surface=Surface::Sky;
        else if (role=="reflective") m.surface=Surface::Reflective;
        else if (role=="ignore") m.surface=Surface::Ignore;
        else { std::fprintf(stderr,"[world-profile] unknown surface %s\n",role.c_str());continue; }
        float value; if(row>>value) m.reflection=std::isfinite(value)?std::clamp(value,0.f,0.9f):0.45f;
        s.materials[XXH64(key.data(),key.size(),0)]=m; continue;
      }
      bool ok=true;
      if(key=="haze") ok=numbers(val,s.values.haze);
      else if(key=="haze_color") ok=numbers(val,s.values.hazeColor);
      else if(key=="sun") ok=numbers(val,s.values.sun);
      else if(key=="sun_direction") ok=numbers(val,s.values.sunDirection);
      else if(key=="ao") ok=numbers(val,s.values.ao);
      else if(key=="reflection") ok=numbers(val,s.values.reflection);
      else if(key=="grade") ok=numbers(val,s.values.grade);
      else if(key=="accents") ok=numbers(val,s.values.accents);
      else if(key=="shadow_size") { std::istringstream row(val);ok=bool(row>>s.values.shadowSize); }
      else ok=false;
      if(!ok) std::fprintf(stderr,"[world-profile] ignored invalid setting %s\n",key.c_str());
    }
    for(auto& s:stages_) bounds(s.values);
  }
  void observe(uint64_t content) {
    if(!content) return;
    for(size_t i=1;i<stages_.size();++i)
      if(std::find(stages_[i].anchors.begin(),stages_[i].anchors.end(),content)!=stages_[i].anchors.end()) ++votes_[i];
  }
  void advance() {
    size_t winner=active_; unsigned count=0;
    for(const auto& [i,n]:votes_) if(n>count || (n==count && i==active_)) {winner=i;count=n;}
    votes_.clear();
    if(count==0 && active_!=0) {
      if(++absent_>=120u) {active_=pending_=streak_=absent_=0;std::fprintf(stderr,"[world-profile] stage default (anchors absent)\n");}
      return;
    }
    absent_=0;
    if(winner==active_) {streak_=0;return;}
    if(winner!=pending_) {pending_=winner;streak_=0;}
    if(++streak_>=3) {active_=winner;streak_=0;std::fprintf(stderr,"[world-profile] stage %s\n",stages_[active_].name.c_str());}
  }
  void reset() {active_=pending_=0;streak_=absent_=0;votes_.clear();}
  const Values& values() const {return stages_[active_].values;}
  Material material(uint64_t id) const {
    if(auto it=stages_[active_].materials.find(id);it!=stages_[active_].materials.end()) return it->second;
    if(auto it=stages_[0].materials.find(id);it!=stages_[0].materials.end()) return it->second;
    return {};
  }
};
inline Profiles& profiles() {static Profiles p;return p;}
} // namespace aurora::gfx::gxcore::visual
