// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// GPU texture decode (backend-v2 step 2): a texture-cache miss uploads the raw GX texels (and the TLUT entries in use)
// instead of RGBA8, and a compute pass writes the RGBA8 texels the CPU decoder (src/texture_decode.cpp) would have
// written: same tile walk, same bit-replicating expansion, same CMPR blends, same TLUT range rule. See the .cpp.
#include <cstdint>
#include <vector>

#include <webgpu/webgpu_cpp.h>

#include "common.hpp"

namespace aurora::gfx::tex_gpu_decode {
// Called after the render and pipeline workers have joined.
void release_device_resources();

// One texture's decode: its parameters (copied into the batch table at seal time) and the copy into its texture.
struct Job {
  uint32_t params[11]{};       // texel byte address, TLUT byte address, format, width, height, TLUT format, TLUT
                               // entries, scratch byte offset, row bytes, 0, 0
  uint32_t scratchOffset = 0;  // RGBA8 rows in the decode scratch buffer (rows padded to 256 bytes)
  uint32_t rowBytes = 0;
  uint32_t width = 0, height = 0;
  TextureHandle dst;
};

// All decodes of a pass (or, with AURORA_UPLOAD_ONCE, of the frame) as one dispatch over their texels.
struct Batch {
  uint32_t uniformOffset = 0;
  uint32_t groupsX = 0, groupsY = 1;
};

// On by default on desktops (SAGAS_GPU_TEXDECODE=0: the CPU decodes; =1: also on Android). The CPU decoder writes one
// texel at a time: a scene that brings in hundreds of textures at once held the GPU thread for tens of milliseconds a
// picture. tests/test_gx_texture_decode.cpp compares both decoders byte for byte.
bool enabled();

// GPU thread, while recording a render pass: create the RGBA8 texture and record its decode on the current pass.
// Returns an empty handle (nothing recorded) when the CPU must decode: an unknown format, short texels, a palette
// format without its TLUT, no open render pass, or the pass's scratch budget spent.
TextureHandle decode(uint32_t format, uint32_t width, uint32_t height, const uint8_t* src, uint32_t srcSize,
                     const uint8_t* tlut, uint32_t tlutFormat, uint32_t tlutEntries);

// GPU thread, when a pass is sealed (or the frame ends): the table of `jobs` (12 words each: first texel ordinal and
// the job's parameters) into the storage upload and the batch's one dispatch. Empty batch for no jobs.
Batch make_batch(const std::vector<Job>& jobs);

// Render worker: one compute pass running the batch, then the copies into the textures (after the op's staging copy,
// before the pass - also when the pass itself is skipped, since the textures outlive it).
void encode(const wgpu::CommandEncoder& cmd, const Batch& batch, const std::vector<Job>& jobs);

}  // namespace aurora::gfx::tex_gpu_decode
