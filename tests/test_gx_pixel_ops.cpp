// SPDX-License-Identifier: GPL-3.0-only
// Exercise the same FIFO in a native window and through the packet API.
#include "gx_test_fifo.hpp"
#include <providence/eop.h>
#include <providence/gx_session.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <thread>

namespace {
constexpr unsigned width = 640, height = 480;
constexpr uint32_t destination = 0x639555ffu, source = 0xa65333ffu;
constexpr uint32_t first = 0x6c7e13ffu, second = 0x35cf74ffu, cyan = 0x00ffffffu;
constexpr uint32_t display = 0x00100000u;

GcFifo scene() {
  GcFifo f;
  f.setup(height, 582.f);
  f.set_untextured();
  f.bp(0x44, 3);
  auto rect = [&](unsigned x, unsigned y, unsigned w, unsigned h, uint32_t color) {
    f.quad_ndc(x / 320.f - 1.f, 1.f - (y + h) / 240.f, (x + w) / 320.f - 1.f, 1.f - y / 240.f, color);
  };
  rect(0, 0, width, height, destination);
  for (unsigned op = 0; op < 16; ++op) {
    f.bp(0x41, 0x1a | (op << 12));
    rect((op % 4) * 128, (op / 4) * 80, 128, 80, source);
  }

  // Overlapping quads in ONE triangle list. The overlap sees both XORs.
  f.bp(0x41, 0x601a);
  const size_t begin = f.buf.size();
  rect(0, 320, 320, 80, first);
  const size_t next = f.buf.size();
  rect(160, 320, 320, 80, second);
  f.buf[begin + 2] = 12;
  f.buf.erase(f.buf.begin() + next, f.buf.begin() + next + 3);
  // Preserve every other native line of a destination-dependent draw.
  f.bp(0x44, 2);
  rect(0, 400, 512, 80, first);
  f.bp(0x44, 3);

  // The host supplies a 4x4 RGB565 texture at the address of the last XFB.
  // A cached display surface must never become this draw's texture source.
  f.ram_base = display;
  for (unsigned i = 0; i < 16; ++i) {
    f.ram.push_back(0x07);
    f.ram.push_back(0xff);
  }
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
  f.bp(0x88, 3u | (3u << 10) | (4u << 20));
  f.bp(0x94, f.ram_base >> 5);
  f.bp(0x28, 0x40);
  f.bp(0xc0, 0x08fff8);
  f.bp(0xc1, 0x08ffc0);
  f.buf.insert(f.buf.end(), {0x90, 0, 6});
  for (unsigned i : {0u, 1u, 3u, 0u, 3u, 2u}) {
    f.f32(i & 1 ? 1.f : 0.6f);
    f.f32(i & 2 ? -1.f : 1.f);
    f.f32(-0.5f);
    f.be32(0xffffffffu);
    f.f32(float(i & 1));
    f.f32(float(i >> 1));
  }
  f.display_copy(height);
  return f;
}

uint32_t expected(unsigned x, unsigned y) {
  if (x >= 512) return destination ^ cyan;
  if (y < 320) {
    // Each bit pair addresses one bit of the hardware's four-bit truth table.
    const unsigned op = (y / 80) * 4 + x / 128;
    uint32_t value = 0;
    for (unsigned bit = 8; bit < 32; ++bit) {
      const unsigned index = (((source >> bit) & 1u) << 1) | ((destination >> bit) & 1u);
      value |= ((op >> (3u - index)) & 1u) << bit;
    }
    return value;
  }
  if (y < 400)
    return destination ^ (x < 320 ? first : 0u) ^ (x >= 160 && x < 480 ? second : 0u);
  return destination ^ (y % 2 ? 0u : first);
}

bool check(const char* route, unsigned scale, const std::vector<uint8_t>& bytes) {
  uint32_t errors[4]{};
  if (bytes.size() < size_t(width) * height * 4 * scale * scale) return false;
  for (unsigned y = 0; y < height * scale; ++y) {
    for (unsigned x = 0; x < width * scale; ++x) {
      const auto* p = &bytes[(size_t(y) * width * scale + x) * 4];
      const uint32_t rgb = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8);
      const uint32_t want = expected(x / scale, y / scale) & 0xffffff00u;
      if (rgb == want) continue;
      const unsigned part = x >= 512 * scale ? 3 : y < 320 * scale ? 0 : y < 400 * scale ? 1 : 2;
      if (!errors[part]++)
        std::fprintf(stderr, "%s %ux at %u,%u expected %06x got %06x\n", route, scale, x, y, want >> 8, rgb >> 8);
    }
  }
  std::printf("%s %ux, %u RGB pixels. Mismatches in logic %u, overlap %u, field %u, texture %u\n",
              route, scale, width * height * scale * scale, errors[0], errors[1], errors[2], errors[3]);
  return !(errors[0] | errors[1] | errors[2] | errors[3]);
}

bool offscreen(const GcFifo& fifo, unsigned scale) {
  auto* ctx = eop_open("gc", scale);
  if (!ctx) return false;
  const auto packet = fifo.seal();
  std::vector<uint8_t> rgba(width * height * scale * scale * 4u);
  unsigned w = 0, h = 0;
  const bool ok = eop_submit(ctx, packet.data(), packet.size()) &&
                  eop_read_rgba8(ctx, rgba.data(), rgba.size(), &w, &h) &&
                  w == width * scale && h == height * scale;
  if (!ok) std::fprintf(stderr, "GX frame failed. %s\n", eop_last_error());
  eop_close(ctx);
  return ok && check("packet", scale, rgba);
}

bool window(const GcFifo& fifo, unsigned scale) {
  std::vector<uint8_t> ram(24u << 20);
  std::copy(fifo.ram.begin(), fifo.ram.end(), ram.begin() + fifo.ram_base);
  void* ctx = sagas_gx_graphics_open(ram.data(), unsigned(ram.size()), ".", "vulkan");
  if (!ctx) return false;
  bool ok = sagas_gx_loading_wait(ctx) != 0;
  for (unsigned n = 0; ok && n < 12; ++n) {
    sagas_gx_stream_write(ctx, fifo.buf.data(), unsigned(fifo.buf.size()));
    sagas_gx_stream_present(ctx, display);
    std::this_thread::sleep_for(std::chrono::milliseconds(16));
    ok = !sagas_gx_graphics_closed(ctx);
  }
  if (ok) sagas_gx_stream_sync(ctx);
  sagas_gx_graphics_close(ctx);
  // The frame capture contains all 528 EFB lines, including the unused lower 48.
  std::vector<uint8_t> rgba(width * 528u * scale * scale * 4u);
  std::ifstream image("frame-10.rgba", std::ios::binary);
  if (!ok || !image.read(reinterpret_cast<char*>(rgba.data()), rgba.size()) || image.peek() != EOF) {
    std::fprintf(stderr, "Missing or incomplete GX window frame capture.\n");
    return false;
  }
  return check("window", scale, rgba);
}
} // namespace

int main(int argc, char** argv) {
  const auto fifo = scene();
  if (argc == 1) {
    bool ok = true;
    for (unsigned scale : {1u, 2u}) ok &= offscreen(fifo, scale);
    return ok ? 0 : 1;
  }
  if (argc != 3 || std::strcmp(argv[1], "--window") ||
      (std::strcmp(argv[2], "1") && std::strcmp(argv[2], "2"))) return 2;
  return window(fifo, unsigned(argv[2][0] - '0')) ? 0 : 1;
}
