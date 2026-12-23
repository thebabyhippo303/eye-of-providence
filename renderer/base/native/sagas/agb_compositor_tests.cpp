// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// Standalone Dawn GPU readback tests; --null validates WGSL without a GPU.
#include "agb_compositor.h"
#include "agb_assets.h"
#include <cassert>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <array>
#include <string>
#include <chrono>
#if defined(_WIN32)
#define NOMINMAX
#include <cstddef>
#include <windows.h>
// Dawn finds vulkan-1.dll only with its directory, as in graphics/gecore/tests/gecore_gpu_util.cpp
struct DawnInstancePaths { WGPUChainedStruct chain; uint32_t count; const char* const* paths; void* platform; uint32_t validation; bool capture; WGPULoggingCallbackInfo logging; };
static_assert(sizeof(DawnInstancePaths) == 80 && offsetof(DawnInstancePaths, paths) == 24 && offsetof(DawnInstancePaths, validation) == 40, "Dawn's instance descriptor changed");
#endif
namespace aurora::webgpu {wgpu::Device g_device;wgpu::Queue g_queue;wgpu::Instance g_instance;}   // g_instance: AgbNativeLayers::read_times / the compositor's frame dump wait on it (2.2 ROWS-37: the test did not link without it)
static uint8_t vram[0x18000],pal[1024],oam[1024],io[0x60];
static void w16(uint8_t* p,unsigned v){p[0]=uint8_t(v);p[1]=uint8_t(v>>8);}
static void reset(){memset(vram,0,sizeof vram);memset(pal,0,sizeof pal);memset(oam,0,sizeof oam);memset(io,0,sizeof io);for(unsigned i=0;i<128;i++)w16(oam+i*8,512);}
static NimbusAgbGraphicsSnapshot snapshot(){return {vram,pal,oam,io,sizeof vram,sizeof pal,sizeof oam,sizeof io,1,0,160};}
struct MappedContext {NimbusAgbAssetMap* map=nullptr;uint64_t requests=0,hits=0;};
static int mapped_resolver(void* user,const NimbusAgbTileKey* key,NimbusAgbHdTile* out){auto& ctx=*static_cast<MappedContext*>(user);ctx.requests++;int hit=nimbus_agb_assets_resolve(ctx.map,key,out);ctx.hits+=hit!=0;return hit;}
static unsigned errors;
static int hd_tile(void*,const NimbusAgbTileKey*,NimbusAgbHdTile* out){static uint8_t rgba[16*16*4];for(unsigned i=0;i<256;i++){rgba[i*4]=0;rgba[i*4+1]=255;rgba[i*4+2]=0;rgba[i*4+3]=255;}*out={rgba,16,16};return 1;}

static int hd_blue(void*,const NimbusAgbTileKey*,NimbusAgbHdTile* out){static uint8_t rgba[16*16*4];for(unsigned i=0;i<256;i++){rgba[i*4]=0;rgba[i*4+1]=0;rgba[i*4+2]=255;rgba[i*4+3]=255;}*out={rgba,16,16};return 1;}
static int hd_hole(void*,const NimbusAgbTileKey*,NimbusAgbHdTile* out){static uint8_t rgba[16*16*4];for(unsigned i=0;i<256;i++){rgba[i*4]=0;rgba[i*4+1]=255;rgba[i*4+2]=0;rgba[i*4+3]=255;}rgba[(4*16+4)*4+3]=0;*out={rgba,16,16};return 1;}
static uint64_t first_context;
static int context_tile(void*,const NimbusAgbTileKey* key,NimbusAgbHdTile* out){
 if(key->vram_offset!=0)return 0;assert(key->tile_hash&&key->context_hash);if(!first_context)first_context=key->context_hash;
 static uint8_t rgba[16*16*4];for(unsigned i=0;i<256;i++){rgba[i*4]=0;rgba[i*4+1]=key->context_hash==first_context?255:0;rgba[i*4+2]=key->context_hash==first_context?0:255;rgba[i*4+3]=255;}*out={rgba,16,16};return 1;
}
int main(int argc,char** argv){
 bool null=argc>1&&!strcmp(argv[1],"--null");
 const wgpu::InstanceFeatureName feature=wgpu::InstanceFeatureName::TimedWaitAny;wgpu::InstanceDescriptor id{.requiredFeatureCount=1,.requiredFeatures=&feature};
#if defined(_WIN32)
 char dir[MAX_PATH];const UINT len=GetSystemDirectoryA(dir,MAX_PATH);const std::string system_dir=len&&len<MAX_PATH?std::string(dir,len)+"\\":std::string();const char* const paths[]={system_dir.c_str()};
 DawnInstancePaths native{};native.chain.sType=WGPUSType_DawnInstanceDescriptor;native.count=1;native.paths=paths;native.validation=2;
 if(!system_dir.empty())id.nextInChain=reinterpret_cast<const wgpu::ChainedStruct*>(&native);
#endif
 auto instance=wgpu::CreateInstance(&id);aurora::webgpu::g_instance=instance;
 wgpu::Adapter adapter;const wgpu::RequestAdapterOptions options{.backendType=null?wgpu::BackendType::Null:wgpu::BackendType::Vulkan};
 auto a=instance.RequestAdapter(&options,wgpu::CallbackMode::WaitAnyOnly,[&](wgpu::RequestAdapterStatus s,wgpu::Adapter v,wgpu::StringView msg){if(s==wgpu::RequestAdapterStatus::Success)adapter=std::move(v);else fprintf(stderr,"adapter: %.*s\n",int(msg.length),msg.data);});instance.WaitAny(a,5000000000);if(!adapter)return 2;
 const wgpu::FeatureName timestamp_feature=wgpu::FeatureName::TimestampQuery;bool timestamps=adapter.HasFeature(timestamp_feature);wgpu::DeviceDescriptor dd;if(timestamps){dd.requiredFeatureCount=1;dd.requiredFeatures=&timestamp_feature;}dd.SetUncapturedErrorCallback([](const wgpu::Device&,wgpu::ErrorType,wgpu::StringView msg){errors++;fprintf(stderr,"GPU: %.*s\n",int(msg.length),msg.data);});
 auto d=adapter.RequestDevice(&dd,wgpu::CallbackMode::WaitAnyOnly,[](wgpu::RequestDeviceStatus s,wgpu::Device v,wgpu::StringView msg){if(s==wgpu::RequestDeviceStatus::Success)aurora::webgpu::g_device=std::move(v);else fprintf(stderr,"device: %.*s\n",int(msg.length),msg.data);});instance.WaitAny(d,5000000000);if(!aurora::webgpu::g_device)return 3;
 using namespace aurora::webgpu;g_queue=g_device.GetQueue();
 wgpu::AdapterInfo info;adapter.GetInfo(&info);printf("GPU adapter: %.*s; backend=%u; type=%u\n",int(info.device.length),info.device.data,unsigned(info.backendType),unsigned(info.adapterType));fflush(stdout);
 nimbus::sagas::AgbCompositor compositor;
 // 2.2 (GS ROWS-37): the layers draw whole frames only (agb_build_frame: the 0..159 span partition with the source memory), as live play does
 auto frame_of=[](std::shared_ptr<nimbus::sagas::AgbGpuScene> s){auto f=nimbus::sagas::agb_build_frame({s});assert(f);return f;};
 auto render=[&]{auto scene=nimbus::sagas::agb_capture_scene(snapshot(),nullptr,nullptr);assert(scene);assert(compositor.render(*frame_of(scene),1,0,false));instance.ProcessEvents();assert(!errors);};
 auto pixels=[&](){
  const wgpu::BufferDescriptor bd{.usage=wgpu::BufferUsage::CopyDst|wgpu::BufferUsage::MapRead,.size=1024*160};auto buffer=g_device.CreateBuffer(&bd);auto cmd=g_device.CreateCommandEncoder();
  const wgpu::TexelCopyTextureInfo from{.texture=compositor.picture().texture};const wgpu::TexelCopyBufferInfo to{.layout={.bytesPerRow=1024,.rowsPerImage=160},.buffer=buffer};const wgpu::Extent3D size{240,160,1};cmd.CopyTextureToBuffer(&from,&to,&size);auto cb=cmd.Finish();g_queue.Submit(1,&cb);
  bool mapped=false;auto future=buffer.MapAsync(wgpu::MapMode::Read,0,1024*160,wgpu::CallbackMode::WaitAnyOnly,[&](wgpu::MapAsyncStatus status,wgpu::StringView){mapped=status==wgpu::MapAsyncStatus::Success;});instance.WaitAny(future,10000000000);assert(mapped&&!errors);const auto* bytes=static_cast<const uint8_t*>(buffer.GetConstMappedRange());std::vector<uint8_t> image(240*160*4);for(unsigned y=0;y<160;y++)memcpy(image.data()+y*240*4,bytes+y*1024,240*4);buffer.Unmap();return image;
 };
 auto pixel=[&](unsigned x,unsigned y){auto image=pixels();unsigned rgba;memcpy(&rgba,image.data()+(y*240+x)*4,4);return rgba;};
 std::array<double,4> pass_times{};auto gpu_ms=[&](){if(!compositor.gpu_times())return 0.0;auto buffer=compositor.gpu_times();bool mapped=false;auto future=buffer.MapAsync(wgpu::MapMode::Read,0,64,wgpu::CallbackMode::WaitAnyOnly,[&](wgpu::MapAsyncStatus status,wgpu::StringView){mapped=status==wgpu::MapAsyncStatus::Success;});instance.WaitAny(future,10000000000);assert(mapped);const auto* q=static_cast<const uint64_t*>(buffer.GetConstMappedRange());double ms=double(q[7]-q[0])/1000000.0;for(unsigned i=0;i<4;i++)pass_times[i]=double(q[i*2+1]-q[i*2])/1000000.0;buffer.Unmap();return ms;};
 if(argc>4&&!strcmp(argv[1],"--mapped")){
  auto* map=nimbus_agb_assets_open(argv[2],argv[3],128u*1024*1024);if(!map)return 10;std::ifstream source(argv[4],std::ios::binary);uint8_t header[16];source.read(reinterpret_cast<char*>(header),16);if(!source||memcmp(header,"NAGBSRC1",8))return 11;reset();source.read(reinterpret_cast<char*>(vram),64);source.read(reinterpret_cast<char*>(pal),1024);if(!source)return 12;
  NimbusAgbTileKey key{0,0,1,0,vram,pal,0,0,0};key.tile_hash=nimbus_agb_tile_hash(&key,0);uint64_t supplied=0;for(unsigned i=0;i<8;i++)supplied|=uint64_t(header[8+i])<<(i*8);if(key.tile_hash!=supplied)return 13;
  NimbusAgbHdTile expected_tile{};if(!nimbus_agb_assets_resolve(map,&key,&expected_tile)){fprintf(stderr,"%s\n",nimbus_agb_assets_error(map));return 14;}const unsigned side=expected_tile.width;std::vector<uint8_t> expected(expected_tile.rgba,expected_tile.rgba+size_t(side)*side*4);
  w16(io,0x100);w16(io+8,0x180);nimbus::sagas::AgbSceneCaptureCache cache;auto captured=nimbus::sagas::agb_capture_scene(snapshot(),nimbus_agb_assets_resolve,map,&cache);if(!captured)return 15;auto frame=nimbus::sagas::agb_build_frame({captured});if(!frame||!compositor.render(*frame,side/8,0,false,true))return 16;auto actual=pixels();unsigned mismatch=0;
  for(unsigned y=0;y<side;y++)for(unsigned x=0;x<side;x++)for(unsigned c=0;c<3;c++){const uint8_t v=expected[(y*side+x)*4+3]?expected[(y*side+x)*4+c]:0;mismatch+=actual[(y*240+x)*4+c]!=v;}
  size_t retained=nimbus_agb_assets_cached_bytes(map);if(!compositor.render(*frame,1,0,false,false)||!compositor.render(*frame,side/8,0,false,true))return 17;(void)pixels();if(nimbus_agb_assets_cached_bytes(map)!=retained)return 18;
  printf("MAPPED native GPU: source%016llx, %ux%u real mapped RGBA tile, %u mismatching RGB channels, retained%zu bytes afterClassic/HD toggle\n",(unsigned long long)key.tile_hash,side,side,mismatch,retained);compositor.reset();nimbus_agb_assets_close(map);return mismatch?19:0;
 }
 if(argc>2&&(!strcmp(argv[1],"--oracle")||!strcmp(argv[1],"--bench"))){
  const bool bench=!strcmp(argv[1],"--bench");MappedContext mapped;std::unique_ptr<NimbusAgbAssetMap,decltype(&nimbus_agb_assets_close)> retained_map(nullptr,nimbus_agb_assets_close);
  if(bench&&argc>7&&strcmp(argv[6],"-")){retained_map.reset(nimbus_agb_assets_open(argv[6],argv[7],128u*1024*1024));if(!retained_map){fprintf(stderr,"actual HD source map failed to open\n");return 20;}mapped.map=retained_map.get();}nimbus::sagas::AgbSceneCaptureCache capture_cache;capture_cache.asset_epoch(nimbus_agb_assets_epoch(mapped.map));
  namespace fs=std::filesystem;const fs::path input_path=argv[2];const fs::path dir=fs::is_directory(input_path)?input_path:input_path.parent_path();const fs::path out=dir/"native-gpu-comparison";fs::create_directories(out);std::ofstream csv(out/"comparison.csv");csv<<"frame,fight,mismatch_pixels,max_5bit_error,mean_5bit_error\n";
  unsigned frames=0,failed=0;std::vector<fs::path> files;if(fs::is_regular_file(input_path))files.push_back(input_path);else for(auto& e:fs::directory_iterator(dir))if(e.path().extension()==".nagbo")files.push_back(e.path());std::sort(files.begin(),files.end());
  auto u32=[](const uint8_t* p){return uint32_t(p[0])|uint32_t(p[1])<<8|uint32_t(p[2])<<16|uint32_t(p[3])<<24;};
  for(auto& path:files){std::ifstream input(path,std::ios::binary);std::array<uint8_t,32> h{};input.read(reinterpret_cast<char*>(h.data()),32);if(memcmp(h.data(),"NAGBORC1",8)||u32(h.data()+12)!=160||u32(h.data()+16)!=0x18860)return 5;
   auto capture_start=std::chrono::steady_clock::now();std::vector<std::shared_ptr<nimbus::sagas::AgbGpuScene>> spans;std::shared_ptr<nimbus::sagas::AgbGpuScene> held;std::vector<uint8_t> raw(0x18860);for(unsigned line=0;line<160;line++){uint8_t meta[16];input.read(reinterpret_cast<char*>(meta),16);input.read(reinterpret_cast<char*>(raw.data()),raw.size());NimbusAgbGraphicsSnapshot snap{raw.data(),raw.data()+0x18000,raw.data()+0x18400,raw.data()+0x18800,0x18000,1024,1024,0x60,uint64_t(u32(meta))|uint64_t(u32(meta+4))<<32,uint16_t(line),1};auto scene=nimbus::sagas::agb_capture_scene(snap,mapped.map?mapped_resolver:nullptr,mapped.map?&mapped:nullptr,&capture_cache);if(!scene)return 6;if(held&&nimbus::sagas::agb_merge_scenes(*held,*scene)){}else{if(held)spans.push_back(std::move(held));held=std::move(scene);}}if(held)spans.push_back(std::move(held));
   auto batch=nimbus::sagas::agb_build_frame(spans);if(!batch)return 6;
   const double capture_ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-capture_start).count();if(bench)printf("CAPTURE %.3f ms cold; HD requests%llu mapped%llu cache%zu bytes\n",capture_ms,(unsigned long long)mapped.requests,(unsigned long long)mapped.hits,nimbus_agb_assets_cached_bytes(mapped.map));
   if(bench){compositor.profile(timestamps);unsigned scale=argc>3?unsigned(std::atoi(argv[3])):4,iterations=argc>4?unsigned(std::atoi(argv[4])):16,cel=argc>5?unsigned(std::atoi(argv[5])):0;scale=std::clamp(scale,1u,8u);iterations=std::clamp(iterations,1u,10000u);const double seconds=argc>8?std::clamp(std::atof(argv[8]),0.0,120.0):0.0;size_t bytes=batch->words.size()*4;
    for(unsigned warm=0;warm<3;warm++){if(!compositor.render(*batch,scale,cel,cel!=0,mapped.map!=nullptr))return 6;(void)pixels();}
    double record_ms=0,gpu_total=0;std::array<double,4> gpu_passes{};unsigned completed=0;auto start=std::chrono::steady_clock::now();for(unsigned frame=0;frame<iterations;frame++){auto record_start=std::chrono::steady_clock::now();if(!compositor.render(*batch,scale,cel,cel!=0,mapped.map!=nullptr))return 6;record_ms+=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-record_start).count();(void)pixels();gpu_total+=gpu_ms();for(unsigned i=0;i<4;i++)gpu_passes[i]+=pass_times[i];completed++;if(seconds>0&&std::chrono::duration<double>(std::chrono::steady_clock::now()-start).count()>=seconds)break;}
    const double ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count()/completed;printf("TIMING CPUrecord/upload%.3f ms, GPUtimestamps%.3f ms (%s)\n",record_ms/completed,gpu_total/completed,timestamps?"supported":"unavailable");printf("GPU PASSES BG%.3f OBJ%.3f window%.3f compose%.3f ms\n",gpu_passes[0]/completed,gpu_passes[1]/completed,gpu_passes[2]/completed,gpu_passes[3]/completed);printf("BENCH native GBA frame%u scale%u cel%u: %zu source spans, 4 native layer/geometry passes, %zu unique source bytes/frame, %.3f ms/frame, %.2f FPS (%u GPU-completed frames, after3 warmup frames)\n",u32(h.data()+8),scale,cel,spans.size(),bytes,ms,1000.0/ms,completed);fflush(stdout);compositor.reset();return errors?9:0;
   }
   if(!compositor.render(*batch,1,0,false,false))return 6;
   std::vector<uint8_t> reference(240*160*4);input.read(reinterpret_cast<char*>(reference.data()),reference.size());if(!input)return 7;auto native=pixels();unsigned mismatch=0,maxerror=0;uint64_t sum=0;std::vector<uint8_t> diff(240*160*4);
   for(unsigned i=0;i<240*160;i++){bool different=false;for(unsigned k=0;k<3;k++){unsigned err=unsigned(std::abs(int(native[i*4+k]>>3)-int(reference[i*4+k]>>3)));sum+=err;maxerror=std::max(maxerror,err);different|=err!=0;diff[i*4+k]=uint8_t(std::min(255u,err*16));}mismatch+=different;}
   auto ppm=[&](const std::string& suffix,const std::vector<uint8_t>& image){std::ofstream f(out/(path.stem().string()+suffix+".ppm"),std::ios::binary);f<<"P6\n240 160\n255\n";for(unsigned i=0;i<240*160;i++)f.write(reinterpret_cast<const char*>(image.data()+i*4),3);};ppm("-native",native);ppm("-reference",reference);ppm("-diff",diff);
   csv<<u32(h.data()+8)<<','<<u32(h.data()+24)<<','<<mismatch<<','<<maxerror<<','<<double(sum)/(240*160*3)<<'\n';csv.flush();printf("oracle frame%u fight%u: %u/38400 pixels differ, max5=%u, mean5=%.5f (%zu GPU spans)\n",u32(h.data()+8),u32(h.data()+24),mismatch,maxerror,double(sum)/(240*160*3),spans.size());fflush(stdout);frames++;failed+=mismatch!=0;
  }
  printf("native GPU oracle comparison: %u scenes, %u with differences; raw/reference/diff PPM and CSV in output folder\n",frames,failed);compositor.reset();return frames&&failed==0?0:8;
 }
 reset();w16(pal,31);render();if(null){assert(!errors);compositor.reset();puts("PASS native GBA WGSL validation and pipeline creation (Dawn Null)");return 0;}assert(pixel(100,100)==0xff0000ff);
 // Select OBJ priority first, OAM index as tie-break, before BG blending.
 // Later OBJ1 priority0 wins over OBJ0 priority3 and BG0 priority2.
 reset();w16(io,0x1100);w16(io+8,0x100|2);memset(vram,0x11,32);w16(pal+2,31);w16(pal+514,31<<10);w16(pal+516,31<<5);memset(vram+0x10000,0x11,32);memset(vram+0x10020,0x22,32);
 w16(oam,0);w16(oam+4,3u<<10);w16(oam+8,0);w16(oam+12,1);render();assert(pixel(2,2)==0xff00ff00);
 // Equal priority restores earliest OAM precedence; BG0 covers priority3 OBJ.
 w16(oam+12,1|(3u<<10));render();assert(pixel(2,2)==0xff0000ff);
 w16(oam+8,512);
 // Hide BG0 only inside WIN0; selected blue OBJ0 appears in its place.
 w16(io,0x3100);w16(io+0x40,8);w16(io+0x44,8);w16(io+0x48,0x30);w16(io+0x4a,0x3f);render();assert(pixel(2,2)==0xffff0000);assert(pixel(12,12)==0xff0000ff);
 // Semi-transparent OBJ0 blends with immediately underlying BG0 second target.
 w16(io,0x1100);w16(oam,0x400);w16(oam+4,0);w16(io+0x50,1u<<8);w16(io+0x52,8|8u<<8);render();unsigned c=pixel(2,2);assert((c&255)>=122&&(c&255)<=124);assert(((c>>16)&255)>=122&&((c>>16)&255)<=124);
 // OBJ-window pixels affect the selected mask, never the color layer.
 reset();w16(io,0x9100);w16(io+8,0x100);w16(pal,31<<5);w16(pal+2,31);memset(vram,0x11,32);memset(vram+0x10000,0x11,32);w16(oam,0x800);w16(io+0x4a,0x203f);render();assert(pixel(2,2)==0xff00ff00);assert(pixel(10,10)==0xff0000ff);
 // Text mosaic groups adjacent pixels before palette and HD lookup.
 reset();w16(io,0x100);w16(io+8,0x140);w16(io+0x4c,1);memset(vram,0x21,32);w16(pal+2,31);w16(pal+4,31<<10);render();assert(pixel(0,0)==0xff0000ff);assert(pixel(1,0)==0xff0000ff);
 // Affine BG source coordinates use fixed-point integer sample positions.
 reset();w16(io,0x402);w16(io+12,0x100);w16(io+0x20,128);w16(io+0x26,256);memset(vram,1,64);memset(vram+64,2,64);vram[0x801]=1;w16(pal+2,31);w16(pal+4,31<<10);render();assert(pixel(15,2)==0xff0000ff);assert(pixel(16,2)==0xffff0000);
 // Bitmap VRAM is a source hardware plane decoded on the GPU; it is never a
 // CPU-rendered framebuffer upload. Black mode3 pixels remain opaque.
 reset();w16(io,0x403);w16(io+0x20,256);w16(io+0x26,256);w16(pal,31<<5);w16(vram,31<<10);render();assert(pixel(0,0)==0xffff0000);assert(pixel(1,0)==0xff000000);
 // Mode4 palette index zero is transparent to the backdrop.
 w16(io,0x404);vram[0]=1;w16(pal+2,31);render();assert(pixel(0,0)==0xff0000ff);assert(pixel(2,0)==0xff00ff00);
 // HD lookup matches original tile identities. Classic can bypass mapped HD
 // pixels without recapturing machine state or calling a CPU rasterizer.
 reset();w16(io,0x100);w16(io+8,0x100);memset(vram,0x11,32);w16(pal+2,31);auto hs=snapshot();auto mapped=nimbus::sagas::agb_capture_scene(hs,hd_tile,nullptr);assert(mapped);assert(compositor.render(*frame_of(mapped),2,0,false,true));assert(pixel(1,1)==0xff00ff00);assert(compositor.render(*frame_of(mapped),1,0,false,false));assert(pixel(1,1)==0xff0000ff);
 // Replacement alpha owns visible art coverage. Originalindex0 can become
 // visible in HD, and a replacement hole reveals the backdrop underneath.
 reset();w16(io,0x100);w16(io+8,0x100);w16(pal,31);auto expanded=nimbus::sagas::agb_capture_scene(snapshot(),hd_tile,nullptr);assert(expanded);assert(compositor.render(*frame_of(expanded),2,0,false,true));assert(pixel(2,2)==0xff00ff00);
 memset(vram,0x11,32);auto hole=nimbus::sagas::agb_capture_scene(snapshot(),hd_hole,nullptr);assert(hole);assert(compositor.render(*frame_of(hole),2,0,false,true));assert(pixel(4,4)==0xff0000ff);assert(pixel(2,2)==0xff00ff00);
 // OBJ-window remains original index coverage even when replacement alpha is
 // opaque at a transparent original texel.
 reset();w16(io,0x9100);w16(io+8,0x100);w16(oam,0x800);w16(pal,31);w16(io+0x4a,0x203f);auto original_window=nimbus::sagas::agb_capture_scene(snapshot(),hd_tile,nullptr);assert(original_window);assert(compositor.render(*frame_of(original_window),1,0,false,true));assert(pixel(2,2)==0xff00ff00);
 // One VRAM tile reused in distinct map neighborhoods retains different HD
 // images. The hardware map-cell ID, not VRAM address, selects the GPU asset.
 reset();w16(io,0x100);w16(io+8,0x100);memset(vram,0x11,32);memset(vram+32,0x22,32);memset(vram+64,0x33,32);w16(pal+2,31);w16(pal+4,31<<10);w16(pal+6,31<<5);w16(vram+0x802,1);w16(vram+0x806,2);auto contextual=nimbus::sagas::agb_capture_scene(snapshot(),context_tile,nullptr);assert(contextual);assert(compositor.render(*frame_of(contextual),1,0,false,true));assert(pixel(2,2)==0xff00ff00);assert(pixel(18,2)==0xffff0000);
 // A map cell may map to different immutable assets in different scanline
 // epochs. A one-pass batch retains both versions and each line's table.
 reset();w16(io,0x100);w16(io+8,0x100);memset(vram,0x11,32);w16(pal+2,31);auto top_snapshot=snapshot();top_snapshot.line_count=80;auto top_hd=nimbus::sagas::agb_capture_scene(top_snapshot,hd_tile,nullptr);w16(io+0x12,176);auto bottom_snapshot=snapshot();bottom_snapshot.first_line=80;bottom_snapshot.line_count=80;bottom_snapshot.machine_tick=2;auto bottom_hd=nimbus::sagas::agb_capture_scene(bottom_snapshot,hd_blue,nullptr);auto hd_batch=nimbus::sagas::agb_build_frame({top_hd,bottom_hd});assert(hd_batch);assert(compositor.render(*hd_batch,1,0,false,true));assert(pixel(10,79)==0xff00ff00);assert(pixel(10,80)==0xffff0000);
 // The renderer-owned 2D cel/ink stage changes only the selected OBJ plane.
 reset();w16(io,0x1000);w16(oam,0);memset(vram+0x10000,0x11,32);w16(pal+514,31<<10);auto style=nimbus::sagas::agb_capture_scene(snapshot(),nullptr,nullptr);assert(style);assert(compositor.render(*frame_of(style),1,1,true));unsigned edge=pixel(0,0);assert(((edge>>16)&255)>=113&&((edge>>16)&255)<=116);assert(pixel(3,3)==0xffff0000);
 // Stable source epochs coalesce despite VCOUNT/DISPSTAT changes. Render
 // registers and palette changes must keep their exact scanline boundary.
 reset();w16(pal,31);auto stable=snapshot();stable.line_count=80;auto merged_a=nimbus::sagas::agb_capture_scene(stable,nullptr,nullptr);w16(io+6,80);stable.first_line=80;stable.machine_tick=2;auto merged_b=nimbus::sagas::agb_capture_scene(stable,nullptr,nullptr);assert(nimbus::sagas::agb_merge_scenes(*merged_a,*merged_b));assert(merged_a->count==160);assert(compositor.render(*frame_of(merged_a),1,0,false));assert(pixel(10,80)==0xff0000ff);
 // Two immutable snapshots preserve palette changes at scanline boundaries.
 reset();w16(pal,31);auto s=snapshot();s.line_count=80;auto first=nimbus::sagas::agb_capture_scene(s,nullptr,nullptr);w16(pal,31<<5);s.first_line=80;s.line_count=80;s.machine_tick=2;auto second=nimbus::sagas::agb_capture_scene(s,nullptr,nullptr);assert(!nimbus::sagas::agb_merge_scenes(*first,*second));auto batched=nimbus::sagas::agb_build_frame({first,second});assert(batched);assert(compositor.render(*batched,1,0,false));assert(pixel(10,79)==0xff0000ff);assert(pixel(10,80)==0xff00ff00);
 compositor.reset();puts("PASS native GBA actual GPU BG/OBJ priority, WIN0/OBJWIN, alpha targets, mosaic, affine, bitmap VRAM, HD/classic, immutable span snapshots");
}
