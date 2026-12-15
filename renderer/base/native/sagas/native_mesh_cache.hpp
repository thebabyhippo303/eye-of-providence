// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <nimbus/aurora_recomp/retail_gx_frontend.hpp>
#include <array>
#include <deque>
#include <atomic>
namespace nimbus::sagas {
// Geometry-only display-list templates, compiled once; dynamic arrays, matrices,
// textures and material state are resolved afresh at each ordered submission.
class NativeMeshCache {
 struct Primitive {std::uint8_t opcode;std::uint16_t count;std::uint32_t offset,size;};
 struct Entry {std::array<std::uint32_t,26> format;std::vector<std::uint8_t> source;std::vector<Primitive> primitives;};
 std::deque<Entry> entries_;std::size_t bytes_=0;
public:
 struct Stats {std::atomic<std::uint64_t> hits=0,misses=0,rejected=0,lists=0,primitives=0,bytes_bypassed=0;} stats;
 // 0 = unsupported, no draw submitted; 1 = submitted; -1 = stream failure,
 // must stop instead of replaying a partially submitted batch.
 int submit(aurora_recomp::RetailGxFrontend&,aurora_recomp::PacketSink&,std::span<const std::uint8_t>);
};
}
