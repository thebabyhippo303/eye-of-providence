// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#include "psp_predecode_pool.hpp"
#include <cassert>
#include <thread>
#include <vector>
#include <iostream>
using nimbus::sagas::PspPredecodePool;
using nimbus::gecore::GePreFrame;
int main() {
  auto pool=std::make_shared<PspPredecodePool>();
  auto first=pool->take(); first->verts.resize(1024); first->indices.resize(512); first->draws.resize(64); first->validated=true;
  auto* vertices=first->verts.data(); auto* indices=first->indices.data();
  first.reset(); assert(pool->retained_bytes()>0);
  auto again=pool->take(); assert(again->verts.data()==vertices && again->indices.data()==indices);
  assert(again->verts.empty() && again->indices.empty() && again->draws.empty() && !again->validated);
  // An outstanding shared owner prevents recycling and preserves that frame's data.
  again->verts.resize(8); again->verts[0].pos[0]=123.0f;
  auto pin=again; again.reset(); auto other=pool->take(); assert(other.get()!=pin.get());
  assert(pin->verts[0].pos[0]==123.0f); pin.reset(); other.reset();
  // Returns exceeding the byte budget are released rather than growing the cache.
  auto limited=std::make_shared<PspPredecodePool>(64); auto large=limited->take(); large->verts.reserve(1024); large.reset();
  assert(limited->retained_bytes()==0);
  // More simultaneous frames than cache slots remain independent; cache retains at most its budget.
  std::vector<std::shared_ptr<GePreFrame>> held;
  for(int i=0;i<12;i++){auto f=pool->take();f->verts.resize(100);f->verts[0].pos[0]=float(i);held.push_back(std::move(f));}
  for(int i=0;i<12;i++)assert(held[i]->verts[0].pos[0]==float(i)); held.clear();
  assert(pool->retained_bytes()<=PspPredecodePool::kMaxRetainedBytes);
  // Exercise multiple returners/takers, as failed queue pushes can return on the producer too.
  std::vector<std::thread> workers;
  for(int j=0;j<4;j++)workers.emplace_back([pool,j]{for(int i=0;i<10000;i++){
    auto frame=pool->take();frame->verts.resize(32);frame->verts[0].pos[0]=float(j*10000+i);
    auto duplicate=frame;frame.reset();assert(duplicate->verts[0].pos[0]==float(j*10000+i));
  }});
  for(auto& worker:workers)worker.join();
  assert(pool->retained_bytes()<=PspPredecodePool::kMaxRetainedBytes);
  // A live lease owns the pool through shutdown; last release safely destroys both.
  auto lifetime=std::make_shared<PspPredecodePool>();std::weak_ptr<PspPredecodePool> weak=lifetime;
  auto lease=lifetime->take();lifetime.reset();assert(!weak.expired());lease.reset();assert(weak.expired());
  std::cout<<"pool contract: capacity reuse, pinned owners, byte cap, slot pressure, 40000 concurrent leases, shutdown PASS\n";
}
