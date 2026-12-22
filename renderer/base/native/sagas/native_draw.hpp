// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <nimbus/gxcore/gxcore.hpp>
#include "../../include/nimbus/dev_env.hpp"   // 2.2 NOPROF: dev / capture / profiling switches, NULL in a final release renderer
#include "spsc_ring.hpp"
#include "thread_arena.hpp"
#include <array>
#include <cstdlib>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <optional>
#include <unordered_map>
#include <vector>

namespace nimbus::sagas {
// Owned copies of guest texel bytes, so batches share one copy per distinct texture. One cache per capturing
// thread, owned by the caller and passed explicitly (not thread_local).
class TexelCache {
public:
 // Owned bytes for (p,n) and their full hash.
 // epoch: the texel epoch the draw was queued in (Live::texel_epoch; 0 = none). An entry checked against guest memory
 // for a draw of the same epoch is handed out again without hashing: an epoch ends at every sync (draw-done / token
 // ack, the game's only way to learn the GPU is done with memory a queued draw reads) and at every present, so
 // within one the game may not rewrite texels a queued draw still reads, and those bytes cannot have changed.
 std::shared_ptr<const std::vector<std::uint8_t>> get(const void* ptr,std::size_t n,std::uint64_t& hash,std::uint64_t epoch=0);
private:
 struct Entry{std::uint32_t watch=0;/* gpu_mirror_watch stamp of the last check */std::uint64_t check=0,hash=0;std::shared_ptr<const std::vector<std::uint8_t>> bytes;std::uint64_t last_use=0,epoch=0;const void* ptr=nullptr;};
 std::unordered_map<std::uint64_t,Entry> map_;std::uint64_t clock_=0;std::size_t bytes_=0;
};
// Sizes of recent batches (GX thread, owned by the caller): a new batch's deferred geometry reserves this much once
// instead of growing its vectors draw by draw (several reallocations and copies per batch, ~450 batches a frame).
// A slowly decaying maximum, so one huge batch does not keep memory reserved for ever.
struct BatchSizeHint {
 std::size_t payload=0,draws=0,array_sets=0,indices=0;
 void learn(std::size_t p,std::size_t d,std::size_t a,std::size_t i){
  auto upd=[](std::size_t& h,std::size_t v){h=v>h?v:h-h/16;};upd(payload,p);upd(draws,d);upd(array_sets,a);upd(indices,i);}
};
// Recycled deferred-geometry buffers (a batch's deferred piece: raw vertex payload, draw records, array sets). The
// decode side gives them back once the batch is decoded and the GX thread takes them for its next batch, so the
// vectors keep their capacity: no allocation, growth copy or cross-thread free per batch (the draw records' growth
// copies were ~10% of defer_draw_geometry on the mini). Full or a very large buffer -> freed; empty -> fresh vectors.
// SAGAS_GEO_POOL=0 turns it off.
class GeometryPool {
public:
 static GeometryPool& instance(){static GeometryPool pool;return pool;}
 static bool on(){static const bool v=!(NIMBUS_DEVENV("SAGAS_GEO_POOL")&&NIMBUS_DEVENV("SAGAS_GEO_POOL")[0]=='0');return v;}
 // g's vectors <- recycled ones (cleared, capacity kept); its counters reset. False: none available (g untouched).
 // Lock-free (MpmcRing): the decode thread, S1c's GX help, decode helpers and the GPU thread give; the GX thread takes.
 bool take(gxcore::DeferredVertices& g){
  Entry r;if(!free_.try_pop(r))return false;
  g.payload.swap(r.payload);g.draws.swap(r.draws);g.array_sets.swap(r.array_sets);
  g.payload.clear();g.draws.clear();g.array_sets.clear();g.vertex_count=0;g.arrays_stamp=0;g.index_cursor=0;g.index_pending=0;return true;}
 // Keeps g's vectors for a later take (g is left with empty ones); a full pool frees them here.
 void give(gxcore::DeferredVertices& g){
  if(g.payload.capacity()>(1u<<20)||g.draws.capacity()>(1u<<15))return;
  Entry r;r.payload.swap(g.payload);r.draws.swap(g.draws);r.array_sets.swap(g.array_sets);free_.try_push(std::move(r));}
private:
 struct Entry{decltype(gxcore::DeferredVertices::payload) payload;decltype(gxcore::DeferredVertices::draws) draws;decltype(gxcore::DeferredVertices::array_sets) array_sets;};
 MpmcRing<Entry,256> free_;
};
// Recycled draw plans (7 KB each, plus vertex/index buffers whose capacity is kept): the GPU thread gives a plan
// back after submitting it, the GX thread takes one for its next batch. Single producer, single consumer, lock-free;
// full -> the plan is freed, empty -> a new one is allocated. Allocating fresh plans on the GX thread and freeing
// them on the GPU thread kept jemalloc in its slow path (~7% of the GX thread, page faults included).
class PlanPool {
public:
 std::unique_ptr<gxcore::DrawPlan> take(){
  const std::uint32_t t=tail_.load(std::memory_order_relaxed);if(t==head_.load(std::memory_order_acquire))return {};
  gxcore::DrawPlan* p=slots_[t&(kSlots-1)];tail_.store(t+1,std::memory_order_release);
  if(prefetch_on()&&t+1!=head_.load(std::memory_order_acquire))prefetch_write(slots_[(t+1)&(kSlots-1)]);
  return std::unique_ptr<gxcore::DrawPlan>(p);}
 void give(std::unique_ptr<gxcore::DrawPlan> p){
  const std::uint32_t h=head_.load(std::memory_order_relaxed);if(h-tail_.load(std::memory_order_acquire)>=kSlots)return;  // full: freed
  slots_[h&(kSlots-1)]=p.release();head_.store(h+1,std::memory_order_release);}
 ~PlanPool(){while(take()){}}
private:
 // A returned plan was last touched by the GPU thread, so its lines sit in that core's cache and the next take()'s
 // 7 KB header copy stalls on them (r33 GX profile: header_copy 11%). Warm the next slot while this batch is built.
 // SAGAS_PLAN_PREFETCH=0 turns it off.
 static bool prefetch_on(){static const bool on=!(NIMBUS_DEVENV("SAGAS_PLAN_PREFETCH")&&NIMBUS_DEVENV("SAGAS_PLAN_PREFETCH")[0]=='0');return on;}
 static void prefetch_write(const gxcore::DrawPlan* p){
  const char* b=reinterpret_cast<const char*>(p);
  for(std::size_t o=0;o<sizeof(gxcore::DrawPlan);o+=64){
#if defined(__x86_64__)
   asm volatile("prefetchw %0"::"m"(*(b+o)));
#else
   __builtin_prefetch(b+o,1,3);
#endif
  }}
 static constexpr std::uint32_t kSlots=128;
 gxcore::DrawPlan* slots_[kSlots]{};
 alignas(64) std::atomic<std::uint32_t> head_{0};alignas(64) std::atomic<std::uint32_t> tail_{0};
};
// Capture must run on the producer while its source spans are stable. The
// worker reads only these owned bytes, never a guest resolver or live RAM.
struct DrawHistory { gxcore::CarriedNbt attrs{}; gxcore::ZFreezePlane slope{}; };
class NativeDraw {
public:
 static std::unique_ptr<NativeDraw> capture(const gxcore::GxCoreState& state,
     const aurora_recomp::ConsumedDraw& draw,const DrawHistory* history=nullptr);
 NativeDraw(const NativeDraw&)=delete;
 NativeDraw& operator=(const NativeDraw&)=delete;
 gxcore::DrawPlan build(gxcore::GapCounters&,gxcore::CarriedNbt&,gxcore::ZFreezePlane&);
 std::size_t bytes()const{return bytes_;}
private:
 NativeDraw()=default;
 gxcore::GxCoreState state_;
 aurora_recomp::ConsumedDraw draw_;
 std::array<std::vector<std::uint8_t>,16> arrays_;
 std::array<std::vector<std::uint8_t>,9> textures_,palettes_;
 std::size_t bytes_=0;
 std::optional<DrawHistory> history_;
};
// A prepared plan retains every byte referenced by its texture/palette views.
// Move it across threads or keep it until GPU upload; no borrowed RAM survives.
class PreparedDraw {
public:
 // Native producer plans own geometry/constants already. Retain only texture
 // resources across the GPU queue; no guest arrays or GX state are cloned.
 // defer_textures: keep the guest texel pointers; capture_textures() copies them later on the decode thread, which
 // finishes before the GX thread acks a PE token / draw-done (the same rule that covers deferred vertex arrays).
 static std::optional<PreparedDraw> capture(gxcore::DrawPlan&& plan,TexelCache& texels,bool defer_textures=false,PlanPool* pool=nullptr);
 // F2: a plan already built in its heap slot (PlanningSink pooled observer) is kept as it is: no copy.
 static std::optional<PreparedDraw> capture(std::unique_ptr<gxcore::DrawPlan>&& plan,TexelCache& texels,bool defer_textures=false);
 bool capture_textures(TexelCache& texels);
 static std::optional<PreparedDraw> capture(const gxcore::DrawPlan& plan,TexelCache& texels){return capture(gxcore::DrawPlan(plan),texels);}
 bool try_append(const gxcore::DrawPlan& next,TexelCache& texels);
 // A new, empty batch with this one's pipeline, constants, textures and
 // samplers (texture bytes shared, not copied); no geometry. For a batch that
 // differs from this one only in its XF matrix rows (see Live rebatch).
 std::optional<PreparedDraw> header_copy(PlanPool* pool=nullptr);
 // GPU thread, after submitting: the plan for PlanPool::give (the batch is spent).
 std::unique_ptr<gxcore::DrawPlan> release_plan(){return std::move(plan_);}
 std::size_t owned_resource_bytes() const { return resource_bytes_; }
 PreparedDraw(PreparedDraw&&)=default;
 PreparedDraw& operator=(PreparedDraw&&)=default;
 const gxcore::DrawPlan& plan()const{return *plan_;}
 gxcore::DrawPlan& plan(){return *plan_;}
 // Deferred geometry appended after the last decoded vertices. finish() must
 // run (on the submission thread) before plan() vertices are used for upload.
 gxcore::DeferredVertices& deferred_tail(const BatchSizeHint* hint=nullptr){
  if(pieces_.empty()||!pieces_.back().deferred){
   pieces_.push_back(Piece{true,{},{}});
   if(GeometryPool::on())GeometryPool::instance().take(pieces_.back().geometry);
   if(hint){auto& g=pieces_.back().geometry;g.payload.reserve(hint->payload);g.draws.reserve(hint->draws);g.array_sets.reserve(hint->array_sets);
    plan_->indices.reserve(plan_->indices.size()+hint->indices);}
  }
  return pieces_.back().geometry;}
 // This batch's sizes into the hint (call when the batch is complete).
 void teach(BatchSizeHint& hint)const{
  std::size_t p=0,d=0,a=0;for(const auto& pc:pieces_)if(pc.deferred){p+=pc.geometry.payload.size();d+=pc.geometry.draws.size();a+=pc.geometry.array_sets.size();}
  hint.learn(p,d,a,plan_?plan_->indices.size():0);}
 // allow_gpu=false: every piece decoded on the CPU (S1c: the GX thread helping at a sync never touches the GPU
 // decode arenas, which need stream order on the decode thread).
 bool finish(gxcore::DecodeScratch& scratch,bool allow_gpu=true);
 // S1c (sync help): who decodes this batch - 0 nobody yet, 1 the decode thread, 2 the GX thread (decoding), 3 the GX
 // thread is done. Atomic accesses only; claim() takes it from 0.
 bool claim(std::uint8_t who){std::uint8_t z=0;return __atomic_compare_exchange_n(&claim_,&z,who,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);}
 std::uint8_t claim_state()const{return __atomic_load_n(&claim_,__ATOMIC_ACQUIRE);}
 void claim_done(){__atomic_store_n(&claim_,std::uint8_t(3),__ATOMIC_RELEASE);}
 // S1 (ack by snapshot): finish() in two phases on the decode thread. snapshot() takes every guest read the batch still
 // needs (deferred texels; GPU pieces' spans and streams; CPU pieces' array spans copied into piece-owned buffers);
 // complete() does the rest without reading guest RAM (CPU decode from those buffers, topology indices, palette
 // sub-draws). A sync may be acknowledged once snapshot() has returned. finish() stays the one-step path.
 bool snapshot(TexelCache& texels,gxcore::DecodeScratch& scratch);
 bool complete(gxcore::DecodeScratch& scratch);
 // Matrix palette: this batch can take further draws in other palette slots (one deferred piece, nothing decoded).
 bool palette_ready()const;
 int palette_why()const;
 // F1: this batch's first draw was deferred (state-only plan). SAGAS_DEFER_FIRST_PALETTE=0 (gate tool) keeps such a
 // batch out of palette merging while it holds that draw alone, as when the first draw was decoded at plan time.
 void set_first_deferred(){first_deferred_=true;}
 // The texel epoch the batch was queued in (TexelCache::get); set by the GX thread when it hands the batch on.
 void set_texel_epoch(std::uint64_t epoch){texel_epoch_=epoch;}
private:
 friend class NativeDrawQueue;
 static std::optional<PreparedDraw> retain_resources(PreparedDraw owned,TexelCache& texels,bool defer_textures);
 PreparedDraw(gxcore::DrawPlan&& plan,std::unique_ptr<NativeDraw> resources)
     :plan_(std::make_unique<gxcore::DrawPlan>(std::move(plan))),resources_(std::move(resources)){}
 // Per-batch resources live in the capturing thread's arena (thread_arena.hpp): the GPU thread drops them without a
 // cross-thread heap free.
 using ArenaBytes=std::vector<std::uint8_t,ArenaAllocator<std::uint8_t>>;
 using SharedTexels=std::shared_ptr<const std::vector<std::uint8_t>>;
 struct PlanResources { std::array<ArenaBytes,9> textures,palettes; std::vector<SharedTexels,ArenaAllocator<SharedTexels>> shared; };
 explicit PreparedDraw(gxcore::DrawPlan&& plan):plan_(std::make_unique<gxcore::DrawPlan>(std::move(plan))){}  // by reference (7 KB plan)
 // header_copy copy-constructs the 7 KB plan straight into its heap slot (the by-value ctor copied it twice)
 struct CopyTag{};
 PreparedDraw(const gxcore::DrawPlan& plan,CopyTag):plan_(std::make_unique<gxcore::DrawPlan>(plan)){}
 explicit PreparedDraw(std::unique_ptr<gxcore::DrawPlan> plan):plan_(std::move(plan)){}  // a recycled plan, already filled
 std::unique_ptr<gxcore::DrawPlan> plan_;
 std::unique_ptr<NativeDraw> resources_;
 std::shared_ptr<PlanResources> plan_resources_;  // shared by header_copy() batches
 bool textures_deferred_=false;  // texel pointers still point at guest RAM (capture_textures pending)
 bool first_deferred_=false;     // F1: the first draw sits in the deferred piece (set_first_deferred)
 std::uint64_t texel_epoch_=0;   // set_texel_epoch
 std::uint8_t claim_=0;          // S1c: claim()
 std::array<std::shared_ptr<const std::vector<std::uint8_t>>,9> tex_owned_{};  // deferred capture's texel copies
 // In stream order after plan_->vertices: deferred records or decoded merges.
 // mode / snap: set by snapshot() (S1): how complete() places the piece, and the CPU piece's copied array spans.
 struct Piece{bool deferred=false;gxcore::DeferredVertices geometry;gxcore::PlanVertices vertices;std::uint8_t mode=0;gxcore::SnapshotBuffer snap;};
 enum:std::uint8_t{kPieceOwned=0,kPieceGpu=1,kPieceCpuSnap=2,kPieceCpuDone=3};
 bool finish_palette(bool palette);  // finish()/complete(): the palette sub-draws, recycling, the final size check
 std::vector<Piece,ArenaAllocator<Piece>> pieces_;  // the capturing thread's arena
 std::size_t resource_bytes_=0;
};
class NativePlanSink {
public:
 virtual ~NativePlanSink()=default;
 virtual bool submit_plan(PreparedDraw)=0;
};
class NativeDrawQueue {
public:
 struct Stats {std::uint64_t draws=0,owned_bytes=0,producer_wait_ns=0,planning_ns=0,submission_ns=0;std::size_t high_water=0;};
 explicit NativeDrawQueue(NativePlanSink&,std::size_t capacity=8);
 ~NativeDrawQueue();
 NativeDrawQueue(const NativeDrawQueue&)=delete;
 NativeDrawQueue& operator=(const NativeDrawQueue&)=delete;
 bool submit(std::unique_ptr<NativeDraw>,std::uint64_t* ticket=nullptr);
 bool wait(std::uint64_t);
 bool drain();
 void close();
 Stats stats()const;
private:
 struct Job {std::uint64_t ticket;std::unique_ptr<NativeDraw> draw;};
 void run();
 NativePlanSink& sink_;const std::size_t capacity_;
 mutable std::mutex mutex_;std::mutex join_mutex_;
 std::condition_variable readable_,writable_,completed_;
 std::deque<Job> jobs_;std::thread worker_;
 bool closing_=false,failed_=false;std::uint64_t submitted_=0,finished_=0;Stats stats_{};
};
}
