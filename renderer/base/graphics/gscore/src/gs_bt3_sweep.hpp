// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#include "gs_dev_env.hpp"   // 2.2 NOPROF: NIMBUS_DEVENV (guarded; this file is included inside the GsHw class of gs_hw.cpp, after <cstdlib>)
// Proven sprite coverage and adjacent dead stores, BT3 only. No effect-class skips.
bool bt3_sweep_on() const {
  static const bool on=[] {const char* e=NIMBUS_DEVENV("GSCORE_BT3_SWEEP");return !e||e[0]!='0';}();
  return rows21 && !exact && on;
}
struct SweepRect {int64_t x0,y0,x1,y1;};
uint64_t sweep_rects=0,sweep_stores=0,sweep_identity=0,sweep_opaque=0,sweep_alpha_tests=0,sweep_palette_stores=0,sweep_scratch_stores=0,sweep_composites=0;
bool sweep_rect(const DrawCtx& c,SweepRect* out,bool flat) {
  if((c.ext && c.ext->scanmsk) || (c.draw->prim_type&7u)!=6u || c.draw->vertex_count<6 || c.draw->vertex_count%6 || c.draw->vertex_count>1536 || c.fge() || c.aa1())return false;
  const auto* v=c.verts;const uint32_t count=c.draw->vertex_count/6u;
  SweepRect boxes[256];int64_t area=0;SweepRect all{INT64_MAX,INT64_MAX,INT64_MIN,INT64_MIN};
  for(uint32_t q=0;q<count;q++){
    const auto& a=v[q*6];SweepRect b{};int64_t* coords[4]={&b.x0,&b.y0,&b.x1,&b.y1};
    for(unsigned j=0;j<4;j++){const float x=a.sp0[j];if(!std::isfinite(x)||std::fabs(x)>1048576.0f||x!=std::floor(x))return false;*coords[j]=(int64_t)x;}
    if(b.x1<=b.x0 || b.y1<=b.y0)return false;
    for(uint32_t j=0;j<6;j++){
      const auto& k=v[q*6+j];
      if(k.pos[2]!=v[0].pos[2] || (flat&&(k.col!=v[0].col||k.fcol!=v[0].fcol)))return false;
      const bool right=j==1||j==3||j==4,bottom=j==2||j==4||j==5;
      if(k.pos[0]!=float(right?b.x1:b.x0)/16.0f || k.pos[1]!=float(bottom?b.y1:b.y0)/16.0f)return false;
      if(std::memcmp(k.sp0,a.sp0,16))return false;
    }
    for(uint32_t j=0;j<q;j++)if(b.x0<boxes[j].x1&&boxes[j].x0<b.x1&&b.y0<boxes[j].y1&&boxes[j].y0<b.y1)return false;
    boxes[q]=b;area+=(b.x1-b.x0)*(b.y1-b.y0);
    all={std::min(all.x0,b.x0),std::min(all.y0,b.y0),std::max(all.x1,b.x1),std::max(all.y1,b.y1)};
  }
  if(area!=(all.x1-all.x0)*(all.y1-all.y0))return false;
  *out=all;return true;
}
bool sweep_flat_rect(const DrawCtx& c){
  if(!bt3_sweep_on()||active_vu_mode||c.tme()||c.draw->vertex_count<=6)return false;
  SweepRect b;if(!sweep_rect(c,&b,true))return false;
  NimbusGsVertex v[6];const auto& a=c.verts[0];
  for(unsigned j=0;j<6;j++){
    v[j]=c.verts[j];v[j].pos[0]=float(c.verts[j].pos[0]==a.sp0[0]/16.0f?b.x0:b.x1)/16.0f;
    v[j].pos[1]=float(c.verts[j].pos[1]==a.sp0[1]/16.0f?b.y0:b.y1)/16.0f;
    v[j].sp0[0]=float(b.x0);v[j].sp0[1]=float(b.y0);v[j].sp0[2]=float(b.x1);v[j].sp0[3]=float(b.y1);
  }
  NimbusGsDraw d=*c.draw;d.vertex_count=6;d.vtx_bytes=sizeof v;
  DrawCtx next=c;next.draw=&d;next.verts=v;++sweep_rects;draw(next);return true;
}
struct SweepPending {
  bool live=false;uint32_t channels=0,ord=0,off=0;SweepRect box{};
  NimbusGsDraw d{};NimbusGsState s{};NimbusGsStateExt ext{};bool has_ext=false,has_texture=false;NimbusGsTexture texture{};NimbusGsTarget t{};std::vector<NimbusGsVertex> v;
  DrawCtx context() const {DrawCtx c;c.draw=&d;c.state=&s;c.target=&t;c.texture=has_texture?&texture:nullptr;c.ext=has_ext?&ext:nullptr;c.ctx=d.context&1u;c.verts=v.data();return c;}
} sweep_pending;
void sweep_flush(){
  if(!sweep_pending.live)return;sweep_pending.live=false;
  const uint32_t saved=walk_ord,saved_off=walk_off;walk_ord=sweep_pending.ord;walk_off=sweep_pending.off;draw(sweep_pending.context());walk_ord=saved;walk_off=saved_off;
}
// Actual unconditional channel overwrites, not just the nominal FRAME mask.
uint32_t sweep_overwrites(const DrawCtx& c,SweepRect* box){
  if(ol_active || c.target->fbp_block==0x1c00u || c.target->fb_psm!=PSMCT32 || c.state->pabe || !sweep_rect(c,box,!c.tme()))return 0;
  const Alpha blend=alpha_reg(c.ctx?c.state->alpha_2:c.state->alpha_1);
  // This sequence is consumed by native fog without writing the nominal alpha.
  // It must not be used as evidence that a preceding alpha store is dead.
  if(c.tme()&&c.texture&&c.texture->psm==PSMT8H&&c.texture->tbp0_block==0x1c00u&&c.target->fbmsk==0x00ffffffu&&blend.a==0&&blend.b==2&&blend.c==0&&blend.d==1)return 0;
  const Test t=test_reg(c.ctx?c.state->test_2:c.state->test_1);
  if(t.date || (t.ate&&t.atst!=1) || (t.zte&&t.ztst!=1))return 0;
  const Scissor sc=scissor_reg(c.ctx?c.state->scissor_2:c.state->scissor_1);
  box->x0=std::max(box->x0,int64_t(sc.x0)*16);box->y0=std::max(box->y0,int64_t(sc.y0)*16);
  box->x1=std::min(box->x1,int64_t(sc.x1+1)*16);box->y1=std::min(box->y1,int64_t(sc.y1+1)*16);
  if(box->x1<=box->x0||box->y1<=box->y0)return 0;
  if(c.tme()){
    if(!c.texture)return 0;const TexRec* tr=texrecs.find(c.texture->id);if(!tr||!tr->has_src)return 0;
    // 2.1 (GPU, 4x): the depth / ID table drawn into the frame's alpha (T8H of the 0x1C00 page, FBMSK 0x00FFFFFF, (Cs - Cd) * As + Cd) writes
    // every pixel's alpha from the table whatever kind of target holds the page, and reads neither the frame nor its alpha: the alpha fill the
    // game lays down just before it is a dead store. GSCORE_BT3_SWEEP_TABLE=0: only colour-target sources count, as before.
    static const bool table_on=[]{const char* e=NIMBUS_DEVENV("GSCORE_BT3_SWEEP_TABLE");return !e||e[0]!='0';}();
    const bool table=table_on&&c.texture->psm==PSMT8H&&c.texture->tbp0_block==0x1c00u&&c.target->fbmsk==0x00ffffffu&&blend.a==0&&blend.b==1&&blend.c==0&&blend.d==1;
    if(tr->src.kind!=NGS_SRC_UPLOAD && !(tr->src.kind==NGS_SRC_TARGET && (!tr->src.tgt_depth||table) && tr->src.tgt_bp_block!=c.target->fbp_block))return 0;
  }
  uint32_t channels=0;for(unsigned i=0;i<4;i++)if(((c.target->fbmsk>>(i*8u))&255u)==0u)channels|=1u<<i;
  if(c.abe()){
    const Alpha a=alpha_reg(c.ctx?c.state->alpha_2:c.state->alpha_1);
    const auto term=[](uint32_t x){return std::min(x,2u);};
    bool copy=a.a==0&&a.c==2&&a.fix==128&&term(a.b)==term(a.d)&&term(a.b)!=0;
    if(a.a==0&&a.c==0&&term(a.b)==term(a.d)&&term(a.b)!=0&&(!c.tme()||(c.texture&&!c.texture->tcc))){
      copy=true;for(uint32_t i=0;i<c.draw->vertex_count;i++)if(ch(c.verts[i].col,3)!=128||ch(c.verts[i].fcol,3)!=128)copy=false;
    }
    if(!copy)channels&=8u;
  }
  return channels;
}
bool sweep_dispatch(const DrawCtx& c){
  if(!bt3_sweep_on())return false;
  SweepRect box{};const uint32_t overwrites=sweep_overwrites(c,&box);
  if(sweep_pending.live){
    const auto& p=sweep_pending;
    const Alpha a=alpha_reg(c.ctx?c.state->alpha_2:c.state->alpha_1);
    const bool reads_old_alpha=(p.channels&8u)&&c.abe()&&a.c==1&&a.a!=a.b&&(c.target->fbmsk&0x00ffffffu)!=0x00ffffffu;
    if(!reads_old_alpha && c.target->fbp_block==p.t.fbp_block&&c.target->fbw==p.t.fbw&&c.target->fb_psm==p.t.fb_psm&&
       (overwrites&p.channels)==p.channels && box.x0<=p.box.x0&&box.y0<=p.box.y0&&box.x1>=p.box.x1&&box.y1>=p.box.y1){sweep_pending.live=false;++sweep_stores;if(c.tme()&&c.texture&&c.texture->psm==PSMT8H)++sweep_palette_stores;if(p.t.fbw<512&&p.t.fbp_block!=0x1c00u)++sweep_scratch_stores;}
    else sweep_flush();
  }
  if(!overwrites)return false;
  if(c.tme()&&(!c.texture||c.texture->psm!=PSMCT32||c.target->fbp_block==0x1c00u))return false;
  const Test t=test_reg(c.ctx?c.state->test_2:c.state->test_1);if(t.zte&&!c.target->zmsk)return false;
  uint32_t effective=0;for(unsigned i=0;i<4;i++){uint32_t m=(c.target->fbmsk>>(8*i))&255u;if(m!=0&&m!=255)return false;if(!m)effective|=1u<<i;}
  if(c.abe() && (effective&7u) && !(overwrites&7u)){
    const Alpha a=alpha_reg(c.ctx?c.state->alpha_2:c.state->alpha_1);
    bool identity=a.d==1&&(a.a==a.b||(a.c==2&&a.fix==0));
    if(a.d==1&&a.c==0){identity=true;for(uint32_t i=0;i<c.draw->vertex_count;i++)if(ch(c.verts[i].col,3)!=0||ch(c.verts[i].fcol,3)!=0)identity=false;}
    if(!identity)return false;effective&=8u;
  }
  if((overwrites&effective)!=effective||!effective)return false;
  sweep_pending.d=*c.draw;sweep_pending.s=*c.state;sweep_pending.t=*c.target;sweep_pending.has_texture=c.tme()&&c.texture;if(sweep_pending.has_texture)sweep_pending.texture=*c.texture;sweep_pending.has_ext=c.ext!=nullptr;if(c.ext)sweep_pending.ext=*c.ext;
  sweep_pending.v.assign(c.verts,c.verts+c.draw->vertex_count);sweep_pending.channels=effective;sweep_pending.box=box;sweep_pending.ord=walk_ord;sweep_pending.off=walk_off;sweep_pending.live=true;return true;
}
