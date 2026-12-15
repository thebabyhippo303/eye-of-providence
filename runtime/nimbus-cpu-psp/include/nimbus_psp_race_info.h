/* Copyright (c) 2026 The Nimbus Project.
 * SPDX-License-Identifier: GPL-3.0-only */
/* nimbus_psp_race_info.h (TOUCH's 2026-11-10 proposal, adopted by CAM with two additions marked CAM; the host fills it, the renderer reads it). Versioned, read-only game values of a
 * racing game, handed to the renderer with every sealed GE frame through the optional export
 *     void nimbus_psp_graphics_race_info(void* gx, unsigned long long frame_seq, const NimbusPspRaceInfo* info);
 * The renderer copies min(info->size, sizeof(NimbusPspRaceInfo)) bytes and uses a field only when its bit in `valid` is set (so a host that
 * proves fewer values, or an older struct, is safe: unproven values fall back to the game's own HUD art for that element).
 * Plain C, fixed-size members, no pointers: the same bytes on x86-64, arm64 and Windows. Never written back, never in a state or digest. */
#ifndef NIMBUS_PSP_RACE_INFO_H
#define NIMBUS_PSP_RACE_INFO_H
#include <stdint.h>
#define NIMBUS_PSP_RACE_INFO_VERSION 1u
enum {   /* bits of NimbusPspRaceInfo.valid: 1 = proven for this game and read this frame */
  NPRI_KMH = 1u << 0, NPRI_RPM = 1u << 1, NPRI_GEAR = 1u << 2, NPRI_TRANS = 1u << 3, NPRI_NITRO = 1u << 4, NPRI_POSITION = 1u << 5,
  NPRI_LAP = 1u << 6, NPRI_LAP_MS = 1u << 7, NPRI_TOTAL_MS = 1u << 8, NPRI_RECORD_MS = 1u << 9, NPRI_CHECKPOINT = 1u << 10,
  NPRI_COUNTDOWN = 1u << 11, NPRI_STATE = 1u << 12,
  NPRI_TOP_KMH = 1u << 13   /* CAM: top_kmh is the player's own car's top speed (without it: the fastest car shown on MACHINE SELECTION) */ };
enum {   /* bits of NimbusPspRaceInfo.state (valid with NPRI_STATE) */
  NPRS_IN_RACE = 1u << 0,   /* a race is on screen: from the fly-over / countdown to TIME'S UP / FINISH (the race clock object exists); 0 in menus, results, replays */
  NPRS_DRIVING = 1u << 1,   /* the race clock runs (as today's driving value) */
  NPRS_PAUSED = 1u << 2,    /* the PAUSED menu is up */
  NPRS_FINISHED = 1u << 3,  /* TIME'S UP / FINISH / eliminated shown */
  NPRS_MT = 1u << 4,        /* the player's car is manual (valid with NPRI_TRANS) */
  NPRS_NITRO_ON = 1u << 5   /* nitrous is burning now (valid with NPRI_NITRO) */
};
typedef struct NimbusPspRaceInfo {
  uint32_t size;            /* sizeof(NimbusPspRaceInfo) as the host built it */
  uint32_t version;         /* NIMBUS_PSP_RACE_INFO_VERSION */
  uint32_t valid;           /* NPRI_* */
  uint32_t state;           /* NPRS_* */
  float kmh;                /* the speed as the HUD shows it (floor = the digits) */
  float top_kmh;            /* the player's car's top speed with NPRI_TOP_KMH, else the fastest car's (305 km/h in Ridge Racer 2): scale ceiling */
  float rpm;                /* engine revolutions per minute as the needle shows them */
  float rpm_red;            /* where the red zone starts (rpm); valid with NPRI_RPM */
  int32_t gear;             /* as shown: 1..6; 0 = none / neutral; -1 = reverse */
  int32_t nitro_full;       /* full nitrous tanks 0..3 */
  float nitro_fill;         /* the filling tank 0..1 */
  int32_t position;         /* the player's place, 1-based */
  int32_t cars;             /* cars in the race */
  int32_t lap;              /* the lap shown, 1-based */
  int32_t laps;             /* laps of the race; 0 = not limited / not shown */
  int32_t lap_ms;           /* current lap time in ms; -1 = the HUD shows blanks */
  int32_t total_ms;         /* total time in ms; -1 = blanks */
  int32_t record_ms;        /* the lap record shown in ms; -1 = blanks */
  int32_t checkpoint_s;     /* checkpoint timer seconds as shown; -1 = not shown */
  int32_t countdown;        /* 3, 2, 1 while shown, 0 while GO! is shown, -1 otherwise */
  float rpm_max;            /* CAM: the dial's maximum (rpm); valid with NPRI_RPM */
  uint32_t reserved[3];     /* zero */
} NimbusPspRaceInfo;        /* 96 bytes */
#ifdef __cplusplus
static_assert(sizeof(NimbusPspRaceInfo) == 96, "NimbusPspRaceInfo layout");
#endif
#endif
