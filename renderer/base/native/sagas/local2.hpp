// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// LOCAL 2 PLAYERS (2.2 LOCALPLAY lane): who this window plays for. Set by the host (or the start code) in NIMBUS_LOCAL_2P;
// unset for every other start, so nothing changes for single player or online.
//   "both" : one window, two players (GameCube, GBA, PS2): pad 1 = player 1, pad 2 = player 2; with exactly one pad connected the keyboard is
//            player 2 (live_graphics.cpp local2_keyboard), otherwise the keyboard is player 1 as always.
//   "1"/"2": one of the two windows of a two-console session (PSP, nimbushost_psp_local2.h): window 1 reads pad 1, window 2 reads pad 2;
//            the keyboard is player 1, or player 2 when only one pad is connected (psp_graphics_hooks.hpp psp_poll).
// Any of them turns background controller input on (both players' pads must reach their game whichever window has focus).
#include <cstdlib>
#include <cstring>
namespace nimbus::sagas {
// read every time, never cached: on Android every game runs inside the one app process, so the variable of one start must not outlive it
inline int local2_mode(){const char* e=std::getenv("NIMBUS_LOCAL_2P");if(!e)return 0;if(!std::strcmp(e,"1"))return 1;if(!std::strcmp(e,"2"))return 2;if(!std::strcmp(e,"both"))return 3;return 0;}
inline int local2_player(){const int m=local2_mode();return m==1||m==2?m:0;}   // the player of this window in a two-console session, else 0
inline bool local2_shared(){return local2_mode()==3;}                         // one window, two players
}
