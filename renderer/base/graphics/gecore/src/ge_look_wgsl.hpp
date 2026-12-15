// Copyright (c) 2026 The Nimbus Project. All rights reserved.
#pragma once
// LOOK (2.0, lane LOOK): shaders of the per-game post look (ge_look.hpp). Own code; techniques: soft-knee threshold, dual-filter blur,
// contrast-adaptive sharpening, screen-style bloom addition, interleaved-gradient-noise dither (all written here, no third-party source).
namespace nimbus::gecore {
inline constexpr const char* kGeLookWgsl = R"WGSL(
struct LookU {
  rect: vec4f,    // xy: the shown 480x272 region as a fraction of the scene target; zw: unused
  p0: vec4f,      // bloom strength, threshold, knee, sharpen
  p1: vec4f,      // saturation, contrast, split tone, light AA
  p2: vec4f,      // speed blur amount (0..1), inner radius, outer radius, dither (1/255 units)
  inset: vec4f,   // region-space uv rect excluded from the speed blur (rear-view mirror); zero = none
  p3: vec4f,      // xy: prefilter tap offset in scene uv; z: vanishing point y; w: unused
};
@group(0) @binding(0) var<uniform> L: LookU;
@group(0) @binding(1) var src: texture_2d<f32>;
@group(0) @binding(2) var src2: texture_2d<f32>;
@group(0) @binding(3) var lin: sampler;
struct VO { @builtin(position) pos: vec4f, @location(0) uv: vec2f };
@vertex fn vs_full(@builtin(vertex_index) k: u32) -> VO {
  let p = vec2f(f32((k << 1u) & 2u), f32(k & 2u));
  var o: VO; o.pos = vec4f(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0); o.uv = p; return o;
}

override LOOK_EXACT:bool=false;override LOOK_BLOOM:bool=false;override LOOK_SPEED:bool=false;
fn row_bloom_active()->bool{if(LOOK_EXACT){return LOOK_BLOOM;}return L.p0.x>0.0;}
fn row_speed_active(m:f32)->bool{if(LOOK_EXACT&&!LOOK_SPEED){return false;}return m>0.004;}

fn luma(c: vec3f) -> f32 { return dot(c, vec3f(0.2126, 0.7152, 0.0722)); }
// bloom prefilter: the scene's shown region -> the chain's base level, bright part only, approximately linear light (c*c)
@fragment fn fs_pre(i: VO) -> @location(0) vec4f {
  let uv = i.uv * L.rect.xy; let d = L.p3.xy;
  var acc = vec3f(0.0);
  for (var k = 0; k < 4; k++) {
    let o = vec2f(select(-d.x, d.x, (k & 1) == 1), select(-d.y, d.y, (k & 2) == 2));
    let c = textureSampleLevel(src, lin, uv + o, 0.0).rgb; let l = c * c;
    let br = max(l.r, max(l.g, l.b)); let thr = L.p0.y; let knee = L.p0.z;
    var rq = clamp(br - thr + knee, 0.0, 2.0 * knee); rq = rq * rq / (4.0 * knee + 1e-5);
    let w = max(rq, br - thr) / max(br, 1e-4);
    acc += l * w / (1.0 + br);   // one hot pixel cannot flicker the whole halo
  }
  return vec4f(acc * 0.5, 1.0);
}
@fragment fn fs_down(i: VO) -> @location(0) vec4f {
  let t = 1.0 / vec2f(textureDimensions(src)); let uv = i.uv;
  var c = textureSampleLevel(src, lin, uv, 0.0).rgb * 4.0;
  c += textureSampleLevel(src, lin, uv + vec2f(-t.x, -t.y), 0.0).rgb; c += textureSampleLevel(src, lin, uv + vec2f(t.x, -t.y), 0.0).rgb;
  c += textureSampleLevel(src, lin, uv + vec2f(-t.x, t.y), 0.0).rgb; c += textureSampleLevel(src, lin, uv + vec2f(t.x, t.y), 0.0).rgb;
  return vec4f(c / 8.0, 1.0);
}
@fragment fn fs_up(i: VO) -> @location(0) vec4f {
  let t = 1.0 / vec2f(textureDimensions(src)); let uv = i.uv;
  var c = textureSampleLevel(src, lin, uv + vec2f(-2.0 * t.x, 0.0), 0.0).rgb + textureSampleLevel(src, lin, uv + vec2f(2.0 * t.x, 0.0), 0.0).rgb
        + textureSampleLevel(src, lin, uv + vec2f(0.0, -2.0 * t.y), 0.0).rgb + textureSampleLevel(src, lin, uv + vec2f(0.0, 2.0 * t.y), 0.0).rgb;
  c += 2.0 * (textureSampleLevel(src, lin, uv + vec2f(-t.x, -t.y), 0.0).rgb + textureSampleLevel(src, lin, uv + vec2f(t.x, -t.y), 0.0).rgb
            + textureSampleLevel(src, lin, uv + vec2f(-t.x, t.y), 0.0).rgb + textureSampleLevel(src, lin, uv + vec2f(t.x, t.y), 0.0).rgb);
  return vec4f(c / 12.0 + textureSampleLevel(src2, lin, uv, 0.0).rgb, 1.0);
}
fn ign(p: vec2f) -> f32 { return fract(52.9829189 * fract(dot(p, vec2f(0.06711056, 0.00583715)))); }
// the post draw: the look picture has the scene target's size and pixel grid, so pixel (x, y) reads the target's pixel (x, y) exactly
@fragment fn fs_post(i: VO) -> @location(0) vec4f {
  let ip = vec2i(i.pos.xy); let lim = vec2i(textureDimensions(src)) - vec2i(1);
  var c = textureLoad(src, ip, 0).rgb;
  let ruv = i.uv / L.rect.xy;   // uv of the shown region (0..1); outside it the picture is cropped away at the present
  if (ruv.x > 1.0 || ruv.y > 1.0) { return vec4f(c, 1.0); }
  let n = textureLoad(src, clamp(ip + vec2i(0, -1), vec2i(0), lim), 0).rgb; let s = textureLoad(src, clamp(ip + vec2i(0, 1), vec2i(0), lim), 0).rgb;
  let w = textureLoad(src, clamp(ip + vec2i(-1, 0), vec2i(0), lim), 0).rgb; let e = textureLoad(src, clamp(ip + vec2i(1, 0), vec2i(0), lim), 0).rgb;
  let lc = luma(c); let lmin = min(lc, min(min(luma(n), luma(s)), min(luma(w), luma(e)))); let lmax = max(lc, max(max(luma(n), luma(s)), max(luma(w), luma(e))));
  let kaa = clamp((lmax - lmin - 0.12) / 0.25, 0.0, 1.0) * L.p1.w;
  let mn = min(c, min(min(n, s), min(w, e))); let mx = max(c, max(max(n, s), max(w, e)));
  let amp = sqrt(clamp(min(mn, vec3f(1.0) - mx) / max(mx, vec3f(1e-4)), vec3f(0.0), vec3f(1.0)));
  let wt = -amp * (L.p0.w * 0.2) * (1.0 - kaa);
  c = (c + (n + s + w + e) * wt) / (1.0 + 4.0 * wt);
  c = mix(c, (n + s + w + e) * 0.25, kaa);
  // speed: zoom blur toward the vanishing point, outer edge only, never inside the inset (rear-view mirror)
  let d = ruv - vec2f(0.5, L.p3.z); let r = length(d * vec2f(1.0, 0.5625) * 2.0);
  var m = smoothstep(L.p2.y, L.p2.z, r) * L.p2.x;
  if (all(ruv >= L.inset.xy) && all(ruv <= L.inset.zw)) { m = 0.0; }
  if (row_speed_active(m)) {
    var b = vec3f(0.0); let stepv = -d * L.rect.xy * (0.10 * m / 7.0);
    for (var k = 1; k <= 7; k++) { b += textureSampleLevel(src, lin, i.uv + stepv * f32(k), 0.0).rgb; }
    c = mix(c, (c + b) / 8.0, min(1.0, m * 1.6));
  }
  if (row_bloom_active()) {   // screen-style add: identity without bloom, white stays white, never clips
    let b = vec3f(1.0) - exp(-textureSampleLevel(src2, lin, ruv, 0.0).rgb * L.p0.x);
    let l = c * c; c = sqrt(l + b - l * b);
  }
  let y = luma(c); let sat = max(c.r, max(c.g, c.b)) - min(c.r, min(c.g, c.b));
  c = vec3f(y) + (c - vec3f(y)) * (1.0 + (L.p1.x - 1.0) * (1.0 - sat));
  c = clamp(c, vec3f(0.0), vec3f(1.0));
  c = c + L.p1.y * 2.0 * (c - c * c) * (2.0 * c - vec3f(1.0));
  c += L.p1.z * (vec3f(-0.010, 0.002, 0.020) * (1.0 - smoothstep(0.0, 0.5, y)) + vec3f(0.020, 0.008, -0.012) * smoothstep(0.5, 1.0, y));
  c += vec3f((ign(i.pos.xy) - 0.5) * L.p2.w / 255.0);
  return vec4f(clamp(c, vec3f(0.0), vec3f(1.0)), 1.0);
}
)WGSL";
}  // namespace nimbus::gecore
