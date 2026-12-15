// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#include <stdlib.h>
#include <string.h>
#include "gecap.h"
uint32_t gecap_crc32(uint32_t crc, const void* data, size_t n) {
  static uint32_t tab[256]; static int init;
  if (!init) { for (uint32_t i = 0; i < 256; i++) { uint32_t c = i; for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1; tab[i] = c; } init = 1; }
  const uint8_t* p = (const uint8_t*)data; crc = ~crc; while (n--) crc = tab[(crc ^ *p++) & 255] ^ (crc >> 8); return ~crc;
}
static void put32(uint8_t* p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = (uint8_t)v; }
static void chunk(FILE* f, const char* type, const uint8_t* data, uint32_t n) {
  uint8_t b[4]; put32(b, n); fwrite(b, 1, 4, f); fwrite(type, 1, 4, f); if (n) fwrite(data, 1, n, f);
  uint32_t c = gecap_crc32(0, type, 4); if (n) c = gecap_crc32(c, data, n); put32(b, c); fwrite(b, 1, 4, f);
}
int gecap_write_png(const char* path, const uint8_t* rgba, unsigned w, unsigned h) {
  if (!w || !h || w > 16384 || h > 16384) return -1;
  size_t row = (size_t)w * 4 + 1, raw = row * h;
  uint8_t* z = (uint8_t*)malloc(raw + raw / 65535 * 5 + 64); if (!z) return -1;
  size_t zn = 0; z[zn++] = 0x78; z[zn++] = 0x01;
  uint32_t a = 1, b = 0; size_t done = 0;
  while (done < raw || raw == 0) {
    size_t n = raw - done; if (n > 65535) n = 65535;
    z[zn++] = (done + n == raw) ? 1 : 0; z[zn++] = n & 255; z[zn++] = n >> 8; z[zn++] = ~n & 255; z[zn++] = (~n >> 8) & 255;
    for (size_t i = 0; i < n; i++) {
      size_t pos = done + i; uint8_t v = (pos % row == 0) ? 0 : rgba[(pos / row) * (size_t)w * 4 + (pos % row) - 1];
      z[zn++] = v; a = (a + v) % 65521; b = (b + a) % 65521;
    }
    done += n; if (done >= raw) break;
  }
  uint8_t ad[4]; put32(ad, (b << 16) | a); memcpy(z + zn, ad, 4); zn += 4;
  FILE* f = fopen(path, "wb"); if (!f) { free(z); return -1; }
  static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 13, 10, 26, 10}; fwrite(sig, 1, 8, f);
  uint8_t ih[13]; put32(ih, w); put32(ih + 4, h); ih[8] = 8; ih[9] = 6; ih[10] = ih[11] = ih[12] = 0; chunk(f, "IHDR", ih, 13);
  chunk(f, "IDAT", z, (uint32_t)zn); chunk(f, "IEND", NULL, 0); fclose(f); free(z); return 0;
}
