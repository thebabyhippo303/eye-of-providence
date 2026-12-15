// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// Unit test for psp_scale_menu.h. Build: g++ -std=c++20 -I. psp_scale_menu_tests.cpp -o t && ./t
#include <cstdio>
#include "psp_scale_menu.h"
using nimbus::sagas::psp_default_scale;
using nimbus::sagas::psp_scale_items;
static int fails = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)
int main() {
  auto d = psp_scale_items(false, 3); CHECK(d.size() == 8 && d.front().first == 1 && d.back().first == 8 && d.back().second.find("MAY SLOW") == std::string::npos);
  auto h = psp_scale_items(true, 3); CHECK(h.size() == 5 && h.back().first == 5);
  auto h8 = psp_scale_items(true, 8); CHECK(h8.size() == 6 && h8.back().first == 8 && h8.back().second.find("MAY SLOW THE GAME") != std::string::npos);
  auto h5 = psp_scale_items(true, 5); CHECK(h5.size() == 5);
  CHECK(psp_default_scale("Mali-G57") == 2 && psp_default_scale("ARM Mali-G610 MC4") == 2);
  CHECK(psp_default_scale("Adreno (TM) 650") == 3 && psp_default_scale("NVIDIA GeForce RTX 5070") == 3 && psp_default_scale("") == 3);
  std::printf("%s (%d failures)\n", fails ? "FAILED" : "ok", fails); return fails ? 1 : 0;
}
