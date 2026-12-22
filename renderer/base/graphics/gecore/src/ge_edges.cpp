// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// Edges of 2D pictures drawn finer than the PSP draws them.
//
// A PSP game keeps its letters and icons side by side in one texture and cuts each out with a rectangle. On the PSP a pixel samples the
// texture at its centre, so a letter drawn at its own size reads exactly its own texels. At 2x and up there are samples closer to the
// rectangle's edge than that, and linear filtering mixes the neighbour's texels into them: thin ticks beside the letters. So each rectangle
// carries the part of the texture it shows, and how far inside it the PSP's own outermost samples lie (at most half a texel: more would
// cut into the picture where it is drawn smaller). The shader (ge_shader.hpp, inside_piece) keeps the finer samples within that.
//
// A picture is often drawn in pieces, in strips or tiles. Where one piece ends and another carries on, in the picture and in the texture,
// the filtering has to run on over the seam as before: those sides are left alone.
//
// Only rectangles are touched: two triangles over the four corners, with the texture along the axes (turned and mirrored too). Anything
// else keeps its zero marks and draws as it always did. A pure function of the vertices; at 1x the shader does not use the marks at all.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>
#include "gecore/ge_regs.hpp"

namespace nimbus::gecore {
namespace {
constexpr uint32_t kNone = ~0u;
// Corner k: bit 0 = right, bit 1 = bottom. Side s: 0 left, 1 right, 2 top, 3 bottom.
struct Piece {
  float x[2], y[2];          // left, right / top, bottom
  float uv[4][2];            // per corner
  uint32_t index;            // its six indices
  uint32_t texture, target;
  uint32_t group;            // the first piece of its group: pieces that share vertices carry one common mark
  bool turned;               // the texture's u runs down the screen
  bool alone;                // shares a vertex with a triangle that is no rectangle: stays unmarked
  uint8_t goes_on;           // sides where another piece carries the picture on (1 << side)
};
constexpr uint8_t kSideCorner[4][2] = {{0, 2}, {1, 3}, {0, 1}, {2, 3}};

bool flat_area(const GeVertex& a, const GeVertex& b, const GeVertex& c) {
  return (b.pos[0] - a.pos[0]) * (c.pos[1] - a.pos[1]) == (c.pos[0] - a.pos[0]) * (b.pos[1] - a.pos[1]);
}
// Two triangles as one rectangle with the texture along the axes.
bool as_piece(const std::vector<GeVertex>& v, const uint32_t* t, Piece& p) {
  p.x[0] = p.x[1] = v[t[0]].pos[0]; p.y[0] = p.y[1] = v[t[0]].pos[1];
  for (int k = 1; k < 6; k++) {
    const float* q = v[t[k]].pos;
    p.x[0] = std::min(p.x[0], q[0]); p.x[1] = std::max(p.x[1], q[0]); p.y[0] = std::min(p.y[0], q[1]); p.y[1] = std::max(p.y[1], q[1]);
  }
  if (!(p.x[0] < p.x[1]) || !(p.y[0] < p.y[1])) return false;
  unsigned seen[2] = {0, 0}; bool have[4] = {};
  for (int k = 0; k < 6; k++) {
    const GeVertex& q = v[t[k]];
    if ((q.pos[0] != p.x[0] && q.pos[0] != p.x[1]) || (q.pos[1] != p.y[0] && q.pos[1] != p.y[1])) return false;
    const unsigned c = (q.pos[0] == p.x[1] ? 1u : 0u) | (q.pos[1] == p.y[1] ? 2u : 0u);
    if (!have[c]) { have[c] = true; p.uv[c][0] = q.uv[0]; p.uv[c][1] = q.uv[1]; }
    else if (p.uv[c][0] != q.uv[0] || p.uv[c][1] != q.uv[1]) return false;
    seen[k / 3] |= 1u << c;
  }
  const unsigned gap0 = ~seen[0] & 15u, gap1 = ~seen[1] & 15u;      // the corner each triangle leaves out: opposite ones, or they overlap
  if (std::popcount(gap0) != 1 || std::popcount(gap1) != 1 || (std::countr_zero(gap0) ^ std::countr_zero(gap1)) != 3) return false;
  const auto& c = p.uv;
  if (c[0][0] == c[2][0] && c[1][0] == c[3][0] && c[0][1] == c[1][1] && c[2][1] == c[3][1]) { p.turned = false; return true; }
  if (c[0][0] == c[1][0] && c[2][0] == c[3][0] && c[0][1] == c[2][1] && c[1][1] == c[3][1]) { p.turned = true; return true; }
  return false;
}
// Pieces that share vertices belong together (the root is the first of them).
uint32_t root(std::vector<Piece>& p, uint32_t i) {
  while (p[i].group != i) { p[i].group = p[p[i].group].group; i = p[i].group; }
  return i;
}
// How far from the piece's first and last edge the PSP's outermost pixel centres lie, in texels, half a texel at most.
void insets(float a, float b, float ta, float tb, float out[2]) {
  const float first = std::ceil(a - 0.5f) + 0.5f, last = std::ceil(b - 0.5f) - 0.5f;
  if (!(first <= last)) { out[0] = out[1] = 0.f; return; }          // less than a pixel: the PSP draws nothing to compare with
  const float step = std::fabs(tb - ta) / (b - a);
  out[0] = std::min(0.5f, (first - a) * step); out[1] = std::min(0.5f, (b - last) * step);
}
struct Side { uint64_t hash; uint32_t piece; uint32_t side; };
uint64_t mix(uint64_t h, float f) { f += 0.f; return (h ^ std::bit_cast<uint32_t>(f)) * 0x9E3779B97F4A7C15ull ^ (h >> 29); }
}  // namespace

void mark_piece_edges(const PieceDraw* draws, size_t count, std::vector<GeVertex>& v, const std::vector<uint32_t>& indices) {
  thread_local std::vector<Piece> pieces; thread_local std::vector<uint32_t> owner; thread_local std::vector<Side> sides;
  thread_local std::vector<uint32_t> solid;                         // a draw's triangles that cover something
  thread_local std::vector<uint8_t> bad;
  pieces.clear(); sides.clear();
  for (size_t n = 0; n < count; n++) {
    const PieceDraw& d = draws[n];
    solid.clear();
    for (uint32_t i = d.first_index; i + 3 <= d.first_index + d.index_count; i += 3)
      if (!flat_area(v[indices[i]], v[indices[i + 1]], v[indices[i + 2]])) solid.push_back(i);
    if (solid.empty()) continue;
    owner.assign(d.vertex_count, kNone);
    const size_t before = pieces.size();
    // Triangles that are no rectangle take their vertices out: a piece that shares one with them stays unmarked.
    constexpr uint32_t kOther = kNone - 1;
    bad.clear();                                                    // per piece of this draw, valid at its root
    auto claim = [&](uint32_t vertex, uint32_t piece) {
      uint32_t& o = owner[vertex - d.first_vertex];
      if (o == kNone) { o = piece; return; }
      if (piece == kOther) { if (o != kOther) bad[root(pieces, o) - before] = 1; o = kOther; return; }
      if (o == kOther) { bad[root(pieces, piece) - before] = 1; return; }
      const uint32_t a = root(pieces, o), b = root(pieces, piece);
      if (a == b) return;
      pieces[std::max(a, b)].group = std::min(a, b); bad[std::min(a, b) - before] |= bad[std::max(a, b) - before];
    };
    for (size_t k = 0; k < solid.size();) {
      Piece p{}; uint32_t t[6];
      if (k + 1 < solid.size()) {
        for (int j = 0; j < 3; j++) { t[j] = indices[solid[k] + uint32_t(j)]; t[3 + j] = indices[solid[k + 1] + uint32_t(j)]; }
        if (as_piece(v, t, p)) {
          const uint32_t id = uint32_t(pieces.size());
          p.index = solid[k]; p.texture = d.texture; p.target = d.target; p.group = id;
          pieces.push_back(p); bad.push_back(0);
          for (uint32_t i : t) claim(i, id);
          k += 2; continue;
        }
      }
      for (uint32_t j = 0; j < 3; j++) claim(indices[solid[k] + j], kOther);
      k++;
    }
    for (size_t i = before; i < pieces.size(); i++) pieces[i].alone = bad[root(pieces, uint32_t(i)) - before] != 0;
  }
  if (pieces.empty()) return;
  // Sides where the picture goes on: the same edge on the screen with the same texels along it, one piece on each side of it, and the
  // texture running the same way in both (a mirrored half turns back at the seam: what lies beyond it is not part of the picture).
  sides.reserve(pieces.size() * 4);
  for (uint32_t i = 0; i < pieces.size(); i++) {
    const Piece& p = pieces[i];
    for (uint32_t s = 0; s < 4; s++) {
      uint64_t h = (uint64_t(p.texture) << 34) ^ (uint64_t(p.target) << 2) ^ (s >> 1);
      h = mix(h, s < 2 ? p.x[s] : p.y[s - 2]); h = mix(h, s < 2 ? p.y[0] : p.x[0]); h = mix(h, s < 2 ? p.y[1] : p.x[1]);
      for (uint8_t c : kSideCorner[s]) { h = mix(h, p.uv[c][0]); h = mix(h, p.uv[c][1]); }
      const int axis = (s < 2) == p.turned ? 1 : 0;                 // the texture's axis that crosses this edge
      h = mix(h, p.uv[s < 2 ? 1 : 2][axis] > p.uv[0][axis] ? 1.f : -1.f);
      sides.push_back({h, i, s});
    }
  }
  std::sort(sides.begin(), sides.end(), [](const Side& a, const Side& b) { return a.hash != b.hash ? a.hash < b.hash : a.side != b.side ? a.side < b.side : a.piece < b.piece; });
  for (size_t i = 0; i < sides.size();) {
    size_t j = i; bool lower = false, upper = false;               // lower: a piece left of (above) the edge, upper: one right of (below) it
    for (; j < sides.size() && sides[j].hash == sides[i].hash; j++) (sides[j].side & 1 ? lower : upper) = true;
    if (lower && upper) for (size_t k = i; k < j; k++) pieces[sides[k].piece].goes_on |= uint8_t(1u << sides[k].side);
    i = j;
  }
  // The marks: the part of the texture a group shows, and the insets of the sides where it ends. A group takes the widest limits of its
  // pieces, so no piece is cut by another's.
  struct Mark { float lo[2], hi[2], in_lo[2], in_hi[2]; };
  thread_local std::vector<Mark> marks; marks.resize(pieces.size());
  for (uint32_t i = 0; i < pieces.size(); i++) {
    const Piece& p = pieces[i]; if (p.alone) continue;
    Mark m{};
    for (int axis = 0; axis < 2; axis++) {                          // axis of the texture; its direction on the screen is the other one when turned
      const bool across = (axis == 0) != p.turned;           // along x
      const float a = p.uv[0][axis], b = p.uv[across ? 1 : 2][axis];
      float in[2]; insets(across ? p.x[0] : p.y[0], across ? p.x[1] : p.y[1], a, b, in);
      const unsigned s = across ? 0 : 2;
      if (p.goes_on & (1u << s)) in[0] = 0.f;
      if (p.goes_on & (2u << s)) in[1] = 0.f;
      const bool up = a <= b;
      m.lo[axis] = up ? a : b; m.hi[axis] = up ? b : a; m.in_lo[axis] = in[up ? 0 : 1]; m.in_hi[axis] = in[up ? 1 : 0];
    }
    const uint32_t r = root(pieces, i);
    if (r == i) { marks[i] = m; continue; }
    Mark& g = marks[r];                                             // the root came first
    for (int axis = 0; axis < 2; axis++) {
      const float low = std::min(g.lo[axis] + g.in_lo[axis], m.lo[axis] + m.in_lo[axis]), high = std::max(g.hi[axis] - g.in_hi[axis], m.hi[axis] - m.in_hi[axis]);
      g.lo[axis] = std::min(g.lo[axis], m.lo[axis]); g.hi[axis] = std::max(g.hi[axis], m.hi[axis]);
      g.in_lo[axis] = low - g.lo[axis]; g.in_hi[axis] = g.hi[axis] - high;
    }
  }
  for (uint32_t i = 0; i < pieces.size(); i++) {
    if (pieces[i].alone) continue;
    const Mark& m = marks[root(pieces, i)];
    const float w[8] = {m.lo[0], m.lo[1], m.hi[0], m.hi[1], m.in_lo[0], m.in_lo[1], m.in_hi[0], m.in_hi[1]};
    if (w[4] == 0.f && w[5] == 0.f && w[6] == 0.f && w[7] == 0.f) continue;
    // Its two triangles are the solid ones from its first index on; flat ones may lie between them, so go by the vertices.
    uint32_t left = 2;
    for (uint32_t t = pieces[i].index; left; t += 3) {
      if (flat_area(v[indices[t]], v[indices[t + 1]], v[indices[t + 2]])) continue;
      for (uint32_t k = 0; k < 3; k++) std::memcpy(v[indices[t + k]].w, w, sizeof w);
      left--;
    }
  }
}
}  // namespace nimbus::gecore
