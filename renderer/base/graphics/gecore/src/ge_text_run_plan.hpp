// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "gecore/ge_text_runs.hpp"
#include "gecore/ge_regs.hpp"
#include "nimbus_ge_decoder.h"
#include "nimbus_ge_texdec.h"
#include "ge_xxh64.h"
#include <algorithm>
#include <cmath>
#include <map>
#include <cstring>
namespace nimbus::gecore {
// Same visual-only planning principle as GeTouchHud: unknown draws stay visible.
// Consumes an already validated immutable GE frame; no guest address is written.
class GeTextRunPlan {
 public:
  struct Action { const GeTextRunRule* rule=nullptr; bool first=false; float dx=0,dy=0; };
  const Action* action(size_t draw)const { return draw<actions_.size()&&actions_[draw].rule?&actions_[draw]:nullptr; }
  void clear() { actions_.clear(); }
  // Per-word substitutions change only sampled UVs. Position, tint, shadow,
  // matrices, indices and all other attributes remain the existing draw's own.
  static void apply_quad(const GeTextRunRule& rule,GeVertex& vertex,unsigned width,unsigned height) {
    const bool sprite=rule.kind==GeTextRuleKind::Sprite;
    const float u=vertex.uv[0]*(sprite?1.f:float(rule.source_w));
    const float v=vertex.uv[1]*(sprite?1.f:float(rule.source_h));
    vertex.uv[0]=(u-rule.source_uv[0])/(rule.source_uv[2]-rule.source_uv[0])*(sprite?float(width):1.f);
    vertex.uv[1]=(v-rule.source_uv[1])/(rule.source_uv[3]-rule.source_uv[1])*(sprite?float(height):1.f);
  }
  template<class Ready> void build(const NimbusGeFrameHeader* frame,const GeTextRunRules* rules,Ready&& ready) {
    build(frame,rules,ready,[](const auto&,const NimbusGeTexture**,const uint8_t**){return false;});
  }
  template<class Ready,class Restore> void build(const NimbusGeFrameHeader* frame,const GeTextRunRules* rules,Ready&& ready,Restore&& restore) {
    actions_.clear(); if(!rules||rules->rules.empty())return;
    struct Seen { GeTextGlyph glyph; std::string key; uint32_t state=0,target=0; unsigned tw=0,th=0; bool ok=false,barrier=false; unsigned ink_rgb=0; std::array<unsigned,4> shape{}; const GeTextRunRule* quad=nullptr; };
    std::vector<Seen> seen; std::map<unsigned,std::array<uint64_t,8>> ink_textures; std::vector<std::array<unsigned,4>> shapes; std::vector<const NimbusGeState*> states; std::vector<std::string> keys; std::vector<std::array<unsigned,2>> targets;
    const auto* base=reinterpret_cast<const uint8_t*>(frame); bool barrier_next=true;
    for(auto* rec=nimbus_ge_first(frame);rec;rec=nimbus_ge_next(frame,rec)) {
      const void* payload=nimbus_ge_payload(rec);
      if(rec->kind==NGE_STATE) {
        const auto* state=static_cast<const NimbusGeState*>(payload);
        if(state->id>=states.size())states.resize(size_t(state->id)+1);states[state->id]=state;
      } else if(rec->kind==NGE_TEXTURE) {
        const auto& t=*static_cast<const NimbusGeTexture*>(payload);
        if(t.flags&NGE_TEX_TRANSFER_SOURCE)continue;
        if(t.id>=keys.size())keys.resize(size_t(t.id)+1);
        if(t.rt_id!=NIMBUS_GE_NONE)continue;
        bool needed=false,ink_needed=false;
        for(const auto& rule:rules->rules)if(rule.source_w==t.w[0]&&rule.source_h==t.h[0]&&rule.source_psm==t.psm&&rule.source_swizzle==bool(t.swizzle)){needed=true;ink_needed|=rule.ink_identity;}
        if(!needed)continue; // Hash only texture shapes named by reviewed run rules.

        // Dedupe can omit bytes only after this exact version/shape/palette was seen.
        std::array<uint64_t,8> identity={t.addr[0],t.version,t.content_hash,
          uint64_t(t.psm)|(uint64_t(t.swizzle)<<8)|(uint64_t(t.clut_psm)<<16),
          uint64_t(t.w[0])|(uint64_t(t.h[0])<<16)|(uint64_t(t.bufw[0])<<32),
          uint64_t(t.clut_addr)|(uint64_t(t.reserved0)<<32),
          uint64_t(t.clut_shift)|(uint64_t(t.clut_mask)<<8)|(uint64_t(t.clut_start)<<16),t.clut_entries};
        const NimbusGeTexture* source=&t;const uint8_t* source_base=base;
        if(!t.level_blob_bytes[0])restore(identity,&source,&source_base); // exact retained source or unchanged original
        if(!source||!source_base)continue;
        if(shapes.size()<=t.id)shapes.resize(size_t(t.id)+1);shapes[t.id]={t.w[0],t.h[0],t.psm,t.swizzle};
        if(ink_needed) {
          ink_textures[t.id]=identity;
          if(ink_cache_.find(identity)==ink_cache_.end()&&source->level_blob_bytes[0]&&(source->psm<4||source->psm>7||source->clut_blob_bytes))cache_ink(*source,identity,source_base);
        }
        if(source->level_blob_bytes[0]&&(source->psm<4||source->psm>7||source->clut_blob_bytes)) {
          char key[80];nge_tex_make_key(key,source,source_base+source->level_blob_off[0],source->level_blob_bytes[0],
            source->clut_blob_bytes?source_base+source->clut_blob_off:nullptr,source->clut_blob_bytes);
          keys[t.id]=key;
          if(key_cache_.size()>4096)key_cache_.clear();key_cache_[identity]=key;
        } else { auto cached=key_cache_.find(identity);if(cached!=key_cache_.end())keys[t.id]=cached->second; }
      } else if(rec->kind==NGE_TARGET) {
        const auto& t=*static_cast<const NimbusGeTarget*>(payload);
        if(t.id>=targets.size())targets.resize(size_t(t.id)+1);targets[t.id]={t.width,t.height};
      } else if(rec->kind==NGE_DRAW) {
        const auto& d=*static_cast<const NimbusGeDraw*>(payload); Seen item;item.barrier=barrier_next;barrier_next=false;
        item.state=d.state_id;item.target=d.target_id;
        if(d.target_id<targets.size()){item.tw=targets[d.target_id][0];item.th=targets[d.target_id][1];}
        if(d.texture_id<keys.size())item.key=keys[d.texture_id];
        NgeVtxLayout layout;
        if(d.kind==NGE_DRAW_PRIM&&d.prim==6&&!d.clear&&d.vertex_count==2&&!d.idx_bytes&&
          !nge_vtx_layout(d.vtype,&layout)&&layout.through&&layout.morph==1&&!layout.wfmt&&layout.tfmt&&layout.pfmt&&
          layout.total&&d.vtx_bytes>=size_t(layout.total)*2&&!item.key.empty()) {
          NgeVertex a,b;nge_vtx_decode(&layout,base+d.vtx_blob_off,&a);nge_vtx_decode(&layout,base+d.vtx_blob_off+layout.total,&b);
          item.glyph.uv={a.uv[0],a.uv[1],b.uv[0],b.uv[1]};
          item.glyph.box={a.pos[0],a.pos[1],b.pos[0],b.pos[1]};item.glyph.z=a.pos[2];item.glyph.color=a.rgba;
          item.ok=a.has_c&&b.has_c&&a.rgba==b.rgba&&close(a.pos[2],b.pos[2])&&a.pos[0]<b.pos[0]&&a.pos[1]<b.pos[1];
          auto identity=ink_textures.find(d.texture_id);
          if(item.ok&&identity!=ink_textures.end()) {
            auto cached=ink_cache_.find(identity->second);
            if(cached!=ink_cache_.end()) {cached->second.used=++ink_tick_;item.ink_rgb=cached->second.rgb;fingerprint(cached->second,item.glyph);}
          }
          if(d.texture_id<shapes.size())item.shape=shapes[d.texture_id];
        }
        if(d.state_id<states.size()&&states[d.state_id]&&!item.key.empty())
          for(const auto& rule:rules->rules)if(rule.kind!=GeTextRuleKind::GlyphRun&&rule.source_key==item.key&&
            rule.target_w==item.tw&&rule.target_h==item.th&&match_quad(rule,d,*states[d.state_id],base)&&ready(rule)) {
            item.quad=&rule;item.ok=false;break;
          }
        seen.push_back(std::move(item));
      } else if(rec->kind==NGE_CLEAR||rec->kind==NGE_TRANSFER||rec->kind==NGE_DISPLAY||rec->kind==NGE_LIST) {
        // A barrier must not join two unrelated glyph sequences. It has no draw index.
        barrier_next=true;
      }
    }
    actions_.resize(seen.size());
    for(size_t i=0;i<seen.size();i++)if(seen[i].quad)actions_[i]={seen[i].quad,true,0,0};
    for(size_t begin=0;begin<seen.size();) {
      if(!seen[begin].ok){begin++;continue;}
      size_t end=begin+1;
      while(end<seen.size()&&!seen[end].barrier&&seen[end].ok&&seen[end].key==seen[begin].key&&seen[end].state==seen[begin].state&&seen[end].target==seen[begin].target)end++;
      const GeTextRunRule* chosen=nullptr;float chosen_dx=0,chosen_dy=0;bool ambiguous=false;
      for(const auto& rule:rules->rules) {
        if(rule.kind!=GeTextRuleKind::GlyphRun||rule.glyphs.size()!=end-begin||rule.target_w!=seen[begin].tw||rule.target_h!=seen[begin].th)continue;
        if(rule.ink_identity) {
          if(seen[begin].shape!=std::array<unsigned,4>{rule.source_w,rule.source_h,rule.source_psm,unsigned(rule.source_swizzle)}||seen[begin].ink_rgb!=rule.ink_rgb)continue;
        } else if(rule.source_key!=seen[begin].key)continue;
        const float dx=seen[begin].glyph.box[0]-rule.glyphs[0].box[0],dy=seen[begin].glyph.box[1]-rule.glyphs[0].box[1];
        bool match=rule.box[0]+dx>=0&&rule.box[1]+dy>=0&&rule.box[0]+dx+rule.box[2]<=rule.target_w&&rule.box[1]+dy+rule.box[3]<=rule.target_h;
        for(size_t k=0;match&&k<rule.glyphs.size();k++) {
          const auto& a=seen[begin+k].glyph;const auto& b=rule.glyphs[k];
          match=close(a.z,b.z)&&(a.color&b.color_mask)==(b.color&b.color_mask);
          if(rule.ink_identity)match=match&&a.ink_hash&&a.ink_hash==b.ink_hash&&a.ink_w==b.ink_w&&a.ink_h==b.ink_h&&seen[begin+k].ink_rgb==rule.ink_rgb;
          for(unsigned j=0;match&&j<4;j++)match=(!rule.ink_identity?close(a.uv[j],b.uv[j]):true)&&close(a.box[j],b.box[j]+(j%2?dy:dx));
        }
        if(match) {
          if(chosen){ambiguous=true;break;}chosen=&rule;chosen_dx=dx;chosen_dy=dy;
        }
      }
      if(chosen&&!ambiguous&&ready(*chosen)) // Ambiguous/unready: keep EVERY original glyph.
        for(size_t k=begin;k<end;k++)if(!chosen->glyphs[k-begin].preserve)actions_[k]={chosen,k==begin,chosen_dx,chosen_dy};
      begin=end;
    }
  }
 private:
  struct InkAtlas { unsigned w=0,h=0,rgb=0;uint64_t used=0;std::vector<uint8_t> coverage; };
  using Identity=std::array<uint64_t,8>;
  static constexpr size_t kInkBudget=8u*1024u*1024u;
  std::map<Identity,InkAtlas> ink_cache_;size_t ink_bytes_=0;uint64_t ink_tick_=0;
  void cache_ink(const NimbusGeTexture& texture,const Identity& identity,const uint8_t* base) {
    const size_t pixels=size_t(texture.w[0])*texture.h[0];if(!pixels||pixels>kInkBudget)return;
    InkAtlas atlas;atlas.w=texture.w[0];atlas.h=texture.h[0];atlas.used=++ink_tick_;
    std::vector<uint8_t> rgba(pixels*4);NgeTexDesc desc{};
    desc.psm=texture.psm;desc.swizzle=texture.swizzle;desc.clut_psm=texture.clut_psm;desc.clut_shift=texture.clut_shift;desc.clut_mask=texture.clut_mask;desc.clut_start=texture.clut_start;
    desc.w=texture.w[0];desc.h=texture.h[0];desc.bufw=texture.bufw[0];desc.clut_entries=texture.clut_entries;
    if(!nge_tex_decode(rgba.data(),&desc,base+texture.level_blob_off[0],texture.level_blob_bytes[0],texture.clut_blob_bytes?base+texture.clut_blob_off:nullptr,texture.clut_blob_bytes)) {
      atlas.rgb=(unsigned(rgba[0])<<16)|(unsigned(rgba[1])<<8)|rgba[2];bool valid=true;
      for(size_t i=0;i<pixels;i++)if(rgba[i*4]!=rgba[0]||rgba[i*4+1]!=rgba[1]||rgba[i*4+2]!=rgba[2]||rgba[i*4+3]%17){valid=false;break;}
      if(valid){atlas.coverage.resize(pixels);for(size_t i=0;i<pixels;i++)atlas.coverage[i]=rgba[i*4+3]/17;}
    }
    while(!ink_cache_.empty()&&(ink_bytes_+atlas.coverage.size()>kInkBudget||ink_cache_.size()>=512)) {
      auto oldest=ink_cache_.begin();for(auto it=ink_cache_.begin();it!=ink_cache_.end();++it)if(it->second.used<oldest->second.used)oldest=it;
      ink_bytes_-=oldest->second.coverage.size();ink_cache_.erase(oldest);
    }
    ink_bytes_+=atlas.coverage.size();ink_cache_.emplace(identity,std::move(atlas));
  }
  static void fingerprint(const InkAtlas& atlas,GeTextGlyph& glyph) {
    if(atlas.coverage.empty())return;
    for(unsigned i=0;i<4;i++)if(!std::isfinite(glyph.uv[i])||glyph.uv[i]<0||glyph.uv[i]>float(i%2?atlas.h:atlas.w))return;
    const int x0=int(std::floor(glyph.uv[0])),y0=int(std::floor(glyph.uv[1])),x1=int(std::ceil(glyph.uv[2])),y1=int(std::ceil(glyph.uv[3]));
    if(x0<0||y0<0||x1<=x0||y1<=y0||x1>int(atlas.w)||y1>int(atlas.h)||x1-x0>64||y1-y0>64)return;
    int left=x1,top=y1,right=x0,bottom=y0;
    for(int y=y0;y<y1;y++)for(int x=x0;x<x1;x++)if(atlas.coverage[size_t(y)*atlas.w+x]){left=std::min(left,x);top=std::min(top,y);right=std::max(right,x+1);bottom=std::max(bottom,y+1);}
    if(left>=right||top>=bottom)return;glyph.ink_w=unsigned(right-left);glyph.ink_h=unsigned(bottom-top);
    uint8_t dimensions[4]={uint8_t(glyph.ink_w),uint8_t(glyph.ink_w>>8),uint8_t(glyph.ink_h),uint8_t(glyph.ink_h>>8)};
    NgeXxh64 hash;nge_xxh64_init(&hash,0);nge_xxh64_update(&hash,dimensions,4);
    for(int y=top;y<bottom;y++)nge_xxh64_update(&hash,atlas.coverage.data()+size_t(y)*atlas.w+left,glyph.ink_w);
    glyph.ink_hash=nge_xxh64_digest(&hash);
  }
  static bool match_quad(const GeTextRunRule& rule,const NimbusGeDraw& draw,const NimbusGeState& state,const uint8_t* base) {
    const bool sprite=rule.kind==GeTextRuleKind::Sprite;
    const unsigned count=sprite?2:4;
    NgeVtxLayout layout;
    if(draw.kind!=NGE_DRAW_PRIM||draw.prim!=(sprite?6:4)||draw.clear||draw.vertex_count!=count||draw.idx_bytes||
      nge_vtx_layout(draw.vtype,&layout)||bool(layout.through)!=sprite||layout.morph!=1||layout.wfmt||
      !layout.tfmt||!layout.pfmt||!layout.total||draw.vtx_bytes<size_t(layout.total)*count)return false;
    if(!sprite) {
      // Reuse the register interpreter's exact default/identity convention.
      // Projected/environment UVs and nonidentity transforms need explicit review.
      auto identity=[&](unsigned op){return state.reg[op]==0||ge_arg(state,op)==0x3f8000u;};
      if((ge_arg(state,OP_TMAP)&3)||!identity(OP_USCALE)||!identity(OP_VSCALE)||
        ge_arg(state,OP_UOFFSET)||ge_arg(state,OP_VOFFSET)||(ge_arg(state,OP_LTE)&1))return false;
    }
    unsigned corners=0;
    for(unsigned i=0;i<count;i++) {
      NgeVertex vertex;nge_vtx_decode(&layout,base+draw.vtx_blob_off+size_t(i)*layout.total,&vertex);
      for(float value:vertex.pos)if(!std::isfinite(value))return false;
      const float u=vertex.uv[0]*(sprite?1.f:float(rule.source_w)),v=vertex.uv[1]*(sprite?1.f:float(rule.source_h));
      int x=close(u,rule.source_uv[0])?0:close(u,rule.source_uv[2])?1:-1;
      int y=close(v,rule.source_uv[1])?0:close(v,rule.source_uv[3])?1:-1;
      if(x<0||y<0)return false;
      unsigned bit=1u<<(unsigned(x)+unsigned(y)*2);
      if(corners&bit)return false;corners|=bit;
      if(sprite&&bit!=(i?8u:1u))return false;
    }
    return corners==(sprite?9u:15u);
  }
  static bool close(float a,float b){return std::isfinite(a)&&std::isfinite(b)&&std::fabs(a-b)<0.01f;}
  std::vector<Action> actions_;
  std::map<std::array<uint64_t,8>,std::string> key_cache_;
};
}
