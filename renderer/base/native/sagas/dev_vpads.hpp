// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// dev_vpads.hpp (2.2 LOCALPLAY lane, DEV / TEST ONLY): virtual gamepads for headless two-player proofs on machines where uinput is not allowed
// (the mini PC play-test rules forbid sudo). NIMBUS_DEV_VPADS=FILE attaches two SDL virtual GAMEPADS ("Nimbus test pad 1/2") at input start
// and a thread follows FILE (it is read from the start and then tailed, so every process that opens it applies the same commands to its own
// pads, e.g. both consoles of a PSP LOCAL 2 PLAYERS session):
//   "<pad 1|2> <A|B|X|Y|LB|RB|BACK|START|GUIDE|LS|RS|UP|DOWN|LEFT|RIGHT> <0|1>"   button state
//   "<pad 1|2> <LX|LY|RX|RY|LT|RT> <value>"                                          axis (-32768..32767; triggers 0..32767)
//   "tap <pad> <button> [ms]"                                                       press, hold ms (default 120), release
// The pads go through SDL's gamepad layer exactly as real controllers do (aurora's PAD layer, the PSP pad poll, the Controls page), which is
// what the proofs need; evdev itself is not exercised. In a final release renderer NIMBUS_DEVENV is NULL: nothing here runs, the name is gone.
#include "../../include/nimbus/dev_env.hpp"
#include <SDL3/SDL_joystick.h>
#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_timer.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
namespace nimbus::sagas {
inline void dev_vpads_start() {
#if !(defined(NIMBUS_FINAL_RELEASE) && NIMBUS_FINAL_RELEASE)   /* belt and braces: no body at all in a final renderer */
  const char* file = NIMBUS_DEVENV("NIMBUS_DEV_VPADS");
  if (!file || !*file) return;
  static std::atomic<bool> started{false};
  if (started.exchange(true)) return;
  static SDL_Joystick* pads[2] = {nullptr, nullptr};
  for (int i = 0; i < 2; i++) {
    SDL_VirtualJoystickDesc d; SDL_INIT_INTERFACE(&d);
    d.type = SDL_JOYSTICK_TYPE_GAMEPAD; d.naxes = SDL_GAMEPAD_AXIS_COUNT; d.nbuttons = SDL_GAMEPAD_BUTTON_COUNT; d.vendor_id = 0x4E42; d.product_id = std::uint16_t(0x5001 + i);
    d.name = i ? "Nimbus test pad 2" : "Nimbus test pad 1";
    const SDL_JoystickID id = SDL_AttachVirtualJoystick(&d);
    if (!id) { std::fprintf(stderr, "[dev-vpads] cannot attach virtual pad %d: %s\n", i + 1, SDL_GetError()); return; }
    pads[i] = SDL_OpenJoystick(id); SDL_Delay(50);
  }
  std::fprintf(stderr, "[dev-vpads] two virtual gamepads attached, commands from %s\n", file);
  std::thread([path = std::string(file)] {
    static const struct { const char* n; int b; } kb[] = { {"A", SDL_GAMEPAD_BUTTON_SOUTH}, {"B", SDL_GAMEPAD_BUTTON_EAST}, {"X", SDL_GAMEPAD_BUTTON_WEST}, {"Y", SDL_GAMEPAD_BUTTON_NORTH},
      {"LB", SDL_GAMEPAD_BUTTON_LEFT_SHOULDER}, {"RB", SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER}, {"BACK", SDL_GAMEPAD_BUTTON_BACK}, {"START", SDL_GAMEPAD_BUTTON_START},
      {"GUIDE", SDL_GAMEPAD_BUTTON_GUIDE}, {"LS", SDL_GAMEPAD_BUTTON_LEFT_STICK}, {"RS", SDL_GAMEPAD_BUTTON_RIGHT_STICK}, {"UP", SDL_GAMEPAD_BUTTON_DPAD_UP},
      {"DOWN", SDL_GAMEPAD_BUTTON_DPAD_DOWN}, {"LEFT", SDL_GAMEPAD_BUTTON_DPAD_LEFT}, {"RIGHT", SDL_GAMEPAD_BUTTON_DPAD_RIGHT} };
    static const struct { const char* n; int a; } ka[] = { {"LX", SDL_GAMEPAD_AXIS_LEFTX}, {"LY", SDL_GAMEPAD_AXIS_LEFTY}, {"RX", SDL_GAMEPAD_AXIS_RIGHTX},
      {"RY", SDL_GAMEPAD_AXIS_RIGHTY}, {"LT", SDL_GAMEPAD_AXIS_LEFT_TRIGGER}, {"RT", SDL_GAMEPAD_AXIS_RIGHT_TRIGGER} };
    auto apply = [&](int pad, const char* name, int v) -> bool {
      if (pad < 1 || pad > 2 || !pads[pad - 1]) return false; SDL_Joystick* j = pads[pad - 1];
      for (const auto& k : kb) if (!std::strcmp(name, k.n)) { SDL_SetJoystickVirtualButton(j, k.b, v != 0); return true; }
      for (const auto& k : ka) if (!std::strcmp(name, k.n)) { SDL_SetJoystickVirtualAxis(j, k.a, std::int16_t(v < -32768 ? -32768 : v > 32767 ? 32767 : v)); return true; }
      return false; };
    FILE* f = nullptr; char line[256];
    for (;;) {
      if (!f) { f = std::fopen(path.c_str(), "r"); if (!f) { std::this_thread::sleep_for(std::chrono::milliseconds(100)); continue; } std::fseek(f, 0, SEEK_END); }   /* commands written before this game started belong to an earlier one */
      if (!std::fgets(line, sizeof line, f)) { std::clearerr(f); std::this_thread::sleep_for(std::chrono::milliseconds(10)); continue; }
      char a[32] = "", b[32] = "", c[32] = "", d[32] = ""; const int k = std::sscanf(line, "%31s %31s %31s %31s", a, b, c, d);
      if (k >= 3 && !std::strcmp(a, "tap")) { const int pad = std::atoi(b), ms = k >= 4 ? std::atoi(d) : 120;
        if (apply(pad, c, 1)) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); apply(pad, c, 0); std::fprintf(stderr, "[dev-vpads] pad %d %s tap %d ms\n", pad, c, ms); } continue; }
      if (k >= 3 && apply(std::atoi(a), b, std::atoi(c))) std::fprintf(stderr, "[dev-vpads] pad %s %s %s\n", a, b, c);
    }
  }).detach();
#endif
}
}
