// SPDX-License-Identifier: GPL-3.0-only
// A GameCube / Wii host of the window session through the typed GX interface, from the installed headers only: it opens
// a session on its own guest RAM, takes the renderer's typed stream (nimbus_gx_api), and for each frame writes typed
// records (ngx_cp, ngx_xf, ngx_bp, ngx_draw), publishes them and presents the frame's display copy. No game, firmware,
// disc or capture is needed. The picture: a dark field, a gold square that moves one step right each frame, and a
// fixed teal bar.
//   gx_session_host OUTPUT_DIRECTORY [FRAMES]
#define _POSIX_C_SOURCE 200809L
#include <providence/gx_api.h>
#include <providence/gx_session.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { kWidth = 640, kHeight = 480 };
#define kRamBytes (4u << 20)
#define kXfb 0x00200000u   // the display copy's destination in guest RAM (2 MiB)

static uint32_t bits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static void be32(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

// One quad as two triangles, direct XYZ f32 + RGBA8 vertices in FIFO byte order.
static void quad(NimbusGxStream* s, float x0, float y0, float x1, float y1, uint32_t rgba) {
  uint8_t v[6 * 16];
  const float xs[6] = {x0, x1, x1, x0, x1, x0}, ys[6] = {y0, y0, y1, y0, y1, y1};
  for (int i = 0; i < 6; ++i) {
    be32(v + 16 * i, bits(xs[i] / 320.f - 1.f));
    be32(v + 16 * i + 4, bits(1.f - ys[i] / 240.f));
    be32(v + 16 * i + 8, bits(0.f));
    be32(v + 16 * i + 12, rgba);
  }
  ngx_draw(s, 0x90u, 6u, v, (uint32_t)sizeof v);   // triangles, vertex format 0
}

static void xf(NimbusGxStream* s, uint32_t addr, const uint32_t* w, uint32_t n) { ngx_xf(s, addr, w, n); }

// The state a frame needs: vertex description, matrices, viewport, projection, one colour channel, one TEV stage
// passing the rasterised colour, the scissor and the copy window.
static void setup(NimbusGxStream* s) {
  ngx_cp(s, 0x30, 0); ngx_cp(s, 0x40, 0);
  ngx_cp(s, 0x50, 0x2200); ngx_cp(s, 0x60, 0);                 // position and colour 0 direct
  ngx_cp(s, 0x70, 0x16009); ngx_cp(s, 0x80, 0); ngx_cp(s, 0x90, 0);   // XYZ f32, RGBA8
  uint32_t m[12];
  for (int i = 0; i < 12; ++i) m[i] = bits(i % 5 == 0 ? 1.f : 0.f);
  xf(s, 0x0000, m, 12);
  const uint32_t chans[2] = {1, 1};
  xf(s, 0x1008, chans, 2);
  const uint32_t ctrl[4] = {1, 0, 1, 0};
  xf(s, 0x100e, ctrl, 4);
  const uint32_t idx[2] = {0, 0};
  xf(s, 0x1018, idx, 2);
  const uint32_t vp[6] = {bits(320), bits(-240), bits(16777215), bits(662), bits(582), bits(16777215)};
  xf(s, 0x101a, vp, 6);
  const uint32_t proj[7] = {bits(1), bits(0), bits(1), bits(0), bits(-1), bits(0), 1};
  xf(s, 0x1020, proj, 7);
  const uint32_t gens[1] = {0};
  xf(s, 0x103f, gens, 1);
  ngx_bp(s, 0x00, 0x10);
  ngx_bp(s, 0x40, 0); ngx_bp(s, 0x41, 0x18); ngx_bp(s, 0x43, 0);
  ngx_bp(s, 0x20, (342u << 12) | 342u); ngx_bp(s, 0x21, ((342u + kWidth - 1) << 12) | (342u + kHeight - 1));
  ngx_bp(s, 0x59, (171u << 10) | 171u);
  ngx_bp(s, 0x28, 0); ngx_bp(s, 0xf6, 4); ngx_bp(s, 0xf7, 14);
  ngx_bp(s, 0xc0, 0x08fffa); ngx_bp(s, 0xc1, 0x08ffd0);
  ngx_bp(s, 0xf3, 0x3f0000);
}

// The display copy of the whole EFB to the XFB in guest RAM.
static void copy_to_xfb(NimbusGxStream* s) {
  ngx_bp(s, 0x49, 0);
  ngx_bp(s, 0x4a, ((kHeight - 1u) << 10) | (kWidth - 1u));
  ngx_bp(s, 0x4b, kXfb >> 5);
  ngx_bp(s, 0x4d, kWidth * 2 / 32);
  ngx_bp(s, 0x4e, 256);
  ngx_bp(s, 0x52, 1u << 14);
}

int main(int argc, char** argv) {
  if (argc < 2 || argc > 3) {
    fprintf(stderr, "Usage: %s OUTPUT_DIRECTORY [FRAMES]\n", argv[0]);
    return 2;
  }
  int frames = 240;
  if (argc == 3) {
    char* end = NULL;
    errno = 0;
    long count = strtol(argv[2], &end, 10);
    if (errno || end == argv[2] || *end || count < 1 || count > INT_MAX) {
      fputs("FRAMES must be a positive integer in range.\n", stderr);
      return 2;
    }
    frames = (int)count;
  }
  const NimbusGxApi* api = nimbus_gx_api(NIMBUS_GX_API_VERSION);
  if (!api || api->version != NIMBUS_GX_API_VERSION || api->size < sizeof(NimbusGxApi)) {
    fprintf(stderr, "The library does not serve the typed GX interface version %u.\n", NIMBUS_GX_API_VERSION);
    return 1;
  }
  uint8_t* ram = calloc(1, kRamBytes);
  if (!ram) return 1;
  void* gx = sagas_gx_graphics_open(ram, kRamBytes, argv[1], "vulkan");
  if (!gx) {
    fputs("Could not open a graphics session.\n", stderr);
    free(ram);
    return 1;
  }
  if (!sagas_gx_loading_wait(gx)) {
    fputs("The session closed before initialization finished.\n", stderr);
    sagas_gx_graphics_close(gx);
    free(ram);
    return 1;
  }
  NimbusGxStream* s = api->attach(gx);
  if (!s) {
    fputs("The renderer gave no typed stream.\n", stderr);
    sagas_gx_graphics_close(gx);
    free(ram);
    return 1;
  }
  int shown = 0;
  for (int f = 0; f < frames && !sagas_gx_graphics_closed(gx); ++f, ++shown) {
    setup(s);
    quad(s, 0, 0, kWidth, kHeight, 0x101828ffu);                          // the field
    quad(s, 80, 320, 560, 360, 0x16a085ffu);                              // the teal bar
    const float x = 80.f + (float)((f % 100) * 4);
    quad(s, x, 120, x + 80, 200, 0xf1c40fffu);                            // the gold square
    copy_to_xfb(s);
    api->publish(s);
    sagas_gx_stream_present(gx, kXfb);
    if (argc == 2) {  /* human-paced demo, or unpaced when a frame count is supplied */
      const struct timespec delay = {0, 16666667};
      nanosleep(&delay, NULL);
    }
  }
  if (!sagas_gx_graphics_closed(gx)) sagas_gx_stream_sync(gx);
  api->detach(gx);
  const int closed_early = sagas_gx_graphics_closed(gx);
  sagas_gx_graphics_close(gx);
  free(ram);
  printf("%d frames submitted through the typed stream%s\n", shown, closed_early ? " (the session closed early)" : "");
  return closed_early ? 1 : 0;
}
