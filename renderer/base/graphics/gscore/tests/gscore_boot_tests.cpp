// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// gscore_boot_tests (CPU only): the PS2 core's boot pipeline set and its rule mapping (gscore/gs_boot.hpp, AOT plan step 4).
// Sweeps every blend state, write mask, alpha-test split, depth class and pass shape a GS draw can ask for, on all eight device
// classes (per-draw blend x dual source x stencil), and checks that every sub-pass resolves to a pipeline OF THE BOOT SET whose
// shader variant draws that pass correctly: no register value can ask for a pipeline that was not built at boot.
#include <cinttypes>
#include <cstdio>
#include <vector>
#include "gscore/gs_boot.hpp"
using namespace nimbus::gscore;

static uint64_t g_checks = 0, g_fail = 0;
#define CHECK(c) do { g_checks++; if (!(c)) { if (g_fail++ < 20) std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

int main() {
  // the fixed table: no duplicate entries, base variants on every depth-class entry, a no-depth entry only where the depth one exists
  for (unsigned i = 0; i < kMainBlendCount; i++) { CHECK((kMainBlends[i].depth & 3u) == 3u); CHECK((kMainBlends[i].nodepth & ~kMainBlends[i].depth) == 0u); CHECK(kMainBlends[i].nodepth == 0u || (kMainBlends[i].nodepth & 3u) == 3u);
    for (unsigned j = 0; j < i; j++) CHECK(!(kMainBlends[i].t == kMainBlends[j].t)); CHECK(blend_index(Program::Main, kMainBlends[i].t) == int(i)); }
  for (unsigned i = 0; i < kDualBlendCount; i++) { CHECK((kDualBlends[i].depth & 3u) == 3u); CHECK(kDualBlends[i].nodepth == 0u || (kDualBlends[i].nodepth & 3u) == 3u); CHECK(kDualBlends[i].t.mask & 8u); CHECK(blend_index(Program::Dual, kDualBlends[i].t) == int(i)); }
  // the states the two PS2 games' recorded lists hold (2.0 manifests: 8 tuples) keep their fixed-function path on a table device
  { const BootCaps t{false, true, true};
    auto k = [](bool ds, bool blend, uint32_t op, uint32_t sf, uint32_t df, uint32_t mask) { return K_DEPTH | (ds ? K_DS : 0u) | (mask << K_WMASK_SHIFT) | (blend ? K_BLEND | (sf << K_SRC_SHIFT) | (df << K_DST_SHIFT) | (op << K_OP_SHIFT) : 0u); };
    CHECK(pass_in_boot_set(k(true, true, 0, F_SRCA, F_INV_SRCA, 15), t)); CHECK(pass_in_boot_set(k(false, false, 0, 0, 0, 15), t)); CHECK(pass_in_boot_set(k(false, true, 0, F_ONE, F_ONE, 15), t));
    CHECK(pass_in_boot_set(k(false, true, 0, F_SRCA, F_INV_SRCA, 7), t)); CHECK(pass_in_boot_set(k(false, true, 2, F_ONE, F_ONE, 15), t)); CHECK(pass_in_boot_set(k(false, false, 0, 0, 0, 8), t));
    CHECK(pass_in_boot_set(k(false, true, 0, F_ONE, F_ONE, 7), t)); CHECK(pass_in_boot_set(K_RMW | K_DEPTH | (15u << K_WMASK_SHIFT), t));
    CHECK(pass_in_boot_set((15u << K_WMASK_SHIFT), t)); }   // opaque without a depth attachment
  for (unsigned c = 0; c < 8; c++) {
    const BootCaps caps{(c & 1u) != 0u, (c & 2u) != 0u, (c & 4u) != 0u};
    std::vector<uint8_t> ids(1u << 27, 0); unsigned n = 0;   // 2.2: static_key_id is 1 + 2 + 16 + 8 bits
    for_each_boot_key(caps, [&](const StaticKey& s) { n++; CHECK(in_boot_set(s, caps)); CHECK(static_key_id(s) < ids.size() && !ids[static_key_id(s)]); ids[static_key_id(s)] = 1; CHECK(caps.dual || s.program != uint8_t(Program::Dual)); CHECK((s.blend == kDynamicBlend) == (caps.dynamic_blend || s.program == uint8_t(Program::Rmw))); });
    CHECK(n == boot_draw_pipelines(caps)); CHECK(n + boot_utility_pipelines(caps) <= 150u);
    uint64_t draws = 0, forced = 0, passes = 0, lean_passes = 0; uint64_t by_variant[kVariantCount] = {};
    for (unsigned depth = 0; depth < 2; depth++) for (unsigned blend = 0; blend < 2; blend++) for (uint32_t sf = 0; sf < (blend ? 6u : 1u); sf++) for (uint32_t df = 0; df < (blend ? 6u : 1u); df++)
    for (uint32_t op = 0; op < (blend ? 3u : 1u); op++) for (unsigned uses_as = 0; uses_as < (blend ? 2u : 1u); uses_as++) for (uint32_t wmask = 0; wmask < 16; wmask++) for (unsigned zw = 0; zw < (depth ? 2u : 1u); zw++)
    for (unsigned ate = 0; ate < 2; ate++) for (uint32_t atst = 0; atst < (ate ? 3u : 1u); atst++)   /* ATST: 0 never, 1 always, any other */ for (uint32_t afail = 0; afail < (ate ? 4u : 1u); afail++) {
      SubIn in; in.blend = blend != 0; in.uses_as = uses_as != 0; in.has_dual = caps.dual; in.zwrite = zw != 0; in.wmask = wmask; in.ate = ate != 0; in.atst = atst; in.afail = afail;
      SubPlan p = plan_subs(in); draws++;
      bool rmw = !subs_in_boot_set(p, depth != 0, sf, df, op, caps);
      if (rmw) { forced++; in.rmw = true; p = plan_subs(in); }
      if (caps.dynamic_blend) CHECK(!rmw);
      for (unsigned i = 0; i < p.n; i++) {
        const Sub& sb = p.s[i]; if (!sb.wmask && !sb.zwrite) continue;
        CHECK(!sb.ds || caps.dual); CHECK(!rmw || (!sb.blend && !sb.ds && !sb.alpha_only));
        const uint32_t base = sub_key(sb, rmw, depth != 0, sf, df, op);
        for (uint32_t dyn = 0; dyn < 3; dyn += 2) {   // depth / stencil bits never change the pipeline
          const uint32_t key = base | (depth ? (dyn << K_ZCMP_SHIFT) | (dyn == 2 ? K_ZWRITE | K_STEN | (2u << K_SOP_SHIFT) : dyn == 1 ? K_STEN | K_SCMP_ALWAYS | (3u << K_SOP_SHIFT) : 0u) : 0u);
          for (unsigned tme = 0; tme < 2; tme++) for (uint32_t tm = 0; tm < (tme ? 4u : 1u); tm++) for (uint32_t gates = 0; gates < 4; gates++) for (unsigned feat = 0; feat < 2; feat++) for (unsigned lean = 0; lean < 2; lean++) {
            uint32_t spec = (tme ? S_TME : 0u) | (tm << S_TEXMODE_SHIFT) | (gates << 16) | (feat ? S_FST | S_FGE | S_IIP | S_LINEAR | (1u << 23) | (1u << 24) : 0u);
            if (sb.pass_sel != 2) spec |= S_AGATE;
            if (lean) {   // gs_hw.cpp's lean condition: a textured (texmode 2 / 3), hardware-blended, gate-free colour pass, and its lean pipeline is in the set
              if (rmw || !tme || tm < 2 || !sb.blend || sb.alpha_only || sb.pass_sel != 2 || (spec & S_MGATE) || feat || !lean_in_boot_set(key, caps)) continue;
              spec |= S_LEAN; lean_passes++;
            }
            StaticKey s; passes++;
            const bool ok = resolve_static(key, spec, caps, &s);
            CHECK(ok); if (!ok) continue;
            CHECK(in_boot_set(s, caps)); CHECK(ids[static_key_id(s)] == 1);
            CHECK(s.has_depth == depth); CHECK(s.program == uint8_t(rmw ? Program::Rmw : sb.ds ? Program::Dual : Program::Main));
            CHECK(variant_fits(Variant(s.variant), spec)); CHECK(!rmw || s.variant == 0);
            if (!caps.dynamic_blend && !rmw) CHECK((sb.ds ? kDualBlends[s.blend].t : kMainBlends[s.blend].t) == blend_tuple(key));
            by_variant[s.variant]++;
          }
        }
      }
    }
    // HOTPASS: the rows. On a device a row is for: the row's own pass resolves to the row's pipeline (and that pipeline is in the set); a pass
    // that differs from it in any one bit of the shape word, in the program or in the depth class does not; on a device it is not for, no pass
    // resolves to it. A dual-source pass is never lean. Without a baked blend the rows that differ only in the blend entry share one pipeline.
    uint64_t row_passes = 0, rows_here = 0;
    for (unsigned i = 0; i < kExactCount; i++) {
      const ExactUse& x = kExact[i]; const bool here = exact_row_for(i, caps) && (x.program != uint8_t(Program::Dual) || caps.dual);
      const Program prog = Program(x.program);
      uint32_t key = (x.has_depth ? K_DEPTH : 0u) | (prog == Program::Rmw ? K_RMW : 0u) | (prog == Program::Dual ? K_DS : 0u);
      if (prog != Program::Rmw) { const BlendTuple t = prog == Program::Dual ? kDualBlends[x.blend].t : kMainBlends[x.blend].t;
        key |= uint32_t(t.mask) << K_WMASK_SHIFT; if (t.enabled) key |= K_BLEND | (uint32_t(t.src) << K_SRC_SHIFT) | (uint32_t(t.dst) << K_DST_SHIFT) | (uint32_t(t.op) << K_OP_SHIFT);
        CHECK(blend_tuple(key) == t); }
      else key |= 15u << K_WMASK_SHIFT;
      StaticKey s; const bool ok = resolve_static(key, x.spec, caps, &s);
      if (!here) { CHECK(!ok || s.variant != 6 + i); CHECK(!in_boot_set(StaticKey{x.has_depth, x.program, uint16_t(6 + i), uint8_t((caps.dynamic_blend || prog == Program::Rmw) ? kDynamicBlend : x.blend)}, caps)); continue; }
      rows_here++; CHECK(ok); if (!ok) continue;
      CHECK(s.variant >= 6); CHECK(in_boot_set(s, caps)); CHECK(ids[static_key_id(s)] == 1); CHECK(variant_fits(Variant(s.variant), x.spec));
      CHECK(kExact[s.variant - 6].spec == x.spec && kExact[s.variant - 6].program == x.program && kExact[s.variant - 6].has_depth == x.has_depth);
      if (!caps.dynamic_blend && prog != Program::Rmw) CHECK(s.variant == 6 + i && s.blend == x.blend);   // a baked blend: the row itself
      else CHECK(s.blend == kDynamicBlend);
      for (unsigned bit = 0; bit < 26; bit++) {   // one bit off: never this row's pipeline, and still a pipeline of the set
        const uint32_t other = x.spec ^ (1u << bit); if (!((1u << bit) & S_ALL)) continue;
        if ((other & S_LEAN) && (prog != Program::Main || !lean_in_boot_set(key, caps) || !(other & S_TME) || (other & S_GATES))) continue;   // not a shape the draw path can build
        StaticKey o; const bool ok2 = resolve_static(key, other, caps, &o); CHECK(ok2); if (!ok2) continue; row_passes++;
        CHECK(in_boot_set(o, caps)); CHECK(variant_fits(Variant(o.variant), other)); CHECK(o.variant < 6 || kExact[o.variant - 6].spec == other);
      }
      { StaticKey o; const uint32_t k2 = key ^ K_DEPTH;   // the other depth class
        if (resolve_static(k2, x.spec, caps, &o)) { CHECK(o.has_depth != x.has_depth); CHECK(o.variant < 6 || (kExact[o.variant - 6].spec == x.spec && kExact[o.variant - 6].has_depth == o.has_depth)); } }
    }
    for (uint32_t k = 0; k < 2; k++) CHECK(!lean_in_boot_set(K_DS | (k ? K_DEPTH : 0u) | K_BLEND | (uint32_t(F_SRCA) << K_SRC_SHIFT) | (uint32_t(F_INV_SRCA) << K_DST_SHIFT) | (15u << K_WMASK_SHIFT), caps));
    uint64_t by_rows = 0; for (unsigned v = 6; v < kVariantCount; v++) by_rows += by_variant[v];
    std::printf("class %u (per-draw blend %d, dual %d, stencil %d): %u draw + %u utility pipelines, %u shader modules | sweep: %" PRIu64 " draws, %" PRIu64 " to RMW by rule 1, %" PRIu64 " passes resolved (%" PRIu64 " lean); by variant G %" PRIu64 " N %" PRIu64 " F %" PRIu64 " T %" PRIu64 " TG %" PRIu64 " L %" PRIu64 " rows %" PRIu64 " | hot-pass rows for this class %" PRIu64 " of %u, %" PRIu64 " one-bit-off passes\n",
                c, int(caps.dynamic_blend), int(caps.dual), int(caps.stencil), n, boot_utility_pipelines(caps), boot_shader_modules(caps), draws, forced, passes, lean_passes,
                by_variant[0], by_variant[1], by_variant[2], by_variant[3], by_variant[4], by_variant[5], by_rows, rows_here, kExactCount, row_passes);
  }
  std::printf("gscore_boot_tests: %" PRIu64 " checks, %" PRIu64 " failed\n", g_checks, g_fail);
  return g_fail ? 1 : 0;
}
