// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// GPU vertex decode (backend-v2 step 1). A deferred batch piece is not decoded on the CPU: the decode thread copies the
// raw bytes the draws reference (their vertex streams and the index span of every guest array they read) into one
// word block, and a compute pass on the GPU writes the compact vertices the CPU decoder would have written (same
// layout, same component math: integer components times an exact power of two, f32 components passed through by bit
// pattern, colours widened by bit replication). The draw pipelines and vertex shaders are unchanged.
//
// Block layout (32-bit words; byte offsets inside the raw area are relative to its start):
//   header  [0] job count  [1] format count  [2] jobs word offset  [3] formats word offset  [4] arrays word offset
//           [5] raw word offset  [6] vertex count (all jobs)  [7] vertex stride in bytes
//   job     8 words: GPU vertex ordinal (vertices of earlier jobs), vertex count, format index, array-set index,
//           stream byte offset, default position-matrix row, first plan vertex, stream bytes per vertex | byte
//           dequantisation << 31
//   format  kGpuFormatWords words: entry count, texture-matrix-index output byte offset (kGpuNone: none), 0, 0, then
//           kGpuMaxEntries entries of kGpuEntryWords words:
//             w0 kind | attr << 8 | VCD type << 16 | component/colour format << 24
//             w1 component count | frac << 8 | output slot << 16
//             w2 element bytes | stream offset in the vertex << 16
//             w3..w5 outputs: byte offset in the vertex (low 16 bits; 0xFFFF none) | scalar offset in the element << 16
//   arrays  64 words per array set: for each of the 16 CP attributes: raw byte offset of its span, stride, first
//           index of the span, span bytes
//   raw     the vertex streams, then the array spans (each word-aligned)
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace nimbus::gxcore {

struct DrawPlan;
struct DeferredVertices;
struct DecodeScratch;

inline constexpr std::uint32_t kGpuNone = 0xFFFFFFFFu;
inline constexpr std::uint32_t kGpuMaxEntries = 24u;
inline constexpr std::uint32_t kGpuEntryWords = 6u;
inline constexpr std::uint32_t kGpuFormatWords = 4u + kGpuMaxEntries * kGpuEntryWords;
inline constexpr std::uint32_t kGpuJobWords = 8u;
inline constexpr std::uint32_t kGpuArraySetWords = 64u;
inline constexpr std::uint32_t kGpuIndexJobWords = 4u;

// The block's parts; the GPU thread writes the header and copies each part straight into the frame's storage upload.
struct GpuDecodeBatch {
  std::vector<std::uint32_t> jobs;     // kGpuJobWords per job, in plan vertex order
  std::vector<std::uint32_t> formats;  // kGpuFormatWords per format
  std::vector<std::uint32_t> arrays;   // kGpuArraySetWords per array set
  std::vector<std::uint8_t> raw;       // vertex streams, then array spans
  std::vector<std::uint32_t> format_keys;  // 5 words per format (VCD lo/hi, VAT A/B/C): dedup within the batch
  std::uint32_t vertex_count = 0;      // vertices the compute pass writes
  std::uint32_t stride = 0;            // compact vertex stride (bytes)
  // The plan vertices the CPU filled, as (first vertex, count) pairs in order: the GPU thread uploads only these
  // (scanning every job for the gaps between them was 27% of record_plan_draw). cpu_ranges_valid false: not recorded
  // (the GPU thread falls back to the scan).
  std::vector<std::uint32_t> cpu_ranges;
  bool cpu_ranges_valid = false;
  std::uint32_t array_bytes = 0;       // bytes of `raw` that are array spans (statistics)
  // GPU index generation (reserve_gpu_indices): the lazy draws of the batch's GPU pieces get their triangle-list indices
  // from the renderer's index pass instead of the CPU, and plan.indices keeps a hole of their size (never written on
  // the CPU). kGpuIndexJobWords per draw: [0] its first index (plan index position), [1] index count, [2] first plan
  // vertex | GX primitive << 16 | flat << 24, [3] vertex count (the 16-bit count the topology takes). index_cpu: the
  // plan index ranges the CPU filled, as (first, count) pairs in order, for the GPU thread's copy (index_cpu_valid
  // false: not recorded; the GPU thread copies every index and the pass overwrites the holes).
  std::vector<std::uint32_t> index_jobs;
  std::vector<std::uint32_t> index_cpu;
  bool index_cpu_valid = false;
  // Raw bytes written straight into GPU-visible memory instead of `raw` (a decode arena, aurora gpu_decode.cpp): ext
  // the batch's region, ext_size the bytes written, ext_cap its room, ext_offset where the region starts in its arena.
  // `arena` keeps the arena alive while the batch exists (opaque here). ext == nullptr: the bytes are in `raw`.
  std::uint8_t* ext = nullptr;
  std::size_t ext_size = 0, ext_cap = 0;
  std::uint32_t ext_offset = 0;
  std::shared_ptr<void> arena;
  std::size_t raw_size() const { return ext != nullptr ? ext_size : raw.size(); }
  bool empty() const { return jobs.empty(); }
};

// The path is on by default, chosen by load (SAGAS_GPU_DECODE=1 always, =0 never; exact on the gates). Reasons the CPU must keep
// decoding (bit mask, set by the features that read decoded vertices on the CPU): interpolation, lighting / world
// effects, diagnostics.
enum GpuDecodeBlock : std::uint32_t {
  kGpuDecodeBlockInterp = 1u,
  kGpuDecodeBlockEffects = 2u,
  kGpuDecodeBlockDiagnostics = 4u,
  kGpuDecodeBlockDevice = 8u,  // the device did not take the decode shaders (the renderer sets it at startup)
  kGpuDecodeBlockLoad = 16u,  // auto mode: the GPU is the bottleneck and the CPU side has room (the renderer sets it)
};
bool gpu_decode_enabled();
// SAGAS_GPU_DECODE unset (or "auto"): the renderer moves decode between the CPU and the GPU by load
// (kGpuDecodeBlockLoad). CPU and GPU decode give the same frames, so the choice never changes the output.
bool gpu_decode_auto();
// SAGAS_GPU_DECODE=2: verify mode. The CPU decodes as without the path (and draws its vertices); every piece the GPU
// could take is also built into a block and run through gpu_decode_emulate, and any word that differs is reported.
bool gpu_decode_verify();
// The compute shader's work done on the CPU (same block, same steps): writes the batch's vertices into `vertex_words`
// (32-bit words of the plan's vertex array, plan vertex v at v * stride / 4).
void gpu_decode_emulate(const GpuDecodeBatch& batch, std::uint32_t* vertex_words);
// GPU index generation (SAGAS_GPU_INDICES=0 turns it off): with GPU decode on, finish() leaves the lazy draws of a GPU
// piece to the index pass.
bool gpu_indices_enabled();
// The index pass's work on the CPU: the batch's index jobs written into `indices` (the plan's index array; job
// positions index it). Verify mode compares it with the CPU's indices; the GPU thread uses it when a plan cannot take
// the GPU path after all.
void gpu_index_emulate(const GpuDecodeBatch& batch, std::uint16_t* indices);
void gpu_decode_set_block(std::uint32_t mask, bool on);
// Decode-arena hooks (the renderer's GPU half registers them; unset - tests, other hosts - batches keep their vectors):
// attach points a new batch's raw area at the open arena, done closes out a finished batch (decode thread).
struct GpuArenaHooks {
  bool (*attach)(GpuDecodeBatch&) = nullptr;
  void (*done)(GpuDecodeBatch&) = nullptr;
};
void gpu_decode_set_arena_hooks(GpuArenaHooks hooks);
bool gpu_decode_arena_attach(GpuDecodeBatch& batch);
void gpu_decode_arena_done(GpuDecodeBatch& batch);

// ---- GPU-resident guest RAM (Direct GX P3: the decode shader pulls arrays and display-list streams from it) ----
// The renderer keeps a copy of guest RAM on the GPU (mirror), page by page: a page enters it at a present (armed with
// the host's write tracking, then copied, then uploaded before the next frame's decodes) and serves every piece
// decoded after that present while the host reports it unchanged (dirty == 0). A piece whose array span or vertex
// stream lies in pages that are all in the mirror references them there instead of copying them into its batch; any
// other span is copied as before and its pages are wanted at a later present. The host marks a page dirty before a
// write to it takes effect, so a piece read through the mirror gets exactly the bytes guest RAM held when it was
// decoded, as the copy did: frames are the same either way. A page written again soon after each arming (a buffer
// the game rewrites every frame) waits longer before each new arming (2, 4, ... 4096 presents), so such pages stay
// copied and the game's writes to them stop costing a write fault.
struct RamTrackerFns {
  void* user = nullptr;
  int (*arm)(void* user, std::uint32_t page, std::uint32_t count) = nullptr;
  const volatile std::uint8_t* dirty = nullptr;  // per page: 0 = unchanged since it was armed
};
void gpu_mirror_attach(const std::uint8_t* ram, std::uint32_t size, const RamTrackerFns& tracker);
bool gpu_mirror_on();
std::uint32_t gpu_mirror_size();
// Any thread: a cheap "did these guest bytes change?" for anything cached from guest RAM (texels, the display copy's
// memory). gpu_mirror_watch returns 0 while the range is not under write tracking (its pages are asked for; check the
// bytes), else a stamp: a caller that keeps the stamp it got BEFORE it read the bytes may reuse what it made of them for
// as long as gpu_mirror_same(stamp) holds.
std::uint32_t gpu_mirror_watch(const void* host, std::size_t bytes);
std::uint32_t gpu_mirror_stamp(const void* host, std::size_t bytes);  // the same, without asking for the pages
bool gpu_mirror_same(const void* host, std::size_t bytes, std::uint32_t stamp);
void gpu_mirror_batch_start();   // decode thread: a new batch of jobs (mirror lookups belong to this thread)
void gpu_mirror_present();       // decode thread: at each present, before it is handed on (stages the next pages)
void gpu_mirror_gpu_present();   // GPU thread: at each present it processes
std::uint32_t gpu_mirror_gpu_seq();  // GPU thread: presents processed (a frame packet's mirror sequence)
struct MirrorUpdate {
  std::uint32_t seq = 0;              // the present that staged it
  std::vector<std::uint32_t> runs;    // (first page, page count) pairs
  std::vector<std::uint8_t> bytes;    // the runs' pages, in order
};
// Render worker: the staged updates with seq <= `seq`, in order, each handed out once.
void gpu_mirror_take(std::uint32_t seq, std::vector<MirrorUpdate>& out);
inline constexpr std::uint32_t kMirrorNone = 0xFFFFFFFFu;

// Appends the jobs of one deferred piece whose vertices start at plan vertex `first_vertex` to `batch`. Returns false - and leaves `batch` unchanged - when the piece needs the CPU decoder: a short stream, an
// index past its array, a non-compact plan, too many entries. Call on the decode thread before the piece's guest
// arrays may change (the same rule the CPU decoder follows). `scratch` is the calling thread's: it keeps the
// derived form of every resident display-list draw (DrawGeometry::range_key) for that list version's later calls.
bool append_gpu_decode(const DrawPlan& plan, const DeferredVertices& piece, std::uint32_t first_vertex,
                       GpuDecodeBatch& batch, DecodeScratch& scratch);
// Like materialize_deferred_indices for a piece the GPU decodes: the room of its lazy draws' indices is appended to
// plan.indices (not written) and one index job per draw goes into batch.index_jobs, in draw order.
void reserve_gpu_indices(DrawPlan& plan, DeferredVertices& deferred, GpuDecodeBatch& batch);

}  // namespace nimbus::gxcore
