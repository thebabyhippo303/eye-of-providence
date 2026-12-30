// APIS Scout V2.1 Real-Time WebGPU Compute Shaders
#pragma once

namespace aurora::gfx::scout_v21 {

// Shared WGSL header prepended to every compute module.
inline constexpr const char* kCommonWgsl = R"WGSL(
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

fn silu(x: f32) -> f32 {
  return x / (1.0 + exp(-x));
}

fn sigmoid_f(x: f32) -> f32 {
  return 1.0 / (1.0 + exp(-x));
}

fn luma_rgb(rgb: vec3<f32>) -> f32 {
  return (rgb.r + 2.0 * rgb.g + rgb.b) * 0.25;
}

fn soft_shrink_delta(v: f32, tau: f32) -> f32 {
  let s = select(-1.0, 1.0, v >= 0.0);
  let shrunk = select(0.0, s * max(abs(v) - tau, 0.0), v != 0.0);
  return shrunk - v;
}
)WGSL";

// 0. GPU alpha scan (1 workgroup of 256 threads): detects (ak_id, is_const_alpha) directly from src_tex.
inline constexpr const char* kAlphaScanWgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var src_tex: texture_2d<f32>;
@group(0) @binding(2) var<storage, read_write> g_meta: array<u32>;

var<workgroup> sh_min: array<u32, 256>;
var<workgroup> sh_max: array<u32, 256>;
var<workgroup> sh_mid: array<u32, 256>;

@compute @workgroup_size(256, 1, 1)
fn main(@builtin(local_invocation_id) lid: vec3<u32>) {
  let tid = lid.x;
  let total = u.w * u.h;
  var mn: u32 = 255u;
  var mx: u32 = 0u;
  var mid: u32 = 0u;
  var idx = tid;
  while (idx < total) {
    let x = i32(idx % u.w);
    let y = i32(idx / u.w);
    let a_f = textureLoad(src_tex, vec2<i32>(x, y), 0).a;
    let a_u = u32(clamp(round(a_f * 255.0), 0.0, 255.0));
    mn = min(mn, a_u);
    mx = max(mx, a_u);
    if (a_u > 1u && a_u < 254u) {
      mid = 1u;
    }
    idx += 256u;
  }
  sh_min[tid] = mn;
  sh_max[tid] = mx;
  sh_mid[tid] = mid;
  workgroupBarrier();

  var stride = 128u;
  while (stride > 0u) {
    if (tid < stride) {
      sh_min[tid] = min(sh_min[tid], sh_min[tid + stride]);
      sh_max[tid] = max(sh_max[tid], sh_max[tid + stride]);
      sh_mid[tid] = sh_mid[tid] | sh_mid[tid + stride];
    }
    workgroupBarrier();
    stride >>= 1u;
  }

  if (tid == 0u) {
    let is_const = select(0u, 1u, sh_min[0] == sh_max[0]);
    var ak: u32 = 0u;
    if (u.ak_ov != 0xFFFFFFFFu) {
      ak = u.ak_ov;
    } else if (is_const == 1u) {
      ak = select(0u, 3u, sh_max[0] == 0u);
    } else if (sh_mid[0] == 1u) {
      ak = 2u;
    } else {
      ak = 1u;
    }
    g_meta[0] = ak;
    g_meta[1] = is_const;
    g_meta[2] = sh_min[0];
    g_meta[3] = sh_max[0];
  }
}
)WGSL";

// 1. Stem prep: cutout-isolated 8 RGB diffs + register 2x2 Haar & 4x4 WHT shrinkage -> shape32 & v[8,3].
inline constexpr const char* kStemPrepWgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt: array<f32>;
@group(0) @binding(2) var src_tex: texture_2d<f32>;
@group(0) @binding(3) var<storage, read> g_meta: array<u32>;
@group(0) @binding(4) var<storage, read_write> out_shape: array<f32>;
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

@compute @workgroup_size(8, 8, 1)
fn main(@builtin(global_invocation_id) gid: vec3<u32>) {
  if (gid.x >= u.w || gid.y >= u.h) { return; }
  let x = i32(gid.x);
  let y = i32(gid.y);
  let ak = g_meta[0];
  let see_cutout = (ak == 1u) || (ak == 2u);
  let fmt = select(18u, u.fmt_id, u.fmt_id < 18u);
  let lut_row = u.lut_off + (fmt * 4u + min(ak, 3u)) * 402u;

  // 3x3 offsets matching _OFFSETS = ((0,0),(-1,-1),(-1,0),(-1,1),(0,-1),(0,1),(1,-1),(1,0),(1,1))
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
  let t20 = wt[lut_row + 0u];
  let t21 = wt[lut_row + 1u];
  let t22 = wt[lut_row + 2u];
  var rec2 = vec3<f32>(0.0);
  for (var ch: u32 = 0u; ch < 3u; ch += 1u) {
    let a1 = 0.5 * (p00[ch] - p01[ch] + p10[ch] - p11[ch]);
    let a2 = 0.5 * (p00[ch] + p01[ch] - p10[ch] - p11[ch]);
    let a3 = 0.5 * (p00[ch] - p01[ch] - p10[ch] + p11[ch]);
    let d1 = soft_shrink_delta(a1, t20);
    let d2 = soft_shrink_delta(a2, t21);
    let d3 = soft_shrink_delta(a3, t22);
    rec2[ch] = 0.5 * (sx2 * d1 + sy2 * d2 + (sx2 * sy2) * d3);
  }

  // 4x4 Walsh-Hadamard 15 AC shrinkage (h1 rows: [++++], [+-+-], [++--], [+--+])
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
  // Signs for inverse evaluation at (ly4, lx4)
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
    // 1D WHT along rows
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
    // 1D WHT along cols -> 16 modes m = i*4 + k
    var acc: f32 = 0.0;
    for (var col: u32 = 0u; col < 4u; col += 1u) {
      let a = r[0][col];
      let b = r[1][col];
      let c = r[2][col];
      let d = r[3][col];
      let m0 = (a + b + c + d) * 0.5;
      let m1 = (a - b + c - d) * 0.5;
      let m2 = (a + b - c - d) * 0.5;
      let m3 = (a - b - c + d) * 0.5;
      let modes = vec4<f32>(m0, m1, m2, m3);
      for (var i: u32 = 0u; i < 4u; i += 1u) {
        let midx = i * 4u + col;
        if (midx > 0u) {
          let tau = wt[lut_row + 3u + (midx - 1u)];
          let dm = soft_shrink_delta(modes[i], tau);
          acc += dm * wy[i] * wx[col];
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
  let sbase = (gid.y * u.w + gid.x) * 32u;
  for (var j: u32 = 0u; j < 8u; j += 1u) {
    out_shape[sbase + j] = y9[j + 1u] - y9[0];
    out_shape[sbase + 8u + j] = n9[j + 1u].a - n9[0].a;
  }
  for (var j: u32 = 0u; j < 4u; j += 1u) {
    out_shape[sbase + 16u + j] = dot(v[j], v[7u - j]);
  }
  out_shape[sbase + 20u] = ymax - ymin;
  out_shape[sbase + 21u] = y9[0];
  out_shape[sbase + 22u] = n9[0].a;
  out_shape[sbase + 23u] = 1.0;
  out_shape[sbase + 24u] = cos_tbl[gid.x & 3u];
  out_shape[sbase + 25u] = sin_tbl[gid.x & 3u];
  out_shape[sbase + 26u] = cos_tbl[gid.y & 3u];
  out_shape[sbase + 27u] = sin_tbl[gid.y & 3u];
  out_shape[sbase + 28u] = delta_rgb.r;
  out_shape[sbase + 29u] = delta_rgb.g;
  out_shape[sbase + 30u] = delta_rgb.b;
  out_shape[sbase + 31u] = energy;
}
)WGSL";

// 2. Stem 3x3 border conv (32 -> 32) + PReLU + 4x4 phase_table.
// Dispatch: (ceil(W/8), ceil(H/8), 2) -> each z handles 16 output channels.
inline constexpr const char* kStemConvWgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt: array<f32>;
@group(0) @binding(2) var<storage, read> in_a: array<f32>;
@group(0) @binding(3) var<storage, read> in_b: array<f32>;
@group(0) @binding(4) var<storage, read_write> out_a: array<f32>;
@group(0) @binding(5) var<storage, read_write> out_b: array<f32>;
@group(0) @binding(6) var<storage, read> g_meta: array<u32>;

@compute @workgroup_size(8, 8, 1)
fn main(@builtin(global_invocation_id) gid: vec3<u32>) {
  if (gid.x >= u.w || gid.y >= u.h) { return; }
  let x = i32(gid.x);
  let y = i32(gid.y);
  let oc0 = gid.z * 16u;
  let ph_row = u.g_off + ((gid.y & 3u) * 4u + (gid.x & 3u)) * 32u;
  let obase = (gid.y * u.w + gid.x) * 32u;

  var acc: array<f32, 16>;
  for (var i: u32 = 0u; i < 16u; i += 1u) {
    acc[i] = wt[u.b_off + oc0 + i];
  }

  for (var ky: i32 = 0; ky < 3; ky += 1) {
    let iy = u32(border_idx(y + ky - 1, i32(u.h), u.bv));
    for (var kx: i32 = 0; kx < 3; kx += 1) {
      let ix = u32(border_idx(x + kx - 1, i32(u.w), u.bu));
      let ibase = (iy * u.w + ix) * 32u;
      let kidx = u32(ky * 3 + kx);
      for (var ic: u32 = 0u; ic < 32u; ic += 1u) {
        let xv = in_a[ibase + ic];
        let wbase = u.w_off + (oc0 * 32u + ic) * 9u + kidx;
        for (var i: u32 = 0u; i < 16u; i += 1u) {
          acc[i] = fma(xv, wt[wbase + i * 288u], acc[i]);
        }
      }
    }
  }

  for (var i: u32 = 0u; i < 16u; i += 1u) {
    let oc = oc0 + i;
    var v = acc[i];
    if (v < 0.0) {
      v *= wt[u.act_off + oc];
    }
    out_a[obase + oc] = v + wt[ph_row + oc];
  }
}
)WGSL";

// 3. Half-down: pad s to even (h_e, w_e) via border, then stride-2 3x3 border conv (32 -> 64) + SiLU.
// Dispatch: (ceil(zw/8), ceil(zh/8), 4) -> each z handles 16 output channels.
inline constexpr const char* kHalfDownWgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt: array<f32>;
@group(0) @binding(2) var<storage, read> in_a: array<f32>;
@group(0) @binding(3) var<storage, read> in_b: array<f32>;
@group(0) @binding(4) var<storage, read_write> out_a: array<f32>;
@group(0) @binding(5) var<storage, read_write> out_b: array<f32>;
@group(0) @binding(6) var<storage, read> g_meta: array<u32>;

@compute @workgroup_size(8, 8, 1)
fn main(@builtin(global_invocation_id) gid: vec3<u32>) {
  if (gid.x >= u.zw || gid.y >= u.zh) { return; }
  let w_e = i32(u.zw * 2u);
  let h_e = i32(u.zh * 2u);
  let zx = i32(gid.x);
  let zy = i32(gid.y);
  let oc0 = gid.z * 16u;
  let obase = (gid.y * u.zw + gid.x) * 64u;

  var acc: array<f32, 16>;
  for (var i: u32 = 0u; i < 16u; i += 1u) {
    acc[i] = wt[u.b_off + oc0 + i];
  }

  for (var ky: i32 = 0; ky < 3; ky += 1) {
    let ey = border_idx(zy * 2 + ky - 1, h_e, u.bv);
    let iy = u32(border_idx(ey, i32(u.h), u.bv));
    for (var kx: i32 = 0; kx < 3; kx += 1) {
      let ex = border_idx(zx * 2 + kx - 1, w_e, u.bu);
      let ix = u32(border_idx(ex, i32(u.w), u.bu));
      let ibase = (iy * u.w + ix) * 32u;
      let kidx = u32(ky * 3 + kx);
      for (var ic: u32 = 0u; ic < 32u; ic += 1u) {
        let xv = in_a[ibase + ic];
        let wbase = u.w_off + (oc0 * 32u + ic) * 9u + kidx;
        for (var i: u32 = 0u; i < 16u; i += 1u) {
          acc[i] = fma(xv, wt[wbase + i * 288u], acc[i]);
        }
      }
    }
  }

  for (var i: u32 = 0u; i < 16u; i += 1u) {
    out_a[obase + oc0 + i] = silu(acc[i]);
  }
}
)WGSL";

// 4. CondMix Step A: unit_rms * (1 + scale) + shift -> 1x1 inp(C -> 2C) -> out_a (a), out_b (g).
// Dispatch: (ceil(W/8), ceil(H/8), C/16). u.flag0 = LUT shift offset (18 for half, 146 for quarter).
inline constexpr const char* kCondMixInpWgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt: array<f32>;
@group(0) @binding(2) var<storage, read> in_a: array<f32>;
@group(0) @binding(3) var<storage, read> in_b: array<f32>;
@group(0) @binding(4) var<storage, read_write> out_a: array<f32>;
@group(0) @binding(5) var<storage, read_write> out_b: array<f32>;
@group(0) @binding(6) var<storage, read> g_meta: array<u32>;

@compute @workgroup_size(8, 8, 1)
fn main(@builtin(global_invocation_id) gid: vec3<u32>) {
  if (gid.x >= u.w || gid.y >= u.h) { return; }
  let C = u.c_in;
  let oc0 = gid.z * 16u;
  let base = (gid.y * u.w + gid.x) * C;
  let ak = g_meta[0];
  let fmt = select(18u, u.fmt_id, u.fmt_id < 18u);
  let lut_sh = u.lut_off + (fmt * 4u + min(ak, 3u)) * 402u + u.flag0;
  let lut_sc = lut_sh + C;

  var sq: f32 = 0.0;
  for (var ic: u32 = 0u; ic < C; ic += 1u) {
    let v = in_a[base + ic];
    sq = fma(v, v, sq);
  }
  let rms = inverseSqrt(sq / f32(C) + 1e-5);

  var acc_a: array<f32, 16>;
  var acc_g: array<f32, 16>;
  for (var i: u32 = 0u; i < 16u; i += 1u) {
    acc_a[i] = wt[u.b_off + oc0 + i];
    acc_g[i] = wt[u.b_off + C + oc0 + i];
  }

  for (var ic: u32 = 0u; ic < C; ic += 1u) {
    let hv = in_a[base + ic] * rms * (1.0 + wt[lut_sc + ic]) + wt[lut_sh + ic];
    let wa = u.w_off + oc0 * C + ic;
    let wg = u.w_off + (C + oc0) * C + ic;
    for (var i: u32 = 0u; i < 16u; i += 1u) {
      acc_a[i] = fma(hv, wt[wa + i * C], acc_a[i]);
      acc_g[i] = fma(hv, wt[wg + i * C], acc_g[i]);
    }
  }

  for (var i: u32 = 0u; i < 16u; i += 1u) {
    out_a[base + oc0 + i] = acc_a[i];
    out_b[base + oc0 + i] = acc_g[i];
  }
}
)WGSL";

// 5. CondMix Step B: KxK depthwise border conv on in_a * silu(in_b) -> out_a.
// Dispatch: (ceil(W/8), ceil(H/8), C/16).
inline constexpr const char* kCondMixDwWgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt: array<f32>;
@group(0) @binding(2) var<storage, read> in_a: array<f32>;
@group(0) @binding(3) var<storage, read> in_b: array<f32>;
@group(0) @binding(4) var<storage, read_write> out_a: array<f32>;
@group(0) @binding(5) var<storage, read_write> out_b: array<f32>;
@group(0) @binding(6) var<storage, read> g_meta: array<u32>;

@compute @workgroup_size(8, 8, 1)
fn main(@builtin(global_invocation_id) gid: vec3<u32>) {
  if (gid.x >= u.w || gid.y >= u.h) { return; }
  let x = i32(gid.x);
  let y = i32(gid.y);
  let C = u.c_in;
  let K = i32(u.k_size);
  let R = K / 2;
  let KK = u.k_size * u.k_size;
  let oc0 = gid.z * 16u;
  let base = (gid.y * u.w + gid.x) * C;

  var acc: array<f32, 16>;
  for (var i: u32 = 0u; i < 16u; i += 1u) {
    acc[i] = wt[u.b_off + oc0 + i];
  }

  for (var ky: i32 = 0; ky < K; ky += 1) {
    let iy = u32(border_idx(y + ky - R, i32(u.h), u.bv));
    for (var kx: i32 = 0; kx < K; kx += 1) {
      let ix = u32(border_idx(x + kx - R, i32(u.w), u.bu));
      let ibase = (iy * u.w + ix) * C + oc0;
      let kidx = u32(ky * K + kx);
      for (var i: u32 = 0u; i < 16u; i += 1u) {
        acc[i] = fma(in_a[ibase + i], wt[u.w_off + (oc0 + i) * KK + kidx], acc[i]);
      }
    }
  }

  for (var i: u32 = 0u; i < 16u; i += 1u) {
    out_a[base + oc0 + i] = acc[i] * silu(in_b[base + oc0 + i]);
  }
}
)WGSL";

// 6. CondMix Step C: residual in_b + gate * 1x1 out(in_a) -> out_a.
// Dispatch: (ceil(W/8), ceil(H/8), C/16).
inline constexpr const char* kCondMixOutWgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt: array<f32>;
@group(0) @binding(2) var<storage, read> in_a: array<f32>;
@group(0) @binding(3) var<storage, read> in_b: array<f32>;
@group(0) @binding(4) var<storage, read_write> out_a: array<f32>;
@group(0) @binding(5) var<storage, read_write> out_b: array<f32>;
@group(0) @binding(6) var<storage, read> g_meta: array<u32>;

@compute @workgroup_size(8, 8, 1)
fn main(@builtin(global_invocation_id) gid: vec3<u32>) {
  if (gid.x >= u.w || gid.y >= u.h) { return; }
  let C = u.c_in;
  let oc0 = gid.z * 16u;
  let base = (gid.y * u.w + gid.x) * C;

  var acc: array<f32, 16>;
  for (var i: u32 = 0u; i < 16u; i += 1u) { acc[i] = 0.0; }

  for (var ic: u32 = 0u; ic < C; ic += 1u) {
    let uv = in_a[base + ic];
    let wbase = u.w_off + oc0 * C + ic;
    for (var i: u32 = 0u; i < 16u; i += 1u) {
      acc[i] = fma(uv, wt[wbase + i * C], acc[i]);
    }
  }

  for (var i: u32 = 0u; i < 16u; i += 1u) {
    let oc = oc0 + i;
    out_a[base + oc] = in_b[base + oc] + wt[u.g_off + oc] * acc[i];
  }
}
)WGSL";

// 7. Quarter-down: pixel_unshuffle(2) on border-even-padded z (64 -> 256) + 1x1 conv (256 -> 128) + SiLU.
// Dispatch: (ceil(qw/8), ceil(qh/8), 8).
inline constexpr const char* kQuarterDownWgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt: array<f32>;
@group(0) @binding(2) var<storage, read> in_a: array<f32>;
@group(0) @binding(3) var<storage, read> in_b: array<f32>;
@group(0) @binding(4) var<storage, read_write> out_a: array<f32>;
@group(0) @binding(5) var<storage, read_write> out_b: array<f32>;
@group(0) @binding(6) var<storage, read> g_meta: array<u32>;

@compute @workgroup_size(8, 8, 1)
fn main(@builtin(global_invocation_id) gid: vec3<u32>) {
  if (gid.x >= u.qw || gid.y >= u.qh) { return; }
  let oc0 = gid.z * 16u;
  let obase = (gid.y * u.qw + gid.x) * 128u;

  var acc: array<f32, 16>;
  for (var i: u32 = 0u; i < 16u; i += 1u) {
    acc[i] = wt[u.b_off + oc0 + i];
  }

  let zx0 = i32(gid.x * 2u);
  let zy0 = i32(gid.y * 2u);
  for (var ry: i32 = 0; ry < 2; ry += 1) {
    let iy = u32(border_idx(zy0 + ry, i32(u.zh), u.bv));
    for (var rx: i32 = 0; rx < 2; rx += 1) {
      let ix = u32(border_idx(zx0 + rx, i32(u.zw), u.bu));
      let sub = u32(ry * 2 + rx);
      let ibase = (iy * u.zw + ix) * 64u;
      for (var c: u32 = 0u; c < 64u; c += 1u) {
        let zv = in_a[ibase + c];
        let ic = c * 4u + sub;
        let wbase = u.w_off + oc0 * 256u + ic;
        for (var i: u32 = 0u; i < 16u; i += 1u) {
          acc[i] = fma(zv, wt[wbase + i * 256u], acc[i]);
        }
      }
    }
  }

  for (var i: u32 = 0u; i < 16u; i += 1u) {
    out_a[obase + oc0 + i] = silu(acc[i]);
  }
}
)WGSL";

// 8a. BorderLookBlock Step A: unit_rms(q) -> 1x1 qk(128 -> 128) -> out_a = Q[64], out_b = K[64].
// Dispatch: (ceil(qw/8), ceil(qh/8), 4) -> each z handles 16 channels of Q and 16 channels of K.
inline constexpr const char* kLookQkWgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt: array<f32>;
@group(0) @binding(2) var<storage, read> in_a: array<f32>;
@group(0) @binding(3) var<storage, read> in_b: array<f32>;
@group(0) @binding(4) var<storage, read_write> out_a: array<f32>;
@group(0) @binding(5) var<storage, read_write> out_b: array<f32>;
@group(0) @binding(6) var<storage, read> g_meta: array<u32>;

@compute @workgroup_size(8, 8, 1)
fn main(@builtin(global_invocation_id) gid: vec3<u32>) {
  if (gid.x >= u.qw || gid.y >= u.qh) { return; }
  let oc0 = gid.z * 16u;
  let ibase = (gid.y * u.qw + gid.x) * 128u;
  let obase = (gid.y * u.qw + gid.x) * 64u;

  var sq: f32 = 0.0;
  for (var ic: u32 = 0u; ic < 128u; ic += 1u) {
    let v = in_a[ibase + ic];
    sq = fma(v, v, sq);
  }
  let rms = inverseSqrt(sq / 128.0 + 1e-5);

  var acc_q: array<f32, 16>;
  var acc_k: array<f32, 16>;
  for (var i: u32 = 0u; i < 16u; i += 1u) {
    acc_q[i] = 0.0;
    acc_k[i] = 0.0;
  }

  for (var ic: u32 = 0u; ic < 128u; ic += 1u) {
    let hv = in_a[ibase + ic] * rms;
    let wq = u.w_off + oc0 * 128u + ic;
    let wk = u.w_off + (64u + oc0) * 128u + ic;
    for (var i: u32 = 0u; i < 16u; i += 1u) {
      acc_q[i] = fma(hv, wt[wq + i * 128u], acc_q[i]);
      acc_k[i] = fma(hv, wt[wk + i * 128u], acc_k[i]);
    }
  }

  for (var i: u32 = 0u; i < 16u; i += 1u) {
    out_a[obase + oc0 + i] = acc_q[i];
    out_b[obase + oc0 + i] = acc_k[i];
  }
}
)WGSL";

// 8b. BorderLookBlock Step B: 8x8 query / 12x12 overlapping window attention (4 heads, qk_dim=16, v_dim=32).
// in_a = x (V, 128ch), in_b = Q (64ch), out_b (read as K, 64ch!), out_a = x_out (128ch).
// Shared memory: 144 * 16 * 4 = 9,216 bytes (< 16 KB guaranteed WebGPU limit!).
// Dispatch: (ceil(qw/8), ceil(qh/8), 4).
inline constexpr const char* kLookAttnWgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt: array<f32>;
@group(0) @binding(2) var<storage, read> in_x: array<f32>;
@group(0) @binding(3) var<storage, read> in_q: array<f32>;
@group(0) @binding(4) var<storage, read_write> out_x: array<f32>;
@group(0) @binding(5) var<storage, read_write> in_k: array<f32>;
@group(0) @binding(6) var<storage, read> g_meta: array<u32>;

var<workgroup> sh_k: array<f32, 2304>; // 144 * 16

@compute @workgroup_size(8, 8, 1)
fn main(
  @builtin(workgroup_id) wgid: vec3<u32>,
  @builtin(local_invocation_id) lid: vec3<u32>,
  @builtin(local_invocation_index) lidx: u32
) {
  let h = wgid.z; // 0..3
  let win_x = i32(wgid.x * 8u);
  let win_y = i32(wgid.y * 8u);
  let qw = i32(u.qw);
  let qh = i32(u.qh);

  // Cooperative load of 12x12 K wht_patch for head h into shared memory
  var t = lidx;
  while (t < 144u) {
    let kx = i32(t % 12u);
    let ky = i32(t / 12u);
    let ix = u32(border_idx(win_x + kx - 2, qw, u.bu));
    let iy = u32(border_idx(win_y + ky - 2, qh, u.bv));
    let kbase = (iy * u.qw + ix) * 64u + h * 16u;
    let sbase = t * 16u;
    for (var d: u32 = 0u; d < 16u; d += 1u) {
      sh_k[sbase + d] = in_k[kbase + d];
    }
    t += 64u;
  }
  workgroupBarrier();

  let qx = win_x + i32(lid.x);
  let qy = win_y + i32(lid.y);
  if (qx >= qw || qy >= qh) { return; }

  let qbase = (u32(qy) * u.qw + u32(qx)) * 64u + h * 16u;
  var qv: array<f32, 16>;
  for (var d: u32 = 0u; d < 16u; d += 1u) {
    qv[d] = in_q[qbase + d] * 0.25; // 1 / sqrt(16)
  }

  let rel_base = u.w_off + h * 361u;
  let lx = i32(lid.x);
  let ly = i32(lid.y);

  var scores: array<f32, 144>;
  var max_s: f32 = -1e30;
  for (var ky: i32 = 0; ky < 12; ky += 1) {
    let dy = u32((ky - 2) - ly + 9);
    for (var kx: i32 = 0; kx < 12; kx += 1) {
      let dx = u32((kx - 2) - lx + 9);
      let idx = u32(ky * 12 + kx);
      let sbase = idx * 16u;
      var s: f32 = wt[rel_base + dy * 19u + dx];
      for (var d: u32 = 0u; d < 16u; d += 1u) {
        s = fma(qv[d], sh_k[sbase + d], s);
      }
      scores[idx] = s;
      max_s = max(max_s, s);
    }
  }

  var sum_w: f32 = 0.0;
  for (var idx: u32 = 0u; idx < 144u; idx += 1u) {
    let e = exp(scores[idx] - max_s);
    scores[idx] = e;
    sum_w += e;
  }
  let inv_z = 1.0 / sum_w;

  var acc: array<f32, 32>;
  for (var d: u32 = 0u; d < 32u; d += 1u) { acc[d] = 0.0; }

  for (var ky: i32 = 0; ky < 12; ky += 1) {
    let iy = u32(border_idx(win_y + ky - 2, qh, u.bv));
    for (var kx: i32 = 0; kx < 12; kx += 1) {
      let ix = u32(border_idx(win_x + kx - 2, qw, u.bu));
      let w_att = scores[u32(ky * 12 + kx)] * inv_z;
      let vbase = (iy * u.qw + ix) * 128u + h * 32u;
      for (var d: u32 = 0u; d < 32u; d += 1u) {
        acc[d] = fma(w_att, in_x[vbase + d], acc[d]);
      }
    }
  }

  let obase = (u32(qy) * u.qw + u32(qx)) * 128u + h * 32u;
  for (var d: u32 = 0u; d < 32u; d += 1u) {
    let xv = in_x[obase + d];
    out_x[obase + d] = xv + wt[u.g_off + h * 32u + d] * (acc[d] - xv);
  }
}
)WGSL";

// 9. Quarter-up 1x1 conv (128 -> 64) + bilinear upsample (align_corners=False) + add to z (in_b) -> out_a.
// To keep it super clean and fast: Step 9a = 1x1 conv at (qw,qh) -> buf_tmp_u[64]; Step 9b = bilinear add -> z.
// Let's combine Step 9a as a generic 1x1 conv into buf_tmp_u, or write two tiny 20-line passes!
inline constexpr const char* kQuarterUpConvWgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt: array<f32>;
@group(0) @binding(2) var<storage, read> in_a: array<f32>;
@group(0) @binding(3) var<storage, read> in_b: array<f32>;
@group(0) @binding(4) var<storage, read_write> out_a: array<f32>;
@group(0) @binding(5) var<storage, read_write> out_b: array<f32>;
@group(0) @binding(6) var<storage, read> g_meta: array<u32>;

@compute @workgroup_size(8, 8, 1)
fn main(@builtin(global_invocation_id) gid: vec3<u32>) {
  if (gid.x >= u.qw || gid.y >= u.qh) { return; }
  let oc0 = gid.z * 16u;
  let ibase = (gid.y * u.qw + gid.x) * 128u;
  let obase = (gid.y * u.qw + gid.x) * 64u;
  var acc: array<f32, 16>;
  for (var i: u32 = 0u; i < 16u; i += 1u) { acc[i] = wt[u.b_off + oc0 + i]; }
  for (var ic: u32 = 0u; ic < 128u; ic += 1u) {
    let qv = in_a[ibase + ic];
    let wbase = u.w_off + oc0 * 128u + ic;
    for (var i: u32 = 0u; i < 16u; i += 1u) {
      acc[i] = fma(qv, wt[wbase + i * 128u], acc[i]);
    }
  }
  for (var i: u32 = 0u; i < 16u; i += 1u) { out_a[obase + oc0 + i] = acc[i]; }
}
)WGSL";

inline constexpr const char* kQuarterUpAddWgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt: array<f32>;
@group(0) @binding(2) var<storage, read> in_a: array<f32>;
@group(0) @binding(3) var<storage, read> in_b: array<f32>;
@group(0) @binding(4) var<storage, read_write> out_a: array<f32>;
@group(0) @binding(5) var<storage, read_write> out_b: array<f32>;
@group(0) @binding(6) var<storage, read> g_meta: array<u32>;

@compute @workgroup_size(8, 8, 1)
fn main(@builtin(global_invocation_id) gid: vec3<u32>) {
  if (gid.x >= u.zw || gid.y >= u.zh) { return; }
  let oc0 = gid.z * 16u;
  let sx = clamp((f32(gid.x) + 0.5) * (f32(u.qw) / f32(u.zw)) - 0.5, 0.0, f32(u.qw - 1u));
  let sy = clamp((f32(gid.y) + 0.5) * (f32(u.qh) / f32(u.zh)) - 0.5, 0.0, f32(u.qh - 1u));
  let x0 = u32(floor(sx));
  let y0 = u32(floor(sy));
  let x1 = min(x0 + 1u, u.qw - 1u);
  let y1 = min(y0 + 1u, u.qh - 1u);
  let fx = sx - f32(x0);
  let fy = sy - f32(y0);

  let b00 = (y0 * u.qw + x0) * 64u + oc0;
  let b01 = (y0 * u.qw + x1) * 64u + oc0;
  let b10 = (y1 * u.qw + x0) * 64u + oc0;
  let b11 = (y1 * u.qw + x1) * 64u + oc0;
  let obase = (gid.y * u.zw + gid.x) * 64u + oc0;

  let w00 = (1.0 - fx) * (1.0 - fy);
  let w01 = fx * (1.0 - fy);
  let w10 = (1.0 - fx) * fy;
  let w11 = fx * fy;

  for (var i: u32 = 0u; i < 16u; i += 1u) {
    let up = w00 * in_a[b00 + i] + w01 * in_a[b01 + i] + w10 * in_a[b10 + i] + w11 * in_a[b11 + i];
    out_a[obase + i] = in_b[obase + i] + up;
  }
}
)WGSL";

// 10. Scout V2.1 pixel_shuffle(2) sub-pixel FiLM:
// On-the-fly 1x1 film_head(64 -> 256) at (zx, zy) for exact sub-pixel quadrant sub=((y&1)<<1)|(x&1),
// applying s = s * (1 + 0.25 * tanh(gamma)) + beta directly in ONE pass!
// in_a = s (1x, 32ch), in_b = z (1/2x, 64ch), out_a = s_out (1x, 32ch).
// Dispatch: (ceil(W/8), ceil(H/8), 2) -> each z handles 16 channels of s.
inline constexpr const char* kFilmApplyWgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt: array<f32>;
@group(0) @binding(2) var<storage, read> in_a: array<f32>;
@group(0) @binding(3) var<storage, read> in_b: array<f32>;
@group(0) @binding(4) var<storage, read_write> out_a: array<f32>;
@group(0) @binding(5) var<storage, read_write> out_b: array<f32>;
@group(0) @binding(6) var<storage, read> g_meta: array<u32>;

@compute @workgroup_size(8, 8, 1)
fn main(@builtin(global_invocation_id) gid: vec3<u32>) {
  if (gid.x >= u.w || gid.y >= u.h) { return; }
  let oc0 = gid.z * 16u;
  let zx = min(gid.x >> 1u, u.zw - 1u);
  let zy = min(gid.y >> 1u, u.zh - 1u);
  let sub = ((gid.y & 1u) << 1u) | (gid.x & 1u);
  let zbase = (zy * u.zw + zx) * 64u;
  let sbase = (gid.y * u.w + gid.x) * 32u;

  var gam: array<f32, 16>;
  var bet: array<f32, 16>;
  for (var i: u32 = 0u; i < 16u; i += 1u) {
    let cg = (oc0 + i) * 4u + sub;
    let cb = (32u + oc0 + i) * 4u + sub;
    gam[i] = wt[u.b_off + cg];
    bet[i] = wt[u.b_off + cb];
  }

  for (var ic: u32 = 0u; ic < 64u; ic += 1u) {
    let zv = in_b[zbase + ic];
    for (var i: u32 = 0u; i < 16u; i += 1u) {
      let cg = (oc0 + i) * 4u + sub;
      let cb = (32u + oc0 + i) * 4u + sub;
      gam[i] = fma(zv, wt[u.w_off + cg * 64u + ic], gam[i]);
      bet[i] = fma(zv, wt[u.w_off + cb * 64u + ic], bet[i]);
    }
  }

  for (var i: u32 = 0u; i < 16u; i += 1u) {
    let oc = oc0 + i;
    out_a[sbase + oc] = in_a[sbase + oc] * (1.0 + 0.25 * tanh(gam[i])) + bet[i];
  }
}
)WGSL";

// 11. 1x DetailStage (c1=32, stride=4):
// in_a = s (32ch), in_b = v (8x3=24ch), out_a = s_out (32ch), out_b = v_out (24ch).
// Single thread per 1x pixel updates all 32ch of s_out AND all 8x3 of v_out cleanly!
// Dispatch: (ceil(W/8), ceil(H/8), 1).
inline constexpr const char* kDetailStageWgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt: array<f32>;
@group(0) @binding(2) var<storage, read> in_s: array<f32>;
@group(0) @binding(3) var<storage, read> in_v: array<f32>;
@group(0) @binding(4) var<storage, read_write> out_s: array<f32>;
@group(0) @binding(5) var<storage, read_write> out_v: array<f32>;
@group(0) @binding(6) var<storage, read> g_meta: array<u32>;

@compute @workgroup_size(8, 8, 1)
fn main(@builtin(global_invocation_id) gid: vec3<u32>) {
  if (gid.x >= u.w || gid.y >= u.h) { return; }
  let x = i32(gid.x);
  let y = i32(gid.y);
  let sbase = (gid.y * u.w + gid.x) * 32u;
  let vbase = (gid.y * u.w + gid.x) * 24u;

  // 1. v_energy[0..7] = dot(v[k], v[k])
  var ve: array<f32, 8>;
  var vf: array<vec3<f32>, 8>;
  for (var k: u32 = 0u; k < 8u; k += 1u) {
    let vv = vec3<f32>(in_v[vbase + k * 3u + 0u], in_v[vbase + k * 3u + 1u], in_v[vbase + k * 3u + 2u]);
    vf[k] = vv;
    ve[k] = dot(vv, vv);
  }

  // 2. shape_out = 3x3 border conv (32->32) + energy 1x1 (8->32) -> s_new = s + silu(update)
  var s_new: array<f32, 32>;
  for (var oc: u32 = 0u; oc < 32u; oc += 1u) {
    var acc: f32 = wt[u.b_off + oc];
    for (var k: u32 = 0u; k < 8u; k += 1u) {
      acc = fma(ve[k], wt[u.g_off + oc * 8u + k], acc);
    }
    s_new[oc] = acc;
  }

  for (var ky: i32 = 0; ky < 3; ky += 1) {
    let iy = u32(border_idx(y + ky - 1, i32(u.h), u.bv));
    for (var kx: i32 = 0; kx < 3; kx += 1) {
      let ix = u32(border_idx(x + kx - 1, i32(u.w), u.bu));
      let ib = (iy * u.w + ix) * 32u;
      let kidx = u32(ky * 3 + kx);
      for (var ic: u32 = 0u; ic < 32u; ic += 1u) {
        let sv = in_s[ib + ic];
        let wbase = u.w_off + ic * 9u + kidx;
        for (var oc: u32 = 0u; oc < 32u; oc += 1u) {
          s_new[oc] = fma(sv, wt[wbase + oc * 288u], s_new[oc]);
        }
      }
    }
  }

  for (var oc: u32 = 0u; oc < 32u; oc += 1u) {
    let v_up = in_s[sbase + oc] + silu(s_new[oc]);
    s_new[oc] = v_up;
    out_s[sbase + oc] = v_up;
  }

  // 3. vector 3x3 border conv (8->8) on v -> half-space projection + sigmoid(s_new[::4]) gate
  var qv: array<vec3<f32>, 8>;
  for (var ok: u32 = 0u; ok < 8u; ok += 1u) { qv[ok] = vec3<f32>(0.0); }

  for (var ky: i32 = 0; ky < 3; ky += 1) {
    let iy = u32(border_idx(y + ky - 1, i32(u.h), u.bv));
    for (var kx: i32 = 0; kx < 3; kx += 1) {
      let ix = u32(border_idx(x + kx - 1, i32(u.w), u.bu));
      let vb = (iy * u.w + ix) * 24u;
      let kidx = u32(ky * 3 + kx);
      for (var ik: u32 = 0u; ik < 8u; ik += 1u) {
        let vv = vec3<f32>(in_v[vb + ik * 3u + 0u], in_v[vb + ik * 3u + 1u], in_v[vb + ik * 3u + 2u]);
        let wbase = u.act_off + ik * 9u + kidx;
        for (var ok: u32 = 0u; ok < 8u; ok += 1u) {
          qv[ok] += vv * wt[wbase + ok * 72u];
        }
      }
    }
  }

  for (var k: u32 = 0u; k < 8u; k += 1u) {
    let d = dot(qv[k], vf[k]);
    let proj = min(d, 0.0) / (ve[k] + 1e-6);
    let gate = sigmoid_f(s_new[k * 4u]);
    let vn = vf[k] + gate * (qv[k] - vf[k] * proj);
    out_v[vbase + k * 3u + 0u] = vn.r;
    out_v[vbase + k * 3u + 1u] = vn.g;
    out_v[vbase + k * 3u + 2u] = vn.b;
  }
}
)WGSL";

// 12. Strictly convex 5x5 softmax settle: reads src_tex + s (32ch) -> writes settled RGBA [H, W, 4].
inline constexpr const char* kSettleWgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt: array<f32>;
@group(0) @binding(2) var src_tex: texture_2d<f32>;
@group(0) @binding(3) var<storage, read> in_s: array<f32>;
@group(0) @binding(4) var<storage, read> g_meta: array<u32>;
@group(0) @binding(5) var<storage, read_write> out_settled: array<f32>;

fn load_src(ix: i32, iy: i32) -> vec4<f32> {
  let bx = border_idx(ix, i32(u.w), u.bu);
  let by = border_idx(iy, i32(u.h), u.bv);
  return textureLoad(src_tex, vec2<i32>(bx, by), 0);
}

@compute @workgroup_size(8, 8, 1)
fn main(@builtin(global_invocation_id) gid: vec3<u32>) {
  if (gid.x >= u.w || gid.y >= u.h) { return; }
  let x = i32(gid.x);
  let y = i32(gid.y);
  let sbase = (gid.y * u.w + gid.x) * 32u;
  let ak = g_meta[0];
  let see_cutout = (ak == 1u) || (ak == 2u);

  let xf = load_src(x, y);
  var far5: array<vec4<f32>, 24>;
  var all_dead = (xf.a <= (1.0 / 255.0));
  var k: u32 = 0u;
  for (var dy: i32 = -2; dy <= 2; dy += 1) {
    for (var dx: i32 = -2; dx <= 2; dx += 1) {
      if (dy == 0 && dx == 0) { continue; }
      let p = load_src(x + dx, y + dy);
      far5[k] = p;
      all_dead = all_dead && (p.a <= (1.0 / 255.0));
      k += 1u;
    }
  }

  var c_log: array<f32, 25>;
  var a_log: array<f32, 25>;
  let hide_c0 = see_cutout && (xf.a <= (1.0 / 255.0)) && (!all_dead);
  c_log[0] = select(0.0, -40.0, hide_c0);
  a_log[0] = 0.0;

  var c_max: f32 = c_log[0];
  var a_max: f32 = 0.0;
  for (var j: u32 = 0u; j < 24u; j += 1u) {
    var cl: f32 = wt[u.b_off + j];
    var al: f32 = wt[u.b_off + 24u + j];
    let wc = u.w_off + j * 32u;
    let wa = u.w_off + (24u + j) * 32u;
    for (var ic: u32 = 0u; ic < 32u; ic += 1u) {
      let sv = in_s[sbase + ic];
      cl = fma(sv, wt[wc + ic], cl);
      al = fma(sv, wt[wa + ic], al);
    }
    let hide_j = see_cutout && (far5[j].a <= (1.0 / 255.0)) && (!all_dead);
    if (hide_j) { cl -= 40.0; }
    c_log[j + 1u] = cl;
    a_log[j + 1u] = al;
    c_max = max(c_max, cl);
    a_max = max(a_max, al);
  }

  var c_sum: f32 = exp(c_log[0] - c_max);
  var a_sum: f32 = exp(a_log[0] - a_max);
  var wc_arr: array<f32, 24>;
  var wa_arr: array<f32, 24>;
  for (var j: u32 = 0u; j < 24u; j += 1u) {
    let ec = exp(c_log[j + 1u] - c_max);
    let ea = exp(a_log[j + 1u] - a_max);
    wc_arr[j] = ec;
    wa_arr[j] = ea;
    c_sum += ec;
    a_sum += ea;
  }

  let inv_c = 1.0 / c_sum;
  let inv_a = 1.0 / a_sum;
  var out_rgb = xf.rgb;
  var out_a = xf.a;
  for (var j: u32 = 0u; j < 24u; j += 1u) {
    out_rgb += (wc_arr[j] * inv_c) * (far5[j].rgb - xf.rgb);
    out_a += (wa_arr[j] * inv_a) * (far5[j].a - xf.a);
  }

  let obase = (gid.y * u.w + gid.x) * 4u;
  out_settled[obase + 0u] = out_rgb.r;
  out_settled[obase + 1u] = out_rgb.g;
  out_settled[obase + 2u] = out_rgb.b;
  out_settled[obase + 3u] = out_a;
}
)WGSL";

// 13. Fused 16-phase Settle-Then-Split gamut-clamped head -> direct textureStore to 4W x 4H RGBA8 texture!
inline constexpr const char* kHeadOutWgsl = R"WGSL(
@group(0) @binding(0) var<uniform> u: Params;
@group(0) @binding(1) var<storage, read> wt: array<f32>;
@group(0) @binding(2) var src_tex: texture_2d<f32>;
@group(0) @binding(3) var<storage, read> in_s: array<f32>;
@group(0) @binding(4) var<storage, read> in_v: array<f32>;
@group(0) @binding(5) var<storage, read> in_settled: array<f32>;
@group(0) @binding(6) var<storage, read> g_meta: array<u32>;
@group(0) @binding(7) var dst_tex: texture_storage_2d<rgba8unorm, write>;

fn load_settled(ix: i32, iy: i32) -> vec4<f32> {
  let bx = u32(border_idx(ix, i32(u.w), u.bu));
  let by = u32(border_idx(iy, i32(u.h), u.bv));
  let b = (by * u.w + bx) * 4u;
  return vec4<f32>(in_settled[b + 0u], in_settled[b + 1u], in_settled[b + 2u], in_settled[b + 3u]);
}

fn cap_ray(t: f32, room: f32) -> f32 {
  return select(1.0, room / max(t, 1e-12), t > room);
}

@compute @workgroup_size(8, 8, 1)
fn main(@builtin(global_invocation_id) gid: vec3<u32>) {
  if (gid.x >= u.w || gid.y >= u.h) { return; }
  let x = i32(gid.x);
  let y = i32(gid.y);
  let sbase = (gid.y * u.w + gid.x) * 32u;
  let vbase = (gid.y * u.w + gid.x) * 24u;
  let ak = g_meta[0];
  let is_const_alpha = (g_meta[1] == 1u) || (ak == 4u);
  let see_cutout = (ak == 1u) || (ak == 2u);
  let src_a = textureLoad(src_tex, vec2<i32>(x, y), 0).a;

  // Load 9 settled neighbors matching _OFFSETS
  let offs = array<vec2<i32>, 9>(
    vec2<i32>(0, 0),
    vec2<i32>(-1, -1), vec2<i32>(0, -1), vec2<i32>(1, -1),
    vec2<i32>(-1,  0),                   vec2<i32>(1,  0),
    vec2<i32>(-1,  1), vec2<i32>(0,  1), vec2<i32>(1,  1)
  );
  var ns: array<vec4<f32>, 9>;
  var all_dead9 = true;
  var rgb_min = vec3<f32>(1e30);
  var rgb_max = vec3<f32>(-1e30);
  var y_min: f32 = 1e30;
  var y_max: f32 = -1e30;
  for (var k: u32 = 0u; k < 9u; k += 1u) {
    let p = load_settled(x + offs[k].x, y + offs[k].y);
    ns[k] = p;
    all_dead9 = all_dead9 && (p.a <= (1.0 / 255.0));
    rgb_min = min(rgb_min, p.rgb);
    rgb_max = max(rgb_max, p.rgb);
    let ly = luma_rgb(p.rgb);
    y_min = min(y_min, ly);
    y_max = max(y_max, ly);
  }
  let span_rgb = rgb_max - rgb_min;
  let contrast = max(span_rgb.r, max(span_rgb.g, span_rgb.b));

  var vf: array<vec3<f32>, 8>;
  var v_sq: f32 = 0.0;
  for (var k: u32 = 0u; k < 8u; k += 1u) {
    let vv = vec3<f32>(in_v[vbase + k * 3u + 0u], in_v[vbase + k * 3u + 1u], in_v[vbase + k * 3u + 2u]);
    vf[k] = vv;
    v_sq += dot(vv, vv);
  }
  let scale_v = contrast * inverseSqrt(v_sq + 1e-6);

  var sv: array<f32, 32>;
  for (var ic: u32 = 0u; ic < 32u; ic += 1u) { sv[ic] = in_s[sbase + ic]; }

  var gain: array<f32, 8>;
  for (var k: u32 = 0u; k < 8u; k += 1u) { gain[k] = wt[u.g_off + k]; }

  let m0 = bitcast<f32>(u.m0_bits);
  let m1 = bitcast<f32>(u.m1_bits);
  let use_bounds = (max(m0, m1) >= 0.0);

  let hide0 = see_cutout && (ns[0].a <= (1.0 / 255.0)) && (!all_dead9);

  for (var ph: u32 = 0u; ph < 16u; ph += 1u) {
    let pbase = ph * 24u;
    var r_log: array<f32, 9>;
    var a_log: array<f32, 9>;
    var coeff: array<f32, 8>;
    r_log[0] = select(0.0, -40.0, hide0);
    a_log[0] = 0.0;
    var r_max = r_log[0];
    var a_max: f32 = 0.0;
    var c_sum_mean: f32 = 0.0;

    for (var j: u32 = 0u; j < 8u; j += 1u) {
      let cr = pbase + j;
      let ca = pbase + 8u + j;
      let cd = pbase + 16u + j;
      var lr: f32 = wt[u.b_off + cr];
      var la: f32 = wt[u.b_off + ca];
      var ld: f32 = wt[u.b_off + cd];
      let wr = u.w_off + cr * 32u;
      let wa = u.w_off + ca * 32u;
      let wd = u.w_off + cd * 32u;
      for (var ic: u32 = 0u; ic < 32u; ic += 1u) {
        let s = sv[ic];
        lr = fma(s, wt[wr + ic], lr);
        la = fma(s, wt[wa + ic], la);
        ld = fma(s, wt[wd + ic], ld);
      }
      let hide_j = see_cutout && (ns[j + 1u].a <= (1.0 / 255.0)) && (!all_dead9);
      if (hide_j) { lr -= 40.0; }
      r_log[j + 1u] = lr;
      a_log[j + 1u] = la;
      r_max = max(r_max, lr);
      a_max = max(a_max, la);
      let cj = tanh(ld) * gain[j];
      coeff[j] = cj;
      c_sum_mean += cj;
    }

    var r_den: f32 = exp(r_log[0] - r_max);
    var a_den: f32 = exp(a_log[0] - a_max);
    var pr: array<f32, 8>;
    var pa: array<f32, 8>;
    for (var j: u32 = 0u; j < 8u; j += 1u) {
      let er = exp(r_log[j + 1u] - r_max);
      let ea = exp(a_log[j + 1u] - a_max);
      pr[j] = er;
      pa[j] = ea;
      r_den += er;
      a_den += ea;
    }

    let inv_r = 1.0 / r_den;
    let inv_a = 1.0 / a_den;
    var rgb_base = ns[0].rgb;
    var opacity = ns[0].a;
    for (var j: u32 = 0u; j < 8u; j += 1u) {
      rgb_base += (pr[j] * inv_r) * (ns[j + 1u].rgb - ns[0].rgb);
      opacity += (pa[j] * inv_a) * (ns[j + 1u].a - ns[0].a);
    }

    let c_mean = c_sum_mean * 0.125;
    var d_vec = vec3<f32>(0.0);
    for (var j: u32 = 0u; j < 8u; j += 1u) {
      d_vec += (coeff[j] - c_mean) * vf[j];
    }
    d_vec *= scale_v;

    // Gamut-clamped ray (_ray in scaler.py)
    let st_r = max(select(rgb_base.r, 1.0 - rgb_base.r, d_vec.r >= 0.0), 0.0);
    let st_g = max(select(rgb_base.g, 1.0 - rgb_base.g, d_vec.g >= 0.0), 0.0);
    let st_b = max(select(rgb_base.b, 1.0 - rgb_base.b, d_vec.b >= 0.0), 0.0);
    var ray_s = min(cap_ray(abs(d_vec.r), st_r), min(cap_ray(abs(d_vec.g), st_g), cap_ray(abs(d_vec.b), st_b)));
    if (use_bounds) {
      let y_span = y_max - y_min;
      let by = luma_rgb(rgb_base);
      let dy = luma_rgb(d_vec);
      if (m0 >= 0.0) {
        ray_s = min(ray_s, cap_ray(-dy, max(by - y_min + m0 * y_span, 0.0)));
      }
      if (m1 >= 0.0) {
        ray_s = min(ray_s, cap_ray(dy, max(y_max - by + m1 * y_span, 0.0)));
      }
    }
    let out_rgb = clamp(rgb_base + d_vec * ray_s, vec3<f32>(0.0), vec3<f32>(1.0));

    var out_a = clamp(opacity, 0.0, 1.0);
    if (is_const_alpha) {
      out_a = src_a;
    } else if (ak == 5u) {
      let thr = 128.0 / 255.0;
      out_a = select(min(opacity, 127.0 / 255.0), max(opacity, thr), src_a >= thr);
    }

    let ox = i32(gid.x * 4u + (ph & 3u));
    let oy = i32(gid.y * 4u + (ph >> 2u));
    textureStore(dst_tex, vec2<i32>(ox, oy), vec4<f32>(out_rgb, out_a));
  }
}
)WGSL";


// 14. GameCube Dual-IA8 TLUT joint pack: (src_rg=(R,R,R,G), src_ba=(B,B,B,A)) -> joint_1x=(R,G,B,A)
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

// 15. GameCube Dual-IA8 TLUT joint unpack: joint_4x=(R,G,B,A) -> dst_rg=(R,R,R,G), dst_ba=(B,B,B,A)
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

}  // namespace aurora::gfx::scout_v21
