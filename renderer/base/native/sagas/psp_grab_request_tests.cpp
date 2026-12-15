// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#include "psp_grab_request.hpp"
#include <cassert>
#include <cstdio>
#include <limits>
using nimbus::sagas::PspGrabRequest;
using Action = PspGrabRequest::Action;
int main() {
  unsigned checks=0,reads=0;
  auto check=[&](bool value){++checks;assert(value);};
  PspGrabRequest g;
  check(g.select(0)==Action::None);
  check(g.arm_field(6500));
  check(!g.arm_field(6499)); // pending request cannot be replaced
  check(g.expected_field==6500);
  for(uint64_t f=6400;f<6500;++f){check(g.select(f)==Action::Wait);check(g.state==1);}
  if(g.select(6500)==Action::Read){++reads;g.state=2;}
  check(reads==1&&g.state==2);
  check(g.select(6501)==Action::None);
  check(g.arm_field(6502)); // completed result may be replaced
  check(g.select(6503)==Action::Missed&&g.state==3);
  check(g.select(6504)==Action::None); // never read a later substitute
  check(g.arm_field(0)); // explicit flag keeps zero valid, including rearm after fail
  check(g.select(0)==Action::Read);
  g.state=2;
  constexpr auto max=std::numeric_limits<uint64_t>::max();
  check(g.arm_field(max));
  check(g.select(max-1)==Action::Wait);
  check(g.select(max)==Action::Read);
  g.state=2;
  check(g.arm_field(0));
  check(g.select(1)==Action::Missed);
  check(g.arm_field(123));
  g.arm_next(); // old API intentionally retains next-frame compatibility
  check(!g.field_bound&&g.state==1);
  check(g.select(122)==Action::Read);
  g.state=3;g.arm_next();
  check(g.select(0)==Action::Read);
  g.state=0;check(g.select(0)==Action::None);
  std::printf("PSP capture request contract: %u checks PASS; exact-field reads=%u\n",checks,reads);
}
