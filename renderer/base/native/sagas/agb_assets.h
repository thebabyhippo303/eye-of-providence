// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "agb_graphics.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct NimbusAgbAssetMap NimbusAgbAssetMap;
// Read-only map and image root. Paths in the map must be relative and contained.
// Decoder: Android AImageDecoder supports lossless WebP and PNG; desktop libpng.
// Cache budget covers retained decoded sheets and cropped tiles, in bytes.
NimbusAgbAssetMap* nimbus_agb_assets_open(const char* map_path,const char* image_root,size_t cache_budget);
void nimbus_agb_assets_close(NimbusAgbAssetMap*);
const char* nimbus_agb_assets_error(const NimbusAgbAssetMap*);
uint64_t nimbus_agb_assets_epoch(const NimbusAgbAssetMap*);
size_t nimbus_agb_assets_cached_bytes(const NimbusAgbAssetMap*);
// NimbusAgbTileResolver-compatible. Context entry wins over plain identity;
// output is unflipped original tile orientation, ready for native GPU sampling.
int nimbus_agb_assets_resolve(void*,const NimbusAgbTileKey*,NimbusAgbHdTile*);
// map_path may be a folder: one map.nagbmap / pack.bin, or tier folders 1x..8x of those (the GameCube packs' layout).
unsigned nimbus_agb_assets_tiers(const NimbusAgbAssetMap*,unsigned* scales,unsigned capacity);
unsigned nimbus_agb_assets_set_tier(NimbusAgbAssetMap*,unsigned wanted); // 0 = the largest; returns the scale in use
unsigned nimbus_agb_assets_scale(const NimbusAgbAssetMap*);
#ifdef __cplusplus
}
#endif
