// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
//
// Texture-unit state of a draw: the sampler a texture map's mode registers describe, and where the map's texels sit
// in TMEM (its two 512 KiB banks) with whether they stay cached there. Written from the GameCube texture register
// layouts (TX_SETMODE0/1, TX_SETIMAGE1/2) and the plan's TMEM record.

#include "gxcore_internal.hpp"

#include <algorithm>
#include <cstdint>

namespace nimbus::gxcore {

namespace {

// Sets a narrow record field from a computed value.
template <class Field, class Value>
inline void put(Field& field, Value value) {
  field = static_cast<Field>(value);
}

// TX_SETMODE0 bits 5-6 -> the host mip filter (PlanSampler::host_mip: 0 nearest, 1 linear, 2 none): code 0 has no
// mips, code 2 is linear, codes 1 and 3 are nearest.
constexpr std::uint8_t kHostMipFor[4] = {2, 0, 1, 0};
// TX_SETMODE0 bits 19-20 -> the anisotropy factor (code 3 is not a hardware setting: 1).
constexpr std::uint8_t kAnisoFor[4] = {1, 2, 4, 1};

// Bytes of one TMEM bank region for its cache width / height codes: the square codes 3, 4 and 5 hold 32, 128 and
// 512 KiB; any other pair 512 << w << h bytes (codes past 16 count as 16).
std::uint32_t region_bytes(std::uint32_t w, std::uint32_t h) {
  if (w == h && w >= 3u && w <= 5u)
    return (32u * 1024u) << (2u * (w - 3u));
  return static_cast<std::uint32_t>((std::uint64_t{512} << std::min(w, 16u)) << std::min(h, 16u));
}

// A byte range of TMEM; an empty one (size 0) meets nothing.
struct Region {
  std::uint64_t from = 0, to = 0;
  bool meets(const Region& o) const { return from < to && o.from < o.to && from < o.to && o.from < to; }
};

}  // namespace

// ---- Sampler ---------------------------------------------------------------------------------------------------
// TX_SETMODE0: wrap s bits 0-1, wrap t 2-3, mag 4, mip mode 5-6, min 7, diagonal lod 8, lod bias 9-16 (signed,
// 1/32 steps), max anisotropy 19-20, lod clamp 21. TX_SETMODE1: min lod bits 0-7, max lod 8-15 (1/16 steps).
PlanSampler sampler_from_modes(std::uint32_t mode0, std::uint32_t mode1, bool written) {
  PlanSampler out{};
  out.valid = written;
  const std::uint32_t wrap_s = bits(mode0, 2, 0), wrap_t = bits(mode0, 2, 2);
  const std::uint32_t mip = bits(mode0, 2, 5), aniso_code = bits(mode0, 2, 19);
  const std::uint32_t bias_code = bits(mode0, 8, 9);
  const std::uint32_t lod_lo = bits(mode1, 8, 0), lod_hi = bits(mode1, 8, 8);

  // The register fields as written (wrap code 3 is not a hardware mode: recorded as clamp, 0).
  put(out.wrap_s, wrap_s == 3u ? 0u : wrap_s);
  put(out.wrap_t, wrap_t == 3u ? 0u : wrap_t);
  put(out.mag_filter, bits(mode0, 1, 4));
  put(out.min_filter, bits(mode0, 1, 7));  // bit 7 only; bits 5-6 are the mip mode
  put(out.mipmap_filter, mip);
  put(out.diag_lod, bits(mode0, 1, 8));
  put(out.max_aniso, aniso_code);
  put(out.lod_clamp, bits(mode0, 1, 21));
  put(out.lod_bias_raw, bias_code);
  put(out.min_lod_raw, lod_lo);
  put(out.max_lod_raw, lod_hi);

  // The host sampler. The wrap codes 0-2 are the host address modes (clamp, repeat, mirror).
  out.host_address_u = out.wrap_s;
  out.host_address_v = out.wrap_t;
  put(out.host_mag, bits(mode0, 1, 4));
  put(out.host_min, bits(mode0, 1, 7));
  out.host_mip = kHostMipFor[mip];
  const bool mipmapped = mip != 0u;
  if (mipmapped) {
    out.host_lod_min = static_cast<float>(std::min(lod_lo, lod_hi)) / 16.0f;
    out.host_lod_max = static_cast<float>(lod_hi) / 16.0f;
    out.host_lod_bias = static_cast<float>(static_cast<std::int8_t>(static_cast<std::uint8_t>(bias_code))) / 32.0f;
    out.mip_count = std::max<std::uint32_t>(1u, (lod_hi + 15u) / 16u);
  }
  // Anisotropy needs mips; with them it forces linear mag / min / mip filtering.
  const std::uint32_t aniso = mipmapped ? kAnisoFor[aniso_code] : 1u;
  put(out.host_max_anisotropy, aniso);
  if (aniso > 1u) {
    out.host_mag = out.host_min = 1u;
    out.host_mip = 1u;
    out.host_aniso_forced_trilinear = 1u;
  }
  return out;
}

// ---- TMEM residency --------------------------------------------------------------------------------------------
// Per used map: TX_SETIMAGE1 places its even-bank region and TX_SETIMAGE2 its odd-bank region (first line bits 0-14,
// cache width code 15-17, height code 18-20; TX_SETIMAGE1 bit 21: the game manages the region itself). A map with a
// bound texture (fit size given) gets region sizes: the even region always, the odd one too when the texture has
// mips or is RGBA8 (both banks), and twice each for mips (the odd one only for RGBA8). It stays cached when the
// texture's bytes (width * height * 32) fit every region it uses and no region overlaps another one of this map or
// of another bound map; otherwise it is bound but not cached. A map with no texture bound has no sizes and no state.
void plan_tmem_residency(const TmemMap (&maps)[8], std::uint32_t used, PlanTmemUnit (&out)[8]) {
  constexpr std::uint8_t kInvalid = 0, kBound = 1, kCached = 2;
  Region even[8], odd[8];
  bool bound[8] = {};
  for (std::uint32_t t = 0; t < 8u; ++t) {
    if (((used >> t) & 1u) == 0u)
      continue;
    const TmemMap& m = maps[t];
    PlanTmemUnit& u = out[t];
    u = PlanTmemUnit{};
    if (!m.image1_written && !m.image2_written)
      continue;
    u.valid = true;
    if (m.image2_written) {
      u.odd_line = bits(m.image2, 15, 0);
      u.odd_base = u.odd_line * kTmemLineSize;
      u.odd_cache_w = bits(m.image2, 3, 15);
      u.odd_cache_h = bits(m.image2, 3, 18);
    }
    if (m.image1_written) {
      u.even_line = bits(m.image1, 15, 0);
      u.even_base = u.even_line * kTmemLineSize;
      u.even_cache_w = bits(m.image1, 3, 15);
      u.even_cache_h = bits(m.image1, 3, 18);
      u.cache_manually_managed = bits(m.image1, 1, 21) != 0u;
    }
    u.state = kInvalid;
    if (m.fit_w == 0u && m.fit_h == 0u)
      continue;
    const bool two_banks = m.mipmapped || m.rgba8;
    std::uint32_t even_size = region_bytes(u.even_cache_w, u.even_cache_h);
    std::uint32_t odd_size = two_banks ? region_bytes(u.odd_cache_w, u.odd_cache_h) : 0u;
    const std::uint64_t need = std::uint64_t{m.fit_w} * m.fit_h * 32u;
    const bool fits = need <= even_size && (!two_banks || need <= odd_size);
    if (m.mipmapped) {
      even_size <<= 1u;
      odd_size <<= m.rgba8 ? 1u : 0u;
    }
    u.even_size = even_size;
    u.odd_size = odd_size;
    even[t] = {u.even_base, std::uint64_t{u.even_base} + even_size};
    odd[t] = {u.odd_base, std::uint64_t{u.odd_base} + odd_size};
    bound[t] = true;
    u.state = fits ? kCached : kBound;
    if (even[t].meets(odd[t])) {
      u.state = kBound;
      u.self_overlap = 1u;
    }
  }
  // Two bound maps whose regions overlap evict each other: neither stays cached.
  for (std::uint32_t i = 0; i < 8u; ++i)
    for (std::uint32_t j = i + 1u; j < 8u; ++j) {
      if (!bound[i] || !bound[j])
        continue;
      const bool clash =
          even[i].meets(even[j]) || even[i].meets(odd[j]) || odd[i].meets(even[j]) || odd[i].meets(odd[j]);
      if (clash)
        out[i].state = out[j].state = kBound;
    }
}

}  // namespace nimbus::gxcore
