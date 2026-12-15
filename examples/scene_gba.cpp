// SPDX-License-Identifier: GPL-3.0-only
// Eye of Providence: an original GBA scene as a NAGB v1 packet (providence/agb_frame.h). CPU only: it writes the console's
// display memory, and eop_replay gba FILE.nagb OUT.png draws it on the GPU.
//   eop_scene_gba OUT.nagb [--dawn]
// Mode 0. BG1 (priority 3) is a night sky in five palette rows with stars; BG0 (priority 1) is a stepped pyramid; one 64x64
// sprite (OBJ priority 0) is the Eye, in front of both. --dawn is the named edit: it changes only the sky's palette rows
// (BG palettes 1-5), so only sky pixels change. Every shape is integer arithmetic: the same bytes from any compiler.
#include <providence/agb_frame.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

namespace {
struct Rgb { unsigned r, g, b; };   // 5-bit components
void color(uint8_t* pal, unsigned index, Rgb c) { const unsigned v = c.r | c.g << 5 | c.b << 10; pal[index * 2] = uint8_t(v); pal[index * 2 + 1] = uint8_t(v >> 8); }
void w16(uint8_t* p, unsigned v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }
// A 4bpp tile: pixel (x, y) of tile `tile` at `base` gets colour index `ci`.
void px4(uint8_t* vram, unsigned base, unsigned tile, unsigned x, unsigned y, unsigned ci) {
  uint8_t& b = vram[base + tile * 32 + y * 4 + x / 2];
  b = uint8_t(x & 1 ? (b & 0x0f) | ci << 4 : (b & 0xf0) | ci);
}
unsigned absd(int v) { return unsigned(v < 0 ? -v : v); }

// The Eye: colour index of sprite pixel (x, y), 0..63 each. 1 dark gold, 2 bright gold edge, 3 white, 4 iris, 5 pupil.
unsigned eye(unsigned x, unsigned y) {
  const int tx = 2 * int(x) + 1 - 64;           // twice the distance from the centre line
  if (y < 2 || y > 60) return 0;
  const int half = int(y - 2) * 60;            // twice the triangle's half width, times 58
  if (int(absd(tx)) * 58 > half) return 0;
  const int ex = tx, ey = 2 * int(y) + 1 - 80;  // twice the offsets from the eye's centre (32, 40)
  if (ex * ex + ey * ey <= 36) return 5;
  if (ex * ex + ey * ey <= 169) return 4;
  if (ex * ex * 64 + ey * ey * 289 <= 4 * 289 * 64) return 3;
  if (y >= 58 || int(absd(tx)) * 58 >= half - 5 * 58) return 2;
  return 1;
}
}  // namespace

int main(int argc, char** argv) {
  if (argc < 2 || argc > 3 || (argc == 3 && std::strcmp(argv[2], "--dawn"))) {
    std::fprintf(stderr, "usage: %s OUT.nagb [--dawn]\n", argv[0]);
    return 2;
  }
  const bool dawn = argc == 3;
  auto span = std::make_unique<EopAgbSpan>();
  std::memset(span.get(), 0, sizeof *span);
  span->first_line = 0;
  span->line_count = EOP_AGB_LINES;
  span->machine_tick = 1;
  uint8_t* vram = span->vram;
  uint8_t* pal = span->palette;
  uint8_t* oam = span->oam;
  uint8_t* io = span->io;

  // Display: mode 0, OBJ tiles in 1D, BG0, BG1 and OBJ on. BG0: priority 1, map at screen block 31. BG1: priority 3, block 30.
  w16(io + 0x00, 0x1340);
  w16(io + 0x08, 0x1f01);
  w16(io + 0x0a, 0x1e03);

  // Background tiles at character base 0: 1 solid, 2 star, 3 and 4 the pyramid's left and right edges, 5 a brick.
  for (unsigned y = 0; y < 8; y++)
    for (unsigned x = 0; x < 8; x++) {
      px4(vram, 0, 1, x, y, 1);
      px4(vram, 0, 2, x, y, (x == 3 || x == 4) && (y == 3 || y == 4) ? 2 : 1);
      px4(vram, 0, 3, x, y, x + y >= 7 ? 1 : 0);
      px4(vram, 0, 4, x, y, x <= y ? 1 : 0);
      px4(vram, 0, 5, x, y, y == 3 || y == 7 || x == (y < 4 ? 7u : 3u) ? 2 : 1);
    }
  // The sky (BG1): five palette rows from the top, stars in the upper twelve tile rows.
  for (unsigned ty = 0; ty < 20; ty++)
    for (unsigned tx = 0; tx < 30; tx++) {
      const unsigned bank = 1 + (ty / 4 < 4 ? ty / 4 : 4), tile = ty < 12 && (tx * 7 + ty * 13) % 11 == 0 ? 2 : 1;
      w16(vram + 0xf000 + (ty * 32 + tx) * 2, tile | bank << 12);
    }
  // The pyramid (BG0): from tile row 8 down, one tile wider on each side every row, apex over the screen's centre.
  for (unsigned k = 0; k < 12; k++) {
    const unsigned ty = 8 + k;
    w16(vram + 0xf800 + (ty * 32 + 14 - k) * 2, 3 | 6u << 12);
    w16(vram + 0xf800 + (ty * 32 + 15 + k) * 2, 4 | 6u << 12);
    for (unsigned tx = 15 - k; tx < 15 + k; tx++) w16(vram + 0xf800 + (ty * 32 + tx) * 2, 5 | 6u << 12);
  }
  // The Eye: a 64x64 4bpp sprite, tiles 0..63 at the OBJ base in 1D order.
  for (unsigned y = 0; y < 64; y++)
    for (unsigned x = 0; x < 64; x++) px4(vram, 0x10000, (y / 8) * 8 + x / 8, x % 8, y % 8, eye(x, y));
  for (unsigned i = 0; i < 128; i++) w16(oam + i * 8, 0x0200);   // every sprite off ...
  w16(oam + 0, 8);                                               // ... but the Eye: y 8, square
  w16(oam + 2, 88 | 3u << 14);                                   // x 88 (centred), 64x64
  w16(oam + 4, 0);                                               // tile 0, priority 0, OBJ palette 0

  // Palettes (5-bit R, G, B). Backdrop; sky rows 1-5 (colour 1 sky, 2 star); 6 the pyramid; OBJ palette 0 the Eye.
  color(pal, 0, {2, 2, 8});
  const Rgb night[5] = {{1, 1, 6}, {2, 2, 9}, {3, 3, 12}, {4, 5, 15}, {6, 7, 18}};
  const Rgb morning[5] = {{10, 6, 12}, {16, 8, 10}, {24, 12, 8}, {29, 18, 8}, {31, 25, 12}};
  for (unsigned b = 0; b < 5; b++) {
    color(pal, (b + 1) * 16 + 1, dawn ? morning[b] : night[b]);
    color(pal, (b + 1) * 16 + 2, dawn ? Rgb{31, 28, 20} : Rgb{31, 31, 24});
  }
  color(pal, 6 * 16 + 1, {22, 17, 9});
  color(pal, 6 * 16 + 2, {12, 9, 5});
  const Rgb eye_colors[6] = {{0, 0, 0}, {14, 10, 2}, {31, 25, 8}, {31, 30, 26}, {4, 19, 19}, {2, 2, 6}};
  for (unsigned i = 1; i < 6; i++) color(pal, 256 + i, eye_colors[i]);

  EopAgbHeader head;
  std::memcpy(head.magic, EOP_AGB_MAGIC, 8);
  head.version = EOP_AGB_VERSION;
  head.span_count = 1;
  FILE* f = std::fopen(argv[1], "wb");
  if (!f || std::fwrite(&head, sizeof head, 1, f) != 1 || std::fwrite(span.get(), sizeof *span, 1, f) != 1 || std::fclose(f)) {
    std::fprintf(stderr, "could not write %s\n", argv[1]);
    return 1;
  }
  std::printf("%s: one NAGB v1 frame, 1 span of 160 lines, %zu bytes%s\n", argv[1], sizeof head + sizeof *span, dawn ? " (dawn)" : "");
  return 0;
}
