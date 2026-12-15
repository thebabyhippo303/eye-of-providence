// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "webgpu/gpu.hpp"
#include "agb_compositor.h"
#include <array>
#include <unordered_map>
#include <vector>
namespace nimbus::sagas {
struct AgbGpuScene;
// Native tile-material planes and instanced OBJ geometry; fixed-work compositor.
class AgbNativeLayers {
 AgbGpuTarget gpu_;   // empty: aurora's globals (the window); else an offscreen host's own device
 const wgpu::Device& dev()const;const wgpu::Queue& queue()const;const wgpu::Instance& inst()const;
 wgpu::BindGroupLayout source_layout_,object_layout_,texture_layout_;
 wgpu::RenderPipeline resolve_pipeline_,object_pipeline_,window_pipeline_,compose_pipeline_;
 // 2.2 GS ROWS-37: one set of the four per fast row (agb_native_layers_shader.h kAgbRows), built with the generic four
 std::vector<std::array<wgpu::RenderPipeline,4>> row_pipelines_;
 std::unordered_map<uint32_t,uint64_t> dbg_rows_;uint64_t dbg_frames_=0;uint32_t dbg_hd_=0;   // dev (AGB_DBG_ROWS): frames per shape and the most HD materials a frame carried (the pack state), for the harvest
 void dbg_rows_dump();
 // Each background resolved once per original pixel (240x160, two RGBA32Uint planes: BG0/1 and BG2/3); the 8x pass only samples.
 std::array<aurora::webgpu::TextureWithSampler,2> resolved_;
 aurora::webgpu::TextureWithSampler objects_,window_,target_;
 // Presented frames rotate through a small ring: the presenter may still hold the previous one, and re-creating a 1920x1280
 // texture every frame costs ~20 ms on mobile drivers.
 std::array<aurora::webgpu::TextureWithSampler,3> targets_;unsigned target_slot_=0;
 wgpu::Texture metadata_,depth_;wgpu::TextureView metadata_view_,depth_view_;
 // Per-frame scene source and OBJ geometry live in grow-only buffers (WriteBuffer is queue-ordered, so the in-flight frame is safe);
 // bind groups are cached by the identity of what they bind. Fresh buffers/bind groups every frame stall ~20 ms on mobile Vulkan.
 wgpu::Buffer source_buffer_,objects_buffer_;size_t source_capacity_=0,objects_capacity_=0;
 wgpu::BindGroup source_group_,object_group_,texture_group_;const void* source_group_key_[2]={nullptr,nullptr};const void* texture_group_key_[5]={};
 wgpu::Buffer material_buffer_;std::vector<uint32_t> material_words_;std::unordered_map<uint64_t,uint32_t> material_offsets_;uint64_t material_epoch_=0;size_t material_capacity_=0;
 wgpu::QuerySet query_;wgpu::Buffer query_resolve_,query_read_;
public:
 AgbNativeLayers()=default;
 explicit AgbNativeLayers(AgbGpuTarget gpu):gpu_(std::move(gpu)){}
 bool render(const AgbGpuScene&,unsigned scale,unsigned cel,bool ink,bool hd,bool profile);
 ~AgbNativeLayers();
 void prepare();   // 2.0 GS B3: build the layer pipelines now (before play)
 const aurora::webgpu::TextureWithSampler& picture()const{return target_;}
 const wgpu::Buffer& gpu_times()const{return query_read_;}
 // Pass durations of the last profiled frame in ms (BG resolve, BG materials, OBJ, OBJ window, compose); blocks until the GPU finished it.
 bool read_times(double ms[5]);
 size_t resident_material_words()const{return material_words_.size();}
 static void cpu_profile(bool on);
};
}
