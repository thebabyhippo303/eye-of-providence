#pragma once

#include "common.hpp"

#include <type_traits>

#include <aurora/compat/graphics/constants.h>

namespace aurora::gfx::tex_copy_conv {

// EFB copy filter pipelines go through the pipeline cache (ShaderType::CopyFilter): persisted in the player's cache,
// included in the bundled seed and compiled on the loading screen, instead of compiling the first time a game uses a
// filter combination mid-frame.
// The bytes are the cache row: a version word, the target texture format, then one byte per CopyFilterFlag (the last
// byte unused). Same layout as config version 1, so cached and seeded rows stay valid.
constexpr uint32_t CopyFilterPipelineConfigVersion = 2;  // 2: intensity rounding written as (x + 128) >> 8
enum CopyFilterFlag : uint8_t { DepthSource, Intensity, AllCoefficients, MayOverflow, Gamma, EfbAlpha, ReversedDepth };
struct CopyFilterPipelineConfig {
  uint32_t version = CopyFilterPipelineConfigVersion;
  uint32_t targetFormat = 0;  // wgpu::TextureFormat
  uint8_t flag[8] = {0, 0, 0, 0, 0, 1, 0, 0};  // indexed by CopyFilterFlag; EFB alpha defaults to on
};
static_assert(sizeof(CopyFilterPipelineConfig) == 16 && std::has_unique_object_representations_v<CopyFilterPipelineConfig>);
wgpu::RenderPipeline create_copy_filter_pipeline(const CopyFilterPipelineConfig& config);

enum class SampleFilter : uint8_t {
  Nearest,
  Linear,
};

struct ConvRequest {
  GXTexFmt fmt;
  wgpu::TextureView srcView; // View of resolved EFB / offscreen color/depth
  Range uniformRange;        // UV transform uniform (offset + scale)
  TextureHandle dst;         // Destination texture
  SampleFilter sampleFilter = SampleFilter::Nearest;
  // The EFB copy filter's inputs (encode_copy_filter): its parameters, its staged uniform block (stage_copy_filter),
  // the EFB's size and the copied rectangle.
  struct CopyFilter {
    EfbCopyFilterParams params{};
    Range uniforms;
    wgpu::Extent3D efb{};
    ClipRect rect{};
  } copy;
};

bool needs_conversion(GXTexFmt fmt);

void initialize();
void shutdown();
void run(const wgpu::CommandEncoder& cmd, const ConvRequest& req);
void blit(const wgpu::CommandEncoder& cmd, const ConvRequest& req);
// EFB copy post-process (vertical filter, gamma, intensity, overflow; efb.cpp generates its shader).
// GPU thread, while recording: the uniform block for copying `rect` out of an EFB of size `efb` (empty when the EFB
// has no size). Render worker: draws req's filtered copy into req.dst; false when the request needs another path.
Range stage_copy_filter(const EfbCopyFilterParams& filter, const wgpu::Extent3D& efb, ClipRect rect);
bool encode_copy_filter(const wgpu::CommandEncoder& cmd, const ConvRequest& req);
unsigned long long copy_filter_skipped_count();

} // namespace aurora::gfx::tex_copy_conv
