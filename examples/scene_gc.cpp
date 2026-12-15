// SPDX-License-Identifier: GPL-3.0-only
// The Observatory. A self-contained GX FIFO with direct XYZ and RGBA vertices.
#include <providence/gx_frame.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {
using U = std::uint32_t;
using Bytes = std::vector<unsigned char>;
constexpr unsigned width = 640, height = 480;
struct Point { float x, y; };
struct Vertex { Point p; U rgb; };
struct Scene {
  std::vector<Vertex> vertices;
  void tri(Point a, Point b, Point c, U ca, U cb, U cc) {
    vertices.push_back({a,ca}); vertices.push_back({b,cb}); vertices.push_back({c,cc});
  }
  void tri(Point a, Point b, Point c, U color) { tri(a,b,c,color,color,color); }
  void strip(Point a, Point b, Point c, Point d, U top, U bottom) {
    tri(a,b,d,top,top,bottom); tri(a,d,c,top,bottom,bottom);
  }
  void rect(float x0, float y0, float x1, float y1, U top, U bottom) {
    strip({x0,y0},{x1,y0},{x0,y1},{x1,y1},top,bottom);
  }
};


constexpr float pi = 3.14159265358979f;
constexpr U night = 0x0a1934, ink = 0x0d2941, copper = 0xb26739;
constexpr U sand = 0xefad57, gold = 0xffd678, bright = 0xfff2bc, teal = 0x60efcf;
Point onRing(Point o, float r, float h, float a, float tilt=0) {
  const float x = r*std::cos(a), y = h*std::sin(a);
  return {o.x+x*std::cos(tilt)-y*std::sin(tilt),o.y+x*std::sin(tilt)+y*std::cos(tilt)};
}
void line(Scene& s, Point a, Point b, float weight, U color) {
  float dx=b.x-a.x, dy=b.y-a.y;
  float t=weight*.5f/std::hypot(dx,dy);
  s.strip({a.x+dy*t,a.y-dx*t},{b.x+dy*t,b.y-dx*t},
          {a.x-dy*t,a.y+dx*t},{b.x-dy*t,b.y+dx*t},color,color);
}
void disc(Scene& s, Point o, float r, float h, U center, U edge, int steps=40) {
  Point last{o.x+r,o.y};
  for (int i=1; i<=steps; ++i) {
    Point p=onRing(o,r,h,2*pi*i/steps);
    s.tri(o,last,p,center,edge,edge); last=p;
  }
}
void arc(Scene& s, Point o, float r, float h, float turn, float wide,
         U color, float start=0, float end=2*pi) {
  Point a=onRing(o,r,h,start,turn), b=onRing(o,r-wide,h-wide,start,turn);
  int count=int((end-start)*13)+1;
  for (int i=1; i<=count; ++i) {
    float t=start+(end-start)*i/count;
    Point p=onRing(o,r,h,t,turn), q=onRing(o,r-wide,h-wide,t,turn);
    s.strip(a,p,b,q,color,color); a=p; b=q;
  }
}
void star(Scene& s, Point p, float r, U color) {
  s.tri({p.x-r,p.y},{p.x,p.y-r*.32f},{p.x+r,p.y},color);
  s.tri({p.x-r,p.y},{p.x,p.y+r*.32f},{p.x+r,p.y},color);
  s.tri({p.x,p.y-1.5f*r},{p.x-r*.25f,p.y},{p.x+r*.25f,p.y},color);
  s.tri({p.x,p.y+1.5f*r},{p.x-r*.25f,p.y},{p.x+r*.25f,p.y},color);
}

void sky(Scene& s) {
  s.rect(0,0,640,174,0x08102c,0x12516b);
  s.rect(0,174,640,237,0x12516b,0x7ba7aa);
  s.rect(0,237,640,291,0x7ba7aa,0xffaf7c);
  s.rect(0,291,640,480,0xffcb86,0x504969);
  // Small stars, high cirrus and two receding cloud banks.
  U seed=76543;
  auto unit=[&] { seed=1664525u*seed+1013904223u; return (seed>>16)/65536.f; };
  for (int i=0;i<170;++i) {
    float x=5+630*unit(), y=5+195*unit();
    if (i%17==0) star(s,{x,y},2.8f,bright);
    else s.rect(x,y,x+1,y+1,0x9ce6e2,0x74becc);
  }
  // A shooting star and pale trails above the horizon.
  s.tri({111,78},{108,76},{185,31},0xfff1be,0xa3e8df,0x0c2239);
  star(s,{109,77},4,bright);
  for (int i=0;i<18;++i) {
    float x=-45+650*unit(), y=203+63*unit(), w=50+70*unit();
    U c=y<236 ? 0x91bbbc : 0xffc192;
    s.tri({x,y},{x+w*.67f,y-2},{x+w,y},c);
  }
  for (int layer=0; layer<3; ++layer) {
    const U tops[]={0xffde96,0xef9780,0x775579};
    const U rims[]={0xffedb6,0xffbb88,0xb77981};
    const U ends[]={0xc97e77,0x804268,0x243155};
    float h=308.f+layer*64;

    for (int i=0;i<20;++i) {
      float x=37*i-26, w=25+30*unit(), y=h-5, rise=10+36*unit();
      disc(s,{x,y-3},w,rise,tops[layer],rims[layer],16);
      disc(s,{x,y},w,rise,tops[layer],tops[layer],16);
    }
    s.rect(0,h-5,640,480,tops[layer],ends[layer]);
  }
  // Distant towers emerging from the haze.
  for (int i=0;i<7;++i) {
    const float xs[]={-2,45,83,122,516,565,621};
    const float ys[]={257,215,273,250,225,252,198};
    float x=xs[i], y=ys[i], r=i%3 ? 7 : 11;
    U wall=i%3 ? 0x596582 : 0x424d71;
    s.rect(x-r,y,x+r,321,wall,0xfab585);
    s.rect(x-r,y,x-r+2,321,0x88809c,0xffb990);
    s.rect(x-r-3,y+19,x+r+3,y+22,wall,0x976b75);
    s.tri({x-r-3,y},{x+r+3,y},{x,y-34},wall);
    line(s,{x,y},{x,y-44},1,wall);
    star(s,{x,y-44},2,gold);
    for (int j=-1;j<=1;++j) s.rect(x+4*j-1,y+4,x+4*j+1,y+13,gold,gold);
  }
  for (int i=0;i<21;++i) {
    float x=i*36-27, y=317+4*unit();
    disc(s,{x,y},30,7+10*unit(),0xffcc8d,0xffcc8d,14);
  }
  s.rect(0,321,640,332,0xffcc8d,0xffad7d);
  // Three birds give the floating observatory a sense of scale.
  for (int i=0;i<3;++i) {
    float x=91.f+i*21, y=152.f-(i*17)%23;
    s.tri({x-9,y-4},{x,y},{x-3,y-4},ink);
    s.tri({x,y},{x+9,y-6},{x+2,y-5},ink);
  }
}

// A floating terrace. Each face runs from the front corner to one side.
void terrace(Scene& s) {
  for (int side : {-1,1}) {
    auto front=[side](float u,float down) {
      return Point{320.f+side*u,352.f-.37f*u+down};
    };
    auto wall=[&](float l,float r,float y,float h,U a,U b) {
      s.strip(front(l,y),front(r,y),front(l,y+h),front(r,y+h),a,b);
    };
    // Faceted underside and three stepped courses.
    U rock=side<0 ? 0x1c3b50 : 0x091a33;
    s.tri(front(0,23),front(166,23),{320,440},rock);
    for (int i=0;i<9;++i) {
      float x=i*18.f, foot=x*.85f;
      float drop=50.f+(i*23%29)-i*2;
      s.strip(front(x,27),front(x+18,27),front(foot,drop),front(foot+16,drop),
              side<0 ? 0x20526a : 0x102743,night);
      s.tri(front(foot,drop),front(foot+16,drop),front(foot+5,drop+11),night);
    }
    wall(0,166,0,35,side<0?0x936143:0x222a4a,ink);
    wall(0,166,29,3,copper,side<0?sand:0x924448);
    wall(0,174,0,9,side<0?0xdb8538:0x753948,ink);
    wall(0,174,0,3,gold,sand);
    for (int i=0; i<10; ++i) {
      float x=i*16+5;
      wall(x,x+8,12,13,night,night);
      wall(x+2,x+6,14,9,0x15707e,teal);
    }
    // Water spills over the lip, in staggered blue and turquoise ribbons.
    for (float offset : {39.f,125.f}) {
      for (int i=0;i<6;++i) {
        float x=offset+4*i, drop=108.f-(i*13%27)+side*7;
        s.strip(front(x,1),front(x+4,1),front(x,drop),front(x+4,drop),
                i%3==1?0x9bffed:teal, i%2 ? 0x167297 : 0x434b77);
        auto p=front(x+2,drop+4);
        s.rect(p.x,p.y,p.x+1,p.y+4,teal,teal);
      }
      wall(offset,offset+24,0,2,bright,teal);
      for (int i=0;i<15;++i) {
        float x=offset+(i*11)%23, d=5.f+(i*29)%64;
        line(s,front(x,d),front(x,d+6),.9f,(i%4) ? 0x66dcca : 0xefffc2);
      }
    }
  }
  for (int sign : {-1,1}) {
    s.tri({320,370},{320.f+sign*15,395},{320,429},sign<0 ? sand : copper);
    s.tri({320,378},{320.f+sign*10,395},{320,416},ink);
    s.tri({320,387},{320.f+sign*5,395},{320,408},teal);
  }
  star(s,{320,442},4,gold);
  // The paving, with inlaid brass and four channels to the waterfalls.
  s.strip({146,288},{320,224},{320,352},{494,288},0x3b6470,ink);
  for (float r : {147.f,164.f,174.f}) {
    for (int side : {-1,1}) {
      Point corner{320.f+side*r,288};
      line(s,{320,288-.367f*r},corner,1.8f,sand);
      line(s,corner,{320,288+.367f*r},1.8f,gold);
    }
  }
  for (int side : {-1,1}) {
    for (float x : {51.f,137.f}) {
      Point lip{320.f+side*x,352-.37f*x};
      Point start{lip.x-side*74,lip.y-27};
      line(s,start,lip,10,0x09818a);
      line(s,start,lip,2,teal);
    }
  }
}

// Draw the marble steps and copper bands of the circular plinth.
void step(Scene& s, float y, float r, float depth, U face) {
  float h=r*.28f;
  Point a{320+r,y};
  for (int i=1;i<=32;++i) {
    Point b=onRing({320,y},r,h,pi*i/32);
    s.strip(a,b,{a.x,a.y+depth},{b.x,b.y+depth}, i<15 ? copper : sand,ink);
    if (i%2) line(s,b,{b.x,b.y+depth},1,night);
    a=b;
  }
  disc(s,{320,y},r,h,face,face,64);
  arc(s,{320,y},r,h,0,1.2f,gold);
}

void spire(Scene& s, float x, float y, float k) {
  auto at=[=](float u,float v){return Point{x+u*k,y-v*k};};
  auto block=[&](float r,float a,float b,U sun,U shade) {
    s.strip(at(-r,b),at(0,b-r*.27f),at(-r,a),at(0,a-r*.27f),sun,sun);
    s.strip(at(0,b-r*.27f),at(r,b),at(0,a-r*.27f),at(r,a),shade,shade);
    s.tri(at(-r,b),at(0,b+r*.28f),at(r,b),gold);
    s.tri(at(-r,b),at(0,b-r*.28f),at(r,b),gold);
  };
  block(14,0,6,copper,ink);
  block(10,5,35,0xedaa65,0x215067);
  block(12,33,37,sand,ink);
  block(8,37,50,0xffea8f,0xef9139);
  for (float u : {-8.f,0.f,8.f}) line(s,at(u,36),at(u,52),2*k,ink);
  block(12,50,53,sand,ink);
  s.tri(at(-13,53),at(0,53),at(0,74),0x249d96);
  s.tri(at(0,53),at(13,53),at(0,74),ink);
  line(s,at(0,70),at(0,87),k,gold);
  star(s,at(0,83),4*k,bright);
  for (int i=0;i<2;++i) {
    float x0=4.f+i*3;
    line(s,at(x0,12),at(x0,28),k,teal);
    line(s,at(-x0,12),at(-x0,28),k,copper);
  }
}

void instrument(Scene& s, bool eclipse) {
  constexpr Point o{320,151};
  // The cradle and engraved meridian circle.
  for (float x : {245.f,395.f}) {
    s.rect(x-13,258,x+13,277,ink,copper);
    s.rect(x-8,193,x+8,268,copper,night);
    s.rect(x-7,192,x-3,264,gold,copper);
    s.rect(x+1,194,x+4,263,ink,teal);
    for (int i=0;i<3;++i) s.rect(x-11,248+i*6,x+11,250+i*6,sand,copper);
    disc(s,{x,196},11,11,gold,copper,16);
    disc(s,{x,196},6,6,ink,night,16);
  }
  arc(s,o,102,102,0,1,0xc58b5d);
  arc(s,o,94,94,0,6,copper);
  arc(s,o,94,94,0,1.5f,gold);
  arc(s,o,88,88,0,1,bright);
  for (int i=0;i<60;++i) {
    float a=2*pi*i/60, r=i%5 ? 80 : 74;
    line(s,onRing(o,r,r,a),onRing(o,87,87,a),i%5 ? 1 : 3,i%5 ? sand : gold);
    if (i%5==0) disc(s,onRing(o,102,102,a),3,3,bright,sand,8);
  }
  for (int sign : {-1,1}) {
    float tilt=sign*.39f;
    arc(s,o,133,33,tilt,2,gold,pi,2*pi);
    arc(s,o,133,33,tilt,2,0x328d91,0,pi);
  }
  // The eclipse changes only the solar disc, inside the gold rim.
  const U hot=eclipse?0x101633:0xffed99, dusk=eclipse?0x391e57:0xff9239;
  disc(s,o,65,65,gold,0xf3772f,80);
  disc(s,o,61,61,hot,dusk,80);
  disc(s,{313,144},48,48,hot,eclipse?0x09122d:0xffdf76,64);
  star(s,{354,129},4,eclipse?teal:bright);
  star(s,{295,171},3,bright);
  for (int i=0; i<8; ++i) {
    const float a=pi*i/4;
    line(s,onRing(o,18,18,a),onRing(o,26,26,a),1.2f,eclipse?0x673758:0xffefbb);
  }
  star(s,o,13,eclipse?0xf27968:0xffffff);
  arc(s,o,133,33,-.39f,3,bright,.16f,pi-.2f);
  arc(s,o,133,33,-.39f,1,sand,.16f,pi-.2f);
  for (int sign : {-1,1}) {
    Point p{320+sign*123.f,151-sign*48.f};
    disc(s,p,11,11,ink,copper,24);
    disc(s,{p.x-2,p.y-2},8,8,bright,sand,24);
  }
  for (float y : {49.f,253.f}) {
    s.tri({309,y},{320,y-22},{331,y},gold);
    s.tri({309,y},{320,y+13},{331,y},copper);
    star(s,{320,y},6,bright);
  }
}

Scene observatory(bool eclipse) {
  Scene s;
  sky(s);
  terrace(s);
  spire(s,199,282,1.15f);
  spire(s,441,282,1.15f);
  step(s,288,94,7,0x23546b);
  step(s,281,86,7,0x477c77);
  step(s,273,76,8,0x255765);
  step(s,267,65,6,ink);
  disc(s,{320,266},52,12,teal,0x23716f,44);
  instrument(s,eclipse);
  spire(s,238,306,.72f);
  spire(s,402,306,.72f);
  return s;
}

// GX consumes big-endian words, even on little-endian hosts.
struct Fifo {
  Bytes bytes;
  void be32(U v) {
    for (int bit : {24,16,8,0}) bytes.push_back(static_cast<unsigned char>(v >> bit));
  }
  void real(float f) {
    U bits;
    static_assert(sizeof(f) == sizeof(bits));
    std::memcpy(&bits,&f,sizeof(bits));
    be32(bits);
  }
  void bp(U reg, U value) { bytes.push_back(0x61); be32((reg<<24) | value); }
  void cp(unsigned char reg, U value) { bytes.push_back(8); bytes.push_back(reg); be32(value); }
  void xf(U reg, U count) { bytes.push_back(0x10); be32(((count-1)<<16) | reg); }

  void setup() {
    cp(0x30,0); cp(0x40,0);
    cp(0x50,0x2200); cp(0x60,0);                  // Direct position and color 0.
    cp(0x70,0x16009); cp(0x80,0); cp(0x90,0);     // XYZ f32, RGBA8.
    xf(0,12);
    for (unsigned i=0; i<12; ++i) real(i%5==0 ? 1.f : 0.f);
    xf(0x1008,2); be32(1); be32(1);              // One color channel.
    xf(0x100e,4); be32(1); be32(0); be32(1); be32(0); // Use vertex color and alpha.
    xf(0x1018,2); be32(0); be32(0);
    xf(0x101a,6);
    real(320); real(-240); real(16777215); real(662); real(582); real(16777215);
    xf(0x1020,7);
    real(1); real(0); real(1); real(0); real(-1); real(0); be32(1); // Orthographic.
    xf(0x103f,1); be32(0);
    bp(0x00,0x10); bp(0x40,0); bp(0x41,0x18); bp(0x43,0);
    bp(0x20,(342u<<12)|342u);
    bp(0x21,((342+width-1)<<12)|(342+height-1));
    bp(0x59,(171u<<10)|171u);
    bp(0x28,0); bp(0xf6,4); bp(0xf7,14);        // Identity component order.
    bp(0xc0,0x08fffa); bp(0xc1,0x08ffd0);       // TEV passes the raster color.
    bp(0xf3,0x3f0000);
  }
  void draw(const Scene& scene) {
    auto n = scene.vertices.size();
    bytes.push_back(0x90);
    bytes.push_back(static_cast<unsigned char>(n >> 8));
    bytes.push_back(static_cast<unsigned char>(n));
    for (const Vertex& v : scene.vertices) {
      // Snap to a subpixel grid before normalizing the display coordinates.
      const float x = std::round(v.p.x*32)/32, y = std::round(v.p.y*32)/32;
      real(x/320.f-1.f); real(1.f-y/240.f); real(0);
      be32((v.rgb<<8) | 255u);
    }
    // Full display copy, 640 pixels, two bytes per pixel, stride in 32-byte units.
    bp(0x49,0); bp(0x4a,((height-1)<<10)|(width-1)); bp(0x4b,0x8000);
    bp(0x4d,width*2/32); bp(0x4e,256); bp(0x52,1u<<14);
  }
};

bool write_frame(const char* path, const Scene& s) {
  const auto n = s.vertices.size();
  if (!n || n>65535 || n%3) return false;
  Fifo fifo;
  fifo.setup();
  fifo.draw(s);
  // The 32-byte NGXF wrapper uses little-endian fields. All input is inline.
  unsigned char header[EOP_GX_HEADER_BYTES]{};
  std::memcpy(header, EOP_GX_MAGIC, 8);
  header[8] = EOP_GX_VERSION;
  const U count = static_cast<U>(fifo.bytes.size());
  for (int i=0; i<4; ++i) header[12+i] = static_cast<unsigned char>(count >> (8*i));
  FILE* out = std::fopen(path,"wb");
  if (!out) { std::perror(path); return false; }
  bool ok = std::fwrite(header,1,sizeof header,out) == sizeof header &&
            std::fwrite(fifo.bytes.data(),1,count,out) == count;
  if (std::fclose(out) || !ok) { std::fprintf(stderr,"Cannot write %s\n",path); return false; }
  std::printf("%s  NGXF v1  %zu triangles  %u FIFO bytes\n",path,n/3,count);
  return true;
}
} // namespace

int main(int argc, char** argv) {
  if (argc < 2 || argc > 3 || (argc == 3 && std::strcmp(argv[2],"--eclipse"))) {
    std::fprintf(stderr,"Usage: eop_scene_gc OUTPUT.ngxf [--eclipse]\n");
    return 2;
  }
  return write_frame(argv[1],observatory(argc == 3)) ? 0 : 1;
}
