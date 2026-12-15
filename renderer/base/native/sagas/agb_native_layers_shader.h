// Copyright (c) 2026 The Nimbus Project. All rights reserved.
#pragma once
#include <cstdint>
namespace nimbus::sagas {
inline constexpr const char* agb_native_layers_wgsl=R"WGSL(
struct ObjectData {bounds:vec4<i32>,source:vec4<u32>,matrix:vec4<i32>,flags:vec4<u32>,clip:vec4<u32>}
struct ObjectInput {@location(0) bounds:vec4<i32>,@location(1) source:vec4<u32>,@location(2) matrix:vec4<i32>,@location(3) flags:vec4<u32>,@location(4) clip:vec4<u32>}
@group(2) @binding(4) var obj_color:texture_2d<f32>;
@group(2) @binding(5) var obj_meta:texture_2d<u32>;
@group(2) @binding(6) var obj_window:texture_2d<f32>;
@group(2) @binding(7) var resolved01:texture_2d<u32>;
@group(2) @binding(8) var resolved23:texture_2d<u32>;
fn begin_pixel(pos:vec4<f32>)->vec2<f32>{let coord=pos.xy/vec2<f32>(f32(scene[0]),f32(scene[1]))*vec2<f32>(240,160);begin_coord(coord);return coord;}
fn begin_coord(coord:vec2<f32>){
 let p=vec2<i32>(coord);active_line=u32(clamp(p.y,0,159));active_column=u32(clamp(p.x,0,239))/16u;
 vram_base=16u;palette_base=16u+0x18000u/4u;oam_base=16u+0x18400u/4u;io_base=16u+0x18800u/4u;hd_count=scene[4];hd_table=scene[5];
 if(w_lines()!=0u){let row=scene[12]+active_line*8u;vram_base=scene[row];palette_base=scene[row+1u];oam_base=scene[row+2u];io_base=scene[row+3u];hd_count=scene[row+4u];hd_table=scene[row+5u];}
 display_control=reg(0u);
}
// One original pixel of one background, resolved once per frame at 1x (the per-subpixel work at 8x is 64x this):
// y bits 0-2: 0 empty, 1 palette colour (x = RGB555), 2+mode HD material (x = texel address of the material's top-left);
// mode 0-3 text with flips (fine = base +/- sub), 4 affine (fine = base + M*sub/256), 5 mosaic (fine = base);
// bits 3-8 material width-1, bits 9-19 / 20-30 fine base x/y in 1/256 pixel, bit 31 material texels live in the scene buffer.
fn pack_hd(loc:vec3<u32>,mode:u32,base:vec2<f32>)->vec2<u32>{
 if(loc.x==0u){return vec2<u32>(0);}if(loc.x==1u){return vec2<u32>(loc.y,1u);}
 let w=loc.z;if(w==0u||w>64u){return vec2<u32>(0);}
 let b=vec2<u32>(clamp(base*256.0+0.5,vec2<f32>(0),vec2<f32>(2047)));
 return vec2<u32>(loc.y,(2u+mode)|((w-1u)<<3u)|(b.x<<9u)|(b.y<<20u)|select(0u,0x80000000u,loc.x==3u));
}
// kind 0 empty, 1 colour (y = RGB555), 2 HD material in material_data (y = address, z = width), 3 HD material in the scene buffer
fn tile_locate(off:u32,pal:u32,c256:bool,xy:vec2<i32>,key:u32)->vec3<u32>{
 let count=hd_count;let table=hd_table;
 if(w_hd()!=0u&&count!=0u&&(w_mat()&1u)!=0u){
  let space=select(((key>>24u)&3u)+((key>>30u)&1u)*4u,8u+((key>>16u)&127u),(key&0x80000000u)!=0u);let root=scene[table+space];var leaf=root;
  if(root!=0u&&space<8u){leaf=scene[root+(((key>>8u)&255u)/8u)*16u+(key&255u)/8u];}
  if(leaf!=0u){let cell=(((key>>8u)&7u)*8u+(key&7u))*2u;let encoded=scene[leaf+cell];let w=scene[leaf+cell+1u];if(encoded!=0u&&w!=0u){return vec3<u32>(2u,encoded-1u,w);}}
 }
 var lo=0u;var hi=select(count,0u,(w_mat()&1u)!=0u);
 loop {if(lo>=hi){break;}let m=(lo+hi)/2u;let k=scene[table+m*4u];if(k<key){lo=m+1u;}else{hi=m;}}
 if(w_hd()!=0u&&(w_mat()&1u)==0u&&lo<count){let at=table+lo*4u;if(scene[at]==key){return vec3<u32>(select(3u,2u,(w_mat()&2u)!=0u),scene[at+1u],scene[at+2u]);}}
 let n=u32(xy.y&7)*8u+u32(xy.x&7);var ci=0u;if(c256){ci=byte(off+n);}else{ci=(byte(off+n/2u)>>((n&1u)*4u))&15u;}
 if(ci==0u){return vec3<u32>(0);}
 return vec3<u32>(1u,read_half(palette_base,(pal+ci)*2u),0u);
}
fn bg_resolve(index:u32,screen:vec2<i32>)->vec2<u32>{
 let dc=display_control;let mode=dc&7u;if((dc&(0x100u<<index))==0u){return vec2<u32>(0);}
 if((mode==1u&&index==3u) || (mode==2u&&index<2u) || (mode>=3u&&index!=2u)){return vec2<u32>(0);}
 let cnt=reg(8u+index*2u);var p=screen;var fmode=0u;
 if((cnt&64u)!=0u){let m=reg(0x4cu);let mx=i32((m&15u)+1u);let my=i32(((m>>4u)&15u)+1u);p-=vec2<i32>(p.x%mx,p.y%my);fmode=5u;}
 let text=mode==0u || (mode==1u&&index<2u);
 if(text){
  let size=cnt>>14u;let w=select(256u,512u,(size&1u)!=0u);let h=select(256u,512u,(size&2u)!=0u);
  let x=(u32(p.x)+reg(0x10u+index*4u))&(w-1u);let y=(u32(p.y)+reg(0x12u+index*4u))&(h-1u);
  let block=x/256u+(y/256u)*(w/256u);
  let map=(((cnt>>8u)&31u)*2048u+block*2048u+(((y/8u)&31u)*32u+((x/8u)&31u))*2u)&65535u;
  let entry=half(map);let c256=(cnt&128u)!=0u;let off=(((cnt>>2u)&3u)*16384u+(entry&1023u)*select(32u,64u,c256))&65535u;
  var xy=vec2<i32>(i32(x&7u),i32(y&7u));var base=vec2<f32>(xy);let fx=(entry&1024u)!=0u;let fy=(entry&2048u)!=0u;
  if(fx){xy.x=7-xy.x;base.x=select(f32(xy.x),8.0-base.x,fmode==5u);}if(fy){xy.y=7-xy.y;base.y=select(f32(xy.y),8.0-base.y,fmode==5u);}
  if(fmode!=5u){fmode=select(0u,1u,fx)+select(0u,2u,fy);}
  return pack_hd(tile_locate(off,select((entry>>12u)*16u,0u,c256),c256,xy,(index<<24u)|((y/8u)<<8u)|(x/8u)),fmode,base);
 }
 let r=select(0x20u,0x30u,index==3u);let a=signed16(reg(r));let b=signed16(reg(r+2u));let c=signed16(reg(r+4u));let d=signed16(reg(r+6u));
 let fx=a*p.x+b*p.y+reference(r+8u);let fy=c*p.x+d*p.y+reference(r+12u);
 var x=fx>>8;var y=fy>>8;
 if(mode>=3u){
  let w=select(240,160,mode==5u);let h=select(160,128,mode==5u);if(x<0||y<0||x>=w||y>=h){return vec2<u32>(0);}
  let page=select(0u,0xa000u,(dc&16u)!=0u&&mode!=3u);let at=u32(y*w+x);
  if(mode==4u){let ci=byte(page+at);if(ci==0u){return vec2<u32>(0);}return vec2<u32>(read_half(palette_base,ci*2u),1u);}
  return vec2<u32>(half(page+at*2u),1u);
 }
 let extent=i32(128u<<(cnt>>14u));if((cnt&8192u)==0u&&(x<0||y<0||x>=extent||y>=extent)){return vec2<u32>(0);}
 x&=extent-1;y&=extent-1;let map=(((cnt>>8u)&31u)*2048u+u32(y/8)*(u32(extent)/8u)+u32(x/8))&65535u;
 let off=(((cnt>>2u)&3u)*16384u+byte(map)*64u)&65535u;
 let base=vec2<f32>(f32(x&7),f32(y&7))+vec2<f32>(f32(fx&255),f32(fy&255))/256.0;
 return pack_hd(tile_locate(off,0u,true,vec2<i32>(x,y),0x40000000u|(index<<24u)|(u32(y/8)<<8u)|u32(x/8)),select(4u,5u,fmode==5u),base);
}
struct Resolved {@location(0) a:vec4<u32>,@location(1) b:vec4<u32>}
@fragment fn fs_resolve(@builtin(position) pos:vec4<f32>)->Resolved{
 begin_coord(pos.xy);let p=vec2<i32>(pos.xy);if((display_control&128u)!=0u){return Resolved(vec4<u32>(0),vec4<u32>(0));}
 return Resolved(vec4<u32>(bg_resolve(0u,p),bg_resolve(1u,p)),vec4<u32>(bg_resolve(2u,p),bg_resolve(3u,p)));
}
fn bg_plane(index:u32,t:vec2<u32>,sub:vec2<f32>)->vec4<f32>{
 let code=t.y&7u;if(code==0u){return vec4<f32>(0);}if(code==1u){return vec4<f32>(rgb(t.x)/31.0,0.25);}
 let mode=code-2u;let w=((t.y>>3u)&63u)+1u;var fine=vec2<f32>(f32((t.y>>9u)&2047u),f32((t.y>>20u)&2047u))/256.0;
 if(mode==0u){fine+=sub;}else if(mode==1u){fine+=vec2<f32>(1.0-sub.x,sub.y);}else if(mode==2u){fine+=vec2<f32>(sub.x,1.0-sub.y);}else if(mode==3u){fine+=vec2<f32>(1.0)-sub;}
 else if(mode==4u){let r=select(0x20u,0x30u,index==3u);let a=f32(signed16(reg(r)));let b=f32(signed16(reg(r+2u)));let c=f32(signed16(reg(r+4u)));let d=f32(signed16(reg(r+6u)));fine+=vec2<f32>(a*sub.x+b*sub.y,c*sub.x+d*sub.y)/256.0;}
 let pt=vec2<u32>(clamp(fine/8.0*f32(w),vec2<f32>(0),vec2<f32>(f32(w)-0.001)));let address=t.x+pt.y*w+pt.x;
 var v=0u;if((t.y&0x80000000u)!=0u){v=scene[address];}else{v=material_data[address];}
 if((v>>24u)==0u){return vec4<f32>(0);}
 return vec4<f32>(vec3<f32>(f32(v&255u),f32((v>>8u)&255u),f32((v>>16u)&255u))/255.0,1.0);
}
struct Fullscreen {@builtin(position) p:vec4<f32>}
@vertex fn vs_plane(@builtin(vertex_index) i:u32)->Fullscreen{
 let p=array<vec2<f32>,3>(vec2<f32>(-1,-1),vec2<f32>(3,-1),vec2<f32>(-1,3));return Fullscreen(vec4<f32>(p[i],0,1));
}
struct ObjectVertex {@builtin(position) p:vec4<f32>,@location(0) @interpolate(flat) bounds:vec4<i32>,@location(1) @interpolate(flat) source:vec4<u32>,@location(2) @interpolate(flat) matrix:vec4<i32>,@location(3) @interpolate(flat) flags:vec4<u32>}
@vertex fn vs_object(@builtin(vertex_index) vertex:u32,o:ObjectInput)->ObjectVertex{
 let uv=array<vec2<f32>,6>(vec2<f32>(0,0),vec2<f32>(1,0),vec2<f32>(0,1),vec2<f32>(0,1),vec2<f32>(1,0),vec2<f32>(1,1))[vertex];
 let left=f32(o.bounds.x);let top=f32(max(o.bounds.y,i32(o.clip.x)));let right=f32(o.bounds.x+o.bounds.z);let bottom=f32(min(o.bounds.y+o.bounds.w,i32(o.clip.y)));
 let p=mix(vec2<f32>(left,top),vec2<f32>(right,bottom),uv);let depth=f32(o.flags.z*128u+o.flags.y+1u)/1024.0;
 return ObjectVertex(vec4<f32>(p.x/120.0-1.0,1.0-p.y/80.0,depth,1),o.bounds,o.source,o.matrix,o.flags);
}
fn object_material(o:ObjectData,screen:vec2<i32>,sub:vec2<f32>,window:bool)->Pixel{
 let flags=o.flags.x;if(((flags&64u)!=0u)!=window){return empty();}if((display_control&0x1000u)==0u){return empty();}
 let w=i32(o.source.x);let h=i32(o.source.y);var x=screen.x-o.bounds.x;var y=screen.y-o.bounds.y;var f=sub;
 if(x<0||y<0||x>=o.bounds.z||y>=o.bounds.w){return empty();}
 if((flags&16u)!=0u){let m=reg(0x4cu);let mx=i32(((m>>8u)&15u)+1u);let my=i32(((m>>12u)&15u)+1u);x=max(0,x-screen.x%mx);y=max(0,y-screen.y%my);f=vec2<f32>(0);}
 var fine=vec2<f32>(f32(x),f32(y))+f;
 if((flags&2u)!=0u){let a=o.matrix.x;let b=o.matrix.y;let c=o.matrix.z;let d=o.matrix.w;let fx=a*(x-o.bounds.z/2)+b*(y-o.bounds.w/2)+(w/2)*256;let fy=c*(x-o.bounds.z/2)+d*(y-o.bounds.w/2)+(h/2)*256;x=fx>>8;y=fy>>8;fine=vec2<f32>(f32(fx),f32(fy))/256.0+vec2<f32>(f32(a)*f.x+f32(b)*f.y,f32(c)*f.x+f32(d)*f.y)/256.0;}
 else{if((flags&4u)!=0u){x=w-1-x;fine.x=f32(w)-fine.x;}if((flags&8u)!=0u){y=h-1-y;fine.y=f32(h)-fine.y;}}
 if(x<0||y<0||x>=w||y>=h){return empty();}
 let c256=(flags&1u)!=0u;let step=select(1u,2u,c256);let base=o.source.z&select(1023u,1022u,c256&&(display_control&64u)==0u);var number=0u;
 if((display_control&64u)!=0u){number=base+u32(y/8)*u32(w/8)*step+u32(x/8)*step;}else{number=((base+u32(x/8)*step)&31u)|((base+u32(y/8)*32u)&~31u);}
 if(number+step>1024u||((display_control&7u)>=3u&&number<512u)){return empty();}
 let off=0x10000u+number*32u;let pal=256u+select(o.source.w*16u,0u,c256);
 if(window){let n=u32(y&7)*8u+u32(x&7);var ci=0u;if(c256){ci=byte(off+n);}else{ci=(byte(off+n/2u)>>((n&1u)*4u))&15u;}return Pixel(vec3<f32>(0),4u,0u,0u,select(0u,1u,ci!=0u),0u);}
 let sample=tile(off,pal,c256,true,vec2<i32>(x,y),fine-vec2<f32>(f32(x/8*8),f32(y/8*8)),0x80000000u|(o.flags.y<<16u)|(u32(y/8)<<8u)|u32(x/8));
 return Pixel(sample.xyz,4u,o.flags.z,select(0u,1u,(flags&32u)!=0u),select(0u,1u,sample.w>0),select(0u,1u,sample.w>1));
}
struct ObjectPlanes {@location(0) color:vec4<f32>,@location(1) tag:u32}
@fragment fn fs_object(input:ObjectVertex)->ObjectPlanes{
 let coord=begin_pixel(input.p);let o=ObjectData(input.bounds,input.source,input.matrix,input.flags,vec4<u32>(0));let p=object_material(o,vec2<i32>(coord),fract(coord),false);if(p.valid==0u){discard;}
 return ObjectPlanes(vec4<f32>(p.c/31.0,1),0x80000000u|p.priority|(p.semi<<2u)|(p.hd<<3u)|(o.flags.y<<8u));
}
@fragment fn fs_window(input:ObjectVertex)->@location(0) vec4<f32>{
 let coord=begin_pixel(input.p);if((display_control&0x9000u)!=0x9000u){discard;}if(object_material(ObjectData(input.bounds,input.source,input.matrix,input.flags,vec4<u32>(0)),vec2<i32>(coord),fract(coord),true).valid==0u){discard;}return vec4<f32>(1);
}
fn texture_pixel(c:vec4<f32>,layer:u32,priority:u32)->Pixel{
 let hd=c.w>0.5;var rgb=c.xyz*31.0;if(!hd){rgb=round(rgb);}return Pixel(rgb,layer,priority,0u,select(0u,1u,c.w>0),select(0u,1u,hd));
}
fn layer_window_mask(p:vec2<i32>,pixel:vec2<i32>)->u32{
 let dc=display_control;if((dc&0xe000u)==0u){return 63u;}
 if((dc&0x2000u)!=0u&&inside(p.x,reg(0x40u))&&inside(p.y,reg(0x44u))){return reg(0x48u)&63u;}
 if((dc&0x4000u)!=0u&&inside(p.x,reg(0x42u))&&inside(p.y,reg(0x46u))){return (reg(0x48u)>>8u)&63u;}
 if((dc&0x9000u)==0x9000u&&textureLoad(obj_window,pixel,0).x>0.5){return (reg(0x4au)>>8u)&63u;}return reg(0x4au)&63u;
}
@fragment fn fs_compose(@builtin(position) pos:vec4<f32>)->@location(0) vec4<f32>{
 let coord=begin_pixel(pos);let p=vec2<i32>(coord);let at=vec2<i32>(pos.xy);if((display_control&128u)!=0u){return vec4<f32>(1);}
 let mask=layer_window_mask(p,at);var top=Pixel(palette(0u),5u,4u,0u,1u,0u);var second=empty();
 // Backgrounds come straight from the 1x resolved cells (no intermediate full-resolution planes).
 let sub=fract(coord);let ra=textureLoad(resolved01,p,0);let rb=textureLoad(resolved23,p,0);
 let planes=array<vec4<f32>,4>(bg_plane(0u,ra.xy,sub),bg_plane(1u,ra.zw,sub),bg_plane(2u,rb.xy,sub),bg_plane(3u,rb.zw,sub));
 for(var i=0u;i<4u;i++){if((mask&(1u<<i))!=0u){let v=texture_pixel(planes[i],i,reg(8u+i*2u)&3u);if(before(v,top)){second=top;top=v;}else if(before(v,second)){second=v;}}}
 let tag=textureLoad(obj_meta,at,0).x;if((mask&16u)!=0u&&(tag&0x80000000u)!=0u){var color=textureLoad(obj_color,at,0).xyz*31.0;if((tag&8u)==0u){color=round(color);}let v=Pixel(color,4u,tag&3u,(tag>>2u)&1u,1u,(tag>>3u)&1u);if(before(v,top)){second=top;top=v;}else if(before(v,second)){second=v;}}
 let ctl=reg(0x50u);let fx=(ctl>>6u)&3u;var color=top.c;
 if((mask&32u)!=0u){let target2=second.valid!=0u&&(ctl&(1u<<(8u+second.layer)))!=0u;
  if((top.semi!=0u||(fx==1u&&(ctl&(1u<<top.layer))!=0u))&&target2){let alpha=reg(0x52u);let eva=f32(min(16u,alpha&31u));let evb=f32(min(16u,(alpha>>8u)&31u));color=min(vec3<f32>(31),floor((top.c*eva+second.c*evb)/16.0));}
  else if((ctl&(1u<<top.layer))!=0u){let y=f32(min(16u,reg(0x54u)&31u));if(fx==2u){color+=floor((vec3<f32>(31)-color)*y/16.0);}if(fx==3u){color-=floor(color*y/16.0);}}
 }
 color/=31.0;if((w_cel()&255u)!=0u&&top.layer==4u&&!(top.semi!=0u&&(w_cel()&256u)!=0u)){let bt=array<f32,12>(0.0,16.0,14.0,12.0,11.0,10.0,9.0,8.0,7.0,6.0,5.0,4.0);let bands=bt[min(w_cel()&255u,11u)];color=floor(color*bands+0.5)/bands;}
 if(w_ink()!=0u&&top.layer==4u&&!(top.semi!=0u&&(w_cel()&256u)!=0u)){let stride=i32(scene[0]/240u);let delta=array<vec2<i32>,4>(vec2<i32>(-stride,0),vec2<i32>(stride,0),vec2<i32>(0,-stride),vec2<i32>(0,stride));var edge=false;for(var i=0u;i<4u;i++){let q=at+delta[i];if(any(q<vec2<i32>(0))||any(q>=vec2<i32>(i32(scene[0]),i32(scene[1])))||(textureLoad(obj_meta,q,0).x&0x80000000u)==0u){edge=true;}}if(edge){color*=0.45;}}
 return vec4<f32>(clamp(color,vec3<f32>(0),vec3<f32>(1)),1);
}
)WGSL";

// 2.2 GS ROWS-37: the GBA layers' fast rows. A frame's SHAPE is the five frame words every one of its four draws reads alike
// (agb_row_shape: cel bands | ink << 9 | HD on << 10 | per-line registers << 11 | material mode << 12; the shader's AGB_* overrides); a ROW is
// one shape folded into all four pipelines (resolve, objects, object window, compose), built at boot with the generic four. A frame takes its
// row only on full equality; any other frame draws with the generic four (the words read per pixel, exactly as before). Harvested from real
// frame workloads with HD packs enabled and disabled. AGB_DBG_ROWS reports the combinations.
inline constexpr uint32_t kAgbRows[] = {
    // Measured with AGB_DBG_ROWS on single-console workloads using both texture modes.
    0x00003E03u,   // AZJE70 default: cel level 3 + ink, texture-pack setting on (the HD word, pack linked or not), per-line registers, material mode 3
    0x00003F03u,   // BDBE70 default: the same + the cel stage spares alpha objects (cel bit 256)
    // the same frames with the player's texture-pack setting off, and the Classic look (cel 0, no ink, HD off): settings, not new content
    0x00003A03u,
    0x00003B03u,
    0x00003800u,
};
inline constexpr unsigned kAgbRowCount = sizeof(kAgbRows) / sizeof(kAgbRows[0]);
constexpr bool agb_row_shape(uint32_t cel, uint32_t ink, uint32_t hd, uint32_t lines, uint32_t mat, uint32_t* out) {   // false: a word out of the folded range (no row)
  if (cel > 511u || ink > 1u || hd > 1u || lines > 1u || mat > 3u) return false;
  *out = cel | (ink << 9) | (hd << 10) | (lines << 11) | (mat << 12); return true;
}
constexpr bool agb_rows_valid() { for (unsigned i = 0; i < kAgbRowCount; i++) { if (kAgbRows[i] >> 14) return false; for (unsigned j = 0; j < i; j++) if (kAgbRows[j] == kAgbRows[i]) return false; } return true; }
static_assert(agb_rows_valid(), "GBA fast rows (kAgbRows): a shape out of range, or listed twice");
}
