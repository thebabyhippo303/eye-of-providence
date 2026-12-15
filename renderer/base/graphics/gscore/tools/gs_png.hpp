// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Minimal PNG writer for gscore tools (RGBA8, zlib "stored" blocks: no compression library needed).
#include <cstdint>
#include <cstdio>
#include <vector>
namespace nimbus::gscore {
inline uint32_t png_crc(const uint8_t* p, size_t n, uint32_t c = 0xFFFFFFFFu) {
  static uint32_t t[256]; static bool init = false;
  if (!init) { for (uint32_t i = 0; i < 256; i++) { uint32_t k = i; for (int j = 0; j < 8; j++) k = (k & 1) ? 0xEDB88320u ^ (k >> 1) : k >> 1; t[i] = k; } init = true; }
  for (size_t i = 0; i < n; i++) c = t[(c ^ p[i]) & 255] ^ (c >> 8);
  return c;
}
inline bool write_png(const char* path, const uint8_t* rgba, unsigned w, unsigned h) {
  std::vector<uint8_t> raw; raw.reserve(size_t(h) * (w * 4 + 1));
  for (unsigned y = 0; y < h; y++) { raw.push_back(0); raw.insert(raw.end(), rgba + size_t(y) * w * 4, rgba + size_t(y + 1) * w * 4); }
  std::vector<uint8_t> z = {0x78, 0x01}; uint32_t a = 1, b = 0;
  for (size_t i = 0; i < raw.size(); i++) { a = (a + raw[i]) % 65521; b = (b + a) % 65521; }
  for (size_t off = 0; off < raw.size() || off == 0;) {
    const size_t n = std::min<size_t>(65535, raw.size() - off); const bool last = off + n >= raw.size();
    z.push_back(last ? 1 : 0); z.push_back(uint8_t(n)); z.push_back(uint8_t(n >> 8)); z.push_back(uint8_t(~n)); z.push_back(uint8_t((~n) >> 8));
    z.insert(z.end(), raw.begin() + off, raw.begin() + off + n); off += n; if (last) break;
  }
  const uint32_t ad = (b << 16) | a; z.push_back(uint8_t(ad >> 24)); z.push_back(uint8_t(ad >> 16)); z.push_back(uint8_t(ad >> 8)); z.push_back(uint8_t(ad));
  FILE* f = std::fopen(path, "wb"); if (!f) return false;
  auto be = [&](uint32_t v) { uint8_t c[4] = {uint8_t(v >> 24), uint8_t(v >> 16), uint8_t(v >> 8), uint8_t(v)}; std::fwrite(c, 1, 4, f); };
  auto chunk = [&](const char* type, const std::vector<uint8_t>& d) {
    be(uint32_t(d.size())); std::fwrite(type, 1, 4, f); std::fwrite(d.data(), 1, d.size(), f);
    uint32_t c = png_crc(reinterpret_cast<const uint8_t*>(type), 4); c = png_crc(d.data(), d.size(), c); be(c ^ 0xFFFFFFFFu);
  };
  static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 13, 10, 26, 10}; std::fwrite(sig, 1, 8, f);
  std::vector<uint8_t> ih = {uint8_t(w >> 24), uint8_t(w >> 16), uint8_t(w >> 8), uint8_t(w), uint8_t(h >> 24), uint8_t(h >> 16), uint8_t(h >> 8), uint8_t(h), 8, 6, 0, 0, 0};
  chunk("IHDR", ih); chunk("IDAT", z); chunk("IEND", {});
  return std::fclose(f) == 0;
}
}  // namespace nimbus::gscore
