// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "draw_api.h"
#ifdef __cplusplus
extern "C" {
#endif
// The machine captures these immutable bytes before entering the next visible
// scanline. Submit spans in increasing scanline order when registers/memory change.
// IO BG2/BG3 references are signed28.8 screen-line-zero origins. A machine
// capturing internal references must subtract PB/PD times the effective screen
// line (first_line, rounded down to its BG mosaic group when enabled).
// No CPU raster image is accepted at this boundary.
typedef struct NimbusAgbGraphicsSnapshot {
 const uint8_t *vram, *palette, *oam, *io;
 size_t vram_bytes, palette_bytes, oam_bytes, io_bytes;
 uint64_t machine_tick;
 uint16_t first_line, line_count;
} NimbusAgbGraphicsSnapshot;
enum NimbusAgbGraphicsUnsupported {
 NAGB_INVALID=1, NAGB_BITMAP=2, NAGB_AFFINE_BG=4, NAGB_WINDOW=8,
 NAGB_BLEND=16, NAGB_MOSAIC=32, NAGB_AFFINE_SINGULAR=64,
 NAGB_ARENA_FULL=128, NAGB_OBJ_WINDOW=256
};
typedef struct NimbusAgbTileKey {
 uint32_t vram_offset;
 uint16_t palette_base;
 uint8_t colors256, object;
 const uint8_t* indices; // 32 or 64 immutable bytes, valid during resolver only
 const uint8_t* palette; // full immutable 1024-byte BGR555 palette
 uint64_t tile_hash, context_hash; // original RGBA identity; five-neighbor key
 uint8_t display_flips; // BG map orientation; context images are displayed
} NimbusAgbTileKey;
// Original extractor convention: bit-replicated BGR555, transparent index0
// is RGBA0000. Independent source identity; never hashes a rendered frame.
static inline uint64_t nimbus_agb_tile_hash(const NimbusAgbTileKey* key,unsigned flips){
 uint64_t h=UINT64_C(0xcbf29ce484222325);
 if(!key||!key->indices||!key->palette||key->palette_base+(key->colors256?255u:15u)>=512u)return 0;
 for(unsigned y=0;y<8;y++)for(unsigned x=0;x<8;x++){
  unsigned i=((flips&2)?7-y:y)*8+((flips&1)?7-x:x);
  unsigned ci=key->colors256?key->indices[i]:(key->indices[i/2]>>((i&1)*4))&15;
  unsigned c=ci?(key->palette[(key->palette_base+ci)*2]|(unsigned)key->palette[(key->palette_base+ci)*2+1]<<8):0;
  unsigned rgba[4]={0,0,0,0};if(ci){for(unsigned k=0;k<3;k++){unsigned v=(c>>(k*5))&31;rgba[k]=(v<<3)|(v>>2);}rgba[3]=255;}
  for(unsigned k=0;k<4;k++)h=(h^rgba[k])*UINT64_C(0x100000001b3);
 }
 return h?h:1;
}
static inline uint64_t nimbus_agb_context_hash(const uint64_t keys[5]){
 uint64_t h=UINT64_C(0xcbf29ce484222325);for(unsigned k=0;k<5;k++)for(unsigned b=0;b<8;b++)h=(h^((keys[k]>>(b*8))&255))*UINT64_C(0x100000001b3);return h?h:1;
}
typedef struct NimbusAgbHdTile {
 const uint8_t* rgba; // row-major RGBA8, valid until resolver returns next time
 uint16_t width, height; // equal 8*scale; multiple of 4, <=1024
} NimbusAgbHdTile;
// Return 1 for an HD tile, 0 for original tile. Resolve from original indices and
// palette, never from frame hashes. HD pixels go through shared GX texture/style IR.
typedef int (*NimbusAgbTileResolver)(void*,const NimbusAgbTileKey*,NimbusAgbHdTile*);
typedef struct NimbusAgbGraphicsPlan NimbusAgbGraphicsPlan;
NimbusAgbGraphicsPlan* nimbus_agb_graphics_plan_create(void);
void nimbus_agb_graphics_plan_destroy(NimbusAgbGraphicsPlan*);
// Owns texture bytes and geometry after return; input memory may then change.
// Unsupported flags are exhaustive for this implementation; nonzero means do not
// submit. No emulation graphics backend or framebuffer fallback is used.
uint32_t nimbus_agb_graphics_prepare(NimbusAgbGraphicsPlan*,const NimbusAgbGraphicsSnapshot*,
 NimbusAgbTileResolver,void* resolver_user);
size_t nimbus_agb_graphics_quad_count(const NimbusAgbGraphicsPlan*);
size_t nimbus_agb_graphics_texture_bytes(const NimbusAgbGraphicsPlan*);
// Appends typed GX records consumed by the existing shared renderer. arena is
// caller-owned renderer-visible RAM, physical address arena_address; align to 32.
// IMPORTANT: keep this arena immutable until the renderer's PE token completion.
// This function does not publish, display-copy, present, or recycle the arena.
// Submit all frame spans before host's display-copy/token/present.
uint32_t nimbus_agb_graphics_submit(const NimbusAgbGraphicsPlan*,NimbusGxStream*,
 uint8_t* arena,size_t arena_bytes,uint32_t arena_address);
#ifdef __cplusplus
}
#endif
