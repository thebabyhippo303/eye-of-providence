// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#include "agb_assets.h"
#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <vector>
#include <png.h>
static void word(std::ofstream& f,uint64_t v,unsigned n){for(unsigned i=0;i<n;i++)f.put(char(v>>(i*8)));}
static void entry(std::ofstream& f,uint64_t tile,uint64_t context,unsigned image,unsigned x,unsigned flips){word(f,tile,8);word(f,context,8);word(f,image,4);word(f,x,2);word(f,0,2);word(f,flips,1);word(f,0,7);}
int main(){
 uint8_t indices[32]={0},palette[1024]={0};NimbusAgbTileKey key{0,0,0,0,indices,palette,0,0,0};assert(nimbus_agb_tile_hash(&key,0)==0xd80ac658736bb725ull);
 namespace fs=std::filesystem;auto dir=fs::temp_directory_path()/"nimbus-agb-assets-fixture";fs::create_directories(dir);std::vector<uint8_t> pixels(32*16*4);
 for(unsigned y=0;y<16;y++)for(unsigned x=0;x<32;x++){auto* p=pixels.data()+(y*32+x)*4;p[0]=(x<8||x==31)?255:0;p[1]=x>=8&&x<16?255:0;p[2]=x>=16?255:0;p[3]=255;}
 png_image png{};png.version=PNG_IMAGE_VERSION;png.width=32;png.height=16;png.format=PNG_FORMAT_RGBA;assert(png_image_write_to_file(&png,(dir/"sheet.png").string().c_str(),false,pixels.data(),0,nullptr));
 {std::ofstream f(dir/"map.bin",std::ios::binary);f.write("NAGBMAP1",8);word(f,2,4);word(f,1,4);word(f,1,4);word(f,1,4);entry(f,123,0,0,0,1);entry(f,123,456,0,8,0);std::string path="sheet.png";word(f,path.size(),4);f<<path;}
 auto* map=nimbus_agb_assets_open((dir/"map.bin").string().c_str(),dir.string().c_str(),8192);assert(map);key.tile_hash=123;NimbusAgbHdTile tile{};
 assert(nimbus_agb_assets_resolve(map,&key,&tile));assert(tile.width==16&&tile.height==16);assert(tile.rgba[0]==0&&tile.rgba[1]==255); // plain source maps horizontal flip
 assert(tile.rgba[15*4]==255&&tile.rgba[15*4+1]==0);
 const size_t retained=nimbus_agb_assets_cached_bytes(map);assert(retained>0&&retained<=8192);
 key.context_hash=456;assert(nimbus_agb_assets_resolve(map,&key,&tile));assert(tile.rgba[2]==255&&tile.rgba[0]==0); // context selects separate blue rect
 key.display_flips=1;assert(nimbus_agb_assets_resolve(map,&key,&tile));assert(tile.rgba[0]==255&&tile.rgba[2]==255);
 key.context_hash=0;key.display_flips=0;assert(nimbus_agb_assets_resolve(map,&key,&tile));assert(tile.rgba[1]==255);assert(nimbus_agb_assets_cached_bytes(map)>=retained);
 // A Classic toggle bypasses the resolver; retaining map/cache needs no mutation.
 auto bytes=nimbus_agb_assets_cached_bytes(map);assert(nimbus_agb_assets_resolve(map,&key,&tile));assert(nimbus_agb_assets_cached_bytes(map)==bytes);
 nimbus_agb_assets_close(map);
 map=nimbus_agb_assets_open((dir/"map.bin").string().c_str(),dir.string().c_str(),1024);assert(map);assert(nimbus_agb_assets_resolve(map,&key,&tile));assert(nimbus_agb_assets_cached_bytes(map)<=1024);key.context_hash=456;assert(nimbus_agb_assets_resolve(map,&key,&tile));assert(nimbus_agb_assets_cached_bytes(map)<=1024);nimbus_agb_assets_close(map);
 {std::ofstream f(dir/"bad.bin",std::ios::binary);f.write("NAGBMAP1",8);word(f,2,4);word(f,0,4);word(f,0,4);word(f,1,4);std::string path="../outside.png";word(f,path.size(),4);f<<path;}
 assert(!nimbus_agb_assets_open((dir/"bad.bin").string().c_str(),dir.string().c_str(),0));fs::remove_all(dir);
 puts("PASS native GBA immutable source map, tile hash, sheet decode, flips, neighbor context, retained cache, and path validation");
}
