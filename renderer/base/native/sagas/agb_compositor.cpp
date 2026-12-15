// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#include <cstdio>
#include "../../include/nimbus/dev_env.hpp"   // 2.2 NOPROF: dev / capture / profiling switches, NULL in a final release renderer
#include "agb_compositor.h"
#include "agb_precompile.hpp"   // AOT precompile: build_boot_set of the GBA layers
#include "agb_native_layers.h"
#include "agb_scene.h"
#include "agb_assets.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <cmath>
#include <map>
#include <set>
#include <unordered_map>
#include <list>
#include <unordered_set>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <atomic>
namespace nimbus::sagas {
namespace {uint16_t r16(const uint8_t* p){return uint16_t(p[0]|unsigned(p[1])<<8);}}
struct AgbSceneCaptureCache::State {
 struct Tile {std::array<uint8_t,64> indices{};std::array<uint64_t,4> hashes{};uint64_t palette_epoch=0;uint8_t valid=0;};
 std::array<uint8_t,1024> palette{},oam{};std::array<uint64_t,34> epochs{};std::unordered_map<uint64_t,Tile> tiles;
 unsigned bin_control=UINT32_MAX,bin_base=0;std::vector<uint32_t> bins;
 struct Memo{std::shared_ptr<const AgbGpuMaterial> image;std::list<uint64_t>::iterator age;};uint64_t asset_epoch=0;unsigned tier=0;size_t asset_bytes=0;std::list<uint64_t> ages;std::unordered_map<uint64_t,Memo> materials;
 std::shared_ptr<const std::vector<uint32_t>> memory;uint64_t memory_epoch=0;
 // Resolved materials by source slot for one memory epoch and BG/OBJ configuration: raster-effect frames capture one span per
 // scanline, and every span of the frame sees the same memory, so a slot resolves once per frame instead of once per span.
 uint64_t slot_epoch=0,slot_cfg=0,bg_slot_epoch=0;std::unordered_map<uint32_t,std::shared_ptr<const AgbGpuMaterial>> slots,bg_slots;
 // Whole objects by (index, attributes without position) under the VRAM+palette epoch: a sprite that only moved resolves from this list.
 struct ObjectMaterials{std::vector<std::pair<uint32_t,std::shared_ptr<const AgbGpuMaterial>>> tiles;};std::unordered_map<uint64_t,ObjectMaterials> objects;uint64_t objects_epoch=0;
 // Whole background groups by (bg, mode, BGxCNT, visible cell box) under the same epoch: a scrolled frame is one lookup per layer.
 std::unordered_map<uint64_t,ObjectMaterials> bg_groups; // OBJ slots follow the memory epoch (OAM moves every frame); BG slots follow the VRAM+palette epoch
};
AgbSceneCaptureCache::AgbSceneCaptureCache():state_(std::make_unique<State>()){}
AgbSceneCaptureCache::~AgbSceneCaptureCache()=default;
void AgbSceneCaptureCache::palette(const uint8_t* bytes){
 if(!memcmp(state_->palette.data(),bytes,1024))return;
 bool bg=false,obj=false;for(unsigned b=0;b<32;b++)if(memcmp(state_->palette.data()+b*32,bytes+b*32,32)){state_->epochs[b]++;if(b<16)bg=true;else obj=true;}
 if(bg)state_->epochs[32]++;if(obj)state_->epochs[33]++;memcpy(state_->palette.data(),bytes,1024);
}
uint64_t AgbSceneCaptureCache::hash(const NimbusAgbTileKey& key,unsigned flips){
 const uint64_t id=key.vram_offset|(uint64_t(key.palette_base)<<18)|(uint64_t(key.colors256!=0)<<30);auto& tile=state_->tiles[id];const unsigned bytes=key.colors256?64:32;
 const uint64_t epoch=state_->epochs[key.colors256?(32+(key.palette_base>=256)):key.palette_base/16];
 if(epoch!=tile.palette_epoch||memcmp(tile.indices.data(),key.indices,bytes)){tile.valid=0;tile.palette_epoch=epoch;memcpy(tile.indices.data(),key.indices,bytes);}
 flips&=3;if(!(tile.valid&(1u<<flips))){tile.hashes[flips]=nimbus_agb_tile_hash(&key,flips);tile.valid|=uint8_t(1u<<flips);}return tile.hashes[flips];
}
const std::vector<uint32_t>& AgbSceneCaptureCache::object_bins(const uint8_t* oam,uint16_t control,unsigned raw_words){
 const unsigned relevant=control&(0x1000u|0x80u);if(relevant==state_->bin_control&&raw_words==state_->bin_base&&!memcmp(state_->oam.data(),oam,1024))return state_->bins;
 state_->bin_control=relevant;state_->bin_base=raw_words;memcpy(state_->oam.data(),oam,1024);NimbusAgbObject objects[128];const size_t count=nimbus_agb_decode_objects(oam,1024,control,objects,128);
 constexpr unsigned columns=15,cells=160*columns; /* the span layout: header, IO block(s), then the bins at raw_words */std::array<uint16_t,cells> sizes{};std::unique_ptr<uint8_t[]> candidates(new uint8_t[cells*128]);
 for(size_t i=0;i<count&&i<128;i++){
  const auto& o=objects[i];const int left=std::max(0,int(o.x))/16,right=(std::min(240,int(o.x+o.bounds_width))-1)/16,top=std::max(0,int(o.y)),bottom=std::min(160,int(o.y+o.bounds_height));
  for(int y=top;y<bottom;y++)for(int x=left;x<=right;x++){unsigned cell=unsigned(y)*columns+unsigned(x);candidates[cell*128+sizes[cell]++]=o.index;}
 }
 state_->bins.assign(cells*2,0);for(unsigned cell=0;cell<cells;cell++){unsigned n=sizes[cell];state_->bins[cell*2]=n?raw_words+unsigned(state_->bins.size()):0;state_->bins[cell*2+1]=n;for(unsigned i=0;i<n;i++)state_->bins.push_back(candidates[cell*128+i]);}
 return state_->bins;
}
void AgbSceneCaptureCache::asset_epoch(uint64_t epoch){if(epoch==state_->asset_epoch)return;state_->asset_epoch=epoch;state_->asset_bytes=0;state_->materials.clear();state_->ages.clear();}
uint64_t AgbSceneCaptureCache::asset_epoch()const{return state_->asset_epoch;}
void AgbSceneCaptureCache::tier(unsigned t){t=std::min(t,8u);if(t==state_->tier)return;state_->tier=t;state_->asset_bytes=0;state_->materials.clear();state_->ages.clear();}
unsigned AgbSceneCaptureCache::tier()const{return state_->tier;}
uint64_t AgbSceneCaptureCache::scene_epoch()const{if(!state_->asset_epoch||!state_->tier)return state_->asset_epoch;uint64_t keys[5]={state_->asset_epoch,state_->tier,0,0,0};return nimbus_agb_context_hash(keys)|1;}
std::shared_ptr<const std::vector<uint32_t>> AgbSceneCaptureCache::memory()const{return state_->memory;}
uint64_t AgbSceneCaptureCache::memory_epoch()const{return state_->memory_epoch;}
void AgbSceneCaptureCache::memory(std::shared_ptr<const std::vector<uint32_t>> block,uint64_t epoch){state_->memory=std::move(block);state_->memory_epoch=epoch;}
std::shared_ptr<const AgbGpuMaterial> AgbSceneCaptureCache::material(const NimbusAgbTileKey& key,NimbusAgbTileResolver resolver,void* user){
 uint64_t keys[5]={key.tile_hash,key.context_hash,key.display_flips,state_->asset_epoch,state_->tier};uint64_t id=nimbus_agb_context_hash(keys)|UINT64_C(0x8000000000000000);
 if(state_->asset_epoch){auto found=state_->materials.find(id);if(found!=state_->materials.end()){state_->ages.splice(state_->ages.end(),state_->ages,found->second.age);return found->second.image;}}
 NimbusAgbHdTile out{};std::shared_ptr<AgbGpuMaterial> image;
 if(resolver(user,&key,&out)&&out.rgba&&out.width==out.height&&out.width>=8&&out.width<=1024&&out.width%8==0){
  static std::atomic<uint64_t> transient_clock{1};image=std::make_shared<AgbGpuMaterial>();image->identity=state_->asset_epoch?id:transient_clock.fetch_add(1);image->width=out.width;image->pixels.resize(size_t(out.width)*out.height);for(size_t i=0;i<image->pixels.size();i++){const uint8_t* p=out.rgba+i*4;image->pixels[i]=p[0]|uint32_t(p[1])<<8|uint32_t(p[2])<<16|uint32_t(p[3])<<24;}
  // Resolution tier: area-average the material down to 8*tier pixels (alpha-weighted colour so transparent texels never darken edges).
  const unsigned want=8*state_->tier;if(state_->tier&&want<image->width){const unsigned src=image->width;std::vector<uint32_t> small(size_t(want)*want);
   for(unsigned y=0;y<want;y++)for(unsigned x=0;x<want;x++){const unsigned x0=x*src/want,x1=std::max(x0+1,(x+1)*src/want),y0=y*src/want,y1=std::max(y0+1,(y+1)*src/want);uint64_t r=0,g=0,b=0,a=0,n=0;
    for(unsigned sy=y0;sy<y1;sy++)for(unsigned sx=x0;sx<x1;sx++){const uint32_t v=image->pixels[size_t(sy)*src+sx];const uint32_t va=v>>24;r+=(v&255)*va;g+=((v>>8)&255)*va;b+=((v>>16)&255)*va;a+=va;n++;}
    uint32_t o=0;if(a){const uint32_t aa=uint32_t((a+n/2)/n);o=uint32_t((r+a/2)/a)|uint32_t((g+a/2)/a)<<8|uint32_t((b+a/2)/a)<<16|aa<<24;}small[size_t(y)*want+x]=o;}
   image->pixels.swap(small);image->width=want;}
 }
 if(state_->asset_epoch){state_->ages.push_back(id);state_->materials.emplace(id,State::Memo{image,std::prev(state_->ages.end())});if(image)state_->asset_bytes+=image->pixels.size()*4;while(state_->asset_bytes>64u*1024*1024||state_->materials.size()>65536){auto first=state_->materials.find(state_->ages.front());if(first->second.image)state_->asset_bytes-=first->second.image->pixels.size()*4;state_->materials.erase(first);state_->ages.pop_front();}}
 return image;
}
bool agb_merge_scenes(AgbGpuScene& a,const AgbGpuScene& b){
 constexpr size_t status_word=16+4/4;
 if(a.first+a.count!=b.first||a.count+b.count>160||a.asset_epoch!=b.asset_epoch||a.materials.size()!=b.materials.size()||a.words.size()!=b.words.size()||a.words.size()<=status_word||a.tick>b.tick)return false;
 if(!a.memory||!b.memory)return false;
 if(a.memory!=b.memory&&(a.memory->size()!=b.memory->size()||memcmp(a.memory->data(),b.memory->data(),a.memory->size()*4)))return false;
 for(size_t i=0;i<a.materials.size();i++)if(a.materials[i]->identity!=b.materials[i]->identity)return false;
 if(memcmp(a.words.data(),b.words.data(),status_word*4)||memcmp(a.words.data()+status_word+1,b.words.data()+status_word+1,(a.words.size()-status_word-1)*4))return false;
 a.count+=b.count;return true;
}
static std::shared_ptr<AgbGpuScene> agb_reject(int why){static int shown=0;if(shown++<3)std::fprintf(stderr,"[agb] build_frame rejected at check %d\n",why);return {};}
std::shared_ptr<AgbGpuScene> agb_build_frame(const std::vector<std::shared_ptr<AgbGpuScene>>& spans){
 if(spans.empty())return agb_reject(1);auto frame=std::make_shared<AgbGpuScene>();frame->words.resize(16+160*8);frame->words[11]=1;frame->words[13]=3;frame->asset_epoch=spans.front()->asset_epoch;frame->words[12]=16;frame->first=0;frame->count=160;frame->tick=spans.front()->tick;
 struct Block{size_t at,n;};std::array<std::vector<Block>,10> epochs;std::array<std::map<std::vector<uint32_t>,unsigned>,3> dense;
 auto share=[&](const uint32_t* data,size_t n,unsigned kind){if(!n)return 0u;if(kind>=7){std::vector<uint32_t> key(data,data+n);auto found=dense[kind-7].find(key);if(found!=dense[kind-7].end())return found->second;unsigned at=unsigned(frame->words.size());frame->words.insert(frame->words.end(),data,data+n);dense[kind-7].emplace(std::move(key),at);return at;}for(auto& b:epochs[kind])if(b.n==n&&!memcmp(frame->words.data()+b.at,data,n*4))return unsigned(b.at);unsigned at=unsigned(frame->words.size());frame->words.insert(frame->words.end(),data,data+n);epochs[kind].push_back({at,n});return at;};
 std::unordered_map<uint64_t,unsigned> material_indices;std::unordered_map<const void*,std::array<unsigned,3>> blocks; // memory blocks already placed, by identity
 // HD directories are built once per memory block per frame: the union of every span's entries that share the block (same VRAM and
 // palette, so a key names the same tile everywhere), instead of one directory per span; the GPU side then rewrites one table per frame.
 struct HdGroup{std::vector<std::array<uint32_t,4>> table;std::unordered_map<uint32_t,size_t> seen;unsigned hd=0;unsigned count=0;};
 std::unordered_map<const void*,HdGroup> hd_groups;std::vector<std::pair<unsigned,const void*>> line_block(160,{0,nullptr});
 unsigned next=0;
 for(auto& span:spans){
  if(!span||span->first!=next||!span->count||span->first+span->count>160||span->words.size()<16+0x60/4||!span->memory||span->memory->size()<0x18800/4||span->words[11])return agb_reject(2);
  if(frame->asset_epoch!=span->asset_epoch)frame->asset_epoch=0;
  next+=span->count;const uint32_t* mem=span->memory->data();
  unsigned vr,pa,oa;
  {auto found=blocks.find(span->memory.get());
   if(found!=blocks.end()){vr=found->second[0];pa=found->second[1];oa=found->second[2];}
   else{vr=share(mem,0x18000/4,0);pa=share(mem+0x18000/4,1024/4,1);oa=share(mem+0x18400/4,1024/4,2);blocks.emplace(span->memory.get(),std::array<unsigned,3>{vr,pa,oa});}}
  const unsigned nio=span->words[14]>1?span->words[14]:1;if(nio!=1&&(nio!=span->count||span->words.size()<16+0x60/4*nio))return agb_reject(8);
  const unsigned io0=share(span->words.data()+16,0x60/4,3);
  HdGroup& group=hd_groups[span->memory.get()];
  const unsigned hc=span->words[4],ht=span->words[5];if(uint64_t(ht)+uint64_t(hc)*4>span->words.size())return agb_reject(3);
  for(unsigned h=0;h<hc;h++){
   const unsigned at=ht+h*4,key=span->words[at],index=span->words[at+1],width=span->words[at+2];
   if(!(span->words[13]&2)||index>=span->materials.size())return agb_reject(4);auto image=span->materials[index];if(!image||image->width!=width)return agb_reject(5);
   unsigned mapped;auto found=material_indices.find(image->identity);if(found!=material_indices.end())mapped=found->second;else{mapped=unsigned(frame->materials.size());frame->materials.push_back(image);material_indices.emplace(image->identity,mapped);}
   if(group.seen.emplace(key,group.table.size()).second)group.table.push_back({key,mapped,width,0});
  }
  for(unsigned line=span->first;line<span->first+span->count;line++){
   std::array<uint32_t,30> columns{};
   for(unsigned column=0;column<15;column++){const unsigned row=span->words[10]+(line*15+column)*2;if(uint64_t(row)+1>=span->words.size())return agb_reject(6);const unsigned obj=span->words[row],count=span->words[row+1];if(uint64_t(obj)+count>span->words.size())return agb_reject(7);columns[column*2]=share(span->words.data()+obj,count,5);columns[column*2+1]=count;}
   const unsigned objects=share(columns.data(),columns.size(),6),dst=16+line*8;
   const unsigned io=nio>1?share(span->words.data()+16+(line-span->first)*(0x60/4),0x60/4,3):io0;
   const uint32_t fields[8]={vr,pa,oa,io,0,0,objects,0};std::copy(fields,fields+8,frame->words.begin()+dst);line_block[line]={dst,span->memory.get()};
  }
 }
 if(next!=160){return agb_reject(100+next);}
 for(auto& [block,group]:hd_groups){
  if(group.table.empty())continue;
  std::map<unsigned,std::array<uint32_t,128>> pages;std::map<unsigned,std::array<uint32_t,256>> directories;std::array<uint32_t,136> roots{};
  for(auto& e:group.table){unsigned key=e[0],space=(key&0x80000000u)?8+((key>>16)&127):((key>>24)&3)+((key>>30)&1)*4,x=key&255,y=(key>>8)&255,page=space<8?(y/8)*16+x/8:0,cell=(y&7)*8+(x&7);auto& data=pages[space*256+page];data[cell*2]=e[1]+1;data[cell*2+1]=e[2];}
  for(auto& [key,data]:pages){unsigned space=key/256,page=key%256,at=share(data.data(),data.size(),7);if(space<8)directories[space][page]=at;else roots[space]=at;}
  for(auto& [space,data]:directories)roots[space]=share(data.data(),data.size(),8);group.hd=share(roots.data(),roots.size(),9);group.count=unsigned(group.table.size());
 }
 for(unsigned line=0;line<160;line++){auto [dst,block]=line_block[line];auto found=hd_groups.find(block);if(found==hd_groups.end())continue;frame->words[dst+4]=found->second.count;frame->words[dst+5]=found->second.hd;}
 return frame;
}
static double g_cap[6],g_cap_group=0;static unsigned g_capn=0,g_group_calls=0;static const bool g_cap_prof=NIMBUS_DEVENV("SAGAS_AGB_PROF")!=nullptr;
#define CAP_MARK(i) if(g_cap_prof){const auto _now=std::chrono::steady_clock::now();g_cap[i]+=std::chrono::duration<double,std::milli>(_now-_t).count();_t=_now;}
std::shared_ptr<AgbGpuScene> agb_capture_scene(const NimbusAgbGraphicsSnapshot& s,NimbusAgbTileResolver resolver,void* user,AgbSceneCaptureCache* cache,uint64_t memory_epoch,const uint64_t* page_versions){
 auto _t=std::chrono::steady_clock::now();
 if(!s.vram||s.vram_bytes<0x18000||!s.palette||s.palette_bytes<1024||!s.oam||s.oam_bytes<1024||!s.io||s.io_bytes<0x60||s.first_line>=160||!s.line_count||s.line_count>160-s.first_line)return {};
 // Per-line registers: io_bytes = 0x60 * line_count carries one snapshot per line of the span (a raster-effect frame as one span).
 const unsigned nio=(s.line_count>1&&s.io_bytes>=size_t(0x60)*s.line_count)?s.line_count:1;auto io_at=[&](unsigned l){return s.io+(nio>1?size_t(l)*0x60:0);};
 for(unsigned l=0;l<nio;l++)if((r16(io_at(l))&7)>5)return {};
 std::unique_ptr<AgbSceneCaptureCache> local_cache;if(!cache){local_cache=std::make_unique<AgbSceneCaptureCache>();cache=local_cache.get();}
 if(resolver==nimbus_agb_assets_resolve){auto* map=static_cast<NimbusAgbAssetMap*>(user);nimbus_agb_assets_set_tier(map,cache->tier());cache->asset_epoch(nimbus_agb_assets_epoch(map));}
 auto p=std::make_shared<AgbGpuScene>();p->asset_epoch=cache->scene_epoch();p->tick=s.machine_tick;p->first=s.first_line;p->count=s.line_count;
 p->words.resize(16+0x60/4*nio);memcpy(p->words.data()+16,s.io,size_t(0x60)*nio);p->words[14]=nio;
 p->memory_epoch=memory_epoch;
 if(memory_epoch&&cache->memory_epoch()==memory_epoch&&cache->memory())p->memory=cache->memory();
 else{auto block=std::make_shared<std::vector<uint32_t>>(0x18800/4);auto* raw=reinterpret_cast<uint8_t*>(block->data());memcpy(raw,s.vram,0x18000);memcpy(raw+0x18000,s.palette,1024);memcpy(raw+0x18400,s.oam,1024);p->memory=block;if(memory_epoch)cache->memory(block,memory_epoch);}
 CAP_MARK(0)
 // The frame's materials by slot: appended as cells resolve (a cached cell is one hash lookup + one push), sorted once at the end.
 std::vector<std::pair<uint32_t,std::shared_ptr<const AgbGpuMaterial>>> assets;assets.reserve(4096);std::unordered_set<uint32_t> seen_uncached;
 if(resolver){
  cache->palette(s.palette);
  auto descriptor=[&](unsigned off,unsigned pal,bool c256,bool obj){return NimbusAgbTileKey{off,uint16_t(pal),uint8_t(c256),uint8_t(obj),s.vram+off,s.palette,0,0,0};};
  auto hash=[&](unsigned off,unsigned pal,bool c256,unsigned flips){
   auto tk=descriptor(off,pal,c256,false);return cache->hash(tk,flips);
  };
  const unsigned dc=r16(s.io),mode=dc&7;
  {uint64_t cfg=cache->scene_epoch();for(unsigned l=0;l<nio;l++){const uint8_t* lio=io_at(l);uint64_t cfg_keys[5]={cfg,r16(lio)&0x47u,r16(lio+8)|(uint64_t(r16(lio+10))<<16),r16(lio+12)|(uint64_t(r16(lio+14))<<16),0};cfg=nimbus_agb_context_hash(cfg_keys);}
   auto& st=*cache->state_;
   // Epochs from the page versions: backgrounds over VRAM pages 0-15 + palette, objects over pages 16-23 + palette; without them, the memory epoch.
   uint64_t bge=memory_epoch,obe=memory_epoch;
   if(page_versions&&memory_epoch){uint64_t h=UINT64_C(0xcbf29ce484222325),o=h;for(unsigned i=0;i<16;i++)h=(h^page_versions[i])*UINT64_C(0x100000001b3);for(unsigned i=16;i<24;i++)o=(o^page_versions[i])*UINT64_C(0x100000001b3);h=(h^page_versions[24])*UINT64_C(0x100000001b3);o=(o^page_versions[24])*UINT64_C(0x100000001b3);bge=h?h:1;obe=o?o:1;}
   if(!memory_epoch||st.slot_epoch!=memory_epoch||st.slot_cfg!=cfg){st.slots.clear();st.slot_epoch=memory_epoch;}
   if(!bge||st.bg_slot_epoch!=bge||st.slot_cfg!=cfg){st.bg_slots.clear();st.bg_slot_epoch=bge;}
   if(!obe||st.objects_epoch!=obe||st.slot_cfg!=cfg){st.objects.clear();st.objects_epoch=obe;}
   if(st.slot_cfg!=cfg||!page_versions||st.bg_groups.size()>4096)st.bg_groups.clear(); // groups carry their own page epochs; bounded
   st.slot_cfg=cfg;}
  CAP_MARK(5)
  auto& slots=cache->state_->slots;auto& bg_slots=cache->state_->bg_slots;const bool slot_cache=memory_epoch!=0;
  auto resolve=[&](uint32_t slot,unsigned off,unsigned pal,bool c256,bool obj,uint64_t context,unsigned flips){
   if(off+(c256?64:32)>s.vram_bytes)return;
   auto& table=obj?slots:bg_slots;
   if(slot_cache){auto found=table.find(slot);if(found!=table.end()){if(found->second)assets.emplace_back(slot,found->second);return;}}
   else if(!seen_uncached.insert(slot).second)return;
   auto tk=descriptor(off,pal,c256,obj);tk.tile_hash=hash(off,pal,c256,0);tk.context_hash=context;tk.display_flips=uint8_t(flips);auto image=cache->material(tk,resolver,user);
   if(slot_cache)table.emplace(slot,image);
   if(image)assets.emplace_back(slot,std::move(image));
  };
  // Source-map cells are GPU asset identities. Repeated source tiles can retain
  // distinct mapped neighborhoods without making a CPU raster picture.
  std::vector<uint64_t> frame_groups;frame_groups.reserve(16);
  for(unsigned bg=0;bg<4;bg++){
   // Lines are grouped by (mode, BGxCNT): one resolve per group over the union of the lines' visible map cells.
   struct Group{unsigned cnt=0,mode=0;int x0=0,y0=0,x1=-1,y1=-1;bool any=false;} g;
   auto resolve_group=[&](const Group& gr){
    if(!gr.any)return;g_group_calls++;const auto _g0=std::chrono::steady_clock::now();struct Done{std::chrono::steady_clock::time_point t;~Done(){if(g_cap_prof)g_cap_group+=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-t).count();}} _done{_g0};const unsigned cnt=gr.cnt,mode=gr.mode,size=cnt>>14;const bool text=mode==0||(mode==1&&bg<2);
    const unsigned w=text?((size&1)?64:32):(16u<<size),h=text?((size&2)?64:32):w;
    struct Cell{unsigned off,pal,flips;bool c256;};
    auto cell=[&](int x,int y){unsigned mx=unsigned(x)&(w-1),my=unsigned(y)&(h-1);unsigned map;
     if(text)map=(((cnt>>8)&31)*2048+(mx/32+(my/32)*(w/32))*2048+((my&31)*32+(mx&31))*2)&65535;
     else map=(((cnt>>8)&31)*2048+my*w+mx)&65535;
     const unsigned entry=text?r16(s.vram+map):s.vram[map];const bool c256=!text||(cnt&128);return Cell{(((cnt>>2)&3)*16384+(entry&(text?1023:255))*(c256?64:32))&65535,c256?0:(entry>>12)*16,text?((entry>>10)&3):0,c256};};
    int x0=gr.x0,x1=gr.x1,y0=gr.y0,y1=gr.y1;
    if(!text){if(cnt&8192){if(!(uint64_t(x1-x0+1)*uint64_t(y1-y0+1)<=uint64_t(w)*h*4)){x0=0;y0=0;x1=int(w)-1;y1=int(h)-1;}}else{x0=std::max(0,x0);x1=std::min(int(w)-1,x1);y0=std::max(0,y0);y1=std::min(int(h)-1,y1);}}
    AgbSceneCaptureCache::State::ObjectMaterials* gmemo=nullptr;size_t gstart=assets.size();
    if(slot_cache&&page_versions){uint64_t pe=UINT64_C(0xcbf29ce484222325);
     {const unsigned cb=((cnt>>2)&3)*16384,mb=((cnt>>8)&31)*2048,msize=text?2048*(w/32)*(h/32):(w/8)*(h/8);
      for(unsigned pg=cb/4096;pg<(cb+16384+4095)/4096&&pg<16;pg++)pe=(pe^page_versions[pg])*UINT64_C(0x100000001b3);
      for(unsigned pg=mb/4096;pg<(mb+msize+4095)/4096&&pg<16;pg++)pe=(pe^page_versions[pg])*UINT64_C(0x100000001b3);
      pe=(pe^page_versions[24])*UINT64_C(0x100000001b3);}
     uint64_t gk[5]={uint64_t(bg)|uint64_t(mode)<<8|uint64_t(cnt)<<16,uint64_t(uint32_t(x0))|uint64_t(uint32_t(x1))<<32,uint64_t(uint32_t(y0))|uint64_t(uint32_t(y1))<<32,pe,0};const uint64_t gkey=nimbus_agb_context_hash(gk);
     // Raster effects that alternate BGxCNT per line split the lines into many groups with few distinct keys: each key once per frame.
     if(std::find(frame_groups.begin(),frame_groups.end(),gkey)!=frame_groups.end())return;frame_groups.push_back(gkey);
     auto& groups=cache->state_->bg_groups;auto found=groups.find(gkey);if(found!=groups.end()){assets.insert(assets.end(),found->second.tiles.begin(),found->second.tiles.end());return;}gmemo=&groups[gkey];}
    // Each cell's tile hash is looked up once for the group (it is a neighbour of four others), not five times per cell.
    const int gw=x1-x0+3,gh=y1-y0+3;std::vector<uint64_t> hc(size_t(gw)*size_t(gh),0);
    auto cell_hash=[&](int x,int y){uint64_t& v=hc[size_t(y-y0+1)*size_t(gw)+size_t(x-x0+1)];if(!v){Cell c=cell(x,y);v=hash(c.off,c.pal,c.c256,c.flips);if(!v)v=1;}return v;};
    for(int y=y0;y<=y1;y++)for(int x=x0;x<=x1;x++){
     const uint32_t slot=(text?0u:0x40000000u)|(bg<<24)|((unsigned(y)&(h-1))<<8)|(unsigned(x)&(w-1));
     if(slot_cache){auto found=bg_slots.find(slot);if(found!=bg_slots.end()){if(found->second)assets.emplace_back(slot,found->second);continue;}}
     Cell c=cell(x,y);uint64_t keys[5]={cell_hash(x,y),cell_hash(x,y-1),cell_hash(x,y+1),cell_hash(x-1,y),cell_hash(x+1,y)};
     resolve(slot,c.off,c.pal,c.c256,false,nimbus_agb_context_hash(keys),c.flips);
    }
    if(gmemo)gmemo->tiles.assign(assets.begin()+std::ptrdiff_t(gstart),assets.end());};
   for(unsigned l=0;l<s.line_count;l++){
    const uint8_t* lio=io_at(nio>1?l:0);const unsigned ldc=r16(lio),lmode=ldc&7;const unsigned line=s.first_line+l;
    if(!(ldc&(0x100u<<bg))||lmode>=3||(lmode==1&&bg==3)||(lmode==2&&bg<2)){continue;}
    const unsigned cnt=r16(lio+8+bg*2);const bool text=lmode==0||(lmode==1&&bg<2);
    if(g.any&&(g.cnt!=cnt||g.mode!=lmode)){resolve_group(g);g=Group{};}
    g.cnt=cnt;g.mode=lmode;
    unsigned ly=line;if(cnt&64){const unsigned my=((r16(lio+0x4c)>>4)&15)+1;ly-=ly%my;}
    int lx0,lx1,ly0,ly1;
    if(text){const unsigned sx=r16(lio+0x10+bg*4)&511,sy=r16(lio+0x12+bg*4)&511;lx0=int(sx/8);lx1=int((sx+239)/8);ly0=ly1=int((sy+ly)/8);}
    else{
     const unsigned r=bg==2?0x20:0x30;const int a=int16_t(r16(lio+r)),b=int16_t(r16(lio+r+2)),c=int16_t(r16(lio+r+4)),d=int16_t(r16(lio+r+6));
     auto ref=[&](unsigned at){uint32_t v=r16(lio+at)|(uint32_t(r16(lio+at+2))<<16);v&=0xfffffff;return v&0x8000000?int64_t(v)-0x10000000:int64_t(v);};
     lx0=INT32_MAX;lx1=INT32_MIN;ly0=INT32_MAX;ly1=INT32_MIN;
     for(unsigned k=0;k<2;k++){int x=k?239:0,y=int(ly);int xx=int(std::floor(double(int64_t(a)*x+int64_t(b)*y+ref(r+8))/2048.)),yy=int(std::floor(double(int64_t(c)*x+int64_t(d)*y+ref(r+12))/2048.));lx0=std::min(lx0,xx);lx1=std::max(lx1,xx);ly0=std::min(ly0,yy);ly1=std::max(ly1,yy);}
    }
    if(!g.any){g.x0=lx0;g.x1=lx1;g.y0=ly0;g.y1=ly1;g.any=true;}else{g.x0=std::min(g.x0,lx0);g.x1=std::max(g.x1,lx1);g.y0=std::min(g.y0,ly0);g.y1=std::max(g.y1,ly1);}
    if(nio==1&&l==0){ // one register set for the span: the rows of every line at once
     if(text){const unsigned sy=r16(lio+0x12+bg*4)&511;unsigned last=s.first_line+s.line_count-1,first=s.first_line;if(cnt&64){const unsigned my=((r16(lio+0x4c)>>4)&15)+1;first-=first%my;last-=last%my;}g.y0=int((sy+first)/8);g.y1=int((sy+last)/8);}
     else{const unsigned r=bg==2?0x20:0x30;const int a=int16_t(r16(lio+r)),b=int16_t(r16(lio+r+2)),c=int16_t(r16(lio+r+4)),d=int16_t(r16(lio+r+6));
      auto ref=[&](unsigned at){uint32_t v=r16(lio+at)|(uint32_t(r16(lio+at+2))<<16);v&=0xfffffff;return v&0x8000000?int64_t(v)-0x10000000:int64_t(v);};
      unsigned last=s.first_line+s.line_count-1,first=s.first_line;if(cnt&64){const unsigned my=((r16(lio+0x4c)>>4)&15)+1;first-=first%my;last-=last%my;}
      for(unsigned k=0;k<4;k++){int x=k&1?239:0,y=int(k&2?last:first);int xx=int(std::floor(double(int64_t(a)*x+int64_t(b)*y+ref(r+8))/2048.)),yy=int(std::floor(double(int64_t(c)*x+int64_t(d)*y+ref(r+12))/2048.));g.x0=std::min(g.x0,xx);g.x1=std::max(g.x1,xx);g.y0=std::min(g.y0,yy);g.y1=std::max(g.y1,yy);}}
     break;}
   }
   resolve_group(g);
  }
  NimbusAgbObject objects[128];const size_t n=nimbus_agb_decode_objects(s.oam,1024,uint16_t(dc),objects,128);
  const uint8_t empty_indices[32]={0};NimbusAgbTileKey empty{0,0,0,0,empty_indices,s.palette,0,0,0};const uint64_t empty_hash=nimbus_agb_tile_hash(&empty,0);
  CAP_MARK(1)
  auto& object_cache=cache->state_->objects;const bool whole_span=s.first_line==0&&s.line_count==160;
  for(size_t i=0;i<n&&i<128;i++){
   auto& o=objects[i];if(o.y+o.bounds_height<=s.first_line||o.y>=s.first_line+s.line_count)continue;
   // Full-frame spans: the object's tile list is cached by its attributes (position stripped) for the VRAM+palette epoch.
   uint64_t okey=0;AgbSceneCaptureCache::State::ObjectMaterials* memo=nullptr;
   if(slot_cache&&whole_span){const uint8_t* a=s.oam+o.index*8;okey=uint64_t(o.index)<<48|uint64_t(r16(a)&0xff00u)<<32|uint64_t(r16(a+2)&0xfe00u)<<16|r16(a+4)|uint64_t(dc&64u)<<60;
    auto found=object_cache.find(okey);if(found!=object_cache.end()){for(auto& [slot,image]:found->second.tiles)assets.emplace_back(slot,image);continue;}
    memo=&object_cache[okey];}
   auto object_hash=[&](int x,int y){if(x<0||y<0||x>=o.width/8||y>=o.height/8)return empty_hash;unsigned off=nimbus_agb_object_tile(&o,unsigned(x),unsigned(y));return off==UINT32_MAX?empty_hash:hash(off,256+(o.colors256?0:o.palette*16),o.colors256,0);};
   // A plain object only shows the tile rows that cross the span's lines; an affine object samples any of its tiles.
   unsigned ty0=0,ty1=o.height/8;if(!o.affine){const int top=int(s.first_line)-int(o.y),bottom=int(s.first_line+s.line_count-1)-int(o.y);const int oy0=o.flip_y?int(o.height)-1-bottom:top,oy1=o.flip_y?int(o.height)-1-top:bottom;ty0=unsigned(std::max(0,oy0))/8;ty1=std::min(ty1,unsigned(std::max(0,oy1))/8+1);}
   for(unsigned y=ty0;y<ty1;y++)for(unsigned x=0;x<o.width/8;x++){
    const uint32_t slot=0x80000000u|(unsigned(o.index)<<16)|(y<<8)|x;
    if(slot_cache){auto found=slots.find(slot);if(found!=slots.end()){if(found->second){assets.emplace_back(slot,found->second);if(memo)memo->tiles.emplace_back(slot,found->second);}continue;}}
    const unsigned off=nimbus_agb_object_tile(&o,x,y);if(off==UINT32_MAX){if(slot_cache)slots.emplace(slot,nullptr);continue;}
    uint64_t keys[5]={object_hash(int(x),int(y)),object_hash(int(x),int(y)-1),object_hash(int(x),int(y)+1),object_hash(int(x)-1,int(y)),object_hash(int(x)+1,int(y))};
    resolve(slot,off,256+(o.colors256?0:o.palette*16),o.colors256,true,nimbus_agb_context_hash(keys),0);
    if(memo){auto it=slots.find(slot);if(it!=slots.end()&&it->second)memo->tiles.emplace_back(slot,it->second);}
   }
  }
 }
 std::sort(assets.begin(),assets.end(),[](const auto& a,const auto& b){return a.first<b.first;});assets.erase(std::unique(assets.begin(),assets.end(),[](const auto& a,const auto& b){return a.first==b.first;}),assets.end());
 CAP_MARK(2)
 // Native OAM spatial geometry bins are shared across unchanged OAM epochs.
 p->words[10]=unsigned(p->words.size());const auto& bins=cache->object_bins(s.oam,r16(s.io),16+0x60/4*nio);p->words.insert(p->words.end(),bins.begin(),bins.end());
 CAP_MARK(3)
 p->words[13]=2;p->words[4]=unsigned(assets.size());p->words[5]=unsigned(p->words.size());p->words.resize(p->words.size()+assets.size()*4);
 size_t i=0;for(auto& [key,asset]:assets){const size_t at=p->words[5]+i++*4;p->words[at]=key;p->words[at+1]=unsigned(p->materials.size());p->words[at+2]=asset->width;p->materials.push_back(asset);}
 CAP_MARK(4)
 if(g_cap_prof&&++g_capn>=120){std::fprintf(stderr,"[agb-prof] capture sections per call: memory %.3f ms, palette+cfg %.3f ms, backgrounds %.3f ms, objects %.3f ms, bins %.3f ms, table %.3f ms (objects cached %zu, bg slots %zu, bg groups %zu, group calls/frame %u, in groups %.3f ms)\n",g_cap[0]/g_capn,g_cap[5]/g_capn,g_cap[1]/g_capn,g_cap[2]/g_capn,g_cap[3]/g_capn,g_cap[4]/g_capn,cache->state_->objects.size(),cache->state_->bg_slots.size(),cache->state_->bg_groups.size(),g_group_calls/120,g_cap_group/120);for(auto& v:g_cap)v=0;g_capn=0;g_group_calls=0;g_cap_group=0;}
 return p;
}
AgbCompositor::AgbCompositor()=default;
AgbCompositor::AgbCompositor(AgbGpuTarget gpu):gpu_(std::move(gpu)){}
AgbCompositor::~AgbCompositor()=default;
void AgbCompositor::reset(){layers_.reset();target_={};next_line_=0;tick_=0;}
void AgbCompositor::cpu_profile(bool on){AgbNativeLayers::cpu_profile(on);}
void AgbCompositor::prepare(){if(!layers_)layers_=std::make_unique<AgbNativeLayers>(gpu_);layers_->prepare();}
size_t AgbCompositor::resident_material_words()const{return layers_?layers_->resident_material_words():0;}
bool AgbCompositor::read_times(double ms[5]){return layers_&&layers_->read_times(ms);}
const wgpu::Buffer& AgbCompositor::gpu_times()const{static const wgpu::Buffer empty;return layers_?layers_->gpu_times():empty;}
// HUD 2.0 (dev only): NIMBUS_AGB_FRAME_DUMP=N or A-B/S (completed frames A..B every S, counted from 1) writes the presented GBA frame
// (240*scale x 160*scale, RGBA8, raw rows) to NIMBUS_AGB_FRAME_DUMP_PATH (may hold %ld = frame number). Unset: one getenv, then nothing.
static void agb_frame_dump(const aurora::webgpu::TextureWithSampler& t,const AgbGpuTarget& gpu){
 static long from=-2,to=-1,step=1,n=0;
 if(from==-2){from=-1;if(const char* e=NIMBUS_DEVENV("NIMBUS_AGB_FRAME_DUMP");e&&*e){char* q;from=std::strtol(e,&q,10);to=from;if(*q=='-')to=std::strtol(q+1,&q,10);if(*q=='/')step=std::max(1L,std::strtol(q+1,&q,10));}}
 if(from<0||!t.texture)return;n++;if(n<from||n>to||(n-from)%step)return;
 const wgpu::Device& g_device=gpu.device?gpu.device:aurora::webgpu::g_device;const wgpu::Queue& g_queue=gpu.queue?gpu.queue:aurora::webgpu::g_queue;
 const wgpu::Instance& g_instance=gpu.instance?gpu.instance:aurora::webgpu::g_instance;const unsigned w=t.size.width,h=t.size.height,row=(w*4+255)&~255u;
 const wgpu::BufferDescriptor bd{.label="Native GBA frame dump (dev)",.usage=wgpu::BufferUsage::CopyDst|wgpu::BufferUsage::MapRead,.size=uint64_t(row)*h};auto buf=g_device.CreateBuffer(&bd);auto enc=g_device.CreateCommandEncoder();
 const wgpu::TexelCopyTextureInfo src{.texture=t.texture};const wgpu::TexelCopyBufferInfo dst{.layout={.bytesPerRow=row,.rowsPerImage=h},.buffer=buf};const wgpu::Extent3D ext{w,h,1};enc.CopyTextureToBuffer(&src,&dst,&ext);auto cb=enc.Finish();g_queue.Submit(1,&cb);
 bool ok=false;auto fut=buf.MapAsync(wgpu::MapMode::Read,0,uint64_t(row)*h,wgpu::CallbackMode::WaitAnyOnly,[&](wgpu::MapAsyncStatus s,wgpu::StringView){ok=s==wgpu::MapAsyncStatus::Success;});
 if(g_instance.WaitAny(fut,10000000000ull)!=wgpu::WaitStatus::Success||!ok){std::fprintf(stderr,"[agb] frame %ld dump failed\n",n);return;}
 const char* pat=NIMBUS_DEVENV("NIMBUS_AGB_FRAME_DUMP_PATH");char path[1024];std::snprintf(path,sizeof path,pat&&*pat?pat:"agb-frame-%ld.rgba",n);
 const auto* p=static_cast<const uint8_t*>(buf.GetConstMappedRange());
 if(FILE* f=std::fopen(path,"wb")){for(unsigned r=0;r<h;r++)std::fwrite(p+size_t(r)*row,1,size_t(w)*4,f);std::fclose(f);std::fprintf(stderr,"[agb] frame %ld dumped: %ux%u\n",n,w,h);}
 buf.Unmap();
}
bool AgbCompositor::render(const AgbGpuScene& scene,unsigned scale,unsigned cel,bool ink,bool hd){
 if(scene.first!=0&&(scene.first!=next_line_||scene.tick<tick_))return false;
 if(!layers_)layers_=std::make_unique<AgbNativeLayers>(gpu_);
 if(!layers_->render(scene,scale,cel,ink,hd,profile_))return false;
 target_=layers_->picture();next_line_=scene.first+scene.count;tick_=scene.tick;
 if(next_line_==160)agb_frame_dump(target_,gpu_);   // HUD 2.0 dev hook (no-op unless NIMBUS_AGB_FRAME_DUMP is set)
 return true;
}
}
// AOT precompile (plan step 6): the GBA layers' entry in the registry (include/nimbus/precompile_registry.hpp).
namespace nimbus::sagas::agb::precompile {
void build_boot_set(void* front_end) { static_cast<nimbus::sagas::AgbCompositor*>(front_end)->prepare(); }
}  // namespace nimbus::sagas::agb::precompile
