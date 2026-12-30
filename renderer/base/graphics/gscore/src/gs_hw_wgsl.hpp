// Copyright (c) 2026 The Nimbus Project. All rights reserved.
#pragma once
// gscore HW path shaders (WGSL). One module: the draw uber shader (vs_main, fs_main fixed-function output, fs_rmw read-modify-write
// against a snapshot of the target), the present pass (fs_present_tgt from a target, fs_present_lm from local memory), the depth load
// pass (fs_load_depth) and the local-memory compute kernels (target load / resolve, texture decode, CLUT load).
// All GS arithmetic is integer and follows gs_soft.cpp (the oracle) term by term; see the "GS step 3" notes in.
namespace nimbus::gscore {

inline constexpr const char* kGsWgslCommon = R"WGSL(
// ---------------------------------------------------------------- local memory (4 MB) + page tables
// pt layout (u32 offsets): ct32 0, z32 2048, ct16 4096, ct16s 8192, z16 12288, z16s 16384, t8 20480, t4 28672 (nibble addresses)
fn st_of(psm: u32) -> u32 {   // storage class: 0 CT32, 1 Z32, 2 CT16, 3 CT16S, 4 Z16, 5 Z16S, 6 T8, 7 T4
  switch psm {
    case 0x00u, 0x01u, 0x1Bu, 0x24u, 0x2Cu: { return 0u; }
    case 0x30u, 0x31u: { return 1u; }
    case 0x02u: { return 2u; }
    case 0x0Au: { return 3u; }
    case 0x32u: { return 4u; }
    case 0x3Au: { return 5u; }
    case 0x13u: { return 6u; }
    case 0x14u: { return 7u; }
    default: { return 0u; }
  }
}
fn st_pw(s: u32) -> u32 { return select(64u, 128u, s >= 6u); }
fn st_ph(s: u32) -> u32 { if (s <= 1u) { return 32u; } if (s == 7u) { return 128u; } return 64u; }
fn st_tbl(s: u32) -> u32 { switch s { case 0u: { return 0u; } case 1u: { return 2048u; } case 2u: { return 4096u; } case 3u: { return 8192u; }
  case 4u: { return 12288u; } case 5u: { return 16384u; } case 6u: { return 20480u; } default: { return 28672u; } } }
// byte address (nibble address for T4) of pixel (x, y): gs_swizzle.hpp gs_address()
fn gs_addr(s: u32, bp: u32, bw: u32, x: u32, y: u32) -> u32 {
  let pw = st_pw(s); let ph = st_ph(s);
  let ppr = (bw * 64u) / pw;
  let page = x / pw + (y / ph) * ppr;
  let px = x % pw; let py = y % ph;
  let base = bp * 256u + page * 8192u;
  let off = PT[st_tbl(s) + py * pw + px];
  if (s == 7u) { return (base * 2u + off) & 0x7FFFFFu; }
  return (base + off) & 0x3FFFFFu;
}
)WGSL"
R"WGSL(
fn expand16(v: u32, ta0: u32, ta1: u32, aem: u32) -> vec4<u32> {
  var a = ta0;
  if ((v & 0x8000u) != 0u) { a = ta1; } else if (aem != 0u && (v & 0x7FFFu) == 0u) { a = 0u; }
  return vec4<u32>((v & 31u) << 3u, ((v >> 5u) & 31u) << 3u, ((v >> 10u) & 31u) << 3u, a);
}
fn unpack4(v: u32) -> vec4<u32> { return vec4<u32>(v & 255u, (v >> 8u) & 255u, (v >> 16u) & 255u, v >> 24u); }
fn pack4(c: vec4<u32>) -> u32 { return (c.x & 255u) | ((c.y & 255u) << 8u) | ((c.z & 255u) << 16u) | ((c.w & 255u) << 24u); }
)WGSL";

// ---------------------------------------------------------------- render module (draws + present + depth load)
// kGsWgslRender is the draw shader text of 2.0, kept byte for byte: the games that opt into no 2.1 shader behaviour (gs_precompile.hpp
// kGameGs21: Infinite World, Super DBZ) build their modules from it, so their pipelines, pictures and GPU time are 2.0's on every device.
// Never edit it for a new game: add to kGsWgslRender21.
inline constexpr const char* kGsWgslRender = R"WGSL(
struct Draw {
  f0: vec4<u32>,   // x flags (1 tme, 2 fst, 4 fge, 8 iip, 16 linear, 32 rmw-date, 64 alpha-only pass, 128 fba, 256 colclamp, 512 abe(rmw), 1024 pabe)
                   // y tfx | tcc<<4 | texmode<<8 | tfmt<<12 ; z ta0 | ta1<<8 | aem<<16 ; w tex w | h<<16
  f1: vec4<u32>,   // x wms | wmt<<2 ; y minu | maxu<<16 ; z minv | maxv<<16 ; w palette slot | csa<<16 | cpsm16<<24 | t8<<25
  f2: vec4<u32>,   // x ate | atst<<1 | aref<<4 ; y pass (0 alpha-pass set, 1 alpha-fail set, 2 all) ; z datm ; w fogcol
  f3: vec4<u32>,   // x a | b<<2 | c<<4 | d<<6 | fix<<8 ; y bits 0-7 ff alpha factor kind (0 none, 1 As), bits 8-11 rmw keep mask (R G B A) ; z fbmsk ; w target fmt (0 ct32, 1 ct24, 2 ct16)
  f4: vec4<f32>,   // x scale, y 2/target width (GPU px), z 2/target height, w sampled-target scale
  f5: vec4<f32>,   // x depth scale (1/2^24 or 1/2^32), y zmax, zw unused
}
@group(0) @binding(0) var<uniform> D: Draw;
@group(0) @binding(1) var<storage, read> PAL: array<u32>;
@group(2) @binding(0) var<storage, read> PT: array<u32>;   // (declared for the shared helpers; unused by the draw entry points)
@group(1) @binding(0) var TEXU: texture_2d<u32>;
@group(1) @binding(1) var TEXF: texture_2d<f32>;
@group(1) @binding(2) var SMP: sampler;
@group(1) @binding(3) var DST: texture_2d<f32>;

// AOT precompile (plan step 4): the shader VARIANTS. SMASK = the fields folded into this pipeline's shader (same bit positions as SPEC),
// SPEC = their values; 0 / 0 = the generic variant (everything from the uniforms, both gates compiled in). The fixed list of variants
// and the rule that picks one per pass are in gscore/gs_boot.hpp (variant_def / variant_of); every variant is built at boot.
//   bit 0 tme (f0.x bit 0), bits 8-11 texmode, bit 16 alpha-test gate, bit 17 MSB gate (folded off -> no discard compiled: early Z / HSR
//   stay on), bit 25 the lean float path (see gs_hw.cpp). A gate that is not folded is compiled in and driven by the uniforms.
override SPEC: u32 = 0u;
override SMASK: u32 = 0u;
// 2.0 2026-11-11: the EXACT variants (gs_boot.hpp kExact) fold the rest of the shape word as 1.9's specialised shaders did:
// bits 18-19 tfx, 20 tcc, 21-22 target fmt, 23 xff (flag bit 11), 24 alpha-only pass (flag bit 6).
fn flags() -> u32 {
  var f = (D.f0.x & ~(SMASK & 31u)) | (SPEC & SMASK & 31u);
  if ((SMASK & 0x1000000u) != 0u) { f = (f & ~64u) | (((SPEC >> 24u) & 1u) << 6u); }
  if ((SMASK & 0x800000u) != 0u) { f = (f & ~2048u) | (((SPEC >> 23u) & 1u) << 11u); }
  return f;
}
fn tfx_mode() -> u32 { if ((SMASK & 0xC0000u) == 0xC0000u) { return (SPEC >> 18u) & 3u; } return D.f0.y & 15u; }
fn tcc_on() -> bool { if ((SMASK & 0x100000u) != 0u) { return ((SPEC >> 20u) & 1u) != 0u; } return ((D.f0.y >> 4u) & 1u) != 0u; }
fn tfmt() -> u32 { if ((SMASK & 0x600000u) == 0x600000u) { return (SPEC >> 21u) & 3u; } return D.f3.w; }
fn agate_on() -> bool { return (SMASK & 0x10000u) == 0u || (SPEC & 0x10000u) != 0u; }
fn mgate_on() -> bool { return (SMASK & 0x20000u) == 0u || (SPEC & 0x20000u) != 0u; }
fn texmode() -> u32 { if ((SMASK & 0xF00u) == 0xF00u) { return (SPEC >> 8u) & 15u; } return (D.f0.y >> 8u) & 15u; }
fn lean_on() -> bool { return (SMASK & SPEC & 0x2000000u) != 0u; }   // 2026-11-08: lean float path (see gs_hw.cpp)

struct VIn {
  @location(0) pos: vec4<f32>,    // GS x, y (pixels, XYOFFSET removed), depth (0..1), kind (0 triangle, 1 sprite, 2 pixel quad)
  @location(1) stqf: vec4<f32>,   // s, t, q, fog
  @location(2) col: u32,          // vertex RGBA
  @location(3) fcol: u32,         // flat RGBA (the kick vertex)
  @location(4) sp0: vec4<f32>,    // sprite x0, y0, x1, y1 in 1/16 pixel
  @location(5) sp1: vec4<f32>,    // sprite s0, t0, s1, t1 (pixel quad: s, t)
  @location(6) sp2: vec4<f32>,    // sprite q0, q1, fog, kind
}
struct VOut {
  @builtin(position) pos: vec4<f32>,
  @location(0) @interpolate(linear) stqf: vec4<f32>,
  @location(1) @interpolate(linear) col: vec4<f32>,
  @location(2) @interpolate(flat) fcol: u32,
  @location(3) @interpolate(flat) sp0: vec4<f32>,
  @location(4) @interpolate(flat) sp1: vec4<f32>,
  @location(5) @interpolate(flat) sp2: vec4<f32>,
}
@vertex fn vs_main(v: VIn) -> VOut {
  var o: VOut;
  let s = D.f4.x;
  let gx = (v.pos.x + 0.5) * s; let gy = (v.pos.y + 0.5) * s;
  o.pos = vec4<f32>(gx * D.f4.y - 1.0, 1.0 - gy * D.f4.z, v.pos.z, 1.0);
  o.stqf = v.stqf;
  o.col = vec4<f32>(unpack4(v.col));
  o.fcol = v.fcol; o.sp0 = v.sp0; o.sp1 = v.sp1; o.sp2 = vec4<f32>(v.sp2.xyz, v.pos.w);
  return o;
}

fn wrapc(c: i32, size: u32, mode: u32, mn: u32, mx: u32) -> u32 {
  switch mode {
    case 0u: { return bitcast<u32>(c) & (size - 1u); }
    case 1u: { return u32(clamp(c, 0, i32(size) - 1)); }
    case 2u: { return u32(clamp(c, i32(mn), i32(mx))); }
    default: { return (bitcast<u32>(c) & mn) | mx; }
  }
}
fn clut_hw(k: u32) -> u32 { let w = PAL[(D.f1.w & 0xFFFFu) * 256u + ((k & 511u) >> 1u)]; return (w >> ((k & 1u) * 16u)) & 0xFFFFu; }
fn clut_entry(i: u32) -> vec4<u32> {
  let csa = (D.f1.w >> 16u) & 31u; let t8 = (D.f1.w >> 25u) & 1u;
  if (((D.f1.w >> 24u) & 1u) == 0u) {
    let slot = (select(csa & 15u, 0u, t8 != 0u) * 16u + i) & 255u;
    return unpack4(clut_hw(slot) | (clut_hw(256u + slot) << 16u));
  }
  return expand16(clut_hw((csa * 16u + i) & 511u), D.f0.z & 255u, (D.f0.z >> 8u) & 255u, (D.f0.z >> 16u) & 1u);
}
// texel (x, y) after CLAMP: raw GS RGBA (0x80 = 1.0)
fn texel(xi: i32, yi: i32) -> vec4<u32> {
  let w = D.f0.w & 0xFFFFu; let h = D.f0.w >> 16u;
  let x = wrapc(xi, w, D.f1.x & 3u, D.f1.y & 0xFFFFu, D.f1.y >> 16u) & 2047u;
  let y = wrapc(yi, h, (D.f1.x >> 2u) & 3u, D.f1.z & 0xFFFFu, D.f1.z >> 16u) & 2047u;
  let tm = texmode();
  if (tm == 0u) { return textureLoad(TEXU, vec2<u32>(x, y), 0); }
  if (tm == 1u) { return clut_entry(textureLoad(TEXU, vec2<u32>(x, y), 0).x); }
  // 2: a render target sampled in place (unorm RGBA8 holding the stored bytes); f4.w = that target's scale
  let ts = D.f4.w;
  let c = vec4<u32>(round(textureLoad(TEXF, vec2<u32>(u32(f32(x) * ts), u32(f32(y) * ts)), 0) * 255.0));
  let tfmt = (D.f0.y >> 12u) & 3u;
  let ta0 = D.f0.z & 255u; let ta1 = (D.f0.z >> 8u) & 255u; let aem = (D.f0.z >> 16u) & 1u;
  if (tfmt == 1u) { return vec4<u32>(c.xyz, select(ta0, 0u, aem != 0u && (c.x | c.y | c.z) == 0u)); }
  if (tfmt == 2u) {
    var a = select(ta0, ta1, c.w >= 128u);
    if (c.w < 128u && aem != 0u && (c.x | c.y | c.z) == 0u) { a = 0u; }
    return vec4<u32>(c.xyz, a);
  }
  return c;
}
fn hd_tint(c: vec4<f32>) -> vec4<f32> {
  if ((flags() & 131072u) == 0u) { return c; }
  let p = unpack2x16float(D.f1.x); let q = unpack2x16float(D.f1.y); let r = unpack2x16float(D.f1.z); let s = unpack2x16float(D.f1.w);
  return clamp(c * vec4<f32>(p.x, p.y, q.x, s.x) + vec4<f32>(q.y, r.x, r.y, s.y), vec4<f32>(0.0), vec4<f32>(1.0));
}
fn sample_tex(u: f32, v: f32) -> vec4<u32> {
  let fl = flags();
  if (texmode() == 3u) {   // HD replacement / live AI: normalised, filtered, alpha in the original's range
    let w = f32(D.f0.w & 0xFFFFu); let h = f32(D.f0.w >> 16u);
    let c = hd_tint(textureSampleLevel(TEXF, SMP, vec2<f32>(u / w, v / h), 0.0));
    return vec4<u32>(round(clamp(c, vec4<f32>(0.0), vec4<f32>(1.0)) * 255.0));
  }
  // TEXEL_EPS: triangle STQ/UV come from f32 interpolation, which lands just below an exact integer texel coordinate where the GS
  // (fixed point) and the soft oracle (double) land on it; a nudge far below the GS's 1/16-texel precision keeps those boundaries.
  let eps = 1.0 / 1024.0;
  if ((fl & 16384u) != 0u) {   // GS run 4: CT32 render target, bilinear, scale > 1, not exact: the sampler's own filter at the internal resolution
    let dim = vec2<f32>(textureDimensions(TEXF)); let ts = D.f4.w;
    let c = textureSampleLevel(TEXF, SMP, vec2<f32>(u * ts, v * ts) / dim, 0.0);
    return vec4<u32>(round(clamp(c, vec4<f32>(0.0), vec4<f32>(1.0)) * 255.0));
  }
  if ((fl & 16u) == 0u) { return texel(i32(floor(u + eps)), i32(floor(v + eps))); }
  let uu = u - 0.5 + eps; let vv = v - 0.5 + eps;
  let x0 = i32(floor(uu)); let y0 = i32(floor(vv));
  let fu = i32((uu - f32(x0)) * 16.0); let fv = i32((vv - f32(y0)) * 16.0);
  let a = vec4<i32>(texel(x0, y0)); let b = vec4<i32>(texel(x0 + 1, y0));
  let c = vec4<i32>(texel(x0, y0 + 1)); let d = vec4<i32>(texel(x0 + 1, y0 + 1));
  let top = a * (16 - fu) + b * fu; let bot = c * (16 - fu) + d * fu;
  return vec4<u32>((top * (16 - fv) + bot * fv) >> vec4<u32>(8u));
}
// Sprites with UV (FST) at scale 1: the texel coordinate is rational ((s0 + (s1-s0) * num/dx)); computed here in integers so it lands
// exactly where the GS (fixed point) and the soft oracle (double) land. Returns (floor(16u + 1/64), floor(16u - 8 + 1/64)):
// the nearest texel is .x >> 4, the bilinear base/weight are .y >> 4 / .y & 15 (gs_soft.cpp sample() with kTexelEps).
fn sprite_axis(p: f32, c0: f32, c1: f32, s0: f32, s1: f32) -> vec2<i32> {
  var num = i32(p) * 16 - i32(c0); var dx = i32(c1) - i32(c0);
  let A0 = i32(round(s0 * 16.0));
  if (dx == 0) { return vec2<i32>(A0, A0 - 8); }
  if (dx < 0) { num = -num; dx = -dx; }
  let S = i32(round((s1 - s0) * 16.0));
  let P = S * num; var q = P / dx; var r = P - q * dx;
  if (r < 0) { q = q - 1; r = r + dx; }
  let A = A0 + q; let bump = select(0, 1, 64 * r >= 63 * dx);
  return vec2<i32>(A + bump, A - 8 + bump);
}
fn sample_fixed(ax: vec2<i32>, ay: vec2<i32>) -> vec4<u32> {
  if ((flags() & 16u) == 0u) { return texel(ax.x >> 4u, ay.x >> 4u); }
  let x0 = ax.y >> 4u; let y0 = ay.y >> 4u; let fu = ax.y & 15; let fv = ay.y & 15;
  let a = vec4<i32>(texel(x0, y0)); let b = vec4<i32>(texel(x0 + 1, y0));
  let c = vec4<i32>(texel(x0, y0 + 1)); let d = vec4<i32>(texel(x0 + 1, y0 + 1));
  let top = a * (16 - fu) + b * fu; let bot = c * (16 - fu) + d * fu;
  return vec4<u32>((top * (16 - fv) + bot * fv) >> vec4<u32>(8u));
}
fn tfx(f: vec4<i32>, t: vec4<i32>) -> vec4<u32> {
  let mode = tfx_mode(); let tcc = tcc_on();
  var o: vec4<i32>;
  switch mode {
    case 0u: { o = vec4<i32>((t.xyz * f.xyz) >> vec3<u32>(7u), select(f.w, (t.w * f.w) >> 7u, tcc)); }
    case 1u: { o = vec4<i32>(t.xyz, select(f.w, t.w, tcc)); }
    case 2u: { o = vec4<i32>(((t.xyz * f.xyz) >> vec3<u32>(7u)) + vec3<i32>(f.w), select(f.w, t.w + f.w, tcc)); }
    default: { o = vec4<i32>(((t.xyz * f.xyz) >> vec3<u32>(7u)) + vec3<i32>(f.w), select(f.w, t.w, tcc)); }
  }
  return vec4<u32>(clamp(o, vec4<i32>(0), vec4<i32>(255)));
}

// GS pixel colour of a fragment (texture function + fog), as gs_soft.cpp shade(); also returns the GS pixel position.
fn shade_frag(i: VOut) -> vec4<u32> {
  let fl = flags();
  let kind = u32(i.sp2.w + 0.5);
  let gp = i.pos.xy / D.f4.x - vec2<f32>(0.5);
  var vcol: vec4<i32>; var s: f32; var t: f32; var q: f32; var fog: f32;
  if (kind == 1u || kind == 3u) {   // sprite: gs_soft.cpp sprite() interpolation from the two corners
    let dx = i.sp0.z - i.sp0.x; let dy = i.sp0.w - i.sp0.y;
    var fxr = 0.0; var fyr = 0.0;
    if (dx != 0.0) { fxr = (gp.x * 16.0 - i.sp0.x) / dx; }
    if (dy != 0.0) { fyr = (gp.y * 16.0 - i.sp0.y) / dy; }
    s = i.sp1.x + (i.sp1.z - i.sp1.x) * fxr; t = i.sp1.y + (i.sp1.w - i.sp1.y) * fyr; q = i.sp2.x + (i.sp2.y - i.sp2.x) * fxr;
    fog = i.sp2.z; vcol = vec4<i32>(unpack4(i.fcol));
  } else if (kind == 4u) {   // GS run 5: pre-divided sprite (texel coordinates interpolated by the rasteriser; default mode only)
    s = i.stqf.x; t = i.stqf.y; q = 1.0; fog = i.sp2.z; vcol = vec4<i32>(unpack4(i.fcol));
  } else if (kind == 2u) {   // pixel quad (points, line pixels): everything flat
    s = i.sp1.x; t = i.sp1.y; q = i.sp2.x; fog = i.sp2.z; vcol = vec4<i32>(unpack4(i.fcol));
  } else {
    s = i.stqf.x; t = i.stqf.y; q = i.stqf.z; fog = i.stqf.w;
    if ((fl & 8u) != 0u) { vcol = clamp(vec4<i32>(floor(i.col + vec4<f32>(1.0 / 4096.0))), vec4<i32>(0), vec4<i32>(255)); }
    else { vcol = vec4<i32>(unpack4(i.fcol)); }
  }
  var c = vec4<u32>(vcol);
  if (kind == 3u && (fl & 1u) != 0u && texmode() != 3u) {   // exact UV sprite (scale 1, FST, 1/16-texel corner UVs)
    c = tfx(vcol, vec4<i32>(sample_fixed(sprite_axis(gp.x, i.sp0.x, i.sp0.z, i.sp1.x, i.sp1.z), sprite_axis(gp.y, i.sp0.y, i.sp0.w, i.sp1.y, i.sp1.w))));
  } else if ((fl & 1u) != 0u) {
    var u: f32; var v: f32;
    if ((fl & 2u) != 0u || kind == 4u) { u = s; v = t; }
    else { let qq = select(q, 1.0, q == 0.0); u = s / qq * f32(D.f0.w & 0xFFFFu); v = t / qq * f32(D.f0.w >> 16u); }
    c = tfx(vcol, vec4<i32>(sample_tex(u, v)));
  }
  if ((fl & 4u) != 0u) {
    let f = clamp(i32(fog + 1.0 / 4096.0), 0, 255);
    let fc = vec3<i32>(vec3<u32>(D.f2.w & 255u, (D.f2.w >> 8u) & 255u, (D.f2.w >> 16u) & 255u));
    c = vec4<u32>(vec3<u32>((f * vec3<i32>(c.xyz) + (255 - f) * fc) >> vec3<u32>(8u)), c.w);
  }
  return c;
}
fn alpha_pass(a: u32) -> bool {
  if ((D.f2.x & 1u) == 0u) { return true; }
  let r = (D.f2.x >> 4u) & 255u;
  switch (D.f2.x >> 1u) & 7u {
    case 0u: { return false; } case 1u: { return true; } case 2u: { return a < r; } case 3u: { return a <= r; }
    case 4u: { return a == r; } case 5u: { return a >= r; } case 6u: { return a > r; } default: { return a != r; }
  }
}
// alpha-test split: pass 0 draws the passing fragments, pass 1 the failing ones (the pipeline carries the AFAIL write masks), 2 all
fn alpha_gate(a: u32) {
  if (!agate_on()) { return; }
  let p = D.f2.y; if (p == 2u) { return; }
  let ok = alpha_pass(a);
  if ((p == 0u && !ok) || (p == 1u && ok)) { discard; }
}
fn quant(c: vec4<u32>) -> vec4<u32> {   // target storage: CT16 keeps 5 bits per channel + the alpha bit
  if (tfmt() == 2u) { return vec4<u32>(c.xyz & vec3<u32>(0xF8u), select(0u, 0x80u, c.w >= 0x80u)); }
  return c;
}

// GS run 4: exact fixed-function blend forms (no Cd inside (A-B)*C): the shader computes S = ((A-B)*C>>7) [+ Cs] in integers; the blend unit
// adds Cd (S >= 0, One/One Add) or subtracts |S| (S <= 0, One/One ReverseSubtract) and saturates exactly as COLCLAMP; without Cd (D != Cd)
// the whole GS result is computed here (COLCLAMP/wrap, PABE) and written unblended.
fn xff_color(c: vec4<u32>) -> vec3<u32> {
  let fl = flags();
  let ab = D.f3.x;
  let sa = ab & 3u; let sb = (ab >> 2u) & 3u; let sc = (ab >> 4u) & 3u; let sd = (ab >> 6u) & 3u;
  let cs = vec3<i32>(c.xyz);
  let A = select(vec3<i32>(0), cs, sa == 0u);
  let B = select(vec3<i32>(0), cs, sb == 0u);
  var C = i32((ab >> 8u) & 255u);
  if (sc == 0u) { C = i32(c.w); } else if (sc == 1u) { C = 0; }   // Ad only reaches here with A == B
  var o = ((A - B) * C) >> vec3<u32>(7u);
  if (sd == 1u) { return vec3<u32>(min(abs(o), vec3<i32>(255))); }   // + / - Cd in the blend unit
  if (sd == 0u) { o = o + cs; }
  if ((fl & 1024u) != 0u && c.w < 0x80u) { o = cs; }   // PABE: no blending for As < 0x80
  if ((fl & 256u) != 0u) { return vec3<u32>(clamp(o, vec3<i32>(0), vec3<i32>(255))); }
  return vec3<u32>(o & vec3<i32>(255));
}
// GS run 4: stencil DATE keeps stencil = alpha MSB of the target; a draw whose written alpha MSB varies is drawn twice, MSB-1 fragments
// (4096) and MSB-0 fragments (8192), each with its own stencil op.
fn msb_gate(a: u32) {
  if (!mgate_on()) { return; }
  let fl = flags();
  if ((fl & 4096u) != 0u && a < 0x80u) { discard; }
  if ((fl & 8192u) != 0u && a >= 0x80u) { discard; }
}

@fragment fn fs_main(i: VOut) -> @location(0) vec4<f32> {
  if (lean_on()) {   // textured, blended, fixed-function triangle: one hardware sample, float modulate, hardware blend; nothing else
    let fl = flags();
    var u: f32; var v: f32;
    if ((fl & 2u) != 0u) { u = i.stqf.x; v = i.stqf.y; }
    else { let qq = select(i.stqf.z, 1.0, i.stqf.z == 0.0); u = i.stqf.x / qq * f32(D.f0.w & 0xFFFFu); v = i.stqf.y / qq * f32(D.f0.w >> 16u); }
    var tc: vec2<f32>;
    if (texmode() == 3u) { tc = vec2<f32>(u / f32(D.f0.w & 0xFFFFu), v / f32(D.f0.w >> 16u)); }
    else { tc = vec2<f32>(u, v) / vec2<f32>(textureDimensions(TEXF)); }
    var t = textureSampleLevel(TEXF, SMP, tc, 0.0);
    if (texmode() == 3u) { t = hd_tint(t); }
    var vc: vec4<f32>;
    if ((fl & 8u) != 0u) { vc = i.col / 255.0; } else { vc = vec4<f32>(unpack4(i.fcol)) / 255.0; }
    if (tfx_mode() == 1u) { return vec4<f32>(t.xyz, select(vc.w, t.w, tcc_on())); }
    let rgb = clamp(t.xyz * vc.xyz * (255.0 / 128.0), vec3<f32>(0.0), vec3<f32>(1.0));
    let a = select(vc.w, clamp(t.w * vc.w * (255.0 / 128.0), 0.0, 1.0), tcc_on());
    return vec4<f32>(rgb, a);
  }
  let c = shade_frag(i);
  alpha_gate(c.w);
  let fl = flags();
  var a = c.w; if ((fl & 128u) != 0u) { a = a | 0x80u; }
  msb_gate(a);
  if ((fl & 64u) != 0u) { return vec4<f32>(0.0, 0.0, 0.0, f32(a) / 255.0); }   // second pass of a two-pass alpha write
  if ((fl & 2048u) != 0u) { return vec4<f32>(vec4<u32>(quant(vec4<u32>(xff_color(c), a)))) / 255.0; }
  let o = quant(vec4<u32>(c.xyz, a));
  if ((D.f3.y & 255u) == 1u) { return vec4<f32>(vec3<f32>(o.xyz) / 255.0, f32(min(c.w, 128u)) / 128.0); }   // colour pass: alpha = As factor
  return vec4<f32>(o) / 255.0;
}

// Read-modify-write: the destination comes from DST (a copy of the target made before this batch; batches never overlap themselves).
@fragment fn fs_rmw(i: VOut) -> @location(0) vec4<f32> {
  let c = shade_frag(i);
  alpha_gate(c.w);
  let fl = flags();
  let dst_raw = vec4<u32>(round(textureLoad(DST, vec2<i32>(i.pos.xy), 0) * 255.0));
  var dst = dst_raw;
  if (tfmt() == 1u) { dst.w = 0x80u; }
  if ((fl & 32u) != 0u) {   // DATE: destination alpha bit must equal DATM
    let bit = select(0u, 1u, dst.w >= 0x80u);
    if (bit != D.f2.z) { discard; }
  }
  var o = vec3<i32>(c.xyz);
  let as_ = i32(c.w);
  if ((fl & 512u) != 0u && !((fl & 1024u) != 0u && c.w < 0x80u)) {
    let cs = vec3<i32>(c.xyz); let cd = vec3<i32>(dst.xyz);
    let ab = D.f3.x;
    let sa = ab & 3u; let sb = (ab >> 2u) & 3u; let sc = (ab >> 4u) & 3u; let sd = (ab >> 6u) & 3u;
    let A = select(select(vec3<i32>(0), cd, sa == 1u), cs, sa == 0u);
    let B = select(select(vec3<i32>(0), cd, sb == 1u), cs, sb == 0u);
    let Dd = select(select(vec3<i32>(0), cd, sd == 1u), cs, sd == 0u);
    var C = i32((ab >> 8u) & 255u);
    if (sc == 0u) { C = as_; } else if (sc == 1u) { C = i32(dst.w); }
    o = (((A - B) * C) >> vec3<u32>(7u)) + Dd;
  }
  var r: vec3<u32>;
  if ((fl & 256u) != 0u) { r = vec3<u32>(clamp(o, vec3<i32>(0), vec3<i32>(255))); } else { r = vec3<u32>(o & vec3<i32>(255)); }
  var a = c.w; if ((fl & 128u) != 0u) { a = a | 0x80u; }
  var out = quant(vec4<u32>(r, a));
  // FBMSK (bits set = keep the destination), in the target's own stored layout
  var m = D.f3.z; if (tfmt() == 2u) { m = m & 0x80F8F8F8u; }
  let ov = (pack4(out) & ~m) | (pack4(dst_raw) & m);
  // AOT precompile: the RMW pipeline has no write-mask state (one pipeline per depth class). f3.y bits 8-11 = the channels (R G B A)
  // this pass must leave as they are: the destination's own bytes go back for them.
  let keep = (D.f3.y >> 8u) & 15u;
  let res = select(unpack4(ov), dst_raw, vec4<bool>((keep & 1u) != 0u, (keep & 2u) != 0u, (keep & 4u) != 0u, (keep & 8u) != 0u));
  return vec4<f32>(res) / 255.0;
}

)WGSL";

// the draw shader of a game that opts into a 2.1 shader behaviour (gs_precompile.hpp kGs21Shader; SLUS21678): kGsWgslRender
// plus texmode 4 (index reads of a colour target), texmodes 5 / 6 (shuffles), the 16-bit view output and the depth target binding TEXD.
inline constexpr const char* kGsWgslRender21 = R"WGSL(
struct Draw {
  f0: vec4<u32>,   // x flags (1 tme, 2 fst, 4 fge, 8 iip, 16 linear, 32 rmw-date, 64 alpha-only pass, 128 fba, 256 colclamp, 512 abe(rmw), 1024 pabe,
                   //   2.1: 32768 the pixel is a 16-bit view's pixel written into one half of the 32-bit target pixel, 65536 that half is the high one)
                   // y tfx | tcc<<4 | texmode<<8 | tfmt<<12 (2.1: texmode 4 the index selector, texmodes 5 / 6 the source half) ; z ta0 | ta1<<8 | aem<<16 ; w tex w | h<<16
  f1: vec4<u32>,   // x wms | wmt<<2 ; y minu | maxu<<16 ; z minv | maxv<<16 ; w palette slot | csa<<16 | cpsm16<<24 | t8<<25
  f2: vec4<u32>,   // x ate | atst<<1 | aref<<4 ; y pass (0 alpha-pass set, 1 alpha-fail set, 2 all) ; z datm ; w fogcol
  f3: vec4<u32>,   // x a | b<<2 | c<<4 | d<<6 | fix<<8 ; y bits 0-7 ff alpha factor kind (0 none, 1 As), bits 8-11 rmw keep mask (R G B A) ; z fbmsk ; w target fmt (0 ct32, 1 ct24, 2 ct16)
  f4: vec4<f32>,   // x scale, y 2/target width (GPU px), z 2/target height, w sampled-target scale
  f5: vec4<f32>,   // x depth scale (1/2^24 or 1/2^32), y zmax, z (2.1, texmode 6) the depth range of the sampled depth target (2^24 or 2^32), w unused
}
@group(0) @binding(0) var<uniform> D: Draw;
@group(0) @binding(1) var<storage, read> PAL: array<u32>;
@group(2) @binding(0) var<storage, read> PT: array<u32>;   // (declared for the shared helpers; unused by the draw entry points)
@group(1) @binding(0) var TEXU: texture_2d<u32>;
@group(1) @binding(1) var TEXF: texture_2d<f32>;
@group(1) @binding(2) var SMP: sampler;
@group(1) @binding(3) var DST: texture_2d<f32>;
@group(1) @binding(4) var TEXD: texture_depth_2d;   // 2.1: a depth target read by texmode 6 (a 1x1 dummy otherwise)

// AOT precompile (plan step 4): the shader VARIANTS. SMASK = the fields folded into this pipeline's shader (same bit positions as SPEC),
// SPEC = their values; 0 / 0 = the generic variant (everything from the uniforms, both gates compiled in). The fixed list of variants
// and the rule that picks one per pass are in gscore/gs_boot.hpp (variant_def / variant_of); every variant is built at boot.
//   bit 0 tme (f0.x bit 0), bits 8-11 texmode, bit 16 alpha-test gate, bit 17 MSB gate (folded off -> no discard compiled: early Z / HSR
//   stay on), bit 25 the lean float path (see gs_hw.cpp). A gate that is not folded is compiled in and driven by the uniforms.
override SPEC: u32 = 0u;
override SMASK: u32 = 0u;
// 2.0 2026-11-11: the EXACT variants (gs_boot.hpp kExact) fold the rest of the shape word as 1.9's specialised shaders did:
// bits 18-19 tfx, 20 tcc, 21-22 target fmt, 23 xff (flag bit 11), 24 alpha-only pass (flag bit 6).
fn flags() -> u32 {
  var f = (D.f0.x & ~(SMASK & 31u)) | (SPEC & SMASK & 31u);
  if ((SMASK & 0x1000000u) != 0u) { f = (f & ~64u) | (((SPEC >> 24u) & 1u) << 6u); }
  if ((SMASK & 0x800000u) != 0u) { f = (f & ~2048u) | (((SPEC >> 23u) & 1u) << 11u); }
  return f;
}
fn tfx_mode() -> u32 { if ((SMASK & 0xC0000u) == 0xC0000u) { return (SPEC >> 18u) & 3u; } return D.f0.y & 15u; }
fn tcc_on() -> bool { if ((SMASK & 0x100000u) != 0u) { return ((SPEC >> 20u) & 1u) != 0u; } return ((D.f0.y >> 4u) & 1u) != 0u; }
fn tfmt() -> u32 { if ((SMASK & 0x600000u) == 0x600000u) { return (SPEC >> 21u) & 3u; } return D.f3.w; }
fn agate_on() -> bool { return (SMASK & 0x10000u) == 0u || (SPEC & 0x10000u) != 0u; }
fn mgate_on() -> bool { return (SMASK & 0x20000u) == 0u || (SPEC & 0x20000u) != 0u; }
fn texmode() -> u32 { if ((SMASK & 0xF00u) == 0xF00u) { return (SPEC >> 8u) & 15u; } return (D.f0.y >> 8u) & 15u; }
fn native_tri_on() -> bool { return (SMASK & SPEC & 0x04000000u) != 0u; }
fn lean_on() -> bool { return (SMASK & SPEC & 0x2000000u) != 0u; }   // 2026-11-08: lean float path (see gs_hw.cpp)
// 2.1 (kGs21KeyColours): an HD texture named by the palette as uploaded, drawn while colour sprites have changed that palette (SLUS21678
// fade / tint / flash / dim): the change is per channel c * a + b (gs_hw.cpp tint_of fitted it on the palette), carried as eight halves in
// f1.xyzw (R G B a, then R G B b in f1.xyz; the alpha's a, b in f1.w)
// 2.1 HD MIPS (gs_hw.cpp hd_mips_on): the level an HD texture is read at, from how fast its texel coordinate moves across the screen (half a
// level toward the sharper one). A texture with one level reads level 0 whatever this returns.
@diagnostic(off, derivative_uniformity)
fn hd_lod(tc: vec2<f32>) -> f32 {
  let p = tc * vec2<f32>(textureDimensions(TEXF));
  let dx = dpdx(p); let dy = dpdy(p);
  return max(0.0, 0.5 * log2(max(max(dot(dx, dx), dot(dy, dy)), 1e-8)) - 0.5);
}
fn hd_tint(c: vec4<f32>) -> vec4<f32> {
  if ((flags() & 131072u) == 0u) { return c; }
  let p = unpack2x16float(D.f1.x); let q = unpack2x16float(D.f1.y); let r = unpack2x16float(D.f1.z); let s = unpack2x16float(D.f1.w);
  return clamp(c * vec4<f32>(p.x, p.y, q.x, s.x) + vec4<f32>(q.y, r.x, r.y, s.y), vec4<f32>(0.0), vec4<f32>(1.0));
}

struct VIn {
  @location(0) pos: vec4<f32>,    // GS x, y (pixels, XYOFFSET removed), depth (0..1), kind (0 triangle, 1 sprite, 2 pixel quad)
  @location(1) stqf: vec4<f32>,   // s, t, q, fog
  @location(2) col: u32,          // vertex RGBA
  @location(3) fcol: u32,         // flat RGBA (the kick vertex)
  @location(4) sp0: vec4<f32>,    // sprite x0, y0, x1, y1 in 1/16 pixel
  @location(5) sp1: vec4<f32>,    // sprite s0, t0, s1, t1 (pixel quad: s, t)
  @location(6) sp2: vec4<f32>,    // sprite q0, q1, fog, kind
}
struct VOut {
  @builtin(position) pos: vec4<f32>,
  @location(0) @interpolate(linear) stqf: vec4<f32>,
  @location(1) @interpolate(linear) col: vec4<f32>,
  @location(2) @interpolate(flat) fcol: u32,
  @location(3) @interpolate(flat) sp0: vec4<f32>,
  @location(4) @interpolate(flat) sp1: vec4<f32>,
  @location(5) @interpolate(flat) sp2: vec4<f32>,
}
@vertex fn vs_main(v: VIn) -> VOut {
  var o: VOut;
  let s = D.f4.x;
  let gx = (v.pos.x + 0.5) * s; let gy = (v.pos.y + 0.5) * s;
  o.pos = vec4<f32>(gx * D.f4.y - 1.0, 1.0 - gy * D.f4.z, v.pos.z, 1.0);
  o.stqf = v.stqf;
  o.col = vec4<f32>(unpack4(v.col));
  if (native_tri_on()) { o.fcol = v.fcol; return o; }
  o.fcol = v.fcol; o.sp0 = v.sp0; o.sp1 = v.sp1; o.sp2 = vec4<f32>(v.sp2.xyz, v.pos.w);
  return o;
}

struct Bt3TriangleIn {
  @location(0) pos: vec3<f32>,
  @location(1) stqf: vec4<f32>,
  @location(2) col: u32,
  @location(3) fcol: u32,
  @location(4) ramp: vec3<f32>,
}
@vertex fn vs_bt3_triangle(v: Bt3TriangleIn) -> VOut {
  var o: VOut;
  let pixel = (v.pos.xy + vec2<f32>(0.5)) * D.f4.x;
  o.pos = vec4<f32>(pixel.x * D.f4.y - 1.0, 1.0 - pixel.y * D.f4.z, v.pos.z, 1.0);
  o.stqf = v.stqf; o.col = vec4<f32>(unpack4(v.col)); o.fcol = v.fcol;
  return o;
}

fn wrapc(c: i32, size: u32, mode: u32, mn: u32, mx: u32) -> u32 {
  switch mode {
    case 0u: { return bitcast<u32>(c) & (size - 1u); }
    case 1u: { return u32(clamp(c, 0, i32(size) - 1)); }
    case 2u: { return u32(clamp(c, i32(mn), i32(mx))); }
    default: { return (bitcast<u32>(c) & mn) | mx; }
  }
}
fn clut_hw(k: u32) -> u32 { let w = PAL[(D.f1.w & 0xFFFFu) * 256u + ((k & 511u) >> 1u)]; return (w >> ((k & 1u) * 16u)) & 0xFFFFu; }
fn clut_entry(i: u32) -> vec4<u32> {
  let csa = (D.f1.w >> 16u) & 31u; let t8 = (D.f1.w >> 25u) & 1u;
  if (((D.f1.w >> 24u) & 1u) == 0u) {
    let slot = (select(csa & 15u, 0u, t8 != 0u) * 16u + i) & 255u;
    return unpack4(clut_hw(slot) | (clut_hw(256u + slot) << 16u));
  }
  return expand16(clut_hw((csa * 16u + i) & 511u), D.f0.z & 255u, (D.f0.z >> 8u) & 255u, (D.f0.z >> 16u) & 1u);
}
// 2.1 texmode 4: an indexed texture whose memory is a colour target of the same buffer in the CT32 layout (PSMT8H / T4HL / T4HH: the
// index is the target's alpha byte / its low / its high nibble, f0.y bits 12-13), looked up in the CLUT (palette slot f1.w). (xi, yi) is the
// GS texel before CLAMP, (sx, sy) the internal pixel inside it: a target drawn at scale s is read at its own resolution (at scale 1: exactly
// the GS texel). SLUS21678 reads the object ids and depth bytes it keeps in alpha this way every fight frame (outline, tint, glow, fog).
// the internal pixel of GS texel (x, y) of a target drawn at scale ts, (sx, sy) inside it. vs_main's half-pixel offset puts GS pixel x on
// internal pixels x * ts + ts / 2 .. x * ts + ts / 2 + ts - 1, so x * ts itself is the PREVIOUS pixel's last (at the top and left edges a row and a column no
// full-screen pass covers: SLUS21678's id copy read garbage there and its outline drew dashes along the top edge). A texel of the target is clamped
// to its last internal pixel; outside the target: unwritten memory (-1). At scale 1 this is the texel itself.
fn rt_px(x: u32, y: u32, sx: u32, sy: u32, ts: u32) -> vec2<i32> {
  let d = textureDimensions(TEXF);
  if (x * ts >= d.x || y * ts >= d.y) { return vec2<i32>(-1); }
  let o = ts / 2u;
  return vec2<i32>(i32(min(x * ts + o + min(sx, ts - 1u), d.x - 1u)), i32(min(y * ts + o + min(sy, ts - 1u), d.y - 1u)));
}
fn rt_index_texel(xi: i32, yi: i32, sx: u32, sy: u32) -> vec4<u32> {
  let w = D.f0.w & 0xFFFFu; let h = D.f0.w >> 16u;
  let x = wrapc(xi, w, D.f1.x & 3u, D.f1.y & 0xFFFFu, D.f1.y >> 16u) & 2047u;
  let y = wrapc(yi, h, (D.f1.x >> 2u) & 3u, D.f1.z & 0xFFFFu, D.f1.z >> 16u) & 2047u;
  let q = rt_px(x, y, sx, sy, max(u32(D.f4.w), 1u));
  var a = 0u;   // outside the target: unwritten memory (a 512-row texture over a 448-row target, read past its last row by a REPEAT wrap)
  if (q.x >= 0) { a = u32(round(textureLoad(TEXF, vec2<u32>(q), 0).w * 255.0)); }
  let sel = (D.f0.y >> 12u) & 3u;
  var i = a;
  if (sel == 1u) { i = a & 15u; } else if (sel == 2u) { i = a >> 4u; }
  return clut_entry(i);
}
// 2.1 texmodes 5 / 6: a 16-bit view moved between the halves of 32-bit pixels (a "shuffle": a draw through a CT16 view of a 32-bit
// buffer sampling a CT16 / Z16 view of a 32-bit buffer, proven by gs_hw.cpp pixel for pixel to pair each written 16-bit pixel with a half of
// the SAME 32-bit pixel of the source). The texel is that half (f0.y bit 12) of the source pixel at THIS internal pixel: 5 a colour target
// (TEXF), 6 a depth target (TEXD; f5.z its depth range), expanded as a 16-bit texel with TEXA. Each internal pixel moves its own value.
fn shuffle_texel(p: vec2<u32>) -> vec4<u32> {
  var word: u32;
  if (texmode() == 6u) { word = u32(min(round(textureLoad(TEXD, p, 0) * D.f5.z), 4294967040.0)); }
  else { word = pack4(vec4<u32>(round(textureLoad(TEXF, p, 0) * 255.0))); }
  let v = (word >> (((D.f0.y >> 12u) & 1u) * 16u)) & 0xFFFFu;
  return expand16(v, D.f0.z & 255u, (D.f0.z >> 8u) & 255u, (D.f0.z >> 16u) & 1u);
}
// the pixel of a CT16 view (the shuffle draw's FRAME) placed in its half of the 32-bit target pixel (f0.x 65536 = the high half);
// the other half's channels are kept by the write mask or by the read-modify-write FBMSK (gs_hw.cpp maps the view's FBMSK onto the half)
fn view16_out(rgb: vec3<u32>, a: u32) -> vec4<u32> {
  let v = (rgb.x >> 3u) | ((rgb.y >> 3u) << 5u) | ((rgb.z >> 3u) << 10u) | select(0u, 0x8000u, a >= 0x80u);
  if ((flags() & 65536u) != 0u) { return vec4<u32>(0u, 0u, v & 255u, v >> 8u); }
  return vec4<u32>(v & 255u, v >> 8u, 0u, 0u);
}
// texel (x, y) after CLAMP: raw GS RGBA (0x80 = 1.0)
fn texel(xi: i32, yi: i32) -> vec4<u32> {
  let tm = texmode();
  if (tm == 4u) { return rt_index_texel(xi, yi, 0u, 0u); }
  let w = D.f0.w & 0xFFFFu; let h = D.f0.w >> 16u;
  let x = wrapc(xi, w, D.f1.x & 3u, D.f1.y & 0xFFFFu, D.f1.y >> 16u) & 2047u;
  let y = wrapc(yi, h, (D.f1.x >> 2u) & 3u, D.f1.z & 0xFFFFu, D.f1.z >> 16u) & 2047u;
  if (tm == 0u) { return textureLoad(TEXU, vec2<u32>(x, y), 0); }
  if (tm == 1u) { return clut_entry(textureLoad(TEXU, vec2<u32>(x, y), 0).x); }
  // 2.2 (kGs21DepthAlias): 8: a depth target read as a Z24 / Z32 texture of the same buffer: the stored Z word (depth * f5.z) as GS bytes
  if (tm == 8u) {
    let dz = textureDimensions(TEXD); let tz = max(u32(D.f4.w), 1u); let oz = tz / 2u;   // (rt_px measures TEXF: the 1x1 dummy here)
    var zw = 0u;
    if (x * tz < dz.x && y * tz < dz.y) { zw = u32(min(round(textureLoad(TEXD, vec2<u32>(min(x * tz + oz, dz.x - 1u), min(y * tz + oz, dz.y - 1u)), 0) * D.f5.z), 4294967040.0)); }
    let zc = unpack4(zw);
    if (((D.f0.y >> 12u) & 3u) == 1u) { let ta0z = D.f0.z & 255u; let aemz = (D.f0.z >> 16u) & 1u; return vec4<u32>(zc.xyz, select(ta0z, 0u, aemz != 0u && (zc.x | zc.y | zc.z) == 0u)); }
    return zc;
  }
  // 2: a render target sampled in place (unorm RGBA8 holding the stored bytes); f4.w = that target's scale
  let q = rt_px(x, y, 0u, 0u, max(u32(D.f4.w), 1u));   // 2.1: the texel's own internal pixel (rt_px); outside the target: unwritten memory (zero)
  var c = vec4<u32>(0u);
  if (q.x >= 0) { c = vec4<u32>(round(textureLoad(TEXF, vec2<u32>(q), 0) * 255.0)); }
  let tfmt = (D.f0.y >> 12u) & 3u;
  let ta0 = D.f0.z & 255u; let ta1 = (D.f0.z >> 8u) & 255u; let aem = (D.f0.z >> 16u) & 1u;
  if (tfmt == 1u) { return vec4<u32>(c.xyz, select(ta0, 0u, aem != 0u && (c.x | c.y | c.z) == 0u)); }
  if (tfmt == 2u) {
    var a = select(ta0, ta1, c.w >= 128u);
    if (c.w < 128u && aem != 0u && (c.x | c.y | c.z) == 0u) { a = 0u; }
    return vec4<u32>(c.xyz, a);
  }
  return c;
}
fn sample_tex(u: f32, v: f32) -> vec4<u32> {
  let fl = flags();
  if (texmode() == 3u) {   // HD replacement: normalised, filtered (tier art), alpha in the original's range
    let w = f32(D.f0.w & 0xFFFFu); let h = f32(D.f0.w >> 16u);
    let c = hd_tint(textureSampleLevel(TEXF, SMP, vec2<f32>(u / w, v / h), hd_lod(vec2<f32>(u / w, v / h))));   // 2.1: hd_tint; HD MIPS
    return vec4<u32>(round(clamp(c, vec4<f32>(0.0), vec4<f32>(1.0)) * 255.0));
  }
  // TEXEL_EPS: triangle STQ/UV come from f32 interpolation, which lands just below an exact integer texel coordinate where the GS
  // (fixed point) and the soft oracle (double) land on it; a nudge far below the GS's 1/16-texel precision keeps those boundaries.
  let eps = 1.0 / 1024.0;
  if (texmode() == 4u) {   // 2.1: an index from a colour target, read at the target's own resolution (at scale 1 exactly the GS texel)
    let ts = max(D.f4.w, 1.0);
    if ((fl & 16u) == 0u) {
      let uu = u + eps; let vv = v + eps; let xi = i32(floor(uu)); let yi = i32(floor(vv));
      return rt_index_texel(xi, yi, u32((uu - f32(xi)) * ts), u32((vv - f32(yi)) * ts));
    }
    // bilinear after the CLUT (the GS order) between the four nearest internal pixels; at scale 1 the GS's own weights. Texel coordinate u is at internal
    // coordinate u * ts + ts / 2 (rt_px: vs_main's half-pixel offset), and internal pixel P belongs to GS texel (P - ts / 2) / ts
    let t = i32(ts); let o = t / 2; let pu = u * ts + f32(o) - 0.5 + eps; let pv = v * ts + f32(o) - 0.5 + eps;
    let x0 = i32(floor(pu)); let y0 = i32(floor(pv));
    let fu = i32((pu - f32(x0)) * 16.0); let fv = i32((pv - f32(y0)) * 16.0);
    let gx0 = i32(floor(f32(x0 - o) / ts)); let gy0 = i32(floor(f32(y0 - o) / ts)); let gx1 = i32(floor(f32(x0 + 1 - o) / ts)); let gy1 = i32(floor(f32(y0 + 1 - o) / ts));
    let a = vec4<i32>(rt_index_texel(gx0, gy0, u32(x0 - o - gx0 * t), u32(y0 - o - gy0 * t))); let b = vec4<i32>(rt_index_texel(gx1, gy0, u32(x0 + 1 - o - gx1 * t), u32(y0 - o - gy0 * t)));
    let c = vec4<i32>(rt_index_texel(gx0, gy1, u32(x0 - o - gx0 * t), u32(y0 + 1 - o - gy1 * t))); let d = vec4<i32>(rt_index_texel(gx1, gy1, u32(x0 + 1 - o - gx1 * t), u32(y0 + 1 - o - gy1 * t)));
    let top = a * (16 - fu) + b * fu; let bot = c * (16 - fu) + d * fu;
    return vec4<u32>((top * (16 - fv) + bot * fv) >> vec4<u32>(8u));
  }
  if ((fl & 16384u) != 0u) {   // GS run 4: CT32 render target, bilinear, scale > 1, not exact: the sampler's own filter at the internal resolution
    let dim = vec2<f32>(textureDimensions(TEXF)); let ts = D.f4.w; let o = f32(u32(ts) / 2u);   // 2.1: texel coordinate u is at internal u * ts + ts / 2 (rt_px)
    let c = textureSampleLevel(TEXF, SMP, vec2<f32>(u * ts + o, v * ts + o) / dim, 0.0);
    return vec4<u32>(round(clamp(c, vec4<f32>(0.0), vec4<f32>(1.0)) * 255.0));
  }
  if ((fl & 16u) == 0u) { return texel(i32(floor(u + eps)), i32(floor(v + eps))); }
  let uu = u - 0.5 + eps; let vv = v - 0.5 + eps;
  let x0 = i32(floor(uu)); let y0 = i32(floor(vv));
  let fu = i32((uu - f32(x0)) * 16.0); let fv = i32((vv - f32(y0)) * 16.0);
  let a = vec4<i32>(texel(x0, y0)); let b = vec4<i32>(texel(x0 + 1, y0));
  let c = vec4<i32>(texel(x0, y0 + 1)); let d = vec4<i32>(texel(x0 + 1, y0 + 1));
  let top = a * (16 - fu) + b * fu; let bot = c * (16 - fu) + d * fu;
  return vec4<u32>((top * (16 - fv) + bot * fv) >> vec4<u32>(8u));
}
// Sprites with UV (FST) at scale 1: the texel coordinate is rational ((s0 + (s1-s0) * num/dx)); computed here in integers so it lands
// exactly where the GS (fixed point) and the soft oracle (double) land. Returns (floor(16u + 1/64), floor(16u - 8 + 1/64)):
// the nearest texel is .x >> 4, the bilinear base/weight are .y >> 4 / .y & 15 (gs_soft.cpp sample() with kTexelEps).
fn sprite_axis(p: f32, c0: f32, c1: f32, s0: f32, s1: f32) -> vec2<i32> {
  var num = i32(p) * 16 - i32(c0); var dx = i32(c1) - i32(c0);
  let A0 = i32(round(s0 * 16.0));
  if (dx == 0) { return vec2<i32>(A0, A0 - 8); }
  if (dx < 0) { num = -num; dx = -dx; }
  let S = i32(round((s1 - s0) * 16.0));
  let P = S * num; var q = P / dx; var r = P - q * dx;
  if (r < 0) { q = q - 1; r = r + dx; }
  let A = A0 + q; let bump = select(0, 1, 64 * r >= 63 * dx);
  return vec2<i32>(A + bump, A - 8 + bump);
}
fn sample_fixed(ax: vec2<i32>, ay: vec2<i32>) -> vec4<u32> {
  if ((flags() & 16u) == 0u) { return texel(ax.x >> 4u, ay.x >> 4u); }
  let x0 = ax.y >> 4u; let y0 = ay.y >> 4u; let fu = ax.y & 15; let fv = ay.y & 15;
  let a = vec4<i32>(texel(x0, y0)); let b = vec4<i32>(texel(x0 + 1, y0));
  let c = vec4<i32>(texel(x0, y0 + 1)); let d = vec4<i32>(texel(x0 + 1, y0 + 1));
  let top = a * (16 - fu) + b * fu; let bot = c * (16 - fu) + d * fu;
  return vec4<u32>((top * (16 - fv) + bot * fv) >> vec4<u32>(8u));
}
fn tfx(f: vec4<i32>, t: vec4<i32>) -> vec4<u32> {
  let mode = tfx_mode(); let tcc = tcc_on();
  var o: vec4<i32>;
  switch mode {
    case 0u: { o = vec4<i32>((t.xyz * f.xyz) >> vec3<u32>(7u), select(f.w, (t.w * f.w) >> 7u, tcc)); }
    case 1u: { o = vec4<i32>(t.xyz, select(f.w, t.w, tcc)); }
    case 2u: { o = vec4<i32>(((t.xyz * f.xyz) >> vec3<u32>(7u)) + vec3<i32>(f.w), select(f.w, t.w + f.w, tcc)); }
    default: { o = vec4<i32>(((t.xyz * f.xyz) >> vec3<u32>(7u)) + vec3<i32>(f.w), select(f.w, t.w, tcc)); }
  }
  return vec4<u32>(clamp(o, vec4<i32>(0), vec4<i32>(255)));
}

// GS pixel colour of a fragment (texture function + fog), as gs_soft.cpp shade(); also returns the GS pixel position.
fn shade_frag(i: VOut) -> vec4<u32> {
  let fl = flags();
  let kind = u32(i.sp2.w + 0.5);
  let gp = i.pos.xy / D.f4.x - vec2<f32>(0.5);
  var vcol: vec4<i32>; var s: f32; var t: f32; var q: f32; var fog: f32;
  if (kind == 1u || kind == 3u) {   // sprite: gs_soft.cpp sprite() interpolation from the two corners
    let dx = i.sp0.z - i.sp0.x; let dy = i.sp0.w - i.sp0.y;
    var fxr = 0.0; var fyr = 0.0;
    if (dx != 0.0) { fxr = (gp.x * 16.0 - i.sp0.x) / dx; }
    if (dy != 0.0) { fyr = (gp.y * 16.0 - i.sp0.y) / dy; }
    s = i.sp1.x + (i.sp1.z - i.sp1.x) * fxr; t = i.sp1.y + (i.sp1.w - i.sp1.y) * fyr; q = i.sp2.x + (i.sp2.y - i.sp2.x) * fxr;
    fog = i.sp2.z; vcol = vec4<i32>(unpack4(i.fcol));
  } else if (kind == 4u) {   // GS run 5: pre-divided sprite (texel coordinates interpolated by the rasteriser; default mode only)
    s = i.stqf.x; t = i.stqf.y; q = 1.0; fog = i.sp2.z; vcol = vec4<i32>(unpack4(i.fcol));
  } else if (kind == 2u) {   // pixel quad (points, line pixels): everything flat
    s = i.sp1.x; t = i.sp1.y; q = i.sp2.x; fog = i.sp2.z; vcol = vec4<i32>(unpack4(i.fcol));
  } else {
    s = i.stqf.x; t = i.stqf.y; q = i.stqf.z; fog = i.stqf.w;
    if ((fl & 8u) != 0u) { vcol = clamp(vec4<i32>(floor(i.col + vec4<f32>(1.0 / 4096.0))), vec4<i32>(0), vec4<i32>(255)); }
    else { vcol = vec4<i32>(unpack4(i.fcol)); }
  }
  var c = vec4<u32>(vcol);
  if ((fl & 1u) != 0u && texmode() >= 5u && texmode() != 8u) {   // 2.1: a shuffle's texel: the source pixel at this internal pixel (shuffle_texel); 2.2: texmode 8 is sampled
    c = tfx(vcol, vec4<i32>(shuffle_texel(vec2<u32>(i.pos.xy))));
  } else if (kind == 3u && (fl & 1u) != 0u && texmode() != 3u) {   // exact UV sprite (scale 1, FST, 1/16-texel corner UVs)
    c = tfx(vcol, vec4<i32>(sample_fixed(sprite_axis(gp.x, i.sp0.x, i.sp0.z, i.sp1.x, i.sp1.z), sprite_axis(gp.y, i.sp0.y, i.sp0.w, i.sp1.y, i.sp1.w))));
  } else if ((fl & 1u) != 0u) {
    var u: f32; var v: f32;
    if ((fl & 2u) != 0u || kind == 4u) { u = s; v = t; }
    else { let qq = select(q, 1.0, q == 0.0); u = s / qq * f32(D.f0.w & 0xFFFFu); v = t / qq * f32(D.f0.w >> 16u); }
    c = tfx(vcol, vec4<i32>(sample_tex(u, v)));
  }
  if ((fl & 4u) != 0u) {
    let f = clamp(i32(fog + 1.0 / 4096.0), 0, 255);
    let fc = vec3<i32>(vec3<u32>(D.f2.w & 255u, (D.f2.w >> 8u) & 255u, (D.f2.w >> 16u) & 255u));
    c = vec4<u32>(vec3<u32>((f * vec3<i32>(c.xyz) + (255 - f) * fc) >> vec3<u32>(8u)), c.w);
  }
  return c;
}
fn alpha_pass(a: u32) -> bool {
  if ((D.f2.x & 1u) == 0u) { return true; }
  let r = (D.f2.x >> 4u) & 255u;
  switch (D.f2.x >> 1u) & 7u {
    case 0u: { return false; } case 1u: { return true; } case 2u: { return a < r; } case 3u: { return a <= r; }
    case 4u: { return a == r; } case 5u: { return a >= r; } case 6u: { return a > r; } default: { return a != r; }
  }
}
// alpha-test split: pass 0 draws the passing fragments, pass 1 the failing ones (the pipeline carries the AFAIL write masks), 2 all
fn alpha_gate(a: u32) {
  if (!agate_on()) { return; }
  let p = D.f2.y; if (p == 2u) { return; }
  let ok = alpha_pass(a);
  if ((p == 0u && !ok) || (p == 1u && ok)) { discard; }
}
fn quant(c: vec4<u32>) -> vec4<u32> {   // target storage: CT16 keeps 5 bits per channel + the alpha bit
  if (tfmt() == 2u) { return vec4<u32>(c.xyz & vec3<u32>(0xF8u), select(0u, 0x80u, c.w >= 0x80u)); }
  return c;
}

// GS run 4: exact fixed-function blend forms (no Cd inside (A-B)*C): the shader computes S = ((A-B)*C>>7) [+ Cs] in integers; the blend unit
// adds Cd (S >= 0, One/One Add) or subtracts |S| (S <= 0, One/One ReverseSubtract) and saturates exactly as COLCLAMP; without Cd (D != Cd)
// the whole GS result is computed here (COLCLAMP/wrap, PABE) and written unblended.
fn xff_color(c: vec4<u32>) -> vec3<u32> {
  let fl = flags();
  let ab = D.f3.x;
  let sa = ab & 3u; let sb = (ab >> 2u) & 3u; let sc = (ab >> 4u) & 3u; let sd = (ab >> 6u) & 3u;
  let cs = vec3<i32>(c.xyz);
  let A = select(vec3<i32>(0), cs, sa == 0u);
  let B = select(vec3<i32>(0), cs, sb == 0u);
  var C = i32((ab >> 8u) & 255u);
  if (sc == 0u) { C = i32(c.w); } else if (sc == 1u) { C = 0; }   // Ad only reaches here with A == B
  var o = ((A - B) * C) >> vec3<u32>(7u);
  if (sd == 1u) { return vec3<u32>(min(abs(o), vec3<i32>(255))); }   // + / - Cd in the blend unit
  if (sd == 0u) { o = o + cs; }
  if ((fl & 1024u) != 0u && c.w < 0x80u) { o = cs; }   // PABE: no blending for As < 0x80
  if ((fl & 256u) != 0u) { return vec3<u32>(clamp(o, vec3<i32>(0), vec3<i32>(255))); }
  return vec3<u32>(o & vec3<i32>(255));
}
// GS run 4: stencil DATE keeps stencil = alpha MSB of the target; a draw whose written alpha MSB varies is drawn twice, MSB-1 fragments
// (4096) and MSB-0 fragments (8192), each with its own stencil op.
fn msb_gate(a: u32) {
  if (!mgate_on()) { return; }
  let fl = flags();
  if ((fl & 4096u) != 0u && a < 0x80u) { discard; }
  if ((fl & 8192u) != 0u && a >= 0x80u) { discard; }
}

// BT3 native DATE: compare the run's saved alpha, without stencil maintenance.
// Sharing the existing MSB specialization gate keeps ordinary draws discard-free.
fn native_date_gate(i: VOut) {
  if (!mgate_on() || (flags() & 32u) == 0u) { return; }
  let a = textureLoad(DST, vec2<i32>(i.pos.xy), 0).w;
  if (u32(a >= (127.5 / 255.0)) != D.f2.z) { discard; }
}
@fragment fn fs_main(i: VOut) -> @location(0) vec4<f32> {
  native_date_gate(i);
  if ((D.f3.y & 65536u) != 0u) {
    let alpha = shade_frag(i).w;
    alpha_gate(alpha);
    let stored = select(alpha, alpha | 128u, (flags() & 128u) != 0u);
    msb_gate(stored);
    return vec4<f32>(0.0, 0.0, 0.0, f32(quant(vec4<u32>(0u, 0u, 0u, stored)).w) / 255.0);
  }
  if (lean_on()) {   // textured, blended, fixed-function triangle: one hardware sample, float modulate, hardware blend; nothing else
    let fl = flags();
    var u: f32; var v: f32;
    if ((fl & 2u) != 0u) { u = i.stqf.x; v = i.stqf.y; }
    else { let qq = select(i.stqf.z, 1.0, i.stqf.z == 0.0); u = i.stqf.x / qq * f32(D.f0.w & 0xFFFFu); v = i.stqf.y / qq * f32(D.f0.w >> 16u); }
    var tc: vec2<f32>;
    if (texmode() == 3u) { tc = vec2<f32>(u / f32(D.f0.w & 0xFFFFu), v / f32(D.f0.w >> 16u)); }
    else { tc = vec2<f32>(u, v) / vec2<f32>(textureDimensions(TEXF)); }
    var t = textureSampleLevel(TEXF, SMP, tc, 0.0);
    if (texmode() == 3u) { t = hd_tint(t); }   // 2.1: hd_tint
    var vc: vec4<f32>;
    if ((fl & 8u) != 0u) { vc = i.col / 255.0; } else { vc = vec4<f32>(unpack4(i.fcol)) / 255.0; }
    if (tfx_mode() == 1u) { return vec4<f32>(t.xyz, select(vc.w, t.w, tcc_on())); }
    let rgb = clamp(t.xyz * vc.xyz * (255.0 / 128.0), vec3<f32>(0.0), vec3<f32>(1.0));
    let a = select(vc.w, clamp(t.w * vc.w * (255.0 / 128.0), 0.0, 1.0), tcc_on());
    return vec4<f32>(rgb, a);
  }
  let c = shade_frag(i);
  alpha_gate(c.w);
  let fl = flags();
  var a = c.w; if ((fl & 128u) != 0u) { a = a | 0x80u; }
  msb_gate(a);
  if ((fl & 64u) != 0u) { return vec4<f32>(0.0, 0.0, 0.0, f32(a) / 255.0); }   // second pass of a two-pass alpha write
  if ((fl & 32768u) != 0u) { return vec4<f32>(view16_out(c.xyz, a)) / 255.0; }   // 2.1: a 16-bit view's pixel into its half
  if ((fl & 2048u) != 0u) { return vec4<f32>(vec4<u32>(quant(vec4<u32>(xff_color(c), a)))) / 255.0; }
  let o = quant(vec4<u32>(c.xyz, a));
  if ((D.f3.y & 255u) == 1u) { return vec4<f32>(vec3<f32>(o.xyz) / 255.0, f32(min(c.w, 128u)) / 128.0); }   // colour pass: alpha = As factor
  return vec4<f32>(o) / 255.0;
}

// Read-modify-write: the destination comes from DST (a copy of the target made before this batch; batches never overlap themselves).
@fragment fn fs_rmw(i: VOut) -> @location(0) vec4<f32> {
  let c = shade_frag(i);
  alpha_gate(c.w);
  let fl = flags();
  let dst_raw = vec4<u32>(round(textureLoad(DST, vec2<i32>(i.pos.xy), 0) * 255.0));
  var dst = dst_raw;
  if (tfmt() == 1u) { dst.w = 0x80u; }
  if ((fl & 32u) != 0u) {   // DATE: destination alpha bit must equal DATM
    let bit = select(0u, 1u, dst.w >= 0x80u);
    if (bit != D.f2.z) { discard; }
  }
  var o = vec3<i32>(c.xyz);
  let as_ = i32(c.w);
  if ((fl & 512u) != 0u && !((fl & 1024u) != 0u && c.w < 0x80u)) {
    let cs = vec3<i32>(c.xyz); let cd = vec3<i32>(dst.xyz);
    let ab = D.f3.x;
    let sa = ab & 3u; let sb = (ab >> 2u) & 3u; let sc = (ab >> 4u) & 3u; let sd = (ab >> 6u) & 3u;
    let A = select(select(vec3<i32>(0), cd, sa == 1u), cs, sa == 0u);
    let B = select(select(vec3<i32>(0), cd, sb == 1u), cs, sb == 0u);
    let Dd = select(select(vec3<i32>(0), cd, sd == 1u), cs, sd == 0u);
    var C = i32((ab >> 8u) & 255u);
    if (sc == 0u) { C = as_; } else if (sc == 1u) { C = i32(dst.w); }
    o = (((A - B) * C) >> vec3<u32>(7u)) + Dd;
  }
  var r: vec3<u32>;
  if ((fl & 256u) != 0u) { r = vec3<u32>(clamp(o, vec3<i32>(0), vec3<i32>(255))); } else { r = vec3<u32>(o & vec3<i32>(255)); }
  var a = c.w; if ((fl & 128u) != 0u) { a = a | 0x80u; }
  var out = quant(vec4<u32>(r, a));
  if ((fl & 32768u) != 0u) { out = view16_out(r, a); }   // 2.1: a 16-bit view's pixel into its half (f3.z = the view's FBMSK on that half)
  // FBMSK (bits set = keep the destination), in the target's own stored layout
  var m = D.f3.z; if (tfmt() == 2u) { m = m & 0x80F8F8F8u; }
  let ov = (pack4(out) & ~m) | (pack4(dst_raw) & m);
  // AOT precompile: the RMW pipeline has no write-mask state (one pipeline per depth class). f3.y bits 8-11 = the channels (R G B A)
  // this pass must leave as they are: the destination's own bytes go back for them.
  let keep = (D.f3.y >> 8u) & 15u;
  let res = select(unpack4(ov), dst_raw, vec4<bool>((keep & 1u) != 0u, (keep & 2u) != 0u, (keep & 4u) != 0u, (keep & 8u) != 0u));
  return vec4<f32>(res) / 255.0;
}

)WGSL";

// ---------------------------------------------------------------- present / depth-load module
// kGsWgslPresent: the present text of 2.0, kept byte for byte (as kGsWgslRender above).
inline constexpr const char* kGsWgslPresent = R"WGSL(
// ---- present / depth load: full-screen triangle
@group(0) @binding(1) var<storage, read> LMR: array<u32>;
@group(0) @binding(2) var<storage, read> PT: array<u32>;
fn rd_word_ro(a: u32) -> u32 { return LMR[a >> 2u]; }
fn read_px_ro(psm: u32, bp: u32, bw: u32, x: u32, y: u32) -> u32 {
  let s = st_of(psm);
  let a = gs_addr(s, bp, bw, x & 2047u, y & 2047u);
  if (s <= 1u) {
    let v = rd_word_ro(a);
    switch psm {
      case 0x01u, 0x31u: { return v & 0xFFFFFFu; }
      case 0x1Bu: { return v >> 24u; }
      case 0x24u: { return (v >> 24u) & 15u; }
      case 0x2Cu: { return v >> 28u; }
      default: { return v; }
    }
  }
  if (s == 6u) { return (rd_word_ro(a) >> ((a & 3u) * 8u)) & 0xFFu; }
  if (s == 7u) { let b = a >> 1u; return (rd_word_ro(b) >> ((b & 3u) * 8u + (a & 1u) * 4u)) & 15u; }
  return (rd_word_ro(a) >> ((a & 2u) * 8u)) & 0xFFFFu;
}
struct Pres { r0: vec4<u32>, r1: vec4<f32> }   // r0: x, y (GS pixels), psm, bp | bw<<16 ; r1: scale of the source, w, h, unused
@group(0) @binding(0) var<uniform> P: Pres;
struct FsOut { @builtin(position) pos: vec4<f32> }
@vertex fn vs_full(@builtin(vertex_index) vi: u32) -> FsOut {
  var o: FsOut;
  let x = f32((vi << 1u) & 2u); let y = f32(vi & 2u);
  o.pos = vec4<f32>(x * 2.0 - 1.0, 1.0 - y * 2.0, 0.0, 1.0);
  return o;
}
@group(1) @binding(0) var SRC: texture_2d<f32>;
@fragment fn fs_present_tgt(i: FsOut) -> @location(0) vec4<f32> {
  let p = vec2<u32>(i.pos.xy) + vec2<u32>(P.r0.xy * u32(P.r1.x));
  let c = textureLoad(SRC, p, 0);
  return vec4<f32>(c.xyz, 1.0);
}
@fragment fn fs_present_lm(i: FsOut) -> @location(0) vec4<f32> {
  let gx = u32(i.pos.x / P.r1.x); let gy = u32(i.pos.y / P.r1.x);
  let psm = P.r0.z; let bp = P.r0.w & 0xFFFFu; let bw = P.r0.w >> 16u;
  let v = read_px_ro(psm, bp, bw, (P.r0.x + gx) & 2047u, (P.r0.y + gy) & 2047u);
  var c: vec4<u32>;
  if (st_of(psm) >= 2u && st_of(psm) <= 5u) { c = expand16(v, 0x80u, 0x80u, 0u); } else { c = unpack4(v); }
  return vec4<f32>(vec3<f32>(c.xyz) / 255.0, 1.0);
}
struct DepthOut { @builtin(frag_depth) d: f32 }
@fragment fn fs_load_depth(i: FsOut) -> DepthOut {   // P.r0.z = Z psm, r0.w = bp | bw<<16, r1.x = scale, r1.y = depth scale
  let gx = u32(i.pos.x / P.r1.x); let gy = u32(i.pos.y / P.r1.x);
  let v = read_px_ro(P.r0.z, P.r0.w & 0xFFFFu, P.r0.w >> 16u, gx, gy);
  var o: DepthOut; o.d = min(f32(v) * P.r1.y, 1.0); return o;
}
)WGSL";

// the present text of a game that opts into a 2.1 shader behaviour: kGsWgslPresent plus a display buffer at another scale and
// the merge circuit (SRC2, Pres.r2 / r3).
inline constexpr const char* kGsWgslPresent21 = R"WGSL(
// ---- present / depth load: full-screen triangle
@group(0) @binding(1) var<storage, read> LMR: array<u32>;
@group(0) @binding(2) var<storage, read> PT: array<u32>;
fn rd_word_ro(a: u32) -> u32 { return LMR[a >> 2u]; }
fn read_px_ro(psm: u32, bp: u32, bw: u32, x: u32, y: u32) -> u32 {
  let s = st_of(psm);
  let a = gs_addr(s, bp, bw, x & 2047u, y & 2047u);
  if (s <= 1u) {
    let v = rd_word_ro(a);
    switch psm {
      case 0x01u, 0x31u: { return v & 0xFFFFFFu; }
      case 0x1Bu: { return v >> 24u; }
      case 0x24u: { return (v >> 24u) & 15u; }
      case 0x2Cu: { return v >> 28u; }
      default: { return v; }
    }
  }
  if (s == 6u) { return (rd_word_ro(a) >> ((a & 3u) * 8u)) & 0xFFu; }
  if (s == 7u) { let b = a >> 1u; return (rd_word_ro(b) >> ((b & 3u) * 8u + (a & 1u) * 4u)) & 15u; }
  return (rd_word_ro(a) >> ((a & 2u) * 8u)) & 0xFFFFu;
}
struct Pres { r0: vec4<u32>, r1: vec4<f32>, r2: vec4<f32>, r3: vec4<f32> }   // r0: x, y (GS pixels), psm, bp | bw<<16 ; r1: scale of the source, w, h, (2.1) picture scale / source scale (0: equal)
// 2.1 r2, r3: the merge circuit (fs_present_tgt): r2 = circuit 2's GS pixel against circuit 1's (dx, dy), circuit 1's weight ALP, on; r3 = circuit 2's rectangle (origin in its buffer, size)
@group(0) @binding(0) var<uniform> P: Pres;
struct FsOut { @builtin(position) pos: vec4<f32> }
@vertex fn vs_full(@builtin(vertex_index) vi: u32) -> FsOut {
  var o: FsOut;
  let x = f32((vi << 1u) & 2u); let y = f32(vi & 2u);
  o.pos = vec4<f32>(x * 2.0 - 1.0, 1.0 - y * 2.0, 0.0, 1.0);
  return o;
}
@group(1) @binding(0) var SRC: texture_2d<f32>;
@group(1) @binding(1) var SRC2: texture_2d<f32>;   // 2.1: the merge circuit's circuit 2 (the same view when both read one buffer)
@fragment fn fs_present_tgt(i: FsOut) -> @location(0) vec4<f32> {
  var q = vec2<u32>(i.pos.xy);
  if (P.r1.w > 0.0) { q = vec2<u32>(floor(i.pos.xy / P.r1.w)); }   // 2.1: a display buffer that exists only at another scale (nearest)
  // draws put GS pixel x on internal pixels x * s + s / 2.. (vs_main), so the first s / 2 internal rows and columns of a picture are
  // covered by no full-screen pass (they miss the glow and the post chain): they show the first covered row / column. Nothing at scale 1.
  q = max(q, vec2<u32>(u32(P.r1.x) / 2u));
  let p = q + vec2<u32>(P.r0.xy * u32(P.r1.x));
  var c = textureLoad(SRC, p, 0);
  if (P.r2.w > 0.0) {   // 2.1: the merge circuit (the game's choice): circuit 2 under circuit 1 by ALP, where circuit 2 shows a pixel
    let s = P.r1.x; let g = floor(vec2<f32>(q) / s); let g2 = g + P.r2.xy;
    if (all(g2 >= vec2<f32>(0.0)) && all(g2 < P.r3.zw)) {
      let p2 = vec2<u32>((P.r3.xy + g2) * s + (vec2<f32>(q) - g * s));   // the same internal sub-pixel of circuit 2's GS pixel
      c = mix(textureLoad(SRC2, p2, 0), c, P.r2.z);
    }
  }
  return vec4<f32>(c.xyz, 1.0);
}
// 2.1 (kGs21Outline, BT3's native outline): SRC = the id page (a colour target: its alpha byte is the object id of the pixel). The game's outline
// palette maps an id to (id * 8) & 0xFF (0 -> 0x80) and id 0xFF (nothing) to 0; a pixel is an edge where that value differs from the pixel one GS
// pixel to the right or below (the game's two shifted reads), and the line spreads one GS line up and down at 0x30 / 0x80 as the game's
// two shifted read-backs did. Output: the darkening 0x64 * Ad / 128 for hardware reverse subtraction (P.r1.y = strength), alpha 0x80 (the
// game's last fill writes it).
fn ol_c(p: vec2<i32>) -> u32 {
  let d = vec2<i32>(textureDimensions(SRC)) - vec2<i32>(1);
  let id = u32(round(textureLoad(SRC, vec2<u32>(clamp(p, vec2<i32>(0), d)), 0).w * 255.0));
  if (id == 255u) { return 0u; }
  let c = (id << 3u) & 0xFFu;
  return select(c, 0x80u, c == 0u);
}
fn ol_e(p: vec2<i32>, s: i32) -> bool { let c = ol_c(p); return c != ol_c(p + vec2<i32>(s, 0)) || c != ol_c(p + vec2<i32>(0, s)); }
// 2.1 (kGs21Fog, BT3's native depth tone): SRC = the id page (alpha byte = the depth/id byte the game's table reads), SRC2 = the half-size copy
// of the frame (its work page), FOGT = the table's 256 alpha bytes (4 to a word). Output the copy with weight table / 128 (clamped) for hardware
// blending over the frame (RGB only). P.r1: x the frame's scale, z, w the work page's size in GS pixels.
@group(0) @binding(3) var<uniform> FOGT: array<vec4<u32>, 16>;
@group(1) @binding(2) var SMPL: sampler;
@fragment fn fs_fog(i: FsOut) -> @location(0) vec4<f32> {
  let d = vec2<i32>(textureDimensions(SRC)) - vec2<i32>(1);
  let id = u32(round(textureLoad(SRC, vec2<u32>(clamp(vec2<i32>(i.pos.xy), vec2<i32>(0), d)), 0).w * 255.0));
  let w4 = FOGT[id >> 4u]; let wd = select(select(select(w4.x, w4.y, ((id >> 2u) & 3u) == 1u), w4.z, ((id >> 2u) & 3u) == 2u), w4.w, ((id >> 2u) & 3u) == 3u);
  let a = f32((wd >> ((id & 3u) * 8u)) & 0xFFu);
  let uv = (i.pos.xy / P.r1.x) * 0.5 / P.r1.zw;
  let c = textureSampleLevel(SRC2, SMPL, uv, 0.0);
  return vec4<f32>(c.xyz, min(a / 128.0, 1.0));
}
@fragment fn fs_outline(i: FsOut) -> @location(0) vec4<f32> {
  let s = max(i32(P.r1.x), 1); let p = vec2<i32>(i.pos.xy);
  let here = ol_c(p);
  let edge = here > ol_c(p + vec2<i32>(s, 0)) || here > ol_c(p - vec2<i32>(s, 0)) ||
             here > ol_c(p + vec2<i32>(0, s)) || here > ol_c(p - vec2<i32>(0, s));
  return vec4<f32>(vec3<f32>(select(0.0, 100.0 / 255.0 * P.r1.y, edge)), 128.0 / 255.0);
}
@fragment fn fs_present_lm(i: FsOut) -> @location(0) vec4<f32> {
  let gx = u32(i.pos.x / P.r1.x); let gy = u32(i.pos.y / P.r1.x);
  let psm = P.r0.z; let bp = P.r0.w & 0xFFFFu; let bw = P.r0.w >> 16u;
  let v = read_px_ro(psm, bp, bw, (P.r0.x + gx) & 2047u, (P.r0.y + gy) & 2047u);
  var c: vec4<u32>;
  if (st_of(psm) >= 2u && st_of(psm) <= 5u) { c = expand16(v, 0x80u, 0x80u, 0u); } else { c = unpack4(v); }
  return vec4<f32>(vec3<f32>(c.xyz) / 255.0, 1.0);
}
struct DepthOut { @builtin(frag_depth) d: f32 }
@fragment fn fs_load_depth(i: FsOut) -> DepthOut {   // P.r0.z = Z psm, r0.w = bp | bw<<16, r1.x = scale, r1.y = depth scale
  let gx = u32(i.pos.x / P.r1.x); let gy = u32(i.pos.y / P.r1.x);
  let v = read_px_ro(P.r0.z, P.r0.w & 0xFFFFu, P.r0.w >> 16u, gx, gy);
  var o: DepthOut; o.d = min(f32(v) * P.r1.y, 1.0); return o;
}

// 2.2 (kGs21DepthAlias): a depth target takes the stored words of its colour twin (the same GS buffer drawn as a picture with a Z24 / Z32
// FRAME): P.r1.x = colour scale / depth scale, r1.y = 1 / depth range, r0.z = 1 for Z32 (the alpha byte is the top byte of the word)
@fragment fn fs_depth_from_colour(i: FsOut) -> DepthOut {
  let size = vec2<i32>(textureDimensions(SRC));
  let p = clamp(vec2<i32>(floor(i.pos.xy * P.r1.x)), vec2<i32>(0), size - vec2<i32>(1));
  let c = vec4<u32>(round(textureLoad(SRC, p, 0) * 255.0));
  var w = c.x | (c.y << 8u) | (c.z << 16u);
  if (P.r0.z == 1u) { w = w | (c.w << 24u); }
  var o: DepthOut; o.d = min(f32(w) * P.r1.y, 1.0); return o;
}

// 2.1 (kGs21Blur): the game's glow blur run as one pass. BLURW[0..3] the x weights, [4..7] the y weights (16 each), [8] = first tap's offset
// in x and y (source pixels), taps in x, taps in y; [9] = x: the source alpha is kept (TCC), y z: the last source pixel in x and y.
@group(0) @binding(4) var<uniform> BLURW: array<vec4<f32>, 10>;
@fragment fn fs_bt3_blur(i: FsOut) -> @location(0) vec4<f32> {
  let lim = vec2<i32>(i32(BLURW[9].y), i32(BLURW[9].z));
  let q = vec2<i32>(i.pos.xy) + vec2<i32>(i32(BLURW[8].x), i32(BLURW[8].y));
  let nx = i32(BLURW[8].z); let ny = i32(BLURW[8].w);
  var acc = vec4<f32>(0.0);
  for (var b = 0; b < ny; b++) {
    let wy = BLURW[4 + b / 4][b % 4];
    for (var a = 0; a < nx; a++) {
      acc += textureLoad(SRC, clamp(q + vec2<i32>(a, b), vec2<i32>(0), lim), 0) * (BLURW[a / 4][a % 4] * wy);
    }
  }
  if (BLURW[9].x == 0.0) { acc.a = 128.0 / 255.0; }
  return acc;
}
// 2.2 (kGs22NativeGlow): one pass of the native glow. GLOW[0] = x: taps, y: the alpha stored, z: 1 / target scale; [1] = x y: source pixels per target
// pixel, z w: 1 / the source size; [2] = the source pixels a tap may read (x0 y0 x1 y1, centres); [3..] = a tap: x y = its offset in source pixels, z = weight.
// A tap reads the source through the bilinear filter at (target pixel centre * [1].xy + tap.xy).
@group(0) @binding(5) var<uniform> GLOW: array<vec4<f32>, 36>;
@fragment fn fs_un5_glow(i: FsOut) -> @location(0) vec4<f32> {
  let n = i32(GLOW[0].x); let c = i.pos.xy * GLOW[0].z * GLOW[1].xy;
  var acc = vec3<f32>(0.0);
  for (var k = 0; k < n; k++) {
    let t = GLOW[3 + k];
    acc += textureSampleLevel(SRC, SMPL, clamp(c + t.xy, GLOW[2].xy, GLOW[2].zw) * GLOW[1].zw, 0.0).rgb * t.z;
  }
  return vec4<f32>(acc, GLOW[0].y);
}
)WGSL";

// ---------------------------------------------------------------- compute module (local memory kernels)
inline constexpr const char* kGsWgslCompute = R"WGSL(
struct Job { j0: vec4<u32>, j1: vec4<u32>, j2: vec4<f32> }
// j0: x psm, y bp | bw<<16, z width, w height (GS pixels) ; j1: x ta0|ta1<<8|aem<<16, y slot | csa<<16 | cpsm<<24 | t8<<25, z prev slot, w flags ; j2: x scale, y depth scale (z * j2.y = depth), z inverse
@group(0) @binding(0) var<uniform> J: Job;
@group(0) @binding(1) var<storage, read_write> LM: array<atomic<u32>>;
@group(0) @binding(2) var<storage, read> PT: array<u32>;
@group(0) @binding(3) var<storage, read> OWN: array<u32>;          // 512-bit page mask: resolve writes only pages this target owns
@group(0) @binding(4) var<storage, read_write> PALW: array<atomic<u32>>;

fn rd_word(a: u32) -> u32 { return atomicLoad(&LM[a >> 2u]); }
fn read_px(psm: u32, bp: u32, bw: u32, x: u32, y: u32) -> u32 {
  let s = st_of(psm);
  let a = gs_addr(s, bp, bw, x & 2047u, y & 2047u);
  if (s <= 1u) {
    let v = rd_word(a);
    switch psm {
      case 0x01u, 0x31u: { return v & 0xFFFFFFu; }
      case 0x1Bu: { return v >> 24u; }
      case 0x24u: { return (v >> 24u) & 15u; }
      case 0x2Cu: { return v >> 28u; }
      default: { return v; }
    }
  }
  if (s == 6u) { return (rd_word(a) >> ((a & 3u) * 8u)) & 0xFFu; }
  if (s == 7u) { let b = a >> 1u; return (rd_word(b) >> ((b & 3u) * 8u + (a & 1u) * 4u)) & 15u; }
  return (rd_word(a) >> ((a & 2u) * 8u)) & 0xFFFFu;
}
fn owned(a: u32) -> bool { let p = (a >> 13u) & 511u; return ((OWN[p >> 5u] >> (p & 31u)) & 1u) != 0u; }
// stores the bits of v selected by `bits` (in the word's layout) at byte address a (word aligned for 32-bit, halfword for 16-bit)
fn put_bits(a: u32, v: u32, bits: u32) {
  let w = a >> 2u;
  if (bits == 0xFFFFFFFFu) { atomicStore(&LM[w], v); return; }
  // GS run 4: store_diff pattern from ps2-native-recomp gs.wgsl (MIT, exoteric33/ps2-native-recomp): flip only the bits that change, one
  // atomic, none when nothing changes (writers of one word own disjoint bit ranges, so XOR of their own bits is exact)
  let flip = (atomicLoad(&LM[w]) ^ v) & bits;
  if (flip != 0u) { atomicXor(&LM[w], flip); }
}
fn write_px(psm: u32, bp: u32, bw: u32, x: u32, y: u32, v: u32) {
  let s = st_of(psm);
  let a = gs_addr(s, bp, bw, x, y);
  if (!owned(a)) { return; }
  if (s <= 1u) {
    switch psm {
      case 0x01u, 0x31u: { put_bits(a, v, 0x00FFFFFFu); }
      default: { put_bits(a, v, 0xFFFFFFFFu); }
    }
    return;
  }
  let sh = (a & 2u) * 8u;
  put_bits(a, (v & 0xFFFFu) << sh, 0xFFFFu << sh);
}

@group(1) @binding(0) var TGT: texture_2d<f32>;
@group(1) @binding(1) var TGTD: texture_depth_2d;
@group(1) @binding(2) var OUTC: texture_storage_2d<rgba8unorm, write>;
@group(1) @binding(3) var OUTU: texture_storage_2d<rgba8uint, write>;
@group(1) @binding(4) var OUTI: texture_storage_2d<r32uint, write>;

fn stored_rgba(psm: u32, v: u32) -> vec4<u32> {   // how a target texture holds a pixel of `psm` (CT16: 5-bit channels << 3 + alpha bit as 0x80)
  let s = st_of(psm);
  if (s >= 2u && s <= 5u) { return vec4<u32>((v & 31u) << 3u, ((v >> 5u) & 31u) << 3u, ((v >> 10u) & 31u) << 3u, select(0u, 0x80u, (v & 0x8000u) != 0u)); }
  return unpack4(v);
}
// local memory -> colour target (whole target, at its scale). CT24 keeps the stored upper byte in alpha (written back unchanged).
@compute @workgroup_size(8, 8) fn cs_load_color(@builtin(global_invocation_id) g: vec3<u32>) {
  let dim = textureDimensions(OUTC);
  if (g.x >= dim.x || g.y >= dim.y) { return; }
  let s = J.j2.x;
  let x = u32(f32(g.x) / s); let y = u32(f32(g.y) / s);
  let psm = J.j0.x; let bp = J.j0.y & 0xFFFFu; let bw = J.j0.y >> 16u;
  var v: u32;
  if (psm == 0x01u) { v = read_px(0x00u, bp, bw, x, y); } else { v = read_px(psm, bp, bw, x, y); }
  textureStore(OUTC, g.xy, vec4<f32>(stored_rgba(psm, v)) / 255.0);
}
// colour target -> local memory (owned pages only), sampling the top-left GPU pixel of each GS pixel
@compute @workgroup_size(8, 8) fn cs_resolve_color(@builtin(global_invocation_id) g0: vec3<u32>) {
  let g = vec3<u32>(g0.xy + J.j1.xy, 0u);   // GS run 5: dispatch origin (page bbox)
  if (g.x >= J.j0.z || g.y >= J.j0.w) { return; }
  let s = J.j2.x;
  let c = vec4<u32>(round(textureLoad(TGT, vec2<u32>(u32(f32(g.x) * s), u32(f32(g.y) * s)), 0) * 255.0));
  let psm = J.j0.x; let st = st_of(psm);
  var v: u32;
  if (st >= 2u && st <= 5u) { v = (c.x >> 3u) | ((c.y >> 3u) << 5u) | ((c.z >> 3u) << 10u) | select(0u, 0x8000u, c.w >= 0x80u); }
  else { v = pack4(c); }
  write_px(psm, J.j0.y & 0xFFFFu, J.j0.y >> 16u, g.x, g.y, v);
}
@compute @workgroup_size(8, 8) fn cs_resolve_depth(@builtin(global_invocation_id) g0: vec3<u32>) {
  let g = vec3<u32>(g0.xy + J.j1.xy, 0u);   // GS run 5: dispatch origin (page bbox)
  if (g.x >= J.j0.z || g.y >= J.j0.w) { return; }
  let s = J.j2.x;
  let d = textureLoad(TGTD, vec2<u32>(u32(f32(g.x) * s), u32(f32(g.y) * s)), 0);
  let z = u32(min(floor(d * J.j2.z), 4294967040.0));
  write_px(J.j0.x, J.j0.y & 0xFFFFu, J.j0.y >> 16u, g.x, g.y, z);
}
// GS run 3: host->local transfer bits merged into a page whose newest copy is on the GPU (no download stall). OWN = [data 2048 words][mask 2048 words].
@compute @workgroup_size(256) fn cs_merge(@builtin(global_invocation_id) g: vec3<u32>) {
  _ = PT[0];   // (the shared bind group carries the page tables)
  let w = g.x; if (w >= 2048u) { return; }
  let m = OWN[2048u + w]; if (m == 0u) { return; }
  let a = J.j0.x * 2048u + w;
  if (m == 0xFFFFFFFFu) { atomicStore(&LM[a], OWN[w]); return; }
  atomicAnd(&LM[a], ~m); atomicOr(&LM[a], OWN[w] & m);
}
// texture decode from local memory (the reinterpret path: any PSM over any page, incl. PSMT8H over a Z page). Indexed -> OUTI.
@compute @workgroup_size(8, 8) fn cs_decode(@builtin(global_invocation_id) g: vec3<u32>) {
  if (g.x >= J.j0.z || g.y >= J.j0.w) { return; }
  let psm = J.j0.x; let bp = J.j0.y & 0xFFFFu; let bw = J.j0.y >> 16u;
  let v = read_px(psm, bp, bw, g.x, g.y);
  let s = st_of(psm);
  if (psm == 0x13u || psm == 0x14u || psm == 0x1Bu || psm == 0x24u || psm == 0x2Cu) { textureStore(OUTI, g.xy, vec4<u32>(v, 0u, 0u, 0u)); return; }
  let ta0 = J.j1.x & 255u; let ta1 = (J.j1.x >> 8u) & 255u; let aem = (J.j1.x >> 16u) & 1u;
  var c: vec4<u32>;
  if (s >= 2u && s <= 5u) { c = expand16(v, ta0, ta1, aem); }
  else if (psm == 0x01u || psm == 0x31u) { c = vec4<u32>(unpack4(v).xyz, select(ta0, 0u, aem != 0u && v == 0u)); }
  else { c = unpack4(v); }
  textureStore(OUTU, g.xy, c);
}
// CLUT buffer load from local memory into palette slot j1.y (the previous slot was copied in first): gs_core.cpp load_clut()
fn csm1(i: u32) -> u32 { let sub = i & 0x18u; if (sub == 0x08u || sub == 0x10u) { return i ^ 0x18u; } return i; }
fn put_hw(slot: u32, k: u32, v: u32) {
  let w = slot * 256u + ((k & 511u) >> 1u); let sh = (k & 1u) * 16u;
  atomicAnd(&PALW[w], ~(0xFFFFu << sh)); atomicOr(&PALW[w], (v & 0xFFFFu) << sh);
}
@compute @workgroup_size(256) fn cs_clut_load(@builtin(local_invocation_index) j: u32) {
  let slot = J.j1.y & 0xFFFFu; let prev = J.j1.z;
  atomicStore(&PALW[slot * 256u + j], atomicLoad(&PALW[prev * 256u + j]));   // the CLUT buffer carries over, then this load
  storageBarrier();
  let t8 = (J.j1.y >> 25u) & 1u; let n = select(16u, 256u, t8 != 0u);
  if (j >= n) { return; }
  let cpsm = J.j0.x; let cbp = J.j0.y & 0xFFFFu; let csa = (J.j1.y >> 16u) & 31u;
  var x = j & 7u; var y = j >> 3u; if (t8 != 0u) { x = j & 15u; y = j >> 4u; }
  let v = read_px(cpsm, cbp, 1u, x, y);
  var i = j; if (t8 != 0u) { i = csm1(j); }
  if (cpsm == 0x00u) {
    let sl = (select(csa & 15u, 0u, t8 != 0u) * 16u + i) & 255u;
    put_hw(slot, sl, v & 0xFFFFu); put_hw(slot, 256u + sl, v >> 16u);
  } else {
    put_hw(slot, (csa * 16u + i) & 511u, v);
  }
}
)WGSL";

// ---------------------------------------------------------------- GS run 4: dual-source single-pass alpha (module = enable line + common + render + this)
inline constexpr const char* kGsWgslDualEnable = "enable dual_source_blending;\n";
inline constexpr const char* kGsWgslDual = R"WGSL(
struct DsOut { @location(0) @blend_src(0) c: vec4<f32>, @location(0) @blend_src(1) f: vec4<f32> }
// one pass instead of colour (As factor) + alpha-only: blend factor = src1.a = min(As, 128)/128, the alpha byte = src0.a (blend One/Zero)
@fragment fn fs_main_ds(i: VOut) -> DsOut {
  let c = shade_frag(i);
  alpha_gate(c.w);
  let fl = flags();
  var a = c.w; if ((fl & 128u) != 0u) { a = a | 0x80u; }
  msb_gate(a);
  let o = quant(vec4<u32>(c.xyz, a));
  var r: DsOut; r.c = vec4<f32>(o) / 255.0; r.f = vec4<f32>(f32(min(c.w, 128u)) / 128.0);
  return r;
}
)WGSL";

// BT3-only dual-source entry; the shipped games retain kGsWgslDual verbatim.
inline constexpr const char* kGsWgslDual21 = R"WGSL(
struct DsOut { @location(0) @blend_src(0) c: vec4<f32>, @location(0) @blend_src(1) f: vec4<f32> }
// one pass instead of colour (As factor) + alpha-only: blend factor = src1.a = min(As, 128)/128, the alpha byte = src0.a (blend One/Zero)
@fragment fn fs_main_ds(i: VOut) -> DsOut {
  native_date_gate(i);
  let c = shade_frag(i);
  alpha_gate(c.w);
  let fl = flags();
  var a = c.w; if ((fl & 128u) != 0u) { a = a | 0x80u; }
  msb_gate(a);
  let o = quant(vec4<u32>(c.xyz, a));
  var r: DsOut; r.c = vec4<f32>(o) / 255.0; r.f = vec4<f32>(f32(min(c.w, 128u)) / 128.0);
  return r;
}
)WGSL";

// ---------------------------------------------------------------- GS run 4: stencil fill (stencil = alpha MSB of a colour target)
inline constexpr const char* kGsWgslFill = R"WGSL(
@group(0) @binding(0) var FSRC: texture_2d<f32>;
@vertex fn vs_fill(@builtin(vertex_index) vi: u32) -> @builtin(position) vec4<f32> {
  let x = f32((vi << 1u) & 2u) * 2.0 - 1.0; let y = f32(vi & 2u) * 2.0 - 1.0;
  return vec4<f32>(x, y, 0.0, 1.0);
}
@fragment fn fs_fill(@builtin(position) p: vec4<f32>) {
  let a = u32(round(textureLoad(FSRC, vec2<i32>(p.xy), 0).w * 255.0));
  if (a < 0x80u) { discard; }
}
)WGSL";

}  // namespace nimbus::gscore
