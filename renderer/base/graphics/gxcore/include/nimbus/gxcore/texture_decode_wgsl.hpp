// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// The texture tile and palette decoder used by both GX front ends.
namespace nimbus::gxcore {
inline constexpr char kTextureDecodeWgsl[] = R"(
struct Params { table: u32, count: u32, total: u32, pad: u32 }
@group(0) @binding(0) var<uniform> P: Params;
// The job of this texel (table: 12 words per job: first texel ordinal, texel byte address, TLUT byte address,
// format, width, height, TLUT format, TLUT entries, scratch byte offset, row bytes, 0, 0).
var<private> E_tlut: u32;
var<private> E_tfmt: u32;
var<private> E_tn: u32;
@group(0) @binding(1) var<storage, read> S: array<u32>;
@group(0) @binding(2) var<storage, read_write> D: array<u32>;

fn b8(a: u32) -> u32 { return (S[a >> 2u] >> ((a & 3u) * 8u)) & 0xFFu; }
fn be16(a: u32) -> u32 { return (b8(a) << 8u) | b8(a + 1u); }
fn rgba(r: u32, g: u32, b: u32, a: u32) -> u32 { return r | (g << 8u) | (b << 16u) | (a << 24u); }
fn x3(n: u32) -> u32 { return (n << 5u) | (n << 2u) | (n >> 1u); }
fn x4(n: u32) -> u32 { return (n << 4u) | n; }
fn x5(n: u32) -> u32 { return (n << 3u) | (n >> 2u); }
fn x6(n: u32) -> u32 { return (n << 2u) | (n >> 4u); }
fn rgb565(v: u32) -> u32 { return rgba(x5((v >> 11u) & 31u), x6((v >> 5u) & 63u), x5(v & 31u), 255u); }
fn texel16(f: u32, v: u32) -> u32 {
  if (f == 3u) { return rgba(v & 255u, v & 255u, v & 255u, v >> 8u); }
  if (f == 4u) { return rgb565(v); }
  if (f == 5u) {
    if ((v & 0x8000u) != 0u) { return rgba(x5((v >> 10u) & 31u), x5((v >> 5u) & 31u), x5(v & 31u), 255u); }
    return rgba(x4((v >> 8u) & 15u), x4((v >> 4u) & 15u), x4(v & 15u), x3((v >> 12u) & 7u));
  }
  return 0u;
}
fn tlut_px(i: u32) -> u32 {
  if (i >= E_tn) { return 0u; }
  var f = 5u;
  if (E_tfmt == 0u) { f = 3u; } else if (E_tfmt == 1u) { f = 4u; }
  return texel16(f, be16(E_tlut + i * 2u));
}
fn blend38(a: u32, b: u32) -> u32 {
  return rgba((3u * (a & 255u) + 5u * (b & 255u)) >> 3u, (3u * ((a >> 8u) & 255u) + 5u * ((b >> 8u) & 255u)) >> 3u,
              (3u * ((a >> 16u) & 255u) + 5u * ((b >> 16u) & 255u)) >> 3u, 255u);
}
fn blend_half(a: u32, b: u32) -> u32 {
  return rgba(((a & 255u) + (b & 255u)) >> 1u, (((a >> 8u) & 255u) + ((b >> 8u) & 255u)) >> 1u,
              (((a >> 16u) & 255u) + ((b >> 16u) & 255u)) >> 1u, 255u);
}

@compute @workgroup_size(64)
fn main(@builtin(global_invocation_id) gid: vec3u, @builtin(num_workgroups) nwg: vec3u) {
  let g0 = gid.y * nwg.x * 64u + gid.x;
  if (g0 >= P.total) { return; }
  var lo = 0u;
  var hi = P.count;
  while (hi - lo > 1u) {
    let mid = (lo + hi) / 2u;
    if (S[P.table + mid * 12u] <= g0) { lo = mid; } else { hi = mid; }
  }
  let J = P.table + lo * 12u;
  let src = S[J + 1u];
  E_tlut = S[J + 2u];
  let f = S[J + 3u];
  let w = S[J + 4u];
  E_tfmt = S[J + 6u];
  E_tn = S[J + 7u];
  let dst = S[J + 8u];
  let row = S[J + 9u];
  let l = g0 - S[J];
  let x = l % w;
  let y = l / w;
  var px = 0u;
  if (f == 6u) {  // RGBA8: 4x4 tiles of 64 bytes, AR rows then GB rows
    let tile = src + ((y / 4u) * ((w + 3u) / 4u) + x / 4u) * 64u;
    let at = (y % 4u) * 8u + (x % 4u) * 2u;
    px = rgba(b8(tile + at + 1u), b8(tile + 32u + at), b8(tile + 33u + at), b8(tile + at));
  } else if (f == 14u) {  // CMPR: 8x8 macro tiles of four 4x4 blocks
    let blk = src + ((y / 8u) * ((w + 7u) / 8u) + x / 8u) * 32u + (((y % 8u) / 4u) * 2u + (x % 8u) / 4u) * 8u;
    let c1 = be16(blk);
    let c2 = be16(blk + 2u);
    let t0 = rgb565(c1);
    let t1 = rgb565(c2);
    let sel = (b8(blk + 4u + (y % 4u)) >> (6u - 2u * (x % 4u))) & 3u;
    if (sel == 0u) { px = t0; }
    else if (sel == 1u) { px = t1; }
    else if (c1 > c2) {
      if (sel == 2u) { px = blend38(t1, t0); } else { px = blend38(t0, t1); }
    } else {
      px = blend_half(t0, t1);
      if (sel == 3u) { px = px & 0x00FFFFFFu; }
    }
  } else {
    var tw = 4u;
    var th = 4u;
    if (f == 0u || f == 8u) { tw = 8u; th = 8u; }
    else if (f == 1u || f == 2u || f == 9u) { tw = 8u; }
    let tile = src + ((y / th) * ((w + tw - 1u) / tw) + x / tw) * 32u;
    let lx = x % tw;
    let ly = y % th;
    switch f {
      case 0u, 8u: {
        let b = b8(tile + ly * 4u + lx / 2u);
        var n = b >> 4u;
        if ((lx & 1u) != 0u) { n = b & 15u; }
        if (f == 0u) { let i = x4(n); px = rgba(i, i, i, i); } else { px = tlut_px(n); }
      }
      case 1u: { let i = b8(tile + ly * 8u + lx); px = rgba(i, i, i, i); }
      case 2u: { let b = b8(tile + ly * 8u + lx); let i = x4(b & 15u); px = rgba(i, i, i, x4(b >> 4u)); }
      case 3u, 4u, 5u: { px = texel16(f, be16(tile + (ly * 4u + lx) * 2u)); }
      case 9u: { px = tlut_px(b8(tile + ly * 8u + lx)); }
      case 10u: { px = tlut_px(be16(tile + (ly * 4u + lx) * 2u) & 0x3FFFu); }
      default: {}
    }
  }
  D[dst / 4u + y * (row / 4u) + x] = px;
}
)";
}  // namespace nimbus::gxcore
