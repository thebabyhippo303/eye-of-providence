// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// Actual private frames supplied by the caller; no game text/art is embedded.
#include "translation_pack.hpp"
#include "ge_text_run_plan.hpp"
#include "gecap.h"
#include <cstdio>
#include <cstring>
using namespace nimbus;
static unsigned checks=0,failures=0;
#define CHECK(c) do{checks++;if(!(c)){failures++;std::fprintf(stderr,"FAIL %u %s\n",__LINE__,#c);}}while(0)
static unsigned actions(const gecore::GeTextRunPlan& plan) {
 unsigned n=0;for(unsigned i=0;i<10000;i++)if(plan.action(i))n++;return n;
}
int main(int argc,char**argv) {
 if(argc!=6)return 2;
 const unsigned expected=unsigned(std::strtoul(argv[3],nullptr,10)),expected_frames=unsigned(std::strtoul(argv[4],nullptr,10));
 std::string message;auto pack=sagas::TranslationPack::open(argv[1],"NPJH50107",&message);CHECK(pack);
 if(!pack){std::fprintf(stderr,"%s\n",message.c_str());return 1;}
 auto hd=sagas::PspTexPack::open(argv[5],&message);CHECK(hd);if(!hd)return 1;
 gecore::GeTextRunRules rules;
 if(auto* all=pack->text_runs())for(const auto& rule:all->rules)if(rule.kind!=gecore::GeTextRuleKind::GlyphRun)rules.rules.push_back(rule);
 CHECK(!rules.rules.empty());
 for(const auto& rule:rules.rules) {
  sagas::PspTexPack::Result source,english,base;
  CHECK(hd->resolve_ex(rule.source_key.c_str(),2,&source)==1);
  for(unsigned cycle=0;cycle<12;cycle++) {
   CHECK(sagas::TranslationPack::resolve_layer(pack.get(),hd.get(),rule.source_key.c_str(),0,&base)==0);
   CHECK(sagas::TranslationPack::resolve_layer(pack.get(),hd.get(),rule.source_key.c_str(),2,&base)==1);
   CHECK(base.w==source.w&&base.h==source.h&&!std::memcmp(base.rgba,source.rgba,size_t(base.w)*base.h*4));
   CHECK(sagas::TranslationPack::resolve_layer(nullptr,hd.get(),rule.source_key.c_str(),2,&base)==1);
   CHECK(base.w==source.w&&base.h==source.h&&!std::memcmp(base.rgba,source.rgba,size_t(base.w)*base.h*4));
   CHECK(sagas::TranslationPack::resolve_layer(pack.get(),nullptr,rule.asset_key.c_str(),0,&english)==1);
  }
 }
 auto* reader=gecap_reader_open(argv[2]);CHECK(reader);if(!reader)return 1;
 NgeOptions options{};gecap_reader_options(reader,&options);NgeMem memory=gecap_replay_mem(reader);auto* decoder=nge_dec_create(&memory,&options);
 GecapFrameResult frame{};int result;unsigned frames=0;gecore::GeTextRunPlan plan;
 auto ready=[&](const gecore::GeTextRunRule& rule){sagas::PspTexPack::Result image;return pack->resolve(rule.asset_key.c_str(),&image)==1;};
 while((result=gecap_replay_next(reader,decoder,&frame))>0) {
  CHECK(frame.match);CHECK(!nimbus_ge_frame_validate(frame.frame,frame.frame_bytes));
  auto* f=static_cast<const NimbusGeFrameHeader*>(frame.frame);auto* bytes=reinterpret_cast<const uint8_t*>(f);
  std::vector<uint8_t> before(bytes,bytes+frame.frame_bytes);
  plan.build(f,&rules,ready);CHECK(actions(plan)==expected);unsigned draw_index=0,sprites=0;
  for(auto* rec=nimbus_ge_first(f);rec;rec=nimbus_ge_next(f,rec))if(rec->kind==NGE_DRAW) {
   const auto* action=plan.action(draw_index++);if(!action)continue;CHECK(action->first);
   const auto& rule=*action->rule;sprites+=rule.kind==gecore::GeTextRuleKind::Sprite;
   const auto& draw=*static_cast<const NimbusGeDraw*>(nimbus_ge_payload(rec));NgeVtxLayout layout;CHECK(!nge_vtx_layout(draw.vtype,&layout));
   sagas::PspTexPack::Result image;CHECK(pack->resolve(rule.asset_key.c_str(),&image)==1);
   for(unsigned i=0;i<draw.vertex_count;i++) {
    NgeVertex source;nge_vtx_decode(&layout,bytes+draw.vtx_blob_off+size_t(i)*layout.total,&source);
    gecore::GeVertex vertex{};std::memcpy(vertex.pos,source.pos,sizeof vertex.pos);std::memcpy(vertex.uv,source.uv,sizeof vertex.uv);vertex.color=source.rgba;
    vertex.nrm[0]=17;vertex.w[2]=29;auto original=vertex;
    gecore::GeTextRunPlan::apply_quad(rule,vertex,image.w,image.h);
    CHECK(!std::memcmp(original.pos,vertex.pos,sizeof vertex.pos));CHECK(original.color==vertex.color);
    CHECK(!std::memcmp(original.nrm,vertex.nrm,sizeof vertex.nrm));CHECK(!std::memcmp(original.w,vertex.w,sizeof vertex.w));
    const float width=layout.through?float(image.w):1.f,height=layout.through?float(image.h):1.f;
    CHECK(std::fabs(vertex.uv[0])<0.01f||std::fabs(vertex.uv[0]-width)<0.01f);
    CHECK(std::fabs(vertex.uv[1])<0.01f||std::fabs(vertex.uv[1]-height)<0.01f);
   }
   gecore::GeTextRunRules single;single.rules.push_back(rule);
   auto bad=single;bad.rules[0].source_key+="0";gecore::GeTextRunPlan negative;negative.build(f,&bad,ready);CHECK(actions(negative)==0);
   bad=single;bad.rules[0].source_uv[0]+=0.5f;negative.build(f,&bad,ready);CHECK(actions(negative)==0);
   bad=single;bad.rules[0].target_w++;negative.build(f,&bad,ready);CHECK(actions(negative)==0);
   bad=single;bad.rules[0].kind=rule.kind==gecore::GeTextRuleKind::Sprite?gecore::GeTextRuleKind::TriangleStrip:gecore::GeTextRuleKind::Sprite;
   negative.build(f,&bad,ready);CHECK(actions(negative)==0);
  }
  CHECK(!std::memcmp(before.data(),bytes,frame.frame_bytes));
  plan.build(f,nullptr,ready);CHECK(actions(plan)==0);plan.build(f,&rules,[](const auto&){return false;});CHECK(actions(plan)==0);
  auto altered=before;auto* nonidentity=reinterpret_cast<NimbusGeFrameHeader*>(altered.data());
  for(auto* rec=nimbus_ge_first(nonidentity);rec;rec=nimbus_ge_next(nonidentity,rec))if(rec->kind==NGE_STATE) {
   auto* state=const_cast<NimbusGeState*>(static_cast<const NimbusGeState*>(nimbus_ge_payload(rec)));
   state->reg[gecore::OP_USCALE]=(gecore::OP_USCALE<<24)|0x400000;
  }
  plan.build(nonidentity,&rules,ready);CHECK(actions(plan)==sprites); // transformed word rules refuse changed UV state
  free(frame.frame);frames++;
 }
 CHECK(result==0);CHECK(frames==expected_frames);nge_dec_destroy(decoder);gecap_reader_close(reader);
 std::printf("text_quad_contract: %u checks, %u failures, %u real frames\n",checks,failures,frames);return failures?1:0;
}
