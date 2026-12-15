// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Eye of Providence, GameCube: the 16-bit depth of an RGB565_Z16 EFB (PE control BP 0x43 bits 0-2 = 2; the depth format,
// zcmode, in bits 3-5). The EFB keeps a 16-bit code of each 24-bit depth, and the depth test compares codes.
//   - zcmode 0, linear: the low 8 bits are dropped (Nintendo US6618048).
//   - zcmode 1, 14e2 ("near"), and 2, 13e3 ("mid"): a 2- or 3-bit exponent counting the depth's leading ones (at most 3
//     or 7), then a 14- or 13-bit mantissa, the next bits after the run of ones; below the cap the zero that ends the run
//     is not stored (US6618048's exponent and shift tables).
//   - zcmode 3, 12e4 ("far"): a 4-bit exponent (at most 12 ones), then 12 bits. Only Dolphin's CompressZ16 defines it,
//     reverse-engineered from SDK code and not tested on hardware.
//   - zcmode 4-7, the inverted forms: named in the patents, defined nowhere. The depth stays 24-bit, as before.
// Every code is monotonic in the depth, so comparing codes is comparing the depths with each code's dropped bits
// cleared (z16_quantize): the EFB depth here holds such values. Not modelled: the anti-aliasing (three samples a pixel)
// and what a depth copy of a Z16 EFB returns (nothing documents it: copies read the quantized 24-bit values).
#include <cstdint>
#include <string>

namespace eop::gx_z16 {

// 0: 24-bit depth; 1-4: linear, 14e2, 13e3, 12e4.
inline unsigned mode(std::uint8_t pixel_format, std::uint8_t zcmode) { return pixel_format == 2u && zcmode <= 3u ? zcmode + 1u : 0u; }

// The low bits a depth's code drops.
inline unsigned dropped(std::uint32_t z24, unsigned m) {
  if (m <= 1u) return m == 1u ? 8u : 0u;
  static constexpr unsigned kMantissa[3] = {14u, 13u, 12u}, kCap[3] = {3u, 7u, 12u};
  const unsigned man = kMantissa[m - 2u], cap = kCap[m - 2u];
  unsigned ones = 0;
  while (ones < cap && ((z24 >> (23u - ones)) & 1u)) ++ones;
  return ones < cap ? 23u - ones - man : 24u - cap - man;
}
inline std::uint32_t quantize(std::uint32_t z24, unsigned m) {
  z24 &= 0xFFFFFFu;
  const unsigned s = dropped(z24, m);
  return (z24 >> s) << s;
}

// The draw shader with its depth written quantized: the entry point is kept as gx_z16_inner, and a new entry returns
// the same outputs plus frag_depth: the shader's own depth (a per-pixel depth) or the rasterised one, quantized. A depth
// is read as gxcore's per-pixel depth reads it, z = (1 - d) 2^24 truncated (exact for 1 - z / 2^24, and z again for the
// viewport's 1 - z / (2^24 - 1)), and written 1 - q / 2^24, exactly, as the clear writes it (eop_gc_copy.cpp): a draw and
// a clear of the same code hold the same value.
inline std::string with_depth(const std::string& program, unsigned m) {
  if (m == 0u) return program;
  const std::string head = "@fragment\nfn fs_main(in: VertexOut) -> ";
  const std::size_t at = program.find(head);
  if (at == std::string::npos) return program;
  const std::size_t type_at = at + head.size(), brace = program.find(" {", type_at);
  if (brace == std::string::npos) return program;
  const std::string type = program.substr(type_at, brace - type_at);
  std::string out = program;
  std::string shift;
  if (m == 1u) shift = "8u";
  else {
    const char* man = m == 2u ? "14u" : m == 3u ? "13u" : "12u";
    const char* cap = m == 2u ? "3u" : m == 3u ? "7u" : "12u";
    shift = std::string("select(24u - ") + cap + " - " + man + ", 23u - ones - " + man + ", ones < " + cap + ")";
  }
  std::string fns = "\n// RGB565_Z16 depth (eop_gc_z16.hpp)\nfn gx_z16(d: f32) -> f32 {\n"
                    "  let z = min(u32(clamp(1.0 - d, 0.0, 1.0) * 16777216.0), 16777215u);\n";
  if (m != 1u) fns += "  let ones = min(countLeadingZeros(~(z << 8u)), " + std::string(m == 2u ? "3u" : m == 3u ? "7u" : "12u") + ");\n";
  fns += "  let s = " + shift + ";\n  return 1.0 - f32((z >> s) << s) / 16777216.0;\n}\n";
  if (type == "@location(0) vec4f") {
    out.replace(at, brace - at, "fn gx_z16_inner(in: VertexOut) -> vec4f");
    out += fns + "struct GxZ16Out { @location(0) color: vec4f, @builtin(frag_depth) depth: f32, };\n"
                 "@fragment\nfn fs_main(in: VertexOut) -> GxZ16Out {\n"
                 "  return GxZ16Out(gx_z16_inner(in), gx_z16(in.pos.z));\n}\n";
    return out;
  }
  // a struct: the same members, plus frag_depth when it has none
  const std::string def = "struct " + type + " {";
  const std::size_t s0 = program.find(def), s1 = s0 == std::string::npos ? s0 : program.find("};", s0);
  if (s1 == std::string::npos) return program;
  std::string members, args;
  bool has_depth = false;
  std::size_t p = s0 + def.size();
  while (p < s1) {
    const std::size_t e = program.find(',', p);
    if (e == std::string::npos || e > s1) break;
    std::string member = program.substr(p, e - p);
    while (!member.empty() && (member.front() == '\n' || member.front() == ' ')) member.erase(0, 1);
    const std::size_t colon = member.find(':');
    if (colon != std::string::npos) {
      std::size_t n0 = member.rfind(' ', colon - 1);
      const std::string name = member.substr(n0 == std::string::npos ? 0 : n0 + 1, colon - (n0 == std::string::npos ? 0 : n0 + 1));
      members += "  " + member + ",\n";
      if (name == "depth") { has_depth = true; args += std::string(args.empty() ? "" : ", ") + "gx_z16(r.depth)"; }
      else args += std::string(args.empty() ? "" : ", ") + "r." + name;
    }
    p = e + 1;
  }
  if (!has_depth) {
    members += "  @builtin(frag_depth) depth: f32,\n";
    args += std::string(args.empty() ? "" : ", ") + "gx_z16(in.pos.z)";
  }
  out.replace(at, brace - at, "fn gx_z16_inner(in: VertexOut) -> " + type);
  out += fns + "struct GxZ16Out {\n" + members + "};\n@fragment\nfn fs_main(in: VertexOut) -> GxZ16Out {\n"
         "  let r = gx_z16_inner(in);\n  return GxZ16Out(" + args + ");\n}\n";
  return out;
}

}  // namespace eop::gx_z16
