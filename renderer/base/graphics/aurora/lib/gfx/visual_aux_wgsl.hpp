// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
namespace aurora::gfx::gxcore::visual {
inline constexpr const char* kAux = R"WGSL(
@group(0) @binding(2) var source_color: texture_2d<f32>;
@group(0) @binding(3) var source_mask: texture_2d<f32>;
@group(0) @binding(4) var source_surface: texture_2d<f32>;
@group(0) @binding(5) var source_ao: texture_2d<f32>;
@vertex fn vs_aux(@builtin(vertex_index) i:u32)->@builtin(position) vec4f {
  let p=vec2f(f32((i<<1u)&2u),f32(i&2u)); return vec4f(p*2.0-1.0,0.0,1.0);
}
fn scene_point(px:vec2i)->vec3f {
  let q=clamp(px,vec2i(0),vec2i(textureDimensions(depth_tex))-1);
  return view_pos(vec2f(q)+0.5,textureLoad(depth_tex, q, 0));
}
fn scene_normal(px:vec2i,p:vec3f)->vec3f {
  let l=scene_point(px+vec2i(-1,0));let r=scene_point(px+vec2i(1,0));
  let t=scene_point(px+vec2i(0,-1));let b=scene_point(px+vec2i(0,1));
  let dx=select(r-p,p-l,abs(l.z-p.z)<abs(r.z-p.z));
  let dy=select(b-p,p-t,abs(t.z-p.z)<abs(b.z-p.z));
  let raw=cross(dx,dy);var n=raw*inverseSqrt(max(dot(raw,raw),1e-16));
  return select(n,-n,dot(n,p)>0.0);
}
@fragment fn fs_ao(@builtin(position) pos:vec4f)->@location(0) vec4f {
  let size=vec2i(textureDimensions(depth_tex));let px=clamp(vec2i(pos.xy*u.fx[5].w),vec2i(0),size-1);
  let d=textureLoad(depth_tex, px, 0);
  if(is_far(d)){return vec4f(1.0,60000.0,0.0,1.0);}
  let p=view_pos(vec2f(px)+0.5,d);let n=scene_normal(px,p);
  let radius=u.ambient.x;let screen=radius*u.fx[4].zw/max(-p.z,0.1);
  let directions=array<vec2f,8>(vec2f(1,0),vec2f(0.7071,0.7071),vec2f(0,1),vec2f(-0.7071,0.7071),
    vec2f(-1,0),vec2f(-0.7071,-0.7071),vec2f(0,-1),vec2f(0.7071,-0.7071));
  // One ring of eight taps, rotated per pixel (interleaved gradient noise) and smoothed by the bilateral filter after:
  // half the depth reads of the former two rings for the same contact-shadow tone (2026-10-31).
  let noise=fract(52.9829189*fract(dot(vec2f(px),vec2f(0.06711056,0.00583715))));
  let rot=noise*0.7853982;let cs=cos(rot);let sn=sin(rot);
  var sum=0.0;
  for(var i=0u;i<8u;i++) {
    let d0=directions[i];let dir=vec2f(d0.x*cs-d0.y*sn,d0.x*sn+d0.y*cs);
    let q=clamp(vec2i(vec2f(px)+dir*screen*0.7),vec2i(0),size-1);
    let sd=textureLoad(depth_tex, q, 0);let delta=view_pos(vec2f(q)+0.5,sd)-p;
    let r2=dot(delta,delta);
    let angle=max(dot(n,delta)*inverseSqrt(max(r2,1e-8))-u.ambient.z,0.0);
    let near=clamp(1.0-r2/max(radius*radius,1e-6),0.0,1.0);
    sum+=select(angle*near,0.0,is_far(sd));
  }
  let visibility=exp(-sum*0.75);
  return vec4f(visibility,min(-p.z,60000.0),0.0,1.0);
}
@fragment fn fs_ao_filter(@builtin(position) pos:vec4f)->@location(0) vec4f {
  let size=vec2i(textureDimensions(source_ao));let px=clamp(vec2i(pos.xy),vec2i(0),size-1);
  let center=textureLoad(source_ao,px,0);var sum=0.0;var weights=0.0;
  for(var y=-1;y<=1;y++) {for(var x=-1;x<=1;x++) {
    let v=textureLoad(source_ao,clamp(px+vec2i(x,y),vec2i(0),size-1),0);
    let spatial=select(1.0,2.0,x==0)*select(1.0,2.0,y==0);
    let weight=spatial*exp(-abs(v.g-center.g)/max(0.04,center.g*0.025));
    sum+=v.r*weight;weights+=weight;
  }}
  return vec4f(sum/max(weights,1e-6),center.g,0.0,1.0);
}
// Sun shafts at 1/u.fx[5].w resolution: the 12-tap march toward the sun over the cleared-depth (sky) mask, 2-tone, with the
// distance falloff; the composite samples it bilinearly (it used to march per full-resolution pixel).
@fragment fn fs_shafts(@builtin(position) pos:vec4f)->@location(0) vec4f {
  let size=vec2i(textureDimensions(depth_tex));let fp=pos.xy*u.fx[5].w;
  let sun=u.fx[2].xy;let dir=sun-fp;var acc=0.0;
  for(var i=1;i<=12;i++) {
    let sp=clamp(vec2i(fp+dir*(f32(i)/12.0)*0.65),vec2i(0),size-1);
    acc+=select(0.0,1.0,is_far(textureLoad(depth_tex, sp, 0)));
  }
  let rays=acc/12.0;
  let tone=smoothstep(0.42,0.48,rays)*0.6+smoothstep(0.78,0.84,rays)*0.4;
  let fall=exp(-length(dir)/(0.55*f32(size.x)));
  return vec4f(tone*fall,0.0,0.0,1.0);
}
fn project_view(p:vec3f)->vec3f {
  let h=u.proj*vec4f(p,1.0);
  if(h.w<=1e-4){return vec3f(-100000.0,-100000.0,-1.0);}
  let ndc=h.xyz/h.w;
  return vec3f(u.vp.xy+vec2f(ndc.x*0.5+0.5,0.5-ndc.y*0.5)*u.vp.zw,h.w);
}
fn in_view(q:vec3f)->bool {
  return q.z>0.0 && all(q.xy>=u.vp.xy+1.0) && all(q.xy<u.vp.xy+u.vp.zw-1.0);
}
@fragment fn fs_reflection(@builtin(position) pos:vec4f)->@location(0) vec4f {
  let size=vec2i(textureDimensions(source_mask));let origin=clamp(vec2i(pos.xy)*2,vec2i(0),size-1);
  var px=origin;var amount=0.0;
  for(var y=0;y<2;y++){for(var x=0;x<2;x++){
    let q=clamp(origin+vec2i(x,y),vec2i(0),size-1);let a=textureLoad(source_mask,q,0).a;
    if(a>amount){amount=a;px=q;}
  }}
  if(amount<0.005){return vec4f(0.0);}
  let surface=textureLoad(source_surface,px,0);
  let n=surface.xyz*inverseSqrt(max(dot(surface.xyz,surface.xyz),1e-12));
  let p=view_pos(vec2f(px)+0.5,surface.w);
  let incident=p*inverseSqrt(max(dot(p,p),1e-8));let ray=reflect(incident,n);
  let start=p+n*max(0.025,-p.z*0.001);
  var previous=0.05;var previousGap=-1.0;
  for(var i=1u;i<=32u;i++) {
    let fraction=f32(i)/32.0;let distance=0.08+u.reflection.y*fraction*fraction;
    let at=start+ray*distance;let screen=project_view(at);
    if(!in_view(screen)){break;}
    let samplePx=clamp(vec2i(screen.xy),vec2i(0),size-1);
    let d=textureLoad(depth_tex, samplePx, 0);
    let scene=view_pos(vec2f(samplePx)+0.5,d);let gap=scene.z-at.z;
    if(!is_far(d) && distance>0.25 && gap>0.0 && previousGap<=0.0) {
      var lo=previous;var hi=distance;
      for(var j=0u;j<5u;j++) {
        let mid=(lo+hi)*0.5;let mp=start+ray*mid;let sp=project_view(mp);
        let q=clamp(vec2i(sp.xy),vec2i(0),size-1);let zd=textureLoad(depth_tex, q, 0);
        let behind=!is_far(zd) && view_pos(vec2f(q)+0.5,zd).z>mp.z;
        if(behind){hi=mid;}else{lo=mid;}
      }
      let hit=start+ray*hi;let sp=project_view(hit);let q=clamp(vec2i(sp.xy),vec2i(0),size-1);
      let zd=textureLoad(depth_tex, q, 0);let error=abs(view_pos(vec2f(q)+0.5,zd).z-hit.z);
      if(in_view(sp) && !is_far(zd) && error<u.reflection.w+abs(hit.z)*0.004) {
        let edge=min(min(sp.x-u.vp.x,u.vp.x+u.vp.z-sp.x),min(sp.y-u.vp.y,u.vp.y+u.vp.w-sp.y));
        let confidence=smoothstep(0.0,min(u.vp.z,u.vp.w)*0.08,edge)*(1.0-hi/u.reflection.y);
        let blur=max(1.0,u.reflection.z*6.0*u.vp.z/640.0);let b=vec2i(i32(blur),0);
        let color=textureLoad(source_color,q,0).rgb*0.5+
          (textureLoad(source_color,clamp(q+b,vec2i(0),size-1),0).rgb+
           textureLoad(source_color,clamp(q-b,vec2i(0),size-1),0).rgb)*0.25;
        return vec4f(color,max(confidence,0.0));
      }
    }
    previous=distance;previousGap=select(gap,-1.0,is_far(d));
  }
  return vec4f(0.0); // off-screen/occluded information is unavailable; preserve the original surface
}
)WGSL";
} // namespace aurora::gfx::gxcore::visual
