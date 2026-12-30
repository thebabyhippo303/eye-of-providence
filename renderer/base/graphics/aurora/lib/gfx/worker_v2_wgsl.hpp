// APIS Worker V2 Real-Time Dawn WebGPU Compute Shaders
// One unified WGSL source: native F16 storage + FP32 accumulation when ShaderF16 is present,
// automatically lowered to pure FP32 at pipeline creation if a GPU lacks ShaderF16.
#pragma once

namespace aurora::gfx::worker_v2_rt {

inline constexpr const char* kCommonWgsl = R"WGSL(
enable f16;

struct Params {
  w: u32,
  h: u32,
  zw: u32,
  zh: u32,
  qw: u32,
  qh: u32,
  c_in: u32,     // in vec4 units (or scalar where noted)
  c_out: u32,    // in vec4 units
  k_size: u32,
  bu: u32,
  bv: u32,
  ak: u32,       // 0=opaque, 1=cutout, 2=smooth, 4=const_alpha, 5=thresh
  is_const_a: u32,
  active_blk: u32,
  ox: u32,
  oy: u32,
  w_off: u32,    // offset in wt4 (vec4<f16>)
  b_off: u32,
  g_off: u32,
  act_off: u32,
  adaln_off: u32, // offset in adaln4 (vec4<f16>): [scale(C4), shift(C4), gate(C4)]
  flag0: u32,     // Look shift (0 or 4), or extra mode
  m0_bits: u32,
  m1_bits: u32,
  demod_w_bits: u32,
  blind_blk_bits: u32,
  px0_bits: u32,
  px1_bits: u32,
  px2_bits: u32,
  px3_bits: u32,
  py0_bits: u32,
  py1_bits: u32,
  py2_bits: u32,
  py3_bits: u32,
  extra0: u32,
  extra1: u32,
};

fn border_idx(i: i32, n: i32, mode: u32) -> i32 {
  if (mode == 0u) {
    return clamp(i, 0, n - 1);
  } else if (mode == 1u) {
    let r = i % n;
    return select(r, r + n, r < 0);
  } else {
    if (n <= 1) { return 0; }
    let p = 2 * n;
    var r = i % p;
    if (r < 0) { r += p; }
    return select(p - 1 - r, r, r < n);
  }
}

fn silu4(x: vec4<f32>) -> vec4<f32> { return x / (vec4<f32>(1.0) + exp(-x)); }
fn sigmoid_f(x: f32) -> f32 { return 1.0 / (1.0 + exp(-x)); }
fn luma_rgb(rgb: vec3<f32>) -> f32 { return (rgb.r + 2.0 * rgb.g + rgb.b) * 0.25; }
)WGSL";

// 1. Stem prep: computes exact QueenV2/WorkerV2 shape28 (padded to 32 = 8 vec4<f16>) + FP32 v[8, 3]
// Dispatch: (ceil(W/8), ceil(H/8), 1)
inline constexpr const char* kStemPrepWgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var src_tex: texture_2d<f32>;
@group(0) @binding(2) var<storage, read_write> out_shape: array<vec4<f16>>;
@group(0) @binding(3) var<storage, read_write> out_v: array<f32>;

fn load_art(ix: i32, iy: i32, see_cutout: bool) -> vec4<f32> {
  let bx = border_idx(ix, i32(u.w), u.bu);
  let by = border_idx(iy, i32(u.h), u.bv);
  let p = textureLoad(src_tex, vec2<i32>(bx, by), 0);
  if (see_cutout && p.a <= (1.0 / 255.0)) {
    return vec4<f32>(0.0, 0.0, 0.0, p.a);
  }
  return p;
}

@compute @workgroup_size(8, 8, 1)
fn main(@builtin(global_invocation_id) gid: vec3<u32>) {
  if (gid.x >= u.w || gid.y >= u.h) { return; }
  let x = i32(gid.x);
  let y = i32(gid.y);
  let see_cutout = (u.ak == 1u) || (u.ak == 2u);

  let offs = array<vec2<i32>, 9>(
    vec2<i32>(0, 0),
    vec2<i32>(-1, -1), vec2<i32>(0, -1), vec2<i32>(1, -1),
    vec2<i32>(-1,  0),                   vec2<i32>(1,  0),
    vec2<i32>(-1,  1), vec2<i32>(0,  1), vec2<i32>(1,  1)
  );
  var n9: array<vec4<f32>, 9>;
  var y9: array<f32, 9>;
  for (var k: u32 = 0u; k < 9u; k += 1u) {
    n9[k] = load_art(x + offs[k].x, y + offs[k].y, see_cutout);
    y9[k] = luma_rgb(n9[k].rgb);
  }

  let void_c = see_cutout && (n9[0].a <= (1.0 / 255.0));
  var v: array<vec3<f32>, 8>;
  let vbase = (gid.y * u.w + gid.x) * 24u;
  for (var j: u32 = 0u; j < 8u; j += 1u) {
    let dead = void_c || (see_cutout && (n9[j + 1u].a <= (1.0 / 255.0)));
    let dv = select(n9[j + 1u].rgb - n9[0].rgb, vec3<f32>(0.0), dead);
    v[j] = dv;
    out_v[vbase + j * 3u + 0u] = dv.r;
    out_v[vbase + j * 3u + 1u] = dv.g;
    out_v[vbase + j * 3u + 2u] = dv.b;
  }

  var ymin = y9[0]; var ymax = y9[0];
  for (var k: u32 = 1u; k < 9u; k += 1u) {
    ymin = min(ymin, y9[k]); ymax = max(ymax, y9[k]);
  }

  // phase4: if active_blk==1 -> known gc_phase at (0,0), else soft_phase from BlindBlockPhaseDetector!
  var ph4 = vec4<f32>(0.0);
  if (u.active_blk != 0u) {
    ph4 = vec4<f32>(
      f32(gid.x & 1u), f32((gid.x >> 1u) & 1u),
      f32(gid.y & 1u), f32((gid.y >> 1u) & 1u)
    );
  } else {
    let px = array<f32, 4>(bitcast<f32>(u.px0_bits), bitcast<f32>(u.px1_bits), bitcast<f32>(u.px2_bits), bitcast<f32>(u.px3_bits));
    let py = array<f32, 4>(bitcast<f32>(u.py0_bits), bitcast<f32>(u.py1_bits), bitcast<f32>(u.py2_bits), bitcast<f32>(u.py3_bits));
    let bb = bitcast<f32>(u.blind_blk_bits);
    for (var p: u32 = 0u; p < 4u; p += 1u) {
      let cx = (gid.x + p) & 3u;
      let cy = (gid.y + p) & 3u;
      ph4.x += px[p] * f32(cx & 1u);
      ph4.y += px[p] * f32((cx >> 1u) & 1u);
      ph4.z += py[p] * f32(cy & 1u);
      ph4.w += py[p] * f32((cy >> 1u) & 1u);
    }
    ph4 *= bb;
  }

  let sb = (gid.y * u.w + gid.x) * 8u;
  out_shape[sb + 0u] = vec4<f16>(vec4<f32>(y9[1] - y9[0], y9[2] - y9[0], y9[3] - y9[0], y9[4] - y9[0]));
  out_shape[sb + 1u] = vec4<f16>(vec4<f32>(y9[5] - y9[0], y9[6] - y9[0], y9[7] - y9[0], y9[8] - y9[0]));
  out_shape[sb + 2u] = vec4<f16>(vec4<f32>(n9[1].a - n9[0].a, n9[2].a - n9[0].a, n9[3].a - n9[0].a, n9[4].a - n9[0].a));
  out_shape[sb + 3u] = vec4<f16>(vec4<f32>(n9[5].a - n9[0].a, n9[6].a - n9[0].a, n9[7].a - n9[0].a, n9[8].a - n9[0].a));
  out_shape[sb + 4u] = vec4<f16>(vec4<f32>(dot(v[0], v[7]), dot(v[1], v[6]), dot(v[2], v[5]), dot(v[3], v[4])));
  out_shape[sb + 5u] = vec4<f16>(vec4<f32>(ymax - ymin, y9[0], n9[0].a, select(0.0, 1.0, u.active_blk != 0u)));
  out_shape[sb + 6u] = vec4<f16>(ph4);
  out_shape[sb + 7u] = vec4<f16>(vec4<f32>(0.0)); // 4 zero-pad channels so ic=32 (8 vec4)
}
)WGSL";

// 2. Stem conv: 3x3 (32 -> 64) + PReLU + phase_table * demod_weight
// V4 L2-tuned @workgroup_size(4, 4, 4), 18x6 tile = 6.9 KB, 4 oc4 slices/WG -> gz = 4 (16 oc4 = 64 ch)
// Weight layout: [oc4=0..15][tap=0..8][ic=0..31]
// Dispatch: (ceil(W/16), ceil(H/4), 4)
inline constexpr const char* kStemConvWgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt4: array<vec4<f16>>;
@group(0) @binding(2) var<storage, read> adaln4: array<vec4<f16>>;
@group(0) @binding(3) var<storage, read> in_a: array<vec4<f16>>;
@group(0) @binding(4) var<storage, read> in_b: array<vec4<f16>>;
@group(0) @binding(5) var<storage, read_write> out_a: array<vec4<f16>>;
@group(0) @binding(6) var<storage, read_write> out_b: array<vec4<f16>>;

var<workgroup> sh_tile: array<vec4<f16>, 864>; // 18x6 * 8 vec4 = 6,912 B

@compute @workgroup_size(4, 4, 4)
fn main(@builtin(local_invocation_id) lid: vec3<u32>,
        @builtin(workgroup_id) wid: vec3<u32>) {
  let tid = (lid.z * 4u + lid.y) * 4u + lid.x;
  let bx0 = i32(wid.x * 16u) - 1;
  let by0 = i32(wid.y * 4u) - 1;
  for (var idx: u32 = tid; idx < 108u; idx += 64u) {
    let ty = idx / 18u;
    let tx = idx - ty * 18u;
    let iy = u32(border_idx(by0 + i32(ty), i32(u.h), u.bv));
    let ix = u32(border_idx(bx0 + i32(tx), i32(u.w), u.bu));
    let ib = (iy * u.w + ix) * 8u;
    let tb = idx * 8u;
    sh_tile[tb + 0u] = in_a[ib + 0u]; sh_tile[tb + 1u] = in_a[ib + 1u];
    sh_tile[tb + 2u] = in_a[ib + 2u]; sh_tile[tb + 3u] = in_a[ib + 3u];
    sh_tile[tb + 4u] = in_a[ib + 4u]; sh_tile[tb + 5u] = in_a[ib + 5u];
    sh_tile[tb + 6u] = in_a[ib + 6u]; sh_tile[tb + 7u] = in_a[ib + 7u];
  }
  workgroupBarrier();

  let gy = wid.y * 4u + lid.y;
  let gx0 = wid.x * 16u + lid.x * 4u;
  if (gy >= u.h || gx0 >= u.w) { return; }

  let oc4 = wid.z * 4u + lid.z; // 0..15
  let b = vec4<f32>(wt4[u.b_off + oc4]);
  var p0 = b; var p1 = b; var p2 = b; var p3 = b;

  let lx0 = lid.x * 4u;
  let w_oc = u.w_off + oc4 * 288u; // 9 taps * 32 ic
  for (var ky: u32 = 0u; ky < 3u; ky += 1u) {
    let row_b = (lid.y + ky) * 18u + lx0;
    for (var kx: u32 = 0u; kx < 3u; kx += 1u) {
      let t0 = (row_b + kx) * 8u;
      let w_t = w_oc + (ky * 3u + kx) * 32u;
      for (var k: u32 = 0u; k < 8u; k += 1u) {
        let x0 = vec4<f32>(sh_tile[t0 + k]);
        let x1 = vec4<f32>(sh_tile[t0 + 8u + k]);
        let x2 = vec4<f32>(sh_tile[t0 + 16u + k]);
        let x3 = vec4<f32>(sh_tile[t0 + 24u + k]);
        let wb = w_t + k * 4u;
        let w0 = vec4<f32>(wt4[wb + 0u]);
        p0 = fma(vec4<f32>(x0.x), w0, p0); p1 = fma(vec4<f32>(x1.x), w0, p1);
        p2 = fma(vec4<f32>(x2.x), w0, p2); p3 = fma(vec4<f32>(x3.x), w0, p3);
        let w1 = vec4<f32>(wt4[wb + 1u]);
        p0 = fma(vec4<f32>(x0.y), w1, p0); p1 = fma(vec4<f32>(x1.y), w1, p1);
        p2 = fma(vec4<f32>(x2.y), w1, p2); p3 = fma(vec4<f32>(x3.y), w1, p3);
        let w2 = vec4<f32>(wt4[wb + 2u]);
        p0 = fma(vec4<f32>(x0.z), w2, p0); p1 = fma(vec4<f32>(x1.z), w2, p1);
        p2 = fma(vec4<f32>(x2.z), w2, p2); p3 = fma(vec4<f32>(x3.z), w2, p3);
        let w3 = vec4<f32>(wt4[wb + 3u]);
        p0 = fma(vec4<f32>(x0.w), w3, p0); p1 = fma(vec4<f32>(x1.w), w3, p1);
        p2 = fma(vec4<f32>(x2.w), w3, p2); p3 = fma(vec4<f32>(x3.w), w3, p3);
      }
    }
  }

  let sl = vec4<f32>(wt4[u.act_off + oc4]);
  let dw = bitcast<f32>(u.demod_w_bits);
  let z0 = vec4<f32>(0.0);
  let py_off = ((gy + u.oy) & 3u) * 4u;
  let row_o = gy * u.w;
  out_a[(row_o + gx0) * 16u + oc4] = vec4<f16>(select(p0 * sl, p0, p0 >= z0) + vec4<f32>(wt4[u.g_off + (py_off + ((gx0 + u.ox) & 3u)) * 16u + oc4]) * dw);
  if (gx0 + 1u < u.w) { out_a[(row_o + gx0 + 1u) * 16u + oc4] = vec4<f16>(select(p1 * sl, p1, p1 >= z0) + vec4<f32>(wt4[u.g_off + (py_off + ((gx0 + 1u + u.ox) & 3u)) * 16u + oc4]) * dw); }
  if (gx0 + 2u < u.w) { out_a[(row_o + gx0 + 2u) * 16u + oc4] = vec4<f16>(select(p2 * sl, p2, p2 >= z0) + vec4<f32>(wt4[u.g_off + (py_off + ((gx0 + 2u + u.ox) & 3u)) * 16u + oc4]) * dw); }
  if (gx0 + 3u < u.w) { out_a[(row_o + gx0 + 3u) * 16u + oc4] = vec4<f16>(select(p3 * sl, p3, p3 >= z0) + vec4<f32>(wt4[u.g_off + (py_off + ((gx0 + 3u + u.ox) & 3u)) * 16u + oc4]) * dw); }
}
)WGSL";

// 2a. StemCodecDemod1x Step 1: AdaLN norm (in_a[64] -> out_a[64])
// adaln4[adaln_off + 0..15] = eff_scale, [16..31] = shift
// Dispatch: (ceil(W/8), ceil(H/8), 1)
inline constexpr const char* kDemodAdalnWgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt4: array<vec4<f16>>;
@group(0) @binding(2) var<storage, read> adaln4: array<vec4<f16>>;
@group(0) @binding(3) var<storage, read> in_a: array<vec4<f16>>;
@group(0) @binding(4) var<storage, read> in_b: array<vec4<f16>>;
@group(0) @binding(5) var<storage, read_write> out_a: array<vec4<f16>>;
@group(0) @binding(6) var<storage, read_write> out_b: array<vec4<f16>>;

@compute @workgroup_size(8, 8, 1)
fn main(@builtin(global_invocation_id) gid: vec3<u32>) {
  if (gid.x >= u.w || gid.y >= u.h) { return; }
  let base = (gid.y * u.w + gid.x) * 16u;
  var sq: f32 = 0.0;
  for (var k: u32 = 0u; k < 16u; k += 1u) {
    let v = vec4<f32>(in_a[base + k]);
    sq += dot(v, v);
  }
  let rms = inverseSqrt(sq / 64.0 + 1e-5);
  let sc_o = u.adaln_off;
  let sh_o = u.adaln_off + 16u;
  for (var k: u32 = 0u; k < 16u; k += 1u) {
    let v = vec4<f32>(in_a[base + k]) * rms;
    out_a[base + k] = vec4<f16>(fma(v, vec4<f32>(adaln4[sc_o + k]), vec4<f32>(adaln4[sh_o + k])));
  }
}
)WGSL";

// 2b. Haar 2x2 Forward: h_in[H, W, 64] -> sub[zh, zw, 256] (64 vec4<f16>, where sub[c] = (LL, LH, HL, HH)!)
// Dispatch: (ceil(zw/8), ceil(zh/8), 1)
inline constexpr const char* kHaarFwdWgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt4: array<vec4<f16>>;
@group(0) @binding(2) var<storage, read> adaln4: array<vec4<f16>>;
@group(0) @binding(3) var<storage, read> in_a: array<vec4<f16>>;
@group(0) @binding(4) var<storage, read> in_b: array<vec4<f16>>;
@group(0) @binding(5) var<storage, read_write> out_a: array<vec4<f16>>;
@group(0) @binding(6) var<storage, read_write> out_b: array<vec4<f16>>;

@compute @workgroup_size(8, 8, 1)
fn main(@builtin(global_invocation_id) gid: vec3<u32>) {
  if (gid.x >= u.zw || gid.y >= u.zh) { return; }
  let x0 = u32(border_idx(i32(gid.x * 2u),      i32(u.w), u.bu));
  let x1 = u32(border_idx(i32(gid.x * 2u + 1u), i32(u.w), u.bu));
  let y0 = u32(border_idx(i32(gid.y * 2u),      i32(u.h), u.bv));
  let y1 = u32(border_idx(i32(gid.y * 2u + 1u), i32(u.h), u.bv));
  let b00 = (y0 * u.w + x0) * 16u;
  let b01 = (y0 * u.w + x1) * 16u;
  let b10 = (y1 * u.w + x0) * 16u;
  let b11 = (y1 * u.w + x1) * 16u;
  let ob = (gid.y * u.zw + gid.x) * 64u;
  for (var k: u32 = 0u; k < 16u; k += 1u) {
    let a = vec4<f32>(in_a[b00 + k]);
    let b = vec4<f32>(in_a[b01 + k]);
    let c = vec4<f32>(in_a[b10 + k]);
    let d = vec4<f32>(in_a[b11 + k]);
    let ll = (a + b + c + d) * 0.5;
    let lh = (a - b + c - d) * 0.5;
    let hl = (a + b - c - d) * 0.5;
    let hh = (a - b - c + d) * 0.5;
    let co = ob + k * 4u;
    out_a[co + 0u] = vec4<f16>(vec4<f32>(ll.x, lh.x, hl.x, hh.x));
    out_a[co + 1u] = vec4<f16>(vec4<f32>(ll.y, lh.y, hl.y, hh.y));
    out_a[co + 2u] = vec4<f16>(vec4<f32>(ll.z, lh.z, hl.z, hh.z));
    out_a[co + 3u] = vec4<f16>(vec4<f32>(ll.w, lh.w, hl.w, hh.w));
  }
}
)WGSL";

// Generic fast 1x1 Conv (optional SiLU / residual add / tanh):
// u.c_in = IC/4, u.c_out = OC/4, u.flag0: 0=linear, 1=SiLU, 2=residual_add(in_b + out), 3=tanh
// Weight layout: [oc4=0..OC/4-1][ic=0..IC-1] (1 vec4 per ic)
// Dispatch: (ceil(W/8), ceil(H/4), OC/16) -> @workgroup_size(4, 4, 4) (2x1 px/thread, 4 oc4/WG, 2x weight reuse!)
inline constexpr const char* kConv1x1Wgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt4: array<vec4<f16>>;
@group(0) @binding(2) var<storage, read> adaln4: array<vec4<f16>>;
@group(0) @binding(3) var<storage, read> in_a: array<vec4<f16>>;
@group(0) @binding(4) var<storage, read> in_b: array<vec4<f16>>;
@group(0) @binding(5) var<storage, read_write> out_a: array<vec4<f16>>;
@group(0) @binding(6) var<storage, read_write> out_b: array<vec4<f16>>;

@compute @workgroup_size(4, 4, 4)
fn main(@builtin(local_invocation_id) lid: vec3<u32>,
        @builtin(workgroup_id) wid: vec3<u32>) {
  let gy = wid.y * 4u + lid.y;
  let gx0 = wid.x * 8u + lid.x * 2u;
  if (gy >= u.h || gx0 >= u.w) { return; }
  let gx1 = min(gx0 + 1u, u.w - 1u);
  let IC4 = u.c_in;
  let IC = IC4 * 4u;
  let OC4 = u.c_out;
  let oc4 = wid.z * 4u + lid.z;
  if (oc4 >= OC4) { return; }

  let b = vec4<f32>(wt4[u.b_off + oc4]);
  var a0 = b; var a1 = b;
  let ib0 = (gy * u.w + gx0) * IC4;
  let ib1 = (gy * u.w + gx1) * IC4;
  let w_oc = u.w_off + oc4 * IC;
  for (var k: u32 = 0u; k < IC4; k += 1u) {
    let x0 = vec4<f32>(in_a[ib0 + k]);
    let x1 = vec4<f32>(in_a[ib1 + k]);
    let wb = w_oc + k * 4u;
    let w0 = vec4<f32>(wt4[wb + 0u]); a0 = fma(vec4<f32>(x0.x), w0, a0); a1 = fma(vec4<f32>(x1.x), w0, a1);
    let w1 = vec4<f32>(wt4[wb + 1u]); a0 = fma(vec4<f32>(x0.y), w1, a0); a1 = fma(vec4<f32>(x1.y), w1, a1);
    let w2 = vec4<f32>(wt4[wb + 2u]); a0 = fma(vec4<f32>(x0.z), w2, a0); a1 = fma(vec4<f32>(x1.z), w2, a1);
    let w3 = vec4<f32>(wt4[wb + 3u]); a0 = fma(vec4<f32>(x0.w), w3, a0); a1 = fma(vec4<f32>(x1.w), w3, a1);
  }

  let ob0 = (gy * u.w + gx0) * OC4 + oc4;
  let ob1 = (gy * u.w + gx1) * OC4 + oc4;
  if (u.flag0 == 1u) {
    a0 = silu4(a0); a1 = silu4(a1);
  } else if (u.flag0 == 2u) {
    a0 += vec4<f32>(in_b[ob0]); a1 += vec4<f32>(in_b[ob1]);
  } else if (u.flag0 == 3u) {
    a0 = tanh(a0); a1 = tanh(a1);
  }
  out_a[ob0] = vec4<f16>(a0);
  if (gx0 + 1u < u.w) { out_a[ob1] = vec4<f16>(a1); }
}
)WGSL";

// 2c. WHT 4x4 Forward: h_in[H, W, 64] -> out_a = ac[hb, wb, 64, 15] (15*16=240 vec4/block, stored as [block, m=0..14, c4=0..15]),
// out_b = ac_rms[hb, wb, 64] (16 vec4/block).
// u.zw = wb = ((W+6)/4), u.zh = hb = ((H+6)/4)
// Dispatch: (ceil(wb/4), ceil(hb/4), 4) -> @workgroup_size(4, 4, 4): lid.z selects 4 of 16 c4 slices!
inline constexpr const char* kWhtFwdWgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt4: array<vec4<f16>>;
@group(0) @binding(2) var<storage, read> adaln4: array<vec4<f16>>;
@group(0) @binding(3) var<storage, read> in_a: array<vec4<f16>>;
@group(0) @binding(4) var<storage, read> in_b: array<vec4<f16>>;
@group(0) @binding(5) var<storage, read_write> out_a: array<vec4<f16>>;
@group(0) @binding(6) var<storage, read_write> out_b: array<vec4<f16>>;

@compute @workgroup_size(4, 4, 4)
fn main(@builtin(local_invocation_id) lid: vec3<u32>,
        @builtin(workgroup_id) wid: vec3<u32>) {
  let bx = wid.x * 4u + lid.x;
  let by = wid.y * 4u + lid.y;
  if (bx >= u.zw || by >= u.zh) { return; }
  let c4 = wid.z * 4u + lid.z; // 0..15

  let ox = i32(u.ox);
  let oy = i32(u.oy);
  var p: array<vec4<f32>, 16>;
  for (var dy: i32 = 0; dy < 4; dy += 1) {
    let iy = u32(border_idx(i32(by * 4u) + dy - oy, i32(u.h), u.bv));
    for (var dx: i32 = 0; dx < 4; dx += 1) {
      let ix = u32(border_idx(i32(bx * 4u) + dx - ox, i32(u.w), u.bu));
      p[u32(dy * 4 + dx)] = vec4<f32>(in_a[(iy * u.w + ix) * 16u + c4]);
    }
  }

  // Row 1D WHT (0.5 * [1,1,1,1; 1,-1,1,-1; 1,1,-1,-1; 1,-1,-1,1])
  var r: array<vec4<f32>, 16>;
  for (var row: u32 = 0u; row < 4u; row += 1u) {
    let a = p[row*4u+0u]; let b = p[row*4u+1u]; let c = p[row*4u+2u]; let d = p[row*4u+3u];
    r[row*4u+0u] = (a + b + c + d) * 0.5;
    r[row*4u+1u] = (a - b + c - d) * 0.5;
    r[row*4u+2u] = (a + b - c - d) * 0.5;
    r[row*4u+3u] = (a - b - c + d) * 0.5;
  }
  // Col 1D WHT -> 15 AC modes (skip mode 0 = (0,0))
  let blk = by * u.zw + bx;
  let ac_base = blk * 240u;
  var sq_sum = vec4<f32>(0.0);
  for (var col: u32 = 0u; col < 4u; col += 1u) {
    let a = r[0u*4u+col]; let b = r[1u*4u+col]; let c = r[2u*4u+col]; let d = r[3u*4u+col];
    let m0 = (a + b + c + d) * 0.5;
    let m1 = (a - b + c - d) * 0.5;
    let m2 = (a + b - c - d) * 0.5;
    let m3 = (a - b - c + d) * 0.5;
    if (col > 0u) {
      out_a[ac_base + (col - 1u) * 16u + c4] = vec4<f16>(m0);
      sq_sum += m0 * m0;
    }
    out_a[ac_base + (4u + col - 1u) * 16u + c4]  = vec4<f16>(m1); sq_sum += m1 * m1;
    out_a[ac_base + (8u + col - 1u) * 16u + c4]  = vec4<f16>(m2); sq_sum += m2 * m2;
    out_a[ac_base + (12u + col - 1u) * 16u + c4] = vec4<f16>(m3); sq_sum += m3 * m3;
  }
  out_b[blk * 16u + c4] = vec4<f16>(sqrt(sq_sum / 15.0 + vec4<f32>(1e-6)));
}
)WGSL";

// 2d. StemCodecDemod1x Combine: inverse 2x2 Haar + inverse 4x4 WHT AC + gate residual!
// in_a = s0[H, W, 64], in_b = haar_sub[zh, zw, 256] (64 vec4/half-px)
// out_a = s1[H, W, 64], out_b = unused (binding 4 & 5 used for wht_ac & wht_cgate via dedicated demod_combine bgl!)
// wht_mode_gain packed as [15 modes, 16 c4] in wt4[u.w_off + m*16 + c4]
// adaln gate at adaln4[u.adaln_off + 32 + c4]
// Dispatch: (ceil(W/8), ceil(H/8), 1)
inline constexpr const char* kDemodCombineWgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt4: array<vec4<f16>>;
@group(0) @binding(2) var<storage, read> adaln4: array<vec4<f16>>;
@group(0) @binding(3) var<storage, read> in_s0: array<vec4<f16>>;
@group(0) @binding(4) var<storage, read> in_haar: array<vec4<f16>>;
@group(0) @binding(5) var<storage, read> in_ac: array<vec4<f16>>;
@group(0) @binding(6) var<storage, read> in_cgate: array<vec4<f16>>;
@group(0) @binding(7) var<storage, read_write> out_s1: array<vec4<f16>>;

const kH4 = array<f32, 16>(
   0.5,  0.5,  0.5,  0.5,
   0.5, -0.5,  0.5, -0.5,
   0.5,  0.5, -0.5, -0.5,
   0.5, -0.5, -0.5,  0.5
);

@compute @workgroup_size(8, 8, 1)
fn main(@builtin(global_invocation_id) gid: vec3<u32>) {
  if (gid.x >= u.w || gid.y >= u.h) { return; }
  // Haar 2x2 inverse signs for (dx, dy) = (gid.x&1, gid.y&1)
  let hdx = gid.x & 1u;
  let hdy = gid.y & 1u;
  let h_sx = select(1.0, -1.0, hdx == 1u);
  let h_sy = select(1.0, -1.0, hdy == 1u);
  let h_s = vec4<f32>(0.5, 0.5 * h_sx, 0.5 * h_sy, 0.5 * h_sx * h_sy);
  let h_base = ((gid.y >> 1u) * u.zw + (gid.x >> 1u)) * 64u;

  // WHT 4x4 inverse block & local (lx, ly)
  let sx = gid.x + u.ox;
  let sy = gid.y + u.oy;
  let wb = u.qw; // passed in u.qw = (W+6)/4
  let blk = (sy >> 2u) * wb + (sx >> 2u);
  let lx = sx & 3u;
  let ly = sy & 3u;
  let ac_base = blk * 240u;
  let cg_base = blk * 16u;
  let dw = bitcast<f32>(u.demod_w_bits);

  // Precompute 15 scalar WHT basis weights for (ly, lx)
  var bw: array<f32, 15>;
  for (var m: u32 = 1u; m < 16u; m += 1u) {
    let my = m >> 2u;
    let mx = m & 3u;
    bw[m - 1u] = kH4[my * 4u + ly] * kH4[mx * 4u + lx];
  }

  let sb = (gid.y * u.w + gid.x) * 16u;
  let gate_o = u.adaln_off + 32u;
  for (var c4: u32 = 0u; c4 < 16u; c4 += 1u) {
    let hc = h_base + c4 * 4u;
    let haar_v = vec4<f32>(
      dot(vec4<f32>(in_haar[hc + 0u]), h_s),
      dot(vec4<f32>(in_haar[hc + 1u]), h_s),
      dot(vec4<f32>(in_haar[hc + 2u]), h_s),
      dot(vec4<f32>(in_haar[hc + 3u]), h_s)
    );
    var wht_v = vec4<f32>(0.0);
    if (dw > 0.0) {
      let cg = vec4<f32>(in_cgate[cg_base + c4]);
      for (var m: u32 = 0u; m < 15u; m += 1u) {
        let g = vec4<f32>(wt4[u.w_off + m * 16u + c4]);
        wht_v = fma(vec4<f32>(in_ac[ac_base + m * 16u + c4]) * g, vec4<f32>(bw[m]), wht_v);
      }
      wht_v *= cg * dw;
    }
    let gate = vec4<f32>(adaln4[gate_o + c4]);
    out_s1[sb + c4] = vec4<f16>(fma(gate, haar_v + wht_v, vec4<f32>(in_s0[sb + c4])));
  }
}
)WGSL";

// 3. PixelUnshuffle(2) + 1x1 + SiLU (serves BOTH half_path.down 64->128 AND quarter_path.down 128->256!)
// u.w, u.h = src dims; u.zw, u.zh = dst dims (ceil(w/2), ceil(h/2)); u.c_in = src_C/4; u.c_out = dst_C/4
// Weight layout: [oc4=0..dst_C/4-1][sub_q=0..3][ic=0..src_C-1]
// Dispatch: (ceil(zw/8), ceil(zh/4), dst_C/16) -> @workgroup_size(4, 4, 4)
inline constexpr const char* kPixelUnshuffleDownWgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt4: array<vec4<f16>>;
@group(0) @binding(2) var<storage, read> adaln4: array<vec4<f16>>;
@group(0) @binding(3) var<storage, read> in_a: array<vec4<f16>>;
@group(0) @binding(4) var<storage, read> in_b: array<vec4<f16>>;
@group(0) @binding(5) var<storage, read_write> out_a: array<vec4<f16>>;
@group(0) @binding(6) var<storage, read_write> out_b: array<vec4<f16>>;

@compute @workgroup_size(4, 4, 4)
fn main(@builtin(local_invocation_id) lid: vec3<u32>,
        @builtin(workgroup_id) wid: vec3<u32>) {
  let dy = wid.y * 4u + lid.y;
  let dx0 = wid.x * 8u + lid.x * 2u;
  if (dy >= u.zh || dx0 >= u.zw) { return; }
  let dx1 = min(dx0 + 1u, u.zw - 1u);
  let IC4 = u.c_in;
  let IC = IC4 * 4u;
  let OC4 = u.c_out;
  let oc4 = wid.z * 4u + lid.z;

  let b = vec4<f32>(wt4[u.b_off + oc4]);
  var a0 = b; var a1 = b;
  let w_oc = u.w_off + oc4 * 4u * IC;
  for (var ry: i32 = 0; ry < 2; ry += 1) {
    let iy = u32(border_idx(i32(dy * 2u) + ry, i32(u.h), u.bv)) * u.w;
    for (var rx: i32 = 0; rx < 2; rx += 1) {
      let ix0 = u32(border_idx(i32(dx0 * 2u) + rx, i32(u.w), u.bu));
      let ix1 = u32(border_idx(i32(dx1 * 2u) + rx, i32(u.w), u.bu));
      let i0 = (iy + ix0) * IC4;
      let i1 = (iy + ix1) * IC4;
      let w_s = w_oc + u32(ry * 2 + rx) * IC;
      for (var k: u32 = 0u; k < IC4; k += 1u) {
        let x0 = vec4<f32>(in_a[i0 + k]);
        let x1 = vec4<f32>(in_a[i1 + k]);
        let wb = w_s + k * 4u;
        let w0 = vec4<f32>(wt4[wb+0u]); a0 = fma(vec4<f32>(x0.x), w0, a0); a1 = fma(vec4<f32>(x1.x), w0, a1);
        let w1 = vec4<f32>(wt4[wb+1u]); a0 = fma(vec4<f32>(x0.y), w1, a0); a1 = fma(vec4<f32>(x1.y), w1, a1);
        let w2 = vec4<f32>(wt4[wb+2u]); a0 = fma(vec4<f32>(x0.z), w2, a0); a1 = fma(vec4<f32>(x1.z), w2, a1);
        let w3 = vec4<f32>(wt4[wb+3u]); a0 = fma(vec4<f32>(x0.w), w3, a0); a1 = fma(vec4<f32>(x1.w), w3, a1);
      }
    }
  }

  out_a[(dy * u.zw + dx0) * OC4 + oc4] = vec4<f16>(silu4(a0));
  if (dx0 + 1u < u.zw) { out_a[(dy * u.zw + dx0 + 1u) * OC4 + oc4] = vec4<f16>(silu4(a1)); }
}
)WGSL";

// 4. CondMix Step A (supports both Worker expand=1 and Queen expand=2 up to C=512, H=1024 inside 8 KB FP16 / 16 KB FP32 SRAM!)
// u.c_in = C/4 (32/64/128), u.c_out = H/4 (32/64/128/256). adaln4[adaln_off + 0..C4-1] = eff_scale, [C4..2*C4-1] = shift
// Weight layout: [oc4=0..H4-1][ic=0..C-1][2 vec4: wa, wg]
// Dispatch: (ceil(W/4), ceil(H/2), H/16) -> @workgroup_size(4, 2, 4): 8 px * up to 128 vec4 = 1024 vec4!
inline constexpr const char* kCondMixInpWgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt4: array<vec4<f16>>;
@group(0) @binding(2) var<storage, read> adaln4: array<vec4<f16>>;
@group(0) @binding(3) var<storage, read> in_a: array<vec4<f16>>;
@group(0) @binding(4) var<storage, read> in_b: array<vec4<f16>>;
@group(0) @binding(5) var<storage, read_write> out_a: array<vec4<f16>>;
@group(0) @binding(6) var<storage, read_write> out_b: array<vec4<f16>>;

var<workgroup> sh_x: array<vec4<f16>, 1024>; // 8 px * up to 128 vec4 (512ch) = 8,192 B FP16 / 16,384 B FP32

@compute @workgroup_size(4, 2, 4)
fn main(@builtin(local_invocation_id) lid: vec3<u32>,
        @builtin(workgroup_id) wid: vec3<u32>) {
  let tid = (lid.z * 2u + lid.y) * 4u + lid.x;
  let C4 = u.c_in;
  let H4 = u.c_out;
  let C = C4 * 4u;
  let sc_o = u.adaln_off;
  let sh_o = u.adaln_off + C4;

  // First 8 threads normalize the 4x2 pixel tile into sh_x ONCE for all 4 lid.z slices!
  if (tid < 8u) {
    let px = tid & 3u; let py = tid >> 2u;
    let gx = min(wid.x * 4u + px, u.w - 1u);
    let gy = min(wid.y * 2u + py, u.h - 1u);
    let base = (gy * u.w + gx) * C4;
    var sq: f32 = 0.0;
    for (var k: u32 = 0u; k < C4; k += 1u) {
      let vf = vec4<f32>(in_a[base + k]); sq += dot(vf, vf);
    }
    let rms = inverseSqrt(sq / f32(C) + 1e-5);
    let sb = tid * C4;
    for (var k: u32 = 0u; k < C4; k += 1u) {
      let vf = vec4<f32>(in_a[base + k]) * rms;
      sh_x[sb + k] = vec4<f16>(fma(vf, vec4<f32>(adaln4[sc_o + k]), vec4<f32>(adaln4[sh_o + k])));
    }
  }
  workgroupBarrier();

  let gx = wid.x * 4u + lid.x;
  let gy = wid.y * 2u + lid.y;
  if (gx >= u.w || gy >= u.h) { return; }

  let oc4 = wid.z * 4u + lid.z;
  var a0 = vec4<f32>(wt4[u.b_off + oc4]);
  var g0 = vec4<f32>(wt4[u.b_off + H4 + oc4]);
  let sb = (lid.y * 4u + lid.x) * C4;
  let w_oc = u.w_off + oc4 * C * 2u;
  for (var k: u32 = 0u; k < C4; k += 1u) {
    let h = vec4<f32>(sh_x[sb + k]);
    let wb = w_oc + k * 8u;
    a0 = fma(vec4<f32>(h.x), vec4<f32>(wt4[wb+0u]), a0); g0 = fma(vec4<f32>(h.x), vec4<f32>(wt4[wb+1u]), g0);
    a0 = fma(vec4<f32>(h.y), vec4<f32>(wt4[wb+2u]), a0); g0 = fma(vec4<f32>(h.y), vec4<f32>(wt4[wb+3u]), g0);
    a0 = fma(vec4<f32>(h.z), vec4<f32>(wt4[wb+4u]), a0); g0 = fma(vec4<f32>(h.z), vec4<f32>(wt4[wb+5u]), g0);
    a0 = fma(vec4<f32>(h.w), vec4<f32>(wt4[wb+6u]), a0); g0 = fma(vec4<f32>(h.w), vec4<f32>(wt4[wb+7u]), g0);
  }
  let ob = (gy * u.w + gx) * H4 + oc4;
  out_a[ob] = vec4<f16>(a0);
  out_b[ob] = vec4<f16>(g0);
}
)WGSL";

// 5. CondMix Step B: Depthwise KxK + SiLU gate multiply (unrolled named f32 regs)
// Dispatch: (ceil(W/8), ceil(H/8), C/16)
inline constexpr const char* kCondMixDwWgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt4: array<vec4<f16>>;
@group(0) @binding(2) var<storage, read> adaln4: array<vec4<f16>>;
@group(0) @binding(3) var<storage, read> in_a: array<vec4<f16>>;
@group(0) @binding(4) var<storage, read> in_b: array<vec4<f16>>;
@group(0) @binding(5) var<storage, read_write> out_a: array<vec4<f16>>;
@group(0) @binding(6) var<storage, read_write> out_b: array<vec4<f16>>;

@compute @workgroup_size(8, 8, 1)
fn main(@builtin(global_invocation_id) gid: vec3<u32>) {
  if (gid.x >= u.w || gid.y >= u.h) { return; }
  let x = i32(gid.x); let y = i32(gid.y);
  let C4 = u.c_in; let K = i32(u.k_size); let R = K / 2;
  let oc4_0 = gid.z * 4u;
  let base = (gid.y * u.w + gid.x) * C4 + oc4_0;

  var a0 = vec4<f32>(wt4[u.b_off + oc4_0 + 0u]);
  var a1 = vec4<f32>(wt4[u.b_off + oc4_0 + 1u]);
  var a2 = vec4<f32>(wt4[u.b_off + oc4_0 + 2u]);
  var a3 = vec4<f32>(wt4[u.b_off + oc4_0 + 3u]);

  for (var ky: i32 = 0; ky < K; ky += 1) {
    let iy = u32(border_idx(y + ky - R, i32(u.h), u.bv));
    for (var kx: i32 = 0; kx < K; kx += 1) {
      let ix = u32(border_idx(x + kx - R, i32(u.w), u.bu));
      let ib = (iy * u.w + ix) * C4 + oc4_0;
      let wb = u.w_off + u32(ky * K + kx) * C4 + oc4_0;
      a0 = fma(vec4<f32>(in_a[ib+0u]), vec4<f32>(wt4[wb+0u]), a0);
      a1 = fma(vec4<f32>(in_a[ib+1u]), vec4<f32>(wt4[wb+1u]), a1);
      a2 = fma(vec4<f32>(in_a[ib+2u]), vec4<f32>(wt4[wb+2u]), a2);
      a3 = fma(vec4<f32>(in_a[ib+3u]), vec4<f32>(wt4[wb+3u]), a3);
    }
  }
  out_a[base+0u] = vec4<f16>(a0 * silu4(vec4<f32>(in_b[base+0u])));
  out_a[base+1u] = vec4<f16>(a1 * silu4(vec4<f32>(in_b[base+1u])));
  out_a[base+2u] = vec4<f16>(a2 * silu4(vec4<f32>(in_b[base+2u])));
  out_a[base+3u] = vec4<f16>(a3 * silu4(vec4<f32>(in_b[base+3u])));
}
)WGSL";

// 6. CondMix Step C (supports both Worker expand=1 and Queen expand=2 up to H=1024 -> C=512 inside 8 KB FP16 / 16 KB FP32 SRAM!)
// u.c_in = H/4 (up to 256), u.c_out = C/4 (up to 128). adaln4[adaln_off + 2*C4 + oc4] = gate!
// Weight layout: [oc8=0..C/8-1][ic=0..H-1][2 vec4: w0, w1]
// Dispatch: (ceil(W/2), ceil(H/2), C/64) -> @workgroup_size(2, 2, 8): 4 px * up to 256 vec4 = 1024 vec4!
inline constexpr const char* kCondMixOutWgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt4: array<vec4<f16>>;
@group(0) @binding(2) var<storage, read> adaln4: array<vec4<f16>>;
@group(0) @binding(3) var<storage, read> in_a: array<vec4<f16>>;
@group(0) @binding(4) var<storage, read> in_b: array<vec4<f16>>;
@group(0) @binding(5) var<storage, read_write> out_a: array<vec4<f16>>;
@group(0) @binding(6) var<storage, read_write> out_b: array<vec4<f16>>;

var<workgroup> sh_x: array<vec4<f16>, 1024>; // 4 px * up to 256 vec4 (1024ch) = 8,192 B FP16 / 16,384 B FP32

@compute @workgroup_size(2, 2, 8)
fn main(@builtin(local_invocation_id) lid: vec3<u32>,
        @builtin(workgroup_id) wid: vec3<u32>) {
  let tid = (lid.z * 2u + lid.y) * 2u + lid.x;
  let H4 = u.c_in;
  let H = H4 * 4u;
  let C4 = u.c_out;
  let total_v = 4u * H4;
  for (var idx: u32 = tid; idx < total_v; idx += 32u) {
    let p = idx / H4; let k = idx - p * H4;
    let gx = min(wid.x * 2u + (p & 1u), u.w - 1u);
    let gy = min(wid.y * 2u + (p >> 1u), u.h - 1u);
    sh_x[idx] = in_a[(gy * u.w + gx) * H4 + k];
  }
  workgroupBarrier();

  let gx = wid.x * 2u + lid.x;
  let gy = wid.y * 2u + lid.y;
  if (gx >= u.w || gy >= u.h) { return; }

  let oc8 = wid.z * 8u + lid.z;
  let oc4 = oc8 * 2u;
  var a0 = vec4<f32>(0.0); var b0 = vec4<f32>(0.0);
  let sb = (lid.y * 2u + lid.x) * H4;
  let w_z = u.w_off + oc8 * H * 2u;
  for (var k: u32 = 0u; k < H4; k += 1u) {
    let x = vec4<f32>(sh_x[sb + k]);
    let wb = w_z + k * 8u;
    a0 = fma(vec4<f32>(x.x), vec4<f32>(wt4[wb+0u]), a0); b0 = fma(vec4<f32>(x.x), vec4<f32>(wt4[wb+1u]), b0);
    a0 = fma(vec4<f32>(x.y), vec4<f32>(wt4[wb+2u]), a0); b0 = fma(vec4<f32>(x.y), vec4<f32>(wt4[wb+3u]), b0);
    a0 = fma(vec4<f32>(x.z), vec4<f32>(wt4[wb+4u]), a0); b0 = fma(vec4<f32>(x.z), vec4<f32>(wt4[wb+5u]), b0);
    a0 = fma(vec4<f32>(x.w), vec4<f32>(wt4[wb+6u]), a0); b0 = fma(vec4<f32>(x.w), vec4<f32>(wt4[wb+7u]), b0);
  }

  let gate_o = u.adaln_off + 2u * C4 + oc4;
  let ob = (gy * u.w + gx) * C4 + oc4;
  out_a[ob]      = vec4<f16>(fma(vec4<f32>(adaln4[gate_o]),      a0, vec4<f32>(in_b[ob])));
  out_a[ob + 1u] = vec4<f16>(fma(vec4<f32>(adaln4[gate_o + 1u]), b0, vec4<f32>(in_b[ob + 1u])));
}
)WGSL";

// 7a. BorderLookBlock QK (Worker: 256 -> 128 Q + 128 K; Queen: 512 -> 256 Q + 256 K)
// u.c_in = C4/4 (64 or 128), u.c_out = QK4 (32 or 64)
// Weight layout: [oc4=0..QK4-1][ic=0..C4-1][2 vec4: wq, wk]
// Dispatch: (ceil(qw/4), ceil(qh/2), QK4/4) -> @workgroup_size(4, 2, 4): 8 px * up to 128 vec4 = 1024 vec4!
inline constexpr const char* kLookQkWgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt4: array<vec4<f16>>;
@group(0) @binding(2) var<storage, read> adaln4: array<vec4<f16>>;
@group(0) @binding(3) var<storage, read> in_a: array<vec4<f16>>;
@group(0) @binding(4) var<storage, read> in_b: array<vec4<f16>>;
@group(0) @binding(5) var<storage, read_write> out_a: array<vec4<f16>>;
@group(0) @binding(6) var<storage, read_write> out_b: array<vec4<f16>>;

var<workgroup> sh_x: array<vec4<f16>, 1024>; // 8 px * up to 128 vec4 (512ch) = 8,192 B FP16 / 16,384 B FP32

@compute @workgroup_size(4, 2, 4)
fn main(@builtin(local_invocation_id) lid: vec3<u32>,
        @builtin(workgroup_id) wid: vec3<u32>) {
  let tid = (lid.z * 2u + lid.y) * 4u + lid.x;
  let C4 = u.c_in;
  let C = C4 * 4u;
  let QK4 = u.c_out;
  if (tid < 8u) {
    let px = tid & 3u; let py = tid >> 2u;
    let gx = min(wid.x * 4u + px, u.qw - 1u);
    let gy = min(wid.y * 2u + py, u.qh - 1u);
    let base = (gy * u.qw + gx) * C4;
    var sq: f32 = 0.0;
    for (var k: u32 = 0u; k < C4; k += 1u) {
      let vf = vec4<f32>(in_a[base + k]); sq += dot(vf, vf);
    }
    let rms = inverseSqrt(sq / f32(C) + 1e-5);
    let sb = tid * C4;
    for (var k: u32 = 0u; k < C4; k += 1u) {
      sh_x[sb + k] = vec4<f16>(vec4<f32>(in_a[base + k]) * rms);
    }
  }
  workgroupBarrier();

  let gx = wid.x * 4u + lid.x;
  let gy = wid.y * 2u + lid.y;
  if (gx >= u.qw || gy >= u.qh) { return; }

  let oc4 = wid.z * 4u + lid.z;
  var q0 = vec4<f32>(0.0); var k0 = vec4<f32>(0.0);
  let sb = (lid.y * 4u + lid.x) * C4;
  let w_oc = u.w_off + oc4 * C * 2u;
  for (var k: u32 = 0u; k < C4; k += 1u) {
    let h = vec4<f32>(sh_x[sb + k]);
    let wb = w_oc + k * 8u;
    q0 = fma(vec4<f32>(h.x), vec4<f32>(wt4[wb+0u]), q0); k0 = fma(vec4<f32>(h.x), vec4<f32>(wt4[wb+1u]), k0);
    q0 = fma(vec4<f32>(h.y), vec4<f32>(wt4[wb+2u]), q0); k0 = fma(vec4<f32>(h.y), vec4<f32>(wt4[wb+3u]), k0);
    q0 = fma(vec4<f32>(h.z), vec4<f32>(wt4[wb+4u]), q0); k0 = fma(vec4<f32>(h.z), vec4<f32>(wt4[wb+5u]), k0);
    q0 = fma(vec4<f32>(h.w), vec4<f32>(wt4[wb+6u]), q0); k0 = fma(vec4<f32>(h.w), vec4<f32>(wt4[wb+7u]), k0);
  }
  let ob = (gy * u.qw + gx) * QK4 + oc4;
  out_a[ob] = vec4<f16>(q0);
  out_b[ob] = vec4<f16>(k0);
}
)WGSL";

// 7b. BorderLookBlock Shifted Window FlashAttention (Worker: 8 heads x 32 dim; Queen: 16 heads x 32 dim; shift = u.flag0 = 0 or 4!)
// u.c_in = C4/4 (64 or 128), u.c_out = QK4 (32 or 64). Shared K (4.6 KB) + V (9.2 KB) = 13.8 KB!
// Dispatch: ((qw + shift + 7) / 8, (qh + shift + 7) / 8, n_heads)
inline constexpr const char* kLookAttnWgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt4: array<vec4<f16>>;
@group(0) @binding(2) var<storage, read> adaln4: array<vec4<f16>>;
@group(0) @binding(3) var<storage, read> in_x: array<vec4<f16>>;
@group(0) @binding(4) var<storage, read> in_q: array<vec4<f16>>;
@group(0) @binding(5) var<storage, read_write> out_x: array<vec4<f16>>;
@group(0) @binding(6) var<storage, read_write> in_k: array<vec4<f16>>;

var<workgroup> sh_k: array<vec4<f16>, 576>;   // 144 * 4 vec4 = 4,608 B
var<workgroup> sh_v: array<vec4<f16>, 1152>;  // 144 * 8 vec4 = 9,216 B

@compute @workgroup_size(8, 8, 1)
fn main(@builtin(local_invocation_id) lid: vec3<u32>,
        @builtin(workgroup_id) wid: vec3<u32>) {
  let C4 = u.c_in;
  let QK4 = u.c_out;
  let head = wid.z;
  let shift = i32(u.flag0);
  let wx = i32(wid.x * 8u) - shift;
  let wy = i32(wid.y * 8u) - shift;
  let tid = lid.y * 8u + lid.x;

  // Cooperative load 12x12 keys (4 vec4) + values (8 vec4) for this head
  for (var idx: u32 = tid; idx < 144u; idx += 64u) {
    let ky = i32(idx / 12u);
    let kx = i32(idx % 12u);
    let sx = u32(border_idx(wx + kx - 2, i32(u.qw), u.bu));
    let sy = u32(border_idx(wy + ky - 2, i32(u.qh), u.bv));
    let px = sy * u.qw + sx;
    let kb = px * QK4 + head * 4u;
    let vb = px * C4 + head * 8u;
    sh_k[idx * 4u + 0u] = in_k[kb + 0u];
    sh_k[idx * 4u + 1u] = in_k[kb + 1u];
    sh_k[idx * 4u + 2u] = in_k[kb + 2u];
    sh_k[idx * 4u + 3u] = in_k[kb + 3u];
    for (var d: u32 = 0u; d < 8u; d += 1u) {
      sh_v[idx * 8u + d] = in_x[vb + d];
    }
  }
  workgroupBarrier();

  let gx = wx + i32(lid.x);
  let gy = wy + i32(lid.y);
  if (gx < 0 || gy < 0 || gx >= i32(u.qw) || gy >= i32(u.qh)) { return; }

  let px = u32(gy) * u.qw + u32(gx);
  let qb = px * QK4 + head * 4u;
  let q0 = vec4<f32>(in_q[qb + 0u]);
  let q1 = vec4<f32>(in_q[qb + 1u]);
  let q2 = vec4<f32>(in_q[qb + 2u]);
  let q3 = vec4<f32>(in_q[qb + 3u]);

  let inv_s: f32 = 0.25; // 1 / sqrt(16) (head_qk_dim = 16 for both Worker and Queen!)
  let rel_h = u.w_off + head * 91u;
  let qx = i32(lid.x);
  let qy = i32(lid.y);

  var m_max: f32 = -1e30;
  var l_sum: f32 = 0.0;
  var o: array<vec4<f32>, 8>;
  for (var d: u32 = 0u; d < 8u; d += 1u) { o[d] = vec4<f32>(0.0); }

  for (var ky: i32 = 0; ky < 12; ky += 1) {
    let dy = (ky - 2) - qy + 9;
    for (var kx: i32 = 0; kx < 12; kx += 1) {
      let dx = (kx - 2) - qx + 9;
      let idx = u32(ky * 12 + kx);
      let s_dot = dot(q0, vec4<f32>(sh_k[idx * 4u + 0u])) + dot(q1, vec4<f32>(sh_k[idx * 4u + 1u]))
                + dot(q2, vec4<f32>(sh_k[idx * 4u + 2u])) + dot(q3, vec4<f32>(sh_k[idx * 4u + 3u]));
      let r_idx = u32(dy * 19 + dx);
      let bias = f32(wt4[rel_h + (r_idx >> 2u)][r_idx & 3u]);
      let score = s_dot * inv_s + bias;
      let m_new = max(m_max, score);
      let alpha = exp(m_max - m_new);
      let p_w = exp(score - m_new);
      l_sum = l_sum * alpha + p_w;
      for (var d: u32 = 0u; d < 8u; d += 1u) {
        o[d] = o[d] * alpha + p_w * vec4<f32>(sh_v[idx * 8u + d]);
      }
      m_max = m_new;
    }
  }

  let inv_l = 1.0 / l_sum;
  let xb = px * C4 + head * 8u;
  let gb = u.g_off + head * 8u;
  for (var d: u32 = 0u; d < 8u; d += 1u) {
    let xv = vec4<f32>(in_x[xb + d]);
    let yv = o[d] * inv_l;
    out_x[xb + d] = vec4<f16>(fma(vec4<f32>(wt4[gb + d]), yv - xv, xv));
  }
}
)WGSL";

// 8. PixelShuffle(2) Up + Residual Add (Worker: 256 -> 128*4; Queen: 512 -> 256*4)
// u.c_in = C4/4 (64 or 128), u.c_out = C2/4 (32 or 64)
// Weight layout: [sub_q=0..3][oc4=0..OC4-1][ic=0..IC-1]
// Bias layout:   [sub_q=0..3][oc4=0..OC4-1]
// Dispatch: (ceil(qw/4), ceil(qh/2), OC4/4) -> @workgroup_size(4, 2, 4): 8 q-px * up to 128 vec4 = 1024 vec4!
inline constexpr const char* kQuarterUpAddWgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt4: array<vec4<f16>>;
@group(0) @binding(2) var<storage, read> adaln4: array<vec4<f16>>;
@group(0) @binding(3) var<storage, read> in_q: array<vec4<f16>>;
@group(0) @binding(4) var<storage, read> in_z: array<vec4<f16>>;
@group(0) @binding(5) var<storage, read_write> out_z: array<vec4<f16>>;
@group(0) @binding(6) var<storage, read_write> out_b: array<vec4<f16>>;

var<workgroup> sh_q: array<vec4<f16>, 1024>; // 8 q-px * up to 128 vec4 = 8,192 B FP16 / 16,384 B FP32

@compute @workgroup_size(4, 2, 4)
fn main(@builtin(local_invocation_id) lid: vec3<u32>,
        @builtin(workgroup_id) wid: vec3<u32>) {
  let tid = (lid.z * 2u + lid.y) * 4u + lid.x;
  let IC4 = u.c_in;
  let IC = IC4 * 4u;
  let OC4 = u.c_out;
  let total_v = 8u * IC4;
  for (var idx: u32 = tid; idx < total_v; idx += 32u) {
    let p = idx / IC4; let k = idx - p * IC4;
    let qx = min(wid.x * 4u + (p & 3u), u.qw - 1u);
    let qy = min(wid.y * 2u + (p >> 2u), u.qh - 1u);
    sh_q[idx] = in_q[(qy * u.qw + qx) * IC4 + k];
  }
  workgroupBarrier();

  let qx = wid.x * 4u + lid.x;
  let qy = wid.y * 2u + lid.y;
  if (qx >= u.qw || qy >= u.qh) { return; }

  let oc4 = wid.z * 4u + lid.z;
  let sb = (lid.y * 4u + lid.x) * IC4;
  for (var sub_q: u32 = 0u; sub_q < 4u; sub_q += 1u) {
    let ox = qx * 2u + (sub_q & 1u);
    let oy = qy * 2u + (sub_q >> 1u);
    if (ox >= u.zw || oy >= u.zh) { continue; }

    var a0 = vec4<f32>(wt4[u.b_off + sub_q * OC4 + oc4]);
    let w_s = u.w_off + (sub_q * OC4 + oc4) * IC;
    for (var k: u32 = 0u; k < IC4; k += 1u) {
      let x = vec4<f32>(sh_q[sb + k]);
      let wb = w_s + k * 4u;
      a0 = fma(vec4<f32>(x.x), vec4<f32>(wt4[wb+0u]), a0);
      a0 = fma(vec4<f32>(x.y), vec4<f32>(wt4[wb+1u]), a0);
      a0 = fma(vec4<f32>(x.z), vec4<f32>(wt4[wb+2u]), a0);
      a0 = fma(vec4<f32>(x.w), vec4<f32>(wt4[wb+3u]), a0);
    }
    let ob = (oy * u.zw + ox) * OC4 + oc4;
    out_z[ob] = vec4<f16>(vec4<f32>(in_z[ob]) + a0);
  }
}
)WGSL";

// 9. Half-Up PixelShuffle(2) FiLM (Worker: 128 -> 128*4; Queen: 256 -> 128*4 -> gamma[64], beta[64])
// u.c_in = C2/4 (32 or 64)
// Weight layout: [sub_q=0..3][oc4=0..15][ic=0..C2-1][2 vec4: wg, wb]
// Bias layout:   [sub_q=0..3][oc4=0..15][2 vec4: bg, bb]
// Dispatch: (ceil(zw/8), ceil(zh/2), 4) -> @workgroup_size(4, 2, 4): 16 half-px * up to 64 vec4 = 1024 vec4!
inline constexpr const char* kFilmApplyWgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt4: array<vec4<f16>>;
@group(0) @binding(2) var<storage, read> adaln4: array<vec4<f16>>;
@group(0) @binding(3) var<storage, read> in_s: array<vec4<f16>>;
@group(0) @binding(4) var<storage, read> in_z: array<vec4<f16>>;
@group(0) @binding(5) var<storage, read_write> out_s: array<vec4<f16>>;
@group(0) @binding(6) var<storage, read_write> out_b: array<vec4<f16>>;

var<workgroup> sh_z: array<vec4<f16>, 1024>; // 16 half-px * up to 64 vec4 (256ch) = 8,192 B FP16 / 16,384 B FP32

@compute @workgroup_size(4, 2, 4)
fn main(@builtin(local_invocation_id) lid: vec3<u32>,
        @builtin(workgroup_id) wid: vec3<u32>) {
  let tid = (lid.z * 2u + lid.y) * 4u + lid.x;
  let IC4 = u.c_in;
  let IC = IC4 * 4u;
  let total_v = 16u * IC4;
  for (var idx: u32 = tid; idx < total_v; idx += 32u) {
    let p = idx / IC4; let k = idx - p * IC4;
    let zx = min(wid.x * 8u + (p & 7u), u.zw - 1u);
    let zy = min(wid.y * 2u + (p >> 3u), u.zh - 1u);
    sh_z[idx] = in_z[(zy * u.zw + zx) * IC4 + k];
  }
  workgroupBarrier();

  let zy = wid.y * 2u + lid.y;
  let zx0 = wid.x * 8u + lid.x * 2u;
  if (zy >= u.zh || zx0 >= u.zw) { return; }

  let oc4 = wid.z * 4u + lid.z; // 0..15 (64ch)
  let p0_sb = (lid.y * 8u + lid.x * 2u) * IC4;
  let p1_sb = p0_sb + IC4;

  for (var sub_q: u32 = 0u; sub_q < 4u; sub_q += 1u) {
    let bb = u.b_off + (sub_q * 16u + oc4) * 2u;
    let bg = vec4<f32>(wt4[bb + 0u]); let bt = vec4<f32>(wt4[bb + 1u]);
    var g0 = bg; var b0 = bt; var g1 = bg; var b1 = bt;

    let w_s = u.w_off + (sub_q * 16u + oc4) * IC * 2u;
    for (var k: u32 = 0u; k < IC4; k += 1u) {
      let x0 = vec4<f32>(sh_z[p0_sb + k]);
      let x1 = vec4<f32>(sh_z[p1_sb + k]);
      let wb = w_s + k * 8u;
      let wg0 = vec4<f32>(wt4[wb+0u]); let wb0 = vec4<f32>(wt4[wb+1u]);
      g0 = fma(vec4<f32>(x0.x), wg0, g0); b0 = fma(vec4<f32>(x0.x), wb0, b0);
      g1 = fma(vec4<f32>(x1.x), wg0, g1); b1 = fma(vec4<f32>(x1.x), wb0, b1);
      let wg1 = vec4<f32>(wt4[wb+2u]); let wb1 = vec4<f32>(wt4[wb+3u]);
      g0 = fma(vec4<f32>(x0.y), wg1, g0); b0 = fma(vec4<f32>(x0.y), wb1, b0);
      g1 = fma(vec4<f32>(x1.y), wg1, g1); b1 = fma(vec4<f32>(x1.y), wb1, b1);
      let wg2 = vec4<f32>(wt4[wb+4u]); let wb2 = vec4<f32>(wt4[wb+5u]);
      g0 = fma(vec4<f32>(x0.z), wg2, g0); b0 = fma(vec4<f32>(x0.z), wb2, b0);
      g1 = fma(vec4<f32>(x1.z), wg2, g1); b1 = fma(vec4<f32>(x1.z), wb2, b1);
      let wg3 = vec4<f32>(wt4[wb+6u]); let wb3 = vec4<f32>(wt4[wb+7u]);
      g0 = fma(vec4<f32>(x0.w), wg3, g0); b0 = fma(vec4<f32>(x0.w), wb3, b0);
      g1 = fma(vec4<f32>(x1.w), wg3, g1); b1 = fma(vec4<f32>(x1.w), wb3, b1);
    }

    let dx = sub_q & 1u; let dy = sub_q >> 1u;
    let oy = zy * 2u + dy;
    if (oy < u.h) {
      let ox0 = zx0 * 2u + dx;
      if (ox0 < u.w) {
        let s = (oy * u.w + ox0) * 16u + oc4;
        out_s[s] = vec4<f16>(vec4<f32>(in_s[s]) * (vec4<f32>(1.0) + 0.25 * tanh(g0)) + b0);
      }
      let ox1 = (zx0 + 1u) * 2u + dx;
      if (ox1 < u.w) {
        let s = (oy * u.w + ox1) * 16u + oc4;
        out_s[s] = vec4<f16>(vec4<f32>(in_s[s]) * (vec4<f32>(1.0) + 0.25 * tanh(g1)) + b1);
      }
    }
  }
}
)WGSL";

// 10a. DetailStage S-update (64 -> 64, 3x3 + energy 8 -> 64)
// V4 L2-tuned @workgroup_size(4, 4, 4), 10x6 tile = 10*6*16*8 = 7,680 B (< 8 KB!), 2x1 px/thread, 4 oc4/WG -> gz=4!
// shape_w layout:  [oc4=0..15][tap=0..8][ic=0..63]
// energy_w layout: [oc4=0..15][ic=0..7]
// Dispatch: (ceil(W/8), ceil(H/4), 4)
inline constexpr const char* kDetailSWgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt4: array<vec4<f16>>;
@group(0) @binding(2) var<storage, read> in_s: array<vec4<f16>>;
@group(0) @binding(3) var<storage, read> in_v: array<f32>;
@group(0) @binding(4) var<storage, read_write> out_s: array<vec4<f16>>;
@group(0) @binding(5) var<storage, read_write> out_v: array<f32>;

var<workgroup> sh_tile: array<vec4<f16>, 960>; // 10x6 * 16 vec4 = 7,680 B

@compute @workgroup_size(4, 4, 4)
fn main(@builtin(local_invocation_id) lid: vec3<u32>,
        @builtin(workgroup_id) wid: vec3<u32>) {
  let tid = (lid.z * 4u + lid.y) * 4u + lid.x;
  let bx0 = i32(wid.x * 8u) - 1;
  let by0 = i32(wid.y * 4u) - 1;
  for (var idx: u32 = tid; idx < 960u; idx += 64u) {
    let p = idx >> 4u; let k = idx & 15u;
    let ty = p / 10u; let tx = p - ty * 10u;
    let iy = u32(border_idx(by0 + i32(ty), i32(u.h), u.bv));
    let ix = u32(border_idx(bx0 + i32(tx), i32(u.w), u.bu));
    sh_tile[idx] = in_s[(iy * u.w + ix) * 16u + k];
  }
  workgroupBarrier();

  let gy = wid.y * 4u + lid.y;
  let gx0 = wid.x * 8u + lid.x * 2u;
  if (gy >= u.h || gx0 >= u.w) { return; }

  let oc4 = wid.z * 4u + lid.z;
  let b = vec4<f32>(wt4[u.b_off + oc4]);
  var p0 = b; var p1 = b;

  let gx1 = min(gx0 + 1u, u.w - 1u);
  let vb0 = (gy * u.w + gx0) * 24u;
  let vb1 = (gy * u.w + gx1) * 24u;
  let ew_oc = u.g_off + oc4 * 8u;
  for (var k: u32 = 0u; k < 8u; k += 1u) {
    let we = vec4<f32>(wt4[ew_oc + k]);
    let v0 = vec3<f32>(in_v[vb0 + k*3u], in_v[vb0 + k*3u + 1u], in_v[vb0 + k*3u + 2u]);
    let v1 = vec3<f32>(in_v[vb1 + k*3u], in_v[vb1 + k*3u + 1u], in_v[vb1 + k*3u + 2u]);
    p0 = fma(vec4<f32>(dot(v0, v0)), we, p0);
    p1 = fma(vec4<f32>(dot(v1, v1)), we, p1);
  }

  let lx0 = lid.x * 2u;
  let w_oc = u.w_off + oc4 * 576u; // 9 taps * 64 ic
  for (var ky: u32 = 0u; ky < 3u; ky += 1u) {
    let row_b = (lid.y + ky) * 10u + lx0;
    for (var kx: u32 = 0u; kx < 3u; kx += 1u) {
      let t0 = (row_b + kx) * 16u;
      let w_t = w_oc + (ky * 3u + kx) * 64u;
      for (var k: u32 = 0u; k < 16u; k += 1u) {
        let x0 = vec4<f32>(sh_tile[t0 + k]);
        let x1 = vec4<f32>(sh_tile[t0 + 16u + k]);
        let wb = w_t + k * 4u;
        let w0 = vec4<f32>(wt4[wb+0u]); p0 = fma(vec4<f32>(x0.x), w0, p0); p1 = fma(vec4<f32>(x1.x), w0, p1);
        let w1 = vec4<f32>(wt4[wb+1u]); p0 = fma(vec4<f32>(x0.y), w1, p0); p1 = fma(vec4<f32>(x1.y), w1, p1);
        let w2 = vec4<f32>(wt4[wb+2u]); p0 = fma(vec4<f32>(x0.z), w2, p0); p1 = fma(vec4<f32>(x1.z), w2, p1);
        let w3 = vec4<f32>(wt4[wb+3u]); p0 = fma(vec4<f32>(x0.w), w3, p0); p1 = fma(vec4<f32>(x1.w), w3, p1);
      }
    }
  }

  let cb = ((lid.y + 1u) * 10u + (lx0 + 1u)) * 16u + oc4;
  let row_o = gy * u.w;
  out_s[(row_o + gx0) * 16u + oc4] = vec4<f16>(vec4<f32>(sh_tile[cb]) + silu4(p0));
  if (gx0 + 1u < u.w) { out_s[(row_o + gx0 + 1u) * 16u + oc4] = vec4<f16>(vec4<f32>(sh_tile[cb + 16u]) + silu4(p1)); }
}
)WGSL";

// 10b. DetailStage V-update (FP32 carried RGB vector transport, reads new_s[::8] = channel k*8 = new_s[sb + k*2].x!)
// Note: in QueenV2/WorkerV2 DetailStage(64): gate = sigmoid(s[:, ::(c//8)]) = sigmoid(s[:, k*8])!
// Dispatch: (ceil(W/8), ceil(H/8), 1)
inline constexpr const char* kDetailVWgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt4: array<vec4<f16>>;
@group(0) @binding(2) var<storage, read> new_s: array<vec4<f16>>;
@group(0) @binding(3) var<storage, read> in_v: array<f32>;
@group(0) @binding(4) var<storage, read_write> unused_s: array<vec4<f16>>;
@group(0) @binding(5) var<storage, read_write> out_v: array<f32>;

var<workgroup> sh_v: array<f32, 2400>; // 10x10 * 24 floats = 9,600 B

@compute @workgroup_size(8, 8, 1)
fn main(@builtin(global_invocation_id) gid: vec3<u32>,
        @builtin(local_invocation_id) lid: vec3<u32>,
        @builtin(workgroup_id) wid: vec3<u32>) {
  let tid = lid.y * 8u + lid.x;
  let bx0 = i32(wid.x * 8u) - 1;
  let by0 = i32(wid.y * 8u) - 1;
  for (var idx: u32 = tid; idx < 100u; idx += 64u) {
    let ty = idx / 10u; let tx = idx - ty * 10u;
    let iy = u32(border_idx(by0 + i32(ty), i32(u.h), u.bv));
    let ix = u32(border_idx(bx0 + i32(tx), i32(u.w), u.bu));
    let ivb = (iy * u.w + ix) * 24u;
    let tvb = idx * 24u;
    for (var j: u32 = 0u; j < 24u; j += 1u) { sh_v[tvb + j] = in_v[ivb + j]; }
  }
  workgroupBarrier();
  if (gid.x >= u.w || gid.y >= u.h) { return; }

  var qv: array<vec3<f32>, 8>;
  for (var ok: u32 = 0u; ok < 8u; ok += 1u) { qv[ok] = vec3<f32>(0.0); }

  for (var ky: u32 = 0u; ky < 3u; ky += 1u) {
    let row_b = (lid.y + ky) * 10u + lid.x;
    for (var kx: u32 = 0u; kx < 3u; kx += 1u) {
      let tvb = (row_b + kx) * 24u;
      let tap = ky * 3u + kx;
      let vr0 = vec4<f32>(sh_v[tvb+0u], sh_v[tvb+3u], sh_v[tvb+6u], sh_v[tvb+9u]);
      let vr1 = vec4<f32>(sh_v[tvb+12u], sh_v[tvb+15u], sh_v[tvb+18u], sh_v[tvb+21u]);
      let vg0 = vec4<f32>(sh_v[tvb+1u], sh_v[tvb+4u], sh_v[tvb+7u], sh_v[tvb+10u]);
      let vg1 = vec4<f32>(sh_v[tvb+13u], sh_v[tvb+16u], sh_v[tvb+19u], sh_v[tvb+22u]);
      let vb0 = vec4<f32>(sh_v[tvb+2u], sh_v[tvb+5u], sh_v[tvb+8u], sh_v[tvb+11u]);
      let vb1 = vec4<f32>(sh_v[tvb+14u], sh_v[tvb+17u], sh_v[tvb+20u], sh_v[tvb+23u]);
      for (var ok: u32 = 0u; ok < 8u; ok += 1u) {
        let wb = u.act_off + (ok * 9u + tap) * 2u;
        let w0 = vec4<f32>(wt4[wb + 0u]);
        let w1 = vec4<f32>(wt4[wb + 1u]);
        qv[ok] += vec3<f32>(
          dot(vr0, w0) + dot(vr1, w1),
          dot(vg0, w0) + dot(vg1, w1),
          dot(vb0, w0) + dot(vb1, w1)
        );
      }
    }
  }

  let sb = (gid.y * u.w + gid.x) * 16u;
  let vb = (gid.y * u.w + gid.x) * 24u;
  let cvb = ((lid.y + 1u) * 10u + (lid.x + 1u)) * 24u;
  for (var k: u32 = 0u; k < 8u; k += 1u) {
    let vf = vec3<f32>(sh_v[cvb + k*3u], sh_v[cvb + k*3u + 1u], sh_v[cvb + k*3u + 2u]);
    let d = dot(qv[k], vf);
    let proj = min(d, 0.0) / (dot(vf, vf) + 1e-6);
    let gate = sigmoid_f(f32(new_s[sb + k * 2u].x)); // channel k*8 is lane .x of vec4 #(k*2)!
    let vn = vf + gate * (qv[k] - vf * proj);
    out_v[vb + k*3u + 0u] = vn.r;
    out_v[vb + k*3u + 1u] = vn.g;
    out_v[vb + k*3u + 2u] = vn.b;
  }
}
)WGSL";

// 11. Strictly convex 5x5 softmax settle (64 -> 48, 12x12 shared tile + online softmax!)
// Weight layout: [grp=0..5][ic=0..63][2 vec4: c4, a4]
// Dispatch: (ceil(W/8), ceil(H/8), 1)
inline constexpr const char* kSettleWgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt4: array<vec4<f16>>;
@group(0) @binding(2) var src_tex: texture_2d<f32>;
@group(0) @binding(3) var<storage, read> in_s: array<vec4<f16>>;
@group(0) @binding(4) var<storage, read_write> out_settled: array<f32>;

var<workgroup> sh_src: array<vec4<f32>, 144>; // 12x12 RGBA = 2,304 B

const kSettleOffs = array<vec2<u32>, 24>(
  vec2<u32>(0u,0u), vec2<u32>(1u,0u), vec2<u32>(2u,0u), vec2<u32>(3u,0u),
  vec2<u32>(4u,0u), vec2<u32>(0u,1u), vec2<u32>(1u,1u), vec2<u32>(2u,1u),
  vec2<u32>(3u,1u), vec2<u32>(4u,1u), vec2<u32>(0u,2u), vec2<u32>(1u,2u),
  vec2<u32>(3u,2u), vec2<u32>(4u,2u), vec2<u32>(0u,3u), vec2<u32>(1u,3u),
  vec2<u32>(2u,3u), vec2<u32>(3u,3u), vec2<u32>(4u,3u), vec2<u32>(0u,4u),
  vec2<u32>(1u,4u), vec2<u32>(2u,4u), vec2<u32>(3u,4u), vec2<u32>(4u,4u)
);

@compute @workgroup_size(8, 8, 1)
fn main(@builtin(global_invocation_id) gid: vec3<u32>,
        @builtin(local_invocation_id) lid: vec3<u32>,
        @builtin(workgroup_id) wid: vec3<u32>) {
  let tid = lid.y * 8u + lid.x;
  let bx0 = i32(wid.x * 8u) - 2;
  let by0 = i32(wid.y * 8u) - 2;
  for (var idx: u32 = tid; idx < 144u; idx += 64u) {
    let ty = idx / 12u; let tx = idx - ty * 12u;
    let iy = border_idx(by0 + i32(ty), i32(u.h), u.bv);
    let ix = border_idx(bx0 + i32(tx), i32(u.w), u.bu);
    sh_src[idx] = textureLoad(src_tex, vec2<i32>(ix, iy), 0);
  }
  workgroupBarrier();
  if (gid.x >= u.w || gid.y >= u.h) { return; }

  let see_cutout = (u.ak == 1u) || (u.ak == 2u);
  let xf = sh_src[(lid.y + 2u) * 12u + (lid.x + 2u)];

  var all_dead = (xf.a <= (1.0 / 255.0));
  if (see_cutout && all_dead) {
    for (var dy: u32 = 0u; dy < 5u; dy += 1u) {
      let rb = (lid.y + dy) * 12u + lid.x;
      for (var dx: u32 = 0u; dx < 5u; dx += 1u) {
        all_dead = all_dead && (sh_src[rb + dx].a <= (1.0 / 255.0));
      }
    }
  } else {
    all_dead = false;
  }

  let sb = (gid.y * u.w + gid.x) * 16u;
  let hide_c0 = see_cutout && (xf.a <= (1.0 / 255.0)) && (!all_dead);
  var c_max: f32 = select(0.0, -40.0, hide_c0);
  var c_sum: f32 = 1.0;
  var acc_rgb = vec3<f32>(0.0);
  var a_max: f32 = 0.0;
  var a_sum: f32 = 1.0;
  var acc_a: f32 = 0.0;

  for (var grp: u32 = 0u; grp < 6u; grp += 1u) {
    var clf = vec4<f32>(wt4[u.b_off + grp]);
    var alf = vec4<f32>(wt4[u.b_off + 6u + grp]);
    let wg = u.w_off + grp * 128u; // 64 ic * 2 vec4
    for (var k: u32 = 0u; k < 16u; k += 1u) {
      let s = vec4<f32>(in_s[sb + k]);
      let wb = wg + k * 8u;
      clf = fma(vec4<f32>(s.x), vec4<f32>(wt4[wb+0u]), clf); alf = fma(vec4<f32>(s.x), vec4<f32>(wt4[wb+1u]), alf);
      clf = fma(vec4<f32>(s.y), vec4<f32>(wt4[wb+2u]), clf); alf = fma(vec4<f32>(s.y), vec4<f32>(wt4[wb+3u]), alf);
      clf = fma(vec4<f32>(s.z), vec4<f32>(wt4[wb+4u]), clf); alf = fma(vec4<f32>(s.z), vec4<f32>(wt4[wb+5u]), alf);
      clf = fma(vec4<f32>(s.w), vec4<f32>(wt4[wb+6u]), clf); alf = fma(vec4<f32>(s.w), vec4<f32>(wt4[wb+7u]), alf);
    }

    let jb = grp * 4u;
    let o0 = kSettleOffs[jb + 0u]; let p0 = sh_src[(lid.y + o0.y) * 12u + (lid.x + o0.x)];
    let o1 = kSettleOffs[jb + 1u]; let p1 = sh_src[(lid.y + o1.y) * 12u + (lid.x + o1.x)];
    let o2 = kSettleOffs[jb + 2u]; let p2 = sh_src[(lid.y + o2.y) * 12u + (lid.x + o2.x)];
    let o3 = kSettleOffs[jb + 3u]; let p3 = sh_src[(lid.y + o3.y) * 12u + (lid.x + o3.x)];

    if (see_cutout && (!all_dead)) {
      if (p0.a <= (1.0 / 255.0)) { clf.x -= 40.0; }
      if (p1.a <= (1.0 / 255.0)) { clf.y -= 40.0; }
      if (p2.a <= (1.0 / 255.0)) { clf.z -= 40.0; }
      if (p3.a <= (1.0 / 255.0)) { clf.w -= 40.0; }
    }

    let cm_g = max(max(clf.x, clf.y), max(clf.z, clf.w));
    let cm_n = max(c_max, cm_g);
    let c_scale = exp(c_max - cm_n);
    let ec = exp(clf - vec4<f32>(cm_n));
    c_sum = c_sum * c_scale + ec.x + ec.y + ec.z + ec.w;
    acc_rgb = acc_rgb * c_scale
            + ec.x * (p0.rgb - xf.rgb) + ec.y * (p1.rgb - xf.rgb)
            + ec.z * (p2.rgb - xf.rgb) + ec.w * (p3.rgb - xf.rgb);
    c_max = cm_n;

    let am_g = max(max(alf.x, alf.y), max(alf.z, alf.w));
    let am_n = max(a_max, am_g);
    let a_scale = exp(a_max - am_n);
    let ea = exp(alf - vec4<f32>(am_n));
    a_sum = a_sum * a_scale + ea.x + ea.y + ea.z + ea.w;
    acc_a = acc_a * a_scale
          + ea.x * (p0.a - xf.a) + ea.y * (p1.a - xf.a)
          + ea.z * (p2.a - xf.a) + ea.w * (p3.a - xf.a);
    a_max = am_n;
  }

  let out_rgb = xf.rgb + acc_rgb / c_sum;
  let out_a = xf.a + acc_a / a_sum;
  let ob = (gid.y * u.w + gid.x) * 4u;
  out_settled[ob + 0u] = out_rgb.r;
  out_settled[ob + 1u] = out_rgb.g;
  out_settled[ob + 2u] = out_rgb.b;
  out_settled[ob + 3u] = out_a;
}
)WGSL";

// 12. V4 L2-Friendly Lockstep Head (64 -> 384; @workgroup_size(4, 4, 4) -> 4 phases/WG, 4.1 KB SRAM!)
// Weight layout: [phase=0..15][ic=0..63][6 vec4: r0, r1, a0, a1, d0, d1]
// Dispatch: (ceil(W/4), ceil(H/4), 4)
inline constexpr const char* kHeadOutWgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt4: array<vec4<f16>>;
@group(0) @binding(2) var src_tex: texture_2d<f32>;
@group(0) @binding(3) var<storage, read> in_s: array<vec4<f16>>;
@group(0) @binding(4) var<storage, read> in_v: array<f32>;
@group(0) @binding(5) var<storage, read> in_settled: array<f32>;
@group(0) @binding(6) var dst_tex: texture_storage_2d<rgba8unorm, write>;

var<workgroup> sh_ns: array<vec4<f32>, 36>;   // 6x6 settled = 576 B
var<workgroup> sh_s:  array<vec4<f16>, 256>;  // 16 px * 16 vec4 = 2,048 B
var<workgroup> sh_v:  array<f32, 384>;        // 16 px * 24 floats = 1,536 B
var<workgroup> sh_info: array<vec4<f32>, 16>; // (scale_v, src_a, y_min, y_max)
var<workgroup> sh_dead: array<u32, 16>;

const kHeadOffs = array<vec2<u32>, 8>(
  vec2<u32>(0u,0u), vec2<u32>(1u,0u), vec2<u32>(2u,0u),
  vec2<u32>(0u,1u),                   vec2<u32>(2u,1u),
  vec2<u32>(0u,2u), vec2<u32>(1u,2u), vec2<u32>(2u,2u)
);

fn cap_ray(d_mag: f32, room: f32) -> f32 {
  return select(1.0, min(1.0, room / max(d_mag, 1e-6)), d_mag > 1e-6);
}

@compute @workgroup_size(4, 4, 4)
fn main(@builtin(local_invocation_id) lid: vec3<u32>,
        @builtin(workgroup_id) wid: vec3<u32>) {
  let tid = (lid.z * 4u + lid.y) * 4u + lid.x;
  let bx0 = i32(wid.x * 4u) - 1;
  let by0 = i32(wid.y * 4u) - 1;
  if (tid < 36u) {
    let ty = tid / 6u; let tx = tid - ty * 6u;
    let iy = u32(border_idx(by0 + i32(ty), i32(u.h), u.bv));
    let ix = u32(border_idx(bx0 + i32(tx), i32(u.w), u.bu));
    let nb = (iy * u.w + ix) * 4u;
    sh_ns[tid] = vec4<f32>(in_settled[nb], in_settled[nb+1u], in_settled[nb+2u], in_settled[nb+3u]);
  }
  for (var idx: u32 = tid; idx < 256u; idx += 64u) {
    let p = idx >> 4u; let k = idx & 15u;
    let gx = min(wid.x * 4u + (p & 3u), u.w - 1u);
    let gy = min(wid.y * 4u + (p >> 2u), u.h - 1u);
    sh_s[idx] = in_s[(gy * u.w + gx) * 16u + k];
  }
  for (var idx: u32 = tid; idx < 384u; idx += 64u) {
    let p = idx / 24u; let j = idx - p * 24u;
    let gx = min(wid.x * 4u + (p & 3u), u.w - 1u);
    let gy = min(wid.y * 4u + (p >> 2u), u.h - 1u);
    sh_v[idx] = in_v[(gy * u.w + gx) * 24u + j];
  }
  workgroupBarrier();

  if (tid < 16u) {
    let px = tid & 3u; let py = tid >> 2u;
    let ns0 = sh_ns[(py + 1u) * 6u + (px + 1u)];
    let thr_a = 1.0 / 255.0;
    var all_d = (ns0.a <= thr_a);
    var rgb_min = ns0.rgb; var rgb_max = ns0.rgb;
    let ly0 = luma_rgb(ns0.rgb);
    var y_min = ly0; var y_max = ly0;
    for (var j: u32 = 0u; j < 8u; j += 1u) {
      let o = kHeadOffs[j];
      let p = sh_ns[(py + o.y) * 6u + (px + o.x)];
      all_d = all_d && (p.a <= thr_a);
      rgb_min = min(rgb_min, p.rgb); rgb_max = max(rgb_max, p.rgb);
      let ly = luma_rgb(p.rgb);
      y_min = min(y_min, ly); y_max = max(y_max, ly);
    }
    let span = rgb_max - rgb_min;
    let contrast = max(span.r, max(span.g, span.b));
    let vb = tid * 24u;
    var v_sq: f32 = 0.0;
    for (var j: u32 = 0u; j < 8u; j += 1u) {
      let vj = vec3<f32>(sh_v[vb + j*3u], sh_v[vb + j*3u + 1u], sh_v[vb + j*3u + 2u]);
      v_sq += dot(vj, vj);
    }
    let gx = min(wid.x * 4u + px, u.w - 1u);
    let gy = min(wid.y * 4u + py, u.h - 1u);
    let src_a = textureLoad(src_tex, vec2<i32>(i32(gx), i32(gy)), 0).a;
    sh_info[tid] = vec4<f32>(contrast * inverseSqrt(v_sq + 1e-6), src_a, y_min, y_max);
    sh_dead[tid] = select(0u, 1u, all_d);
  }
  workgroupBarrier();

  let gx = wid.x * 4u + lid.x;
  let gy = wid.y * 4u + lid.y;
  if (gx >= u.w || gy >= u.h) { return; }

  let p_idx = lid.y * 4u + lid.x;
  let ph = wid.z * 4u + lid.z;
  let bb = u.b_off + ph * 6u;
  var r0 = vec4<f32>(wt4[bb + 0u]); var r1 = vec4<f32>(wt4[bb + 1u]);
  var a0 = vec4<f32>(wt4[bb + 2u]); var a1 = vec4<f32>(wt4[bb + 3u]);
  var d0 = vec4<f32>(wt4[bb + 4u]); var d1 = vec4<f32>(wt4[bb + 5u]);

  let sb = p_idx * 16u;
  let wp = u.w_off + ph * 384u; // 64 ic * 6 vec4
  for (var k: u32 = 0u; k < 16u; k += 1u) {
    let sv = vec4<f32>(sh_s[sb + k]);
    let wb = wp + k * 24u;
    let sx = vec4<f32>(sv.x);
    r0 = fma(sx, vec4<f32>(wt4[wb+0u]), r0);  r1 = fma(sx, vec4<f32>(wt4[wb+1u]), r1);
    a0 = fma(sx, vec4<f32>(wt4[wb+2u]), a0);  a1 = fma(sx, vec4<f32>(wt4[wb+3u]), a1);
    d0 = fma(sx, vec4<f32>(wt4[wb+4u]), d0);  d1 = fma(sx, vec4<f32>(wt4[wb+5u]), d1);
    let sy = vec4<f32>(sv.y);
    r0 = fma(sy, vec4<f32>(wt4[wb+6u]), r0);  r1 = fma(sy, vec4<f32>(wt4[wb+7u]), r1);
    a0 = fma(sy, vec4<f32>(wt4[wb+8u]), a0);  a1 = fma(sy, vec4<f32>(wt4[wb+9u]), a1);
    d0 = fma(sy, vec4<f32>(wt4[wb+10u]), d0); d1 = fma(sy, vec4<f32>(wt4[wb+11u]), d1);
    let sz = vec4<f32>(sv.z);
    r0 = fma(sz, vec4<f32>(wt4[wb+12u]), r0); r1 = fma(sz, vec4<f32>(wt4[wb+13u]), r1);
    a0 = fma(sz, vec4<f32>(wt4[wb+14u]), a0); a1 = fma(sz, vec4<f32>(wt4[wb+15u]), a1);
    d0 = fma(sz, vec4<f32>(wt4[wb+16u]), d0); d1 = fma(sz, vec4<f32>(wt4[wb+17u]), d1);
    let sw = vec4<f32>(sv.w);
    r0 = fma(sw, vec4<f32>(wt4[wb+18u]), r0); r1 = fma(sw, vec4<f32>(wt4[wb+19u]), r1);
    a0 = fma(sw, vec4<f32>(wt4[wb+20u]), a0); a1 = fma(sw, vec4<f32>(wt4[wb+21u]), a1);
    d0 = fma(sw, vec4<f32>(wt4[wb+22u]), d0); d1 = fma(sw, vec4<f32>(wt4[wb+23u]), d1);
  }

  let ns0 = sh_ns[(lid.y + 1u) * 6u + (lid.x + 1u)];
  let info = sh_info[p_idx];
  let thr_a = 1.0 / 255.0;
  let see_cutout = (u.ak == 1u) || (u.ak == 2u);
  let hide_mask = see_cutout && (sh_dead[p_idx] == 0u);

  if (hide_mask) {
    if (sh_ns[(lid.y + 0u) * 6u + (lid.x + 0u)].a <= thr_a) { r0.x -= 40.0; }
    if (sh_ns[(lid.y + 0u) * 6u + (lid.x + 1u)].a <= thr_a) { r0.y -= 40.0; }
    if (sh_ns[(lid.y + 0u) * 6u + (lid.x + 2u)].a <= thr_a) { r0.z -= 40.0; }
    if (sh_ns[(lid.y + 1u) * 6u + (lid.x + 0u)].a <= thr_a) { r0.w -= 40.0; }
    if (sh_ns[(lid.y + 1u) * 6u + (lid.x + 2u)].a <= thr_a) { r1.x -= 40.0; }
    if (sh_ns[(lid.y + 2u) * 6u + (lid.x + 0u)].a <= thr_a) { r1.y -= 40.0; }
    if (sh_ns[(lid.y + 2u) * 6u + (lid.x + 1u)].a <= thr_a) { r1.z -= 40.0; }
    if (sh_ns[(lid.y + 2u) * 6u + (lid.x + 2u)].a <= thr_a) { r1.w -= 40.0; }
  }
  let r_c = select(0.0, -40.0, hide_mask && (ns0.a <= thr_a));
  let r_max = max(r_c, max(max(max(r0.x, r0.y), max(r0.z, r0.w)), max(max(r1.x, r1.y), max(r1.z, r1.w))));
  let er0 = exp(r0 - vec4<f32>(r_max));
  let er1 = exp(r1 - vec4<f32>(r_max));
  let inv_r = 1.0 / (exp(r_c - r_max) + er0.x + er0.y + er0.z + er0.w + er1.x + er1.y + er1.z + er1.w);

  let a_max = max(0.0, max(max(max(a0.x, a0.y), max(a0.z, a0.w)), max(max(a1.x, a1.y), max(a1.z, a1.w))));
  let ea0 = exp(a0 - vec4<f32>(a_max));
  let ea1 = exp(a1 - vec4<f32>(a_max));
  let inv_a = 1.0 / (exp(-a_max) + ea0.x + ea0.y + ea0.z + ea0.w + ea1.x + ea1.y + ea1.z + ea1.w);

  var acc_rgb = vec3<f32>(0.0);
  var acc_a: f32 = 0.0;
  for (var j: u32 = 0u; j < 8u; j += 1u) {
    let o = kHeadOffs[j];
    let p = sh_ns[(lid.y + o.y) * 6u + (lid.x + o.x)];
    let wr = select(er1[j - 4u], er0[j], j < 4u);
    let wa = select(ea1[j - 4u], ea0[j], j < 4u);
    acc_rgb += wr * (p.rgb - ns0.rgb);
    acc_a += wa * (p.a - ns0.a);
  }
  let rgb_base = ns0.rgb + acc_rgb * inv_r;
  let opacity = ns0.a + acc_a * inv_a;

  let c0 = tanh(d0) * vec4<f32>(wt4[u.g_off + 0u]);
  let c1 = tanh(d1) * vec4<f32>(wt4[u.g_off + 1u]);
  let c_mean = (c0.x + c0.y + c0.z + c0.w + c1.x + c1.y + c1.z + c1.w) * 0.125;
  let cm0 = c0 - vec4<f32>(c_mean);
  let cm1 = c1 - vec4<f32>(c_mean);

  let vb = p_idx * 24u;
  var d_vec = vec3<f32>(0.0);
  for (var j: u32 = 0u; j < 8u; j += 1u) {
    let vj = vec3<f32>(sh_v[vb + j*3u], sh_v[vb + j*3u + 1u], sh_v[vb + j*3u + 2u]);
    let cj = select(cm1[j - 4u], cm0[j], j < 4u);
    d_vec += cj * vj;
  }
  d_vec *= info.x;

  let st_r = max(select(rgb_base.r, 1.0 - rgb_base.r, d_vec.r >= 0.0), 0.0);
  let st_g = max(select(rgb_base.g, 1.0 - rgb_base.g, d_vec.g >= 0.0), 0.0);
  let st_b = max(select(rgb_base.b, 1.0 - rgb_base.b, d_vec.b >= 0.0), 0.0);
  var ray_s = min(cap_ray(abs(d_vec.r), st_r), min(cap_ray(abs(d_vec.g), st_g), cap_ray(abs(d_vec.b), st_b)));
  let m0 = bitcast<f32>(u.m0_bits);
  let m1 = bitcast<f32>(u.m1_bits);
  if (max(m0, m1) >= 0.0) {
    let y_span = info.w - info.z;
    let by = luma_rgb(rgb_base);
    let dy = luma_rgb(d_vec);
    if (m0 >= 0.0) { ray_s = min(ray_s, cap_ray(-dy, max(by - info.z + m0 * y_span, 0.0))); }
    if (m1 >= 0.0) { ray_s = min(ray_s, cap_ray(dy, max(info.w - by + m1 * y_span, 0.0))); }
  }
  let out_rgb = clamp(rgb_base + d_vec * ray_s, vec3<f32>(0.0), vec3<f32>(1.0));

  var out_a = clamp(opacity, 0.0, 1.0);
  if (u.is_const_a != 0u || u.ak == 4u) {
    out_a = info.y;
  } else if (u.ak == 0u) {
    out_a = 1.0;
  } else if (u.ak == 5u) {
    let thr = 128.0 / 255.0;
    out_a = select(min(opacity, 127.0 / 255.0), max(opacity, thr), info.y >= thr);
  }

  let ox = i32(gx * 4u + (ph & 3u));
  let oy = i32(gy * 4u + (ph >> 2u));
  textureStore(dst_tex, vec2<i32>(ox, oy), vec4<f32>(out_rgb, out_a));
}
)WGSL";

// Dual-IA8 TLUT joint pack/unpack shaders (GameCube split RG/BA palettes -> single joint RGBA8 upscale)
inline constexpr const char* kDualIa8PackWgsl = R"WGSL(
@group(0) @binding(0) var src_rg: texture_2d<f32>;
@group(0) @binding(1) var src_ba: texture_2d<f32>;
@group(0) @binding(2) var dst_rgba: texture_storage_2d<rgba8unorm, write>;

@compute @workgroup_size(8, 8, 1)
fn main(@builtin(global_invocation_id) gid: vec3<u32>) {
  let dims = textureDimensions(src_rg);
  if (gid.x >= dims.x || gid.y >= dims.y) { return; }
  let c = vec2<i32>(i32(gid.x), i32(gid.y));
  let rg = textureLoad(src_rg, c, 0);
  let ba = textureLoad(src_ba, c, 0);
  textureStore(dst_rgba, c, vec4<f32>(rg.a, rg.r, ba.a, ba.r));
}
)WGSL";

inline constexpr const char* kDualIa8UnpackWgsl = R"WGSL(
@group(0) @binding(0) var src_rgba: texture_2d<f32>;
@group(0) @binding(1) var dst_rg: texture_storage_2d<rgba8unorm, write>;
@group(0) @binding(2) var dst_ba: texture_storage_2d<rgba8unorm, write>;

@compute @workgroup_size(8, 8, 1)
fn main(@builtin(global_invocation_id) gid: vec3<u32>) {
  let dims = textureDimensions(src_rgba);
  if (gid.x >= dims.x || gid.y >= dims.y) { return; }
  let c = vec2<i32>(i32(gid.x), i32(gid.y));
  let p = textureLoad(src_rgba, c, 0);
  textureStore(dst_rg, c, vec4<f32>(p.g, p.g, p.g, p.r));
  textureStore(dst_ba, c, vec4<f32>(p.a, p.a, p.a, p.b));
}
)WGSL";

}  // namespace aurora::gfx::worker_v2_rt
