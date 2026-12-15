// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Independent visual translation component, using the shipped PSP key/PNG/cache
// implementation. It never owns guest memory, time, input, savedata or netplay.
#include "psp_texpack.h"
#include "../../include/nimbus/pipeline_events.hpp"   // gate_open
#include "gecore/ge_text_runs.hpp"
#include <sstream>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <cstdlib>

namespace nimbus::sagas {
class TranslationPack {
 public:
  static std::unique_ptr<TranslationPack> open(const std::string& path, const std::string& game, std::string* message,bool gpu_blocks=false) {
    auto refuse=[&](const std::string& why)->std::unique_ptr<TranslationPack>{if(message)*message=why;return nullptr;};
    std::ifstream in(std::filesystem::u8path(path)/"TRANSLATION.tsv",std::ios::binary);
    if(!in)return refuse("Translation descriptor is missing");
    std::string line; if(!std::getline(in,line)||line!="NIMBUS_TRANSLATION_PACK\t1")return refuse("Translation descriptor version is unsupported");
    std::map<std::string,std::string> fields; unsigned bytes=0;
    while(std::getline(in,line)) {
      bytes+=unsigned(line.size()); if(bytes>4096)return refuse("Translation descriptor is too large");
      auto tab=line.find('\t'); if(tab==std::string::npos||!fields.emplace(line.substr(0,tab),line.substr(tab+1)).second)
        return refuse("Translation descriptor is malformed");
    }
    if(fields["game"]!=game)return refuse("Translation is for a different game");
    if(fields["target"]!="en"||fields["source"].empty())return refuse("Translation language is unsupported");
    if(fields["candidate"]!="0"&&fields["candidate"]!="1")return refuse("Translation review status is missing");
    const auto hash=fields["catalog_sha256"];
    if(hash.size()!=64||hash.find_first_not_of("0123456789abcdef")!=std::string::npos)return refuse("Translation catalog identity is invalid");
    char* end=nullptr; unsigned long count=std::strtoul(fields["entries"].c_str(),&end,10);
    if(!end||*end||count==0||count>100000)return refuse("Translation entry count is invalid");
    auto result=std::unique_ptr<TranslationPack>(new TranslationPack);
    result->pack_=PspTexPack::open(path,message,false,gpu_blocks); if(!result->pack_)return nullptr;
    if(result->pack_->key_count()!=count)return refuse("Translation asset count does not match its descriptor");
    result->source_=fields["source"]; result->candidate_=fields["candidate"]=="1";
    // Decode the small translated art component once before play. English may
    // be selected during a fight: no first-use PNG decode or mip generation.
    result->pack_->set_async(false); result->pack_->set_mips(true); result->pack_->set_cache(!gpu_blocks);
    if(!gpu_blocks&&!result->pack_->cache_prepare(result->pack_->tiers().back()))return refuse("Translation cache could not be prepared");
    if(!result->load_runs(path,fields["text_runs"],message,gpu_blocks))return nullptr;
    if(message)*message="English translation loaded";
    return result;
  }
  int resolve(const char* key,PspTexPack::Result* result) { return pack_->resolve_ex(key,pack_->tiers().back(),result); }
  bool preload_all(PspTexPack::PreloadUpload upload, void* user, std::string* message) { return pack_->preload_all(upload,user,message); }
  bool preload_bytes(uint64_t* bytes,std::string* message){return pack_->preload_bytes(bytes,message);}
  int resolve_preloaded(const char* key,PspTexPack::Result* result) { return pack_->resolve_preloaded(key,pack_->tiers().back(),result); }
  static int resolve_preloaded_layer(TranslationPack* translated,PspTexPack* original,const char* key,unsigned base_tier,PspTexPack::Result* out) {
    if(translated && translated->resolve_preloaded(key,out)==1)return 1;
    if(base_tier && original)return original->resolve_preloaded(key,base_tier,out);
    return 0;
  }
  // Shared route used by the live adapter and the standalone contract. A
  // missing English entry falls back to exactly the requested HD/original path.
  static int resolve_layer(TranslationPack* translated,PspTexPack* original,const char* key,unsigned base_tier,PspTexPack::Result* out) {
    if(translated) { const int hit=translated->resolve(key,out); if(hit==1||hit==2)return hit; }
    if(base_tier && original)return original->resolve_ex(key,base_tier,out);
    return 0;
  }
  const NgeTexKeyIndex* index_with(const PspTexPack* original) {
    if(index_&&base_==original)return index_.get();
    index_.reset(nge_texkey_index_new()); base_=original;
    if(!index_)return nullptr;
    add_keys(*pack_); if(original)add_keys(*original);
    return index_.get();
  }
  const std::string& source()const{return source_;}
  unsigned keys()const{return unsigned(pack_->key_count());}
  bool candidate()const{return candidate_;}
  std::uint64_t hits()const{return pack_->stats().hits;}
  const gecore::GeTextRunRules* text_runs()const{return runs_.rules.empty()?nullptr:&runs_;}
 private:
  struct FreeIndex { void operator()(NgeTexKeyIndex* p)const{nge_texkey_index_free(p);} };
  std::unique_ptr<PspTexPack> pack_;
  std::unique_ptr<NgeTexKeyIndex,FreeIndex> index_;
  const PspTexPack* base_=nullptr; std::string source_; bool candidate_=false;
  gecore::GeTextRunRules runs_;
  bool load_runs(const std::string& path,const std::string& declared,std::string* message,bool gpu_blocks) {
    auto refuse=[&](const char* why){if(message)*message=why;return false;};
    if(nimbus::pipes::gate_open())return refuse("Translation text runs are loaded before play only");   // a load-path step
    if(declared.empty()||declared=="0")return true; // v1 controls-only components
    char* end=nullptr;unsigned long expected=std::strtoul(declared.c_str(),&end,10);
    if(!end||*end||!expected||expected>256)return refuse("Translation text-run count is invalid");
    const auto file=std::filesystem::u8path(path)/"TEXT_RUNS.tsv";std::error_code ec;
    if(std::filesystem::file_size(file,ec)>4u*1024u*1024u||ec)return refuse("Translation text-run file is missing or too large");
    std::ifstream input(file);std::string line;
    if(!std::getline(input,line)||(line!="NIMBUS_TEXT_RUNS\t1"&&line!="NIMBUS_TEXT_RUNS\t2"&&line!="NIMBUS_TEXT_RUNS\t3"&&line!="NIMBUS_TEXT_RUNS\t4"))return refuse("Translation text-run version is unsupported");
    const bool ink_fields=line=="NIMBUS_TEXT_RUNS\t4";
    const bool quad_fields=line=="NIMBUS_TEXT_RUNS\t3"||ink_fields;
    const bool decoration_fields=line!="NIMBUS_TEXT_RUNS\t1";
    auto finite=[](float v){return std::isfinite(v)&&std::fabs(v)<=8192;};
    auto done=[](std::istringstream& row){row>>std::ws;return row.eof();};
    while(std::getline(input,line)) {
      gecore::GeTextRunRule rule;unsigned count=0;std::string kind;std::istringstream row(line);
      if(!(row>>kind))return refuse("Translation visual rule is empty");
      if(kind=="quad"&&quad_fields) {
        unsigned mode=0;
        if(!(row>>rule.id>>rule.source_key>>rule.asset_key>>mode>>rule.source_uv[0]>>rule.source_uv[1]>>rule.source_uv[2]>>rule.source_uv[3]>>rule.target_w>>rule.target_h)||!done(row)||mode<1||mode>2)
          return refuse("Translation word-quad header is malformed");
        rule.kind=static_cast<gecore::GeTextRuleKind>(mode);
      } else if(kind=="run"||(kind=="inkrun"&&ink_fields)) {
        if(!(row>>rule.id>>rule.source_key>>rule.asset_key>>count>>rule.box[0]>>rule.box[1]>>rule.box[2]>>rule.box[3]>>rule.target_w>>rule.target_h)||!count||count>512)
          return refuse("Translation text-run header is malformed");
        rule.ink_identity=kind=="inkrun";
        if(rule.ink_identity) {
          std::string rgb;if(!(row>>rgb)||rgb.size()!=6||rgb.find_first_not_of("0123456789abcdef")!=std::string::npos)return refuse("Translation ink color is invalid");
          rule.ink_rgb=uint32_t(std::strtoul(rgb.c_str(),nullptr,16));
        }
        if(!done(row))return refuse("Translation text-run header has extra fields");
      } else return refuse("Translation visual rule kind is unsupported");
      if(rule.id.size()!=24||rule.id.find_first_not_of("0123456789abcdef")!=std::string::npos)
        return refuse("Translation visual rule identity is malformed");
      unsigned source_w=0,source_h=0;
      auto index=std::unique_ptr<NgeTexKeyIndex,FreeIndex>(nge_texkey_index_new());
      if(!index||!nge_texkey_index_add_name(index.get(),rule.source_key.c_str())||!nge_texkey_index_add_name(index.get(),rule.asset_key.c_str())||std::sscanf(rule.source_key.c_str(),"tex1_%ux%u_",&source_w,&source_h)!=2)
        return refuse("Translation text-run key is malformed");
      rule.source_w=source_w;rule.source_h=source_h;
      const char* format=std::strrchr(rule.source_key.c_str(),'_')+1;char* format_end=nullptr;
      rule.source_psm=unsigned(std::strtoul(format,&format_end,10));rule.source_swizzle=*format_end=='s';
      if(!rule.target_w||!rule.target_h||rule.target_w>4096||rule.target_h>4096)return refuse("Translation target is invalid");
      if(rule.kind==gecore::GeTextRuleKind::GlyphRun) {
        if(!finite(rule.box[0])||!finite(rule.box[1])||!finite(rule.box[2])||!finite(rule.box[3])||rule.box[0]<0||rule.box[1]<0||rule.box[2]<=0||rule.box[3]<=0||rule.box[0]+rule.box[2]>rule.target_w||rule.box[1]+rule.box[3]>rule.target_h)
          return refuse("Translation text-run rectangle is invalid");
      } else {
        for(float value:rule.source_uv)if(!finite(value))return refuse("Translation word-quad UV is invalid");
        if(rule.source_uv[0]<0||rule.source_uv[1]<0||rule.source_uv[2]>source_w||rule.source_uv[3]>source_h||rule.source_uv[0]>=rule.source_uv[2]||rule.source_uv[1]>=rule.source_uv[3])
          return refuse("Translation word-quad bounds are invalid");
      }
      for(unsigned i=0;i<count;i++) {
        if(!std::getline(input,line))return refuse("Translation text-run glyphs are truncated");
        gecore::GeTextGlyph glyph;std::string color;std::istringstream part(line);
        if(!(part>>kind>>glyph.uv[0]>>glyph.uv[1]>>glyph.uv[2]>>glyph.uv[3]>>glyph.box[0]>>glyph.box[1]>>glyph.box[2]>>glyph.box[3]>>glyph.z>>color)||kind!="glyph"||color.size()!=8||color.find_first_not_of("0123456789abcdef")!=std::string::npos)
          return refuse("Translation text-run glyph is malformed");
        if(decoration_fields) {
          std::string mask;unsigned preserve=0;
          if(!(part>>mask>>preserve)||(mask!="ffffffff"&&mask!="00ffffff")||preserve>1)return refuse("Translation decoration rule is invalid");
          glyph.color_mask=uint32_t(std::strtoul(mask.c_str(),nullptr,16));glyph.preserve=preserve!=0;
        }
        if(rule.ink_identity) {
          std::string hash;
          if(!(part>>hash>>glyph.ink_w>>glyph.ink_h)||hash.size()!=16||hash.find_first_not_of("0123456789abcdef")!=std::string::npos||!glyph.ink_w||!glyph.ink_h||glyph.ink_w>64||glyph.ink_h>64)
            return refuse("Translation glyph-ink identity is invalid");
          glyph.ink_hash=std::strtoull(hash.c_str(),nullptr,16);if(!glyph.ink_hash)return refuse("Translation glyph-ink identity is empty");
        }
        if(!done(part))return refuse("Translation text-run glyph has extra fields");
        glyph.color=uint32_t(std::strtoul(color.c_str(),nullptr,16));
        for(float v:glyph.uv)if(!finite(v))return refuse("Translation text-run UV is invalid");
        for(float v:glyph.box)if(!finite(v))return refuse("Translation text-run glyph rectangle is invalid");
        if(!finite(glyph.z)||glyph.uv[0]<0||glyph.uv[1]<0||glyph.uv[2]>source_w||glyph.uv[3]>source_h||glyph.uv[0]>=glyph.uv[2]||glyph.uv[1]>=glyph.uv[3]||glyph.box[0]>=glyph.box[2]||glyph.box[1]>=glyph.box[3])return refuse("Translation text-run glyph bounds are invalid");
        rule.glyphs.push_back(glyph);
      }
      if(!rule.glyphs.empty()&&rule.glyphs.front().preserve)return refuse("Translation text-run first glyph must carry English art");
      PspTexPack::Result image;std::string why;if(gpu_blocks?!pack_->image_info(rule.asset_key.c_str(),pack_->tiers().back(),&image,&why):resolve(rule.asset_key.c_str(),&image)!=1)return refuse("Translation text-run image is unavailable");
      for(const auto& previous:runs_.rules)if(previous.id==rule.id)return refuse("Translation text-run identity is duplicated");
      runs_.rules.push_back(std::move(rule));if(runs_.rules.size()>expected)return refuse("Translation text-run count does not match");
    }
    return runs_.rules.size()==expected?true:refuse("Translation text-run count does not match");
  }
  void add_keys(const PspTexPack& pack) {
    std::error_code ec;
    for(unsigned tier:pack.tiers()) {
      auto dir=std::filesystem::u8path(pack.root())/(std::to_string(tier)+"x");
      for(const auto& entry:std::filesystem::directory_iterator(dir,ec))
        if(entry.is_regular_file(ec))nge_texkey_index_add_name(index_.get(),entry.path().filename().string().c_str());
    }
  }
};
}
