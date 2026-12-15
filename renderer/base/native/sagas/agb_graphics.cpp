// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#include "agb_graphics.h"
#include "agb_scene.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <map>
#include <vector>
namespace {
uint16_t r16(const uint8_t* p){return uint16_t(p[0]|unsigned(p[1])<<8);}
uint32_t bits(float x){uint32_t u;memcpy(&u,&x,4);return u;}
struct Texture {unsigned w=8,h=8; std::vector<uint8_t> data;};
struct Quad {float xy[8];unsigned texture,priority,layer,index;bool object=false;int left=0,top=0,right=240,bottom=160;float u0=0,v0=0,u1=1,v1=1;};
Texture swizzle(const uint8_t* rgba,unsigned w,unsigned h){
 Texture t;t.w=w;t.h=h;t.data.resize(size_t(w)*h*4);size_t at=0;
 for(unsigned ty=0;ty<h;ty+=4)for(unsigned tx=0;tx<w;tx+=4,at+=64)
  for(unsigned y=0;y<4;y++)for(unsigned x=0;x<4;x++){
   const uint8_t* s=rgba+((ty+y)*w+tx+x)*4;const unsigned i=(y*4+x)*2;
   t.data[at+i]=s[3];t.data[at+i+1]=s[0];t.data[at+32+i]=s[1];t.data[at+33+i]=s[2];
  }
 return t;
}
void rgb(uint16_t c,uint8_t* p){p[0]=uint8_t(((c&31)*255+15)/31);p[1]=uint8_t((((c>>5)&31)*255+15)/31);p[2]=uint8_t((((c>>10)&31)*255+15)/31);}
}
struct NimbusAgbGraphicsPlan {
 std::vector<Texture> textures;std::vector<Quad> quads;uint32_t unsupported=0;unsigned first=0,end=160;bool blank=false;
};
extern "C" NimbusAgbGraphicsPlan* nimbus_agb_graphics_plan_create(){return new NimbusAgbGraphicsPlan;}
extern "C" void nimbus_agb_graphics_plan_destroy(NimbusAgbGraphicsPlan* p){delete p;}
extern "C" size_t nimbus_agb_graphics_quad_count(const NimbusAgbGraphicsPlan* p){return p?p->quads.size():0;}
extern "C" size_t nimbus_agb_graphics_texture_bytes(const NimbusAgbGraphicsPlan* p){size_t n=0;if(p)for(auto& t:p->textures)n+=t.data.size();return n;}
extern "C" uint32_t nimbus_agb_graphics_prepare(NimbusAgbGraphicsPlan* p,const NimbusAgbGraphicsSnapshot* s,NimbusAgbTileResolver resolver,void* user){
 if(!p)return NAGB_INVALID;
 *p={};
 if(!s||!s->vram||s->vram_bytes<0x18000||!s->palette||s->palette_bytes<1024||!s->oam||s->oam_bytes<1024||!s->io||s->io_bytes<0x60||s->first_line>=160||!s->line_count||s->line_count>160-s->first_line)return p->unsupported=NAGB_INVALID;
 p->first=s->first_line;p->end=p->first+s->line_count;
 const unsigned dc=r16(s->io),mode=dc&7;p->blank=(dc&128)!=0;
 std::array<uint8_t,256> pixels{};uint16_t back=p->blank?0x7fff:r16(s->palette);
 for(unsigned i=0;i<64;i++){rgb(back,pixels.data()+i*4);pixels[i*4+3]=255;}p->textures.push_back(swizzle(pixels.data(),8,8));
 if(p->blank)return 0;
 if(mode>2)p->unsupported|=NAGB_BITMAP;
 if(dc&0xe000)p->unsupported|=NAGB_WINDOW;
 if(r16(s->io+0x50)&0xc0)p->unsupported|=NAGB_BLEND;
 std::map<uint64_t,unsigned> cache;
 auto tile=[&](unsigned off,unsigned palette,bool colors256,bool obj)->unsigned {
  const uint64_t key=off|(uint64_t(palette)<<18)|(uint64_t(colors256)<<30)|(uint64_t(obj)<<31);
  auto it=cache.find(key);if(it!=cache.end())return it->second;
  const unsigned bytes=colors256?64:32;
  if(off+bytes>s->vram_bytes){p->unsupported|=NAGB_INVALID;return 0;}
  NimbusAgbTileKey tk{off,uint16_t(palette),uint8_t(colors256),uint8_t(obj),s->vram+off,s->palette,0,0,0};NimbusAgbHdTile hd{};
  Texture tex;
  if(resolver&&resolver(user,&tk,&hd)){
   if(!hd.rgba||hd.width!=hd.height||hd.width<8||hd.width>1024||hd.width%8){p->unsupported|=NAGB_INVALID;return 0;}
   tex=swizzle(hd.rgba,hd.width,hd.height);
  }else{
   for(unsigned i=0;i<64;i++){
    unsigned ci=colors256?s->vram[off+i]:(s->vram[off+i/2]>>((i&1)*4))&15;
    rgb(r16(s->palette+(palette+ci)*2),pixels.data()+i*4);pixels[i*4+3]=ci?255:0;
   }
   tex=swizzle(pixels.data(),8,8);
  }
  unsigned n=unsigned(p->textures.size());p->textures.push_back(std::move(tex));cache[key]=n;return n;
 };
 // Text BG map entries become tile quads; wrapped map addressing remains scene
 // geometry. The shared renderer performs scaling, texture sampling and cutout.
 for(unsigned bg=0;bg<4;bg++)if(dc&(0x100u<<bg)){
  // Hardware ignores layers unavailable in the selected display mode.
  if((mode==1&&bg==3)||(mode==2&&bg<2)||mode>2)continue;
  const bool text=mode==0||(mode==1&&bg<2);
  const unsigned cnt=r16(s->io+8+bg*2),size=cnt>>14;
  if(!text){
   if(cnt&64)p->unsupported|=NAGB_MOSAIC;
   const unsigned reg=bg==2?0x20:0x30;
   const float a=int16_t(r16(s->io+reg))/256.f,b=int16_t(r16(s->io+reg+2))/256.f;
   const float c=int16_t(r16(s->io+reg+4))/256.f,d=int16_t(r16(s->io+reg+6))/256.f;
   auto reference=[&](unsigned off){uint32_t u=uint32_t(r16(s->io+off))|(uint32_t(r16(s->io+off+2))<<16);u&=0xfffffff;return (u&0x8000000?int64_t(u)-0x10000000:int64_t(u))/256.f;};
   const float rx=reference(reg+8),ry=reference(reg+12),det=a*d-b*c;
   // Degenerate matrices require a dedicated GPU sampling path. They are
   // reported explicitly rather than producing missing or fabricated pixels.
   if(std::fabs(det)<1e-9f){p->unsupported|=NAGB_AFFINE_SINGULAR;continue;}
   const unsigned extent=128u<<size;const bool wrap=(cnt&0x2000)!=0;
   float xmin=1e20f,ymin=1e20f,xmax=-1e20f,ymax=-1e20f;
   for(unsigned k=0;k<4;k++){
    const float x=(k&1)?240.f:0.f,y=(k&2)?float(p->end):float(p->first);
    const float u=a*x+b*y+rx,v=c*x+d*y+ry;
    xmin=std::min(xmin,u);xmax=std::max(xmax,u);ymin=std::min(ymin,v);ymax=std::max(ymax,v);
   }
   int x0=int(std::floor(xmin/8)),x1=int(std::floor(xmax/8));
   int y0=int(std::floor(ymin/8)),y1=int(std::floor(ymax/8));
   if(!wrap){x0=std::max(0,x0);y0=std::max(0,y0);x1=std::min(int(extent/8)-1,x1);y1=std::min(int(extent/8)-1,y1);}
   if(x1<x0||y1<y0)continue;
   if(uint64_t(x1-x0+1)*uint64_t(y1-y0+1)>131072){p->unsupported|=NAGB_AFFINE_BG;continue;}
   for(int ty=y0;ty<=y1;ty++)for(int tx=x0;tx<=x1;tx++){
    const unsigned mx=unsigned(tx)&(extent/8-1),my=unsigned(ty)&(extent/8-1);
    const unsigned map=(((cnt>>8)&31)*2048+my*(extent/8)+mx)&0xffff;
    const unsigned off=(((cnt>>2)&3)*0x4000+unsigned(s->vram[map])*64)&0xffff;
    Quad q{};q.texture=tile(off,0,true,false);q.priority=cnt&3;q.layer=bg;
    const float uv[8]={float(tx*8),float(ty*8),float(tx*8+8),float(ty*8),float(tx*8+8),float(ty*8+8),float(tx*8),float(ty*8+8)};
    for(unsigned k=0;k<4;k++){const float u=uv[k*2]-rx,v=uv[k*2+1]-ry;q.xy[k*2]=(d*u-b*v)/det;q.xy[k*2+1]=(-c*u+a*v)/det;}
    p->quads.push_back(q);
   }
   continue;
  }
  if(cnt&64)p->unsupported|=NAGB_MOSAIC;
  const unsigned w=(size&1)?512:256,h=(size&2)?512:256;
  const unsigned sx=r16(s->io+0x10+bg*4)&511,sy=r16(s->io+0x12+bg*4)&511;
  for(int y=-int(sy&7);y<160;y+=8)for(int x=-int(sx&7);x<240;x+=8){
   const unsigned mx=(unsigned(x+int(sx))&(w-1))/8,my=(unsigned(y+int(sy))&(h-1))/8;
   const unsigned block=mx/32+(my/32)*(w/256);
   const unsigned map=(((cnt>>8)&31)*2048+block*2048+((my&31)*32+(mx&31))*2)&0xffff;
   const unsigned entry=r16(s->vram+map);const bool c256=(cnt&128)!=0;
   const unsigned off=(((cnt>>2)&3)*0x4000+(entry&1023)*(c256?64:32))&0xffff;
   Quad q{{float(x),float(y),float(x+8),float(y),float(x+8),float(y+8),float(x),float(y+8)},tile(off,c256?0:(entry>>12)*16,c256,false),cnt&3,bg,0};
   if(entry&0x400)std::swap(q.u0,q.u1);
   if(entry&0x800)std::swap(q.v0,q.v1);
   p->quads.push_back(q);
  }
 }
 NimbusAgbObject objects[128];size_t count=nimbus_agb_decode_objects(s->oam,s->oam_bytes,uint16_t(dc),objects,128);
 if(count==SIZE_MAX||count>128)return p->unsupported|=NAGB_INVALID;
 for(size_t i=0;i<count;i++){
  auto& o=objects[i];if(o.mode==2){p->unsupported|=NAGB_OBJ_WINDOW;continue;}if(o.mode==1)p->unsupported|=NAGB_BLEND;if(o.mosaic)p->unsupported|=NAGB_MOSAIC;
  const float a=o.pa/256.f,b=o.pb/256.f,c=o.pc/256.f,d=o.pd/256.f,det=a*d-b*c;
  // A singular affine OBJ cannot expose area and contributes no visible samples.
  if(o.affine&&std::fabs(det)<1e-9f)continue;
  for(unsigned ty=0;ty<o.height/8;ty++)for(unsigned tx=0;tx<o.width/8;tx++){
   const unsigned off=nimbus_agb_object_tile(&o,tx,ty);if(off==UINT32_MAX){p->unsupported|=NAGB_INVALID;continue;}
   if(mode>=3&&off<0x14000)continue;
   Quad q{};q.texture=tile(off,256+(o.colors256?0:o.palette*16),o.colors256,true);q.priority=o.priority;q.index=o.index;q.object=true;
   q.left=std::max(0,int(o.x));q.top=std::max(0,int(o.y));q.right=std::min(240,int(o.x+o.bounds_width));q.bottom=std::min(160,int(o.y+o.bounds_height));
   const float uv[8]={float(tx*8),float(ty*8),float(tx*8+8),float(ty*8),float(tx*8+8),float(ty*8+8),float(tx*8),float(ty*8+8)};
   for(unsigned k=0;k<4;k++){
    float x=uv[k*2],y=uv[k*2+1];
    if(o.affine){x-=o.width/2.f;y-=o.height/2.f;q.xy[k*2]=o.x+o.bounds_width/2.f+(d*x-b*y)/det;q.xy[k*2+1]=o.y+o.bounds_height/2.f+(-c*x+a*y)/det;}
    else {q.xy[k*2]=o.x+(o.flip_x?o.width-x:x);q.xy[k*2+1]=o.y+(o.flip_y?o.height-y:y);}
   }
   p->quads.push_back(q);
  }
 }
 std::stable_sort(p->quads.begin(),p->quads.end(),[](const Quad& a,const Quad& b){if(a.priority!=b.priority)return a.priority>b.priority;if(a.object!=b.object)return !a.object;if(a.object)return a.index>b.index;return a.layer>b.layer;});
 return p->unsupported;
}
namespace {
void xf1(NimbusGxStream* s,unsigned r,uint32_t v){ngx_xf(s,r,&v,1);}
void state(NimbusGxStream* s){
 static const uint32_t identity[12]={0x3f800000,0,0,0,0,0x3f800000,0,0,0,0,0x3f800000,0};
 ngx_bp(s,0xfe,0xffffff);ngx_xf(s,0,identity,12);ngx_xf(s,240,identity,12);
 const uint32_t ma=60u<<6|60u<<12|60u<<18|60u<<24,mb=60u|60u<<6|60u<<12|60u<<18;
 ngx_cp(s,0x30,ma);ngx_cp(s,0x40,mb);const uint32_t mats[2]={ma,mb};ngx_xf(s,0x1018,mats,2);
 ngx_cp(s,0x50,1u<<9);ngx_cp(s,0x60,1);ngx_cp(s,0x70,1u|4u<<1|1u<<21|4u<<22|1u<<30);ngx_cp(s,0x80,0x80000000);ngx_cp(s,0x90,0);
 xf1(s,0x1008,1u<<4);xf1(s,0x1009,1);xf1(s,0x100a,0);xf1(s,0x100c,0xffffffff);xf1(s,0x100e,0);xf1(s,0x1010,0);xf1(s,0x1012,0);xf1(s,0x103f,1);xf1(s,0x1040,5u<<7);xf1(s,0x1050,61);
 const float vp[6]={320,-240,16777215,662,582,16777215};uint32_t v[7];for(unsigned i=0;i<6;i++)v[i]=bits(vp[i]);ngx_xf(s,0x101a,v,6);
 const float proj[6]={2.f/240,-1,-2.f/160,1,-1,-1};for(unsigned i=0;i<6;i++)v[i]=bits(proj[i]);v[6]=1;ngx_xf(s,0x1020,v,7);
 ngx_bp(s,0,1u|1u<<4);ngx_bp(s,0x59,171u|171u<<10);ngx_bp(s,0x28,1u<<6|7u<<7);
 ngx_bp(s,0xc0,8u|15u<<4|15u<<8|15u<<12|1u<<19);ngx_bp(s,0xc1,4u<<4|7u<<7|7u<<10|7u<<13|1u<<19);
 for(unsigned r=0xf6;r<=0xfd;r++)ngx_bp(s,r,(r&1)?(2u|3u<<2):(1u<<2));
 ngx_bp(s,0xf3,4u<<16|7u<<19);ngx_bp(s,0x42,0);ngx_bp(s,0x43,0); // late Z: alpha cutout must reject depth writes
}
void clip(NimbusGxStream* s,int x,int y,int r,int b){
 // Scene coordinates map to the 640x480 shared EFB; rounded edges tile exactly.
 unsigned l=unsigned((x*640+239)/240),t=unsigned(y*3),rr=unsigned((r*640+239)/240),bb=unsigned(b*3);
 ngx_bp(s,0x20,(t+342)|((l+342)<<12));ngx_bp(s,0x21,(bb-1+342)|((rr-1+342)<<12));
}
void draw(NimbusGxStream* s,const Quad& q,const Texture& t,uint32_t addr){
 ngx_bp(s,0x30,t.w-1);ngx_bp(s,0x31,t.h-1);ngx_bp(s,0x80,0);ngx_bp(s,0x84,0);ngx_bp(s,0x88,(t.w-1)|((t.h-1)<<10)|6u<<20);ngx_bp(s,0x8c,3u<<15|3u<<18);ngx_bp(s,0x90,0x4000u|3u<<15|3u<<18);ngx_bp(s,0x94,addr>>5);
 const float uv[8]={q.u0,q.v0,q.u1,q.v0,q.u1,q.v1,q.u0,q.v1};uint8_t vertices[80];
 for(unsigned i=0;i<4;i++){const float f[5]={q.xy[i*2],q.xy[i*2+1],q.object?-float(q.priority*128+q.index+1)/1024.f:-1.f,uv[i*2],uv[i*2+1]};for(unsigned k=0;k<5;k++){uint32_t v=bits(f[k]);unsigned at=i*20+k*4;vertices[at]=uint8_t(v>>24);vertices[at+1]=uint8_t(v>>16);vertices[at+2]=uint8_t(v>>8);vertices[at+3]=uint8_t(v);}}
 ngx_draw(s,0x80,4,vertices,80);
}
}
extern "C" uint32_t nimbus_agb_graphics_submit(const NimbusAgbGraphicsPlan* p,NimbusGxStream* s,uint8_t* arena,size_t cap,uint32_t base){
 if(!p||!s||!arena||(base&31))return NAGB_INVALID;
 if(p->unsupported)return p->unsupported;
 size_t bytes=nimbus_agb_graphics_texture_bytes(p);if(bytes>cap||uint64_t(base)+bytes>0x20000000)return NAGB_ARENA_FULL;
 std::vector<uint32_t> addresses;size_t at=0;for(auto& t:p->textures){addresses.push_back(base+uint32_t(at));memcpy(arena+at,t.data.data(),t.data.size());at+=t.data.size();}
 state(s);clip(s,0,int(p->first),240,int(p->end));
 Quad back{{0,0,240,0,240,160,0,160},0,0,0,0};
 ngx_bp(s,0x40,1u|7u<<1|1u<<4);ngx_bp(s,0x41,1u<<3|1u<<4|1u<<8|3u<<12);draw(s,back,p->textures[0],addresses[0]);
 auto emit=[&](const Quad& q){int y=std::max(q.top,int(p->first)),b=std::min(q.bottom,int(p->end));if(q.right<=q.left||b<=y)return;clip(s,q.left,y,q.right,b);draw(s,q,p->textures[q.texture],addresses[q.texture]);};
 // Resolve OBJ-vs-OBJ before BG priorities: priority first, then OAM index owns depth.
 // Color disabled; alpha test remains enabled so transparent indices own nothing.
 ngx_bp(s,0x40,1u|3u<<1|1u<<4);ngx_bp(s,0x41,1u<<8|3u<<12);
 for(auto& q:p->quads)if(q.object)emit(q);
 ngx_bp(s,0x41,1u<<3|1u<<4|1u<<8|3u<<12);
 for(auto& q:p->quads){ngx_bp(s,0x40,q.object?(1u|2u<<1):(7u<<1));emit(q);}
 return 0;
}
