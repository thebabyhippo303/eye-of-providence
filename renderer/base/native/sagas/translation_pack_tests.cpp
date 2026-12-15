// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// Real shared pack/cache/route test; author-generated PNG/SFO-free fixtures.
#include "translation_pack.hpp"
#include <cstdio>
#include <cstring>
#include <vector>
using namespace nimbus::sagas;
static int checks=0,failures=0;
#define CHECK(c) do{checks++;if(!(c)){failures++;std::fprintf(stderr,"FAIL line %d: %s\n",__LINE__,#c);}}while(0)
int main(int argc,char** argv) {
  if(argc!=3)return 2;
  const char* key="tex1_64x32_0123456789abcdef_3";
  const char* basekey="tex1_16x16_0000000000000001_3";
  std::string message;
  CHECK(!TranslationPack::open(argv[1],"ULUS10537",&message));
  auto translated=TranslationPack::open(argv[1],"NPJH50107",&message);
  auto original=PspTexPack::open(argv[2],&message);
  CHECK(translated);CHECK(original);if(!translated||!original)return 1;
  CHECK(translated->keys()==1);CHECK(!translated->candidate());CHECK(translated->source()=="ja");
  original->set_async(false);original->set_cache(true);CHECK(original->cache_prepare(2));
  PspTexPack::Result result;
  CHECK(original->resolve_ex(key,2,&result)==1);
  std::vector<uint8_t> want(result.rgba,result.rgba+result.w*result.h*4);
  const unsigned w=result.w,h=result.h;
  const auto* unionindex=translated->index_with(original.get());
  CHECK(unionindex);CHECK(unionindex!=original->index());CHECK(nge_texkey_index_count(unionindex)==2);
  CHECK(translated->index_with(original.get())==unionindex);
  for(int repeat=0;repeat<12;repeat++) {
    // Original -> English -> Original does not poison the mapped source cache.
    CHECK(TranslationPack::resolve_layer(nullptr,original.get(),key,2,&result)==1);
    CHECK(result.w==w&&result.h==h&&!std::memcmp(result.rgba,want.data(),want.size()));
    CHECK(TranslationPack::resolve_layer(translated.get(),original.get(),key,2,&result)==1);
    CHECK(result.w==w&&result.h==h&&std::memcmp(result.rgba,want.data(),want.size()));
    CHECK(TranslationPack::resolve_layer(nullptr,original.get(),key,2,&result)==1);
    CHECK(!std::memcmp(result.rgba,want.data(),want.size()));
  }
  // English works without HD, including Classic. Non-translated art stays original.
  CHECK(TranslationPack::resolve_layer(translated.get(),nullptr,key,0,&result)==1);
  CHECK(TranslationPack::resolve_layer(nullptr,original.get(),key,0,&result)==0);
  CHECK(TranslationPack::resolve_layer(translated.get(),original.get(),basekey,0,&result)==0);
  CHECK(TranslationPack::resolve_layer(translated.get(),original.get(),basekey,2,&result)==1);
  CHECK(result.w==32&&result.h==32&&result.rgba[0]==91);
  CHECK(translated->hits()>0);
  std::printf("translation_pack_contract: %d checks, %d failures\n",checks,failures);
  return failures?1:0;
}
