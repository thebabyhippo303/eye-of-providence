// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// 2.0 GS B3: NPOT HD replacement mapping. A 16x8 texture whose static key is 12x8 (smaller than the register on U only) is replaced by
// a 24x16 file (tier 2) whose rows have distinct green values (row * 15). The sprite clamps U and repeats V twice. Expected: the bottom
// half of the sprite repeats the file's top rows (the game's V repeat is kept); the 1.9 mapping clamped both axes and showed the last
// row there. Also checks the U scale (the 12-texel key fills the sprite width).
//   gecore_npot_tests [--out DIR]     env: GECORE_BACKEND / GECORE_ADAPTER as gecore_gpu_tests
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include "psp_graphics.h"
#include <string>
#include <vector>
#include "gecore/ge_renderer.hpp"
#include "gecore_gpu_util.hpp"
#include "gecore_scenes.hpp"
#include "nimbus_ge_texkey.h"
#include "nimbus_ge_texdec.h"

using namespace nimbus::gecore;
static std::vector<uint8_t> g_hd(24 * 16 * 4);
static unsigned g_calls = 0;
static GeReplacement g_resident;
static bool resolve(void*, const char* key, unsigned tier, GeReplacement* out) {
  g_calls++; std::printf("  resolver asked for %s at tier %u\n", key, tier);
  if (tier != 2 || std::strncmp(key, "tex1_12x8_", 10) != 0) return false;
  *out = g_resident; return true;
}

int main(int argc, char** argv) {
  std::string out = "gecore-npot-out",dds_path,padded_path;
  for(int i=1;i<argc;i++){if(!std::strcmp(argv[i],"--out")&&i+1<argc)out=argv[++i];else if(!std::strcmp(argv[i],"--dds")&&i+1<argc)dds_path=argv[++i];else if(!std::strcmp(argv[i],"--padded-dds")&&i+1<argc)padded_path=argv[++i];}
  std::filesystem::create_directories(out);
  for (unsigned y = 0; y < 16; y++) for (unsigned x = 0; x < 24; x++) { uint8_t* p = &g_hd[(y * 24 + x) * 4]; p[0] = uint8_t(x * 10); p[1] = uint8_t(y * 15); p[2] = 200; p[3] = 255; }
  write_png(out+"/npot_hd_source.png",g_hd,24,16);
  if(dds_path.empty()){std::fprintf(stderr,"--dds offline full-mip BC7 fixture required; source written to %s/npot_hd_source.png\n",out.c_str());return 2;}
  std::ifstream input(dds_path,std::ios::binary);std::vector<uint8_t> dds((std::istreambuf_iterator<char>(input)),{});PackDdsInfo info;std::string why;
  if(!parse_pack_dds_header(dds.data(),dds.size(),dds.size(),&info,&why)){std::fprintf(stderr,"fixture DDS invalid: %s\n",why.c_str());return 2;}
  GpuCtx gpu; if (!gpu_open(gpu)) return 2;
  std::printf("GPU adapter: %s (%s)\n", gpu.adapter_name.c_str(), gpu.driver.c_str());
  uint64_t hash = 0; GeScene sc = scene_npot_hd(out, &hash);
  NgeTexKeyIndex* idx = nge_texkey_index_new(); nge_texkey_index_add(idx, 3, 0, 12, 8, hash);
  GeRenderer r(gpu.device, gpu.queue);
  GeReplacement pixels;pixels.w=info.logical_w;pixels.h=info.logical_h;pixels.physical_w=info.w;pixels.physical_h=info.h;pixels.levels=info.levels;pixels.blocks=dds.data()+148;pixels.block_bytes=info.bytes;pixels.format=info.format;pixels.alpha_max=info.alpha_max;
  if(!r.begin_pack_preload(&why)||!r.preload_pack_texture(pixels,&g_resident,&why)||!r.finish_pack_preload(&why)){std::printf("FAIL preload: %s\n",why.c_str());return 1;}
  GeRenderOptions o; o.scale = 1; o.tier = 2; o.resolver = resolve; o.key_index = idx; r.set_options(o);
  const auto uploaded_before_play=r.stats().hd_bytes_uploaded;
  for (auto& f : sc.frames) if (!r.render(reinterpret_cast<const NimbusGeFrameHeader*>(f.data()), f.size())) { std::printf("FAIL frame rejected\n"); return 1; }
  std::vector<uint8_t> px; unsigned w = 0, h = 0;
  if (!r.read_picture(gpu.instance, &px, &w, &h)) { std::printf("FAIL no picture\n"); return 1; }
  write_png(out + "/npot_hd_1x.png", px, w, h);
  struct C { const char* what; unsigned x, y; int r, g; };
  // sprite 96x64 at scale 1: u = x/96 of the 24-wide file, v repeats every 32 pixels over the 16 file rows
  const C checks[] = {{"top-left: file row 1, column 1", 4, 2, 10, 15}, {"top: file row 9", 4, 18, 10, 135},
                      {"V repeat: second copy, file row 1 (1.9 clamped: row 15, g 225)", 4, 34, 10, 15},
                      {"V repeat: second copy, file row 9 (1.9: 225)", 4, 50, 10, 135},
                      {"U scale: file column 22 at the right edge", 90, 10, 220, 75}};
  int fails = 0;
  if(r.stats().hd_bytes_uploaded!=uploaded_before_play){std::printf("FAIL pack bytes uploaded by a draw\n");fails++;}
  if(r.begin_pack_preload(&why)){std::printf("FAIL preload reopened after play\n");fails++;}
  for (const auto& c : checks) {
    const uint8_t* p = &px[(size_t(c.y) * w + c.x) * 4];
    const bool ok = std::abs(p[0] - c.r) <= 6 && std::abs(p[1] - c.g) <= 6;
    std::printf("  %s %s at (%u,%u): got r %u g %u, expected r %d g %d\n", ok ? "ok  " : "FAIL", c.what, c.x, c.y, p[0], p[1], c.r, c.g);
    fails += !ok;
  }
  if(padded_path.empty()){std::printf("FAIL --padded-dds fixture is required for logical filtering proof\n");fails++;}
  else {
    std::ifstream file(padded_path,std::ios::binary);std::vector<uint8_t> blocks((std::istreambuf_iterator<char>(file)),{});PackDdsInfo pi;
    if(!parse_pack_dds_header(blocks.data(),blocks.size(),blocks.size(),&pi,&why)){std::printf("FAIL padded DDS: %s\n",why.c_str());fails++;}
    else {
      GeReplacement input,stock;input.w=pi.logical_w;input.h=pi.logical_h;input.physical_w=pi.w;input.physical_h=pi.h;input.levels=pi.levels;input.blocks=blocks.data()+148;input.block_bytes=pi.bytes;input.format=pi.format;input.alpha_max=pi.alpha_max;
      GeRenderer padded(gpu.device,gpu.queue);uint64_t keyhash=0;auto scene=scene_padded_hd(out,&keyhash);auto* index=nge_texkey_index_new();nge_texkey_index_add(index,3,0,2,8,keyhash);
      bool valid=padded.begin_pack_preload(&why,pi.bytes)&&padded.preload_pack_texture(input,&stock,&why)&&padded.finish_pack_preload(&why);
      GeRenderOptions options;options.tier=3;options.key_index=index;options.resolver=[](void* p,const char*,unsigned,GeReplacement* out){*out=*static_cast<GeReplacement*>(p);return true;};options.resolver_user=&stock;padded.set_options(options);
      const auto before=padded.stats().hd_bytes_uploaded;for(auto& bytes:scene.frames)valid=padded.render(reinterpret_cast<const NimbusGeFrameHeader*>(bytes.data()),bytes.size())&&valid;
      std::vector<uint8_t> image;unsigned width=0,height=0;valid=padded.read_picture(gpu.instance,&image,&width,&height)&&valid;
      if(valid){write_png(out+"/padded_hd_repeat_clamp.png",image,width,height);
        struct P{const char* name;unsigned x,y;int r,g;};
        for(const P test: {P{"repeat seam before1",47,2,141,0},P{"repeat seam after1",48,2,109,0},P{"repeat seam at0",0,2,109,0},P{"V clamp after1",48,62,109,230},P{"U clamp before0",2,100,0,72},P{"U clamp after1",94,100,250,72}}){
          auto* pixel=&image[(size_t(test.y)*width+test.x)*4];const bool ok=std::abs(int(pixel[0])-test.r)<=10&&std::abs(int(pixel[1])-test.g)<=10;
          std::printf("%s padded %s (%u,%u) got%u,%u expected%d,%d\n",ok?"ok":"FAIL",test.name,test.x,test.y,pixel[0],pixel[1],test.r,test.g);if(!ok)fails++;
        }
      }else{std::printf("FAIL padded GPU setup/read: %s\n",why.c_str());fails++;}
      if(padded.stats().hd_bytes_uploaded!=before){std::printf("FAIL padded draw uploaded blocks\n");fails++;}nge_texkey_index_free(index);
    }
  }
  // Exercise the same captured GPU failure that must fail a configured pack load.
  { GeRenderer rejected(gpu.device,gpu.queue); std::string error;
    if(!rejected.begin_pack_preload(&error)){std::printf("FAIL failure fixture begin\n");fails++;}
    else { gpu.device.InjectError(wgpu::ErrorType::OutOfMemory,"synthetic pack stock allocation failure");
      if(rejected.finish_pack_preload(&error)||error.empty()){std::printf("FAIL GPU allocation error was accepted\n");fails++;}
    }
  }
  // Real standalone C API registry selection: wanted3 -> actual2, wanted8 ->
  // actual4, wanted1 -> smallest2. Different keys distinguish a wrong tier.
  char legacy[80]={};for(const auto& frame:sc.frames){auto* f=reinterpret_cast<const NimbusGeFrameHeader*>(frame.data());
    for(auto* rec=nimbus_ge_first(f);rec;rec=nimbus_ge_next(f,rec))if(rec->kind==NGE_TEXTURE){auto* tx=static_cast<const NimbusGeTexture*>(nimbus_ge_payload(rec));auto* base=reinterpret_cast<const uint8_t*>(f);nge_tex_make_key(legacy,tx,base+tx->level_blob_off[0],tx->level_blob_bytes[0],tx->clut_blob_bytes?base+tx->clut_blob_off:nullptr,tx->clut_blob_bytes);break;}}
  if(!legacy[0]){std::printf("FAIL API fixture key absent\n");fails++;}
  else for(bool matching_low:{true,false}){
    auto* api=nimbus_psp_gfx_create(gpu.device.Get(),gpu.queue.Get());
    const char* other="tex1_16x8_0000000000000000_3";
    bool ok=api&&nimbus_psp_gfx_preload_begin(api)&&nimbus_psp_gfx_preload_dds(api,matching_low?legacy:other,2,dds.data(),dds.size())&&nimbus_psp_gfx_preload_dds(api,matching_low?other:legacy,4,dds.data(),dds.size())&&nimbus_psp_gfx_preload_end(api);
    for(unsigned wanted:{3u,8u,1u}){
      NimbusPspGfxConfig cfg{1,wanted,0,0};NimbusPspGfxStats before{},after{};nimbus_psp_gfx_configure(api,&cfg);nimbus_psp_gfx_stats(api,&before);
      for(auto& bytes:sc.frames){NimbusGeFrameRef ref{reinterpret_cast<const NimbusGeFrameHeader*>(bytes.data()),[](void*,const NimbusGeFrameHeader*){},nullptr};ok=bool(nimbus_psp_gfx_frame(api,&ref))&&ok;}
      nimbus_psp_gfx_stats(api,&after);const bool expected=(wanted==8)?!matching_low:matching_low;
      const bool chosen=bool(after.replacements>before.replacements);
      std::printf("%s C API wanted%u stock2+4 matchinglow%d replaced%d expected%d\n",chosen==expected?"ok":"FAIL",wanted,int(matching_low),int(chosen),int(expected));if(chosen!=expected)ok=false;
    }
    if(!ok){std::printf("FAIL C API stock registry\n");fails++;}nimbus_psp_gfx_destroy(api);
  }
  {GeRenderer capacity(gpu.device,gpu.queue);if(capacity.begin_pack_preload(&why,UINT64_MAX)){std::printf("FAIL impossible physical capacity was accepted\n");fails++;}else std::printf("ok impossible physical capacity rejected: %s\n",why.c_str());}
  {GeRenderer raw(gpu.device,gpu.queue);GeReplacement rgba;rgba.rgba=g_hd.data();rgba.w=24;rgba.h=16;GeReplacement ignored;
    if(!raw.begin_pack_preload(&why)||raw.preload_pack_texture(rgba,&ignored,&why)){std::printf("FAIL runtime RGBA input was accepted\n");fails++;}raw.finish_pack_preload(&why);}
  {GeRenderer original(gpu.device,gpu.queue);GeRenderOptions options;options.tier=4;original.set_options(options);bool ok=true;
    for(auto& frame:sc.frames)ok=original.render(reinterpret_cast<const NimbusGeFrameHeader*>(frame.data()),frame.size())&&ok;
    ok=ok&&original.stats().hd_bytes_uploaded==0&&original.stats().replacements==0;
    std::printf("%s unlinked original path: zero HD uploads/replacements\n",ok?"ok":"FAIL");if(!ok)fails++;
  }
  if(gpu.errors){std::printf("FAIL %u uncaptured GPU errors\n",gpu.errors);fails++;}
  nge_texkey_index_free(idx);
  std::printf("gecore_npot_tests: %d failures (5 NPOT pixels, 6 padded clamp/repeat pixels, C API tiers, upload/failure/capacity/unlinked contracts; resolver calls %u)\n",fails,g_calls);
  return fails ? 1 : 0;
}
