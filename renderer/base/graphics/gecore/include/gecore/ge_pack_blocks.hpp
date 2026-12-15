// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Standard DX10 DDS, as already emitted by Nimbus tools/bc7-astc and loaded by
// Aurora dds_io. PSP requires offline full mips and source alpha metadata:
// reserved1[0]=source alpha maximum, [1]=FourCC NPSP, [2]=version 2,
// [3]/[4]=logical dimensions, [5]=actual decoded alpha maximum over all
// physical mip texels. The GPU bound is measured offline, never estimated.
// Original-pixel exceptions use DXGI28, version3, reserved1[6]=1; their
// physical dimensions equal logical dimensions and all mip pixels are baked.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
namespace nimbus::gecore {
// RGBA8Original is an explicitly marked offline original-pixel exception,
// never a runtime decoded replacement or automatic format fallback.
enum class GePackFormat : uint32_t { None=0, RGBA8Original=28, BC7=98, ASTC4x4=134, ASTC6x6=150 };
inline unsigned pack_block_width(GePackFormat f) { return f==GePackFormat::RGBA8Original?1:f==GePackFormat::ASTC6x6?6:f==GePackFormat::BC7||f==GePackFormat::ASTC4x4?4:0; }
inline unsigned pack_unit_bytes(GePackFormat f) { return f==GePackFormat::RGBA8Original?4:pack_block_width(f)?16:0; }
inline bool pack_format_is_target(GePackFormat f) {
  if(f==GePackFormat::RGBA8Original)return true;
#ifdef __ANDROID__
  return f==GePackFormat::ASTC4x4 || f==GePackFormat::ASTC6x6;
#else
  return f==GePackFormat::BC7;
#endif
}
inline unsigned pack_full_levels(unsigned w,unsigned h) { unsigned n=1;while(w>1||h>1){w=std::max(1u,w>>1);h=std::max(1u,h>>1);n++;}return n; }
inline uint64_t pack_level_bytes(unsigned w,unsigned h,GePackFormat f) { const unsigned b=pack_block_width(f);return b?uint64_t((w+b-1)/b)*((h+b-1)/b)*pack_unit_bytes(f):0; }
inline uint64_t pack_chain_bytes(unsigned w,unsigned h,unsigned levels,GePackFormat f) { uint64_t n=0;for(unsigned l=0;l<levels;l++)n+=pack_level_bytes(std::max(1u,w>>l),std::max(1u,h>>l),f);return n; }
struct PackDdsInfo { unsigned w=0,h=0,logical_w=0,logical_h=0,levels=0,alpha_max=0,source_alpha_max=0;GePackFormat format=GePackFormat::None;uint64_t bytes=0; };
inline bool parse_pack_dds_header(const uint8_t* p,size_t header_bytes,uint64_t file_bytes,PackDdsInfo* out,std::string* message) {
  auto fail=[&](const char* why){if(message)*message=why;return false;};
  if(!p||!out||header_bytes<148||file_bytes<148)return fail("compressed pack DDS header is truncated");
  auto u=[&](unsigned a){return uint32_t(p[a])|(uint32_t(p[a+1])<<8)|(uint32_t(p[a+2])<<16)|(uint32_t(p[a+3])<<24);};
  if(u(0)!=0x20534444||u(4)!=124||u(76)!=32||!(u(80)&4)||u(84)!=0x30315844)return fail("pack image must be DX10 DDS, built offline");
  if(u(132)!=3||u(136)||u(140)!=1||u(112)||u(24)>1)return fail("pack DDS must be one 2D image, without array/cube/volume");
  PackDdsInfo i;i.w=u(16);i.h=u(12);i.levels=u(28);i.source_alpha_max=u(32);i.alpha_max=u(52);i.logical_w=u(44);i.logical_h=u(48);i.format=static_cast<GePackFormat>(u(128));
  if(!i.w||!i.h||i.w>16384||i.h>16384)return fail("pack DDS dimensions are invalid");
  const unsigned b=pack_block_width(i.format);if(!b)return fail("pack DDS format must be BC7/ASTC UNORM or a marked original-pixel exception");
  if(i.w%b||i.h%b||!i.logical_w||!i.logical_h||i.logical_w>i.w||i.logical_h>i.h||(i.logical_w+b-1)/b*b!=i.w||(i.logical_h+b-1)/b*b!=i.h)return fail("pack DDS physical/logical block dimensions are invalid");
  if(i.levels!=pack_full_levels(i.w,i.h)||!(u(8)&0x20000))return fail("pack DDS must contain the complete offline mip chain");
  const bool original=i.format==GePackFormat::RGBA8Original;
  if(original&&(!(u(8)&8)||u(20)!=i.w*4))return fail("original-pixel DDS pitch is invalid");
  if(i.source_alpha_max>255||i.alpha_max>255||u(36)!=0x5053504e ||
     (original?(u(40)!=3||u(56)!=1):(u(40)!=2||u(56)!=0)))
    return fail("pack DDS source/decoded-alpha metadata or original-exception marker is invalid");
  i.bytes=pack_chain_bytes(i.w,i.h,i.levels,i.format);
  if(file_bytes!=148+i.bytes)return fail("pack DDS finished mip payload size is invalid");
  *out=i;return true;
}
} // namespace nimbus::gecore
