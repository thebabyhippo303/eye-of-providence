// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Style pass (2026-10-31: the looks must cost less at 5x): the ink outlines, the ki lights and the speed lines are
// applied through the blend instead of a copy of the whole EFB and a full-screen composite: ink darkens (DstColor x Zero)
// inside the fighters' screen bounds (found by cs_bounds over the mask), lights add dst x L (DstColor x One) inside their own
// rectangles, lines darken over the viewport for the frames of an event. Only the impact flash and the world effects, which
// need the pixel's colour, still go through the composite. The mask (fighters r, energy g, smoke b, water a) comes from the
// anime mask replay as before.
constexpr const char* kStyleWgsl = R"(
@group(0) @binding(2) var style_mask2: texture_2d<f32>;
@group(0) @binding(3) var<storage, read> fighter_bounds: array<u32, 4>;
@group(0) @binding(4) var light_lin: sampler;
@group(0) @binding(5) var light_buf: texture_2d<f32>;
struct SO { @builtin(position) pos: vec4f, @location(0) @interpolate(flat) li: u32 };
// The fighters' bounds, in mask pixels: xmin = W - b0, ymin = H - b1, xmax = b2, ymax = b3 (zero when nothing was seen).
fn bounds_rect(margin: f32) -> vec4f {
  let dims = vec2f(textureDimensions(style_mask2));
  let b = vec4f(f32(fighter_bounds[0]), f32(fighter_bounds[1]), f32(fighter_bounds[2]), f32(fighter_bounds[3]));
  if (b.z <= 0.0 && b.w <= 0.0) { return vec4f(0.0, 0.0, 0.0, 0.0); }
  let x0 = max(dims.x - b.x - margin, u.vp.x); let y0 = max(dims.y - b.y - margin, u.vp.y);
  let x1 = min(b.z + margin, u.vp.x + u.vp.z); let y1 = min(b.w + margin, u.vp.y + u.vp.w);
  return vec4f(x0, y0, max(x1, x0), max(y1, y0));
}
fn quad_ndc(r: vec4f, vi: u32) -> vec4f {
  let dims = vec2f(textureDimensions(style_mask2));
  let c = vec2f(f32(vi & 1u), f32(vi >> 1u));
  let px = vec2f(mix(r.x, r.z, c.x), mix(r.y, r.w, c.y));
  return vec4f(px.x / dims.x * 2.0 - 1.0, 1.0 - px.y / dims.y * 2.0, 0.0, 1.0);
}
@vertex fn vs_ink(@builtin(vertex_index) vi: u32) -> SO {
  let width = max(u.style.x * u.vp.z / 640.0, 0.75);
  var o: SO; o.pos = quad_ndc(bounds_rect(width * 2.0 + 8.0), vi); o.li = 0u; return o;
}
@vertex fn vs_view(@builtin(vertex_index) vi: u32) -> SO {
  var o: SO; o.pos = quad_ndc(vec4f(u.vp.x, u.vp.y, u.vp.x + u.vp.z, u.vp.y + u.vp.w), vi); o.li = 0u; return o;
}
// The light apply covers the union of the lights' rectangles, not the viewport (the light buffer is empty elsewhere).
@vertex fn vs_light_union(@builtin(vertex_index) vi: u32) -> SO {
  let nl = u32(u.fx[5].x);
  var lo = vec2f(2.0); var hi = vec2f(-2.0);
  for (var i = 0u; i < nl; i++) { let r = u.lights[i].rect; lo = min(lo, min(r.xy, r.zw)); hi = max(hi, max(r.xy, r.zw)); }
  let c = vec2f(f32(vi & 1u), f32(vi >> 1u));
  var o: SO; o.pos = vec4f(mix(lo.x, hi.x, c.x), mix(lo.y, hi.y, c.y), 0.0, 1.0); o.li = 0u; return o;
}
@vertex fn vs_light2(@builtin(vertex_index) vi: u32, @builtin(instance_index) ii: u32) -> SO {
  let r = u.lights[ii].rect;
  let c = vec2f(f32(vi & 1u), f32(vi >> 1u));
  var o: SO; o.pos = vec4f(mix(r.x, r.z, c.x), mix(r.y, r.w, c.y), 0.0, 1.0); o.li = ii; return o;
}
// The ink of style_finish (the composite), as a darkening factor: contour where the fighter coverage changes, crease where
// the depth steps inside a fighter; energy sprites and dust protect the pixel, water too.
@fragment fn fs_ink(in: SO) -> @location(0) vec4f {
  let pos = in.pos.xy;
  let dims = vec2i(textureDimensions(style_mask2));
  let ip = clamp(vec2i(pos), vec2i(0), dims - 1);
  let m4 = textureLoad(style_mask2, ip, 0);
  let d = textureLoad(depth_tex, ip, 0);
  let far = is_far(d);
  let center = view_pos(pos, d);
  let width = max(u.style.x * u.vp.z / 640.0, 0.75);
  let offsets = array<vec2f, 4>(vec2f(-width, 0.0), vec2f(width, 0.0), vec2f(0.0, -width), vec2f(0.0, width));
  var edge = 0.0;
  for (var i = 0u; i < 4u; i++) {
    let q = clamp(vec2i(pos + offsets[i]), vec2i(0), dims - 1);
    let nd = textureLoad(depth_tex, q, 0);
    let pt = view_pos(vec2f(q) + 0.5, nd);
    let other = textureLoad(style_mask2, q, 0).r;
    let dz = abs(pt.z - center.z);
    let threshold = max(0.035, abs(center.z) * u.style.w);
    let outside = other > m4.r && (is_far(nd) == false) && (far || pt.z > center.z - threshold);
    let inside = m4.r > other;
    let contour = select(0.0, abs(other - m4.r), inside || outside);
    let crease = min(m4.r, other) * smoothstep(threshold, threshold * 2.5, dz);
    edge = max(edge, max(contour, crease * 0.48));
  }
  // Energy sprites and dust protect the pixel from ink only where their core saturates it (coverage x brightness near 1),
  // never over the halo: a beam or blast passing a fighter used to wipe the whole outline (v5zn r11).
  let protection = (1.0 - smoothstep(0.82, 0.98, m4.g * 1.15 + m4.b * 0.5)) * (1.0 - 0.85 * smoothstep(0.02, 0.15, m4.a));
  let ink = smoothstep(0.13, 0.65, edge) * u.style.y * protection;
  return vec4f(vec3f(1.0 - ink * 0.92), 1.0);
}
// One ki light over its rectangle, through DstColor x One: the composite's base x bounded energy x gain, the energy and
// dust masks keeping sprites and matte dust unlit, the sky untouched.
@fragment fn fs_light2(in: SO) -> @location(0) vec4f {
  let dims = vec2i(textureDimensions(style_mask2));
  let ip = clamp(vec2i(in.pos.xy), vec2i(0), dims - 1);
  let d = textureLoad(depth_tex, ip, 0);
  let p = view_pos(in.pos.xy, d);
  let n0 = cross(dpdx(p), dpdy(p));  // derivatives before any branch (uniform control flow)
  let sky = select(1.0, 0.0, is_far(d));
  let l = u.lights[in.li];
  let v = l.cr.xyz - p;
  let d2 = dot(v, v);
  let fall = clamp(1.0 - d2 / max(l.cr.w * l.cr.w, 1e-6), 0.0, 1.0);
  let n2 = dot(n0, n0);
  var n = select(-normalize(p), n0 * inverseSqrt(max(n2, 1e-30)), n2 > 1e-14 * dot(p, p) * dot(p, p));
  n = select(n, -n, dot(n, p) > 0.0);
  let diffuse = 0.12 + 0.88 * max(dot(n, v * inverseSqrt(max(d2, 1e-8))), 0.0);
  let e = l.color.w * fall * fall * diffuse;
  let m4 = textureLoad(style_mask2, ip, 0);
  let receiver = 1.0 - smoothstep(0.3, 0.9, max(m4.g * 1.25, m4.b * 0.8));  // sprites and matte dust take no light, their soft halo still does
  return vec4f(l.color.rgb * (e / (1.0 + e)) * u.style.z * 0.5 * receiver * sky, 0.0);
}
// Ki lights into a 1/u.misc.y-resolution buffer (One x One: the lights' energies sum), then one apply over the viewport
// bounded once (energy / (1 + peak), the composite's rule) through DstColor x One. Bounded cost whatever the number and
// size of the lights (explosions near the camera used to be several full-resolution quads each).
@fragment fn fs_light_lo(in: SO) -> @location(0) vec4f {
  let fp = in.pos.xy * u.misc.y;
  let dims = vec2i(textureDimensions(style_mask2));
  let ip = clamp(vec2i(fp), vec2i(0), dims - 1);
  let d = textureLoad(depth_tex, ip, 0);
  let p = view_pos(fp, d);
  let n0 = cross(dpdx(p), dpdy(p));  // derivatives before any branch (uniform control flow)
  let sky = select(1.0, 0.0, is_far(d));
  let l = u.lights[in.li];
  let v = l.cr.xyz - p;
  let d2 = dot(v, v);
  let fall = clamp(1.0 - d2 / max(l.cr.w * l.cr.w, 1e-6), 0.0, 1.0);
  let n2 = dot(n0, n0);
  var n = select(-normalize(p), n0 * inverseSqrt(max(n2, 1e-30)), n2 > 1e-14 * dot(p, p) * dot(p, p));
  n = select(n, -n, dot(n, p) > 0.0);
  let diffuse = 0.12 + 0.88 * max(dot(n, v * inverseSqrt(max(d2, 1e-8))), 0.0);
  let e = l.color.w * fall * fall * diffuse;
  let m4 = textureLoad(style_mask2, ip, 0);
  let receiver = 1.0 - smoothstep(0.3, 0.9, max(m4.g * 1.25, m4.b * 0.8));
  return vec4f(l.color.rgb * e * receiver * sky, 0.0);
}
@fragment fn fs_light_apply(in: SO) -> @location(0) vec4f {
  let dims = vec2f(textureDimensions(style_mask2));
  let lsum = textureSampleLevel(light_buf, light_lin, in.pos.xy / dims, 0.0).rgb;
  let peak = max(lsum.r, max(lsum.g, lsum.b));
  return vec4f(lsum / (1.0 + peak) * u.style.z * 0.5, 0.0);
}
// Speed lines of anime_accent, as a darkening factor over the viewport while the event lasts.
@fragment fn fs_lines(in: SO) -> @location(0) vec4f {
  let pos = in.pos.xy;
  let dims = vec2i(textureDimensions(style_mask2));
  let m4 = textureLoad(style_mask2, clamp(vec2i(pos), vec2i(0), dims - 1), 0);
  let center = u.vp.xy + u.event.xy * u.vp.zw;
  let delta = (pos - center) / max(u.vp.w, 1.0); let radius = length(delta);
  let angle = atan2(delta.y, delta.x) / 6.2831853 + 0.5;
  let cell = floor(angle * 96.0); let pick = step(0.63, c_hash2(vec2f(cell, 17.0)));
  let line = 1.0 - smoothstep(0.012, 0.065, abs(fract(angle * 96.0 + 0.5) - 0.5));
  let length_gate = smoothstep(0.12, 0.3, radius) * (1.0 - smoothstep(0.6, 1.25, radius));
  let stroke = line * pick * length_gate * u.event.z * (1.0 - 0.85 * max(m4.r, m4.g));
  return vec4f(vec3f(1.0 - stroke * 0.72), 1.0);
}
fn c_hash2(p: vec2f) -> f32 { return fract(sin(dot(p, vec2f(127.1, 311.7))) * 43758.5453); }
)";
// The fighters' screen bounds from the mask (red = fighter coverage), every 4th texel, into four atomic maxima.
constexpr const char* kBoundsWgsl = R"(
@group(0) @binding(0) var mask_in: texture_2d<f32>;
@group(0) @binding(1) var<storage, read_write> bounds: array<atomic<u32>, 4>;
@compute @workgroup_size(8, 8) fn cs_bounds(@builtin(global_invocation_id) gid: vec3u) {
  let dims = textureDimensions(mask_in);
  let px = gid.xy * 4u;
  if (px.x >= dims.x || px.y >= dims.y) { return; }
  if (textureLoad(mask_in, vec2i(px), 0).r <= 0.03) { return; }
  atomicMax(&bounds[0], dims.x - px.x);
  atomicMax(&bounds[1], dims.y - px.y);
  atomicMax(&bounds[2], px.x + 4u);
  atomicMax(&bounds[3], px.y + 4u);
}
)";
