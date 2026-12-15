// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// Procedural input to both BC7 sampler tests. Link with the capture PNG writer.
// Run in a scratch directory, then encode both PNGs with the offline PSP profile.
#include <stdint.h>
#include "gecap.h"
static int pattern(const char *filename, unsigned width, unsigned height, unsigned du, unsigned dv) {
  uint8_t pixels[24 * 24 * 4];
  for (unsigned y = 0; y < height; ++y) {
    for (unsigned x = 0; x < width; ++x) {
      uint8_t *p = &pixels[(y * width + x) * 4];
      p[0] = (uint8_t)(x * du);
      p[1] = (uint8_t)(y * dv);
      p[2] = 200;
      p[3] = 255;
    }
  }
  return gecap_write_png(filename, pixels, width, height) != 0;
}
int main(void) {
  return pattern("npot.png", 24, 16, 10, 15) || pattern("padded.png", 6, 24, 50, 10);
}
