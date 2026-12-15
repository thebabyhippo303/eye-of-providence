// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// Strict offline-block inventory: all tiers/full mips, no post-load file reads,
// no runtime PNG decode/mip generation, malformed input and upload atomicity.
#include "psp_texpack.h"
#include "../../graphics/gecore/include/gecore/ge_pack_keys.hpp"
#include <set>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
using namespace nimbus::sagas;using namespace nimbus::gecore;namespace fs=std::filesystem;
static unsigned checks=0,failures=0;
#define CHECK(x) do{++checks;if(!(x)){++failures;std::fprintf(stderr,"FAIL %d: %s\n",__LINE__,#x);}}while(0)
static void put(std::vector<uint8_t>& b,unsigned p,unsigned n){for(unsigned i=0;i<4;i++)b[p+i]=uint8_t(n>>(8*i));}
static std::vector<uint8_t> dds(unsigned w,unsigned h,unsigned amax=0,GePackFormat format=GePackFormat::BC7) {
  const unsigned unit=pack_block_width(format),pw=(w+unit-1)/unit*unit,ph=(h+unit-1)/unit*unit,levels=pack_full_levels(pw,ph);std::vector<uint8_t> b(148+pack_chain_bytes(pw,ph,levels,format));
  for(auto [p,v]:{std::pair{0u,0x20534444u},{4u,124u},{8u,format==GePackFormat::RGBA8Original?0x2100fu:0xa1007u},{20u,pw*4},{12u,ph},{16u,pw},{28u,levels},{32u,amax},{36u,0x5053504eu},{40u,format==GePackFormat::RGBA8Original?3u:2u},{56u,format==GePackFormat::RGBA8Original?1u:0u},{44u,w},{48u,h},{52u,amax},{76u,32u},{80u,4u},{84u,0x30315844u},{108u,0x401008u},{128u,unsigned(format)},{132u,3u},{140u,1u}})put(b,p,v);
  if(format==GePackFormat::BC7)for(size_t p=148;p<b.size();p+=16)b[p]=0x40; // valid BC7 mode 6 black blocks
  return b;
}
static void write(const fs::path& file,const std::vector<uint8_t>& b){fs::create_directories(file.parent_path());std::ofstream f(file,std::ios::binary);f.write(reinterpret_cast<const char*>(b.data()),b.size());}
static const char* exact="tex1_8x8_0123456789abcdef_fedcba9876543210_5s";
static const char* plain="tex1_8x8_0123456789abcdef_5s";
static const char* alias="tex1_8x8_0123456789abcdef_1111111111111111_5s";
static const char* padded="tex1_11x5_1234567890abcdef_3";
static void fixture(const fs::path& root){
  fs::create_directories(root);std::ofstream(root/"manifest.json")<<"{\"keys_version\":2}";
  for(unsigned tier:{2u,4u})for(const char* key:{exact,plain,padded}){unsigned w=0,h=0;std::sscanf(key,"tex1_%ux%u_",&w,&h);write(root/(std::to_string(tier)+"x")/(std::string(key)+".dds"),dds(w*tier,h*tier));}
}
struct FakeUpload{unsigned calls=0;bool fail=false;std::vector<unsigned> tiers;};
static bool upload(void* user,const char* key,unsigned tier,const PspTexPack::Result& i,uint64_t* id,std::string* why){
  auto& u=*static_cast<FakeUpload*>(user);u.calls++;u.tiers.push_back(tier);if(u.fail){if(why)*why="synthetic GPU allocation failure";return false;}
  unsigned w=0,h=0;std::sscanf(key,"tex1_%ux%u_",&w,&h);CHECK(i.w==w*tier&&i.h==h*tier);CHECK(i.blocks&&i.rgba==nullptr&&i.resident_id==0);
  const unsigned unit=pack_block_width(i.format);CHECK(i.physical_w==(i.w+unit-1)/unit*unit&&i.physical_h==(i.h+unit-1)/unit*unit);CHECK(i.levels==pack_full_levels(i.physical_w,i.physical_h));
  CHECK((i.format==GePackFormat::BC7||i.format==GePackFormat::RGBA8Original)&&i.alpha_max==0&&i.source_alpha_max==0&&i.block_bytes==pack_chain_bytes(i.physical_w,i.physical_h,i.levels,i.format));
  if(i.format==GePackFormat::BC7)for(size_t p=0;p<i.block_bytes;p+=16)CHECK(i.blocks[p]==0x40);
  else for(size_t p=0;p<i.block_bytes;p++)CHECK(i.blocks[p]==0);
  *id=u.calls;return true;
}
int main(){
  const std::set<unsigned> tiers{2,4};CHECK(ge_pack_pick_tier(tiers,3)==2);CHECK(ge_pack_pick_tier(tiers,1)==2);CHECK(ge_pack_pick_tier(tiers,8)==4);CHECK(ge_pack_strip_clut(alias)==plain);
  std::string why;PackDdsInfo parsed;const auto valid=dds(22,10);CHECK(parse_pack_dds_header(valid.data(),valid.size(),valid.size(),&parsed,&why));CHECK(parsed.logical_w==22&&parsed.w==24&&parsed.logical_h==10&&parsed.h==12);
  {auto bound=valid;put(bound,32,128);put(bound,52,129);CHECK(parse_pack_dds_header(bound.data(),bound.size(),bound.size(),&parsed,&why));CHECK(parsed.source_alpha_max==128&&parsed.alpha_max==129);}
  for(const auto [p,v]:{std::pair{0u,0u},{4u,123u},{8u,0u},{28u,1u},{32u,256u},{36u,0u},{40u,1u},{52u,256u},{44u,0u},{48u,13u},{76u,0u},{84u,0u},{128u,28u},{132u,4u},{136u,1u},{140u,2u}}){auto bad=valid;put(bad,p,v);CHECK(!parse_pack_dds_header(bad.data(),bad.size(),bad.size(),&parsed,&why));}
  const auto original=dds(6,10,0,GePackFormat::RGBA8Original);
  CHECK(parse_pack_dds_header(original.data(),original.size(),original.size(),&parsed,&why));
  CHECK(parsed.w==6&&parsed.h==10&&parsed.levels==4&&parsed.bytes==(60+15+2+1)*4&&parsed.format==GePackFormat::RGBA8Original);
  for(auto [off,value]:{std::pair{40u,2u},{56u,0u},{56u,2u},{16u,8u},{28u,1u}}){auto bad=original;put(bad,off,value);CHECK(!parse_pack_dds_header(bad.data(),bad.size(),bad.size(),&parsed,&why));}
  {auto bad=valid;put(bad,56,1);CHECK(!parse_pack_dds_header(bad.data(),bad.size(),bad.size(),&parsed,&why));}
  CHECK(!parse_pack_dds_header(valid.data(),147,valid.size(),&parsed,&why));CHECK(!parse_pack_dds_header(valid.data(),valid.size(),valid.size()-1,&parsed,&why));CHECK(!parse_pack_dds_header(valid.data(),valid.size(),valid.size()+1,&parsed,&why));
  const auto root=fs::temp_directory_path()/("nimbus-psp-block-preload-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));CHECK(!fs::exists(root));fixture(root);
  auto pack=PspTexPack::open(root.string(),&why,false,true);CHECK(bool(pack));if(!pack)return 1;
  uint64_t bytes=0;CHECK(pack->preload_bytes(&bytes,&why));uint64_t expected=0;for(unsigned t:{2u,4u})for(const char* k:{exact,plain,padded}){unsigned w,h;std::sscanf(k,"tex1_%ux%u_",&w,&h);expected+=dds(w*t,h*t).size()-148;}CHECK(bytes==expected);
  pack->set_async(true);pack->set_cache(true);PspTexPack::Result i;CHECK(pack->resolve_preloaded(exact,2,&i)==0);
  FakeUpload gpu;CHECK(pack->preload_all(upload,&gpu,&why));CHECK(pack->preloaded()&&gpu.calls==6);CHECK((gpu.tiers==std::vector<unsigned>{2,2,2,4,4,4}));CHECK(!pack->async());
  CHECK(pack->stats().preloaded_images==6&&pack->stats().preload_bytes==expected);CHECK(pack->stats().bytes_decoded==0&&pack->stats().mip_ms==0&&pack->stats().decode_ms==0&&pack->stats().cache_unpack_ms==0);
  const auto load_reads=pack->stats().load_read_calls,load_bytes=pack->stats().load_read_bytes;CHECK(load_reads==12&&load_bytes==expected+12*148);
  for(unsigned t:{2u,4u})for(const char* k:{exact,plain,padded})fs::remove(root/(std::to_string(t)+"x")/(std::string(k)+".dds"));
  for(unsigned n=0;n<64;n++){
    CHECK(pack->resolve_preloaded(exact,3,&i)==1&&i.w==16&&i.levels==5&&!i.rgba&&!i.blocks&&i.resident_id);
    CHECK(pack->resolve_preloaded(exact,8,&i)==1&&i.w==32&&i.levels==6&&!i.blocks);
    CHECK(pack->resolve_preloaded(alias,4,&i)==1&&!i.blocks);CHECK(pack->resolve_preloaded(padded,2,&i)==1&&i.w==22&&i.physical_w==24&&i.h==10&&i.physical_h==12);
  }
  CHECK(pack->stats().pending_returns==0&&pack->stats().async_jobs==0&&pack->stats().cache_unpack_ms==0);CHECK(pack->preload_all(upload,&gpu,&why)&&gpu.calls==6);
  CHECK(pack->stats().load_read_calls==load_reads&&pack->stats().load_read_bytes==load_bytes);
  fixture(root);
  write(root/"2x"/"tex1_3x5_0123456789abcdef_3.dds",original);
  {auto p=PspTexPack::open(root.string(),&why,false,true);FakeUpload mixed;CHECK(p&&p->preload_all(upload,&mixed,&why));CHECK(mixed.calls==7);CHECK(p->stats().original_images==1&&p->stats().original_bytes==original.size()-148&&p->stats().compressed_images==6);fs::remove(root/"2x"/"tex1_3x5_0123456789abcdef_3.dds");CHECK(p->resolve_preloaded("tex1_3x5_0123456789abcdef_3",2,&i)==1&&i.format==GePackFormat::RGBA8Original&&!i.blocks&&!i.rgba&&i.w==6&&i.h==10);}
  {auto p=PspTexPack::open(root.string(),&why,false,true);FakeUpload failed;failed.fail=true;CHECK(!p->preload_all(upload,&failed,&why));CHECK(!p->preloaded());CHECK(why.find("synthetic GPU allocation failure")!=std::string::npos);CHECK(p->resolve_preloaded(exact,2,&i)==0);}
  // One malformed unrequested tier image rejects the WHOLE inventory before any upload.
  auto bad=dds(32,32);put(bad,28,1);write(root/"4x"/(std::string(exact)+".dds"),bad);
  {auto p=PspTexPack::open(root.string(),&why,false,true);FakeUpload failed;CHECK(!p->preload_all(upload,&failed,&why));CHECK(!p->preloaded()&&failed.calls==0);}
  fixture(root);write(root/"2x"/"tex1_8x8_0000000000000000_3.png",{1,2,3});CHECK(!PspTexPack::open(root.string(),&why,false,true));
  fs::remove(root/"2x"/"tex1_8x8_0000000000000000_3.png");auto astc=dds(16,16);put(astc,128,134);write(root/"2x"/(std::string(exact)+".dds"),astc);
  {auto p=PspTexPack::open(root.string(),&why,false,true);CHECK(p&&!p->preload_bytes(&bytes,&why));}
  fs::remove_all(root);std::printf("psp_pack_preload_tests: %u checks, %u failures\n",checks,failures);return failures?1:0;
}
