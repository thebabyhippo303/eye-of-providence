/* Copyright (c) 2026 The Nimbus Project.
 * SPDX-License-Identifier: GPL-3.0-only */
/* psp_local2_wire.h (2.2 LOCALPLAY lane, PARITY 1.3a): the link between console 2 of a ONE-WINDOW PSP LOCAL 2 PLAYERS session and the
 * window that shows it. Android runs every game inside the one app window, so console 2 (a second PSP host process, started by console 1:
 * host-n6/nimbushost_psp_local2.h) has no window of its own. It loads host-n6/nimbushost_psp_remote_gfx.c as its renderer: that library
 * sends console 2's sealed GE frames here over 127.0.0.1 TCP, and console 1's renderer (psp_local2_view.hpp) draws them with a second PSP
 * renderer and shows both consoles side by side; player 2's pad goes back the same way, one pad per emulated field.
 * Every message: Nl2vHead, then `bytes` payload bytes. Little-endian (both ends are the same device). */
#ifndef NIMBUS_PSP_LOCAL2_WIRE_H
#define NIMBUS_PSP_LOCAL2_WIRE_H
#include <stdint.h>
#define NL2V_MAGIC 0x5632324Eu        /* "N22V" */
enum {
  NL2V_HELLO = 1,    /* console 2 -> view: Nl2vHello */
  NL2V_FRAME = 2,    /* console 2 -> view: one sealed GE frame (NimbusGeFrameHeader + records, total_bytes) */
  NL2V_PADREQ = 3,   /* console 2 -> view: the pad for the next emulated field (nimbus_psp_graphics_pad_field); answered by NL2V_PAD */
  NL2V_RACE = 4,     /* console 2 -> view: Nl2vRace (nimbus_psp_graphics_race: the look's speed values, Ridge Racer 2) */
  NL2V_PAD = 0x81,   /* view -> console 2: 8 bytes, NimbusPspPad (= s::psp::Pad) */
  NL2V_ACK = 0x82,   /* view -> console 2: uint64_t frames of console 2 rendered so far (its back-pressure wait) */
  NL2V_STATE = 0x83  /* view -> console 2: Nl2vState (the menu's speed / pause and the look fields of SagasControls) */
};
typedef struct Nl2vHead { uint32_t type, bytes; } Nl2vHead;
typedef struct Nl2vHello { uint32_t magic; char token[20]; } Nl2vHello;
typedef struct Nl2vRace { float kmh, top_kmh; int32_t driving, flags; } Nl2vRace;
typedef struct Nl2vState { double speed; int32_t paused, look_abi, look, chase_cam; } Nl2vState;
#define NL2V_MAX_FRAME (64u << 20)   /* a GE frame larger than this is a broken link */
#endif
