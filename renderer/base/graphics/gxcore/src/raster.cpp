// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
//
// Rasteriser-side helpers of the GX core: logic-op emulation through blending, the scissor box as EFB rectangles,
// the z-freeze depth plane and screen mapping, projection / viewport constant packing, the line / point size
// registers, and CPU expansion of lines, line strips and points into triangles. Written from the R-raster and
// R-gxcore_internal gap cards, the opus-PKT-11 review (the reference behaviour it describes), upstream MIT aurora
// and public GameCube hardware documentation (YAGCD).
//
// Choices made where the cards are silent:
//  1. Logic ops (BP 0x41 bits 12-15, hardware order 0 clear, 1 and, 2 reverse and, 3 copy, 4 inverse and, 5 no-op,
//     6 xor, 7 or, 8 nor, 9 equivalent, 10 invert, 11 reverse or, 12 inverse copy, 13 inverse or, 14 nand, 15 set)
//     are matched on their numeric value. Clear, copy, inverse copy and set turn blending off (the fragment shader
//     writes 0 for clear, inverts for inverse copy, and writes 255 for set); every other op blends. Factors use the
//     BP 0x41 codes (0 zero, 1 one, 2 the other colour, 3 one minus the other colour, 4 / 5 source alpha and its
//     inverse, 6 / 7 destination alpha and its inverse), written source / destination: and 2 / 0; reverse and 1 / 3
//     and inverse and 2 / 1, both with the subtract bit; no-op 0 / 1; xor 3 / 3; or 3 / 1; nor 3 / 3; equivalent
//     3 / 0; invert 3 / 0 (the shader writes 255); reverse or 1 / 7; inverse or 3 / 1; nand 3 / 3; the four with
//     blending off keep 1 / 0. Exact: clear, copy, no-op, invert, inverse copy and set. The shader helps
//     clear, no-op, invert, inverse copy and set. The alpha update is left alone.
//  2. Scissor: BP 0x20 / 0x21 carry y in bits 0-10 and x in bits 12-22 (both corners inclusive, +342 biased);
//     BP 0x59 carries the offset, x in bits 0-8 and y in bits 10-18 (9 bits each, the width plan.cpp reads for the
//     viewport origin), in 2-pixel units, with the same bias. Per axis the box is moved by the offset plus each
//     multiple of 1024 from -4096 to +4096 in ascending order; every try that overlaps the EFB (640 x 528) is
//     clamped to it and becomes a half-open range whose shift (offset plus multiple) is the rectangle's x_off /
//     y_off. The rectangles are the products of the x and y ranges (x-major) up to the caller's capacity. A box
//     whose bottom-right lies above or left of its top-left gives no rectangles.
//  3. Viewport constants: GX clip z / w runs from -1 (near) to 0 (far) and window depth is z / w * zRange + farZ
//     in 24-bit units (2^24 - 1 = full scale). The vertex shader remaps depth itself (unit host range) when
//     |zRange| or |farZ| is above full scale, or a late z texture needs the exact value. Depth is pcc.w * w -
//     pcc.z * z. With remapping off pcc.z = 1 and pcc.w = 0. With remapping on pcc.z = zRange / full and
//     pcc.w = 1 - farZ / full. Pixel centre: GX samples at 7/12 of a pixel, the host
//     at 1/2, so pcc.xy = (7/12 - 1/2) * (2 / (2 wd), 2 / (2 ht)), a twelfth of a pixel in NDC with the
//     viewport's signs. viewport_xy = (2 wd, 2 ht), signs kept. XF projection type 1 is orthographic, every other
//     value perspective.
//  4. Line / point size (BP 0x22): line size bits 0-7, point size bits 8-15, in 1/6 pixel, so the half width is
//     size / 12 pixels; line and point texcoord offset codes bits 16-18 / 19-21 (0 none, k = 1-5 -> 2^(k-5), so
//     1/16 ... 1; codes 6 and 7 read as 1); bit 22 the aspect flag (recorded, not applied). The per-texcoord
//     enables are SU_SSIZE (BP 0x30 + 2t) bits 18 (lines) and 19 (points), for t below the texgen count. An
//     unwritten size word reads as 1-pixel lines and points with no offsets.
//  5. Texcoord scale (SU_SSIZE / SU_TSIZE): bits 0-15 size - 1, bit 16 range bias, bit 17 cylindrical wrap. One
//     unwritten word of the pair reads as 0 (scale 1, no flags).
//  6. Z slope: the plane through the three screen points, z = origin + slope_x * x + slope_y * y, so `origin` is
//     the depth at EFB (0, 0), evaluated as z0 - (x0 * slope_x + y0 * slope_y). Only a triangle whose screen area
//     is exactly zero gives false.
//  7. Lines and points are expanded in NDC so their width stays in EFB pixels: points become squares, lines get
//     their width across the screen axis they move least along (as the hardware does). Each corner's object
//     position is solved again from its target (see offset_corner).

#include "gxcore_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace nimbus::gxcore {

namespace {

// Float index of the PNMTXIDX row (stored as u32 bits) in the fixed vertex layout: right after the position.
constexpr std::size_t kPosRowFloat = 3;

// Full-scale 24-bit depth.
constexpr float kDepthFullScale = 16777215.f;

// GX pixel centre (7/12) less the host's (1/2), in pixels.
constexpr float kPixelCenterShift = 7.f / 12.f - 0.5f;

// EFB extent the scissor rectangles are clamped to, and the scissor wrap lattice (step and reach).
constexpr int kEfbWidth = 640, kEfbHeight = 528;
constexpr int kScissorWrapStep = 1024;
constexpr int kScissorWrapReach = 4096;
constexpr int kScissorWrapTries = 2 * kScissorWrapReach / kScissorWrapStep + 1;

// BP 0x41 blend factor codes.
enum : std::uint8_t {
  kFactorZero = 0,
  kFactorOne = 1,
  kFactorOtherColor = 2,
  kFactorInvOtherColor = 3,
  kFactorInvDstAlpha = 7,
};

struct BlendSetup {
  bool blend;
  bool subtract;
  std::uint8_t src;
  std::uint8_t dst;
  bool exact;
  bool shader_help;
};

// Per logic op (hardware order): blending on, subtract bit, source and destination factors, exact, shader help.
constexpr BlendSetup kLogicBlend[16] = {
    {false, false, kFactorOne, kFactorZero, true, true},                       // 0 clear: shader writes 0
    {true, false, kFactorOtherColor, kFactorZero, false, false},               // 1 and
    {true, true, kFactorOne, kFactorInvOtherColor, false, false},              // 2 reverse and
    {false, false, kFactorOne, kFactorZero, true, false},                      // 3 copy
    {true, true, kFactorOtherColor, kFactorOne, false, false},                 // 4 inverse and
    {true, false, kFactorZero, kFactorOne, true, true},                        // 5 no-op
    {true, false, kFactorInvOtherColor, kFactorInvOtherColor, false, false},   // 6 xor
    {true, false, kFactorInvOtherColor, kFactorOne, false, false},             // 7 or
    {true, false, kFactorInvOtherColor, kFactorInvOtherColor, false, false},   // 8 nor
    {true, false, kFactorInvOtherColor, kFactorZero, false, false},            // 9 equivalent
    {true, false, kFactorInvOtherColor, kFactorZero, true, true},              // 10 invert: shader writes 255
    {true, false, kFactorOne, kFactorInvDstAlpha, false, false},               // 11 reverse or
    {false, false, kFactorOne, kFactorZero, true, true},                       // 12 inverse copy: shader inverts
    {true, false, kFactorInvOtherColor, kFactorOne, false, false},             // 13 inverse or
    {true, false, kFactorInvOtherColor, kFactorInvOtherColor, false, false},   // 14 nand
    {false, false, kFactorOne, kFactorZero, true, true},                       // 15 set: shader writes 255
};

const BlendSetup& logic_blend(LogicOp op) {
  return kLogicBlend[static_cast<std::uint32_t>(op) & 15u];
}

// The pieces of one scissor axis inside [0, extent): the box moved by the offset plus each wrap-lattice multiple.
int scissor_axis(int first, int last_inclusive, int offset, int extent, ScissorSpan out[kScissorWrapTries]) {
  int pieces = 0;
  for (int wrap = -kScissorWrapReach; wrap <= kScissorWrapReach; wrap += kScissorWrapStep) {
    const int shift = offset + wrap;
    const int start = std::max(first - shift, 0);
    const int end = std::min(last_inclusive - shift + 1, extent);
    if (start < end)
      out[pieces++] = ScissorSpan{shift, start, end};
  }
  return pieces;
}

// BP 0x22 texcoord offset code -> offset in texcoord units.
float lp_tex_offset(std::uint32_t code) {
  if (code == 0u)
    return 0.f;
  if (code >= 5u)
    return 1.f;
  return std::ldexp(1.f, static_cast<int>(code) - 5);
}

// 3x3 determinant, row-major.
float det3(float a, float b, float c, float d, float e, float f, float g, float h, float i) {
  return a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
}

// Moves the object-space position pos[0..2] so that its projection lands ndc_dx / ndc_dy away in NDC. The view
// position is solved again, absolutely: the clip target is clip + ndc_d * w, a working vector starts at the object
// position and each projection row with a non-zero diagonal updates its own coordinate in sequence (perspective vs
// orthographic/general form), and the object position comes back through the position matrix's 3x3 part by Cramer's
// rule (multiplying by 1 / det). A near-singular 3x3 (|det| < 1e-12) adds the NDC offset to the object position.
void offset_corner(float pos[3], const float* const rows[3], const float proj[4][4], float ndc_dx, float ndc_dy) {
  float view[3];
  for (unsigned r = 0; r < 3u; ++r)
    view[r] = rows[r][0] * pos[0] + rows[r][1] * pos[1] + rows[r][2] * pos[2] + rows[r][3];
  float clip_pos[4];
  for (unsigned r = 0; r < 4u; ++r)
    clip_pos[r] = proj[r][0] * view[0] + proj[r][1] * view[1] + proj[r][2] * view[2] + proj[r][3];
  const float target_x = clip_pos[0] + ndc_dx * clip_pos[3];
  const float target_y = clip_pos[1] + ndc_dy * clip_pos[3];
  const float target_z = clip_pos[2];
  const float target_w = clip_pos[3];
  float u[3] = {pos[0], pos[1], pos[2]};
  const bool persp = proj[3][0] == 0.f && proj[3][1] == 0.f && proj[3][2] == -1.f && proj[3][3] == 0.f;
  if (persp) {
    u[2] = -target_w;
    if (proj[0][0] != 0.f)
      u[0] = (target_x - proj[0][1] * u[1] - proj[0][2] * u[2] - proj[0][3]) / proj[0][0];
    if (proj[1][1] != 0.f)
      u[1] = (target_y - proj[1][0] * u[0] - proj[1][2] * u[2] - proj[1][3]) / proj[1][1];
  } else {
    if (proj[0][0] != 0.f)
      u[0] = (target_x - proj[0][1] * u[1] - proj[0][2] * u[2] - proj[0][3] * target_w) / proj[0][0];
    if (proj[1][1] != 0.f)
      u[1] = (target_y - proj[1][0] * u[0] - proj[1][2] * u[2] - proj[1][3] * target_w) / proj[1][1];
    if (proj[2][2] != 0.f)
      u[2] = (target_z - proj[2][0] * u[0] - proj[2][1] * u[1] - proj[2][3] * target_w) / proj[2][2];
  }
  const float r0 = u[0] - rows[0][3];
  const float r1 = u[1] - rows[1][3];
  const float r2 = u[2] - rows[2][3];
  const float m00 = rows[0][0], m01 = rows[0][1], m02 = rows[0][2];
  const float m10 = rows[1][0], m11 = rows[1][1], m12 = rows[1][2];
  const float m20 = rows[2][0], m21 = rows[2][1], m22 = rows[2][2];
  const float det = det3(m00, m01, m02, m10, m11, m12, m20, m21, m22);
  if (const bool near_singular = std::fabs(det) < 1e-12f; near_singular) {
    pos[0] += ndc_dx;
    pos[1] += ndc_dy;
    return;
  }
  const float inv_det = 1.f / det;
  pos[0] = inv_det * det3(r0, m01, m02, r1, m11, m12, r2, m21, m22);
  pos[1] = inv_det * det3(m00, r0, m02, m10, r1, m12, m20, r2, m22);
  pos[2] = inv_det * det3(m00, m01, r0, m10, m11, r1, m20, m21, r2);
}

}  // namespace

// ---- Logic op ---------------------------------------------------------------------------------------------------

bool logic_op_approx_is_exact(LogicOp op) { return logic_blend(op).exact; }

bool logic_op_approx_wants_shader_help(LogicOp op) { return logic_blend(op).shader_help; }

void blend_for_logic_op(LogicOp op, PipelineKey* key) {
  if (key == nullptr)
    return;
  const BlendSetup& b = logic_blend(op);
  key->blend_enable = b.blend ? 1u : 0u;
  key->blend_subtract = b.subtract ? 1u : 0u;
  key->src_factor = b.src;
  key->dst_factor = b.dst;
}

// ---- Scissor ----------------------------------------------------------------------------------------------------

std::uint32_t scissor_rects_from_bp(std::uint32_t top_left, std::uint32_t bottom_right, std::uint32_t offset_word,
                                    PlanScissorRect* rects, std::uint32_t capacity) {
  if (rects == nullptr || capacity == 0u)
    return 0u;
  const int x0 = static_cast<int>(bits(top_left, 11, 12));
  const int y0 = static_cast<int>(bits(top_left, 11, 0));
  const int x1 = static_cast<int>(bits(bottom_right, 11, 12));
  const int y1 = static_cast<int>(bits(bottom_right, 11, 0));
  if (x1 < x0 || y1 < y0)
    return 0u;
  const int off_x = static_cast<int>(bits(offset_word, 9, 0)) * 2;
  const int off_y = static_cast<int>(bits(offset_word, 9, 10)) * 2;
  ScissorSpan xs[kScissorWrapTries], ys[kScissorWrapTries];
  const int nx = scissor_axis(x0, x1, off_x, kEfbWidth, xs);
  const int ny = scissor_axis(y0, y1, off_y, kEfbHeight, ys);
  // every x span with every y span (x major), up to the capacity
  std::uint32_t written = 0;
  for (int i = 0; i < nx && written < capacity; ++i)
    for (int j = 0; j < ny && written < capacity; ++j) {
      PlanScissorRect& r = rects[written++];
      r = PlanScissorRect{};
      r.x0 = xs[i].start;
      r.x1 = xs[i].end;
      r.x_off = xs[i].offset;
      r.y0 = ys[j].start;
      r.y1 = ys[j].end;
      r.y_off = ys[j].offset;
    }
  return written;
}

// ---- Z slope ----------------------------------------------------------------------------------------------------

bool calculate_z_slope(const float tri_xyz[9], float* slope_x, float* slope_y, float* origin) {
  if (tri_xyz == nullptr || slope_x == nullptr || slope_y == nullptr || origin == nullptr)
    return false;
  const float ax = tri_xyz[3] - tri_xyz[0], ay = tri_xyz[4] - tri_xyz[1], az = tri_xyz[5] - tri_xyz[2];
  const float bx = tri_xyz[6] - tri_xyz[0], by = tri_xyz[7] - tri_xyz[1], bz = tri_xyz[8] - tri_xyz[2];
  // Normal of the plane; its z part is twice the signed screen area.
  const float nx = ay * bz - az * by;
  const float ny = az * bx - ax * bz;
  const float nz = ax * by - ay * bx;
  if (nz == 0.f)
    return false;
  *slope_x = -nx / nz;
  *slope_y = -ny / nz;
  *origin = tri_xyz[2] - (tri_xyz[0] * *slope_x + tri_xyz[1] * *slope_y);
  return true;
}

// ---- Vertex shader constants ------------------------------------------------------------------------------------

void pack_projection_matrix(std::uint32_t kind, const float values[6], float rows[4][4]) {
  if (rows == nullptr)
    return;
  std::fill(&rows[0][0], &rows[0][0] + 16, 0.f);
  if (values == nullptr) {
    for (int i = 0; i < 4; ++i)
      rows[i][i] = 1.f;
    return;
  }
  rows[0][0] = values[0];
  rows[1][1] = values[2];
  rows[2][2] = values[4];
  rows[2][3] = values[5];
  if (kind != 1u) {
    // Perspective: x and y skew with eye z, w = -z.
    rows[0][2] = values[1];
    rows[1][2] = values[3];
    rows[3][2] = -1.f;
  } else {
    // Orthographic: x and y translate, w = 1.
    rows[0][3] = values[1];
    rows[1][3] = values[3];
    rows[3][3] = 1.f;
  }
}

void pack_viewport_constants(const float vp[6], bool depth_in_shader, float pcc[4],
                             float viewport_xy[2]) {
  if (vp == nullptr || pcc == nullptr || viewport_xy == nullptr)
    return;
  const float full_w = 2.f * vp[0];
  const float full_h = 2.f * vp[1];
  const float pix_w = full_w != 0.f ? 2.f / full_w : 0.f;
  const float pix_h = full_h != 0.f ? 2.f / full_h : 0.f;
  pcc[0] = kPixelCenterShift * pix_w;
  pcc[1] = kPixelCenterShift * pix_h;
  if (depth_in_shader) {
    // Host depth = 1 - (farZ + (z / w) * zRange) / full, for either sign.
    pcc[2] = vp[2] / kDepthFullScale;
    pcc[3] = 1.f - vp[5] / kDepthFullScale;
  } else {
    // The host viewport maps depth; the shader only negates z.
    pcc[2] = 1.f;
    pcc[3] = 0.f;
  }
  viewport_xy[0] = full_w;
  viewport_xy[1] = full_h;
}

bool use_vertex_depth_range(float depth_range, float far_plane, bool late_ztex) {
  if (late_ztex)
    return true;
  return std::fabs(depth_range) > kDepthFullScale || std::fabs(far_plane) > kDepthFullScale;
}

// ---- Lines and points -------------------------------------------------------------------------------------------

void decode_lp_size(const std::uint32_t* bp_values, const bool* bp_written, std::uint32_t texgens, LpSize* lp) {
  if (lp == nullptr || bp_values == nullptr || bp_written == nullptr) return;
  *lp = LpSize{};
  const std::uint32_t w = bp_written[0x22] ? bp_values[0x22] : 6u | 6u << 8;  // SU_LPSIZE; never written: one pixel
  lp->line_half_px = static_cast<float>(bits(w, 8, 0)) / 12.f;
  lp->point_half_px = static_cast<float>(bits(w, 8, 8)) / 12.f;
  lp->line_tex_off = lp_tex_offset(bits(w, 3, 16));
  lp->point_tex_off = lp_tex_offset(bits(w, 3, 19));
  lp->adjust_aspect = static_cast<std::uint8_t>(bits(w, 1, 22));
  const std::uint32_t n = std::min<std::uint32_t>(texgens, kMaxTexGens);
  for (std::uint32_t t = 0; t < n; ++t) {
    const std::uint32_t reg = 0x30u + 2u * t;
    if (!bp_written[reg])
      continue;
    if (bits(bp_values[reg], 1, 18) != 0u)
      lp->line_tex_mask = static_cast<std::uint8_t>(lp->line_tex_mask | (1u << t));
    if (bits(bp_values[reg], 1, 19) != 0u)
      lp->point_tex_mask = static_cast<std::uint8_t>(lp->point_tex_mask | (1u << t));
  }
}

void decode_tex_coord(std::uint32_t s_word, bool s_written, std::uint32_t t_word, bool t_written,
                      PlanTexCoord* coord) {
  if (coord == nullptr)
    return;
  *coord = PlanTexCoord{};
  const std::uint32_t s = s_written ? s_word : 0u;
  const std::uint32_t t = t_written ? t_word : 0u;
  coord->valid = s_written || t_written;
  coord->scale_s = static_cast<decltype(coord->scale_s)>(s_written ? bits(s, 16, 0) + 1u : 1u);
  coord->scale_t = static_cast<decltype(coord->scale_t)>(t_written ? bits(t, 16, 0) + 1u : 1u);
  coord->range_bias_s = static_cast<decltype(coord->range_bias_s)>(bits(s, 1, 16));
  coord->range_bias_t = static_cast<decltype(coord->range_bias_t)>(bits(t, 1, 16));
  coord->cylindric_wrap_s = static_cast<decltype(coord->cylindric_wrap_s)>(bits(s, 1, 17));
  coord->cylindric_wrap_t = static_cast<decltype(coord->cylindric_wrap_t)>(bits(t, 1, 17));
  coord->line_offset = static_cast<decltype(coord->line_offset)>(bits(s, 1, 18));
  coord->point_offset = static_cast<decltype(coord->point_offset)>(bits(s, 1, 19));
}

bool expand_line_point_cpu(std::uint32_t primitive, const LpSize& lp, bool use_pn, DrawPlan& plan) {
  // the opcode is compared exactly: one that carries VAT bits is not a line or point kind
  if ((primitive != 0xA8u && primitive != 0xB0u && primitive != 0xB8u) || plan.vertex_count == 0u) return false;
  const std::uint32_t prim = primitive;
  const VertexShaderConstants& constants = plan.constants;
  const PlanTexCoord* const tex_coords = plan.texcoords;
  // the full viewport in EFB pixels (XF holds w/2 and -h/2); 640 x 480 without one
  const float vp_w = plan.viewport_valid ? std::max(std::fabs(2.f * plan.viewport[0]), 1.f) : 640.f;
  const float vp_h = plan.viewport_valid ? std::max(std::fabs(2.f * plan.viewport[1]), 1.f) : 480.f;
  const std::size_t in_count = std::min<std::size_t>(plan.vertex_count, plan.vertices.size() / kVertexFloats);
  const float* in = plan.vertices.data();
  const std::uint32_t uv_count = std::min<std::uint32_t>(plan.pipeline.shader.num_tex_gens, kMaxTexGens);
  PlanVertices out_verts;
  decltype(plan.indices) out_idx;
  // Position rows of a vertex: the current position matrix, or the rows its
  // PNMTXIDX names in XF matrix memory (wrapping at 64 rows).
  auto pos_rows = [&](const float* v, const float* rows[3]) {
    if (use_pn) {
      for (unsigned r = 0; r < 3u; ++r) rows[r] = constants.posnormalmatrix[r];
      return;
    }
    std::uint32_t base = 0;
    std::memcpy(&base, v + kPosRowFloat, sizeof base);
    for (unsigned r = 0; r < 3u; ++r) rows[r] = constants.transformmatrices[(base + r) & 63u];
  };
  auto emit_vertex = [&](const float* src, float ndc_dx, float ndc_dy, float du, float dv,
                         std::uint32_t uv_mask) {
    const std::size_t at = out_verts.size();
    out_verts.resize(out_verts.size() + kVertexFloats, 0.f);
    float* dst = out_verts.data() + at;
    std::memcpy(dst, src, sizeof(float) * kVertexFloats);
    // The corner's object position, moved so that its projection lands ndc_d away (see offset_corner).
    const float* rows[3];
    pos_rows(src, rows);
    offset_corner(dst, rows, constants.projection, ndc_dx, ndc_dy);
    if (du != 0.f || dv != 0.f) {
      for (std::uint32_t t = 0; t < uv_count; ++t) {
        if ((uv_mask & (1u << t)) == 0u)
          continue;
        // Scale 1 without a texcoord table, and for a stored 0 (size field 0xFFFF: 0x10000 wraps in 16 bits).
        const float scale_s = tex_coords != nullptr && tex_coords[t].scale_s != 0u ? tex_coords[t].scale_s : 1.f;
        const float scale_t = tex_coords != nullptr && tex_coords[t].scale_t != 0u ? tex_coords[t].scale_t : 1.f;
        float* uv = dst + kVertexUvOffset / 4u + 2u * t;
        uv[0] += du * scale_s;
        uv[1] += dv * scale_t;
      }
    }
  };

  if (prim == 0xB8u) {
    // Points: a screen-aligned quad of 2*half px per point (4 vertices each). Indices are uint16 and wrap past 16384
    // points, the reference behaviour (the draw still goes out; a guard that dropped it would change plan and frame).
    const float hx = 2.f * lp.point_half_px / vp_w;
    const float hy = 2.f * lp.point_half_px / vp_h;
    const float o = lp.point_tex_off;
    const std::uint32_t mask = lp.point_tex_mask;
    out_verts.reserve(in_count * 4u * kVertexFloats);
    out_idx.reserve(in_count * 6u);
    for (std::size_t i = 0; i < in_count; ++i) {
      const float* src = in + i * kVertexFloats;
      const std::uint16_t b = static_cast<std::uint16_t>(out_verts.size() / kVertexFloats);
      emit_vertex(src, -hx, -hy, 0.f, 0.f, mask);
      emit_vertex(src, +hx, -hy, o, 0.f, mask);
      emit_vertex(src, +hx, +hy, o, o, mask);
      emit_vertex(src, -hx, +hy, 0.f, o, mask);
      const std::uint16_t tri[6] = {b, static_cast<std::uint16_t>(b + 3), static_cast<std::uint16_t>(b + 1),
                                    static_cast<std::uint16_t>(b + 2), static_cast<std::uint16_t>(b + 1),
                                    static_cast<std::uint16_t>(b + 3)};
      out_idx.insert(out_idx.end(), tri, tri + 6);
    }
  } else if (in_count >= 2u) {
    // Lines (pairs 0-1, 2-3, ...) and line strips (back-to-back pairs; 4 vertices per segment).
    const bool strip = prim == 0xB0u;
    const std::size_t segments = strip ? in_count - 1u : in_count / 2u;
    // Past 16384 segments the uint16 indices wrap, as in the reference (see the points case).
    out_verts.reserve(segments * 4u * kVertexFloats);
    out_idx.reserve(segments * 6u);
    auto to_screen = [&](const float* v, float out[2]) {
      const float* rows[3];
      pos_rows(v, rows);
      float eye[4] = {0.f, 0.f, 0.f, 1.f};
      for (unsigned r = 0; r < 3u; ++r)
        eye[r] = rows[r][0] * v[0] + rows[r][1] * v[1] + rows[r][2] * v[2] + rows[r][3];
      float clip[4];
      for (unsigned r = 0; r < 4u; ++r)
        clip[r] = constants.projection[r][0] * eye[0] + constants.projection[r][1] * eye[1] +
                  constants.projection[r][2] * eye[2] + constants.projection[r][3] * eye[3];
      const float inv_w = clip[3] != 0.f ? 1.f / clip[3] : 0.f;
      out[0] = clip[0] * inv_w * vp_w;
      out[1] = clip[1] * inv_w * vp_h;
    };
    const float o = lp.line_tex_off;
    const std::uint32_t mask = lp.line_tex_mask;
    for (std::size_t s = 0; s < segments; ++s) {
      const std::size_t ia = strip ? s : 2u * s;
      const float* a = in + ia * kVertexFloats;
      const float* b = in + (ia + 1u) * kVertexFloats;
      float sa[2], sb[2];
      to_screen(a, sa);
      to_screen(b, sb);
      const float dx = sb[0] - sa[0];
      const float dy = sb[1] - sa[1];
      float ox = 0.f, oy = 0.f;
      const bool wide = std::fabs(dx) > std::fabs(dy);  // the offset goes across the major axis
      if (wide) {
        const float dir = dx > 0.f ? -1.f : 1.f;
        oy = 2.f * lp.line_half_px * dir / vp_h;
      } else {
        const float dir = dy > 0.f ? 1.f : -1.f;
        ox = 2.f * lp.line_half_px * dir / vp_w;
      }
      const std::uint16_t base = static_cast<std::uint16_t>(out_verts.size() / kVertexFloats);
      emit_vertex(a, +ox, +oy, 0.f, 0.f, mask);  // A+
      emit_vertex(b, +ox, +oy, 0.f, 0.f, mask);  // B+
      emit_vertex(b, -ox, -oy, o, 0.f, mask);    // B-
      emit_vertex(a, -ox, -oy, o, 0.f, mask);    // A-
      const std::uint16_t a_p = base, b_p = static_cast<std::uint16_t>(base + 1);
      const std::uint16_t b_m = static_cast<std::uint16_t>(base + 2), a_m = static_cast<std::uint16_t>(base + 3);
      const std::uint16_t tri[6] = {b_m, b_p, a_p, a_p, a_m, b_m};
      out_idx.insert(out_idx.end(), tri, tri + 6);
    }
  }
  plan.vertices.swap(out_verts);
  plan.indices.swap(out_idx);
  plan.vertex_count = static_cast<std::uint32_t>(plan.vertices.size() / kVertexFloats);
  return true;
}

void transform_to_screen(const float v[3], const VertexShaderConstants& constants, bool use_pn,
                         std::uint32_t pos_row, const float viewport[6], float x_offset, float y_offset,
                         float out[3]) {
  if (v == nullptr || viewport == nullptr || out == nullptr)
    return;
  const float* rows[3];
  for (unsigned r = 0; r < 3u; ++r)
    rows[r] = use_pn ? constants.posnormalmatrix[r] : constants.transformmatrices[(pos_row + r) % 64u];
  float eye[4] = {0.f, 0.f, 0.f, 1.f};
  for (unsigned r = 0; r < 3u; ++r)
    eye[r] = rows[r][0] * v[0] + rows[r][1] * v[1] + rows[r][2] * v[2] + rows[r][3];
  float clip[4];
  for (unsigned r = 0; r < 4u; ++r)
    clip[r] = constants.projection[r][0] * eye[0] + constants.projection[r][1] * eye[1] +
              constants.projection[r][2] * eye[2] + constants.projection[r][3] * eye[3];
  const float inv_w = clip[3] != 0.f ? 1.f / clip[3] : 0.f;
  // Screen-space mapping in EFB pixels: XF viewport[0] = wd/2, viewport[1] = -ht/2, and (x_offset, y_offset) is the
  // viewport center (ox - scissor_off_x, oy - scissor_off_y). Matches WebGPU framebuffer coordinates (in.pos.xy / scale).
  out[0] = clip[0] * inv_w * viewport[0] + x_offset;
  out[1] = clip[1] * inv_w * viewport[1] + y_offset;
  out[2] = clip[2] * inv_w * viewport[2] + viewport[5];
}

}  // namespace nimbus::gxcore
