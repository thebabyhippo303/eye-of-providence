// SPDX-License-Identifier: GPL-3.0-only
// Exact integer references for color interpolation and vertical display copies.
#include "gx_test_fifo.hpp"
#include <providence/eop.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace {
using Byte = uint8_t;
using Rgb = std::array<unsigned, 3>;

unsigned nearest(unsigned n, unsigned d) {
  const unsigned q = n / d, twice = (n % d) * 2;
  return q + (twice > d || (twice == d && (q & 1)));
}

bool render(EopContext* ctx, const GcFifo& f, unsigned w, unsigned h, std::vector<Byte>& out) {
  const auto packet = f.seal();
  unsigned width = 0, height = 0;
  out.resize(size_t(w) * h * 4u);
  if (!eop_submit(ctx, packet.data(), packet.size()) ||
      !eop_read_rgba8(ctx, out.data(), out.size(), &width, &height)) {
    std::fprintf(stderr, "Scanout failed. %s\n", eop_last_error());
    return false;
  }
  if (w == width && h == height) return true;
  std::fprintf(stderr, "Expected %ux%u, got %ux%u\n", w, h, width, height);
  return false;
}

unsigned packed(Rgb v) {
  return (v[0] << 24) | (v[1] << 16) | (v[2] << 8) | 255;
}

bool triangle(EopContext* ctx, unsigned scale) {
  GcFifo f;
  f.setup(480, 582.f);
  f.set_untextured();
  constexpr Rgb top{255,215,90}, right{250,150,40}, left{230,110,60};
  f.buf.insert(f.buf.end(), {0x90, 0, 3});
  const auto vertex = [&](float x, float y, Rgb color) {
    f.f32(x / 320.f - 1.f);
    f.f32(1.f - y / 240.f);
    f.f32(-0.5f);
    f.be32(packed(color));
  };
  vertex(320, 40, top);
  vertex(560, 420, right);
  vertex(80, 420, left);
  f.display_copy(480);
  const unsigned width = 640 * scale;
  std::vector<Byte> out;
  if (!render(ctx, f, width, 480 * scale, out)) return false;
  unsigned tests = 0, ties = 0, errors = 0;
  for (unsigned y = 40 * scale; y < 420 * scale; ++y) {
    for (unsigned x = 80 * scale; x < 560 * scale; ++x) {
      // Barycentric weights at pixel centers. Skip edges so the test
      // makes no assumptions about the rasterizer's coverage rule.
      const int dx = int(2 * x + 1) - int(640 * scale);
      const int dy = int(2 * y + 1) - int(80 * scale);
      const int denominator = int(4 * scale * 240 * 380);
      const int b = dy * 240 + dx * 380;
      const int c = dy * 240 - dx * 380;
      const int a = denominator - b - c;
      if (a <= 0 || b <= 0 || c <= 0) continue;
      for (unsigned i = 0; i < 3; ++i) {
        const unsigned value = a * top[i] + b * right[i] + c * left[i];
        const unsigned want = nearest(value, denominator);
        const unsigned got = out[4 * (y * width + x) + i];
        const bool tie = value % unsigned(denominator) * 2 == unsigned(denominator);
        tests++;
        ties += tie;
        if (got != want) {
          if (!errors) std::fprintf(stderr, "Triangle %u,%u channel %u expected %u got %u\n", x, y, i, want, got);
          ++errors;
        }
      }
    }
  }
  std::printf("%ux triangle, %u channels, %u ties, %u mismatches\n", scale, tests, ties, errors);
  return !errors;
}

Rgb stripe(unsigned row) {
  return {row & 255u, row & 1 ? 40u : 200u, (row * 37 + 11) & 255u};
}

bool vertical(EopContext* ctx, unsigned scale, unsigned start, unsigned rows,
              unsigned reg, unsigned lines) {
  GcFifo f;
  f.setup(480, 582.f);
  f.set_untextured();
  for (unsigned y = 0; y < 480; ++y) {
    f.quad_ndc(-1, 1.f - (y + 1) / 240.f, 1, 1.f - y / 240.f, packed(stripe(y)));
  }
  f.bp(0x49, 8 | (start << 10));
  f.bp(0x4a, 31 | ((rows - 1) << 10));
  f.bp(0x4b, 0x8000);
  f.bp(0x4d, 2);
  f.bp(0x4e, reg);
  f.bp(0x52, (1 << 14) | (1 << 10) | 3);
  const unsigned width = 32 * scale, target = lines * scale, source = rows * scale;
  std::vector<Byte> out;
  if (!render(ctx, f, width, target, out)) return false;
  unsigned errors = 0;
  for (unsigned y = 0; y < target; ++y) {
    // Pixel centers map to (y + 1/2) * source / target - 1/2.
    const int den = int(2 * target);
    const int num = int((2 * y + 1) * source) - int(target);
    const int low = num < 0 ? -1 : num / den;
    const unsigned weight = unsigned(num - low * den);
    const auto a = stripe(start + (low < 0 ? 0u : unsigned(low)) / scale);
    const auto b = stripe(start + std::min(unsigned(low + 1), source - 1) / scale);
    for (unsigned x = 0; x < width; ++x) {
      for (unsigned i = 0; i < 3; ++i) {
        const auto want = nearest((den - weight) * a[i] + weight * b[i], den);
        const auto got = out[4 * (y * width + x) + i];
        if (got != want) {
          if (!errors) std::fprintf(stderr, "Row %u channel %u expected %u got %u\n", y, i, want, unsigned(got));
          ++errors;
        }
      }
    }
  }
  std::printf("%ux vertical %u to %u, %u RGB pixels, %u mismatches\n",
              scale, rows, lines, width * target, errors);
  return errors == 0;
}
} // namespace

int main() {
  bool ok = true;
  for (unsigned scale : {1u, 2u}) {
    auto* ctx = eop_open("gc", scale);
    if (!ctx) {
      std::fprintf(stderr, "%s\n", eop_last_error());
      return 1;
    }
    ok &= triangle(ctx, scale);
    ok &= vertical(ctx, scale, 22, 240, 128, 479);
    ok &= vertical(ctx, scale, 12, 456, 243, 480);
    ok &= vertical(ctx, scale, 0, 480, 192, 640);
    eop_close(ctx);
  }
  return ok ? 0 : 1;
}
