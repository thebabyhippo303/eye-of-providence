// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
//
// Plane capture: the EFB colour (and depth, and what a copy wrote to guest RAM) at chosen checkpoints, for frame
// digests and frame dumps. A display copy arms a checkpoint; the render pass that takes it encodes a copy of its
// colour target into a staging buffer; after the frame's work is submitted the buffers are mapped, and once they land
// the checkpoint comes out of take_completed() as a PlaneSet, in checkpoint order.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include <webgpu/webgpu_cpp.h>

namespace aurora::gfx::plane_capture {

// One checkpoint: frame number, ordinal within the frame, draw or copy number, and whether it is the end of a frame
// (else an EFB copy). Callers brace-initialise it in this field order.
struct Checkpoint {
  uint32_t f = 0, o = 0, n = 0;
  bool frame_end{};
};

// What one checkpoint collected: colour RGBA8 and depth (Z24 in bits 0-23) planes of color_w x color_h / depth_w x
// depth_h, and the bytes its copy wrote.
struct PlaneSet {
  Checkpoint key;
  std::vector<uint8_t> color;
  uint32_t color_w = 0, color_h = 0;
  std::vector<uint32_t> depth;
  uint32_t depth_w = 0, depth_h = 0;
  std::vector<uint8_t> copy_bytes;
  bool has_color = false, has_depth = false, has_copy_bytes = false;
};

void set_enabled(bool on);
bool capturing() noexcept;

// Arms a checkpoint (ignored while disabled); the next render pass takes it.
void arm(const Checkpoint& key);
// Takes the armed checkpoint: false when none is armed.
bool take_arm(Checkpoint* key);
// The key take_arm handed out last; false before the first.
bool last_taken_key(Checkpoint* key);

// Render thread: a copy of the colour target `color` (size `extent`) into a staging buffer for checkpoint `key`.
void encode_color_snapshot(const wgpu::CommandEncoder& encoder, const wgpu::Texture& color, wgpu::Extent3D extent,
                           const Checkpoint& key);
// Once the encoder's work is submitted: the staging buffers start mapping.
void after_submit();
// Drives pending maps; true when no snapshot is still in flight (always true while disabled).
bool poll();

// The bytes a copy wrote for checkpoint `key`.
void record_copy_bytes(const Checkpoint& key, const uint8_t* data, size_t size);
// Every finished checkpoint, in order.
std::vector<PlaneSet> take_completed();

}  // namespace aurora::gfx::plane_capture
