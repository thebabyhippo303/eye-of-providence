// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "agb_graphics.h"
#ifdef __cplusplus
#include <memory>
#include <vector>
#include "webgpu/gpu.hpp"
namespace nimbus::sagas {
// Renderer-owned hardware scene IR. Raw source memory and mapped asset texels,
// never a CPU-produced frame. Copies can cross the shared decode/GPU queues.
struct AgbGpuMaterial {unsigned width=0;uint64_t identity=0;std::vector<uint32_t> pixels;};
// A span: words = [16 header][IO 0x60][OAM bins][HD table]; memory = VRAM+palette+OAM (0x18800 bytes) shared between the spans of a
// frame whose memory epoch did not change (the host's page versions), so a raster-effect frame of 160 spans copies it once.
struct AgbGpuScene { std::vector<uint32_t> words;std::shared_ptr<const std::vector<uint32_t>> memory;uint64_t memory_epoch=0;std::vector<std::shared_ptr<const AgbGpuMaterial>> materials;uint64_t asset_epoch=0; uint64_t tick=0; unsigned first=0,count=0; };
class AgbSceneCaptureCache {
 struct State;std::unique_ptr<State> state_;
 friend std::shared_ptr<AgbGpuScene> agb_capture_scene(const NimbusAgbGraphicsSnapshot&,NimbusAgbTileResolver,void*,AgbSceneCaptureCache*,uint64_t,const uint64_t*);
public:
 AgbSceneCaptureCache();~AgbSceneCaptureCache();
 void palette(const uint8_t*);
 void asset_epoch(uint64_t);uint64_t asset_epoch()const;
 // Material resolution tier: materials wider than 8*tier pixels are area-downsampled to 8*tier (0 = the pack's own size).
 // The GameCube texture-pack tiers applied to the GBA pack: Auto follows the internal resolution.
 void tier(unsigned);unsigned tier()const;
 // The epoch stamped on captured scenes: the asset epoch mixed with the tier, so a tier change refreshes GPU materials.
 uint64_t scene_epoch()const;
 std::shared_ptr<const AgbGpuMaterial> material(const NimbusAgbTileKey&,NimbusAgbTileResolver,void*);
 uint64_t hash(const NimbusAgbTileKey&,unsigned flips);
 const std::vector<uint32_t>& object_bins(const uint8_t* oam,uint16_t control,unsigned raw_words=16+0x60/4);
 // The last captured memory block (VRAM+palette+OAM) and the host epoch it belongs to: reused by spans with the same epoch.
 std::shared_ptr<const std::vector<uint32_t>> memory()const;uint64_t memory_epoch()const;void memory(std::shared_ptr<const std::vector<uint32_t>>,uint64_t epoch);
};
bool agb_merge_scenes(AgbGpuScene&,const AgbGpuScene&);
std::shared_ptr<AgbGpuScene> agb_build_frame(const std::vector<std::shared_ptr<AgbGpuScene>>&);
// page_versions (optional): the host's 26 version counters (VRAM 4 KB pages 0-23, palette, OAM); resolved background groups and
// objects stay cached while the pages they read are unchanged (sprite streaming into the object pages leaves backgrounds alone).
std::shared_ptr<AgbGpuScene> agb_capture_scene(const NimbusAgbGraphicsSnapshot&,NimbusAgbTileResolver,void*,AgbSceneCaptureCache* cache=nullptr,uint64_t memory_epoch=0,const uint64_t* page_versions=nullptr);
// The GPU a compositor draws on. Empty (the default): aurora's device, queue and instance, the window's, read at each use. An
// offscreen host (Eye of Providence's eop_open("gba")) passes its own exclusive device, so no state is shared with a window.
struct AgbGpuTarget {wgpu::Device device;wgpu::Queue queue;wgpu::Instance instance;};
class AgbNativeLayers;
class AgbCompositor {
 AgbGpuTarget gpu_;
 std::unique_ptr<AgbNativeLayers> layers_;
 aurora::webgpu::TextureWithSampler target_;
 unsigned next_line_=0;uint64_t tick_=0;bool profile_=false;
public:
 AgbCompositor();explicit AgbCompositor(AgbGpuTarget gpu);~AgbCompositor();
 bool render(const AgbGpuScene&,unsigned scale,unsigned cel,bool ink,bool hd=true);
 void prepare();   // 2.0 GS B3: create the layers and their pipelines before play (the pipeline gate)
 void profile(bool enabled){profile_=enabled&&aurora::webgpu::g_device.HasFeature(wgpu::FeatureName::TimestampQuery);}
 bool profiling()const{return profile_;}
 bool read_times(double ms[5]);
 size_t resident_material_words()const;
 static void cpu_profile(bool on);
 const wgpu::Buffer& gpu_times()const;
 bool complete()const{return next_line_==160;}
 const aurora::webgpu::TextureWithSampler& picture()const{return target_;}
 void reset();
};
}
extern "C" {
#endif
// Captures and queues one scanline span on the existing renderer. Local machine
// only: a Link VS host must call this exclusively for its displayed instance.
// Returns 1 after owning all source bytes, 0 on invalid scene/closed renderer.
// Submit a contiguous 0..159 partition, then sagas_gx_stream_present(gx,0).
int nimbus_agb_graphics_scene(void* gx,const NimbusAgbGraphicsSnapshot*,NimbusAgbTileResolver,void*);
#ifdef __cplusplus
}
#endif
