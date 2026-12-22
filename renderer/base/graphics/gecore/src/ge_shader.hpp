// Copyright (c) 2026 The Nimbus Project. All rights reserved.
#pragma once
// WGSL for the PSP GE path (lane GECORE). One uber shader; per-draw behaviour comes from the uniform block (GeUniforms,
// ge_regs.hpp) so pipelines only vary in fixed-function WebGPU state. Lighting/fog/texture-function equations are the
// documented GE fixed-function model (pspgu.h); unverified details are listed in NOTES-GECORE.md.
namespace nimbus::gecore {
inline constexpr const char* kGeWgsl = R"WGSL(
struct U {
  world: mat4x4f, view: mat4x4f, proj: mat4x4f, texm: mat4x4f,
  bones: array<mat4x4f, 8>,
  vp_scale: vec4f, vp_center: vec4f, tgt: vec4f, uvparam: vec4f, texinfo: vec4f, rtrect: vec4f,
  mat_amb: vec4f, mat_dif: vec4f, mat_spe: vec4f, mat_emi: vec4f, amb_light: vec4f,
  lpos: array<vec4f, 4>, ldir: array<vec4f, 4>, latt: array<vec4f, 4>, lspot: array<vec4f, 4>,
  lamb: array<vec4f, 4>, ldif: array<vec4f, 4>, lspe: array<vec4f, 4>,
  fog: vec4f, fog_color: vec4f, env: vec4f, fix: vec4f, misc: vec4f,
  atest: vec4u, ctest: vec4u, flags: vec4u, lights: vec4u, envmap: vec4u,
  rmw: vec4u, rmw2: vec4u, extra: vec4u,
};
@group(0) @binding(0) var<uniform> u: U;
@group(1) @binding(0) var tex: texture_2d<f32>;
@group(1) @binding(1) var smp: sampler;
@group(2) @binding(0) var dsttex: texture_2d<f32>;   // read-modify-write pipelines only: snapshot of the target before the draw

const F_THROUGH = 1u; const F_HAS_COLOR = 2u; const F_HAS_NORMAL = 4u; const F_TEXTURED = 8u; const F_LIGHTING = 16u;
const F_FOG = 32u; const F_ALPHA_TEST = 64u; const F_COLOR_TEST = 128u; const F_TFUNC_RGBA = 256u; const F_COLOR_DOUBLE = 512u;
const F_SEP_SPECULAR = 1024u; const F_RTT = 2048u; const F_CLEAR = 4096u; const F_OUT_ZERO = 8192u; const F_OUT_ONE = 16384u;
const F_OUT_INVERT = 32768u; const F_PREMUL_SFIX = 65536u; const F_TMAP_PROJ = 131072u; const F_TMAP_ENV = 262144u;
const F_FLAT = 524288u; const F_SKIN = 1048576u; const F_DEPTH_RANGE = 2097152u; const F_PREMUL_2A = 4194304u;
const F_PREMUL_1MA = 8388608u; const F_OUT_ALPHA_2A = 16777216u; const F_PREMUL_A = 2147483648u; const F_ALPHA_SET = 67108864u; const F_QUANT = 134217728u;
const F_DITHER = 268435456u; const F_LOD_BIAS = 536870912u; const F_LOD_CONST = 1073741824u;
const RMW_BLEND = 65536u; const RMW_LOGIC = 131072u;
const AM_SRC = 0u; const AM_KEEP = 1u; const AM_ZERO = 2u; const AM_SET = 3u; const AM_INVERT = 4u; const AM_INCR = 5u; const AM_DECR = 6u;

struct VIn {
  @location(0) pos: vec3f, @location(1) uv: vec2f, @location(2) color: vec4f, @location(3) nrm: vec3f,
  @location(4) w0: vec4f, @location(5) w1: vec4f,
};
struct VOut {
  @builtin(position) pos: vec4f,
  @location(0) color: vec4f,
  @location(1) @interpolate(flat) fcolor: vec4f,
  @location(2) spec: vec4f,
  @location(3) @interpolate(flat) fspec: vec4f,
  @location(4) uvq: vec3f,
  @location(5) fogz: vec2f,   // x fog factor, y GE depth (0..65535)
};

// RENDER-PERF: per-pipeline specialisation. Flag bits set in FMASK are fixed by the pipeline (values in FVAL), the others are read
// from the uniform block. The renderer sets FVAL to the draw's own flags, so has() returns the same value either way; the
// compiler only drops branches the pipeline never takes. Defaults (FMASK 0) = fully dynamic, as before. Used by fs_main/fs_rmw.
override FMASK: u32 = 0u;
override FVAL: u32 = 0u;
fn has(f: u32) -> bool { if ((FMASK & f) == f) { return (FVAL & f) != 0u; } return (u.flags.x & f) != 0u; }
// RENDER-PERF round 5: DBG = false when the renderer's HD debug tint is off (u.misc.w is then always 0); TFN < 8 = the draw's texture
// function (u.flags.z) folded into the pipeline. Defaults reproduce the dynamic reads.
override DBG: bool = true;
override TFN: u32 = 8u;
fn dbgw() -> f32 { if (DBG) { return u.misc.w; } return 0.0; }
fn tfn() -> u32 { if (TFN < 8u) { return TFN; } return u.flags.z; }


// Prototype exact-row selectors. Defaults reproduce the uniform-driven path.
override ROW_EXACT: bool = false;
override ROW_BONES:u32=0u;override ROW_PROJ:u32=0u;
override ROW_L0:u32=0u;override ROW_L1:u32=0u;override ROW_L2:u32=0u;override ROW_L3:u32=0u;
override ROW_ENVS:u32=0u;override ROW_ENVT:u32=0u;override ROW_CMAT:u32=0u;
override ROW_AFUNC:u32=0u;override ROW_CFUNC:u32=0u;
override ROW_RMW:u32=0u;override ROW_PSM:u32=0u;override ROW_EXTRA:u32=0u;
override ROW_PMASK_RGB:u32=0u;override ROW_PMASK_A:u32=0u;
override ROW_TEXMODE:u32=0u;override ROW_WRAP:u32=0u;
fn row_bones()->u32{if(ROW_EXACT){return ROW_BONES;}return u.flags.y;}
fn row_proj_source()->u32{if(ROW_EXACT){return ROW_PROJ;}return u.flags.w;}
fn row_light(i:u32)->u32{if(ROW_EXACT){return array<u32,4>(ROW_L0,ROW_L1,ROW_L2,ROW_L3)[i];}return u.lights[i];}
fn row_env_s()->u32{if(ROW_EXACT){return ROW_ENVS;}return u.envmap.x;}
fn row_env_t()->u32{if(ROW_EXACT){return ROW_ENVT;}return u.envmap.y;}
fn row_cmat()->u32{if(ROW_EXACT){return ROW_CMAT;}return u.envmap.z;}
fn row_afunc()->u32{if(ROW_EXACT){return ROW_AFUNC;}return u.atest.x;}
fn row_cfunc()->u32{if(ROW_EXACT){return ROW_CFUNC;}return u.ctest.x;}
fn row_rmw()->u32{if(ROW_EXACT){return ROW_RMW;}return u.rmw.x;}
fn row_psm()->u32{if(ROW_EXACT){return ROW_PSM;}return u.rmw2.y;}
fn row_extra()->u32{if(ROW_EXACT){return ROW_EXTRA;}return u.extra.w;}
fn row_pmask_rgb()->u32{if(ROW_EXACT){return ROW_PMASK_RGB;}return u.rmw.w;}
fn row_pmask_a()->u32{if(ROW_EXACT){return ROW_PMASK_A;}return u.rmw2.x;}
fn row_repeat()->vec2<bool>{if(ROW_EXACT){return vec2<bool>((ROW_WRAP&1u)!=0u,(ROW_WRAP&2u)!=0u);}return u.rtrect.zw<vec2f(0.0);}
fn row_padded_pack()->bool{if(ROW_EXACT){return ROW_TEXMODE==3u&&(ROW_EXTRA&0x8000000u)!=0u;}return (u.extra.w&0x8000000u)!=0u;}

fn lit(wp: vec3f, n: vec3f, cv: vec4f) -> array<vec4f, 2> {
  let cmat = row_cmat();
  let ma = select(u.mat_amb, cv, (cmat & 1u) != 0u);
  let md = select(u.mat_dif, cv, (cmat & 2u) != 0u);
  let ms = select(u.mat_spe, cv, (cmat & 4u) != 0u);
  var c = u.mat_emi.rgb + u.amb_light.rgb * ma.rgb;
  var sp = vec3f(0.0);
  for (var i = 0u; i < 4u; i++) {
    let l = row_light(i);
    if ((l & 1u) == 0u) { continue; }
    let typ = (l >> 4u) & 3u; let comp = (l >> 8u) & 3u;
    var L: vec3f; var att = 1.0;
    if (typ == 0u) { L = normalize(u.lpos[i].xyz); }
    else {
      let d = u.lpos[i].xyz - wp; let dist = length(d); L = d / max(dist, 1e-6);
      let k = u.latt[i].x + u.latt[i].y * dist + u.latt[i].z * dist * dist;
      att = clamp(select(1.0, 1.0 / k, k > 0.0), 0.0, 1.0);
      if (typ == 2u) {
        let sd = dot(normalize(u.ldir[i].xyz), -L);
        att = select(0.0, att * pow(max(sd, 0.0), u.lspot[i].x), sd >= u.lspot[i].y);
      }
    }
    let ndl = max(dot(n, L), 0.0);
    c += att * u.lamb[i].rgb * ma.rgb;
    var dif = ndl;
    if (comp == 2u) { dif = pow(ndl, u.misc.x); }
    c += att * dif * u.ldif[i].rgb * md.rgb;
    if (comp == 1u && ndl > 0.0) {
      let h = normalize(L + vec3f(0.0, 0.0, 1.0));
      sp += att * pow(max(dot(n, h), 0.0), u.misc.x) * u.lspe[i].rgb * ms.rgb;
    }
  }
  if (!has(F_SEP_SPECULAR)) { c += sp; sp = vec3f(0.0); }
  return array<vec4f, 2>(vec4f(clamp(c, vec3f(0.0), vec3f(1.0)), ma.a), vec4f(clamp(sp, vec3f(0.0), vec3f(1.0)), 0.0));
}

@vertex fn vs_main(v: VIn) -> VOut {
  var o: VOut;
  var col = v.color;
  if (!has(F_HAS_COLOR)) { col = u.mat_amb; }
  if (has(F_THROUGH)) {
    let x = v.pos.x * u.tgt.z - 1.0;
    let y = 1.0 - v.pos.y * u.tgt.w;
    o.pos = vec4f(x, y, clamp(v.pos.z / 65535.0, 0.0, 1.0), 1.0);
    o.color = col; o.fcolor = col;
    o.spec = v.w1; o.fspec = v.w0 * u.texinfo.zwzw;   // nothing is lit here: the two outputs carry the marks of inside_piece() (ge_edges.cpp)
    o.uvq = vec3f(v.uv * u.texinfo.zw, 1.0);
    o.fogz = vec2f(1.0, v.pos.z);
    return o;
  }
  var p = vec4f(v.pos, 1.0);
  var n = v.nrm;
  if (has(F_SKIN)) {
    let ws = array<f32, 8>(v.w0.x, v.w0.y, v.w0.z, v.w0.w, v.w1.x, v.w1.y, v.w1.z, v.w1.w);
    var sp = vec3f(0.0); var sn = vec3f(0.0);
    for (var i = 0u; i < row_bones(); i++) {
      sp += ws[i] * (u.bones[i] * p).xyz;
      sn += ws[i] * (u.bones[i] * vec4f(n, 0.0)).xyz;
    }
    p = vec4f(sp, 1.0); n = sn;
  }
  let wp = u.world * p;
  var wn = (u.world * vec4f(n, 0.0)).xyz;
  if (dot(wn, wn) > 0.0) { wn = normalize(wn); }
  let vp = u.view * wp;
  let cp = u.proj * vp;
  // GE viewport: screen = ndc * scale + center; framebuffer = screen - offset. Kept linear in clip space so clipping works.
  let fx = cp.x * u.vp_scale.x + (u.vp_center.x - u.tgt.x) * cp.w;
  let fy = cp.y * u.vp_scale.y + (u.vp_center.y - u.tgt.y) * cp.w;
  let fz = cp.z * u.vp_scale.z + u.vp_center.z * cp.w;
  o.pos = vec4f(fx * u.tgt.z - cp.w, cp.w - fy * u.tgt.w, fz / 65535.0, cp.w);
  var spec = vec4f(0.0);
  if (has(F_LIGHTING)) { let r = lit(wp.xyz, wn, col); col = r[0]; spec = r[1]; }
  o.color = col; o.fcolor = col; o.spec = spec; o.fspec = spec;
  var uvq = vec3f(v.uv * u.uvparam.xy + u.uvparam.zw, 1.0);
  if (has(F_TMAP_PROJ)) {
    var src = v.pos;
    let m = row_proj_source();
    if (m == 1u) { src = vec3f(v.uv, 0.0); } else if (m == 2u) { src = select(n, normalize(n), dot(n, n) > 0.0); } else if (m == 3u) { src = n; }
    // SHADOW (measured on TTT's projected fighter shadow, 2026-11-06): with the position source the matrix maps the VIEW-space position to
    // TEXEL coordinates (the silhouette lands at 0..42 x 5..30 on its 64x64 texture; model or world space lands tens of texture widths away
    // and the clamped/averaged result was the faint uniform shade). Normalised by the texture size here.
    let pm = (row_extra() >> 24u) & 3u;   // A/B (NIMBUS_PSP_PROJMODE): 0 model space, normalised (GE documented); 1 view space, texels; 2 model space, texels
    if (m == 0u && pm == 1u) { src = vp.xyz; }
    let t = u.texm * vec4f(src, 1.0);
    uvq = vec3f(t.x, t.y, select(t.z, 1.0, t.z == 0.0));
    if (m == 0u && pm != 0u) { uvq = vec3f(t.x * u.texinfo.z, t.y * u.texinfo.w, uvq.z); }
    { let pb = (row_extra() >> 16u) & 255u;   // PROBE (shadow hi byte): hi=100% view pos, 99% raw vertex pos, 98% world pos (|x|/2000, |z|/2000 as uv)
      if (pb == 252u) { uvq = vec3f(abs(vp.x) / 2000.0, abs(vp.z) / 2000.0, 1.0); }
      else if (pb == 249u) { uvq = vec3f(abs(v.pos.x) / 2000.0, abs(v.pos.z) / 2000.0, 1.0); }
      else if (pb == 246u) { uvq = vec3f(abs(wp.x) / 2000.0, abs(wp.z) / 2000.0, 1.0); }
      else if (pb == 247u) { uvq = vec3f(t.x / 64.0 + 0.5, t.y / 64.0 + 0.5, 1.0); }   // raw matrix output, -32..32 texels -> 0..1
      else if (pb == 244u) { uvq = vec3f(t.z * 0.5 + 0.5, t.w * 0.5 + 0.5, 1.0); }    // q and w
      else if (pb == 242u) { uvq = vec3f(u.texm[3].x / 4.0, u.texm[3].y / 4.0, 1.0); }   // matrix translation as the GPU sees it
      else if (pb == 239u) { uvq = vec3f(f32(pm) / 4.0, u.texinfo.z * 64.0 * 0.5, 1.0); } }   // projection mode bits and texinfo.z*64
  } else if (has(F_TMAP_ENV)) {
    let ls = normalize(u.lpos[row_env_s()].xyz); let lt = normalize(u.lpos[row_env_t()].xyz);
    uvq = vec3f((1.0 + dot(ls, wn)) * 0.5, (1.0 + dot(lt, wn)) * 0.5, 1.0);
  }
  o.uvq = uvq;
  o.fogz = vec2f(clamp((u.fog.x + vp.z) * u.fog.y, 0.0, 1.0), fz / cp.w);
  return o;
}

fn cmp(f: u32, a: u32, b: u32) -> bool {
  switch f {
    case 0u: { return false; } case 1u: { return true; } case 2u: { return a == b; } case 3u: { return a != b; }
    case 4u: { return a < b; } case 5u: { return a <= b; } case 6u: { return a > b; } default: { return a >= b; }
  }
}
fn q8(x: f32) -> u32 { return u32(round(clamp(x, 0.0, 1.0) * 255.0)); }

// ---- target formats: channel bits, truncation to the format, bit replication back (ge_regs.cpp psm_pack / psm_unpack) ----
fn fmt_bits(psm: u32) -> vec4u {
  switch psm { case 0u: { return vec4u(5u, 6u, 5u, 0u); } case 1u: { return vec4u(5u, 5u, 5u, 1u); } case 2u: { return vec4u(4u, 4u, 4u, 4u); }
               default: { return vec4u(8u, 8u, 8u, 8u); } }
}
fn rep(q: u32, n: u32) -> u32 {
  switch n { case 0u: { return 255u; } case 1u: { return q * 255u; } case 4u: { return q * 17u; } case 5u: { return (q << 3u) | (q >> 2u); }
             case 6u: { return (q << 2u) | (q >> 4u); } default: { return q; } }
}
fn native(v: u32, n: u32) -> u32 { if (n == 0u) { return 0u; } return v >> (8u - n); }
fn dith(px: vec2u) -> i32 {
  let row = select(u.rmw2.w, u.rmw2.z, (px.y & 3u) < 2u) >> (((px.y & 1u) * 16u) + (px.x & 3u) * 4u);
  let n = i32(row & 15u); return select(n, n - 16, n >= 8);
}
// 8-bit RGBA -> stored lattice of the format (dither first when enabled)
fn quantise(c8in: vec4u, psm: u32, px: vec2u) -> vec4u {
  let b = fmt_bits(psm); var c8 = c8in;
  if (has(F_DITHER) && psm != 3u) { let d = dith(px); c8 = vec4u(vec3u(clamp(vec3i(c8.rgb) + vec3i(d), vec3i(0), vec3i(255))), c8.a); }
  return vec4u(rep(native(c8.r, b.r), b.r), rep(native(c8.g, b.g), b.g), rep(native(c8.b, b.b), b.b), rep(native(c8.a, b.a), b.a));
}

// Fragment colour before blending (texture function, specular, fog, colour/alpha tests, depth range). Discards.
// Offline-compressed padded images: filter logical texels rather than the edge
// padding, so bilinear repeat samples the opposite image edge at a seam.
fn pack_texel(p:vec2i,size:vec2i,repeat:vec2<bool>,level:i32)->vec4f {
  let wrapped=((p%size)+size)%size;
  return textureLoad(tex,select(clamp(p,vec2i(0),size-vec2i(1)),wrapped,repeat),level);
}
fn pack_level(uv:vec2f,base:vec2u,repeat:vec2<bool>,level:u32,linear:bool)->vec4f {
  let size=vec2i(max(vec2u(1),base>>vec2u(level)));let p=uv*vec2f(size)-vec2f(0.5);
  if(!linear){return pack_texel(vec2i(floor(p+vec2f(0.5))),size,repeat,i32(level));}
  let lo=vec2i(floor(p));let f=fract(p);
  let a=mix(pack_texel(lo,size,repeat,i32(level)),pack_texel(lo+vec2i(1,0),size,repeat,i32(level)),f.x);
  let b=mix(pack_texel(lo+vec2i(0,1),size,repeat,i32(level)),pack_texel(lo+vec2i(1),size,repeat,i32(level)),f.x);
  return mix(a,b,f.y);
}
// A 2D picture cut out of a texture and drawn finer than the PSP draws it (ge_edges.cpp): its samples stay as far inside the cut as the
// PSP's own outermost pixels, so linear filtering brings in nothing from the letter next to it. piece = the cut, edge = how far inside
// (texels of the texture that is bound: half a texel of an HD texture is less than half of the original's), all 0 = nothing to keep.
fn inside_piece(uv: vec2f, piece: vec4f, edge: vec4f) -> vec2f {
  if (all(edge == vec4f(0.0))) { return uv; }
  var texels = vec2f(textureDimensions(tex, 0));
  if (row_padded_pack()) { texels = round(texels * u.rtrect.xy); }
  if (has(F_RTT)) { texels *= abs(u.rtrect.zw); }
  let first = piece.xy + edge.xy / texels; let last = piece.zw - edge.zw / texels; let middle = (piece.xy + piece.zw) * 0.5;
  return clamp(uv, min(first, middle), max(last, middle));
}
fn shade(i: VOut) -> vec4f {
  var uv = i.uvq.xy / i.uvq.z;
  if (has(F_THROUGH) && u.extra.y > 1u) { uv = inside_piece(uv, i.fspec, i.spec); }
  var t: vec4f;
  if (row_padded_pack()) {
    let logical=uv*abs(u.rtrect.zw);let base=vec2u(round(vec2f(textureDimensions(tex,0))*u.rtrect.xy));
    let dx=dpdx(logical)*vec2f(base);let dy=dpdy(logical)*vec2f(base);
    var lod=0.5*log2(max(max(dot(dx,dx),dot(dy,dy)),0.0000001));
    if(has(F_LOD_CONST)){lod=bitcast<f32>(u.extra.x);}else if(has(F_LOD_BIAS)){lod+=bitcast<f32>(u.extra.x);}
    let linear=select((row_extra()&0x10000000u)!=0u,(row_extra()&0x20000000u)!=0u,lod<=0.0);
    if((row_extra()&0x40000000u)==0u){lod=0.0;}
    lod=clamp(lod,0.0,f32(textureNumLevels(tex)-1u));let lower=u32(floor(lod));let upper=min(lower+1u,textureNumLevels(tex)-1u);
    t=mix(pack_level(logical,base,row_repeat(),lower,linear),pack_level(logical,base,row_repeat(),upper,linear),fract(lod));
  } else {
    if (has(F_RTT)) { let keep = row_repeat(); uv = u.rtrect.xy + select(clamp(uv, vec2f(0.0), vec2f(1.0)), uv, keep) * abs(u.rtrect.zw); }
    if (has(F_LOD_CONST)) { t = textureSampleLevel(tex, smp, uv, bitcast<f32>(u.extra.x)); }
    else if (has(F_LOD_BIAS)) { t = textureSampleBias(tex, smp, uv, bitcast<f32>(u.extra.x)); }
    else { t = textureSample(tex, smp, uv); }
  }
  // SHADOW: the projected character shadow (a sampled 64x64 4444 target) a little darker: alpha up, colour down by extra.w/256
  if (dbgw() > 0.5 && dbgw() < 1.5) { let ck = (u32(floor(i.pos.x / 8.0)) + u32(floor(i.pos.y / 8.0))) % 2u; t = vec4f(mix(t.rgb, select(vec3f(0.0, 1.0, 0.0), vec3f(1.0, 0.0, 1.0), ck == 0u), 0.55), t.a); }
  var c = select(i.color, i.fcolor, has(F_FLAT));
  let spec = select(i.spec, i.fspec, has(F_FLAT));
  if (has(F_CLEAR)) { return c; }
  if (has(F_TEXTURED)) {
    let rgba = has(F_TFUNC_RGBA);
    var r = c;
    switch tfn() {
      case 0u: { r = vec4f(c.rgb * t.rgb, select(c.a, c.a * t.a, rgba)); }
      case 1u: { r = vec4f(select(t.rgb, mix(c.rgb, t.rgb, t.a), rgba), c.a); }
      case 2u: { r = vec4f(mix(c.rgb, u.env.rgb, t.rgb), select(c.a, c.a * t.a, rgba)); }
      case 3u: { r = vec4f(t.rgb, select(c.a, t.a, rgba)); }
      default: { r = vec4f(c.rgb + t.rgb, select(c.a, c.a * t.a, rgba)); }
    }
    if ((row_extra() & 0x4000000u) != 0u) {   // KI style: hot core, half-strength 3-band posterise, thin bright rim on the alpha contour (additive draws only)
      let l = max(r.r, max(r.g, r.b));
      var rgb = mix(r.rgb, vec3f(1.0), smoothstep(0.7, 1.0, l) * 0.35);
      let lq = (floor(l * 3.0) + 0.5) / 3.0;
      rgb = rgb * mix(1.0, lq / max(l, 0.02), 0.4);
      let a = t.a; let w = fwidth(a) * 1.5 + 0.02;
      let rim = (1.0 - smoothstep(0.0, w, abs(a - 0.35))) * step(0.05, a);
      rgb = rgb + vec3f(0.5) * rim;
      r = vec4f(clamp(rgb, vec3f(0.0), vec3f(1.0)), r.a);
    }
    let sw = (row_extra() >> 8u) & 0xffffu;   // SHADOW (deep inky, almost solid): lo | hi << 8 (percent*255/100) of the sampled coverage
    if (sw != 0u) {
      let lo = f32(sw & 255u) / 255.0; let hi = f32((sw >> 8u) & 255u) / 255.0; let pb = (sw >> 8u) & 255u;
      if (pb == 249u) { r = vec4f(t.a, 0.0, 1.0 - t.a, 1.0); }   // PROBE 98%: coverage (red = silhouette, blue = empty)
      else if (pb >= 252u) { r = vec4f(clamp(uv.x, 0.0, 1.0), clamp(uv.y, 0.0, 1.0), select(0.0, 1.0, uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0), 1.0); }   // PROBE 99-100%: uv as colour (blue = outside 0..1)
      else if (pb >= 230u) { r = vec4f(clamp(uv.x, 0.0, 1.0), clamp(uv.y, 0.0, 1.0), 0.0, 1.0); }   // PROBE 90-97%: vertex-shader probe values as uv
      else { r = vec4f(r.rgb * 0.12, 0.92 * smoothstep(lo, hi, t.a)); }   // the silhouette's FINAL alpha follows a threshold curve; colour to 12%
    }
    if (has(F_COLOR_DOUBLE)) { r = vec4f(r.rgb * 2.0, r.a); }
    c = clamp(r, vec4f(0.0), vec4f(1.0));
  }
  if (has(F_SEP_SPECULAR)) { c = vec4f(clamp(c.rgb + spec.rgb, vec3f(0.0), vec3f(1.0)), c.a); }
  if (has(F_FOG)) { c = vec4f(mix(u.fog_color.rgb, c.rgb, i.fogz.x), c.a); }
  if (has(F_COLOR_TEST)) {
    let m = u.ctest.z; let px = q8(c.r) | (q8(c.g) << 8u) | (q8(c.b) << 16u);
    if (!cmp(row_cfunc(), px & m, u.ctest.y & m)) { discard; }
  }
  if (has(F_ALPHA_TEST)) {
    let m = u.atest.z;
    if (!cmp(row_afunc(), q8(c.a) & m, u.atest.y & m)) { discard; }
  }
  if (has(F_DEPTH_RANGE) && (i.fogz.y < u.misc.y || i.fogz.y > u.misc.z)) { discard; }
  return c;
}
fn psp_px(i: VOut) -> vec2u { return vec2u(floor(i.pos.xy / f32(max(u.extra.y, 1u)))); }

@fragment fn fs_main(i: VOut) -> @location(0) vec4f {
  var fp = 0.0;
  if (dbgw() > 1.5) { let uvd = i.uvq.xy / i.uvq.z; let sz = u.texinfo.xy * (dbgw() - 2.0); fp = max(length(dpdx(uvd * sz)), length(dpdy(uvd * sz))); }   // HD-LIVE density proof: HD texels per screen pixel
  var c = shade(i);
  if (dbgw() > 1.5) { let id = u32(u.env.w); return vec4f(clamp(fp / 16.0, 0.0, 1.0), f32(id & 255u) / 255.0, f32(id >> 8u) / 255.0, 1.0); }
  if (!has(F_CLEAR)) {
    if (has(F_PREMUL_SFIX)) { c = vec4f(c.rgb * u.fix.rgb, c.a); }
    if (has(F_PREMUL_2A)) { c = vec4f(c.rgb * (2.0 * c.a), c.a); }
    if (has(F_PREMUL_A)) { c = vec4f(c.rgb * c.a, c.a); }
    if (has(F_PREMUL_1MA)) { c = vec4f(c.rgb * (1.0 - c.a), c.a); }
    if (has(F_OUT_ALPHA_2A)) { c = vec4f(c.rgb, min(2.0 * c.a, 1.0)); }
    if (has(F_OUT_ZERO)) { c = vec4f(0.0, 0.0, 0.0, c.a); }
    if (has(F_OUT_ONE)) { c = vec4f(1.0, 1.0, 1.0, c.a); }
    if (has(F_OUT_INVERT)) { c = vec4f(vec3f(1.0) - c.rgb, c.a); }
    if (has(F_ALPHA_SET)) { c = vec4f(c.rgb, bitcast<f32>(u.extra.z)); }
  }
  if (has(F_QUANT)) { c = vec4f(quantise(vec4u(round(clamp(c, vec4f(0.0), vec4f(1.0)) * 255.0)), row_psm(), psp_px(i))) / 255.0; }
  return c;
}

// ---- read-modify-write: GE blending (all ops incl. ABS, all factors), logic ops and per-bit pixel masks on the stored bits ----
fn fsrc(f: u32, s: vec4f, d: vec4f) -> vec3f {
  switch f {
    case 0u: { return d.rgb; } case 1u: { return vec3f(1.0) - d.rgb; } case 2u: { return vec3f(s.a); } case 3u: { return vec3f(1.0 - s.a); }
    case 4u: { return vec3f(d.a); } case 5u: { return vec3f(1.0 - d.a); } case 6u: { return vec3f(2.0 * s.a); } case 7u: { return vec3f(max(1.0 - 2.0 * s.a, 0.0)); }
    case 8u: { return vec3f(2.0 * d.a); } case 9u: { return vec3f(max(1.0 - 2.0 * d.a, 0.0)); }
    default: { return vec3f(f32(u.rmw.y & 255u), f32((u.rmw.y >> 8u) & 255u), f32((u.rmw.y >> 16u) & 255u)) / 255.0; }
  }
}
fn fdst(f: u32, s: vec4f, d: vec4f) -> vec3f {
  switch f {
    case 0u: { return s.rgb; } case 1u: { return vec3f(1.0) - s.rgb; }
    case 10u: { return vec3f(f32(u.rmw.z & 255u), f32((u.rmw.z >> 8u) & 255u), f32((u.rmw.z >> 16u) & 255u)) / 255.0; }
    default: { return fsrc(f, s, d); }
  }
}
fn logic(op: u32, s: u32, d: u32) -> u32 {
  switch op {
    case 0u: { return 0u; } case 1u: { return s & d; } case 2u: { return s & ~d; } case 3u: { return s; } case 4u: { return ~s & d; }
    case 5u: { return d; } case 6u: { return s ^ d; } case 7u: { return s | d; } case 8u: { return ~(s | d); } case 9u: { return ~(s ^ d); }
    case 10u: { return ~d; } case 11u: { return s | ~d; } case 12u: { return ~s; } case 13u: { return ~s | d; } case 14u: { return ~(s & d); }
    default: { return 0xFFFFFFFFu; }
  }
}
@fragment fn fs_rmw(i: VOut) -> @location(0) vec4f {
  let s = shade(i);
  let psm = row_psm(); let b = fmt_bits(psm); let px = psp_px(i);
  let dst8 = vec4u(round(clamp(textureLoad(dsttex, vec2i(floor(i.pos.xy)), 0), vec4f(0.0), vec4f(1.0)) * 255.0));
  let dn = vec4u(native(dst8.r, b.r), native(dst8.g, b.g), native(dst8.b, b.b), native(dst8.a, b.a));   // stored bits
  let d = vec4f(f32(rep(dn.r, b.r)), f32(rep(dn.g, b.g)), f32(rep(dn.b, b.b)), f32(rep(dn.a, b.a))) / 255.0;
  var rgb = s.rgb;
  if (has(F_PREMUL_SFIX)) { rgb = rgb * u.fix.rgb; }
  if ((row_rmw() & RMW_BLEND) != 0u) {
    let sf = row_rmw() & 15u; let df = (row_rmw() >> 4u) & 15u; let op = (row_rmw() >> 8u) & 15u;
    let A = fsrc(sf, s, d); let B = fdst(df, s, d);
    switch op {
      case 0u: { rgb = s.rgb * A + d.rgb * B; } case 1u: { rgb = s.rgb * A - d.rgb * B; } case 2u: { rgb = d.rgb * B - s.rgb * A; }
      case 3u: { rgb = min(s.rgb, d.rgb); } case 4u: { rgb = max(s.rgb, d.rgb); } default: { rgb = abs(s.rgb - d.rgb); }
    }
  }
  if (has(F_CLEAR)) { rgb = s.rgb; }
  // alpha = stencil bits (stencil-op result) or the fragment alpha
  var a = s.a;
  let am = row_extra() & 0xffu; let av = bitcast<f32>(u.extra.z);
  if (am == AM_KEEP) { a = d.a; } else if (am == AM_ZERO) { a = 0.0; } else if (am == AM_SET) { a = av; }
  else if (am == AM_INVERT) { a = 1.0 - d.a; } else if (am == AM_INCR) { a = min(d.a + av, 1.0); } else if (am == AM_DECR) { a = max(d.a - av, 0.0); }
  // to the stored lattice (dither when enabled), then native bits
  let q = quantise(vec4u(round(clamp(vec4f(rgb, a), vec4f(0.0), vec4f(1.0)) * 255.0)), psm, px);
  var sn = vec4u(native(q.r, b.r), native(q.g, b.g), native(q.b, b.b), native(q.a, b.a));
  if ((row_rmw() & RMW_LOGIC) != 0u) {
    let lop = (row_rmw() >> 12u) & 15u;
    sn = vec4u(logic(lop, sn.r, dn.r), logic(lop, sn.g, dn.g), logic(lop, sn.b, dn.b), sn.a) & vec4u((1u << b.r) - 1u, (1u << b.g) - 1u, (1u << b.b) - 1u, 0xFFu);
  }
  // pixel masks: 1 = protected bit (effective masks are already limited to the stored top bits)
  let pm = vec4u(native(row_pmask_rgb() & 255u, b.r), native((row_pmask_rgb() >> 8u) & 255u, b.g), native((row_pmask_rgb() >> 16u) & 255u, b.b), native(row_pmask_a() & 255u, b.a));
  let r = (sn & ~pm) | (dn & pm);
  let o = vec4u(rep(r.r, b.r), rep(r.g, b.g), rep(r.b, b.b), select(rep(r.a, b.a), dst8.a, b.a == 0u));
  // AOT precompile: the channels the draw's write mask leaves alone (RMW_KEEP bits 20..23 = R G B A) get the destination's own
  // 8-bit value back, so the pipeline needs no write-mask state. Byte-identical to a fixed write mask (dst8 round-trips exactly).
  let keep = vec4<bool>((row_rmw() & 0x100000u) != 0u, (row_rmw() & 0x200000u) != 0u, (row_rmw() & 0x400000u) != 0u, (row_rmw() & 0x800000u) != 0u);
  return vec4f(select(o, dst8, keep)) / 255.0;
}

)WGSL";
// Display blit: target region -> presented picture (alpha forced opaque). Separate module: its bindings alias group 0.
inline constexpr const char* kGeBlitWgsl = R"WGSL(
struct BOut { @builtin(position) pos: vec4f, @location(0) uv: vec2f };
@group(0) @binding(0) var<uniform> rect: vec4f;          // uv origin, uv size in the source target
@group(0) @binding(1) var bsrc: texture_2d<f32>;
@group(0) @binding(2) var bsmp: sampler;
@vertex fn vs_blit(@builtin(vertex_index) k: u32) -> BOut {
  let p = vec2f(f32((k << 1u) & 2u), f32(k & 2u));
  var o: BOut; o.pos = vec4f(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0); o.uv = rect.xy + p * rect.zw; return o;
}
@fragment fn fs_blit(i: BOut) -> @location(0) vec4f { return vec4f(textureSample(bsrc, bsmp, i.uv).rgb, 1.0); }
// Light baked anti-aliasing: edge-aware blend of the 4 neighbours at internal resolution, strength from the local
// luma contrast (flat areas untouched, geometry edges softened by about half a pixel). Used for the PSP game's display blit.
fn luma(c: vec3f) -> f32 { return dot(c, vec3f(0.299, 0.587, 0.114)); }
@fragment fn fs_blit_aa(i: BOut) -> @location(0) vec4f {
  let d = vec2f(textureDimensions(bsrc)); let px = 1.0 / d;
  let c = textureSample(bsrc, bsmp, i.uv).rgb;
  let first = rect.xy + px * 0.5; let last = rect.xy + rect.zw - px * 0.5;   // the picture only: what lies beside it in the target is black and drew a dark line around it
  let n = textureSample(bsrc, bsmp, clamp(i.uv + vec2f(0.0, -px.y), first, last)).rgb; let s = textureSample(bsrc, bsmp, clamp(i.uv + vec2f(0.0, px.y), first, last)).rgb;
  let w = textureSample(bsrc, bsmp, clamp(i.uv + vec2f(-px.x, 0.0), first, last)).rgb; let e = textureSample(bsrc, bsmp, clamp(i.uv + vec2f(px.x, 0.0), first, last)).rgb;
  let lc = luma(c); let lmin = min(lc, min(min(luma(n), luma(s)), min(luma(w), luma(e)))); let lmax = max(lc, max(max(luma(n), luma(s)), max(luma(w), luma(e))));
  let contrast = lmax - lmin;
  if (contrast < 0.12) { return vec4f(c, 1.0); }
  let avg = (n + s + w + e) * 0.25;
  let k = clamp((contrast - 0.12) / 0.25, 0.0, 1.0) * 0.35;   // light: at most a third of the way to the neighbour average (keeps the ink crisp)
  return vec4f(mix(c, avg, k), 1.0);
}
)WGSL";
// Reinterpretation of guest VRAM that a live render target holds (GECORE-2): every texel of a texture whose bytes lie in a
// target is rebuilt from the target's STORED BITS (RGBA8 -> native pixel by truncation, exact because 16-bit targets store
// lattice values), then decoded like nge_tex_decode: CLUT index = ((v >> shift) & mask) | (start << 4), any CLUT format, or a
// direct 16/32-bit colour format. A target at internal scale s is consumed as 1x data: pixel (x, y) is the stored sample
// (s*x + s/2, s*y + s/2). Bytes outside the target come from the guest copy the decoder sent (stale by design, counted).
inline constexpr const char* kGeReinterpretWgsl = R"WGSL(
struct R {
  tgt: vec4u,      // fb address, stride (pixels), psm, scale
  tgt2: vec4u,     // logical w, h, out scale (0 = 1x: one texel per PSP pixel, centre sample; OUTLINE: N <= the target's scale, N x N texels per PSP pixel), 0
  tex: vec4u,      // address, bufw (texels), psm (0..7), swizzle
  tex2: vec4u,     // w, h, clut entries, clut psm
  cmode: vec4u,    // shift, mask, start, guest bytes present | ink width << 8
  ink: vec4f,      // STROKE: ink colour (darkest palette entry, darkened), computed by the renderer
  xtra: vec4u,     // PERF17: target pixel of texel (0, 0) (x, y) when cmode.w bit 17 is set
  clut: array<vec4u, 128>,   // 512 raw CLUT entries (16-bit entries zero-extended)
};
@group(0) @binding(0) var<uniform> r: R;
@group(0) @binding(1) var src: texture_2d<f32>;
@group(0) @binding(2) var<storage, read> guest: array<u32>;   // the texture level's guest bytes (fallback)
@group(0) @binding(3) var scene: texture_2d<f32>;   // STROKE: the scene target (object ID in alpha bits 0..6), tgt2.w = its scale (0 = stroke off)
@group(0) @binding(4) var idmm: texture_2d<f32>;    // PERF17: 16x16-block min (r) / max (g) of the object ID


override R_EXACT:bool=false;
override R_TARGET_PSM:u32=0u;fn row_r0()->u32{if(R_EXACT){return R_TARGET_PSM;}return r.tgt.z;}
override R_TARGET_SCALE:u32=0u;fn row_r1()->u32{if(R_EXACT){return R_TARGET_SCALE;}return r.tgt.w;}
override R_OUT_SCALE:u32=0u;fn row_r2()->u32{if(R_EXACT){return R_OUT_SCALE;}return r.tgt2.z;}
override R_SCENE_SCALE:u32=0u;fn row_r3()->u32{if(R_EXACT){return R_SCENE_SCALE;}return r.tgt2.w;}
override R_TEX_PSM:u32=0u;fn row_r4()->u32{if(R_EXACT){return R_TEX_PSM;}return r.tex.z;}
override R_SWIZZLE:u32=0u;fn row_r5()->u32{if(R_EXACT){return R_SWIZZLE;}return r.tex.w;}
override R_CLUT_COUNT:u32=0u;fn row_r6()->u32{if(R_EXACT){return R_CLUT_COUNT;}return r.tex2.z;}
override R_CLUT_PSM:u32=0u;fn row_r7()->u32{if(R_EXACT){return R_CLUT_PSM;}return r.tex2.w;}
override R_SHIFT:u32=0u;fn row_r8()->u32{if(R_EXACT){return R_SHIFT;}return r.cmode.x;}
override R_MASK:u32=0u;fn row_r9()->u32{if(R_EXACT){return R_MASK;}return r.cmode.y;}
override R_START:u32=0u;fn row_r10()->u32{if(R_EXACT){return R_START;}return r.cmode.z;}
override R_CMODE:u32=0u;fn row_r11()->u32{if(R_EXACT){return R_CMODE;}return r.cmode.w;}

@vertex fn vs_full(@builtin(vertex_index) k: u32) -> @builtin(position) vec4f {
  let p = vec2f(f32((k << 1u) & 2u), f32(k & 2u)); return vec4f(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);
}
fn tbytes(psm: u32) -> u32 { switch psm { case 3u, 7u: { return 4u; } case 4u: { return 0u; } case 5u: { return 1u; } default: { return 2u; } } }   // T4: half
var<private> sub: vec2u;   // OUTLINE: sub-pixel of the output pixel inside its texel (out scale > 1)
fn pix_word(x: u32, y: u32) -> u32 {
  let s = row_r1(); let o = select(vec2u(s / 2u), (sub * s + s / 2u) / max(row_r2(), 1u), row_r2() > 1u);   // centre of the sub-texel's internal pixels
  let c = vec4u(round(clamp(textureLoad(src, vec2i(i32(x * s + o.x), i32(y * s + o.y)), 0), vec4f(0.0), vec4f(1.0)) * 255.0));
  switch row_r0() {
    case 0u: { return (c.r >> 3u) | ((c.g >> 2u) << 5u) | ((c.b >> 3u) << 11u); }
    case 1u: { return (c.r >> 3u) | ((c.g >> 3u) << 5u) | ((c.b >> 3u) << 10u) | ((c.a >> 7u) << 15u); }
    case 2u: { return (c.r >> 4u) | ((c.g >> 4u) << 4u) | ((c.b >> 4u) << 8u) | ((c.a >> 4u) << 12u); }
    default: { return c.r | (c.g << 8u) | (c.b << 16u) | (c.a << 24u); }
  }
}
// one byte of guest VRAM at byte offset `off` from the texture base
fn byte_at(off: u32) -> u32 {
  let addr = r.tex.x + off;
  let tb = select(2u, 4u, row_r0() == 3u);
  if (addr >= r.tgt.x) {
    let o = addr - r.tgt.x; let p = o / tb;
    let x = p % r.tgt.y; let y = p / r.tgt.y;
    if (y < r.tgt2.y && x < r.tgt2.x) { return (pix_word(x, y) >> ((o % tb) * 8u)) & 255u; }
  }
  if (row_r11() == 0u) { return 0u; }
  return (guest[off >> 2u] >> ((off & 3u) * 8u)) & 255u;
}
fn ex5(v: u32) -> u32 { return (v << 3u) | (v >> 2u); }
fn ex6(v: u32) -> u32 { return (v << 2u) | (v >> 4u); }
fn color(fmt: u32, v: u32) -> vec4u {
  switch fmt {
    case 0u: { return vec4u(ex5(v & 31u), ex6((v >> 5u) & 63u), ex5((v >> 11u) & 31u), 255u); }
    case 1u: { return vec4u(ex5(v & 31u), ex5((v >> 5u) & 31u), ex5((v >> 10u) & 31u), select(0u, 255u, (v & 0x8000u) != 0u)); }
    case 2u: { return vec4u((v & 15u) * 17u, ((v >> 4u) & 15u) * 17u, ((v >> 8u) & 15u) * 17u, ((v >> 12u) & 15u) * 17u); }
    default: { return vec4u(v & 255u, (v >> 8u) & 255u, (v >> 16u) & 255u, v >> 24u); }
  }
}
fn decode_px(px: vec2u) -> vec4f {
  // PERF17: aligned 1:1 rebuild at the target's own scale: the stored sample is px + origin * scale (no address arithmetic); same bits as the general path below
  if ((row_r11() & 0x20000u) != 0u && px.x < (r.tgt2.x - r.xtra.x) * row_r2() && px.y < (r.tgt2.y - r.xtra.y) * row_r2()) {
    let c = vec4u(round(clamp(textureLoad(src, vec2i(px + r.xtra.xy * row_r1()), 0), vec4f(0.0), vec4f(1.0)) * 255.0));
    var w = 0u;
    switch row_r0() {
      case 0u: { w = (c.r >> 3u) | ((c.g >> 2u) << 5u) | ((c.b >> 3u) << 11u); }
      case 1u: { w = (c.r >> 3u) | ((c.g >> 3u) << 5u) | ((c.b >> 3u) << 10u) | ((c.a >> 7u) << 15u); }
      case 2u: { w = (c.r >> 4u) | ((c.g >> 4u) << 4u) | ((c.b >> 4u) << 8u) | ((c.a >> 4u) << 12u); }
      default: { w = c.r | (c.g << 8u) | (c.b << 16u) | (c.a << 24u); }
    }
    if (row_r4() <= 3u) { return vec4f(color(row_r4(), w)) / 255.0; }
    let i = ((w >> row_r8()) & row_r9()) | (row_r10() << 4u);
    if (i >= row_r6()) { return vec4f(0.0); }
    return vec4f(color(row_r7(), r.clut[i / 4u][i % 4u])) / 255.0;
  }
  let os = max(row_r2(), 1u); let u = px.x / os; let v = px.y / os; let psm = row_r4();
  sub = vec2u(px.x % os, px.y % os);
  // byte offset of the texel (T4: of its byte) in the level, linear or swizzled (16-byte x 8-row blocks, row-major)
  var bits: u32; var nb: u32;
  switch psm { case 3u, 7u: { bits = 32u; } case 4u: { bits = 4u; } case 5u: { bits = 8u; } default: { bits = 16u; } }
  let rowbytes = (r.tex.y * bits) / 8u; let xb = (u * bits) / 8u;
  var off = v * rowbytes + xb;
  if (row_r5() != 0u) { off = ((v / 8u) * (rowbytes / 16u) + xb / 16u) * 128u + (v % 8u) * 16u + (xb % 16u); }
  nb = max(bits / 8u, 1u);
  var w = 0u;
  // PERF (audit finding 7, exact): a 16/32-bit texel that lies whole inside one target pixel is that pixel's word; one textureLoad
  // instead of nb byte_at() loads of the same (x, y). Anything else (T4/T8, unaligned, outside the target) takes the byte loop.
  var fast = false;
  { let addr0 = r.tex.x + off; let tb = select(2u, 4u, row_r0() == 3u);
    if (addr0 >= r.tgt.x && nb == tb && ((addr0 - r.tgt.x) % tb) == 0u) {
      let p = (addr0 - r.tgt.x) / tb; let x = p % r.tgt.y; let y = p / r.tgt.y;
      if (y < r.tgt2.y && x < r.tgt2.x) { w = pix_word(x, y); fast = true; } } }
  if (!fast) { for (var k = 0u; k < nb; k++) { w = w | (byte_at(off + k) << (k * 8u)); } }
  if (bits == 4u) { w = (w >> ((u & 1u) * 4u)) & 15u; }
  var c: vec4u;
  if (psm <= 3u) { c = color(psm, w); }
  else {
    let i = ((w >> row_r8()) & row_r9()) | (row_r10() << 4u);
    if (i >= row_r6()) { c = vec4u(0u); }
    else { c = color(row_r7(), r.clut[i / 4u][i % 4u]); }
  }
  return vec4f(c) / 255.0;
}
// STROKE: object ID of a scene pixel (the game keeps it in the alpha channel's low 7 bits)
fn scene_id(p: vec2i) -> u32 {
  let d = textureDimensions(scene); let q = clamp(p, vec2i(0), vec2i(d) - vec2i(1));
  return u32(round(clamp(textureLoad(scene, q, 0).a, 0.0, 1.0) * 255.0)) & 0x7fu;
}
@fragment fn fs_reinterpret(@builtin(position) pos: vec4f) -> @location(0) vec4f {
  let px = vec2u(pos.xy);
  if (row_r3() == 0u) { return decode_px(px); }
  // STROKE: one clean anti-aliased line on the true object edge instead of the game's offset band. Edge = the ID differs from a neighbour
  // (4-neighbourhood at internal resolution); coverage from the 8-neighbourhood softens the line (baked AA). Ink colour = the darkest of the
  // game's own mask values around the pixel (full strength), no-ink = the mask value for an empty entry.
  let os = max(row_r2(), 1u); let ss = row_r3();   // output scale, scene scale
  let sp = vec2i(vec2u((px * ss) / os)); let id = scene_id(sp);
  let wd = max(i32((row_r11() >> 8u) & 15u), 1);   // ink width in internal pixels (settings psp_ink_width)
  // distance (Chebyshev, along the four axes + diagonals at 1) to the nearest pixel with another object ID, up to wd
  // PERF (RP5): most pixels are far from any edge: 8 taps on the ring at radius wd (axes + diagonals) and 4 at half radius decide "no ink"
  // before the exact search; a straight edge inside the disc crosses one of those rays.
  // PERF17: every ID inside the (2*wd+1)^2 box around the pixel is the same (coarse blocks covering the box hold one ID): the search below would find
  // no change either, so skip it (exact).
  { let dm = vec2i(textureDimensions(scene)) - vec2i(1); let b0 = clamp(sp - vec2i(wd), vec2i(0), dm) / 16; let b1 = clamp(sp + vec2i(wd), vec2i(0), dm) / 16;
    var mn = 255u; var mx = 0u;
    for (var by = b0.y; by <= b1.y; by++) { for (var bx = b0.x; bx <= b1.x; bx++) { let v = textureLoad(idmm, vec2i(bx, by), 0); mn = min(mn, u32(round(v.r * 255.0))); mx = max(mx, u32(round(v.g * 255.0))); } }
    if (mn == mx) { return empty_color(); } }
  if (wd > 1) {
    let h = max(wd / 2, 1);
    if (scene_id(sp + vec2i(wd, 0)) == id && scene_id(sp - vec2i(wd, 0)) == id && scene_id(sp + vec2i(0, wd)) == id && scene_id(sp - vec2i(0, wd)) == id &&
        scene_id(sp + vec2i(wd, wd)) == id && scene_id(sp - vec2i(wd, wd)) == id && scene_id(sp + vec2i(wd, -wd)) == id && scene_id(sp + vec2i(-wd, wd)) == id &&
        scene_id(sp + vec2i(h, 0)) == id && scene_id(sp - vec2i(h, 0)) == id && scene_id(sp + vec2i(0, h)) == id && scene_id(sp - vec2i(0, h)) == id) { return empty_color(); }
  }
  var dist = wd + 1;
  for (var k = 1; k <= wd; k++) {
    if (scene_id(sp + vec2i(k, 0)) != id || scene_id(sp - vec2i(k, 0)) != id || scene_id(sp + vec2i(0, k)) != id || scene_id(sp - vec2i(0, k)) != id) { dist = k; break; }
  }
  if (dist > wd && (scene_id(sp + vec2i(1, 1)) != id || scene_id(sp + vec2i(-1, -1)) != id || scene_id(sp + vec2i(1, -1)) != id || scene_id(sp + vec2i(-1, 1)) != id)) { dist = 1; }
  if (dist > wd) { return empty_color(); }
  let hard = select(0u, 1u, dist <= wd - select(1, 0, wd == 1));   // Partial coverage on the outermost ring supplies antialiasing.
  let cov = select(0.5, 1.0, hard > 0u);
  return mix(empty_color(), r.ink, cov);   // ink colour from the renderer (darkest palette entry, darkened)
}
// the composite's colour for an untouched mask texel (raw word 0 through the CLUT), i.e. "no ink"
fn empty_color() -> vec4f {
  let i = ((0u >> row_r8()) & row_r9()) | (row_r10() << 4u);
  if (i >= row_r6()) { return vec4f(0.0); }
  return vec4f(color(row_r7(), r.clut[i / 4u][i % 4u])) / 255.0;
}
)WGSL";

// PERF17: object-ID min/max pyramid (scene alpha bits 0..6): 4x4 blocks, then 4x4 of those.
inline constexpr const char* kGeIdMinMaxWgsl = R"WGSL(
@group(0) @binding(0) var src: texture_2d<f32>;
@vertex fn vs_full(@builtin(vertex_index) k: u32) -> @builtin(position) vec4f {
  let p = vec2f(f32((k << 1u) & 2u), f32(k & 2u)); return vec4f(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);
}
@fragment fn fs_mm1(@builtin(position) pos: vec4f) -> @location(0) vec4f {
  let dm = vec2i(textureDimensions(src)) - vec2i(1); let o = vec2i(pos.xy) * 4;
  var mn = 255u; var mx = 0u;
  for (var y = 0; y < 4; y++) { for (var x = 0; x < 4; x++) {
    let id = u32(round(clamp(textureLoad(src, min(o + vec2i(x, y), dm), 0).a, 0.0, 1.0) * 255.0)) & 0x7fu; mn = min(mn, id); mx = max(mx, id); } }
  return vec4f(f32(mn) / 255.0, f32(mx) / 255.0, 0.0, 1.0);
}
@fragment fn fs_mm2(@builtin(position) pos: vec4f) -> @location(0) vec4f {
  let dm = vec2i(textureDimensions(src)) - vec2i(1); let o = vec2i(pos.xy) * 4;
  var mn = 255u; var mx = 0u;
  for (var y = 0; y < 4; y++) { for (var x = 0; x < 4; x++) {
    let v = textureLoad(src, min(o + vec2i(x, y), dm), 0); mn = min(mn, u32(round(v.r * 255.0))); mx = max(mx, u32(round(v.g * 255.0))); } }
  return vec4f(f32(mn) / 255.0, f32(mx) / 255.0, 0.0, 1.0);
}
)WGSL";

// Stencil sync (GECORE-2): rebuild the WebGPU stencil buffer from the target's alpha channel (the PSP stencil bits) before a
// draw that tests stencil after alpha was written by draws that do not update the stencil buffer. One clear pass and one pass
// per stencil bit: REPLACE 0xFF with write mask (1 << bit), fragments whose bit is 0 discarded.
// AOT precompile: the bit and the target format are UNIFORMS (they were override constants: one pipeline per bit and format,
// created at first use). One pipeline, built at boot; the write mask of the bit is set per draw.
inline constexpr const char* kGeStencilSyncWgsl = R"WGSL(
struct SyncP { bit: u32, psm: u32, pad0: u32, pad1: u32 };   // bit 8 = clear pass
@group(0) @binding(0) var col: texture_2d<f32>;
@group(1) @binding(0) var<uniform> sp: SyncP;

override SYNC_EXACT:bool=false;override SYNC_BIT:u32=0u;override SYNC_PSM:u32=0u;
fn row_sync_bit()->u32{if(SYNC_EXACT){return SYNC_BIT;}return sp.bit;}
fn row_sync_psm()->u32{if(SYNC_EXACT){return SYNC_PSM;}return sp.psm;}

@vertex fn vs_full(@builtin(vertex_index) k: u32) -> @builtin(position) vec4f {
  let p = vec2f(f32((k << 1u) & 2u), f32(k & 2u)); return vec4f(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);
}
@fragment fn fs_sync(@builtin(position) pos: vec4f) {
  if (row_sync_bit() >= 8u) { return; }
  let a = u32(round(clamp(textureLoad(col, vec2i(floor(pos.xy)), 0).a, 0.0, 1.0) * 255.0));
  var v = a;
  if (row_sync_psm() == 1u) { v = a >> 7u; } else if (row_sync_psm() == 2u) { v = a >> 4u; } else if (row_sync_psm() == 0u) { v = 0u; }
  if (((v >> row_sync_bit()) & 1u) == 0u) { discard; }
}
)WGSL";
// Copy between two targets with different internal scales (nearest; logical pixels map 1:1).
inline constexpr const char* kGeScaleBlitWgsl = R"WGSL(
struct B { o: vec4u, r: vec4f };   // src origin xy, dst origin zw (scaled pixels); r.x = src scale / dst scale
@group(0) @binding(0) var<uniform> b: B;
@group(0) @binding(1) var bsrc: texture_2d<f32>;
@vertex fn vs_full(@builtin(vertex_index) k: u32) -> @builtin(position) vec4f {
  let p = vec2f(f32((k << 1u) & 2u), f32(k & 2u)); return vec4f(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);
}
@fragment fn fs_sblit(@builtin(position) pos: vec4f) -> @location(0) vec4f {
  let d = floor(pos.xy) - vec2f(b.o.zw);
  if (b.r.z > 0.5) {   // a picture made smaller: what lies in the middle of each new pixel (between four of the old ones at an even scale)
    let p = vec2f(b.o.xy) + (d + 0.5) * b.r.x - 0.5; let i = vec2i(floor(p)); let f = p - floor(p);
    let top = mix(textureLoad(bsrc, i, 0), textureLoad(bsrc, i + vec2i(1, 0), 0), f.x);
    return mix(top, mix(textureLoad(bsrc, i + vec2i(0, 1), 0), textureLoad(bsrc, i + vec2i(1, 1), 0), f.x), f.y);
  }
  let s = vec2i(vec2f(b.o.xy) + floor(d * b.r.x));
  return textureLoad(bsrc, s, 0);
}
)WGSL";
}  // namespace nimbus::gecore

// 2.0 GS P6 (RR2 grandstand / TIME'S UP on the RP5: ~2,100 alpha passes a frame): one pass for a blended draw whose alpha is a stencil-op
// value. The colour blends by the fragment alpha (src1); the target's alpha receives the stencil value (c.a = extra.z) through the AlphaMode
// blend. Module = kGeDualEnable + kGeWgsl + kGeDualWgsl, built only on devices with dual-source blending.
inline constexpr const char* kGeDualEnable = "enable dual_source_blending;\n";
inline constexpr const char* kGeDualWgsl = R"WGSL(
struct DsOut { @location(0) @blend_src(0) c: vec4f, @location(0) @blend_src(1) a: vec4f };
@fragment fn fs_main_ds(i: VOut) -> DsOut {
  var c = shade(i);
  if (has(F_PREMUL_SFIX)) { c = vec4f(c.rgb * u.fix.rgb, c.a); }
  if (has(F_PREMUL_2A)) { c = vec4f(c.rgb * (2.0 * c.a), c.a); }
  if (has(F_PREMUL_A)) { c = vec4f(c.rgb * c.a, c.a); }
  if (has(F_PREMUL_1MA)) { c = vec4f(c.rgb * (1.0 - c.a), c.a); }
  if (has(F_OUT_ZERO)) { c = vec4f(0.0, 0.0, 0.0, c.a); }
  if (has(F_OUT_ONE)) { c = vec4f(1.0, 1.0, 1.0, c.a); }
  if (has(F_OUT_INVERT)) { c = vec4f(vec3f(1.0) - c.rgb, c.a); }
  let sa = c.a;
  c = vec4f(c.rgb, bitcast<f32>(u.extra.z));
  if (has(F_QUANT)) { c = vec4f(quantise(vec4u(round(clamp(c, vec4f(0.0), vec4f(1.0)) * 255.0)), row_psm(), psp_px(i))) / 255.0; }
  return DsOut(c, vec4f(0.0, 0.0, 0.0, sa));
}
)WGSL";
