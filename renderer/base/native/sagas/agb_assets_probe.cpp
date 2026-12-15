// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// Development-only real-image decoder/cache probe, including Android WebP.
#include "agb_assets.h"
#include <cstdio>
#include <cstdlib>
int main(int argc,char** argv){
 if(argc<4){std::fprintf(stderr,"usage: agb_assets_probe MAP IMAGE_ROOT TILE_HASH [CONTEXT_HASH] [DISPLAY_FLIPS] [EXPECTED_RGBA_HASH]\n");return 2;}
 auto* map=nimbus_agb_assets_open(argv[1],argv[2],128u*1024*1024);if(!map){std::fprintf(stderr,"%s\n",nimbus_agb_assets_error(map));return 3;}
 NimbusAgbTileKey key{};key.tile_hash=std::strtoull(argv[3],nullptr,16);if(argc>4)key.context_hash=std::strtoull(argv[4],nullptr,16);if(argc>5)key.display_flips=uint8_t(std::strtoul(argv[5],nullptr,0));NimbusAgbHdTile tile{};
 if(!nimbus_agb_assets_resolve(map,&key,&tile)){std::fprintf(stderr,"lookup/decode failed: %s\n",nimbus_agb_assets_error(map));nimbus_agb_assets_close(map);return 4;}
 uint64_t hash=UINT64_C(0xcbf29ce484222325);for(size_t i=0;i<size_t(tile.width)*tile.height*4;i++)hash=(hash^tile.rgba[i])*UINT64_C(0x100000001b3);
 const size_t retained=nimbus_agb_assets_cached_bytes(map);if(!nimbus_agb_assets_resolve(map,&key,&tile)||nimbus_agb_assets_cached_bytes(map)!=retained){nimbus_agb_assets_close(map);return 5;}
 std::printf("PASS mapped asset decode: %ux%u RGBA FNV=%016llx retained=%zu bytes; second lookup reused cache\n",tile.width,tile.height,(unsigned long long)hash,retained);nimbus_agb_assets_close(map);
 return argc>6&&hash!=std::strtoull(argv[6],nullptr,16)?6:0;
}
