// SPDX-License-Identifier: GPL-3.0-only
// Eye of Providence, GameCube: the EFB copies (GXCopyTex and GXCopyDisp) on a context's own device. They are made as
// the windowed renderer makes them (aurora gfx/common.cpp's resolve with gfx/tex_copy_conv.cpp, and gxcore's copy
// filter), with none of its globals, so a context never meets a window session's state.
//
// One copy, in the order the windowed renderer prefers (common.cpp, the resolve of an EFB pass), and where the window
// approximates, as the hardware does (each such place says so):
//   - the copy filter (gxcore efb_copy_filter_wgsl), for any vertical weights but the identity (the window: only when
//     the lines above or below count), or gamma, intensity, half scale or overflow; for a converted format the
//     filtered copy is then converted (the window converts without the filter);
//   - else the format conversion: I4, I8, IA4, IA8 (BT.601 Y in the hardware's integers), RGB565 and RGB5A3 (each
//     channel's top bits, as the texture decoder expands them; the window keeps 8 bits), the channel copies R4, RA4,
//     RA8, A8, R8, G8, B8, RG8 and GB8, and the depth copies Z4, Z8, Z8M, Z8L, Z16, Z16L and Z24X8 (which read the
//     depth buffer);
//   - else a linear blit, when the copy is scaled (half scale, or a display copy's vertical scale);
//   - else an exact copy of the texels.
// Copies read alpha 255 from an EFB with no alpha plane (RGB8_Z24, RGB565_Z16), as the hardware does; the window copies
// whatever its RGBA8 EFB holds. The vertical filter's neighbours are the console lines above and below (the window:
// the texels, which weakens it at scale > 1).
// Then the clear the copy asks for, of the copied rectangle only and of the planes enabled at copy time (colour, alpha,
// depth). In an RGBA6 EFB the clear colour is stored as the draw shader stores colours (6
// bits). A texture copy is kept by its guest destination address; a textured draw at that address reads it instead of
// guest RAM. The display copy makes the picture. Its alpha is opaque (an XFB has none), and a 1:1 display copy
// without a filter takes the EFB's texels exactly. A field display copy (GX_SetDispCopyFrame2Field) keeps the lines of
// one parity, after the filter when there is one.
// With capture on (set_capture), each copy is also kept as the bytes the console writes into main RAM
// (include/providence/gx_copy.h), at the console's size whatever the context's scale.
#pragma once

#include <webgpu/webgpu_cpp.h>
#include <nimbus/gxcore/gxcore.hpp>
#include <providence/gx_copy.h>

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace eop::gx_copy {

namespace gx = nimbus::gxcore;

constexpr unsigned kEfbWidth = 640, kEfbHeight = 528;   // the EFB in console pixels

// The context's EFB, as the backend owns it: colour RGBA8Unorm with RenderAttachment, TextureBinding and CopySrc;
// depth Depth32Float holding reversed Z (1 - z), with RenderAttachment and TextureBinding, or null when the backend
// has no depth buffer (depth copies are then refused). Both are (kEfbWidth x kEfbHeight) times the scale.
struct Efb {
  wgpu::Texture color, depth;
};

// A texture copy's result, by guest address: RGBA8Unorm at the context's scale, as the window keeps one.
struct CopyTexture {
  wgpu::Texture texture;
  wgpu::TextureView view;
  std::uint32_t gx_format = 0;          // the copy's GX texture format (EfbCopyCommand::format)
  std::uint32_t width = 0, height = 0;  // in texels at the context's scale (half scale already applied)
};

class Copier {
 public:
  Copier(const wgpu::Device& device, unsigned scale);

  // Why the backend must refuse this copy, before any GPU work; nullptr when it is supported. have_depth: the EFB has
  // a depth buffer.
  static const char* unsupported(const gx::EfbCopyCommand& copy, bool have_depth);

  // A new packet: no texture copies yet (a packet's picture never depends on an earlier packet), and a display copy
  // drawn since the last commit() is dropped.
  void begin_frame();

  // The copy, encoded between two EFB passes: the caller ends its pass before and begins the next one loading colour
  // and depth. Buffers the work needs are added to `keep` (alive until the submit). False with `error` set when the
  // copy cannot be made (unsupported() says why first).
  bool encode(wgpu::CommandEncoder& encoder, const gx::EfbCopyCommand& copy, const Efb& efb, std::vector<wgpu::Buffer>& keep,
              std::string& error);

  // The texture copy a textured draw at guest address `address` reads, or nullptr (decode guest RAM). As in the window,
  // a copy at the address wins whatever the draw's format and size; guest RAM does not change within a packet, so
  // the window's check that the CPU has not rewritten those bytes always holds here.
  const CopyTexture* texture_at(std::uint32_t address) const;

  // A frame's display copy is drawn into a back texture, never the picture. commit(), once the frame's GPU work is known
  // good, makes it the picture; without it the frame is discarded and the picture stays the last good one.
  void commit();

  // The last committed display copy's picture (RGBA8Unorm, CopySrc), and its size; null before one.
  const wgpu::Texture& picture() const { return front_; }
  unsigned width() const { return front_width_; }
  unsigned height() const { return front_height_; }

  // Copies as the console writes them into main RAM (gx_copy.h), from the next frame on: flags EOP_GC_CAPTURE_TEXTURES
  // and EOP_GC_CAPTURE_DISPLAY. 0 (the default) captures nothing and adds no GPU work, readback or texture.
  void set_capture(unsigned flags);
  // The copies of the last committed frame, in command order (two copies to one address are two entries). A frame
  // that is not committed leaves them as they were.
  unsigned copy_count() const { return unsigned(front_caps_.size()); }
  // Copy i: its info, and in dst its bytes, the rows packed tightly (bytes = rows * row_bytes). dst null or cap 0: the
  // info and the size only. A cap below the size leaves dst untouched (false, error set). The first read of a frame's
  // copies waits for its GPU work.
  bool read_copy(unsigned i, EopGcCopyInfo& info, void* dst, std::size_t cap, std::size_t& bytes, std::string& error);

 private:
  struct Rect { std::uint32_t x, y, width, height; };   // in texels of the scaled EFB
  // One captured copy: its info, and its texels at the console's size (RGBA8, as the copy holds them) in a readback
  // buffer until they are packed into the bytes.
  struct Capture {
    EopGcCopyInfo info{};
    wgpu::Buffer readback;
    std::uint32_t texels_w = 0, texels_h = 0, pitch = 0;
    std::vector<unsigned char> bytes;
    bool packed = false;
  };
  void capture(wgpu::CommandEncoder& encoder, const gx::EfbCopyCommand& copy, const Efb& efb, std::vector<wgpu::Buffer>& keep,
               std::string& error, bool& ok);
  bool pack(Capture& c, std::string& error);
  void downsample(wgpu::CommandEncoder& encoder, const Efb& efb, bool depth, std::vector<wgpu::Buffer>& keep);
  wgpu::Texture target(std::uint32_t address, bool display, std::uint32_t format, std::uint32_t width, std::uint32_t height);
  const wgpu::RenderPipeline& filter_pipeline(const gx::EfbCopyFilterKey& key, bool display);
  const wgpu::RenderPipeline& convert_pipeline(std::uint32_t format, bool display);
  const wgpu::RenderPipeline& exact_display_pipeline();
  const wgpu::RenderPipeline& field_pipeline();
  const wgpu::RenderPipeline& vertical_pipeline();
  const wgpu::RenderPipeline& clear_pipeline(bool color, bool alpha, bool depth, bool have_depth);
  wgpu::Buffer uniform(const void* data, std::size_t bytes, std::vector<wgpu::Buffer>& keep);
  wgpu::Texture scratch(std::uint32_t width, std::uint32_t height);   // a filtered copy, before its conversion
  void draw(wgpu::CommandEncoder& encoder, const wgpu::RenderPipeline& pipeline, const wgpu::BindGroup& group,
            const wgpu::Texture& dst, bool display);
  void clear(wgpu::CommandEncoder& encoder, const gx::EfbCopyCommand& copy, const Efb& efb, const Rect& rect,
             std::vector<wgpu::Buffer>& keep);

  wgpu::Device device_;
  unsigned scale_;
  wgpu::Sampler nearest_, linear_;
  std::map<std::uint32_t, CopyTexture> copies_;
  std::map<std::uint64_t, wgpu::RenderPipeline> pipelines_;   // (by kind and key; std::map: references stay valid)
  wgpu::Texture front_, back_, scratch_;   // (the picture, the frame's display copy, a filtered copy)
  unsigned front_width_ = 0, front_height_ = 0, back_width_ = 0, back_height_ = 0;
  bool pending_ = false;   // back_ holds a display copy not yet committed
  wgpu::Texture made_;     // the last encode's destination, and its size
  std::uint32_t made_width_ = 0, made_height_ = 0;
  std::uint32_t clamp_height_ = 0;   // a capture's whole tiles: the copy's own height, where its bottom clamp is (0: the
                                     // height encoded)
  unsigned capture_ = 0;   // EOP_GC_CAPTURE_* flags
  std::vector<Capture> back_caps_, front_caps_;   // (this frame's, and the last committed frame's)
  // Above scale 1, the copies again at the console's size: a copier of scale 1 reading the EFB averaged down
  std::unique_ptr<Copier> one_;
  wgpu::Texture one_color_, one_depth_;
};

}  // namespace eop::gx_copy
