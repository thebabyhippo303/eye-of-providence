#include "../../../../include/nimbus/pipeline_events.hpp"  // 2.0 GS B1: every pipeline creation is counted (pipeline_events.hpp)
#include "tex_copy_conv.hpp"

#include "../internal.hpp"
#include "../gx/gx.hpp"
#include "../webgpu/gpu.hpp"
#include "../webgpu/gpu_prof.hpp"
#include "texture.hpp"
#include "../gx/gx_fmt.hpp"

#include <absl/container/flat_hash_map.h>

#include "texture_convert.hpp"
#include "pipeline_cache.hpp"

#include <algorithm>
#include <functional>
#include <iterator>
#include <mutex>
#include <string>

#include <atomic>
#include <nimbus/gxcore/shader.hpp>

using namespace std::string_literals;

namespace aurora::gfx::tex_copy_conv {
static Module Log("aurora::gfx::tex_copy_conv");

using webgpu::g_device;
static std::atomic<unsigned long long> g_skippedCopyFilters{0};
unsigned long long copy_filter_skipped_count() {
  return g_skippedCopyFilters.load(std::memory_order_relaxed);
}

static constexpr std::string_view ShaderPreamble = R"(
@group(0) @binding(0) var src_samp: sampler;
@group(0) @binding(1) var src: texture_2d<f32>;

struct UVTransform {
    offset: vec2f,
    scale: vec2f,
};
@group(0) @binding(2) var<uniform> uv_xf: UVTransform;

struct VertexOutput {
    @builtin(position) pos: vec4f,
    @location(0) uv: vec2f,
};

var<private> positions: array<vec2f, 3> = array(
    vec2f(-1.0, 1.0),
    vec2f(-1.0, -3.0),
    vec2f(3.0, 1.0),
);
var<private> uvs: array<vec2f, 3> = array(
    vec2f(0.0, 0.0),
    vec2f(0.0, 2.0),
    vec2f(2.0, 0.0),
);

@vertex fn vs_main(@builtin(vertex_index) vi: u32) -> VertexOutput {
    var out: VertexOutput;
    out.pos = vec4f(positions[vi], 0.0, 1.0);
    out.uv = uvs[vi] * uv_xf.scale + uv_xf.offset;
    return out;
}

fn intensity(rgb: vec3f) -> f32 {
    // ITU-R BT.601 luma coefficients
    return dot(rgb, vec3f(0.257, 0.504, 0.098)) + 16.0 / 255.0;
}

fn quantize4(v: f32) -> f32 {
    return floor(v * 16.0) / 15.0;
}
)"sv;

static const std::string DepthShaderPreamble = R"(
@group(0) @binding(0) var src: texture_depth_2d;

struct UVTransform {
    offset: vec2f,
    scale: vec2f,
};
@group(0) @binding(1) var<uniform> uv_xf: UVTransform;

struct VertexOutput {
    @builtin(position) pos: vec4f,
    @location(0) uv: vec2f,
};

var<private> positions: array<vec2f, 3> = array(
    vec2f(-1.0, 1.0),
    vec2f(-1.0, -3.0),
    vec2f(3.0, 1.0),
);
var<private> uvs: array<vec2f, 3> = array(
    vec2f(0.0, 0.0),
    vec2f(0.0, 2.0),
    vec2f(2.0, 0.0),
);

@vertex fn vs_main(@builtin(vertex_index) vi: u32) -> VertexOutput {
    var out: VertexOutput;
    out.pos = vec4f(positions[vi], 0.0, 1.0);
    out.uv = uvs[vi] * uv_xf.scale + uv_xf.offset;
    return out;
}
)"s + (gx::UseReversedZ ? R"(
fn gx_z24(uv: vec2f) -> u32 {
    let texSize = vec2i(textureDimensions(src));
    let coord = clamp(vec2i(floor(uv * vec2f(texSize))), vec2i(0), texSize - vec2i(1));
    let depth = textureLoad(src, coord, 0);
    return min(u32(clamp(1.0 - depth, 0.0, 1.0) * 16777215.0 + 0.5), 0x00ffffffu);
}
)"s
                        : R"(
fn gx_z24(uv: vec2f) -> u32 {
    let texSize = vec2i(textureDimensions(src));
    let coord = clamp(vec2i(floor(uv * vec2f(texSize))), vec2i(0), texSize - vec2i(1));
    let depth = textureLoad(src, coord, 0);
    return min(u32(clamp(depth, 0.0, 1.0) * 16777215.0 + 0.5), 0x00ffffffu);
}
)"s);

// Passthrough blit (for scaling)
static constexpr std::string_view FragPassthrough = R"(
@fragment fn fs_main(in: VertexOutput) -> @location(0) vec4f {
    return textureSample(src, src_samp, in.uv);
}
)"sv;

// GX_TF_I4: 4-bit intensity -> R8Unorm (quantized)
static constexpr std::string_view FragI4 = R"(
@fragment fn fs_main(in: VertexOutput) -> @location(0) vec4f {
    let rgb = textureSample(src, src_samp, in.uv).rgb;
    let i = quantize4(intensity(rgb));
    return vec4f(i, i, i, i);
}
)"sv;

// GX_TF_I8: 8-bit intensity -> R8Unorm
static constexpr std::string_view FragI8 = R"(
@fragment fn fs_main(in: VertexOutput) -> @location(0) vec4f {
    let rgb = textureSample(src, src_samp, in.uv).rgb;
    let i = intensity(rgb);
    return vec4f(i, i, i, i);
}
)"sv;

// GX_TF_IA4: 4-bit intensity + 4-bit alpha -> RG8Unorm
static constexpr std::string_view FragIA4 = R"(
@fragment fn fs_main(in: VertexOutput) -> @location(0) vec4f {
    let c = textureSample(src, src_samp, in.uv);
    let i = quantize4(intensity(c.rgb));
    let a = quantize4(c.a);
    return vec4f(i, i, i, a);
}
)"sv;

// GX_TF_IA8: 8-bit intensity + 8-bit alpha -> RG8Unorm
static constexpr std::string_view FragIA8 = R"(
@fragment fn fs_main(in: VertexOutput) -> @location(0) vec4f {
    let c = textureSample(src, src_samp, in.uv);
    let i = intensity(c.rgb);
    return vec4f(i, i, i, c.a);
}
)"sv;

// GX_TF_RGB565: Blit alpha to 1.0
static constexpr std::string_view FragRGB565 = R"(
@fragment fn fs_main(in: VertexOutput) -> @location(0) vec4f {
    let c = textureSample(src, src_samp, in.uv);
    return vec4f(c.rgb, 1.0);
}
)"sv;

// GX_CTF_R4: 4-bit red -> R8Unorm
static constexpr std::string_view FragR4 = R"(
@fragment fn fs_main(in: VertexOutput) -> @location(0) vec4f {
    let r = quantize4(textureSample(src, src_samp, in.uv).r);
    return vec4f(r, r, r, r);
}
)"sv;

// GX_CTF_RA4: 4-bit red + 4-bit alpha -> RG8Unorm
static constexpr std::string_view FragRA4 = R"(
@fragment fn fs_main(in: VertexOutput) -> @location(0) vec4f {
    let c = textureSample(src, src_samp, in.uv);
    let r = quantize4(c.r);
    return vec4f(r, r, r, quantize4(c.a));
}
)"sv;

// GX_CTF_RA8: 8-bit red + 8-bit alpha -> RG8Unorm
static constexpr std::string_view FragRA8 = R"(
@fragment fn fs_main(in: VertexOutput) -> @location(0) vec4f {
    let c = textureSample(src, src_samp, in.uv);
    return vec4f(c.r, c.r, c.r, c.a);
}
)"sv;

// GX_CTF_A8: 8-bit alpha -> R8Unorm
static constexpr std::string_view FragA8 = R"(
@fragment fn fs_main(in: VertexOutput) -> @location(0) vec4f {
    let a = textureSample(src, src_samp, in.uv).a;
    return vec4f(a, a, a, a);
}
)"sv;

// GX_CTF_R8: 8-bit red -> R8Unorm
static constexpr std::string_view FragR8 = R"(
@fragment fn fs_main(in: VertexOutput) -> @location(0) vec4f {
    let r = textureSample(src, src_samp, in.uv).r;
    return vec4f(r, r, r, r);
}
)"sv;

// GX_CTF_G8: 8-bit green -> R8Unorm
static constexpr std::string_view FragG8 = R"(
@fragment fn fs_main(in: VertexOutput) -> @location(0) vec4f {
    let g = textureSample(src, src_samp, in.uv).g;
    return vec4f(g, g, g, g);
}
)"sv;

// GX_CTF_B8: 8-bit blue -> R8Unorm
static constexpr std::string_view FragB8 = R"(
@fragment fn fs_main(in: VertexOutput) -> @location(0) vec4f {
    let b = textureSample(src, src_samp, in.uv).b;
    return vec4f(b, b, b, b);
}
)"sv;

// GX_CTF_RG8: 8-bit red + 8-bit green -> RG8Unorm
static constexpr std::string_view FragRG8 = R"(
@fragment fn fs_main(in: VertexOutput) -> @location(0) vec4f {
    let c = textureSample(src, src_samp, in.uv);
    return vec4f(c.r, c.r, c.r, c.g);
}
)"sv;

// GX_CTF_GB8: 8-bit green + 8-bit blue -> RG8Unorm
static constexpr std::string_view FragGB8 = R"(
@fragment fn fs_main(in: VertexOutput) -> @location(0) vec4f {
    let c = textureSample(src, src_samp, in.uv);
    return vec4f(c.g, c.g, c.g, c.b);
}
)"sv;

// Depth copies read the 24-bit depth (gx_z24) and write each output channel from one part of it: its top, middle or
// low byte, its top nibble (0..15 scaled to 0..1), or a constant 1. One table row per depth copy format; the fragment
// shader of a row is generated from its four parts.
enum class ZPart : uint8_t { High, Mid, Low, Nibble, One };
struct DepthCopyFormat {
  GXTexFmt fmt;
  ZPart rgba[4];
  const char* label;
};
static constexpr DepthCopyFormat DepthCopyFormats[] = {
    {GX_TF_Z16, {ZPart::High, ZPart::High, ZPart::High, ZPart::Mid}, "TexCopyConv Z16"},
    {GX_CTF_Z4, {ZPart::Nibble, ZPart::Nibble, ZPart::Nibble, ZPart::Nibble}, "TexCopyConv Z4"},
    {GX_TF_Z8, {ZPart::High, ZPart::High, ZPart::High, ZPart::High}, "TexCopyConv Z8"},
    {GX_CTF_Z8M, {ZPart::Mid, ZPart::Mid, ZPart::Mid, ZPart::Mid}, "TexCopyConv Z8M"},
    {GX_CTF_Z8L, {ZPart::Low, ZPart::Low, ZPart::Low, ZPart::Low}, "TexCopyConv Z8L"},
    {GX_CTF_Z16L, {ZPart::Mid, ZPart::Mid, ZPart::Mid, ZPart::Low}, "TexCopyConv Z16L"},
    {GX_TF_Z24X8, {ZPart::High, ZPart::Mid, ZPart::Low, ZPart::One}, "TexCopyConv Z24X8"},
};
static std::string depth_copy_fragment(const DepthCopyFormat& f) {
  static constexpr const char* kPart[] = {"f32((z >> 16u) & 0xFFu) / 255.0", "f32((z >> 8u) & 0xFFu) / 255.0",
                                          "f32(z & 0xFFu) / 255.0", "f32(min((z >> 20u) & 0xFu, 15u)) / 15.0", "1.0"};
  std::string code = "@fragment fn fs_main(in: VertexOutput) -> @location(0) vec4f {\n    let z = gx_z24(in.uv);\n"
                     "    return vec4f(";
  for (int c = 0; c < 4; ++c) {
    code += c != 0 ? ", " : "";
    code += kPart[static_cast<int>(f.rgba[c])];
  }
  return code + ");\n}\n";
}
struct ConvPipeline {
  GXTexFmt fmt;
  std::string_view fragShader;
  wgpu::TextureFormat outputFormat;
  const char* label;
};

static constexpr std::array ConvPipelines{
    ConvPipeline{GX_TF_I4, FragI4, wgpu::TextureFormat::RGBA8Unorm, "TexCopyConv I4"},
    ConvPipeline{GX_TF_I8, FragI8, wgpu::TextureFormat::RGBA8Unorm, "TexCopyConv I8"},
    ConvPipeline{GX_TF_IA4, FragIA4, wgpu::TextureFormat::RGBA8Unorm, "TexCopyConv IA4"},
    ConvPipeline{GX_TF_IA8, FragIA8, wgpu::TextureFormat::RGBA8Unorm, "TexCopyConv IA8"},
    ConvPipeline{GX_TF_RGB565, FragRGB565, wgpu::TextureFormat::RGBA8Unorm, "TexCopyConv RGB565"},
    ConvPipeline{GX_CTF_R4, FragR4, wgpu::TextureFormat::RGBA8Unorm, "TexCopyConv R4"},
    ConvPipeline{GX_CTF_RA4, FragRA4, wgpu::TextureFormat::RGBA8Unorm, "TexCopyConv RA4"},
    ConvPipeline{GX_CTF_RA8, FragRA8, wgpu::TextureFormat::RGBA8Unorm, "TexCopyConv RA8"},
    ConvPipeline{GX_CTF_A8, FragA8, wgpu::TextureFormat::RGBA8Unorm, "TexCopyConv A8"},
    ConvPipeline{GX_CTF_R8, FragR8, wgpu::TextureFormat::RGBA8Unorm, "TexCopyConv R8"},
    ConvPipeline{GX_CTF_G8, FragG8, wgpu::TextureFormat::RGBA8Unorm, "TexCopyConv G8"},
    ConvPipeline{GX_CTF_B8, FragB8, wgpu::TextureFormat::RGBA8Unorm, "TexCopyConv B8"},
    ConvPipeline{GX_CTF_RG8, FragRG8, wgpu::TextureFormat::RGBA8Unorm, "TexCopyConv RG8"},
    ConvPipeline{GX_CTF_GB8, FragGB8, wgpu::TextureFormat::RGBA8Unorm, "TexCopyConv GB8"},
};


static wgpu::BindGroupLayout g_bindGroupLayout;
static wgpu::BindGroupLayout g_depthBindGroupLayout;
static wgpu::Sampler g_nearestSampler;
static wgpu::Sampler g_linearSampler;
static absl::flat_hash_map<GXTexFmt, wgpu::RenderPipeline> g_pipelines;
static wgpu::RenderPipeline g_blitPipeline;
// EFB copy filter pipelines, one per key: the target format in the high bits, the six shader-relevant flags of the copy
// below it (bit 0 depth, 1 intensity, 2 all coefficients, 3 may overflow, 4 gamma, 5 EFB alpha).
struct CopyFilterKey {
  uint64_t packed = 0;
  static CopyFilterKey of(wgpu::TextureFormat target, const EfbCopyFilterParams& f) {
    const bool flags[6] = {f.is_depth_copy,           f.is_intensity, f.all_copy_filter_coefs_needed,
                           f.copy_filter_can_overflow, f.apply_gamma,  f.efb_has_alpha};
    uint64_t v = uint64_t(static_cast<uint32_t>(target)) << 8;
    for (unsigned i = 0; i < 6u; ++i) v |= uint64_t(flags[i]) << i;
    return {v};
  }
  bool flag(unsigned bit) const { return ((packed >> bit) & 1u) != 0u; }
  wgpu::TextureFormat target() const { return static_cast<wgpu::TextureFormat>(packed >> 8); }
  bool operator==(const CopyFilterKey&) const = default;
};
struct CopyFilterKeyHash {
  size_t operator()(const CopyFilterKey& k) const { return std::hash<uint64_t>{}(k.packed); }
};
// The copy filter's bind group layouts ([0] colour source, [1] depth source) and pipelines. Built on first use: a
// pipeline-cache worker may get there before the GPU thread, hence the lock.
struct CopyFilterState {
  std::mutex init;
  wgpu::BindGroupLayout layouts[2];
  absl::flat_hash_map<CopyFilterKey, wgpu::RenderPipeline, CopyFilterKeyHash> pipelines;
};
static CopyFilterState g_filter;

static wgpu::RenderPipeline create_pipeline(const ConvPipeline& conv, const std::string_view shaderPreamble,
                                            const wgpu::BindGroupLayout& bindGroupLayout) {
  std::string shaderSource;
  shaderSource.reserve(shaderPreamble.size() + conv.fragShader.size());
  shaderSource += shaderPreamble;
  shaderSource += conv.fragShader;

  const wgpu::ShaderSourceWGSL wgslSource{wgpu::ShaderSourceWGSL::Init{
      .code = shaderSource.c_str(),
  }};
  const wgpu::ShaderModuleDescriptor moduleDescriptor{
      .nextInChain = &wgslSource,
      .label = conv.label,
  };
  const auto module = nimbus::pipes::timed_module(nimbus::pipes::kPost, "tex-copy-conv", [&] { return g_device.CreateShaderModule(&moduleDescriptor); });

  const std::array colorTargets{wgpu::ColorTargetState{
      .format = conv.outputFormat,
  }};
  const wgpu::FragmentState fragmentState{
      .module = module,
      .entryPoint = "fs_main",
      .targetCount = colorTargets.size(),
      .targets = colorTargets.data(),
  };

  const wgpu::PipelineLayoutDescriptor layoutDescriptor{
      .bindGroupLayoutCount = 1,
      .bindGroupLayouts = &bindGroupLayout,
  };
  const auto pipelineLayout = g_device.CreatePipelineLayout(&layoutDescriptor);

  const wgpu::RenderPipelineDescriptor pipelineDescriptor{
      .label = conv.label,
      .layout = pipelineLayout,
      .vertex =
          wgpu::VertexState{
              .module = module,
              .entryPoint = "vs_main",
          },
      .primitive =
          wgpu::PrimitiveState{
              .topology = wgpu::PrimitiveTopology::TriangleList,
          },
      .fragment = &fragmentState,
  };
  return nimbus::pipes::timed(nimbus::pipes::kPost, "tex-copy-conv", nullptr, 0, [&] { return g_device.CreateRenderPipeline(&pipelineDescriptor); });
}

bool needs_conversion(const GXTexFmt fmt) { return g_pipelines.contains(fmt); }

void initialize() {
  static constexpr std::array bindGroupLayoutEntries{
      wgpu::BindGroupLayoutEntry{
          .binding = 0,
          .visibility = wgpu::ShaderStage::Fragment,
          .sampler =
              wgpu::SamplerBindingLayout{
                  .type = wgpu::SamplerBindingType::Filtering,
              },
      },
      wgpu::BindGroupLayoutEntry{
          .binding = 1,
          .visibility = wgpu::ShaderStage::Fragment,
          .texture =
              wgpu::TextureBindingLayout{
                  .sampleType = wgpu::TextureSampleType::Float,
                  .viewDimension = wgpu::TextureViewDimension::e2D,
              },
      },
      wgpu::BindGroupLayoutEntry{
          .binding = 2,
          .visibility = wgpu::ShaderStage::Vertex,
          .buffer =
              wgpu::BufferBindingLayout{
                  .type = wgpu::BufferBindingType::Uniform,
              },
      },
  };
  static constexpr wgpu::BindGroupLayoutDescriptor bindGroupLayoutDescriptor{
      .label = "TexCopyConv Bind Group Layout",
      .entryCount = bindGroupLayoutEntries.size(),
      .entries = bindGroupLayoutEntries.data(),
  };
  g_bindGroupLayout = g_device.CreateBindGroupLayout(&bindGroupLayoutDescriptor);

  static constexpr std::array depthBindGroupLayoutEntries{
      wgpu::BindGroupLayoutEntry{
          .binding = 0,
          .visibility = wgpu::ShaderStage::Fragment,
          .texture =
              wgpu::TextureBindingLayout{
                  .sampleType = wgpu::TextureSampleType::Depth,
                  .viewDimension = wgpu::TextureViewDimension::e2D,
              },
      },
      wgpu::BindGroupLayoutEntry{
          .binding = 1,
          .visibility = wgpu::ShaderStage::Vertex,
          .buffer =
              wgpu::BufferBindingLayout{
                  .type = wgpu::BufferBindingType::Uniform,
              },
      },
  };
  static constexpr wgpu::BindGroupLayoutDescriptor depthBindGroupLayoutDescriptor{
      .label = "TexCopyConv Depth Bind Group Layout",
      .entryCount = depthBindGroupLayoutEntries.size(),
      .entries = depthBindGroupLayoutEntries.data(),
  };
  g_depthBindGroupLayout = g_device.CreateBindGroupLayout(&depthBindGroupLayoutDescriptor);

  g_blitPipeline = create_pipeline(
      {GX_TF_RGBA8, FragPassthrough, webgpu::g_graphicsConfig.surfaceConfiguration.format, "TexCopyConv Blit"},
      ShaderPreamble, g_bindGroupLayout);
  for (const auto& conv : ConvPipelines) {
    g_pipelines[conv.fmt] = create_pipeline(conv, ShaderPreamble, g_bindGroupLayout);
    if (conv.outputFormat != to_wgpu(conv.fmt)) {
      Log.fatal("Output format mismatch for {}", conv.fmt);
    }
  }
  // Skip depth copies in compatibility mode
  if (webgpu::g_hasCoreFeatures) {
    for (const DepthCopyFormat& f : DepthCopyFormats) {
      const std::string fragment = depth_copy_fragment(f);  // every depth copy renders into RGBA8
      g_pipelines[f.fmt] = create_pipeline({f.fmt, fragment, wgpu::TextureFormat::RGBA8Unorm, f.label},
                                           DepthShaderPreamble, g_depthBindGroupLayout);
      if (to_wgpu(f.fmt) != wgpu::TextureFormat::RGBA8Unorm) {
        Log.fatal("Output format mismatch for {}", f.fmt);
      }
    }
  }

  static constexpr wgpu::SamplerDescriptor nearestSamplerDescriptor{
      .label = "TexCopyConv Nearest Sampler",
      .magFilter = wgpu::FilterMode::Nearest,
      .minFilter = wgpu::FilterMode::Nearest,
  };
  g_nearestSampler = g_device.CreateSampler(&nearestSamplerDescriptor);

  static constexpr wgpu::SamplerDescriptor linearSamplerDescriptor{
      .label = "TexCopyConv Linear Sampler",
      .magFilter = wgpu::FilterMode::Linear,
      .minFilter = wgpu::FilterMode::Linear,
  };
  g_linearSampler = g_device.CreateSampler(&linearSamplerDescriptor);
}

void shutdown() {
  g_pipelines.clear();
  g_blitPipeline = {};
  g_bindGroupLayout = {};
  g_depthBindGroupLayout = {};
  g_nearestSampler = {};
  g_linearSampler = {};
  g_filter.pipelines.clear();
  for (wgpu::BindGroupLayout& layout : g_filter.layouts) layout = {};
}

static void execute(const wgpu::CommandEncoder& cmd, const ConvRequest& req, const wgpu::RenderPipeline& pipeline) {
  if (!pipeline) {
    return;
  }
  wgpu::BindGroup bindGroup;
  if (gx::is_depth_format(req.fmt)) {
    // Skip depth copies in compatibility mode
    if (!webgpu::g_hasCoreFeatures) {
      return;
    }
    const std::array bindGroupEntries{
        wgpu::BindGroupEntry{
            .binding = 0,
            .textureView = req.srcView,
        },
        wgpu::BindGroupEntry{
            .binding = 1,
            .buffer = g_uniformBuffer,
            .offset = req.uniformRange.offset,
            .size = req.uniformRange.size,
        },
    };
    const wgpu::BindGroupDescriptor bindGroupDescriptor{
        .layout = g_depthBindGroupLayout,
        .entryCount = bindGroupEntries.size(),
        .entries = bindGroupEntries.data(),
    };
    bindGroup = g_device.CreateBindGroup(&bindGroupDescriptor);
  } else {
    const auto& sampler = req.sampleFilter == SampleFilter::Linear ? g_linearSampler : g_nearestSampler;
    const std::array bindGroupEntries{
        wgpu::BindGroupEntry{
            .binding = 0,
            .sampler = sampler,
        },
        wgpu::BindGroupEntry{
            .binding = 1,
            .textureView = req.srcView,
        },
        wgpu::BindGroupEntry{
            .binding = 2,
            .buffer = g_uniformBuffer,
            .offset = req.uniformRange.offset,
            .size = req.uniformRange.size,
        },
    };
    const wgpu::BindGroupDescriptor bindGroupDescriptor{
        .layout = g_bindGroupLayout,
        .entryCount = bindGroupEntries.size(),
        .entries = bindGroupEntries.data(),
    };
    bindGroup = g_device.CreateBindGroup(&bindGroupDescriptor);
  }

  const std::array colorAttachments{
      wgpu::RenderPassColorAttachment{
          .view = req.dst->attachmentTextureView,
          .loadOp = wgpu::LoadOp::Clear,
          .storeOp = wgpu::StoreOp::Store,
          .clearValue = {0.0, 0.0, 0.0, 0.0},
      },
  };
  const wgpu::RenderPassDescriptor renderPassDescriptor{
      .label = "TexCopyConv Pass",
      .colorAttachmentCount = colorAttachments.size(),
      .colorAttachments = colorAttachments.data(),
      .timestampWrites = webgpu::gpu_prof::pass_writes("EFB copy convert"),
  };
  const auto pass = cmd.BeginRenderPass(&renderPassDescriptor);
  pass.SetPipeline(pipeline);
  pass.SetBindGroup(0, bindGroup);
  pass.Draw(3);
  pass.End();
}

void run(const wgpu::CommandEncoder& cmd, const ConvRequest& req) {
  const auto it = g_pipelines.find(req.fmt);
  if (it == g_pipelines.end()) {
    Log.fatal("No copy conversion pipeline for format {}", static_cast<int>(req.fmt));
  }
  execute(cmd, req, it->second);
}

void blit(const wgpu::CommandEncoder& cmd, const ConvRequest& req) { execute(cmd, req, g_blitPipeline); }

struct CopyFilterUbo {
  float src_offset[2]{};
  float src_size[2]{};
  uint32_t filter_coefficients[3]{};
  uint32_t door_step = 0;
  float gamma_rcp = 1.0f;
  alignas(8) float clamp_tb[2]{};
  float pixel_height = 0.0f;
  float _pad1[3]{};
};
static_assert(sizeof(CopyFilterUbo) == 64);
static_assert(offsetof(CopyFilterUbo, clamp_tb) == 40);
static_assert(offsetof(CopyFilterUbo, pixel_height) == 48);
static CopyFilterUbo make_copy_filter_ubo(const EfbCopyFilterParams& filter, const wgpu::Extent3D& efb, ClipRect rect) {
  // the copied rectangle in texcoord units of the EFB texture
  const auto norm = [&efb](int32_t v, bool vertical) {
    return static_cast<float>(v) / static_cast<float>(vertical ? efb.height : efb.width);
  };
  CopyFilterUbo u{};
  u.src_offset[0] = norm(rect.x, false);
  u.src_offset[1] = norm(rect.y, true);
  u.src_size[0] = norm(rect.width, false);
  u.src_size[1] = norm(rect.height, true);
  std::copy(std::begin(filter.filter_row), std::end(filter.filter_row), u.filter_coefficients);
  u.door_step = filter.door_step;
  u.gamma_rcp = filter.gamma_rcp;
  // texcoord clamp at the source's top / bottom edge when the copy asks for it, else the texture's own edge (0 / 1)
  const float edge[2] = {u.src_offset[1], u.src_offset[1] + u.src_size[1]};
  const bool clamped[2] = {filter.clamp_top, filter.clamp_bottom};
  for (int k = 0; k < 2; ++k) u.clamp_tb[k] = clamped[k] ? edge[k] : static_cast<float>(k);
  u.pixel_height = 1.0f / static_cast<float>(efb.height);
  return u;
}

// The layout of the copy filter's bindings: 0 the sampler, 1 the EFB colour (float) or depth texture, 2 the uniforms.
static const wgpu::BindGroupLayout& filter_layout(bool depth) {
  std::lock_guard lock{g_filter.init};
  wgpu::BindGroupLayout& layout = g_filter.layouts[depth ? 1 : 0];
  if (!layout) {
    const wgpu::TextureSampleType source = depth ? wgpu::TextureSampleType::Depth : wgpu::TextureSampleType::Float;
    wgpu::BindGroupLayoutEntry entries[3]{};
    entries[0].binding = 0;
    entries[0].visibility = wgpu::ShaderStage::Fragment;
    entries[0].sampler.type = wgpu::SamplerBindingType::Filtering;
    entries[1].binding = 1;
    entries[1].visibility = wgpu::ShaderStage::Fragment;
    entries[1].texture.sampleType = source;
    entries[1].texture.viewDimension = wgpu::TextureViewDimension::e2D;
    entries[2].binding = 2;
    entries[2].visibility = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment;
    entries[2].buffer.type = wgpu::BufferBindingType::Uniform;
    wgpu::BindGroupLayoutDescriptor desc{};
    desc.label = depth ? "EFB copy filter layout (depth source)" : "EFB copy filter layout";
    desc.entryCount = 3;
    desc.entries = entries;
    layout = g_device.CreateBindGroupLayout(&desc);
  }
  return layout;
}

// A pipeline drawing one full-target triangle (the shader's vs_main / fs_main) into `target` through `layout`.
static wgpu::RenderPipeline fullscreen_pipeline(const std::string& wgsl, const wgpu::BindGroupLayout& layout,
                                                wgpu::TextureFormat target, const char* label) {
  wgpu::ShaderSourceWGSL source{};
  source.code = wgsl.c_str();
  wgpu::ShaderModuleDescriptor module_desc{};
  module_desc.nextInChain = &source;
  module_desc.label = label;
  const wgpu::ShaderModule module = nimbus::pipes::timed_module(nimbus::pipes::kPost, "tex-copy-conv", [&] { return g_device.CreateShaderModule(&module_desc); });
  wgpu::PipelineLayoutDescriptor layout_desc{};
  layout_desc.bindGroupLayoutCount = 1;
  layout_desc.bindGroupLayouts = &layout;
  wgpu::ColorTargetState color{};
  color.format = target;
  wgpu::FragmentState fragment{};
  fragment.module = module;
  fragment.entryPoint = "fs_main";
  fragment.targetCount = 1;
  fragment.targets = &color;
  wgpu::RenderPipelineDescriptor desc{};
  desc.label = label;
  desc.layout = g_device.CreatePipelineLayout(&layout_desc);
  desc.vertex.module = module;
  desc.vertex.entryPoint = "vs_main";
  desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList;
  desc.fragment = &fragment;
  // pipes-counted-by: pipeline_cache.cpp build_counted (fullscreen_pipeline only serves create_copy_filter_pipeline, reached through find_pipeline)
  return g_device.CreateRenderPipeline(&desc);
}

wgpu::RenderPipeline create_copy_filter_pipeline(const CopyFilterPipelineConfig& config) {
  const auto on = [&](CopyFilterFlag f) { return config.flag[f] != 0; };
  nimbus::gxcore::EfbCopyFilterKey shader{};
  shader.is_depth_copy = on(DepthSource);
  shader.is_intensity = on(Intensity);
  shader.all_copy_filter_coefs_needed = on(AllCoefficients);
  shader.copy_filter_can_overflow = on(MayOverflow);
  shader.apply_gamma = on(Gamma);
  shader.efb_has_alpha = on(EfbAlpha);
  shader.reversed_depth = on(ReversedDepth);
  return fullscreen_pipeline(nimbus::gxcore::efb_copy_filter_wgsl(shader), filter_layout(on(DepthSource)),
                             static_cast<wgpu::TextureFormat>(config.targetFormat), "EFB copy filter");
}

namespace {
// A key's pipeline: the local map first; a miss goes through the pipeline cache (built there, or already built by the
// loading screen's warm-up) and is remembered.
wgpu::RenderPipeline filter_pipeline_for(const CopyFilterKey& key) {
  if (const auto it = g_filter.pipelines.find(key); it != g_filter.pipelines.end()) return it->second;
  // the key's six flag bits are CopyFilterFlag 0-5 in the same order
  CopyFilterPipelineConfig config{};
  config.targetFormat = static_cast<uint32_t>(key.target());
  for (unsigned i = 0; i < 6u; ++i) config.flag[i] = key.flag(i) ? 1u : 0u;
  config.flag[ReversedDepth] = gx::UseReversedZ ? 1u : 0u;
  const PipelineRef ref =
      find_pipeline(ShaderType::CopyFilter, config, [config] { return create_copy_filter_pipeline(config); });
  wgpu::RenderPipeline pipeline;
  if (!get_pipeline(ref, pipeline) || !pipeline) return {};
  g_filter.pipelines.emplace(key, pipeline);
  return pipeline;
}

// The request's bindings: the sampler (linear when the copy halves the size), the EFB source, the uniform block.
wgpu::BindGroup filter_bindings(const ConvRequest& req, bool depth) {
  wgpu::BindGroupEntry entries[3]{};
  entries[0].binding = 0;
  entries[0].sampler = req.copy.params.scale_by_half ? g_linearSampler : g_nearestSampler;
  entries[1].binding = 1;
  entries[1].textureView = req.srcView;
  entries[2].binding = 2;
  entries[2].buffer = g_uniformBuffer;
  entries[2].offset = req.copy.uniforms.offset;
  entries[2].size = req.copy.uniforms.size;
  wgpu::BindGroupDescriptor desc{};
  desc.label = "EFB copy filter bindings";
  desc.layout = filter_layout(depth);
  desc.entryCount = 3;
  desc.entries = entries;
  return g_device.CreateBindGroup(&desc);
}
} // namespace

Range stage_copy_filter(const EfbCopyFilterParams& filter, const wgpu::Extent3D& efb, ClipRect rect) {
  return efb.width != 0 && efb.height != 0 ? push_uniform(make_copy_filter_ubo(filter, efb, rect))
                                           : Range{};
}

namespace {
// Whether `req` is drawn by the copy filter: an active filter, a destination and source, a format the filter writes
// directly (conversions take tex_copy_conv::run, counted here), a sized source with its uniform block, and for a
// depth source the core-features adapter.
bool takes_copy_filter(const ConvRequest& req) {
  const EfbCopyFilterParams& f = req.copy.params;
  if (!(f.active && req.dst && req.srcView)) return false;
  const bool converted = needs_conversion(req.fmt);  // conversions take run(), not the filter
  if (converted) {
    ++g_skippedCopyFilters;  // counted for the diagnostics overlay
    return false;
  }
  const bool sized = req.copy.efb.width != 0 && req.copy.efb.height != 0 && req.copy.uniforms.size != 0;
  return sized && (webgpu::g_hasCoreFeatures || !f.is_depth_copy);
}
} // namespace

bool encode_copy_filter(const wgpu::CommandEncoder& cmd, const ConvRequest& req) {
  if (!takes_copy_filter(req)) return false;
  const wgpu::RenderPipeline pipeline = filter_pipeline_for(CopyFilterKey::of(req.dst->format, req.copy.params));
  if (!pipeline) return false;
  const wgpu::BindGroup bindings = filter_bindings(req, req.copy.params.is_depth_copy);
  // one triangle over the whole destination, which starts cleared to zero
  wgpu::RenderPassColorAttachment target{};
  target.view = req.dst->attachmentTextureView;
  target.loadOp = wgpu::LoadOp::Clear;
  target.storeOp = wgpu::StoreOp::Store;
  target.clearValue = {0.0, 0.0, 0.0, 0.0};
  wgpu::RenderPassDescriptor pass_desc{};
  pass_desc.label = "EFB copy filter";
  pass_desc.colorAttachmentCount = 1;
  pass_desc.colorAttachments = &target;
  pass_desc.timestampWrites = webgpu::gpu_prof::pass_writes("EFB copy filter");
  const wgpu::RenderPassEncoder encoder = cmd.BeginRenderPass(&pass_desc);
  encoder.SetPipeline(pipeline);
  encoder.SetBindGroup(0, bindings, 0, nullptr);
  encoder.Draw(3, 1, 0, 0);
  encoder.End();
  return true;
}

} // namespace aurora::gfx::tex_copy_conv
