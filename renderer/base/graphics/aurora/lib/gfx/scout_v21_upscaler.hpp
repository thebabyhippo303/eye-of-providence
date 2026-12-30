// APIS Scout V2.1 Real-Time Dawn WebGPU Compute Upscaler
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>
#include <webgpu/webgpu_cpp.h>

namespace aurora::gfx::scout_v21 {

enum BorderMode : uint32_t {
  kBorderClamp = 0,
  kBorderWrap = 1,
  kBorderMirror = 2,
};

struct UpscaleParams {
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t format_id = 18;          // 0..17 known codec, 18 = generic fallback
  int32_t alpha_kind_override = -1; // -1 = GPU auto-detect from src_tex; 0..5 = explicit
  uint32_t border_u = kBorderClamp;
  uint32_t border_v = kBorderClamp;
};

class Upscaler {
public:
  Upscaler() = default;
  ~Upscaler();

  Upscaler(const Upscaler&) = delete;
  Upscaler& operator=(const Upscaler&) = delete;

  bool init(const wgpu::Device& device, const wgpu::Queue& queue, const char* weights_bin_path,
            std::string* err = nullptr, bool force_fp32 = false);
  bool init_from_memory(const wgpu::Device& device, const wgpu::Queue& queue, const uint8_t* raw_data,
                        size_t raw_size, std::string* err = nullptr, bool force_fp32 = false);
  void release();
  bool ready() const { return ready_; }
  bool using_f16() const { return use_f16_; }

  bool encode(const wgpu::CommandEncoder& enc, const wgpu::TextureView& src_view,
              const wgpu::TextureView& dst_view_4x, const UpscaleParams& params);
  bool encode_dual_ia8(const wgpu::CommandEncoder& enc, const wgpu::TextureView& src_rg,
                       const wgpu::TextureView& src_ba, const wgpu::TextureView& dst_rg_4x,
                       const wgpu::TextureView& dst_ba_4x, const UpscaleParams& params);

  // Async-friendly full RGBA8 -> 4x RGBA8 upscale with optional chunked GPU pacing and mid-texture cancellation.
  bool upscale_rgba8(const wgpu::Instance& instance, const uint8_t* src_rgba, const UpscaleParams& params,
                     std::vector<uint8_t>& out_rgba_4x, std::string* err = nullptr,
                     uint32_t pace_yield_us = 0, const std::function<bool()>& should_cancel = {});

  // Joint GameCube Dual-IA8 async upscale with the same chunked pacing and mid-texture cancellation.
  bool upscale_dual_ia8_rgba8(const wgpu::Instance& instance, const uint8_t* src_rg_rgba, const uint8_t* src_ba_rgba,
                              const UpscaleParams& params, std::vector<uint8_t>& out_rg_4x,
                              std::vector<uint8_t>& out_ba_4x, std::string* err = nullptr,
                              uint32_t pace_yield_us = 0, const std::function<bool()>& should_cancel = {});

private:
  bool ensure_scratch(uint32_t w, uint32_t h);
  bool create_pipelines(std::string* err);
  bool encode_impl(const wgpu::CommandEncoder* single_enc, const wgpu::Instance* pace_instance,
                   const wgpu::Texture* copy_dst_tex, const wgpu::Buffer* copy_rb, uint32_t copy_bpr,
                   const wgpu::TextureView& src_view, const wgpu::TextureView& dst_view_4x,
                   const UpscaleParams& params, uint32_t pace_yield_us,
                   const std::function<bool()>& should_cancel);
  bool upscale_single_tile(const wgpu::Instance& instance, const uint8_t* src_rgba, const UpscaleParams& params,
                           std::vector<uint8_t>& out_rgba_4x, std::string* err,
                           uint32_t pace_yield_us, const std::function<bool()>& should_cancel);
  void rebuild_static_bind_groups();

  struct Offsets {
    uint32_t phase_table = 0, gain = 0, codec_lut = 0;
    uint32_t stem_w = 0, stem_b = 0, stem_act = 0;
    uint32_t half_down_w = 0, half_down_b = 0;
    struct CondMixOff { uint32_t gate = 0, inp_w = 0, inp_b = 0, dw_w = 0, dw_b = 0, out_w = 0; };
    CondMixOff half_pre[3]{};
    uint32_t quarter_down_w = 0, quarter_down_b = 0;
    CondMixOff quarter_blocks[3]{};
    uint32_t look_rel = 0, look_gain = 0, look_qk_w = 0;
    uint32_t quarter_up_w = 0, quarter_up_b = 0;
    CondMixOff half_post{};
    uint32_t film_w = 0, film_b = 0;
    struct DetailOff { uint32_t shape_w = 0, shape_b = 0, energy_w = 0, vector_w = 0; };
    DetailOff detail[2]{};
    uint32_t settle_w = 0, settle_b = 0;
    uint32_t head_w = 0, head_b = 0;
  };

  wgpu::Device device_;
  wgpu::Queue queue_;
  bool ready_ = false;
  bool use_f16_ = false;
  uint32_t c1_ = 32, c2_ = 64, c4_ = 128, cutoff_ = 32;
  float margins_[2] = {-1.0f, -1.0f};
  Offsets off_{};

  wgpu::Buffer weights_buf_;
  wgpu::Buffer uniform_buf_;
  wgpu::Buffer meta_buf_;

  uint32_t cap_pixels_ = 0;
  wgpu::Buffer buf_s0_;
  wgpu::Buffer buf_s1_;
  wgpu::Buffer buf_v0_;
  wgpu::Buffer buf_v1_;
  wgpu::Buffer buf_z0_;
  wgpu::Buffer buf_z1_;
  wgpu::Buffer buf_q0_;
  wgpu::Buffer buf_q1_;
  wgpu::Buffer buf_tmp_a_;
  wgpu::Buffer buf_tmp_g_;
  wgpu::Buffer buf_tmp_u_;
  wgpu::Buffer buf_settled_;

  // Pre-cached static BindGroups (rebuilt only when scratch ring grows -> 0 per-texture allocs!)
  wgpu::BindGroup bg_stem_conv_;
  wgpu::BindGroup bg_half_down_;
  wgpu::BindGroup bg_cm_inp_z0_, bg_cm_inp_z1_, bg_cm_inp_q0_, bg_cm_inp_q1_;
  wgpu::BindGroup bg_cm_dw_;
  wgpu::BindGroup bg_cm_out_z0_to_z1_, bg_cm_out_z1_to_z0_;
  wgpu::BindGroup bg_cm_out_q0_to_q1_, bg_cm_out_q1_to_q0_;
  wgpu::BindGroup bg_q_down_z1_;
  wgpu::BindGroup bg_look_qk_, bg_look_attn_;
  wgpu::BindGroup bg_q_up_conv_, bg_q_up_add_z1_to_z0_;
  wgpu::BindGroup bg_film_z0_, bg_film_z1_;
  wgpu::BindGroup bg_detail_s_0_, bg_detail_v_0_, bg_detail_s_1_, bg_detail_v_1_;
  wgpu::BindGroup bg_detail_fp32_0_, bg_detail_fp32_1_;

  wgpu::BindGroupLayout bgl_alpha_scan_;
  wgpu::BindGroupLayout bgl_stem_prep_;
  wgpu::BindGroupLayout bgl_std_;
  wgpu::BindGroupLayout bgl_detail_f16_;
  wgpu::BindGroupLayout bgl_settle_;
  wgpu::BindGroupLayout bgl_head_;
  wgpu::BindGroupLayout bgl_dual_pack_;
  wgpu::BindGroupLayout bgl_dual_unpack_;

  wgpu::ComputePipeline p_alpha_scan_;
  wgpu::ComputePipeline p_stem_prep_;
  wgpu::ComputePipeline p_stem_conv_;
  wgpu::ComputePipeline p_half_down_;
  wgpu::ComputePipeline p_condmix_inp_;
  wgpu::ComputePipeline p_condmix_dw_;
  wgpu::ComputePipeline p_condmix_out_;
  wgpu::ComputePipeline p_quarter_down_;
  wgpu::ComputePipeline p_look_qk_;
  wgpu::ComputePipeline p_look_attn_;
  wgpu::ComputePipeline p_quarter_up_conv_;
  wgpu::ComputePipeline p_quarter_up_add_;
  wgpu::ComputePipeline p_film_apply_;
  wgpu::ComputePipeline p_detail_stage_;   // FP32 combined
  wgpu::ComputePipeline p_detail_s_f16_;   // F16 split S
  wgpu::ComputePipeline p_detail_v_f16_;   // F16 split V
  wgpu::ComputePipeline p_settle_;
  wgpu::ComputePipeline p_head_out_;
  wgpu::ComputePipeline p_dual_pack_;
  wgpu::ComputePipeline p_dual_unpack_;
  uint32_t uniform_slot_ = 0;
};

}  // namespace aurora::gfx::scout_v21
