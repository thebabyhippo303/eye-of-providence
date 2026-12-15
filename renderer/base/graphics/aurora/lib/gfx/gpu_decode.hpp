// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// GPU vertex decode, GPU half: record a plan's decode on the current render pass (GPU thread), and run a pass's
// decodes as one compute pass before it (render worker). See gpu_decode.cpp.
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include <webgpu/webgpu_cpp.h>

namespace nimbus::gxcore {
struct GpuDecodeBatch;
}

namespace aurora::gfx::gpu_decode {
// Called after the render and pipeline workers have joined.
void release_device_resources();

struct Dispatch {
  uint32_t uniformOffset = 0;  // the dispatch's Params in the shared uniform buffer
  uint32_t workgroups = 0;     // 64 vertices each (x)
  uint32_t workgroupsY = 1;    // past 65535 workgroups
  // The shared buffers its pass bound (set when the dispatch moves to the frame-level list, AURORA_UPLOAD_ONCE: a
  // buffer outgrown later in the frame is retired, not freed); null = the current ones.
  wgpu::Buffer uniform, storage, vertex, index;
};

// GPU thread, while recording: upload `batch` and record it on the current pass (or frame); its vertices go to the
// shared vertex buffer at byte offset `vertexByteOffset` (the plan's vertex range) plus each job's first plan vertex
// times the stride. Returns the block's storage word (the plan's index entry names it), UINT32_MAX when nothing was
// recorded.
uint32_t submit(const nimbus::gxcore::GpuDecodeBatch& batch, uint32_t vertexByteOffset);

// GPU index generation, GPU thread at a pass's seal (or the frame's end): the one dispatch for `count` plans whose
// index table (4 words each: first index in the frame's index buffer, index count, block word, vertex bias) sits at
// storage word `tableWord`, over the index words [firstWord, firstWord + words).
Dispatch make_index_dispatch(uint32_t tableWord, uint32_t count, uint32_t firstWord, uint32_t words);
// Render worker: one compute pass writing the indices of `list` into the shared index buffer (after the vertex
// decodes, before the render pass).
void encode_indices(const wgpu::CommandEncoder& cmd, const std::vector<Dispatch>& list);

// GPU thread, when a pass is sealed (or the frame ends): the one dispatch for `count` plans whose table (4 words
// each) sits at storage word `tableWord`, `total` vertices in all. Pushes its parameters to the uniform upload.
Dispatch make_dispatch(uint32_t tableWord, uint32_t count, uint32_t total);

// ---- Decode arenas (SAGAS_DECODE_ARENA, default on with AURORA_UPLOAD_ONCE) ----
// The decode thread writes a batch's raw bytes (vertex streams, array spans) straight into a mapped GPU buffer - an
// arena - instead of a vector the GPU thread then copies into the frame's storage upload (that copy was a tenth of the
// GPU thread). One arena serves one frame's batches: the decode thread closes it at each present, in stream order, so
// a frame's arenas are complete before the GPU thread ends that frame. The frame upload unmaps them and copies their
// bytes into the raw buffer the decode shader reads (binding 3); an arena maps again once no batch and no frame holds
// it (a batch drawn in a later frame - interpolation holds pictures - registers it there and it is copied again).
struct Arena;
using ArenaList = std::vector<std::pair<std::shared_ptr<void>, uint32_t>>;  // an Arena, its slot in the frame's raw buffer
// Live (once, before decoding): arenas only where batches are decoded in stream order on one thread.
void arena_set_allowed(bool allowed);
// Decode thread: point a new batch's raw area at the open arena (false: none free - the batch keeps its vector);
// arena_batch_done after the batch's last piece; arena_close at a present (before handing it on).
bool arena_attach(nimbus::gxcore::GpuDecodeBatch& batch);
void arena_batch_done(nimbus::gxcore::GpuDecodeBatch& batch);
void arena_close();
// Render worker, frame upload: unmap the frame's arenas and copy them into the raw buffer (before its decodes);
// after the frame packet let go of them, map every arena nothing holds any more.
void arena_upload(const wgpu::CommandEncoder& cmd, const ArenaList& list);
// Render worker, at a frame's upload: the GPU copy of guest RAM brought up to the frame's mirror sequence (the presents
// the GPU thread had processed when the frame began; gxcore gpu_mirror_*).
void mirror_upload(uint32_t seq);
void arena_recycle();

// Render worker: one compute pass running `list` (after the op's staging copy, before its render pass; or, with
// AURORA_UPLOAD_ONCE, every dispatch of the frame after the frame upload).
void encode(const wgpu::CommandEncoder& cmd, const std::vector<Dispatch>& list);

// Startup (GPU thread, once the device exists): build the decode and index pipelines now and tell whether the device
// took them. False: a driver that rejects the shaders (an old GL driver) - the renderer then decodes on the CPU.
bool prepare();

}  // namespace aurora::gfx::gpu_decode
