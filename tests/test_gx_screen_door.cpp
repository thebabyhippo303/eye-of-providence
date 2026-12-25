// SPDX-License-Identifier: GPL-3.0-only
// The copy filter above one texel per pixel: with a door step, a 1-pixel checkerboard (a screen-door mask) comes out as
// an even mix, as the console's three-line filter leaves it; stripes and plain areas keep every value; and without a
// door step the filter is the plain one.
#include <nimbus/gxcore/gxcore.hpp>

#include <webgpu/webgpu_cpp.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <random>
#include <string>
#include <vector>

namespace gx = nimbus::gxcore;
namespace {
constexpr uint32_t kSize = 64, kRow = kSize * 4;   // (256 bytes a row, as a copy to a buffer wants it)
using Picture = std::vector<uint8_t>;

wgpu::Device device(wgpu::Instance& in) {
  wgpu::Adapter ad;
  wgpu::RequestAdapterOptions o{};
  o.backendType = wgpu::BackendType::Vulkan;
  in.WaitAny(in.RequestAdapter(&o, wgpu::CallbackMode::WaitAnyOnly,
                               [&](wgpu::RequestAdapterStatus, wgpu::Adapter a, wgpu::StringView) { ad = std::move(a); }), UINT64_MAX);
  if (!ad) return {};
  wgpu::DeviceDescriptor d{};
  d.SetUncapturedErrorCallback([](const wgpu::Device&, wgpu::ErrorType, wgpu::StringView m) {
    std::fprintf(stderr, "device error: %.*s\n", int(m.length), m.data);
    std::exit(1);
  });
  wgpu::Device dev;
  in.WaitAny(ad.RequestDevice(&d, wgpu::CallbackMode::WaitAnyOnly,
                              [&](wgpu::RequestDeviceStatus, wgpu::Device x, wgpu::StringView) { dev = std::move(x); }), UINT64_MAX);
  return dev;
}

Picture paint(const std::function<void(uint32_t, uint32_t, uint8_t*)>& texel) {
  Picture p(size_t(kRow) * kSize, 255);
  for (uint32_t y = 0; y < kSize; ++y)
    for (uint32_t x = 0; x < kSize; ++x) texel(x, y, p.data() + y * kRow + x * 4);
  return p;
}
}  // namespace

int main() {
  const wgpu::InstanceFeatureName features[] = {wgpu::InstanceFeatureName::TimedWaitAny};
  wgpu::InstanceDescriptor id{};
  id.requiredFeatureCount = 1;
  id.requiredFeatures = features;
  auto in = wgpu::CreateInstance(&id);
  auto dev = in ? device(in) : wgpu::Device{};
  if (!dev) { std::puts("no Vulkan device: skipped"); return 77; }

  gx::EfbCopyFilterKey key{};
  key.all_copy_filter_coefs_needed = true;
  const std::string wgsl = gx::efb_copy_filter_wgsl(key);
  const wgpu::ShaderSourceWGSL source{{.code = wgsl.c_str()}};
  const wgpu::ShaderModuleDescriptor md{.nextInChain = &source};
  const auto module = dev.CreateShaderModule(&md);
  const wgpu::ColorTargetState target{.format = wgpu::TextureFormat::RGBA8Unorm};
  const wgpu::FragmentState fragment{.module = module, .entryPoint = "fs_main", .targetCount = 1, .targets = &target};
  const wgpu::RenderPipelineDescriptor pd{.vertex = {.module = module, .entryPoint = "vs_main"}, .fragment = &fragment};
  const auto pipe = dev.CreateRenderPipeline(&pd);
  const wgpu::SamplerDescriptor sd{};
  const auto nearest = dev.CreateSampler(&sd);
  const auto texture = [&](wgpu::TextureUsage usage) {
    const wgpu::TextureDescriptor d{.usage = usage, .size = {kSize, kSize}, .format = wgpu::TextureFormat::RGBA8Unorm};
    return dev.CreateTexture(&d);
  };
  const auto buffer = [&](uint64_t n, wgpu::BufferUsage u) { const wgpu::BufferDescriptor b{.usage = u, .size = n}; return dev.CreateBuffer(&b); };
  const auto filtered = [&](const Picture& picture, uint32_t door_step) {
    const auto from = texture(wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst);
    const auto to = texture(wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::CopySrc);
    const wgpu::TexelCopyTextureInfo at{.texture = from}, out{.texture = to};
    const wgpu::TexelCopyBufferLayout rows{.bytesPerRow = kRow, .rowsPerImage = kSize};
    const wgpu::Extent3D all{kSize, kSize};
    dev.GetQueue().WriteTexture(&at, picture.data(), picture.size(), &rows, &all);
    gx::EfbCopyFilterUniforms u{};
    u.src_size[0] = u.src_size[1] = 1.f;
    u.filter_coefficients[0] = u.filter_coefficients[2] = 16;   // the library's flicker filter: 1/4, 1/2, 1/4
    u.filter_coefficients[1] = 32;
    u.clamp_tb[1] = 1.f;
    u.pixel_height = 1.f / kSize;                               // one texel, as the window steps
    u.door_step = door_step;
    unsigned char block[64] = {};
    std::memcpy(block, &u, sizeof u);
    const auto ub = buffer(sizeof block, wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst);
    const auto rb = buffer(picture.size(), wgpu::BufferUsage::MapRead | wgpu::BufferUsage::CopyDst);
    dev.GetQueue().WriteBuffer(ub, 0, block, sizeof block);
    const wgpu::BindGroupEntry e[3] = {{.binding = 0, .sampler = nearest}, {.binding = 1, .textureView = from.CreateView()},
                                       {.binding = 2, .buffer = ub, .size = sizeof block}};
    const wgpu::BindGroupDescriptor bd{.layout = pipe.GetBindGroupLayout(0), .entryCount = 3, .entries = e};
    const wgpu::RenderPassColorAttachment color{.view = to.CreateView(), .loadOp = wgpu::LoadOp::Clear, .storeOp = wgpu::StoreOp::Store};
    const wgpu::RenderPassDescriptor rd{.colorAttachmentCount = 1, .colorAttachments = &color};
    const auto enc = dev.CreateCommandEncoder();
    const auto pass = enc.BeginRenderPass(&rd);
    pass.SetPipeline(pipe);
    pass.SetBindGroup(0, dev.CreateBindGroup(&bd));
    pass.Draw(3);
    pass.End();
    const wgpu::TexelCopyBufferInfo into{.layout = rows, .buffer = rb};
    enc.CopyTextureToBuffer(&out, &into, &all);
    const auto cb = enc.Finish();
    dev.GetQueue().Submit(1, &cb);
    bool ok = false;
    in.WaitAny(rb.MapAsync(wgpu::MapMode::Read, 0, picture.size(), wgpu::CallbackMode::WaitAnyOnly,
                           [&](wgpu::MapAsyncStatus s, wgpu::StringView) { ok = s == wgpu::MapAsyncStatus::Success; }), UINT64_MAX);
    if (!ok) { std::fprintf(stderr, "read back failed\n"); std::exit(1); }
    const auto* got = static_cast<const uint8_t*>(rb.GetConstMappedRange(0, picture.size()));
    return Picture(got, got + picture.size());
  };

  constexpr uint8_t front[3] = {200, 40, 90}, behind[3] = {20, 180, 130};
  unsigned bad = 0;
  // the largest difference of any channel, away from the picture's border by `rim` texels
  const auto apart = [](const Picture& a, const Picture& b, uint32_t rim) {
    int most = 0;
    for (uint32_t y = rim; y < kSize - rim; ++y)
      for (uint32_t x = rim * 4; x < (kSize - rim) * 4; ++x) most = std::max(most, std::abs(int(a[y * kRow + x]) - int(b[y * kRow + x])));
    return most;
  };
  const auto expect = [&](const char* what, int got, int lo, int hi) {
    if (got < lo || got > hi) { ++bad; std::fprintf(stderr, "%s: %d levels apart, wanted %d to %d\n", what, got, lo, hi); }
  };
  for (uint32_t scale : {2u, 3u, 4u}) {
    const uint32_t step = gx::screen_door_step(float(scale), float(scale));
    const auto two = [&](auto&& which) {
      return paint([&](uint32_t x, uint32_t y, uint8_t* t) { std::memcpy(t, which(x / scale, y / scale) ? front : behind, 3); });
    };
    const Picture board = two([](uint32_t x, uint32_t y) { return ((x + y) & 1u) != 0; });
    const Picture even = paint([&](uint32_t, uint32_t, uint8_t* t) { for (int c = 0; c < 3; ++c) t[c] = uint8_t((front[c] + behind[c]) / 2); });
    const Picture upright = two([](uint32_t x, uint32_t) { return (x & 1u) != 0; }), level = two([](uint32_t, uint32_t y) { return (y & 1u) != 0; });
    expect("the mask without its step", apart(filtered(board, 0), even, 2 * scale), 30, 255);
    expect("the mask as an even mix", apart(filtered(board, step), even, 2 * scale), 0, 2);
    expect("upright stripes", apart(filtered(upright, step), filtered(upright, 0), 2 * scale), 0, 1);
    expect("level stripes", apart(filtered(level, step), filtered(level, 0), 2 * scale), 0, 1);
    expect("a plain area", apart(filtered(even, step), even, 0), 0, 1);
  }
  if (gx::screen_door_step(1.f, 1.f) != 0u) { ++bad; std::fprintf(stderr, "one texel per pixel needs no step\n"); }
  // without a step: exactly the three weighted lines
  std::mt19937 rng(20261224);
  const Picture noise = paint([&](uint32_t, uint32_t, uint8_t* t) { for (int c = 0; c < 3; ++c) t[c] = uint8_t(rng() >> 11); });
  const Picture lines = paint([&](uint32_t x, uint32_t y, uint8_t* t) {
    const auto at = [&](uint32_t row, int c) { return uint32_t(noise[row * kRow + x * 4 + c]); };
    for (int c = 0; c < 3; ++c) t[c] = uint8_t((at(y ? y - 1 : 0, c) * 16 + at(y, c) * 32 + at(std::min(y + 1, kSize - 1), c) * 16) >> 6);
  });
  expect("the plain filter", apart(filtered(noise, 0), lines, 1), 0, 1);
  if (!bad) std::puts("A screen-door mask comes out as an even mix; stripes, areas and the plain filter are unchanged");
  return bad ? 1 : 0;
}
