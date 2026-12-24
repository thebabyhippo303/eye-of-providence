// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// Draw planning: a GX draw (and the draws batched onto it under the same state) turned into a DrawPlan - pipeline
// and shader keys, vertex / pixel shader constants, vertices decoded into the fixed or the compact layout, indices,
// and the texture, sampler, TMEM, scissor and depth records the GPU side submits. Written from the plan gap cards,
// the GX register layouts (CP VCD/VAT, XF, BP) and the renderer findings packet.
#include "gxcore_internal.hpp"
#include "../../../include/nimbus/dev_env.hpp"   // 2.2 NOPROF: dev / capture / profiling switches, NULL in a final release renderer
#include "nimbus/gxcore/stylize.hpp"
#include "index_scan.hpp"
#include "nimbus/gxcore/gpu_decode.hpp"
#include "nimbus/lockfree.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <span>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace nimbus::gxcore {
extern std::atomic<std::uint8_t> g_cel_mode, g_afx_mode;  // stylized looks (set_stylize, end of file)

namespace ar = ::nimbus::aurora_recomp;

namespace {

// A consumed texture as a plan record: its texels and palette as the resolver found them, `valid` as given. The sampler
// is the caller's to set; the content hash stays 0 (the producer does not know it; the uploader hashes the bytes).
PlanTexture plan_texture(const ar::ConsumedTexture& from, bool valid) {
  PlanTexture r{};
  r.valid = valid;
  r.address = from.address;
  r.size = from.size;
  r.format = from.format;
  r.width = from.width;
  r.height = from.height;
  r.data = from.host_data;
  r.available = from.host_available;
  r.host_serial = from.host_serial;
  r.has_tlut = from.has_tlut;
  r.tlut_address = from.tlut_address;
  r.tlut_format = from.tlut_format;
  r.tlut_entries = from.tlut_entries;
  r.tlut_data = from.tlut_host_data;
  r.tlut_available = from.tlut_host_available;
  return r;
}

// ---- Vertex walk: CP VCD / VAT -> the payload layout of one vertex ---------------------------------------------
// Bytes of one component of VAT component format `format`: u8 / s8 1, u16 / s16 2, f32 4. The undefined codes 5-7
// behave as f32. Anything else is invalid (0).
inline std::uint32_t component_size(std::uint32_t format) {
  if (format <= 1u)
    return 1u;
  if (format <= 3u)
    return 2u;
  if (format <= 7u)
    return 4u;
  return 0u;
}

// Bytes of one vertex colour by colour format: RGB565 2, RGB888 3, RGB888x 4, RGBA4444 2, RGBA6666 3, RGBA8888 4.
// Codes 6 and 7 are invalid (0).
inline std::uint32_t color_size(std::uint32_t format) {
  static constexpr std::uint8_t kBytes[8] = {2, 3, 4, 2, 3, 4, 0, 0};
  return format < 8u ? kBytes[format] : 0u;
}

// The fixed fraction of a normal component format: u8 7, s8 6, u16 15, s16 14; float and the undefined codes 0.
inline std::uint32_t normal_frac(std::uint32_t format) {
  if (format >= 4u)
    return 0u;
  return ((format & 2u) != 0u ? 15u : 7u) - (format & 1u);
}

// ar::build_topology_indices for a plan's own indices (PlanIndices, grown without zeroing): the index count of n
// vertices of `primitive` (0: no triangles), appended to *out from vertex `first` unless out is null.
static std::uint32_t append_topology_indices(ar::GxPrimitive primitive, std::uint16_t first, std::uint16_t count,
                                             PlanIndices* out) {
  const std::uint32_t n = ar::topology_index_count(primitive, count);
  if (out == nullptr || n == 0u) return n;
  const std::size_t at = out->size();
  if (at + n > out->capacity()) out->reserve(std::max<std::size_t>(at + n, 2u * out->capacity()));
  out->resize(at + n);
  ar::write_topology_indices(primitive, first, count, out->data() + at);
  return n;
}

// C3: display-list vertex streams are not copied by the GX thread (DeferredVertices::Draw::payload_ext). Every case that
// still copies a stream is counted here and printed every 2 s by the decode thread ([c3] line), per frame:
//   (a) gx: the draw's bytes are not in guest RAM (top-level draws in the typed ring frame): the GX thread copies them;
//   (b) gpu: a list stream not resident in the GPU copy of guest RAM: the GPU decode copies it into its batch;
//   (c) cpu: a list stream of a CPU-decoded piece under S1: copied in the snapshot, before the ack;
//   (d) keep: list draws copied by the GX thread because a mode reads payloads later (GPU-decode verify,
//       SAGAS_GEO_RESIDENT=1, SAGAS_LIST_STREAM_REF=0).
// ref counts the list draws the GX thread did not copy. Any other copy of a list stream is a bug.
struct StreamCopyStats {
  std::atomic<std::uint64_t> gx_draws{0}, gx_bytes{0}, keep_draws{0}, keep_bytes{0}, ref_draws{0}, ref_bytes{0};
  std::atomic<std::uint64_t> gpu_draws{0}, gpu_bytes{0}, cpu_draws{0}, cpu_bytes{0}, frames{0};
};
static StreamCopyStats g_stream_copies;
bool list_stream_ref_on();  // SAGAS_LIST_STREAM_REF=0, verify mode or SAGAS_GEO_RESIDENT=1: copy every stream (d)

// WalkEntry / WalkLayout / WalkMemo / DecodeScratch: nimbus/gxcore/vertex_walk.hpp
// Fills `walk` with the payload layout of one vertex under the vertex descriptor (VCD lo / hi) and the attribute table
// groups A, B, C of its format (vat). Entries follow the hardware attribute order with a running byte offset:
// PNMTXIDX, TEX0-7MTXIDX, position, normal (N, or N/T/B), colour 0, colour 1, texcoords 0-7. A direct attribute
// occupies its element bytes, an indexed one its index (1 byte for index8, 2 for index16). False when the vertex
// cannot be decoded: no position, an undefined component or colour format, or an empty walk.
bool derive_walk(WalkLayout& walk, std::uint32_t vcd_lo, std::uint32_t vcd_hi, const std::uint32_t* vat) {
  walk = WalkLayout{};
  std::uint32_t offset = 0;
  bool room = true;
  const auto add = [&](WalkEntry::Kind kind, std::uint32_t attr, std::uint32_t vcd_type, std::uint32_t format,
                       std::uint32_t count, std::uint32_t frac, std::uint32_t out_slot, std::uint32_t element_size) {
    if (walk.entry_count >= sizeof walk.entries / sizeof walk.entries[0]) {
      room = false;
      return;
    }
    WalkEntry& e = walk.entries[walk.entry_count++];
    e.kind = kind;
    e.attr = static_cast<std::uint8_t>(attr);
    e.vcd_type = static_cast<std::uint8_t>(vcd_type);
    e.format = static_cast<std::uint8_t>(format);
    e.count = static_cast<std::uint8_t>(count);
    e.frac = static_cast<std::uint8_t>(frac);
    e.out_slot = static_cast<std::uint8_t>(out_slot);
    e.element_size = element_size;
    offset += vcd_type == 1u ? element_size : (vcd_type == 2u ? 1u : 2u);
  };
  const std::uint32_t a = vat[0], b = vat[1], c = vat[2];

  // Matrix indices (VCD lo bit 0: PNMTXIDX, bits 1-8: TEX0-7MTXIDX): one direct byte each.
  if (bits(vcd_lo, 1, 0) != 0u) {
    add(WalkEntry::kPosMtxIdx, 0, 1, 0, 1, 0, 0, 1);
    walk.has_pos_mtx_idx = true;
  }
  for (std::uint32_t t = 0; t < 8u; ++t) {
    if (bits(vcd_lo, 1, 1u + t) == 0u)
      continue;
    add(WalkEntry::kTexMtxIdx, 0, 1, 0, 1, 0, t, 1);
    walk.has_tex_mtx_idx = true;
    if (t < kMaxTexGens)
      walk.tex_mtx_idx_mask = static_cast<std::uint8_t>(walk.tex_mtx_idx_mask | (1u << t));
  }

  // Position (VCD lo bits 9-10; VAT A: count bit 0 = XY / XYZ, format bits 1-3, frac bits 4-8). Every draw has one.
  const std::uint32_t pos_type = bits(vcd_lo, 2, 9);
  if (pos_type == 0u)
    return false;
  {
    const std::uint32_t format = bits(a, 3, 1);
    const std::uint32_t width = component_size(format), count = 2u + bits(a, 1, 0);
    if (width == 0u)
      return false;
    add(WalkEntry::kPos, 0, pos_type, format, count, bits(a, 5, 4), 0, count * width);
  }

  // Normal (VCD lo bits 11-12; VAT A: NBT bit 9, format bits 10-12, NBT3 bit 31). Normals ignore the VAT shift and
  // use the fixed fraction of their format (normal_frac), so their values land near [-1, 1].
  // The 9-component NBT element holds N, then the vector this file keeps as the tangent, then the binormal.
  if (const std::uint32_t nrm_type = bits(vcd_lo, 2, 11); nrm_type != 0u) {
    const std::uint32_t format = bits(a, 3, 10), width = component_size(format);
    if (width == 0u)
      return false;
    const bool with_tb = bits(a, 1, 9) != 0u;
    walk.has_normal = true;
    walk.has_nbt = with_tb;
    if (with_tb && bits(a, 1, 31) != 0u && nrm_type != 1u) {
      // NBT3: three indices, one per vector; part k reads its 3 components at 3k of the element its index selects.
      for (std::uint32_t part = 0; part < 3u; ++part)
        add(WalkEntry::kNormal, 1, nrm_type, format, 3, normal_frac(format), part, 9u * width);
    } else {
      const std::uint32_t count = with_tb ? 9u : 3u;
      add(WalkEntry::kNormal, 1, nrm_type, format, count, normal_frac(format), 0, count * width);
    }
  }

  // Colours 0 and 1 (VCD lo bits 13-14 / 15-16; VAT A: count bit 13 / 17, colour format bits 14-16 / 18-20).
  for (std::uint32_t ch = 0; ch < 2u; ++ch) {
    const std::uint32_t mode = bits(vcd_lo, 2, 13u + 2u * ch);
    if (!mode) continue;
    const std::uint32_t format = bits(a, 3, 14u + 4u * ch), size = color_size(format);
    if (size == 0u)
      return false;
    add(WalkEntry::kColor, 2u + ch, mode, format, bits(a, 1, 13u + 4u * ch) != 0u ? 4u : 3u, 0, ch, size);
    walk.has_color[ch] = true;
  }

  // Texcoords 0-7 (VCD hi, two bits each). Per coordinate the VAT holds a count bit (S / ST), a 3-bit format and a
  // 5-bit frac: TEX0 in A at bits 21 / 22-24 / 25-29; TEX1-3 in B from bits 0, 9, 18; TEX4's count and format in B
  // bits 27 / 28-30 with its frac in C bits 0-4; TEX5-7 in C from bits 5, 14, 23.
  for (std::uint32_t t = 0; t < 8u; ++t) {
    const std::uint32_t mode = bits(vcd_hi, 2, 2u * t);
    if (!mode) continue;
    std::uint32_t cnt = 0, format = 0, frac = 0;
    if (t == 0u) {
      cnt = bits(a, 1, 21); format = bits(a, 3, 22); frac = bits(a, 5, 25);
    } else if (t == 4u) {
      cnt = bits(b, 1, 27); format = bits(b, 3, 28); frac = bits(c, 5, 0);
    } else {
      const std::uint32_t reg = t < 4u ? b : c;
      const std::uint32_t at = t < 4u ? 9u * (t - 1u) : 5u + 9u * (t - 5u);
      cnt = bits(reg, 1, at); format = bits(reg, 3, at + 1u); frac = bits(reg, 5, at + 4u);
    }
    const std::uint32_t count = cnt != 0u ? 2u : 1u, width = component_size(format);
    if (width == 0u)
      return false;
    add(WalkEntry::kTex, 4u + t, mode, format, count, frac, t, count * width);
    walk.uv_mask = static_cast<std::uint8_t>(walk.uv_mask | (1u << t));
  }

  walk.vertex_size = offset;
  return room && walk.entry_count > 0u;
}

// Big-endian unsigned value of `size` bytes (1-4) at p.
inline std::uint32_t read_be(const std::uint8_t* p, std::uint32_t size) {
  // Hot in vertex decode: fixed-size byte-swapped loads for the common sizes.
  if (size == 2u) { std::uint16_t h; std::memcpy(&h, p, 2); return __builtin_bswap16(h); }
  if (size == 4u) { std::uint32_t w; std::memcpy(&w, p, 4); return __builtin_bswap32(w); }
  if (size == 1u) return p[0];
  std::uint32_t acc = 0;
  for (const std::uint8_t *q = p, *stop = p + (size < 4u ? size : 4u); q != stop; ++q)
    acc = acc << 8 | *q;
  return acc;
}
// 1 / 2^frac for every 5-bit frac (exactly the values the division gave).
struct FracScales {
  float v[32];
  constexpr FracScales() : v{} {
    for (int i = 0; i < 32; ++i) v[i] = 1.f / static_cast<float>(1ull << i);
  }
};
constexpr FracScales kFracScale{};
static_assert(kFracScale.v[0] == 1.f && kFracScale.v[1] == 0.5f && kFracScale.v[31] * 2147483648.f == 1.f);

// The IEEE single at p, most significant byte first.
inline float read_be_float(const std::uint8_t* p) {
  const std::uint32_t u = read_be(p, 4u);
  float f;
  std::memcpy(&f, &u, 4);
  return f;
}

// One vertex component as a float: VAT component format `fmt` (u8, s8, u16, s16, f32) with `frac` fraction bits.
// u8, s8 (two's complement), u16 and s16 (most significant byte first) are scaled by 1 / 2^frac - except bytes while
// byte dequantisation (VAT A bit 30) is off, which are taken as whole numbers. f32 and the undefined codes 5-7 are read
// as IEEE singles and never scaled; any other format gives 0. The scale is the exact power-of-two reciprocal
// (kFracScale), so multiplying gives the value a division by 2^frac would; the per-format decoders use the same scales.
inline float component_value(std::uint32_t fmt, std::uint32_t frac, bool dequant_bytes, const std::uint8_t* src) {
  if (fmt >= 4u)
    return fmt < 8u ? read_be_float(src) : 0.f;
  // The integer formats widen exactly to int32 (and from there to float), so the product is the same as scaling the
  // narrow value directly.
  const std::int32_t whole = fmt == 0u   ? std::int32_t{src[0]}
                             : fmt == 1u ? std::int32_t{static_cast<std::int8_t>(src[0])}
                             : fmt == 2u ? static_cast<std::int32_t>(read_be(src, 2u))
                                         : std::int32_t{static_cast<std::int16_t>(read_be(src, 2u))};
  const bool scaled = fmt >= 2u || dequant_bytes;
  return static_cast<float>(whole) * kFracScale.v[scaled ? (frac & 31u) : 0u];
}

// An N-bit colour field (the low N bits of v, N = 4, 5 or 6) widened to 8 bits by repeating its top bits below it.
template <unsigned N>
inline std::uint8_t widen_field(std::uint32_t v) {
  const std::uint32_t f = v & ((1u << N) - 1u);
  return static_cast<std::uint8_t>((f << (8u - N)) | (f >> (2u * N - 8u)));
}

// One vertex colour as RGBA8, by colour format. RGB565: a big-endian word, 5/6/5 bits from the top, alpha 255.
// RGB888: three bytes. RGB888x: the same, the fourth byte ignored. RGBA4444: a big-endian word, nibbles R, G, B, A
// from the top. RGBA6666: 24 bits big-endian, 6 bits each of R, G, B, A from the top. RGBA8888: four bytes. An
// unknown format leaves opaque white.
inline void unpack_vertex_color(std::uint32_t format, const std::uint8_t* src, std::uint8_t rgba[4]) {
  std::memset(rgba, 0xFF, 4);
  switch (format) {
  case 1u: case 2u:
    std::memcpy(rgba, src, 3);
    return;
  case 5u:
    std::memcpy(rgba, src, 4);
    return;
  case 0u: {
    const std::uint32_t w = read_be(src, 2u);
    rgba[0] = widen_field<5>(w >> 11);
    rgba[1] = widen_field<6>(w >> 5);
    rgba[2] = widen_field<5>(w);
    return;
  }
  case 3u: {
    const std::uint32_t w = read_be(src, 2u);
    for (std::uint32_t k = 0; k < 4u; ++k) rgba[k] = widen_field<4>(w >> (12u - 4u * k));
    return;
  }
  case 4u: {
    const std::uint32_t w = read_be(src, 3u);
    for (std::uint32_t k = 0; k < 4u; ++k) rgba[k] = widen_field<6>(w >> (18u - 6u * k));
    return;
  }
  default:
    return;
  }
}

// ---- XF matrix memory as the draw recorded it ------------------------------------------------------------------
// Copies XF matrix row `row` (4 floats) to dst and says whether it is valid. Rows 0-29 hold the ten 3x4 position
// matrices (valid once the whole matrix was loaded: position_matrix_valid_mask), rows 30-62 the eleven 3x4 texture
// matrices (valid when all four words of the row were written: tex_matrix_word_mask); the recorded words are copied
// either way. Rows from 63 on read as zeros and are never valid.
bool fetch_xf_row(float* dst, const ar::ConsumedDraw& draw, std::uint32_t row) {
  if (row >= 63u) {
    std::memset(dst, 0, 16);
    return false;
  }
  const bool pos = row < 30u;
  const std::uint32_t local = pos ? row : row - 30u, mtx = local / 3u, word = (local % 3u) * 4u;
  std::memcpy(dst, pos ? &draw.position_matrices[mtx][word] : &draw.tex_matrices[mtx][word], 16);
  if (pos)
    return ((draw.position_matrix_valid_mask >> mtx) & 1u) != 0u;
  return ((static_cast<std::uint32_t>(draw.tex_matrix_word_mask[mtx]) >> word) & 0xFu) == 0xFu;
}

// A 3x4 identity: ones on the diagonal, zeros elsewhere.
void set_identity(float (*m)[4]) {
  std::memset(m, 0, 3 * sizeof m[0]);
  m[0][0] = m[1][1] = m[2][2] = 1.f;
}

// `n` consecutive XF matrix rows from `first` into dst, valid or not.
void copy_xf_rows(float (*dst)[4], const ar::ConsumedDraw& draw, std::uint32_t first, std::uint32_t n) {
  for (std::uint32_t k = 0; k < n; ++k)
    (void)fetch_xf_row(dst[k], draw, first + k);
}

}  // namespace
using ArrayView = DrawGeometry::Array;

// Writes decoded attributes in the fixed layout (kVertexFloats per vertex).
// The output must be zeroed: absent uvs/normals stay 0, colors default white.
struct FixedVertexSink {
  float* out;
  float* v = nullptr;
  void begin(std::uint32_t i) {
    v = out + static_cast<std::size_t>(i) * kVertexFloats;
    v[4] = v[5] = v[6] = v[7] = 1.f;
    v[8] = v[9] = v[10] = v[11] = 1.f;
  }
  void pos(std::uint32_t c, float f) { v[c] = f; }
  void color(std::uint32_t slot, const std::uint8_t c[4]) {
    float* d = v + (slot == 0u ? 4u : 8u);
    for (std::uint32_t k = 0; k < 4u; ++k)
      d[k] = static_cast<float>(c[k]) / 255.f;
  }
  void tex(std::uint32_t slot, float s, float t) {
    v[12u + 2u * slot] = s;
    v[13u + 2u * slot] = t;
  }
  void nbt(std::uint32_t fixed_offset, const float f[3]) {
    std::memcpy(v + fixed_offset / 4u, f, 12);
  }
  void end(std::uint32_t posmtx_row, const std::uint32_t texmtxidx[2]) {
    std::memcpy(v + 3, &posmtx_row, 4);
    std::memcpy(v + kVertexTexMtxIdxOffset / 4u, texmtxidx, 8);
  }
};

// Writes straight into a CompactVertexLayout. Attributes the layout omits are
// dropped, except N/B/T of the last vertex, kept for the cross-draw cache.
struct CompactVertexSink {
  const CompactVertexLayout& layout;
  std::uint8_t* out;
  std::uint8_t* v = nullptr;
  float last_nbt[9]{};
  void begin(std::uint32_t i) {
    v = out + static_cast<std::size_t>(i) * layout.stride;
    std::memset(v, 0, 12);
  }
  void pos(std::uint32_t c, float f) { std::memcpy(v + 4u * c, &f, 4); }
  void color(std::uint32_t slot, const std::uint8_t c[4]) {
    const std::int32_t at = slot == 0u ? layout.color0 : layout.color1;
    if (at >= 0)
      std::memcpy(v + at, c, 4);
  }
  void tex(std::uint32_t slot, float s, float t) {
    if (layout.uv[slot] >= 0) {
      std::memcpy(v + layout.uv[slot], &s, 4);
      std::memcpy(v + layout.uv[slot] + 4, &t, 4);
    }
  }
  void nbt(std::uint32_t fixed_offset, const float f[3]) {
    std::int32_t at = -1;
    float* keep = last_nbt;
    if (fixed_offset == kVertexNormalOffset) {
      at = layout.normal;
    } else if (fixed_offset == kVertexTangentOffset) {
      at = layout.tangent;
      keep = last_nbt + 3;
    } else {
      at = layout.binormal;
      keep = last_nbt + 6;
    }
    std::memcpy(keep, f, 12);
    if (at >= 0)
      std::memcpy(v + at, f, 12);
  }
  void end(std::uint32_t posmtx_row, const std::uint32_t texmtxidx[2]) {
    std::memcpy(v + 12, &posmtx_row, 4);
    if (layout.texmtxidx >= 0)
      std::memcpy(v + layout.texmtxidx, texmtxidx, 8);
  }
};

// The element bytes of one attribute entry of the vertex at payload + at: the direct element itself, or the array
// element its index selects. Moves `at` past what the payload holds for the entry. Null, with `why` set, when the
// payload or the array is too short or the array was never resolved.
inline const std::uint8_t* entry_element(const WalkEntry& en, const std::uint8_t* payload, std::size_t payload_size,
                                         std::size_t& at, const ArrayView (&arrays)[16], const char*& why) {
  const std::uint8_t* const here = payload + at;
  const std::uint32_t held = en.vcd_type == 1u ? en.element_size : (en.vcd_type == 2u ? 1u : 2u);
  at += held;
  if (at > payload_size) {
    why = "payload overrun";
    return nullptr;
  }
  if (en.vcd_type == 1u)
    return here;
  const ArrayView& arr = arrays[en.attr & 15u];
  if (arr.data == nullptr) {
    why = "indexed attr has no resolved array";
    return nullptr;
  }
  const std::uint64_t from = static_cast<std::uint64_t>(read_be(here, held)) * arr.stride;
  if (from + en.element_size > arr.available) {
    why = "indexed element outside resolved array";
    return nullptr;
  }
  return arr.data + from;
}

// Writes the vertex part `part` (0 normal, 1 tangent, 2 binormal) of a normal entry: three components, always
// dequantised with the format's fixed fraction (derive_walk).
template <typename Sink>
inline void put_normal_part(Sink& sink, const WalkEntry& en, const std::uint8_t* src, std::uint32_t part) {
  static constexpr std::uint32_t kAt[3] = {kVertexNormalOffset, kVertexTangentOffset, kVertexBinormalOffset};
  const std::uint32_t step = component_size(en.format);
  float xyz[3];
  for (std::uint32_t c = 0; c < 3u; ++c)
    xyz[c] = component_value(en.format, en.frac, true, src + c * step);
  sink.nbt(kAt[part], xyz);
}

// Decode `count` vertices through `sink`. Shared by build_draw_plan and append_draw_geometry so a merged primitive
// decodes to exactly the values it would have as its own draw, in either layout. Returns a skip reason, or null.
template <typename Sink>
const char* decode_vertices(const WalkLayout& walk, bool byte_dequant, const std::uint8_t* payload,
                            std::size_t payload_size, std::uint32_t count, std::uint32_t current_pn_matrix,
                            const ArrayView (&arrays)[16], Sink& sink) {
  const char* why = nullptr;
  for (std::uint32_t v = 0; v < count; ++v) {
    std::size_t at = std::size_t{walk.vertex_size} * v;
    sink.begin(v);
    // Without matrix index bytes a vertex uses the draw's current position matrix (its first XF row is slot * 3)
    // and texture matrix index 0 for every texgen (one byte per texgen: texgens 0-3 in word 0, 4-7 in word 1).
    std::uint32_t pos_row = current_pn_matrix * 3u;
    std::uint32_t tex_rows[2] = {0u, 0u};
    for (const WalkEntry& en : walk) {
      // Every entry starts with at least one payload byte (a matrix index, an array index or the direct element).
      if (at >= payload_size)
        return "payload overrun";
      if (en.kind == WalkEntry::kPosMtxIdx) {
        pos_row = payload[at++];
        continue;
      }
      if (en.kind == WalkEntry::kTexMtxIdx) {
        const std::uint32_t row = payload[at++];
        if (en.out_slot < kMaxTexGens) {  // texgen n: byte n % 4 of word n / 4
          const std::uint32_t lane = 8u * (en.out_slot % 4u);
          tex_rows[en.out_slot / 4u] = (tex_rows[en.out_slot / 4u] & ~(0xFFu << lane)) | (row << lane);
        }
        continue;
      }
      const std::uint8_t* const el = entry_element(en, payload, payload_size, at, arrays, why);
      if (el == nullptr)
        return why;
      const std::uint32_t step = component_size(en.format);
      if (en.kind == WalkEntry::kPos) {
        for (std::uint32_t c = 0; c < std::min<std::uint32_t>(en.count, 3u); ++c)
          sink.pos(c, component_value(en.format, en.frac, byte_dequant, el + c * step));
        if (en.count == 2u)
          sink.pos(2, 0.f);
      } else if (en.kind == WalkEntry::kColor) {
        std::uint8_t rgba[4];
        unpack_vertex_color(en.format, el, rgba);
        sink.color(en.out_slot, rgba);
      } else if (en.kind == WalkEntry::kTex) {
        if (en.out_slot >= kMaxTexGens)
          continue;
        const float s = component_value(en.format, en.frac, byte_dequant, el);
        const float t = en.count >= 2u ? component_value(en.format, en.frac, byte_dequant, el + step) : 0.f;
        sink.tex(en.out_slot, s, t);
      } else if (en.kind == WalkEntry::kNormal) {
        // A 9-component entry holds N, T, B in stream order; NBT3 has one entry per vector (out_slot = the part),
        // each with its own index.
        if (en.count == 9u) {
          for (std::uint32_t part = 0; part < 3u; ++part)
            put_normal_part(sink, en, el + 3u * part * step, part);
        } else if (en.out_slot < 3u) {
          put_normal_part(sink, en, el + 3u * en.out_slot * step, en.out_slot);
        }
      }
    }
    sink.end(pos_row, tex_rows);
  }
  return nullptr;
}


// ---- Z-freeze reference plane ---------------------------------------------------------------------------------

bool GxCoreState::capture_z_slope(const DrawPlan& plan,
                                  ZFreezePlane* dest) const {
  // A triangle needs three indices and three decoded vertices, and a viewport to project with.
  if (plan.indices.size() < 3u || plan.vertex_count < 3u || !plan.viewport_valid || dest == nullptr) return false;

  // The plan's last triangle: the most recent primitive's, before any flat-shading rotation. Each index must name
  // one of the plan's vertices.
  const std::size_t n = plan.indices.size();
  const std::uint32_t tri[3] = {plan.indices[n - 3u], plan.indices[n - 2u], plan.indices[n - 1u]};
  if (tri[0] >= plan.vertex_count || tri[1] >= plan.vertex_count || tri[2] >= plan.vertex_count) return false;
  const float* verts[3]{};
  // pos/posmtx sit at offsets 0/12 in both vertex layouts.
  const std::size_t stride = plan.vertex_stride / 4u;
  for (int k = 0; k < 3; ++k) {
    const std::size_t at = static_cast<std::size_t>(tri[k]) * stride;
    if (at + 4u > plan.vertices.size()) return false;  // (a plan whose vertices fall short of vertex_count: never)
    verts[k] = plan.vertices.data() + at;
  }
  return capture_z_slope_from(plan, verts, dest);
}

bool GxCoreState::capture_z_slope_from(const DrawPlan& plan,
                                       const float* const verts[3],
                                       ZFreezePlane* dest) const {
  if (!plan.viewport_valid || dest == nullptr)
    return false;
  // Each vertex to screen space in EFB pixels through the plan's own matrices (the vertex's PNMTXIDX row when the
  // format has one, else the current position matrix); the plane then comes from the three screen points. The
  // offset is where NDC (0, 0) lands in the EFB: the XF viewport origin (xOrig, yOrig, both carrying the SDK's +342)
  // less twice the scissor offset fields (BP 0x59 as this state holds it: x bits 0-8, y bits 10-18). An offset never
  // written counts as 342 / 2 in both fields, the SDK default, so the bias cancels.
  const std::uint32_t scissor_offset =
      bp_valid_[0x59] ? bp_regs_[0x59] : (171u | (171u << 10));
  const float view_off_x = plan.viewport[3] - static_cast<float>(bits(scissor_offset, 9, 0) << 1);
  const float view_off_y = plan.viewport[4] - static_cast<float>(bits(scissor_offset, 9, 10) << 1);
  // Each corner through its own position matrix (the row index rides as u32 bits in float 3 of either layout) or
  // through the current one when the format has no matrix index.
  const bool current_matrix = !plan.pipeline.shader.has_pos_mtx_idx;
  float screen[9]{};
  for (int corner = 0; corner < 3; ++corner) {
    std::uint32_t row = 0;
    std::memcpy(&row, verts[corner] + 3, sizeof row);
    transform_to_screen(verts[corner], plan.constants, current_matrix, row, plan.viewport, view_off_x, view_off_y,
                        &screen[corner * 3]);
  }
  float slope[3] = {0.f, 0.f, 0.f};  // dz/dx, dz/dy, z at the origin
  if (!calculate_z_slope(screen, &slope[0], &slope[1], &slope[2])) return false;
  dest->dfdx = slope[0];
  dest->dfdy = slope[1];
  dest->f0 = slope[2];
  dest->valid = true;
  return true;
}

bool GxCoreState::append_draw_geometry(DrawPlan& plan, const DrawGeometry& geometry, GapCounters& counters,
                                       DrawCarry carry) const {
  CarriedNbt* const cached = carry.attrs;
  ZFreezePlane* const zslope = carry.zslope;
  const std::uint32_t prim_op = geometry.primitive & 0xF8u;
  if (!plan.ok || !geometry.vertex_count || geometry.vtx_fmt >= 8u ||
      prim_op == 0xA8u || prim_op == 0xB0u || prim_op == 0xB8u ||
      plan.vertex_count + geometry.vertex_count > 65535u ||
      plan.vertices.size() * 4u !=
          static_cast<std::size_t>(plan.vertex_count) * plan.vertex_stride)
    return false;
  // Consecutive appends share one VCD/VAT; derive the walk once per change.
  WalkMemo& memo = append_walk_memo_;
  const std::uint32_t key[5] = {vcd_lo_, vcd_hi_, vat_[geometry.vtx_fmt][0],
                                vat_[geometry.vtx_fmt][1],
                                vat_[geometry.vtx_fmt][2]};
  if (!memo.valid || std::memcmp(memo.key, key, sizeof key) != 0) {
    std::memcpy(memo.key, key, sizeof key);
    memo.ok = derive_walk(memo.walk, vcd_lo_, vcd_hi_, vat_[geometry.vtx_fmt]);
    memo.valid = true;
  }
  const WalkLayout& walk = memo.walk;
  if (!memo.ok ||
      static_cast<std::uint64_t>(walk.vertex_size) * geometry.vertex_count !=
          geometry.payload_size)
    return false;
  const std::uint32_t first = plan.vertex_count;
  const std::size_t first_index = plan.indices.size();
  if (append_topology_indices(static_cast<ar::GxPrimitive>(prim_op),
                              static_cast<std::uint16_t>(first),
                              static_cast<std::uint16_t>(geometry.vertex_count),
                              &plan.indices) == 0u) {
    plan.indices.resize(first_index);
    return false;
  }
  const bool byte_dequant = bits(vat_[geometry.vtx_fmt][0], 1, 30) != 0u;
  const std::size_t base = plan.vertices.size();
  float last_nbt[9]{};
  const char* failed = nullptr;
  if (plan.compact_vertices) {
    const CompactVertexLayout layout =
        compact_vertex_layout(plan.pipeline.shader);
    plan.vertices.resize(base + static_cast<std::size_t>(geometry.vertex_count) *
                                    (layout.stride / 4u), 0.f);
    CompactVertexSink sink{layout,
                           reinterpret_cast<std::uint8_t*>(plan.vertices.data() + base)};
    failed = decode_vertices(walk, byte_dequant, geometry.payload,
                             geometry.payload_size, geometry.vertex_count,
                             geometry.current_pn_matrix, geometry.arrays, sink);
    std::memcpy(last_nbt, sink.last_nbt, sizeof last_nbt);
  } else {
    plan.vertices.resize(base + static_cast<std::size_t>(geometry.vertex_count) *
                                    kVertexFloats,
                         0.f);
    FixedVertexSink sink{plan.vertices.data() + base};
    failed = decode_vertices(walk, byte_dequant, geometry.payload,
                             geometry.payload_size, geometry.vertex_count,
                             geometry.current_pn_matrix, geometry.arrays, sink);
    const float* last = plan.vertices.data() + base + static_cast<std::size_t>(geometry.vertex_count - 1u) * kVertexFloats;
    std::memcpy(last_nbt, last + kVertexNormalOffset / 4u, 12);
    std::memcpy(last_nbt + 3, last + kVertexTangentOffset / 4u, 12);
    std::memcpy(last_nbt + 6, last + kVertexBinormalOffset / 4u, 12);
  }
  if (failed) {
    plan.indices.resize(first_index);
    plan.vertices.resize(base);
    return false;
  }
  plan.vertex_count += geometry.vertex_count;

  // Same cross-draw side effects build_draw_plan has for this draw. The
  // uniform's cached N/B/T stays the batch's: the shader reads it only for an
  // attribute the shared vertex format lacks, which no draw here can update.
  if (cached != nullptr && walk.has_normal) {
    std::memcpy(cached->normal, last_nbt, sizeof cached->normal);
    if (walk.has_nbt) {
      std::memcpy(cached->tangent, last_nbt + 3, sizeof cached->tangent);
      std::memcpy(cached->binormal, last_nbt + 6, sizeof cached->binormal);
    }
  }
  // Frozen draws read the slope and never update it; the batch already
  // carries that slope. Only a non-frozen stream advances it.
  const std::uint32_t gen_mode = bp_regs_[0x00];
  if (zfreeze_seen_ && bits(gen_mode, 1, 19) == 0u && zslope != nullptr) {
    // Slope is taken from this draw's own last triangle, before rotation.
    (void)capture_z_slope(plan, zslope);
  }
  if (plan.pipeline.shader.flat_shading != 0u) {
    for (std::size_t t = first_index; t + 2 < plan.indices.size(); t += 3) {
      // GX shades a flat triangle with its last vertex, WebGPU with its first: (a, b, c) -> (c, a, b).
      const std::uint16_t i0 = plan.indices[t];
      plan.indices[t] = plan.indices[t + 2];
      plan.indices[t + 2] = plan.indices[t + 1];
      plan.indices[t + 1] = i0;
    }
  }
  ++counters.draws_planned;
  return true;
}

bool GxCoreState::defer_draw_geometry(DrawPlan& plan, const DrawGeometry& geometry, DeferredVertices& deferred,
                                      GapCounters& counters, DrawCarry carry) const {
  CarriedNbt* const cached = carry.attrs;
  ZFreezePlane* const zslope = carry.zslope;
  const std::uint32_t prim_op = geometry.primitive & 0xF8u;
  if (!plan.ok || !geometry.vertex_count || geometry.vtx_fmt >= 8u ||
      prim_op == 0xA8u || prim_op == 0xB0u || prim_op == 0xB8u ||
      plan.vertex_count + geometry.vertex_count > 65535u)
    return false;
  // Consecutive draws share one VCD/VAT; derive the walk once per change.
  WalkMemo& memo = defer_walk_memo_;
  const std::uint32_t key[5] = {vcd_lo_, vcd_hi_, vat_[geometry.vtx_fmt][0],
                                vat_[geometry.vtx_fmt][1],
                                vat_[geometry.vtx_fmt][2]};
  if (!memo.valid || std::memcmp(memo.key, key, sizeof key) != 0) {
    std::memcpy(memo.key, key, sizeof key);
    memo.ok = derive_walk(memo.walk, vcd_lo_, vcd_hi_, vat_[geometry.vtx_fmt]);
    memo.valid = true;
  }
  const WalkLayout& walk = memo.walk;
  if (!memo.ok ||
      static_cast<std::uint64_t>(walk.vertex_size) * geometry.vertex_count !=
          geometry.payload_size)
    return false;
  const bool byte_dequant = bits(vat_[geometry.vtx_fmt][0], 1, 30) != 0u;
  const std::uint32_t first = plan.vertex_count;
  const std::uint32_t gen_mode = bp_regs_[0x00];
  // Lazy topology: unless this draw's z-slope needs its last triangle now, its indices are generated on the
  // submission thread (materialize_deferred_indices). SAGAS_LAZY_INDICES=0 builds them here as before.
  static const bool lazy_ok = [] { const char* e = NIMBUS_DEVENV("SAGAS_LAZY_INDICES"); return !(e && e[0] == '0'); }();
  const bool zslope_now = zfreeze_seen_ && bits(gen_mode, 1, 19) == 0u && zslope != nullptr;
  const bool lazy = lazy_ok && !zslope_now;
  // The draw's index count without writing them (no output vector).
  const std::uint32_t index_count = ar::build_topology_indices(static_cast<ar::GxPrimitive>(prim_op), 0u,
                                                               static_cast<std::uint16_t>(geometry.vertex_count),
                                                               nullptr);
  if (index_count == 0u)
    return false;
  if (!lazy)
    materialize_deferred_indices(plan, deferred);  // keep draw order: earlier lazy draws first
  const std::size_t first_index = plan.indices.size();
  if (!lazy && append_topology_indices(static_cast<ar::GxPrimitive>(prim_op),
                                       static_cast<std::uint16_t>(first),
                                       static_cast<std::uint16_t>(geometry.vertex_count),
                                       &plan.indices) == 0u) {
    plan.indices.resize(first_index);
    return false;
  }
  // The cross-draw caches advance in stream order, so the few vertices they
  // read (last vertex N/B/T, last triangle position) are decoded here; the
  // bulk decode happens later on the submission thread.
  auto decode_one = [&](std::uint32_t local, float out[kVertexFloats]) {
    std::memset(out, 0, sizeof(float) * kVertexFloats);
    FixedVertexSink sink{out};
    return decode_vertices(walk, byte_dequant,
                           geometry.payload + static_cast<std::size_t>(local) *
                                                  walk.vertex_size,
                           walk.vertex_size, 1u, geometry.current_pn_matrix,
                           geometry.arrays, sink) == nullptr;
  };
  float vertex[3][kVertexFloats];
  bool ok = true;
  if (cached != nullptr && (walk.has_normal || walk.has_nbt)) {
    // Only the last vertex's N/B/T feed the cache: decode through a sink that
    // keeps just those (the other attributes' math is dead and compiles away).
    struct NbtSink {
      float n[3]{}, t[3]{}, b[3]{};
      void begin(std::uint32_t) {}
      void pos(std::uint32_t, float) {}
      void color(std::uint32_t, const std::uint8_t*) {}
      void tex(std::uint32_t, float, float) {}
      void nbt(std::uint32_t off, const float f[3]) {
        std::memcpy(off == kVertexNormalOffset ? n : off == kVertexTangentOffset ? t : b, f, 12);
      }
      void end(std::uint32_t, const std::uint32_t*) {}
    } nbt;
    const std::uint32_t last = geometry.vertex_count - 1u;
    ok = decode_vertices(walk, byte_dequant,
                         geometry.payload + static_cast<std::size_t>(last) * walk.vertex_size,
                         walk.vertex_size, 1u, geometry.current_pn_matrix, geometry.arrays, nbt) == nullptr;
    if (ok && walk.has_normal)
      std::memcpy(cached->normal, nbt.n, 12);
    if (ok && walk.has_nbt) {
      std::memcpy(cached->tangent, nbt.t, 12);
      std::memcpy(cached->binormal, nbt.b, 12);
    }
  }
  if (ok && !lazy && zslope_now && plan.indices.size() >= first_index + 3u) {
    const float* verts[3];
    for (int k = 0; k < 3 && ok; ++k) {
      const std::uint32_t local =
          plan.indices[plan.indices.size() - 3u + k] - first;
      ok = local < geometry.vertex_count && decode_one(local, vertex[k]);
      verts[k] = vertex[k];
    }
    if (ok)
      (void)capture_z_slope_from(plan, verts, zslope);
  }
  if (!ok) {
    if (!lazy)
      plan.indices.resize(first_index);
    return false;
  }
  if (!lazy && plan.pipeline.shader.flat_shading != 0u) {
    for (std::size_t t = first_index; t + 2 < plan.indices.size(); t += 3) {
      const std::uint16_t i0 = plan.indices[t];
      plan.indices[t] = plan.indices[t + 2];
      plan.indices[t + 2] = plan.indices[t + 1];
      plan.indices[t + 1] = i0;
    }
  }
  if (lazy)
    deferred.index_pending += index_count;
  const std::size_t payload_offset = deferred.payload.size();
  // Same bindings as the previous draw: the producer's stamp says so (no change since), else compare them.
  const bool same_arrays =
      !deferred.array_sets.empty() &&
      ((geometry.arrays_stamp != 0u && geometry.arrays_stamp == deferred.arrays_stamp) ||
       std::memcmp(deferred.array_sets.back().a, geometry.arrays, sizeof geometry.arrays) == 0);
  if (!same_arrays) {
    deferred.array_sets.emplace_back();
    std::memcpy(deferred.array_sets.back().a, geometry.arrays,
                sizeof geometry.arrays);
  }
  deferred.arrays_stamp = geometry.arrays_stamp;
  // C3: a display list's draw (its bytes in guest RAM, payload_phys) keeps them there: the decode reads them before the
  // sync's ack, as it reads the array bindings. Every other draw's bytes are copied (counted in g_stream_copies).
  const bool stream_ref = geometry.payload_phys != kMirrorNone && list_stream_ref_on();
  constexpr auto relaxed = std::memory_order_relaxed;
  if (!stream_ref) deferred.payload.insert(deferred.payload.end(), geometry.payload, geometry.payload + geometry.payload_size);
  auto& copied_draws = stream_ref ? g_stream_copies.ref_draws : geometry.payload_phys != kMirrorNone ? g_stream_copies.keep_draws : g_stream_copies.gx_draws;
  auto& copied_bytes = stream_ref ? g_stream_copies.ref_bytes : geometry.payload_phys != kMirrorNone ? g_stream_copies.keep_bytes : g_stream_copies.gx_bytes;
  copied_draws.store(copied_draws.load(relaxed) + 1, relaxed);  // diagnostic counters with one writer: no locked add per draw
  copied_bytes.store(copied_bytes.load(relaxed) + geometry.payload_size, relaxed);
  // Built in place: filling a stack copy field by field and then copying it in with wide loads stalled on
  // store forwarding (19% of this function).
  DeferredVertices::Draw& draw = deferred.draws.emplace_back();
  draw.primitive = static_cast<std::uint8_t>(prim_op);
  draw.index_lazy = lazy ? 1u : 0u;
  draw.flat = plan.pipeline.shader.flat_shading != 0u ? 1u : 0u;
  draw.index_first = static_cast<std::uint16_t>(first);
  draw.vcd_lo = vcd_lo_;
  draw.vcd_hi = vcd_hi_;
  std::memcpy(draw.vat, vat_[geometry.vtx_fmt], sizeof draw.vat);
  draw.vertex_count = geometry.vertex_count;
  draw.current_pn_matrix = geometry.current_pn_matrix;
  draw.slot = static_cast<std::uint8_t>(geometry.palette_slot);
  draw.range_key = geometry.range_key;
  draw.stream_phys = geometry.payload_phys;
  draw.payload_offset = payload_offset;
  draw.payload_size = geometry.payload_size;
  draw.payload_ext = stream_ref ? geometry.payload : nullptr;
  draw.arrays_index =
      static_cast<std::uint32_t>(deferred.array_sets.size() - 1u);
  if (!lazy && deferred.index_pending == 0u)
    deferred.index_cursor = deferred.draws.size();
  deferred.vertex_count += geometry.vertex_count;
  plan.vertex_count += geometry.vertex_count;
  ++counters.draws_planned;
  return true;
}

namespace {
// Calls fn with the component format as a compile-time constant (formats 4-7 all read as f32).
template <class Fn> inline void with_component_format(std::uint32_t f, Fn&& fn) {
  if (f == 0u) fn(std::integral_constant<std::uint32_t, 0u>{});
  else if (f == 1u) fn(std::integral_constant<std::uint32_t, 1u>{});
  else if (f == 2u) fn(std::integral_constant<std::uint32_t, 2u>{});
  else if (f == 3u) fn(std::integral_constant<std::uint32_t, 3u>{});
  else fn(std::integral_constant<std::uint32_t, 4u>{});
}

// For every vertex: components [first, first + N) of its element (`el[v]`) as floats at byte `at` of its output
// vertex, then zeros up to W bytes.
template <std::uint32_t N, std::uint32_t W>
inline void spread_components(const std::uint8_t* const* el, std::uint32_t count, const WalkEntry& en, bool dequant,
                              std::uint32_t first, std::uint8_t* out, std::size_t out_stride, std::size_t at) {
  static_assert(N * 4u <= W && W <= 12u);
  const std::uint32_t step = component_size(en.format), frac = en.frac;
  with_component_format(en.format, [&](auto F) {
    for (std::uint32_t v = 0; v < count; ++v) {
      float f[W / 4u] = {};
      for (std::uint32_t c = 0; c < N; ++c)
        f[c] = component_value(F.value, frac, dequant, el[v] + (first + c) * step);
      std::memcpy(out + v * out_stride + at, f, W);
    }
  });
}

// Attribute-major decode into the compact layout. The walk (formats, offsets, index sizes, output slots, N/T/B part
// order) is fixed per vertex format, so each attribute is decoded for all of a draw's vertices in one tight loop with
// its component format resolved at compile time. Produces exactly the bytes of decode_vertices<CompactVertexSink>
// (same component math). False when anything is unusual (an index out of range, a short payload...): the caller then
// runs the generic decoder, which also reports the error.
bool decode_compact_fast(const WalkLayout& walk, bool byte_dequant, const std::uint8_t* payload,
                         std::size_t payload_size, std::uint32_t count, std::uint32_t current_pn_matrix,
                         const ArrayView (&arrays)[16], const CompactVertexLayout& L, std::uint8_t* out,
                         DecodeScratch& scratch) {
  if (count == 0u)
    return true;
  const std::size_t in_stride = walk.vertex_size, out_stride = L.stride;
  if (in_stride * count > payload_size)
    return false;
  // What begin()/end() of the compact sink write: position 0, the current position matrix row, TEXMTXIDX 0.
  const std::uint32_t pos_row = current_pn_matrix * 3u;
  for (std::uint32_t v = 0; v < count; ++v) {
    std::uint8_t* const o = out + v * out_stride;
    std::memset(o, 0, 12);
    std::memcpy(o + 12, &pos_row, 4);
    if (L.texmtxidx >= 0)
      std::memset(o + L.texmtxidx, 0, 8);
  }
  scratch.elems.resize(count);
  const std::uint8_t** const el = scratch.elems.data();  // this entry's element, per vertex
  std::size_t field = 0;                                  // this entry's offset inside one vertex's payload
  for (const WalkEntry& en : walk) {
    const std::uint8_t* const col = payload + field;
    if (en.kind == WalkEntry::kPosMtxIdx || en.kind == WalkEntry::kTexMtxIdx) {
      // One byte per vertex: the whole position matrix row word, or byte n % 4 of texture matrix word n / 4.
      ++field;
      const bool is_pos = en.kind == WalkEntry::kPosMtxIdx;
      if (!is_pos && (en.out_slot >= kMaxTexGens || L.texmtxidx < 0))
        continue;
      const std::size_t word = is_pos ? 12u : static_cast<std::size_t>(L.texmtxidx) + 4u * (en.out_slot / 4u);
      const std::uint32_t lane = is_pos ? 0u : 8u * (en.out_slot % 4u), keep = is_pos ? 0u : ~(0xFFu << lane);
      for (std::uint32_t v = 0; v < count; ++v) {
        std::uint8_t* const dst = out + v * out_stride + word;
        std::uint32_t w;
        std::memcpy(&w, dst, 4);
        w = (w & keep) | (static_cast<std::uint32_t>(col[v * in_stride]) << lane);
        std::memcpy(dst, &w, 4);
      }
      continue;
    }
    if (en.vcd_type == 1u) {
      for (std::uint32_t v = 0; v < count; ++v)
        el[v] = col + v * in_stride;
      field += en.element_size;
    } else {
      const std::uint32_t width = en.vcd_type == 2u ? 1u : 2u;
      const ArrayView& arr = arrays[en.attr & 15u];
      if (arr.data == nullptr)
        return false;
      for (std::uint32_t v = 0; v < count; ++v) {
        const std::uint64_t from = static_cast<std::uint64_t>(read_be(col + v * in_stride, width)) * arr.stride;
        if (from + en.element_size > arr.available)
          return false;
        el[v] = arr.data + from;
      }
      field += width;
    }
    // Every vertex's element is known now: decode this attribute for all of them.
    if (en.kind == WalkEntry::kPos) {
      if (en.count >= 3u)
        spread_components<3, 12>(el, count, en, byte_dequant, 0u, out, out_stride, 0u);
      else if (en.count == 2u)
        spread_components<2, 12>(el, count, en, byte_dequant, 0u, out, out_stride, 0u);  // XY: z = 0
      else
        spread_components<1, 4>(el, count, en, byte_dequant, 0u, out, out_stride, 0u);
    } else if (en.kind == WalkEntry::kColor) {
      const std::int32_t at = en.out_slot == 0u ? L.color0 : L.color1;
      if (at >= 0)
        for (std::uint32_t v = 0; v < count; ++v)
          unpack_vertex_color(en.format, el[v], out + v * out_stride + at);
    } else if (en.kind == WalkEntry::kTex) {
      if (en.out_slot >= kMaxTexGens || L.uv[en.out_slot] < 0)
        continue;
      const std::size_t at = static_cast<std::size_t>(L.uv[en.out_slot]);
      if (en.count >= 2u)
        spread_components<2, 8>(el, count, en, byte_dequant, 0u, out, out_stride, at);
      else
        spread_components<1, 8>(el, count, en, byte_dequant, 0u, out, out_stride, at);
    } else if (en.kind == WalkEntry::kNormal) {
      // N, T, B in stream order (see decode_vertices), always dequantised: all three behind one index (9
      // components), or this NBT3 entry's vector / the plain normal (out_slot).
      const std::int32_t dst[3] = {L.normal, L.tangent, L.binormal};
      const std::uint32_t lo = en.count == 9u ? 0u : en.out_slot, hi = en.count == 9u ? 3u : en.out_slot + 1u;
      for (std::uint32_t part = lo; part < hi && part < 3u; ++part)
        if (dst[part] >= 0)
          spread_components<3, 12>(el, count, en, true, 3u * part, out, out_stride, static_cast<std::size_t>(dst[part]));
    }
  }
  return true;
}

// Per-format vertex decoders. A few vertex formats carry ~all of Sagas' deferred vertices (SAGAS_VTX_FMT_HIST=1 lists
// them; ~14 vertices per draw), so for those the walk is fixed at compile time and a draw is decoded vertex by vertex:
// no per-entry setup loop, no element-pointer pass, no per-vertex format switch. The component math is
// decode_compact_fast's (same scales, same conversions), so the bytes are the same. A draw that does not fit (payload
// short, an array missing, an index past its array) goes to decode_compact_fast, which handles or reports it as
// before. SAGAS_DECODE_SPEC=0 turns them off.
struct SpecEntry {
  std::uint8_t kind = 0, vcd_type = 0, format = 0, count = 0;
};
struct SpecRt {
  const std::uint8_t* data = nullptr;
  std::uint32_t stride = 0, off = 0;
  std::int32_t at = -1;
  float scale = 1.f;
};
template <std::uint32_t F>
inline __attribute__((always_inline)) float spec_component(const std::uint8_t* p, float scale) {
  if constexpr (F >= 4u) {
    return read_be_float(p);
  } else {
    std::int32_t whole;  // exact in int32 and in float
    if constexpr (F == 0u) whole = p[0];
    else if constexpr (F == 1u) whole = static_cast<std::int8_t>(p[0]);
    else if constexpr (F == 2u) whole = static_cast<std::int32_t>(read_be(p, 2));
    else whole = static_cast<std::int16_t>(read_be(p, 2));
    return static_cast<float>(whole) * scale;
  }
}
template <SpecEntry E>
inline __attribute__((always_inline)) void spec_put(const SpecRt& r, const std::uint8_t* pv, std::uint8_t* o) {
  if constexpr (E.kind == WalkEntry::kPosMtxIdx) {
    const std::uint32_t row = pv[r.off];
    std::memcpy(o + 12, &row, 4);
  } else {
    const std::uint8_t* el;
    if constexpr (E.vcd_type == 1u) el = pv + r.off;
    else if constexpr (E.vcd_type == 2u) el = r.data + static_cast<std::uint64_t>(pv[r.off]) * r.stride;
    else el = r.data + static_cast<std::uint64_t>(read_be(pv + r.off, 2)) * r.stride;
    constexpr std::uint32_t scalar = E.format <= 1u ? 1u : E.format <= 3u ? 2u : 4u;
    if constexpr (E.kind == WalkEntry::kPos) {
      constexpr std::uint32_t n = E.count < 3u ? E.count : 3u;
      for (std::uint32_t c = 0; c < n; ++c) {
        const float f = spec_component<E.format>(el + c * scalar, r.scale);
        std::memcpy(o + 4u * c, &f, 4);
      }
      if constexpr (E.count == 2u) { const float z = 0.f; std::memcpy(o + 8, &z, 4); }
    } else if constexpr (E.kind == WalkEntry::kColor) {
      if (r.at >= 0)
        unpack_vertex_color(E.format, el, o + r.at);
    } else if constexpr (E.kind == WalkEntry::kTex) {
      if (r.at >= 0) {
        const float st[2] = {spec_component<E.format>(el, r.scale),
                             E.count == 2u ? spec_component<E.format>(el + scalar, r.scale) : 0.f};
        std::memcpy(o + r.at, st, 8);
      }
    } else if constexpr (E.kind == WalkEntry::kNormal) {
      static_assert(E.count == 3u, "one 3-component normal entry");
      if (r.at >= 0) {
        float f[3];
        for (std::uint32_t c = 0; c < 3u; ++c) f[c] = spec_component<E.format>(el + c * scalar, r.scale);
        std::memcpy(o + r.at, f, 12);
      }
    }
  }
}
template <SpecEntry... S>
bool decode_compact_spec(const WalkLayout& walk, bool byte_dequant, const std::uint8_t* payload,
                         std::size_t payload_size, std::uint32_t count, std::uint32_t current_pn_matrix,
                         const ArrayView (&arrays)[16], const CompactVertexLayout& L, std::uint8_t* out,
                         DecodeScratch& scratch) {
  constexpr std::size_t N = sizeof...(S);
  constexpr SpecEntry spec[N] = {S...};
  const std::size_t vs = walk.vertex_size, os = L.stride;
  const auto fallback = [&] {  // from zeroed vertices, as the callers' zero-fill gave it (it may write only part)
    std::memset(out, 0, static_cast<std::size_t>(count) * os);
    return decode_compact_fast(walk, byte_dequant, payload, payload_size, count, current_pn_matrix, arrays, L, out,
                               scratch);
  };
  if (vs * count > payload_size || count == 0u)
    return fallback();
  SpecRt rt[N];
  std::uint32_t off = 0;
  for (std::size_t e = 0; e < N; ++e) {
    const WalkEntry& en = walk.entries[e];
    SpecRt& r = rt[e];
    r.off = off;
    if (spec[e].kind == WalkEntry::kPosMtxIdx) {
      off += 1;
      continue;
    }
    if (spec[e].vcd_type == 1u) {
      off += en.element_size;
    } else {
      const ArrayView& a = arrays[en.attr & 15u];
      if (a.data == nullptr)
        return fallback();
      // every index in range (decode_compact_fast's per-vertex check; the offset grows with the index)
      std::uint32_t top = 0;
      for (std::uint32_t v = 0; v < count; ++v) {
        const std::uint32_t index = read_be(payload + v * vs + off, spec[e].vcd_type == 2u ? 1u : 2u);
        top = index > top ? index : top;
      }
      if (static_cast<std::uint64_t>(top) * a.stride + en.element_size > a.available)
        return fallback();
      r.data = a.data;
      r.stride = a.stride;
      off += spec[e].vcd_type == 2u ? 1u : 2u;
    }
    const bool is_byte = spec[e].format <= 1u, is_float = spec[e].format >= 4u;
    const bool dequant = spec[e].kind == WalkEntry::kNormal ? true : byte_dequant;  // normals: always dequantized
    const std::uint32_t frac = is_float ? 0u : ((is_byte && !dequant) ? 0u : en.frac);
    r.scale = kFracScale.v[frac & 31u];
    r.at = spec[e].kind == WalkEntry::kColor ? (en.out_slot == 0u ? L.color0 : L.color1)
         : spec[e].kind == WalkEntry::kTex ? (en.out_slot < kMaxTexGens ? L.uv[en.out_slot] : -1)
         : spec[e].kind == WalkEntry::kNormal ? L.normal : 0;
  }
  // Layout slots no entry writes (a later draw of the batch without an attribute the first draw had) stay zero: they
  // are cleared here, so the decoder writes every byte of each vertex and needs no zero-filled output.
  std::int32_t gap_at[12];
  std::uint32_t gap_len[12], gaps = 0;
  {
    const std::int32_t slots[12] = {L.color0, L.color1, L.uv[0], L.uv[1], L.uv[2], L.uv[3],
                                    L.uv[4],  L.uv[5],  L.uv[6], L.uv[7], L.normal, -1};
    const std::uint32_t lens[12] = {4, 4, 8, 8, 8, 8, 8, 8, 8, 8, 12, 0};
    for (std::uint32_t k = 0; k < 11; ++k) {
      if (slots[k] < 0)
        continue;
      bool written = false;
      for (std::size_t e = 0; e < N; ++e)
        written = written || (spec[e].kind != WalkEntry::kPosMtxIdx && rt[e].at == slots[k]);
      if (!written) { gap_at[gaps] = slots[k]; gap_len[gaps] = lens[k]; ++gaps; }
    }
    if (L.binormal >= 0) { gap_at[gaps] = L.binormal; gap_len[gaps] = 12; ++gaps; }
    if (L.tangent >= 0 && gaps < 12) { gap_at[gaps] = L.tangent; gap_len[gaps] = 12; ++gaps; }
  }
  constexpr bool has_pos3 = ((S.kind == WalkEntry::kPos && S.count == 3u) || ...);
  constexpr bool has_pnmtx = ((S.kind == WalkEntry::kPosMtxIdx) || ...);
  const std::uint32_t default_row = current_pn_matrix * 3u;
  const std::int32_t texmtx = L.texmtxidx;
  for (std::uint32_t v = 0; v < count; ++v) {
    std::uint8_t* o = out + v * os;
    const std::uint8_t* pv = payload + v * vs;
    // the defaults decode_compact_fast writes first (position 0, posmtx row, TEXMTXIDX 0), where no entry overwrites
    if constexpr (!has_pos3) std::memset(o, 0, 12);
    if constexpr (!has_pnmtx) std::memcpy(o + 12, &default_row, 4);
    if (texmtx >= 0) std::memset(o + texmtx, 0, 8);
    for (std::uint32_t g = 0; g < gaps; ++g) std::memset(o + gap_at[g], 0, gap_len[g]);
    std::size_t e = 0;
    (spec_put<S>(rt[e++], pv, o), ...);
  }
  return true;
}

using CompactDecodeFn = bool (*)(const WalkLayout&, bool, const std::uint8_t*, std::size_t, std::uint32_t,
                                 std::uint32_t, const ArrayView (&)[16], const CompactVertexLayout&, std::uint8_t*,
                                 DecodeScratch&);
constexpr std::uint8_t kP = WalkEntry::kPos, kN = WalkEntry::kNormal, kC = WalkEntry::kColor, kT = WalkEntry::kTex,
                       kM = WalkEntry::kPosMtxIdx;
struct CompactSpec {
  std::uint32_t n;
  SpecEntry e[6];
  CompactDecodeFn fn;
};
// (kind, source 1 direct / 2 idx8 / 3 idx16, format, count); colours match on format only (their count is unused)
#define SPEC_E(k, t, f, c) SpecEntry{k, t, f, c}
const CompactSpec kCompactSpecs[] = {
    {3, {SPEC_E(kP, 2, 4, 3), SPEC_E(kC, 2, 0, 0), SPEC_E(kT, 2, 4, 2)},
     &decode_compact_spec<SPEC_E(kP, 2, 4, 3), SPEC_E(kC, 2, 0, 0), SPEC_E(kT, 2, 4, 2)>},
    {3, {SPEC_E(kP, 2, 4, 3), SPEC_E(kC, 3, 0, 0), SPEC_E(kT, 2, 4, 2)},
     &decode_compact_spec<SPEC_E(kP, 2, 4, 3), SPEC_E(kC, 3, 0, 0), SPEC_E(kT, 2, 4, 2)>},
    {4, {SPEC_E(kM, 0, 0, 0), SPEC_E(kP, 3, 4, 3), SPEC_E(kN, 3, 1, 3), SPEC_E(kT, 3, 4, 2)},
     &decode_compact_spec<SPEC_E(kM, 0, 0, 0), SPEC_E(kP, 3, 4, 3), SPEC_E(kN, 3, 1, 3), SPEC_E(kT, 3, 4, 2)>},
    {3, {SPEC_E(kP, 2, 4, 3), SPEC_E(kC, 2, 5, 0), SPEC_E(kT, 2, 4, 2)},
     &decode_compact_spec<SPEC_E(kP, 2, 4, 3), SPEC_E(kC, 2, 5, 0), SPEC_E(kT, 2, 4, 2)>},
    {3, {SPEC_E(kP, 2, 4, 3), SPEC_E(kC, 3, 5, 0), SPEC_E(kT, 2, 4, 2)},
     &decode_compact_spec<SPEC_E(kP, 2, 4, 3), SPEC_E(kC, 3, 5, 0), SPEC_E(kT, 2, 4, 2)>},
    {4, {SPEC_E(kP, 2, 4, 3), SPEC_E(kN, 2, 1, 3), SPEC_E(kC, 2, 0, 0), SPEC_E(kT, 2, 4, 2)},
     &decode_compact_spec<SPEC_E(kP, 2, 4, 3), SPEC_E(kN, 2, 1, 3), SPEC_E(kC, 2, 0, 0), SPEC_E(kT, 2, 4, 2)>},
    {3, {SPEC_E(kP, 3, 4, 3), SPEC_E(kC, 2, 0, 0), SPEC_E(kT, 3, 4, 2)},
     &decode_compact_spec<SPEC_E(kP, 3, 4, 3), SPEC_E(kC, 2, 0, 0), SPEC_E(kT, 3, 4, 2)>},
    {2, {SPEC_E(kP, 2, 4, 3), SPEC_E(kC, 2, 0, 0)}, &decode_compact_spec<SPEC_E(kP, 2, 4, 3), SPEC_E(kC, 2, 0, 0)>},
    {2, {SPEC_E(kP, 2, 4, 3), SPEC_E(kC, 2, 5, 0)}, &decode_compact_spec<SPEC_E(kP, 2, 4, 3), SPEC_E(kC, 2, 5, 0)>},
    {3, {SPEC_E(kP, 2, 4, 3), SPEC_E(kC, 1, 0, 0), SPEC_E(kT, 2, 4, 2)},
     &decode_compact_spec<SPEC_E(kP, 2, 4, 3), SPEC_E(kC, 1, 0, 0), SPEC_E(kT, 2, 4, 2)>},
    {3, {SPEC_E(kP, 3, 4, 3), SPEC_E(kC, 3, 5, 0), SPEC_E(kT, 2, 4, 2)},
     &decode_compact_spec<SPEC_E(kP, 3, 4, 3), SPEC_E(kC, 3, 5, 0), SPEC_E(kT, 2, 4, 2)>},
};
#undef SPEC_E
// The per-format decoder for this walk, or nullptr (decode_compact_fast then).
CompactDecodeFn find_compact_spec(const WalkLayout& walk) {
  static const bool on = !(NIMBUS_DEVENV("SAGAS_DECODE_SPEC") && NIMBUS_DEVENV("SAGAS_DECODE_SPEC")[0] == '0');
  if (!on)
    return nullptr;
  for (const CompactSpec& sp : kCompactSpecs) {
    if (sp.n != walk.entry_count)
      continue;
    bool match = true;
    for (std::uint32_t e = 0; e < sp.n && match; ++e) {
      const WalkEntry& en = walk.entries[e];
      const SpecEntry& x = sp.e[e];
      if (en.kind != x.kind)
        match = false;
      else if (x.kind == WalkEntry::kPosMtxIdx)
        continue;
      else if (en.vcd_type != x.vcd_type || en.format != x.format ||
               (x.kind != WalkEntry::kColor && en.count != x.count))
        match = false;
    }
    if (match)
      return sp.fn;
  }
  return nullptr;
}
}  // namespace

// SAGAS_GEO_CENSUS=1 (diagnostic, decode thread, no output change): how much deferred geometry repeats frame to frame,
// the ceiling of a decoded-vertex cache. Per deferred draw two keys: K_idx = vertex format (VCD/VAT + compact
// stride), posmtx row, the raw payload (indices / direct data) and each indexed array's base + stride; K_full = K_idx
// + the content of each indexed array's referenced byte range. Per presented frame: draws/vertices whose K_full was
// seen in the previous frame (exact repeat), and whose K_idx was but K_full was not (same indices, data changed:
// animated); "within 3" counts the same against any of the last 3 frames (double / triple-buffered arrays). Also the
// same without the array bases (K_nb: a repeat whose data only moved). Printed once per second with the hashing cost.
// Batch-first draws decoded on the GX thread are not seen.
namespace {
inline std::uint64_t census_mix(std::uint64_t h, std::uint64_t v) {
  h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
  return h * 0xFF51AFD7ED558CCDull;
}
std::uint64_t census_bytes(std::uint64_t h, const std::uint8_t* p, std::size_t n) {
  std::size_t i = 0;
  for (; i + 8 <= n; i += 8) { std::uint64_t v; std::memcpy(&v, p + i, 8); h = census_mix(h, v); }
  std::uint64_t t = 0;
  std::memcpy(&t, p + i, n - i);
  return census_mix(census_mix(h, t), n);
}
struct GeoCensus {
  std::mutex m;
  // [0] = the previous frame, [1], [2] older (sorted); cur unsorted
  std::vector<std::uint64_t> prev_full[3], prev_idx[3], prev_nb[3], cur_full, cur_idx, cur_nb;
  std::uint64_t draws = 0, verts = 0, rep_draws = 0, rep_verts = 0, chg_draws = 0, chg_verts = 0, ns = 0, frames = 0;
  std::uint64_t rep3_verts = 0, chg3_verts = 0, nb_verts = 0, nb3_verts = 0;
  static bool in(const std::vector<std::uint64_t>& v, std::uint64_t k) { return std::binary_search(v.begin(), v.end(), k); }
  std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
};
GeoCensus& geo_census() { static GeoCensus c; return c; }
bool geo_census_on() {
  static const bool on = NIMBUS_DEVENV("SAGAS_GEO_CENSUS") && NIMBUS_DEVENV("SAGAS_GEO_CENSUS")[0] == '1';
  return on;
}
void geo_census_note(const WalkLayout& walk, const DeferredVertices::Draw& d, const std::uint8_t* payload,
                     const ArrayView (&arrays)[16], std::uint32_t stride) {
  const auto t0 = std::chrono::steady_clock::now();
  std::uint64_t h = census_mix(census_mix(census_mix(0x243F6A8885A308D3ull, d.vcd_lo), d.vcd_hi), d.vat[0]);
  h = census_mix(census_mix(census_mix(census_mix(h, d.vat[1]), d.vat[2]), stride), d.current_pn_matrix);
  h = census_bytes(h, payload, d.payload_size);
  std::uint64_t content = 0x13198A2E03707344ull, nb = h;  // nb: K without the array bases
  const std::size_t vs = walk.vertex_size;
  std::size_t off = 0;
  for (const WalkEntry& en : walk) {
    if (en.kind == WalkEntry::kPosMtxIdx || en.kind == WalkEntry::kTexMtxIdx) { off += 1; continue; }
    if (en.vcd_type == 1u) { off += en.element_size; continue; }
    const std::uint32_t isz = en.vcd_type == 2u ? 1u : 2u;
    const ArrayView& a = arrays[en.attr & 15u];
    std::uint32_t lo = 0xFFFFFFFFu, hi = 0;
    for (std::uint32_t v = 0; v < d.vertex_count; ++v) {
      const std::uint32_t i = read_be(payload + v * vs + off, isz);
      lo = i < lo ? i : lo; hi = i > hi ? i : hi;
    }
    h = census_mix(census_mix(h, reinterpret_cast<std::uintptr_t>(a.data)), a.stride);
    nb = census_mix(nb, a.stride);
    if (a.data != nullptr && d.vertex_count != 0u) {
      const std::uint64_t b = std::uint64_t(lo) * a.stride, end = std::uint64_t(hi) * a.stride + en.element_size;
      if (end <= a.available) content = census_bytes(content, a.data + b, static_cast<std::size_t>(end - b));
    }
    off += isz;
  }
  const std::uint64_t full = census_mix(h, content);
  nb = census_mix(nb, content);
  auto& c = geo_census();
  std::lock_guard lock(c.m);
  ++c.draws; c.verts += d.vertex_count;
  if (GeoCensus::in(c.prev_full[0], full)) { ++c.rep_draws; c.rep_verts += d.vertex_count; }
  else if (GeoCensus::in(c.prev_idx[0], h)) { ++c.chg_draws; c.chg_verts += d.vertex_count; }
  if (GeoCensus::in(c.prev_full[0], full) || GeoCensus::in(c.prev_full[1], full) || GeoCensus::in(c.prev_full[2], full))
    c.rep3_verts += d.vertex_count;
  else if (GeoCensus::in(c.prev_idx[0], h) || GeoCensus::in(c.prev_idx[1], h) || GeoCensus::in(c.prev_idx[2], h))
    c.chg3_verts += d.vertex_count;
  if (GeoCensus::in(c.prev_nb[0], nb)) c.nb_verts += d.vertex_count;
  if (GeoCensus::in(c.prev_nb[0], nb) || GeoCensus::in(c.prev_nb[1], nb) || GeoCensus::in(c.prev_nb[2], nb))
    c.nb3_verts += d.vertex_count;
  c.cur_full.push_back(full);
  c.cur_idx.push_back(h);
  c.cur_nb.push_back(nb);
  c.ns += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now() - t0).count());
}
}  // namespace

void geo_census_frame() {
  if (!geo_census_on())
    return;
  auto& c = geo_census();
  std::lock_guard lock(c.m);
  if (!c.cur_full.empty()) {  // a present with no deferred draws since the last one (a repeated field) is not a frame
    for (auto* v : {c.prev_full, c.prev_idx, c.prev_nb}) { v[2].swap(v[1]); v[1].swap(v[0]); }
    c.prev_full[0].swap(c.cur_full); c.prev_idx[0].swap(c.cur_idx); c.prev_nb[0].swap(c.cur_nb);
    std::sort(c.prev_full[0].begin(), c.prev_full[0].end()); std::sort(c.prev_idx[0].begin(), c.prev_idx[0].end());
    std::sort(c.prev_nb[0].begin(), c.prev_nb[0].end());
    c.cur_full.clear(); c.cur_idx.clear(); c.cur_nb.clear();
    ++c.frames;
  }
  const auto now = std::chrono::steady_clock::now();
  if (now - c.last < std::chrono::seconds(1))
    return;
  const double s = std::chrono::duration<double>(now - c.last).count();
  const auto pct = [](std::uint64_t a, std::uint64_t b) { return b ? 100.0 * double(a) / double(b) : 0.0; };
  std::fprintf(stderr, "[gxcore] geo census: %.1f frames/s, %.0f draws/s, %.0f verts/s | exact repeat %.1f%% of draws, %.1f%% of "
               "verts | content changed %.1f%% of draws, %.1f%% of verts | within 3 frames: repeat %.1f%%, changed "
               "%.1f%% of verts | any base: repeat %.1f%% (3 frames %.1f%%) of verts | census %.1f ms/s\n",
               c.frames / s, c.draws / s, c.verts / s, pct(c.rep_draws, c.draws), pct(c.rep_verts, c.verts),
               pct(c.chg_draws, c.draws), pct(c.chg_verts, c.verts), pct(c.rep3_verts, c.verts),
               pct(c.chg3_verts, c.verts), pct(c.nb_verts, c.verts), pct(c.nb3_verts, c.verts), c.ns / 1e6 / s);
  c.draws = c.verts = c.rep_draws = c.rep_verts = c.chg_draws = c.chg_verts = c.ns = c.frames = 0;
  c.rep3_verts = c.chg3_verts = c.nb_verts = c.nb3_verts = 0;
  c.last = now;
}

namespace {
// SAGAS_VTX_FMT_HIST=1 (diagnostic, decode thread): deferred vertices per vertex format (walk entries + byte dequant +
// compact layout), the top formats printed every 2M vertices. Entry: kind (M posmtx, X texmtx, P pos, N normal,
// C color, T tex) + out slot, source (d direct, b idx8, h idx16), format (u8 s8 u16 s16 f32 / colour 0-5), count, frac.
void note_vertex_format(const WalkLayout& walk, bool byte_dequant, const CompactVertexLayout& L, std::uint32_t count) {
  static std::mutex m;
  static std::vector<std::pair<std::string, std::pair<std::uint64_t, std::uint64_t>>> rows;  // sig -> (verts, draws)
  static std::uint64_t total = 0, next = 2000000;
  std::string sig;
  for (const WalkEntry& en : walk) {
    static constexpr char kinds[] = "MXPNCT", src[] = "?dbh";
    static const char* const fmt[] = {"u8", "s8", "u16", "s16", "f32", "f5", "f6", "f7"};
    char b[48];
    if (en.kind == WalkEntry::kPosMtxIdx || en.kind == WalkEntry::kTexMtxIdx)
      std::snprintf(b, sizeof b, "%c%u ", kinds[en.kind], en.out_slot);
    else if (en.kind == WalkEntry::kColor)
      std::snprintf(b, sizeof b, "C%u:%c:c%u ", en.out_slot, src[en.vcd_type & 3u], en.format);
    else
      std::snprintf(b, sizeof b, "%c%u:%c:%s%u/%u ", kinds[en.kind], en.out_slot, src[en.vcd_type & 3u],
                    fmt[en.format & 7u], en.count, en.frac);
    sig += b;
  }
  char tail[96];
  std::snprintf(tail, sizeof tail, "dq%d | L%u c%d,%d n%d x%d b%d t%d uv%d%d", byte_dequant ? 1 : 0, L.stride, L.color0,
                L.color1, L.normal, L.texmtxidx, L.binormal, L.tangent, L.uv[0], L.uv[1]);
  sig += tail;
  std::lock_guard lock(m);
  auto it = std::find_if(rows.begin(), rows.end(), [&](const auto& r) { return r.first == sig; });
  if (it == rows.end()) { rows.push_back({sig, {0, 0}}); it = rows.end() - 1; }
  it->second.first += count; it->second.second += 1; total += count;
  if (total < next) return;
  next = total + 2000000;
  std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.second.first > b.second.first; });
  std::fprintf(stderr, "[gxcore] vertex formats after %llu vertices:\n", static_cast<unsigned long long>(total));
  double cum = 0;
  for (std::size_t i = 0; i < rows.size() && i < 16; ++i) {
    cum += 100.0 * rows[i].second.first / total;
    std::fprintf(stderr, "  %5.1f%% (cum %5.1f%%) %6.1f verts/draw  %s\n", 100.0 * rows[i].second.first / total, cum,
                 double(rows[i].second.first) / rows[i].second.second, rows[i].first.c_str());
  }
}
// SAGAS_DECODE_SPLIT=N: decode one deferred batch's draws in parallel chunks (N helper threads + the caller). A
// native batch is flushed at every PE token / draw-done and the GX thread waits for its decode (the sync drain:
// ~250 ms/s on the 5825U heavy scene); job-level parallelism cannot help because the batch is one job. Each draw
// writes its own precomputed range of the output, so the result is byte-identical to the sequential loop.
class DecodeSplitPool {
public:
  static DecodeSplitPool* get() {
    static DecodeSplitPool* pool = [] () -> DecodeSplitPool* {
      const char* e = NIMBUS_DEVENV("SAGAS_DECODE_SPLIT");
      const int n = e ? std::atoi(e) : 0;
      return n > 0 ? new DecodeSplitPool(static_cast<unsigned>(std::min(n, 7))) : nullptr;
    }();
    return pool;
  }
  unsigned helpers() const { return static_cast<unsigned>(threads_.size()); }
  // Runs fn(0..chunks-1) across the helpers and the calling thread; returns when all are done.
  void run(std::size_t chunks, const std::function<void(std::size_t)>& fn) {
    {
      std::lock_guard lock(m_);
      fn_ = &fn; chunks_ = chunks; next_ = 0; left_ = chunks; ++gen_;
    }
    go_.notify_all();
    work();
    std::unique_lock lock(m_);
    done_.wait(lock, [&] { return left_ == 0; });
    fn_ = nullptr;
  }
private:
  explicit DecodeSplitPool(unsigned n) {
    for (unsigned k = 0; k < n; ++k)
      threads_.emplace_back([this, k] {
        char name[16]; std::snprintf(name, sizeof name, "sagas-dsplit%u", k + 1);
        pthread_setname_np(pthread_self(), name);
        std::uint64_t seen = 0;
        for (;;) {
          { std::unique_lock lock(m_); go_.wait(lock, [&] { return gen_ != seen; }); seen = gen_; }
          work();
        }
      });
    for (auto& t : threads_) t.detach();  // process-lifetime pool
  }
  void work() {
    for (;;) {
      const std::function<void(std::size_t)>* fn; std::size_t i;
      { std::lock_guard lock(m_); if (!fn_ || next_ >= chunks_) return; fn = fn_; i = next_++; }
      (*fn)(i);
      std::lock_guard lock(m_);
      if (--left_ == 0) done_.notify_all();
    }
  }
  std::vector<std::thread> threads_;
  std::mutex m_; std::condition_variable go_, done_;
  const std::function<void(std::size_t)>* fn_ = nullptr;
  std::size_t chunks_ = 0, next_ = 0, left_ = 0; std::uint64_t gen_ = 0;
};
}  // namespace

// Resident geometry. The packing strategy references the MetroidPrimePort implementation.
// Census (laptop, C16, geo-census2): ~100% of deferred vertices repeat exactly every game frame (indices, array bases
// and array bytes; animation lives in the matrices), so the decode thread re-decodes identical input into identical
// output. A whole deferred batch is cached: key = hash of its payload bytes; a hit requires an exact match of the
// compact layout, the payload, every draw's fields, the array bindings and a snapshot of every guest array byte range
// the batch references (memcmp against the live guest memory). The decoded block is then appended with one memcpy.
// Exact by construction: decoded vertices are a pure function of exactly those inputs.
// Default OFF (opt-in SAGAS_GEO_RESIDENT=1): on the mini (5825U, C16, Arrival 1x) the hit path cut decode instructions
// -69% but raised decode cycles +15-25% (copying ~16 KB per batch out of a cache bigger than L3) and cost ~4% speed.
// SAGAS_GEO_RESIDENT=1 on; SAGAS_GEO_VERIFY=1 also decodes every hit and compares (counts mismatches);
// SAGAS_GEO_STATS=1 prints hit rates every 2 s; SAGAS_GEO_MB = cache budget (default 64).
namespace {
struct GeoSnap { const std::uint8_t* ptr; std::uint32_t size; std::uint32_t off; };
struct GeoEntry {
  std::uint64_t hash = 0, last_use = 0, bytes = 0;
  CompactVertexLayout layout{};
  std::uint32_t vertex_count = 0;
  std::vector<std::uint8_t> payload;
  std::vector<std::uint32_t> draws;               // kGeoDrawWords per draw
  std::vector<DrawGeometry::Array> arrays;        // 16 per array set
  std::vector<GeoSnap> snaps;
  std::vector<std::uint8_t> snap_bytes;
  std::vector<float> verts;
};
constexpr std::size_t kGeoDrawWords = 14;
void geo_draw_words(const DeferredVertices::Draw& d, std::uint32_t* w) {
  w[0] = d.vcd_lo; w[1] = d.vcd_hi; w[2] = d.vat[0]; w[3] = d.vat[1]; w[4] = d.vat[2]; w[5] = d.vertex_count;
  w[6] = d.current_pn_matrix; w[7] = d.arrays_index; w[8] = static_cast<std::uint32_t>(d.payload_offset);
  w[9] = static_cast<std::uint32_t>(d.payload_offset >> 32);  // the 64-bit offset and size as low / high words
  w[10] = static_cast<std::uint32_t>(d.payload_size);
  w[11] = static_cast<std::uint32_t>(d.payload_size >> 32);
  w[12] = d.slot;
  w[13] = d.primitive;
}
struct GeoCache {
  std::mutex m;
  std::unordered_multimap<std::uint64_t, std::unique_ptr<GeoEntry>> map;
  std::uint64_t tick = 0, bytes = 0, hits = 0, misses = 0, stores = 0, uncacheable = 0, evicted = 0, verify_bad = 0,
                hit_verts = 0, miss_verts = 0;
  std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
};
GeoCache& geo_cache() { static GeoCache c; return c; }
bool geo_on() { static const bool on = NIMBUS_DEVENV("SAGAS_GEO_RESIDENT") && NIMBUS_DEVENV("SAGAS_GEO_RESIDENT")[0] == '1'; return on; }
bool geo_verify() { static const bool on = NIMBUS_DEVENV("SAGAS_GEO_VERIFY") && NIMBUS_DEVENV("SAGAS_GEO_VERIFY")[0] == '1'; return on; }
std::uint64_t geo_budget() {
  static const std::uint64_t b = [] { const char* e = NIMBUS_DEVENV("SAGAS_GEO_MB"); const long v = e ? std::atol(e) : 64; return std::uint64_t(v > 0 ? v : 64) << 20; }();
  return b;
}
std::uint64_t geo_hash(const DeferredVertices& d) {
  std::uint64_t h = 0xCBF29CE484222325ull ^ (std::uint64_t(d.vertex_count) << 20) ^ d.draws.size();
  const std::uint8_t* p = d.payload.data(); const std::size_t n = d.payload.size();
  std::size_t i = 0;
  for (; i + 8 <= n; i += 8) { std::uint64_t v; std::memcpy(&v, p + i, 8); h = (h ^ v) * 0x100000001B3ull; h ^= h >> 29; }
  std::uint64_t t = 0; std::memcpy(&t, p + i, n - i);
  h = (h ^ t ^ n) * 0x9E3779B97F4A7C15ull;
  return h ^ (h >> 31);
}
bool geo_match(const GeoEntry& e, const CompactVertexLayout& layout, const DeferredVertices& d) {
  if (e.vertex_count != d.vertex_count || e.payload.size() != d.payload.size() || e.draws.size() != d.draws.size() * kGeoDrawWords ||
      e.arrays.size() != d.array_sets.size() * 16u || std::memcmp(&e.layout, &layout, sizeof layout) != 0)
    return false;
  if (std::memcmp(e.payload.data(), d.payload.data(), d.payload.size()) != 0) return false;
  std::uint32_t w[kGeoDrawWords];
  for (std::size_t i = 0; i < d.draws.size(); ++i) {
    geo_draw_words(d.draws[i], w);
    if (std::memcmp(w, e.draws.data() + i * kGeoDrawWords, sizeof w) != 0) return false;
  }
  for (std::size_t s = 0; s < d.array_sets.size(); ++s)
    for (unsigned a = 0; a < 16; ++a) {
      const auto& x = d.array_sets[s].a[a]; const auto& y = e.arrays[s * 16 + a];
      if (x.data != y.data || x.available != y.available || x.stride != y.stride) return false;
    }
  for (const GeoSnap& sn : e.snaps)
    if (std::memcmp(sn.ptr, e.snap_bytes.data() + sn.off, sn.size) != 0) return false;
  return true;
}
// Referenced byte range of every indexed attribute, per array set: [lo * stride, hi * stride + element size).
bool geo_snapshot(const DeferredVertices& d, GeoEntry& e) {
  struct R { std::uint64_t lo = ~0ull, hi = 0; };
  std::vector<R> ranges(d.array_sets.size() * 16u);
  WalkLayout walk; std::uint32_t key[5]{}; bool have = false;
  for (const auto& dr : d.draws) {
    const std::uint32_t k[5] = {dr.vcd_lo, dr.vcd_hi, dr.vat[0], dr.vat[1], dr.vat[2]};
    if (!have || std::memcmp(k, key, sizeof k) != 0) {
      if (!derive_walk(walk, dr.vcd_lo, dr.vcd_hi, dr.vat)) return false;
      std::memcpy(key, k, sizeof k); have = true;
    }
    const std::uint8_t* payload = draw_payload(d, dr);
    const std::size_t vs = walk.vertex_size;
    if (static_cast<std::uint64_t>(vs) * dr.vertex_count > dr.payload_size) return false;
    std::size_t off = 0;
    for (std::uint32_t en_i = 0; en_i < walk.entry_count; ++en_i) {
      const WalkEntry& en = walk.entries[en_i];
      if (en.kind == WalkEntry::kPosMtxIdx || en.kind == WalkEntry::kTexMtxIdx) { off += 1; continue; }
      if (en.vcd_type == 1u) { off += en.element_size; continue; }
      const std::uint32_t isz = en.vcd_type == 2u ? 1u : 2u;
      const auto& a = d.array_sets[dr.arrays_index].a[en.attr & 15u];
      if (a.data == nullptr || a.stride == 0u) return false;
      std::uint32_t lo = 0xFFFFFFFFu, hi = 0;
      for (std::uint32_t v = 0; v < dr.vertex_count; ++v) {
        const std::uint32_t i = read_be(payload + v * vs + off, isz);
        lo = i < lo ? i : lo; hi = i > hi ? i : hi;
      }
      if (dr.vertex_count) {
        R& r = ranges[dr.arrays_index * 16u + (en.attr & 15u)];
        const std::uint64_t b = std::uint64_t(lo) * a.stride, end = std::uint64_t(hi) * a.stride + en.element_size;
        if (end > a.available) return false;
        r.lo = std::min(r.lo, b); r.hi = std::max(r.hi, end);
      }
      off += isz;
    }
  }
  for (std::size_t i = 0; i < ranges.size(); ++i) {
    if (ranges[i].lo >= ranges[i].hi) continue;
    const auto& a = d.array_sets[i / 16u].a[i % 16u];
    e.snaps.push_back(GeoSnap{a.data + ranges[i].lo, static_cast<std::uint32_t>(ranges[i].hi - ranges[i].lo),
                              static_cast<std::uint32_t>(e.snap_bytes.size())});
    e.snap_bytes.insert(e.snap_bytes.end(), a.data + ranges[i].lo, a.data + ranges[i].hi);
  }
  return true;
}
void geo_stats(GeoCache& c) {
  static const bool on = NIMBUS_DEVENV("SAGAS_GEO_STATS") && NIMBUS_DEVENV("SAGAS_GEO_STATS")[0] == '1';
  if (!on) return;
  const auto now = std::chrono::steady_clock::now();
  if (now - c.last < std::chrono::seconds(2)) return;
  const std::uint64_t n = c.hits + c.misses;
  std::fprintf(stderr, "[gxcore] geo resident: %llu lookups, hit %.1f%% (%.1f%% of verts), %llu stored, %llu uncacheable, %llu evicted, %.1f MB in %zu entries, verify mismatches %llu\n",
               (unsigned long long)n, n ? 100.0 * c.hits / n : 0.0,
               (c.hit_verts + c.miss_verts) ? 100.0 * c.hit_verts / (c.hit_verts + c.miss_verts) : 0.0,
               (unsigned long long)c.stores, (unsigned long long)c.uncacheable, (unsigned long long)c.evicted,
               c.bytes / 1048576.0, c.map.size(), (unsigned long long)c.verify_bad);
  c.hits = c.misses = c.stores = c.uncacheable = c.evicted = c.hit_verts = c.miss_verts = 0;
  c.last = now;
}
}  // namespace

bool decode_deferred_vertices_impl(const DrawPlan& plan, const DeferredVertices& deferred, PlanVertices& out,
                                   DecodeScratch& scratch);

bool deferred_snapshot_supported() { return !geo_on() && !gpu_decode_verify(); }
namespace {  // (declared with g_stream_copies, in this file's unnamed namespace)
bool list_stream_ref_on() {
  static const bool on = !(NIMBUS_DEVENV("SAGAS_LIST_STREAM_REF") && NIMBUS_DEVENV("SAGAS_LIST_STREAM_REF")[0] == '0') &&
                         !geo_on() && !gpu_decode_verify();
  return on;
}
}  // namespace

bool decode_deferred_vertices(const DrawPlan& plan,
                              const DeferredVertices& deferred,
                              PlanVertices& out, DecodeScratch& scratch) {
  if (!geo_on() || !plan.compact_vertices || deferred.draws.empty() || deferred.vertex_count == 0u)
    return decode_deferred_vertices_impl(plan, deferred, out, scratch);
  const CompactVertexLayout layout = compact_vertex_layout(plan.pipeline.shader);
  const std::size_t at = out.size();
  const std::uint64_t h = geo_hash(deferred);
  GeoCache& c = geo_cache();
  {
    std::unique_lock lock(c.m);
    ++c.tick;
    for (auto [it, stop] = c.map.equal_range(h); it != stop; ++it) {
      GeoEntry& e = *it->second;
      if (!geo_match(e, layout, deferred)) continue;
      e.last_use = c.tick; ++c.hits; c.hit_verts += deferred.vertex_count;
      out.resize(at + e.verts.size());
      std::memcpy(out.data() + at, e.verts.data(), e.verts.size() * sizeof(float));
      if (geo_verify()) {
        lock.unlock();
        PlanVertices check(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(at));
        const bool ok = decode_deferred_vertices_impl(plan, deferred, check, scratch);
        lock.lock();
        if (!ok || check.size() != out.size() || std::memcmp(check.data() + at, out.data() + at, (out.size() - at) * sizeof(float)) != 0) {
          // Reported for the first ten mismatching batches.
          if (++c.verify_bad <= 10)
            std::fprintf(stderr, "[gxcore] SAGAS_GEO_VERIFY: cached batch differs from a fresh decode (%zu draws, %u vertices)\n",
                         deferred.draws.size(), deferred.vertex_count);
        }
      }
      geo_stats(c);
      return true;
    }
    ++c.misses; c.miss_verts += deferred.vertex_count;
  }
  if (!decode_deferred_vertices_impl(plan, deferred, out, scratch))
    return false;
  auto e = std::make_unique<GeoEntry>();
  e->hash = h; e->layout = layout; e->vertex_count = deferred.vertex_count;
  if (!geo_snapshot(deferred, *e)) {
    std::lock_guard lock(c.m); ++c.uncacheable; geo_stats(c);
    return true;
  }
  e->payload.assign(deferred.payload.begin(), deferred.payload.end());
  e->draws.resize(deferred.draws.size() * kGeoDrawWords);
  for (std::size_t i = 0; i < deferred.draws.size(); ++i) geo_draw_words(deferred.draws[i], e->draws.data() + i * kGeoDrawWords);
  e->arrays.reserve(deferred.array_sets.size() * 16u);
  for (const auto& s : deferred.array_sets) for (unsigned a = 0; a < 16; ++a) e->arrays.push_back(s.a[a]);
  e->verts.assign(out.begin() + static_cast<std::ptrdiff_t>(at), out.end());
  e->bytes = e->payload.size() + e->draws.size() * 4 + e->arrays.size() * sizeof(DrawGeometry::Array) + e->snap_bytes.size() +
             e->snaps.size() * sizeof(GeoSnap) + e->verts.size() * sizeof(float) + 256;
  std::lock_guard lock(c.m);
  e->last_use = ++c.tick;
  c.bytes += e->bytes; ++c.stores;
  c.map.emplace(h, std::move(e));
  if (c.bytes > geo_budget()) {  // evict least recently used down to 3/4 of the budget
    std::vector<std::pair<std::uint64_t, decltype(c.map)::iterator>> all;
    all.reserve(c.map.size());
    for (auto it = c.map.begin(); it != c.map.end(); ++it) all.push_back({it->second->last_use, it});
    std::sort(all.begin(), all.end(), [](const auto& x, const auto& y) { return x.first < y.first; });
    for (auto& [use, it] : all) {
      if (c.bytes <= geo_budget() / 4 * 3) break;
      c.bytes -= it->second->bytes; c.map.erase(it); ++c.evicted;
    }
  }
  geo_stats(c);
  return true;
}

bool decode_deferred_vertices_impl(const DrawPlan& plan,
                                   const DeferredVertices& deferred,
                                   PlanVertices& out, DecodeScratch& scratch) {
  const bool compact = plan.compact_vertices;
  const CompactVertexLayout layout =
      compact ? compact_vertex_layout(plan.pipeline.shader)
              : CompactVertexLayout{};
  const std::size_t stride_floats =
      compact ? layout.stride / 4u : kVertexFloats;
  std::size_t at = out.size();
  static const bool fast_only = [] {
    const char* e = NIMBUS_DEVENV("SAGAS_DECODE_FAST");
    const char* v = NIMBUS_DEVENV("SAGAS_DECODE_VERIFY");
    return !(v && *v == '1') && !(e && *e == '0');
  }();
  DecodeSplitPool* const split_pool =
      compact && deferred.draws.size() >= 8u && deferred.vertex_count >= 2000u && fast_only ? DecodeSplitPool::get()
                                                                                            : nullptr;
  // The sequential compact decode writes every byte of the vertices (the per-format decoders clear their layout gaps;
  // other draws get their range cleared below), so the output is not zero-filled first. SAGAS_DECODE_NOZERO=0 = old.
  static const bool nozero_on = !(NIMBUS_DEVENV("SAGAS_DECODE_NOZERO") && NIMBUS_DEVENV("SAGAS_DECODE_NOZERO")[0] == '0');
  const bool nozero = nozero_on && compact && fast_only && split_pool == nullptr;
  if (nozero)
    out.resize(at + static_cast<std::size_t>(deferred.vertex_count) * stride_floats);
  else
    out.resize(at + static_cast<std::size_t>(deferred.vertex_count) * stride_floats, 0.f);
  if (compact && deferred.draws.size() >= 8u && deferred.vertex_count >= 2000u) {
    if (DecodeSplitPool* pool = split_pool) {
      // draw i writes floats [first[i], first[i+1]) of out; chunks are balanced by vertex count
      const std::size_t nd = deferred.draws.size();
      std::vector<std::size_t> first(nd + 1);
      first[0] = at;
      for (std::size_t i = 0; i < nd; ++i)
        first[i + 1] = first[i] + static_cast<std::size_t>(deferred.draws[i].vertex_count) * stride_floats;
      const std::size_t chunks = std::min<std::size_t>(nd, (pool->helpers() + 1u) * 3u);
      std::vector<std::size_t> cut(chunks + 1, nd);
      cut[0] = 0;
      {
        const std::size_t total = first[nd] - at;
        std::size_t c = 1;
        for (std::size_t i = 0; i < nd && c < chunks; ++i)
          if ((first[i + 1] - at) * chunks >= total * c) cut[c++] = i + 1;
      }
      std::atomic<bool> bad{false};
      pool->run(chunks, [&](std::size_t c) {
        thread_local DecodeScratch tscratch;
        WalkLayout w;
        std::uint32_t k0[5]{};
        bool have = false;
        CompactDecodeFn wspec = nullptr;
        for (std::size_t i = cut[c]; i < cut[c + 1] && !bad.load(std::memory_order_relaxed); ++i) {  // stop once any chunk failed
          const auto& d = deferred.draws[i];
          const std::uint32_t k[5] = {d.vcd_lo, d.vcd_hi, d.vat[0], d.vat[1], d.vat[2]};
          if (!have || std::memcmp(k, k0, sizeof k) != 0) {
            if (!derive_walk(w, d.vcd_lo, d.vcd_hi, d.vat)) { bad = true; return; }
            std::memcpy(k0, k, sizeof k); have = true;
            wspec = find_compact_spec(w);
          }
          const bool byte_dequant = bits(d.vat[0], 1, 30) != 0u;
          const std::uint8_t* payload = draw_payload(deferred, d);
          std::uint8_t* const dst = reinterpret_cast<std::uint8_t*>(out.data() + first[i]);
          const auto& arrays = deferred.array_sets[d.arrays_index].a;
          if (!(wspec ? wspec(w, byte_dequant, payload, d.payload_size, d.vertex_count, d.current_pn_matrix, arrays,
                              layout, dst, tscratch)
                      : decode_compact_fast(w, byte_dequant, payload, d.payload_size, d.vertex_count,
                                            d.current_pn_matrix, arrays, layout, dst, tscratch))) {
            CompactVertexSink sink{layout, dst};
            if (decode_vertices(w, byte_dequant, payload, d.payload_size, d.vertex_count, d.current_pn_matrix,
                                arrays, sink))
              bad = true;
          }
        }
      });
      return !bad.load();
    }
  }
  WalkLayout walk;
  std::uint32_t key[5]{};
  bool have_walk = false;
  CompactDecodeFn spec = nullptr;  // the per-format decoder of this walk (compact only)
  // SAGAS_DECODE_PREFETCH (default on; =0 off): a few draws ahead, touch the next draw's raw payload (written by the GX
  // thread: its lines sit in that core's cache) and its output range (recycled plan memory, last used by the GPU
  // thread), so the decode does not stall on them one draw at a time. Hints only: same output.
  static const bool prefetch = !(NIMBUS_DEVENV("SAGAS_DECODE_PREFETCH") && NIMBUS_DEVENV("SAGAS_DECODE_PREFETCH")[0] == '0');
  constexpr std::size_t kAhead = 4;
  std::size_t pf_next = 0, pf_out = at;  // next draw to prefetch, its output float offset
  const auto prefetch_until = [&](std::size_t k_end) {
    for (; pf_next < k_end && pf_next < deferred.draws.size(); ++pf_next) {
      const auto& dn = deferred.draws[pf_next];
      const std::uint8_t* pp = draw_payload(deferred, dn);
      for (std::size_t o = 0; o < dn.payload_size; o += 64) __builtin_prefetch(pp + o, 0, 3);
      const std::size_t bytes = static_cast<std::size_t>(dn.vertex_count) * stride_floats * 4u;
      const std::uint8_t* op = reinterpret_cast<const std::uint8_t*>(out.data() + pf_out);
      for (std::size_t o = 0; o < bytes; o += 64) __builtin_prefetch(op + o, 1, 3);
      pf_out += static_cast<std::size_t>(dn.vertex_count) * stride_floats;
    }
  };
  std::size_t draw_index = 0;
  for (const auto& d : deferred.draws) {
    if (prefetch && compact)
      prefetch_until(draw_index + kAhead + 1);
    ++draw_index;
    const std::uint32_t k[5] = {d.vcd_lo, d.vcd_hi, d.vat[0], d.vat[1], d.vat[2]};
    if (!have_walk || std::memcmp(k, key, sizeof k) != 0) {
      if (!derive_walk(walk, d.vcd_lo, d.vcd_hi, d.vat))
        return false;
      std::memcpy(key, k, sizeof k);
      have_walk = true;
      spec = compact ? find_compact_spec(walk) : nullptr;
    }
    const bool byte_dequant = bits(d.vat[0], 1, 30) != 0u;
    const std::uint8_t* payload = draw_payload(deferred, d);
    const char* failed = nullptr;
    static const bool fmt_hist = NIMBUS_DEVENV("SAGAS_VTX_FMT_HIST") && NIMBUS_DEVENV("SAGAS_VTX_FMT_HIST")[0] == '1';
    if (fmt_hist && compact)
      note_vertex_format(walk, byte_dequant, layout, d.vertex_count);
    if (geo_census_on() && compact)
      geo_census_note(walk, d, payload, deferred.array_sets[d.arrays_index].a, layout.stride);
    if (compact) {
      static const int fast_mode = [] {
        const char* e = NIMBUS_DEVENV("SAGAS_DECODE_FAST");
        const char* v = NIMBUS_DEVENV("SAGAS_DECODE_VERIFY");
        return v && *v == '1' ? 2 : (e && *e == '0') ? 0 : 1;
      }();
      std::uint8_t* const dst = reinterpret_cast<std::uint8_t*>(out.data() + at);
      const auto& arrays = deferred.array_sets[d.arrays_index].a;
      if (nozero && spec == nullptr)  // the generic decoders write only part of each vertex
        std::memset(dst, 0, static_cast<std::size_t>(d.vertex_count) * layout.stride);
      if (fast_mode == 1 &&
          (spec ? spec(walk, byte_dequant, payload, d.payload_size, d.vertex_count, d.current_pn_matrix, arrays,
                       layout, dst, scratch)
                : decode_compact_fast(walk, byte_dequant, payload, d.payload_size,
                                      d.vertex_count, d.current_pn_matrix, arrays, layout, dst, scratch))) {
        failed = nullptr;
      } else {
        CompactVertexSink sink{layout, dst};
        failed = decode_vertices(walk, byte_dequant, payload, d.payload_size,
                                 d.vertex_count, d.current_pn_matrix, arrays, sink);
        if (fast_mode == 2 && !failed) {  // SAGAS_DECODE_VERIFY=1: compare both decoders
          std::vector<std::uint8_t>& check = scratch.check;
          const std::size_t bytes = static_cast<std::size_t>(d.vertex_count) * layout.stride;
          check.assign(bytes, 0);
          static std::atomic<unsigned long> checked{0}, mismatched{0};
          ++checked;
          if (!decode_compact_fast(walk, byte_dequant, payload, d.payload_size,
                                   d.vertex_count, d.current_pn_matrix, arrays, layout, check.data(), scratch) ||
              std::memcmp(check.data(), dst, bytes) != 0) {
            if (++mismatched <= 20)
              std::fprintf(stderr, "[gxcore] SAGAS_DECODE_VERIFY: fast decoder mismatch (check %lu, %u verts, stride %u, %u entries)\n",
                           checked.load(), d.vertex_count, layout.stride, walk.entry_count);
          }
          if (spec) {  // and the per-format decoder
            static std::atomic<unsigned long> spec_checked{0}, spec_mismatched{0};
            ++spec_checked;
            check.assign(bytes, 0);
            if (!spec(walk, byte_dequant, payload, d.payload_size, d.vertex_count, d.current_pn_matrix, arrays, layout,
                      check.data(), scratch) ||
                std::memcmp(check.data(), dst, bytes) != 0) {
              if (++spec_mismatched <= 20)
                std::fprintf(stderr, "[gxcore] SAGAS_DECODE_VERIFY: per-format decoder mismatch (check %lu, %u verts, stride %u, %u entries)\n",
                             spec_checked.load(), d.vertex_count, layout.stride, walk.entry_count);
            }
            if ((spec_checked & 0xFFFFF) == 0)
              std::fprintf(stderr, "[gxcore] SAGAS_DECODE_VERIFY: per-format decoder %lu checked, %lu mismatched\n", spec_checked.load(),
                           spec_mismatched.load());
          }
          if ((checked & 0xFFFFF) == 0)
            std::fprintf(stderr, "[gxcore] SAGAS_DECODE_VERIFY: fast decoder %lu checked, %lu mismatched\n", checked.load(), mismatched.load());
        }
      }
    } else {
      FixedVertexSink sink{out.data() + at};
      failed = decode_vertices(walk, byte_dequant, payload, d.payload_size,
                               d.vertex_count, d.current_pn_matrix,
                               deferred.array_sets[d.arrays_index].a, sink);
    }
    if (failed)
      return false;
    at += static_cast<std::size_t>(d.vertex_count) * stride_floats;
  }
  return true;
}

// Matrix-derived vertex constants (shared by build_draw_plan and the live
// matrix-only rebatch): raw XF matrix rows, the current position/normal
// matrix, and the per-texgen rows.
void load_matrix_constants(VertexShaderConstants& c, const ar::ConsumedDraw& draw) {
  // XF matrix memory rows 0..62 = the 10 position matrices (rows 0-29) then the 11 texture matrices (rows 30-62),
  // 3 rows of 4 floats each: the same bytes fetch_xf_row copies row by row (its validity result was unused).
  static_assert(sizeof draw.position_matrices == 30u * sizeof c.transformmatrices[0]);
  static_assert(sizeof draw.tex_matrices == 33u * sizeof c.transformmatrices[0]);
  std::memcpy(c.transformmatrices[0], draw.position_matrices, sizeof draw.position_matrices);
  std::memcpy(c.transformmatrices[30], draw.tex_matrices, sizeof draw.tex_matrices);
  const std::uint32_t pn_row = draw.current_pn_matrix * 3u;
  // XF MatrixIndexA contains the hardware row selector, not an SDK matrix slot.
  // The captured shared position/texture bank supports three-row starts 0..60.
  // Preserve legacy slot selection only when the raw XF register is absent.
  const std::uint32_t position_row = (draw.xf_reg_mask & 1ull) != 0ull
      ? draw.xf_regs[0] & 0x3fu : pn_row;
  copy_xf_rows(c.posnormalmatrix, draw, position_row, 3u);
  if (position_row != pn_row) {
    static const bool probe = NIMBUS_DEVENV("NIMBUS_PN_ROW_PROBE") != nullptr;
    static std::atomic<unsigned> shown{0};
    if (probe && shown.fetch_add(1) < 16)
      std::fprintf(stderr, "[gxcore] PN row probe: XF MatrixIndexA row %u, current_pn_matrix row %u\n", position_row, pn_row);
  }
  // Normal matrix (posnormalmatrix rows 3-5): the 3x3 normal matrix of the draw's current matrix slot (XF 0x400 +
  // 9 * slot, kept by ConsumedDraw as one block of 9 words per slot), w = 0, when all 9 words were written. Otherwise
  // the slot's position rows stand in (w included).
  const std::uint32_t slot = draw.current_pn_matrix;
  constexpr std::uint32_t kNormalSlots = sizeof draw.normal_matrix_word_mask / sizeof draw.normal_matrix_word_mask[0];
  constexpr std::uint32_t kNormalWords = sizeof draw.normal_matrices[0] / sizeof draw.normal_matrices[0][0];
  const bool normal_loaded = slot < kNormalSlots && draw.normal_matrix_word_mask[slot] == (1u << kNormalWords) - 1u;
  if (!normal_loaded) {
    copy_xf_rows(c.posnormalmatrix + 3, draw, pn_row, 3u);
  } else {
    for (std::uint32_t k = 0; k < 3u; ++k) {
      std::memcpy(c.posnormalmatrix[3u + k], &draw.normal_matrices[slot][3u * k], 12);
      c.posnormalmatrix[3u + k][3] = 0.f;
    }
  }
  // transformmatrices row 63 is not XF matrix memory and is never loaded here (palette batches copy it across).
}

// Texture matrix rows of the draw's texgens: texgen i reads texmatrices rows 3i..3i+2, the XF matrix memory block
// its TEXiMTXIDX selects - XF MatrixIndexA (xf_regs[0]) bits 6-29 for texgens 0-3, MatrixIndexB (xf_regs[1]) bits
// 0-23 for texgens 4-7, 6 bits each, a row number (GX_TEXMTX0 = 30, GX_IDENTITY = 60). Texgens whose matrix comes
// from a per-vertex index read transformmatrices in the shader instead; their rows here are unused.
// A MatrixIndex register never captured selects GX_IDENTITY. GX_IDENTITY is always the identity (games never load
// it); any other block needs the rows the texgen reads fully written - all three for a projected (STQ, 3x4) texgen,
// rows 0 and 1 for an ST (2x4) one, whose third output is the constant 1 (the vertex shader never reads its third
// row; a game loads a 2x4 matrix there with GXLoadTexMtxImm(..., GX_MTX2x4), which writes two rows) - else the texgen
// gets the identity and the draw counts unresolved_tex_matrix. An ST texgen's unwritten third row reads (0, 0, 1, 0).
void load_texgen_matrices(VertexShaderConstants& c, const ShaderKey& key,
                          const ar::ConsumedDraw& draw, GapCounters* counters) {
  const std::uint32_t num_tex_gens = key.num_tex_gens;
  constexpr std::uint32_t kIdentityRow = 60u;
  for (std::uint32_t i = 0; i < std::min(num_tex_gens, kMaxTexGens); ++i) {
    const bool in_b = i >= 4u;  // texgens 4-7: MatrixIndexB
    const std::uint32_t row = ((draw.xf_reg_mask >> (in_b ? 1u : 0u)) & 1ull) != 0ull
                                  ? bits(draw.xf_regs[in_b ? 1u : 0u], 6, in_b ? 6u * (i - 4u) : 6u + 6u * i)
                                  : kIdentityRow;
    // Texgen i's three uniform rows, from matrix memory; one never fully written makes the whole block the identity.
    float(*const block)[4] = c.texmatrices + 3u * i;
    bool ok = row != kIdentityRow;
    const std::uint32_t rows_read = key.tex_gens[i].projection != 0u ? 3u : 2u;
    for (std::uint32_t k = 0; ok && k < rows_read; ++k)
      ok = fetch_xf_row(block[k], draw, row + k);
    if (ok && rows_read == 2u && !fetch_xf_row(block[2], draw, row + 2u)) {  // a written third row is kept as before
      block[2][0] = 0.f; block[2][1] = 0.f; block[2][2] = 1.f; block[2][3] = 0.f;
    }
    if (!ok) {
      set_identity(block);
      if (row != kIdentityRow && counters != nullptr)
        ++counters->unresolved_tex_matrix;
    }
  }
}

// F2: the plan is built in place (a pooled plan after reset_draw_plan, or a fresh one): no copy on the way out.
// BP addresses build_draw_plan never reads (every BP read in this file was listed; the EFB copy path reads its own
// registers separately): copy filter 0x01-0x04 and 0x05, IND_IMASK 0x0F, 0x23-0x24, PE sync / tokens / EFB copy
// and clear setup / copy filter / bounding box 0x44-0x58, texture + TLUT loads, invalidates, perf and field
// registers 0x5A-0x7F, the raw TEV colour pairs 0xE0-0xE7 (planned from their decoded values, kept below), the
// write mask 0xFE and 0xFF. Left out of the key, so a token or a copy setup between two equal states keeps them
// equal.
static bool bp_unread_by_plans(unsigned a) {
  return (a >= 0x01u && a <= 0x05u) || a == 0x0Fu || a == 0x23u || a == 0x24u || (a >= 0x45u && a <= 0x58u) ||
         (a >= 0x5Au && a <= 0x7Fu) || (a >= 0xE0u && a <= 0xE7u) || a >= 0xFEu;
}

void GxCoreState::append_state_bytes(std::vector<std::uint8_t>& out) const {
  const auto put = [&](const void* p, std::size_t n) {
    const auto* b = static_cast<const std::uint8_t*>(p);
    out.insert(out.end(), b, b + n);
  };
  std::uint32_t regs[256];
  std::uint8_t valid[256];
  for (unsigned a = 0; a < 256u; ++a) {
    const bool read = !bp_unread_by_plans(a);
    regs[a] = read ? bp_regs_[a] : 0u;
    valid[a] = read && bp_valid_[a] ? 1u : 0u;
  }
  put(regs, sizeof regs);
  put(valid, sizeof valid);
  put(tev_color_, sizeof tev_color_);
  put(konst_color_, sizeof konst_color_);
  const std::uint32_t vcd[2] = {vcd_lo_, vcd_hi_};
  const bool flags[3] = {vcd_lo_valid_, vcd_hi_valid_, zfreeze_seen_};
  put(vcd, sizeof vcd);
  put(flags, sizeof flags);
  put(vat_, sizeof vat_);
  put(vat_valid_, sizeof vat_valid_);
}

void reset_draw_plan(DrawPlan& plan) {
  // The default state with the buffers' capacity kept (contents cleared): destroy and default-construct in place.
  PlanVertices vertices = std::move(plan.vertices);
  PlanIndices indices = std::move(plan.indices);
  std::vector<DrawPlan::SubDraw> subdraws = std::move(plan.subdraws);
  std::vector<float> palette_rows = std::move(plan.palette_rows);
  plan.~DrawPlan();
  ::new (static_cast<void*>(&plan)) DrawPlan();
  vertices.clear(); indices.clear(); subdraws.clear(); palette_rows.clear();
  plan.vertices = std::move(vertices);
  plan.indices = std::move(indices);
  plan.subdraws = std::move(subdraws);
  plan.palette_rows = std::move(palette_rows);
}

namespace {

// A register field that becomes one byte of a key: the member it fills, its lowest bit, its width.
template <class Key>
struct KeyField {
  std::uint8_t Key::*member;
  std::uint8_t lsb, width;
};

// Every field of `table` from `word`, the fields counted from bit `base`.
template <class Key, std::size_t N>
inline void unpack(Key& key, std::uint32_t word, const KeyField<Key> (&table)[N], std::uint32_t base = 0) {
  for (const KeyField<Key>& f : table)
    key.*f.member = static_cast<std::uint8_t>((word >> (base + f.lsb)) & ((1u << f.width) - 1u));
}

using Tev = TevStageKey;
// TEV colour combiner (BP 0xC0 + 2n): inputs d, c, b, a, then bias, op, clamp, scale, destination.
constexpr KeyField<Tev> kColourCombiner[] = {
    {&Tev::cc_d, 0, 4},      {&Tev::cc_c, 4, 4},      {&Tev::cc_b, 8, 4},     {&Tev::cc_a, 12, 4},
    {&Tev::cc_bias, 16, 2},  {&Tev::cc_op, 18, 1},    {&Tev::cc_clamp, 19, 1}, {&Tev::cc_scale, 20, 2},
    {&Tev::cc_dest, 22, 2}};
// TEV alpha combiner (BP 0xC1 + 2n): swap selects in bits 0-3 (read apart), inputs from bit 4, then as above.
constexpr KeyField<Tev> kAlphaCombiner[] = {
    {&Tev::ac_d, 4, 3},      {&Tev::ac_c, 7, 3},      {&Tev::ac_b, 10, 3},    {&Tev::ac_a, 13, 3},
    {&Tev::ac_bias, 16, 2},  {&Tev::ac_op, 18, 1},    {&Tev::ac_clamp, 19, 1}, {&Tev::ac_scale, 20, 2},
    {&Tev::ac_dest, 22, 2}};
// One stage's half of a TEV order register (BP 0x28 + n / 2, odd stages 12 bits up).
constexpr KeyField<Tev> kTevOrder[] = {
    {&Tev::tevorders_texmap, 0, 3}, {&Tev::tevorders_texcoord, 3, 3}, {&Tev::tevorders_enable, 6, 1},
    {&Tev::tevorders_colorchan, 7, 3}};
// One stage's konst selects (BP 0xF6 + n / 2: even stages from bit 4, odd from bit 14).
constexpr KeyField<Tev> kKonstSelect[] = {{&Tev::ksel_kc, 0, 5}, {&Tev::ksel_ka, 5, 5}};
// Indirect TEV command (BP 0x10 + n).
constexpr KeyField<Tev> kIndirectCommand[] = {
    {&Tev::ind_bt, 0, 2},  {&Tev::ind_fmt, 2, 2},          {&Tev::ind_bias, 4, 3},       {&Tev::ind_bs, 7, 2},
    {&Tev::ind_matrix_index, 9, 2}, {&Tev::ind_matrix_id, 11, 2}, {&Tev::ind_sw, 13, 3}, {&Tev::ind_tw, 16, 3},
    {&Tev::ind_utclod, 19, 1}, {&Tev::ind_addprev, 20, 1}};
// XF colour channel control (0x100E-0x1011); the light mask is put together apart.
constexpr KeyField<LightChanKey> kChannelControl[] = {
    {&LightChanKey::matsource, 0, 1}, {&LightChanKey::enablelighting, 1, 1}, {&LightChanKey::ambsource, 6, 1},
    {&LightChanKey::diffusefunc, 7, 2}, {&LightChanKey::attnfunc, 9, 2}};
// XF texgen info (0x1040 + i) and post-matrix info (0x1050 + i).
constexpr KeyField<TexGenKey> kTexGenInfo[] = {
    {&TexGenKey::projection, 1, 1}, {&TexGenKey::inputform, 2, 1}, {&TexGenKey::texgentype, 4, 3},
    {&TexGenKey::sourcerow, 7, 5},  {&TexGenKey::embosssourceshift, 12, 3}, {&TexGenKey::embosslightshift, 15, 3}};
constexpr KeyField<TexGenKey> kPostMatrixInfo[] = {{&TexGenKey::postmtx_index, 0, 6},
                                                   {&TexGenKey::postmtx_normalize, 8, 1}};
// Alpha test (BP 0xF3): the two compares and their logic.
constexpr KeyField<ShaderKey> kAlphaTest[] = {
    {&ShaderKey::alpha_comp0, 16, 3}, {&ShaderKey::alpha_comp1, 19, 3}, {&ShaderKey::alpha_logic, 22, 2}};
// Z mode (BP 0x40) and blend mode (BP 0x41; the logic op bits are read apart).
constexpr KeyField<PipelineKey> kZMode[] = {
    {&PipelineKey::depth_test, 0, 1}, {&PipelineKey::depth_func, 1, 3}, {&PipelineKey::depth_update, 4, 1}};
constexpr KeyField<PipelineKey> kBlendMode[] = {
    {&PipelineKey::blend_enable, 0, 1}, {&PipelineKey::color_update, 3, 1}, {&PipelineKey::alpha_update, 4, 1},
    {&PipelineKey::dst_factor, 5, 3},   {&PipelineKey::src_factor, 8, 3},   {&PipelineKey::blend_subtract, 11, 1}};

// The four bytes of an RGBA8 word, red on top.
template <class T>
inline void rgba_bytes(std::uint32_t word, T* out, std::uint32_t n = 4) {
  for (std::uint32_t b = 0; b < n; ++b) out[b] = static_cast<T>((word >> (24u - 8u * b)) & 0xFFu);
}

inline float word_bits_as_float(std::uint32_t w) {
  float f;
  std::memcpy(&f, &w, sizeof f);
  return f;
}

}  // namespace

// Field de-jitter memory (see the viewport rule below). It lives here, not in the state: the planning sink copies the
// register state into its per-draw copy at every draw packet, so a memory inside the state would start over on each draw.
// One slot per viewport. A busy fight has more than eight viewports; evicting slot 0 (the old table did that) threw away
// the field camera and the picture started bouncing again until the pair was relearned.
namespace {
float snap_field_y(float y) {
  const float frac = y - std::floor(y);
  if (std::fabs(frac - 0.5f) <= 0.02f) return std::floor(y) + 1.f;  // 453.5 -> 454, 454.5 -> 455
  return y;
}
struct FieldLock {
  float wd = 0, ht = 0, x = 0, hi = 0, lo = 0;
  std::uint64_t stamp = 0;
  bool used = false, seen = false, locked = false;
};
FieldLock g_field_lock[32] = {};
std::uint64_t g_field_stamp = 0;
FieldLock* field_lock_slot(float wd, float ht, float x) {
  FieldLock* free_slot = nullptr;
  FieldLock* cold = &g_field_lock[0];
  for (auto& s : g_field_lock) {
    if (s.used && std::fabs(s.wd - wd) < 0.01f && std::fabs(s.ht - ht) < 0.01f && std::fabs(s.x - x) <= 0.6f) return &s;
    if (!s.used && free_slot == nullptr) free_slot = &s;
    if (s.stamp < cold->stamp) cold = &s;
  }
  FieldLock* s = free_slot != nullptr ? free_slot : cold;
  *s = FieldLock{};
  s->used = true;
  s->wd = wd;
  s->ht = ht;
  s->x = x;
  return s;
}
}  // namespace

void GxCoreState::build_draw_plan_into(DrawPlan& plan, const ar::ConsumedDraw& draw, GapCounters& counters,
                                       DrawCarry carry, PlanGeometry geometry) const {
  CarriedNbt* const cached = carry.attrs;
  ZFreezePlane* const zslope = carry.zslope;
  // A draw that cannot be planned comes back !ok with its reason (nothing for the GPU side), counted as skipped and
  // under `also`; a finished plan is marked ok at the very end.
  const auto give_up = [&](GapCounters::Tally* also, const char* why) {
    if (also != nullptr) ++*also;
    ++counters.draws_skipped;
    plan.skip_reason = why;
    plan.ok = false;
  };
  // The texture of a single-texture draw: the texmap of the first enabled TEV order that is bound, not whichever map
  // was bound last (often an unrelated palette).
  ar::ConsumedTexture primary_texture = draw.texture;
  if (bp_valid_[0xC0u]) {
    const unsigned stages = std::min<unsigned>(bits(bp_regs_[0], 4, 10) + 1u, kMaxTevStages);
    for (unsigned n = 0; n < stages; ++n) {
      const std::uint32_t order = bp_regs_[0x28u + n / 2u] >> ((n & 1u) * 12u);  // this stage's 12 bits
      if ((order & 0x40u) != 0u && draw.textures[order & 7u].valid) {
        primary_texture = draw.textures[order & 7u];
        break;
      }
    }
  }
  if (draw.cull_all) {
    plan.culled = true;
    return give_up(&counters.cull_all_draws, "cull-all state");
  }
  // both VCD halves and all three VAT groups of the draw's format written
  if (!vcd_lo_valid_ || !vcd_hi_valid_ || draw.vtx_fmt >= 8u || vat_valid_[draw.vtx_fmt] != 7u)
    return give_up(&counters.missing_vcd, "VCD/VAT not yet seen");
  if ((draw.transform_flags & ar::kDrawTransformProjectionValid) == 0u)
    return give_up(&counters.vertex_decode_failures, "projection never captured");
  if (draw.vertex_payload.empty()) return give_up(&counters.vertex_decode_failures, "draw carried no payload");
  // GEN_MODE (BP 0x00): texgens bits 0-3, colour channels 4-6, flat shading 8, TEV stages - 1 10-13, cull mode 14-15
  // (none / back / front / all), indirect stages 16-18, z-freeze 19.
  const std::uint32_t gen_mode = bp_regs_[0x00];
  const std::uint32_t prim_op = draw.primitive & 0xF8u;
  const bool is_line_point = prim_op >= 0xA8u;  // lines, line strips, points
  const std::uint32_t cull = bits(gen_mode, 2, 14);
  if (static_cast<CullMode>(cull) == CullMode::All) {
    plan.culled = true;
    return give_up(&counters.cull_all_draws, "genMode culls all");
  }
  // an alpha test other than always-pass on a draw without TEV (the simple fragment path has none)
  if (bp_valid_[0xF3] && !bp_valid_[0xC0u] && (bp_regs_[0xF3] & 0x3F0000u) != 0x3F0000u)
    ++counters.alpha_compare_ignored;
  WalkLayout walk;  // the payload layout of this draw's vertices (VCD and the format's VAT groups)
  if (!derive_walk(walk, vcd_lo_, vcd_hi_, vat_[draw.vtx_fmt]))
    return give_up(&counters.vertex_decode_failures, "VCD/VAT walk underivable");
  if (walk.vertex_size != draw.vertex_size)
    return give_up(&counters.vertex_decode_failures, "walk stride != frontend stride");

  // ---- Shader key: vertex format, texgens, lighting -------------------------------------------------------------
  PipelineKey& pipe = plan.pipeline;
  ShaderKey& key = pipe.shader;
  // xf_regs[i] is XF register 0x1018 + i (matrix indices, numTexGens 0x103F, texgen info 0x1040-0x1047, post-matrix
  // info 0x1050-0x1057), present where its mask bit is set; chan_regs the XF 0x1009 run (count, ambient 0/1,
  // material 0/1, channel controls colour 0, colour 1, alpha 0, alpha 1).
  const auto xf_reg = [&](std::uint32_t i, std::uint32_t* out) {
    if (((draw.xf_reg_mask >> i) & 1ull) == 0ull) return false;
    *out = draw.xf_regs[i];
    return true;
  };
  key.flat_shading = static_cast<std::uint8_t>((gen_mode >> 8) & 1u);
  const auto chan_has = [mask = draw.chan_reg_mask](std::uint32_t slot) { return (mask >> slot & 1u) != 0u; };
  // what the vertex format carries (normal, binormal and tangent travel as one GX attribute)
  key.uv_mask = walk.uv_mask;
  key.tex_mtx_idx_mask = walk.tex_mtx_idx_mask;
  key.has_vertex_normal = walk.has_normal;
  key.has_vertex_binormal = key.has_vertex_tangent = walk.has_nbt;
  key.has_color0 = walk.has_color[0];
  key.has_color1 = walk.has_color[1];
  key.has_tex_mtx_idx = walk.has_tex_mtx_idx;
  key.has_pos_mtx_idx = walk.has_pos_mtx_idx;
  // texgen count: XF numTexGens (low nibble) once written, else GEN_MODE's low nibble; past kMaxTexGens counted, cut
  std::uint32_t texgens_wanted = gen_mode;
  (void)xf_reg(0x27u, &texgens_wanted);
  texgens_wanted &= 15u;
  if (texgens_wanted > kMaxTexGens) ++counters.unsupported_texgen;
  key.num_tex_gens = static_cast<std::uint8_t>(std::min<std::uint32_t>(texgens_wanted, kMaxTexGens));
  const std::uint32_t num_tex_gens = key.num_tex_gens;

  // Lighting: the four channel controls; only captured ones describe a channel (lights 0-3 in bits 2-5, 4-7 in 11-14).
  bool any_lit = false;
  for (std::uint32_t j = 0; j < 4u; ++j) {
    if (!chan_has(5u + j)) continue;
    const std::uint32_t control = draw.chan_regs[5u + j];
    LightChanKey& ch = key.litchan[j];
    unpack(ch, control, kChannelControl);
    ch.light_mask = ch.enablelighting == 0u ? std::uint8_t{0}
                                            : static_cast<std::uint8_t>(bits(control, 4, 2) | bits(control, 4, 11) << 4);
    key.chan_captured_mask = static_cast<std::uint8_t>(key.chan_captured_mask | 1u << j);
    any_lit |= ch.enablelighting != 0u;
  }
  // colour channel count (XF 0x1009 bits 0-1, at most 2); titles always set it, so 2 when not captured
  key.num_color_chans =
      chan_has(0u) ? static_cast<std::uint8_t>(std::min<std::uint32_t>(draw.chan_regs[0] & 3u, 2u)) : std::uint8_t{2};
  key.lit_valid = any_lit ? 1u : 0u;
  if (!any_lit) {
    if (walk.has_normal) ++counters.normals_ignored;
    if (chan_has(5u) && (draw.chan_regs[5] & 2u) != 0u) ++counters.lighting_ignored;  // colour 0 asks, draw unlit
  }
  key.dualtex_enabled = draw.dualtex_valid && (draw.dualtex_info & 1u) != 0u ? 1u : 0u;  // XF 0x1012 bit 0

  // Texgens: a texgen without its info register reads texcoord i.
  for (std::uint32_t i = 0; i < num_tex_gens; ++i) {
    TexGenKey& tg = key.tex_gens[i];
    tg.enabled = 1u;
    std::uint32_t word = 0;
    if (xf_reg(0x28u + i, &word))
      unpack(tg, word, kTexGenInfo);
    else
      tg.sourcerow = static_cast<std::uint8_t>(static_cast<std::uint32_t>(TexSourceRow::Tex0) + i);
    if (xf_reg(0x38u + i, &word)) unpack(tg, word, kPostMatrixInfo);
    if (!walk.has_nbt && tg.texgentype == static_cast<std::uint8_t>(TexGenType::EmbossMap))
      ++counters.unsupported_texgen;  // emboss needs the vertex binormal / tangent
  }

  // ---- The texture of the no-TEV path / of the single texmap -------------------------------------------------------
  if (primary_texture.valid && primary_texture.format >= 8u && primary_texture.format <= 10u)
    ++counters.tlut_texture;  // colour-indexed: C4, C8, C14X2
  key.textured = primary_texture.valid && primary_texture.resolved && num_tex_gens > 0u && primary_texture.width > 0u &&
                         primary_texture.height > 0u
                     ? 1u
                     : 0u;

  // ---- TEV --------------------------------------------------------------------------------------------------------
  // Swap table k: R, G in BP 0xF6 + 2k bits 0-1 / 2-3, B, A in 0xF7 + 2k. RAS1_IREF (BP 0x27): per indirect stage i
  // the texmap in bits 6i to 6i+2 and the texcoord above it. Without a write to stage 0's colour combiner the draw
  // takes the simple fragment path (TEV off).
  const std::uint32_t genmode_ind_stages = std::min<std::uint32_t>(bits(gen_mode, 3, 16), 4u);
  if (bp_valid_[0xC0u]) {
    key.tev_valid = 1u;
    const std::uint32_t wanted = 1u + bits(gen_mode, 4, 10);  // GEN_MODE holds the stage count less one
    const std::uint32_t kept = std::min<std::uint32_t>(wanted, kMaxTevStages);
    counters.tev_stages_over += wanted - kept;
    key.num_tev_stages = static_cast<std::uint8_t>(kept);
    key.num_ind_stages = static_cast<std::uint8_t>(genmode_ind_stages);
    std::uint8_t swap[4][4];
    for (std::uint32_t k = 0; k < 4u; ++k)
      for (std::uint32_t c = 0; c < 4u; ++c)
        swap[k][c] = static_cast<std::uint8_t>((bp_regs_[0xF6u + 2u * k + c / 2u] >> (2u * (c & 1u))) & 3u);
    std::uint32_t ind_used = 0;
    for (std::uint32_t n = 0; n < kept; ++n) {
      TevStageKey& st = key.tev_stages[n];
      const std::uint32_t alpha = bp_regs_[0xC1u + 2u * n];
      unpack(st, bp_regs_[0xC0u + 2u * n], kColourCombiner);
      unpack(st, alpha, kAlphaCombiner);
      std::memcpy(st.ras_swap, swap[alpha & 3u], 4);
      std::memcpy(st.tex_swap, swap[(alpha >> 2) & 3u], 4);
      unpack(st, bp_regs_[0x28u + n / 2u], kTevOrder, (n & 1u) * 12u);
      unpack(st, bp_regs_[0xF6u + n / 2u], kKonstSelect, (n & 1u) != 0u ? 14u : 4u);
      unpack(st, bp_valid_[0x10u + n] ? bp_regs_[0x10u + n] : 0u, kIndirectCommand);
      st.ind_active = st.ind_bs != 0u || st.ind_matrix_index != 0u ? 1u : 0u;
      if (st.ind_active != 0u && st.ind_bt < genmode_ind_stages) ind_used |= 1u << st.ind_bt;
    }
    key.n_indirect_stages_used = static_cast<std::uint8_t>(ind_used);
    // RAS1_IREF, six bits a stage (all four go in the key)
    for (std::uint32_t i = 0, ref = bp_valid_[0x27] ? bp_regs_[0x27] : 0u; i < 4u; ++i, ref >>= 6) {
      key.ind_texcoord[i] = static_cast<std::uint8_t>(ref >> 3 & 7u);
      key.ind_texmap[i] = static_cast<std::uint8_t>(ref & 7u);
    }
    if (bp_valid_[0xF3]) unpack(key, bp_regs_[0xF3], kAlphaTest);  // otherwise both compares stay Always
  } else if (genmode_ind_stages != 0u) {
    ++counters.indirect_ignored;  // the simple path has no indirect texturing
  }

  // ---- Fixed function: cull, depth, blend, logic op, PE control ----------------------------------------------------
  pipe.cull_mode = static_cast<std::uint8_t>(cull);
  unpack(pipe, bp_valid_[0x40] ? bp_regs_[0x40] : 0x17u, kZMode);  // unwritten: test on, LEQUAL, update on
  const std::uint32_t blend_mode = bp_valid_[0x41] ? bp_regs_[0x41] : 0u;
  unpack(pipe, blend_mode, kBlendMode);
  const LogicOp logic_op = static_cast<LogicOp>((blend_mode >> 12) & 0xFu);
  PeModeBits pe{};  // pixel format, z format, early z; unwritten: RGB8_Z24 with late z
  decode_pe_control(bp_regs_[0x43], bp_valid_[0x43], &pe);
  counters.efb_format_defaulted += pe.valid ? 0u : 1u;
  plan.pe_control_valid = pe.valid;
  plan.early_ztest = pe.early_ztest;
  plan.efb_z_format = pe.z_format;
  plan.efb_pixel_format = key.efb_pixel_format = pe.pixel_format;
  key.zfreeze = static_cast<std::uint8_t>(bits(gen_mode, 1, 19));
  const bool rgba6 = pe.pixel_format == static_cast<std::uint8_t>(PixelFormat::RGBA6_Z24);
  key.rgba6_format = rgba6 ? 1u : 0u;
  key.dither = rgba6 && (blend_mode & 4u) != 0u ? 1u : 0u;
  // constant destination alpha (BP 0x42 bit 8) needs alpha updates and an EFB with alpha
  key.use_dst_alpha = rgba6 && pipe.alpha_update != 0u && bp_valid_[0x42] && (bp_regs_[0x42] & 0x100u) != 0u ? 1u : 0u;
  // The logic op (only while blending is off): NoOp writes nothing but a constant destination alpha; the others are
  // fixed-function blending, helped by the fragment shader where blending cannot give them. The key always carries
  // the programmed mode.
  pipe.logic_op_mode = static_cast<std::uint8_t>(logic_op);
  if ((blend_mode & 2u) != 0u && pipe.blend_enable == 0u) {
    if (logic_op != LogicOp::NoOp) {
      pipe.logic_op_enable = 1u;
      blend_for_logic_op(logic_op, &pipe);
      counters.logic_op_approx += logic_op_approx_is_exact(logic_op) ? 0u : 1u;
      if (logic_op_approx_wants_shader_help(logic_op)) {
        key.logic_op_mode = static_cast<std::uint8_t>(logic_op);
        key.logic_op_shader = 1u;
      }
    } else {
      pipe.logic_op_enable = 0u;
      pipe.color_update = 0u;
      if (key.use_dst_alpha == 0u) pipe.alpha_update = 0u;
    }
  }
  // where the depth test runs: the alpha test is undecided unless both compares are Always
  constexpr std::uint8_t kAlways = static_cast<std::uint8_t>(CompareMode::Always);
  const bool alpha_undecided = key.alpha_comp0 != kAlways || key.alpha_comp1 != kAlways;
  const bool depth_tested = pipe.depth_test != 0u, frozen_z = key.zfreeze != 0u;
  const EmulatedZ ztest = compute_emulated_z(depth_tested, pe.early_ztest != 0u, alpha_undecided, frozen_z);
  key.ztest = static_cast<std::uint8_t>(ztest);
  // z texture: BP 0xF5 format bits 0-1, op 2-3; bias BP 0xF4 (24 bits); both 0 when unwritten
  const std::uint32_t ztex_word = bp_valid_[0xF5] ? bp_regs_[0xF5] : 0u;
  key.ztex_op = static_cast<std::uint8_t>(bits(ztex_word, 2, 2));
  const auto ztex_op = static_cast<ZTexOp>(key.ztex_op);
  auto& zbias = plan.pixel_constants.zbias;  // [0]: the z texture format (a ZTexFormat value); [1][3]: the bias
  if (ztex_op != ZTexOp::Disabled) {
    pack_zbias_format(bits(ztex_word, 2, 0), zbias[0]);
    zbias[1][3] = bp_valid_[0xF4] ? static_cast<std::int32_t>(bits(bp_regs_[0xF4], 24, 0)) : 0;
  }
  const bool depth_per_pixel = compute_per_pixel_depth(depth_tested, ztest, frozen_z, key.ztex_op);
  key.per_pixel_depth = depth_per_pixel ? 1u : 0u;

  // Stylized looks: tags read from the finished key (NIMBUS_CEL / NIMBUS_AFX or the menu; nothing when both are 0).
  if (window_adjustments_) {
    // Cel shading (NIMBUS_CEL=N, off by default; CELSHADE_STATUS.md). Tags "character" draws: skinned (per-vertex
    // PNMTXIDX), lit with normals, perspective, z-update on, smooth shading, blending off or plain alpha
    // (SrcAlpha/InvSrcAlpha: Sagas alpha-blends almost everything; additive and multiplicative effects stay out).
    // A pure function of the plan, so batching (same pipeline) never mixes tagged and untagged draws.
    const std::uint8_t cel_mode = stylize_cel_mode();
    if (cel_mode != 0u && character_draw(pipe, draw.projection_type == 0u))
      key.litchan[0].cel = cel_mode == 9u ? 9u : std::uint8_t(kStyleRevision | (cel_mode & 0x0fu));
    const std::uint8_t afx_mode = stylize_afx_mode();
    if (afx_mode != 0u && !key.litchan[0].cel) {
      const EffectRole role = effect_draw(pipe, draw.projection_type == 0u);
      if (role != EffectRole::None)
        key.litchan[1].cel = effect_tag(afx_mode == 9u ? EffectRole::Debug : role, pipe);
    }
    static const bool cel_probe = NIMBUS_DEVENV("NIMBUS_CEL_PROBE") != nullptr;   // once: getenv per draw was 1% of the GX thread
    if (cel_mode == 0u && cel_probe) {
      static std::atomic<int> shown{0};
      for (std::uint32_t c = 0; c < 4u; ++c)
        if (key.litchan[c].cel != 0u && shown.fetch_add(1) < 8)
          std::fprintf(stderr, "[gxcore] NIMBUS_CEL_PROBE: chan %u tag 0x%02x palette %u lit %u pnmtx %u\n", c,
                       key.litchan[c].cel, key.litchan[c].matrix_palette, key.lit_valid, key.has_pos_mtx_idx);
    }
  }

  // ---- The draw's own geometry --------------------------------------------------------------------------------------
  // F1 state-only plan (PlanGeometry::Deferred): no indices or vertices here; the caller defers the primitive,
  // under the same payload-size rule defer_draw_geometry applies. Without vertices the N/B/T advance, the z-slope
  // capture and the flat-shading rotation below do nothing (defer_draw_geometry does them for this draw).
  // A complete vertex record can be part of a draw too short to assemble
  // even one primitive. Still decode it and carry its normal attributes.
  plan.field_mask = bp_valid_[0x44] ? std::uint8_t(bp_regs_[0x44] & 3u) : 3u;
  const bool incomplete =
      (prim_op == 0x80u && draw.vertex_count < 4u) ||
      ((prim_op == 0x90u || prim_op == 0x98u || prim_op == 0xA0u) && draw.vertex_count < 3u) ||
      ((prim_op == 0xA8u || prim_op == 0xB0u) && draw.vertex_count < 2u);
  const bool defer = geometry == PlanGeometry::Deferred && !is_line_point && !incomplete &&
                     static_cast<std::uint64_t>(walk.vertex_size) * draw.vertex_count ==
                         draw.vertex_payload.size();
  // F1b (PlanGeometry::Compact): decode straight into the compact layout instead of fixed + repack.
  const bool compact_now = geometry == PlanGeometry::Compact && !is_line_point;
  float compact_last_nbt[9]{};  // the last vertex's N/T/B (CompactVertexSink keeps them for the cross-draw cache)
  if (!is_line_point && !incomplete &&
      append_topology_indices(static_cast<ar::GxPrimitive>(prim_op), 0u,
                              static_cast<std::uint16_t>(draw.vertex_count), defer ? nullptr : &plan.indices) == 0u)
    return give_up(&counters.vertex_decode_failures, "unknown primitive topology");
  // (A state-only plan's vertex layout is set by the sink: PlanningSink::submit_direct_draw.)
  plan.vertex_count = defer ? 0u : draw.vertex_count;
  if (!defer) {
  ArrayView arrays[16]{};
  for (std::uint32_t i = 0; i < draw.array_input_count && i < 16u; ++i) {
    const ar::ConsumedArrayInput& a = draw.arrays[i];
    // The first binding of an attribute wins.
    if (a.attr < 16u && arrays[a.attr].data == nullptr && a.resolved &&
        a.host_data != nullptr)
      arrays[a.attr] = {static_cast<const std::uint8_t*>(a.host_data),
                        a.host_available, a.stride};
  }
  const bool byte_dequant = bits(vat_[draw.vtx_fmt][0], 1, 30) != 0u;
  const char* reason = nullptr;
  if (compact_now) {
    // The layout compact_plan_vertices would give: it depends on key fields final at this point (the z-slope
    // block below changes only zfreeze/per_pixel_depth, which the layout ignores).
    const CompactVertexLayout layout = compact_vertex_layout(key);
    plan.vertices.assign(static_cast<std::size_t>(draw.vertex_count) * (layout.stride / 4u), 0.f);
    std::uint8_t* const dst = reinterpret_cast<std::uint8_t*>(plan.vertices.data());
    // (Zero-filled here; a per-format decoder overwrites every byte of every vertex anyway.)
    // The per-format decoder when this walk has one (as on the decode thread; same bytes as the sink below). The
    // cross-draw cache needs the last vertex's N/T/B, which the sink keeps: decode just that vertex for it.
    static thread_local DecodeScratch spec_scratch;
    const CompactDecodeFn spec = find_compact_spec(walk);
    if (spec != nullptr && spec(walk, byte_dequant, draw.vertex_payload.data(), draw.vertex_payload.size(),
                                draw.vertex_count, draw.current_pn_matrix, arrays, layout, dst, spec_scratch)) {
      if (walk.has_normal || walk.has_nbt) {
        struct LastNbt {
          float nbt_[9]{};
          void begin(std::uint32_t) {}
          void pos(std::uint32_t, float) {}
          void color(std::uint32_t, const std::uint8_t*) {}
          void tex(std::uint32_t, float, float) {}
          void nbt(std::uint32_t off, const float f[3]) {
            std::memcpy(off == kVertexNormalOffset ? nbt_ : off == kVertexTangentOffset ? nbt_ + 3 : nbt_ + 6, f, 12);
          }
          void end(std::uint32_t, const std::uint32_t*) {}
        } last;
        const std::size_t vs = walk.vertex_size;
        reason = decode_vertices(walk, byte_dequant, draw.vertex_payload.data() + (draw.vertex_count - 1u) * vs, vs,
                                 1u, draw.current_pn_matrix, arrays, last);
        std::memcpy(compact_last_nbt, last.nbt_, sizeof compact_last_nbt);
      }
    } else {
      if (spec != nullptr)  // it may have written part of the draw: the sink decodes from zeroed vertices as before
        std::memset(dst, 0, plan.vertices.size() * sizeof(float));
      CompactVertexSink sink{layout, dst};
      reason = decode_vertices(walk, byte_dequant, draw.vertex_payload.data(),
                               draw.vertex_payload.size(), draw.vertex_count, draw.current_pn_matrix, arrays, sink);
      std::memcpy(compact_last_nbt, sink.last_nbt, sizeof compact_last_nbt);
    }
    plan.compact_vertices = true;
    plan.vertex_stride = layout.stride;
  } else {
    plan.vertices.assign(static_cast<std::size_t>(draw.vertex_count) * kVertexFloats, 0.f);
    // (The fixed layout is the plan's default: compact_vertices false, kVertexStrideBytes per vertex.)
    FixedVertexSink fixed_sink{plan.vertices.data()};
    reason = decode_vertices(walk, byte_dequant, draw.vertex_payload.data(), draw.vertex_payload.size(),
                             draw.vertex_count, draw.current_pn_matrix, arrays, fixed_sink);
  }
  if (reason != nullptr) return give_up(&counters.vertex_decode_failures, reason);
  }  // !defer
  // ---- Vertex shader constants: matrices, lights, projection, texgens, viewport -----------------------------------
  auto& c = plan.constants;
  // A format without PNMTXIDX uses XF MatrixIndexA's position row when it was captured; rows past the ten aligned
  // SDK matrices must have every selected word captured.
  if (!walk.has_pos_mtx_idx && (draw.xf_reg_mask & 1ull) != 0ull) {
    const std::uint32_t row = draw.xf_regs[0] & 0x3fu;
    if (row > 60u) return give_up(nullptr, "raw XF position selector exceeds captured three-row bank");
    float selected[4];
    if (row >= 30u || row % 3u != 0u)
      for (std::uint32_t k = 0; k < 3u; ++k)
        if (!fetch_xf_row(selected, draw, row + k))
          return give_up(nullptr, "raw XF position selector references uncaptured matrix words");
  }
  load_matrix_constants(c, draw);
  // Lights (16 XF words each): word 3 colour RGBA8, 4-6 angle attenuation, 7-9 distance attenuation, 10-12
  // position, 13-15 direction (raw IEEE words). Loaded for lit draws.
  if (key.lit_valid != 0u)
    for (std::uint32_t l = 0; l < 8u; ++l) {
      const std::uint32_t* words = draw.light_words[l];
      GpuLight& light = c.lights[l];
      rgba_bytes(words[3], light.color);
      for (std::uint32_t k = 0; k < 3u; ++k) {
        light.cosatt[k] = word_bits_as_float(words[4u + k]);
        light.distatt[k] = word_bits_as_float(words[7u + k]);
        light.pos[k] = word_bits_as_float(words[10u + k]);
        light.dir[k] = word_bits_as_float(words[13u + k]);
      }
    }
  // ambient 0 / 1 and material 0 / 1 (chan_regs 1-4; 0 when not captured) for a fully lit colour channel 0 or 1
  if (channel_lit_path(key, 0u) || channel_lit_path(key, 1u))
    for (std::uint32_t m = 0; m < 4u; ++m) rgba_bytes(chan_has(1u + m) ? draw.chan_regs[1u + m] : 0u, c.materials[m]);
  pack_projection_matrix(draw.projection_type, draw.projection, c.projection);
  const bool viewport_known = (draw.transform_flags & ar::kDrawTransformViewportValid) != 0u;
  if (window_adjustments_ && draw.projection_type == 0u && viewport_known) vote_widescreen(draw.projection, draw.viewport);
  load_texgen_matrices(c, key, draw, &counters);
  // Dual texture transform: the 64 post-matrix rows, and a check that every regular texgen's three rows (from its
  // 6-bit base, wrapping at 64) were written whole.
  if (key.dualtex_enabled != 0u) {
    static_assert(sizeof c.posttransformmatrices == sizeof draw.post_matrices);
    std::memcpy(c.posttransformmatrices, draw.post_matrices, sizeof c.posttransformmatrices);
    for (const TexGenKey& tg : std::span(key.tex_gens, key.num_tex_gens)) {
      if (tg.texgentype != static_cast<std::uint8_t>(TexGenType::Regular)) continue;  // no post stage
      const auto row_whole = [&](std::uint32_t k) { return draw.post_matrix_word_mask[(tg.postmtx_index + k) & 63u] == 0xFu; };
      if (!row_whole(0) || !row_whole(1) || !row_whole(2)) ++counters.postmtx_ignored;
    }
  }
  // Viewport (XF 0x101A-0x101F: wd, ht, zRange, xOrig, yOrig, farZ) and its EFB offset (BP 0x59, 9 bits each, x2).
  // GC depth ranges outside the GPU's [0, 1] are remapped by the vertex shader, as is any z texture under late z.
  plan.viewport_valid = viewport_known;
  if (viewport_known) {
    std::copy(std::begin(draw.viewport), std::end(draw.viewport), plan.viewport);
    // Field rendering (Budokai 1 and 2: a 224-line field drawn per VI field into an EFB copied at that height): the game
    // jitters its viewport by half a line on every other field (yOrig - 0.5 through GXSetViewportJitter) so the two
    // fields interleave on an interlaced television. The host presents every field as a whole picture, so the jitter
    // is a bounce at 60 Hz. Two cancellations, both only while the display copy is a field (at most 300 lines). A
    // full-height game (Sagas: 480-line copies) is never touched.
    // 1. A half-integer origin is raised half a line. Budokai 2 alternates 453.5 and 454; both land on 454. This is
    //    the v5zk/v5zm rule. v5zn removed it and the bounce came back whenever the pair memory below was not held.
    // 2. Budokai 1 alternates 454.5 and 454. The raise turns that into 455 and 454. Once both have been seen, later
    //    fields stay on the higher line until the origin leaves the pair (a pan or a cut: the old value does not
    //    come back). The hold does not expire after a few copies and is not cleared by another draw in the same field.
    const std::uint32_t copy_h = bp_valid_[0x4A] ? (((bp_regs_[0x4A] >> 10) & 0x3FFu) + 1u) : 0u;
    const bool latched_field = field_lines_ != 0u && field_lines_ <= 300u;
    const bool latched_tall = field_lines_ > 300u;
    const bool current_field = copy_h != 0u && copy_h <= 300u;
    if (window_adjustments_ && (latched_field || (current_field && !latched_tall))) {
      const float y = snap_field_y(plan.viewport[4]);
      FieldLock* m = field_lock_slot(plan.viewport[0], plan.viewport[1], plan.viewport[3]);
      m->stamp = ++g_field_stamp;
      const auto same = [](float a, float b) { return std::fabs(a - b) <= 0.02f; };
      if (!m->locked) {
        if (m->seen && !same(y, m->hi) && std::fabs(y - m->hi) <= 1.f) {
          m->lo = std::min(y, m->hi);
          m->hi = std::max(y, m->hi);
          m->locked = true;
        } else {
          m->hi = m->lo = y;
          m->seen = true;
        }
      } else if (!same(y, m->hi) && !same(y, m->lo)) {
        m->hi = m->lo = y;
        m->locked = false;
        m->seen = true;
      }
      plan.viewport[4] = m->locked ? m->hi : y;
    }
    if (bp_valid_[0x59])
      for (std::uint32_t a = 0; a < 2u; ++a)
        plan.viewport_offset[a] = static_cast<float>(((bp_regs_[0x59] >> (10u * a)) & 0x1FFu) * 2u);
    plan.vertex_depth_range =
        use_vertex_depth_range(plan.viewport[2], plan.viewport[5], ztex_op != ZTexOp::Disabled && plan.early_ztest == 0u);
  }
  if (plan.viewport_valid) {
    pack_viewport_constants(plan.viewport, plan.vertex_depth_range, c.pixelcentercorrection, c.viewport_size);
  } else {
    static constexpr float kNoCorrection[4] = {0.f, 0.f, 1.f, 0.f};
    std::memcpy(c.pixelcentercorrection, kNoCorrection, sizeof kNoCorrection);
  }
  // Scissor (BP 0x20 top-left, 0x21 bottom-right, 0x59 offset; unwritten reads 0): EFB rectangles, several when the
  // box wraps.
  plan.scissor_valid = bp_valid_[0x20] && bp_valid_[0x21];
  counters.scissor_defaulted += plan.scissor_valid ? 0u : 1u;
  const std::uint32_t scissor_tl = bp_valid_[0x20] ? bp_regs_[0x20] : 0u, scissor_br = bp_valid_[0x21] ? bp_regs_[0x21] : 0u;
  const std::uint32_t max_rects = static_cast<std::uint32_t>(std::size(plan.scissor_rects));
  plan.scissor_rect_count = static_cast<std::uint8_t>(
      scissor_rects_from_bp(scissor_tl, scissor_br, bp_valid_[0x59] ? bp_regs_[0x59] : 0u, plan.scissor_rects, max_rects));
  counters.scissor_multi_rect += plan.scissor_rect_count > 1u ? 1u : 0u;

  // ---- Textures ---------------------------------------------------------------------------------------------------
  if (key.textured != 0u) {
    plan.primary = plan_texture(primary_texture, true);  // its sampler is set below with the per-map ones
    // Samplers of every texmap the draw reads (TX_SETMODE0 / 1 of the map); a MODE0 never written gives the
    // hardware-zero sampler (clamp, nearest, no mips), counted.
    const std::uint32_t used = used_texmap_mask(key);  // a textured key reads at least one map
    const std::uint32_t used_count = texmap_popcount(used);
    const auto map_sampler = [&](std::uint32_t t) {
      const std::uint8_t m0 = tex_mode0_reg(t), m1 = tex_mode1_reg(t);
      counters.sampler_defaulted += bp_valid_[m0] ? 0u : 1u;
      return sampler_from_modes(bp_valid_[m0] ? bp_regs_[m0] : 0u, bp_valid_[m1] ? bp_regs_[m1] : 0u,
                                bp_valid_[m0] || bp_valid_[m1]);
    };
    for (std::uint32_t t = 0; t < kMaxTexGens; ++t)
      if ((used >> t) & 1u) plan.samplers[t] = map_sampler(t);
    // TMEM residency of every used map from TX_SETIMAGE1 (even bank) / TX_SETIMAGE2 (odd bank), with the bound
    // texture's size as the bind's fit size: map 0 or a lone map takes the primary texture, with several maps each
    // map's own bound texture replaces it. RGBA8 (format 6) fills both banks.
    {
      TmemMap maps[kMaxTexGens]{};
      for (std::uint32_t rest = used; rest != 0u; rest &= rest - 1u) {
        const std::uint32_t t = static_cast<std::uint32_t>(std::countr_zero(rest));
        const ar::ConsumedTexture* fit = t == 0u || used_count == 1u ? &primary_texture : nullptr;
        if (used_count > 1u && draw.textures[t].valid) fit = &draw.textures[t];
        const std::uint8_t r1 = tex_image1_reg(t), r2 = tex_image2_reg(t);
        TmemMap& m = maps[t];
        m.image1_written = bp_valid_[r1];
        m.image2_written = bp_valid_[r2];
        m.image1 = m.image1_written ? bp_regs_[r1] : 0u;
        m.image2 = m.image2_written ? bp_regs_[r2] : 0u;
        m.fit_w = fit != nullptr ? fit->width : 0u;
        m.fit_h = fit != nullptr ? fit->height : 0u;
        m.rgba8 = fit != nullptr && fit->format == 6u;
        m.mipmapped = plan.samplers[t].mip_count > 1u;
      }
      plan_tmem_residency(maps, used, plan.tmem);
      for (std::uint32_t rest = used; rest != 0u; rest &= rest - 1u) {
        const PlanTmemUnit& unit = plan.tmem[std::countr_zero(rest)];
        counters.tmem_manual += unit.cache_manually_managed ? 1u : 0u;
        if (unit.valid) counters.tmem_not_cached += unit.state != 2u ? 1u : 0u;  // 2: cached
      }
    }
    // The flat sampler: the lone used map's, else map 0's (decoded for it alone when map 0 is not read).
    const std::uint32_t primary_unit = used_count == 1u ? static_cast<std::uint32_t>(std::countr_zero(used)) : 0u;
    plan.primary.sampler = ((used >> primary_unit) & 1u) ? plan.samplers[primary_unit] : map_sampler(primary_unit);
    // TEV reading two or more maps (video frames: Y, U, V on maps 0-2): a record per used map; with one map the flat
    // fields are the source of truth and texmap_mask stays 0.
    if (used_count > 1u) {
      plan.texmap_mask = used;
      for (std::uint32_t rest = used; rest != 0u; rest &= rest - 1u) {
        const std::uint32_t t = static_cast<std::uint32_t>(std::countr_zero(rest));
        const ar::ConsumedTexture& bound = draw.textures[t];
        const bool sampled = bound.valid && bound.resolved && bound.width > 0u && bound.height > 0u;
        counters.tev_multi_texmap += sampled ? 0u : 1u;
        plan.textures[t] = plan_texture(bound, sampled);  // filled member by member either way
        plan.textures[t].sampler = plan.samplers[t];
      }
    }
  }

  // ---- Pixel shader constants -------------------------------------------------------------------------------------
  PixelShaderConstants& px = plan.pixel_constants;
  // TEV colour registers (PREV, REG0-2) and konst colours (K0-K3), decoded from BP 0xE0-0xE7 by the state mirror.
  std::memcpy(px.colors, tev_color_, sizeof px.colors);
  std::memcpy(px.kcolors, konst_color_, sizeof px.kcolors);
  pack_alpha_ref(bp_regs_[0xF3], bp_valid_[0xF3], bp_regs_[0x42], bp_valid_[0x42], px.alpha_ref);
  const auto bp_or_zero = [this](std::uint32_t reg) { return bp_valid_[reg] ? bp_regs_[reg] : 0u; };
  // indirect texcoord scales (RAS1_SS0 / SS1, BP 0x25 / 0x26): S and T of two indirect stages, 4 bits each
  for (std::uint32_t r = 0; r < 2u; ++r)
    for (std::uint32_t k = 0; k < 4u; ++k)
      px.indtexscale[r][k] = static_cast<std::int32_t>((bp_or_zero(0x25u + r) >> (4u * k)) & 15u);
  // Indirect matrices 0-2 (BP 0x06 + 3m .. 0x08 + 3m): each word two signed S0.10 elements (bits 0-10, 11-21) and part
  // of the 5-bit scale exponent (bits 22-23, the third word bit 22). [ma mc me; mb md mf] as two rows, w = 17 - exp.
  for (std::uint32_t m = 0; m < 3u; ++m) {
    std::int32_t* rows[2] = {px.indtexmtx[2u * m], px.indtexmtx[2u * m + 1u]};
    const std::uint32_t words[3] = {bp_or_zero(0x06u + 3u * m), bp_or_zero(0x07u + 3u * m), bp_or_zero(0x08u + 3u * m)};
    for (std::uint32_t r = 0; r < 2u; ++r)  // row r: the 11-bit elements at bit 11r of each word, sign from bit 10
      for (std::uint32_t col = 0; col < 3u; ++col)
        rows[r][col] = static_cast<std::int32_t>(bits(words[col], 11, 11u * r) << 21) >> 21;
    const std::uint32_t exponent = bits(words[0], 2, 22) | bits(words[1], 2, 22) << 2 | bits(words[2], 1, 22) << 4;
    rows[0][3] = rows[1][3] = 17 - static_cast<std::int32_t>(exponent);
  }
  // Texcoord scales (SU_SSIZE 0x30 + 2i / SU_TSIZE 0x31 + 2i) and sizes: texdims[i] = (width, height, scale s,
  // scale t). A slot with no texture keeps size 0; a bound texture of unknown size counts as 1. The primary texture
  // fills slot 0, then each valid multi-map texture its own.
  for (std::uint32_t i = 0; i < kMaxTexGens; ++i) {
    const std::uint32_t s_reg = 0x30u + 2u * i;
    decode_tex_coord(bp_or_zero(s_reg), bp_valid_[s_reg], bp_or_zero(s_reg + 1u), bp_valid_[s_reg + 1u],
                     &plan.texcoords[i]);
    const auto& coord = plan.texcoords[i];
    px.texdims[i][2] = static_cast<float>(coord.scale_s);
    px.texdims[i][3] = static_cast<float>(coord.scale_t);
  }
  const auto size_or_one = [](std::uint32_t n) { return n != 0u ? static_cast<float>(n) : 1.f; };
  const auto put_size = [&](std::uint32_t slot, const PlanTexture& t) {
    px.texdims[slot][0] = size_or_one(t.width);
    px.texdims[slot][1] = size_or_one(t.height);
  };
  // Store the point-filter mask in the unused x lane of the fog integer
  // vector. It follows the host bind slots, with a lone map at unit zero.
  const auto point = [](const PlanSampler& sampler) {
    return !sampler.host_min && !sampler.host_mag && sampler.host_mip == 2u;
  };
  px.fogi[0] = 0;
  if (plan.texmap_mask) {
    for (std::uint32_t t = 0; t < kMaxTexGens; ++t)
      if ((plan.texmap_mask & (1u << t)) && point(plan.samplers[t])) px.fogi[0] |= 1 << t;
  } else if (plan.primary.valid && point(plan.primary.sampler)) {
    px.fogi[0] = 1;
  }
  if (plan.primary.valid) put_size(0, plan.primary);
  for (std::uint32_t t = 0; t < kMaxTexGens; ++t)
    if (plan.textures[t].valid) put_size(t, plan.textures[t]);
  // Fog (BP 0xEE-0xF2, range 0xE8-0xED): on when FOG3 (0xF1) has a nonzero type (bits 21-23); TEV path only. A: 0xEE;
  // B magnitude 0xEF and shift 0xF0 (24 bits, 1 when unwritten); C, type and projection (bit 20) in 0xF1; colour 0xF2
  // (R, G, B from the top byte down). Range: 0xE8 bit 10 with a valid viewport, centre bits 0-9, K factors 0xE9-0xED.
  if (bp_valid_[0xF1] && bits(bp_regs_[0xF1], 3, 21) != 0u) {
    if (key.tev_valid == 0u) {
      ++counters.fog_ignored;
    } else {
      const std::uint32_t fog3 = bp_regs_[0xF1];
      key.fog_fsel = static_cast<std::uint8_t>(bits(fog3, 3, 21));
      key.fog_proj = static_cast<std::uint8_t>(bits(fog3, 1, 20));
      pack_fog_a_c(bp_valid_[0xEE] ? bp_regs_[0xEE] : 0u, fog3, px.fogf);
      px.fogi[1] = bp_valid_[0xEF] ? static_cast<std::int32_t>(bits(bp_regs_[0xEF], 24, 0)) : 1;
      px.fogi[3] = bp_valid_[0xF0] ? static_cast<std::int32_t>(bits(bp_regs_[0xF0], 24, 0)) : 1;
      rgba_bytes(bp_or_zero(0xF2) << 8, px.fogcolor, 3);
      const std::uint32_t range = bp_or_zero(0xE8);
      const bool range_on = plan.viewport_valid && bits(range, 1, 10) != 0u;
      key.fog_range = range_on ? 1u : 0u;
      std::uint32_t k_words[5];
      for (std::uint32_t k = 0; k < 5u; ++k) k_words[k] = bp_or_zero(0xE9u + k);
      float range_zw[2] = {0.f, 1.f};
      pack_fog_range(range_on, bits(range, 10, 0), k_words, plan.viewport_valid ? plan.viewport[0] : 0.f, range_zw,
                     px.fogrange);
      px.fogf[2] = range_zw[0];
      px.fogf[3] = range_zw[1];
    }
  }
  // Z bias viewport words (far z, z range) for the z texture / per-pixel depth paths.
  if (plan.viewport_valid) pack_zbias_viewport(plan.viewport[5], plan.viewport[2], px.zbias[1]);

  // ---- N/B/T carried between draws ---------------------------------------------------------------------------------
  // The uniform takes the values from before this draw (a format lacking one reads it); the draw's last vertex then
  // moves the cache on for the attributes it has.
  if (cached != nullptr) {
    std::memcpy(c.cached_normal, cached->normal, sizeof cached->normal);
    std::memcpy(c.cached_tangent, cached->tangent, sizeof cached->tangent);
    std::memcpy(c.cached_binormal, cached->binormal, sizeof cached->binormal);
    if (plan.vertex_count != 0u) {
      // F1b: CompactVertexSink kept the last vertex's N, T, B; fixed layout: the final decoded vertex
      const float* last = compact_now ? compact_last_nbt
                                      : plan.vertices.data() + (plan.vertex_count - 1u) * kVertexFloats;
      const float* normal = compact_now ? last : last + kVertexNormalOffset / 4u;
      const float* tangent = compact_now ? last + 3 : last + kVertexTangentOffset / 4u;
      const float* binormal = compact_now ? last + 6 : last + kVertexBinormalOffset / 4u;
      if (walk.has_normal) std::memcpy(cached->normal, normal, sizeof cached->normal);
      if (walk.has_nbt) {
        std::memcpy(cached->tangent, tangent, sizeof cached->tangent);
        std::memcpy(cached->binormal, binormal, sizeof cached->binormal);
      }
    }
  }

  if (!plan.field_mask) {
    plan.culled = true;
    return give_up(nullptr, "both EFB fields masked");
  }
  if (incomplete) {
    plan.culled = true;
    return give_up(nullptr, "incomplete primitive");
  }

  // ---- Lines and points: expanded on the CPU into triangles (no geometry shaders) -----------------------------------
  if (is_line_point) {
    LpSize lp{};
    decode_lp_size(bp_regs_, bp_valid_, key.num_tex_gens, &lp);
    // without PNMTXIDX bytes every vertex uses the current position matrix
    const bool expanded = expand_line_point_cpu(prim_op, lp, !walk.has_pos_mtx_idx, plan) && !plan.indices.empty();
    if (!expanded)
      return give_up(&counters.vertex_decode_failures, "line/point expansion empty");
    pipe.cull_mode = static_cast<std::uint8_t>(CullMode{});  // None: the generated quads have no facing
  }

  // ---- Z-freeze: frozen draws take the reference plane, every other draw refreshes it ------------------------------
  // (Lines and points too: their expanded triangles give the plane.)
  if (key.zfreeze != 0u && (zslope == nullptr || !zslope->valid)) {
    ++counters.zfreeze_ignored;  // no plane yet: normal depth
    key.zfreeze = key.per_pixel_depth = 0u;
  } else if (key.zfreeze != 0u) {
    // the captured plane (dz/dx, dz/dy, z at the origin), in the plan and as the pixel constant
    const float plane[4] = {zslope->dfdx, zslope->dfdy, zslope->f0, 0.f};
    plan.zslope_dfdx = plane[0];
    plan.zslope_dfdy = plane[1];
    plan.zslope_f0 = plane[2];
    std::memcpy(px.zslope, plane, sizeof plane);
    px.efbscale[0] = px.efbscale[1] = 1.f;
    plan.zslope_valid = true;
  } else if (zslope != nullptr && zfreeze_seen_) {
    (void)capture_z_slope(plan, zslope);  // once the game uses z-freeze, every unfrozen draw recomputes the plane
  }

  // Flat shading: GX shades a triangle with its last vertex, WebGPU with its first: (a, b, c) becomes (c, a, b).
  if (key.flat_shading != 0u) {
    auto& ix = plan.indices;
    for (auto tri = ix.begin(); ix.end() - tri >= 3; tri += 3)
      std::rotate(tri, tri + 2, tri + 3);
  }
  // A GX viewport can interpolate depth in either direction. Host viewports
  // require ordered endpoints. Reflect z in the native clip interval [-w,0]
  // for a negative range and use ordered host endpoints in both renderers.
  // This leaves the clip planes in place, including in perspective. Do it
  // after computing the unmodified screen-space Z plane and bias above.
  if (plan.viewport_valid && !plan.vertex_depth_range && plan.viewport[2] < 0.f) {
    for (unsigned j = 0; j < 4; ++j)
      c.projection[2][j] = -c.projection[3][j] - c.projection[2][j];
  }
  counters.draws_planned += defer ? 0u : 1u;  // a deferred draw is counted by defer_draw_geometry
  plan.ok = plan.skip_reason == nullptr;  // the plan came in reset, and nothing gave up on the way here
}

// The same plan by value (callers that recycle plans build in place: build_draw_plan_into).
DrawPlan GxCoreState::build_draw_plan(const ar::ConsumedDraw& draw, GapCounters& counters, DrawCarry carry,
                                      PlanGeometry geometry) const {
  DrawPlan out;
  build_draw_plan_into(out, draw, counters, carry, geometry);
  return out;
}

// ---- Frame-level helpers of the nimbus::gxcore API (gxcore.hpp) --------------------------------------------
// Anamorphic widescreen heuristic (automatic aspect ratio): the aspect a perspective projection was built for
// (py/px), scaled from its viewport's shape to the 4:3 frame's, is the shape the game means the frame to have: ~4:3
// normally, ~16:9 when it squeezes a 16:9 view into its 4:3 frame (a widescreen setting or code). Only the GX thread votes; the present thread reads and clears the votes
// once a frame.
WidescreenVotes& widescreen_votes() {
  static WidescreenVotes v;
  return v;
}
// Stylized looks: NIMBUS_CEL / NIMBUS_AFX (environment) win over the menu (set_stylize).
static std::uint8_t stylize_env(const char* name, int mask) {
  const char* e = std::getenv(name);
  return static_cast<std::uint8_t>(e ? (std::atoi(e) & mask) : 0);
}
static const bool g_cel_env = NIMBUS_DEVENV("NIMBUS_CEL") != nullptr, g_afx_env = NIMBUS_DEVENV("NIMBUS_AFX") != nullptr;
std::atomic<std::uint8_t> g_cel_mode{stylize_env("NIMBUS_CEL", 0xff)}, g_afx_mode{stylize_env("NIMBUS_AFX", 0x3f)};
static std::atomic<bool> g_style_suppressed{false};
static std::atomic<bool> g_added_cel_allowed{true};
void set_added_cel_allowed(bool allowed) noexcept {g_added_cel_allowed.store(allowed,std::memory_order_relaxed);}
bool added_cel_allowed() noexcept {return g_added_cel_allowed.load(std::memory_order_relaxed);}
void set_stylize_suppressed(bool on) noexcept { g_style_suppressed.store(on,std::memory_order_relaxed); }
bool stylize_suppressed() noexcept { return g_style_suppressed.load(std::memory_order_relaxed); }
std::uint8_t stylize_cel_mode() noexcept { return stylize_suppressed() || !added_cel_allowed()?0:g_cel_mode.load(std::memory_order_relaxed); }
std::uint8_t stylize_afx_mode() noexcept { return stylize_suppressed()?0:g_afx_mode.load(std::memory_order_relaxed); }
void set_stylize(std::uint8_t cel_mode, std::uint8_t afx_mode) {
  constexpr auto relaxed = std::memory_order_relaxed;
  if (!g_cel_env)
    g_cel_mode.store(cel_mode, relaxed);
  if (!g_afx_env)
    g_afx_mode.store(static_cast<std::uint8_t>(afx_mode & 0x3fu), relaxed);
}

// The viewport's shape against a 4:3 frame says how much of the picture it covers. A viewport anchored at the
// frame's corner whose pixels cannot be square is the whole frame the display scans out as a full 4:3 picture, not a
// part of it: take it as 4:3. Two kinds: wider than any real picture (>= 1.9:1: Budokai's 640x224 and 512x224 fields),
// and 512 pixels a line over the full height, which VI stretches to the screen's width (Finding Nemo's 512x480: its
// 4:3 camera came out as 1.67:1 and the whole game was shown squashed to 16:9).
// XF viewport words: [0]/[1] half width / -height, [3]/[4] centre incl. the 342 pixel offset (y jitters by half a line).
static float vote_viewport_shape(const float viewport[6], float vw, float vh) {
  const float vr = vw / vh;
  const bool corner = std::fabs(viewport[3] - vw - 342.f) < 2.f && std::fabs(viewport[4] - vh - 342.f) < 2.f;
  const bool narrow = std::fabs(vw * 2.f - 512.f) < 2.f && vh * 2.f >= 440.f;
  return corner && (vr >= 1.9f || narrow) ? 4.f / 3.f : vr;
}

void vote_widescreen(const float projection[6], const float viewport[6]) {
  const float px = std::fabs(projection[0]), py = std::fabs(projection[2]);
  const float vw = std::fabs(viewport[0]), vh = std::fabs(viewport[1]);
  if (px <= 0.f || vh <= 0.f || !(py > 0.f) || !(vw > 0.f))
    return;
  const float aspect = py / px * (4.f / 3.f) / vote_viewport_shape(viewport, vw, vh);
  if (!(aspect > 1.f && aspect < 2.5f))
    return;  // portraits, splitscreens, odd effects: no vote
  auto& v = widescreen_votes();
  auto& slot = std::fabs(aspect - 16.f / 9.f) < std::fabs(aspect - 4.f / 3.f) ? v.wide : v.normal;
  slot.fetch_add(1u, std::memory_order_relaxed);
}

void materialize_deferred_indices(DrawPlan& plan, DeferredVertices& deferred) {
  if (deferred.index_pending == 0u) {
    deferred.index_cursor = deferred.draws.size();
    return;
  }
  // One resize for all of them (index_pending counts them exactly; it was one resize and a small zero-fill per draw),
  // then each draw's indices written in place (the same sequence as build_topology_indices).
  const std::size_t at = plan.indices.size();
  plan.indices.resize(at + deferred.index_pending);
  std::uint16_t* w = plan.indices.data() + at;
  std::uint16_t* end = w + deferred.index_pending;
  for (std::size_t k = deferred.index_cursor; k < deferred.draws.size(); ++k) {
    auto& d = deferred.draws[k];
    if (!d.index_lazy)
      continue;
    const auto prim = static_cast<ar::GxPrimitive>(d.primitive);
    const std::uint32_t n = static_cast<std::uint16_t>(d.vertex_count);  // the 16-bit count the topology takes
    if (static_cast<std::size_t>(end - w) < ar::topology_index_count(prim, n)) {  // never: index_pending is exact
      const std::size_t done = static_cast<std::size_t>(w - plan.indices.data());
      plan.indices.resize(done + ar::topology_index_count(prim, n) + (deferred.vertex_count * 3u));
      w = plan.indices.data() + done;
      end = plan.indices.data() + plan.indices.size();
    }
    std::uint16_t* const first = w;
    w = ar::write_topology_indices(prim, d.index_first, n, w);
    if (d.flat) {
      for (std::uint16_t* t = first; t + 2 < w; t += 3) {
        const std::uint16_t i0 = t[0];
        t[0] = t[2];
        t[2] = t[1];
        t[1] = i0;
      }
    }
    d.index_lazy = 0;
  }
  plan.indices.resize(static_cast<std::size_t>(w - plan.indices.data()));  // no-op: exactly index_pending written
  deferred.index_cursor = deferred.draws.size();
  deferred.index_pending = 0;
}
void reserve_gpu_indices(DrawPlan& plan, DeferredVertices& deferred, GpuDecodeBatch& batch) {
  if (deferred.index_pending == 0u) {
    deferred.index_cursor = deferred.draws.size();
    return;
  }
  std::size_t at = plan.indices.size();
  // room for a job per remaining draw, written in place and trimmed after (a resize per draw was 2/3 of this loop)
  const std::size_t j0 = batch.index_jobs.size();
  batch.index_jobs.resize(j0 + (deferred.draws.size() - deferred.index_cursor) * kGpuIndexJobWords);
  std::uint32_t* w = batch.index_jobs.data() + j0;
  for (std::size_t k = deferred.index_cursor; k < deferred.draws.size(); ++k) {
    auto& d = deferred.draws[k];
    if (!d.index_lazy)
      continue;
    const std::uint32_t n = static_cast<std::uint16_t>(d.vertex_count);  // the 16-bit count the topology takes
    const std::uint32_t count = ar::topology_index_count(static_cast<ar::GxPrimitive>(d.primitive), n);
    w[0] = static_cast<std::uint32_t>(at);
    w[1] = count;
    w[2] = std::uint32_t(d.index_first) | (std::uint32_t(d.primitive) << 16) | (std::uint32_t(d.flat != 0u) << 24);
    w[3] = n;
    w += count != 0u ? kGpuIndexJobWords : 0u;  // a draw without indices (lines, points) keeps no job
    at += count;
    d.index_lazy = 0;
  }
  batch.index_jobs.resize(static_cast<std::size_t>(w - batch.index_jobs.data()));
  plan.indices.resize(at);  // default-initialised room: the index pass writes it on the GPU, nothing reads it here
  deferred.index_cursor = deferred.draws.size();
  deferred.index_pending = 0;
}
// ---- GPU vertex decode: the decode thread's half (nimbus/gxcore/gpu_decode.hpp) ---------------------------------
namespace {
std::atomic<std::uint32_t> g_gpu_decode_block{0};

// Entry output: byte offset in the vertex (0xFFFF none) | scalar offset in the element << 16.
std::uint32_t gpu_out(std::int32_t at, std::uint32_t scalar_offset) {
  return at < 0 ? 0xFFFFu : (static_cast<std::uint32_t>(at) & 0xFFFFu) | (scalar_offset << 16);
}

// One format's word table for `walk` in layout `L`; the stream offset of each entry is the running byte offset the
// CPU decoders keep (a matrix index byte, a direct element, or an index of 1 or 2 bytes).
void gpu_format_words(const WalkLayout& walk, const CompactVertexLayout& L, std::uint32_t* out) {
  std::memset(out, 0, kGpuFormatWords * 4u);
  out[0] = walk.entry_count;
  out[1] = L.texmtxidx >= 0 ? static_cast<std::uint32_t>(L.texmtxidx) : kGpuNone;
  std::uint32_t off = 0;
  for (std::uint32_t i = 0; i < walk.entry_count; ++i) {
    const WalkEntry& e = walk.entries[i];
    std::uint32_t* w = out + 4u + i * kGpuEntryWords;
    w[0] = static_cast<std::uint32_t>(e.kind) | (std::uint32_t(e.attr) << 8) | (std::uint32_t(e.vcd_type) << 16) |
           (std::uint32_t(e.format) << 24);
    w[1] = std::uint32_t(e.count) | (std::uint32_t(e.frac) << 8) | (std::uint32_t(e.out_slot) << 16);
    w[2] = (e.element_size & 0xFFFFu) | (off << 16);
    w[3] = w[4] = w[5] = 0xFFFFu;
    switch (e.kind) {
    case WalkEntry::kPos: w[3] = gpu_out(0, 0); break;
    case WalkEntry::kColor: w[3] = gpu_out(e.out_slot == 0u ? L.color0 : L.color1, 0); break;
    case WalkEntry::kTex: w[3] = e.out_slot < kMaxTexGens ? gpu_out(L.uv[e.out_slot], 0) : 0xFFFFu; break;
    case WalkEntry::kNormal:
      if (e.count == 9u) {  // N, T, B behind one index (the CPU decoders' part order)
        w[3] = gpu_out(L.normal, 0); w[4] = gpu_out(L.tangent, 3); w[5] = gpu_out(L.binormal, 6);
      } else if (e.out_slot < 3u) {
        const std::int32_t at = e.out_slot == 0u ? L.normal : e.out_slot == 1u ? L.tangent : L.binormal;
        w[3] = gpu_out(at, e.out_slot * 3u);
      }
      break;
    default: break;  // matrix index bytes: fixed outputs (12, the texture matrix words)
    }
    if (e.kind == WalkEntry::kPosMtxIdx || e.kind == WalkEntry::kTexMtxIdx) off += 1u;
    else if (e.vcd_type == 1u) off += e.element_size;
    else off += e.vcd_type == 2u ? 1u : 2u;
  }
}

struct GpuSpan {
  std::uint32_t lo = 0xFFFFFFFFu, hi = 0, element = 0;
  bool used = false;
};

// Decode-thread statistics, printed every 2 s while the path is on: pieces and vertices the GPU took, the bytes
// their blocks carry, and the pieces left to the CPU (by reason).
struct GpuDecodeStats {
  std::uint64_t pieces = 0, vertices = 0, raw = 0, arrays = 0, declined = 0, declined_span = 0, declined_verts = 0;
  std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
};
GpuDecodeStats g_gpu_stats;  // decode thread only
void gpu_decode_stat(bool taken, std::uint32_t vertices, std::uint64_t raw, std::uint64_t arrays, bool span) {
  GpuDecodeStats& st = g_gpu_stats;
  if (taken) { ++st.pieces; st.vertices += vertices; st.raw += raw; st.arrays += arrays; }
  else { ++st.declined; st.declined_verts += vertices; st.declined_span += span; }
  const auto now = std::chrono::steady_clock::now();
  const double secs = std::chrono::duration<double>(now - st.since).count();
  if (secs < 2.0) return;
  std::fprintf(stderr, "[gpu-decode] %.1fs: %llu pieces / %llu vertices on the GPU, %.1f MB raw (%.1f MB array spans); "
               "%llu pieces / %llu vertices on the CPU (%llu: span too large)\n", secs,
               (unsigned long long)st.pieces, (unsigned long long)st.vertices, st.raw / 1048576.0, st.arrays / 1048576.0,
               (unsigned long long)st.declined, (unsigned long long)st.declined_verts, (unsigned long long)st.declined_span);
  st = GpuDecodeStats{};
  st.since = now;
}
// SAGAS_GPU_DECODE_SPAN (default 4): a piece whose array spans exceed this many times its decoded size (plus 4 KiB)
// stays on the CPU - copying a wide index range for a few vertices costs more than decoding them.
std::uint64_t gpu_span_ratio() {
  static const std::uint64_t r = [] {
    const char* e = NIMBUS_DEVENV("SAGAS_GPU_DECODE_SPAN");
    return e != nullptr && *e ? std::strtoull(e, nullptr, 10) : 4ull;
  }();
  return r;
}
}  // namespace

int gpu_decode_mode() {  // SAGAS_GPU_DECODE: 0 off, 1 on, 2 verify; unset: on, load-dependent (gpu_decode_auto)
  static const int mode = [] {
    const char* e = NIMBUS_DEVENV("SAGAS_GPU_DECODE");
    return e != nullptr && (e[0] == '0' || e[0] == '2') ? e[0] - '0' : 1;
  }();
  return mode;
}

bool gpu_decode_auto() {
  static const bool on = [] {
    const char* e = NIMBUS_DEVENV("SAGAS_GPU_DECODE");
    return e == nullptr || !*e || std::strcmp(e, "auto") == 0;
  }();
  return on;
}

bool gpu_decode_enabled() {
  return gpu_decode_mode() != 0 && g_gpu_decode_block.load(std::memory_order_relaxed) == 0u;
}

bool gpu_decode_verify() { return gpu_decode_mode() == 2; }

bool gpu_indices_enabled() {
  static const bool on = !(NIMBUS_DEVENV("SAGAS_GPU_INDICES") && NIMBUS_DEVENV("SAGAS_GPU_INDICES")[0] == '0');
  return on;
}

namespace {
// Position p of an index job's triangle list (gpu_decode.hpp), as write_topology_indices and the flat rotation of
// materialize_deferred_indices make it: the index pass's formula (aurora gpu_decode.cpp, main_indices), mirrored here
// for verify mode and the GPU thread's fallback.
std::uint16_t gpu_index_value(const std::uint32_t* job, std::uint32_t p) {
  const std::uint32_t count = job[1], first = job[2] & 0xFFFFu, prim = (job[2] >> 16) & 0xFFu, n = job[3];
  std::uint32_t q = p;
  if (((job[2] >> 24) & 1u) != 0u) {  // flat: a complete triangle's corner c takes corner (c + 2) % 3
    const std::uint32_t base = p - p % 3u;
    if (base + 2u < count) q = base + (p % 3u + 2u) % 3u;
  }
  std::uint32_t v;
  if (prim == static_cast<std::uint32_t>(ar::GxPrimitive::Quads)) {
    v = 4u * (q / 6u) + ((0x032210u >> (4u * (q % 6u))) & 0xFu);
  } else if (prim == static_cast<std::uint32_t>(ar::GxPrimitive::Triangles) || n < 3u) {
    v = q;
  } else {
    const std::uint32_t t = q / 3u, c = q % 3u;
    if (prim == static_cast<std::uint32_t>(ar::GxPrimitive::TriangleStrip)) {
      const bool odd = (t & 1u) != 0u;
      v = c == 0u ? (odd ? t + 1u : t) : c == 1u ? (odd ? t : t + 1u) : t + 2u;
    } else {
      v = c == 0u ? 0u : t + c;
    }
  }
  return static_cast<std::uint16_t>(first + v);
}
}  // namespace

void gpu_index_emulate(const GpuDecodeBatch& b, std::uint16_t* indices) {
  for (std::size_t j = 0; j + kGpuIndexJobWords <= b.index_jobs.size(); j += kGpuIndexJobWords) {
    const std::uint32_t* job = b.index_jobs.data() + j;
    for (std::uint32_t p = 0; p < job[1]; ++p) indices[job[0] + p] = gpu_index_value(job, p);
  }
}
namespace {
std::atomic<bool (*)(GpuDecodeBatch&)> g_arena_attach{nullptr};
std::atomic<void (*)(GpuDecodeBatch&)> g_arena_done{nullptr};
}  // namespace
void gpu_decode_set_arena_hooks(GpuArenaHooks hooks) {
  g_arena_done.store(hooks.done, std::memory_order_release);
  g_arena_attach.store(hooks.attach, std::memory_order_release);
}
bool gpu_decode_arena_attach(GpuDecodeBatch& batch) {
  const auto f = g_arena_attach.load(std::memory_order_acquire);
  return f != nullptr && f(batch);
}
void gpu_decode_arena_done(GpuDecodeBatch& batch) {
  if (const auto f = g_arena_done.load(std::memory_order_acquire); f != nullptr) f(batch);
}

void gpu_decode_set_block(std::uint32_t mask, bool on) {
  if (on) g_gpu_decode_block.fetch_or(mask, std::memory_order_relaxed);
  else g_gpu_decode_block.fetch_and(~mask, std::memory_order_relaxed);
}

namespace {
// Vertex walks by format key (VCD lo/hi, VAT A/B/C), derived once (decode thread). Entries are never moved, so a
// pointer stays valid for the rest of the call that looked it up; the table is cleared only at the start of a call.
struct GpuWalkCache {
  struct Entry {
    std::uint32_t key[5];
    WalkLayout walk;
    bool ok;
  };
  std::vector<std::unique_ptr<Entry>> entries;
  const Entry* find(const std::uint32_t key[5]) {
    for (const auto& e : entries)
      if (std::memcmp(e->key, key, 5 * sizeof(std::uint32_t)) == 0) return e.get();
    auto e = std::make_unique<Entry>();
    std::memcpy(e->key, key, 5 * sizeof(std::uint32_t));
    const std::uint32_t vat[3] = {key[2], key[3], key[4]};
    e->ok = derive_walk(e->walk, key[0], key[1], vat) && e->walk.entry_count <= kGpuMaxEntries &&
            e->walk.vertex_size != 0u;
    entries.push_back(std::move(e));
    return entries.back().get();
  }
};

// Resident display lists in GPU form (Direct GX P3). A list's draw has the same payload bytes on every call of one list
// version (DrawGeometry::range_key = version << 24 | draw number in the list; versions are never reused), so what the
// decode derives from its payload, vertex format and size - the vertex walk and every indexed attribute's index range
// over the draw's vertices - is derived on the version's first decode and reused by its later calls. Each use checks
// the format and vertex count it was derived for (a list that does not set its own format may be called under
// another one; it is then derived again). What a call binds - array bases and strides, the GPU copy's residency, the
// matrix row - is still read per call.
struct GpuDlDraw {
  std::uint32_t key[5]{};                      // VCD lo/hi, VAT A/B/C it was derived in
  std::uint32_t vertex_count = 0;
  std::uint32_t walk_gen = 0;                  // GpuWalkCache generation of `walk` (0: not derived)
  const GpuWalkCache::Entry* walk = nullptr;
  std::uint32_t n = 0;                         // indexed attributes
  std::uint8_t attr[16]{};                     // each one's CP attribute
  std::uint16_t element[16]{};                 // its element bytes
  std::uint16_t lo[16]{}, hi[16]{};            // its index range over the draw's vertices
};

// append_gpu_decode's state, one per decoding thread (DecodeScratch::gpu): passed in, not thread_local (a TLS access in
// the shared object is a __tls_get_addr call; per draw it was 6% of the decode thread).
struct GpuScratch {
  GpuWalkCache walks;
  std::uint32_t walk_gen = 1;  // bumped when `walks` is cleared: list draws derived before then derive again
  std::unordered_map<std::uint64_t, std::vector<GpuDlDraw>> lists;  // by list version: its draws, by number
  std::uint64_t memo_version = 0;                                    // the last list looked up (consecutive draws
  std::vector<GpuDlDraw>* memo = nullptr;                            // of a piece mostly come from one list)
  std::size_t list_draws = 0;                                        // GpuDlDraw slots held
  std::vector<GpuSpan> spans;
  std::vector<std::uint32_t> draw_format;
  std::vector<const WalkLayout*> draw_walk;
  std::vector<std::uint8_t> span_mirror, draw_mirror;  // this piece's spans / draws read in the GPU's copy of RAM
  std::vector<std::uint32_t> stream_at;               // raw offset of each list stream copied from guest RAM (C3 (b))
  // The slot of list draw `range_key` (null: not a list draw or a number past 65535).
  GpuDlDraw* slot(std::uint64_t range_key) {
    const std::uint64_t version = range_key >> 24;
    const std::uint32_t number = static_cast<std::uint32_t>(range_key & 0xFFFFFFu);
    if (number == 0u || number > 65536u) return nullptr;
    if (memo == nullptr || version != memo_version) {
      memo = &lists[version];
      memo_version = version;
    }
    if (number > memo->size()) {
      list_draws += number - memo->size();
      memo->resize(number);
    }
    return &(*memo)[number - 1u];
  }
  // Only between calls (no slot or walk pointer of a call is live then).
  void trim() {
    if (walks.entries.size() > 256u) {
      walks.entries.clear();
      ++walk_gen;
    }
    if (list_draws > (256u << 10) || lists.size() > 16384u) {  // ~40 MB of slots at most
      lists.clear();
      memo = nullptr;
      list_draws = 0;
    }
  }
};

// Derives list draw d (payload in `piece`, format entry `ce`) into c: the walk and the index range of each indexed
// attribute over all of the draw's vertices (one scan, kept for the version's later calls).
void derive_dl_draw(GpuDlDraw& c, const DeferredVertices& piece, const DeferredVertices::Draw& d,
                    const std::uint32_t key[5], const GpuWalkCache::Entry* ce, std::uint32_t walk_gen) {
  const WalkLayout& w = ce->walk;
  IndexColumn idx[16];
  std::uint32_t n = 0, off = 0;
  for (std::uint32_t k = 0; k < w.entry_count; ++k) {
    const WalkEntry& e = w.entries[k];
    if (e.kind == WalkEntry::kPosMtxIdx || e.kind == WalkEntry::kTexMtxIdx) { off += 1u; continue; }
    if (e.vcd_type == 1u) { off += e.element_size; continue; }
    const std::uint32_t isz = e.vcd_type == 2u ? 1u : 2u;
    if (n < 16u) {
      idx[n].off = off;
      idx[n].size = isz;
      c.attr[n] = static_cast<std::uint8_t>(e.attr & 15u);
      c.element[n] = static_cast<std::uint16_t>(e.element_size);
      ++n;
    }
    off += isz;
  }
  scan_index_columns(draw_payload(piece, d), draw_payload_avail(piece, d), w.vertex_size, d.vertex_count, idx, n);
  for (std::uint32_t t = 0; t < n; ++t) {
    c.lo[t] = static_cast<std::uint16_t>(idx[t].lo);
    c.hi[t] = static_cast<std::uint16_t>(idx[t].hi);
  }
  c.n = n;
  std::memcpy(c.key, key, sizeof c.key);
  c.vertex_count = d.vertex_count;
  c.walk = ce;
  c.walk_gen = walk_gen;
}
}  // namespace

// ---- GPU-resident guest RAM (gpu_decode.hpp) ----------------------------------------------------------------------
namespace {
struct Mirror {
  std::atomic<bool> on{false};
  const std::uint8_t* ram = nullptr;
  std::uint32_t size = 0, pages = 0;
  RamTrackerFns t{};
  // decode thread
  std::vector<std::uint8_t> st;          // per page: 0 not in the mirror, 1 wanted at the next present, 2 in the mirror
  std::vector<std::uint8_t> drops;       // per page: times it was written soon after an arming (the wait's exponent)
  std::vector<std::uint32_t> until;      // per page: the first present at which it may be wanted again
  std::vector<std::uint32_t> armed_at;   // per page: the present it was last armed at
  std::vector<std::uint32_t> wanted;     // pages with st == 1, in the order they were wanted
  std::atomic<std::thread::id> owner{};               // the decode thread (the only one that reads or changes the state above)
  std::uint32_t seq = 0;                 // presents seen
  std::mutex ask_lock;                   // ranges other threads want watched (gpu_mirror_watch), taken at a present
  std::vector<std::pair<std::uint32_t, std::uint32_t>> asked;
  std::vector<std::uint8_t> gpu;         // per page: 1 wanted on the GPU, 2 there (else a page is only watched)
  std::uint32_t resident = 0;            // pages with st == 2
  struct {
    std::uint64_t spans = 0, span_bytes = 0, streams = 0, stream_bytes = 0, copied = 0, dropped = 0, uploaded = 0,
                  arm_fail = 0;
    std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
  } stats;
  // decode thread -> render worker, lock-free (one push a present, one take a frame)
  nimbus::lockfree::Mailbox<MirrorUpdate> staged;
  std::deque<MirrorUpdate> held;  // render worker: taken from `staged`, for a later frame (seq not reached yet)
  std::atomic<std::uint32_t> gpu_seq{0};  // GPU thread
} g_mirror;

// SAGAS_GPU_MIRROR=0: no GPU copy of guest RAM (every span and stream copied into its batch, as before).
bool mirror_wanted() {
  static const bool on = [] {
    const char* e = NIMBUS_DEVENV("SAGAS_GPU_MIRROR");
    return !(e != nullptr && e[0] == '0');
  }();
  return on;
}

// Page p (in the mirror) was written: it leaves the mirror. Written soon after its arming (within 4096 presents),
// it waits twice as long as last time before it may be wanted again (2 ... 4096 presents); written later, once.
void mirror_drop(std::uint32_t p) {
  Mirror& M = g_mirror;
  M.st[p] = 0u;
  M.gpu[p] = 0u;
  --M.resident;
  ++M.stats.dropped;
  if (M.seq - M.armed_at[p] > 4096u) M.drops[p] = 0u;
  else if (M.drops[p] < 12u) ++M.drops[p];
  M.until[p] = M.seq + (1u << M.drops[p]);
}

void mirror_drop_all() {
  Mirror& M = g_mirror;
  for (std::uint32_t p = 0; p < M.pages; ++p)
    if (M.st[p] == 2u) { M.st[p] = 0u; M.gpu[p] = 0u; ++M.stats.dropped; }
  M.resident = 0;
}

// [phys, phys + bytes) of guest RAM: true when every page of it is in the mirror and unchanged since it was armed (the
// GPU may read it there); else the caller copies the bytes, and its pages that are free to enter are wanted at the
// next present. The host sets dirty[p] before a write to p takes effect, and this piece was queued after any write
// that came before it: a page read here as unchanged holds the bytes the copy would have taken.
// on_gpu false: the caller only wants to know that nothing changed (gpu_mirror_watch), so the pages are armed but not
// uploaded. One state per page for both: arming twice would hide a write from whoever armed first.
bool mirror_span(std::uint32_t phys, std::uint64_t bytes, bool on_gpu = true) {
  Mirror& M = g_mirror;
  if (bytes == 0u || std::uint64_t(phys) + bytes > M.size || std::this_thread::get_id() != M.owner) return false;
  const std::uint32_t p0 = phys >> 12, p1 = static_cast<std::uint32_t>((std::uint64_t(phys) + bytes - 1u) >> 12);
  bool all = true;
  for (std::uint32_t p = p0; p <= p1; ++p) {
    std::uint8_t s = M.st[p];
    if (s == 2u && __atomic_load_n(&M.t.dirty[p], __ATOMIC_ACQUIRE) != 0u) {
      mirror_drop(p);
      s = 0u;
    }
    if (s != 2u) {
      all = false;
      if (s == 0u && static_cast<std::int32_t>(M.seq - M.until[p]) >= 0) { M.st[p] = 1u; M.wanted.push_back(p); }
      if (on_gpu && M.st[p] == 1u) M.gpu[p] = 1u;
    } else if (on_gpu && M.gpu[p] != 2u) {  // watched so far: its bytes go up at the next present
      all = false;
      if (M.gpu[p] == 0u) { M.gpu[p] = 1u; M.wanted.push_back(p); }
    }
  }
  return all;
}

void mirror_stats_tick() {
  Mirror& M = g_mirror;
  const auto now = std::chrono::steady_clock::now();
  const double secs = std::chrono::duration<double>(now - M.stats.since).count();
  if (secs < 2.0) return;
  std::fprintf(stderr, "[gpu-decode] mirror %.1fs: %llu spans (%.1f MB) and %llu streams (%.1f MB) read in place, %llu "
               "copied; %llu pages uploaded, %llu dropped by writes; %u pages resident%s\n",
               secs, (unsigned long long)M.stats.spans, M.stats.span_bytes / 1048576.0,
               (unsigned long long)M.stats.streams, M.stats.stream_bytes / 1048576.0, (unsigned long long)M.stats.copied,
               (unsigned long long)M.stats.uploaded, (unsigned long long)M.stats.dropped, M.resident,
               M.stats.arm_fail ? " (arming failed: off)" : "");
  M.stats = {};
  M.stats.since = now;
}
}  // namespace

void gpu_mirror_attach(const std::uint8_t* ram, std::uint32_t size, const RamTrackerFns& tracker) {
  Mirror& M = g_mirror;
  if (!mirror_wanted() || ram == nullptr || size == 0u || tracker.arm == nullptr || tracker.dirty == nullptr ||
      gpu_decode_verify())
    return;
  M.ram = ram;
  M.size = size & ~0xFFFu;
  M.pages = M.size >> 12;
  M.t = tracker;
  M.st.assign(M.pages, 0u);
  M.gpu.assign(M.pages, 0u);
  M.drops.assign(M.pages, 0u);
  M.until.assign(M.pages, 0u);
  M.armed_at.assign(M.pages, 0u);
  M.on.store(true, std::memory_order_release);
  std::fprintf(stderr, "[gpu-decode] mirror: GPU copy of guest RAM on (%u pages, host write tracking)\n", M.pages);
}
bool gpu_mirror_on() { return g_mirror.on.load(std::memory_order_acquire); }
std::uint32_t gpu_mirror_size() { return g_mirror.size; }
void gpu_mirror_batch_start() { g_mirror.owner = std::this_thread::get_id(); }

// The newest arming among the range's pages, 0 when one of them is not armed or was written since. Any thread: only the
// decode thread arms, at a present. It clears armed_at[p] before the arming clears dirty[p] and writes the present's
// number once the page is protected. So a reader that sees dirty[p] == 0 sees 0 (being armed: a write could still slip
// by) or that arming's number, and a page armed again after a stamp was taken has a number above the stamp: a page armed
// and clean is never in the list a present arms, and the next present counts one up.
static std::uint32_t mirror_newest_arm(const std::uint8_t* host, std::size_t bytes) {
  Mirror& M = g_mirror;
  if (!gpu_mirror_on() || bytes == 0u || host < M.ram || host >= M.ram + M.size ||
      bytes > static_cast<std::size_t>(M.ram + M.size - host)) return 0u;
  const std::size_t off = static_cast<std::size_t>(host - M.ram);
  std::uint32_t newest = 0u;
  for (std::size_t p = off >> 12, last = (off + bytes - 1u) >> 12; p <= last; ++p) {
    if (__atomic_load_n(&M.t.dirty[p], __ATOMIC_SEQ_CST) != 0u) return 0u;
    const std::uint32_t at = __atomic_load_n(&M.armed_at[p], __ATOMIC_SEQ_CST);
    if (at == 0u) return 0u;
    newest = std::max(newest, at);
  }
  return newest;
}
bool gpu_mirror_same(const void* host, std::size_t bytes, std::uint32_t stamp) {
  return stamp != 0u && mirror_newest_arm(static_cast<const std::uint8_t*>(host), bytes) == stamp;
}
std::uint32_t gpu_mirror_stamp(const void* host, std::size_t bytes) {
  return mirror_newest_arm(static_cast<const std::uint8_t*>(host), bytes);
}
std::uint32_t gpu_mirror_watch(const void* host, std::size_t bytes) {
  Mirror& M = g_mirror;
  const auto* h = static_cast<const std::uint8_t*>(host);
  if (const std::uint32_t stamp = mirror_newest_arm(h, bytes); stamp != 0u) return stamp;
  if (!gpu_mirror_on() || bytes == 0u || h < M.ram || h >= M.ram + M.size || bytes > static_cast<std::size_t>(M.ram + M.size - h))
    return 0u;
  const auto phys = static_cast<std::uint32_t>(h - M.ram);
  if (std::this_thread::get_id() == M.owner.load(std::memory_order_relaxed)) mirror_span(phys, bytes, false);
  else {
    std::lock_guard lock(M.ask_lock);
    if (M.asked.size() < 256u) M.asked.emplace_back(phys, static_cast<std::uint32_t>(bytes));
  }
  return 0u;
}
void gpu_mirror_gpu_present() { g_mirror.gpu_seq.fetch_add(1, std::memory_order_acq_rel); }
std::uint32_t gpu_mirror_gpu_seq() { return g_mirror.gpu_seq.load(std::memory_order_acquire); }

// C3 stream-copy census (decode thread, once per present; printed every 2 s): per frame, the list draws the GX thread
// did not copy, and every case that still copies a stream (StreamCopyStats).
static void stream_copy_tick() {
  static auto since = std::chrono::steady_clock::now();
  StreamCopyStats& c = g_stream_copies;
  c.frames.fetch_add(1, std::memory_order_relaxed);
  const auto now = std::chrono::steady_clock::now();
  const double secs = std::chrono::duration<double>(now - since).count();
  if (secs < 2.0) return;
  since = now;
  const auto take = [](std::atomic<std::uint64_t>& a) { return double(a.exchange(0, std::memory_order_relaxed)); };
  const double f = std::max(1.0, take(c.frames));
  const double rd = take(c.ref_draws), rb = take(c.ref_bytes), gd = take(c.gx_draws), gb = take(c.gx_bytes);
  const double kd = take(c.keep_draws), kb = take(c.keep_bytes), pd = take(c.gpu_draws), pb = take(c.gpu_bytes);
  const double cd = take(c.cpu_draws), cb = take(c.cpu_bytes);
  std::fprintf(stderr, "[c3] %.1fs, %.0f frames, per frame: list draws not copied by the GX thread %.0f (%.1f KB); stream "
               "copies: (a) not in guest RAM %.0f (%.1f KB), (b) GPU decode, not resident %.0f (%.1f KB), (c) CPU decode "
               "snapshot %.0f (%.1f KB), (d) copy-all modes %.0f (%.1f KB)\n", secs, f, rd / f, rb / f / 1024.0, gd / f,
               gb / f / 1024.0, pd / f, pb / f / 1024.0, cd / f, cb / f / 1024.0, kd / f, kb / f / 1024.0);
}

void gpu_mirror_present() {
  Mirror& M = g_mirror;
  stream_copy_tick();
  if (!gpu_mirror_on() || std::this_thread::get_id() != M.owner) return;
  ++M.seq;
  mirror_stats_tick();
  {
    std::lock_guard lock(M.ask_lock);
    for (const auto& [phys, bytes] : M.asked) mirror_span(phys, bytes, false);
    M.asked.clear();
  }
  if (M.wanted.empty()) return;
  // at most 4096 pages (16 MiB) a frame; the rest stays wanted
  std::vector<std::uint32_t> take;
  std::vector<std::uint32_t> keep;
  for (const std::uint32_t p : M.wanted) {
    if (M.st[p] == 2u && M.gpu[p] == 1u) {  // watched already: only its bytes are missing on the GPU
      if (take.size() < 4096u) { take.push_back(p); M.gpu[p] = 3u; } else keep.push_back(p);
      continue;
    }
    if (M.st[p] != 1u) continue;  // wanted twice
    if (take.size() < 4096u) { take.push_back(p); M.st[p] = 3u; } else keep.push_back(p);  // (3: not taken twice)
  }
  M.wanted.swap(keep);
  std::sort(take.begin(), take.end());
  MirrorUpdate u;
  u.seq = M.seq;
  for (std::size_t i = 0; i < take.size();) {
    std::size_t j = i + 1;
    const bool armed = M.st[take[i]] == 2u, upload = M.gpu[take[i]] != 0u;
    while (j < take.size() && take[j] == take[j - 1] + 1u && (M.st[take[j]] == 2u) == armed &&
           (M.gpu[take[j]] != 0u) == upload) ++j;
    const std::uint32_t first = take[i], count = static_cast<std::uint32_t>(j - i);
    // armed first (dirty = 0, then write-protected), then copied: a write that lands during the copy marks the page
    // dirty, and the next lookup drops it. A page that is armed already is not armed again (that would hide a write
    // from its watchers); a write to it since then marks it dirty just the same.
    if (!armed)
      for (std::uint32_t p = first; p < first + count; ++p) __atomic_store_n(&M.armed_at[p], 0u, __ATOMIC_SEQ_CST);
    if (!armed && M.t.arm(M.t.user, first, count) != 0) {
      ++M.stats.arm_fail;
      for (std::size_t k = i; k < take.size(); ++k)
        if (M.st[take[k]] != 2u) { M.st[take[k]] = 0u; M.gpu[take[k]] = 0u; }
      mirror_drop_all();
      M.on.store(false, std::memory_order_release);  // tracking does not work here: copies only from now on
      break;
    }
    if (upload) {
      u.runs.push_back(first);
      u.runs.push_back(count);
      const std::size_t at = u.bytes.size();
      u.bytes.resize(at + std::size_t(count) * 4096u);
      std::memcpy(u.bytes.data() + at, M.ram + std::size_t(first) * 4096u, std::size_t(count) * 4096u);
      M.stats.uploaded += count;
    }
    for (std::uint32_t p = first; p < first + count; ++p) {
      if (!armed) { M.st[p] = 2u; __atomic_store_n(&M.armed_at[p], M.seq, __ATOMIC_SEQ_CST); }
      M.gpu[p] = upload ? 2u : 0u;
    }
    if (!armed) M.resident += count;
    i = j;
  }
  if (!u.runs.empty()) M.staged.push(std::move(u));
}

void gpu_mirror_take(std::uint32_t seq, std::vector<MirrorUpdate>& out) {
  Mirror& M = g_mirror;
  M.staged.take_all([&](MirrorUpdate&& u) { M.held.push_back(std::move(u)); });
  while (!M.held.empty() && M.held.front().seq <= seq) {
    out.push_back(std::move(M.held.front()));
    M.held.pop_front();
  }
}

bool append_gpu_decode(const DrawPlan& plan, const DeferredVertices& piece, std::uint32_t first_vertex,
                       GpuDecodeBatch& batch, DecodeScratch& decode_scratch) {
  // SAGAS_GPU_DECODE_MIN=N (default 0): pieces under N vertices stay on the CPU (a pass whose draws are all small
  // then needs no compute pass before it).
  static const std::uint32_t min_vertices = [] {
    const char* e = NIMBUS_DEVENV("SAGAS_GPU_DECODE_MIN");
    return e != nullptr && *e ? static_cast<std::uint32_t>(std::strtoul(e, nullptr, 10)) : 0u;
  }();
  // SAGAS_GPU_DL_CACHE=0: every list draw derived again on every call (as before P3's list cache; A/B and gates).
  static const bool dl_cache = [] {
    const char* e = NIMBUS_DEVENV("SAGAS_GPU_DL_CACHE");
    return !(e != nullptr && e[0] == '0');
  }();
  if (!plan.compact_vertices || piece.draws.empty() || piece.vertex_count < min_vertices) return false;
  const CompactVertexLayout L = compact_vertex_layout(plan.pipeline.shader);
  if (batch.stride != 0u && batch.stride != L.stride) return false;
  if (!decode_scratch.gpu) decode_scratch.gpu = std::make_shared<GpuScratch>();
  GpuScratch& scratch = *static_cast<GpuScratch*>(decode_scratch.gpu.get());
  scratch.trim();
  GpuWalkCache& walks = scratch.walks;
  // Everything is appended to the batch in place; a piece the GPU cannot take is rolled back to these sizes.
  const std::size_t j0 = batch.jobs.size(), f0 = batch.formats.size(), a0 = batch.arrays.size(), r0 = batch.raw_size(),
                    k0 = batch.format_keys.size();
  bool span_declined = false;
  // The raw area is `raw` or, for a batch in a decode arena, its arena region (ext): sized, grown (zero-filled) and
  // appended to the same way. A piece that would overrun the region moves the batch's bytes into `raw` first (rare:
  // the arena keeps a margin per batch), so the region never limits what the GPU takes.
  const auto raw_resize = [&batch](std::size_t n) {
    if (batch.ext == nullptr) { batch.raw.resize(n); return; }
    if (n > batch.ext_size) std::memset(batch.ext + batch.ext_size, 0, n - batch.ext_size);
    batch.ext_size = n;
  };
  const auto raw_reserve = [&batch](std::size_t more) {
    if (batch.ext == nullptr || batch.ext_size + more <= batch.ext_cap) return;
    batch.raw.assign(batch.ext, batch.ext + batch.ext_size);  // spill: the region stays reserved, unused
    batch.ext = nullptr;
    batch.ext_size = batch.ext_cap = 0;
  };
  const auto raw_append = [&batch](const std::uint8_t* p, std::size_t n) {
    if (batch.ext == nullptr) { batch.raw.insert(batch.raw.end(), p, p + n); return; }
    std::memcpy(batch.ext + batch.ext_size, p, n);
    batch.ext_size += n;
  };
  const auto decline = [&] {
    batch.jobs.resize(j0); batch.formats.resize(f0); batch.arrays.resize(a0); raw_resize(r0);
    batch.format_keys.resize(k0);
    gpu_decode_stat(false, piece.vertex_count, 0, 0, span_declined);
    return false;
  };
  const std::uint32_t set_base = static_cast<std::uint32_t>(a0 / kGpuArraySetWords);
  const std::size_t nsets = piece.array_sets.size();
  std::vector<GpuSpan>& spans = scratch.spans;
  spans.assign(nsets * 16u, GpuSpan{});
  std::vector<std::uint32_t>& draw_format = scratch.draw_format;
  std::vector<const WalkLayout*>& draw_walk = scratch.draw_walk;
  draw_format.resize(piece.draws.size());
  draw_walk.resize(piece.draws.size());
  const GpuWalkCache::Entry* last_ce = nullptr;  // the previous draw's format and its index in the batch (consecutive
  std::uint32_t last_fi = kGpuNone;              // draws mostly share one)
  for (std::size_t i = 0; i < piece.draws.size(); ++i) {
    const auto& d = piece.draws[i];
    // A resident list's draw: its derived form, made on the version's first decode (derived again when the format or
    // vertex count it was made for differs).
    GpuDlDraw* c = dl_cache && d.range_key != 0u ? scratch.slot(d.range_key) : nullptr;
    if (c != nullptr && !(c->walk_gen == scratch.walk_gen && c->vertex_count == d.vertex_count &&
                          c->key[0] == d.vcd_lo && c->key[1] == d.vcd_hi && c->key[2] == d.vat[0] &&
                          c->key[3] == d.vat[1] && c->key[4] == d.vat[2])) {
      const std::uint32_t key[5] = {d.vcd_lo, d.vcd_hi, d.vat[0], d.vat[1], d.vat[2]};
      const GpuWalkCache::Entry* ce = walks.find(key);
      if (!ce->ok) return decline();
      if (std::uint64_t(ce->walk.vertex_size) * d.vertex_count > d.payload_size ||
          d.payload_size > draw_payload_avail(piece, d))
        return decline();
      derive_dl_draw(*c, piece, d, key, ce, scratch.walk_gen);
    }
    const GpuWalkCache::Entry* ce;
    if (c != nullptr) {
      ce = c->walk;
    } else {
      const std::uint32_t key[5] = {d.vcd_lo, d.vcd_hi, d.vat[0], d.vat[1], d.vat[2]};
      ce = last_ce != nullptr && std::memcmp(last_ce->key, key, sizeof key) == 0 ? last_ce : walks.find(key);
    }
    if (!ce->ok) return decline();
    const WalkLayout& w = ce->walk;
    std::uint32_t fi = last_fi;
    if (ce != last_ce) {
      fi = kGpuNone;
      for (std::size_t f = 0; f < batch.format_keys.size() / 5u; ++f)
        if (std::memcmp(&batch.format_keys[f * 5u], ce->key, sizeof ce->key) == 0) { fi = static_cast<std::uint32_t>(f); break; }
      if (fi == kGpuNone) {
        fi = static_cast<std::uint32_t>(batch.format_keys.size() / 5u);
        batch.format_keys.insert(batch.format_keys.end(), ce->key, ce->key + 5);
        batch.formats.resize(batch.formats.size() + kGpuFormatWords);
        gpu_format_words(w, L, batch.formats.data() + batch.formats.size() - kGpuFormatWords);
      }
      last_ce = ce;
      last_fi = fi;
    }
    if (std::uint64_t(w.vertex_size) * d.vertex_count > d.payload_size || d.arrays_index >= nsets ||
        d.payload_size > draw_payload_avail(piece, d))
      return decline();
    draw_format[i] = fi;
    draw_walk[i] = &w;
    if (d.vertex_count == 0u) continue;
    if (c != nullptr) {  // the list draw's index ranges into its array set's spans
      GpuSpan* const set_spans = &spans[d.arrays_index * 16u];
      for (std::uint32_t t = 0; t < c->n; ++t) {
        GpuSpan& sp = set_spans[c->attr[t]];
        sp.element = std::max<std::uint32_t>(sp.element, c->element[t]);
        sp.used = true;
        sp.lo = std::min<std::uint32_t>(sp.lo, c->lo[t]);
        sp.hi = std::max<std::uint32_t>(sp.hi, c->hi[t]);
      }
      continue;
    }
    // Any other draw: index span of every indexed attribute this draw reads, per array set: one pass over the vertices
    // for all of them. An 8-bit index on a draw of 64+ vertices takes its whole 256-element range instead of a scan
    // when that range lies inside guest memory (the copy is cheaper than the scan, and it bounds every index the draw
    // can hold).
    IndexColumn idx[16];
    GpuSpan* idx_span[16];
    std::uint32_t nidx = 0, off = 0;
    const auto& arrays = piece.array_sets[d.arrays_index].a;
    for (std::uint32_t k = 0; k < w.entry_count; ++k) {
      const WalkEntry& e = w.entries[k];
      if (e.kind == WalkEntry::kPosMtxIdx || e.kind == WalkEntry::kTexMtxIdx) { off += 1u; continue; }
      if (e.vcd_type == 1u) { off += e.element_size; continue; }
      const std::uint32_t isz = e.vcd_type == 2u ? 1u : 2u;
      GpuSpan& sp = spans[d.arrays_index * 16u + (e.attr & 15u)];
      sp.element = std::max(sp.element, e.element_size);
      sp.used = true;
      const auto& a = arrays[e.attr & 15u];
      if (isz == 1u && d.vertex_count >= 64u && a.data != nullptr &&
          std::uint64_t(255u) * a.stride + sp.element <= a.available) {
        sp.lo = 0u;
        sp.hi = std::max(sp.hi, 255u);
      } else if (nidx < 16u) {
        idx[nidx].off = off;
        idx[nidx].size = isz;
        idx_span[nidx++] = &sp;
      }
      off += isz;
    }
    if (nidx != 0u) {
      // all of the draw's index columns in one pass over its vertices (index_scan.hpp)
      scan_index_columns(draw_payload(piece, d), draw_payload_avail(piece, d), w.vertex_size, d.vertex_count, idx, nidx);
      for (std::uint32_t t = 0; t < nidx; ++t) {
        idx_span[t]->lo = std::min(idx_span[t]->lo, idx[t].lo);
        idx_span[t]->hi = std::max(idx_span[t]->hi, idx[t].hi);
      }
    }
  }
  // What the GPU reads in its copy of guest RAM (gpu_mirror_*: every page of it resident): array spans, and the vertex
  // streams of draws that came from guest RAM (display lists). The rest is copied into the raw area as before.
  std::vector<std::uint8_t>& span_m = scratch.span_mirror;
  std::vector<std::uint8_t>& draw_m = scratch.draw_mirror;
  span_m.assign(nsets * 16u, 0u);
  draw_m.assign(piece.draws.size(), 0u);
  // Streams copied into the raw area: the piece's own copy in one block (internal: draws whose bytes are not in guest
  // RAM, or every draw in the copy-all modes) when any of its draws is not read in place; each list draw read from
  // guest RAM (C3) that is not resident in the GPU copy, one by one (counted as case (b)).
  bool stream_copy = true;
  if (gpu_mirror_on()) {
    Mirror& M = g_mirror;
    for (std::size_t set = 0; set < nsets; ++set)
      for (std::uint32_t attr = 0; attr < 16u; ++attr) {
        const GpuSpan& sp = spans[set * 16u + attr];
        if (!sp.used || sp.lo > sp.hi) continue;
        const auto& a = piece.array_sets[set].a[attr];
        if (a.data == nullptr || a.data < M.ram || a.data >= M.ram + M.size) continue;
        const std::uint64_t begin = std::uint64_t(sp.lo) * a.stride, end = std::uint64_t(sp.hi) * a.stride + sp.element;
        if (end > a.available) continue;
        const std::uint64_t phys0 = static_cast<std::uint64_t>(a.data - M.ram);
        if (mirror_span(static_cast<std::uint32_t>(phys0 + begin), end - begin)) span_m[set * 16u + attr] = 1u;
      }
    stream_copy = false;
    // Pages [ok0, ok1] were found in the mirror and unchanged earlier in this call: a later stream inside them (the
    // draws of one list sit next to each other) needs no second look. The guest does not write memory a queued draw
    // reads before that draw's token is acknowledged, which waits for this call.
    std::uint32_t ok0 = 1u, ok1 = 0u;
    for (std::size_t i = 0; i < piece.draws.size(); ++i) {
      const auto& d = piece.draws[i];
      if (d.stream_phys == kMirrorNone || d.payload_size == 0u) { stream_copy |= d.payload_ext == nullptr; continue; }
      const std::uint32_t p0 = d.stream_phys >> 12;
      const std::uint64_t p1 = (std::uint64_t(d.stream_phys) + d.payload_size - 1u) >> 12;
      if (p0 >= ok0 && p1 <= ok1) { draw_m[i] = 1u; continue; }
      if (!mirror_span(d.stream_phys, d.payload_size)) { stream_copy |= d.payload_ext == nullptr; continue; }
      draw_m[i] = 1u;
      if (ok0 > ok1 || p0 > std::uint64_t(ok1) + 1u || p1 + 1u < ok0) { ok0 = p0; ok1 = static_cast<std::uint32_t>(p1); }
      else { ok0 = std::min(ok0, p0); ok1 = std::max(ok1, static_cast<std::uint32_t>(p1)); }
    }
  }
  // Raw area: the piece's vertex streams, then the array spans (each word-aligned). Every index must fall inside its
  // array (else the CPU decoder handles - and reports - the draw).
  {
    // room for the whole piece: its streams, its spans and their word alignment (moves an arena batch to `raw` if short)
    std::size_t need = 3u + (stream_copy ? piece.payload.size() : 0u);
    for (std::size_t i = 0; i < piece.draws.size(); ++i)
      if (piece.draws[i].payload_ext != nullptr && !draw_m[i]) need += piece.draws[i].payload_size;
    for (std::size_t set = 0; set < nsets; ++set)
      for (std::uint32_t attr = 0; attr < 16u; ++attr) {
        const GpuSpan& sp = spans[set * 16u + attr];
        if (!sp.used || sp.lo > sp.hi || span_m[set * 16u + attr]) continue;
        const auto& a = piece.array_sets[set].a[attr];
        need += 3u + (std::size_t(sp.hi) - sp.lo) * a.stride + sp.element;
      }
    raw_reserve(need);
  }
  const auto align4 = [&] { raw_resize((batch.raw_size() + 3u) & ~std::size_t(3)); };
  align4();
  const std::uint32_t stream_base = static_cast<std::uint32_t>(batch.raw_size());
  if (stream_copy) raw_append(piece.payload.data(), piece.payload.size());
  // (b): list streams not resident in the GPU copy, copied from guest RAM now (before the sync's ack)
  std::vector<std::uint32_t>& ext_at = scratch.stream_at;
  ext_at.assign(piece.draws.size(), 0u);
  std::uint64_t ext_draws = 0, ext_bytes = 0;
  for (std::size_t i = 0; i < piece.draws.size(); ++i) {
    const auto& d = piece.draws[i];
    if (d.payload_ext == nullptr || draw_m[i]) continue;
    ext_at[i] = static_cast<std::uint32_t>(batch.raw_size());
    raw_append(d.payload_ext, d.payload_size);
    ++ext_draws;
    ext_bytes += d.payload_size;
  }
  const std::uint64_t stream_bytes = (stream_copy ? piece.payload.size() : 0u) + ext_bytes;
  batch.arrays.resize(a0 + nsets * kGpuArraySetWords, 0u);
  for (std::size_t set = 0; set < nsets; ++set) {
    for (std::uint32_t attr = 0; attr < 16u; ++attr) {
      const GpuSpan& sp = spans[set * 16u + attr];
      if (!sp.used) continue;
      const auto& a = piece.array_sets[set].a[attr];
      if (sp.lo > sp.hi) continue;  // only zero-vertex draws read it
      const std::uint64_t begin = std::uint64_t(sp.lo) * a.stride, end = std::uint64_t(sp.hi) * a.stride + sp.element;
      if (a.data == nullptr || end > a.available || end - begin > (64u << 20)) return decline();
      std::uint32_t* w = &batch.arrays[a0 + set * kGpuArraySetWords + attr * 4u];
      if (span_m[set * 16u + attr]) {  // read in place: element 0's guest address, the stride, a flag
        w[0] = static_cast<std::uint32_t>(a.data - g_mirror.ram);
        w[1] = a.stride;
        w[2] = 0u;
        w[3] = 0x80000000u | static_cast<std::uint32_t>(std::min<std::uint64_t>(end - begin, 0x7FFFFFFFu));
        ++g_mirror.stats.spans;
        g_mirror.stats.span_bytes += end - begin;
        continue;
      }
      if (gpu_mirror_on()) ++g_mirror.stats.copied;
      align4();
      w[0] = static_cast<std::uint32_t>(batch.raw_size());
      w[1] = a.stride;
      w[2] = sp.lo;
      w[3] = static_cast<std::uint32_t>(end - begin);
      raw_append(a.data + begin, static_cast<std::size_t>(end - begin));
    }
  }
  if (batch.raw_size() > (256u << 20)) return decline();
  const std::uint64_t array_bytes = batch.raw_size() - stream_base - stream_bytes;
  if (array_bytes > 4096u + gpu_span_ratio() * std::uint64_t(piece.vertex_count) * L.stride) {
    span_declined = true;
    return decline();
  }
  // Jobs, in plan vertex order: [0] GPU vertex ordinal (vertices of this batch's jobs before it), [1] vertex count,
  // [2] format, [3] array set, [4] stream byte offset, [5] default position-matrix row, [6] first plan vertex,
  // [7] stream bytes per vertex | stream in the GPU's copy of guest RAM << 30 ([4] is then its guest address) | byte
  // dequantisation << 31.
  // (written in place: a vector insert of each job's 8 words was a memmove call per draw, 13% of the decode thread)
  std::uint32_t vertex = first_vertex, ordinal = batch.vertex_count;
  const std::size_t jobs_at = batch.jobs.size();
  batch.jobs.resize(jobs_at + piece.draws.size() * kGpuJobWords);
  std::uint32_t* job = batch.jobs.data() + jobs_at;
  std::uint64_t mirror_streams = 0, mirror_stream_bytes = 0;
  for (std::size_t i = 0; i < piece.draws.size(); ++i, job += kGpuJobWords) {
    const auto& d = piece.draws[i];
    const bool in_mirror = draw_m[i] != 0u;
    if (in_mirror) { ++mirror_streams; mirror_stream_bytes += d.payload_size; }
    job[0] = ordinal;
    job[1] = d.vertex_count;
    job[2] = draw_format[i];
    job[3] = set_base + d.arrays_index;
    job[4] = in_mirror ? d.stream_phys
                       : d.payload_ext != nullptr ? ext_at[i] : stream_base + static_cast<std::uint32_t>(d.payload_offset);
    job[5] = d.current_pn_matrix * 3u;
    job[6] = vertex;
    job[7] = draw_walk[i]->vertex_size | (in_mirror ? 0x40000000u : 0u) | (bits(d.vat[0], 1, 30) != 0u ? 0x80000000u : 0u);
    vertex += d.vertex_count;
    ordinal += d.vertex_count;
  }
  g_mirror.stats.streams += mirror_streams;
  g_mirror.stats.stream_bytes += mirror_stream_bytes;
  if (ext_draws != 0u) {
    g_stream_copies.gpu_draws.fetch_add(ext_draws, std::memory_order_relaxed);
    g_stream_copies.gpu_bytes.fetch_add(ext_bytes, std::memory_order_relaxed);
  }
  batch.vertex_count += vertex - first_vertex;
  batch.stride = L.stride;
  batch.array_bytes += static_cast<std::uint32_t>(array_bytes);
  gpu_decode_stat(true, vertex - first_vertex, batch.raw_size() - r0, array_bytes, false);
  return true;
}

// S1 (ack by snapshot): the guest reads of a CPU-decoded piece, taken before the sync is acknowledged so the decode can
// run after it. Every indexed attribute's span over the piece's draws ([lo * stride, hi * stride + element)) is copied
// into one buffer the piece owns, and the binding is pointed at the copy so that index i still reads element i
// (data = copy - lo * stride; available ends at the span's end). Spans come from the resident-list form (P3) when the
// draw has one, else from one scan of the draw's index columns.
namespace {
struct SnapshotStats {
  std::uint64_t pieces = 0, bytes = 0, refused = 0;
  std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
};
SnapshotStats g_snapshot_stats;  // decode thread only
void snapshot_stat(bool taken, std::uint64_t bytes) {
  SnapshotStats& st = g_snapshot_stats;
  if (taken) { ++st.pieces; st.bytes += bytes; } else ++st.refused;
  const auto now = std::chrono::steady_clock::now();
  const double secs = std::chrono::duration<double>(now - st.since).count();
  if (secs < 2.0) return;
  std::fprintf(stderr, "[s1] %.1fs: %llu CPU-decoded pieces snapshot before the ack (%.2f MB of array spans), %llu "
               "decoded before the ack instead\n", secs, (unsigned long long)st.pieces, st.bytes / 1048576.0,
               (unsigned long long)st.refused);
  st = SnapshotStats{};
  st.since = now;
}
}  // namespace

// C3 (c): the list draws' vertex streams (still in guest RAM) into the piece's own copy, so the decode after the ack
// reads no guest RAM.
static void snapshot_list_streams(DeferredVertices& piece) {
  std::uint64_t n = 0, bytes = 0;
  for (const auto& d : piece.draws)
    if (d.payload_ext != nullptr) bytes += d.payload_size;
  if (bytes == 0u) return;
  piece.payload.reserve(piece.payload.size() + bytes);  // one allocation, not one per stream
  bytes = 0;
  for (auto& d : piece.draws) {
    if (d.payload_ext == nullptr) continue;
    d.payload_offset = piece.payload.size();
    piece.payload.insert(piece.payload.end(), d.payload_ext, d.payload_ext + d.payload_size);
    d.payload_ext = nullptr;
    ++n;
    bytes += d.payload_size;
  }
  if (n != 0u) {
    g_stream_copies.cpu_draws.fetch_add(n, std::memory_order_relaxed);
    g_stream_copies.cpu_bytes.fetch_add(bytes, std::memory_order_relaxed);
  }
}

// S1b snapshot buffers: power-of-two classes from 4 KiB to 64 MiB (the largest snapshot taken); each thread keeps the
// buffers it frees (64 per class, 64 MiB in all) for its next snapshots.
namespace {
constexpr unsigned kSnapClasses = 15;
constexpr std::size_t kSnapKeep = 64, kSnapKeepBytes = std::size_t(64) << 20;
thread_local bool t_snapshot_pool_gone = false;  // after the thread's pool is destroyed (thread or process exit)
struct SnapshotPool {
  std::vector<std::uint8_t*> free[kSnapClasses];
  std::size_t kept = 0;
  ~SnapshotPool() {
    t_snapshot_pool_gone = true;
    for (auto& v : free)
      for (std::uint8_t* q : v) delete[] q;
  }
};
thread_local SnapshotPool t_snapshot_pool;
}  // namespace

std::uint8_t* SnapshotBuffer::reset(std::size_t bytes) {
  release();
  if (bytes == 0u) return nullptr;
  unsigned c = 0;
  while (c < kSnapClasses && (std::size_t(4096) << c) < bytes) ++c;
  if (c == kSnapClasses || t_snapshot_pool_gone) { p = new std::uint8_t[bytes]; cls = 0xFFu; return p; }
  auto& v = t_snapshot_pool.free[c];
  if (!v.empty()) { p = v.back(); v.pop_back(); t_snapshot_pool.kept -= std::size_t(4096) << c; }
  else p = new std::uint8_t[std::size_t(4096) << c];
  cls = static_cast<std::uint8_t>(c);
  return p;
}

void SnapshotBuffer::release() {
  if (p == nullptr) return;
  if (cls != 0xFFu && !t_snapshot_pool_gone) {
    const std::size_t size = std::size_t(4096) << cls;
    auto& v = t_snapshot_pool.free[cls];
    if (v.size() < kSnapKeep && t_snapshot_pool.kept + size <= kSnapKeepBytes) {
      v.push_back(p);
      t_snapshot_pool.kept += size;
      p = nullptr;
      return;
    }
  }
  delete[] p;
  p = nullptr;
}

bool snapshot_deferred_arrays(DeferredVertices& piece, SnapshotBuffer& owned, DecodeScratch& decode_scratch) {
  const std::size_t nsets = piece.array_sets.size();
  if (piece.draws.empty()) return true;
  if (nsets == 0u) { snapshot_list_streams(piece); return true; }
  if (!decode_scratch.gpu) decode_scratch.gpu = std::make_shared<GpuScratch>();
  GpuScratch& scratch = *static_cast<GpuScratch*>(decode_scratch.gpu.get());
  scratch.trim();
  std::vector<GpuSpan>& spans = scratch.spans;
  spans.assign(nsets * 16u, GpuSpan{});
  const GpuWalkCache::Entry* last_ce = nullptr;
  for (const auto& d : piece.draws) {
    if (d.vertex_count == 0u) continue;
    if (d.arrays_index >= nsets || d.payload_size > draw_payload_avail(piece, d)) return snapshot_stat(false, 0), false;
    const std::uint32_t key[5] = {d.vcd_lo, d.vcd_hi, d.vat[0], d.vat[1], d.vat[2]};
    GpuDlDraw* c = d.range_key != 0u ? scratch.slot(d.range_key) : nullptr;
    const GpuWalkCache::Entry* ce = c != nullptr && c->walk_gen == scratch.walk_gen && c->vertex_count == d.vertex_count &&
                                            std::memcmp(c->key, key, sizeof key) == 0
                                        ? c->walk
                                        : (last_ce != nullptr && std::memcmp(last_ce->key, key, sizeof key) == 0 ? last_ce
                                                                                                               : scratch.walks.find(key));
    last_ce = ce;
    if (!ce->ok || std::uint64_t(ce->walk.vertex_size) * d.vertex_count > d.payload_size) return snapshot_stat(false, 0), false;
    if (c != nullptr && !(c->walk == ce && c->walk_gen == scratch.walk_gen && c->vertex_count == d.vertex_count))
      derive_dl_draw(*c, piece, d, key, ce, scratch.walk_gen);
    GpuSpan* const set_spans = &spans[d.arrays_index * 16u];
    if (c != nullptr) {
      for (std::uint32_t t = 0; t < c->n; ++t) {
        GpuSpan& sp = set_spans[c->attr[t]];
        sp.element = std::max<std::uint32_t>(sp.element, c->element[t]);
        sp.used = true;
        sp.lo = std::min<std::uint32_t>(sp.lo, c->lo[t]);
        sp.hi = std::max<std::uint32_t>(sp.hi, c->hi[t]);
      }
      continue;
    }
    const WalkLayout& w = ce->walk;
    IndexColumn idx[16];
    GpuSpan* idx_span[16];
    std::uint32_t nidx = 0, off = 0;
    for (std::uint32_t k = 0; k < w.entry_count; ++k) {
      const WalkEntry& e = w.entries[k];
      if (e.kind == WalkEntry::kPosMtxIdx || e.kind == WalkEntry::kTexMtxIdx) { off += 1u; continue; }
      if (e.vcd_type == 1u) { off += e.element_size; continue; }
      const std::uint32_t isz = e.vcd_type == 2u ? 1u : 2u;
      GpuSpan& sp = set_spans[e.attr & 15u];
      sp.element = std::max(sp.element, e.element_size);
      sp.used = true;
      if (nidx < 16u) { idx[nidx].off = off; idx[nidx].size = isz; idx_span[nidx++] = &sp; }
      off += isz;
    }
    scan_index_columns(draw_payload(piece, d), draw_payload_avail(piece, d), w.vertex_size, d.vertex_count, idx, nidx);
    for (std::uint32_t t = 0; t < nidx; ++t) {
      idx_span[t]->lo = std::min(idx_span[t]->lo, idx[t].lo);
      idx_span[t]->hi = std::max(idx_span[t]->hi, idx[t].hi);
    }
  }
  // sizes first (one allocation: the bindings point into it), then the copies
  std::uint64_t total = 0;
  for (std::size_t i = 0; i < nsets * 16u; ++i) {
    const GpuSpan& sp = spans[i];
    const auto& a = piece.array_sets[i / 16u].a[i % 16u];
    if (!sp.used || sp.lo > sp.hi || a.data == nullptr) continue;
    const std::uint64_t begin = std::uint64_t(sp.lo) * a.stride, end = std::uint64_t(sp.hi) * a.stride + sp.element;
    if (end > a.available) return snapshot_stat(false, 0), false;  // the decoder's own range check decides there
    total += (end - begin + 15u) & ~std::uint64_t(15);
  }
  if (total > (64u << 20)) return snapshot_stat(false, 0), false;
  owned.reset(static_cast<std::size_t>(total));
  std::uint64_t at = 0;
  for (std::size_t i = 0; i < nsets * 16u; ++i) {
    const GpuSpan& sp = spans[i];
    auto& a = piece.array_sets[i / 16u].a[i % 16u];
    if (!sp.used || sp.lo > sp.hi || a.data == nullptr) continue;
    const std::uint64_t begin = std::uint64_t(sp.lo) * a.stride, end = std::uint64_t(sp.hi) * a.stride + sp.element;
    std::memcpy(owned.get() + at, a.data + begin, static_cast<std::size_t>(end - begin));
    a.data = reinterpret_cast<const std::uint8_t*>(reinterpret_cast<std::uintptr_t>(owned.get() + at) - begin);
    a.available = end;
    at += (end - begin + 15u) & ~std::uint64_t(15);
  }
  snapshot_list_streams(piece);
  snapshot_stat(true, total);
  return true;
}

// The compute shader of graphics/aurora/lib/gfx/gpu_decode.cpp, step for step, over the block submit() builds (header,
// jobs, formats, array sets, raw), with the output base at plan vertex 0.
void gpu_decode_emulate(const GpuDecodeBatch& b, std::uint32_t* V) {
  if (b.empty() || b.vertex_count == 0u) return;
  const std::uint32_t J = static_cast<std::uint32_t>(b.jobs.size()), F = static_cast<std::uint32_t>(b.formats.size()),
                      A = static_cast<std::uint32_t>(b.arrays.size()),
                      R = static_cast<std::uint32_t>((b.raw.size() + 3u) / 4u);
  std::vector<std::uint32_t> S(8u + J + F + A + R, 0u);
  S[0] = J / kGpuJobWords; S[1] = F / kGpuFormatWords; S[2] = 8u; S[3] = 8u + J; S[4] = 8u + J + F;
  S[5] = 8u + J + F + A; S[6] = b.vertex_count; S[7] = b.stride;
  std::memcpy(S.data() + 8u, b.jobs.data(), std::size_t(J) * 4u);
  std::memcpy(S.data() + 8u + J, b.formats.data(), std::size_t(F) * 4u);
  std::memcpy(S.data() + 8u + J + F, b.arrays.data(), std::size_t(A) * 4u);
  std::memcpy(S.data() + 8u + J + F + A, b.raw.data(), b.raw.size());
  const auto at = [&](std::uint32_t w) -> std::uint32_t { return w < S.size() ? S[w] : 0u; };  // robust reads
  const auto b8 = [&](std::uint32_t a) { return (at(a >> 2) >> ((a & 3u) * 8u)) & 0xFFu; };
  const auto be16 = [&](std::uint32_t a) { return (b8(a) << 8) | b8(a + 1u); };
  const auto be24 = [&](std::uint32_t a) { return (b8(a) << 16) | (b8(a + 1u) << 8) | b8(a + 2u); };
  const auto be32 = [&](std::uint32_t a) { return (b8(a) << 24) | (b8(a + 1u) << 16) | (b8(a + 2u) << 8) | b8(a + 3u); };
  const auto csize = [](std::uint32_t f) -> std::uint32_t { return f <= 1u ? 1u : f <= 3u ? 2u : f <= 7u ? 4u : 0u; };
  const auto comp = [&](std::uint32_t a, std::uint32_t f, std::uint32_t frac, bool dq) -> std::uint32_t {
    std::int32_t w;
    switch (f) {
    case 0u: w = static_cast<std::int32_t>(b8(a)); break;
    case 1u: w = static_cast<std::int8_t>(b8(a)); break;
    case 2u: w = static_cast<std::int32_t>(be16(a)); break;
    case 3u: w = static_cast<std::int16_t>(be16(a)); break;
    default: return f < 8u ? be32(a) : 0u;
    }
    std::uint32_t sh = frac & 31u;
    if (f < 2u && !dq) sh = 0u;
    const float scale = std::bit_cast<float>((127u - sh) << 23);
    return std::bit_cast<std::uint32_t>(static_cast<float>(w) * scale);
  };
  const auto x4 = [](std::uint32_t v) { return (v & 15u) * 17u; };
  const auto x5 = [](std::uint32_t v) { return ((v & 31u) << 3) | ((v & 31u) >> 2); };
  const auto x6 = [](std::uint32_t v) { return ((v & 63u) << 2) | ((v & 63u) >> 4); };
  const auto color = [&](std::uint32_t a, std::uint32_t f) {
    std::uint32_t r = 255u, g = 255u, bl = 255u, al = 255u;
    if (f == 0u) { const std::uint32_t c = be16(a); r = x5(c >> 11); g = x6(c >> 5); bl = x5(c); }
    else if (f == 3u) { const std::uint32_t c = be16(a); r = x4(c >> 12); g = x4(c >> 8); bl = x4(c >> 4); al = x4(c); }
    else if (f == 4u) { const std::uint32_t c = be24(a); r = x6(c >> 18); g = x6(c >> 12); bl = x6(c >> 6); al = x6(c); }
    else if (f == 1u || f == 2u || f == 5u) { r = b8(a); g = b8(a + 1u); bl = b8(a + 2u); if (f == 5u) al = b8(a + 3u); }
    return r | (g << 8) | (bl << 16) | (al << 24);
  };
  const std::uint32_t B = 0u;
  const std::uint32_t job_count = S[B], jobs = B + S[B + 2u], formats = B + S[B + 3u], arrays = B + S[B + 4u];
  const std::uint32_t raw = (B + S[B + 5u]) * 4u, stride_words = S[B + 7u] / 4u;
  for (std::uint32_t g = 0; g < S[6]; ++g) {
    std::uint32_t lo = 0u, hi = job_count;
    while (hi - lo > 1u) {
      const std::uint32_t mid = (lo + hi) / 2u;
      if (at(jobs + mid * 8u) <= g) lo = mid; else hi = mid;
    }
    const std::uint32_t Jw = jobs + lo * 8u;
    const std::uint32_t v = g - at(Jw);
    const std::uint32_t fmt = formats + at(Jw + 2u) * 148u, aset = arrays + at(Jw + 3u) * 64u;
    const std::uint32_t vs = at(Jw + 7u) & 0x3FFFFFFFu;  // (bit 30: stream in the GPU copy of RAM - never set while the emulator runs: verify keeps the mirror off)
    const bool dq = (at(Jw + 7u) >> 31) != 0u;
    const std::uint32_t vbase = raw + at(Jw + 4u) + v * vs;
    const std::uint32_t ow = (at(Jw + 6u) + v) * stride_words;
    for (std::uint32_t k = 0; k < stride_words; ++k) V[ow + k] = 0u;
    V[ow + 3u] = at(Jw + 5u);
    const std::uint32_t tmo = at(fmt + 1u);
    std::uint32_t tm0 = 0u, tm1 = 0u;
    const std::uint32_t n = at(fmt);
    for (std::uint32_t i = 0; i < n && i < kGpuMaxEntries; ++i) {
      const std::uint32_t e = fmt + 4u + i * 6u;
      const std::uint32_t w0 = at(e), w1 = at(e + 1u), w2 = at(e + 2u);
      const std::uint32_t kind = w0 & 0xFFu, attr = (w0 >> 8) & 0xFFu, vt = (w0 >> 16) & 0xFFu, cf = w0 >> 24;
      const std::uint32_t cnt = w1 & 0xFFu, frac = (w1 >> 8) & 0xFFu, slot = (w1 >> 16) & 0xFFu;
      const std::uint32_t sa = vbase + (w2 >> 16);
      if (kind == 0u) { V[ow + 3u] = b8(sa); continue; }
      if (kind == 1u) {
        if (slot < 8u) {
          const std::uint32_t sh = (slot % 4u) * 8u, byte = b8(sa) << sh;
          if (slot < 4u) tm0 = (tm0 & ~(0xFFu << sh)) | byte; else tm1 = (tm1 & ~(0xFFu << sh)) | byte;
        }
        continue;
      }
      std::uint32_t el = sa;
      if (vt != 1u) {
        std::uint32_t idx = b8(sa);
        if (vt != 2u) idx = be16(sa);
        const std::uint32_t Aw = aset + attr * 4u;
        el = raw + at(Aw) + (idx - at(Aw + 2u)) * at(Aw + 1u);
      }
      const std::uint32_t sz = csize(cf);
      if (kind == 2u) {
        const std::uint32_t m = std::min(cnt, 3u);
        for (std::uint32_t c = 0; c < m; ++c) V[ow + c] = comp(el + c * sz, cf, frac, dq);
        if (m == 2u) V[ow + 2u] = 0u;
      } else if (kind == 4u) {
        const std::uint32_t o = at(e + 3u) & 0xFFFFu;
        if (o != 0xFFFFu) V[ow + o / 4u] = color(el, cf);
      } else if (kind == 5u) {
        const std::uint32_t o = at(e + 3u) & 0xFFFFu;
        if (o != 0xFFFFu) {
          V[ow + o / 4u] = comp(el, cf, frac, dq);
          V[ow + o / 4u + 1u] = cnt >= 2u ? comp(el + sz, cf, frac, dq) : 0u;
        }
      } else if (kind == 3u) {
        for (std::uint32_t q = 0; q < 3u; ++q) {
          const std::uint32_t w = at(e + 3u + q), o = w & 0xFFFFu;
          if (o != 0xFFFFu) {
            const std::uint32_t src = el + (w >> 16) * sz;
            for (std::uint32_t c = 0; c < 3u; ++c) V[ow + o / 4u + c] = comp(src + c * sz, cf, frac, true);
          }
        }
      }
    }
    if (tmo != 0xFFFFFFFFu) { V[ow + tmo / 4u] = tm0; V[ow + tmo / 4u + 1u] = tm1; }
  }
}

}  // namespace nimbus::gxcore
