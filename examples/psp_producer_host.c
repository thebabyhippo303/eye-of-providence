/* SPDX-License-Identifier: GPL-3.0-only */
/* A PSP host that starts with GE command words and guest memory.
 * It uses only the installed C interface. No capture or game files are needed. */
#include <providence/eop.h>
#include <providence/psp_producer.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { WIDTH = 480, HEIGHT = 272, BASE = 0x08000000, MAX_VERTICES = 1200 };
typedef struct Vertex { uint32_t abgr; float x, y, z; } Vertex;
_Static_assert(sizeof(Vertex) == 16, "GE vertex stride");
typedef struct Guest {
  uint32_t list[32];
  Vertex v[MAX_VERTICES];
  unsigned count;
} Guest;

static int read_guest(void* user, uint32_t address, void* dst, uint32_t bytes) {
  if (address < BASE || address - BASE > sizeof(Guest) || bytes > sizeof(Guest) - (address - BASE))
    return 0;
  memcpy(dst, (const uint8_t*)user + (address - BASE), bytes);
  return 1;
}

static Vertex point(float x, float y, uint32_t rgb) {
  uint32_t abgr = 0xff000000u | ((rgb & 255u) << 16) | (rgb & 0xff00u) | (rgb >> 16);
  return (Vertex){abgr, x, y, 0};
}

static void tri(Guest* g, Vertex a, Vertex b, Vertex c) {
  if (g->count + 3 > MAX_VERTICES) abort();
  g->v[g->count++] = a;
  g->v[g->count++] = b;
  g->v[g->count++] = c;
}

static void band(Guest* g, float x, float y, float w, float h, uint32_t top, uint32_t bottom) {
  Vertex a = point(x,y,top), b = point(x+w,y,top), c = point(x+w,y+h,bottom), d = point(x,y+h,bottom);
  tri(g,a,b,c);
  tri(g,a,c,d);
}

static void scene(Guest* g, int dusk) {
  const uint32_t light = dusk ? 0xffac67 : 0xfff4ca;
  band(g,0,0,480,186,dusk ? 0x392758 : 0x0b2348,dusk ? 0xe77959 : 0x67c6d5);
  for (unsigned i = 0; i < 32; ++i) {
    float x = (float)(6 + (i * 89 + i * i * 3) % 464);
    float y = (float)(6 + (i * 31 + i * i * 7) % 66);
    if ((x-360)*(x-360) + (y-70)*(y-70) < 38*38) continue;
    band(g,x,y,2,2,0xb7e0ff,0xb7e0ff);
  }
  /* A sixteen-sided disk and two mountain ridges. */
  static const int ring[][2] = {{32,0},{30,12},{23,23},{12,30},{0,32},{-12,30},{-23,23},{-30,12},
                                {-32,0},{-30,-12},{-23,-23},{-12,-30},{0,-32},{12,-30},{23,-23},{30,-12}};
  for (unsigned i = 0; i < 16; ++i) {
    unsigned j = (i+1) % 16;
    tri(g,point(360,70,light),point(360+ring[i][0],70+ring[i][1],light),
                              point(360+ring[j][0],70+ring[j][1],light));
  }
  for (unsigned i = 0; i < 6; ++i) {
    float x = (float)i * 103 - 20, y = (float)(121 - (i * 31) % 46);
    tri(g,point(x-89,186,0x24415e),point(x,y,0x6e91a8),point(x+94,186,0x274b6a));
    tri(g,point(x-89,186,0x18324a),point(x,y,0x315071),point(x-30,186,0x1f4561));
  }
  tri(g,point(0,186,0x132c42),point(151,39,0x45749a),point(298,186,0x183452));
  tri(g,point(151,39,0x385370),point(111,186,0x15243d),point(298,186,0x192e49));
  tri(g,point(99,90,0x9ac7d0),point(151,39,0xf5f6ed),point(138,88,0xbcdbe2));
  tri(g,point(151,39,0xa8c9da),point(188,76,0x88acbf),point(138,88,0x62839f));
  band(g,0,186,480,86,0x2a7189,0x081c36);
  band(g,0,186,480,4,0x6ad8d0,0x6ad8d0);
  for (unsigned i = 0; i < 13; ++i) {
    float w = (float)(9 + (i * 19) % 48);
    band(g,360-w*.5f,192+5*(float)i,w,2,light,light);
  }
}

static uint32_t cmd(unsigned op, uint32_t arg) { return (op << 24) | (arg & 0xffffffu); }

static void assemble(Guest* g) {
  /* BASE selects 0x08xxxxxx. CALL and VADDR supply the remaining 24 bits. */
  g->list[0] = cmd(0x10, 0x080000);
  g->list[1] = cmd(0x0a, 16 * 4);              /* CALL setup */
  g->list[2] = cmd(0x01, offsetof(Guest, v));   /* VADDR */
  g->list[3] = cmd(0x04, (3u << 16) | g->count); /* PRIM triangles */
  g->list[4] = cmd(0x0f, 0x42);                 /* FINISH */
  g->list[5] = cmd(0x0c, 0);                    /* END */
  g->list[16] = cmd(0x12, (1u << 23) | (3u << 7) | (7u << 2)); /* through XYZ float, RGBA8 */
  g->list[17] = cmd(0x50, 1);                   /* interpolate vertex colors */
  g->list[18] = cmd(0x9c, 0);
  g->list[19] = cmd(0x9d, 0x040000 | 512);       /* target at 0x04000000, 512-pixel stride */
  g->list[20] = cmd(0xd2, 3);
  g->list[21] = cmd(0xd4, 0);
  g->list[22] = cmd(0xd5, (WIDTH - 1) | ((HEIGHT - 1) << 10));
  g->list[23] = cmd(0xe7, 1);
  g->list[24] = cmd(0x0b, 0);                  /* RET */
}

static int pixel(const uint8_t* rgba, unsigned scale, unsigned x, unsigned y, uint32_t rgb) {
  const uint8_t* p = rgba + 4 * ((y * scale + scale / 2) * WIDTH * scale + x * scale + scale / 2);
  if (p[0] == (rgb >> 16) && p[1] == ((rgb >> 8) & 255) && p[2] == (rgb & 255) && p[3] == 255) return 1;
  fprintf(stderr, "Pixel (%u,%u) expected #%06x at full opacity, read #%02x%02x%02x%02x\n",
          x, y, rgb, p[0], p[1], p[2], p[3]);
  return 0;
}

int main(int argc, char** argv) {
  unsigned scale = 1;
  int dusk = 0, ok = 0;
  const char* path = NULL;
  for (int i = 1; i < argc; ++i) {
    if (!strcmp(argv[i], "--write-ngef") && i + 1 < argc) path = argv[++i];
    else if (!strcmp(argv[i], "--dusk")) dusk = 1;
    else if (!strcmp(argv[i], "--scale") && i + 1 < argc &&
             (!strcmp(argv[i+1], "1") || !strcmp(argv[i+1], "2"))) scale = (unsigned)(argv[++i][0] - '0');
    else {
      fprintf(stderr, "Use %s [--scale 1|2] [--dusk] [--write-ngef FILE]\n", argv[0]);
      return 2;
    }
  }
  Guest guest = {0};
  scene(&guest, dusk);
  assemble(&guest);
  const EopPspMemory memory = { &guest, read_guest, NULL };
  const EopPspDisplay display = { 0x04000000, 512, 3, 1, 1 };
  EopPspProducer* ge = eop_psp_producer_open(&memory, 0);
  EopContext* renderer = NULL;
  uint8_t* rgba = NULL;
  size_t bytes = 0;
  NimbusGeEvent event;
  /* A host may stall before the draw until the vertex buffer is ready. */
  if (!ge || eop_psp_producer_list(ge, 7, BASE, BASE + 8) != EOP_PSP_STALLED ||
      eop_psp_producer_resume(ge, 0) != EOP_PSP_DONE ||
      eop_psp_producer_event(ge, &event) != NGE_FINISH || event.list_id != 7 || event.arg != 0x42)
    goto done;
  const void* packet = eop_psp_producer_finish(ge, &display, &bytes);
  if (!packet || nimbus_ge_frame_validate(packet, bytes)) goto done;
  if (path) {
    FILE* f = fopen(path, "wb");
    if (!f) { perror(path); goto done; }
    size_t saved = fwrite(packet, 1, bytes, f);
    if (fclose(f) || saved != bytes) { perror(path); goto done; }
  }
  renderer = eop_open("psp", scale);
  unsigned w = 0, h = 0;
  if (!renderer || !eop_submit(renderer, packet, bytes) ||
      !eop_read_rgba8(renderer, NULL, 0, &w, &h) || w != WIDTH * scale || h != HEIGHT * scale) goto done;
  rgba = malloc((size_t)w * h * 4);
  if (!rgba || !eop_read_rgba8(renderer, rgba, (size_t)w * h * 4, &w, &h)) goto done;
  uint32_t light = dusk ? 0xffac67 : 0xfff4ca;
  ok = pixel(rgba,scale,360,70,light) && pixel(rgba,scale,360,197,light) && pixel(rgba,scale,40,187,0x6ad8d0);
  printf("GE list 7, %u triangles, %zu packet bytes, %ux%u pixels, %s\n",
         guest.count / 3, bytes, w, h, ok ? "PASS" : "FAIL");
done:
  if (!ok && *eop_last_error()) fprintf(stderr, "PSP host failed. %s\n", eop_last_error());
  free(rgba);
  eop_close(renderer);
  eop_psp_producer_close(ge);
  return ok ? 0 : 1;
}
