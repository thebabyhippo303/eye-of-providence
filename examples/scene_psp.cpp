// SPDX-License-Identifier: GPL-3.0-only
// Create a self-contained handheld frame from through-mode, colored triangles.
#include <providence/portable_frame.h>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <numbers>
#include <vector>

namespace {
static_assert(std::endian::native == std::endian::little);
struct Vertex { uint32_t abgr; float x, y, z; };
static_assert(sizeof(Vertex) == 16);
struct Point { float x, y; };
constexpr unsigned width = 480, height = 272, stride = 512;
constexpr float pi = std::numbers::pi_v<float>;
constexpr uint32_t vtype = (1u << 23) | (3u << 7) | (7u << 2); // through, float XYZ, RGBA8

struct Canvas {
  std::vector<Vertex> vertices;
  void point(Point p, uint32_t rgb) {
    uint32_t abgr = 0xff000000u | (rgb >> 16) | (rgb & 0xff00u) | ((rgb & 255u) << 16);
    vertices.push_back({abgr,p.x,p.y,0.f});
  }
  void facet(Point a, Point b, Point c, uint32_t ca, uint32_t cb, uint32_t cc) {
    point(a,ca); point(b,cb); point(c,cc);
  }
  void band(float y0, float y1, uint32_t top, uint32_t bottom) {
    facet({0,y0},{480,y0},{0,y1},top,top,bottom);
    facet({480,y0},{480,y1},{0,y1},top,bottom,bottom);
  }
  void line(Point a, Point b, float width, uint32_t color) {
    float k = width*.5f / std::hypot(a.x-b.x,a.y-b.y);
    float dx = (a.y-b.y)*k, dy = (b.x-a.x)*k;
    Point c{a.x+dx,a.y+dy}, d{b.x+dx,b.y+dy}, e{a.x-dx,a.y-dy}, f{b.x-dx,b.y-dy};
    facet(c,d,e,color,color,color); facet(e,d,f,color,color,color);
  }
};

Canvas prism(bool solar) {
  Canvas s;
  s.band(0,167,0x080f29,0x2c2577);
  s.band(167,189,0x2c2577,0x9651b4);
  s.band(189,272,0x221946,0x050b21);
  uint32_t seed = 2026;
  auto rand01 = [&] { seed = 1664525*seed+1013904223; return (seed >> 8)/16777216.f; };
  for (int i=0; i<100; ++i) {
    float x=5+470*rand01(), y=6+146*rand01(), r=i%16?.6f:2.8f;
    s.line({x-r,y},{x+r,y},1,0x9be4ff);
    if (r>1) s.line({x,y-r},{x,y+r},1,0xffffff);
  }

  // Receding grid and angular skyline.
  for (int i=-16; i<=16; ++i)
    s.line({240.f+9*i,189},{240.f+46*i,272},.8f,0x694696);
  for (float y=190; y<272; y+=(y-187)*.47f) s.line({0,y},{480,y},.8f,0x8865b2);
  for (int side : {-1,1}) {
    float x = side>0 ? 480.f : 0.f;
    for (int j=0; j<25; ++j) {
      float y=129+48*rand01() + j*.5f;
      float next=x-side*6.f;
      s.facet({x,y},{next,y},{x,189},0x130e40,0x130e40,0x211552);
      s.facet({x,189},{next,y},{next,189},0x211552,0x130e40,0x211552);
      s.line({x,y},{next,y},1,0xb05cde);
      if (j%3) s.line({x-side*2.f,y+4},{x-side*2.f,y+8},1,0x56daed);
      x=next;
    }
  }
  s.line({0,189},{480,189},1.8f,0xf5a2ea);

  // Orbit lines and a reflected glow below the floating gemstone.
  auto orbit=[&](float rx,float ry,float y,uint32_t color) {
    Point last{240+rx,y};
    for (int i=1;i<=128;i++){
      float a=2*pi*i/128;
      Point next{240+rx*std::cos(a), y+ry*std::sin(a)};
      s.line(last,next,.94f,color);
      last=next;
    }
  };
  orbit(91,91,116,0x665bc8);
  orbit(96,96,116,0x9875ea);
  orbit(69,9,223,0x5746c2);
  orbit(47,6,223,0xba78f3);
  orbit(20,2,223,0xffdefa);
  s.line({0,112},{198,112},6,0x588bb8);
  s.line({0,112},{198,112},2,0xf2feff);
  constexpr uint32_t spectrum[] = {0xff7282,0xffac53,0xffeb88,0x71ffc4,0x56dfff,0x9e7dff,0xf782fc};
  for (int i=0;i<7;i++) s.line({280,112},{480,29.f+i*19},3,spectrum[i]);

  // Swap just the central crystal's palette with --solar.
  uint32_t light=solar?0xfff6bc:0xcfffff, mid=solar?0xff9e39:0x22e7ea;
  uint32_t deep=solar?0xde3a4f:0x2951db, shade=solar?0x711743:0x19297a;
  Point top{240,37}, left{180,111}, right{300,111}, base{240,201}, a{217,101}, b{262,101};
  s.facet(top,left,a,light,mid,deep);
  s.facet(top,b,right,mid,light,deep);
  s.facet(top,a,b,light,mid,mid);
  s.facet(left,a,base,mid,shade,deep);
  s.facet(a,b,base,light,deep,mid);
  s.facet(b,right,base,mid,deep,shade);
  s.line(top,left,1.5f,light);s.line(left,base,1,mid);
  s.line(base,right,1,light);s.line(right,top,1.4f,light);
  s.line(left,a,1,light);s.line(a,b,1,light);s.line(b,right,1,light);
  return s;
}

template<class T,uint16_t tag> struct Record {
  // GE lengths count only the payload, unlike GS lengths.
  NimbusGeRecord meta{tag,0,sizeof(T)};
  T data{};
};
struct Frame {
  NimbusGeFrameHeader header{};
  Record<NimbusGeState,NGE_STATE> state;
  Record<NimbusGeTarget,NGE_TARGET> target;
  Record<NimbusGeDraw,NGE_DRAW> draw;
  Record<NimbusGeDisplay,NGE_DISPLAY> display;
  uint64_t padding{};
};
static_assert(sizeof(Frame)==1888);

bool write_frame(const char* path, const Canvas& s) {
  Frame f{};
  auto& h=f.header;
  h.magic=NIMBUS_GE_FRAME_MAGIC;
  h.version=NIMBUS_GE_STREAM_VERSION;
  h.header_bytes=sizeof(h);
  h.record_count=4;
  h.record_bytes=sizeof(f)-sizeof(h)-sizeof(f.padding);
  h.blob_offset=sizeof(f);
  h.blob_bytes=static_cast<uint32_t>(s.vertices.size()*sizeof(Vertex));
  h.total_bytes=h.blob_offset+h.blob_bytes;
  h.field=h.frame_seq=1;

  auto reg=[&](uint32_t op,uint32_t arg){f.state.data.reg[op]=(op<<24)|arg;};
  f.state.data.changed=NGE_STATE_CHANGED_REGS;
  reg(0x12,vtype);reg(0x50,1); // enable per-vertex colors
  reg(0x9c,0);reg(0x9d,0x040000|stride);reg(0xd2,3);
  reg(0xd4,0);reg(0xd5,(width-1)|((height-1)<<10));reg(0xe7,1);
  auto& t=f.target.data;
  t.fb_addr=0x04000000;
  t.fb_stride=stride;
  t.fb_psm=3;
  t.width=width;t.height=height;
  auto& draw=f.draw.data;
  draw.prim=3;draw.texture_id=NIMBUS_GE_NONE;
  draw.vtype=vtype;
  draw.vertex_count=static_cast<uint32_t>(s.vertices.size());
  draw.index_max=draw.vertex_count-1;
  draw.vtx_blob_off=h.blob_offset;
  draw.vtx_bytes=h.blob_bytes;
  f.display.data={t.fb_addr,stride,3,t.id,h.field};

  FILE* out=std::fopen(path,"wb");
  if (!out) { std::perror(path); return false; }
  bool ok=std::fwrite(&f,sizeof f,1,out)==1 &&
          std::fwrite(s.vertices.data(),1,h.blob_bytes,out)==h.blob_bytes;
  if (std::fclose(out) || !ok) { std::fprintf(stderr,"Cannot write %s\n",path);return false; }
  std::printf("%s: one NGEF v1 frame, %u triangles, %u bytes\n",path,draw.vertex_count/3,h.total_bytes);
  return true;
}
} // namespace

int main(int argc,char** argv) {
  if (argc<2 || argc>3 || (argc==3 && std::strcmp(argv[2],"--solar"))) {
    std::fprintf(stderr,"Usage: eop_scene_psp OUTPUT.ngef [--solar]\n");return 2;
  }
  return write_frame(argv[1],prism(argc==3)) ? 0 : 1;
}
