/* SPDX-License-Identifier: GPL-3.0-only */
/* Compare the upload tracker's overlapping local transfers against a linear
 * pixel model. Every case is driven through an independent public GIF stream. */
#include <providence/ps2_producer.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { W = 32, H = 16, BP = 0x2000, BW = 2 };
typedef struct Qword { uint64_t data, reg; } Qword;
static int transfer(EopPs2Producer* p, uint64_t buffers, uint64_t pos, unsigned w, unsigned h, unsigned type) {
  const Qword setup[] = {
    {(UINT64_C(1)<<60) | 0x8004u,14}, {buffers,0x50}, {pos,0x51},
    {(uint64_t)h<<32 | w,0x52}, {type,0x53}
  };
  return eop_ps2_producer_feed(p,3,setup,sizeof setup);
}

static void pack(unsigned char* bytes, const uint32_t* pixel, unsigned bits) {
  memset(bytes,0,W*H*4);
  for (unsigned i=0;i<W*H;++i) {
    if (bits==4) bytes[i/2] |= (unsigned char)((pixel[i]&15u) << (4u*(i&1u)));
    else memcpy(bytes+i*(bits/8),pixel+i,bits/8);
  }
}

static int check(EopPs2Producer* p, unsigned fmt, unsigned bits, unsigned dir, unsigned sx, unsigned sy,
                 unsigned dx, unsigned dy, unsigned w, unsigned h) {
  const uint64_t in = BP | ((uint64_t)BW<<16) | ((uint64_t)fmt<<24);
  const uint64_t out = in<<32;
  const size_t n = W*H*bits/8;
  EopPs2Display display = {0};
  uint32_t pixels[W*H];
  unsigned char image[W*H*4], expect[W*H*4], actual[W*H*4];
  for (unsigned i=0; i<W*H; ++i) pixels[i]=(i*98765431u) ^ (i*151u + i/W*3u);
  pack(image,pixels,bits);
  const Qword image_tag = {(UINT64_C(2)<<58) | 0x8000u | (n/16),0};
  const uint64_t pos = sx | ((uint64_t)sy<<16) | ((uint64_t)dx<<32) | ((uint64_t)dy<<48) | ((uint64_t)dir<<59);
  if (!eop_ps2_producer_reset(p) || !eop_ps2_producer_begin(p,&display) ||
      !transfer(p,out,0,W,H,0) || !eop_ps2_producer_feed(p,3,&image_tag,sizeof image_tag) ||
      !eop_ps2_producer_feed(p,3,image,n) || !transfer(p,in|out,pos,w,h,2) ||
      !transfer(p,in,0,W,H,1)) return 0;
  size_t count=0;
  if (!eop_ps2_producer_readback(p,actual,sizeof actual,&count) || count!=n) return 0;
  for (unsigned row=0; row<h; ++row) for (unsigned col=0; col<w; ++col) {
    const unsigned x=(dir&2u)? w-1-col:col;
    const unsigned y=(dir&1u)? h-1-row:row;
    pixels[(dy+y)*W+dx+x]=pixels[(sy+y)*W+sx+x];
  }
  pack(expect,pixels,bits);
  return memcmp(actual,expect,n)==0;
}

int main(void) {
  const unsigned formats[][2]={{0,32},{1,24},{2,16},{10,16},{0x13,8},{0x14,4}};
  const unsigned shifts[][4]={{0,0,2,0},{2,0,0,0},{0,0,0,1},{0,1,0,0},{1,2,5,3},{5,3,1,2}};
  unsigned failures=0, tests=0;
  EopPs2Producer* p=eop_ps2_producer_open();
  if (!p) return 1;
  for (size_t f=0; f<sizeof formats/sizeof formats[0]; ++f)
    for (unsigned d=0; d<4; ++d)
      for (size_t i=0; i<sizeof shifts/sizeof shifts[0]; ++i) {
        const unsigned* v=shifts[i];
        ++tests;
        if (!check(p,formats[f][0],formats[f][1],d,v[0],v[1],v[2],v[3],16,8)) {
          if (++failures<=10) fprintf(stderr,"PSM 0x%x direction %u shift %zu failed. %s\n",
                                     formats[f][0],d,i,eop_ps2_producer_last_error(p));
        }
      }
  eop_ps2_producer_close(p);
  printf("Overlapping GS transfers %u/%u passed\n",tests-failures,tests);
  return failures!=0;
}
