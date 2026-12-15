// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// Index ranges of a vertex stream's indexed attributes (GPU vertex decode: which part of each array to upload).
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#if defined(__SSE4_1__)
#include <smmintrin.h>
#endif

namespace nimbus::gxcore {

// One index column of a vertex stream: its byte offset inside a vertex, its width (1 byte, or 2 bytes big-endian),
// and the smallest / largest index seen (lo > hi until a vertex is scanned).
struct IndexColumn {
  std::uint32_t off = 0, size = 1;
  std::uint32_t lo = 0xFFFFFFFFu, hi = 0u;
};

// The plain scan of one column over vertices [first, count): two independent min/max chains.
inline void scan_index_column_scalar(const std::uint8_t* p, std::uint32_t vs, std::uint32_t first, std::uint32_t count,
                                     IndexColumn& c) {
  const std::uint8_t* q = p + c.off;
  std::uint32_t lo0 = c.lo, hi0 = c.hi, lo1 = 0xFFFFFFFFu, hi1 = 0u;
  std::uint32_t v = first;
  if (c.size == 1u) {
    for (; v + 1u < count; v += 2u) {
      const std::uint32_t i0 = q[std::size_t(v) * vs], i1 = q[std::size_t(v + 1u) * vs];
      lo0 = std::min(lo0, i0); hi0 = std::max(hi0, i0);
      lo1 = std::min(lo1, i1); hi1 = std::max(hi1, i1);
    }
    if (v < count) { const std::uint32_t i0 = q[std::size_t(v) * vs]; lo0 = std::min(lo0, i0); hi0 = std::max(hi0, i0); }
  } else {
    const auto be16 = [](const std::uint8_t* b) { return (std::uint32_t(b[0]) << 8) | b[1]; };
    for (; v + 1u < count; v += 2u) {
      const std::uint32_t i0 = be16(q + std::size_t(v) * vs), i1 = be16(q + std::size_t(v + 1u) * vs);
      lo0 = std::min(lo0, i0); hi0 = std::max(hi0, i0);
      lo1 = std::min(lo1, i1); hi1 = std::max(hi1, i1);
    }
    if (v < count) { const std::uint32_t i0 = be16(q + std::size_t(v) * vs); lo0 = std::min(lo0, i0); hi0 = std::max(hi0, i0); }
  }
  c.lo = std::min(lo0, lo1);
  c.hi = std::max(hi0, hi1);
}

// Min / max of every column over `count` vertices of `vs` bytes at `p`, where `avail` bytes from p are readable.
// Vertices of up to 16 bytes go through SSE4.1 one row at a time for all columns together: unsigned byte min / max for
// the 1-byte columns, and the 2-byte columns gathered (byte-swapped) into 16-bit lanes for unsigned 16-bit min / max.
// Rows whose 16-byte load would pass `avail`, wider vertices, and builds without SSE4.1 take the plain scan. The
// results are the same min / max either way.
inline void scan_index_columns(const std::uint8_t* p, std::size_t avail, std::uint32_t vs, std::uint32_t count,
                               IndexColumn* cols, std::uint32_t n) {
  if (n == 0u || count == 0u) return;
  std::uint32_t done = 0;
#if defined(__SSE4_1__)
  std::uint32_t n16 = 0;
  bool any8 = false;
  for (std::uint32_t i = 0; i < n; ++i) {
    if (cols[i].size == 1u) any8 = true;
    else ++n16;
  }
  if (vs != 0u && vs <= 16u && n16 <= 8u && avail >= 16u) {
    const std::size_t safe = (avail - 16u) / vs + 1u;  // rows whose 16-byte load stays inside `avail`
    const std::uint32_t rows = safe < count ? static_cast<std::uint32_t>(safe) : count;
    alignas(16) std::uint8_t shuf[16];
    std::uint32_t lane16[16] = {};
    for (auto& b : shuf) b = 0x80u;  // zero lanes (never read back)
    std::uint32_t lane = 0;
    for (std::uint32_t i = 0; i < n; ++i) {
      if (cols[i].size == 1u) continue;
      shuf[2u * lane] = static_cast<std::uint8_t>(cols[i].off + 1u);  // little-endian lane: low byte first
      shuf[2u * lane + 1u] = static_cast<std::uint8_t>(cols[i].off);
      lane16[i] = lane++;
    }
    const __m128i mask = _mm_load_si128(reinterpret_cast<const __m128i*>(shuf));
    __m128i mn8 = _mm_set1_epi8(-1), mx8 = _mm_setzero_si128();
    __m128i mn16 = _mm_set1_epi16(-1), mx16 = _mm_setzero_si128();
    const std::uint8_t* row = p;
    if (any8 && n16 != 0u) {
      for (std::uint32_t v = 0; v < rows; ++v, row += vs) {
        const __m128i r = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row));
        mn8 = _mm_min_epu8(mn8, r); mx8 = _mm_max_epu8(mx8, r);
        const __m128i w = _mm_shuffle_epi8(r, mask);
        mn16 = _mm_min_epu16(mn16, w); mx16 = _mm_max_epu16(mx16, w);
      }
    } else if (any8) {
      for (std::uint32_t v = 0; v < rows; ++v, row += vs) {
        const __m128i r = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row));
        mn8 = _mm_min_epu8(mn8, r); mx8 = _mm_max_epu8(mx8, r);
      }
    } else {
      for (std::uint32_t v = 0; v < rows; ++v, row += vs) {
        const __m128i w = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(row)), mask);
        mn16 = _mm_min_epu16(mn16, w); mx16 = _mm_max_epu16(mx16, w);
      }
    }
    if (rows != 0u) {
      alignas(16) std::uint8_t lo8[16], hi8[16];
      alignas(16) std::uint16_t lo16[8], hi16[8];
      _mm_store_si128(reinterpret_cast<__m128i*>(lo8), mn8); _mm_store_si128(reinterpret_cast<__m128i*>(hi8), mx8);
      _mm_store_si128(reinterpret_cast<__m128i*>(lo16), mn16); _mm_store_si128(reinterpret_cast<__m128i*>(hi16), mx16);
      for (std::uint32_t i = 0; i < n; ++i) {
        IndexColumn& c = cols[i];
        const std::uint32_t lo = c.size == 1u ? lo8[c.off] : lo16[lane16[i]];
        const std::uint32_t hi = c.size == 1u ? hi8[c.off] : hi16[lane16[i]];
        c.lo = std::min(c.lo, lo);
        c.hi = std::max(c.hi, hi);
      }
    }
    done = rows;
  }
#else
  (void)avail;
#endif
  if (done < count)
    for (std::uint32_t i = 0; i < n; ++i) scan_index_column_scalar(p, vs, done, count, cols[i]);
}

}  // namespace nimbus::gxcore
