// SPDX-License-Identifier: GPL-3.0-only
// Two things a TV did for a GameCube game that a window has to do itself:
//  1. the automatic aspect ratio: a 4:3 camera drawn 512 pixels wide is a 4:3 picture (gxcore vote_widescreen);
//  2. movies stored as two TV fields: moving edges must not be fringed (aurora/lib/gfx/xfb_fields.hpp).
#include <nimbus/gxcore/gxcore.hpp>
#include "../renderer/base/graphics/aurora/lib/gfx/xfb_fields.hpp"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <vector>

namespace {
int failed = 0;
void check(bool ok, const char* what) {
  std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
  failed += ok ? 0 : 1;
}

// One perspective draw: a camera built for `aspect` (width / height of what it sees) in a w x h viewport at x, y.
// Returns +1 for a 16:9 vote, -1 for a 4:3 vote, 0 for none.
int vote(float aspect, float w, float h, float x = 0.f, float y = 0.f) {
  auto& v = nimbus::gxcore::widescreen_votes();
  v.wide.exchange(0);
  v.normal.exchange(0);
  const float cot = 2.6f;
  const float projection[6] = {cot / aspect, 0.f, cot, 0.f, -0.1f, -0.1f};
  const float viewport[6] = {w / 2.f, -h / 2.f, 16777215.f, x + w / 2.f + 342.f, y + h / 2.f + 342.f, 16777215.f};
  nimbus::gxcore::vote_widescreen(projection, viewport);
  const auto wide = v.wide.exchange(0), normal = v.normal.exchange(0);
  return wide ? 1 : normal ? -1 : 0;
}

constexpr std::uint32_t W = 640, H = 480;
using Picture = std::vector<std::uint8_t>;
std::uint8_t level(double v) { return static_cast<std::uint8_t>(v < 0. ? 0. : v > 255. ? 255. : v); }
// A sloping blue sky, a bright disc at cx, cy and dark lettering. field: -1 every row, else only rows of that parity.
void draw(Picture& p, double cx, double cy, int field) {
  for (std::uint32_t y = 0; y < H; ++y) {
    if (field >= 0 && static_cast<int>(y & 1u) != field) continue;
    for (std::uint32_t x = 0; x < W; ++x) {
      double r = 130. + y * .06, g = 160. + y * .05, b = 215.;
      if (const double d = std::hypot(x - cx, y - cy); d < 44.) {
        const double k = 1. - d / 60.;
        r = 210. * k + 60., g = 205. * k + 55., b = 215. * k + 60.;
      }
      if (y > 300u && y < 360u && x > 100u && x < 540u && (x / 22u) % 4u < 2u) r = g = b = 32.;
      std::uint8_t* o = &p[(std::size_t(y) * W + x) * 4u];
      o[0] = level(r), o[1] = level(g), o[2] = level(b), o[3] = 255u;
    }
  }
}
double difference(const Picture& a, const Picture& b) {
  double sum = 0.;
  for (std::size_t i = 0; i < a.size(); ++i) sum += std::abs(int(a[i]) - int(b[i]));
  return sum / double(a.size());
}
}  // namespace

int main() {
  constexpr float tv = 4.f / 3.f, wide = 16.f / 9.f;
  check(vote(tv, 640, 448) < 0 && vote(tv, 640, 480) < 0, "a 4:3 camera, 640 wide: 4:3");
  check(vote(wide, 640, 448) > 0 && vote(wide, 640, 480) > 0, "a 16:9 camera, 640 wide: 16:9");
  check(vote(tv, 512, 480) < 0 && vote(tv, 512, 448) < 0, "a 4:3 camera, 512 wide (Finding Nemo): 4:3");
  check(vote(wide, 512, 480) > 0 && vote(wide, 512, 448) > 0, "a 16:9 camera, 512 wide: 16:9");
  check(vote(tv, 640, 224) < 0 && vote(tv, 512, 224) < 0, "half-height fields (Budokai): 4:3");
  check(vote(tv, 256, 256) == vote(1.f, 256, 256) || vote(1.f, 256, 256) <= 0, "a square shadow map never votes 16:9");
  check(vote(512.f / 480.f, 512, 480, 64, 0) <= 0, "a 512-wide part of the frame is judged by its own shape");

  using aurora::gfx::weave_fringes_to_even_field;
  Picture even(W * H * 4u), woven(W * H * 4u);
  for (const int step : {4, 9, 16, 28}) {
    draw(even, 300., 200., -1);
    draw(woven, 300., 200., 0);
    draw(woven, 300. + step, 200. + step / 2, 1);
    Picture p = woven;
    const auto n = weave_fringes_to_even_field(p.data(), W, H);
    const double before = difference(woven, even), after = difference(p, even);
    std::printf("      moved %2d between the fields: %u pixels replaced, off by %.3f -> %.3f\n", step, n, before, after);
    check(n > 0u && after < .5 * before, "moving edges lose at least half of their fringes");
  }
  Picture still(W * H * 4u);
  draw(still, 300., 200., -1);
  Picture q = still;
  check(weave_fringes_to_even_field(q.data(), W, H) == 0u && q == still, "a whole picture is left alone, to the byte");
  for (std::uint32_t y = 100; y < 200; y += 6)
    for (std::uint32_t x = 60; x < 200; ++x)
      for (std::uint32_t c = 0; c < 3; ++c) still[(std::size_t(y) * W + x) * 4u + c] = 20u, still[(std::size_t(y + 1u) * W + x + 200u) * 4u + c] = 250u;
  q = still;
  check(weave_fringes_to_even_field(q.data(), W, H) == 0u && q == still, "one-row lines (print, blinds) stay");
  std::uint32_t seed = 12345u;
  for (std::size_t i = 0; i < still.size(); ++i)
    if ((i & 3u) != 3u) seed = seed * 1103515245u + 12345u, still[i] = level(int(still[i]) + int((seed >> 16) % 13u) - 6);
  q = still;
  check(weave_fringes_to_even_field(q.data(), W, H) == 0u && q == still, "grain of up to 6 levels stays");
  std::printf(failed ? "%d FAILED\n" : "all passed\n", failed);
  return failed ? 1 : 0;
}
