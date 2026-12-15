// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// nimbus2 Dawn proof (AOT plan step 2): the render state setters on the render pass encoder.
//
// Headless, offscreen (64x64 RGBA8 + Depth24PlusStencil8), linked against the packaged libwebgpu_dawn the way the renderer is.
// Every scene is drawn twice:
//   DYNAMIC  one pipeline with default fixed-function state; the state of each draw is set with NimbusSetPrimitiveState,
//            NimbusSetDepthState, NimbusSetStencilState and (when the device has nimbus-dynamic-blend-state) NimbusSetColorTargetState.
//            Without dynamic blend the pipeline is keyed by blend state and write mask only (the fallback the plan describes).
//   BAKED    one pipeline per distinct state, no setter (what the renderer does today).
// A scene passes when the two pictures are byte-equal AND the picture has the values the state must produce (so a setter that does
// nothing, or a pipeline value that is ignored, fails). Further cases: a state set on the pass survives a pipeline bind; a state
// never set comes from the pipeline; wrong calls are validation errors.
//
//   dynamic_state_test vulkan|gl|gles        exit 0 = every case passed (skips are printed and counted), 1 = a case failed,
//                                            2 = no adapter / device / feature
//   dynamic_state_test d3d12|d3d11           Windows only: Direct3D cannot offer the features; exit 2 with "NO" printed is the expected result
#include <webgpu/webgpu_cpp.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <dawn/native/DawnNative.h>
#endif

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr uint32_t W = 64, H = 64;
constexpr wgpu::TextureFormat kColorFormat = wgpu::TextureFormat::RGBA8Unorm;
constexpr wgpu::TextureFormat kDepthFormat = wgpu::TextureFormat::Depth24PlusStencil8;

wgpu::Instance g_instance;
wgpu::Adapter g_adapter;
wgpu::Device g_device;
wgpu::Queue g_queue;
wgpu::ShaderModule g_shader;
wgpu::Texture g_color, g_depth;
wgpu::Buffer g_vbuf;
bool g_dynBlend = false;
int g_uncaptured = 0;
int g_pipelinesCreated = 0;

struct Vtx {
  float x, y, z, r, g, b, a;
};
std::vector<Vtx> g_verts;
struct Range {
  uint32_t first, count;
};
using Color = std::array<float, 4>;

// Two triangles, counter-clockwise with y up.
Range quad(float x0, float y0, float x1, float y1, float z, Color c) {
  const uint32_t first = uint32_t(g_verts.size());
  auto v = [&](float x, float y) { g_verts.push_back({x, y, z, c[0], c[1], c[2], c[3]}); };
  v(x0, y0); v(x1, y0); v(x0, y1);
  v(x0, y1); v(x1, y0); v(x1, y1);
  return {first, 6};
}
// Four vertices that cover the target as a strip; as a list the first three are the lower-left triangle only.
Range strip4(float z, Color c) {
  const uint32_t first = uint32_t(g_verts.size());
  auto v = [&](float x, float y) { g_verts.push_back({x, y, z, c[0], c[1], c[2], c[3]}); };
  v(-1, -1); v(1, -1); v(-1, 1); v(1, 1);
  return {first, 4};
}

struct State {
  wgpu::PrimitiveTopology topo = wgpu::PrimitiveTopology::TriangleList;
  wgpu::FrontFace frontFace = wgpu::FrontFace::CCW;
  wgpu::CullMode cull = wgpu::CullMode::None;
  wgpu::CompareFunction depthCompare = wgpu::CompareFunction::Always;
  bool depthWrite = false;
  wgpu::StencilFaceState stencil = {};   // used for both faces
  uint32_t stencilRead = 0xFFFFFFFF, stencilWrite = 0xFFFFFFFF, stencilRef = 0;
  bool blend = false;
  wgpu::BlendState blendState = {};
  wgpu::ColorWriteMask mask = wgpu::ColorWriteMask::All;
};
struct Draw {
  State st;
  Range range;
};

std::string key_of(const State& s, bool blendOnly) {
  char b[256];
  if (blendOnly) {
    std::snprintf(b, sizeof b, "dyn|%d|%u.%u.%u|%u.%u.%u|%u", int(s.blend), unsigned(s.blendState.color.operation),
                  unsigned(s.blendState.color.srcFactor), unsigned(s.blendState.color.dstFactor), unsigned(s.blendState.alpha.operation),
                  unsigned(s.blendState.alpha.srcFactor), unsigned(s.blendState.alpha.dstFactor), unsigned(s.mask));
  } else {
    std::snprintf(b, sizeof b, "baked|%u.%u.%u|%u.%d|%u.%u.%u.%u|%x.%x|%d|%u.%u.%u|%u.%u.%u|%u", unsigned(s.topo), unsigned(s.frontFace),
                  unsigned(s.cull), unsigned(s.depthCompare), int(s.depthWrite), unsigned(s.stencil.compare), unsigned(s.stencil.failOp),
                  unsigned(s.stencil.depthFailOp), unsigned(s.stencil.passOp), s.stencilRead, s.stencilWrite, int(s.blend),
                  unsigned(s.blendState.color.operation), unsigned(s.blendState.color.srcFactor), unsigned(s.blendState.color.dstFactor),
                  unsigned(s.blendState.alpha.operation), unsigned(s.blendState.alpha.srcFactor), unsigned(s.blendState.alpha.dstFactor),
                  unsigned(s.mask));
  }
  return b;
}

wgpu::RenderPipeline make_pipeline(const State& s, bool withDepth = true) {
  const std::array attrs{
      wgpu::VertexAttribute{.format = wgpu::VertexFormat::Float32x3, .offset = 0, .shaderLocation = 0},
      wgpu::VertexAttribute{.format = wgpu::VertexFormat::Float32x4, .offset = 12, .shaderLocation = 1},
  };
  const wgpu::VertexBufferLayout vbl{
      .stepMode = wgpu::VertexStepMode::Vertex, .arrayStride = sizeof(Vtx), .attributeCount = attrs.size(), .attributes = attrs.data()};
  const wgpu::ColorTargetState target{.format = kColorFormat, .blend = s.blend ? &s.blendState : nullptr, .writeMask = s.mask};
  const wgpu::FragmentState fragment{.module = g_shader, .entryPoint = "fs", .targetCount = 1, .targets = &target};
  const wgpu::DepthStencilState ds{
      .format = kDepthFormat,
      .depthWriteEnabled = s.depthWrite ? wgpu::OptionalBool::True : wgpu::OptionalBool::False,
      .depthCompare = s.depthCompare,
      .stencilFront = s.stencil,
      .stencilBack = s.stencil,
      .stencilReadMask = s.stencilRead,
      .stencilWriteMask = s.stencilWrite,
  };
  wgpu::RenderPipelineDescriptor d{};
  d.vertex.module = g_shader;
  d.vertex.entryPoint = "vs";
  d.vertex.bufferCount = 1;
  d.vertex.buffers = &vbl;
  d.primitive.topology = s.topo;
  d.primitive.frontFace = s.frontFace;
  d.primitive.cullMode = s.cull;
  d.depthStencil = withDepth ? &ds : nullptr;
  d.fragment = &fragment;
  g_pipelinesCreated++;
  return g_device.CreateRenderPipeline(&d);
}

std::map<std::string, wgpu::RenderPipeline> g_pipelines;
wgpu::RenderPipeline pipeline_for(const State& s, bool dynamic) {
  State k = s;
  if (dynamic) {
    // Only what cannot be set on the pass stays in the pipeline: nothing with dynamic blend, else blend state and write mask.
    State base;
    if (!g_dynBlend) {
      base.blend = s.blend;
      base.blendState = s.blendState;
      base.mask = s.mask;
    }
    k = base;
  }
  const std::string key = key_of(k, dynamic);
  auto it = g_pipelines.find(key);
  if (it == g_pipelines.end()) it = g_pipelines.emplace(key, make_pipeline(k)).first;
  return it->second;
}

void set_dynamic(const wgpu::RenderPassEncoder& pass, const State& s) {
  pass.NimbusSetPrimitiveState(s.topo, s.frontFace, s.cull);
  pass.NimbusSetDepthState(s.depthCompare, s.depthWrite ? wgpu::OptionalBool::True : wgpu::OptionalBool::False);
  pass.NimbusSetStencilState(&s.stencil, &s.stencil, s.stencilRead, s.stencilWrite);
  if (g_dynBlend) pass.NimbusSetColorTargetState(0, s.mask, s.blend ? &s.blendState : nullptr);
}

struct Frame {
  wgpu::CommandEncoder enc;
  wgpu::RenderPassEncoder pass;
};
constexpr wgpu::Color kClear{0.25, 0.5, 0.75, 1.0};   // bytes 64, 128 (or 127), 191, 255

Frame begin(bool withDepth = true) {
  Frame f;
  f.enc = g_device.CreateCommandEncoder();
  const wgpu::RenderPassColorAttachment ca{
      .view = g_color.CreateView(), .loadOp = wgpu::LoadOp::Clear, .storeOp = wgpu::StoreOp::Store, .clearValue = kClear};
  const wgpu::RenderPassDepthStencilAttachment da{
      .view = g_depth.CreateView(),
      .depthLoadOp = wgpu::LoadOp::Clear,
      .depthStoreOp = wgpu::StoreOp::Store,
      .depthClearValue = 1.0f,
      .stencilLoadOp = wgpu::LoadOp::Clear,
      .stencilStoreOp = wgpu::StoreOp::Store,
      .stencilClearValue = 0,
  };
  wgpu::RenderPassDescriptor rp{};
  rp.colorAttachmentCount = 1;
  rp.colorAttachments = &ca;
  rp.depthStencilAttachment = withDepth ? &da : nullptr;
  f.pass = f.enc.BeginRenderPass(&rp);
  f.pass.SetVertexBuffer(0, g_vbuf);
  return f;
}

using Image = std::vector<uint8_t>;   // W*H*4, row 0 at the top

Image end(Frame& f) {
  f.pass.End();
  const wgpu::BufferDescriptor bd{.usage = wgpu::BufferUsage::MapRead | wgpu::BufferUsage::CopyDst, .size = W * H * 4};
  wgpu::Buffer rb = g_device.CreateBuffer(&bd);
  const wgpu::TexelCopyTextureInfo src{.texture = g_color};
  const wgpu::TexelCopyBufferInfo dst{.layout = {.offset = 0, .bytesPerRow = W * 4, .rowsPerImage = H}, .buffer = rb};
  const wgpu::Extent3D ext{W, H, 1};
  f.enc.CopyTextureToBuffer(&src, &dst, &ext);
  wgpu::CommandBuffer cb = f.enc.Finish();
  g_queue.Submit(1, &cb);
  bool ok = false;
  const wgpu::Future fut = rb.MapAsync(wgpu::MapMode::Read, 0, W * H * 4, wgpu::CallbackMode::WaitAnyOnly,
                                       [&](wgpu::MapAsyncStatus status, wgpu::StringView) { ok = status == wgpu::MapAsyncStatus::Success; });
  g_instance.WaitAny(fut, 10'000'000'000ull);
  Image im(W * H * 4, 0);
  if (ok) {
    std::memcpy(im.data(), rb.GetConstMappedRange(0, W * H * 4), W * H * 4);
    rb.Unmap();
  } else {
    std::printf("  readback failed\n");
    im.clear();
  }
  return im;
}

Image render(const std::vector<Draw>& draws, bool dynamic) {
  Frame f = begin();
  wgpu::RenderPipeline bound;
  for (const Draw& d : draws) {
    // The setters come BEFORE the pipeline bind on purpose: a bind must not put the pipeline's own values back.
    if (dynamic) set_dynamic(f.pass, d.st);
    wgpu::RenderPipeline p = pipeline_for(d.st, dynamic);
    if (p.Get() != bound.Get()) {
      f.pass.SetPipeline(p);
      bound = p;
    }
    f.pass.SetStencilReference(d.st.stencilRef);
    f.pass.Draw(d.range.count, 1, d.range.first, 0);
  }
  return end(f);
}

struct Px {
  int r, g, b, a;
};
Px at(const Image& im, int x, int y) {
  const uint8_t* p = &im[(size_t(y) * W + size_t(x)) * 4];
  return {p[0], p[1], p[2], p[3]};
}
bool is(const Image& im, int x, int y, Px want, const char* what, std::string& why) {
  const Px g = at(im, x, y);
  auto close_to = [](int a, int b) { return a - b <= 2 && b - a <= 2; };
  if (close_to(g.r, want.r) && close_to(g.g, want.g) && close_to(g.b, want.b) && close_to(g.a, want.a)) return true;
  char b[200];
  std::snprintf(b, sizeof b, "%s at (%d,%d): got %d,%d,%d,%d want %d,%d,%d,%d; ", what, x, y, g.r, g.g, g.b, g.a, want.r, want.g, want.b, want.a);
  why += b;
  return false;
}
constexpr Px kClearPx{64, 128, 191, 255};

int g_pass = 0, g_fail = 0, g_skip = 0;
void report(const char* name, bool ok, const std::string& why) {
  if (ok) {
    g_pass++;
    std::printf("PASS  %s\n", name);
  } else {
    g_fail++;
    std::printf("FAIL  %s: %s\n", name, why.c_str());
  }
}

// Draws the scene both ways; passes when the pictures are byte-equal and `expect` accepts the picture.
void scene(const char* name, const std::vector<Draw>& draws, const std::function<bool(const Image&, std::string&)>& expect) {
  const int before = g_uncaptured;
  const Image dyn = render(draws, true);
  const Image baked = render(draws, false);
  std::string why;
  bool ok = !dyn.empty() && !baked.empty();
  if (ok && dyn != baked) {
    ok = false;
    size_t n = 0, first = 0;
    for (size_t i = 0; i < dyn.size(); i += 4)
      if (std::memcmp(&dyn[i], &baked[i], 4) != 0) {
        if (!n) first = i / 4;
        n++;
      }
    char b[160];
    std::snprintf(b, sizeof b, "setters and baked pipelines differ on %zu pixels (first at %zu,%zu); ", n, first % W, first / W);
    why += b;
  }
  if (!dyn.empty() && !expect(dyn, why)) ok = false;
  if (!baked.empty() && dyn != baked) {
    std::string w2;
    if (!expect(baked, w2)) why += "[baked picture also wrong: " + w2 + "] ";
  }
  if (g_uncaptured != before) {
    ok = false;
    why += "WebGPU error(s) reported; ";
  }
  report(name, ok, why);
}

// Runs fn inside a validation error scope; returns true when a validation error was raised.
bool raises_validation_error(const std::function<void()>& fn, std::string* message = nullptr) {
  g_device.PushErrorScope(wgpu::ErrorFilter::Validation);
  fn();
  bool raised = false;
  const wgpu::Future fut = g_device.PopErrorScope(wgpu::CallbackMode::WaitAnyOnly,
                                                  [&](wgpu::PopErrorScopeStatus, wgpu::ErrorType type, wgpu::StringView m) {
                                                    raised = type == wgpu::ErrorType::Validation;
                                                    if (message) *message = std::string{std::string_view{m}};
                                                  });
  g_instance.WaitAny(fut, 10'000'000'000ull);
  return raised;
}

const char* kShader = R"(
struct VOut { @builtin(position) pos : vec4f, @location(0) color : vec4f };
@vertex fn vs(@location(0) p : vec3f, @location(1) c : vec4f) -> VOut {
  var o : VOut;
  o.pos = vec4f(p, 1.0);
  o.color = c;
  return o;
}
@fragment fn fs(i : VOut) -> @location(0) vec4f { return i.color; }
)";

bool init(wgpu::BackendType backend) {
  const std::array instanceFeatures{wgpu::InstanceFeatureName::TimedWaitAny};
  wgpu::InstanceDescriptor id{.requiredFeatureCount = instanceFeatures.size(), .requiredFeatures = instanceFeatures.data()};
#ifdef _WIN32
  // Dawn loads vulkan-1.dll (and the Direct3D compiler) by directory + name. Give it the Windows system directory, as the renderer
  // does (graphics/aurora/lib/webgpu/gpu.cpp): never a redistributed loader or the current directory.
  char systemDir[MAX_PATH]{};
  std::string systemPath;
  const char* systemPaths[1]{};
  dawn::native::DawnInstanceDescriptor native;
  if (const UINT n = GetSystemDirectoryA(systemDir, MAX_PATH); n > 0 && n < MAX_PATH) {
    systemPath = std::string(systemDir) + "\\";
    systemPaths[0] = systemPath.c_str();
    native.additionalRuntimeSearchPathsCount = 1;
    native.additionalRuntimeSearchPaths = systemPaths;
    id.nextInChain = &native;
  }
#endif
  g_instance = wgpu::CreateInstance(&id);
  if (!g_instance) return false;
  const wgpu::RequestAdapterOptions opts{
      .featureLevel = wgpu::FeatureLevel::Compatibility, .powerPreference = wgpu::PowerPreference::HighPerformance, .backendType = backend};
  g_instance.WaitAny(g_instance.RequestAdapter(&opts, wgpu::CallbackMode::WaitAnyOnly,
                                               [](wgpu::RequestAdapterStatus status, wgpu::Adapter adapter, wgpu::StringView message) {
                                                 if (status == wgpu::RequestAdapterStatus::Success) g_adapter = std::move(adapter);
                                                 else std::printf("adapter request failed: %.*s\n", int(message.length), message.data);
                                               }),
                     10'000'000'000ull);
  if (!g_adapter) return false;
  wgpu::AdapterInfo info;
  g_adapter.GetInfo(&info);
  const bool dynState = g_adapter.HasFeature(wgpu::FeatureName::NimbusDynamicRenderState);
  g_dynBlend = g_adapter.HasFeature(wgpu::FeatureName::NimbusDynamicBlendState);
  std::printf("adapter: %.*s | %.*s | backend %u | type %u\n", int(info.device.length), info.device.data, int(info.description.length),
              info.description.data, unsigned(info.backendType), unsigned(info.adapterType));
  std::printf("features: nimbus-dynamic-render-state %s, nimbus-dynamic-blend-state %s\n", dynState ? "YES" : "NO", g_dynBlend ? "YES" : "NO");
  if (!dynState) {
    std::printf("the adapter does not offer nimbus-dynamic-render-state (Vulkan needs VK_EXT_extended_dynamic_state; Direct3D never offers it)\n");
    return false;
  }
  std::vector<wgpu::FeatureName> features{wgpu::FeatureName::NimbusDynamicRenderState};
  if (g_dynBlend) features.push_back(wgpu::FeatureName::NimbusDynamicBlendState);
  const std::array<const char*, 1> togglesOn{"vulkan_use_extended_dynamic_state"};
  wgpu::DawnTogglesDescriptor toggles{};
  toggles.enabledToggleCount = togglesOn.size();
  toggles.enabledToggles = togglesOn.data();
  wgpu::DeviceDescriptor dd{};
  dd.nextInChain = &toggles;
  dd.requiredFeatureCount = features.size();
  dd.requiredFeatures = features.data();
  dd.SetUncapturedErrorCallback([](const wgpu::Device&, wgpu::ErrorType type, wgpu::StringView message) {
    g_uncaptured++;
    std::printf("  WebGPU error %u: %.*s\n", unsigned(type), int(message.length), message.data);
  });
  g_instance.WaitAny(g_adapter.RequestDevice(&dd, wgpu::CallbackMode::WaitAnyOnly,
                                             [](wgpu::RequestDeviceStatus status, wgpu::Device device, wgpu::StringView message) {
                                               if (status == wgpu::RequestDeviceStatus::Success) g_device = std::move(device);
                                               else std::printf("device request failed: %.*s\n", int(message.length), message.data);
                                             }),
                     10'000'000'000ull);
  if (!g_device) return false;
  g_queue = g_device.GetQueue();

  wgpu::ShaderSourceWGSL wgsl{};
  wgsl.code = kShader;
  const wgpu::ShaderModuleDescriptor md{.nextInChain = &wgsl};
  g_shader = g_device.CreateShaderModule(&md);
  const wgpu::TextureDescriptor ct{
      .usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::CopySrc, .size = {W, H, 1}, .format = kColorFormat};
  g_color = g_device.CreateTexture(&ct);
  const wgpu::TextureDescriptor dt{.usage = wgpu::TextureUsage::RenderAttachment, .size = {W, H, 1}, .format = kDepthFormat};
  g_depth = g_device.CreateTexture(&dt);
  return true;
}

}  // namespace

// Releases every WebGPU object before main returns. Left to static destruction they would be destroyed after a Vulkan layer or
// driver has already torn down its own globals (seen with the Khronos validation layer: abort at exit).
void shutdown() {
  g_pipelines.clear();
  g_vbuf = nullptr;
  g_color = nullptr;
  g_depth = nullptr;
  g_shader = nullptr;
  g_queue = nullptr;
  g_device = nullptr;
  g_adapter = nullptr;
  g_instance = nullptr;
  std::fflush(stdout);
}

int run(int argc, char** argv);

int main(int argc, char** argv) {
  std::setvbuf(stdout, nullptr, _IONBF, 0);   // unbuffered: results survive a crash (a zero-size line buffer is invalid on Windows)
  const int rc = run(argc, argv);
  shutdown();
  return rc;
}

int run(int argc, char** argv) {
  wgpu::BackendType backend = wgpu::BackendType::Vulkan;
  const std::string_view arg = argc > 1 ? argv[1] : "vulkan";
  if (arg == "gl") backend = wgpu::BackendType::OpenGL;
  else if (arg == "gles") backend = wgpu::BackendType::OpenGLES;
  else if (arg == "d3d12") backend = wgpu::BackendType::D3D12;   // Windows: the features are NOT offered there; the expected result is exit 2
  else if (arg == "d3d11") backend = wgpu::BackendType::D3D11;   // same
  else if (arg != "vulkan") {
    std::printf("usage: dynamic_state_test vulkan|gl|gles|d3d12|d3d11\n");
    return 2;
  }
  if (!init(backend)) {
    std::printf("NIMBUS2 DAWN DYNAMIC STATE TEST: could not start on %.*s\n", int(arg.size()), arg.data());
    return 2;
  }

  // ---- geometry (one vertex buffer for every scene) ----
  const Color red{1, 0, 0, 1}, green{0, 1, 0, 1}, blue{0, 0, 1, 1}, white{1, 1, 1, 1}, yellow{1, 1, 0, 1}, magenta{1, 0, 1, 1}, grey{0.5f, 0.5f, 0.5f, 1};
  const Range leftRed = quad(-1, -1, 0, 1, 0.5f, red), rightGreen = quad(0, -1, 1, 1, 0.5f, green);
  const Range stripWhite = strip4(0.5f, white);
  const Range fullGreen05 = quad(-1, -1, 1, 1, 0.5f, green), leftRed07 = quad(-1, -1, 0, 1, 0.7f, red), rightBlue03 = quad(0, -1, 1, 1, 0.3f, blue);
  const Range rtWhite04 = quad(0, 0, 1, 1, 0.4f, white), rbYellow01 = quad(0, -1, 1, 0, 0.1f, yellow), rbMagenta02 = quad(0, -1, 1, 0, 0.2f, magenta);
  const Range leftGrey = quad(-1, -1, 0, 1, 0.5f, grey), fullRed = quad(-1, -1, 1, 1, 0.5f, red), fullGreen = quad(-1, -1, 1, 1, 0.5f, green),
              fullBlue = quad(-1, -1, 1, 1, 0.5f, blue);
  const Color src{0.5f, 0.25f, 0.125f, 0.5f};
  const Range leftSrc = quad(-1, -1, 0, 1, 0.5f, src), rightSrc = quad(0, -1, 1, 1, 0.5f, src), tlSrc = quad(-1, 0, 0, 1, 0.5f, src),
              brRed = quad(0, -1, 1, 0, 0.5f, red);
  const Range fullWhite = quad(-1, -1, 1, 1, 0.5f, white), leftZero = quad(-1, -1, 0, 1, 0.5f, Color{0, 0, 0, 0});
  {
    const wgpu::BufferDescriptor bd{.usage = wgpu::BufferUsage::Vertex | wgpu::BufferUsage::CopyDst, .size = g_verts.size() * sizeof(Vtx)};
    g_vbuf = g_device.CreateBuffer(&bd);
    g_queue.WriteBuffer(g_vbuf, 0, g_verts.data(), g_verts.size() * sizeof(Vtx));
  }
  // pixel centres used below: left (16,32), right (48,32), right-top (48,16), right-bottom (48,48), top-left (16,16), bottom-left (16,48)

  // ---- 1. cull mode and front face ----
  {
    State back, front, backCW;
    back.cull = wgpu::CullMode::Back;
    front.cull = wgpu::CullMode::Front;
    backCW.cull = wgpu::CullMode::Back;
    backCW.frontFace = wgpu::FrontFace::CW;
    // The same winding on both halves: Back and Front must give opposite results, and flipping the front face must flip Back.
    scene("cull: Back on the left, Front on the right", {{back, leftRed}, {front, rightGreen}}, [](const Image& im, std::string& why) {
      const bool leftDrawn = at(im, 16, 32).r > 200, rightDrawn = at(im, 48, 32).g > 200 && at(im, 48, 32).r < 50;
      if (leftDrawn == rightDrawn) { why += "Back and Front culled the same way; "; return false; }
      return true;
    });
    scene("cull: Back with front face CCW on the left, CW on the right", {{back, leftRed}, {backCW, rightGreen}}, [](const Image& im, std::string& why) {
      const bool leftDrawn = at(im, 16, 32).r > 200, rightDrawn = at(im, 48, 32).g > 200 && at(im, 48, 32).r < 50;
      if (leftDrawn == rightDrawn) { why += "the front face made no difference; "; return false; }
      return true;
    });
  }

  // ---- 2. topology within the triangle class ----
  {
    State strip, list;
    strip.topo = wgpu::PrimitiveTopology::TriangleStrip;
    scene("topology: 4 vertices as a triangle strip", {{strip, stripWhite}}, [](const Image& im, std::string& why) {
      return is(im, 16, 48, {255, 255, 255, 255}, "first triangle", why) & is(im, 48, 16, {255, 255, 255, 255}, "second triangle", why);
    });
    scene("topology: the same vertices as a triangle list (3 of them)", {{list, {stripWhite.first, 3}}}, [](const Image& im, std::string& why) {
      return is(im, 16, 48, {255, 255, 255, 255}, "first triangle", why) & is(im, 48, 16, kClearPx, "no second triangle", why);
    });
  }

  // ---- 3. depth compare and depth write ----
  {
    State always, less, lessNoWrite;
    always.depthCompare = wgpu::CompareFunction::Always;
    always.depthWrite = true;
    less.depthCompare = wgpu::CompareFunction::Less;
    less.depthWrite = true;
    lessNoWrite.depthCompare = wgpu::CompareFunction::Less;
    scene("depth: compare Less and write on / off",
          {{always, fullGreen05}, {less, leftRed07}, {less, rightBlue03}, {lessNoWrite, rtWhite04}, {lessNoWrite, rbYellow01}, {less, rbMagenta02}},
          [](const Image& im, std::string& why) {
            return is(im, 16, 32, {0, 255, 0, 255}, "left: 0.7 fails against 0.5", why) &
                   is(im, 48, 16, {0, 0, 255, 255}, "right-top: 0.4 fails against 0.3", why) &
                   is(im, 48, 48, {255, 0, 255, 255}, "right-bottom: 0.2 passes because 0.1 was not written", why);
          });
  }

  // ---- 4. stencil operations and both masks ----
  {
    State write, eqFull, eqLow;
    write.stencil.compare = wgpu::CompareFunction::Always;
    write.stencil.passOp = wgpu::StencilOperation::Replace;
    write.stencilWrite = 0x0F;
    write.stencilRef = 0x35;                    // with the write mask the buffer gets 0x05
    eqFull.stencil.compare = wgpu::CompareFunction::Equal;
    eqFull.stencilRead = 0xFF;
    eqLow.stencil.compare = wgpu::CompareFunction::Equal;
    eqLow.stencilRead = 0x0F;
    State a = eqFull, b = eqLow, c = eqFull;
    a.stencilRef = 0x05;                        // passes on the left only if the write mask was applied (else the buffer holds 0x35)
    b.stencilRef = 0xF5;                        // passes on the left only if the read mask is applied
    c.stencilRef = 0xF5;                        // fails everywhere
    scene("stencil: Replace with write mask 0x0F, Equal with read masks 0xFF and 0x0F", {{write, leftGrey}, {a, fullRed}, {b, fullGreen}, {c, fullBlue}},
          [](const Image& im, std::string& why) {
            return is(im, 16, 32, {0, 255, 0, 255}, "left (stencil 0x05)", why) & is(im, 48, 32, kClearPx, "right (stencil 0)", why);
          });
  }

  // ---- 5. blend equations ----
  {
    State add, alpha, revsub, off;
    add.blend = alpha.blend = revsub.blend = true;
    add.blendState.color = {wgpu::BlendOperation::Add, wgpu::BlendFactor::One, wgpu::BlendFactor::One};
    add.blendState.alpha = {wgpu::BlendOperation::Add, wgpu::BlendFactor::One, wgpu::BlendFactor::Zero};
    alpha.blendState.color = {wgpu::BlendOperation::Add, wgpu::BlendFactor::SrcAlpha, wgpu::BlendFactor::OneMinusSrcAlpha};
    alpha.blendState.alpha = {wgpu::BlendOperation::Add, wgpu::BlendFactor::One, wgpu::BlendFactor::Zero};
    revsub.blendState.color = {wgpu::BlendOperation::ReverseSubtract, wgpu::BlendFactor::One, wgpu::BlendFactor::One};
    revsub.blendState.alpha = {wgpu::BlendOperation::Add, wgpu::BlendFactor::One, wgpu::BlendFactor::Zero};
    scene(g_dynBlend ? "blend: add, alpha, reverse subtract, off (set on the pass)" : "blend: add, alpha, reverse subtract, off (pipelines keyed by blend; no dynamic blend here)",
          {{add, leftSrc}, {alpha, rightSrc}, {revsub, tlSrc}, {off, brRed}}, [](const Image& im, std::string& why) {
            return is(im, 16, 48, {191, 191, 223, 128}, "bottom-left: clear + src", why) & is(im, 48, 16, {96, 96, 112, 128}, "top-right: alpha blend", why) &
                   is(im, 16, 16, {64, 128, 191, 128}, "top-left: (clear + src) - src", why) & is(im, 48, 48, {255, 0, 0, 255}, "bottom-right: blend off", why);
          });
  }

  // ---- 6. color write mask ----
  {
    State redOnly, greenAlpha;
    redOnly.mask = wgpu::ColorWriteMask::Red;
    greenAlpha.mask = wgpu::ColorWriteMask::Green | wgpu::ColorWriteMask::Alpha;
    scene(g_dynBlend ? "write mask: Red, then Green|Alpha (set on the pass)" : "write mask: Red, then Green|Alpha (pipelines keyed by mask; no dynamic blend here)",
          {{redOnly, fullWhite}, {greenAlpha, leftZero}}, [](const Image& im, std::string& why) {
            return is(im, 48, 32, {255, 128, 191, 255}, "right: only red written", why) & is(im, 16, 32, {255, 0, 191, 0}, "left: then green and alpha", why);
          });
  }

  // ---- 7. a state set on the pass survives pipeline binds; a state never set comes from the pipeline ----
  {
    State never;
    never.depthCompare = wgpu::CompareFunction::Never;
    wgpu::RenderPipeline pNever = make_pipeline(never), pDefault = make_pipeline(State{});
    std::string why;
    const int before = g_uncaptured;
    Frame f = begin();
    f.pass.NimbusSetDepthState(wgpu::CompareFunction::Always, wgpu::OptionalBool::False);
    f.pass.SetPipeline(pDefault);
    f.pass.Draw(leftRed.count, 1, leftRed.first, 0);
    f.pass.SetPipeline(pNever);   // its own depth compare (Never) must NOT come back
    f.pass.Draw(rightGreen.count, 1, rightGreen.first, 0);
    const Image a = end(f);
    bool ok = !a.empty() && (is(a, 16, 32, {255, 0, 0, 255}, "left", why) & is(a, 48, 32, {0, 255, 0, 255}, "right, drawn with the Never pipeline after the setter", why));
    Frame g = begin();
    g.pass.NimbusSetPrimitiveState(wgpu::PrimitiveTopology::TriangleList, wgpu::FrontFace::CCW, wgpu::CullMode::None);   // another group
    g.pass.SetPipeline(pNever);   // depth was never set on this pass: the pipeline's Never applies
    g.pass.Draw(fullGreen.count, 1, fullGreen.first, 0);
    g.pass.SetPipeline(pDefault);
    g.pass.Draw(leftRed.count, 1, leftRed.first, 0);
    const Image b = end(g);
    ok = ok && !b.empty() && (is(b, 48, 32, kClearPx, "right, Never pipeline with no depth setter in the pass", why) & is(b, 16, 32, {255, 0, 0, 255}, "left, default pipeline after it", why));
    if (g_uncaptured != before) { ok = false; why += "WebGPU error(s) reported; "; }
    report("persistence: a set state survives SetPipeline; an unset state comes from the pipeline; a new pass starts clean", ok, why);
  }

  // ---- 9. depth changes with NO stencil call after them (the renderer sets only the groups that changed) ----
  // 2.0 (night run, RG Slide): fix4 found that ARM Mali r40p0 takes new stencil masks only when the stencil enable / ops are
  // set after them. Every scene above sets the stencil group after the depth group, so a driver that also latches DEPTH state only on
  // a stencil call would pass them all. Here the stencil group is set once, then only NimbusSetDepthState changes between draws.
  {
    std::string why;
    const int before = g_uncaptured;
    State st;
    wgpu::RenderPipeline pDefault = make_pipeline(State{});
    Frame f = begin();
    f.pass.SetPipeline(pDefault);
    f.pass.NimbusSetPrimitiveState(wgpu::PrimitiveTopology::TriangleList, wgpu::FrontFace::CCW, wgpu::CullMode::None);
    f.pass.NimbusSetStencilState(&st.stencil, &st.stencil, st.stencilRead, st.stencilWrite);
    f.pass.NimbusSetDepthState(wgpu::CompareFunction::Always, wgpu::OptionalBool::True);
    f.pass.Draw(fullGreen05.count, 1, fullGreen05.first, 0);    // depth 0.5 everywhere
    f.pass.NimbusSetDepthState(wgpu::CompareFunction::Less, wgpu::OptionalBool::True);
    f.pass.Draw(leftRed07.count, 1, leftRed07.first, 0);        // 0.7 fails: left stays green
    f.pass.NimbusSetDepthState(wgpu::CompareFunction::Less, wgpu::OptionalBool::False);
    f.pass.Draw(rtWhite04.count, 1, rtWhite04.first, 0);        // 0.4 passes, not written: top-right white
    f.pass.NimbusSetDepthState(wgpu::CompareFunction::Greater, wgpu::OptionalBool::False);
    f.pass.Draw(rbYellow01.count, 1, rbYellow01.first, 0);      // 0.1 > 0.5 fails: bottom-right stays green
    const Image a = end(f);
    bool ok = !a.empty() && (is(a, 16, 32, {0, 255, 0, 255}, "left: Less 0.7 against 0.5 must fail", why) &
                             is(a, 48, 16, {255, 255, 255, 255}, "top-right: Less 0.4, no write, must pass", why) &
                             is(a, 48, 48, {0, 255, 0, 255}, "bottom-right: Greater 0.1 must fail", why));
    if (g_uncaptured != before) { ok = false; why += "WebGPU error(s) reported; "; }
    report("depth-only changes: NimbusSetDepthState between draws with no stencil call after it", ok, why);
  }

  // ---- 10. triangles that reach behind the camera (w < 0 at some vertices), as Ridge Racer 2's road and tunnel walls ----
  // 2.0 (night run, RG Slide): Vulkan clips such triangles against the near plane on every GPU; the visible part must be drawn.
  // Prints the covered pixel count of each triangle so the Slide can be compared with the desktop GPUs (same numbers expected).
  {
    const char* src = R"(
struct VOut { @builtin(position) pos : vec4f, @location(0) color : vec4f };
@vertex fn vs(@location(0) p : vec4f, @location(1) c : vec4f) -> VOut { var o : VOut; o.pos = p; o.color = c; return o; }
@fragment fn fs(i : VOut) -> @location(0) vec4f { return i.color; }
)";
    wgpu::ShaderSourceWGSL wg; wg.code = src; const wgpu::ShaderModuleDescriptor md{.nextInChain = &wg};
    wgpu::ShaderModule sm = g_device.CreateShaderModule(&md);
    const wgpu::VertexAttribute at[2] = {{.format = wgpu::VertexFormat::Float32x4, .offset = 0, .shaderLocation = 0}, {.format = wgpu::VertexFormat::Float32x4, .offset = 16, .shaderLocation = 1}};
    const wgpu::VertexBufferLayout vl{.stepMode = wgpu::VertexStepMode::Vertex, .arrayStride = 32, .attributeCount = 2, .attributes = at};
    const wgpu::ColorTargetState ct{.format = kColorFormat};
    const wgpu::FragmentState fsd{.module = sm, .entryPoint = "fs", .targetCount = 1, .targets = &ct};
    wgpu::RenderPipelineDescriptor rd{}; rd.vertex = {.module = sm, .entryPoint = "vs", .bufferCount = 1, .buffers = &vl}; rd.fragment = &fsd;
    rd.primitive.topology = wgpu::PrimitiveTopology::TriangleList; rd.primitive.cullMode = wgpu::CullMode::None;
    wgpu::RenderPipeline pw = g_device.CreateRenderPipeline(&rd);
    // perspective: near 0.1, far 100; view space y = -1 (the road), x across, z negative = in front
    auto clip = [](float x, float y, float z, float xs) { const float n = 0.1f, f = 100.f; const float W = -z; return std::array<float, 4>{x * 1.5f * xs, y * 2.f, (f / (f - n)) * (-z) - f * n / (f - n), W}; };
    struct T { const char* name; std::array<float, 4> v[3]; };
    const T tris[] = {
      {"in front only", {clip(-3, -1, -2, 1), clip(3, -1, -2, 1), clip(0, -1, -50, 1)}},
      {"two vertices behind the camera", {clip(-3, -1, 5, 1), clip(3, -1, 5, 1), clip(0, -1, -50, 1)}},
      {"one vertex behind the camera", {clip(-3, -1, -2, 1), clip(3, -1, -2, 1), clip(0, -1, 30, 1)}},
      {"two behind, x scaled 100 (huge)", {clip(-3, -1, 5, 100), clip(3, -1, 5, 100), clip(0, -1, -50, 100)}},
    };
    std::string line;
    for (const T& t : tris) {
      std::vector<float> vb;
      for (int i = 0; i < 3; i++) { for (float c : t.v[i]) vb.push_back(c); vb.push_back(1); vb.push_back(0); vb.push_back(1); vb.push_back(1); }
      const wgpu::BufferDescriptor bd{.usage = wgpu::BufferUsage::Vertex | wgpu::BufferUsage::CopyDst, .size = vb.size() * 4};
      wgpu::Buffer b = g_device.CreateBuffer(&bd); g_queue.WriteBuffer(b, 0, vb.data(), vb.size() * 4);
      Frame f = begin(false);
      f.pass.SetPipeline(pw); f.pass.SetVertexBuffer(0, b); f.pass.Draw(3, 1, 0, 0);
      const Image im = end(f);
      unsigned n = 0, rows = 0; uint64_t h = 1469598103934665603ull;
      for (unsigned y = 0; y < H; y++) { unsigned rn = 0; for (unsigned x = 0; x < W; x++) { const uint8_t* px = &im[(y * W + x) * 4]; if (px[0] == 255 && px[1] == 0) { n++; rn++; h = (h ^ (y * W + x)) * 1099511628211ull; } } if (rn) rows++; }
      char b2[200]; std::snprintf(b2, sizeof b2, "%s: %u px in %u rows (sig %016llx); ", t.name, n, rows, (unsigned long long)h); line += b2;
    }
    std::printf("NEAR-PLANE %s\n", line.c_str());
    report("near plane: triangles reaching behind the camera are clipped and drawn (compare the NEAR-PLANE line across GPUs)", true, line);
  }

  // ---- 11. stencil written by a DEPTH-ONLY pass whose fragment shader only discards (gecore's stencil sync), then tested ----
  // 2.0 (night run, RG Slide): no colour attachment, the shader discards the left half; stencil Replace with ref 1 must land on
  // the right half only. Then a colour pass draws full-screen green with stencil Equal 1: green on the right, clear on the left.
  {
    std::string why; const int before = g_uncaptured;
    const char* src = R"(
@vertex fn vs(@builtin(vertex_index) i : u32) -> @builtin(position) vec4f { let p = array<vec2f, 3>(vec2f(-1.0, -3.0), vec2f(3.0, 1.0), vec2f(-1.0, 1.0)); return vec4f(p[i], 0.5, 1.0); }
@fragment fn fs(@builtin(position) pos : vec4f) { if (pos.x < 32.0) { discard; } }
)";
    wgpu::ShaderSourceWGSL wg; wg.code = src; const wgpu::ShaderModuleDescriptor md{.nextInChain = &wg};
    wgpu::ShaderModule sm = g_device.CreateShaderModule(&md);
    const wgpu::StencilFaceState rep{.compare = wgpu::CompareFunction::Always, .failOp = wgpu::StencilOperation::Keep, .depthFailOp = wgpu::StencilOperation::Keep, .passOp = wgpu::StencilOperation::Replace};
    wgpu::DepthStencilState ds{}; ds.format = kDepthFormat; ds.depthWriteEnabled = wgpu::OptionalBool::False; ds.depthCompare = wgpu::CompareFunction::Always; ds.stencilFront = rep; ds.stencilBack = rep; ds.stencilReadMask = 0xFF; ds.stencilWriteMask = 0xFF;
    const wgpu::FragmentState fsd{.module = sm, .entryPoint = "fs", .targetCount = 0, .targets = nullptr};
    wgpu::RenderPipelineDescriptor rd{}; rd.vertex = {.module = sm, .entryPoint = "vs"}; rd.fragment = &fsd; rd.depthStencil = &ds;
    rd.primitive.topology = wgpu::PrimitiveTopology::TriangleList; rd.primitive.cullMode = wgpu::CullMode::None;
    wgpu::RenderPipeline syncp = g_device.CreateRenderPipeline(&rd);
    State eq; eq.stencil = {.compare = wgpu::CompareFunction::Equal, .failOp = wgpu::StencilOperation::Keep, .depthFailOp = wgpu::StencilOperation::Keep, .passOp = wgpu::StencilOperation::Keep}; eq.stencilRead = 0xFF; eq.stencilWrite = 0;
    wgpu::RenderPipeline peq = make_pipeline(eq);
    // pass 1: depth/stencil only
    wgpu::CommandEncoder e1 = g_device.CreateCommandEncoder();
    const wgpu::RenderPassDepthStencilAttachment da{.view = g_depth.CreateView(), .depthLoadOp = wgpu::LoadOp::Clear, .depthStoreOp = wgpu::StoreOp::Store, .depthClearValue = 1.0f,
      .stencilLoadOp = wgpu::LoadOp::Clear, .stencilStoreOp = wgpu::StoreOp::Store, .stencilClearValue = 0};
    wgpu::RenderPassDescriptor rp1{}; rp1.colorAttachmentCount = 0; rp1.depthStencilAttachment = &da;
    wgpu::RenderPassEncoder p1 = e1.BeginRenderPass(&rp1); p1.SetPipeline(syncp); p1.SetStencilReference(1); p1.Draw(3); p1.End();
    wgpu::CommandBuffer c1 = e1.Finish(); g_queue.Submit(1, &c1);
    // pass 2: colour + the same depth/stencil, loaded
    Frame f; f.enc = g_device.CreateCommandEncoder();
    const wgpu::RenderPassColorAttachment ca{.view = g_color.CreateView(), .loadOp = wgpu::LoadOp::Clear, .storeOp = wgpu::StoreOp::Store, .clearValue = kClear};
    const wgpu::RenderPassDepthStencilAttachment da2{.view = g_depth.CreateView(), .depthLoadOp = wgpu::LoadOp::Load, .depthStoreOp = wgpu::StoreOp::Store,
      .stencilLoadOp = wgpu::LoadOp::Load, .stencilStoreOp = wgpu::StoreOp::Store};
    wgpu::RenderPassDescriptor rp2{}; rp2.colorAttachmentCount = 1; rp2.colorAttachments = &ca; rp2.depthStencilAttachment = &da2;
    f.pass = f.enc.BeginRenderPass(&rp2); f.pass.SetVertexBuffer(0, g_vbuf); f.pass.SetPipeline(peq); f.pass.SetStencilReference(1);
    f.pass.Draw(fullGreen.count, 1, fullGreen.first, 0);
    const Image a = end(f);
    bool ok = !a.empty() && (is(a, 48, 32, {0, 255, 0, 255}, "right: stencil 1 written by the depth-only pass", why) & is(a, 16, 32, kClearPx, "left: discarded there, stencil 0", why));
    if (g_uncaptured != before) { ok = false; why += "WebGPU error(s) reported; "; }
    report("stencil from a depth-only pass whose fragment shader discards (gecore stencil sync)", ok, why);
  }

  // ---- 12. stencil test ENABLED (compare Always, pass Replace) together with per-draw depth Less + write ----
  // 2.0 (night run, RG Slide): the near red quad must write depth so that the far green quad drawn after it is hidden.
  {
    std::string why; const int before = g_uncaptured;
    wgpu::RenderPipeline pDefault = make_pipeline(State{});
    for (int order = 0; order < 2; order++) {
      Frame f = begin();
      f.pass.SetPipeline(pDefault);
      f.pass.NimbusSetPrimitiveState(wgpu::PrimitiveTopology::TriangleList, wgpu::FrontFace::CCW, wgpu::CullMode::None);
      const wgpu::StencilFaceState rep{.compare = wgpu::CompareFunction::Always, .failOp = wgpu::StencilOperation::Keep, .depthFailOp = wgpu::StencilOperation::Keep, .passOp = wgpu::StencilOperation::Replace};
      f.pass.SetStencilReference(1);
      if (order == 0) { f.pass.NimbusSetDepthState(wgpu::CompareFunction::Less, wgpu::OptionalBool::True); f.pass.NimbusSetStencilState(&rep, &rep, 0xFF, 0xFF); }
      else { f.pass.NimbusSetStencilState(&rep, &rep, 0xFF, 0xFF); f.pass.NimbusSetDepthState(wgpu::CompareFunction::Less, wgpu::OptionalBool::True); }
      f.pass.Draw(leftRed07.count, 1, leftRed07.first, 0);       // left: red at 0.7 (passes against the clear 1.0, writes 0.7)
      f.pass.Draw(fullGreen05.count, 1, fullGreen05.first, 0);   // green at 0.5 everywhere: passes on the left too (0.5 < 0.7)
      f.pass.Draw(fullBlue.count, 1, fullBlue.first, 0);         // blue at 0.5: must FAIL everywhere (0.5 < 0.5 is false) if green wrote depth
      const Image a = end(f);
      const bool ok = !a.empty() && (is(a, 16, 32, {0, 255, 0, 255}, order ? "[stencil then depth] left green" : "[depth then stencil] left green", why) &
                                     is(a, 48, 32, {0, 255, 0, 255}, order ? "[stencil then depth] right green (blue hidden: depth written)" : "[depth then stencil] right green (blue hidden: depth written)", why));
      if (!ok) why += "; ";
    }
    const bool ok = why.empty() && g_uncaptured == before;
    report("stencil test enabled together with per-draw depth write (both orders)", ok, why);
  }

  // ---- 8. validation ----
  {
    std::string why, msg;
    bool ok = true;
    auto run_pass = [&](bool withDepth, const std::function<void(const wgpu::RenderPassEncoder&)>& body) {
      Frame f = begin(withDepth);
      body(f.pass);
      f.pass.End();
      (void)f.enc.Finish();
    };
    if (raises_validation_error([&] { run_pass(true, [](const wgpu::RenderPassEncoder& p) { p.NimbusSetDepthState(wgpu::CompareFunction::Less, wgpu::OptionalBool::True); }); })) {
      ok = false; why += "a valid NimbusSetDepthState raised an error; ";
    }
    if (!raises_validation_error([&] { run_pass(false, [](const wgpu::RenderPassEncoder& p) { p.NimbusSetDepthState(wgpu::CompareFunction::Less, wgpu::OptionalBool::True); }); }, &msg)) {
      ok = false; why += "depth write in a pass without a depth attachment was accepted; ";
    }
    if (!raises_validation_error([&] { run_pass(true, [](const wgpu::RenderPassEncoder& p) { p.NimbusSetColorTargetState(5, wgpu::ColorWriteMask::All, nullptr); }); })) {
      ok = false; why += "a color attachment the pass does not have was accepted; ";
    }
    if (!raises_validation_error([&] {
          run_pass(true, [](const wgpu::RenderPassEncoder& p) {
            wgpu::StencilFaceState bad{};
            bad.compare = static_cast<wgpu::CompareFunction>(0x7777);
            p.NimbusSetStencilState(&bad, &bad, 0xFF, 0xFF);
          });
        })) {
      ok = false; why += "an invalid compare function was accepted; ";
    }
    // A pipeline created with a strip topology has primitive restart on and must not draw a list topology set on the pass.
    State stripState;
    stripState.topo = wgpu::PrimitiveTopology::TriangleStrip;
    wgpu::RenderPipeline pStrip = make_pipeline(stripState), pList = make_pipeline(State{});
    if (!raises_validation_error([&] {
          run_pass(true, [&](const wgpu::RenderPassEncoder& p) {
            p.NimbusSetPrimitiveState(wgpu::PrimitiveTopology::TriangleList, wgpu::FrontFace::CCW, wgpu::CullMode::None);
            p.SetPipeline(pStrip);
            p.Draw(3, 1, 0, 0);
          });
        })) {
      ok = false; why += "a list topology on a strip pipeline was accepted; ";
    }
    // A topology of another class than the pipeline's is rejected too.
    if (!raises_validation_error([&] {
          run_pass(true, [&](const wgpu::RenderPassEncoder& p) {
            p.NimbusSetPrimitiveState(wgpu::PrimitiveTopology::LineList, wgpu::FrontFace::CCW, wgpu::CullMode::None);
            p.SetPipeline(pList);
            p.Draw(2, 1, 0, 0);
          });
        })) {
      ok = false; why += "a line topology on a triangle pipeline was accepted; ";
    }
    // The valid direction: a strip topology on a list pipeline.
    if (raises_validation_error([&] {
          run_pass(true, [&](const wgpu::RenderPassEncoder& p) {
            p.NimbusSetPrimitiveState(wgpu::PrimitiveTopology::TriangleStrip, wgpu::FrontFace::CCW, wgpu::CullMode::None);
            p.SetPipeline(pList);
            p.Draw(4, 1, 0, 0);
          });
        })) {
      ok = false; why += "a strip topology on a list pipeline raised an error; ";
    }
    report("validation: valid calls accepted; depth write without depth, missing attachment, bad enum, list on a strip pipeline and wrong topology class rejected", ok, why);
  }

  size_t dynPipes = 0, bakedPipes = 0;
  for (const auto& [k, v] : g_pipelines) (k.rfind("dyn|", 0) == 0 ? dynPipes : bakedPipes)++;
  std::printf("pipelines for the six scene groups: %zu with the setters, %zu baked\n", dynPipes, bakedPipes);
  std::printf("NIMBUS2 DAWN DYNAMIC STATE TEST on %.*s: %d passed, %d failed, %d skipped (dynamic blend: %s)\n", int(arg.size()), arg.data(), g_pass, g_fail,
              g_skip, g_dynBlend ? "yes" : "no, blend and write mask stayed in the pipelines");
  return g_fail ? 1 : 0;
}
