// Copyright (c) 2026 The Nimbus Project. All rights reserved.
// GE register interpretation and CPU vertex fetch (lane GECORE). See ge_regs.hpp; semantics marked "unverified" in
// NOTES-GECORE.md come from pspgu.h usage and the YAPSPD command table, never from GPL emulator source.
#include "gecore/ge_regs.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>
#include "nimbus_ge_decoder.h"

namespace nimbus::gecore {

float ge_float24(uint32_t a) { uint32_t b = a << 8; float f; std::memcpy(&f, &b, 4); return f; }
// The GE has no infinity and no "not a number": with every exponent bit set a value is just very large. Games count on it for fog
// that must not show: OutRun 2006 divides 0 by 0 for its sky and sea, and two huge negative values multiply to full colour.
static float ge_fog(uint32_t a) { return (a & 0x7F8000u) != 0x7F8000u ? ge_float24(a) : (a & 0x800000u) ? -1e18f : 1e18f; }
float ge_bits_float(uint32_t b) { float f; std::memcpy(&f, &b, 4); return f; }

bool PipelineKey::operator==(const PipelineKey& o) const { return std::memcmp(this, &o, sizeof *this) == 0; }
uint64_t pipeline_key_hash(const PipelineKey& k) {
  const auto* p = reinterpret_cast<const uint8_t*>(&k); uint64_t h = 0xcbf29ce484222325ull;
  for (size_t i = 0; i < sizeof k; i++) h = (h ^ p[i]) * 0x100000001b3ull;
  return h;
}

namespace {
bool written(const NimbusGeState& s, unsigned op) { return (s.reg[op] >> 24) == op && op != 0; }   // a command word carries its opcode
bool on(const NimbusGeState& s, unsigned op) { return (ge_arg(s, op) & 1u) != 0; }
void rgb(uint32_t c24, float a, float out[4]) { out[0] = float(c24 & 0xFF) / 255.f; out[1] = float((c24 >> 8) & 0xFF) / 255.f; out[2] = float((c24 >> 16) & 0xFF) / 255.f; out[3] = a; }
// GE 4x3 matrix (12 words: X axis, Y axis, Z axis, translation; row-vector convention v' = v*M) -> column-major mat4.
void m43(const uint32_t* m, float out[16]) {
  for (int c = 0; c < 4; c++) { for (int r = 0; r < 3; r++) out[c * 4 + r] = ge_bits_float(m[c * 3 + r]); out[c * 4 + 3] = c == 3 ? 1.f : 0.f; }
}
void m44(const uint32_t* m, float out[16]) { for (int i = 0; i < 16; i++) out[i] = ge_bits_float(m[i]); }
uint8_t cmp_of(unsigned f) { return uint8_t(f & 7); }   // GE test functions 0..7 == CompareIndex order
uint8_t sop_of(unsigned o) { return uint8_t(o > 5 ? 0 : o); }
}  // namespace

void state_scissor(const NimbusGeState& s, unsigned tw, unsigned th, int32_t out[4]) {
  int x0 = 0, y0 = 0, x1 = int(tw), y1 = int(th);
  if (written(s, OP_SCISSOR1)) { x0 = int(ge_arg(s, OP_SCISSOR1) & 0x3FF); y0 = int((ge_arg(s, OP_SCISSOR1) >> 10) & 0x3FF); }
  if (written(s, OP_SCISSOR2)) { x1 = int(ge_arg(s, OP_SCISSOR2) & 0x3FF) + 1; y1 = int((ge_arg(s, OP_SCISSOR2) >> 10) & 0x3FF) + 1; }
  if (written(s, OP_REGION2)) { x1 = std::min(x1, int(ge_arg(s, OP_REGION2) & 0x3FF) + 1); y1 = std::min(y1, int((ge_arg(s, OP_REGION2) >> 10) & 0x3FF) + 1); }
  if (written(s, OP_REGION1)) { x0 = std::max(x0, int(ge_arg(s, OP_REGION1) & 0x3FF)); y0 = std::max(y0, int((ge_arg(s, OP_REGION1) >> 10) & 0x3FF)); }
  out[0] = std::max(0, x0); out[1] = std::max(0, y0); out[2] = std::min(int(tw), x1); out[3] = std::min(int(th), y1);
}
void interpret_clear(unsigned flags, bool has_depth, PipelineKey* k) {
  *k = PipelineKey{};
  k->topology = uint8_t(Topology::Triangles);
  k->write_mask = uint8_t(((flags & 1) ? 7 : 0) | ((flags & 2) ? 8 : 0));   // colour bit -> RGB, stencil bit -> alpha (stencil lives there)
  k->has_depth = has_depth;
  if (has_depth) {
    k->depth_test = CMP_ALWAYS; k->depth_write = (flags & 4) ? 1 : 0;
    if (flags & 2) { k->stencil = 1; k->stencil_func = CMP_ALWAYS; k->sfail = k->zfail = k->zpass = SO_REPLACE; k->stencil_write = 0xFF; }
  }
}

void psm_bits(unsigned psm, unsigned b[4]) {
  static const unsigned t[4][4] = {{5, 6, 5, 0}, {5, 5, 5, 1}, {4, 4, 4, 4}, {8, 8, 8, 8}};
  for (int i = 0; i < 4; i++) b[i] = t[psm & 3][i];
}
uint32_t psm_pack(unsigned psm, const uint8_t c[4]) {
  switch (psm & 3) {
    case 0: return uint32_t(c[0] >> 3) | (uint32_t(c[1] >> 2) << 5) | (uint32_t(c[2] >> 3) << 11);
    case 1: return uint32_t(c[0] >> 3) | (uint32_t(c[1] >> 3) << 5) | (uint32_t(c[2] >> 3) << 10) | (uint32_t(c[3] >> 7) << 15);
    case 2: return uint32_t(c[0] >> 4) | (uint32_t(c[1] >> 4) << 4) | (uint32_t(c[2] >> 4) << 8) | (uint32_t(c[3] >> 4) << 12);
    default: return uint32_t(c[0]) | (uint32_t(c[1]) << 8) | (uint32_t(c[2]) << 16) | (uint32_t(c[3]) << 24);
  }
}
void psm_unpack(unsigned psm, uint32_t v, uint8_t c[4]) {
  auto e5 = [](uint32_t x) { return uint8_t((x << 3) | (x >> 2)); }; auto e6 = [](uint32_t x) { return uint8_t((x << 2) | (x >> 4)); };
  switch (psm & 3) {
    case 0: c[0] = e5(v & 31); c[1] = e6((v >> 5) & 63); c[2] = e5((v >> 11) & 31); c[3] = 255; break;   // 565 has no alpha: reads as opaque
    case 1: c[0] = e5(v & 31); c[1] = e5((v >> 5) & 31); c[2] = e5((v >> 10) & 31); c[3] = (v & 0x8000u) ? 255 : 0; break;
    case 2: c[0] = uint8_t((v & 15) * 17); c[1] = uint8_t(((v >> 4) & 15) * 17); c[2] = uint8_t(((v >> 8) & 15) * 17); c[3] = uint8_t(((v >> 12) & 15) * 17); break;
    default: c[0] = uint8_t(v); c[1] = uint8_t(v >> 8); c[2] = uint8_t(v >> 16); c[3] = uint8_t(v >> 24); break;
  }
}

namespace {
// Effective protect mask of one 8-bit channel mask on a channel stored with `bits` bits: only the top `bits` bits exist.
uint32_t eff_mask(uint32_t m8, unsigned bits) { if (!bits) return 0; const uint32_t top = (0xFFu << (8 - bits)) & 0xFFu; return m8 & top; }
uint32_t top_bits(unsigned bits) { return bits ? ((0xFFu << (8 - bits)) & 0xFFu) : 0; }
}  // namespace

namespace {
// force_rmw (AOT precompile): the draw's fixed-function blend state has no boot pipeline on this device: draw it with the
// read-modify-write program instead (the shader does the blending, the alpha rule and the masks on the stored bits).
void interpret_impl(const NimbusGeState& s, const NimbusGeDraw& d, Topology topo, const TargetDesc& T, unsigned tex_w, unsigned tex_h,
                    PipelineKey* key, GeUniforms* u, DrawFixed* fx, ApproxCounters* ap, bool force_rmw) {
  std::memset(u, 0, sizeof *u); *fx = DrawFixed{}; *key = PipelineKey{};
  const bool has_depth = T.has_depth; const unsigned tw = T.w, th = T.h, psm = T.psm & 3;
  unsigned cbits[4]; psm_bits(psm, cbits);
  NgeVtxLayout L; nge_vtx_layout(d.vtype, &L);
  const bool through = L.through != 0, clear = (d.clear & 0x80) != 0;
  uint32_t flags = 0;
  if (through) flags |= F_THROUGH;
  if (L.cfmt) flags |= F_HAS_COLOR;
  if (L.nfmt) flags |= F_HAS_NORMAL;
  if ((ge_arg(s, OP_SHADE) & 1) == 0 && written(s, OP_SHADE)) flags |= F_FLAT;
  // matrices
  m43(s.world, u->world); m43(s.view, u->view); m44(s.proj, u->proj); m43(s.tex, u->texm);
  for (int b = 0; b < 8; b++) m43(s.bone[b], u->bones[b]);
  u->vp_scale[0] = ge_f(s, OP_XSCALE); u->vp_scale[1] = ge_f(s, OP_YSCALE); u->vp_scale[2] = ge_f(s, OP_ZSCALE);
  u->vp_center[0] = ge_f(s, OP_XPOS); u->vp_center[1] = ge_f(s, OP_YPOS); u->vp_center[2] = ge_f(s, OP_ZPOS);
  u->target[0] = float(ge_arg(s, OP_OFFSETX) & 0xFFFF) / 16.f; u->target[1] = float(ge_arg(s, OP_OFFSETY) & 0xFFFF) / 16.f;
  u->target[2] = 2.f / float(tw ? tw : 1); u->target[3] = 2.f / float(th ? th : 1);
  u->uvparam[0] = written(s, OP_USCALE) ? ge_f(s, OP_USCALE) : 1.f; u->uvparam[1] = written(s, OP_VSCALE) ? ge_f(s, OP_VSCALE) : 1.f;
  u->uvparam[2] = ge_f(s, OP_UOFFSET); u->uvparam[3] = ge_f(s, OP_VOFFSET);
  if (tex_w && tex_h) { u->texinfo[0] = float(tex_w); u->texinfo[1] = float(tex_h); u->texinfo[2] = 1.f / float(tex_w); u->texinfo[3] = 1.f / float(tex_h); }
  u->rtrect[0] = 0; u->rtrect[1] = 0; u->rtrect[2] = 1; u->rtrect[3] = 1;
  // material / lighting
  const float ama = float(ge_arg(s, OP_AMA) & 0xFF) / 255.f;
  rgb(ge_arg(s, OP_AMC), ama, u->mat_amb); rgb(ge_arg(s, OP_DMC), 1, u->mat_dif); rgb(ge_arg(s, OP_SMC), 1, u->mat_spe); rgb(ge_arg(s, OP_EMC), 0, u->mat_emi);
  rgb(ge_arg(s, OP_ALC), float(ge_arg(s, OP_ALA) & 0xFF) / 255.f, u->amb_light);
  const bool lighting = !through && on(s, OP_LTE) && !clear;
  if (lighting) flags |= F_LIGHTING;
  if (lighting && (ge_arg(s, OP_LMODE) & 1)) flags |= F_SEP_SPECULAR;
  for (int i = 0; i < 4; i++) {
    for (int c = 0; c < 3; c++) {
      u->lpos[i][c] = ge_f(s, OP_LXP0 + i * 3 + c); u->ldir[i][c] = ge_f(s, OP_LXD0 + i * 3 + c); u->latt[i][c] = ge_f(s, OP_LCA0 + i * 3 + c);
    }
    u->lspot[i][0] = ge_f(s, OP_LKS0 + i); u->lspot[i][1] = ge_f(s, OP_LKO0 + i);
    rgb(ge_arg(s, OP_ALC0 + i * 3), 1, u->lamb[i]); rgb(ge_arg(s, OP_ALC0 + i * 3 + 1), 1, u->ldif[i]); rgb(ge_arg(s, OP_ALC0 + i * 3 + 2), 1, u->lspe[i]);
    const uint32_t lt = ge_arg(s, OP_LT0 + i);
    u->lights[i] = (on(s, OP_LTE0 + i) ? 1u : 0u) | (((lt >> 8) & 3u) << 4) | ((lt & 3u) << 8);
  }
  u->misc[0] = ge_f(s, OP_SPOW);
  u->envmap[0] = ge_arg(s, OP_TEMM) & 3; u->envmap[1] = (ge_arg(s, OP_TEMM) >> 8) & 3; u->envmap[2] = ge_arg(s, OP_CMAT) & 7;
  // fog
  if (!through && on(s, OP_FGE) && !clear) { flags |= F_FOG; u->fog[0] = ge_fog(ge_arg(s, OP_FFAR)); u->fog[1] = ge_fog(ge_arg(s, OP_FDIST)); }
  rgb(ge_arg(s, OP_FCOL), 1, u->fog_color);
  // texture function
  const uint32_t tfunc = ge_arg(s, OP_TFUNC);
  rgb(ge_arg(s, OP_TEC), 1, u->env);
  const bool textured = d.texture_id != NIMBUS_GE_NONE && !clear;
  if (textured) {
    flags |= F_TEXTURED;
    if (tfunc & 0x100) flags |= F_TFUNC_RGBA;
    if (tfunc & 0x10000) flags |= F_COLOR_DOUBLE;
    if (!through) { const unsigned mode = ge_arg(s, OP_TMAP) & 3; if (mode == 1) flags |= F_TMAP_PROJ; else if (mode == 2) flags |= F_TMAP_ENV; }
    // TBIAS: mode bits 0-1 (0 auto, 1 const, 2 slope), bias s4.4 in bits 16-23
    const uint32_t tb = ge_arg(s, OP_TBIAS); const float bias = float(int8_t(uint8_t(tb >> 16))) / 16.f; uint32_t bb; std::memcpy(&bb, &bias, 4);
    const unsigned bmode = tb & 3;
    if (bmode == 1) { flags |= F_LOD_CONST; u->extra[0] = bb; }
    else if (bias != 0.f) { flags |= F_LOD_BIAS; u->extra[0] = bb; if (bmode == 2) ap->lod_slope++; }
  }
  u->flags[2] = tfunc & 7; u->flags[3] = (ge_arg(s, OP_TMAP) >> 8) & 3;
  if (!through && L.wfmt && L.nweights) { flags |= F_SKIN; u->flags[1] = L.nweights; }
  // depth range (NEARZ/FARZ): fragments outside are discarded (non-through only; convention, NOTES-GECORE.md)
  if (!through && written(s, OP_NEARZ) && written(s, OP_FARZ)) {
    const uint32_t nz = ge_arg(s, OP_NEARZ) & 0xFFFF, fz = ge_arg(s, OP_FARZ) & 0xFFFF;
    if (nz != 0 || fz != 0xFFFF) { flags |= F_DEPTH_RANGE; u->misc[1] = float(nz); u->misc[2] = float(fz); ap->depth_clamp++; }
  }
  // tests
  if (on(s, OP_ATE) && !clear) { const uint32_t a = ge_arg(s, OP_ATST); flags |= F_ALPHA_TEST; u->atest[0] = a & 7; u->atest[1] = (a >> 8) & 0xFF; u->atest[2] = (a >> 16) & 0xFF; }
  if (on(s, OP_CTE) && !clear) { flags |= F_COLOR_TEST; u->ctest[0] = ge_arg(s, OP_CTST) & 3; u->ctest[1] = ge_arg(s, OP_CREF); u->ctest[2] = ge_arg(s, OP_CMSK); }
  if (on(s, OP_AAE) && !clear) { ap->antialias++; if (topo != Topology::Triangles) ap->aa_lines++; }
  if (!through && written(s, OP_CPE) && !on(s, OP_CPE)) ap->clip_planes++;
  state_scissor(s, tw, th, fx->scissor);
  if (fx->scissor[2] <= fx->scissor[0] || fx->scissor[3] <= fx->scissor[1]) fx->skip = true;
  // target format / quantisation / dithering
  u->rmw2[1] = psm; u->extra[1] = T.scale ? T.scale : 1;
  const bool quant = T.exact && psm != 3;
  if (quant) flags |= F_QUANT;
  if (on(s, OP_DTE) && !clear) {
    if (quant) {
      flags |= F_DITHER;
      // DTH0..3: row r, 4 signed 4-bit entries in bits 0-15 (column 0 in the low nibble)
      u->rmw2[2] = (ge_arg(s, OP_DTH0) & 0xFFFF) | ((ge_arg(s, OP_DTH1) & 0xFFFF) << 16);
      u->rmw2[3] = (ge_arg(s, OP_DTH2) & 0xFFFF) | ((ge_arg(s, OP_DTH3) & 0xFFFF) << 16);
    } else ap->dither++;
  }

  // ---- pipeline key ----
  PipelineKey& k = *key;
  if (clear) {
    interpret_clear(d.clear & 7, has_depth, &k); k.topology = uint8_t(topo); flags |= F_CLEAR; u->flags[0] = flags; fx->stencil_ref = 0;
    if (d.clear & 2) fx->stencil_ref = 0;   // clear-mode draws: the stencil value is the vertex alpha (shader writes it to alpha; the buffer gets ref 0 -> synced later)
    fx->writes_alpha_src = (d.clear & 2) != 0;
    return;
  }
  k.topology = uint8_t(topo);
  k.has_depth = has_depth;
  /* 1.7 (ULUS10234, the first game that enables BCE: Tag Team never culls): FFACE 0 keeps the faces that are counter-clockwise in framebuffer space
   * and culls the clockwise ones; FFACE 1 the reverse. Evidence: the game's inverted-hull outlines (textured model FFACE 0 + ZTST GEQUAL, black
   * shell FFACE 1 + ZTST GREATER) only look like the PPSSPP oracle with this orientation; the earlier mapping drew the shells' front faces (black models). */
  if (topo == Topology::Triangles && !through && on(s, OP_BCE) && (d.kind != NGE_DRAW_PRIM || d.prim != 6)) k.cull = (ge_arg(s, OP_FFACE) & 1) ? 2 : 1;
  // pixel masks (1 = bit protected). Only the bits the format stores count; a channel is fully protected, writable, or partial.
  const uint32_t pm = ge_arg(s, OP_PMSKC), pa = ge_arg(s, OP_PMSKA) & 0xFF;
  uint8_t wm = 0; bool partial = false; uint32_t eff_c = 0, eff_a = 0;
  for (int c = 0; c < 4; c++) {
    const uint32_t m = c < 3 ? (pm >> (c * 8)) & 0xFF : pa; const uint32_t e = eff_mask(m, cbits[c]), top = top_bits(cbits[c]);
    if (c < 3) eff_c |= e << (c * 8); else eff_a = e;
    if (!cbits[c]) { if (c < 3 || m != 0xFF) wm |= uint8_t(1u << c); continue; }   // a channel the format lacks: write freely (never read)
    if (e != top) wm |= uint8_t(1u << c);
    if (e != 0 && e != top) partial = true;
  }
  if (partial) { ap->pixel_mask_partial++; fx->rmw = true; }
  k.write_mask = wm;
  // depth
  if (has_depth && on(s, OP_ZTE)) { k.depth_test = cmp_of(ge_arg(s, OP_ZTST)); k.depth_write = (ge_arg(s, OP_ZMSK) & 1) ? 0 : 1; }
  else k.depth_test = CMP_ALWAYS;
  // stencil test (WebGPU stencil buffer) + what the alpha channel (= PSP stencil bits) receives
  const unsigned abits = cbits[3]; const uint32_t amax = abits ? (1u << abits) - 1u : 0u;
  uint8_t amode = AM_SRC; float aval = 0;
  const bool ste = on(s, OP_STE);
  if (ste) {
    const uint32_t st = ge_arg(s, OP_STST), so = ge_arg(s, OP_SOP);
    const unsigned func = st & 7, zp = sop_of((so >> 16) & 7);
    if (has_depth) {
      k.stencil = 1; k.stencil_func = cmp_of(st); k.stencil_read = uint8_t((st >> 16) & 0xFF);
      k.sfail = sop_of(so & 7); k.zfail = sop_of((so >> 8) & 7); k.zpass = uint8_t(zp);
      k.stencil_write = uint8_t(~pa & 0xFF);
      fx->stencil_ref = (st >> 8) & 0xFF;
      fx->reads_stencil = func != CMP_NEVER && func != CMP_ALWAYS && k.stencil_read != 0;
    } else if (func != CMP_ALWAYS) ap->stencil_fail_ops++;   // no buffer to test against (PSP keeps stencil in the colour target)
    const bool sfail_used = func != CMP_ALWAYS, zfail_used = has_depth && on(s, OP_ZTE) && k.depth_test != CMP_ALWAYS;
    if ((sfail_used && sop_of(so & 7) != SO_KEEP) || (zfail_used && sop_of((so >> 8) & 7) != SO_KEEP)) ap->stencil_fail_ops++;
    switch (zp) {
      case SO_KEEP: amode = AM_KEEP; break;
      case SO_ZERO: amode = AM_ZERO; break;
      case SO_REPLACE: amode = AM_SET; aval = amax ? float(((st >> 8) & 0xFF) & amax) / float(amax) : 0.f; break;
      case SO_INVERT: amode = AM_INVERT; aval = 1.f; break;
      case SO_INCR: amode = AM_INCR; aval = amax ? 1.f / float(amax) : 0.f; if (abits && abits < 8) ap->stencil_small_incr++; break;
      default: amode = AM_DECR; aval = amax ? 1.f / float(amax) : 0.f; if (abits && abits < 8) ap->stencil_small_incr++; break;
    }
  } else amode = AM_KEEP;   // stencil test off: the alpha (= stencil) bits are kept (NOTES-GECORE.md "Stencil = alpha"; checked on TTT vs PPSSPP)
  { uint32_t ab; std::memcpy(&ab, &aval, 4); u->extra[2] = ab; u->extra[3] = amode; }
  // blending
  bool blend = on(s, OP_ABE); unsigned sf = 0, df = 0, op = 0; uint32_t sfix = 0, dfix = 0;
  if (blend) {
    const uint32_t a = ge_arg(s, OP_ALPHA); sf = a & 0xF; df = (a >> 4) & 0xF; op = (a >> 8) & 0xF;
    if (sf > 10) sf = 10; if (df > 10) df = 10; if (op > 5) op = 0;
    sfix = ge_arg(s, OP_SFIX); dfix = ge_arg(s, OP_DFIX);
    if (op == 5) { ap->blend_abs++; fx->rmw = true; fx->rmw_disjoint = true; }   // |src - dst| (factors ignored, as for min/max)
    // doubled alpha factors (6 2a, 7 1-2a, 8 2dA, 9 1-2dA): exact only in the shader, except 2*srcA on the source side of an ADD
    // (premultiplied: s*2a + d*B >= s*2a, so the attachment clamp of the premultiplied source changes nothing)
    const bool dbl = op <= 2 && ((sf >= 7 && sf <= 9) || (sf == 6 && op != 0) || df == 8 || df == 9);
    if (dbl) { ap->blend_double++; fx->rmw = true; fx->rmw_disjoint = true; }
    if (quant) { fx->rmw = true; fx->rmw_disjoint = true; }       // bit-consumed 16-bit target: blend on quantised values
    else if (psm != 3) ap->blend_16bit++;
  }
  // logic op (exact through RMW on the stored bits; RGB only, alpha follows the stencil rule; NOTES-GECORE.md)
  unsigned lop = 3; const bool loe = on(s, OP_LOE);
  if (loe) {
    lop = ge_arg(s, OP_LOP) & 15;
    if (lop == 5) { fx->skip = true; }
    else if (lop != 3 && lop != 0 && lop != 12 && lop != 15) { ap->logic_op++; fx->rmw = true; fx->rmw_disjoint = true; }   // reads dst
  }
  if (force_rmw && !fx->rmw) { fx->rmw = true; if (blend) fx->rmw_disjoint = true; ap->rmw_no_pipeline++; }   // a blend reads what the draw writes
  if (fx->rmw) {
    // AOT precompile: the RMW pipeline has no write-mask state (one per static class). The channels the key's mask leaves alone are
    // put back by the shader from the destination (RMW_KEEP bits): the same bytes the fixed mask kept.
    k.rmw = 1; k.blend = 0; k.src = k.dst = BF_ONE; k.blend_op = 0; k.alpha_op = AM_SRC; k.write_mask = 15;
    u->rmw[0] = sf | (df << 4) | (op << 8) | ((loe ? lop : 3u) << 12) | (blend ? RMW_BLEND : 0u) | (loe && lop != 3 ? RMW_LOGIC : 0u) | ((~uint32_t(wm) & 15u) << RMW_KEEP_SHIFT);
    u->rmw[1] = sfix & 0xFFFFFF; u->rmw[2] = dfix & 0xFFFFFF; u->rmw[3] = eff_c; u->rmw2[0] = eff_a;
    // protected-bits-only draws read no bit they write: consecutive ones with the same masks/format can share one snapshot
    if (!fx->rmw_disjoint && amode != AM_INVERT && amode != AM_INCR && amode != AM_DECR)
      fx->rmw_share = 0x9E3779B97F4A7C15ull ^ (uint64_t(eff_c) << 8) ^ (uint64_t(eff_a) << 40) ^ (uint64_t(psm) << 56) ^ 1;
    else if (!fx->rmw_disjoint) fx->rmw_disjoint = true;   // alpha ops reading dst alpha
    u->flags[0] = flags;
    return;
  }
  if (blend) {
    k.blend = 1;
    k.blend_op = uint8_t(op);
    const bool dst2a = op <= 2 && (df == 6 || df == 7);
    // source factor: 0/1 are DESTINATION colour for the source slot, 0/1 are SOURCE colour for the destination slot
    auto map_src = [&](unsigned f) -> uint8_t {
      switch (f) {
        case 0: return BF_DST; case 1: return BF_ONE_MINUS_DST;
        // with a doubled destination factor the shader alpha is min(2a,1): source-alpha factors are applied in the shader instead
        case 2: if (dst2a) { flags |= F_PREMUL_A; return BF_ONE; } return BF_SRC_ALPHA;
        case 3: if (dst2a) { flags |= F_PREMUL_1MA; return BF_ONE; } return BF_ONE_MINUS_SRC_ALPHA;
        case 4: return BF_DST_ALPHA; case 5: return BF_ONE_MINUS_DST_ALPHA;
        case 6: flags |= F_PREMUL_2A; return BF_ONE;   // add only (else RMW above): s*2a + d*B, 2a unclamped
        default:
          if ((sfix & 0xFFFFFF) == 0xFFFFFF) return BF_ONE; if ((sfix & 0xFFFFFF) == 0) return BF_ZERO;
          flags |= F_PREMUL_SFIX; rgb(sfix, 1, u->fix); return BF_ONE;
      }
    };
    auto map_dst = [&](unsigned f) -> uint8_t {
      switch (f) {
        case 0: return BF_SRC; case 1: return BF_ONE_MINUS_SRC; case 2: return BF_SRC_ALPHA; case 3: return BF_ONE_MINUS_SRC_ALPHA;
        case 4: return BF_DST_ALPHA; case 5: return BF_ONE_MINUS_DST_ALPHA;
        case 6: flags |= F_OUT_ALPHA_2A; return BF_SRC_ALPHA;             // min(2a,1): exact while a <= 128/255 (bound checked)
        case 7: flags |= F_OUT_ALPHA_2A; return BF_ONE_MINUS_SRC_ALPHA;   // max(1-2a,0)
        default:
          if ((dfix & 0xFFFFFF) == 0xFFFFFF) return BF_ONE; if ((dfix & 0xFFFFFF) == 0) return BF_ZERO;
          rgb(dfix, 1, fx->blend_constant); return BF_CONSTANT;
      }
    };
    k.src = map_src(sf); k.dst = map_dst(df);
    if (k.blend_op >= 3) { k.src = BF_ONE; k.dst = BF_ONE; flags &= ~(F_PREMUL_SFIX | F_PREMUL_2A | F_PREMUL_1MA | F_PREMUL_A | F_OUT_ALPHA_2A); }   // min/max ignore factors
  }
  // exact logic ops without a snapshot (RGB only)
  if (loe) {
    switch (lop) {
      case 0: flags |= F_OUT_ZERO; break;
      case 12: flags |= F_OUT_INVERT; break;
      case 15: flags |= F_OUT_ONE; break;
      default: break;
    }
  }
  // alpha channel mode. A mode that overrides the shader's alpha conflicts with colour factors that read source alpha: then the
  // alpha is written by a second, alpha-only pass of the same draw (the renderer emits it; NOTES-GECORE.md "Stencil = alpha").
  k.alpha_op = amode;
  if (amode == AM_KEEP) { k.write_mask &= uint8_t(~8u); k.alpha_op = AM_SRC; }   // keep = no alpha write (cheaper than a blend)
  const bool overrides = amode == AM_SET || amode == AM_INVERT || amode == AM_INCR || amode == AM_DECR;
  const bool reads_sa = k.blend && (k.src == BF_SRC_ALPHA || k.src == BF_ONE_MINUS_SRC_ALPHA || k.dst == BF_SRC_ALPHA || k.dst == BF_ONE_MINUS_SRC_ALPHA);
  if (overrides && (wm & 8)) {
    if (reads_sa) fx->alpha_pass = true;
    else flags |= F_ALPHA_SET;
  } else if (amode == AM_SRC && (flags & F_OUT_ALPHA_2A) && (wm & 8)) { k.alpha_op = AM_HALF; fx->alpha_half = true; }
  u->flags[0] = flags;
}
// Every pass the renderer could record for this (non-RMW) draw has a boot pipeline on a device with `caps`.
bool plan_resolves(const PipelineKey& k, const DrawFixed& fx, uint32_t flags, const BootCaps& caps) {
  for (int above = 0; above < (fx.alpha_half ? 2 : 1); above++) {   // AM_HALF: which way the draw goes depends on its vertices
    DrawPlan p; plan_draw(k, fx, flags, above != 0, caps, &p); StaticKey sk;
    if (!resolve_static(p.colour, flags, 0, caps, &sk)) return false;
    if (p.alpha_pass && !resolve_static(p.alpha, flags, 0, caps, &sk)) return false;
  }
  return true;
}
}  // namespace

void plan_draw(const PipelineKey& key, const DrawFixed& fx, uint32_t flags, bool alpha_above_128, const BootCaps& caps, DrawPlan* out) {
  DrawPlan p; PipelineKey c = key; bool apass = fx.alpha_pass; uint8_t amode2 = key.alpha_op;
  // doubled destination factor: the stored alpha is 0.5 * min(2a,1), exact while a <= 128 for every fragment of the draw
  if (fx.alpha_half) {
    if (alpha_above_128) { c.alpha_op = AM_KEEP; apass = true; amode2 = AM_SRC; p.alpha_set = false; p.half_fallback = true; }
    else p.half_blend = true;
  }
  // 2.0 GS P6: a blended draw whose alpha is a stencil-op value (SET / INVERT / INCR / DECR) in ONE dual-source pass instead of a colour
  // pass + an alpha pass: the same colour and alpha, and the stencil test applied once (the alpha pass could not re-test it).
  if (apass && p.alpha_set && caps.dual && !fx.rmw && c.blend && !fx.alpha_half && !(flags & F_OUT_ALPHA_2A)) {
    PipelineKey dk = c; dk.dual = 1; dk.alpha_op = amode2; StaticKey sk;
    if (resolve_static(dk, flags, 0, caps, &sk)) { c = dk; apass = false; p.dual = true; }   // no boot pipeline for this dual-source state: two passes
  }
  if (apass) {
    c.write_mask &= uint8_t(~8u);
    alpha_pass_key(c, &p.alpha); p.alpha.write_mask = 8; p.alpha.alpha_op = amode2;
  }
  p.colour = c; p.alpha_pass = apass; *out = p;
}

void interpret_draw(const NimbusGeState& s, const NimbusGeDraw& d, Topology topo, const TargetDesc& T, unsigned tex_w, unsigned tex_h,
                    PipelineKey* key, GeUniforms* u, DrawFixed* fx, ApproxCounters* ap) {
  const ApproxCounters before = *ap;
  interpret_impl(s, d, topo, T, tex_w, tex_h, key, u, fx, ap, false);
  // AOT precompile: on a device without per-draw blend state, a draw whose passes are not all in the boot set is drawn by the
  // read-modify-write program (which every static class has). Never taken with per-draw blend state: everything resolves there.
  if (fx->skip || fx->rmw || T.caps.dynamic_blend || (d.clear & 0x80)) return;
  if (plan_resolves(*key, *fx, u->flags[0], T.caps)) return;
  *ap = before;
  interpret_impl(s, d, topo, T, tex_w, tex_h, key, u, fx, ap, true);
}

unsigned alpha_bound(const NimbusGeState& s, const NimbusGeDraw& d, unsigned va, unsigned ta) {
  NgeVtxLayout L; nge_vtx_layout(d.vtype, &L);
  const unsigned c = L.cfmt ? va : (ge_arg(s, OP_AMA) & 0xFF);
  if (d.texture_id == NIMBUS_GE_NONE || (d.clear & 0x80)) return c;
  const uint32_t tf = ge_arg(s, OP_TFUNC); const bool rgba = (tf & 0x100) != 0;
  if (!rgba) return c;
  switch (tf & 7) { case 1: return c; case 3: return ta; default: return (c * ta + 254) / 255; }
}

void alpha_pass_key(const PipelineKey& d, PipelineKey* o) {
  *o = d; o->blend = 0; o->src = o->dst = BF_ONE; o->blend_op = 0; o->write_mask = 8; o->rmw = 0;
  if (d.has_depth) {
    if (d.depth_write) o->depth_test = CMP_EQUAL;   // passes where the colour pass's final depth came from this draw
    o->depth_write = 0;
    o->stencil = 0; o->stencil_write = 0;          // the colour pass already applied the stencil ops
  }
}

bool prim_bounds(const NimbusGeState& s, const NimbusGeDraw& d, const GeVertex* V, const uint32_t* I, size_t nidx, unsigned per_prim,
                 size_t base, std::vector<int32_t>* out) {
  NgeVtxLayout L; nge_vtx_layout(d.vtype, &L);
  const bool through = L.through != 0, skin = !through && L.wfmt && L.nweights;
  float W[16], Vw[16], P[16], B[8][16];
  m43(s.world, W); m43(s.view, Vw); m44(s.proj, P); for (int b = 0; b < 8; b++) m43(s.bone[b], B[b]);
  const float sx = ge_f(s, OP_XSCALE), sy = ge_f(s, OP_YSCALE), cx = ge_f(s, OP_XPOS), cy = ge_f(s, OP_YPOS);
  const float ox = float(ge_arg(s, OP_OFFSETX) & 0xFFFF) / 16.f, oy = float(ge_arg(s, OP_OFFSETY) & 0xFFFF) / 16.f;
  auto mul = [](const float* m, const float* v, float* o) { for (int r = 0; r < 4; r++) o[r] = m[r] * v[0] + m[4 + r] * v[1] + m[8 + r] * v[2] + m[12 + r] * v[3]; };
  bool all = true;
  out->clear();
  for (size_t p = 0; p + per_prim <= nidx; p += per_prim) {
    float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f; bool ok = true;
    for (unsigned k = 0; k < per_prim; k++) {
      const GeVertex& v = V[I[p + k] - base];
      float x, y;
      if (through) { x = v.pos[0]; y = v.pos[1]; }
      else {
        float pos[4] = {v.pos[0], v.pos[1], v.pos[2], 1.f};
        if (skin) { float acc[4] = {0, 0, 0, 0}; for (unsigned b = 0; b < L.nweights; b++) { float t[4]; mul(B[b], pos, t); for (int c = 0; c < 3; c++) acc[c] += v.w[b] * t[c]; } acc[3] = 1; std::memcpy(pos, acc, 16); }
        float a[4], b2[4], c4[4]; mul(W, pos, a); mul(Vw, a, b2); mul(P, b2, c4);
        if (!(c4[3] > 1e-6f)) { ok = false; break; }
        x = (c4[0] * sx + (cx - ox) * c4[3]) / c4[3]; y = (c4[1] * sy + (cy - oy) * c4[3]) / c4[3];
      }
      x0 = std::min(x0, x); y0 = std::min(y0, y); x1 = std::max(x1, x); y1 = std::max(y1, y);
    }
    if (!ok || !(x1 >= x0) || !(y1 >= y0) || x0 < -65536.f || y0 < -65536.f || x1 > 65536.f || y1 > 65536.f) {
      all = false; out->insert(out->end(), {INT32_MIN / 2, INT32_MIN / 2, INT32_MAX / 2, INT32_MAX / 2}); continue;
    }
    out->insert(out->end(), {int32_t(std::floor(x0)) - 1, int32_t(std::floor(y0)) - 1, int32_t(std::ceil(x1)) + 1, int32_t(std::ceil(y1)) + 1});
  }
  return all;
}

// ---------------------------------------------------------------------------------------------------------------------
// Vertex fetch
namespace {
void decode_vertex(const NgeVtxLayout& L, const uint8_t* v, const float* morph_w, GeVertex& o) {
  std::memset(&o, 0, sizeof o);
  if (L.morph <= 1) {
    NgeVertex x; nge_vtx_decode(&L, v, &x);
    std::memcpy(o.pos, x.pos, 12); std::memcpy(o.uv, x.uv, 8); std::memcpy(o.nrm, x.nrm, 12); std::memcpy(o.w, x.w, 32); o.color = x.rgba;
    return;
  }
  float c[4] = {0, 0, 0, 0};
  for (unsigned k = 0; k < L.morph; k++) {
    NgeVertex x; nge_vtx_decode(&L, v + size_t(k) * L.size, &x); const float w = morph_w[k];
    for (int i = 0; i < 3; i++) { o.pos[i] += w * x.pos[i]; o.nrm[i] += w * x.nrm[i]; }
    for (int i = 0; i < 2; i++) o.uv[i] += w * x.uv[i];
    for (int i = 0; i < 8; i++) o.w[i] += w * x.w[i];
    for (int i = 0; i < 4; i++) c[i] += w * float((x.rgba >> (i * 8)) & 0xFF);
  }
  uint32_t col = 0;
  for (int i = 0; i < 4; i++) col |= uint32_t(std::clamp(std::lround(c[i]), 0l, 255l)) << (i * 8);
  o.color = col;
}
}  // namespace

// ---- Bezier / spline patches (decoder option patch_passthrough: control points arrive as a draw) ----
namespace {
// Cubic Bernstein basis.
void bern(float t, float b[4]) { const float u = 1.f - t; b[0] = u * u * u; b[1] = 3.f * t * u * u; b[2] = 3.f * t * t * u; b[3] = t * t * t; }
// Cox-de Boor: cubic B-spline basis values of all n control points at parameter x over knot vector k (n + 4 knots, domain
// [k[3], k[n]]). x is kept just inside the domain so the half-open spans also cover the end point.
void bspline(const std::vector<float>& k, unsigned n, float x, std::vector<float>& out) {
  const float lo = k[3], hi = k[n]; x = std::clamp(x, lo, hi - (hi - lo) * 1e-6f);
  std::vector<float> N(k.size() - 1, 0.f);
  for (size_t i = 0; i < N.size(); i++) N[i] = (x >= k[i] && x < k[i + 1]) ? 1.f : 0.f;
  for (unsigned p = 1; p <= 3; p++)
    for (size_t i = 0; i + p < N.size(); i++) {
      const float a = k[i + p] - k[i], b = k[i + p + 1] - k[i + 1];
      N[i] = (a > 0 ? (x - k[i]) / a * N[i] : 0.f) + (b > 0 ? (k[i + p + 1] - x) / b * N[i + 1] : 0.f);
    }
  out.assign(N.begin(), N.begin() + n);
}
// Knots for n control points; open start/end clamp the curve to the first/last control point (GE spline edge types).
std::vector<float> knots(unsigned n, bool open_start, bool open_end) {
  std::vector<float> k(n + 4); for (unsigned i = 0; i < n + 4; i++) k[i] = float(i);
  if (open_start) for (unsigned i = 0; i < 3; i++) k[i] = k[3];
  if (open_end) for (unsigned i = n + 1; i < n + 4; i++) k[i] = k[n];
  return k;
}
}  // namespace

bool tessellate_patch(const NimbusGeFrameHeader* f, const NimbusGeDraw& d, const NimbusGeState& s, size_t base, std::vector<GeVertex>& V,
                      std::vector<uint32_t>& I, Topology* topo, FetchStats* st) {
  NgeVtxLayout L; if (nge_vtx_layout(d.vtype, &L) || !L.pfmt || !L.total) return false;
  const unsigned U = d.patch_u, W = d.patch_v; if (U < 4 || W < 4 || U > 64 || W > 64) return false;
  const unsigned ds = std::clamp<unsigned>(d.patch_div_s, 1, 64), dt = std::clamp<unsigned>(d.patch_div_t, 1, 64);
  const uint8_t* fb = reinterpret_cast<const uint8_t*>(f); const uint8_t* vb = fb + d.vtx_blob_off; const uint32_t nv = d.vtx_bytes / L.total;
  float mw[8]; for (int k = 0; k < 8; k++) mw[k] = ge_bits_float(s.morph[k]);
  // control points (index list resolved)
  std::vector<GeVertex> cp(size_t(U) * W);
  for (unsigned i = 0; i < U * W; i++) {
    uint32_t v = i;
    if (L.idx_fmt) { const uint8_t* ib = fb + d.idx_blob_off; const unsigned isz = L.idx_fmt == 1 ? 1 : 2; if (d.idx_bytes < (i + 1) * isz) return false;
      v = isz == 1 ? ib[i] : uint32_t(ib[2 * i] | (ib[2 * i + 1] << 8)); if (v < d.index_min) return false; v -= d.index_min; }
    if (v >= nv) return false;
    decode_vertex(L, vb + size_t(v) * L.total, mw, cp[i]);
  }
  // parameter samples along u and v: weights of every control point column/row
  std::vector<std::vector<float>> wu, wv; std::vector<float> su, sv;   // global uv parameter 0..1 per sample
  auto samples = [&](unsigned n, unsigned div, bool spline, unsigned edge, std::vector<std::vector<float>>& w, std::vector<float>& g) {
    if (!spline) {
      const unsigned patches = (n - 1) / 3;
      for (unsigned p = 0; p < patches; p++) for (unsigned k = (p ? 1 : 0); k <= div; k++) {
        const float t = float(k) / float(div); float b[4]; bern(t, b);
        std::vector<float> row(n, 0.f); for (int j = 0; j < 4; j++) row[p * 3 + j] = b[j];
        w.push_back(row); g.push_back((float(p) + t) / float(patches));
      }
    } else {
      const auto k = knots(n, (edge & 1) != 0, (edge & 2) != 0); const float a = k[3], b = k[n];
      const unsigned steps = div * (n - 3);
      for (unsigned i = 0; i <= steps; i++) { const float x = a + (b - a) * float(i) / float(steps); std::vector<float> row; bspline(k, n, x, row); w.push_back(row); g.push_back(float(i) / float(steps)); }
    }
  };
  const bool spline = d.kind == NGE_DRAW_SPLINE;
  samples(U, ds, spline, d.patch_flags & 3, wu, su); samples(W, dt, spline, (d.patch_flags >> 2) & 3, wv, sv);
  const size_t at = base + V.size(); const unsigned cols = unsigned(wu.size()), rows = unsigned(wv.size());
  for (unsigned r = 0; r < rows; r++) for (unsigned c = 0; c < cols; c++) {
    GeVertex o; std::memset(&o, 0, sizeof o); float col[4] = {0, 0, 0, 0};
    for (unsigned j = 0; j < W; j++) for (unsigned i = 0; i < U; i++) {
      const float w = wu[c][i] * wv[r][j]; if (w == 0.f) continue; const GeVertex& p = cp[size_t(j) * U + i];
      for (int k = 0; k < 3; k++) { o.pos[k] += w * p.pos[k]; o.nrm[k] += w * p.nrm[k]; }
      for (int k = 0; k < 2; k++) o.uv[k] += w * p.uv[k];
      for (int k = 0; k < 8; k++) o.w[k] += w * p.w[k];
      for (int k = 0; k < 4; k++) col[k] += w * float((p.color >> (k * 8)) & 0xFF);
    }
    if (!L.tfmt) { o.uv[0] = su[c]; o.uv[1] = sv[r]; }   // generated patch uv (convention, NOTES-GECORE.md)
    for (int k = 0; k < 4; k++) o.color |= uint32_t(std::clamp(std::lround(col[k]), 0l, 255l)) << (k * 8);
    V.push_back(o);
  }
  st->vertices_in += U * W; st->vertices_out += size_t(cols) * rows;
  const bool flip = (ge_arg(s, OP_PFACE) & 1) != 0;   // PFACE: reverses the patch winding (convention)
  const size_t i0 = I.size();
  switch (d.patch_prim) {
    case 2: *topo = Topology::Points; for (uint32_t k = 0; k < cols * rows; k++) I.push_back(uint32_t(at + k)); break;
    case 1: *topo = Topology::Lines;
      for (uint32_t r = 0; r < rows; r++) for (uint32_t c = 0; c < cols; c++) {
        const uint32_t v0 = uint32_t(at + r * cols + c);
        if (c + 1 < cols) { I.push_back(v0); I.push_back(v0 + 1); }
        if (r + 1 < rows) { I.push_back(v0); I.push_back(v0 + cols); }
      }
      break;
    default: *topo = Topology::Triangles;
      for (uint32_t r = 0; r + 1 < rows; r++) for (uint32_t c = 0; c + 1 < cols; c++) {
        const uint32_t a = uint32_t(at + r * cols + c), b = a + 1, cc = a + cols, dd = cc + 1;
        if (!flip) { I.insert(I.end(), {a, cc, b, b, cc, dd}); } else { I.insert(I.end(), {a, b, cc, b, dd, cc}); }
      }
  }
  st->indices_out += I.size() - i0;
  return true;
}

// PERF (-directed, 2026-11-05): reserve(size + n) grows a vector to EXACTLY size + n, so while a frame's vertex/index vectors are
// still growing (first frames, every scene that is bigger than any before) each draw reallocated and re-copied everything appended so
// far: O(draws x vertices) memmove per frame (perf: 22-29% of the render thread in vector::reserve). Grow geometrically instead.
template <class T> static inline void grow_for(std::vector<T>& v, size_t more) {
  const size_t need = v.size() + more;
  if (need > v.capacity()) v.reserve(need > v.capacity() * 2 ? need : v.capacity() * 2);
}

bool fetch_draw(const NimbusGeFrameHeader* f, const NimbusGeDraw& d, const NimbusGeState& s, size_t base, void* vout, void* iout,
                Topology* topo, FetchStats* st) {
  auto& V = *static_cast<std::vector<GeVertex>*>(vout);
  auto& I = *static_cast<std::vector<uint32_t>*>(iout);
  if (d.kind == NGE_DRAW_BEZIER || d.kind == NGE_DRAW_SPLINE) return tessellate_patch(f, d, s, base, V, I, topo, st);
  if (d.kind != NGE_DRAW_PRIM || d.prim > 6) return false;
  NgeVtxLayout L; if (nge_vtx_layout(d.vtype, &L) || !L.pfmt || !L.total) return false;
  const uint8_t* fb = reinterpret_cast<const uint8_t*>(f);
  const uint8_t* vb = fb + d.vtx_blob_off; const uint32_t nv = d.vtx_bytes / L.total;
  if (!nv) return false;
  float mw[8]; for (int k = 0; k < 8; k++) mw[k] = ge_bits_float(s.morph[k]);
  // index list
  thread_local std::vector<uint32_t> idx_scratch;   // RENDER-PERF: no allocation per draw
  idx_scratch.resize(d.vertex_count); uint32_t* const idx = idx_scratch.data();
  if (L.idx_fmt) {
    const uint8_t* ib = fb + d.idx_blob_off; const unsigned isz = L.idx_fmt == 1 ? 1 : 2;
    if (d.idx_bytes < d.vertex_count * isz) return false;
    for (uint32_t i = 0; i < d.vertex_count; i++) {
      uint32_t v = isz == 1 ? ib[i] : uint32_t(ib[2 * i] | (ib[2 * i + 1] << 8));
      if (v < d.index_min || v - d.index_min >= nv) return false;
      idx[i] = v - d.index_min;
    }
  } else {
    if (nv < d.vertex_count) return false;
    for (uint32_t i = 0; i < d.vertex_count; i++) idx[i] = i;
  }
  st->vertices_in += d.vertex_count;
  const bool flat = (s.reg[0x50] >> 24) == 0x50 && (s.reg[0x50] & 1) == 0;
  const uint32_t n = d.vertex_count;
  if (d.prim == 6) {   // sprites: corners from the pair, attributes of the second vertex except uv per corner
    *topo = Topology::Triangles;
    grow_for(V, size_t(n / 2) * 4); grow_for(I, size_t(n / 2) * 6);
    for (uint32_t i = 0; i + 1 < n; i += 2) {
      GeVertex a, b; decode_vertex(L, vb + size_t(idx[i]) * L.total, mw, a); decode_vertex(L, vb + size_t(idx[i + 1]) * L.total, mw, b);
      const size_t at = base + V.size();
      GeVertex c[4] = {b, b, b, b};
      const float xs[2] = {a.pos[0], b.pos[0]}, ys[2] = {a.pos[1], b.pos[1]}, us[2] = {a.uv[0], b.uv[0]}, vs[2] = {a.uv[1], b.uv[1]};
      for (int k = 0; k < 4; k++) { c[k].pos[0] = xs[k & 1]; c[k].pos[1] = ys[k >> 1]; c[k].uv[0] = us[k & 1]; c[k].uv[1] = vs[k >> 1]; }
      V.insert(V.end(), c, c + 4);
      const uint32_t q[6] = {0, 1, 2, 2, 1, 3};
      for (uint32_t k : q) I.push_back(uint32_t(at + k));
    }
    st->vertices_out += size_t(n / 2) * 4; st->indices_out += size_t(n / 2) * 6;
    return true;
  }
  const size_t at = base + V.size();
  if (L.idx_fmt && n && nv > n) {
    // Sparse indexed draws carry the entire min..max source span. Decode only
    // referenced vertices, preserving source order and every primitive's index
    // order (including duplicates and the flat-shading provoking vertex).
    // Scratch is private to the fetch/predecode thread; no per-draw allocation
    // after its high-water mark, and the map is bounded by the u16 index domain.
    thread_local std::vector<uint32_t> referenced, remap;
    referenced.assign(idx, idx + n);
    std::sort(referenced.begin(), referenced.end());
    referenced.erase(std::unique(referenced.begin(), referenced.end()), referenced.end());
    const size_t map_size = size_t(referenced.back()) + 1;
    if (remap.size() < map_size) remap.resize(map_size);
    grow_for(V, referenced.size());
    for (uint32_t i = 0; i < referenced.size(); i++) {
      const uint32_t source = referenced[i]; remap[source] = i;
      GeVertex x; decode_vertex(L, vb + size_t(source) * L.total, mw, x); V.push_back(x);
    }
    for (uint32_t i = 0; i < n; i++) idx[i] = remap[idx[i]];
    st->vertices_out += referenced.size();
  } else {
    grow_for(V, nv);   // RENDER-PERF: decode into a hot local and append (no zero pass over the new range first)
    for (uint32_t i = 0; i < nv; i++) { GeVertex x; decode_vertex(L, vb + size_t(i) * L.total, mw, x); V.push_back(x); }
    st->vertices_out += nv;
  }
  const size_t i0 = I.size();
  grow_for(I, size_t(n) * 3);
  auto tri = [&](uint32_t a, uint32_t b, uint32_t c) {
    if (flat) { I.push_back(uint32_t(at + c)); I.push_back(uint32_t(at + a)); I.push_back(uint32_t(at + b)); }   // provoking (last) first, same winding
    else { I.push_back(uint32_t(at + a)); I.push_back(uint32_t(at + b)); I.push_back(uint32_t(at + c)); }
  };
  switch (d.prim) {
    case 0: *topo = Topology::Points; for (uint32_t i = 0; i < n; i++) I.push_back(uint32_t(at + idx[i])); break;
    case 1: *topo = Topology::Lines; for (uint32_t i = 0; i + 1 < n; i += 2) { I.push_back(uint32_t(at + idx[i + (flat ? 1 : 0)])); I.push_back(uint32_t(at + idx[i + (flat ? 0 : 1)])); } break;
    case 2: *topo = Topology::Lines; for (uint32_t i = 0; i + 1 < n; i++) { I.push_back(uint32_t(at + idx[i + (flat ? 1 : 0)])); I.push_back(uint32_t(at + idx[i + (flat ? 0 : 1)])); } break;
    case 3: *topo = Topology::Triangles; for (uint32_t i = 0; i + 2 < n; i += 3) tri(idx[i], idx[i + 1], idx[i + 2]); break;
    case 4: *topo = Topology::Triangles; for (uint32_t i = 0; i + 2 < n; i++) { if (i & 1) tri(idx[i + 1], idx[i], idx[i + 2]); else tri(idx[i], idx[i + 1], idx[i + 2]); } break;
    case 5: *topo = Topology::Triangles; for (uint32_t i = 1; i + 1 < n; i++) tri(idx[0], idx[i], idx[i + 1]); break;
    default: return false;
  }
  st->indices_out += I.size() - i0;
  return true;
}

}  // namespace nimbus::gecore
