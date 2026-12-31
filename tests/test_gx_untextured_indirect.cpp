// SPDX-License-Identifier: GPL-3.0-only
// A draw with no resolved texture declares no texture binding, so indirect state left on it must not make the
// fragment shader sample one: the WGSL compiles. A textured draw keeps its indirect lookup. WGSL is checked by
// Dawn's front end, so the null adapter is enough where there is no GPU.
#include <nimbus/gxcore/shader.hpp>

#include <webgpu/webgpu_cpp.h>

#include <cstdio>
#include <string>

namespace gx = nimbus::gxcore;
namespace {

wgpu::Device device(wgpu::Instance& in) {
  wgpu::Adapter ad;
  for (const auto backend : {wgpu::BackendType::Vulkan, wgpu::BackendType::Null}) {
    wgpu::RequestAdapterOptions o{};
    o.backendType = backend;
    in.WaitAny(in.RequestAdapter(&o, wgpu::CallbackMode::WaitAnyOnly,
                                 [&](wgpu::RequestAdapterStatus, wgpu::Adapter a, wgpu::StringView) { ad = std::move(a); }),
               UINT64_MAX);
    if (ad) break;
  }
  if (!ad) return {};
  // The renderer's shaders use dual-source blending only with destination alpha, which these keys leave off.
  wgpu::DeviceDescriptor d{};
  d.SetUncapturedErrorCallback([](const wgpu::Device&, wgpu::ErrorType, wgpu::StringView) {});
  wgpu::Device dev;
  in.WaitAny(ad.RequestDevice(&d, wgpu::CallbackMode::WaitAnyOnly,
                              [&](wgpu::RequestDeviceStatus, wgpu::Device x, wgpu::StringView) { dev = std::move(x); }),
             UINT64_MAX);
  return dev;
}

bool compiles(wgpu::Instance& in, const wgpu::Device& dev, const std::string& wgsl, const char* what) {
  const wgpu::ShaderSourceWGSL source{{.code = wgsl.c_str()}};
  const wgpu::ShaderModuleDescriptor md{.nextInChain = &source};
  const auto module = dev.CreateShaderModule(&md);
  bool ok = false;
  in.WaitAny(module.GetCompilationInfo(
                 wgpu::CallbackMode::WaitAnyOnly,
                 [&](wgpu::CompilationInfoRequestStatus status, const wgpu::CompilationInfo* info) {
                   ok = status == wgpu::CompilationInfoRequestStatus::Success && info != nullptr;
                   for (size_t i = 0; ok && i < info->messageCount; ++i) {
                     if (info->messages[i].type != wgpu::CompilationMessageType::Error) continue;
                     const wgpu::StringView m = info->messages[i].message;
                     std::fprintf(stderr, "%s: %.*s\n", what, int(m.length), m.data);
                     ok = false;
                   }
                 }),
             UINT64_MAX);
  return ok;
}

// One TEV stage with a bump-alpha indirect lookup through indirect stage 0, one texgen.
gx::ShaderKey indirect_key(bool textured) {
  gx::ShaderKey key{};
  key.tev_valid = 1u;
  key.num_tex_gens = 1u;
  key.tex_gens[0].enabled = 1u;
  key.textured = textured ? 1u : 0u;
  key.num_tev_stages = 1u;
  key.num_ind_stages = 1u;
  key.n_indirect_stages_used = 1u;
  gx::TevStageKey& stage = key.tev_stages[0];
  stage.tevorders_enable = 1u;
  stage.tevorders_colorchan = 5u;
  stage.cc_d = 10u;  // the rasterised colour, so bump alpha is read
  stage.ind_bs = 1u;
  stage.ind_matrix_index = 1u;
  stage.ind_active = 1u;
  return key;
}

}  // namespace

int main() {
  const wgpu::InstanceFeatureName features[] = {wgpu::InstanceFeatureName::TimedWaitAny};
  wgpu::InstanceDescriptor id{};
  id.requiredFeatureCount = 1;
  id.requiredFeatures = features;
  auto in = wgpu::CreateInstance(&id);
  auto dev = in ? device(in) : wgpu::Device{};
  if (!dev) { std::puts("no WebGPU adapter: skipped"); return 77; }

  const std::string untextured = gx::draw_shader_wgsl(indirect_key(false));
  const std::string textured = gx::draw_shader_wgsl(indirect_key(true));
  int bad = 0;
  if (!compiles(in, dev, untextured, "untextured indirect draw")) ++bad;
  if (!compiles(in, dev, textured, "textured indirect draw")) ++bad;
  if (textured.find("textureSample(tex0") == std::string::npos || textured.find("ind0") == std::string::npos) {
    std::fputs("textured indirect draw: the indirect lookup is missing\n", stderr);
    ++bad;
  }
  if (!bad) std::puts("untextured and textured indirect draws compile");
  return bad ? 1 : 0;
}
