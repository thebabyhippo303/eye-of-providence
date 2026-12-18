// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
//
// GX colour channel lighting as WGSL vertex-stage functions. Each channel
// becomes calc_lighting_chn<j>(base, pos, _normal) -> vec4f, computing the
// transform unit's light directions and attenuation in float (the XF unit is a
// float pipeline) and accumulating every light's contribution in signed
// integer 0..255 colour units, then applying the material multiply in
// integer math. WGSL notes: integer vectors are vec3i/vec4i, conditionals are
// select(), and a multi-lane swizzle cannot be assigned, so RGB updates
// rebuild the whole vector while alpha updates write lane a alone.
//
// Exactness: the float expressions (directions, attenuation, the diffuse
// product) keep the reference renderer's operands and order term for term.

#include "gxcore_internal.hpp"

#include "nimbus/gxcore/shader.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace nimbus::gxcore {
namespace {

// A statement inside a light's block (three indents) and one at the top of the function body (one indent).
void in_light(std::string& code, std::string_view text) { code.append(12, ' ').append(text).append(";\n"); }
void in_fn(std::string& code, std::string_view text) { code.append(4, ' ').append(text).append(";\n"); }

// Member `field` of light `index` of the vertex constants.
std::string light_field(int index, std::string_view field) {
  return "vsc.lights[" + std::to_string(index) + "]." + std::string(field);
}

// The vertex colour, or one lane of it, in 0..255 integer units.
const char* const kBase255 = "vec4i(round(base * 255.0))";
const char* const kBaseAlpha255 = "i32(round(base.w * 255.0))";

// The angle and distance attenuation of light i into `attn` (and the direction into `ldir`).
void attenuate(std::string& out, const LightChanKey& ch, int i) {
  const std::string pos = light_field(i, "pos.xyz");
  switch (static_cast<AttenuationFunc>(ch.attnfunc)) {
    case AttenuationFunc::Spec: {
      // Specular: N . half-angle (the light's dir), zero with the light behind; the polynomials run in that term.
      in_light(out, "ldir = normalize(" + pos + " - pos)");
      in_light(out, "attn = select(0.0, max(0.0, dot(_normal, " + light_field(i, "dir.xyz") +
                        ")), dot(_normal, ldir) >= 0.0)");
      in_light(out, "catt = " + light_field(i, "cosatt.xyz"));
      const std::string dist = light_field(i, "distatt.xyz");
      in_light(out, "datt = " + (static_cast<DiffuseFunc>(ch.diffusefunc) == DiffuseFunc::None
                                     ? dist
                                     : "normalize(" + dist + ")"));
      const std::string poly = "vec3f(1.0, attn, attn*attn)";
      in_light(out, "attn = max(0.0, dot(catt, " + poly + ")) / dot(datt, " + poly + ")");
      break;
    }
    case AttenuationFunc::Spot: {
      // Spotlight: angle term against the light's direction, polynomial in the cosine (written out) over the
      // distance polynomial in |D| and |D|^2.
      in_light(out, "ldir = " + pos + " - pos");
      in_light(out, "dist2 = dot(ldir, ldir)");
      in_light(out, "dist = sqrt(dist2)");
      in_light(out, "ldir = ldir / dist");
      in_light(out, "attn = max(0.0, dot(ldir, " + light_field(i, "dir.xyz") + "))");
      const std::string k = light_field(i, "cosatt");
      in_light(out, "attn = max(0.0, " + k + ".x + " + k + ".y*attn + " + k + ".z*attn*attn) / dot(" +
                        light_field(i, "distatt.xyz") + ", vec3f(1.0, dist, dist2))");
      break;
    }
    default:
      // No attenuation: the unit direction to the light (the normal when that is degenerate).
      in_light(out, "ldir = normalize(" + pos + " - pos)");
      in_light(out, "attn = 1.0");
      out += std::string(12, ' ') + "if (length(ldir) == 0.0) " + "{ ldir = _normal; }" + '\n';
      break;
  }
}

void emit_light(std::string& out, const LightChanKey& ch, int i, bool alpha, bool cel_bands = false) {
  out += "        {\n";
  attenuate(out, ch, i);
  // A light with all-zero terms (an unused light left in the mask: Super Mario Sunshine's file-select blocks) divides
  // 0 by 0. The hardware's lighting unit gives no light there; a NaN would wreck the integer accumulator (black).
  // NaN becomes 0, and an infinite term stays finite so that times a zero colour it is still 0.
  in_light(out, "attn = select(clamp(attn, -1.0e6, 1.0e6), 0.0, (bitcast<u32>(attn) & 0x7fffffffu) > 0x7f800000u)");
  // The diffuse factor between attn and the light colour: the signed or the clamped N . L, or none.
  std::string factor;
  if (ch.diffusefunc == static_cast<std::uint8_t>(DiffuseFunc::Sign))
    factor = "(dot(ldir, _normal)) * ";
  else if (ch.diffusefunc == static_cast<std::uint8_t>(DiffuseFunc::Clamp))
    factor = "max(0.0, dot(ldir, _normal)) * ";
  if (!alpha) {
    in_light(out, "acc = acc + vec4i(vec3i(round(attn * " + factor + "vec3f(" + light_field(i, "color.rgb") +
                      "))), 0)");
    if (cel_bands)
      emitf(out, "            cel_key = cel_key + ldir * attn * dot(vec3f(vsc.lights[%d].color.rgb), vec3f(0.299, 0.587, 0.114)) / 255.0;\n", i);
  } else {
    in_light(out, "acc.a = acc.a + i32(round(attn * " + factor + "f32(" + light_field(i, "color.a") + ")))");
  }
  out.append(8, ' ').append("}\n");
}

}  // namespace

// Channel j (0 or 1): litchan[j] configures RGB, litchan[j + 2] alpha.
void lighting_fn(std::string& out, const ShaderKey& key, std::uint32_t chan) {
  if (chan >= 2u)
    return;
  const LightChanKey& rgb_ch = key.litchan[chan];       // colour
  const LightChanKey& alpha_ch = key.litchan[2u + chan];  // alpha
  const auto vertex = [](std::uint8_t source) { return static_cast<MatSource>(source) == MatSource::Vertex; };
  const bool cel_bands = chan == 0u && rgb_ch.cel != 0u && rgb_ch.cel != 9u;
  if (cel_bands)
    emit(out, "var<private> cel_m: vec4f;\nvar<private> cel_key: vec3f;\n");
  out += "fn calc_lighting_chn" + std::to_string(chan) + "(base: vec4f, pos: vec3f, _normal: vec3f) -> vec4f {\n";
  static constexpr const char* kLocals[][2] = {
      {"acc", "vec4i"}, {"mat", "vec4i"}, {"ldir", "vec3f"}, {"catt", "vec3f"},
      {"datt", "vec3f"}, {"dist", "f32"},  {"dist2", "f32"},  {"attn", "f32"},
  };
  for (const auto& local : kLocals)
    in_fn(out, std::string("var ") + local[0] + ": " + local[1]);
  // Material: the vertex colour or material register chan + 2; the accumulator: the ambient (vertex colour or
  // register chan) while lighting is on, else 255 so the material passes unchanged. Alpha follows its own controls.
  const std::string material = "vsc.materials[" + std::to_string(chan + 2u) + "]";
  const std::string ambient = "vsc.materials[" + std::to_string(chan) + "]";
  in_fn(out, "mat = " + (vertex(rgb_ch.matsource) ? std::string(kBase255) : material));
  if (rgb_ch.enablelighting == 0u)
    in_fn(out, "acc = vec4i(255, 255, 255, 255)");
  else
    in_fn(out, "acc = " + (vertex(rgb_ch.ambsource) ? std::string(kBase255) : ambient));
  if (alpha_ch.matsource != rgb_ch.matsource)
    in_fn(out, "mat.w = " + (vertex(alpha_ch.matsource) ? std::string(kBaseAlpha255) : material + ".w"));
  if (alpha_ch.enablelighting == 0u)
    in_fn(out, "acc.w = 255");
  else
    in_fn(out, "acc.w = " + (vertex(alpha_ch.ambsource) ? std::string(kBaseAlpha255) : ambient + ".w"));
  // The enabled lights in mask order, the colour lights before the alpha ones.
  const auto lit = [](const LightChanKey& ch, int i) { return ch.enablelighting != 0u && ((ch.light_mask >> i) & 1u) != 0u; };
  for (const bool alpha : {false, true}) {
    const LightChanKey& ch = alpha ? alpha_ch : rgb_ch;
    for (int light = 0; light < 8; ++light)
      if (lit(ch, light)) emit_light(out, ch, light, alpha, !alpha && cel_bands);
  }
  in_fn(out, "acc = clamp(acc, vec4i(0), vec4i(255))");
  if (cel_bands)
    emit(out, "    cel_m = vec4f(mat) / 255.0;\n");
  // GX material multiply in integers, mat * (acc + acc / 128) / 256: a full accumulator (255) keeps mat as is.
  in_fn(out, "return vec4f((mat * (acc + (acc >> vec4u(7)))) >> vec4u(8)) / 255.0");
  out += "}\n\n";
}

// Whether channel j needs calc_lighting_chn<j>, or passes the vertex colour on. A channel control never written
// keeps its reset value, whose zero material source would read as register-sourced: such a channel passes through.
bool channel_lit_path(const ShaderKey& key, unsigned chan) {
  if (chan >= 2u || ((key.chan_captured_mask >> chan) & 1u) == 0u)
    return false;
  const LightChanKey& rgb_ctl = key.litchan[chan];
  const LightChanKey& alpha_ctl = key.litchan[chan + 2u];
  const bool any_lighting = rgb_ctl.enablelighting != 0u || alpha_ctl.enablelighting != 0u;
  const std::uint8_t reg = static_cast<std::uint8_t>(MatSource::Register);
  return any_lighting || rgb_ctl.matsource == reg || alpha_ctl.matsource == reg;
}

}  // namespace nimbus::gxcore
