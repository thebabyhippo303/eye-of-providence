// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#include "native_mesh_cache.hpp"
#include <algorithm>
namespace nimbus::sagas {
int NativeMeshCache::submit(aurora_recomp::RetailGxFrontend& front,aurora_recomp::PacketSink& sink,std::span<const std::uint8_t> source){
 if(source.empty()||source.size()>1024u*1024u||front.pending_fifo_size()||front.state().bp.cull_all){stats.rejected++;return 0;}
 auto& state=front.state();std::array<std::uint32_t,26> format{};format[0]=state.cp.vcd[0];format[1]=state.cp.vcd[1];
 for(unsigned i=0;i<8;i++){format[2+i*3]=state.cp.vat[0][i];format[3+i*3]=state.cp.vat[1][i];format[4+i*3]=state.cp.vat[2][i];}
 auto found=std::find_if(entries_.begin(),entries_.end(),[&](const Entry&e){return e.format==format&&e.source.size()==source.size()&&std::equal(source.begin(),source.end(),e.source.begin());});
 if(found==entries_.end()){
  Entry entry{format,{source.begin(),source.end()},{}};std::size_t p=0;
  while(p<source.size()){
   const auto cmd=source[p];if(cmd==0){p++;continue;}
   const auto primitive=cmd&0xf8u;
   if((primitive!=0x80&&primitive!=0x90&&primitive!=0x98&&primitive!=0xa0&&primitive!=0xa8&&primitive!=0xb0&&primitive!=0xb8)||p+3>source.size()){stats.rejected++;return 0;}
   auto vat=cmd&7u;if(!front.derive_vertex_layout(vat)){stats.rejected++;return 0;}
   const unsigned count=(unsigned(source[p+1])<<8)|source[p+2];const std::uint64_t size=std::uint64_t(count)*state.layout[vat].size;
   if(!state.layout[vat].size||size>source.size()-p-3){stats.rejected++;return 0;}
   if(count)entry.primitives.push_back({cmd,static_cast<std::uint16_t>(count),static_cast<std::uint32_t>(p+3),static_cast<std::uint32_t>(size)});
   p+=3+size;
  }
  if(entry.primitives.empty()){stats.rejected++;return 0;}
  while(entries_.size()>=256||bytes_+source.size()>16u*1024u*1024u){bytes_-=entries_.front().source.size();entries_.pop_front();}
  bytes_+=entry.source.size();entries_.push_back(std::move(entry));found=std::prev(entries_.end());stats.misses++;
 }else stats.hits++;
 // Preflight every primitive/resource before mutating the render stream.
 for(const auto&p:found->primitives)if(!front.validate_native_primitive(p.opcode,p.count,std::span(found->source).subspan(p.offset,p.size))){stats.rejected++;return 0;}
 for(const auto&p:found->primitives)if(!front.submit_native_primitive(p.opcode,p.count,std::span(found->source).subspan(p.offset,p.size),sink))return -1;
 stats.lists++;stats.primitives+=found->primitives.size();stats.bytes_bypassed+=source.size();return 1;
}
}
