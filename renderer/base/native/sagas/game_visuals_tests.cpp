// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#include "game_visuals.hpp"
#include <nimbus/gxcore/gxcore.hpp>
#include <nimbus/gxcore/stylize.hpp>
#include <cassert>
#include <cstdio>

int main(){
  using namespace nimbus::gxcore;
  set_stylize(1,1);
  // Run once with menu defaults and once with NIMBUS_CEL=9/NIMBUS_AFX=1:
  // the game capability wins over both sources while AFX remains independent.
  for(auto id:{"GD7E70","GD7P70","GD7J70","GZ3E70","GZ3P70","GZ3J70"}){
    assert(nimbus::sagas::game_has_native_cel(id));
    set_added_cel_allowed(!nimbus::sagas::game_has_native_cel(id));
    assert(stylize_cel_mode()==0);
    assert(stylize_afx_mode()!=0);
  }
  for(auto id:{"GZEE70","GZEP70"}){
    assert(!nimbus::sagas::game_has_native_cel(id));
    set_added_cel_allowed(true);
    assert(stylize_cel_mode()!=0);
    set_stylize_suppressed(true);
    assert(stylize_cel_mode()==0 && stylize_afx_mode()==0);
    set_stylize_suppressed(false);
    assert(stylize_cel_mode()!=0 && stylize_afx_mode()!=0);
  }
  assert(!nimbus::sagas::game_has_native_cel(""));
  assert(!nimbus::sagas::game_has_native_cel("GD7"));
  assert(nimbus::sagas::game_has_host_cel("AZJE70"));
  assert(nimbus::sagas::game_has_host_cel("BDBE70"));
  assert(!nimbus::sagas::game_has_host_cel("GZEE70"));
  assert(!nimbus::sagas::game_has_host_cel("GD7E70"));
  assert(!nimbus::sagas::game_has_host_cel("AZJE"));
  // Sixth game (PSP): a table row exists, cel is OFF by default; the shipped GBA defaults are unchanged.
  static_assert(!nimbus::sagas::game_has_host_cel("ULUS10537"));   // 2.0: Tag Team is a PSP game, never the GBA flag
  static_assert(!nimbus::sagas::game_host_cel_default_on("ULUS10537"));
  static_assert(nimbus::sagas::game_host_cel_default_on("AZJE70") && nimbus::sagas::game_host_cel_default_on("BDBE70"));
  static_assert(!nimbus::sagas::game_host_cel_default_on("GZEE70") && !nimbus::sagas::game_has_host_cel("ULUS1053") && !nimbus::sagas::game_has_host_cel("ULES10537") && !nimbus::sagas::game_has_native_cel("ULUS10537"));
  // The cel_level setting defaults to 3,
  // legacy boolean "cel" migrates without changing the bands (1 -> 12, >=2 -> 8).
  using nimbus::sagas::resolve_cel_level;
  static_assert(resolve_cel_level(false,0,false,0)==3);
  static_assert(resolve_cel_level(false,0,true,0)==0);
  static_assert(resolve_cel_level(false,0,true,1)==3);
  static_assert(resolve_cel_level(false,0,true,2)==7);
  static_assert(resolve_cel_level(false,0,true,11)==7);
  static_assert(resolve_cel_level(false,0,true,-1)==0);
  static_assert(resolve_cel_level(true,0,true,1)==0);
  static_assert(resolve_cel_level(true,5,true,0)==5);
  static_assert(resolve_cel_level(true,-2,false,0)==0);
  static_assert(resolve_cel_level(true,99,false,0)==11);
  static_assert(nimbus::sagas::cel_bands(0)==0.f);
  static_assert(nimbus::sagas::cel_bands(3)==12.f);  // legacy cel=1 picture
  static_assert(nimbus::sagas::cel_bands(7)==8.f);   // legacy cel>=2 picture
  static_assert(nimbus::sagas::cel_bands(11)==4.f);
  static_assert(nimbus::sagas::cel_bands(99)==4.f);
  std::puts("Game cel policy, environment override, Classic and AFX independence: PASS");
}
