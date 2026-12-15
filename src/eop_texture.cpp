// SPDX-License-Identifier: GPL-3.0-only
#include "eop_backend.hpp"
#include <algorithm>
#include <cstring>

namespace eop {
bool read_texture(const Gpu& gpu, const wgpu::Texture& texture, unsigned w, unsigned h,
                  std::vector<uint8_t>& rgba, std::string& error) {
  if (!texture || !w || !h || w > texture.GetWidth() || h > texture.GetHeight() ||
      w > (UINT32_MAX-255)/4 || h > SIZE_MAX / (size_t(w)*4+255)) {
    error = "Invalid readback dimensions.";
    return false;
  }
  auto format = texture.GetFormat();
  bool bgra = format == wgpu::TextureFormat::BGRA8Unorm || format == wgpu::TextureFormat::BGRA8UnormSrgb;
  if (!bgra && format != wgpu::TextureFormat::RGBA8Unorm && format != wgpu::TextureFormat::RGBA8UnormSrgb) {
    error = "Readback requires an RGBA8 or BGRA8 texture.";
    return false;
  }
  const uint32_t row = (w * 4 + 255) & ~255u;
  wgpu::BufferDescriptor desc{};
  desc.size = uint64_t(row) * h;
  desc.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::MapRead;
  auto buffer = gpu.device.CreateBuffer(&desc);
  auto encoder = gpu.device.CreateCommandEncoder();
  wgpu::TexelCopyTextureInfo from{};
  from.texture = texture;
  wgpu::TexelCopyBufferInfo to{};
  to.buffer = buffer;
  to.layout.bytesPerRow = row;
  to.layout.rowsPerImage = h;
  wgpu::Extent3D extent{w,h,1};
  encoder.CopyTextureToBuffer(&from,&to,&extent);
  auto commands = encoder.Finish();
  gpu.queue.Submit(1,&commands);
  auto ready = std::make_shared<bool>(false);
  auto future = buffer.MapAsync(wgpu::MapMode::Read,0,desc.size,wgpu::CallbackMode::WaitAnyOnly,
      [ready](wgpu::MapAsyncStatus status, wgpu::StringView) { *ready = status == wgpu::MapAsyncStatus::Success; });
  if (gpu.instance.WaitAny(future, 10000000000ull) != wgpu::WaitStatus::Success || !*ready) {
    error = "GPU buffer readback failed or timed out.";
    return false;
  }
  auto* pixels = static_cast<const uint8_t*>(buffer.GetConstMappedRange());
  if (!pixels) { error = "No data in the mapped buffer."; return false; }
  rgba.resize(size_t(w)*h*4);
  for (unsigned y=0; y<h; ++y)
    std::memcpy(rgba.data() + size_t(y)*w*4, pixels + size_t(y)*row, size_t(w)*4);
  buffer.Unmap();
  if (bgra) for (size_t i=0; i<rgba.size(); i+=4) std::swap(rgba[i],rgba[i+2]);
  return true;
}
}  // namespace eop
