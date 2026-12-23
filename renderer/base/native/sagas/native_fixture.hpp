// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Synthetic fixture, no game assets. Shared by CPU ownership and GPU probes.
#include "native_draw.hpp"
#include <algorithm>
#include <cstring>
namespace nimbus::sagas::test {
inline void be_float(std::vector<std::uint8_t>& bytes,float value){
 std::uint32_t v;std::memcpy(&v,&value,4);bytes.push_back(v>>24);bytes.push_back(v>>16);bytes.push_back(v>>8);bytes.push_back(v);
}
struct Fixture {
 gxcore::GxCoreState state;
 aurora_recomp::ConsumedDraw draw;
 std::vector<std::uint8_t> positions,texture,palette;
 Fixture(bool ci=false){
  namespace ar=aurora_recomp;
  state.reset();auto bp=[&](unsigned i,unsigned v){state.apply({.kind=ar::RenderStateKind::BpReg,.index=i,.value=v});};
  bp(0,1);bp(0x40,0);bp(0x41,0x18);bp(0x80,0);bp(0x84,0);
  state.apply({.kind=ar::RenderStateKind::CpVcd,.index=0,.value=2u<<9});
  state.apply({.kind=ar::RenderStateKind::CpVcd,.index=1,.value=1});
  state.apply({.kind=ar::RenderStateKind::CpVat,.index=0,.value=1u|(4u<<1)|(1u<<21)|(4u<<22),.aux0=0});
  state.apply({.kind=ar::RenderStateKind::CpVat,.index=0,.value=0,.aux0=1});
  state.apply({.kind=ar::RenderStateKind::CpVat,.index=0,.value=0,.aux0=2});
  draw.primitive=0x80;draw.vertex_count=4;draw.vertex_size=9;
  const float xyz[]={-.75f,-.75f,0,.75f,-.75f,0,.75f,.75f,0,-.75f,.75f,0};
  for(float f:xyz)be_float(positions,f);
  const float uv[]={0,1,1,1,1,0,0,0};
  for(unsigned i=0;i<4;i++){draw.vertex_payload.push_back(i);be_float(draw.vertex_payload,uv[2*i]);be_float(draw.vertex_payload,uv[2*i+1]);}
  draw.array_input_count=1;
  draw.arrays[0]={.host_data=positions.data(),.host_available=48,.attr=0,.base=0x80100000,.stride=12,.span_size=48,.vertex_offset=0,.index_size=1,.element_size=12,.indexed=true,.resolved=true};
  draw.transform_flags=ar::kDrawTransformProjectionValid|ar::kDrawTransformViewportValid;
  draw.projection[0]=draw.projection[2]=1;draw.projection[4]=-1;draw.projection_type=1;
  draw.position_matrix_valid_mask=1;draw.position_matrices[0][0]=draw.position_matrices[0][5]=draw.position_matrices[0][10]=1;
  draw.viewport[0]=320;draw.viewport[1]=-240;draw.viewport[2]=16777215;draw.viewport[3]=662;draw.viewport[4]=582;draw.viewport[5]=16777215;
  draw.xf_regs[0]=60u<<6;draw.xf_regs[0x27]=1;draw.xf_regs[0x28]=5u<<7;draw.xf_reg_mask=(1ull<<0)|(1ull<<0x27)|(1ull<<0x28);
  draw.tex_matrices[10][0]=draw.tex_matrices[10][5]=draw.tex_matrices[10][10]=1;draw.tex_matrix_word_mask[10]=0xfff;
  // One tiled RGB565 4x4 block. Four colored 2x2 patches.
  texture.resize(32);
  for(unsigned y=0;y<4;y++)for(unsigned x=0;x<4;x++){unsigned i=4*y+x;unsigned c=y<2?(x<2?0xf800:0x07e0):(x<2?0x001f:0xffff);texture[2*i]=c>>8;texture[2*i+1]=c;}
  draw.texture={.slot=0,.address=0x80200000,.size=32,.format=4,.width=4,.height=4,.host_data=texture.data(),.host_available=32,.valid=true,.resolved=true};
  if(ci){
   texture.assign(32,0);for(unsigned i=0;i<32;i++)texture[i]=i%2?0x11:0;
   palette={0xf8,0,0x07,0xe0};draw.texture.format=8;draw.texture.width=8;draw.texture.height=8;
   draw.texture.host_data=texture.data();draw.texture.has_tlut=true;draw.texture.tlut_address=0x80300000;draw.texture.tlut_format=1;draw.texture.tlut_entries=2;draw.texture.tlut_host_data=palette.data();draw.texture.tlut_host_available=4;
  }
  draw.textures[0]=draw.texture;
 }
 Fixture(const Fixture&)=delete;
 void overwrite(){std::fill(positions.begin(),positions.end(),0xee);std::fill(texture.begin(),texture.end(),0xcc);std::fill(palette.begin(),palette.end(),0xdd);std::fill(draw.vertex_payload.begin(),draw.vertex_payload.end(),0xff);state.reset();}
};
}
