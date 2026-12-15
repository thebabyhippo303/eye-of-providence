#pragma once

#include <string_view>

#include <webgpu/webgpu_cpp.h>

namespace aurora::webgpu::gpu_prof {

void initialize();
void shutdown();

void frame_begin(const wgpu::CommandEncoder& encoder);
void frame_end(const wgpu::CommandEncoder& encoder);
void after_submit();
// True while frames are being timed (SAGAS_GPU_PROF=1 or Tracy): callers skip work that only feeds the report.
bool enabled();
// draws: draw calls the pass encodes (the report counts a frame with EFB draws as a game frame).
const wgpu::PassTimestampWrites* pass_writes(std::string_view name, uint32_t draws = 0);
// SAGAS_GPU_PROF=2 (pass diagnostics): also count the samples the pass's draws write (occlusion query) against its
// drawn area in pixels, reported as overdraw. Call right after pass_writes for that pass; set the descriptor's
// occlusionQuerySet to occlusion_set() and wrap the pass's draws in Begin/EndOcclusionQuery(*index).
int mode();  // 0 off, 1 timings (SAGAS_GPU_PROF=1), 2 timings + pass diagnostics (=2)
// GPU busy time of the timed frames so far (ns; top-level intervals, any thread may read), UINT64_MAX when not timing.
uint64_t busy_ns_total();
bool occlusion_for_last_pass(uint64_t area, uint32_t* index);
const wgpu::QuerySet& occlusion_set();

class Zone {
public:
  Zone(const wgpu::CommandEncoder& encoder, std::string_view name);
  ~Zone();
  Zone(const Zone&) = delete;
  Zone& operator=(const Zone&) = delete;

private:
  const wgpu::CommandEncoder* m_encoder = nullptr;
  uint32_t m_endQuery = 0;
};

} // namespace aurora::webgpu::gpu_prof
