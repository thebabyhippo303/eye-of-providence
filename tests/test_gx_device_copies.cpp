// SPDX-License-Identifier: GPL-3.0-only
// A display list or FIFO may copy the EFB into an address for which the
// caller supplied no input bytes. A later texture may read that GPU copy.
#include "gx_test_fifo.hpp"
#include <providence/eop.h>
#include <providence/gx_copy.h>
#include <array>
#include <cstdio>
#include <string>
#include <vector>

namespace {
constexpr unsigned address = 0x00400000;
constexpr uint32_t red = 0xd53b28ffu, green = 0x2dce71ffu, blue = 0x2244deffu, magenta = 0xcc11aaffu;
enum class Case { OutputOnly, ClearOnly, PriorRam, ReadEarly, NoTarget, InList, AtZero, UnboundZero };

void sample(GcFifo& f, unsigned x, unsigned base = address, bool read_unbound = false) {
  f.cp(0x60, 1);
  f.cp(0x70, 0x16009u | (1u << 21) | (4u << 22));
  f.xf(0x001e, 12);
  for (unsigned i = 0; i < 12; ++i) f.f32(i % 5 == 0 ? 1.f : 0.f);
  f.xf(0x1018, 2);
  f.be32(30u << 6);
  f.be32(0);
  f.xf(0x103f, 1);
  f.be32(1);
  f.xf(0x1040, 1);
  f.be32(5u << 7);
  f.bp(0x00, 0x11);
  f.bp(0x30, 3);
  f.bp(0x31, 3);
  f.bp(0x80, 0);
  f.bp(0x84, 0);
  f.bp(0x88, 3u | (3u << 10) | (6u << 20));
  f.bp(0x94, base >> 5);
  f.bp(0x28, 0x40);
  f.bp(0xc0, 0x08fff8);
  f.bp(0xc1, 0x08ffc0);
  if (read_unbound) {
    // Stage 0 uses the bound map at address zero. Stage 1 has no binding
    // and must not inherit that address from a default texture descriptor.
    f.bp(0x00, 0x11 | (1 << 10));
    f.bp(0x28, 0x40 | (0x41 << 12));
    f.bp(0xc2, 0x08fff8);
    f.bp(0xc3, 0x08ffc0);
  }
  f.buf.insert(f.buf.end(), {0x90, 0, 6});
  for (unsigned i : {0u, 1u, 3u, 0u, 3u, 2u}) {
    f.f32((x + ((i & 1) ? 64 : 0)) / 320.f - 1.f);
    f.f32(1.f - ((i & 2) ? 144.f : 80.f) / 240.f);
    f.f32(-0.5f);
    f.be32(0xffffffffu);
    f.f32(float(i & 1));
    f.f32(float(i >> 1));
  }
}

void copy(GcFifo& f, uint32_t after, bool with_target = true, unsigned base = address) {
  f.bp(0x4f, (after >> 24) | ((after & 255) << 8));
  f.bp(0x50, (after >> 8) & 0xffffu);
  f.bp(0x49, 0);
  f.bp(0x4a, 3 | (3 << 10));
  if (with_target) f.bp(0x4b, base >> 5);
  f.bp(0x4d, 2);
  f.bp(0x52, 3 | (6 << 4) | (1 << 11)); // one RGBA8 tile, then clear the rectangle
}

std::vector<uint8_t> packet(Case mode) {
  GcFifo f;
  const unsigned base = (mode == Case::AtZero || mode == Case::UnboundZero) ? 0 : address;
  f.setup(480, 582.f);
  f.set_untextured();
  f.quad_ndc(-1, -1, 1, 1, red);
  if (mode == Case::PriorRam) {
    f.ram_base = address;
    f.ram.resize(64);
    for (unsigned i = 0; i < 32; i += 2) {
      f.ram[i] = uint8_t(magenta);
      f.ram[i + 1] = uint8_t(magenta >> 24);
      f.ram[i + 32] = uint8_t(magenta >> 16);
      f.ram[i + 33] = uint8_t(magenta >> 8);
    }
  }
  if (mode == Case::PriorRam || mode == Case::ReadEarly) sample(f, 350);
  if (mode == Case::InList) {
    GcFifo list;
    copy(list, green);
    list.buf.resize((list.buf.size() + 31) & ~size_t(31), 0);
    f.ram_base = 0x00200000;
    f.ram = list.buf;
    f.buf.push_back(0x40);
    f.be32(f.ram_base);
    f.be32(uint32_t(f.ram.size()));
  } else {
    copy(f, green, mode != Case::NoTarget, base);
  }
  if (mode != Case::ClearOnly) sample(f, 64, base, mode == Case::UnboundZero);
  copy(f, blue, true, base);
  if (mode != Case::ClearOnly) sample(f, 192, base);
  f.display_copy(480);
  return f.seal();
}

bool check(EopContext* ctx, unsigned scale, Case mode) {
  unsigned width = 0, height = 0;
  std::vector<uint8_t> picture(640 * 480 * scale * scale * 4);
  if (!eop_read_rgba8(ctx, picture.data(), picture.size(), &width, &height) ||
      width != 640 * scale || height != 480 * scale) return false;
  auto pixel = [&](unsigned x, unsigned y, uint32_t want) {
    const uint8_t* p = picture.data() + 4 * ((y * width + x) * scale);
    const uint32_t value = uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
    if (value == want) return true;
    std::fprintf(stderr, "Mismatch at %u,%u. Wanted %08x, got %08x\n", x, y, want, value);
    return false;
  };
  if (!pixel(2, 2, blue) || !pixel(96, 112, red) || !pixel(224, 112, mode == Case::ClearOnly ? red : green) ||
      !pixel(376, 112, mode == Case::PriorRam ? magenta : red)) return false;
  if (eop_gc_copy_count(ctx) != 2) return false;
  for (unsigned i = 0; i < 2; ++i) {
    const auto color = i ? green : red;
    EopGcCopyInfo info{};
    std::array<uint8_t, 64> tile{};
    size_t bytes = 0;
    if (!eop_gc_read_copy(ctx, i, &info, tile.data(), tile.size(), &bytes) || bytes != 64 ||
        info.format != 6 || info.address != (mode == Case::AtZero ? 0 : address) || info.width != 4 || info.height != 4 ||
        info.row_bytes != 64 || info.rows != 1 || info.stride != 64) return false;
    for (unsigned j = 0; j < 32; j += 2) {
      if (tile[j] != 255 || tile[j + 1] != uint8_t(color >> 24) ||
          tile[j + 32] != uint8_t(color >> 16) || tile[j + 33] != uint8_t(color >> 8)) return false;
    }
  }
  return true;
}
// The same reduced-precision code must expand to the same nearest byte
// whether a draw, a logic operation or a clear wrote it.
bool levels(EopContext* ctx, unsigned scale, unsigned format) {
  GcFifo f;
  f.setup(480, 582.f);
  f.set_untextured();
  f.bp(0x43, format);
  f.quad_ndc(-1, -1, 1, 1, 0u);
  for (unsigned code = 0; code < 64; ++code) {
    const uint32_t channel = code * 4;
    const uint32_t grey = channel * 0x01010101u;
    const float x = code / 32.f - 1.f;
    f.bp(0x41, 0x18);
    f.quad_ndc(x, 0.5f, x + 1.f / 32.f, 1.f, grey);
    f.bp(0x41, 0x601a);
    f.quad_ndc(x, -0.5f, x + 1.f / 32.f, 0.f, grey);
    f.bp(0x41, 0x18);
    f.bp(0x4f, channel | (channel << 8));
    f.bp(0x50, channel | (channel << 8));
    f.bp(0x49, code * 8 | (400 << 10));
    f.bp(0x4a, 7 | (7 << 10));
    f.bp(0x4b, address >> 5);
    f.bp(0x4d, 2);
    f.bp(0x52, 3 | (4 << 4) | (1 << 11));
  }
  f.display_copy(480);
  const auto bytes = f.seal();
  unsigned width = 0, height = 0;
  std::vector<uint8_t> pixels(640 * 480 * scale * scale * 4);
  if (!eop_submit(ctx, bytes.data(), bytes.size()) ||
      !eop_read_rgba8(ctx, pixels.data(), pixels.size(), &width, &height) ||
      width != 640 * scale || height != 480 * scale) return false;
  unsigned bad = 0;
  for (unsigned code = 0; code < 64; ++code) {
    for (unsigned y : {60u, 300u, 404u}) {
      const unsigned x = y == 404 ? code * 8 + 4 : code * 10 + 5;
      const auto* p = &pixels[4 * (y * width + x) * scale];
      for (unsigned ch = 0; ch < 3; ++ch) {
        const unsigned max = format == 0 ? 255 : format == 1 || ch == 1 ? 63 : 31;
        const unsigned input = code * 4 * (max + 1) / 256;
        const unsigned want = (input * 255 + max / 2) / max;
        if (p[ch] != want && !bad++)
          std::fprintf(stderr, "Format %u at %u,%u channel %u expected %u got %u\n", format, x, y, ch, want,
                       unsigned(p[ch]));
      }
    }
  }
  std::printf("Format %u %ux, %u of 576 color samples differ\n", format, scale, bad);
  return !bad;
}
} // namespace

int main() {
  for (unsigned scale : {1u, 2u}) {
    auto* ctx = eop_open("gc", scale);
    if (!ctx || !eop_gc_capture_copies(ctx, EOP_GC_CAPTURE_TEXTURES)) {
      std::fprintf(stderr, "Open failed. %s\n", eop_last_error());
      if (ctx) eop_close(ctx);
      return 1;
    }
    Case last = Case::OutputOnly;
    for (auto mode : {Case::ClearOnly, Case::OutputOnly, Case::PriorRam, Case::InList, Case::ReadEarly,
                      Case::NoTarget, Case::AtZero, Case::UnboundZero, Case::OutputOnly}) {
      const auto input = packet(mode);
      const auto original = input;
      const bool ok = eop_submit(ctx, input.data(), input.size());
      const std::string why = eop_last_error();
      const bool refuse = mode == Case::ReadEarly || mode == Case::NoTarget || mode == Case::UnboundZero;
      if (!refuse) last = mode;
      if (ok == refuse || (refuse && why.empty()) || input != original ||
          (mode == Case::UnboundZero && why.find("unbound texture map 1") == std::string::npos) ||
          !check(ctx, scale, last)) {
        std::fprintf(stderr, "Copy case %d at %ux failed. %s\n", int(mode), scale, why.c_str());
        eop_close(ctx);
        return 1;
      }
    }
    eop_gc_capture_copies(ctx, 0);
    for (unsigned fmt = 0; fmt < 3; ++fmt) {
      if (!levels(ctx, scale, fmt)) {
        std::fprintf(stderr, "Color levels failed. %s\n", eop_last_error());
        eop_close(ctx);
        return 1;
      }
    }
    eop_close(ctx);
    std::printf("%ux, output-only copies, prior RAM, list, reuse and error recovery passed\n", scale);
  }
  return 0;
}
