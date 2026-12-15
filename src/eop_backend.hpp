// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <webgpu/webgpu_cpp.h>
#include <providence/gx_copy.h>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace eop {
// References stay valid until after Backend destruction. Device and queue are
// exclusive to this context. No renderer state is shared with a window.
struct Gpu {
  wgpu::Instance instance;
  wgpu::Adapter adapter;
  wgpu::Device device;
  wgpu::Queue queue;
};
class Backend {
 public:
  virtual ~Backend() = default;
  virtual bool submit(const void* data, size_t bytes, std::string& error) = 0;
  virtual unsigned width() const = 0;
  virtual unsigned height() const = 0;
  virtual bool read_rgba8(std::vector<uint8_t>& rgba, std::string& error) = 0;
  // GC (providence/gx_copy.h): the EFB copies of the last drawn frame as the console writes them into RAM, from the next
  // submit on when capture_copies asks for them. Other consoles make no EFB copies.
  virtual bool capture_copies(unsigned flags, std::string& error) {
    (void)flags;
    error = "this console makes no EFB copies";
    return false;
  }
  virtual unsigned copy_count() const { return 0; }
  virtual bool read_copy(unsigned i, EopGcCopyInfo& info, void* dst, size_t cap, size_t& bytes, std::string& error) {
    (void)i; (void)info; (void)dst; (void)cap;
    bytes = 0;
    error = "this console makes no EFB copies";
    return false;
  }
};
// Convenience readback of a 2D CopySrc texture into tightly packed RGBA8 rows.
bool read_texture(const Gpu& gpu, const wgpu::Texture& texture, unsigned width, unsigned height,
                  std::vector<uint8_t>& rgba, std::string& error);
std::unique_ptr<Backend> make_gc(const Gpu& gpu, unsigned scale, std::string& error);
// GC options; the defaults are the offscreen path as shipped. compact_vertices: the
// planner repacks each draw's vertices into the compact layout the window uses (only the inputs the shader reads,
// colours as unorm8). window_texgen_q: texture coordinates divided as the window divides them (only STQ texgens, by
// max(q, 1e-6)) instead of the hardware's rule (gxcore WgslOptions::texgen_q_divide), for comparisons with the window.
// gpu_texture_decode: the textures are decoded by the window's compute shader on the context's device instead of the
// CPU decoder (the same RGBA8; eop_gc_texdecode.hpp).
struct GcOptions {
  bool compact_vertices = false;
  bool window_texgen_q = false;
  bool gpu_texture_decode = false;
  // efb_requantize: in an RGBA6_Z24 or RGB565_Z16 EFB, the results of draws through the GPU's blend unit (a blend, a
  // subtraction, a logic op made by blending) are kept in the format's bits again, as the EFB holds them
  // (eop_gc_efb_format.hpp): kept until something reads them, then one EFB copy and one pass over what they wrote. Off
  // (the default, Dolphin's behaviour): they stay 8-bit until a copy takes their top bits.
  bool efb_requantize = false;
};
std::unique_ptr<Backend> make_gc(const Gpu& gpu, unsigned scale, const GcOptions& options, std::string& error);
std::unique_ptr<Backend> make_gba(const Gpu& gpu, unsigned scale, std::string& error);
}  // namespace eop
