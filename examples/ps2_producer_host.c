/* SPDX-License-Identifier: GPL-3.0-only */
/* A little-endian C11 host that sends raw GIF to the PS2 producer. Three
 * fields demonstrate an upload, resident reuse and replacement in place. */
#include <providence/eop.h>
#include <providence/ps2_producer.h>
#include <providence/raster_frame.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { WIDTH = 640, HEIGHT = 360, TEX = 32, TBP = 0x2000 };
typedef struct Qword { uint64_t low, high; } Qword;
_Static_assert(sizeof(Qword) == 16, "GIF transfers use 16-byte quadwords");
typedef struct Commands { Qword packet[192]; unsigned n; } Commands;

static void ad(Commands* c, unsigned reg, uint64_t data) {
  if (c->n == sizeof c->packet / sizeof c->packet[0]) abort();
  c->packet[c->n++] = (Qword){data,reg};
}

static uint64_t xyz(uint64_t x, uint64_t y) { return (x << 4) | (y << 20) | (UINT64_C(0x200000) << 32); }
static uint32_t rgba(uint32_t rgb) {
  return 0x80000000u | ((rgb & 255u) << 16) | (rgb & 0xff00u) | (rgb >> 16);
}
static uint32_t texel(unsigned x, unsigned y, int edit) {
  /* A pixel-art sun rising between paired mountain silhouettes. */
  int dx=(int)x-15, dy=(int)y-12;
  if (y >= 19) {
    if ((y & 1u) && abs(dx) < 2 + (int)((y * 5) % 6)) return edit ? 0x95f2d7 : 0xffc56e;
    return (y & 3u) ? 0x174865 : 0x1f6080;
  }
  if (y > (unsigned)(9 + abs((int)x-4)) || y > (unsigned)(8 + abs((int)x-27))) return 0x10223e;
  if (dx*dx + dy*dy < 70) return edit ? 0x75eaa1 : 0xff9153;
  if (y < 6 && ((x*741u+y*331u)%41u==0)) return 0xfaf9d5;
  return y < 8 ? 0x273964 : 0x425892;
}

static int registers(EopPs2Producer* p, unsigned path, Commands* c) {
  /* PACKED tag, one A+D entry per loop. The tag and payload can be split. */
  Qword tag = {(UINT64_C(1)<<60) | 0x8000u | c->n, 0x0e};
  return eop_ps2_producer_feed(p,path,&tag,sizeof tag) &&
         eop_ps2_producer_feed(p,path,c->packet,(size_t)c->n * sizeof(Qword));
}
static int upload(EopPs2Producer* p, int edit) {
  Commands commands = {0};
  ad(&commands,0x50,((uint64_t)TBP<<32) | (UINT64_C(1)<<48)); /* CT32, 64-pixel buffer width */
  ad(&commands,0x51,0);
  ad(&commands,0x52,((uint64_t)TEX<<32) | TEX);
  ad(&commands,0x53,0); /* TRXDIR host to local */
  if (!registers(p,3,&commands)) return 0;
  uint32_t pixels[TEX*TEX];
  for (unsigned y=0; y<TEX; ++y)
    for (unsigned x=0; x<TEX; ++x) pixels[y*TEX+x]=rgba(texel(x,y,edit));
  Qword image = {(UINT64_C(2)<<58) | 0x8000u | (sizeof pixels/16),0};
  return eop_ps2_producer_feed(p,3,&image,sizeof image) &&
         eop_ps2_producer_feed(p,3,pixels,7) &&
         eop_ps2_producer_feed(p,3,(const uint8_t*)pixels+7,sizeof pixels-7);
}
static void rect(Commands* c, unsigned x, unsigned y, unsigned w, unsigned h, uint32_t rgb) {
  ad(c,0,6); /* sprite */
  ad(c,1,(UINT64_C(0x3f800000)<<32) | rgba(rgb));
  ad(c,5,xyz(x,y));
  ad(c,5,xyz(x+w,y+h));
}
static int scene(EopPs2Producer* producer, unsigned field) {
  const unsigned x = field == 2 ? 344 : 72;
  EopPs2Display display = {0};
  display.pmode=1;
  display.dispfb1=(WIDTH/64)<<9;
  display.display1=((uint64_t)(WIDTH-1)<<32) | ((uint64_t)(HEIGHT-1)<<44);
  display.field=field;
  if (!eop_ps2_producer_begin(producer,&display)) return 0;
  if (field != 2 && !upload(producer,field==3)) return 0;
  Commands c = {0};
  ad(&c,0x1a,1); ad(&c,0x46,1); /* PRMODECONT, COLCLAMP */
  ad(&c,0x40,((uint64_t)(WIDTH-1)<<16) | ((uint64_t)(HEIGHT-1)<<48));
  ad(&c,0x4c,(WIDTH/64)<<16); ad(&c,0x47,3u<<16);
  ad(&c,0x4e,128u | (1u<<24) | (UINT64_C(1)<<32));
  rect(&c,0,0,WIDTH,HEIGHT,0x0d1a2b);
  for (unsigned i=0; i<2; ++i) {
    unsigned left=72+272*i;
    rect(&c,left-8,60,240,240,0x243f56);
    rect(&c,left,68,224,224,0x142b40);
    for (unsigned j=0; j<8; ++j)
      rect(&c,left+28*j,308,20,4,left==x ? 0x70dfcc : 0x243f56);
  }
  ad(&c,0x3f,0); ad(&c,8,5); /* TEXFLUSH and clamp */
  ad(&c,6,TBP | (1u<<14) | (UINT64_C(5)<<26) | (UINT64_C(5)<<30) |
          (UINT64_C(1)<<34) | (UINT64_C(1)<<35)); /* CT32, 32x32, decal */
  ad(&c,0x14,0); ad(&c,0,6|(1u<<4)|(1u<<8)); /* point sampling, UV sprite */
  ad(&c,1,(UINT64_C(0x3f800000)<<32) | rgba(0x808080));
  ad(&c,3,0); ad(&c,5,xyz(x,68));
  ad(&c,3,(TEX<<4)|(TEX<<20)); ad(&c,5,xyz(x+224,292));
  return registers(producer,1,&c);
}

static int check(const uint8_t* data, unsigned scale, unsigned field) {
  unsigned left = field == 2 ? 344 : 72;
  for (unsigned y=0;y<TEX;++y) for (unsigned x=0;x<TEX;++x) {
    size_t pos = (size_t)(68+y*7+3)*scale * WIDTH*scale + (left+x*7+3)*scale;
    const uint8_t* p = data + 4*pos;
    uint32_t color = texel(x,y,field==3);
    if (p[0]!=(color>>16) || p[1]!=((color>>8)&255) || p[2]!=(color&255) || p[3]!=255) {
      fprintf(stderr,"Field %u, texel (%u,%u) expected #%06x, got #%02x%02x%02x\n",
              field,x,y,color,p[0],p[1],p[2]);
      return 0;
    }
  }
  return 1;
}

int main(int argc, char** argv) {
  unsigned scale=1;
  const char* output=NULL;
  for (int i=1;i<argc;++i) {
    if (!strcmp(argv[i],"--write-ngsf") && i+1<argc) output=argv[++i];
    else if (!strcmp(argv[i],"--scale") && i+1<argc &&
             (!strcmp(argv[i+1],"1") || !strcmp(argv[i+1],"2"))) scale=(unsigned)(argv[++i][0]-'0');
    else { fprintf(stderr,"Use %s [--scale 1|2] [--write-ngsf FIRST_FIELD.ngsf]\n",argv[0]); return 2; }
  }
  EopPs2Producer* producer=eop_ps2_producer_open();
  EopContext* renderer=producer ? eop_open("ps2",scale) : NULL;
  size_t cap=(size_t)WIDTH*HEIGHT*scale*scale*4;
  uint8_t* pixels=malloc(cap);
  int ok=0;
  if (!pixels || !renderer) goto done;
  for (unsigned field=1;field<=3;++field) {
    if (!scene(producer,field)) goto done;
    size_t bytes=0;
    const void* packet=eop_ps2_producer_finish(producer,&bytes);
    if (!packet) goto done;
    if (field==1 && output) {
      FILE* f=fopen(output,"wb");
      if (!f) { perror(output); goto done; }
      size_t n=fwrite(packet,1,bytes,f);
      if (fclose(f) || n!=bytes) { perror(output); goto done; }
    }
    unsigned w=0,h=0;
    if (!eop_submit(renderer,packet,bytes) ||
        !eop_read_rgba8(renderer,pixels,cap,&w,&h) || w!=WIDTH*scale || h!=HEIGHT*scale ||
        !check(pixels,scale,field)) goto done;
    printf("Field %u (%s), %zu NGSF bytes, %ux%u, %u texels verified\n",
           field,field==1?"upload":field==2?"reuse":"replace",bytes,w,h,TEX*TEX);
  }
  ok=1;
done:
  if (!ok) fprintf(stderr,"PS2 producer failed. %s\n",eop_last_error());
  free(pixels);
  eop_close(renderer);
  eop_ps2_producer_close(producer);
  return ok?0:1;
}
