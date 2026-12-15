// SPDX-License-Identifier: GPL-3.0-only
// Eye of Providence, GameCube: the EFB copies on a context's own device (eop_gc_copy.hpp says what is made and in
// which order). The copy filter is gxcore's module as it is. The conversions work on the EFB's 8-bit values in
// integers, as the hardware does: intensity is BT.601 Y with the hardware's constants ((66 R + 129 G + 25 B + 4224)
// >> 8, gxcore's copy filter's), and a format of fewer bits keeps a channel's top bits, which a draw then reads
// expanded by bit replication, as the texture decoder expands them. Depth: the 24-bit z, rounded to nearest.
#include "eop_gc_copy.hpp"
#include <nimbus/gxcore/pixel_ops.hpp>
#include "eop_gc_z16.hpp"
#include <type_traits>

#include <nimbus/yuyv_encode.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <utility>

namespace eop::gx_copy {
namespace {

// GX texture formats (GXTexFmt): 0x10 marks a depth copy, 0x20 a channel copy; 0xF is the display copy.
enum : std::uint32_t {
  I4 = 0x0, I8 = 0x1, IA4 = 0x2, IA8 = 0x3, RGB565 = 0x4, RGB5A3 = 0x5, RGBA8 = 0x6,
  R4 = 0x20, RA4 = 0x22, RA8 = 0x23, YUVA8 = 0x26, A8 = 0x27, R8 = 0x28, G8 = 0x29, B8 = 0x2A, RG8 = 0x2B, GB8 = 0x2C,
  Z8 = 0x11, Z16 = 0x13, Z24X8 = 0x16, Z4 = 0x30, Z8M = 0x39, Z8L = 0x3A, Z16L = 0x3C,
  kDisplay = 0xF,
};

// What each converted colour format's output channels take from the EFB texel c (rgba 0..1): the texel as a draw
// reading the copy sees it (an intensity in all four channels, as the decoder gives I8).
struct ColorConversion { std::uint32_t format; const char* body; };
constexpr ColorConversion kColorConversions[] = {
    {I4, "let i = top(luma(c), 4u);\n  return vec4f(i, i, i, i);"},
    {I8, "let i = f32(luma(c)) / 255.0;\n  return vec4f(i, i, i, i);"},
    {IA4, "let i = top(luma(c), 4u);\n  return vec4f(i, i, i, top(k8(c.a), 4u));"},
    {IA8, "let i = f32(luma(c)) / 255.0;\n  return vec4f(i, i, i, c.a);"},
    {RGB565, "return vec4f(top(k8(c.r), 5u), top(k8(c.g), 6u), top(k8(c.b), 5u), 1.0);"},
    // (RGB5A3: opaque RGB555 when the 3-bit alpha would be 7, else RGB444 and a 3-bit alpha: the format's own rule)
    {RGB5A3, "let a = k8(c.a);\n  if (a >> 5u == 7u) { return vec4f(top(k8(c.r), 5u), top(k8(c.g), 5u), top(k8(c.b), 5u), 1.0); }\n"
             "  return vec4f(top(k8(c.r), 4u), top(k8(c.g), 4u), top(k8(c.b), 4u), top(a, 3u));"},
    {R4, "let r = top(k8(c.r), 4u);\n  return vec4f(r, r, r, r);"},
    {RA4, "let r = top(k8(c.r), 4u);\n  return vec4f(r, r, r, top(k8(c.a), 4u));"},
    {RA8, "return vec4f(c.r, c.r, c.r, c.a);"},
    {A8, "return vec4f(c.a, c.a, c.a, c.a);"},
    {R8, "return vec4f(c.r, c.r, c.r, c.r);"},
    {G8, "return vec4f(c.g, c.g, c.g, c.g);"},
    {B8, "return vec4f(c.b, c.b, c.b, c.b);"},
    {RG8, "return vec4f(c.r, c.r, c.r, c.g);"},
    {GB8, "return vec4f(c.g, c.g, c.g, c.b);"},
};

// What each depth format's output channels take from the 24-bit depth z: its high, middle or low byte, its top nibble
// (0..15 as 0..1), or 1.
enum Part { High, Mid, Low, Nibble, One };
struct DepthConversion { std::uint32_t format; Part rgba[4]; };
constexpr DepthConversion kDepthConversions[] = {
    {Z16, {High, High, High, Mid}}, {Z4, {Nibble, Nibble, Nibble, Nibble}}, {Z8, {High, High, High, High}},
    {Z8M, {Mid, Mid, Mid, Mid}},    {Z8L, {Low, Low, Low, Low}},            {Z16L, {Mid, Mid, Mid, Low}},
    {Z24X8, {High, Mid, Low, One}},
};

const ColorConversion* color_conversion(std::uint32_t f) {
  for (const auto& c : kColorConversions)
    if (c.format == f) return &c;
  return nullptr;
}
const DepthConversion* depth_conversion(std::uint32_t f) {
  for (const auto& d : kDepthConversions)
    if (d.format == f) return &d;
  return nullptr;
}
// The formats a texture copy writes: the converted ones, and RGBA8. (A YUVA8 copy reaches the backend as RGBA8 with
// intensity, as GX_SetTexCopyDst sets it, and the copy filter makes it Y, U, V, A; 0x26 itself is taken as RGBA8.)
bool copy_format(std::uint32_t f) { return color_conversion(f) || depth_conversion(f) || f == RGBA8 || f == YUVA8; }

// One triangle over the target: positions (-1, 1), (-1, -3), (3, 1) with uv (0, 0), (0, 2), (2, 0), which the uniform
// maps onto the copied rectangle of the source. clamp_y: the texcoords between which a scaled copy samples lines (the
// centres of the rectangle's first and last lines when the copy clamps there, else the source's own edges). half: a
// depth copy at half scale (the 2x2 box around uv).
constexpr const char* kVertex = R"(
struct UvTransform { offset: vec2f, scale: vec2f, clamp_y: vec2f, alpha_one: f32, half: f32 };
struct VsOut { @builtin(position) pos: vec4f, @location(0) uv: vec2f };
@vertex fn vs_main(@builtin(vertex_index) vi: u32) -> VsOut {
  let k = vec2f(f32(vi >> 1u) * 2.0, f32(vi & 1u) * 2.0);
  var o: VsOut;
  o.pos = vec4f(k.x * 2.0 - 1.0, 1.0 - k.y * 2.0, 0.0, 1.0);
  o.uv = k * uv_xf.scale + uv_xf.offset;
  return o;
}
)";
constexpr const char* kColorSource = R"(
@group(0) @binding(0) var src_samp: sampler;
@group(0) @binding(1) var src: texture_2d<f32>;
@group(0) @binding(2) var<uniform> uv_xf: UvTransform;
fn k8(v: f32) -> u32 { return u32(round(clamp(v, 0.0, 1.0) * 255.0)); }   // the EFB's 8-bit value
fn luma(c: vec4f) -> u32 { return (66u * k8(c.r) + 129u * k8(c.g) + 25u * k8(c.b) + 4224u) >> 8u; }   // BT.601 Y
// v's top n bits, expanded back to 8 by bit replication
fn top(v: u32, n: u32) -> f32 {
  let t = v >> (8u - n);
  if (n == 3u) { return f32((t << 5u) | (t << 2u) | (t >> 1u)) / 255.0; }
  return f32((t << (8u - n)) | (t >> (2u * n - 8u))) / 255.0;
}
)";
// The depth buffer holds reversed Z (1 - z); z as the console's 24 bits, rounded to nearest. A texel's own z, or at half
// scale the mean of the 2x2 box (uv is its centre, the four texels' shared corner), as the colour's half scale is
// (sampled there, a point sample would take either neighbour by the float's rounding).
constexpr const char* kDepthSource = R"(
@group(0) @binding(0) var src: texture_depth_2d;
@group(0) @binding(1) var<uniform> uv_xf: UvTransform;
fn gx_z24(uv: vec2f) -> u32 {
  let size = vec2i(textureDimensions(src));
  var d = 0.0;
  if (uv_xf.half > 0.5) {
    let corner = vec2i(round(uv * vec2f(size)));
    for (var j = -1; j < 1; j++) {
      for (var i = -1; i < 1; i++) { d += textureLoad(src, clamp(corner + vec2i(i, j), vec2i(0), size - vec2i(1)), 0); }
    }
    d *= 0.25;
  } else {
    d = textureLoad(src, clamp(vec2i(floor(uv * vec2f(size))), vec2i(0), size - vec2i(1)), 0);
  }
  return min(u32(clamp(1.0 - d, 0.0, 1.0) * 16777216.0), 0xffffffu);   // (as gxcore reads a depth: exact for the clear's 1 - z / 2^24)
}
)";

// v1's display copy, kept for the 1:1 unfiltered case: the EFB's texels as they are, alpha opaque.
constexpr const char* kExactDisplay = R"(
@group(0) @binding(0) var efb: texture_2d<f32>;
struct Rect { origin: vec2u, size: vec2u };
@group(0) @binding(1) var<uniform> rect: Rect;
@vertex fn vs(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {
  let p = vec2f(f32((i << 1u) & 2u), f32(i & 2u));
  return vec4f(p * vec2f(2.0, -2.0) + vec2f(-1.0, 1.0), 0.0, 1.0);
}
@fragment fn fs(@builtin(position) at: vec4f) -> @location(0) vec4f {
  let c = textureLoad(efb, vec2u(at.xy) + rect.origin, 0);
  return vec4f(c.rgb, 1.0);
}
)";

// A vertical scale samples row centers. The source offset, interpolation
// weights and selected bytes are rational, even when the ratio is repeating.
// Capture and presentation use the same result on every host sampler.
constexpr const char* kVerticalDisplay = R"(
@group(0) @binding(0) var src: texture_2d<f32>;
struct Rect { origin: vec2u, src_h: u32, dst_h: u32, first: i32, last: i32 };
@group(0) @binding(1) var<uniform> rect: Rect;
@vertex fn vs(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {
  let p = vec2f(f32((i << 1u) & 2u), f32(i & 2u));
  return vec4f(p * vec2f(2.0, -2.0) + vec2f(-1.0, 1.0), 0.0, 1.0);
}
fn row(x: i32, y: i32) -> vec3u {
  let at = vec2i(x, clamp(y, rect.first, rect.last));
  return vec3u(round(textureLoad(src, at, 0).rgb * 255.0));
}
@fragment fn fs(@builtin(position) at: vec4f) -> @location(0) vec4f {
  // y_source = (y + 0.5) * src_h / dst_h - 0.5. Add one row
  // during the division so an upscaled first row never underflows.
  let den = 2u * rect.dst_h;
  let num = (2u * u32(at.y) + 1u) * rect.src_h + rect.dst_h;
  let y = i32(rect.origin.y + num / den) - 1;
  let x = i32(rect.origin.x) + i32(at.x);
  let w = num % den;
  let weighted = row(x, y) * (den - w) + row(x, y+1) * w;
  let lower = weighted / den;
  let rem = weighted - lower * den;
  // At a tie round to the even byte.
  let inc = (rem + (lower & vec3u(1u))) > vec3u(rect.dst_h);
  let rgb = lower + select(vec3u(0u), vec3u(1u), inc);
  return vec4f(vec3f(rgb) / 255.0, 1.0);
}
)";

// A field display copy (GX_SetDispCopyFrame2Field): only the console lines of one parity, each kept whole at the
// context's scale, alpha opaque.
constexpr const char* kFieldDisplay = R"(
@group(0) @binding(0) var src: texture_2d<f32>;
struct Field { origin: vec2u, scale: u32, parity: u32 };
@group(0) @binding(1) var<uniform> fld: Field;
@vertex fn vs(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {
  let p = vec2f(f32((i << 1u) & 2u), f32(i & 2u));
  return vec4f(p * vec2f(2.0, -2.0) + vec2f(-1.0, 1.0), 0.0, 1.0);
}
@fragment fn fs(@builtin(position) at: vec4f) -> @location(0) vec4f {
  let j = u32(at.y);
  let row = (2u * (j / fld.scale) + fld.parity) * fld.scale + j % fld.scale;
  let c = textureLoad(src, vec2u(u32(at.x), row) + fld.origin, 0);
  return vec4f(c.rgb, 1.0);
}
)";

// The clear after a copy: one triangle, scissored to the copied rectangle, writing the clear colour and depth.
constexpr const char* kClear = R"(
struct Clear { color: vec4f, depth: f32 };
@group(0) @binding(0) var<uniform> clear: Clear;
@vertex fn vs(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {
  let p = vec2f(f32((i << 1u) & 2u), f32(i & 2u));
  return vec4f(p * vec2f(2.0, -2.0) + vec2f(-1.0, 1.0), 0.0, 1.0);
}
struct Out { @location(0) color: vec4f, @builtin(frag_depth) depth: f32 };
@fragment fn fs() -> Out { return Out(clear.color, clear.depth); }
)";

std::string color_shader(const char* body) {
  return std::string(kColorSource) + kVertex +
         "@fragment fn fs_main(in: VsOut) -> @location(0) vec4f {\n"
         "  let s0 = textureSample(src, src_samp, vec2f(in.uv.x, clamp(in.uv.y, uv_xf.clamp_y.x, uv_xf.clamp_y.y)));\n"
         "  let c = vec4f(s0.rgb, select(s0.a, 1.0, uv_xf.alpha_one > 0.5));   // (an EFB with no alpha plane reads 255)\n  " +
         body + "\n}\n";
}
std::string depth_shader(const DepthConversion& d) {
  static constexpr const char* kPart[] = {"f32((z >> 16u) & 0xffu) / 255.0", "f32((z >> 8u) & 0xffu) / 255.0", "f32(z & 0xffu) / 255.0",
                                          "f32(min((z >> 20u) & 0xfu, 15u)) / 15.0", "1.0"};
  std::string s = std::string(kDepthSource) + kVertex + "@fragment fn fs_main(in: VsOut) -> @location(0) vec4f {\n  let z = gx_z24(in.uv);\n  return vec4f(";
  for (int c = 0; c < 4; ++c) s += std::string(c ? ", " : "") + kPart[d.rgba[c]];
  return s + ");\n}\n";
}

constexpr std::uint64_t kKindFilter = 1, kKindConvert = 2, kKindExact = 3, kKindClear = 4, kKindField = 5, kKindVertical = 8;
std::uint64_t pipeline_id(std::uint64_t kind, bool display, std::uint64_t key) { return kind << 56 | std::uint64_t(display) << 48 | key; }

// The filter is needed for any vertical weights but the identity (0, 64, 0), or gamma, intensity, half scale or
// overflow. (The window's "active", common.cpp copy_filter_of, leaves out a weight on the line alone, which the
// hardware applies.)
bool filter_active(const gx::EfbCopyCommand& c) {
  return c.filter_row[0] != 0u || c.filter_row[1] != 64u || c.filter_row[2] != 0u || c.all_filter_coefs_needed || c.apply_gamma ||
         c.is_intensity || c.half_scale || c.filter_can_overflow;
}

// ---- capture: the copies as the console writes them into main RAM (gx_copy.h) ----

// The EFB averaged down to the console's size, for the copies captured above scale 1: each console pixel the mean of
// its n x n samples, colour in the EFB's 8-bit values (rounded to nearest, so the result is a value the target holds
// exactly), depth as it is stored.
constexpr const char* kDownColor = R"(
@group(0) @binding(0) var src: texture_2d<f32>;
struct Down { n: u32 };
@group(0) @binding(1) var<uniform> down: Down;
@vertex fn vs(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {
  let p = vec2f(f32((i << 1u) & 2u), f32(i & 2u));
  return vec4f(p * vec2f(2.0, -2.0) + vec2f(-1.0, 1.0), 0.0, 1.0);
}
@fragment fn fs(@builtin(position) at: vec4f) -> @location(0) vec4f {
  let o = vec2u(at.xy) * down.n;
  var sum = vec4u(0u);
  for (var j = 0u; j < down.n; j++) {
    for (var i = 0u; i < down.n; i++) { sum += vec4u(round(clamp(textureLoad(src, o + vec2u(i, j), 0), vec4f(0.0), vec4f(1.0)) * 255.0)); }
  }
  let n2 = down.n * down.n;
  return vec4f((sum + vec4u(n2 / 2u)) / n2) / 255.0;
}
)";
constexpr const char* kDownDepth = R"(
@group(0) @binding(0) var src: texture_depth_2d;
struct Down { n: u32 };
@group(0) @binding(1) var<uniform> down: Down;
@vertex fn vs(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {
  let p = vec2f(f32((i << 1u) & 2u), f32(i & 2u));
  return vec4f(p * vec2f(2.0, -2.0) + vec2f(-1.0, 1.0), 0.0, 1.0);
}
@fragment fn fs(@builtin(position) at: vec4f) -> @builtin(frag_depth) f32 {
  let o = vec2u(at.xy) * down.n;
  var sum = 0.0;
  var lo = 1.0;
  var hi = 0.0;
  for (var j = 0u; j < down.n; j++) {
    for (var i = 0u; i < down.n; i++) {
      let d = textureLoad(src, o + vec2u(i, j), 0);
      sum += d;
      lo = min(lo, d);
      hi = max(hi, d);
    }
  }
  if (lo == hi) { return lo; }   // (one depth over the pixel: exactly it, whatever the float sum makes of it)
  return sum / f32(down.n * down.n);
}
)";
constexpr std::uint64_t kKindDownColor = 6, kKindDownDepth = 7;

// A copy format's tiles: bits a texel, texels a tile across and down, bytes a tile (gx_recomp.c kTexelBits).
struct Tiles { std::uint32_t bits, width, height, bytes; };
Tiles tiles_of(std::uint32_t f) {
  std::uint32_t bits = 0;
  switch (f) {
    case I4: case R4: case Z4: bits = 4; break;
    case I8: case IA4: case RA4: case A8: case R8: case G8: case B8: case Z8: case Z8M: case Z8L: bits = 8; break;
    case IA8: case RGB565: case RGB5A3: case RA8: case RG8: case GB8: case Z16: case Z16L: bits = 16; break;
    case RGBA8: case YUVA8: case Z24X8: bits = 32; break;
    default: return {0, 0, 0, 0};
  }
  return {bits, bits <= 8u ? 8u : 4u, bits == 4u ? 8u : 4u, bits == 32u ? 64u : 32u};
}

// The bytes the console writes for a texture copy, from its texels (RGBA8 as the copy holds them: what a draw reading
// the copy sees, eop_gc_copy.hpp), in tiles. Each format keeps the values its conversion made, so the bits come back
// exactly: a channel of n bits is held as its top n bits replicated (top() above), and is written as those n bits.
// The texels are the whole tiles' (capture() copies them); only past the EFB's edge do they run out, and there the
// edge texel repeats.
void pack_texture(const EopGcCopyInfo& info, const unsigned char* px, std::uint32_t pitch, std::uint32_t tw, std::uint32_t th,
                  std::vector<unsigned char>& out) {
  const Tiles t = tiles_of(info.format);
  out.assign(std::size_t(info.row_bytes) * info.rows, 0);
  const std::uint32_t cols = info.row_bytes / t.bytes;
  for (std::uint32_t by = 0; by < info.rows; ++by)
    for (std::uint32_t bx = 0; bx < cols; ++bx) {
      unsigned char* tile = out.data() + std::size_t(by) * info.row_bytes + std::size_t(bx) * t.bytes;
      for (std::uint32_t ty = 0; ty < t.height; ++ty)
        for (std::uint32_t tx = 0; tx < t.width; ++tx) {
          const std::uint32_t x = std::min(bx * t.width + tx, tw - 1u), y = std::min(by * t.height + ty, th - 1u);
          const unsigned char* c = px + std::size_t(y) * pitch + std::size_t(x) * 4u;
          const std::uint32_t r = c[0], g = c[1], b = c[2], a = c[3];
          const std::uint32_t k = ty * t.width + tx;   // the texel's place in its tile
          switch (info.format) {
            case I4: case R4: case Z4:   // two texels a byte, the left one in the high nibble
              tile[k / 2u] |= static_cast<unsigned char>((r >> 4) << ((k & 1u) ? 0u : 4u));
              break;
            case IA4: case RA4: tile[k] = static_cast<unsigned char>((a & 0xF0u) | (r >> 4)); break;   // alpha high
            case A8: tile[k] = static_cast<unsigned char>(a); break;
            case I8: case R8: case G8: case B8: case Z8: case Z8M: case Z8L: tile[k] = static_cast<unsigned char>(r); break;
            case IA8: case RA8: case RG8: case GB8: case Z16: case Z16L:   // read as IA8: the "alpha" byte first
              tile[2u * k] = static_cast<unsigned char>(a);
              tile[2u * k + 1u] = static_cast<unsigned char>(r);
              break;
            case RGB565: case RGB5A3: {
              std::uint32_t v;
              if (info.format == RGB565) v = (r >> 3) << 11 | (g >> 2) << 5 | (b >> 3);
              else if (a == 255u) v = 0x8000u | (r >> 3) << 10 | (g >> 3) << 5 | (b >> 3);   // (the copy's opaque form)
              else v = (a >> 5) << 12 | (r >> 4) << 8 | (g >> 4) << 4 | (b >> 4);
              tile[2u * k] = static_cast<unsigned char>(v >> 8);
              tile[2u * k + 1u] = static_cast<unsigned char>(v);
              break;
            }
            default:   // RGBA8, YUVA8, Z24X8: the AR pairs of the tile, then its GB pairs
              tile[2u * k] = static_cast<unsigned char>(a);
              tile[2u * k + 1u] = static_cast<unsigned char>(r);
              tile[32u + 2u * k] = static_cast<unsigned char>(g);
              tile[32u + 2u * k + 1u] = static_cast<unsigned char>(b);
              break;
          }
        }
    }
}

// The display copy's bytes: YUYV lines (the renderer's XFB encoder, yuyv_encode.c), an odd line's last pixel twice.
bool pack_display(const EopGcCopyInfo& info, const unsigned char* px, std::uint32_t pitch, std::uint32_t tw, std::uint32_t th,
                  std::vector<unsigned char>& out) {
  out.assign(std::size_t(info.row_bytes) * info.rows, 0);
  if (info.width == tw)
    return nimbus_yuyv_encode_rgba8_rect_yscale(px, pitch / 4u, th, 0, 0, tw, th, th, out.data(), info.row_bytes);
  std::vector<unsigned char> even(std::size_t(info.width) * 4u * th);
  for (std::uint32_t y = 0; y < th; ++y)
    for (std::uint32_t x = 0; x < info.width; ++x)
      std::memcpy(&even[(std::size_t(y) * info.width + x) * 4u], px + std::size_t(y) * pitch + std::size_t(std::min(x, tw - 1u)) * 4u, 4);
  return nimbus_yuyv_encode_rgba8_rect_yscale(even.data(), info.width, th, 0, 0, info.width, th, th, out.data(), info.row_bytes);
}

}  // namespace

Copier::Copier(const wgpu::Device& device, unsigned scale) : device_(device), scale_(scale) {
  wgpu::SamplerDescriptor n{.label = "eop gc copy nearest"};
  nearest_ = device_.CreateSampler(&n);
  wgpu::SamplerDescriptor l{.label = "eop gc copy linear", .magFilter = wgpu::FilterMode::Linear, .minFilter = wgpu::FilterMode::Linear};
  linear_ = device_.CreateSampler(&l);
}

const char* Copier::unsupported(const gx::EfbCopyCommand& c, bool have_depth) {
  if (c.width == 0 || c.height == 0 || std::uint64_t(c.src_x) + c.width > kEfbWidth || std::uint64_t(c.src_y) + c.height > kEfbHeight)
    return c.format == kDisplay ? "a display copy outside the EFB" : "a texture copy outside the EFB";
  if (c.frame_to_field == 1u) return "a copy with frame-to-field mode 1, which GX does not define";
  if (c.format == kDisplay) {
    if (c.frame_to_field != 0u && (c.half_scale || c.xfb_height != 0u))
      return "a field display copy with half scale or a vertical scale (not supported in this version)";
    if (c.frame_to_field == 3u && c.height < 2u) return "an odd-field display copy of one line, which has no odd line";
    return nullptr;
  }
  if (c.frame_to_field != 0u) return "a texture copy with a field mode (GX_SetDispCopyFrame2Field is for display copies)";
  if (!copy_format(c.format)) return "a texture copy to a format no EFB copy writes";
  if (depth_conversion(c.format) && !have_depth) return "a depth copy, and this EFB has no depth buffer";
  return nullptr;
}

void Copier::begin_frame() {
  copies_.clear();
  pending_ = false;
  back_caps_.clear();
  if (one_) one_->begin_frame();
}

void Copier::commit() {
  front_caps_ = std::move(back_caps_);   // (an empty list when capture is off)
  back_caps_.clear();
  if (!pending_) return;
  std::swap(front_, back_);   // (the old picture becomes the next frame's back texture when its size fits)
  std::swap(front_width_, back_width_);
  std::swap(front_height_, back_height_);
  pending_ = false;
}

const CopyTexture* Copier::texture_at(std::uint32_t address) const {
  const auto it = copies_.find(address & 0x1FFFFFFFu);   // (by physical address, as the copy was kept)
  return it == copies_.end() ? nullptr : &it->second;
}

wgpu::Buffer Copier::uniform(const void* data, std::size_t bytes, std::vector<wgpu::Buffer>& keep) {
  wgpu::BufferDescriptor d{.usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst, .size = (bytes + 15) & ~std::size_t(15)};
  wgpu::Buffer b = device_.CreateBuffer(&d);
  std::vector<unsigned char> padded(d.size, 0);
  std::memcpy(padded.data(), data, bytes);
  device_.GetQueue().WriteBuffer(b, 0, padded.data(), padded.size());
  keep.push_back(b);
  return b;
}

// A full-target pipeline from WGSL (entry points vs_main / fs_main, or vs / fs). A display copy writes colour only, onto
// a target cleared to opaque black; a texture copy writes all four channels.
static wgpu::RenderPipeline make_pipeline(const wgpu::Device& device, const std::string& wgsl, const char* vs, const char* fs,
                                          bool display, const char* label) {
  wgpu::ShaderSourceWGSL src;
  src.code = wgsl.c_str();
  wgpu::ShaderModuleDescriptor md{.nextInChain = &src, .label = label};
  const wgpu::ShaderModule m = device.CreateShaderModule(&md);
  wgpu::ColorTargetState target{.format = wgpu::TextureFormat::RGBA8Unorm};
  if (display) target.writeMask = wgpu::ColorWriteMask::Red | wgpu::ColorWriteMask::Green | wgpu::ColorWriteMask::Blue;
  wgpu::FragmentState fragment{.module = m, .entryPoint = fs, .targetCount = 1, .targets = &target};
  wgpu::RenderPipelineDescriptor rp{};
  rp.label = label;
  rp.vertex.module = m;
  rp.vertex.entryPoint = vs;
  rp.fragment = &fragment;
  return device.CreateRenderPipeline(&rp);
}

const wgpu::RenderPipeline& Copier::filter_pipeline(const gx::EfbCopyFilterKey& key, bool display) {
  // Encode every boolean, including the source alpha plane. The key has no padding.
  static_assert(std::has_unique_object_representations_v<gx::EfbCopyFilterKey>);
  static_assert(sizeof(gx::EfbCopyFilterKey) <= 40, "EfbCopyFilterKey: one bit per byte must fit below pipeline_id's kind");
  unsigned char bytes[sizeof key];
  std::memcpy(bytes, &key, sizeof key);
  std::uint64_t bits = 0;
  for (std::size_t i = 0; i < sizeof key; ++i) bits |= std::uint64_t(bytes[i] != 0) << i;
  wgpu::RenderPipeline& p = pipelines_[pipeline_id(kKindFilter, display, bits)];
  if (!p) p = make_pipeline(device_, gx::efb_copy_filter_wgsl(key), "vs_main", "fs_main", display, "eop gc copy filter");
  return p;
}

const wgpu::RenderPipeline& Copier::convert_pipeline(std::uint32_t format, bool display) {
  wgpu::RenderPipeline& p = pipelines_[pipeline_id(kKindConvert, display, format == RGBA8 ? 0x100u : format)];
  if (p) return p;
  if (const DepthConversion* d = depth_conversion(format)) {
    p = make_pipeline(device_, depth_shader(*d), "vs_main", "fs_main", display, "eop gc depth copy");
  } else {
    const ColorConversion* c = color_conversion(format);   // RGBA8: the linear blit, the texel as it is
    p = make_pipeline(device_, color_shader(c ? c->body : "return c;"), "vs_main", "fs_main", display, c ? "eop gc copy conversion" : "eop gc copy blit");
  }
  return p;
}

const wgpu::RenderPipeline& Copier::vertical_pipeline() {
  wgpu::RenderPipeline& p = pipelines_[pipeline_id(kKindVertical, true, 0)];
  if (!p) p = make_pipeline(device_, kVerticalDisplay, "vs", "fs", false, "eop gc scaled display copy");
  return p;
}

const wgpu::RenderPipeline& Copier::field_pipeline() {
  wgpu::RenderPipeline& p = pipelines_[pipeline_id(kKindField, true, 0)];
  if (!p) p = make_pipeline(device_, kFieldDisplay, "vs", "fs", false, "eop gc field display copy");
  return p;
}

const wgpu::RenderPipeline& Copier::exact_display_pipeline() {
  wgpu::RenderPipeline& p = pipelines_[pipeline_id(kKindExact, true, 0)];
  if (!p) p = make_pipeline(device_, kExactDisplay, "vs", "fs", false, "eop gc display copy");
  return p;
}

const wgpu::RenderPipeline& Copier::clear_pipeline(bool color, bool alpha, bool depth, bool have_depth) {
  wgpu::RenderPipeline& p = pipelines_[pipeline_id(kKindClear, false, unsigned(color) | unsigned(alpha) << 1 | unsigned(depth) << 2 | unsigned(have_depth) << 3)];
  if (p) return p;
  wgpu::ShaderSourceWGSL src;
  src.code = kClear;
  wgpu::ShaderModuleDescriptor md{.nextInChain = &src, .label = "eop gc copy clear"};
  const wgpu::ShaderModule m = device_.CreateShaderModule(&md);
  wgpu::ColorTargetState target{.format = wgpu::TextureFormat::RGBA8Unorm};
  target.writeMask = (color ? wgpu::ColorWriteMask::Red | wgpu::ColorWriteMask::Green | wgpu::ColorWriteMask::Blue : wgpu::ColorWriteMask::None) |
                     (alpha ? wgpu::ColorWriteMask::Alpha : wgpu::ColorWriteMask::None);
  wgpu::FragmentState fragment{.module = m, .entryPoint = "fs", .targetCount = 1, .targets = &target};
  wgpu::DepthStencilState ds{.format = wgpu::TextureFormat::Depth32Float, .depthWriteEnabled = depth, .depthCompare = wgpu::CompareFunction::Always};
  wgpu::RenderPipelineDescriptor rp{};
  rp.label = "eop gc copy clear";
  rp.vertex.module = m;
  rp.vertex.entryPoint = "vs";
  rp.fragment = &fragment;
  if (have_depth) rp.depthStencil = &ds;
  p = device_.CreateRenderPipeline(&rp);
  return p;
}

wgpu::Texture Copier::target(std::uint32_t address, bool display, std::uint32_t format, std::uint32_t width, std::uint32_t height) {
  const wgpu::TextureUsage usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding |
                                   wgpu::TextureUsage::CopySrc | wgpu::TextureUsage::CopyDst;
  auto fresh = [&](const char* label) {
    wgpu::TextureDescriptor d{.usage = usage, .size = {width, height, 1}, .format = wgpu::TextureFormat::RGBA8Unorm};
    d.label = label;
    return device_.CreateTexture(&d);
  };
  if (display) {   // the back texture: the picture changes only at commit()
    if (!back_ || back_width_ != width || back_height_ != height) back_ = fresh("eop gc picture");
    back_width_ = width;
    back_height_ = height;
    pending_ = true;
    return back_;
  }
  CopyTexture& t = copies_[address & 0x1FFFFFFFu];   // (by physical address; a copy there replaces the one before, as in the window)
  if (!t.texture || t.width != width || t.height != height) {
    t.texture = fresh("eop gc texture copy");
    t.view = t.texture.CreateView();
  }
  t.gx_format = format;
  t.width = width;
  t.height = height;
  return t.texture;
}

wgpu::Texture Copier::scratch(std::uint32_t width, std::uint32_t height) {
  if (!scratch_ || scratch_.GetWidth() != width || scratch_.GetHeight() != height) {
    wgpu::TextureDescriptor d{.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding,
                              .size = {width, height, 1}, .format = wgpu::TextureFormat::RGBA8Unorm};
    d.label = "eop gc filtered copy";
    scratch_ = device_.CreateTexture(&d);
  }
  return scratch_;
}

void Copier::draw(wgpu::CommandEncoder& encoder, const wgpu::RenderPipeline& pipeline, const wgpu::BindGroup& group,
                  const wgpu::Texture& dst, bool display) {
  wgpu::RenderPassColorAttachment ca{};
  ca.view = dst.CreateView();
  ca.loadOp = wgpu::LoadOp::Clear;
  ca.storeOp = wgpu::StoreOp::Store;
  ca.clearValue = display ? wgpu::Color{0, 0, 0, 1} : wgpu::Color{0, 0, 0, 0};
  wgpu::RenderPassDescriptor rpd{.colorAttachmentCount = 1, .colorAttachments = &ca};
  wgpu::RenderPassEncoder pass = encoder.BeginRenderPass(&rpd);
  pass.SetPipeline(pipeline);
  pass.SetBindGroup(0, group);
  pass.Draw(3);
  pass.End();
}

void Copier::clear(wgpu::CommandEncoder& encoder, const gx::EfbCopyCommand& c, const Efb& efb, const Rect& r,
                   std::vector<wgpu::Buffer>& keep) {
  const bool have_depth = bool(efb.depth);
  const bool color = c.clear && c.color_update, alpha = c.clear && c.alpha_update, depth = c.clear && c.depth_update && have_depth;
  if (!color && !alpha && !depth) return;
  // the clear colour as 0..1 (in an RGBA6 EFB, its top 6 bits over 63, as the draw shader stores them), and the 24-bit
  // clear depth as reversed Z, 1 - z / 2^24 (exact; gxcore's per-pixel depth writes it so)
  // (and in an RGB565 EFB its top 5, 6 and 5 bits over 31, 63 and 31: eop_gc_efb_format.hpp)
  const bool rgba6 = c.efb_pixel_format == 1u, rgb565 = c.efb_pixel_format == 2u;
  const auto level = [rgba6, rgb565](std::uint32_t v, unsigned bits565) {
    return nimbus::gxcore::pixels::clear_level(v, rgba6 ? 6u : rgb565 ? bits565 : 8u);
  };
  const float values[5] = {level(c.clear_r, 5), level(c.clear_g, 6), level(c.clear_b, 5), level(c.clear_a, 8),
                           1.f - float(gx_z16::quantize(c.clear_z, gx_z16::mode(c.efb_pixel_format, c.efb_z_format))) / 16777216.f};
  const wgpu::Buffer ub = uniform(values, sizeof values, keep);
  const wgpu::RenderPipeline& p = clear_pipeline(color, alpha, depth, have_depth);
  wgpu::BindGroupEntry e{.binding = 0, .buffer = ub, .size = 32};
  wgpu::BindGroupDescriptor bd{.layout = p.GetBindGroupLayout(0), .entryCount = 1, .entries = &e};
  wgpu::RenderPassColorAttachment ca{};
  ca.view = efb.color.CreateView();
  ca.loadOp = wgpu::LoadOp::Load;
  ca.storeOp = wgpu::StoreOp::Store;
  wgpu::RenderPassDepthStencilAttachment da{};
  wgpu::RenderPassDescriptor rpd{.colorAttachmentCount = 1, .colorAttachments = &ca};
  if (have_depth) {
    da.view = efb.depth.CreateView();
    da.depthLoadOp = wgpu::LoadOp::Load;
    da.depthStoreOp = wgpu::StoreOp::Store;
    rpd.depthStencilAttachment = &da;
  }
  wgpu::RenderPassEncoder pass = encoder.BeginRenderPass(&rpd);
  pass.SetPipeline(p);
  pass.SetBindGroup(0, device_.CreateBindGroup(&bd));
  pass.SetScissorRect(r.x, r.y, r.width, r.height);
  pass.Draw(3);
  pass.End();
}

void Copier::set_capture(unsigned flags) {
  capture_ = flags & (EOP_GC_CAPTURE_TEXTURES | EOP_GC_CAPTURE_DISPLAY);
  if (!capture_) {   // nothing kept for it any more
    one_.reset();
    one_color_ = nullptr;
    one_depth_ = nullptr;
  }
}

void Copier::downsample(wgpu::CommandEncoder& encoder, const Efb& efb, bool depth, std::vector<wgpu::Buffer>& keep) {
  const auto fresh = [&](wgpu::Texture& t, wgpu::TextureFormat format, wgpu::TextureUsage usage, const char* label) {
    if (t) return;
    wgpu::TextureDescriptor d{.usage = usage, .size = {kEfbWidth, kEfbHeight, 1}, .format = format};
    d.label = label;
    t = device_.CreateTexture(&d);
  };
  const std::uint32_t n[4] = {scale_, 0, 0, 0};
  const wgpu::Buffer ub = uniform(n, sizeof n, keep);
  const auto source = [&](const wgpu::RenderPipeline& p, const wgpu::Texture& from) {
    wgpu::BindGroupEntry e[2] = {{.binding = 0, .textureView = from.CreateView()}, {.binding = 1, .buffer = ub, .size = 16}};
    wgpu::BindGroupDescriptor bd{.layout = p.GetBindGroupLayout(0), .entryCount = 2, .entries = e};
    return device_.CreateBindGroup(&bd);
  };
  fresh(one_color_, wgpu::TextureFormat::RGBA8Unorm, wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding |
        wgpu::TextureUsage::CopySrc, "eop gc capture efb");
  wgpu::RenderPipeline& pc = pipelines_[pipeline_id(kKindDownColor, false, 0)];
  if (!pc) pc = make_pipeline(device_, kDownColor, "vs", "fs", false, "eop gc capture efb");
  draw(encoder, pc, source(pc, efb.color), one_color_, false);
  if (!depth || !efb.depth) return;
  fresh(one_depth_, wgpu::TextureFormat::Depth32Float, wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding,
        "eop gc capture depth");
  wgpu::RenderPipeline& pd = pipelines_[pipeline_id(kKindDownDepth, false, 0)];
  if (!pd) {
    wgpu::ShaderSourceWGSL src;
    src.code = kDownDepth;
    wgpu::ShaderModuleDescriptor md{.nextInChain = &src, .label = "eop gc capture depth"};
    const wgpu::ShaderModule m = device_.CreateShaderModule(&md);
    wgpu::FragmentState fragment{.module = m, .entryPoint = "fs", .targetCount = 0};
    wgpu::DepthStencilState ds{.format = wgpu::TextureFormat::Depth32Float, .depthWriteEnabled = true, .depthCompare = wgpu::CompareFunction::Always};
    wgpu::RenderPipelineDescriptor rp{};
    rp.label = "eop gc capture depth";
    rp.vertex.module = m;
    rp.vertex.entryPoint = "vs";
    rp.fragment = &fragment;
    rp.depthStencil = &ds;
    pd = device_.CreateRenderPipeline(&rp);
  }
  wgpu::RenderPassDepthStencilAttachment da{};
  da.view = one_depth_.CreateView();
  da.depthLoadOp = wgpu::LoadOp::Clear;
  da.depthStoreOp = wgpu::StoreOp::Store;
  da.depthClearValue = 0.f;
  wgpu::RenderPassDescriptor rpd{.colorAttachmentCount = 0, .depthStencilAttachment = &da};
  wgpu::RenderPassEncoder pass = encoder.BeginRenderPass(&rpd);
  pass.SetPipeline(pd);
  pass.SetBindGroup(0, source(pd, efb.depth));
  pass.Draw(3);
  pass.End();
}

// The copy just made, captured: at scale 1 its own texels; above, the same copy made again by a copier of scale 1 from
// the EFB averaged down (before the copy's clear, which the caller makes after). Its texels go to a readback buffer in
// the frame's commands, so a later copy to the same address leaves them as they were.
void Copier::capture(wgpu::CommandEncoder& encoder, const gx::EfbCopyCommand& c, const Efb& efb, std::vector<wgpu::Buffer>& keep,
                     std::string& error, bool& ok) {
  ok = true;
  const bool display = c.format == kDisplay;
  if (!(capture_ & (display ? EOP_GC_CAPTURE_DISPLAY : EOP_GC_CAPTURE_TEXTURES))) return;
  const bool depth = depth_conversion(c.format) != nullptr;
  // A texture copy writes whole tiles: the source its tiles cover (twice the texels with half scale). Its size is the
  // front end's, which rounds a halved size up (gx_recomp.c copy_to_texture).
  const Tiles t = tiles_of(c.format);
  const std::uint32_t k = c.half_scale ? 2u : 1u;
  const std::uint32_t tex_w = (c.width + k - 1u) / k, tex_h = (c.height + k - 1u) / k;
  const std::uint32_t cols = display ? 0u : (tex_w + t.width - 1u) / t.width, rows = display ? 0u : (tex_h + t.height - 1u) / t.height;
  const bool padded = !display && (cols * t.width * k != c.width || rows * t.height * k != c.height);
  // The texels: at scale 1 the copy's own, unless its tiles reach past it; else a copier of scale 1 makes the copy
  // again, over the whole tiles (the EFB beyond the rectangle, as the console reads it; the bottom clamp stays at the
  // copy's last line), from this EFB or, above scale 1, from the EFB averaged down to the console's size.
  const Copier* from = this;
  if (scale_ > 1u || padded) {
    if (!one_) one_ = std::make_unique<Copier>(device_, 1u);
    Efb src{efb.color, depth ? efb.depth : wgpu::Texture{}};
    if (scale_ > 1u) {
      downsample(encoder, efb, depth, keep);
      src = Efb{one_color_, depth ? one_depth_ : wgpu::Texture{}};
    }
    gx::EfbCopyCommand whole = c;
    whole.clear = false;   // (the copy's clear is the real EFB's)
    if (padded) {   // (past the EFB's edge the packer repeats the edge texel)
      whole.width = std::min(cols * t.width * k, kEfbWidth - c.src_x);
      whole.height = std::min(rows * t.height * k, kEfbHeight - c.src_y);
    }
    one_->clamp_height_ = c.height;
    const bool made = one_->encode(encoder, whole, src, keep, error);
    one_->clamp_height_ = 0;
    if (!made) {
      ok = false;
      return;
    }
    from = one_.get();
  }
  Capture cap;
  cap.texels_w = from->made_width_;
  cap.texels_h = from->made_height_;
  cap.pitch = (cap.texels_w * 4u + 255u) & ~255u;
  wgpu::BufferDescriptor bd{.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::MapRead, .size = std::uint64_t(cap.pitch) * cap.texels_h};
  bd.label = "eop gc copy capture";
  cap.readback = device_.CreateBuffer(&bd);
  wgpu::TexelCopyTextureInfo src{.texture = from->made_};
  wgpu::TexelCopyBufferInfo dst{};
  dst.buffer = cap.readback;
  dst.layout.bytesPerRow = cap.pitch;
  dst.layout.rowsPerImage = cap.texels_h;
  wgpu::Extent3D size{cap.texels_w, cap.texels_h, 1};
  encoder.CopyTextureToBuffer(&src, &dst, &size);

  EopGcCopyInfo& info = cap.info;
  info.address = c.dest_address & 0x1FFFFFFFu;
  info.format = c.format;
  if (display) {
    info.width = cap.texels_w + (cap.texels_w & 1u);   // (YUYV is pairs)
    info.height = info.rows = cap.texels_h;
    info.row_bytes = 2u * info.width;
    info.flags = EOP_GC_COPY_DISPLAY;
  } else {
    info.width = tex_w;
    info.height = tex_h;
    info.rows = rows;
    info.row_bytes = cols * t.bytes;
    if (padded) info.flags |= EOP_GC_COPY_PADDED;
    if (depth) info.flags |= EOP_GC_COPY_DEPTH;
  }
  info.stride = c.dest_stride_bytes ? c.dest_stride_bytes : info.row_bytes;
  if (scale_ > 1u) info.flags |= EOP_GC_COPY_SCALED;
  back_caps_.push_back(std::move(cap));
}

bool Copier::pack(Capture& cap, std::string& error) {
  if (cap.packed) return true;
  // A timed-out WaitAny can deliver its callback later. Keep the completion
  // state independent of this call's stack and cancel pending maps on timeout.
  const auto mapped = std::make_shared<bool>(false);
  const auto f = cap.readback.MapAsync(
      wgpu::MapMode::Read, 0, wgpu::kWholeMapSize, wgpu::CallbackMode::WaitAnyOnly,
      [mapped](wgpu::MapAsyncStatus status, wgpu::StringView) { *mapped = status == wgpu::MapAsyncStatus::Success; });
  const auto status = device_.GetAdapter().GetInstance().WaitAny(f, 10000000000ull);
  if (status != wgpu::WaitStatus::Success || !*mapped) {
    if (status != wgpu::WaitStatus::Success) cap.readback.Unmap();
    error = "the copy's texels could not be read back from the GPU";
    return false;
  }
  bool ok = false;
  {
    struct Mapping {
      wgpu::Buffer& buffer;
      ~Mapping() { buffer.Unmap(); }
    } mapping{cap.readback};
    const auto* px = static_cast<const unsigned char*>(cap.readback.GetConstMappedRange(0, wgpu::kWholeMapSize));
    ok = px != nullptr;
    if (ok && (cap.info.flags & EOP_GC_COPY_DISPLAY))
      ok = pack_display(cap.info, px, cap.pitch, cap.texels_w, cap.texels_h, cap.bytes);
    else if (ok)
      pack_texture(cap.info, px, cap.pitch, cap.texels_w, cap.texels_h, cap.bytes);
  }
  if (!ok) {
    error = "the copy's texels could not be packed";
    return false;
  }
  cap.readback = nullptr;
  cap.packed = true;
  return true;
}

bool Copier::read_copy(unsigned i, EopGcCopyInfo& info, void* dst, std::size_t cap, std::size_t& bytes, std::string& error) {
  if (i >= front_caps_.size()) {
    error = "no captured copy " + std::to_string(i) + " (the last frame has " + std::to_string(front_caps_.size()) + ")";
    return false;
  }
  Capture& c = front_caps_[i];
  info = c.info;
  bytes = std::size_t(c.info.row_bytes) * c.info.rows;
  if (!dst || cap == 0) return true;
  if (cap < bytes) {
    error = "the buffer holds " + std::to_string(cap) + " bytes; copy " + std::to_string(i) + " has " + std::to_string(bytes);
    return false;
  }
  if (!pack(c, error)) return false;
  std::memcpy(dst, c.bytes.data(), bytes);
  return true;
}

bool Copier::encode(wgpu::CommandEncoder& encoder, const gx::EfbCopyCommand& c, const Efb& efb, std::vector<wgpu::Buffer>& keep,
                    std::string& error) {
  if (const char* why = unsupported(c, bool(efb.depth))) {
    error = why;
    return false;
  }
  const bool display = c.format == kDisplay;
  const unsigned efb_w = kEfbWidth * scale_, efb_h = kEfbHeight * scale_;
  const Rect r{c.src_x * scale_, c.src_y * scale_, c.width * scale_, c.height * scale_};
  // the destination's size: the rectangle, halved by half scale, and a display copy's rows from its vertical scale
  const unsigned shift = c.half_scale ? 1u : 0u;
  const std::uint32_t w = std::max<std::uint32_t>(1u, r.width >> shift);
  std::uint32_t h = std::max<std::uint32_t>(1u, r.height >> shift);
  if (display && c.xfb_height != 0u)
    h = std::max<std::uint32_t>(1u, std::uint32_t((std::uint64_t(c.xfb_height) * r.height + c.height / 2u) / c.height) >> shift);
  // a field copy: the console lines of one parity (even: 0, 2, ...; odd: 1, 3, ...), each whole at the scale
  const std::uint32_t parity = c.frame_to_field == 3u ? 1u : 0u;
  const bool field = display && c.frame_to_field != 0u;
  if (field) h = (c.height + 1u - parity) / 2u * scale_;
  const bool scaled = !field && (w != r.width || h != r.height);
  const bool depth = depth_conversion(c.format) != nullptr;
  const bool converted = depth || color_conversion(c.format);
  const wgpu::Texture dst = target(c.dest_address, display, c.format, w, h);
  made_ = dst;
  made_width_ = w;
  made_height_ = h;

  const float uv[4] = {float(r.x) / efb_w, float(r.y) / efb_h, float(r.width) / efb_w, float(r.height) / efb_h};
  // The line clamps, as the copy filter has them: the centres of the rectangle's first and last lines (a capture's
  // whole tiles: the copy's own last line).
  const float clamp_top = c.clamp_top ? (float(r.y) + 0.5f) / float(efb_h) : 0.f;
  const float clamp_bottom = c.clamp_bottom ? (float(r.y + (clamp_height_ ? clamp_height_ * scale_ : r.height)) - 0.5f) / float(efb_h) : 1.f;
  // Only an RGBA6 EFB has an alpha plane; a copy from RGB8 or RGB565 reads alpha 255.
  const bool efb_alpha = c.efb_pixel_format == 1u;
  const float alpha_one = efb_alpha ? 0.f : 1.f;
  // A conversion from `view` (the EFB, or the filtered copy) over `xf` (offset, size and line clamps in its texcoords)
  // into dst.
  const auto convert = [&](const wgpu::TextureView& view, const float xf[8], const wgpu::Sampler& sampler) {
    const wgpu::Buffer ub = uniform(xf, 8 * sizeof(float), keep);
    const wgpu::RenderPipeline& p = convert_pipeline(converted ? c.format : RGBA8, display);
    if (!p) {
      error = "the copy conversion did not compile on this device";
      return false;
    }
    wgpu::BindGroupDescriptor bd{.layout = p.GetBindGroupLayout(0)};
    wgpu::BindGroupEntry e[3]{};
    if (depth) {   // the depth buffer, read texel by texel
      e[0] = {.binding = 0, .textureView = view};
      e[1] = {.binding = 1, .buffer = ub, .size = 32};
      bd.entryCount = 2;
    } else {
      e[0] = {.binding = 0, .sampler = sampler};
      e[1] = {.binding = 1, .textureView = view};
      e[2] = {.binding = 2, .buffer = ub, .size = 32};
      bd.entryCount = 3;
    }
    bd.entries = e;
    draw(encoder, p, device_.CreateBindGroup(&bd), dst, display);
    return true;
  };
  // A field copy takes its lines from the EFB, or from the whole rectangle filtered first: the hardware filters each
  // line it copies with its EFB neighbours.
  const auto take_field = [&](const wgpu::Texture& from, std::uint32_t ox, std::uint32_t oy) {
    const std::uint32_t f[4] = {ox, oy, scale_, parity};
    const wgpu::Buffer ub = uniform(f, sizeof f, keep);
    const wgpu::RenderPipeline& p = field_pipeline();
    wgpu::BindGroupEntry e[2] = {{.binding = 0, .textureView = from.CreateView()}, {.binding = 1, .buffer = ub, .size = 16}};
    wgpu::BindGroupDescriptor bd{.layout = p.GetBindGroupLayout(0), .entryCount = 2, .entries = e};
    draw(encoder, p, device_.CreateBindGroup(&bd), dst, true);
  };
  if (field && !filter_active(c)) {
    take_field(efb.color, r.x, r.y);
  } else if (filter_active(c) && !depth) {
    // gxcore's copy filter (its uniforms as aurora's make_copy_filter_ubo fills them), into the destination, or for a
    // converted format into a copy the conversion then reads 1:1: the hardware filters before it converts. (The window
    // leaves the filter out for a converted format.) A field copy filters the whole rectangle, then takes its lines.
    const wgpu::Texture into = converted ? scratch(w, h) : field ? scratch(r.width, r.height) : dst;
    gx::EfbCopyFilterKey key{};
    key.is_intensity = c.is_intensity && !converted;   // (a converted intensity format takes its Y in the conversion)
    key.scale_by_half = c.half_scale;
    key.all_copy_filter_coefs_needed = c.all_filter_coefs_needed;
    key.copy_filter_can_overflow = c.filter_can_overflow;
    key.apply_gamma = c.apply_gamma;
    key.efb_has_alpha = efb_alpha;
    key.reversed_depth = true;
    gx::EfbCopyFilterUniforms u{};
    u.src_offset[0] = uv[0];
    u.src_offset[1] = uv[1];
    u.src_size[0] = uv[2];
    u.src_size[1] = uv[3];
    std::copy_n(c.filter_row, 3, u.filter_coefficients);
    u.gamma_rcp = c.gamma_rcp;
    // The clamp at the rectangle's first and last lines: their centres. (The window clamps at the rectangle's edges,
    // which lie on texel boundaries, where nearest sampling may take either neighbour; a centre takes that line on
    // every GPU, which is what the hardware's clamp means.)
    u.clamp_tb[0] = clamp_top;
    u.clamp_tb[1] = clamp_bottom;
    u.pixel_height = float(scale_) / float(efb_h);   // (the line above and below: one console line, scale texels; the
                                                   // window steps one texel, which weakens the filter at scale > 1)
    unsigned char block[64] = {};
    std::memcpy(block, &u, sizeof u);
    const wgpu::Buffer ub = uniform(block, sizeof block, keep);
    const wgpu::RenderPipeline& p = filter_pipeline(key, display);
    if (!p) {
      error = "the copy filter did not compile on this device";
      return false;
    }
    wgpu::BindGroupEntry e[3] = {{.binding = 0, .sampler = c.half_scale ? linear_ : nearest_},
                                 {.binding = 1, .textureView = efb.color.CreateView()},
                                 {.binding = 2, .buffer = ub, .size = sizeof block}};
    wgpu::BindGroupDescriptor bd{.layout = p.GetBindGroupLayout(0), .entryCount = 3, .entries = e};
    draw(encoder, p, device_.CreateBindGroup(&bd), into, display && !converted && !field);
    if (field) take_field(into, 0, 0);
    static constexpr float kWhole[8] = {0.f, 0.f, 1.f, 1.f, 0.f, 1.f, 0.f, 0.f};
    if (converted && !convert(into.CreateView(), kWhole, nearest_)) return false;
  } else if (display && scaled && w == r.width) {
    const uint32_t first = c.clamp_top ? r.y : 0;
    const uint32_t last = c.clamp_bottom ? r.y + r.height - 1u : efb_h - 1u;
    const uint32_t lines[8] = {r.x, r.y, r.height, h, first, last, 0, 0};
    const wgpu::Buffer ub = uniform(lines, sizeof lines, keep);
    const auto& pipe = vertical_pipeline();
    wgpu::BindGroupEntry entries[2] = {{.binding=0, .textureView=efb.color.CreateView()},
                                       {.binding=1, .buffer=ub, .size=sizeof lines}};
    const wgpu::BindGroupDescriptor group{.layout=pipe.GetBindGroupLayout(0), .entryCount=2, .entries=entries};
    draw(encoder, pipe, device_.CreateBindGroup(&group), dst, true);
  } else if (converted || scaled || (!display && !efb_alpha)) {   // scaled copies sample linearly, 1:1 ones exactly
    // (the window's blit samples past the rectangle's last line when it scales; the copy's clamps keep it inside)
    const float xf[8] = {uv[0], uv[1], uv[2], uv[3], clamp_top, clamp_bottom, alpha_one, depth && c.half_scale ? 1.f : 0.f};
    if (!convert(depth ? efb.depth.CreateView() : efb.color.CreateView(), xf, scaled ? linear_ : nearest_)) return false;
  } else if (display) {   // 1:1, no filter: v1's exact display copy
    const std::uint32_t rect[4] = {r.x, r.y, r.width, r.height};
    const wgpu::Buffer ub = uniform(rect, sizeof rect, keep);
    const wgpu::RenderPipeline& p = exact_display_pipeline();
    wgpu::BindGroupEntry e[2] = {{.binding = 0, .textureView = efb.color.CreateView()}, {.binding = 1, .buffer = ub, .size = 16}};
    wgpu::BindGroupDescriptor bd{.layout = p.GetBindGroupLayout(0), .entryCount = 2, .entries = e};
    draw(encoder, p, device_.CreateBindGroup(&bd), dst, true);
  } else {   // 1:1 texture copy of a format the window does not convert: the texels as they are
    wgpu::TexelCopyTextureInfo from{.texture = efb.color, .origin = {r.x, r.y, 0}};
    wgpu::TexelCopyTextureInfo to{.texture = dst};
    wgpu::Extent3D size{r.width, r.height, 1};
    encoder.CopyTextureToTexture(&from, &to, &size);
  }
  bool captured = true;
  capture(encoder, c, efb, keep, error, captured);   // (with capture on; before the clear)
  if (!captured) return false;
  // A display copy ends the packet's frame, so its clear would change nothing anyone sees (the window clears after a
  // display copy only when it keeps the EFB between frames).
  if (!display) clear(encoder, c, efb, r, keep);
  return true;
}

}  // namespace eop::gx_copy
