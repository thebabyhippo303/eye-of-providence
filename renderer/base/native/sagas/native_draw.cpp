#include <xxhash.h>
#include "../../include/nimbus/dev_env.hpp"   // 2.2 NOPROF: dev / capture / profiling switches, NULL in a final release renderer
#include <memory>
#include <unordered_map>
// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#include "native_draw.hpp"
#include "nimbus/gxcore/gpu_decode.hpp"
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <algorithm>
#include <stdexcept>
namespace nimbus::sagas {
namespace ar=aurora_recomp;
namespace {
using Clock=std::chrono::steady_clock;
std::uint64_t ns(Clock::duration d){return std::chrono::duration_cast<std::chrono::nanoseconds>(d).count();}
constexpr std::size_t max_bytes=32u*1024u*1024u;
template<class Bytes>bool copy_bytes(Bytes& out,const void* ptr,std::size_t size,std::size_t available,std::size_t& total){
 if(!ptr||!size||size>available||size>max_bytes-total)return false;
 auto* p=static_cast<const std::uint8_t*>(ptr);out.assign(p,p+size);total+=size;return true;
}
}
std::unique_ptr<NativeDraw> NativeDraw::capture(const gxcore::GxCoreState& state,const ar::ConsumedDraw& draw,const DrawHistory* history){
 if(!draw.vertex_count||draw.vertex_count>65535||!draw.vertex_size||draw.array_input_count>16||
    std::uint64_t(draw.vertex_count)*draw.vertex_size!=draw.vertex_payload.size()||draw.vertex_payload.size()>4u*1024u*1024u)return {};
 try{
 auto job=std::unique_ptr<NativeDraw>(new NativeDraw);job->state_=state;job->draw_=draw;if(history)job->history_=*history;job->bytes_=draw.vertex_payload.size();
 // Unused slots may contain caller pointers too: zero them before publication.
 for(auto& a:job->draw_.arrays){a.host_data=nullptr;a.host_available=0;}
 // Match the planner's primary selection and conservatively include all declared
 // indirect stages. A stale binding in an unused slot is not a draw dependency.
 const ar::ConsumedTexture* primary=&draw.texture;unsigned used=0;
 if(state.bp_written(0xc0)){
  const unsigned stages=std::min<unsigned>(((state.bp_value(0)>>10)&15u)+1u,gxcore::kMaxTevStages);bool selected=false;
  for(unsigned n=0;n<stages;n++){
   const auto order=state.bp_value(0x28+n/2);const unsigned shift=(n&1u)?12u:0u;
   if((order>>(shift+6))&1u){const unsigned slot=(order>>shift)&7u;used|=1u<<slot;
    if(!selected&&draw.textures[slot].valid){primary=&draw.textures[slot];selected=true;}}
  }
  const unsigned indirect=std::min<unsigned>((state.bp_value(0)>>16)&7u,4);
  for(unsigned i=0;i<indirect;i++)used|=1u<<((state.bp_value(0x27)>>(6*i))&7u);
 }

 auto texture=[&](ar::ConsumedTexture& dst,const ar::ConsumedTexture& src,unsigned slot){
  dst.host_data=nullptr;dst.host_available=0;dst.tlut_host_data=nullptr;dst.tlut_host_available=0;
  if(!src.valid)return true;
  if(!src.resolved||!src.width||!src.height||src.width>16384||src.height>16384||!src.host_data||!src.size||src.size>src.host_available)return false;
  if(src.has_tlut&&(!src.tlut_host_data||!src.tlut_entries||std::uint64_t(src.tlut_entries)*2>src.tlut_host_available))return false;
  // Reuse an identical source span already owned by this draw. In particular,
  // the primary image normally aliases one of the texmap bindings.
  for(unsigned previous=0;previous<slot;previous++){
   const auto& original=draw.textures[previous];const auto& owned=job->draw_.textures[previous];
   if(!owned.valid||!owned.host_data||original.host_data!=src.host_data||original.size!=src.size||original.has_tlut!=src.has_tlut)continue;
   if(src.has_tlut&&(original.tlut_host_data!=src.tlut_host_data||original.tlut_entries!=src.tlut_entries))continue;
   dst.host_data=owned.host_data;dst.host_available=src.size;dst.tlut_host_data=owned.tlut_host_data;dst.tlut_host_available=owned.tlut_host_available;return true;
  }
  if(!copy_bytes(job->textures_[slot],src.host_data,src.size,src.host_available,job->bytes_))return false;
  dst.host_data=job->textures_[slot].data();dst.host_available=src.size;
  if(src.has_tlut){auto size=std::uint64_t(src.tlut_entries)*2;
   if(size>max_bytes||!copy_bytes(job->palettes_[slot],src.tlut_host_data,size,src.tlut_host_available,job->bytes_))return false;
   dst.tlut_host_data=job->palettes_[slot].data();dst.tlut_host_available=size;
  }
  return true;
 };
 for(unsigned i=0;i<8;i++){
  if(!(used&(1u<<i))){job->draw_.textures[i]={};continue;}
  if(!texture(job->draw_.textures[i],draw.textures[i],i))return {};
 }
 job->draw_.texture=*primary;
 if(!texture(job->draw_.texture,*primary,8))return {};
 unsigned attrs=0;
 for(unsigned i=0;i<draw.array_input_count;i++){
  auto& a=job->draw_.arrays[i];const auto& src=draw.arrays[i];
  if(src.attr>=16||(attrs&(1u<<src.attr))||!src.resolved||!src.stride||
     !copy_bytes(job->arrays_[i],src.host_data,src.span_size,src.host_available,job->bytes_))return {};
  attrs|=1u<<src.attr;a.host_data=job->arrays_[i].data();a.host_available=src.span_size;
 }
 return job;
 }catch(...){return {};}
}
gxcore::DrawPlan NativeDraw::build(gxcore::GapCounters& counters,gxcore::CarriedNbt& attrs,gxcore::ZFreezePlane& slope){if(history_){attrs=history_->attrs;slope=history_->slope;}return state_.build_draw_plan(draw_,counters,{&attrs,&slope});}
namespace {
// Texel bytes are copied once per distinct texture instead of once per batch. Batches reuse a cached copy while the
// texture's memory still matches, compared by a full hash of every byte. Large textures used to be compared by 256
// sampled 8-byte words: a change between the samples kept a stale copy, so the result depended on the cache's history -
// and with a cache per thread (v5p: the GX thread's own while it helps at syncs) on which thread captured the batch.
std::uint64_t mix(std::uint64_t h,std::uint64_t v){h^=v*0x9E3779B97F4A7C15ull;h=(h^(h>>29))*0xBF58476D1CE4E5B9ull;return h^(h>>32);}
std::uint64_t hash_bytes(const std::uint8_t* p,std::size_t n){
 return XXH3_64bits(p,n)|1;  // never 0 (0 means "not hashed")
}

}
std::shared_ptr<const std::vector<std::uint8_t>> TexelCache::get(const void* ptr,std::size_t n,std::uint64_t& hash,std::uint64_t epoch){
 const auto* p=static_cast<const std::uint8_t*>(ptr);auto& e=map_[mix(reinterpret_cast<std::uintptr_t>(ptr),n)];e.last_use=++clock_;
 if(epoch&&e.epoch==epoch&&e.ptr==ptr&&e.bytes&&e.bytes->size()==n){hash=e.hash;return e.bytes;}  // checked in this epoch
 // Guest pages under write tracking: nothing written since the last check, so the bytes are the ones hashed then.
 if(epoch&&e.watch&&e.ptr==ptr&&e.bytes&&e.bytes->size()==n&&gxcore::gpu_mirror_same(ptr,n,e.watch)){e.epoch=epoch;hash=e.hash;return e.bytes;}
 e.watch=epoch?gxcore::gpu_mirror_watch(ptr,n):0u;  // before the read: a write during it shows at the next check
 const std::uint64_t check=hash_bytes(p,n);e.epoch=epoch;e.ptr=ptr;
 if(!e.bytes||e.bytes->size()!=n||e.check!=check){
  if(e.bytes)bytes_-=e.bytes->size();
  e.bytes=std::make_shared<const std::vector<std::uint8_t>>(p,p+n);e.check=check;e.hash=check;bytes_+=n;
  if(bytes_>(96u<<20)||map_.size()>4096){  // evict the older half
   std::vector<std::uint64_t> uses;uses.reserve(map_.size());for(auto& [k,v]:map_)uses.push_back(v.last_use);
   std::nth_element(uses.begin(),uses.begin()+uses.size()/2,uses.end());const std::uint64_t cut=uses[uses.size()/2];
   for(auto it=map_.begin();it!=map_.end();)if(it->second.last_use<cut){bytes_-=it->second.bytes?it->second.bytes->size():0;it=map_.erase(it);}else ++it;
  }
 }
 hash=e.hash;return e.bytes;
}
std::optional<PreparedDraw> PreparedDraw::capture(gxcore::DrawPlan&& plan,TexelCache& texels,bool defer_textures,PlanPool* pool){
 if(!plan.ok)return {};
 try{
  std::unique_ptr<gxcore::DrawPlan> recycled=pool?pool->take():nullptr;
  if(recycled){  // keep the recycled buffers' capacity when the plan brings none (F1 state-only plans: the decode
   // thread fills vertices/indices later)
   gxcore::PlanVertices v;gxcore::PlanIndices ix;v.swap(recycled->vertices);ix.swap(recycled->indices);
   *recycled=std::move(plan);
   if(recycled->vertices.empty()){v.clear();recycled->vertices.swap(v);}
   if(recycled->indices.empty()){ix.clear();recycled->indices.swap(ix);}
  }
  return retain_resources(recycled?PreparedDraw(std::move(recycled)):PreparedDraw(std::move(plan)),texels,defer_textures);
 }catch(...){return {};}
}
std::optional<PreparedDraw> PreparedDraw::capture(std::unique_ptr<gxcore::DrawPlan>&& plan,TexelCache& texels,bool defer_textures){
 if(!plan||!plan->ok)return {};
 try{return retain_resources(PreparedDraw(std::move(plan)),texels,defer_textures);}catch(...){return {};}
}
// The texture / palette bytes a captured plan points at, owned by the batch (shared texel cache entries).
std::optional<PreparedDraw> PreparedDraw::retain_resources(PreparedDraw owned,TexelCache& texels,bool defer_textures){
 try{
  owned.plan_resources_=std::allocate_shared<PlanResources>(ArenaAllocator<PlanResources>{});
  struct Span {const void* source=nullptr;std::size_t size=0;const void* owned=nullptr;};
  std::array<Span,18> spans{};unsigned span_count=0;
  auto retain=[&](const void*& pointer,std::size_t size,std::size_t available,ArenaBytes& storage){
   if(!pointer||!size||size>available)return false;
   for(unsigned i=0;i<span_count;i++)if(spans[i].source==pointer&&spans[i].size==size){pointer=spans[i].owned;return true;}
   const void* source=pointer;
   if(!copy_bytes(storage,pointer,size,available,owned.resource_bytes_))return false;
   pointer=storage.data();spans[span_count++]={source,size,pointer};return true;
  };
  auto& p=*owned.plan_;
  // Guest RAM may wait for the decode thread (defer_textures). Bytes the front end lent (host_serial: a TMEM preload) are
  // gone by then, and their address may hold another texture: they are copied now, and capture_textures() leaves them.
  const auto capture=[&](gxcore::PlanTexture& t,unsigned slot){
   if(defer_textures&&t.host_serial==0)return;
   auto bytes=texels.get(t.data,t.size,t.content_hash);t.data=bytes->data();t.available=t.size;
   if(defer_textures)owned.tex_owned_[slot]=std::move(bytes);else owned.plan_resources_->shared.push_back(std::move(bytes));
  };
  for(unsigned i=0;i<8;i++){
   auto& t=p.textures[i];
   if(!t.valid||!(p.texmap_mask&(1u<<i))){t.data=nullptr;t.available=0;t.tlut_data=nullptr;t.tlut_available=0;continue;}
   if(!t.data||!t.size||t.size>t.available)return {};
   capture(t,i);
   if(t.has_tlut){if(!retain(t.tlut_data,std::size_t(t.tlut_entries)*2,t.tlut_available,owned.plan_resources_->palettes[i]))return {};t.tlut_available=t.tlut_entries*2;}
  }
  if(p.primary.valid){
   if(!p.primary.data||!p.primary.size||p.primary.size>p.primary.available)return {};
   capture(p.primary,8);
   if(p.primary.has_tlut){if(!retain(p.primary.tlut_data,std::size_t(p.primary.tlut_entries)*2,p.primary.tlut_available,owned.plan_resources_->palettes[8]))return {};p.primary.tlut_available=p.primary.tlut_entries*2;}
  }else{p.primary.data=nullptr;p.primary.available=0;p.primary.tlut_data=nullptr;p.primary.tlut_available=0;}
  owned.textures_deferred_=defer_textures;
  return owned;
 }catch(...){return {};}
}
// Decode thread: the deferred texel copies (and their content hashes) before the batch reaches the GPU thread. A texture
// that is owned already (retain_resources) stays as it is.
bool PreparedDraw::capture_textures(TexelCache& texels){
 if(!textures_deferred_)return true;
 textures_deferred_=false;
 try{
  auto& p=*plan_;
  for(unsigned i=0;i<8;i++){
   auto& t=p.textures[i];
   if(!t.valid||!(p.texmap_mask&(1u<<i))||!t.data||tex_owned_[i])continue;
   auto bytes=texels.get(t.data,t.size,t.content_hash,texel_epoch_);t.data=bytes->data();t.available=t.size;tex_owned_[i]=std::move(bytes);
  }
  if(p.primary.valid&&p.primary.data&&!tex_owned_[8]){auto bytes=texels.get(p.primary.data,p.primary.size,p.primary.content_hash,texel_epoch_);p.primary.data=bytes->data();p.primary.available=p.primary.size;tex_owned_[8]=std::move(bytes);}
  return true;
 }catch(...){return false;}
}
std::optional<PreparedDraw> PreparedDraw::header_copy(PlanPool* pool){
 if(!plan_||resources_||!plan_resources_||plan_->zslope_valid||!plan_->ok)return {};
 auto& src=*plan_;
 gxcore::PlanVertices v;gxcore::PlanIndices i;v.swap(src.vertices);i.swap(src.indices);
 std::unique_ptr<gxcore::DrawPlan> recycled=pool?pool->take():nullptr;
 if(recycled)*recycled=src;  // copy-assign: its emptied vertex/index buffers keep their capacity for this batch
 PreparedDraw out=recycled?PreparedDraw(std::move(recycled)):PreparedDraw(src,CopyTag{});  // the plan once, without geometry
 v.swap(src.vertices);i.swap(src.indices);
 out.plan_->vertex_count=0;out.plan_->gpu_decode.reset();out.plan_->pipeline.shader.litchan[0].matrix_palette=0;out.plan_->palette_slots=0;out.plan_->subdraws.clear();out.plan_->palette_rows.clear();  // a rebatch is never a palette batch
 out.plan_resources_=plan_resources_;out.textures_deferred_=textures_deferred_;out.tex_owned_=tex_owned_;out.texel_epoch_=texel_epoch_;
 return out;
}
bool PreparedDraw::try_append(const gxcore::DrawPlan& n,TexelCache& texels){
 auto& p=*plan_;
 std::size_t pending=0;for(const auto& pc:pieces_)if(pc.deferred)pending+=pc.geometry.index_pending;  // lazy indices still to come
 if(!n.ok||!p.ok||!n.vertex_count||p.vertex_count+n.vertex_count>65535||
    p.compact_vertices!=n.compact_vertices||p.vertex_stride!=n.vertex_stride||
    (pieces_.empty()&&p.vertices.size()*4!=std::size_t(p.vertex_count)*p.vertex_stride)||n.vertices.size()*4!=std::size_t(n.vertex_count)*n.vertex_stride||
    (p.indices.size()+pending)%3||n.indices.size()%3||p.scissor_rect_count>1||n.scissor_rect_count>1)return false;
 #define SAME(field) if(std::memcmp(&p.field,&n.field,sizeof(p.field))!=0)return false
 SAME(pipeline);SAME(constants);SAME(pixel_constants);SAME(viewport_valid);SAME(vertex_depth_range);SAME(viewport);SAME(viewport_offset);
 SAME(scissor_valid);SAME(scissor_rect_count);SAME(scissor_rects);SAME(primary.valid);SAME(texmap_mask);
 SAME(primary.sampler);SAME(samplers); // Other diagnostic fields are encoded in pipeline/constants.
 #undef SAME
 auto same_bytes=[](const void* a,const void* b,std::size_t size,std::size_t available){return a&&b&&size<=available&&std::memcmp(a,b,size)==0;};
 // Texels: the captured copy came from the texel cache, so compare through it
 // (sampled check for large textures, as at capture) instead of a full memcmp.
 auto same_texels=[&](const void* a,std::uint64_t a_hash,const void* b,std::size_t size,std::size_t available,bool same_copy){
  if(!a||!b||size>available)return false;
  if(a==b||same_copy)return true;  // the same guest bytes (a batch whose texels are captured later, on the decode thread), or one lent copy
  if(!a_hash||size<=4096)return std::memcmp(a,b,size)==0;
  std::uint64_t h=0;texels.get(b,size,h);return h==a_hash;};
 if(p.primary.valid){
  if(p.primary.address!=n.primary.address||p.primary.size!=n.primary.size||p.primary.format!=n.primary.format||p.primary.width!=n.primary.width||p.primary.height!=n.primary.height||p.primary.has_tlut!=n.primary.has_tlut||
     !same_texels(p.primary.data,p.primary.content_hash,n.primary.data,p.primary.size,n.primary.available,p.primary.host_serial&&p.primary.host_serial==n.primary.host_serial))return false;
  if(p.primary.has_tlut&&(p.primary.tlut_address!=n.primary.tlut_address||p.primary.tlut_format!=n.primary.tlut_format||p.primary.tlut_entries!=n.primary.tlut_entries||!same_bytes(p.primary.tlut_data,n.primary.tlut_data,std::size_t(p.primary.tlut_entries)*2,n.primary.tlut_available)))return false;
 }
 for(unsigned i=0;i<8;i++)if(p.texmap_mask&(1u<<i)){
  const auto& a=p.textures[i];const auto& b=n.textures[i];
  if(a.valid!=b.valid)return false;if(!a.valid)continue;
  if(a.address!=b.address||a.size!=b.size||a.format!=b.format||a.width!=b.width||a.height!=b.height||a.has_tlut!=b.has_tlut||std::memcmp(&a.sampler,&b.sampler,sizeof(a.sampler))||
     !same_texels(a.data,a.content_hash,b.data,a.size,b.available,a.host_serial&&a.host_serial==b.host_serial))return false;
  if(a.has_tlut&&(a.tlut_address!=b.tlut_address||a.tlut_format!=b.tlut_format||a.tlut_entries!=b.tlut_entries||!same_bytes(a.tlut_data,b.tlut_data,std::size_t(a.tlut_entries)*2,b.tlut_available)))return false;
 }
 for(auto index:n.indices)if(index>=n.vertex_count)return false;
 // Earlier draws' lazy indices go first, so the batch keeps draw order.
 for(auto& pc:pieces_)if(pc.deferred)gxcore::materialize_deferred_indices(p,pc.geometry);
 const auto bias=p.vertex_count;
 const auto verts=p.vertices.size()+n.vertices.size(),indices=p.indices.size()+n.indices.size();
 if(indices>p.indices.capacity())p.indices.reserve(std::max(indices,p.indices.capacity()*2));
 if(!pieces_.empty())pieces_.push_back(Piece{false,{},n.vertices});
 else{
  if(verts>p.vertices.capacity())p.vertices.reserve(std::max(verts,p.vertices.capacity()*2));
  p.vertices.insert(p.vertices.end(),n.vertices.begin(),n.vertices.end());
 }
 for(auto index:n.indices)p.indices.push_back(std::uint16_t(index+bias));
 p.vertex_count+=n.vertex_count;return true;
}
int PreparedDraw::palette_why()const{  // 0 = ready; else which condition fails (diagnostics)
 if(!plan_)return 1;if(resources_)return 2;if(pieces_.size()!=1)return 3;if(!pieces_[0].deferred)return 4;if(!plan_->ok)return 6;
 static const bool legacy=NIMBUS_DEVENV("SAGAS_DEFER_FIRST_PALETTE")&&NIMBUS_DEVENV("SAGAS_DEFER_FIRST_PALETTE")[0]=='0';
 if(legacy&&first_deferred_&&pieces_[0].geometry.draws.size()==1)return 3;  // the old batch had no deferred piece yet
 return 0;}
bool PreparedDraw::palette_ready()const{
 // A matrix-palette batch is one deferred piece: its draws' index ranges follow each other in plan.indices, in draw
 // order, after the indices of the batch's own decoded first draw (if it began as a full plan): those are slot 0.
 return palette_why()==0;}
namespace{
// SAGAS_GPU_DECODE=2: the shader's emulation of one piece against the CPU decode of it (plan vertices [first,
// first+count)); the first mismatches are printed with their job and word, a summary every 4096 pieces.
// GPU decode batches are recycled: a fresh batch grew its raw block from empty by reallocation every time, and each
// large block came back from the allocator as new pages to fault in (decode thread profile: malloc + page faults ~5%).
// The last reference (GX or GPU thread) hands the batch back cleared, with its buffers' capacity; the decode thread
// takes it for the next batch. Oversized buffers are released, and at most kSpareBatches are kept.
namespace{
// Recycled GPU decode batches, lock-free (MpmcRing: the GPU thread - or whichever drops a plan - gives, the decode
// thread takes); the shared_ptr control block comes from the taking thread's arena, so no heap free crosses threads.
struct GpuBatchPool{
 static constexpr std::size_t kKeepBytes=2u<<20;  // at most ~128 MB kept idle (typical batch: ~7 KB raw)
 MpmcRing<gxcore::GpuDecodeBatch*,64> spare;
 static GpuBatchPool& get(){static GpuBatchPool* pool=new GpuBatchPool;return *pool;}  // never destroyed: deleters may run at exit
 void give(gxcore::GpuDecodeBatch* b){
  if(b->raw.capacity()>kKeepBytes){delete b;return;}
  b->jobs.clear();b->formats.clear();b->arrays.clear();b->raw.clear();b->format_keys.clear();b->cpu_ranges.clear();b->cpu_ranges_valid=false;
  b->index_jobs.clear();b->index_cpu.clear();b->index_cpu_valid=false;
  b->vertex_count=0;b->stride=0;b->array_bytes=0;b->ext=nullptr;b->ext_size=b->ext_cap=0;b->ext_offset=0;b->arena.reset();
  if(!spare.try_push(b))delete b;}
 std::shared_ptr<gxcore::GpuDecodeBatch> take(){
  gxcore::GpuDecodeBatch* b=nullptr;
  if(!spare.try_pop(b))b=new gxcore::GpuDecodeBatch;
  return std::shared_ptr<gxcore::GpuDecodeBatch>(b,[](gxcore::GpuDecodeBatch* x){GpuBatchPool::get().give(x);},ArenaAllocator<char>{});}
};
}
void verify_gpu_decode(const gxcore::DrawPlan& p,const gxcore::GpuDecodeBatch& b,std::size_t first,std::uint32_t count){
 static std::uint64_t pieces=0,bad_pieces=0,bad_words=0,printed=0;
 const std::size_t sw=p.vertex_stride/4u;std::vector<std::uint32_t> emu(p.vertices.size(),0xDEADBEEFu);
 gxcore::gpu_decode_emulate(b,emu.data());
 const auto* cpu=reinterpret_cast<const std::uint32_t*>(p.vertices.data());
 std::uint64_t bad=0;
 for(std::size_t w=first*sw;w<(first+count)*sw&&w<emu.size();w++)if(emu[w]!=cpu[w]){
  if(++bad<=2&&printed<40){printed++;const std::size_t v=w/sw;std::uint32_t job=0;
   for(std::size_t j=0;j+gxcore::kGpuJobWords<=b.jobs.size();j+=gxcore::kGpuJobWords)if(b.jobs[j+6]<=v)job=static_cast<std::uint32_t>(j/gxcore::kGpuJobWords);
   const std::uint32_t* J=&b.jobs[job*gxcore::kGpuJobWords];const std::uint32_t* k=&b.format_keys[J[2]*5u];
   std::fprintf(stderr,"[gpu-decode] verify: vertex %zu (job %u, draw vertex %zu) word %zu of %zu: cpu %08x gpu %08x  vcd %08x %08x vat %08x %08x %08x stride %u\n",
     v,job,v-J[6],w%sw,sw,cpu[w],emu[w],k[0],k[1],k[2],k[3],k[4],p.vertex_stride);}
 }
 pieces++;if(bad){bad_pieces++;bad_words+=bad;}
 if((pieces&4095u)==0u)std::fprintf(stderr,"[gpu-decode] verify: %llu pieces, %llu differ (%llu words)\n",(unsigned long long)pieces,(unsigned long long)bad_pieces,(unsigned long long)bad_words);
}
// Verify mode, GPU index generation: the index jobs the piece would get (made on copies, before the CPU materialises
// its indices) run through the index pass's formula (gpu_index_emulate) against the CPU's indices.
gxcore::GpuDecodeBatch verify_index_jobs(const gxcore::DrawPlan& p,const gxcore::DeferredVertices& g){
 gxcore::GpuDecodeBatch b;gxcore::DeferredVertices dv;dv.draws=g.draws;dv.index_cursor=g.index_cursor;dv.index_pending=g.index_pending;
 gxcore::DrawPlan dp;dp.indices.resize(p.indices.size());gxcore::reserve_gpu_indices(dp,dv,b);return b;}
void verify_gpu_indices(const gxcore::DrawPlan& p,const gxcore::GpuDecodeBatch& b){
 static std::uint64_t pieces=0,bad_pieces=0,bad_indices=0,indices=0,printed=0;
 std::vector<std::uint16_t> emu(p.indices.size(),0xDEADu);gxcore::gpu_index_emulate(b,emu.data());
 std::uint64_t bad=0;
 for(std::size_t j=0;j+gxcore::kGpuIndexJobWords<=b.index_jobs.size();j+=gxcore::kGpuIndexJobWords){
  const std::uint32_t* J=&b.index_jobs[j];indices+=J[1];
  for(std::uint32_t k=0;k<J[1]&&J[0]+k<p.indices.size();k++)if(emu[J[0]+k]!=p.indices[J[0]+k]&&++bad<=2&&printed<40){printed++;
   std::fprintf(stderr,"[gpu-indices] verify: index %u of a draw (primitive %02x, %u vertices from %u, flat %u): cpu %u gpu %u\n",
     k,(J[2]>>16)&0xFFu,J[3],J[2]&0xFFFFu,(J[2]>>24)&1u,p.indices[J[0]+k],emu[J[0]+k]);}
 }
 pieces++;if(bad){bad_pieces++;bad_indices+=bad;}
 if((pieces&4095u)==0u)std::fprintf(stderr,"[gpu-indices] verify: %llu pieces (%llu indices), %llu differ (%llu indices)\n",(unsigned long long)pieces,(unsigned long long)indices,(unsigned long long)bad_pieces,(unsigned long long)bad_indices);
}
}  // namespace
bool PreparedDraw::finish(gxcore::DecodeScratch& scratch,bool allow_gpu){
 if(pieces_.empty())return true;
 auto& p=*plan_;
 const bool palette=p.pipeline.shader.litchan[0].matrix_palette!=0&&pieces_.size()==1&&pieces_[0].deferred;
 // GPU vertex decode: a deferred piece the GPU can take only copies the raw bytes its draws reference (before the
 // token ack, like the CPU decode it replaces) and reserves its vertex range; the CPU decoder handles the rest.
 const bool gpu=allow_gpu&&gxcore::gpu_decode_enabled()&&p.compact_vertices;
 const std::size_t stride_floats=p.vertex_stride/4u;
 // the CPU-filled vertex ranges (first, count) for the GPU thread's upload (GpuDecodeBatch::cpu_ranges): the plan's
 // first vertices, then every piece the GPU did not take; adjacent ranges merge
 std::uint32_t ranges[16];unsigned nranges=0;bool ranges_ok=stride_floats!=0;
 auto cpu_range=[&](std::size_t from,std::size_t to){
  if(!ranges_ok||to<=from)return;
  if(nranges&&std::size_t(ranges[nranges-2])+ranges[nranges-1]==from){ranges[nranges-1]+=std::uint32_t(to-from);return;}
  if(nranges==16){ranges_ok=false;return;}
  ranges[nranges++]=std::uint32_t(from);ranges[nranges++]=std::uint32_t(to-from);};
 if(stride_floats)cpu_range(0,p.vertices.size()/stride_floats);
 // GPU index generation: a GPU piece's lazy draws leave a hole in plan.indices for the index pass (index jobs in the
 // batch); the index ranges the CPU filled - the indices already there, then every piece's that the CPU materialised -
 // go with the batch so the GPU thread copies only those
 const bool gpu_indices=gpu&&gxcore::gpu_indices_enabled();
 std::uint32_t iranges[16];unsigned niranges=0;bool iranges_ok=true;
 auto index_range=[&](std::size_t from,std::size_t to){
  if(!iranges_ok||to<=from)return;
  if(niranges&&std::size_t(iranges[niranges-2])+iranges[niranges-1]==from){iranges[niranges-1]+=std::uint32_t(to-from);return;}
  if(niranges==16){iranges_ok=false;return;}
  iranges[niranges++]=std::uint32_t(from);iranges[niranges++]=std::uint32_t(to-from);};
 index_range(0,p.indices.size());
 auto materialize=[&](gxcore::DeferredVertices& g){const std::size_t i0=p.indices.size();gxcore::materialize_deferred_indices(p,g);index_range(i0,p.indices.size());};
 for(auto& piece:pieces_){
  const std::size_t v0=stride_floats?p.vertices.size()/stride_floats:0;
  if(piece.deferred){
   if(gpu&&stride_floats&&gxcore::gpu_decode_verify()){  // verify mode: the CPU decodes and draws; compare the shader's emulation
    const std::size_t first=p.vertices.size()/stride_floats;gxcore::GpuDecodeBatch b;
    const bool took=gxcore::append_gpu_decode(p,piece.geometry,static_cast<std::uint32_t>(first),b,scratch);
    const gxcore::GpuDecodeBatch ib=took&&gxcore::gpu_indices_enabled()?verify_index_jobs(p,piece.geometry):gxcore::GpuDecodeBatch{};
    materialize(piece.geometry);
    if(!gxcore::decode_deferred_vertices(p,piece.geometry,p.vertices,scratch))return false;
    if(took)verify_gpu_decode(p,b,first,piece.geometry.vertex_count);
    if(!ib.index_jobs.empty())verify_gpu_indices(p,ib);
    continue;}
   if(gpu&&stride_floats){
    if(!p.gpu_decode){p.gpu_decode=GpuBatchPool::get().take();gxcore::gpu_decode_arena_attach(*p.gpu_decode);}  // raw bytes straight into a decode arena when one is free
    const std::size_t first=p.vertices.size()/stride_floats;
    if(gxcore::append_gpu_decode(p,piece.geometry,static_cast<std::uint32_t>(first),*p.gpu_decode,scratch)){
     p.vertices.resize(p.vertices.size()+std::size_t(piece.geometry.vertex_count)*stride_floats);
     if(gpu_indices)gxcore::reserve_gpu_indices(p,piece.geometry,*p.gpu_decode);else materialize(piece.geometry);
     continue;}
   }
   materialize(piece.geometry);
   if(!gxcore::decode_deferred_vertices(p,piece.geometry,p.vertices,scratch))return false;}
  else p.vertices.insert(p.vertices.end(),piece.vertices.begin(),piece.vertices.end());
  if(stride_floats)cpu_range(v0,p.vertices.size()/stride_floats);  // a GPU piece continued above, so this one is the CPU's
 }
 if(p.gpu_decode){gxcore::gpu_decode_arena_done(*p.gpu_decode);
  if(p.gpu_decode->empty()){  // no piece went to the GPU: no index jobs either
   p.gpu_decode.reset();}}
 if(p.gpu_decode&&ranges_ok){p.gpu_decode->cpu_ranges.assign(ranges,ranges+nranges);p.gpu_decode->cpu_ranges_valid=true;}
 if(p.gpu_decode&&!p.gpu_decode->index_jobs.empty()&&iranges_ok){
  p.gpu_decode->index_cpu.assign(iranges,iranges+niranges);p.gpu_decode->index_cpu_valid=true;}
 return finish_palette(palette);
}
bool PreparedDraw::finish_palette(bool palette){
 auto& p=*plan_;
 if(palette){  // one index range per run of draws with the same palette slot
  p.subdraws.clear();
  auto count_of=[](const gxcore::DeferredVertices::Draw& d){return nimbus::aurora_recomp::topology_index_count(  // (inline: the out-of-line count was 6.7% of the decode thread)
     static_cast<nimbus::aurora_recomp::GxPrimitive>(d.primitive),static_cast<std::uint16_t>(d.vertex_count));};
  std::size_t deferred_total=0;for(const auto& d:pieces_[0].geometry.draws)deferred_total+=count_of(d);
  // indices before the deferred draws: the batch's first draw, decoded when it was planned in full (slot 0)
  std::uint32_t at=deferred_total<=p.indices.size()?static_cast<std::uint32_t>(p.indices.size()-deferred_total):0;
  if(at)p.subdraws.push_back({0,at,0});
  for(const auto& d:pieces_[0].geometry.draws){
   const std::uint32_t n=count_of(d);
   if(!p.subdraws.empty()&&p.subdraws.back().slot==d.slot)p.subdraws.back().index_count+=n;
   else p.subdraws.push_back({at,n,d.slot});
   at+=n;}
  if(at!=p.indices.size()){  // not the expected layout: draw it all with slot 0 rather than out of range
   static bool once=(std::fprintf(stderr,"[palette] index ranges %u != %zu indices; slot 0 for the batch\n",at,p.indices.size()),true);(void)once;
   p.subdraws.assign(1,{0,static_cast<std::uint32_t>(p.indices.size()),0});}
 }
 if(GeometryPool::on())for(auto& piece:pieces_)if(piece.deferred)GeometryPool::instance().give(piece.geometry);
 pieces_.clear();
 return p.vertices.size()*4==std::size_t(p.vertex_count)*p.vertex_stride;
}
// S1, phase 1 (decode thread, in stream order; the sync's ack waits only for this): every guest read the batch still
// needs. GPU pieces build their decode jobs now (array spans and streams copied into the batch's raw area or found
// resident in the GPU copy of guest RAM); CPU pieces copy their array spans into a buffer they own (S1b) and decode in
// complete(). Vertices are placed by complete() in piece order, so a GPU piece's first vertex is counted here.
bool PreparedDraw::snapshot(TexelCache& texels,gxcore::DecodeScratch& scratch){
 if(!capture_textures(texels))return false;
 if(pieces_.empty())return true;
 auto& p=*plan_;
 const bool gpu=gxcore::gpu_decode_enabled()&&p.compact_vertices;
 const std::size_t stride_floats=p.vertex_stride/4u;
 std::size_t vcur=stride_floats?p.vertices.size()/stride_floats:0;  // plan vertex where the next piece will start
 for(auto& piece:pieces_){
  if(!piece.deferred){piece.mode=kPieceOwned;vcur+=stride_floats?piece.vertices.size()/stride_floats:0;continue;}
  if(gpu&&stride_floats){
   if(!p.gpu_decode){p.gpu_decode=GpuBatchPool::get().take();gxcore::gpu_decode_arena_attach(*p.gpu_decode);}
   if(gxcore::append_gpu_decode(p,piece.geometry,static_cast<std::uint32_t>(vcur),*p.gpu_decode,scratch)){
    piece.mode=kPieceGpu;vcur+=piece.geometry.vertex_count;continue;}
  }
  if(gxcore::snapshot_deferred_arrays(piece.geometry,piece.snap,scratch))piece.mode=kPieceCpuSnap;
  else{  // spans that cannot be copied: decode now, before the ack, into the piece's own vertices
   piece.mode=kPieceCpuDone;piece.vertices.clear();
   if(!gxcore::decode_deferred_vertices(p,piece.geometry,piece.vertices,scratch))return false;}
  vcur+=piece.geometry.vertex_count;
 }
 if(p.gpu_decode){gxcore::gpu_decode_arena_done(*p.gpu_decode);if(p.gpu_decode->empty())p.gpu_decode.reset();}
 return true;
}
// S1, phase 2 (decode thread, after the ack may have happened): reads no guest RAM.
bool PreparedDraw::complete(gxcore::DecodeScratch& scratch){
 if(pieces_.empty())return true;
 auto& p=*plan_;
 const bool palette=p.pipeline.shader.litchan[0].matrix_palette!=0&&pieces_.size()==1&&pieces_[0].deferred;
 const std::size_t stride_floats=p.vertex_stride/4u;
 for(auto& piece:pieces_){
  if(piece.deferred)gxcore::materialize_deferred_indices(p,piece.geometry);
  switch(piece.mode){
   case kPieceGpu:p.vertices.resize(p.vertices.size()+std::size_t(piece.geometry.vertex_count)*stride_floats);break;
   case kPieceCpuSnap:if(!gxcore::decode_deferred_vertices(p,piece.geometry,p.vertices,scratch))return false;break;
   default:p.vertices.insert(p.vertices.end(),piece.vertices.begin(),piece.vertices.end());break;  // merged, or decoded in snapshot()
  }
 }
 return finish_palette(palette);
}
NativeDrawQueue::NativeDrawQueue(NativePlanSink& sink,std::size_t capacity):sink_(sink),capacity_(capacity){if(!capacity)throw std::invalid_argument("zero draw queue capacity");worker_=std::thread(&NativeDrawQueue::run,this);}
NativeDrawQueue::~NativeDrawQueue(){close();}
bool NativeDrawQueue::submit(std::unique_ptr<NativeDraw> draw,std::uint64_t* ticket){
 if(!draw)return false;
 std::unique_lock lock(mutex_);auto begin=Clock::now();writable_.wait(lock,[&]{return closing_||failed_||jobs_.size()<capacity_;});stats_.producer_wait_ns+=ns(Clock::now()-begin);
 if(closing_||failed_)return false;
 auto bytes=draw->bytes();try{jobs_.push_back({submitted_+1,std::move(draw)});}catch(...){return false;}
 ++submitted_;stats_.owned_bytes+=bytes;stats_.high_water=std::max(stats_.high_water,jobs_.size());if(ticket)*ticket=submitted_;lock.unlock();readable_.notify_one();return true;
}
bool NativeDrawQueue::wait(std::uint64_t ticket){std::unique_lock lock(mutex_);if(ticket>submitted_)return false;completed_.wait(lock,[&]{return failed_||finished_>=ticket;});return !failed_&&finished_>=ticket;}
bool NativeDrawQueue::drain(){std::uint64_t target;{std::lock_guard lock(mutex_);target=submitted_;}return wait(target);}
void NativeDrawQueue::close(){std::lock_guard join(join_mutex_);{std::lock_guard lock(mutex_);closing_=true;}readable_.notify_all();writable_.notify_all();if(worker_.joinable())worker_.join();}
NativeDrawQueue::Stats NativeDrawQueue::stats()const{std::lock_guard lock(mutex_);return stats_;}
void NativeDrawQueue::run(){
 gxcore::CarriedNbt attrs{};gxcore::ZFreezePlane slope{};gxcore::GapCounters counters{};
 for(;;){Job job;{std::unique_lock lock(mutex_);readable_.wait(lock,[&]{return closing_||!jobs_.empty();});if(jobs_.empty())return;job=std::move(jobs_.front());jobs_.pop_front();}writable_.notify_all();
 bool ok=false;std::uint64_t planning=0,submission=0;
 try{auto start=Clock::now();auto plan=job.draw->build(counters,attrs,slope);planning=ns(Clock::now()-start);start=Clock::now();ok=plan.ok&&sink_.submit_plan(PreparedDraw(std::move(plan),std::move(job.draw)));submission=ns(Clock::now()-start);}catch(...){ok=false;}
 {std::lock_guard lock(mutex_);stats_.planning_ns+=planning;stats_.submission_ns+=submission;if(ok){++stats_.draws;finished_=job.ticket;}else{failed_=true;closing_=true;jobs_.clear();}}
 completed_.notify_all();writable_.notify_all();if(!ok)return;
 }
}
}
