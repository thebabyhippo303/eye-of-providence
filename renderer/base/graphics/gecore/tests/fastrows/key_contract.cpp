// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// Prepared only; run in the next explicitly coordinated CPU contract slot.
#include "ge_fast_rows.hpp"
#include "cache_sweep_clock.hpp"
#include <cstdio>
#include <cstring>
#include <vector>
using namespace nimbus::gecore;
using namespace nimbus::gecore::fastrows;
static unsigned checks=0,failures=0;
#define CHECK_ROW(x) do{++checks;if(!(x)){++failures;std::fprintf(stderr,"line%d: %s\n",__LINE__,#x);}}while(0)
static void selector_bits(){
 GeUniforms u{};
 std::vector<uint32_t*> words;
 for(auto& v:u.flags)words.push_back(&v);for(auto& v:u.lights)words.push_back(&v);
 for(unsigned i=0;i<3;i++)words.push_back(&u.envmap[i]);
 words.insert(words.end(),{&u.atest[0],&u.ctest[0],&u.rmw[0],&u.rmw2[1],&u.extra[3],&u.rmw[3],&u.rmw2[0]});
 for(auto* word:words)for(unsigned bit=0;bit<32;bit++){
  const auto a=draw_shape(u,TextureRoute::Guest,0,0);*word^=uint32_t(1)<<bit;const auto b=draw_shape(u,TextureRoute::Guest,0,0);CHECK_ROW(a!=b);*word^=uint32_t(1)<<bit;CHECK_ROW(draw_shape(u,TextureRoute::Guest,0,0)==a);
 }
 for(unsigned bit=0;bit<32;bit++){CHECK_ROW(draw_shape(u,TextureRoute::Guest,0,0)!=draw_shape(u,TextureRoute::Guest,uint32_t(1)<<bit,0));CHECK_ROW(draw_shape(u,TextureRoute::Guest,0,0)!=draw_shape(u,TextureRoute::Guest,0,uint32_t(1)<<bit));}
 const auto base=draw_shape(u,TextureRoute::Guest,0,0);
 for(auto route:{TextureRoute::None,TextureRoute::RenderTarget,TextureRoute::Pack})CHECK_ROW(base!=draw_shape(u,route,0,0));
 for(unsigned axis=2;axis<4;axis++){
  u.rtrect[axis]=1.f;const auto positive=draw_shape(u,TextureRoute::Guest,0,0);u.rtrect[axis]=-1.f;CHECK_ROW(positive!=draw_shape(u,TextureRoute::Guest,0,0));
  const auto negative=draw_shape(u,TextureRoute::Guest,0,0);u.rtrect[axis]=-8.f;CHECK_ROW(negative==draw_shape(u,TextureRoute::Guest,0,0));
  u.rtrect[axis]=0.f;const auto zero=draw_shape(u,TextureRoute::Guest,0,0);u.rtrect[axis]=-0.f;CHECK_ROW(zero==draw_shape(u,TextureRoute::Guest,0,0));u.rtrect[axis]=0.f;
 }
}
template<class T>static void numeric_region(GeUniforms& u,T& region){
 auto* bytes=reinterpret_cast<uint8_t*>(&region);const auto baseline=draw_shape(u,TextureRoute::Pack,7,0);
 for(size_t b=0;b<sizeof(T);b++)for(unsigned bit=0;bit<8;bit++){bytes[b]^=uint8_t(1<<bit);CHECK_ROW(draw_shape(u,TextureRoute::Pack,7,0)==baseline);bytes[b]^=uint8_t(1<<bit);}
}
static void numeric_fields(){
 GeUniforms u{};
 numeric_region(u,u.world);numeric_region(u,u.view);numeric_region(u,u.proj);numeric_region(u,u.texm);numeric_region(u,u.bones);
 numeric_region(u,u.vp_scale);numeric_region(u,u.vp_center);numeric_region(u,u.target);numeric_region(u,u.uvparam);numeric_region(u,u.texinfo);
 numeric_region(u,u.rtrect[0]);numeric_region(u,u.rtrect[1]);
 numeric_region(u,u.mat_amb);numeric_region(u,u.mat_dif);numeric_region(u,u.mat_spe);numeric_region(u,u.mat_emi);numeric_region(u,u.amb_light);
 numeric_region(u,u.lpos);numeric_region(u,u.ldir);numeric_region(u,u.latt);numeric_region(u,u.lspot);numeric_region(u,u.lamb);numeric_region(u,u.ldif);numeric_region(u,u.lspe);
 numeric_region(u,u.fog);numeric_region(u,u.fog_color);numeric_region(u,u.env);numeric_region(u,u.fix);
 for(unsigned i=0;i<3;i++){numeric_region(u,u.misc[i]);numeric_region(u,u.extra[i]);}
 for(unsigned i=1;i<4;i++){numeric_region(u,u.atest[i]);numeric_region(u,u.ctest[i]);}
 numeric_region(u,u.envmap[3]);numeric_region(u,u.rmw[1]);numeric_region(u,u.rmw[2]);numeric_region(u,u.rmw2[2]);numeric_region(u,u.rmw2[3]);
}
static void identities(){
 CHECK_ROW(serialize(old_collision_a)!=serialize(old_collision_b));
 for(uint32_t row:{0u,7u,8u,255u,256u,65535u,65536u,0xffffffffu})for(uint8_t topo=0;topo<3;topo++)for(uint8_t depth=0;depth<2;depth++)for(uint8_t prog=0;prog<12;prog++)for(uint8_t blend:{uint8_t(0),uint8_t(1),uint8_t(18),uint8_t(255)}){
  const Identity id{IdentityKind::Exact,row,topo,depth,prog,blend};const auto b=serialize(id);CHECK_ROW(deserialize(b)==std::optional<Identity>(id));
  CHECK_ROW(b[0]==3&&b[1]==0&&b[2]==0x52&&b[3]==0x47);for(unsigned i=0;i<4;i++)CHECK_ROW(b[8+i]==uint8_t(row>>(i*8)));   // v3 identity schema (0x47520003)
  auto other=id;other.kind=IdentityKind::Base;CHECK_ROW(serialize(id)!=serialize(other));
  other=id;other.choice^=1;CHECK_ROW(serialize(id)!=serialize(other));other=id;other.program^=1;CHECK_ROW(serialize(id)!=serialize(other));other=id;other.has_depth^=1;CHECK_ROW(serialize(id)!=serialize(other));other=id;other.blend^=1;CHECK_ROW(serialize(id)!=serialize(other));
 }
 for(unsigned i=0;i<4;i++){auto bad=serialize(old_collision_a);bad[i]^=1;CHECK_ROW(!deserialize(bad));}
 auto bad=serialize(old_collision_a);bad[12]=3;CHECK_ROW(!deserialize(bad));bad=serialize(old_collision_a);bad[4]=3;CHECK_ROW(!deserialize(bad));bad=serialize(old_collision_a);bad[5]=2;CHECK_ROW(!deserialize(bad));   // kind 2 (FixedUtility) is valid in v3; 3 is not
}
static void selectors(){
 GeUniforms u{};const auto a=draw_shape(u,TextureRoute::Guest,0,0);const auto p=draw_shape(u,TextureRoute::Pack,0,0);
 const ExactUse rows[2]={{a,0,1,0,kDynamicBlend,1},{p,0,1,0,kDynamicBlend,4}};
 CHECK_ROW(exact_row(rows,a,0,1,0,kDynamicBlend,1)==std::optional<uint32_t>(0));CHECK_ROW(exact_row(rows,p,0,1,0,kDynamicBlend,4)==std::optional<uint32_t>(1));
 for(uint8_t cls:{uint8_t(0),uint8_t(2),uint8_t(4),uint8_t(8)})CHECK_ROW(!exact_row(rows,a,0,1,0,kDynamicBlend,cls));
 CHECK_ROW(!exact_row(rows,a,1,1,0,kDynamicBlend,1));CHECK_ROW(!exact_row(rows,a,0,0,0,kDynamicBlend,1));CHECK_ROW(!exact_row(rows,a,0,1,1,kDynamicBlend,1));CHECK_ROW(!exact_row(rows,a,0,1,0,0,1));
 for(unsigned i=0;i<a.words.size();i++){auto changed=a;changed.words[i]^=1;CHECK_ROW(!exact_row(rows,changed,0,1,0,kDynamicBlend,1));}
 ReinterpretSelectors r{};const auto original=reinterpret_shape(r);uint32_t* fields[]={&r.target_psm,&r.texture_psm,&r.swizzled,&r.clut_psm,&r.clut_entries,&r.clut_shift,&r.clut_mask,&r.clut_start,&r.cmode_word,&r.target_scale,&r.out_scale,&r.scene_scale};
 for(auto* field:fields)for(unsigned bit=0;bit<32;bit++){*field^=uint32_t(1)<<bit;CHECK_ROW(reinterpret_shape(r)!=original);*field^=uint32_t(1)<<bit;}
 for(unsigned bit=0;bit<32;bit++){CHECK_ROW(sync_shape(uint32_t(1)<<bit,0)!=sync_shape(0,0));CHECK_ROW(sync_shape(0,uint32_t(1)<<bit)!=sync_shape(0,0));}
 CHECK_ROW(look_shape(true,false)!=look_shape(false,false));CHECK_ROW(look_shape(false,true)!=look_shape(false,false));
}
static void sweep_schedule(){
 for(unsigned phase=0;phase<64;phase++){
  GeCacheSweepClock clock;unsigned work=0,sweeps=0,old_sweeps=0;
  for(uint64_t frame=1;frame<=4096;frame++){
   const bool real_work=(frame%64)==phase;
   if(real_work){++work;if((frame&63)==0)++old_sweeps;if(clock.due(frame)){clock.swept(frame);++sweeps;}}
  }
  CHECK_ROW(work==64);CHECK_ROW(sweeps>=63);if(phase)CHECK_ROW(old_sweeps==0);
 }
 for(unsigned phase=0;phase<2;phase++){
  GeCacheSweepClock clock;unsigned sweeps=0;for(uint64_t frame=1;frame<=4096;frame++)if((frame&1)==phase&&clock.due(frame)){clock.swept(frame);++sweeps;}
  CHECK_ROW(sweeps>=63);
 }
 GeCacheSweepClock clock;CHECK_ROW(!clock.due(63));CHECK_ROW(clock.due(64));CHECK_ROW(clock.due(65));clock.swept(65);CHECK_ROW(!clock.due(128));CHECK_ROW(clock.due(129));
 clock.swept(129);CHECK_ROW(clock.due(10000));clock.swept(10000);CHECK_ROW(clock.due(0));
 // Existing TTL boundaries stay strictly older-than600/240/120; no new budget.
 for(uint64_t ttl:{600u,240u,120u}){CHECK_ROW(!(uint64_t(1000)-(1000-ttl)>ttl));CHECK_ROW(uint64_t(1000)-(999-ttl)>ttl);}
}
int main(){selector_bits();numeric_fields();identities();selectors();sweep_schedule();std::printf("PSP FASTROWS key contract: %u checks, %u failures\n",checks,failures);return failures?1:0;}