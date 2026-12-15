// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// Typed-stream contract tests: no window, graphics backend, or CPU framebuffer.
#include "agb_graphics.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>
static uint8_t vram[0x18000],pal[1024],oam[1024],io[0x60];
static void w16(uint8_t* p,unsigned v){p[0]=uint8_t(v);p[1]=uint8_t(v>>8);}
static NimbusAgbGraphicsSnapshot snapshot(){return {vram,pal,oam,io,sizeof vram,sizeof pal,sizeof oam,sizeof io,123456,0,160};}
static void reset(){memset(vram,0,sizeof vram);memset(pal,0,sizeof pal);memset(oam,0,sizeof oam);memset(io,0,sizeof io);for(unsigned i=0;i<128;i++)w16(oam+i*8,512);}
static unsigned resolves;
static int hd(void*,const NimbusAgbTileKey* key,NimbusAgbHdTile* out){
 static uint8_t pixels[16*16*4];assert(key->indices&&key->palette);assert(key->vram_offset==0);resolves++;
 memset(pixels,255,sizeof pixels);*out={pixels,16,16};return 1;
}
struct Stream {
 NimbusGxStream s{};std::vector<NimbusGxCmd> cmd;std::vector<uint32_t> pay;
 Stream():cmd(100000),pay(1000000){s.cmd=s.cmd_begin=cmd.data();s.cmd_end=cmd.data()+cmd.size();s.pay=s.pay_begin=pay.data();s.pay_end=pay.data()+pay.size();s.need=[](NimbusGxStream*,uint32_t){assert(false&&"test stream exhausted");};}
};
int main(){
 auto* p=nimbus_agb_graphics_plan_create();reset();auto s=snapshot();
 assert(nimbus_agb_graphics_prepare(p,&s,nullptr,nullptr)==0);assert(nimbus_agb_graphics_quad_count(p)==0);assert(nimbus_agb_graphics_texture_bytes(p)==256);
 // One repeated text tile has 600 GPU quads but just one source asset.
 w16(io,0x100);w16(io+8,0x100); // map at 0x800, charbase 0
 vram[0]=0x21;w16(pal+2,0x001f);w16(pal+4,0x7c00);
 assert(nimbus_agb_graphics_prepare(p,&s,nullptr,nullptr)==0);assert(nimbus_agb_graphics_quad_count(p)==600);assert(nimbus_agb_graphics_texture_bytes(p)==512);
 // Preparation snapshots palette and VRAM; mutation before GPU submission does
 // not corrupt a queued tile. RGBA8 planes retain alpha-zero palette index 0.
 memset(vram,0,sizeof vram);memset(pal,0,sizeof pal);
 std::vector<uint8_t> arena(nimbus_agb_graphics_texture_bytes(p));Stream stream;
 assert(nimbus_agb_graphics_submit(p,&stream.s,arena.data(),arena.size(),0x400000)==0);
 assert(arena[256]==255&&arena[257]==255); // A,R of red palette entry 1
 assert(arena[258]==255&&arena[259]==0); // A,R of blue entry 2
 assert(arena[256+32]==0&&arena[256+33]==0); // G,B of red entry 1
 assert(arena[260]==0); // transparent third texel
 unsigned draws=0;for(auto* c=stream.s.cmd_begin;c<stream.s.cmd;c++){assert(c->type!=NGX_FIFO_BYTES&&c->type!=NGX_CALL_DL);if(c->type==NGX_DRAW)draws++;}assert(draws==601);
 // Arena failures and unsupported scenes append no partial GPU work.
 Stream small;assert(nimbus_agb_graphics_submit(p,&small.s,arena.data(),1,0x400000)==NAGB_ARENA_FULL);assert(small.s.cmd==small.s.cmd_begin);
 w16(io+0x50,0x40);assert(nimbus_agb_graphics_prepare(p,&s,nullptr,nullptr)&NAGB_BLEND);assert(nimbus_agb_graphics_submit(p,&small.s,arena.data(),arena.size(),0x400000)&NAGB_BLEND);assert(small.s.cmd==small.s.cmd_begin);
 w16(io+0x50,0);assert(nimbus_agb_graphics_prepare(p,&s,hd,nullptr)==0);assert(resolves==1);assert(nimbus_agb_graphics_texture_bytes(p)==256+1024);
 // Hidden OBJ pixels must never win depth. An OBJ depth prepass precedes the
 // priority painter, and its color pass uses EQUAL without depth writes.
 reset();w16(io,0x1000);w16(oam,0);w16(oam+2,0);w16(oam+4,3u<<10);w16(oam+8,0);w16(oam+10,0);w16(oam+12,0);
 s=snapshot();assert(nimbus_agb_graphics_prepare(p,&s,nullptr,nullptr)==0);assert(nimbus_agb_graphics_quad_count(p)==2);
 arena.resize(nimbus_agb_graphics_texture_bytes(p));Stream obj;assert(nimbus_agb_graphics_submit(p,&obj.s,arena.data(),arena.size(),0x400000)==0);
 unsigned z=0,blend=0;std::vector<unsigned> masks,depths;
 for(auto* c=obj.s.cmd_begin;c<obj.s.cmd;c++){if(c->type==NGX_BP&&c->a==0x40)z=c->b;if(c->type==NGX_BP&&c->a==0x41)blend=c->b;if(c->type==NGX_DRAW){masks.push_back(blend&24);depths.push_back(z);}}
 assert(masks.size()==5&&masks[0]==24&&masks[1]==0&&masks[2]==0&&masks[3]==24&&masks[4]==24);
 assert(depths[1]==(1u|3u<<1|1u<<4)&&depths[3]==(1u|2u<<1));
 // Affine BG identity, map wrap and signed references produce GPU tile
 // geometry. Mode 2 ignores enabled text layers unavailable in that mode.
 reset();w16(io,2|0x100|0x400);w16(io+12,0x100|0x2000);
 w16(io+0x20,256);w16(io+0x26,256);s=snapshot();
 assert(nimbus_agb_graphics_prepare(p,&s,nullptr,nullptr)==0);
 assert(nimbus_agb_graphics_quad_count(p)==31*21);
 w16(io+0x28,0xf800);w16(io+0x2a,0x0fff); // signed -8.0 reference
 assert(nimbus_agb_graphics_prepare(p,&s,nullptr,nullptr)==0);
 assert(nimbus_agb_graphics_quad_count(p)==31*21);
 w16(io+0x20,0);assert(nimbus_agb_graphics_prepare(p,&s,nullptr,nullptr)&NAGB_AFFINE_SINGULAR);
 // Span scissor belongs to the scene capture, not display presentation.
 reset();s=snapshot();s.first_line=40;s.line_count=8;assert(nimbus_agb_graphics_prepare(p,&s,nullptr,nullptr)==0);Stream span;assert(nimbus_agb_graphics_submit(p,&span.s,arena.data(),arena.size(),0x400000)==0);
 bool found=false;for(auto* c=span.s.cmd_begin;c<span.s.cmd;c++)if(c->type==NGX_BP&&c->a==0x20&&c->b==(462u|342u<<12))found=true;assert(found);
 s.first_line=159;s.line_count=2;assert(nimbus_agb_graphics_prepare(p,&s,nullptr,nullptr)==NAGB_INVALID);
 nimbus_agb_graphics_plan_destroy(p);puts("PASS native GBA tile assets, HD mapping, snapshots, typed GPU draws, OBJ depth prepass, span scissor, and explicit capability rejection");
}
