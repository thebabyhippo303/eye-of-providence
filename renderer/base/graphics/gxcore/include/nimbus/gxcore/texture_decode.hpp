// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Headless GX texture decoding: guest texture bytes to tight RGBA8 (width * height * 4 bytes, R G B A per texel,
// the same on any host byte order). Level 0 only; standard library only, nothing GPU-side. The implementation is
// src/gxcore_texture_decode.cpp in the clean tree, on top of its ngx decoder.
#include <cstddef>
#include <cstdint>
#include <vector>

namespace nimbus::gxcore {

// GX texture formats by their hardware codes (the texture format field of TX_SETIMAGE0).
enum class TexFormat : std::uint32_t { I4, I8, IA4, IA8, RGB565, RGB5A3, RGBA8, C4 = 8, C8, C14X2, CMPR = 14 };

// Palette (TLUT) entry formats by their hardware codes.
enum class TlutFormat : std::uint32_t { IA8, RGB565, RGB5A3 };

// Decoded texels: tight RGBA8 rows.
using TexelBytes = std::vector<std::uint8_t>;

// True for the colour-indexed formats (C4, C8, C14X2), which need a palette.
bool is_ci_format(std::uint32_t fmt);

// A direct (non-indexed) format. Empty on an unknown or indexed format, or when `src_size` (the readable bytes at
// `src`) is short of the whole level.
TexelBytes decode_texture(std::uint32_t fmt, std::uint32_t w, std::uint32_t h, const std::uint8_t* src,
                          std::size_t src_size);

// A palette: `count` big-endian 16-bit entries to count * 4 RGBA bytes. Empty on no entries, null or short data, or
// an unknown palette format.
TexelBytes decode_tlut(std::uint32_t pal_fmt, std::uint32_t count, const std::uint8_t* pal, std::size_t pal_size);

// An indexed format through its palette. An index at or past `pal_count` gives 0, 0, 0, 0. Empty when a side is 0,
// the format is not indexed, or the indices or the palette cannot be read.
TexelBytes decode_ci(std::uint32_t fmt, std::uint32_t w, std::uint32_t h, const std::uint8_t* src,
                     std::size_t src_size, std::uint32_t pal_fmt, std::uint32_t pal_count, const std::uint8_t* pal,
                     std::size_t pal_size);

}  // namespace nimbus::gxcore
