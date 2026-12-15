// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstdint>
#include <cstring>
#include <vector>

// Construct NGXF packets from register and direct vertex writes in memory.
struct GcFifo {
  static void wr32_le(uint8_t *p, uint32_t v) {
    p[0] = uint8_t(v);
    p[1] = uint8_t(v >> 8);
    p[2] = uint8_t(v >> 16);
    p[3] = uint8_t(v >> 24);
  }
  std::vector<uint8_t> buf;
  std::vector<uint8_t> ram;
  uint32_t ram_base = 0;

  void be32(uint32_t v) {
    buf.push_back(uint8_t(v >> 24));
    buf.push_back(uint8_t(v >> 16));
    buf.push_back(uint8_t(v >> 8));
    buf.push_back(uint8_t(v));
  }
  void f32(float v) {
    uint32_t u;
    std::memcpy(&u, &v, 4);
    be32(u);
  }
  void bp(uint8_t reg, uint32_t val) {
    buf.push_back(0x61u);
    be32((uint32_t(reg) << 24) | (val & 0xFFFFFFu));
  }
  void cp(uint8_t reg, uint32_t val) {
    buf.push_back(0x08u);
    buf.push_back(reg);
    be32(val);
  }
  void xf(uint16_t reg, uint32_t count) {
    buf.push_back(0x10u);
    be32(((count - 1u) << 16) | reg);
  }

  void setup(unsigned disp_h, float y_orig) {
    cp(0x30, 0);
    cp(0x40, 0);
    xf(0x0000, 12);
    for (unsigned i = 0; i < 12; ++i)
      f32((i % 5u == 0u) ? 1.f : 0.f);
    xf(0x1008, 2);
    be32(1);
    be32(1);
    xf(0x100E, 4);
    be32(1);
    be32(0);
    be32(1);
    be32(0);
    xf(0x1018, 2);
    be32(0);
    be32(0);
    xf(0x101A, 6);
    f32(320.f);
    f32(-float(disp_h) / 2.f);
    f32(16777215.f);
    f32(342.f + 320.f);
    f32(y_orig);
    f32(16777215.f);
    xf(0x1020, 7);
    f32(1.f);
    f32(0.f);
    f32(1.f);
    f32(0.f);
    f32(1.f);
    f32(0.f);
    be32(1);
    bp(0x40, 0x00);
    bp(0x41, 0x18);
    bp(0x42, 0x00);
    bp(0x43, 0x00);
    bp(0x20, (342u << 12) | 342u);
    bp(0x21, ((342u + 640u - 1u) << 12) | (342u + disp_h - 1u));
    bp(0x59, (171u << 10) | 171u);
    bp(0x49, 0);
    bp(0x4A, (((disp_h - 1u) & 0x3FFu) << 10) | (640u - 1u));
    bp(0xF6, 4);
    bp(0xF7, 14);
    bp(0xF3, 0x3F0000);
  }
  void set_untextured() {
    cp(0x50, 0x2200);
    cp(0x60, 0);
    cp(0x70, 0x16009);
    cp(0x80, 0);
    cp(0x90, 0);
    xf(0x103F, 1);
    be32(0);
    bp(0x00, 0x10);
    bp(0x28, 0);
    bp(0xC0, 0x08FFFA);
    bp(0xC1, 0x08FFD0);
  }
  void quad_ndc(float x0, float y0, float x1, float y1, uint32_t rgba, float z = -0.5f) {
    const float v[6][2] = {{x0, y1}, {x1, y1}, {x1, y0}, {x0, y1}, {x1, y0}, {x0, y0}};
    buf.push_back(0x90);
    buf.push_back(0);
    buf.push_back(6);
    for (unsigned i = 0; i < 6; ++i) {
      f32(v[i][0]);
      f32(v[i][1]);
      f32(z);
      be32(rgba);
    }
  }
  void display_copy(unsigned h) {
    bp(0x49, 0);
    bp(0x4A, (((h - 1u) & 0x3FFu) << 10) | (640u - 1u));
    bp(0x4B, 0x8000);
    bp(0x4D, (640u * 2u) / 32u);
    bp(0x4E, 256u);
    bp(0x52, 1u << 14);
  }
  std::vector<uint8_t> seal() const {
    std::vector<uint8_t> out(32u + buf.size() + ram.size(), 0u);
    std::memcpy(out.data(), "NGXFRM01", 8);
    wr32_le(out.data() + 8, 1u);
    wr32_le(out.data() + 12, uint32_t(buf.size()));
    wr32_le(out.data() + 16, ram.empty() ? 0u : ram_base);
    wr32_le(out.data() + 20, uint32_t(ram.size()));
    std::memcpy(out.data() + 32, buf.data(), buf.size());
    if (!ram.empty())
      std::memcpy(out.data() + 32 + buf.size(), ram.data(), ram.size());
    return out;
  }
};
