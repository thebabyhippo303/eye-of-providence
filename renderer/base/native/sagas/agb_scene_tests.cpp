// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#include "agb_scene.h"
#include <cassert>
#include <cstdio>
#include <cstring>
static uint8_t oam[1024];
static void word(unsigned at, uint16_t value) { oam[at]=uint8_t(value); oam[at+1]=uint8_t(value>>8); }
static void clear() { memset(oam,0,sizeof oam); for(unsigned i=0;i<128;i++) word(i*8,0x200); }
int main() {
  NimbusAgbObject objects[128];
  clear(); assert(nimbus_agb_decode_objects(oam,1024,0x1000,objects,128)==0);
  assert(nimbus_agb_decode_objects(oam,1000,0x1000,objects,128)==SIZE_MAX);
  word(0,0x40ff); word(2,0xb1ff); word(4,0xa805);
  assert(nimbus_agb_decode_objects(oam,1024,0x1040,objects,128)==1);
  const auto a=objects[0];
  assert(a.x==-1 && a.y==-1 && a.width==32 && a.height==16 && a.flip_x && a.flip_y);
  assert(a.priority==2 && a.palette==10 && a.row_tiles==4);
  assert(nimbus_agb_object_tile(&a,3,1)==0x10000+12*32);
  assert(nimbus_agb_object_tile(&a,4,0)==UINT32_MAX);
  assert(nimbus_agb_decode_objects(oam,1024,0x1080,objects,128)==0);
  assert(nimbus_agb_decode_objects(oam,1024,0x1000,nullptr,0)==1);
  clear(); word(0,0x230a); word(2,0x4000 | 3<<9); word(4,5);
  word(3*32+6,256); word(3*32+14,128); word(3*32+22,uint16_t(-128)); word(3*32+30,256);
  assert(nimbus_agb_decode_objects(oam,1024,0x1000,objects,128)==1);
  const auto b=objects[0];
  assert(b.affine && b.width==16 && b.bounds_width==32 && b.bounds_height==32);
  assert(b.pa==256 && b.pb==128 && b.pc==-128 && b.pd==256 && !b.flip_x && !b.flip_y);
  assert(b.colors256 && b.tile_base==4 && b.row_tiles==32);
  assert(nimbus_agb_object_tile(&b,1,1)==0x10000+38*32);
  clear(); word(0,0x300 | 150); word(2,0xc000); word(6,256); word(30,256);
  assert(nimbus_agb_decode_objects(oam,1024,0x1000,objects,128)==1);
  assert(objects[0].y==-106 && objects[0].bounds_height==128);
  clear(); word(0,0x800); // Mask objects must survive extraction for the window pass.
  assert(nimbus_agb_decode_objects(oam,1024,0x1000,objects,128)==1 && objects[0].mode==2);
  word(0,0xc00); assert(nimbus_agb_decode_objects(oam,1024,0x1000,objects,128)==0);
  puts("PASS native GBA object geometry, transforms, tile addressing, visibility, and mask retention");
}
