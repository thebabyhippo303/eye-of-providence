// SPDX-License-Identifier: GPL-3.0-only
// What a texture map samples also changes when only its TMEM registers do; a draw keeps the texels TMEM held when it was
// made; a coordinate counts in the texels its scale register says, not always in those of the map; and a 2D piece that
// shows its repeating map texel by texel keeps that map's other edge out of its own.
#include "gx_test_fifo.hpp"
#include <providence/eop.h>
#include <cstdio>
#include <vector>

namespace {
constexpr unsigned kRam = 0x00400000;          // three RGBA8 tiles, 64 bytes each: red, green, and red beside blue
constexpr uint32_t red = 0xd53b28ffu, green = 0x2dce71ffu, blue = 0x2244deffu, grey = 0x808080ffu;
constexpr unsigned kEven = 0x3000, kOdd = 0x7000;   // TMEM lines of 32 bytes

void tile(std::vector<uint8_t>& ram, uint32_t left, uint32_t right) {
  uint8_t t[64];
  for (unsigned i = 0; i < 16; ++i) {
    const uint32_t c = (i & 3u) < 2u ? left : right;
    t[2 * i] = uint8_t(c); t[2 * i + 1] = uint8_t(c >> 24);
    t[32 + 2 * i] = uint8_t(c >> 16); t[33 + 2 * i] = uint8_t(c >> 8);
  }
  ram.insert(ram.end(), t, t + 64);
}

// TEV and texgen for a quad that shows map 0 as it is
void textured(GcFifo& f) {
  f.cp(0x60, 1);
  f.cp(0x70, 0x16009u | (1u << 21) | (4u << 22));
  f.xf(0x001e, 12);
  for (unsigned i = 0; i < 12; ++i) f.f32(i % 5 == 0 ? 1.f : 0.f);
  f.xf(0x1018, 2); f.be32(30u << 6); f.be32(0);
  f.xf(0x103f, 1); f.be32(1);
  f.xf(0x1040, 1); f.be32(5u << 7);
  f.bp(0x00, 0x11); f.bp(0x28, 0x40); f.bp(0xc0, 0x08fff8); f.bp(0xc1, 0x08ffc0);
  f.bp(0x80, 1u | (1u << 2)); f.bp(0x84, 0);   // repeat, nearest, one level
}
void scale(GcFifo& f, unsigned texels) { f.bp(0x30, texels - 1); f.bp(0x31, texels - 1); }
void quad(GcFifo& f, unsigned x, unsigned y = 80, unsigned w = 64, unsigned h = 64) {
  f.buf.insert(f.buf.end(), {0x90, 0, 6});
  for (unsigned i : {0u, 1u, 3u, 0u, 3u, 2u}) {
    f.f32((x + ((i & 1) ? w : 0)) / 320.f - 1.f);
    f.f32(1.f - (y + ((i & 2) ? h : 0)) / 240.f);
    f.f32(-0.5f);
    f.be32(0xffffffffu);
    f.f32(float(i & 1)); f.f32(float(i >> 1));
  }
}
void preload(GcFifo& f, unsigned tile_index, unsigned line) {   // GXPreLoadEntireTexture of one RGBA8 tile
  f.bp(0x60, (kRam + 64u * tile_index) >> 5); f.bp(0x61, kEven + line); f.bp(0x62, kOdd + line); f.bp(0x63, 1u | (3u << 15));
}

std::vector<uint8_t> packet() {
  GcFifo f;
  f.ram_base = kRam;
  tile(f.ram, red, red); tile(f.ram, green, green); tile(f.ram, blue, blue); tile(f.ram, red, blue);
  f.setup(480, 582.f);
  f.set_untextured();
  f.quad_ndc(-1, -1, 1, 1, grey);
  preload(f, 1, 0); preload(f, 2, 1);
  textured(f); scale(f, 4);
  f.bp(0x8c, kEven | (1u << 21)); f.bp(0x90, kOdd);                          // map 0 reads TMEM: the green tile
  f.bp(0x88, 3u | (3u << 10) | (6u << 20)); f.bp(0x94, kRam >> 5);
  quad(f, 64);
  f.bp(0x8c, 0); quad(f, 160);                                               // now RAM, same size and address: the red tile
  f.bp(0x8c, (kEven + 1u) | (1u << 21)); f.bp(0x90, kOdd + 1u); quad(f, 256); // TMEM again, other lines: the blue tile
  f.bp(0x8c, 0); f.bp(0x94, (kRam + 192u) >> 5);
  quad(f, 352);                                                              // four texels over the quad
  scale(f, 16); quad(f, 448);                                                // sixteen, by hand: the tile repeats four times
  // a 2D piece of 4x4 pixels with its whole 4x4 map, filtered and set to repeat: red on the left, blue on the right
  scale(f, 4); f.bp(0x80, 1u | (1u << 2) | (1u << 4) | (4u << 5));
  f.bp(0x88, 3u | (3u << 10) | (6u << 20)); f.bp(0x94, (kRam + 64u * 3u) >> 5);
  quad(f, 600, 200, 4, 4);
  f.display_copy(480);
  return f.seal();
}

// A wall of tiles that all went through the same place in TMEM, each loaded, drawn and overwritten by the next one.
constexpr unsigned kCols = 16, kRows = 12, kCellW = 40, kCellH = 40;
uint32_t wall_colour(unsigned i) { return (8u + i) << 24 | (255u - i) << 16 | ((37u * i) & 255u) << 8 | 255u; }
std::vector<uint8_t> wall() {
  GcFifo f;
  f.ram_base = kRam;
  for (unsigned i = 0; i < kCols * kRows; ++i) tile(f.ram, wall_colour(i), wall_colour(i));
  f.setup(480, 582.f);
  f.set_untextured(); textured(f); scale(f, 4);
  for (unsigned i = 0; i < kCols * kRows; ++i) {
    preload(f, i, 0);
    f.bp(0x88, 3u | (3u << 10) | (6u << 20)); f.bp(0x8c, kEven | (1u << 21)); f.bp(0x90, kOdd); f.bp(0x94, (kRam + 64u * i) >> 5);
    quad(f, kCellW * (i % kCols), kCellH * (i / kCols), kCellW, kCellH);
  }
  f.display_copy(480);
  return f.seal();
}
}  // namespace

int main() {
  unsigned bad = 0;
  for (unsigned s : {1u, 2u}) {
    auto* ctx = eop_open("gc", s);
    unsigned width = 0, height = 0;
    std::vector<uint8_t> picture(640 * 480 * s * s * 4);
    const auto draw = [&](const std::vector<uint8_t>& input) {
      if (ctx && eop_submit(ctx, input.data(), input.size()) &&
          eop_read_rgba8(ctx, picture.data(), picture.size(), &width, &height) && width == 640 * s) return true;
      std::fprintf(stderr, "No picture at %ux. %s\n", s, eop_last_error());
      return false;
    };
    const auto expect = [&](const char* what, unsigned x, uint32_t want, unsigned y = 112) {
      const uint8_t* p = picture.data() + 4 * (y * s * width + x * s);
      const uint32_t got = uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
      if (got != want) { ++bad; std::fprintf(stderr, "%ux, %s at %u,%u: wanted %08x, got %08x\n", s, what, x, y, want, got); }
    };
    if (!draw(packet())) return 1;
    expect("preloaded map", 96, green);
    expect("ordinary map after it", 192, red);
    expect("preloaded map at other lines", 288, blue);
    expect("scale of the map, left", 360, red); expect("scale of the map, right", 408, blue);
    for (unsigned i = 0; i < 4; ++i) {
      expect("scale set by hand, left", 448 + 16 * i + 4, red); expect("scale set by hand, right", 448 + 16 * i + 12, blue);
    }
    expect("left edge of a repeating map", 600, red, 200); expect("right edge of a repeating map", 603, blue, 200);
    if (!draw(wall())) return 1;
    for (unsigned i = 0; i < kCols * kRows; ++i)
      expect("tile of the wall", kCellW * (i % kCols) + kCellW / 2, wall_colour(i), kCellH * (i / kCols) + kCellH / 2);
    eop_close(ctx);
  }
  if (!bad) std::puts("Texture maps follow their TMEM registers, draws keep their texels, coordinates follow their scale registers, pieces keep their edges");
  return bad ? 1 : 0;
}
