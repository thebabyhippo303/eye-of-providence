// SPDX-License-Identifier: GPL-3.0-only
// Write one little-endian NGSF v3 frame. This producer has no GPU dependency.
#include <providence/raster_frame.h>
#include <cstring>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <numbers>
#include <vector>

namespace {
static_assert(std::endian::native == std::endian::little);
constexpr unsigned width = 640, height = 360;
constexpr float pi = std::numbers::pi_v<float>;
struct Point { float x, y; };
using Color = uint32_t; // 0xRRGGBB

struct Scene {
  std::vector<NimbusGsVertex> vertices;

  void vertex(Point p, Color rgb) {
    auto& v = vertices.emplace_back();
    v.pos[0] = p.x;
    v.pos[1] = p.y;
    v.stqf[2] = 1.f;
    v.col = v.fcol = 0xff000000u | (rgb >> 16) | (rgb & 0xff00u) | ((rgb & 255u) << 16);
  }
  void triangle(Point a, Point b, Point c, Color color) {
    vertex(a, color); vertex(b, color); vertex(c, color);
  }
  void band(Point a, Point b, Point c, Point d, Color top, Color bottom) {
    vertex(a, top); vertex(b, top); vertex(c, bottom);
    vertex(c, bottom); vertex(b, top); vertex(d, bottom);
  }
  void line(Point a, Point b, float thickness, Color color) {
    float s = thickness * .5f / std::hypot(b.x - a.x, b.y - a.y);
    float x = (a.y - b.y) * s, y = (b.x - a.x) * s;
    band({a.x+x,a.y+y}, {b.x+x,b.y+y}, {a.x-x,a.y-y}, {b.x-x,b.y-y}, color, color);
  }
  void disk(Point p, float radius, Color center, Color rim, unsigned sides = 64) {
    Point last{p.x + radius, p.y};
    for (unsigned i = 1; i <= sides; ++i) {
      float a = 2 * pi * i / sides;
      Point next{p.x + radius * std::cos(a), p.y + radius * std::sin(a)};
      vertex(p, center); vertex(last, rim); vertex(next, rim);
      last = next;
    }
  }
};

Scene landscape(bool amber) {
  Scene s;
  constexpr Color night = 0x0d102e, peach = 0xff987c, gold = 0xffcf90;
  s.band({0,0},{640,0},{0,169},{640,169},night,0x64457c);
  s.band({0,169},{640,169},{0,248},{640,248},0x64457c,peach);

  // Distant stars, four ridges and the last strip of light on the water.
  uint32_t seed = 42;
  auto random = [&] { seed = seed * 1664525u + 1013904223u; return (seed >> 8) / 16777216.f; };
  for (int i = 0; i < 130; ++i) {
    Point p{4+random()*632,4+random()*186};
    float r = i % 11 ? .55f : 2.3f;
    s.triangle({p.x-r,p.y},{p.x,p.y-r*.48f},{p.x+r,p.y},gold);
    s.triangle({p.x-r,p.y},{p.x,p.y+r*.48f},{p.x+r,p.y},gold);
    if (r > 1) s.line({p.x,p.y-r*1.35f},{p.x,p.y+r*1.35f},.7f,0xffedcc);
  }
  constexpr Color layers[] = {0xb56583,0x794675,0x462f60,0x201c40};
  for (int k = 0; k < 4; ++k) {
    Point last{0,150.f + 19*k};
    for (int i = 1; i <= 40; ++i) {
      float x = i*16.f, edge = std::abs(x-320)/320;
      Point p{x,232 + k*4.f - edge*(82 - 14*k + 18*std::sin(i*.73f+k*2) + 32*random())};
      s.band(last,p,{last.x,250},{p.x,250},layers[k],layers[k]);
      last = p;
    }
  }
  s.band({0,248},{640,248},{0,360},{640,360},0x593972,night);
  for (int i = 0; i < 140; ++i) {
    float v = random(), x = 320 + (random()-.5f)*(35 + v*210), y = 249 + v*v*106;
    const float endX = x + 2 + random()*17;
    const float thickness = .6f + random()*1.2f;
    s.line({x,y},{endX,y},thickness,i%5 ? 0xdd7481 : gold);
  }
  for (int side : {-1,1}) {
    Point p{320.f+side*320,275};
    for (int i = 1; i <= 18; ++i) {
      Point q{320.f+side*(320-11.f*i),268+i*4+random()*12};
      s.band(p,q,{p.x,360},{q.x,360},night,night);
      for (int j=0; j<3; ++j) {
        float t = j / 3.f;
        float x = p.x + t*(q.x-p.x), y = p.y + t*(q.y-p.y) + 4;
        float size = (8 + random()*28)*(19-i)/18;
        for (int level=0; level<3; ++level) {
          float base = y - level*size*.24f, r = size*(.24f-.04f*level);
          s.triangle({x-r,base},{x,base-size*.58f},{x+r,base},night);
        }
      }
      p=q;
    }
  }

  // A sunburst behind a floating triangular frame.
  constexpr Point center{320,159};
  auto orbit = [&](float a, float r) {
    return Point{center.x+std::cos(a)*r, center.y+std::sin(a)*r};
  };
  for (int i=0; i<120; ++i) {
    float a = 2*pi*i/120;
    if (std::sin(a) > .57f) continue;
    float r = i%5 ? 114 : 133;
    s.line(orbit(a,92),orbit(a,r),i%5 ? .55f : 1.35f,i%5 ? 0xd8909b : gold);
  }
  for (int i=0; i<3; ++i) {
    constexpr Color frame[] = {0xf2ac70,night,0xffdd9c};
    float t = 123 - i*5.f;
    // Round the shared horizontal offset once before adding or subtracting it.
    const float offset = .8660254f*t;
    s.triangle({320,159-t},{320-offset,159+t*.5f},{320+offset,159+t*.5f},frame[i]);
  }
  s.triangle({320,50},{225.6f,213.5f},{414.4f,213.5f},0x151c42);
  s.disk({320,87},7,gold,gold,32);
  s.disk({320,84},6,0x151c42,0x151c42,32);
  for (int i=0; i<17; ++i) {
    float angle = pi*(1.1f+i*.05f);
    s.line(orbit(angle,37),orbit(angle, i%2 ? 42 : 47),1,0xe59465);
  }
  for (int i=0; i<2; ++i) {
    float x = i ? 60 : 65, y = i ? 27 : 31;
    for (int j=0; j<40; ++j) {
      auto edge = [&](int k,float side) {
        float u = k*.05f-1;
        return Point{320+u*x,159+side*y*(1-u*u)};
      };
      Color color = i ? 0xfff1cb : 0xe49b68;
      s.band(edge(j,-1),edge(j+1,-1),edge(j,1),edge(j+1,1),color,color);
    }
  }
  s.disk(center,27,night,night);
  s.disk(center,23,amber ? 0xffdf80 : 0x9effe7,amber ? 0xdb5225 : 0x178487);
  for (int i=0; i<36; ++i) {
    float a = i*pi/18;
    s.line(orbit(a,14),orbit(a,20),.8f,amber ? (i%2 ? 0xffb341 : 0x8f3028) : (i%2 ? 0x71e2d0 : 0x0a5a73));
  }
  s.disk(center,13,night,night);
  s.disk({313,151},4.6f,0xffffff,0xffffff,24);
  s.disk({328,165},1.8f,0xffffff,0xe9fff2,16);
  return s;
}

template<class T, uint16_t tag> struct Record {
  NimbusGsRecord meta{tag,0,sizeof(NimbusGsRecord)+sizeof(T)};
  T data{};
};

struct Frame {
  NimbusGsFrameHeader header{};
  Record<NimbusGsState, NGS_STATE> state;
  Record<NimbusGsTarget, NGS_TARGET> target;
  Record<NimbusGsDraw, NGS_DRAW> draw;
  Record<NimbusGsDisplay2, NGS_DISPLAY2> display;
};
static_assert(sizeof(Frame) == 480);

bool write_frame(const char* path, const Scene& scene) {
  Frame f{};
  auto& h = f.header;
  h.magic = NIMBUS_GS_FRAME_MAGIC;
  h.version = NIMBUS_GS_STREAM_VERSION_3;
  h.header_bytes = sizeof(h);
  h.frame_seq = h.field = 1;
  h.record_count = 4;
  h.record_bytes = sizeof(f) - sizeof(h);
  h.blob_offset = sizeof(f);

  f.state.data.colclamp = 1;
  f.state.data.scissor_1 = (uint64_t(width-1) << 16) | (uint64_t(height-1) << 48);
  f.state.data.frame_1 = (width/64) << 16;
  f.state.data.test_1 = 3u << 16; // Z test always passes
  f.target.data.fbw = width;
  f.target.data.zmsk = 1;
  f.target.data.zbp_block = 4096;
  f.target.data.z_psm = 0x31; // 24-bit depth, no depth writes
  f.state.data.zbuf_1 = 128u | (1ull << 24) | (1ull << 32);
  auto& draw = f.draw.data;
  draw.texture_id = NIMBUS_GS_NONE;
  draw.prim_type = 3;  // triangle list
  draw.flags = 1;      // Gouraud shading
  draw.prim_reg = draw.prim_type | (draw.flags << 3);
  draw.vertex_count = static_cast<uint32_t>(scene.vertices.size());
  draw.vtx_bytes = draw.vertex_count * sizeof(NimbusGsVertex);
  h.blob_bytes = (draw.vtx_bytes + 15u) & ~15u;
  h.total_bytes = h.blob_offset + h.blob_bytes;
  f.display.data.pmode = 1;
  f.display.data.dispfb1 = (width/64) << 9;
  f.display.data.display1 = (uint64_t(width-1) << 32) | (uint64_t(height-1) << 44);

  FILE* out = std::fopen(path,"wb");
  if (!out) { std::perror(path); return false; }
  const std::array<unsigned char,16> zero{};
  size_t padding = h.blob_bytes - draw.vtx_bytes;
  bool ok = std::fwrite(&f,sizeof(f),1,out)==1 &&
            std::fwrite(scene.vertices.data(),1,draw.vtx_bytes,out)==draw.vtx_bytes &&
            std::fwrite(zero.data(),1,padding,out)==padding;
  if (std::fclose(out) || !ok) { std::fprintf(stderr,"Cannot write %s\n",path); return false; }
  std::printf("%s: one NGSF v3 frame, %u triangles, %u bytes\n",path,draw.vertex_count/3,h.total_bytes);
  return true;
}
}  // namespace

int main(int argc, char** argv) {
  if (argc < 2 || argc > 3 || (argc == 3 && std::strcmp(argv[2], "--amber") != 0)) {
    std::fprintf(stderr, "Usage: eop_scene OUTPUT.ngsf [--amber]\n");
    return 2;
  }
  return write_frame(argv[1],landscape(argc == 3)) ? 0 : 1;
}
