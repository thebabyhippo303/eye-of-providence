// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// nimbus::gxcore texture decoding (base/graphics/gxcore/include/nimbus/gxcore/texture_decode.hpp) on top of the clean
// ngx decoder (texture_decode.hpp here). Replaces the handout's base/graphics/gxcore/src/texture_decode.cpp.
#include <nimbus/gxcore/texture_decode.hpp>

#include "texture_decode.hpp"

namespace {

using Bytes = nimbus::gxcore::TexelBytes;
using nimbus::gxcore::TexFormat;
using nimbus::gxcore::TlutFormat;

constexpr std::uint32_t code(TexFormat f) { return static_cast<std::uint32_t>(f); }

// The texture format whose 16-bit texel layout a palette entry shares; 0 for an unknown palette format.
std::uint32_t entry_layout(std::uint32_t pal_fmt) {
  switch (static_cast<TlutFormat>(pal_fmt)) {
  case TlutFormat::IA8:
    return ngx::kTexIA8;
  case TlutFormat::RGB565:
    return ngx::kTexRGB565;
  case TlutFormat::RGB5A3:
    return ngx::kTexRGB5A3;
  }
  return 0;
}

// Whether `count` palette entries can be read from `pal` (pal_size bytes) in a known palette format.
bool palette_readable(std::uint32_t pal_fmt, std::uint32_t count, const std::uint8_t* pal, std::size_t pal_size) {
  return count != 0 && pal != nullptr && pal_size / 2 >= count && entry_layout(pal_fmt) != 0;
}

Bytes level0(std::uint32_t fmt, std::uint32_t w, std::uint32_t h, const std::uint8_t* src, std::size_t src_size,
             const std::uint8_t* pal, std::uint32_t pal_fmt, std::uint32_t pal_count) {
  if (src == nullptr || w == 0 || h == 0)
    return {};
  Bytes rgba(std::size_t(w) * h * 4);
  const bool ok = ngx::decode_texture_rgba8(fmt, w, h, src, src_size, pal, pal_fmt, pal_count, rgba.data());
  return ok ? rgba : Bytes{};
}

}  // namespace

namespace nimbus::gxcore {

bool is_ci_format(std::uint32_t fmt) {
  switch (fmt) {
  case code(TexFormat::C4):
  case code(TexFormat::C8):
  case code(TexFormat::C14X2):
    return true;
  default:
    return false;
  }
}

Bytes decode_texture(std::uint32_t fmt, std::uint32_t w, std::uint32_t h, const std::uint8_t* src,
                     std::size_t src_size) {
  // Indexed formats need their palette: decode_ci.
  return is_ci_format(fmt) ? Bytes{} : level0(fmt, w, h, src, src_size, nullptr, 0, 0);
}

Bytes decode_tlut(std::uint32_t pal_fmt, std::uint32_t count, const std::uint8_t* pal, std::size_t pal_size) {
  if (!palette_readable(pal_fmt, count, pal, pal_size))
    return {};
  const std::uint32_t layout = entry_layout(pal_fmt);
  Bytes rgba(std::size_t(count) * 4);
  std::uint8_t* out = rgba.data();
  for (const std::uint8_t* entry = pal; entry != pal + std::size_t(count) * 2; entry += 2, out += 4) {
    const std::uint32_t px = ngx::expand_texel16(layout, static_cast<std::uint16_t>(entry[0] << 8 | entry[1]));
    out[0] = static_cast<std::uint8_t>(px);
    out[1] = static_cast<std::uint8_t>(px >> 8);
    out[2] = static_cast<std::uint8_t>(px >> 16);
    out[3] = static_cast<std::uint8_t>(px >> 24);
  }
  return rgba;
}

Bytes decode_ci(std::uint32_t fmt, std::uint32_t w, std::uint32_t h, const std::uint8_t* src, std::size_t src_size,
                std::uint32_t pal_fmt, std::uint32_t pal_count, const std::uint8_t* pal, std::size_t pal_size) {
  // The palette must be readable on its own (decode_tlut's rules); an index past pal_count decodes to 0, 0, 0, 0.
  if (!is_ci_format(fmt) || !palette_readable(pal_fmt, pal_count, pal, pal_size))
    return {};
  return level0(fmt, w, h, src, src_size, pal, pal_fmt, pal_count);
}

}  // namespace nimbus::gxcore
