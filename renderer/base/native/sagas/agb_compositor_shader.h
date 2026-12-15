// Copyright (c) 2026 The Nimbus Project. All rights reserved.
// Nimbus-owned GPU GBA scene compositor. Register semantics: GBATEK LCD chapter
// https://mgba-emu.github.io/gbatek/ . No emulator rasterizer or frame input.
#pragma once
namespace nimbus::sagas {
inline constexpr const char* agb_compositor_wgsl=R"WGSL(
@group(0) @binding(0) var<storage,read> scene:array<u32>;
@group(0) @binding(1) var<storage,read> material_data:array<u32>;
var<private> active_line:u32;
var<private> active_column:u32;
var<private> vram_base:u32;
var<private> palette_base:u32;
var<private> oam_base:u32;
var<private> io_base:u32;
var<private> hd_count:u32;
var<private> hd_table:u32;
var<private> object_count:u32;
var<private> object_list:u32;
var<private> display_control:u32;
// 2.2 GS ROWS-37 (the PS2 fast-row mechanism in the GBA path): the frame words every draw of a frame
// reads alike (scene[7] cel bands, [8] ink outline, [9] HD on, [11] per-line registers, [13] material mode) are folded into a fast row's
// pipelines (AGB_FOLD = true: the row's values; native/sagas/agb_native_layers_shader.h kAgbRows). AGB_FOLD = false (the generic pipelines):
// every accessor is exactly the scene word it replaces.
override AGB_FOLD:bool=false;
override AGB_CEL:u32=0u;
override AGB_INK:u32=0u;
override AGB_HD:u32=0u;
override AGB_LINES:u32=0u;
override AGB_MAT:u32=0u;
fn w_cel()->u32{if(AGB_FOLD){return AGB_CEL;}return scene[7];}
fn w_ink()->u32{if(AGB_FOLD){return AGB_INK;}return scene[8];}
fn w_hd()->u32{if(AGB_FOLD){return AGB_HD;}return scene[9];}
fn w_lines()->u32{if(AGB_FOLD){return AGB_LINES;}return scene[11];}
fn w_mat()->u32{if(AGB_FOLD){return AGB_MAT;}return scene[13];}
fn read_byte(base:u32,at:u32)->u32{return (scene[base+at/4u]>>((at&3u)*8u))&255u;}
fn read_half(base:u32,at:u32)->u32{let w=scene[base+at/4u];if((at&3u)==3u){return (w>>24u)|((scene[base+at/4u+1u]&255u)<<8u);}return (w>>((at&3u)*8u))&65535u;}
fn byte(at:u32)->u32{return read_byte(vram_base,at);}
fn half(at:u32)->u32{return read_half(vram_base,at);}
fn ohalf(at:u32)->u32{return read_half(oam_base,at);}
fn reg(at:u32)->u32{return read_half(io_base,at);}
fn signed16(v:u32)->i32{return i32(v<<16u)>>16;}
fn reference(at:u32)->i32{return i32((reg(at)|(reg(at+2u)<<16u))<<4u)>>4;}
fn rgb(v:u32)->vec3<f32>{return vec3<f32>(f32(v&31u),f32((v>>5u)&31u),f32((v>>10u)&31u));}
struct Pixel { c:vec3<f32>, layer:u32, priority:u32, semi:u32, valid:u32, hd:u32 }
fn empty()->Pixel{return Pixel(vec3<f32>(0),5u,4u,0u,0u,0u);}
fn palette(index:u32)->vec3<f32>{return rgb(read_half(palette_base,index*2u));}
fn tile(off:u32,pal:u32,c256:bool,obj:bool,xy:vec2<i32>,fine:vec2<f32>,asset_key:u32)->vec4<f32>{
 let key=asset_key;
 let count=hd_count;let table=hd_table;
 if(w_hd()!=0u&&count!=0u&&(w_mat()&1u)!=0u){
  let space=select(((key>>24u)&3u)+((key>>30u)&1u)*4u,8u+((key>>16u)&127u),(key&0x80000000u)!=0u);let root=scene[table+space];var leaf=root;
  if(root!=0u&&space<8u){leaf=scene[root+(((key>>8u)&255u)/8u)*16u+(key&255u)/8u];}
  if(leaf!=0u){let cell=(((key>>8u)&7u)*8u+(key&7u))*2u;let encoded=scene[leaf+cell];let w=scene[leaf+cell+1u];if(encoded!=0u&&w!=0u){let pt=vec2<u32>(clamp(fine/8.0*f32(w),vec2<f32>(0),vec2<f32>(f32(w)-0.001)));let v=material_data[encoded-1u+pt.y*w+pt.x];if((v>>24u)==0u){return vec4<f32>(0);}return vec4<f32>(vec3<f32>(f32(v&255u),f32((v>>8u)&255u),f32((v>>16u)&255u))*31.0/255.0,2.0);}}
 }
 var lo=0u;var hi=select(count,0u,(w_mat()&1u)!=0u);
 loop {if(lo>=hi){break;}let m=(lo+hi)/2u;let k=scene[table+m*4u];if(k<key){lo=m+1u;}else{hi=m;}}
 if(w_hd()!=0u&&(w_mat()&1u)==0u&&lo<count){let at=table+lo*4u;if(scene[at]==key){
  let w=scene[at+2u];let pt=vec2<u32>(clamp(fine/8.0* f32(w),vec2<f32>(0),vec2<f32>(f32(w)-0.001)));
  let address=scene[at+1u]+pt.y*w+pt.x;var v=0u;if((w_mat()&2u)!=0u){v=material_data[address];}else{v=scene[address];}
  if((v>>24u)==0u){return vec4<f32>(0);}
  return vec4<f32>(vec3<f32>(f32(v&255u),f32((v>>8u)&255u),f32((v>>16u)&255u))*31.0/255.0,2.0);
 }}
 let n=u32(xy.y&7)*8u+u32(xy.x&7);var ci=0u;if(c256){ci=byte(off+n);}else{ci=(byte(off+n/2u)>>((n&1u)*4u))&15u;}
 if(ci==0u){return vec4<f32>(0);}
 return vec4<f32>(palette(pal+ci),1.0);
}
fn bg(index:u32,screen:vec2<i32>,sub:vec2<f32>)->Pixel{
 let dc=display_control;let mode=dc&7u;if((dc&(0x100u<<index))==0u){return empty();}
 if((mode==1u&&index==3u) || (mode==2u&&index<2u) || (mode>=3u&&index!=2u)){return empty();}
 let cnt=reg(8u+index*2u);var p=screen;var f=sub;
 if((cnt&64u)!=0u){let m=reg(0x4cu);let mx=i32((m&15u)+1u);let my=i32(((m>>4u)&15u)+1u);p-=vec2<i32>(p.x%mx,p.y%my);f=vec2<f32>(0);}
 let text=mode==0u || (mode==1u&&index<2u);
 var sample=vec4<f32>(0);
 if(text){
  let size=cnt>>14u;let w=select(256u,512u,(size&1u)!=0u);let h=select(256u,512u,(size&2u)!=0u);
  let x=(u32(p.x)+reg(0x10u+index*4u))&(w-1u);let y=(u32(p.y)+reg(0x12u+index*4u))&(h-1u);
  let block=x/256u+(y/256u)*(w/256u);
  let map=(((cnt>>8u)&31u)*2048u+block*2048u+(((y/8u)&31u)*32u+((x/8u)&31u))*2u)&65535u;
  let entry=half(map);let c256=(cnt&128u)!=0u;let off=(((cnt>>2u)&3u)*16384u+(entry&1023u)*select(32u,64u,c256))&65535u;
  var xy=vec2<i32>(i32(x&7u),i32(y&7u));var fine=vec2<f32>(xy)+f;
  if((entry&1024u)!=0u){xy.x=7-xy.x;fine.x=8.0-fine.x;}if((entry&2048u)!=0u){xy.y=7-xy.y;fine.y=8.0-fine.y;}
  sample=tile(off,select((entry>>12u)*16u,0u,c256),c256,false,xy,fine,(index<<24u)|((y/8u)<<8u)|(x/8u));
 }else{
  let r=select(0x20u,0x30u,index==3u);let a=signed16(reg(r));let b=signed16(reg(r+2u));let c=signed16(reg(r+4u));let d=signed16(reg(r+6u));
  let fx=a*p.x+b*p.y+reference(r+8u);let fy=c*p.x+d*p.y+reference(r+12u);
  var x=fx>>8;var y=fy>>8;
  if(mode>=3u){
   let w=select(240,160,mode==5u);let h=select(160,128,mode==5u);if(x<0||y<0||x>=w||y>=h){return empty();}
   let page=select(0u,0xa000u,(dc&16u)!=0u&&mode!=3u);let at=u32(y*w+x);
   if(mode==4u){let ci=byte(page+at);if(ci==0u){return empty();}sample=vec4<f32>(palette(ci),1);}
   else{sample=vec4<f32>(rgb(half(page+at*2u)),1);}
  }else{
   let extent=i32(128u<<(cnt>>14u));if((cnt&8192u)==0u&&(x<0||y<0||x>=extent||y>=extent)){return empty();}
   x&=extent-1;y&=extent-1;let map=(((cnt>>8u)&31u)*2048u+u32(y/8)*(u32(extent)/8u)+u32(x/8))&65535u;
   let off=(((cnt>>2u)&3u)*16384u+byte(map)*64u)&65535u;
   let fine=vec2<f32>(f32(x&7),f32(y&7))+vec2<f32>(f32(fx&255),f32(fy&255))/256.0+vec2<f32>(f32(a)*f.x+f32(b)*f.y,f32(c)*f.x+f32(d)*f.y)/256.0;
   sample=tile(off,0u,true,false,vec2<i32>(x,y),fine,0x40000000u|(index<<24u)|(u32(y/8)<<8u)|u32(x/8));
  }
 }
 return Pixel(sample.xyz,index,cnt&3u,0u,select(0u,1u,sample.w>0),select(0u,1u,sample.w>1));
}
fn object(index:u32,screen:vec2<i32>,sub:vec2<f32>,window:bool)->Pixel{
 let dc=display_control;let at=index*8u;let a=ohalf(at);let b=ohalf(at+2u);let c=ohalf(at+4u);let affine=(a&256u)!=0u;let mode=(a>>10u)&3u;
 if((a>>14u)==3u||mode==3u||(!affine&&(a&512u)!=0u)||((mode==2u)!=window)){return empty();}
 let shape=a>>14u;let size=b>>14u;var w=8<<size;var h=w;
 if(shape==1u){w=array<i32,4>(16,32,32,64)[size];h=array<i32,4>(8,8,16,32)[size];}
 if(shape==2u){w=array<i32,4>(8,8,16,32)[size];h=array<i32,4>(16,32,32,64)[size];}
 let bw=w*select(1,2,affine&&(a&512u)!=0u);let bh=h*select(1,2,affine&&(a&512u)!=0u);
 var ox=i32(b&511u);if(ox>=256){ox-=512;}var oy=i32(a&255u);if(oy>=160||oy+bh>256){oy-=256;}
 var x=screen.x-ox;var y=screen.y-oy;var f=sub;
 if(x<0||y<0||x>=bw||y>=bh){return empty();}
 if((a&4096u)!=0u){let m=reg(0x4cu);let mx=i32(((m>>8u)&15u)+1u);let my=i32(((m>>12u)&15u)+1u);x=max(0,x-screen.x%mx);y=max(0,y-screen.y%my);f=vec2<f32>(0);}
 var fine=vec2<f32>(f32(x),f32(y))+f;
 if(affine){
  let m=((b>>9u)&31u)*32u;let pa=signed16(ohalf(m+6u));let pb=signed16(ohalf(m+14u));let pc=signed16(ohalf(m+22u));let pd=signed16(ohalf(m+30u));
  let fx=pa*(x-bw/2)+pb*(y-bh/2)+(w/2)*256;let fy=pc*(x-bw/2)+pd*(y-bh/2)+(h/2)*256;
  x=fx>>8;y=fy>>8;fine=vec2<f32>(f32(fx),f32(fy))/256.0+vec2<f32>(f32(pa)*f.x+f32(pb)*f.y,f32(pc)*f.x+f32(pd)*f.y)/256.0;
 }else{if((b&4096u)!=0u){x=w-1-x;fine.x=f32(w)-fine.x;}if((b&8192u)!=0u){y=h-1-y;fine.y=f32(h)-fine.y;}}
 if(x<0||y<0||x>=w||y>=h){return empty();}
 let c256=(a&8192u)!=0u;let step=select(1u,2u,c256);let base=(c&1023u)&select(1023u,1022u,c256&&(dc&64u)==0u);var number=0u;
 if((dc&64u)!=0u){number=base+u32(y/8)*u32(w/8)*step+u32(x/8)*step;}
 else{number=((base+u32(x/8)*step)&31u)|((base+u32(y/8)*32u)&~31u);}
 if(number+step>1024u||((dc&7u)>=3u&&number<512u)){return empty();}
 let off=0x10000u+number*32u;let pal=256u+select((c>>12u)*16u,0u,c256);
 // OBJ-window coverage belongs to source indices, never replacement alpha.
 if(window){let n=u32(y&7)*8u+u32(x&7);var ci=0u;if(c256){ci=byte(off+n);}else{ci=(byte(off+n/2u)>>((n&1u)*4u))&15u;}return Pixel(vec3<f32>(0),4u,0u,0u,select(0u,1u,ci!=0u),0u);}
 let sample=tile(off,pal,c256,true,vec2<i32>(x,y),fine-vec2<f32>(f32(x/8*8),f32(y/8*8)),0x80000000u|(index<<16u)|(u32(y/8)<<8u)|u32(x/8));
 return Pixel(sample.xyz,4u,(c>>10u)&3u,select(0u,1u,mode==1u),select(0u,1u,sample.w>0),select(0u,1u,sample.w>1));
}
fn object_bin(p:vec2<i32>)->u32{
 let column=u32(p.x)/16u;if(w_lines()!=0u){return scene[scene[12]+u32(p.y)*8u+6u]+column*2u;}return scene[10]+(u32(p.y)*15u+column)*2u;
}
fn obj_count(p:vec2<i32>)->u32{if(p.x<0||p.x>=240||p.y<0||p.y>=160){return 0u;}if(u32(p.y)==active_line&&u32(p.x)/16u==active_column){return object_count;}return scene[object_bin(p)+1u];}
fn obj_index(p:vec2<i32>,i:u32)->u32{if(u32(p.y)==active_line&&u32(p.x)/16u==active_column){return scene[object_list+i];}return scene[scene[object_bin(p)]+i];}
fn inside(v:i32,r:u32)->bool{let lo=i32(r>>8u);let hi=i32(r&255u);return select((v>=lo&&v<hi),(v>=lo||v<hi),(lo>hi));}
fn window_mask(p:vec2<i32>,sub:vec2<f32>)->u32{
 let dc=display_control;if((dc&0xe000u)==0u){return 63u;}
 if((dc&0x2000u)!=0u&&inside(p.x,reg(0x40u))&&inside(p.y,reg(0x44u))){return reg(0x48u)&63u;}
 if((dc&0x4000u)!=0u&&inside(p.x,reg(0x42u))&&inside(p.y,reg(0x46u))){return (reg(0x48u)>>8u)&63u;}
 if((dc&0x9000u)==0x9000u){for(var i=0u;i<obj_count(p);i++){if(object(obj_index(p,i),p,sub,true).valid!=0u){return (reg(0x4au)>>8u)&63u;}}}
 return reg(0x4au)&63u;
}
fn before(a:Pixel,b:Pixel)->bool{return a.valid!=0u&&(a.priority<b.priority||(a.priority==b.priority&&(a.layer==4u||a.layer<b.layer)));}
struct Output {@builtin(position) p:vec4<f32>}
@vertex fn vs(@builtin(vertex_index) i:u32)->Output{
 let p=array<vec2<f32>,3>(vec2<f32>(-1,-1),vec2<f32>(3,-1),vec2<f32>(-1,3));return Output(vec4<f32>(p[i],0,1));
}
@fragment fn fs(@builtin(position) pos:vec4<f32>)->@location(0) vec4<f32>{
 let coord=pos.xy/vec2<f32>(f32(scene[0]),f32(scene[1]))*vec2<f32>(240,160);let p=vec2<i32>(coord);let sub=fract(coord);active_line=u32(clamp(p.y,0,159));active_column=u32(clamp(p.x,0,239))/16u;
 vram_base=16u;palette_base=16u+0x18000u/4u;oam_base=16u+0x18400u/4u;io_base=16u+0x18800u/4u;hd_count=scene[4];hd_table=scene[5];
 if(w_lines()!=0u){let row=scene[12]+active_line*8u;vram_base=scene[row];palette_base=scene[row+1u];oam_base=scene[row+2u];io_base=scene[row+3u];hd_count=scene[row+4u];hd_table=scene[row+5u];let bin=scene[row+6u]+active_column*2u;object_list=scene[bin];object_count=scene[bin+1u];}
 else{let row=scene[10]+(active_line*15u+active_column)*2u;object_count=scene[row+1u];object_list=scene[row];}
 display_control=reg(0u);
 if((display_control&128u)!=0u){return vec4<f32>(1);}
 let mask=window_mask(p,sub);var top=Pixel(palette(0u),5u,4u,0u,1u,0u);var second=empty();
 for(var i=0u;i<4u;i++){if((mask&(1u<<i))!=0u){let v=bg(i,p,sub);if(before(v,top)){second=top;top=v;}else if(before(v,second)){second=v;}}}
 if((display_control&0x1000u)!=0u&&(mask&16u)!=0u){var selected=empty();for(var i=0u;i<obj_count(p);i++){let v=object(obj_index(p,i),p,sub,false);if(v.valid!=0u&&(selected.valid==0u||v.priority<selected.priority)){selected=v;if(v.priority==0u){break;}}}if(before(selected,top)){second=top;top=selected;}else if(before(selected,second)){second=selected;}}
 let ctl=reg(0x50u);let fx=(ctl>>6u)&3u;var color=top.c;
 if((mask&32u)!=0u){
  let target2=second.valid!=0u&&(ctl&(1u<<(8u+second.layer)))!=0u;
  if((top.semi!=0u||(fx==1u&&(ctl&(1u<<top.layer))!=0u))&&target2){let alpha=reg(0x52u);let eva=f32(min(16u,alpha&31u));let evb=f32(min(16u,(alpha>>8u)&31u));color=min(vec3<f32>(31),floor((top.c*eva+second.c*evb)/16.0));}
  else if((ctl&(1u<<top.layer))!=0u){let y=f32(min(16u,reg(0x54u)&31u));if(fx==2u){color+=floor((vec3<f32>(31)-color)*y/16.0);}if(fx==3u){color-=floor(color*y/16.0);}}
 }
 color/=31.0;
 // Dedicated 2D cel/ink processing shares the renderer-owned GPU stage rather
 // than misclassifying an orthographic sprite as a lit GameCube mesh.
 if((w_cel()&255u)!=0u&&top.layer==4u&&!(top.semi!=0u&&(w_cel()&256u)!=0u)){let bt=array<f32,12>(0.0,16.0,14.0,12.0,11.0,10.0,9.0,8.0,7.0,6.0,5.0,4.0);let bands=bt[min(w_cel()&255u,11u)];color=floor(color*bands+0.5)/bands;}
 if(w_ink()!=0u&&top.layer==4u&&!(top.semi!=0u&&(w_cel()&256u)!=0u)){var edge=false;for(var k=0u;k<4u;k++){let delta=array<vec2<i32>,4>(vec2<i32>(-1,0),vec2<i32>(1,0),vec2<i32>(0,-1),vec2<i32>(0,1))[k];var found=false;for(var i=0u;i<obj_count(p+delta);i++){let v=object(obj_index(p+delta,i),p+delta,sub,false);if(v.valid!=0u){found=true;break;}}edge=edge||!found;}if(edge){color*=0.45;}}
 return vec4<f32>(clamp(color,vec3<f32>(0),vec3<f32>(1)),1);
}
)WGSL";
}
