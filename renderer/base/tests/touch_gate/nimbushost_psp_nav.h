// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// TOUCH17: "Stick also navigates menus" for the PSP games, in the HOST's input mapping.
// The PSP games' menus ignore the analog nub (PPSSPP oracle, Tag Team title menu: nub held 1.2 s, no move; D-pad moves), so the stick has to be turned into D-pad
// presses outside fights. In a fight the D-pad is a different input (Tag Team: partner strategy; double-tap = dash) so the stick must stay analog only there. Which
// is a guest-state question, hence a per-game table next to k_outcome_rows (nimbushost-psp.c):
//   For exact-word rows, fight running <=> every {addr,val} equals the guest word (u32 LE). An unknown game never navigates.
//   ULUS10234 Another Road: 0x08ab329c == 0xffffffff (the match record phase word the resync gate and the outcome row use).
//   ULUS10081 Shin Budokai: 0x08a263f4 == 0xffffffff (same record layout, lane CORE18 patch 05-outcome-row).
//   ULUS10537 Tag Team: 0x0974c46c == 0x01010000 AND 0x08b49028 == 0 (TOUCH-LOG: guest RAM compared at menu / setup / character select / loading / cutscene / 4 fight setups
//     (1v1 and 2v2, different characters) / pause / result screen / rematch menu; the first is the "battle scene updating" flag (0 in menus, 0x01000000 while loading,
//     cut scenes and PAUSED, 0x01010000 from READY to the end), the second is the result/rematch-menu phase (2 on the result screen and the Rematch menu, 0 otherwise)).
//   NPJH50107: 0x08bd2d48 == 0xffffffff while the match record is live. Saved states: menu at1100, font 1050, OSK 2118,
//     discovery01 and pair02 read 0. Fight-end states (pipeline-memo 1x, fight-profile, native-fight-smoke) read 0xffffffff,
//     with winner +0x0c = 0 and round wins +0x14/+0x18 = 3 and 2. Same layout as the ULUS outcome rows. A result screen was not captured.
// The renderer only REQUESTS the mode (Pad.flags bit 0, psp_input.hpp kPadFlagStickNav, setting psp_stick_nav, default on); this header decides and acts.
// Mapping: 4-way only (no diagonals), engage at 50% deflection (release below 40%), repeat counted in EMULATED FIELDS (60 Hz): first press 3 fields, the repeat starts after
// 21 fields (350 ms), then one press every 7 fields (117 ms). Nothing is added while L/R/Cross/Circle/Square/Triangle is held. The analog values are kept.
#ifndef NIMBUSHOST_PSP_NAV_H
#define NIMBUSHOST_PSP_NAV_H
#include <stdint.h>
#include <string.h>
#include "nimbus_psp_machine.h"

#define NPH_PAD_FLAG_NAV 1u
typedef struct { uint32_t addr, val; } NphNavCond;
typedef struct { const char* game; NphNavCond c[2]; } NphNavRow;   /* a zero addr ends the list */
static const NphNavRow k_nph_nav_rows[] = {
  { "ULUS10537", { { 0x0974c46cu, 0x01010000u }, { 0x08b49028u, 0u } } },
  { "ULUS10234", { { 0x08ab329cu, 0xffffffffu }, { 0u, 0u } } },
  { "ULUS10081", { { 0x08a263f4u, 0xffffffffu }, { 0u, 0u } } },
  { "NPJH50107", { { 0x08bd2d48u, 0xffffffffu }, { 0u, 0u } } },
};
/* Bleach uses packed battle flags at c[0]. The rematch arena may be at
 * 0x00400000 (READY has 0x00400100), before the ordinary in-round bit is set. */
static const NphNavRow k_nph_nav_bleach = { "NPHG00087", { { 0x08a42628u, 0u }, { 0x08bb73f8u, 0u } } };
typedef struct { unsigned dir; int n; } NphNav;   /* dir: 1 L, 2 R, 4 D, 8 U (0 = none), n = fields held */
static inline const NphNavRow* nph_nav_row(const char* game_id) {
  if (!game_id) return NULL;
  for (size_t i = 0; i < sizeof k_nph_nav_rows / sizeof k_nph_nav_rows[0]; i++) if (!strcmp(game_id, k_nph_nav_rows[i].game)) return &k_nph_nav_rows[i];
  return !strcmp(game_id, k_nph_nav_bleach.game) ? &k_nph_nav_bleach : NULL;
}
static inline uint32_t nph_nav_rd(const NimbusPspMemoryView* mv, uint32_t a) {
  uint32_t o = a & mv->mask, w = 0;
  if (o >= mv->ram_base && (uint64_t)o + 4 <= (uint64_t)mv->ram_base + mv->ram_bytes) memcpy(&w, mv->base + o, 4);
  return w;
}
/* 1 while a fight is running for this row (stick stays analog only). */
static inline int nph_nav_fighting(const NphNavRow* r, const NimbusPspMemoryView* mv) {
  if (r == &k_nph_nav_bleach) {
    const uint32_t flags = nph_nav_rd(mv, r->c[0].addr);
    return (flags & 0x00400001u) && !(flags & 0x05000200u) &&   /* arena/round, not results, loading or intro */
           !(nph_nav_rd(mv, r->c[1].addr) & 0xffu);             /* the native pause byte */
  }
  for (int i = 0; i < 2; i++) if (r->c[i].addr && nph_nav_rd(mv, r->c[i].addr) != r->c[i].val) return 0;
  return 1;
}
/* Pure step (unit-testable): lx/ly are the PSP bytes (128 = centre, y down). Returns the D-pad bits (sceCtrl UP 0x10 RIGHT 0x20 DOWN 0x40 LEFT 0x80) for this field. */
static inline uint32_t nph_nav_step(NphNav* s, unsigned lx, unsigned ly, uint32_t held) {
  const int sx = (int)lx - 128, sy = 128 - (int)ly;   /* sy up+ */
  const int ax = sx < 0 ? -sx : sx, ay = sy < 0 ? -sy : sy, m = ax > ay ? ax : ay, th = s->dir ? 51 : 64;
  unsigned d = 0;
  if (m >= th) { if (ax >= ay) d = sx < 0 ? 1u : 2u; else d = sy < 0 ? 4u : 8u; }
  if (d != s->dir) { s->dir = d; s->n = 0; } else if (d) s->n++;
  if (!d || (held & (0x100u | 0x200u | 0x1000u | 0x2000u | 0x4000u | 0x8000u))) return 0;
  const int press = s->n < 3 || (s->n >= 21 && ((s->n - 21) % 7) < 3);
  if (!press) return 0;
  return d == 1 ? 0x80u : d == 2 ? 0x20u : d == 4 ? 0x40u : 0x10u;
}
/* Host hook: call on the live pad right before nimbus_psp_machine_pad(). `req` = pad.flags & NPH_PAD_FLAG_NAV from the renderer. */
static inline void nph_nav_apply(NphNav* s, const NphNavRow* row, int req, const NimbusPspMachine* m, NimbusPspPad* pad) {
  if (!req || !row) { s->dir = 0; s->n = 0; return; }
  NimbusPspMemoryView mv; nimbus_psp_machine_memory(m, &mv);
  if (nph_nav_fighting(row, &mv)) { s->dir = 0; s->n = 0; return; }
  pad->buttons |= nph_nav_step(s, pad->lx, pad->ly, pad->buttons);
}
#endif
