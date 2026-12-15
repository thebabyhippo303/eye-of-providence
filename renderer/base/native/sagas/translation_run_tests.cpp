// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// Replays actual private captures; no game payload/text is embedded in this test.
#include "translation_pack.hpp"
#include "ge_text_run_plan.hpp"
#include "gecap.h"
#include <cstdio>
#include <cstring>
using namespace nimbus;
static unsigned checks=0,failures=0;
#define CHECK(c) do{checks++;if(!(c)){failures++;std::fprintf(stderr,"FAIL %u %s\n",__LINE__,#c);}}while(0)
static unsigned count(const gecore::GeTextRunPlan& plan,unsigned* first=nullptr) {
 unsigned n=0,heads=0;for(unsigned i=0;i<10000;i++)if(auto* a=plan.action(i)){n++;heads+=a->first;}
 if(first)*first=heads;return n;
}
static void relocation_contract(sagas::TranslationPack& pack,const gecore::GeTextRunRules& all,const char* first,const char* second) {
 gecore::GeTextRunRules rules;for(const auto& rule:all.rules)if(rule.ink_identity)rules.rules.push_back(rule);CHECK(rules.rules.size()>=2);
 struct Observation { unsigned capture;std::array<float,4> uv; };
 std::map<uint64_t,std::vector<Observation>> masks;unsigned frame_count=0,start_checks=checks,start_failures=failures;
 auto ready=[&](const gecore::GeTextRunRule& rule){sagas::PspTexPack::Result image;return pack.resolve(rule.asset_key.c_str(),&image)==1;};
 const char* captures[2]={first,second};
 for(unsigned capture=0;capture<2;capture++) {
  auto* reader=gecap_reader_open(captures[capture]);CHECK(reader);if(!reader)continue;
  NgeOptions options{};gecap_reader_options(reader,&options);NgeMem memory=gecap_replay_mem(reader);auto* decoder=nge_dec_create(&memory,&options);
  GecapFrameResult frame{};int result;gecore::GeTextRunPlan plan;
  while((result=gecap_replay_next(reader,decoder,&frame))>0) {
   CHECK(frame.match);auto* f=static_cast<const NimbusGeFrameHeader*>(frame.frame);auto* bytes=reinterpret_cast<const uint8_t*>(f);
   plan.build(f,&rules,ready);unsigned heads=0;CHECK(count(plan,&heads)>0);CHECK(heads==1);
   unsigned draw_index=0,begin=0;
   for(auto* record=nimbus_ge_first(f);record;record=nimbus_ge_next(f,record))if(record->kind==NGE_DRAW) {
    unsigned current=draw_index++;const auto* action=plan.action(current);if(!action)continue;if(action->first)begin=current;
    size_t glyph=current-begin;CHECK(glyph<action->rule->glyphs.size());if(glyph>=action->rule->glyphs.size())continue;
    const auto& draw=*static_cast<const NimbusGeDraw*>(nimbus_ge_payload(record));NgeVtxLayout layout;CHECK(!nge_vtx_layout(draw.vtype,&layout));
    NgeVertex a,b;nge_vtx_decode(&layout,bytes+draw.vtx_blob_off,&a);nge_vtx_decode(&layout,bytes+draw.vtx_blob_off+layout.total,&b);
    masks[action->rule->glyphs[glyph].ink_hash].push_back({capture,{a.uv[0],a.uv[1],b.uv[0],b.uv[1]}});
   }
   auto independent=rules;for(auto& rule:independent.rules)rule.source_key="tex1_256x256_0000000000000000_0000000000000000_4";
   gecore::GeTextRunPlan fresh;fresh.build(f,&independent,ready);CHECK(count(fresh)==count(plan)); // no whole-atlas key dependency
   for(auto& rule:independent.rules)rule.ink_identity=false;fresh.build(f,&independent,ready);CHECK(count(fresh)==0); // old mode remains exact
   free(frame.frame);frame_count++;
  }
  CHECK(result==0);nge_dec_destroy(decoder);gecap_reader_close(reader);
 }
 unsigned relocated=0;
 for(const auto& item:masks) {
  bool different=false;
  for(const auto& a:item.second)for(const auto& b:item.second)if(a.capture!=b.capture&&a.uv!=b.uv){different=true;break;}
  relocated+=different;
 }
 CHECK(relocated>0);
 std::printf("ink_relocation_contract: %u checks, %u failures, %u real frames, %u relocated ink masks\n",checks-start_checks,failures-start_failures,frame_count,relocated);
}
int main(int argc,char**argv) {
 if(argc<3||argc>6)return 2;
 const unsigned source_count=argc>=4?unsigned(std::strtoul(argv[3],nullptr,10)):43;
 const unsigned expected_frames=argc>=5?unsigned(std::strtoul(argv[4],nullptr,10)):4;
 std::string message;auto pack=sagas::TranslationPack::open(argv[1],"NPJH50107",&message);
 CHECK(pack);if(!pack){std::fprintf(stderr,"%s\n",message.c_str());return 1;}
 const auto* all=pack->text_runs();CHECK(all);if(!all)return 1;
 gecore::GeTextRunRules selected;for(const auto& rule:all->rules)if(rule.glyphs.size()==source_count)selected.rules.push_back(rule);
 const auto* rules=&selected;CHECK(rules->rules.size()==1);if(rules->rules.size()!=1)return 1;
 unsigned expected=0;for(const auto& glyph:rules->rules[0].glyphs)expected+=!glyph.preserve;
 auto* reader=gecap_reader_open(argv[2]);CHECK(reader);if(!reader)return 1;
 NgeOptions options{};gecap_reader_options(reader,&options);NgeMem memory=gecap_replay_mem(reader);auto* decoder=nge_dec_create(&memory,&options);
 GecapFrameResult frame{};int result;unsigned frames=0;gecore::GeTextRunPlan plan;
 auto ready=[&](const gecore::GeTextRunRule& rule){sagas::PspTexPack::Result image;return pack->resolve(rule.asset_key.c_str(),&image)==1;};
 while((result=gecap_replay_next(reader,decoder,&frame))>0) {
  CHECK(frame.match);CHECK(!nimbus_ge_frame_validate(frame.frame,frame.frame_bytes));
  const auto* f=static_cast<const NimbusGeFrameHeader*>(frame.frame);
  std::vector<uint8_t> before(static_cast<const uint8_t*>(frame.frame),static_cast<const uint8_t*>(frame.frame)+frame.frame_bytes);
  plan.build(f,rules,ready);unsigned heads=0;CHECK(count(plan,&heads)==expected);CHECK(heads==1);
  unsigned original_head=0;while(original_head<10000&&!(plan.action(original_head)&&plan.action(original_head)->first))original_head++;
  if(rules->rules[0].glyphs.back().preserve) {
   unsigned head=0;while(head<10000&&!(plan.action(head)&&plan.action(head)->first))head++;
   CHECK(head<10000&&plan.action(head+source_count-1)==nullptr);
   CHECK(head<10000&&plan.action(head+source_count-2)!=nullptr);
  }
  CHECK(!std::memcmp(before.data(),frame.frame,frame.frame_bytes));
  plan.build(f,nullptr,ready);CHECK(count(plan)==0);
  plan.build(f,rules,[](const auto&){return false;});CHECK(count(plan)==0);
  auto wrong=*rules;if(wrong.rules[0].ink_identity)wrong.rules[0].source_w++;else wrong.rules[0].source_key+="0";plan.build(f,&wrong,ready);CHECK(count(plan)==0);
  wrong=*rules;if(wrong.rules[0].ink_identity)wrong.rules[0].glyphs[5].ink_hash^=1;else wrong.rules[0].glyphs[5].uv[0]+=1;plan.build(f,&wrong,ready);CHECK(count(plan)==0);
  wrong=*rules;wrong.rules[0].glyphs[5].color^=0x00000001;plan.build(f,&wrong,ready);CHECK(count(plan)==0);
  wrong=*rules;wrong.rules[0].glyphs.pop_back();plan.build(f,&wrong,ready);CHECK(count(plan)==0); // no partial suppression
  if(rules->rules[0].ink_identity) {
   wrong=*rules;wrong.rules[0].glyphs[5].uv[0]+=1;plan.build(f,&wrong,ready);CHECK(count(plan)==expected); // source-cell relocation independent
   wrong=*rules;wrong.rules[0].ink_rgb^=1;plan.build(f,&wrong,ready);CHECK(count(plan)==0);
   wrong=*rules;wrong.rules[0].glyphs[5].ink_hash=0;plan.build(f,&wrong,ready);CHECK(count(plan)==0);
   auto corrupt=before;auto* bad_frame=reinterpret_cast<NimbusGeFrameHeader*>(corrupt.data());
   for(auto* record=nimbus_ge_first(bad_frame);record;record=nimbus_ge_next(bad_frame,record))if(record->kind==NGE_TEXTURE) {
    const auto* texture=static_cast<const NimbusGeTexture*>(nimbus_ge_payload(record));
    if(texture->psm==rules->rules[0].source_psm&&texture->w[0]==rules->rules[0].source_w&&texture->h[0]==rules->rules[0].source_h&&texture->clut_blob_bytes)corrupt[texture->clut_blob_off]^=1;
   }
   gecore::GeTextRunPlan bad_source;bad_source.build(bad_frame,rules,ready);CHECK(count(bad_source)==0); // actual wrong source palette
   if(frames==0)for(uint32_t bits:{0x7f7fffffu,0x7fc00000u}) {
    auto invalid=before;auto* invalid_frame=reinterpret_cast<NimbusGeFrameHeader*>(invalid.data());unsigned draw=0;
    for(auto* record=nimbus_ge_first(invalid_frame);record;record=nimbus_ge_next(invalid_frame,record))if(record->kind==NGE_DRAW&&draw++==original_head) {
     const auto& d=*static_cast<const NimbusGeDraw*>(nimbus_ge_payload(record));NgeVtxLayout layout;CHECK(!nge_vtx_layout(d.vtype,&layout));CHECK(layout.tfmt==3);
     if(layout.tfmt==3)std::memcpy(invalid.data()+d.vtx_blob_off+layout.t_off,&bits,4);
    }
    gecore::GeTextRunPlan invalid_uv;invalid_uv.build(invalid_frame,rules,ready);CHECK(count(invalid_uv)==0);
   }
  }
  wrong=*rules;wrong.rules.push_back(wrong.rules[0]);wrong.rules.back().id+="0";plan.build(f,&wrong,ready);CHECK(count(plan)==0); // no first-rule ambiguity

  wrong=*rules;for(auto& glyph:wrong.rules[0].glyphs){glyph.box[0]-=4;glyph.box[2]-=4;}wrong.rules[0].box[0]-=4;
  plan.build(f,&wrong,ready);CHECK(count(plan)==expected); // whole run translation is permitted
  std::vector<uint8_t> omitted=before;auto* dedup=reinterpret_cast<NimbusGeFrameHeader*>(omitted.data());
  for(auto* rec=nimbus_ge_first(dedup);rec;rec=nimbus_ge_next(dedup,rec))if(rec->kind==NGE_TEXTURE){auto* tex=const_cast<NimbusGeTexture*>(static_cast<const NimbusGeTexture*>(nimbus_ge_payload(rec)));tex->level_blob_bytes[0]=0;tex->clut_blob_bytes=0;}
  plan.build(dedup,rules,ready);CHECK(count(plan)==expected); // known exact dedupe identity
  gecore::GeTextRunPlan cold; cold.build(dedup,rules,ready);CHECK(count(cold)==0); // omitted unknown source fails visible
  auto restore=[&](const auto& identity,const NimbusGeTexture** texture,const uint8_t** bytes) {
   for(auto* rec=nimbus_ge_first(f);rec;rec=nimbus_ge_next(f,rec))if(rec->kind==NGE_TEXTURE) {
    const auto* t=static_cast<const NimbusGeTexture*>(nimbus_ge_payload(rec));
    std::array<uint64_t,8> key={t->addr[0],t->version,t->content_hash,uint64_t(t->psm)|(uint64_t(t->swizzle)<<8)|(uint64_t(t->clut_psm)<<16),uint64_t(t->w[0])|(uint64_t(t->h[0])<<16)|(uint64_t(t->bufw[0])<<32),uint64_t(t->clut_addr)|(uint64_t(t->reserved0)<<32),uint64_t(t->clut_shift)|(uint64_t(t->clut_mask)<<8)|(uint64_t(t->clut_start)<<16),t->clut_entries};
    if(key==identity){*texture=t;*bytes=reinterpret_cast<const uint8_t*>(f);return true;}
   }return false;
  };
  cold.build(dedup,rules,ready,restore);CHECK(count(cold)==expected); // existing exact retained-source view
  for(auto* record=nimbus_ge_first(dedup);record;record=nimbus_ge_next(dedup,record))if(record->kind==NGE_TEXTURE) {
   auto* texture=const_cast<NimbusGeTexture*>(static_cast<const NimbusGeTexture*>(nimbus_ge_payload(record)));texture->version++;
  }
  cold.build(dedup,rules,ready,restore);CHECK(count(cold)==0); // unknown omitted version is never fabricated
  if(frames==0&&rules->rules[0].ink_identity&&rules->rules[0].source_w==256&&rules->rules[0].source_h==256) {
   gecore::GeTextRunPlan bounded;
   for(unsigned generation=0;generation<131;generation++) {
    auto data=before;auto* version=reinterpret_cast<NimbusGeFrameHeader*>(data.data());
    for(auto* record=nimbus_ge_first(version);record;record=nimbus_ge_next(version,record))if(record->kind==NGE_TEXTURE) {
     auto* texture=const_cast<NimbusGeTexture*>(static_cast<const NimbusGeTexture*>(nimbus_ge_payload(record)));texture->version+=generation;
    }
    bounded.build(version,rules,ready);CHECK(count(bounded)==expected);
   }
   auto data=before;auto* oldest=reinterpret_cast<NimbusGeFrameHeader*>(data.data());
   for(auto* record=nimbus_ge_first(oldest);record;record=nimbus_ge_next(oldest,record))if(record->kind==NGE_TEXTURE) {
    auto* texture=const_cast<NimbusGeTexture*>(static_cast<const NimbusGeTexture*>(nimbus_ge_payload(record)));texture->level_blob_bytes[0]=0;texture->clut_blob_bytes=0;
   }
   bounded.build(oldest,rules,ready);CHECK(count(bounded)==0); //8MiB mask budget evicts oldest of131x64KiB
   bounded.build(oldest,rules,ready,restore);CHECK(count(bounded)==expected);
  }

  free(frame.frame);frames++;
 }
 CHECK(result==0);CHECK(frames==expected_frames);nge_dec_destroy(decoder);gecap_reader_close(reader);
 if(argc==6)relocation_contract(*pack,*all,argv[2],argv[5]);
 std::printf("text_run_contract: %u checks, %u failures, %u real frames\n",checks,failures,frames);
 return failures?1:0;
}
