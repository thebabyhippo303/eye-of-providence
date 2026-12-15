#pragma once

#include "common.hpp"

#include <functional>

namespace aurora::gfx::clear {
struct PipelineConfig;
} // namespace aurora::gfx::clear

namespace aurora::gx {
struct PipelineConfig;
} // namespace aurora::gx

namespace aurora::rmlui {
struct PipelineConfig;
} // namespace aurora::rmlui

namespace aurora::gfx {

using NewPipelineCallback = std::function<wgpu::RenderPipeline()>;
bool pipeline_is_last(PipelineRef ref) noexcept;

void initialize_pipeline_cache();
void shutdown_pipeline_cache();
void begin_pipeline_frame();
void end_pipeline_frame();

template <typename Config>
PipelineRef find_pipeline(ShaderType type, const Config& config, NewPipelineCallback&& cb);

bool get_pipeline(PipelineRef ref, wgpu::RenderPipeline& pipeline);
// Whether the pipeline is built (get_pipeline would find it). A built pipeline stays until the cache shuts down,
// which bumps pipeline_generation(): a caller that remembers refs of built pipelines forgets them on a change.
bool pipeline_ready(PipelineRef ref);
uint32_t pipeline_generation() noexcept;

// Pipelines queued from the on-disk / bundled cache at start-up (the warm-up set) and how many of them are built.
// A loading screen waits for done == total so no cached pipeline compiles in the middle of the game.
void pipeline_warmup_progress(size_t& done, size_t& total);
// Pipelines built because a draw needed them (not pre-compiled) and their total build time: mid-game compiles.
void pipeline_on_demand_stats(uint64_t& count, double& ms);

} // namespace aurora::gfx
