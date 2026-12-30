// APIS Scout V2.1 Packed vec4<f16> WebGPU Compute Shaders
#pragma once

namespace aurora::gfx::scout_v21 {

inline constexpr const char* kCommonF16Wgsl = R"WGSL(
enable f16;

struct Params {
  w: u32,
  h: u32,
  zw: u32,
  zh: u32,
  qw: u32,
  qh: u32,
  c_in: u32,
  c_out: u32,
  k_size: u32,
  fmt_id: u32,
  ak_ov: u32,
  bu: u32,
  bv: u32,
  w_off: u32,
  b_off: u32,
  g_off: u32,
  act_off: u32,
  lut_off: u32,
  flag0: u32,
  flag1: u32,
  m0_bits: u32,
  m1_bits: u32,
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

fn silu(x: f32) -> f32 { return x / (1.0 + exp(-x)); }
fn silu4(x: vec4<f32>) -> vec4<f32> { return x / (vec4<f32>(1.0) + exp(-x)); }
fn sigmoid_f(x: f32) -> f32 { return 1.0 / (1.0 + exp(-x)); }
fn luma_rgb(rgb: vec3<f32>) -> f32 { return (rgb.r + 2.0 * rgb.g + rgb.b) * 0.25; }

fn soft_shrink_delta(v: f32, tau: f32) -> f32 {
  let s = select(-1.0, 1.0, v >= 0.0);
  let shrunk = select(0.0, s * max(abs(v) - tau, 0.0), v != 0.0);
  return shrunk - v;
}
)WGSL";

// Note: All f16 weights live in wt4: array<vec4<f16>>, while codec.lut & scalar biases/gains
// that need arbitrary scalar access (like 402-stride codec.lut or 19x19 rel) live in wt_s: array<f16>
// — or even simpler: pad each codec.lut row from 402 -> 404 (still tiny: 76*404*2 = 61 KB!) so
// h_shift/h_scale/q_shift/q_scale are 4-aligned vec4<f16> directly inside wt4!!
// Let's pack codec.lut as: [18 shrink18 + 2 pad = 20 (5 vec4)] + [64 h_shift (16 vec4)] + [64 h_scale (16 vec4)]
//                          + [128 q_shift (32 vec4)] + [128 q_scale (32 vec4)] = 101 vec4<f16> per row!
// And quarter_look.rel as 4 heads x 364 (padded from 361 -> 364 = 91 vec4<f16> per head)!
// Then EVERYTHING fits in ONE SINGLE `wt4: array<vec4<f16>>` buffer with ZERO unaligned loads!!

// 1. Stem prep (FP32 Haar/WHT math -> writes packed vec4<f16> shape32 [8 vec4/px] + FP32 v [24 f32/px])
inline constexpr const char* kStemPrepF16Wgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt4: array<vec4<f16>>;
@group(0) @binding(2) var src_tex: texture_2d<f32>;
@group(0) @binding(3) var<storage, read> g_meta: array<u32>;
@group(0) @binding(4) var<storage, read_write> out_shape4: array<vec4<f16>>;
@group(0) @binding(5) var<storage, read_write> out_v: array<f32>;

fn load_art(ix: i32, iy: i32, see_cutout: bool) -> vec4<f32> {
  let bx = border_idx(ix, i32(u.w), u.bu);
  let by = border_idx(iy, i32(u.h), u.bv);
  let p = textureLoad(src_tex, vec2<i32>(bx, by), 0);
  if (see_cutout && p.a <= (1.0 / 255.0)) {
    return vec4<f32>(0.0, 0.0, 0.0, p.a);
  }
  return p;
}

fn lut_shrink(lut_row4: u32, idx: u32) -> f32 {
  return f32(wt4[lut_row4 + (idx >> 2u)][idx & 3u]);
}

@compute @workgroup_size(8, 8, 1)
fn main(@builtin(global_invocation_id) gid: vec3<u32>) {
  if (gid.x >= u.w || gid.y >= u.h) { return; }
  let x = i32(gid.x);
  let y = i32(gid.y);
  let ak = g_meta[0];
  let see_cutout = (ak == 1u) || (ak == 2u);
  let fmt = select(18u, u.fmt_id, u.fmt_id < 18u);
  let lut_row4 = u.lut_off + (fmt * 4u + min(ak, 3u)) * 101u;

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

  var ymin = y9[0];
  var ymax = y9[0];
  for (var k: u32 = 1u; k < 9u; k += 1u) {
    ymin = min(ymin, y9[k]);
    ymax = max(ymax, y9[k]);
  }

  // 2x2 Haar 3 AC shrinkage
  let bx2 = x & (~1);
  let by2 = y & (~1);
  let sx2 = select(-1.0, 1.0, (x & 1) == 0);
  let sy2 = select(-1.0, 1.0, (y & 1) == 0);
  let p00 = load_art(bx2 + 0, by2 + 0, see_cutout).rgb;
  let p01 = load_art(bx2 + 1, by2 + 0, see_cutout).rgb;
  let p10 = load_art(bx2 + 0, by2 + 1, see_cutout).rgb;
  let p11 = load_art(bx2 + 1, by2 + 1, see_cutout).rgb;
  let t20 = lut_shrink(lut_row4, 0u);
  let t21 = lut_shrink(lut_row4, 1u);
  let t22 = lut_shrink(lut_row4, 2u);
  var rec2 = vec3<f32>(0.0);
  for (var ch: u32 = 0u; ch < 3u; ch += 1u) {
    let a1 = 0.5 * (p00[ch] - p01[ch] + p10[ch] - p11[ch]);
    let a2 = 0.5 * (p00[ch] + p01[ch] - p10[ch] - p11[ch]);
    let a3 = 0.5 * (p00[ch] - p01[ch] - p10[ch] + p11[ch]);
    rec2[ch] = 0.5 * (sx2 * soft_shrink_delta(a1, t20) +
                      sy2 * soft_shrink_delta(a2, t21) +
                      (sx2 * sy2) * soft_shrink_delta(a3, t22));
  }

  // 4x4 WHT 15 AC shrinkage
  let bx4 = x & (~3);
  let by4 = y & (~3);
  let lx4 = u32(x & 3);
  let ly4 = u32(y & 3);
  var wht_patch: array<vec3<f32>, 16>;
  for (var py: i32 = 0; py < 4; py += 1) {
    for (var px: i32 = 0; px < 4; px += 1) {
      wht_patch[u32(py * 4 + px)] = load_art(bx4 + px, by4 + py, see_cutout).rgb;
    }
  }
  let h1_mat = array<vec4<f32>, 4>(
    vec4<f32>( 0.5,  0.5,  0.5,  0.5),
    vec4<f32>( 0.5, -0.5,  0.5, -0.5),
    vec4<f32>( 0.5,  0.5, -0.5, -0.5),
    vec4<f32>( 0.5, -0.5, -0.5,  0.5)
  );
  let wy = vec4<f32>(h1_mat[0][ly4], h1_mat[1][ly4], h1_mat[2][ly4], h1_mat[3][ly4]);
  let wx = vec4<f32>(h1_mat[0][lx4], h1_mat[1][lx4], h1_mat[2][lx4], h1_mat[3][lx4]);

  var rec4 = vec3<f32>(0.0);
  for (var ch: u32 = 0u; ch < 3u; ch += 1u) {
    var r: array<vec4<f32>, 4>;
    for (var row: u32 = 0u; row < 4u; row += 1u) {
      let a = wht_patch[row * 4u + 0u][ch];
      let b = wht_patch[row * 4u + 1u][ch];
      let c = wht_patch[row * 4u + 2u][ch];
      let d = wht_patch[row * 4u + 3u][ch];
      r[row] = vec4<f32>(
        (a + b + c + d) * 0.5,
        (a - b + c - d) * 0.5,
        (a + b - c - d) * 0.5,
        (a - b - c + d) * 0.5
      );
    }
    var acc: f32 = 0.0;
    for (var col: u32 = 0u; col < 4u; col += 1u) {
      let a = r[0][col]; let b = r[1][col]; let c = r[2][col]; let d = r[3][col];
      let modes = vec4<f32>((a+b+c+d)*0.5, (a-b+c-d)*0.5, (a+b-c-d)*0.5, (a-b-c+d)*0.5);
      for (var i: u32 = 0u; i < 4u; i += 1u) {
        let midx = i * 4u + col;
        if (midx > 0u) {
          let tau = lut_shrink(lut_row4, 3u + midx - 1u);
          acc += soft_shrink_delta(modes[i], tau) * wy[i] * wx[col];
        }
      }
    }
    rec4[ch] = acc;
  }

  let delta_rgb = (rec2 + rec4) * 0.5;
  let max_d = max(abs(delta_rgb.r), max(abs(delta_rgb.g), abs(delta_rgb.b)));
  let energy = select(0.0, sqrt(dot(delta_rgb, delta_rgb) / 3.0 + 1e-12), max_d > 0.0);

  let cos_tbl = array<f32, 4>(1.0, 0.0, -1.0, 0.0);
  let sin_tbl = array<f32, 4>(0.0, 1.0, 0.0, -1.0);
  let sb = (gid.y * u.w + gid.x) * 8u;
  out_shape4[sb + 0u] = vec4<f16>(f16(y9[1]-y9[0]), f16(y9[2]-y9[0]), f16(y9[3]-y9[0]), f16(y9[4]-y9[0]));
  out_shape4[sb + 1u] = vec4<f16>(f16(y9[5]-y9[0]), f16(y9[6]-y9[0]), f16(y9[7]-y9[0]), f16(y9[8]-y9[0]));
  out_shape4[sb + 2u] = vec4<f16>(f16(n9[1].a-n9[0].a), f16(n9[2].a-n9[0].a), f16(n9[3].a-n9[0].a), f16(n9[4].a-n9[0].a));
  out_shape4[sb + 3u] = vec4<f16>(f16(n9[5].a-n9[0].a), f16(n9[6].a-n9[0].a), f16(n9[7].a-n9[0].a), f16(n9[8].a-n9[0].a));
  out_shape4[sb + 4u] = vec4<f16>(f16(dot(v[0],v[7])), f16(dot(v[1],v[6])), f16(dot(v[2],v[5])), f16(dot(v[3],v[4])));
  out_shape4[sb + 5u] = vec4<f16>(f16(ymax - ymin), f16(y9[0]), f16(n9[0].a), f16(1.0));
  out_shape4[sb + 6u] = vec4<f16>(f16(cos_tbl[gid.x & 3u]), f16(sin_tbl[gid.x & 3u]), f16(cos_tbl[gid.y & 3u]), f16(sin_tbl[gid.y & 3u]));
  out_shape4[sb + 7u] = vec4<f16>(f16(delta_rgb.r), f16(delta_rgb.g), f16(delta_rgb.b), f16(energy));
}
)WGSL";




// 2. Stem conv (V4: @workgroup_size(4, 4, 4), 18x6 tile = 6.9 KB, 4 oc4 slices/WG -> gz=2, 4x weight reuse, f32 acc!)
// Weight layout: [oc4=0..7][tap=0..8][ic=0..31]
// Dispatch: (ceil(W/16), ceil(H/4), 2)
inline constexpr const char* kStemConvF16Wgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt4: array<vec4<f16>>;
@group(0) @binding(2) var<storage, read> in_a: array<vec4<f16>>;
@group(0) @binding(3) var<storage, read> in_b: array<vec4<f16>>;
@group(0) @binding(4) var<storage, read_write> out_a: array<vec4<f16>>;
@group(0) @binding(5) var<storage, read_write> out_b: array<vec4<f16>>;
@group(0) @binding(6) var<storage, read> g_meta: array<u32>;

var<workgroup> sh_tile: array<vec4<f16>, 864>; // 18x6 * 8 vec4<f16> = 6,912 B

@compute @workgroup_size(4, 4, 4)
fn main(@builtin(local_invocation_id) lid: vec3<u32>,
        @builtin(workgroup_id) wid: vec3<u32>) {
  let tid = (lid.z * 4u + lid.y) * 4u + lid.x; // 0..63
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

  let oc4 = wid.z * 4u + lid.z; // 0..7
  let b = vec4<f32>(wt4[u.b_off + oc4]);
  var p0 = b; var p1 = b; var p2 = b; var p3 = b;

  let lx0 = lid.x * 4u;
  let w_oc = u.w_off + oc4 * 288u;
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
  let z0 = vec4<f32>(0.0);
  let py_off = (gy & 3u) * 4u;
  let row_o = gy * u.w;
  out_a[(row_o + gx0) * 8u + oc4] = vec4<f16>(select(p0 * sl, p0, p0 >= z0) + vec4<f32>(wt4[u.g_off + (py_off + (gx0 & 3u)) * 8u + oc4]));
  if (gx0 + 1u < u.w) { out_a[(row_o + gx0 + 1u) * 8u + oc4] = vec4<f16>(select(p1 * sl, p1, p1 >= z0) + vec4<f32>(wt4[u.g_off + (py_off + ((gx0 + 1u) & 3u)) * 8u + oc4])); }
  if (gx0 + 2u < u.w) { out_a[(row_o + gx0 + 2u) * 8u + oc4] = vec4<f16>(select(p2 * sl, p2, p2 >= z0) + vec4<f32>(wt4[u.g_off + (py_off + ((gx0 + 2u) & 3u)) * 8u + oc4])); }
  if (gx0 + 3u < u.w) { out_a[(row_o + gx0 + 3u) * 8u + oc4] = vec4<f16>(select(p3 * sl, p3, p3 >= z0) + vec4<f32>(wt4[u.g_off + (py_off + ((gx0 + 3u) & 3u)) * 8u + oc4])); }
}
)WGSL";

// 3. Half-down (V4: L2-friendly gz=4! @workgroup_size(4, 4, 4) -> 4 oc4 slices/WG share input, 2x1 px/thread, f32 acc!)
// Weight layout: [oc4=0..15][tap=0..8][ic=0..31]
// Dispatch: (ceil(zw/8), ceil(zh/4), 4)
inline constexpr const char* kHalfDownF16Wgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt4: array<vec4<f16>>;
@group(0) @binding(2) var<storage, read> in_a: array<vec4<f16>>;
@group(0) @binding(3) var<storage, read> in_b: array<vec4<f16>>;
@group(0) @binding(4) var<storage, read_write> out_a: array<vec4<f16>>;
@group(0) @binding(5) var<storage, read_write> out_b: array<vec4<f16>>;
@group(0) @binding(6) var<storage, read> g_meta: array<u32>;

var<workgroup> sh_tile: array<vec4<f16>, 1440>; // 18x10 * 8 vec4<f16> = 11,520 B (covers 8x4 stride-2 outputs!)

@compute @workgroup_size(4, 4, 4)
fn main(@builtin(local_invocation_id) lid: vec3<u32>,
        @builtin(workgroup_id) wid: vec3<u32>) {
  let tid = (lid.z * 4u + lid.y) * 4u + lid.x;
  let w_e = i32(u.zw * 2u);
  let h_e = i32(u.zh * 2u);
  let bx0 = i32(wid.x * 16u) - 1;
  let by0 = i32(wid.y * 8u) - 1;
  for (var idx: u32 = tid; idx < 180u; idx += 64u) {
    let ty = idx / 18u;
    let tx = idx - ty * 18u;
    let ey = border_idx(by0 + i32(ty), h_e, u.bv);
    let iy = u32(border_idx(ey, i32(u.h), u.bv));
    let ex = border_idx(bx0 + i32(tx), w_e, u.bu);
    let ix = u32(border_idx(ex, i32(u.w), u.bu));
    let ib = (iy * u.w + ix) * 8u;
    let tb = idx * 8u;
    sh_tile[tb + 0u] = in_a[ib + 0u]; sh_tile[tb + 1u] = in_a[ib + 1u];
    sh_tile[tb + 2u] = in_a[ib + 2u]; sh_tile[tb + 3u] = in_a[ib + 3u];
    sh_tile[tb + 4u] = in_a[ib + 4u]; sh_tile[tb + 5u] = in_a[ib + 5u];
    sh_tile[tb + 6u] = in_a[ib + 6u]; sh_tile[tb + 7u] = in_a[ib + 7u];
  }
  workgroupBarrier();

  let zy = wid.y * 4u + lid.y;
  let zx0 = wid.x * 8u + lid.x * 2u;
  if (zy >= u.zh || zx0 >= u.zw) { return; }

  let oc4 = wid.z * 4u + lid.z;
  let b = vec4<f32>(wt4[u.b_off + oc4]);
  var p0 = b; var p1 = b;
  let lx0 = lid.x * 4u;
  let ly0 = lid.y * 2u;
  let w_oc = u.w_off + oc4 * 288u;

  for (var ky: u32 = 0u; ky < 3u; ky += 1u) {
    let row_b = (ly0 + ky) * 18u + lx0;
    for (var kx: u32 = 0u; kx < 3u; kx += 1u) {
      let t0 = (row_b + kx) * 8u;
      let w_t = w_oc + (ky * 3u + kx) * 32u;
      for (var k: u32 = 0u; k < 8u; k += 1u) {
        let x0 = vec4<f32>(sh_tile[t0 + k]);
        let x1 = vec4<f32>(sh_tile[t0 + 16u + k]); // stride-2 along x!
        let wb = w_t + k * 4u;
        let w0 = vec4<f32>(wt4[wb + 0u]); p0 = fma(vec4<f32>(x0.x), w0, p0); p1 = fma(vec4<f32>(x1.x), w0, p1);
        let w1 = vec4<f32>(wt4[wb + 1u]); p0 = fma(vec4<f32>(x0.y), w1, p0); p1 = fma(vec4<f32>(x1.y), w1, p1);
        let w2 = vec4<f32>(wt4[wb + 2u]); p0 = fma(vec4<f32>(x0.z), w2, p0); p1 = fma(vec4<f32>(x1.z), w2, p1);
        let w3 = vec4<f32>(wt4[wb + 3u]); p0 = fma(vec4<f32>(x0.w), w3, p0); p1 = fma(vec4<f32>(x1.w), w3, p1);
      }
    }
  }

  out_a[(zy * u.zw + zx0) * 16u + oc4] = vec4<f16>(silu4(p0));
  if (zx0 + 1u < u.zw) { out_a[(zy * u.zw + zx0 + 1u) * 16u + oc4] = vec4<f16>(silu4(p1)); }
}
)WGSL";

// 4. CondMix Step A (V4: L2-friendly gz=C/16! @workgroup_size(4, 4, 4) loads 32 normalized px into 8 KB SRAM once!)
// 4 oc4 slices/WG share the 8 KB normalized input tile -> 4x fewer RMSNorm passes + 4x less DRAM vs V3 + 2x weight reuse!
// Weight layout: [oc4=0..C/4-1][ic=0..C-1][2 vec4: wa, wg]
// Dispatch: (ceil(W/8), ceil(H/4), C/16)
inline constexpr const char* kCondMixInpF16Wgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt4: array<vec4<f16>>;
@group(0) @binding(2) var<storage, read> in_a: array<vec4<f16>>;
@group(0) @binding(3) var<storage, read> in_b: array<vec4<f16>>;
@group(0) @binding(4) var<storage, read_write> out_a: array<vec4<f16>>;
@group(0) @binding(5) var<storage, read_write> out_b: array<vec4<f16>>;
@group(0) @binding(6) var<storage, read> g_meta: array<u32>;

var<workgroup> sh_x: array<vec4<f16>, 1024>; // 32 pixels * up to 32 vec4<f16> = 8,192 B

@compute @workgroup_size(4, 4, 4)
fn main(@builtin(local_invocation_id) lid: vec3<u32>,
        @builtin(workgroup_id) wid: vec3<u32>) {
  let tid = (lid.z * 4u + lid.y) * 4u + lid.x; // 0..63
  let C4 = u.c_in;
  let C = C4 * 4u;
  let ak = g_meta[0];
  let fmt = select(18u, u.fmt_id, u.fmt_id < 18u);
  let lut_sh4 = u.lut_off + (fmt * 4u + min(ak, 3u)) * 101u + u.flag0;
  let lut_sc4 = lut_sh4 + C4;

  // First 32 threads each normalize 1 pixel of the 8x4 tile into sh_x (coalesced & zero duplicate RMSNorm!)
  if (tid < 32u) {
    let py = tid >> 3u;
    let px = tid & 7u;
    let gx = min(wid.x * 8u + px, u.w - 1u);
    let gy = min(wid.y * 4u + py, u.h - 1u);
    let base = (gy * u.w + gx) * C4;
    var sq: f32 = 0.0;
    for (var k: u32 = 0u; k < C4; k += 1u) {
      let vf = vec4<f32>(in_a[base + k]);
      sq += dot(vf, vf);
    }
    let rms = inverseSqrt(sq / f32(C) + 1e-5);
    let sb = tid * C4;
    for (var k: u32 = 0u; k < C4; k += 1u) {
      let vf = vec4<f32>(in_a[base + k]) * rms * (vec4<f32>(1.0) + vec4<f32>(wt4[lut_sc4 + k])) + vec4<f32>(wt4[lut_sh4 + k]);
      sh_x[sb + k] = vec4<f16>(vf);
    }
  }
  workgroupBarrier();

  let gy = wid.y * 4u + lid.y;
  let gx0 = wid.x * 8u + lid.x * 2u;
  if (gy >= u.h || gx0 >= u.w) { return; }

  let oc4 = wid.z * 4u + lid.z;
  let ba = vec4<f32>(wt4[u.b_off + oc4]);
  let bg = vec4<f32>(wt4[u.b_off + C4 + oc4]);
  var a0 = ba; var a1 = ba;
  var g0 = bg; var g1 = bg;

  let p0_sb = (lid.y * 8u + lid.x * 2u) * C4;
  let p1_sb = p0_sb + C4;
  let w_oc = u.w_off + oc4 * C * 2u;
  for (var k: u32 = 0u; k < C4; k += 1u) {
    let h0 = vec4<f32>(sh_x[p0_sb + k]);
    let h1 = vec4<f32>(sh_x[p1_sb + k]);
    let wb = w_oc + k * 8u;
    let wa0 = vec4<f32>(wt4[wb+0u]); let wg0 = vec4<f32>(wt4[wb+1u]);
    a0 = fma(vec4<f32>(h0.x), wa0, a0); g0 = fma(vec4<f32>(h0.x), wg0, g0);
    a1 = fma(vec4<f32>(h1.x), wa0, a1); g1 = fma(vec4<f32>(h1.x), wg0, g1);
    let wa1 = vec4<f32>(wt4[wb+2u]); let wg1 = vec4<f32>(wt4[wb+3u]);
    a0 = fma(vec4<f32>(h0.y), wa1, a0); g0 = fma(vec4<f32>(h0.y), wg1, g0);
    a1 = fma(vec4<f32>(h1.y), wa1, a1); g1 = fma(vec4<f32>(h1.y), wg1, g1);
    let wa2 = vec4<f32>(wt4[wb+4u]); let wg2 = vec4<f32>(wt4[wb+5u]);
    a0 = fma(vec4<f32>(h0.z), wa2, a0); g0 = fma(vec4<f32>(h0.z), wg2, g0);
    a1 = fma(vec4<f32>(h1.z), wa2, a1); g1 = fma(vec4<f32>(h1.z), wg2, g1);
    let wa3 = vec4<f32>(wt4[wb+6u]); let wg3 = vec4<f32>(wt4[wb+7u]);
    a0 = fma(vec4<f32>(h0.w), wa3, a0); g0 = fma(vec4<f32>(h0.w), wg3, g0);
    a1 = fma(vec4<f32>(h1.w), wa3, a1); g1 = fma(vec4<f32>(h1.w), wg3, g1);
  }

  let ob0 = (gy * u.w + gx0) * C4 + oc4;
  out_a[ob0] = vec4<f16>(a0); out_b[ob0] = vec4<f16>(g0);
  if (gx0 + 1u < u.w) {
    let ob1 = ob0 + C4;
    out_a[ob1] = vec4<f16>(a1); out_b[ob1] = vec4<f16>(g1);
  }
}
)WGSL";

// 5. CondMix Step B (V4 unrolled f32 acc)
inline constexpr const char* kCondMixDwF16Wgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt4: array<vec4<f16>>;
@group(0) @binding(2) var<storage, read> in_a: array<vec4<f16>>;
@group(0) @binding(3) var<storage, read> in_b: array<vec4<f16>>;
@group(0) @binding(4) var<storage, read_write> out_a: array<vec4<f16>>;
@group(0) @binding(5) var<storage, read_write> out_b: array<vec4<f16>>;
@group(0) @binding(6) var<storage, read> g_meta: array<u32>;

@compute @workgroup_size(8, 8, 1)
fn main(@builtin(global_invocation_id) gid: vec3<u32>) {
  if (gid.x >= u.w || gid.y >= u.h) { return; }
  let x = i32(gid.x);
  let y = i32(gid.y);
  let C4 = u.c_in;
  let K = i32(u.k_size);
  let R = K / 2;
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
      a0 = fma(vec4<f32>(in_a[ib + 0u]), vec4<f32>(wt4[wb + 0u]), a0);
      a1 = fma(vec4<f32>(in_a[ib + 1u]), vec4<f32>(wt4[wb + 1u]), a1);
      a2 = fma(vec4<f32>(in_a[ib + 2u]), vec4<f32>(wt4[wb + 2u]), a2);
      a3 = fma(vec4<f32>(in_a[ib + 3u]), vec4<f32>(wt4[wb + 3u]), a3);
    }
  }

  out_a[base + 0u] = vec4<f16>(a0 * silu4(vec4<f32>(in_b[base + 0u])));
  out_a[base + 1u] = vec4<f16>(a1 * silu4(vec4<f32>(in_b[base + 1u])));
  out_a[base + 2u] = vec4<f16>(a2 * silu4(vec4<f32>(in_b[base + 2u])));
  out_a[base + 3u] = vec4<f16>(a3 * silu4(vec4<f32>(in_b[base + 3u])));
}
)WGSL";

// 6. CondMix Step C (V4: L2-friendly gz=C/32! @workgroup_size(4, 4, 4) loads 32 px into 8 KB SRAM, 4 oc8 slices = 32 oc/WG!)
// Weight layout: [oc8=0..C/8-1][ic=0..C-1][2 vec4: w0, w1]
// Dispatch: (ceil(W/8), ceil(H/4), C/32)
inline constexpr const char* kCondMixOutF16Wgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt4: array<vec4<f16>>;
@group(0) @binding(2) var<storage, read> in_a: array<vec4<f16>>;
@group(0) @binding(3) var<storage, read> in_b: array<vec4<f16>>;
@group(0) @binding(4) var<storage, read_write> out_a: array<vec4<f16>>;
@group(0) @binding(5) var<storage, read_write> out_b: array<vec4<f16>>;
@group(0) @binding(6) var<storage, read> g_meta: array<u32>;

var<workgroup> sh_x: array<vec4<f16>, 1024>; // 32 px * up to 32 vec4<f16> = 8,192 B

@compute @workgroup_size(4, 4, 4)
fn main(@builtin(local_invocation_id) lid: vec3<u32>,
        @builtin(workgroup_id) wid: vec3<u32>) {
  let tid = (lid.z * 4u + lid.y) * 4u + lid.x;
  let C4 = u.c_in;
  let C = C4 * 4u;
  // All 64 threads cooperatively load 32*C4 vec4<f16> coalesced!
  let total_v = 32u * C4;
  for (var idx: u32 = tid; idx < total_v; idx += 64u) {
    let p = idx / C4;
    let k = idx - p * C4;
    let gx = min(wid.x * 8u + (p & 7u), u.w - 1u);
    let gy = min(wid.y * 4u + (p >> 3u), u.h - 1u);
    sh_x[idx] = in_a[(gy * u.w + gx) * C4 + k];
  }
  workgroupBarrier();

  let gy = wid.y * 4u + lid.y;
  let gx0 = wid.x * 8u + lid.x * 2u;
  if (gy >= u.h || gx0 >= u.w) { return; }

  let oc8 = wid.z * 4u + lid.z;
  let oc4 = oc8 * 2u;
  var a0 = vec4<f32>(0.0); var b0 = vec4<f32>(0.0);
  var a1 = vec4<f32>(0.0); var b1 = vec4<f32>(0.0);

  let p0_sb = (lid.y * 8u + lid.x * 2u) * C4;
  let p1_sb = p0_sb + C4;
  let w_z = u.w_off + oc8 * C * 2u;
  for (var k: u32 = 0u; k < C4; k += 1u) {
    let x0 = vec4<f32>(sh_x[p0_sb + k]);
    let x1 = vec4<f32>(sh_x[p1_sb + k]);
    let wb = w_z + k * 8u;
    let w0a = vec4<f32>(wt4[wb+0u]); let w0b = vec4<f32>(wt4[wb+1u]);
    a0 = fma(vec4<f32>(x0.x), w0a, a0); b0 = fma(vec4<f32>(x0.x), w0b, b0);
    a1 = fma(vec4<f32>(x1.x), w0a, a1); b1 = fma(vec4<f32>(x1.x), w0b, b1);
    let w1a = vec4<f32>(wt4[wb+2u]); let w1b = vec4<f32>(wt4[wb+3u]);
    a0 = fma(vec4<f32>(x0.y), w1a, a0); b0 = fma(vec4<f32>(x0.y), w1b, b0);
    a1 = fma(vec4<f32>(x1.y), w1a, a1); b1 = fma(vec4<f32>(x1.y), w1b, b1);
    let w2a = vec4<f32>(wt4[wb+4u]); let w2b = vec4<f32>(wt4[wb+5u]);
    a0 = fma(vec4<f32>(x0.z), w2a, a0); b0 = fma(vec4<f32>(x0.z), w2b, b0);
    a1 = fma(vec4<f32>(x1.z), w2a, a1); b1 = fma(vec4<f32>(x1.z), w2b, b1);
    let w3a = vec4<f32>(wt4[wb+6u]); let w3b = vec4<f32>(wt4[wb+7u]);
    a0 = fma(vec4<f32>(x0.w), w3a, a0); b0 = fma(vec4<f32>(x0.w), w3b, b0);
    a1 = fma(vec4<f32>(x1.w), w3a, a1); b1 = fma(vec4<f32>(x1.w), w3b, b1);
  }

  let ga = vec4<f32>(wt4[u.g_off + oc4]);
  let gb = vec4<f32>(wt4[u.g_off + oc4 + 1u]);
  let ob0 = (gy * u.w + gx0) * C4 + oc4;
  out_a[ob0] = vec4<f16>(fma(ga, a0, vec4<f32>(in_b[ob0])));
  out_a[ob0 + 1u] = vec4<f16>(fma(gb, b0, vec4<f32>(in_b[ob0 + 1u])));
  if (gx0 + 1u < u.w) {
    let ob1 = ob0 + C4;
    out_a[ob1] = vec4<f16>(fma(ga, a1, vec4<f32>(in_b[ob1])));
    out_a[ob1 + 1u] = vec4<f16>(fma(gb, b1, vec4<f32>(in_b[ob1 + 1u])));
  }
}
)WGSL";

// 7. Quarter-down (V4: L2-friendly gz=4! @workgroup_size(4, 4, 4) -> 4 oc8 slices = 32 oc/WG, 2x1 px/thread, f32 acc!)
// Weight layout: [oc8=0..15][sub_q=0..3][c=0..63][2 vec4: w0, w1]
// Dispatch: (ceil(qw/8), ceil(qh/4), 4)
inline constexpr const char* kQuarterDownF16Wgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt4: array<vec4<f16>>;
@group(0) @binding(2) var<storage, read> in_a: array<vec4<f16>>;
@group(0) @binding(3) var<storage, read> in_b: array<vec4<f16>>;
@group(0) @binding(4) var<storage, read_write> out_a: array<vec4<f16>>;
@group(0) @binding(5) var<storage, read_write> out_b: array<vec4<f16>>;
@group(0) @binding(6) var<storage, read> g_meta: array<u32>;

@compute @workgroup_size(4, 4, 4)
fn main(@builtin(local_invocation_id) lid: vec3<u32>,
        @builtin(workgroup_id) wid: vec3<u32>) {
  let qy = wid.y * 4u + lid.y;
  let qx0 = wid.x * 8u + lid.x * 2u;
  if (qy >= u.qh || qx0 >= u.qw) { return; }
  let qx1 = min(qx0 + 1u, u.qw - 1u);
  let oc8 = wid.z * 4u + lid.z;
  let oc4 = oc8 * 2u;

  let ba = vec4<f32>(wt4[u.b_off + oc4]);
  let bb = vec4<f32>(wt4[u.b_off + oc4 + 1u]);
  var a0 = ba; var b0 = bb; var a1 = ba; var b1 = bb;

  let w_z = u.w_off + oc8 * 4u * 128u;
  for (var ry: i32 = 0; ry < 2; ry += 1) {
    let iy = u32(border_idx(i32(qy * 2u) + ry, i32(u.zh), u.bv)) * u.zw;
    for (var rx: i32 = 0; rx < 2; rx += 1) {
      let ix0 = u32(border_idx(i32(qx0 * 2u) + rx, i32(u.zw), u.bu));
      let ix1 = u32(border_idx(i32(qx1 * 2u) + rx, i32(u.zw), u.bu));
      let i0 = (iy + ix0) * 16u; let i1 = (iy + ix1) * 16u;
      let w_s = w_z + u32(ry * 2 + rx) * 128u;
      for (var k: u32 = 0u; k < 16u; k += 1u) {
        let x0 = vec4<f32>(in_a[i0 + k]);
        let x1 = vec4<f32>(in_a[i1 + k]);
        let wb = w_s + k * 8u;
        let w0a = vec4<f32>(wt4[wb+0u]); let w0b = vec4<f32>(wt4[wb+1u]);
        a0 = fma(vec4<f32>(x0.x), w0a, a0); b0 = fma(vec4<f32>(x0.x), w0b, b0);
        a1 = fma(vec4<f32>(x1.x), w0a, a1); b1 = fma(vec4<f32>(x1.x), w0b, b1);
        let w1a = vec4<f32>(wt4[wb+2u]); let w1b = vec4<f32>(wt4[wb+3u]);
        a0 = fma(vec4<f32>(x0.y), w1a, a0); b0 = fma(vec4<f32>(x0.y), w1b, b0);
        a1 = fma(vec4<f32>(x1.y), w1a, a1); b1 = fma(vec4<f32>(x1.y), w1b, b1);
        let w2a = vec4<f32>(wt4[wb+4u]); let w2b = vec4<f32>(wt4[wb+5u]);
        a0 = fma(vec4<f32>(x0.z), w2a, a0); b0 = fma(vec4<f32>(x0.z), w2b, b0);
        a1 = fma(vec4<f32>(x1.z), w2a, a1); b1 = fma(vec4<f32>(x1.z), w2b, b1);
        let w3a = vec4<f32>(wt4[wb+6u]); let w3b = vec4<f32>(wt4[wb+7u]);
        a0 = fma(vec4<f32>(x0.w), w3a, a0); b0 = fma(vec4<f32>(x0.w), w3b, b0);
        a1 = fma(vec4<f32>(x1.w), w3a, a1); b1 = fma(vec4<f32>(x1.w), w3b, b1);
      }
    }
  }

  let o0 = (qy * u.qw + qx0) * 32u + oc4;
  out_a[o0] = vec4<f16>(silu4(a0)); out_a[o0 + 1u] = vec4<f16>(silu4(b0));
  if (qx0 + 1u < u.qw) {
    let o1 = o0 + 32u;
    out_a[o1] = vec4<f16>(silu4(a1)); out_a[o1 + 1u] = vec4<f16>(silu4(b1));
  }
}
)WGSL";

// 8a. Look QK (V4: L2-friendly gz=4! @workgroup_size(4, 4, 4) loads 32 normalized px into 8 KB SRAM!)
// Weight layout: [oc4=0..15][ic=0..127][2 vec4: wq, wk]
// Dispatch: (ceil(qw/8), ceil(qh/4), 4)
inline constexpr const char* kLookQkF16Wgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt4: array<vec4<f16>>;
@group(0) @binding(2) var<storage, read> in_a: array<vec4<f16>>;
@group(0) @binding(3) var<storage, read> in_b: array<vec4<f16>>;
@group(0) @binding(4) var<storage, read_write> out_a: array<vec4<f16>>;
@group(0) @binding(5) var<storage, read_write> out_b: array<vec4<f16>>;
@group(0) @binding(6) var<storage, read> g_meta: array<u32>;

var<workgroup> sh_x: array<vec4<f16>, 1024>; // 32 px * 32 vec4<f16> = 8,192 B

@compute @workgroup_size(4, 4, 4)
fn main(@builtin(local_invocation_id) lid: vec3<u32>,
        @builtin(workgroup_id) wid: vec3<u32>) {
  let tid = (lid.z * 4u + lid.y) * 4u + lid.x;
  if (tid < 32u) {
    let py = tid >> 3u; let px = tid & 7u;
    let gx = min(wid.x * 8u + px, u.qw - 1u);
    let gy = min(wid.y * 4u + py, u.qh - 1u);
    let base = (gy * u.qw + gx) * 32u;
    var sq: f32 = 0.0;
    for (var k: u32 = 0u; k < 32u; k += 1u) {
      let vf = vec4<f32>(in_a[base + k]); sq += dot(vf, vf);
    }
    let rms = inverseSqrt(sq / 128.0 + 1e-5);
    let sb = tid * 32u;
    for (var k: u32 = 0u; k < 32u; k += 1u) {
      sh_x[sb + k] = vec4<f16>(vec4<f32>(in_a[base + k]) * rms);
    }
  }
  workgroupBarrier();

  let gy = wid.y * 4u + lid.y;
  let gx0 = wid.x * 8u + lid.x * 2u;
  if (gy >= u.qh || gx0 >= u.qw) { return; }

  let oc4 = wid.z * 4u + lid.z;
  var q0 = vec4<f32>(0.0); var k0 = vec4<f32>(0.0);
  var q1 = vec4<f32>(0.0); var k1 = vec4<f32>(0.0);

  let p0_sb = (lid.y * 8u + lid.x * 2u) * 32u;
  let p1_sb = p0_sb + 32u;
  let w_oc = u.w_off + oc4 * 256u;
  for (var k: u32 = 0u; k < 32u; k += 1u) {
    let h0 = vec4<f32>(sh_x[p0_sb + k]);
    let h1 = vec4<f32>(sh_x[p1_sb + k]);
    let wb = w_oc + k * 8u;
    let wq0 = vec4<f32>(wt4[wb+0u]); let wk0 = vec4<f32>(wt4[wb+1u]);
    q0 = fma(vec4<f32>(h0.x), wq0, q0); k0 = fma(vec4<f32>(h0.x), wk0, k0);
    q1 = fma(vec4<f32>(h1.x), wq0, q1); k1 = fma(vec4<f32>(h1.x), wk0, k1);
    let wq1 = vec4<f32>(wt4[wb+2u]); let wk1 = vec4<f32>(wt4[wb+3u]);
    q0 = fma(vec4<f32>(h0.y), wq1, q0); k0 = fma(vec4<f32>(h0.y), wk1, k0);
    q1 = fma(vec4<f32>(h1.y), wq1, q1); k1 = fma(vec4<f32>(h1.y), wk1, k1);
    let wq2 = vec4<f32>(wt4[wb+4u]); let wk2 = vec4<f32>(wt4[wb+5u]);
    q0 = fma(vec4<f32>(h0.z), wq2, q0); k0 = fma(vec4<f32>(h0.z), wk2, k0);
    q1 = fma(vec4<f32>(h1.z), wq2, q1); k1 = fma(vec4<f32>(h1.z), wk2, k1);
    let wq3 = vec4<f32>(wt4[wb+6u]); let wk3 = vec4<f32>(wt4[wb+7u]);
    q0 = fma(vec4<f32>(h0.w), wq3, q0); k0 = fma(vec4<f32>(h0.w), wk3, k0);
    q1 = fma(vec4<f32>(h1.w), wq3, q1); k1 = fma(vec4<f32>(h1.w), wk3, k1);
  }

  let o0 = (gy * u.qw + gx0) * 16u + oc4;
  out_a[o0] = vec4<f16>(q0); out_b[o0] = vec4<f16>(k0);
  if (gx0 + 1u < u.qw) {
    let o1 = o0 + 16u;
    out_a[o1] = vec4<f16>(q1); out_b[o1] = vec4<f16>(k1);
  }
}
)WGSL";

// 8b. BorderLookBlock Attn (vec4<f16> shared K + V! Total shared mem = 144*4*8 + 144*8*8 = 13.8 KB < 16 KB!)
// Look how fast that is: BOTH K (4.6 KB) AND V (9.2 KB) fit inside 16 KB workgroup memory in f16!!
inline constexpr const char* kLookAttnF16Wgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt4: array<vec4<f16>>;
@group(0) @binding(2) var<storage, read> in_x: array<vec4<f16>>;
@group(0) @binding(3) var<storage, read> in_q: array<vec4<f16>>;
@group(0) @binding(4) var<storage, read_write> out_x: array<vec4<f16>>;
@group(0) @binding(5) var<storage, read_write> in_k: array<vec4<f16>>;
@group(0) @binding(6) var<storage, read> g_meta: array<u32>;

var<workgroup> sh_k: array<vec4<f16>, 576>;   // 144 * 4 vec4<f16> = 4,608 B
var<workgroup> sh_v: array<vec4<f16>, 1152>;  // 144 * 8 vec4<f16> = 9,216 B -> total 13,824 B < 16 KB!

@compute @workgroup_size(8, 8, 1)
fn main(
  @builtin(workgroup_id) wgid: vec3<u32>,
  @builtin(local_invocation_id) lid: vec3<u32>,
  @builtin(local_invocation_index) lidx: u32
) {
  let h = wgid.z;
  let win_x = i32(wgid.x * 8u);
  let win_y = i32(wgid.y * 8u);
  let qw = i32(u.qw);
  let qh = i32(u.qh);

  var t = lidx;
  while (t < 144u) {
    let kx = i32(t % 12u);
    let ky = i32(t / 12u);
    let ix = u32(border_idx(win_x + kx - 2, qw, u.bu));
    let iy = u32(border_idx(win_y + ky - 2, qh, u.bv));
    let kb = (iy * u.qw + ix) * 16u + h * 4u;
    let vb = (iy * u.qw + ix) * 32u + h * 8u;
    sh_k[t * 4u + 0u] = in_k[kb + 0u];
    sh_k[t * 4u + 1u] = in_k[kb + 1u];
    sh_k[t * 4u + 2u] = in_k[kb + 2u];
    sh_k[t * 4u + 3u] = in_k[kb + 3u];
    for (var d: u32 = 0u; d < 8u; d += 1u) {
      sh_v[t * 8u + d] = in_x[vb + d];
    }
    t += 64u;
  }
  workgroupBarrier();

  let qx = win_x + i32(lid.x);
  let qy = win_y + i32(lid.y);
  if (qx >= qw || qy >= qh) { return; }

  let qb = (u32(qy) * u.qw + u32(qx)) * 16u + h * 4u;
  let q0 = in_q[qb + 0u] * f16(0.25);
  let q1 = in_q[qb + 1u] * f16(0.25);
  let q2 = in_q[qb + 2u] * f16(0.25);
  let q3 = in_q[qb + 3u] * f16(0.25);

  let rel_base4 = u.w_off + h * 91u;
  let lx = i32(lid.x);
  let ly = i32(lid.y);

  // Single-pass online softmax (FlashAttention style — ZERO 144-float score array in registers!)
  var m_max: f32 = -1e30;
  var z_sum: f32 = 0.0;
  var o: array<vec4<f32>, 8>;
  for (var d: u32 = 0u; d < 8u; d += 1u) { o[d] = vec4<f32>(0.0); }

  for (var ky: i32 = 0; ky < 12; ky += 1) {
    let dy = u32((ky - 2) - ly + 9);
    for (var kx: i32 = 0; kx < 12; kx += 1) {
      let dx = u32((kx - 2) - lx + 9);
      let idx = u32(ky * 12 + kx);
      let ridx = dy * 19u + dx;
      let rb = f32(wt4[rel_base4 + (ridx >> 2u)][ridx & 3u]);
      let s = f32(dot(q0, sh_k[idx*4u+0u]) + dot(q1, sh_k[idx*4u+1u]) +
                  dot(q2, sh_k[idx*4u+2u]) + dot(q3, sh_k[idx*4u+3u])) + rb;
      let m_new = max(m_max, s);
      let alpha = exp(m_max - m_new);
      let w_att = exp(s - m_new);
      z_sum = z_sum * alpha + w_att;
      for (var d: u32 = 0u; d < 8u; d += 1u) {
        o[d] = o[d] * alpha + vec4<f32>(sh_v[idx * 8u + d]) * w_att;
      }
      m_max = m_new;
    }
  }

  let inv_z = 1.0 / z_sum;
  let ob = (u32(qy) * u.qw + u32(qx)) * 32u + h * 8u;
  for (var d: u32 = 0u; d < 8u; d += 1u) {
    let xv = vec4<f32>(in_x[ob + d]);
    let g = vec4<f32>(wt4[u.g_off + h * 8u + d]);
    out_x[ob + d] = vec4<f16>(xv + g * (o[d] * inv_z - xv));
  }
}
)WGSL";




// 9a. Quarter-up 1x1 conv (V4: L2-friendly gz=2! @workgroup_size(4, 4, 4) loads 32 px into 8 KB SRAM!)
// Weight layout: [oc8=0..7][ic=0..127][2 vec4: w0, w1]
// Dispatch: (ceil(qw/8), ceil(qh/4), 2)
inline constexpr const char* kQuarterUpConvF16Wgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt4: array<vec4<f16>>;
@group(0) @binding(2) var<storage, read> in_a: array<vec4<f16>>;
@group(0) @binding(3) var<storage, read> in_b: array<vec4<f16>>;
@group(0) @binding(4) var<storage, read_write> out_a: array<vec4<f16>>;
@group(0) @binding(5) var<storage, read_write> out_b: array<vec4<f16>>;
@group(0) @binding(6) var<storage, read> g_meta: array<u32>;

var<workgroup> sh_x: array<vec4<f16>, 1024>; // 32 px * 32 vec4<f16> = 8,192 B

@compute @workgroup_size(4, 4, 4)
fn main(@builtin(local_invocation_id) lid: vec3<u32>,
        @builtin(workgroup_id) wid: vec3<u32>) {
  let tid = (lid.z * 4u + lid.y) * 4u + lid.x;
  for (var idx: u32 = tid; idx < 1024u; idx += 64u) {
    let p = idx >> 5u; let k = idx & 31u;
    let gx = min(wid.x * 8u + (p & 7u), u.qw - 1u);
    let gy = min(wid.y * 4u + (p >> 3u), u.qh - 1u);
    sh_x[idx] = in_a[(gy * u.qw + gx) * 32u + k];
  }
  workgroupBarrier();

  let gy = wid.y * 4u + lid.y;
  let gx0 = wid.x * 8u + lid.x * 2u;
  if (gy >= u.qh || gx0 >= u.qw) { return; }

  let oc8 = wid.z * 4u + lid.z;
  let oc4 = oc8 * 2u;
  let ba = vec4<f32>(wt4[u.b_off + oc4]); let bb = vec4<f32>(wt4[u.b_off + oc4 + 1u]);
  var a0 = ba; var b0 = bb; var a1 = ba; var b1 = bb;

  let p0_sb = (lid.y * 8u + lid.x * 2u) * 32u;
  let p1_sb = p0_sb + 32u;
  let w_z = u.w_off + oc8 * 256u;
  for (var k: u32 = 0u; k < 32u; k += 1u) {
    let x0 = vec4<f32>(sh_x[p0_sb + k]);
    let x1 = vec4<f32>(sh_x[p1_sb + k]);
    let wb = w_z + k * 8u;
    let w0a = vec4<f32>(wt4[wb+0u]); let w0b = vec4<f32>(wt4[wb+1u]);
    a0 = fma(vec4<f32>(x0.x), w0a, a0); b0 = fma(vec4<f32>(x0.x), w0b, b0);
    a1 = fma(vec4<f32>(x1.x), w0a, a1); b1 = fma(vec4<f32>(x1.x), w0b, b1);
    let w1a = vec4<f32>(wt4[wb+2u]); let w1b = vec4<f32>(wt4[wb+3u]);
    a0 = fma(vec4<f32>(x0.y), w1a, a0); b0 = fma(vec4<f32>(x0.y), w1b, b0);
    a1 = fma(vec4<f32>(x1.y), w1a, a1); b1 = fma(vec4<f32>(x1.y), w1b, b1);
    let w2a = vec4<f32>(wt4[wb+4u]); let w2b = vec4<f32>(wt4[wb+5u]);
    a0 = fma(vec4<f32>(x0.z), w2a, a0); b0 = fma(vec4<f32>(x0.z), w2b, b0);
    a1 = fma(vec4<f32>(x1.z), w2a, a1); b1 = fma(vec4<f32>(x1.z), w2b, b1);
    let w3a = vec4<f32>(wt4[wb+6u]); let w3b = vec4<f32>(wt4[wb+7u]);
    a0 = fma(vec4<f32>(x0.w), w3a, a0); b0 = fma(vec4<f32>(x0.w), w3b, b0);
    a1 = fma(vec4<f32>(x1.w), w3a, a1); b1 = fma(vec4<f32>(x1.w), w3b, b1);
  }

  let o0 = (gy * u.qw + gx0) * 16u + oc4;
  out_a[o0] = vec4<f16>(a0); out_a[o0 + 1u] = vec4<f16>(b0);
  if (gx0 + 1u < u.qw) {
    let o1 = o0 + 16u;
    out_a[o1] = vec4<f16>(a1); out_a[o1 + 1u] = vec4<f16>(b1);
  }
}
)WGSL";

// 9b. Quarter-up bilinear add (vec4<f16>)
inline constexpr const char* kQuarterUpAddF16Wgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt4: array<vec4<f16>>;
@group(0) @binding(2) var<storage, read> in_a: array<vec4<f16>>;
@group(0) @binding(3) var<storage, read> in_b: array<vec4<f16>>;
@group(0) @binding(4) var<storage, read_write> out_a: array<vec4<f16>>;
@group(0) @binding(5) var<storage, read_write> out_b: array<vec4<f16>>;
@group(0) @binding(6) var<storage, read> g_meta: array<u32>;

@compute @workgroup_size(8, 8, 1)
fn main(@builtin(global_invocation_id) gid: vec3<u32>) {
  if (gid.x >= u.zw || gid.y >= u.zh) { return; }
  let oc4_0 = gid.z * 4u;
  let sx = clamp((f32(gid.x) + 0.5) * (f32(u.qw) / f32(u.zw)) - 0.5, 0.0, f32(u.qw - 1u));
  let sy = clamp((f32(gid.y) + 0.5) * (f32(u.qh) / f32(u.zh)) - 0.5, 0.0, f32(u.qh - 1u));
  let x0 = u32(floor(sx));
  let y0 = u32(floor(sy));
  let x1 = min(x0 + 1u, u.qw - 1u);
  let y1 = min(y0 + 1u, u.qh - 1u);
  let fx = sx - f32(x0);
  let fy = sy - f32(y0);
  let w00 = (1.0 - fx) * (1.0 - fy);
  let w01 = fx * (1.0 - fy);
  let w10 = (1.0 - fx) * fy;
  let w11 = fx * fy;

  let b00 = (y0 * u.qw + x0) * 16u + oc4_0;
  let b01 = (y0 * u.qw + x1) * 16u + oc4_0;
  let b10 = (y1 * u.qw + x0) * 16u + oc4_0;
  let b11 = (y1 * u.qw + x1) * 16u + oc4_0;
  let ob = (gid.y * u.zw + gid.x) * 16u + oc4_0;

  for (var g: u32 = 0u; g < 4u; g += 1u) {
    let up = w00 * vec4<f32>(in_a[b00 + g]) + w01 * vec4<f32>(in_a[b01 + g]) +
             w10 * vec4<f32>(in_a[b10 + g]) + w11 * vec4<f32>(in_a[b11 + g]);
    out_a[ob + g] = vec4<f16>(vec4<f32>(in_b[ob + g]) + up);
  }
}
)WGSL";




// 10. Scout V2.1 pixel_shuffle(2) FiLM (V4: L2-friendly gz=2! @workgroup_size(4, 4, 4) loads 32 half-px into 4 KB SRAM!)
// Weight layout: [sub_q=0..3][oc4=0..7][ic=0..63][2 vec4: wg, wb]
// Bias layout:   [sub_q=0..3][oc4=0..7][2 vec4: bg, bb]
// Dispatch: (ceil(zw/8), ceil(zh/4), 2)
inline constexpr const char* kFilmApplyF16Wgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt4: array<vec4<f16>>;
@group(0) @binding(2) var<storage, read> in_a: array<vec4<f16>>;
@group(0) @binding(3) var<storage, read> in_b: array<vec4<f16>>;
@group(0) @binding(4) var<storage, read_write> out_a: array<vec4<f16>>;
@group(0) @binding(5) var<storage, read_write> out_b: array<vec4<f16>>;
@group(0) @binding(6) var<storage, read> g_meta: array<u32>;

var<workgroup> sh_z: array<vec4<f16>, 512>; // 32 half-px * 16 vec4<f16> = 4,096 B

@compute @workgroup_size(4, 4, 4)
fn main(@builtin(local_invocation_id) lid: vec3<u32>,
        @builtin(workgroup_id) wid: vec3<u32>) {
  let tid = (lid.z * 4u + lid.y) * 4u + lid.x;
  for (var idx: u32 = tid; idx < 512u; idx += 64u) {
    let p = idx >> 4u; let k = idx & 15u;
    let zx = min(wid.x * 8u + (p & 7u), u.zw - 1u);
    let zy = min(wid.y * 4u + (p >> 3u), u.zh - 1u);
    sh_z[idx] = in_b[(zy * u.zw + zx) * 16u + k];
  }
  workgroupBarrier();

  let zy = wid.y * 4u + lid.y;
  let zx0 = wid.x * 8u + lid.x * 2u;
  if (zy >= u.zh || zx0 >= u.zw) { return; }

  let oc4 = wid.z * 4u + lid.z;
  let p0_sb = (lid.y * 8u + lid.x * 2u) * 16u;
  let p1_sb = p0_sb + 16u;

  for (var sub_q: u32 = 0u; sub_q < 4u; sub_q += 1u) {
    let bb = u.b_off + (sub_q * 8u + oc4) * 2u;
    let bg = vec4<f32>(wt4[bb + 0u]); let bt = vec4<f32>(wt4[bb + 1u]);
    var g0 = bg; var b0 = bt; var g1 = bg; var b1 = bt;

    let w_s = u.w_off + (sub_q * 8u + oc4) * 128u;
    for (var k: u32 = 0u; k < 16u; k += 1u) {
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
        let s = (oy * u.w + ox0) * 8u + oc4;
        out_a[s] = vec4<f16>(vec4<f32>(in_a[s]) * (vec4<f32>(1.0) + 0.25 * tanh(g0)) + b0);
      }
      let ox1 = (zx0 + 1u) * 2u + dx;
      if (ox1 < u.w) {
        let s = (oy * u.w + ox1) * 8u + oc4;
        out_a[s] = vec4<f16>(vec4<f32>(in_a[s]) * (vec4<f32>(1.0) + 0.25 * tanh(g1)) + b1);
      }
    }
  }
}
)WGSL";

// 11a. DetailStage S-update (V4: @workgroup_size(4, 4, 4), 18x6 tile = 6.9 KB, 4 oc4 slices/WG -> gz=2, f32 acc!)
// Dispatch: (ceil(W/16), ceil(H/4), 2)
inline constexpr const char* kDetailSF16Wgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt4: array<vec4<f16>>;
@group(0) @binding(2) var<storage, read> in_s: array<vec4<f16>>;
@group(0) @binding(3) var<storage, read> in_v: array<f32>;
@group(0) @binding(4) var<storage, read_write> out_s: array<vec4<f16>>;
@group(0) @binding(5) var<storage, read_write> out_v: array<f32>;

var<workgroup> sh_tile: array<vec4<f16>, 864>; // 18x6 * 8 vec4<f16> = 6,912 B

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
    sh_tile[tb + 0u] = in_s[ib + 0u]; sh_tile[tb + 1u] = in_s[ib + 1u];
    sh_tile[tb + 2u] = in_s[ib + 2u]; sh_tile[tb + 3u] = in_s[ib + 3u];
    sh_tile[tb + 4u] = in_s[ib + 4u]; sh_tile[tb + 5u] = in_s[ib + 5u];
    sh_tile[tb + 6u] = in_s[ib + 6u]; sh_tile[tb + 7u] = in_s[ib + 7u];
  }
  workgroupBarrier();

  let gy = wid.y * 4u + lid.y;
  let gx0 = wid.x * 16u + lid.x * 4u;
  if (gy >= u.h || gx0 >= u.w) { return; }

  let oc4 = wid.z * 4u + lid.z;
  let b = vec4<f32>(wt4[u.b_off + oc4]);
  var p0 = b; var p1 = b; var p2 = b; var p3 = b;

  let ew_oc = u.g_off + oc4 * 8u;
  let gx1 = min(gx0 + 1u, u.w - 1u);
  let gx2 = min(gx0 + 2u, u.w - 1u);
  let gx3 = min(gx0 + 3u, u.w - 1u);
  let vb0 = (gy * u.w + gx0) * 24u;
  let vb1 = (gy * u.w + gx1) * 24u;
  let vb2 = (gy * u.w + gx2) * 24u;
  let vb3 = (gy * u.w + gx3) * 24u;
  for (var k: u32 = 0u; k < 8u; k += 1u) {
    let we = vec4<f32>(wt4[ew_oc + k]);
    let v0 = vec3<f32>(in_v[vb0 + k*3u], in_v[vb0 + k*3u + 1u], in_v[vb0 + k*3u + 2u]);
    let v1 = vec3<f32>(in_v[vb1 + k*3u], in_v[vb1 + k*3u + 1u], in_v[vb1 + k*3u + 2u]);
    let v2 = vec3<f32>(in_v[vb2 + k*3u], in_v[vb2 + k*3u + 1u], in_v[vb2 + k*3u + 2u]);
    let v3 = vec3<f32>(in_v[vb3 + k*3u], in_v[vb3 + k*3u + 1u], in_v[vb3 + k*3u + 2u]);
    p0 = fma(vec4<f32>(dot(v0, v0)), we, p0);
    p1 = fma(vec4<f32>(dot(v1, v1)), we, p1);
    p2 = fma(vec4<f32>(dot(v2, v2)), we, p2);
    p3 = fma(vec4<f32>(dot(v3, v3)), we, p3);
  }

  let lx0 = lid.x * 4u;
  let w_oc = u.w_off + oc4 * 288u;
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

  let cb = ((lid.y + 1u) * 18u + (lx0 + 1u)) * 8u + oc4;
  let row_o = gy * u.w;
  out_s[(row_o + gx0) * 8u + oc4] = vec4<f16>(vec4<f32>(sh_tile[cb]) + silu4(p0));
  if (gx0 + 1u < u.w) { out_s[(row_o + gx0 + 1u) * 8u + oc4] = vec4<f16>(vec4<f32>(sh_tile[cb + 8u]) + silu4(p1)); }
  if (gx0 + 2u < u.w) { out_s[(row_o + gx0 + 2u) * 8u + oc4] = vec4<f16>(vec4<f32>(sh_tile[cb + 16u]) + silu4(p2)); }
  if (gx0 + 3u < u.w) { out_s[(row_o + gx0 + 3u) * 8u + oc4] = vec4<f16>(vec4<f32>(sh_tile[cb + 24u]) + silu4(p3)); }
}
)WGSL";

// 11b. DetailStage V-update (V2 10x10 shared tile = 9.6 KB, 9x less global in_v reads!)
inline constexpr const char* kDetailVF16Wgsl = R"WGSL(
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
    let ty = idx / 10u;
    let tx = idx - ty * 10u;
    let iy = u32(border_idx(by0 + i32(ty), i32(u.h), u.bv));
    let ix = u32(border_idx(bx0 + i32(tx), i32(u.w), u.bu));
    let ivb = (iy * u.w + ix) * 24u;
    let tvb = idx * 24u;
    for (var j: u32 = 0u; j < 24u; j += 1u) {
      sh_v[tvb + j] = in_v[ivb + j];
    }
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

  let sb = (gid.y * u.w + gid.x) * 8u;
  let vb = (gid.y * u.w + gid.x) * 24u;
  let cvb = ((lid.y + 1u) * 10u + (lid.x + 1u)) * 24u;
  for (var k: u32 = 0u; k < 8u; k += 1u) {
    let vf = vec3<f32>(sh_v[cvb + k*3u], sh_v[cvb + k*3u + 1u], sh_v[cvb + k*3u + 2u]);
    let d = dot(qv[k], vf);
    let proj = min(d, 0.0) / (dot(vf, vf) + 1e-6);
    let gate = sigmoid_f(f32(new_s[sb + k].x));
    let vn = vf + gate * (qv[k] - vf * proj);
    out_v[vb + k*3u + 0u] = vn.r;
    out_v[vb + k*3u + 1u] = vn.g;
    out_v[vb + k*3u + 2u] = vn.b;
  }
}
)WGSL";

// 12. Strictly convex 5x5 softmax settle (V2 12x12 shared tile = 2.3 KB + ONLINE SOFTMAX! Drops 194 regs -> ~24 regs!)
// Weight layout: [grp=0..5][ic=0..31][2 vec4: c4, a4]
inline constexpr const char* kSettleF16Wgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt4: array<vec4<f16>>;
@group(0) @binding(2) var src_tex: texture_2d<f32>;
@group(0) @binding(3) var<storage, read> in_s: array<vec4<f16>>;
@group(0) @binding(4) var<storage, read> g_meta: array<u32>;
@group(0) @binding(5) var<storage, read_write> out_settled: array<f32>;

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
    let ty = idx / 12u;
    let tx = idx - ty * 12u;
    let iy = border_idx(by0 + i32(ty), i32(u.h), u.bv);
    let ix = border_idx(bx0 + i32(tx), i32(u.w), u.bu);
    sh_src[idx] = textureLoad(src_tex, vec2<i32>(ix, iy), 0);
  }
  workgroupBarrier();
  if (gid.x >= u.w || gid.y >= u.h) { return; }

  let ak = g_meta[0];
  let see_cutout = (ak == 1u) || (ak == 2u);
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

  let sb = (gid.y * u.w + gid.x) * 8u;
  let s0 = in_s[sb + 0u]; let s1 = in_s[sb + 1u]; let s2 = in_s[sb + 2u]; let s3 = in_s[sb + 3u];
  let s4 = in_s[sb + 4u]; let s5 = in_s[sb + 5u]; let s6 = in_s[sb + 6u]; let s7 = in_s[sb + 7u];

  let hide_c0 = see_cutout && (xf.a <= (1.0 / 255.0)) && (!all_dead);
  var c_max: f32 = select(0.0, -40.0, hide_c0);
  var c_sum: f32 = 1.0;
  var acc_rgb = vec3<f32>(0.0);
  var a_max: f32 = 0.0;
  var a_sum: f32 = 1.0;
  var acc_a: f32 = 0.0;

  for (var grp: u32 = 0u; grp < 6u; grp += 1u) {
    var cl = wt4[u.b_off + grp];
    var al = wt4[u.b_off + 6u + grp];
    let wg = u.w_off + grp * 64u;
    // 8 unrolled vec4<f16> input blocks (32 ic)
    // k=0
    cl = fma(vec4<f16>(s0.x), wt4[wg + 0u], cl);  al = fma(vec4<f16>(s0.x), wt4[wg + 1u], al);
    cl = fma(vec4<f16>(s0.y), wt4[wg + 2u], cl);  al = fma(vec4<f16>(s0.y), wt4[wg + 3u], al);
    cl = fma(vec4<f16>(s0.z), wt4[wg + 4u], cl);  al = fma(vec4<f16>(s0.z), wt4[wg + 5u], al);
    cl = fma(vec4<f16>(s0.w), wt4[wg + 6u], cl);  al = fma(vec4<f16>(s0.w), wt4[wg + 7u], al);
    // k=1
    cl = fma(vec4<f16>(s1.x), wt4[wg + 8u], cl);  al = fma(vec4<f16>(s1.x), wt4[wg + 9u], al);
    cl = fma(vec4<f16>(s1.y), wt4[wg + 10u], cl); al = fma(vec4<f16>(s1.y), wt4[wg + 11u], al);
    cl = fma(vec4<f16>(s1.z), wt4[wg + 12u], cl); al = fma(vec4<f16>(s1.z), wt4[wg + 13u], al);
    cl = fma(vec4<f16>(s1.w), wt4[wg + 14u], cl); al = fma(vec4<f16>(s1.w), wt4[wg + 15u], al);
    // k=2
    cl = fma(vec4<f16>(s2.x), wt4[wg + 16u], cl); al = fma(vec4<f16>(s2.x), wt4[wg + 17u], al);
    cl = fma(vec4<f16>(s2.y), wt4[wg + 18u], cl); al = fma(vec4<f16>(s2.y), wt4[wg + 19u], al);
    cl = fma(vec4<f16>(s2.z), wt4[wg + 20u], cl); al = fma(vec4<f16>(s2.z), wt4[wg + 21u], al);
    cl = fma(vec4<f16>(s2.w), wt4[wg + 22u], cl); al = fma(vec4<f16>(s2.w), wt4[wg + 23u], al);
    // k=3
    cl = fma(vec4<f16>(s3.x), wt4[wg + 24u], cl); al = fma(vec4<f16>(s3.x), wt4[wg + 25u], al);
    cl = fma(vec4<f16>(s3.y), wt4[wg + 26u], cl); al = fma(vec4<f16>(s3.y), wt4[wg + 27u], al);
    cl = fma(vec4<f16>(s3.z), wt4[wg + 28u], cl); al = fma(vec4<f16>(s3.z), wt4[wg + 29u], al);
    cl = fma(vec4<f16>(s3.w), wt4[wg + 30u], cl); al = fma(vec4<f16>(s3.w), wt4[wg + 31u], al);
    // k=4
    cl = fma(vec4<f16>(s4.x), wt4[wg + 32u], cl); al = fma(vec4<f16>(s4.x), wt4[wg + 33u], al);
    cl = fma(vec4<f16>(s4.y), wt4[wg + 34u], cl); al = fma(vec4<f16>(s4.y), wt4[wg + 35u], al);
    cl = fma(vec4<f16>(s4.z), wt4[wg + 36u], cl); al = fma(vec4<f16>(s4.z), wt4[wg + 37u], al);
    cl = fma(vec4<f16>(s4.w), wt4[wg + 38u], cl); al = fma(vec4<f16>(s4.w), wt4[wg + 39u], al);
    // k=5
    cl = fma(vec4<f16>(s5.x), wt4[wg + 40u], cl); al = fma(vec4<f16>(s5.x), wt4[wg + 41u], al);
    cl = fma(vec4<f16>(s5.y), wt4[wg + 42u], cl); al = fma(vec4<f16>(s5.y), wt4[wg + 43u], al);
    cl = fma(vec4<f16>(s5.z), wt4[wg + 44u], cl); al = fma(vec4<f16>(s5.z), wt4[wg + 45u], al);
    cl = fma(vec4<f16>(s5.w), wt4[wg + 46u], cl); al = fma(vec4<f16>(s5.w), wt4[wg + 47u], al);
    // k=6
    cl = fma(vec4<f16>(s6.x), wt4[wg + 48u], cl); al = fma(vec4<f16>(s6.x), wt4[wg + 49u], al);
    cl = fma(vec4<f16>(s6.y), wt4[wg + 50u], cl); al = fma(vec4<f16>(s6.y), wt4[wg + 51u], al);
    cl = fma(vec4<f16>(s6.z), wt4[wg + 52u], cl); al = fma(vec4<f16>(s6.z), wt4[wg + 53u], al);
    cl = fma(vec4<f16>(s6.w), wt4[wg + 54u], cl); al = fma(vec4<f16>(s6.w), wt4[wg + 55u], al);
    // k=7
    cl = fma(vec4<f16>(s7.x), wt4[wg + 56u], cl); al = fma(vec4<f16>(s7.x), wt4[wg + 57u], al);
    cl = fma(vec4<f16>(s7.y), wt4[wg + 58u], cl); al = fma(vec4<f16>(s7.y), wt4[wg + 59u], al);
    cl = fma(vec4<f16>(s7.z), wt4[wg + 60u], cl); al = fma(vec4<f16>(s7.z), wt4[wg + 61u], al);
    cl = fma(vec4<f16>(s7.w), wt4[wg + 62u], cl); al = fma(vec4<f16>(s7.w), wt4[wg + 63u], al);

    var clf = vec4<f32>(cl);
    let alf = vec4<f32>(al);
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



// 13. ULTRA-LOW-REGISTER L2-FRIENDLY HEAD (V4: @workgroup_size(4, 4, 4) -> 4 phases/WG, gz=4! 4x less DRAM!)
// 16 source pixels share 6x6 sh_ns (576 B) + 16*8 sh_s (1 KB) + 16*24 sh_v (1.5 KB) = 3.1 KB TOTAL SRAM!
// ALL 4 phases in lid.z read in_s, in_v, in_settled ONCE from DRAM -> 4x LESS DRAM TRAFFIC + ZERO SPILLS + f32 acc!
// Dispatch: (ceil(W/4), ceil(H/4), 4)
inline constexpr const char* kHeadOutF16Wgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt4: array<vec4<f16>>;
@group(0) @binding(2) var src_tex: texture_2d<f32>;
@group(0) @binding(3) var<storage, read> in_s: array<vec4<f16>>;
@group(0) @binding(4) var<storage, read> in_v: array<f32>;
@group(0) @binding(5) var<storage, read> in_settled: array<f32>;
@group(0) @binding(6) var<storage, read> g_meta: array<u32>;
@group(0) @binding(7) var dst_tex: texture_storage_2d<rgba8unorm, write>;

var<workgroup> sh_ns: array<vec4<f32>, 36>;   // 6x6 settled = 576 B
var<workgroup> sh_s:  array<vec4<f16>, 128>;  // 16 px * 8 vec4<f16> = 1,024 B
var<workgroup> sh_v:  array<f32, 384>;        // 16 px * 24 floats = 1,536 B
var<workgroup> sh_info: array<vec4<f32>, 16>; // (scale_v, src_a, y_min, y_max)
var<workgroup> sh_dead: array<u32, 16>;       // all_dead9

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
  let tid = (lid.z * 4u + lid.y) * 4u + lid.x; // 0..63
  let bx0 = i32(wid.x * 4u) - 1;
  let by0 = i32(wid.y * 4u) - 1;
  if (tid < 36u) {
    let ty = tid / 6u;
    let tx = tid - ty * 6u;
    let iy = u32(border_idx(by0 + i32(ty), i32(u.h), u.bv));
    let ix = u32(border_idx(bx0 + i32(tx), i32(u.w), u.bu));
    let nb = (iy * u.w + ix) * 4u;
    sh_ns[tid] = vec4<f32>(in_settled[nb], in_settled[nb + 1u], in_settled[nb + 2u], in_settled[nb + 3u]);
  }
  // Load 16 px * 8 vec4<f16> shape (128 vec4 -> 2 per thread)
  for (var idx: u32 = tid; idx < 128u; idx += 64u) {
    let p = idx >> 3u; let k = idx & 7u;
    let gx = min(wid.x * 4u + (p & 3u), u.w - 1u);
    let gy = min(wid.y * 4u + (p >> 2u), u.h - 1u);
    sh_s[idx] = in_s[(gy * u.w + gx) * 8u + k];
  }
  // Load 16 px * 24 floats v (384 floats -> 6 per thread)
  for (var idx: u32 = tid; idx < 384u; idx += 64u) {
    let p = idx / 24u; let j = idx - p * 24u;
    let gx = min(wid.x * 4u + (p & 3u), u.w - 1u);
    let gy = min(wid.y * 4u + (p >> 2u), u.h - 1u);
    sh_v[idx] = in_v[(gy * u.w + gx) * 24u + j];
  }
  workgroupBarrier();

  // First 16 threads compute pixel stats ONCE for all 4 phases in the WG!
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

  let sb = p_idx * 8u;
  let wp = u.w_off + ph * 192u;
  for (var k: u32 = 0u; k < 8u; k += 1u) {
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
  let ak = g_meta[0];
  let is_const_alpha = (g_meta[1] == 1u) || (ak == 4u);
  let hide_mask = ((ak == 1u) || (ak == 2u)) && (sh_dead[p_idx] == 0u);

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
  if (is_const_alpha) {
    out_a = info.y;
  } else if (ak == 5u) {
    let thr = 128.0 / 255.0;
    out_a = select(min(opacity, 127.0 / 255.0), max(opacity, thr), info.y >= thr);
  }

  let ox = i32(gx * 4u + (ph & 3u));
  let oy = i32(gy * 4u + (ph >> 2u));
  textureStore(dst_tex, vec2<i32>(ox, oy), vec4<f32>(out_rgb, out_a));
}
)WGSL";

}  // namespace aurora::gfx::scout_v21
