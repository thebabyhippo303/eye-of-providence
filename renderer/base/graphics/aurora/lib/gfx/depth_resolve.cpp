// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#include "../../../../include/nimbus/pipeline_events.hpp"  // 2.0 GS B1: every pipeline creation is counted (pipeline_events.hpp)
#include "depth_resolve.hpp"
#include "../webgpu/gpu.hpp"
#include "../webgpu/gpu_prof.hpp"
#include "../gx/gx.hpp"
#include <string>
namespace aurora::gfx {
namespace {
// GL compatibility reads depth through an unfilterable float texture, as the
// single-sample post shaders do. Keep that representation for every MS sample.
wgpu::TextureSampleType depth_sample_type(){
  return webgpu::g_hasCoreFeatures?wgpu::TextureSampleType::Depth:wgpu::TextureSampleType::UnfilterableFloat;
}
std::string depth_input(){
  if(webgpu::g_hasCoreFeatures)return R"(
@group(0) @binding(0) var scene:texture_depth_multisampled_2d;
fn load_scene(p:vec2i,s:i32)->f32{return textureLoad(scene,p,s);}
)";
  return R"(
@group(0) @binding(0) var scene:texture_multisampled_2d<f32>;
fn load_scene(p:vec2i,s:i32)->f32{return textureLoad(scene,p,s).x;}
)";
}
}
wgpu::TextureView resolve_depth(const wgpu::CommandEncoder& cmd,const wgpu::TextureView& source,
                              wgpu::Extent3D size,uint32_t samples){
  if(samples<=1 || !source)return source;
  struct Cache{wgpu::Texture texture;wgpu::TextureView view;wgpu::BindGroupLayout bindings;wgpu::RenderPipeline pipeline;};
  static Cache c;
  const bool floatDepth=!webgpu::g_hasCoreFeatures;
  if(!c.pipeline){
    const wgpu::BindGroupLayoutEntry e{.binding=0,.visibility=wgpu::ShaderStage::Fragment,
      .texture={.sampleType=depth_sample_type(),.viewDimension=wgpu::TextureViewDimension::e2D,.multisampled=true}};
    const wgpu::BindGroupLayoutDescriptor b{.label="Multisample depth input",.entryCount=1,.entries=&e};
    c.bindings=webgpu::g_device.CreateBindGroupLayout(&b);
    const wgpu::PipelineLayoutDescriptor l{.bindGroupLayoutCount=1,.bindGroupLayouts=&c.bindings};auto layout=webgpu::g_device.CreatePipelineLayout(&l);
    std::string code=depth_input()+R"(
@vertex fn vs(@builtin(vertex_index) i:u32)->@builtin(position) vec4f{
 let p=vec2f(f32((i<<1u)&2u),f32(i&2u));return vec4f(p*2.0-1.0,0.0,1.0);
}
@fragment fn fs(@builtin(position) p:vec4f)->@builtin(frag_depth) f32{
 var z=load_scene(vec2i(p.xy),0);
 for(var i=1u;i<textureNumSamples(scene);i++){z=RESOLVE(z,load_scene(vec2i(p.xy),i32(i)));}
 return z;
})";
    code.replace(code.find("RESOLVE"),7,gx::UseReversedZ?"max":"min");
    // Compatibility post shaders already consume unfilterable floats. Store
    // their resolved depth directly, avoiding a fragment-depth output round trip.
    if(floatDepth)code.replace(code.find("@builtin(frag_depth)"),20,"@location(0)");
    wgpu::ShaderSourceWGSL wgsl;wgsl.code=code.c_str();
    const wgpu::ShaderModuleDescriptor m{.nextInChain=&wgsl,.label="Nearest MSAA depth"};auto module=nimbus::pipes::timed_module(nimbus::pipes::kPost, "depth-resolve", [&] { return webgpu::g_device.CreateShaderModule(&m); });
    const wgpu::DepthStencilState depth{.format=webgpu::g_graphicsConfig.depthFormat,.depthWriteEnabled=true,.depthCompare=wgpu::CompareFunction::Always};
    const wgpu::ColorTargetState target{.format=wgpu::TextureFormat::R32Float,.writeMask=wgpu::ColorWriteMask::Red};
    const wgpu::FragmentState fragment{.module=module,.entryPoint="fs",.targetCount=floatDepth?1u:0u,.targets=floatDepth?&target:nullptr};
    const wgpu::RenderPipelineDescriptor p{.label="Nearest MSAA depth",.layout=layout,.vertex={.module=module,.entryPoint="vs"},
      .primitive={.topology=wgpu::PrimitiveTopology::TriangleList},.depthStencil=floatDepth?nullptr:&depth,.fragment=&fragment};
    c.pipeline=nimbus::pipes::timed(nimbus::pipes::kPost, "depth-resolve", nullptr, 0, [&] { return webgpu::g_device.CreateRenderPipeline(&p); });
  }
  if(!c.texture || c.texture.GetWidth()!=size.width || c.texture.GetHeight()!=size.height){
    const wgpu::TextureDescriptor d{.label="Resolved scene depth",.usage=wgpu::TextureUsage::TextureBinding|wgpu::TextureUsage::RenderAttachment,
      .dimension=wgpu::TextureDimension::e2D,.size=size,.format=floatDepth?wgpu::TextureFormat::R32Float:webgpu::g_graphicsConfig.depthFormat};
    c.texture=webgpu::g_device.CreateTexture(&d);c.view=c.texture.CreateView();
  }
  const wgpu::BindGroupEntry e{.binding=0,.textureView=source};
  const wgpu::BindGroupDescriptor b{.layout=c.bindings,.entryCount=1,.entries=&e};auto bind=webgpu::g_device.CreateBindGroup(&b);
  const wgpu::RenderPassDepthStencilAttachment depth{.view=c.view,.depthLoadOp=wgpu::LoadOp::Clear,.depthStoreOp=wgpu::StoreOp::Store,
    .depthClearValue=gx::UseReversedZ?0.f:1.f};
  const wgpu::RenderPassColorAttachment color{.view=c.view,.loadOp=wgpu::LoadOp::Clear,.storeOp=wgpu::StoreOp::Store};
  const wgpu::RenderPassDescriptor d{.label="MSAA depth resolve",.colorAttachmentCount=floatDepth?1u:0u,.colorAttachments=floatDepth?&color:nullptr,.depthStencilAttachment=floatDepth?nullptr:&depth,
    .timestampWrites=webgpu::gpu_prof::pass_writes("MSAA depth resolve")};
  auto pass=cmd.BeginRenderPass(&d);pass.SetPipeline(c.pipeline);
  pass.SetViewport(0.f,0.f,float(size.width),float(size.height),0.f,1.f);
  pass.SetScissorRect(0,0,size.width,size.height);
  pass.SetBindGroup(0,bind);pass.Draw(3);pass.End();
  return c.view;
}
}
