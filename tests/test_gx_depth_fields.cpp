// SPDX-License-Identifier: GPL-3.0-only
// The 16-bit depth of an RGB565_Z16 EFB (PE control BP 0x43: pixel format 2, depth format zcmode in bits 3-5).
// Blocks of 48 x 48 px; in each, draw A (red) sets the depth with compare ALWAYS, then draw B (green) is tested
// against it with a compare: the block is green where B passes. A clear case clears the block (blue) to a depth
// by a copy with the clear bit instead of draw A. The depths are exact: both draws replace their depth by the z
// texture's bias (BP 0xF4/0xF5, op replace, a texture of zeros). The raster cases use flat quads' own depth,
// chosen mid-class.
//   The depths sit at the edges of the format's classes, the depths one code holds: B and A in one class, so a
//   24-bit compare differs from a 16-bit one; B and A in neighbouring classes, so both agree. Expected outcomes
//   compare the codes, computed here from the definitions:
//   - linear: z >> 8 (Nintendo US6618048);
//   - 14e2 (near) and 13e3 (mid): US6618048's tables, the exponent and shift chosen by the depth's top bits;
//   - 12e4 (far): Dolphin's CompressZ16 (a leading-ones exponent of at most 12, 12 mantissa bits),
//   reverse-engineered
//     from SDK code, not hardware-tested.
#include <providence/eop.h>
#include "gx_test_fifo.hpp"
#include <providence/gx_frame.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {
using U = std::uint32_t;
using Bytes = std::vector<unsigned char>;
struct Rgb {
  unsigned r, g, b;
};
constexpr unsigned kWidth = 640, kHeight = 480, kBlock = 48, kPitch = 52, kCols = 12;
constexpr U kRamBase = 0x00100000, kTex = 0x0000, kCopyDest = 0x0100, kRamBytes = 0x1400;
constexpr Rgb kRed{255, 0, 0}, kGreen{0, 255, 0}, kBlue{0, 0, 255};

void be32(Bytes &b, U v) {
  for (int bit : {24, 16, 8, 0})
    b.push_back(static_cast<unsigned char>(v >> bit));
}
void be16(Bytes &b, unsigned v) {
  b.push_back(static_cast<unsigned char>(v >> 8));
  b.push_back(static_cast<unsigned char>(v));
}
void real(Bytes &b, float f) {
  U bits;
  std::memcpy(&bits, &f, 4);
  be32(b, bits);
}
float nx(float x) { return x / 320.f - 1.f; }
float ny(float y) { return 1.f - y / 240.f; }

struct Fifo {
  Bytes bytes;
  void bp(U reg, U value) {
    bytes.push_back(0x61);
    be32(bytes, (reg << 24) | (value & 0xFFFFFFu));
  }
  void cp(unsigned char reg, U value) {
    bytes.push_back(8);
    bytes.push_back(reg);
    be32(bytes, value);
  }
  void xf(U reg, U count) {
    bytes.push_back(0x10);
    be32(bytes, ((count - 1) << 16) | reg);
  }
  void word(U v) { be32(bytes, v); }
  void f(float v) { real(bytes, v); }
  void quad(float x0, float y0, float x1, float y1, float z, U rgba) {
    bytes.push_back(0x90);
    be16(bytes, 6);
    const float xs[6] = {x0, x1, x1, x0, x1, x0}, ys[6] = {y0, y0, y1, y0, y1, y1};
    const float ss[6] = {0, 1, 1, 0, 1, 0}, ts[6] = {0, 0, 1, 0, 1, 1};
    for (int i = 0; i < 6; ++i) {
      f(nx(xs[i]));
      f(ny(ys[i]));
      f(z);
      word(rgba);
      f(ss[i]);
      f(ts[i]);
    }
  }
};

// The 16-bit code of a 24-bit depth (format 0 linear, 1 14e2, 2 13e3, 3 12e4), from the definitions as tables.
U code(U z, unsigned format) {
  z &= 0xFFFFFFu;
  if (format == 0)
    return z >> 8;
  if (format == 1) { // 14e2: z[23:21] picks the exponent and shift (US6618048)
    const U top = z >> 21;
    const unsigned e = top <= 3 ? 0 : top <= 5 ? 1 : top == 6 ? 2 : 3, s = top <= 3 ? 9 : top <= 5 ? 8 : 7;
    return (U(e) << 14) | ((z >> s) & 0x3FFFu);
  }
  if (format == 2) { // 13e3: z[23:17] (US6618048)
    const U top = z >> 17;
    static const U lo[8] = {0x00, 0x40, 0x60, 0x70, 0x78, 0x7C, 0x7E, 0x7F};
    static const unsigned shift[8] = {10, 9, 8, 7, 6, 5, 4, 4};
    unsigned e = 0;
    while (e < 7 && top >= lo[e + 1])
      ++e;
    return (U(e) << 13) | ((z >> shift[e]) & 0x1FFFu);
  }
  // 12e4 (Dolphin's CompressZ16): the leading ones (at most 12), the zero after them skipped below the cap, 12
  // bits
  unsigned ones = 0;
  while (ones < 12 && ((z >> (23 - ones)) & 1u))
    ++ones;
  const unsigned s = ones < 12 ? 24 - (ones + 1) - 12 : 0;
  return (U(ones) << 12) | ((z >> s) & 0xFFFu);
}
// The class of a depth: the lowest and highest depths with its code.
void bounds(U z, unsigned format, U *lo, U *hi) {
  const U c = code(z, format);
  U a = z, b = z;
  while (a > 0 && code(a - 1, format) == c)
    --a;
  while (b < 0xFFFFFFu && code(b + 1, format) == c)
    ++b;
  *lo = a, *hi = b;
}
bool passes(unsigned func, U b, U a) { // GX compare: B (new) against A (stored)
  switch (func) {
  case 0:
    return false;
  case 1:
    return b < a;
  case 2:
    return b == a;
  case 3:
    return b <= a;
  case 4:
    return b > a;
  case 5:
    return b != a;
  case 6:
    return b >= a;
  default:
    return true;
  }
}
} // namespace

static int test_depth(EopContext *ctx, unsigned scale, const std::string &fmt) {
  unsigned format, zcmode;
  bool z16;
  if (fmt == "linear")
    format = 0, zcmode = 0, z16 = true;
  else if (fmt == "near")
    format = 1, zcmode = 1, z16 = true;
  else if (fmt == "mid")
    format = 2, zcmode = 2, z16 = true;
  else if (fmt == "far")
    format = 3, zcmode = 3, z16 = true;
  else if (fmt == "z24-equal")
    format = 0, zcmode = 0, z16 = false;
  else if (fmt == "z24-near")
    format = 1, zcmode = 1, z16 = false;
  else if (fmt == "inv-near")
    format = 1, zcmode = 5, z16 = false; // (not defined: 24-bit)
  else {
    std::fprintf(stderr, "unknown format %s\n", fmt.c_str());
    return 2;
  }
  const U pe = (z16 || fmt == "inv-near" ? 2u : 0u) | (zcmode << 3);

  // Anchors: a depth in each exponent range of the format (its top bits), with mantissa bits set.
  std::vector<U> anchors;
  const unsigned ranges = format == 0 ? 4 : format == 1 ? 4 : format == 2 ? 8 : 13;
  for (unsigned n = 0; n < ranges; ++n) {
    U z = format == 0 ? (0x123456u + n * 0x3A5C3Fu)
                      : (n ? ((0xFFFFFFu << (24 - n)) & 0xFFFFFFu) : 0u); // n leading ones
    if (format != 0)
      z |= (0x5A5A5Au >> (n + 1)) & (0xFFFFFFu >> (n + 1)); // then a zero, then bits
    anchors.push_back(z & 0xFFFFFFu);
  }

  Bytes ram(kRamBytes, 0); // the z texture: an I8 4 x 4 of zeros (one 8 x 4 tile)
  Fifo q;
  q.cp(0x30, 60u << 6);
  q.cp(0x40, 0);
  q.cp(0x50, 0x2200);
  q.cp(0x60, 1);
  q.cp(0x70, 1u | (4u << 1) | (1u << 13) | (5u << 14) | (1u << 21) | (4u << 22));
  q.cp(0x80, 0);
  q.cp(0x90, 0);
  q.xf(0, 12);
  for (unsigned i = 0; i < 12; ++i)
    q.f(i % 5 == 0 ? 1.f : 0.f);
  q.xf(0x1008, 2);
  q.word(1);
  q.word(1);
  q.xf(0x100e, 4);
  q.word(1);
  q.word(0);
  q.word(1);
  q.word(0);
  q.xf(0x1018, 2);
  q.word(60u << 6);
  q.word(0);
  q.xf(0x101a, 6);
  q.f(320);
  q.f(-240);
  q.f(16777215);
  q.f(662);
  q.f(582);
  q.f(16777215);
  q.xf(0x1020, 7);
  q.f(1);
  q.f(0);
  q.f(1);
  q.f(0);
  q.f(-1);
  q.f(0);
  q.word(1);
  q.xf(0x103f, 1);
  q.word(1);
  q.xf(0x1040, 1);
  q.word(5u << 7);
  q.xf(0x1050, 1);
  q.word(61);
  q.bp(0x00, 0x11);
  q.bp(0x41, 0x18);
  q.bp(0x43, pe);
  q.bp(0x20, (342u << 12) | 342u);
  q.bp(0x21, ((342 + kWidth - 1) << 12) | (342 + kHeight - 1));
  q.bp(0x59, (171u << 10) | 171u);
  q.bp(0xf6, 4);
  q.bp(0xf7, 14); // swap table 0: R G B A
  q.bp(0xf3, 0x3f0000);
  // background: black, depth untouched
  q.bp(0x40, 0);
  q.bp(0xF5, 0);
  q.bp(0x28, 0x3Fu | (0x3Fu << 12));
  q.bp(0xc0, 0x08fffa);
  q.bp(0xc1, 0x08ffd0);
  q.quad(0, 0, kWidth, kHeight, 0.f, 0x000000ffu);
  // map 0: the z texture (I8 4 x 4 zeros), clamp, nearest; the TEV reads it, the colour is the rasterised one
  q.bp(0x80, 0);
  q.bp(0x84, 0);
  q.bp(0x88, 3u | (3u << 10) | (1u << 20));
  q.bp(0x8C, (3u << 15) | (3u << 18));
  q.bp(0x90, (0x4000u >> 5) | (3u << 15) | (3u << 18));
  q.bp(0x94, (kRamBase + kTex) >> 5);
  q.bp(0x30, 3);
  q.bp(0x31, 3);
  q.bp(0x28, 0x40u | (0x3Fu << 12)); // TEV stage 0: map 0, texcoord 0, colour channel 0
  auto zmode = [&](unsigned func, bool update) { q.bp(0x40, 1u | (func << 1) | (update ? 1u << 4 : 0u)); };
  auto ztex = [&](U z) {
    q.bp(0xF4, z & 0xFFFFFFu);
    q.bp(0xF5, 2u << 2);
  }; // op replace, format U8: z = the bias

  struct Site {
    unsigned x, y;
    Rgb c;
  };
  std::vector<Site> sites;
  unsigned block = 0, same = 0, across = 0, raster = 0, clears = 0;
  auto place = [&](unsigned *x, unsigned *y) {
    *x = 4 + (block % kCols) * kPitch;
    *y = 16 + (block / kCols) * kPitch;
    ++block;
  };
  // The outcome the hardware's compare gives (the codes), or a 24-bit one where the EFB keeps 24 bits.
  auto expect = [&](unsigned func, U zb, U za) {
    return z16 ? passes(func, code(zb, format), code(za, format)) : passes(func, zb, za);
  };
  auto pair = [&](U za, U zb, unsigned func) {
    unsigned x, y;
    place(&x, &y);
    zmode(7, true);
    ztex(za);
    q.quad(float(x), float(y), float(x + kBlock), float(y + kBlock), 0.f, 0xff0000ffu);
    zmode(func, true);
    ztex(zb);
    q.quad(float(x), float(y), float(x + kBlock), float(y + kBlock), 0.f, 0x00ff00ffu);
    sites.push_back({x + kBlock / 2, y + kBlock / 2, expect(func, zb, za) ? kGreen : kRed});
  };
  auto clear_case = [&](U zc, U zb, unsigned func) {
    zmode(7, true); // The initial background draw disabled depth updates, including clears.
    unsigned x, y;
    place(&x, &y);
    q.bp(0x4F, 0xFF00u | 0u);
    q.bp(0x50, 0x0000u | 255u);
    q.bp(0x51, zc); // blue, alpha 255; depth zc
    q.bp(0x49, x | (y << 10));
    q.bp(0x4A, (kBlock - 1) | ((kBlock - 1) << 10));
    q.bp(0x4B, (kRamBase + kCopyDest) >> 5);
    q.bp(0x4D, kBlock / 4);                  // RGB565: 4 x 4 tiles of 32 bytes
    q.bp(0x52, 3u | (4u << 4) | (1u << 11)); // texture copy (RGB565) with clear
    zmode(func, true);
    ztex(zb);
    q.quad(float(x), float(y), float(x + kBlock), float(y + kBlock), 0.f, 0x00ff00ffu);
    sites.push_back({x + kBlock / 2, y + kBlock / 2, expect(func, zb, zc) ? kGreen : kBlue});
    ++clears;
  };
  if (fmt == "z24-equal") {
    // Compare a Z-texture fragment with the exact same 24-bit code, first
    // from an EFB clear and then from a draw. Include both sides of 0x800000.
    anchors.clear();
    for (U z : {0x000001u, 0x0f0f0fu, 0x3fffffu, 0x7fffffu, 0x800001u, 0xa5a5a5u, 0xc00000u, 0xe12345u,
                0xfffff0u, 0xfffffeu}) {
      clear_case(z, z, 2);
      clear_case(z, z, 1);
      pair(z, z, 2);
      same += 3;
    }
  }
  for (const U z : anchors) {
    U lo, hi;
    bounds(z, format, &lo, &hi);
    if (hi > lo) {           // one class: a 24-bit compare and the codes disagree
      pair(hi, lo, 1);       // LESS: B below A in A's class
      pair(lo, hi, 3);       // LEQUAL: B above A in A's class
      pair(lo, lo + 1, 4);   // GREATER: B one above A in A's class
      pair(hi, lo, 2);       // EQUAL: the same code
      clear_case(hi, lo, 1); // LESS against a clear of the same class
      same += 5;
    }
    if (lo > 0) {
      pair(lo, lo - 1, 1);
      ++across;
    } // LESS: B in the class below: both agree
    if (hi < 0xFFFFFFu) {
      pair(hi, hi + 1, 4);
      ++across;
    } // GREATER: B in the class above
  }
  // Raster cases: flat quads with their own depth (z24 = (2^24 - 1)(1 - z)), mid-class, 40 units apart, LESS.
  q.bp(0xF5, 0);
  q.bp(0x28, 0x3Fu | (0x3Fu << 12));
  for (const U z : anchors) {
    U lo, hi;
    bounds(z, format, &lo, &hi);
    if (hi - lo < 255)
      continue; // a class of at least 256 depths: the quads' float depth stays inside it
    const U mid = lo + (hi - lo) / 2, za = mid + 20, zb = mid - 20;
    unsigned x, y;
    place(&x, &y);
    const float fa = 1.f - float(za) / 16777215.f, fb = 1.f - float(zb) / 16777215.f;
    zmode(7, true);
    q.quad(float(x), float(y), float(x + kBlock), float(y + kBlock), fa, 0xff0000ffu);
    zmode(1, true);
    q.quad(float(x), float(y), float(x + kBlock), float(y + kBlock), fb, 0x00ff00ffu);
    sites.push_back({x + kBlock / 2, y + kBlock / 2, expect(1, zb, za) ? kGreen : kRed});
    ++raster;
  }
  q.bp(0x40, 0);
  q.bp(0x49, 0);
  q.bp(0x4a, ((kHeight - 1) << 10) | (kWidth - 1));
  q.bp(0x4b, 0x8000);
  q.bp(0x4d, kWidth * 2 / 32);
  q.bp(0x4e, 256);
  q.bp(0x52, 1u << 14);
  if (16 + ((block + kCols - 1) / kCols) * kPitch > kHeight) {
    std::fprintf(stderr, "too many blocks: %u\n", block);
    return 1;
  }

  unsigned char header[EOP_GX_HEADER_BYTES]{};
  std::memcpy(header, EOP_GX_MAGIC, 8);
  auto le = [&](unsigned at, U v) {
    for (int i = 0; i < 4; ++i)
      header[at + i] = static_cast<unsigned char>(v >> (8 * i));
  };
  le(8, EOP_GX_VERSION);
  le(12, static_cast<U>(q.bytes.size()));
  le(16, kRamBase);
  le(20, kRamBytes);
  Bytes data(header, header + sizeof header);
  data.insert(data.end(), q.bytes.begin(), q.bytes.end());
  data.insert(data.end(), ram.begin(), ram.end());
  std::vector<unsigned char> picture(size_t(kWidth) * kHeight * scale * scale * 4);
  unsigned w = 0, h = 0;
  if (!eop_submit(ctx, data.data(), data.size()) ||
      !eop_read_rgba8(ctx, picture.data(), picture.size(), &w, &h) || w != kWidth * scale ||
      h != kHeight * scale) {
    std::fprintf(stderr, "Z16 %s submit or read failed. %s\n", fmt.c_str(), eop_last_error());
    return 1;
  }
  unsigned bad = 0;
  for (const auto &site : sites) {
    unsigned x = site.x * scale + scale / 2, y = site.y * scale + scale / 2;
    const unsigned char *p = picture.data() + (y * w + x) * 4;
    if (p[0] != site.c.r || p[1] != site.c.g || p[2] != site.c.b || p[3] != 255)
      ++bad;
  }
  std::printf("%s %ux, %u class ties, %u class edges, %u raster, %u clears, %u failures\n", fmt.c_str(), scale,
              same, across, raster, clears, bad);
  return bad ? 1 : 0;
}

static int fields(EopContext *ctx, unsigned scale) {
  GcFifo fifo;
  fifo.setup(480, 582.f);
  fifo.set_untextured();
  constexpr uint32_t bg = 0x102030ff, red = 0xda2438ff, green = 0x28d47cff, blue = 0x1443c7ff;
  auto band = [&](unsigned x, uint32_t color, float depth = .5f) {
    fifo.quad_ndc(float(x) / 320.f - 1.f, -1.f, float(x + 128u) / 320.f - 1.f, 1.f, color, -depth);
  };
  fifo.quad_ndc(-1, -1, 1, 1, bg);
  fifo.bp(0x44, 2);
  band(0, red);
  fifo.bp(0x44, 1);
  band(128, green);
  fifo.bp(0x44, 0);
  band(256, blue);
  fifo.bp(0x44, 3);
  band(384, red);
  // The odd field must not inherit depth written only to the even field.
  fifo.bp(0x44, 2);
  fifo.bp(0x40, 0x1f);
  band(512, blue, .75f);
  fifo.bp(0x44, 3);
  fifo.bp(0x40, 0x07);
  band(512, green, .5f);
  fifo.bp(0x40, 0);
  fifo.bp(0x44, 1);
  fifo.bp(0x20, ((388 + 342) << 12) | (41 + 342));
  fifo.bp(0x21, ((508 + 341) << 12) | (203 + 341));
  band(384, blue);
  // A masked update changes only the even bit. Both fields must now pass.
  fifo.bp(0x20, ((262 + 342) << 12) | (12 + 342));
  fifo.bp(0x21, ((378 + 341) << 12) | (80 + 341));
  fifo.bp(0xfe, 2);
  fifo.bp(0x44, 2);
  band(256, blue);
  fifo.display_copy(kHeight);
  const auto packet = fifo.seal();
  std::vector<unsigned char> picture(size_t(kWidth) * kHeight * scale * scale * 4);
  unsigned w = 0, h = 0;
  if (!eop_submit(ctx, packet.data(), packet.size()) ||
      !eop_read_rgba8(ctx, picture.data(), picture.size(), &w, &h) || w != kWidth * scale ||
      h != kHeight * scale) {
    std::fprintf(stderr, "Field mask failed. %s\n", eop_last_error());
    return 1;
  }
  unsigned bad = 0;
  for (unsigned row = 0; row < h; ++row)
    for (unsigned col = 0; col < w; ++col) {
      unsigned x = col / scale, y = row / scale;
      uint32_t want = bg;
      if (x < 128)
        want = y % 2 ? bg : red;
      else if (x < 256)
        want = y % 2 ? green : bg;
      else if (x < 384)
        want = x >= 262 && x < 378 && y >= 12 && y < 80 ? blue : bg;
      else if (x < 512)
        want = x >= 388 && x < 508 && y >= 41 && y < 203 && y % 2 ? blue : red;
      else
        want = y % 2 ? green : blue;
      const auto *p = picture.data() + (row * w + col) * 4;
      const uint32_t got = uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
      if (got != want)
        ++bad;
    }
  std::printf("Field mask %ux, %u of %u pixels differ\n", scale, bad, w * h);
  return bad != 0;
}

// Games draw one mesh in several passes, an untextured one and a textured one, and compare their depths. Both must
// compute the same position: a pass drawn over the other with LEQUAL covers it completely, whichever comes first.
// Tilted quads, because a shift of a fraction of a pixel changes the depth only where the surface has a slope.
static int passes_match(EopContext *ctx, unsigned scale) {
  constexpr U kBase = 0x00100000;
  constexpr unsigned kSize = 40, kBlocksX = 12, kBlocksY = 8, kStep = 52;
  GcFifo fifo;
  fifo.setup(kHeight, 582.f);
  fifo.ram.assign(0x1000, 0); // map 0: an I8 texture of zeros; the TEV passes the rasterised colour
  fifo.ram_base = kBase;
  fifo.xf(0x1012, 1); // post-transform texture matrices on, as the SDK sets them
  fifo.be32(1);
  fifo.xf(0x500 + 61 * 4, 12);
  for (unsigned i = 0; i < 12; ++i)
    fifo.f32(i % 5 == 0 ? 1.f : 0.f);
  fifo.bp(0x80, 0);
  fifo.bp(0x84, 0);
  fifo.bp(0x88, 3u | (3u << 10) | (1u << 20));
  fifo.bp(0x94, kBase >> 5);
  fifo.bp(0x30, 3);
  fifo.bp(0x31, 3);
  auto textured = [&](bool on) {
    fifo.set_untextured();
    if (!on)
      return;
    fifo.xf(0x103F, 1);
    fifo.be32(1);
    fifo.xf(0x1040, 1);
    fifo.be32(4); // from the position, three components
    fifo.xf(0x1050, 1);
    fifo.be32(61);
    fifo.bp(0x00, 0x11);
    fifo.bp(0x28, 0x40);
  };
  auto tilted = [&](unsigned x, unsigned y, float dx, float dy, U rgba) {
    const float px[6] = {0, 1, 1, 0, 1, 0}, py[6] = {0, 0, 1, 0, 1, 1};
    fifo.buf.push_back(0x90);
    fifo.buf.push_back(0);
    fifo.buf.push_back(6);
    for (int i = 0; i < 6; ++i) {
      fifo.f32(nx(float(x) + px[i] * kSize));
      fifo.f32(ny(float(y) + py[i] * kSize));
      fifo.f32(-.5f + (px[i] - .5f) * dx + (py[i] - .5f) * dy);
      fifo.be32(rgba);
    }
  };
  constexpr U bg = 0x000000ff, red = 0xff0000ff, green = 0x00ff00ff;
  textured(false);
  fifo.quad_ndc(-1, -1, 1, 1, bg);
  fifo.bp(0x40, 0x17); // LEQUAL, write
  for (unsigned order = 0; order < 2; ++order)
    for (unsigned pass = 0; pass < 2; ++pass) {
      textured((pass ^ order) != 0);
      for (unsigned row = order; row < kBlocksY; row += 2)
        for (unsigned col = 0; col < kBlocksX; ++col) {
          const float dx = (float(col) - 5.5f) * .08f, dy = (float(row) - 3.5f) * .1f;
          tilted(4 + col * kStep, 16 + row * kStep, dx, dy, pass ? green : red);
        }
    }
  fifo.bp(0x40, 0);
  fifo.display_copy(kHeight);
  const auto packet = fifo.seal();
  std::vector<unsigned char> picture(size_t(kWidth) * kHeight * scale * scale * 4);
  unsigned w = 0, h = 0;
  if (!eop_submit(ctx, packet.data(), packet.size()) ||
      !eop_read_rgba8(ctx, picture.data(), picture.size(), &w, &h) || w != kWidth * scale ||
      h != kHeight * scale) {
    std::fprintf(stderr, "Two passes failed. %s\n", eop_last_error());
    return 1;
  }
  size_t first = 0, second = 0;
  for (size_t i = 0; i < size_t(w) * h; ++i) {
    const auto *p = picture.data() + i * 4;
    first += p[0] != 0;
    second += p[1] == 255 && p[0] == 0;
  }
  const size_t want = size_t(kBlocksX) * kBlocksY * kSize * kSize * scale * scale;
  std::printf("Two passes %ux, %zu of %zu pixels from the second pass, %zu left from the first\n", scale, second,
              want, first);
  return first != 0 || second != want;
}

// The console fills each pixel whose center a rectangle covers. At a raised internal resolution an edge in the outermost
// pixel of the drawing area must reach the area's border, or a strip of the old picture stays there and is copied into
// a texture made from that corner. RenderWare's own wipe of a 128 x 128 shadow texture is the first case: moved by half
// a pixel, under a projection of 639 x 527 units. Edges inside the area stay where they are.
static int border_edges(EopContext *ctx, unsigned scale) {
  constexpr U old_picture = 0x131a42ff, paint = 0xffffffff;
  constexpr double kCenter = 1. / 12.; // the console samples at 7/12 of a pixel
  struct Case {
    float x0, y0, x1, y1;
    bool blended;
  };
  const Case cases[] = {
      {.5f * 640 / 639, .5f * 528 / 527, 128.5f * 640 / 639, 128.5f * 528 / 527, false},
      {160, 8, 224, 72, false}, // on whole pixels, inside
      {240.3f, 8.8f, 300.8f, 71.3f, false},
      {320.5f, 8.5f, 384.5f, 72.5f, true},
      {500.3f, 400.2f, 639.7f, 479.8f, false}, // the far corner
      {200.5f, 440.5f, 300.5f, 480.5f, true},  // on the lower border only
  };
  GcFifo fifo;
  fifo.setup(kHeight, 582.f);
  fifo.xf(0x1012, 1); // the pixel-center correction on, as the SDK sets it
  fifo.be32(1);
  fifo.set_untextured();
  fifo.quad_ndc(-1.1f, -1.1f, 1.1f, 1.1f, old_picture);
  for (const auto &c : cases) {
    fifo.bp(0x41, c.blended ? 0x18u | 1u | 1u << 5 | 1u << 8 : 0x18u);
    fifo.quad_ndc(nx(c.x0), ny(c.y1), nx(c.x1), ny(c.y0), paint);
  }
  fifo.bp(0x41, 0x18);
  fifo.display_copy(kHeight);
  const auto packet = fifo.seal();
  std::vector<unsigned char> picture(size_t(kWidth) * kHeight * scale * scale * 4);
  unsigned w = 0, h = 0;
  if (!eop_submit(ctx, packet.data(), packet.size()) ||
      !eop_read_rgba8(ctx, picture.data(), picture.size(), &w, &h) || w != kWidth * scale ||
      h != kHeight * scale) {
    std::fprintf(stderr, "Border edges failed. %s\n", eop_last_error());
    return 1;
  }
  // Each edge in console pixels. In the outermost pixel of the picture, when it covers that pixel's center, it lies on
  // the border at every raised resolution.
  const auto first = [&](double at) {
    at -= kCenter;
    return scale > 1 && at > 0 && at <= .5 ? 0. : at;
  };
  const auto last = [&](double at, unsigned size) {
    at -= kCenter;
    return scale > 1 && at < size && at > size - .5 ? double(size) : at;
  };
  size_t unfilled = 0, spilled = 0;
  for (unsigned row = 0; row < h; ++row)
    for (unsigned col = 0; col < w; ++col) {
      const double x = (col + .5) / scale, y = (row + .5) / scale;
      bool want = false;
      for (const auto &c : cases)
        want |= x >= first(c.x0) && x < last(c.x1, kWidth) && y >= first(c.y0) && y < last(c.y1, kHeight);
      const bool got = picture[(size_t(row) * w + col) * 4] == 255;
      unfilled += want && !got;
      spilled += got && !want;
    }
  std::printf("Border edges %ux, %zu pixels of the old picture left, %zu filled outside\n", scale, unfilled, spilled);
  return unfilled || spilled;
}

// A background made of two blended pictures side by side, moved by half a pixel: both reach the border, and where they
// meet no pixel is blended twice or left out.
static int background(EopContext *ctx, unsigned scale) {
  constexpr U kBase = 0x00100000;
  GcFifo fifo;
  fifo.setup(kHeight, 582.f);
  fifo.ram.assign(0x1000, 0x80); // map 0: an I8 texture, colour and alpha 128 everywhere
  fifo.ram_base = kBase;
  fifo.xf(0x1012, 1); // post-transform texture matrices on, as the SDK sets them
  fifo.be32(1);
  fifo.xf(0x500 + 61 * 4, 12);
  for (unsigned i = 0; i < 12; ++i)
    fifo.f32(i % 5 == 0 ? 1.f : 0.f);
  fifo.bp(0x80, 0);
  fifo.bp(0x84, 0);
  fifo.bp(0x88, 3u | (3u << 10) | (1u << 20));
  fifo.bp(0x94, kBase >> 5);
  fifo.bp(0x30, 3);
  fifo.bp(0x31, 3);
  fifo.set_untextured();
  fifo.quad_ndc(-1.1f, -1.1f, 1.1f, 1.1f, 0xffffffff);
  fifo.xf(0x103F, 1);
  fifo.be32(1);
  fifo.xf(0x1040, 1);
  fifo.be32(4); // from the position, three components
  fifo.xf(0x1050, 1);
  fifo.be32(61);
  fifo.bp(0x00, 0x11);
  fifo.bp(0x28, 0x40);
  fifo.bp(0xC0, 0x08FFF8); // the texture's colour and alpha
  fifo.bp(0xC1, 0x08FFC0);
  fifo.bp(0x41, 0x18u | 1u | 5u << 5 | 4u << 8); // source alpha, one minus source alpha
  fifo.quad_ndc(nx(.5f), ny(480.5f), nx(320.5f), ny(.5f), 0xffffffff);
  fifo.quad_ndc(nx(320.5f), ny(480.5f), nx(640.5f), ny(.5f), 0xffffffff);
  fifo.bp(0x41, 0x18);
  fifo.display_copy(kHeight);
  const auto packet = fifo.seal();
  std::vector<unsigned char> picture(size_t(kWidth) * kHeight * scale * scale * 4);
  unsigned w = 0, h = 0;
  if (!eop_submit(ctx, packet.data(), packet.size()) ||
      !eop_read_rgba8(ctx, picture.data(), picture.size(), &w, &h) || w != kWidth * scale ||
      h != kHeight * scale) {
    std::fprintf(stderr, "Background failed. %s\n", eop_last_error());
    return 1;
  }
  const unsigned want = picture[(size_t(h / 2) * w + w / 4) * 4];
  size_t wrong = 0;
  for (size_t i = 0; i < size_t(w) * h; ++i)
    wrong += picture[i * 4] != want;
  std::printf("Background %ux of %u, %zu pixels differ\n", scale, want, wrong);
  return wrong != 0 || want < 185 || want > 197;
}

// A fade darkens the whole picture, also when it is moved by half a pixel: no row or column may stay as it was.
static int fade(EopContext *ctx, unsigned scale) {
  GcFifo fifo;
  fifo.setup(kHeight, 582.f);
  fifo.xf(0x1012, 1);
  fifo.be32(1);
  fifo.set_untextured();
  fifo.quad_ndc(-1.1f, -1.1f, 1.1f, 1.1f, 0xffffffff);
  fifo.bp(0x41, 0x18u | 1u | 5u << 5 | 4u << 8); // source alpha, one minus source alpha
  fifo.quad_ndc(nx(.5f), ny(480.5f), nx(640.5f), ny(.5f), 0x00000080);
  fifo.bp(0x41, 0x18);
  fifo.display_copy(kHeight);
  const auto packet = fifo.seal();
  std::vector<unsigned char> picture(size_t(kWidth) * kHeight * scale * scale * 4);
  unsigned w = 0, h = 0;
  if (!eop_submit(ctx, packet.data(), packet.size()) ||
      !eop_read_rgba8(ctx, picture.data(), picture.size(), &w, &h) || w != kWidth * scale ||
      h != kHeight * scale) {
    std::fprintf(stderr, "Fade failed. %s\n", eop_last_error());
    return 1;
  }
  const unsigned want = picture[(size_t(h / 2) * w + w / 2) * 4];
  size_t left = 0;
  for (size_t i = 0; i < size_t(w) * h; ++i)
    left += picture[i * 4] != want;
  std::printf("Fade %ux to %u, %zu pixels not faded\n", scale, want, left);
  return left != 0 || want < 120 || want > 135;
}

int main() {
  int failed = 0;
  for (unsigned scale : {1u, 2u, 3u, 5u, 8u}) {
    EopContext *ctx = eop_open("gc", scale);
    if (!ctx) {
      std::fprintf(stderr, "%s\n", eop_last_error());
      return 1;
    }
    failed += border_edges(ctx, scale);
    failed += background(ctx, scale);
    failed += fade(ctx, scale);
    eop_close(ctx);
  }
  for (unsigned scale : {1u, 2u, 3u}) {
    EopContext *ctx = eop_open("gc", scale);
    if (!ctx) {
      std::fprintf(stderr, "%s\n", eop_last_error());
      return 1;
    }
    failed += passes_match(ctx, scale);
    failed += fields(ctx, scale);
    if (scale < 3) {
      // Revisit the first compression mode on the same context to detect
      // accidental pipeline reuse after switching Z formats.
      for (const char *name : {"linear", "near", "mid", "far", "z24-near", "z24-equal", "inv-near", "linear"})
        failed += test_depth(ctx, scale, name);
      failed += fields(ctx, scale);
    }
    eop_close(ctx);
  }
  return failed != 0;
}
