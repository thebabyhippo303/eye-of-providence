// Copyright (c) 2026 The Nimbus Project. All rights reserved.
#include "../../include/nimbus/pipeline_events.hpp"  // 2.0 GS B1: every pipeline creation is counted (pipeline_events.hpp)
#include <chrono>
#include <cstdio>
#include "agb_native_layers.h"
#include "agb_compositor.h"
#include "agb_compositor_shader.h"
#include "agb_native_layers_shader.h"
#include "agb_scene.h"
#include "agb_precompile.hpp"
#include "../../include/nimbus/dev_env.hpp"
#include <algorithm>
#include <cstring>
#include <string>
#include <vector>
#include <unordered_set>
namespace nimbus::sagas {
namespace {
struct Object {int32_t bounds[4];uint32_t source[4];int32_t matrix[4];uint32_t flags[4],clip[4];};
static_assert(sizeof(Object)==80);
uint16_t read16(const uint8_t* p){return uint16_t(p[0]|uint16_t(p[1])<<8);}
unsigned io_base(const AgbGpuScene& s,unsigned line){return s.words[11]?s.words[s.words[12]+line*8+3]:16+0x18800/4;}
unsigned oam_base(const AgbGpuScene& s,unsigned line){return s.words[11]?s.words[s.words[12]+line*8+2]:16+0x18400/4;}
uint16_t control(const AgbGpuScene& s,unsigned line){return uint16_t(s.words[io_base(s,line)]);}
std::vector<Object> geometry(const AgbGpuScene& s){
 std::vector<Object> result;
 for(unsigned line=s.first;line<s.first+s.count;){
  const unsigned base=oam_base(s,line);const uint16_t dc=control(s,line);unsigned end=line+1;
  while(end<s.first+s.count&&oam_base(s,end)==base&&(control(s,end)&0x1080)==(dc&0x1080))end++;
  if(uint64_t(base)+256>s.words.size())return {};
  const uint8_t* oam=reinterpret_cast<const uint8_t*>(s.words.data()+base);NimbusAgbObject decoded[128];size_t count=nimbus_agb_decode_objects(oam,1024,dc,decoded,128);
  for(size_t i=0;i<count&&i<128;i++){
   const auto& a=decoded[i];if(int(a.y+a.bounds_height)<=int(line)||int(a.y)>=int(end))continue;Object o{};
   o.bounds[0]=a.x;o.bounds[1]=a.y;o.bounds[2]=a.bounds_width;o.bounds[3]=a.bounds_height;
   o.source[0]=a.width;o.source[1]=a.height;o.source[2]=read16(oam+a.index*8+4)&1023;o.source[3]=a.palette;
   o.matrix[0]=a.pa;o.matrix[1]=a.pb;o.matrix[2]=a.pc;o.matrix[3]=a.pd;
   o.flags[0]=unsigned(a.colors256)|(unsigned(a.affine)<<1)|(unsigned(a.flip_x)<<2)|(unsigned(a.flip_y)<<3)|(unsigned(a.mosaic)<<4)|(unsigned(a.mode==1)<<5)|(unsigned(a.mode==2)<<6);o.flags[1]=a.index;o.flags[2]=a.priority;o.clip[0]=line;o.clip[1]=end;result.push_back(o);
  }
  line=end;
 }
 return result;
}
void texture(const wgpu::Device& device,aurora::webgpu::TextureWithSampler& t,unsigned w,unsigned h,const char* label,wgpu::TextureFormat format=wgpu::TextureFormat::RGBA8Unorm){
 if(t.texture&&t.size.width==w&&t.size.height==h&&t.format==format)return;
 const wgpu::TextureDescriptor d{.label=label,.usage=wgpu::TextureUsage::RenderAttachment|wgpu::TextureUsage::TextureBinding|wgpu::TextureUsage::CopySrc,.dimension=wgpu::TextureDimension::e2D,.size={w,h,1},.format=format};t={};t.texture=device.CreateTexture(&d);t.view=t.texture.CreateView();t.size={w,h,1};t.format=format;
}
}
const wgpu::Device& AgbNativeLayers::dev()const{return gpu_.device?gpu_.device:aurora::webgpu::g_device;}
const wgpu::Queue& AgbNativeLayers::queue()const{return gpu_.queue?gpu_.queue:aurora::webgpu::g_queue;}
const wgpu::Instance& AgbNativeLayers::inst()const{return gpu_.instance?gpu_.instance:aurora::webgpu::g_instance;}
static bool g_cpu_prof=false;void AgbNativeLayers::cpu_profile(bool on){g_cpu_prof=on;}
static_assert(agb::precompile::kBootPipelines==4u*(1u+kAgbRowCount),"agb_precompile.hpp kBootPipelines: the generic four + four per fast row (kAgbRows)");
// 2.2 GS ROWS-37 (dev, AGB_DBG_ROWS=N: frames per shape, dumped every N frames (at least 600) and when the layers end; a final renderer reads
// no NIMBUS_DEVENV, so the counter is compiled out there)
#ifndef NIMBUS_FINAL_RELEASE
static const unsigned g_dbg_rows_every=[]{const char* e=NIMBUS_DEVENV("AGB_DBG_ROWS");return e?unsigned(std::max(600,std::atoi(e)==1?3000:std::atoi(e))):0u;}();
void AgbNativeLayers::dbg_rows_dump(){
 std::vector<std::pair<uint32_t,uint64_t>> v(dbg_rows_.begin(),dbg_rows_.end());std::sort(v.begin(),v.end(),[](auto& a,auto& b){return a.second>b.second;});
 std::fprintf(stderr,"[rows] frame %llu: %zu shapes (agb, HD materials %u)\n",(unsigned long long)dbg_frames_,v.size(),unsigned(dbg_hd_));
 for(auto& e:v){bool row=false;for(unsigned i=0;i<kAgbRowCount;i++)row|=kAgbRows[i]==e.first;std::fprintf(stderr,"[rows] %s agb n %llu shape %08x\n",row?"ROW":"off",(unsigned long long)e.second,e.first);}
}
AgbNativeLayers::~AgbNativeLayers(){if(g_dbg_rows_every&&dbg_frames_)dbg_rows_dump();}
#else
void AgbNativeLayers::dbg_rows_dump(){}
AgbNativeLayers::~AgbNativeLayers()=default;
#endif
static double g_sec[6];static unsigned g_secn=0;
#define AGB_MARK(i) if(g_cpu_prof){const auto _now=std::chrono::steady_clock::now();g_sec[i]+=std::chrono::duration<double,std::milli>(_now-_t).count();_t=_now;}
// 2.0 GS B3: the four layer pipelines and their layouts, built once; called at the pipeline gate (before play) and by render().
void AgbNativeLayers::prepare(){
 using namespace aurora::webgpu;
 if(compose_pipeline_)return;
  const wgpu::BindGroupLayoutEntry se[2]={{.binding=0,.visibility=wgpu::ShaderStage::Fragment,.buffer={.type=wgpu::BufferBindingType::ReadOnlyStorage}},{.binding=1,.visibility=wgpu::ShaderStage::Fragment,.buffer={.type=wgpu::BufferBindingType::ReadOnlyStorage}}};const wgpu::BindGroupLayoutDescriptor sl{.label="Native GBA source epochs and retained materials",.entryCount=2,.entries=se};source_layout_=dev().CreateBindGroupLayout(&sl);
  const wgpu::BindGroupLayoutDescriptor ol{.label="Native GBA empty compatibility slot"};object_layout_=dev().CreateBindGroupLayout(&ol);
  // Compose reads the OBJ planes (4-6) and the 1x resolved background cells (7-8); there are no full-resolution background planes.
  std::array<wgpu::BindGroupLayoutEntry,5> te{};{const unsigned ids[5]={4,5,6,7,8};for(unsigned i=0;i<te.size();i++)te[i]={.binding=ids[i],.visibility=wgpu::ShaderStage::Fragment,.texture={.sampleType=ids[i]==5||ids[i]>=7?wgpu::TextureSampleType::Uint:wgpu::TextureSampleType::Float,.viewDimension=wgpu::TextureViewDimension::e2D}};}
  const wgpu::BindGroupLayoutDescriptor tl{.label="Native GBA material planes",.entryCount=te.size(),.entries=te.data()};texture_layout_=dev().CreateBindGroupLayout(&tl);
  const wgpu::BindGroupLayout groups[3]={source_layout_,object_layout_,texture_layout_};const wgpu::PipelineLayoutDescriptor pld{.label="Native GBA geometry",.bindGroupLayoutCount=1,.bindGroupLayouts=groups};auto layout=dev().CreatePipelineLayout(&pld);const wgpu::PipelineLayoutDescriptor cld{.label="Native GBA compositor",.bindGroupLayoutCount=3,.bindGroupLayouts=groups};auto compose_layout=dev().CreatePipelineLayout(&cld);
  std::string code=agb_compositor_wgsl;code.resize(code.find("struct Output"));code+=agb_native_layers_wgsl;wgpu::ShaderSourceWGSL source;source.code=code.c_str();const wgpu::ShaderModuleDescriptor sm{.nextInChain=&source,.label="Native GBA tile materials / geometry / fixed compositor"};auto module=nimbus::pipes::timed_module(nimbus::pipes::kAgb, "agb-layers", [&] { return dev().CreateShaderModule(&sm); });
  std::array<wgpu::ColorTargetState,4> colors;for(auto& c:colors)c={.format=wgpu::TextureFormat::RGBA8Unorm,.writeMask=wgpu::ColorWriteMask::All};
  const wgpu::ColorTargetState rc[2]={{.format=wgpu::TextureFormat::RGBA32Uint,.writeMask=wgpu::ColorWriteMask::All},{.format=wgpu::TextureFormat::RGBA32Uint,.writeMask=wgpu::ColorWriteMask::All}};const wgpu::FragmentState rfs{.module=module,.entryPoint="fs_resolve",.targetCount=2,.targets=rc};const wgpu::RenderPipelineDescriptor rp{.label="Native GBA BG cell resolve (1x)",.layout=layout,.vertex={.module=module,.entryPoint="vs_plane"},.primitive={.topology=wgpu::PrimitiveTopology::TriangleList},.fragment=&rfs};resolve_pipeline_=nimbus::pipes::timed(nimbus::pipes::kAgb, "layers", nullptr, 0, [&] { return dev().CreateRenderPipeline(&rp); });
  const wgpu::VertexAttribute attributes[5]={{.format=wgpu::VertexFormat::Sint32x4,.offset=0,.shaderLocation=0},{.format=wgpu::VertexFormat::Uint32x4,.offset=16,.shaderLocation=1},{.format=wgpu::VertexFormat::Sint32x4,.offset=32,.shaderLocation=2},{.format=wgpu::VertexFormat::Uint32x4,.offset=48,.shaderLocation=3},{.format=wgpu::VertexFormat::Uint32x4,.offset=64,.shaderLocation=4}};const wgpu::VertexBufferLayout vertex_layout{.stepMode=wgpu::VertexStepMode::Instance,.arrayStride=80,.attributeCount=5,.attributes=attributes};
  const wgpu::ColorTargetState oc[2]={{.format=wgpu::TextureFormat::RGBA8Unorm,.writeMask=wgpu::ColorWriteMask::All},{.format=wgpu::TextureFormat::R32Uint,.writeMask=wgpu::ColorWriteMask::All}};const wgpu::DepthStencilState z{.format=wgpu::TextureFormat::Depth24Plus,.depthWriteEnabled=true,.depthCompare=wgpu::CompareFunction::LessEqual};const wgpu::FragmentState ofs{.module=module,.entryPoint="fs_object",.targetCount=2,.targets=oc};const wgpu::RenderPipelineDescriptor op{.label="Native GBA instanced OBJ materials",.layout=layout,.vertex={.module=module,.entryPoint="vs_object",.bufferCount=1,.buffers=&vertex_layout},.primitive={.topology=wgpu::PrimitiveTopology::TriangleList},.depthStencil=&z,.fragment=&ofs};object_pipeline_=nimbus::pipes::timed(nimbus::pipes::kAgb, "layers", nullptr, 0, [&] { return dev().CreateRenderPipeline(&op); });
  const wgpu::BlendState max{.color={.operation=wgpu::BlendOperation::Max,.srcFactor=wgpu::BlendFactor::One,.dstFactor=wgpu::BlendFactor::One},.alpha={.operation=wgpu::BlendOperation::Max,.srcFactor=wgpu::BlendFactor::One,.dstFactor=wgpu::BlendFactor::One}};const wgpu::ColorTargetState wc{.format=wgpu::TextureFormat::R8Unorm,.blend=&max,.writeMask=wgpu::ColorWriteMask::All};const wgpu::FragmentState wfs{.module=module,.entryPoint="fs_window",.targetCount=1,.targets=&wc};const wgpu::RenderPipelineDescriptor wp{.label="Native GBA original-index OBJ-window geometry",.layout=layout,.vertex={.module=module,.entryPoint="vs_object",.bufferCount=1,.buffers=&vertex_layout},.primitive={.topology=wgpu::PrimitiveTopology::TriangleList},.fragment=&wfs};window_pipeline_=nimbus::pipes::timed(nimbus::pipes::kAgb, "layers", nullptr, 0, [&] { return dev().CreateRenderPipeline(&wp); });
  const wgpu::FragmentState cfs{.module=module,.entryPoint="fs_compose",.targetCount=1,.targets=colors.data()};const wgpu::RenderPipelineDescriptor cp{.label="Native GBA fixed-work layer compositor",.layout=compose_layout,.vertex={.module=module,.entryPoint="vs_plane"},.primitive={.topology=wgpu::PrimitiveTopology::TriangleList},.fragment=&cfs};compose_pipeline_=nimbus::pipes::timed(nimbus::pipes::kAgb, "layers", nullptr, 0, [&] { return dev().CreateRenderPipeline(&cp); });
  // 2.2 GS ROWS-37: the fast rows, the same four descriptors with the row's frame words folded (AGB_FOLD); the generic four above stay as they were
  row_pipelines_.assign(kAgbRowCount,{});
  for(unsigned i=0;i<kAgbRowCount;i++){const uint32_t r=kAgbRows[i];
   const wgpu::ConstantEntry k[6]={{.key="AGB_FOLD",.value=1},{.key="AGB_CEL",.value=double(r&511u)},{.key="AGB_INK",.value=double((r>>9)&1u)},{.key="AGB_HD",.value=double((r>>10)&1u)},{.key="AGB_LINES",.value=double((r>>11)&1u)},{.key="AGB_MAT",.value=double((r>>12)&3u)}};
   wgpu::FragmentState f[4]={rfs,ofs,wfs,cfs};for(auto& x:f){x.constantCount=6;x.constants=k;}
   wgpu::RenderPipelineDescriptor d[4]={rp,op,wp,cp};const char* labels[4]={"Native GBA BG cell resolve (1x, fast row)","Native GBA instanced OBJ materials (fast row)","Native GBA original-index OBJ-window geometry (fast row)","Native GBA fixed-work layer compositor (fast row)"};
   for(unsigned j=0;j<4;j++){d[j].fragment=&f[j];d[j].label=labels[j];row_pipelines_[i][j]=nimbus::pipes::timed(nimbus::pipes::kAgb, "layers-row", &r, sizeof r, [&] { return dev().CreateRenderPipeline(&d[j]); });}
  }
}
bool AgbNativeLayers::render(const AgbGpuScene& scene,unsigned scale,unsigned cel,bool ink,bool hd,bool profile){
 using namespace aurora::webgpu;auto _t=std::chrono::steady_clock::now();
 if(!dev()||scene.words.size()<16+0x18860/4)return false;
 if(scene.first==0){
  target_slot_=(target_slot_+1)%unsigned(targets_.size());auto& t=targets_[target_slot_];
  texture(dev(),t,240*std::clamp(scale,1u,8u),160*std::clamp(scale,1u,8u),"Native GBA immutable presented frame");
  if(!t.sampler){const wgpu::SamplerDescriptor sd{.magFilter=wgpu::FilterMode::Nearest,.minFilter=wgpu::FilterMode::Nearest};t.sampler=dev().CreateSampler(&sd);}
  target_=t;
 }
 if(!target_.texture)return false;const unsigned w=target_.size.width,h=target_.size.height;
 for(auto& t:resolved_)texture(dev(),t,240,160,"Native GBA resolved background cells",wgpu::TextureFormat::RGBA32Uint);texture(dev(),objects_,w,h,"Native GBA selected OBJ plane");texture(dev(),window_,w,h,"Native GBA original OBJ-window coverage",wgpu::TextureFormat::R8Unorm);
 if(!metadata_||metadata_.GetWidth()!=w||metadata_.GetHeight()!=h){
  const wgpu::TextureDescriptor md{.label="Native GBA OBJ material metadata",.usage=wgpu::TextureUsage::RenderAttachment|wgpu::TextureUsage::TextureBinding,.dimension=wgpu::TextureDimension::e2D,.size={w,h,1},.format=wgpu::TextureFormat::R32Uint};metadata_=dev().CreateTexture(&md);metadata_view_=metadata_.CreateView();
  const wgpu::TextureDescriptor dd{.label="Native GBA OBJ priority depth",.usage=wgpu::TextureUsage::RenderAttachment,.dimension=wgpu::TextureDimension::e2D,.size={w,h,1},.format=wgpu::TextureFormat::Depth24Plus};depth_=dev().CreateTexture(&dd);depth_view_=depth_.CreateView();
 }
 prepare();   // 2.0 GS B3: the layer pipelines (normally built already at the gate)
 if(!resolve_pipeline_||!object_pipeline_||!window_pipeline_||!compose_pipeline_)return false;
 auto words=scene.words;words[0]=w;words[1]=h;words[7]=cel;words[8]=ink;words[9]=hd;
 // 2.2 GS ROWS-37: the frame's fast row (all four draws read these words alike), else the generic four
 const wgpu::RenderPipeline *p_resolve=&resolve_pipeline_,*p_object=&object_pipeline_,*p_window=&window_pipeline_,*p_compose=&compose_pipeline_;
 {uint32_t shape=0;const bool ok=agb_row_shape(words[7],words[8],words[9],words[11],words[13],&shape);
  if(ok)for(unsigned i=0;i<kAgbRowCount&&i<row_pipelines_.size();i++)if(kAgbRows[i]==shape){p_resolve=&row_pipelines_[i][0];p_object=&row_pipelines_[i][1];p_window=&row_pipelines_[i][2];p_compose=&row_pipelines_[i][3];break;}
#ifndef NIMBUS_FINAL_RELEASE
  if(g_dbg_rows_every&&scene.first==0){dbg_rows_[ok?shape:0xFFFFFFFFu]++;dbg_hd_=std::max<uint32_t>(dbg_hd_,uint32_t(scene.materials.size()));if(++dbg_frames_%g_dbg_rows_every==0)dbg_rows_dump();}
#endif
 }
 bool reset_materials=scene.asset_epoch==0||scene.asset_epoch!=material_epoch_;size_t required=material_words_.size();for(auto& image:scene.materials)if(reset_materials||!material_offsets_.contains(image->identity))required+=image->pixels.size();if(required>16u*1024*1024)reset_materials=true;
 static unsigned g_resets=0,g_frames=0;g_frames++;if(reset_materials)g_resets++;if(g_cpu_prof&&g_frames>=120){std::fprintf(stderr,"[agb-prof] material resets %u of %u frames (scene epoch %llu, materials %zu, required words %zu)\n",g_resets,g_frames,(unsigned long long)scene.asset_epoch,scene.materials.size(),required);g_resets=0;g_frames=0;}
 if(reset_materials){material_words_.clear();material_offsets_.clear();material_buffer_=nullptr;material_capacity_=0;material_epoch_=scene.asset_epoch;}
 const size_t previous=material_words_.size();std::vector<uint32_t> offsets;offsets.reserve(scene.materials.size());
 for(auto& image:scene.materials){auto found=material_offsets_.find(image->identity);if(found!=material_offsets_.end()){offsets.push_back(found->second);continue;}unsigned offset=unsigned(material_words_.size());material_words_.insert(material_words_.end(),image->pixels.begin(),image->pixels.end());material_offsets_.emplace(image->identity,offset);offsets.push_back(offset);}
 if(material_words_.size()>16u*1024*1024)return false;const size_t bytes=std::max<size_t>(4,material_words_.size()*4);
 if(!material_buffer_||bytes>material_capacity_){material_capacity_=4;while(material_capacity_<bytes)material_capacity_*=2;const wgpu::BufferDescriptor md{.label="Native GBA retained material texels",.usage=wgpu::BufferUsage::Storage|wgpu::BufferUsage::CopyDst,.size=material_capacity_};material_buffer_=dev().CreateBuffer(&md);if(!material_words_.empty())queue().WriteBuffer(material_buffer_,0,material_words_.data(),material_words_.size()*4);}
 else if(material_words_.size()>previous)queue().WriteBuffer(material_buffer_,previous*4,material_words_.data()+previous,(material_words_.size()-previous)*4);
 AGB_MARK(0)
 std::unordered_set<unsigned> rewritten,leaves;bool valid=true;auto rewrite_leaf=[&](unsigned leaf){if(!leaf||!leaves.insert(leaf).second)return;if(uint64_t(leaf)+128>words.size()){valid=false;return;}for(unsigned i=0;i<64;i++){unsigned at=leaf+i*2,index=scene.words[at];if(!index)continue;if(index-1>=offsets.size()){valid=false;return;}words[at]=offsets[index-1]+1;}};
 for(unsigned line=scene.first;line<scene.first+scene.count;line++){unsigned count=scene.words[4],table=scene.words[5];if(scene.words[11]){unsigned row=scene.words[12]+line*8;count=scene.words[row+4];table=scene.words[row+5];}if(!count||!rewritten.insert(table).second)continue;
  if(scene.words[13]&1){if(uint64_t(table)+136>words.size())return false;for(unsigned space=0;space<136;space++){unsigned root=scene.words[table+space];if(!root)continue;if(space<8){if(uint64_t(root)+256>words.size())return false;for(unsigned page=0;page<256;page++)rewrite_leaf(scene.words[root+page]);}else rewrite_leaf(root);}}
  else for(unsigned i=0;i<count;i++){unsigned at=table+i*4+1;if(at>=words.size()||words[at]>=offsets.size())return false;words[at]=offsets[words[at]];}
 }if(!valid)return false;
 AGB_MARK(1)
 {const size_t bytes=words.size()*4;if(!source_buffer_||bytes>source_capacity_){source_capacity_=std::max<size_t>(1u<<16,source_capacity_);while(source_capacity_<bytes)source_capacity_*=2;const wgpu::BufferDescriptor sb{.label="Native GBA source pages and state",.usage=wgpu::BufferUsage::Storage|wgpu::BufferUsage::CopyDst,.size=source_capacity_};source_buffer_=dev().CreateBuffer(&sb);}
  queue().WriteBuffer(source_buffer_,0,words.data(),bytes);}
 auto instances=geometry(scene);const unsigned count=unsigned(instances.size());bool has_window=false;for(auto& o:instances)has_window|=(o.flags[0]&64)!=0;if(instances.empty())instances.push_back({});
 {const size_t bytes=instances.size()*sizeof(Object);if(!objects_buffer_||bytes>objects_capacity_){objects_capacity_=std::max<size_t>(4096,objects_capacity_);while(objects_capacity_<bytes)objects_capacity_*=2;const wgpu::BufferDescriptor ob{.label="Native GBA instanced OAM geometry",.usage=wgpu::BufferUsage::Vertex|wgpu::BufferUsage::CopyDst,.size=objects_capacity_};objects_buffer_=dev().CreateBuffer(&ob);}
  queue().WriteBuffer(objects_buffer_,0,instances.data(),bytes);}
 const wgpu::Buffer& objects=objects_buffer_;
 if(!source_group_||source_group_key_[0]!=source_buffer_.Get()||source_group_key_[1]!=material_buffer_.Get()){const wgpu::BindGroupEntry se[2]={{.binding=0,.buffer=source_buffer_,.size=source_capacity_},{.binding=1,.buffer=material_buffer_,.size=material_capacity_}};const wgpu::BindGroupDescriptor sbd{.layout=source_layout_,.entryCount=2,.entries=se};source_group_=dev().CreateBindGroup(&sbd);source_group_key_[0]=source_buffer_.Get();source_group_key_[1]=material_buffer_.Get();}
 if(!object_group_){const wgpu::BindGroupDescriptor obd{.layout=object_layout_};object_group_=dev().CreateBindGroup(&obd);}
 const wgpu::TextureView views[5]={objects_.view,metadata_view_,window_.view,resolved_[0].view,resolved_[1].view};
 {bool same=bool(texture_group_);for(unsigned i=0;i<5&&same;i++)same=texture_group_key_[i]==views[i].Get();
  if(!same){const unsigned ids[5]={4,5,6,7,8};std::array<wgpu::BindGroupEntry,5> bindings;for(unsigned i=0;i<bindings.size();i++)bindings[i]={.binding=ids[i],.textureView=views[i]};const wgpu::BindGroupDescriptor tbd{.layout=texture_layout_,.entryCount=bindings.size(),.entries=bindings.data()};texture_group_=dev().CreateBindGroup(&tbd);for(unsigned i=0;i<5;i++)texture_group_key_[i]=views[i].Get();}}
 const wgpu::BindGroup &sg=source_group_,&og=object_group_,&tg=texture_group_;
 AGB_MARK(2)
 if(profile&&!query_){const wgpu::QuerySetDescriptor q{.type=wgpu::QueryType::Timestamp,.count=10};query_=dev().CreateQuerySet(&q);const wgpu::BufferDescriptor r{.usage=wgpu::BufferUsage::QueryResolve|wgpu::BufferUsage::CopySrc,.size=80};query_resolve_=dev().CreateBuffer(&r);const wgpu::BufferDescriptor b{.usage=wgpu::BufferUsage::CopyDst|wgpu::BufferUsage::MapRead,.size=80};query_read_=dev().CreateBuffer(&b);}
 const wgpu::PassTimestampWrites stamps[5]={{.querySet=query_,.beginningOfPassWriteIndex=0,.endOfPassWriteIndex=1},{.querySet=query_,.beginningOfPassWriteIndex=2,.endOfPassWriteIndex=3},{.querySet=query_,.beginningOfPassWriteIndex=4,.endOfPassWriteIndex=5},{.querySet=query_,.beginningOfPassWriteIndex=6,.endOfPassWriteIndex=7},{.querySet=query_,.beginningOfPassWriteIndex=8,.endOfPassWriteIndex=9}};auto cmd=dev().CreateCommandEncoder();const unsigned y=scene.first*h/160,height=scene.count*h/160;
 auto setup=[&](const wgpu::RenderPassEncoder& pass,const wgpu::RenderPipeline& pipeline){pass.SetPipeline(pipeline);pass.SetBindGroup(0,sg);pass.SetScissorRect(0,y,w,height);};
 {const wgpu::RenderPassColorAttachment ra[2]={{.view=resolved_[0].view,.loadOp=wgpu::LoadOp::Clear,.storeOp=wgpu::StoreOp::Store,.clearValue={0,0,0,0}},{.view=resolved_[1].view,.loadOp=wgpu::LoadOp::Clear,.storeOp=wgpu::StoreOp::Store,.clearValue={0,0,0,0}}};const wgpu::RenderPassDescriptor d{.label="Native GBA background cells (1x)",.colorAttachmentCount=2,.colorAttachments=ra,.timestampWrites=profile?&stamps[0]:nullptr};auto pass=cmd.BeginRenderPass(&d);pass.SetPipeline(*p_resolve);pass.SetBindGroup(0,sg);pass.SetScissorRect(0,scene.first,240,scene.count);pass.Draw(3);pass.End();}
 {const wgpu::RenderPassColorAttachment a[2]={{.view=objects_.view,.loadOp=wgpu::LoadOp::Clear,.storeOp=wgpu::StoreOp::Store,.clearValue={0,0,0,0}},{.view=metadata_view_,.loadOp=wgpu::LoadOp::Clear,.storeOp=wgpu::StoreOp::Store,.clearValue={0,0,0,0}}};const wgpu::RenderPassDepthStencilAttachment z{.view=depth_view_,.depthLoadOp=wgpu::LoadOp::Clear,.depthStoreOp=wgpu::StoreOp::Store,.depthClearValue=1};const wgpu::RenderPassDescriptor d{.label="Native GBA selected OBJ geometry",.colorAttachmentCount=2,.colorAttachments=a,.depthStencilAttachment=&z,.timestampWrites=profile?&stamps[2]:nullptr};auto pass=cmd.BeginRenderPass(&d);setup(pass,*p_object);pass.SetVertexBuffer(0,objects);if(count)pass.Draw(6,count);pass.End();}
 {const wgpu::RenderPassColorAttachment a{.view=window_.view,.loadOp=wgpu::LoadOp::Clear,.storeOp=wgpu::StoreOp::Store,.clearValue={0,0,0,0}};const wgpu::RenderPassDescriptor d{.label="Native GBA OBJ-window coverage",.colorAttachmentCount=1,.colorAttachments=&a,.timestampWrites=profile?&stamps[3]:nullptr};auto pass=cmd.BeginRenderPass(&d);setup(pass,*p_window);pass.SetVertexBuffer(0,objects);if(has_window)pass.Draw(6,count);pass.End();}
 {const wgpu::RenderPassColorAttachment a{.view=target_.view,.loadOp=scene.first==0?wgpu::LoadOp::Clear:wgpu::LoadOp::Load,.storeOp=wgpu::StoreOp::Store,.clearValue={0,0,0,1}};const wgpu::RenderPassDescriptor d{.label="Native GBA window / second target / style compositor",.colorAttachmentCount=1,.colorAttachments=&a,.timestampWrites=profile?&stamps[4]:nullptr};auto pass=cmd.BeginRenderPass(&d);setup(pass,*p_compose);pass.SetBindGroup(1,og);pass.SetBindGroup(2,tg);pass.Draw(3);pass.End();}
 AGB_MARK(3)
 if(profile){cmd.ResolveQuerySet(query_,0,10,query_resolve_,0);cmd.CopyBufferToBuffer(query_resolve_,0,query_read_,0,80);}auto finished=cmd.Finish();queue().Submit(1,&finished);
 AGB_MARK(4)
 if(g_cpu_prof&&++g_secn>=120){std::fprintf(stderr,"[agb-prof] render sections per frame: materials %.2f ms, hd rewrite %.2f ms, buffers+bindgroups %.2f ms, encode %.2f ms, finish+submit %.2f ms\n",g_sec[0]/g_secn,g_sec[1]/g_secn,g_sec[2]/g_secn,g_sec[3]/g_secn,g_sec[4]/g_secn);for(auto& v:g_sec)v=0;g_secn=0;}
 return true;
}
bool AgbNativeLayers::read_times(double ms[5]){
 using namespace aurora::webgpu;
 if(!query_read_||!inst())return false;
 bool ok=false;
 auto fut=query_read_.MapAsync(wgpu::MapMode::Read,0,80,wgpu::CallbackMode::WaitAnyOnly,[&](wgpu::MapAsyncStatus s,wgpu::StringView){ok=s==wgpu::MapAsyncStatus::Success;});
 if(inst().WaitAny(fut,2000000000)!=wgpu::WaitStatus::Success||!ok)return false;
 const auto* t=static_cast<const uint64_t*>(query_read_.GetConstMappedRange(0,80));
 for(int i=0;i<5;i++)ms[i]=t?double(t[i*2+1]-t[i*2])/1e6:0;
 query_read_.Unmap();return t!=nullptr;
}
}
