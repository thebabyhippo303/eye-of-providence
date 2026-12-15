// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
//
// GX fog for the WGSL fragment stage: emit_fog appends the fog factor
// computation and the blend of PREV rgb toward the fog colour.
//
// Exactness: the depth, eye-distance, range and density expressions keep the
// reference renderer's operands and order (integer B - Zs before the float
// conversion, the range table's fract() weight, the two-step backwards
// exponential squared).

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>

#include <cstdint>
#include <string_view>

#include "gxcore_internal.hpp"

#include "nimbus/gxcore/shader.hpp"

namespace nimbus::gxcore {
namespace {

// One statement of the fragment body: the body indent, the text, the terminator.
void put_stmt(std::string& code, std::string_view text) { code.append("    ").append(text).append(";\n"); }

// Entry `index` (a u32 expression) of the 10-entry range table, stored as three vec4 rows.
std::string range_entry(const char* index) {
  return std::string("psc.fogrange[") + index + " >> 2u][" + index + " & 3u]";
}

}  // namespace

// Fog runs after the alpha test and pulls PREV rgb toward the fog colour. Zs, the 24-bit screen depth (0 near,
// 2^24 - 1 far), is the TEV body's `zcoord` when it built one (per-pixel depth, or a z texture); otherwise it is
// built here from the z-freeze plane or from the reversed host depth.
void fog_wgsl(std::string& out, const ShaderKey& key) {
  if (key.fog_fsel == static_cast<std::uint8_t>(FogType::Off))
    return;
  out.append("    // fog\n");
  if (const bool own_zcoord = key.per_pixel_depth == 0u && key.ztex_op == 0u; own_zcoord) {
    if (key.zfreeze) {
      put_stmt(out, "let fogzpix = in.pos.xy * psc.efbscale.xy");
      put_stmt(out, "var zcoord = i32(psc.zslope.z + psc.zslope.x * fogzpix.x + psc.zslope.y * fogzpix.y)");
    } else {
      put_stmt(out, "var zcoord = i32((1.0 - in.pos.z) * 16777216.0)");
    }
    put_stmt(out, "zcoord = clamp(zcoord, 0, 16777215)");
  }
  // Eye depth: perspective A / (B - (Zs >> B_shift)) with the subtraction in integers; orthographic A * Zs.
  if (key.fog_proj == static_cast<std::uint8_t>(FogProjection::Perspective)) {
    const std::string fog_a = "psc.fogf.x", fog_b = "psc.fogi.y", b_shift = "u32(psc.fogi.w)";
    put_stmt(out, "var foge = (" + fog_a + " * 16777216.0) / f32(" + fog_b + " - (zcoord >> " + b_shift + "))");
  } else
    put_stmt(out, "var foge = psc.fogf.x * f32(zcoord) / 16777216.0");
  // Range adjustment: away from the centre column (fogf.z) the eye depth grows by sqrt(ofs^2 + k^2) / k, k read
  // from the table by linear interpolation; fogf.w is the viewport width.
  if (key.fog_range != 0u) {
    const std::string vp_width = "psc.fogf.w", centre = "psc.fogf.z";
    put_stmt(out, "let fogofs = (2.0 * (in.pos.x / " + vp_width + ")) - 1.0 - " + centre);
    put_stmt(out, "let fogidx = clamp(9.0 - abs(fogofs) * 9.0, 0.0, 9.0)");
    put_stmt(out, "let fogi0 = u32(fogidx)");
    put_stmt(out, "let fogi1 = fogi0 + 1u");
    put_stmt(out, "let fogk0 = " + range_entry("fogi0"));
    put_stmt(out, "let fogk1 = " + range_entry("fogi1"));
    put_stmt(out, "let fogk = mix(fogk0, fogk1, fract(fogidx))");
    put_stmt(out, "let fogadj = sqrt(fogofs * fogofs + fogk * fogk) / fogk");
    put_stmt(out, "foge = foge * fogadj");
  }
  put_stmt(out, "var fogv = clamp(foge - psc.fogf.y, 0.0, 1.0)");
  // Density curves of the exponential selects (4-7); linear (and the unused codes) keep the factor.
  switch (key.fog_fsel) {
    case static_cast<std::uint8_t>(FogType::Exp):
      put_stmt(out, "fogv = 1.0 - exp2(-8.0 * fogv)");
      break;
    case static_cast<std::uint8_t>(FogType::ExpSq):
      put_stmt(out, "fogv = 1.0 - exp2(-8.0 * fogv * fogv)");
      break;
    case static_cast<std::uint8_t>(FogType::BackwardsExp):
      put_stmt(out, "fogv = exp2(-8.0 * (1.0 - fogv))");
      break;
    case static_cast<std::uint8_t>(FogType::BackwardsExpSq):
      put_stmt(out, "fogv = 1.0 - fogv");
      put_stmt(out, "fogv = exp2(-8.0 * fogv * fogv)");
      break;
    default:
      break;
  }
  // World FX banded fog (litchan[3].cel 0x08, renderer-tagged fogged draws): the fog factor in 3 flat steps with
  // soft edges one pixel wide (anime painted depth). NIMBUS_WFX_FOGBAND_LEVELS=N (3).
  if ((key.litchan[3].cel & 0x88u) == 0x08u) {
    static const std::string bands = [] {
      int n = 3;
      if (const char* e = std::getenv("NIMBUS_WFX_FOGBAND_LEVELS")) n = std::max(2, std::atoi(e));
      char b[400];
      std::snprintf(b, sizeof b,
                    "    let fogq = fogv * %d.0;\n"
                    "    let fogw = clamp(fwidth(fogq), 0.01, 0.5);\n"
                    "    fogv = clamp((floor(fogq) + smoothstep(0.5 - fogw, 0.5 + fogw, fract(fogq))) / %d.0, 0.0, 1.0);\n",
                    n, n);
      return std::string(b);
    }();
    emit(out, bands.c_str());
  }
  // Integer blend toward the fog colour with weight round(fogv * 256); alpha untouched.
  put_stmt(out, "let fogwt = i32(round(fogv * 256.0))");
  put_stmt(out, "prev = vec4i((prev.rgb * (256 - fogwt) + psc.fogcolor.rgb * fogwt) >> vec3u(8u), prev.a)");
}

}  // namespace nimbus::gxcore
