// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#include "agb_assets.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>
#if defined(__ANDROID__)
#include <android/imagedecoder.h>
#include <android/bitmap.h>
#include <fcntl.h>
#include <unistd.h>
#else
#include <png.h>
#endif
namespace {
struct Entry {uint64_t tile=0,context=0;uint32_t image=0;uint16_t x=0,y=0;uint8_t flips=0;};
struct Image {unsigned w=0,h=0;std::vector<uint8_t> rgba;uint64_t used=0;};
struct Crop {std::vector<uint8_t> rgba;uint64_t used=0;};
std::filesystem::path utf8(const std::string& s){return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()),s.size()));}
uint32_t u32(const uint8_t* p){return p[0]|uint32_t(p[1])<<8|uint32_t(p[2])<<16|uint32_t(p[3])<<24;}
uint64_t u64(const uint8_t* p){return u32(p)|uint64_t(u32(p+4))<<32;}
std::shared_ptr<Image> decode(const std::filesystem::path& path){
 auto image=std::make_shared<Image>();
#if defined(__ANDROID__)
 const int fd=open(path.c_str(),O_RDONLY);if(fd<0)return {};
 AImageDecoder* decoder=nullptr;int result=AImageDecoder_createFromFd(fd,&decoder);
 if(result!=ANDROID_IMAGE_DECODER_SUCCESS){close(fd);return {};}
 const AImageDecoderHeaderInfo* info=AImageDecoder_getHeaderInfo(decoder);
 image->w=unsigned(AImageDecoderHeaderInfo_getWidth(info));image->h=unsigned(AImageDecoderHeaderInfo_getHeight(info));
 bool ok=image->w&&image->h&&image->w<=32768&&image->h<=32768&&uint64_t(image->w)*image->h<=128u*1024*1024;
 if(ok){ok=AImageDecoder_setAndroidBitmapFormat(decoder,ANDROID_BITMAP_FORMAT_RGBA_8888)==ANDROID_IMAGE_DECODER_SUCCESS;}
 if(ok){ok=AImageDecoder_setUnpremultipliedRequired(decoder,true)==ANDROID_IMAGE_DECODER_SUCCESS;}
 if(ok){image->rgba.resize(size_t(image->w)*image->h*4);ok=AImageDecoder_decodeImage(decoder,image->rgba.data(),size_t(image->w)*4,image->rgba.size())==ANDROID_IMAGE_DECODER_SUCCESS;}
 AImageDecoder_delete(decoder);close(fd);if(!ok)return {};
#else
 png_image png{};png.version=PNG_IMAGE_VERSION;
 if(!png_image_begin_read_from_file(&png,path.string().c_str()))return {};
 if(!png.width||!png.height||png.width>32768||png.height>32768||uint64_t(png.width)*png.height>128u*1024*1024){png_image_free(&png);return {};}
 png.format=PNG_FORMAT_RGBA;image->w=png.width;image->h=png.height;image->rgba.resize(PNG_IMAGE_SIZE(png));
 bool ok=png_image_finish_read(&png,nullptr,image->rgba.data(),0,nullptr)!=0;png_image_free(&png);if(!ok)return {};
#endif
 return image;
}
}
static std::atomic<uint64_t> asset_epoch_clock{1};
struct AssetSource {
 std::filesystem::path root;unsigned scale=0;std::vector<Entry> plain,context;std::vector<std::string> paths;
 std::unordered_map<unsigned,std::shared_ptr<Image>> images;std::unordered_map<uint64_t,Crop> crops;
 std::vector<uint8_t> scratch;size_t budget=0,cached=0;uint64_t clock=0;std::string error;
 // An interpreter-era tile pack (pack.bin, NIMHDP1/NIMHDP2) read in place: entries name a tile index (Entry::image) into the
 // pack's RGBA tile array; no conversion and no atlases on disk. The same keys and flips as the native map.
 std::ifstream pack;uint64_t pack_pixels=0,pack_tiles=0;unsigned pack_tile_bytes=0;
 void trim(){while(cached>budget&&(!images.empty()||!crops.empty())){
  uint64_t oldest=UINT64_MAX,key=0;bool sheet=false;
  for(auto& [k,v]:images)if(v->used<oldest){oldest=v->used;key=k;sheet=true;}
  for(auto& [k,v]:crops)if(v.used<oldest){oldest=v.used;key=k;sheet=false;}
  if(sheet){auto it=images.find(unsigned(key));cached-=it->second->rgba.size();images.erase(it);}
  else{auto it=crops.find(key);cached-=it->second.rgba.size();crops.erase(it);}
 }}
};
static AssetSource* open_source(const char* filename,const char* image_root,size_t budget){
 if(!filename||!image_root)return nullptr;
 try{
  std::ifstream in(filename,std::ios::binary);std::array<uint8_t,24> header{};in.read(reinterpret_cast<char*>(header.data()),24);
  if(in&&(!memcmp(header.data(),"NIMHDP1\0",8)||!memcmp(header.data(),"NIMHDP2\0",8))){
   const bool v2=header[6]=='2';auto map=std::make_unique<AssetSource>();map->scale=u32(header.data()+8);const unsigned np=u32(header.data()+12),nc=v2?u32(header.data()+16):0;
   if(map->scale<1||map->scale>8||uint64_t(np)+nc>4000000)return nullptr;
   map->budget=budget?budget:128u*1024*1024;map->root=std::filesystem::weakly_canonical(image_root);map->pack_tile_bytes=8*map->scale*8*map->scale*4;
   in.seekg(v2?24:16);
   auto entries=[&](unsigned n,std::vector<Entry>& out,bool context){out.reserve(n);for(unsigned i=0;i<n;i++){uint8_t b[16];in.read(reinterpret_cast<char*>(b),16);if(!in)return false;Entry e;(context?e.context:e.tile)=u64(b);e.image=u32(b+8);e.flips=b[12]&3;if(!(context?e.context:e.tile))return false;out.push_back(e);}return true;};
   if(!entries(np,map->plain,false)||!entries(nc,map->context,true))return nullptr;
   map->pack_pixels=uint64_t(in.tellg());std::error_code ec;const uint64_t size=std::filesystem::file_size(utf8(filename),ec);if(ec||size<map->pack_pixels)return nullptr;map->pack_tiles=(size-map->pack_pixels)/map->pack_tile_bytes;
   for(auto& e:map->plain)if(e.image>=map->pack_tiles)return nullptr;for(auto& e:map->context)if(e.image>=map->pack_tiles)return nullptr;
   std::stable_sort(map->plain.begin(),map->plain.end(),[](const Entry& a,const Entry& b){return a.tile<b.tile;});std::stable_sort(map->context.begin(),map->context.end(),[](const Entry& a,const Entry& b){return a.context<b.context;});
   in.close();map->pack.open(filename,std::ios::binary);if(!map->pack)return nullptr;
   return map.release();
  }
  if(!in||memcmp(header.data(),"NAGBMAP1",8))return nullptr;
  auto map=std::make_unique<AssetSource>();map->scale=u32(header.data()+8);const unsigned np=u32(header.data()+12),nc=u32(header.data()+16),ni=u32(header.data()+20);
  if(map->scale<1||map->scale>8||uint64_t(np)+nc>4000000||ni>200000)return nullptr;
  map->budget=budget?budget:128u*1024*1024;map->root=std::filesystem::weakly_canonical(image_root);
  auto entries=[&](unsigned n,std::vector<Entry>& out,bool context){out.reserve(n);uint64_t previous=0;for(unsigned i=0;i<n;i++){
   uint8_t b[32];in.read(reinterpret_cast<char*>(b),32);if(!in)return false;
   Entry e{u64(b),u64(b+8),u32(b+16),uint16_t(b[20]|unsigned(b[21])<<8),uint16_t(b[22]|unsigned(b[23])<<8),b[24]};const uint64_t key=context?e.context:e.tile;
   if(!key||(i&&key<=previous)||e.image>=ni||e.flips>3)return false;
   previous=key;out.push_back(e);
  }return true;};
  if(!entries(np,map->plain,false)||!entries(nc,map->context,true))return nullptr;
  for(unsigned i=0;i<ni;i++){uint8_t b[4];in.read(reinterpret_cast<char*>(b),4);unsigned n=u32(b);if(!in||!n||n>4096)return nullptr;std::string path(n,'\0');in.read(path.data(),n);if(!in||path.find('\0')!=std::string::npos)return nullptr;
   std::filesystem::path rel=utf8(path);if(rel.is_absolute())return nullptr;for(const auto& part:rel)if(part=="..")return nullptr;
   auto canonical=std::filesystem::weakly_canonical(map->root/rel);auto relative=canonical.lexically_relative(map->root);if(relative.empty()||*relative.begin()=="..")return nullptr;map->paths.push_back(std::move(path));
  }
  return map.release();
 }catch(...){return nullptr;}
}
// A linked pack: one map/pack file, or a folder of tier folders 1x..8x (each holding map.nagbmap + images, or pack.bin) like the
// GameCube packs' 2x/3x/4x folders. The active tier follows the renderer's texture tier; sources open lazily and stay open.
struct NimbusAgbAssetMap {
 struct Tier {unsigned scale=0;std::string file,root;std::unique_ptr<AssetSource> source;bool failed=false;};
 uint64_t epoch_base=asset_epoch_clock.fetch_add(16);std::vector<Tier> tiers;size_t active=0,budget=0;std::string error;
 AssetSource* source(){auto& t=tiers[active];if(!t.source&&!t.failed){t.source.reset(open_source(t.file.c_str(),t.root.c_str(),budget));t.failed=!t.source;if(t.failed)error="tier "+std::to_string(t.scale)+"x did not open: "+t.file;}return t.source.get();}
};
static unsigned header_scale(const std::filesystem::path& file){std::ifstream f(file,std::ios::binary);uint8_t h[12]{};f.read(reinterpret_cast<char*>(h),12);if(!f)return 0;
 if(memcmp(h,"NAGBMAP1",8)&&memcmp(h,"NIMHDP1\0",8)&&memcmp(h,"NIMHDP2\0",8))return 0;const unsigned v=u32(h+8);return v>=1&&v<=8?v:0;}
static bool tier_file(const std::filesystem::path& dir,std::filesystem::path& file){std::error_code ec;for(const char* name:{"map.nagbmap","pack.bin"}){auto f=dir/name;if(std::filesystem::is_regular_file(f,ec)){file=f;return true;}}return false;}
extern "C" NimbusAgbAssetMap* nimbus_agb_assets_open(const char* path,const char* image_root,size_t budget){
 if(!path)return nullptr;
 try{
  auto map=std::make_unique<NimbusAgbAssetMap>();map->budget=budget;std::error_code ec;const std::filesystem::path given=utf8(path);
  if(std::filesystem::is_directory(given,ec)){
   std::filesystem::path file;
   if(tier_file(given,file)){const unsigned s=header_scale(file);if(!s)return nullptr;map->tiers.push_back({s,file.string(),given.string(),nullptr,false});}
   else for(unsigned n=1;n<=8;n++){auto dir=given/(std::to_string(n)+"x");if(!std::filesystem::is_directory(dir,ec)||!tier_file(dir,file))continue;const unsigned s=header_scale(file);if(!s)continue;map->tiers.push_back({s,file.string(),dir.string(),nullptr,false});}
  }
  else{const unsigned s=header_scale(given);if(!s)return nullptr;map->tiers.push_back({s,given.string(),image_root&&*image_root?std::string(image_root):given.parent_path().string(),nullptr,false});}
  if(map->tiers.empty())return nullptr;
  std::sort(map->tiers.begin(),map->tiers.end(),[](const auto& a,const auto& b){return a.scale<b.scale;});map->active=map->tiers.size()-1;
  if(!map->source())return nullptr; // the largest tier must open
  return map.release();
 }catch(...){return nullptr;}
}
extern "C" void nimbus_agb_assets_close(NimbusAgbAssetMap* p){delete p;}
extern "C" const char* nimbus_agb_assets_error(const NimbusAgbAssetMap* p){if(!p)return "asset map missing or invalid";auto& t=p->tiers[p->active];return t.source&&!t.source->error.empty()?t.source->error.c_str():p->error.c_str();}
extern "C" uint64_t nimbus_agb_assets_epoch(const NimbusAgbAssetMap* p){return p?p->epoch_base+p->active:0;}
extern "C" size_t nimbus_agb_assets_cached_bytes(const NimbusAgbAssetMap* p){size_t n=0;if(p)for(auto& t:p->tiers)if(t.source)n+=t.source->cached;return n;}
// The tiers on offer (scales, ascending); returns the count.
extern "C" unsigned nimbus_agb_assets_tiers(const NimbusAgbAssetMap* p,unsigned* scales,unsigned capacity){if(!p)return 0;unsigned n=0;for(auto& t:p->tiers){if(scales&&n<capacity)scales[n]=t.scale;n++;}return n;}
// Pick the tier for a wanted scale (0 = the largest): the largest tier not above it, else the smallest. Returns the scale in use.
extern "C" unsigned nimbus_agb_assets_set_tier(NimbusAgbAssetMap* p,unsigned wanted){
 if(!p)return 0;size_t pick=p->tiers.size()-1;
 if(wanted){pick=0;for(size_t i=0;i<p->tiers.size();i++)if(p->tiers[i].scale<=wanted)pick=i;}
 if(pick!=p->active){p->active=pick;}
 if(!p->source()){p->active=p->tiers.size()-1;} // a tier that does not open falls back to the largest
 return p->tiers[p->active].scale;
}
extern "C" unsigned nimbus_agb_assets_scale(const NimbusAgbAssetMap* p){return p?p->tiers[p->active].scale:0;}
extern "C" int nimbus_agb_assets_resolve(void* user,const NimbusAgbTileKey* key,NimbusAgbHdTile* out){
 auto* map=static_cast<NimbusAgbAssetMap*>(user);if(!map||!key||!out)return 0;AssetSource* p=map->source();if(!p)return 0;
 try{
  const Entry* chosen=nullptr;bool context=false;size_t index=0;
  if(key->context_hash){auto it=std::lower_bound(p->context.begin(),p->context.end(),key->context_hash,[](const Entry& e,uint64_t h){return e.context<h;});if(it!=p->context.end()&&it->context==key->context_hash){chosen=&*it;context=true;index=size_t(it-p->context.begin());}}
  if(!chosen){uint64_t hash=key->tile_hash?key->tile_hash:nimbus_agb_tile_hash(key,0);auto it=std::lower_bound(p->plain.begin(),p->plain.end(),hash,[](const Entry& e,uint64_t h){return e.tile<h;});if(it==p->plain.end()||it->tile!=hash)return 0;chosen=&*it;index=size_t(it-p->plain.begin());}
  const unsigned flips=context?key->display_flips:chosen->flips;const uint64_t cache_key=(uint64_t(context)<<63)|(uint64_t(index)<<2)|flips;
  auto crop=p->crops.find(cache_key);
  if(crop==p->crops.end()&&p->pack_tile_bytes){
   const unsigned side=8*p->scale;std::vector<uint8_t> raw(p->pack_tile_bytes);p->pack.clear();p->pack.seekg(std::streamoff(p->pack_pixels+uint64_t(chosen->image)*p->pack_tile_bytes));p->pack.read(reinterpret_cast<char*>(raw.data()),raw.size());
   if(!p->pack){p->error="cannot read pack tile";return 0;}
   Crop c;c.rgba.resize(raw.size());c.used=++p->clock;
   for(unsigned yy=0;yy<side;yy++)for(unsigned xx=0;xx<side;xx++){unsigned sx=(flips&1)?side-1-xx:xx,sy=(flips&2)?side-1-yy:yy;memcpy(c.rgba.data()+(yy*side+xx)*4,raw.data()+(sy*side+sx)*4,4);}
   p->cached+=c.rgba.size();crop=p->crops.emplace(cache_key,std::move(c)).first;
  }
  else if(crop==p->crops.end()){
   std::shared_ptr<Image> image;auto found=p->images.find(chosen->image);
   if(found!=p->images.end()){image=found->second;image->used=++p->clock;}
   else{image=decode(p->root/utf8(p->paths[chosen->image]));if(!image){p->error="cannot decode mapped image: "+p->paths[chosen->image];return 0;}image->used=++p->clock;p->cached+=image->rgba.size();p->images[chosen->image]=image;}
   const unsigned side=8*p->scale,x=chosen->x*p->scale,y=chosen->y*p->scale;
   if(uint64_t(x)+side>image->w||uint64_t(y)+side>image->h){p->error="mapped tile is outside image";return 0;}
   Crop c;c.rgba.resize(size_t(side)*side*4);c.used=++p->clock;
   for(unsigned yy=0;yy<side;yy++)for(unsigned xx=0;xx<side;xx++){unsigned sx=(flips&1)?side-1-xx:xx,sy=(flips&2)?side-1-yy:yy;memcpy(c.rgba.data()+(yy*side+xx)*4,image->rgba.data()+((y+sy)*image->w+x+sx)*4,4);}
   p->cached+=c.rgba.size();crop=p->crops.emplace(cache_key,std::move(c)).first;
  }
  crop->second.used=++p->clock;p->scratch=crop->second.rgba;out->rgba=p->scratch.data();out->width=out->height=uint16_t(8*p->scale);p->error.clear();p->trim();return 1;
 }catch(...){p->error="mapped asset allocation/IO failed";return 0;}
}
