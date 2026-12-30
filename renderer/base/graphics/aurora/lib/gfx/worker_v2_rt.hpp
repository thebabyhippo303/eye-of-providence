// APIS Worker V2 Real-Time Dawn WebGPU Compute Upscaler
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>
#include <webgpu/webgpu_cpp.h>

namespace aurora::gfx::worker_v2_rt {

enum BorderMode : uint32_t {
  kBorderClamp = 0,
  kBorderWrap = 1,
  kBorderMirror = 2,
};

struct UpscaleParams {
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t format_id = 18;           // 0..17 known codec, 18 = generic fallback
  int32_t alpha_kind_override = -1;  // -1 = auto-detect from RGBA8, 0..5 = explicit
  uint32_t border_u = kBorderClamp;
  uint32_t border_v = kBorderClamp;
  bool is_gc_block = true;           // true for console block textures (origin 0,0)
};

// Lightweight pre-extracted conditioning summary (~52 bytes) computed on CPU once per texture miss.
struct CondFeatures {
  bool valid = false;
  uint8_t ak = 0;
  uint8_t is_const_a = 1;
  float feat10[10]{};  // ex[4], ey[4], d2x, d2y
};

bool is_specular_alpha_mask(const uint8_t* src_rgba, uint32_t w, uint32_t h);
CondFeatures extract_cond_features(const uint8_t* src_rgba, uint32_t w, uint32_t h,
                                   int32_t alpha_kind_override = -1);
CondFeatures extract_cond_features_dual_ia8(const uint8_t* src_rg_rgba, const uint8_t* src_ba_rgba,
                                            uint32_t w, uint32_t h, int32_t alpha_kind_override = -1);

class Upscaler {
public:
  Upscaler() = default;
  ~Upscaler();

  Upscaler(const Upscaler&) = delete;
  Upscaler& operator=(const Upscaler&) = delete;

  bool init_from_file(const wgpu::Device& device, const wgpu::Queue& queue, const char* weights_bin_path,
                      std::string* err = nullptr, bool force_fp32 = false);
  bool init_from_memory(const wgpu::Device& device, const wgpu::Queue& queue, const uint8_t* raw_data,
                        size_t raw_size, std::string* err = nullptr, bool force_fp32 = false);
  void release();

  bool ready() const { return ready_; }
  bool using_f16() const { return use_f16_; }

  bool ensure_scratch(uint32_t w, uint32_t h);

  // Real-time GPU command encoder dispatch using pre-extracted CondFeatures (multi-job ring-buffered).
  bool encode(const wgpu::CommandEncoder& enc, const wgpu::TextureView& src_view,
              const wgpu::TextureView& dst_view_4x, const CondFeatures& cond, const UpscaleParams& params);

  // Convenience overload when raw CPU RGBA8 is directly available (e.g. standalone parity tests).
  bool encode(const wgpu::CommandEncoder& enc, const wgpu::TextureView& src_view,
              const wgpu::TextureView& dst_view_4x, const uint8_t* src_rgba_for_cond, const UpscaleParams& params);

  // Joint GameCube Dual-IA8 TLUT GPU-to-GPU upscale: packs (RG, BA) -> joint 1x -> 4x -> unpacks (RG_4x, BA_4x).
  bool encode_dual_ia8(const wgpu::CommandEncoder& enc, const wgpu::TextureView& src_rg,
                       const wgpu::TextureView& src_ba, const wgpu::TextureView& dst_rg_4x,
                       const wgpu::TextureView& dst_ba_4x, const CondFeatures& cond, const UpscaleParams& params);

  // Async-friendly full RGBA8 -> 4x RGBA8 upscale with optional chunked GPU pacing and mid-texture cancellation.
  // When pace_yield_us > 0 (mobile/iGPU), splits ~70 dispatches into small 4-dispatch submits, waits OnSubmittedWorkDone,
  // checks should_cancel(), and yields pace_yield_us between chunks so the main 60 FPS graphics queue never stalls.
  bool upscale_rgba8(const wgpu::Instance& instance, const uint8_t* src_rgba, const UpscaleParams& params,
                     std::vector<uint8_t>& out_rgba_4x, std::string* err = nullptr,
                     uint32_t pace_yield_us = 0, const std::function<bool()>& should_cancel = {});

  // Joint GameCube Dual-IA8 async upscale with the same chunked pacing and mid-texture cancellation.
  bool upscale_dual_ia8_rgba8(const wgpu::Instance& instance, const uint8_t* src_rg_rgba, const uint8_t* src_ba_rgba,
                              const UpscaleParams& params, std::vector<uint8_t>& out_rg_4x,
                              std::vector<uint8_t>& out_ba_4x, std::string* err = nullptr,
                              uint32_t pace_yield_us = 0, const std::function<bool()>& should_cancel = {});

private:
  bool create_pipelines(std::string* err);
  bool encode_impl(const wgpu::CommandEncoder* single_enc, const wgpu::Instance* pace_instance,
                   const wgpu::Texture* copy_dst_tex, const wgpu::Buffer* copy_rb, uint32_t copy_bpr,
                   const wgpu::TextureView& src_view, const wgpu::TextureView& dst_view_4x,
                   const CondFeatures& cond, const UpscaleParams& params,
                   uint32_t pace_yield_us, const std::function<bool()>& should_cancel);
  bool upscale_single_tile(const wgpu::Instance& instance, const uint8_t* src_rgba, const CondFeatures& cond,
                           const UpscaleParams& params, std::vector<uint8_t>& out_rgba_4x, std::string* err,
                           uint32_t pace_yield_us, const std::function<bool()>& should_cancel);
  void rebuild_static_bind_groups();

  struct CpuCondWeights {
    std::vector<float> pd_w0, pd_b0, pd_w2, pd_b2;
    std::vector<float> fmt_emb, ak_emb, blk_w, blk_b, mlp_w0, mlp_b0, mlp_w2, mlp_b2;
    std::vector<float> pyr_w, pyr_b;
    struct AdalnW {
      uint32_t dim = 0;
      uint32_t cond_dim = 0;
      std::vector<float> norm_w;
      std::vector<float> proj_w;
      std::vector<float> proj_b;
    };
    AdalnW stem_demod;
    std::vector<AdalnW> half_pre;
    std::vector<AdalnW> half_post;
    std::vector<AdalnW> q_blocks;
  };

  struct CondEvalOut {
    uint32_t ak = 0;
    uint32_t is_const_a = 0;
    uint32_t active_blk = 0;
    uint32_t ox = 0, oy = 0;
    float demod_w = 0.0f;
    float blind_blk = 0.0f;
    float px[4]{};
    float py[4]{};
    std::vector<float> adaln_f32;
  };

  void eval_cpu_conditioning(const CondFeatures& feat, const UpscaleParams& p, CondEvalOut& out) const;

  struct Offsets {
    uint32_t phase_table = 0, gain = 0;
    uint32_t stem_w = 0, stem_b = 0, stem_act = 0;
    uint32_t wht_mode_gain = 0;
    uint32_t haar_g0_w = 0, haar_g0_b = 0, haar_g2_w = 0, haar_g2_b = 0;
    uint32_t wht_g0_w = 0, wht_g0_b = 0, wht_g2_w = 0, wht_g2_b = 0;
    uint32_t half_down_w = 0, half_down_b = 0;
    struct CondMixOff { uint32_t inp_w = 0, inp_b = 0, dw_w = 0, dw_b = 0, out_w = 0; };
    std::vector<CondMixOff> half_pre;
    std::vector<CondMixOff> half_post;
    uint32_t half_up_w = 0, half_up_b = 0;
    uint32_t q_down_w = 0, q_down_b = 0;
    std::vector<CondMixOff> q_blocks;
    struct LookOff { uint32_t rel = 0, gain = 0, qk_w = 0; };
    LookOff looks[4]{};
    uint32_t q_up_w = 0, q_up_b = 0;
    struct DetailOff { uint32_t shape_w = 0, shape_b = 0, energy_w = 0, vector_w = 0; };
    DetailOff detail[4]{};
    uint32_t settle_w = 0, settle_b = 0;
    uint32_t head_w = 0, head_b = 0;
  };

  wgpu::Device device_;
  wgpu::Queue queue_;
  bool ready_ = false;
  bool use_f16_ = false;
  bool is_queen_ = false;
  bool has_pyr_cond_ = true;
  uint32_t c1_ = 64, c2_ = 128, c4_ = 256, cutoff_ = 32;
  uint32_t n_half_pre_ = 3, n_half_post_ = 1, n_q_blocks_ = 12, expand_ = 1;
  uint32_t adaln_total_vec4_ = 2736;
  uint32_t slot_cursor_ = 0;
  float margins_[2] = {-1.0f, -1.0f};
  Offsets off_{};
  CpuCondWeights cpu_w_{};

  wgpu::Buffer weights_buf_;
  wgpu::Buffer adaln_buf_;
  wgpu::Buffer uniform_buf_;

  uint32_t cap_pixels_ = 0;
  uint32_t cap_zp_ = 0;
  uint32_t cap_qp_ = 0;
  uint32_t cap_wht_blks_ = 0;
  wgpu::Buffer buf_shape28_;
  wgpu::Buffer buf_s0_;
  wgpu::Buffer buf_s1_;
  wgpu::Buffer buf_v0_;
  wgpu::Buffer buf_v1_;
  wgpu::Buffer buf_h_in_;
  wgpu::Buffer buf_haar_sub_;
  wgpu::Buffer buf_haar_mid_;
  wgpu::Buffer buf_haar_out_;
  wgpu::Buffer buf_wht_ac_;
  wgpu::Buffer buf_wht_rms_;
  wgpu::Buffer buf_wht_mid_;
  wgpu::Buffer buf_wht_cgate_;
  wgpu::Buffer buf_z0_;
  wgpu::Buffer buf_z1_;
  wgpu::Buffer buf_q0_;
  wgpu::Buffer buf_q1_;
  wgpu::Buffer buf_tmp_a_;
  wgpu::Buffer buf_tmp_g_;
  wgpu::Buffer buf_tmp_u_;
  wgpu::Buffer buf_settled_;

  wgpu::BindGroup bg_stem_conv_;
  wgpu::BindGroup bg_demod_adaln_;
  wgpu::BindGroup bg_haar_fwd_, bg_haar_g0_, bg_haar_g2_;
  wgpu::BindGroup bg_wht_fwd_, bg_wht_g0_, bg_wht_g2_;
  wgpu::BindGroup bg_demod_combine_;
  wgpu::BindGroup bg_half_down_;
  wgpu::BindGroup bg_cm_inp_z0_, bg_cm_inp_z1_, bg_cm_inp_q0_, bg_cm_inp_q1_;
  wgpu::BindGroup bg_cm_dw_;
  wgpu::BindGroup bg_cm_out_z0_to_z1_, bg_cm_out_z1_to_z0_;
  wgpu::BindGroup bg_cm_out_q0_to_q1_, bg_cm_out_q1_to_q0_;
  wgpu::BindGroup bg_q_down_z0_, bg_q_down_z1_;
  wgpu::BindGroup bg_look_qk_q0_, bg_look_attn_q0_to_q1_;
  wgpu::BindGroup bg_look_qk_q1_, bg_look_attn_q1_to_q0_;
  wgpu::BindGroup bg_q_up_q0_z0_to_z1_, bg_q_up_q1_z0_to_z1_;
  wgpu::BindGroup bg_q_up_q0_z1_to_z0_, bg_q_up_q1_z1_to_z0_;
  wgpu::BindGroup bg_film_z0_, bg_film_z1_;
  wgpu::BindGroup bg_detail_s_0_, bg_detail_v_0_, bg_detail_s_1_, bg_detail_v_1_;

  wgpu::BindGroupLayout bgl_stem_prep_;
  wgpu::BindGroupLayout bgl_std_;
  wgpu::BindGroupLayout bgl_demod_combine_;
  wgpu::BindGroupLayout bgl_detail_;
  wgpu::BindGroupLayout bgl_settle_;
  wgpu::BindGroupLayout bgl_head_;
  wgpu::BindGroupLayout bgl_dual_pack_;
  wgpu::BindGroupLayout bgl_dual_unpack_;

  wgpu::ComputePipeline p_stem_prep_;
  wgpu::ComputePipeline p_stem_conv_;
  wgpu::ComputePipeline p_demod_adaln_;
  wgpu::ComputePipeline p_haar_fwd_;
  wgpu::ComputePipeline p_conv1x1_;
  wgpu::ComputePipeline p_wht_fwd_;
  wgpu::ComputePipeline p_demod_combine_;
  wgpu::ComputePipeline p_unshuffle_down_;
  wgpu::ComputePipeline p_cm_inp_;
  wgpu::ComputePipeline p_cm_dw_;
  wgpu::ComputePipeline p_cm_out_;
  wgpu::ComputePipeline p_look_qk_;
  wgpu::ComputePipeline p_look_attn_;
  wgpu::ComputePipeline p_q_up_add_;
  wgpu::ComputePipeline p_film_apply_;
  wgpu::ComputePipeline p_detail_s_;
  wgpu::ComputePipeline p_detail_v_;
  wgpu::ComputePipeline p_settle_;
  wgpu::ComputePipeline p_head_out_;
  wgpu::ComputePipeline p_dual_pack_;
  wgpu::ComputePipeline p_dual_unpack_;
};

}  // namespace aurora::gfx::worker_v2_rt
