// APIS Scout V2.1 Real-Time Dawn WebGPU Compute Upscaler
#include "scout_v21_upscaler.hpp"
#include "scout_v21_wgsl.hpp"
#include "scout_v21_wgsl_f16.hpp"


#include <algorithm>
#include <chrono>
#include <thread>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <unordered_map>
#include <cstdarg>
#include <vector>
#if defined(__ANDROID__)
#include <android/log.h>
#endif

namespace aurora::gfx::scout_v21 {
namespace {

constexpr uint32_t kMaxDispatchesPerCall = 44u;
constexpr uint32_t kUniformSlotStride = 256u;
constexpr uint32_t kNumUniformSlots = 16u;

struct alignas(16) UniformParams {
  uint32_t w = 0, h = 0, zw = 0, zh = 0;
  uint32_t qw = 0, qh = 0, c_in = 0, c_out = 0;
  uint32_t k_size = 0, fmt_id = 18, ak_ov = 0xFFFFFFFFu, bu = 0;
  uint32_t bv = 0, w_off = 0, b_off = 0, g_off = 0;
  uint32_t act_off = 0, lut_off = 0, flag0 = 0, flag1 = 0;
  uint32_t m0_bits = 0, m1_bits = 0, extra0 = 0, extra1 = 0;
};
static_assert(sizeof(UniformParams) == 96);

float fp16_to_fp32(uint16_t h) {
  const uint32_t sign = uint32_t(h & 0x8000u) << 16;
  const uint32_t exp = (h >> 10) & 0x1Fu;
  const uint32_t mant = h & 0x03FFu;
  uint32_t bits = 0;
  if (exp == 0u) {
    if (mant == 0u) {
      bits = sign;
    } else {
      uint32_t m = mant;
      int32_t e = -14;
      while ((m & 0x0400u) == 0u) { m <<= 1; --e; }
      m &= 0x03FFu;
      bits = sign | (uint32_t(e + 127) << 23) | (m << 13);
    }
  } else if (exp == 31u) {
    bits = sign | 0x7F800000u | (mant << 13);
  } else {
    bits = sign | ((exp + 112u) << 23) | (mant << 13);
  }
  float out = 0.0f;
  std::memcpy(&out, &bits, sizeof(out));
  return out;
}

uint32_t f32_bits(float v) {
  uint32_t b = 0;
  std::memcpy(&b, &v, sizeof(b));
  return b;
}

uint32_t div_up(uint32_t a, uint32_t b) { return (a + b - 1u) / b; }

int32_t border_idx_cpu(int32_t i, int32_t n, uint32_t mode) {
  if (n <= 1) return 0;
  if (mode == kBorderClamp) return std::clamp(i, 0, n - 1);
  if (mode == kBorderWrap) {
    int32_t r = i % n;
    return r < 0 ? r + n : r;
  }
  const int32_t p = 2 * n;
  int32_t r = i % p;
  if (r < 0) r += p;
  return r < n ? r : (p - 1 - r);
}

void scout_log(const char* fmt, ...) {
  char buf[512];
  va_list ap;
  va_start(ap, fmt);
  std::vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  std::fprintf(stderr, "%s\n", buf);
  std::fflush(stderr);
#if defined(__ANDROID__)
  __android_log_print(ANDROID_LOG_INFO, "ScoutV21", "%s", buf);
#endif
}

wgpu::Buffer make_buf(const wgpu::Device& dev, uint64_t size, wgpu::BufferUsage usage, const char* label) {
  wgpu::BufferDescriptor d{};
  d.label = label;
  d.size = std::max<uint64_t>(size, 16u);
  d.usage = usage;
  return dev.CreateBuffer(&d);
}

wgpu::ComputePipeline make_pipe(const wgpu::Device& dev, const wgpu::BindGroupLayout& bgl,
                                const char* header_wgsl, const char* body_wgsl, const char* label) {
  std::string code;
  code.reserve(std::strlen(header_wgsl) + std::strlen(body_wgsl) + 4);
  code.append(header_wgsl);
  code.append("\n");
  code.append(body_wgsl);

  wgpu::ShaderSourceWGSL wgsl{};
  wgsl.code = code.c_str();
  wgpu::ShaderModuleDescriptor md{};
  md.nextInChain = &wgsl;
  md.label = label;
  auto mod = dev.CreateShaderModule(&md);

  wgpu::PipelineLayoutDescriptor pld{};
  pld.label = label;
  pld.bindGroupLayoutCount = 1;
  pld.bindGroupLayouts = &bgl;
  auto pl = dev.CreatePipelineLayout(&pld);

  wgpu::ComputePipelineDescriptor cpd{};
  cpd.label = label;
  cpd.layout = pl;
  cpd.compute.module = mod;
  cpd.compute.entryPoint = "main";
  return dev.CreateComputePipeline(&cpd);
}

}  // namespace

Upscaler::~Upscaler() { release(); }

void Upscaler::release() {
  ready_ = false;
  use_f16_ = false;
  cap_pixels_ = 0;
  weights_buf_ = {};
  uniform_buf_ = {};
  meta_buf_ = {};
  buf_s0_ = {}; buf_s1_ = {};
  buf_v0_ = {}; buf_v1_ = {};
  buf_z0_ = {}; buf_z1_ = {};
  buf_q0_ = {}; buf_q1_ = {};
  buf_tmp_a_ = {}; buf_tmp_g_ = {}; buf_tmp_u_ = {};
  buf_settled_ = {};
  bg_stem_conv_ = {}; bg_half_down_ = {};
  bg_cm_inp_z0_ = {}; bg_cm_inp_z1_ = {}; bg_cm_inp_q0_ = {}; bg_cm_inp_q1_ = {};
  bg_cm_dw_ = {};
  bg_cm_out_z0_to_z1_ = {}; bg_cm_out_z1_to_z0_ = {};
  bg_cm_out_q0_to_q1_ = {}; bg_cm_out_q1_to_q0_ = {};
  bg_q_down_z1_ = {};
  bg_look_qk_ = {}; bg_look_attn_ = {};
  bg_q_up_conv_ = {}; bg_q_up_add_z1_to_z0_ = {};
  bg_film_z0_ = {}; bg_film_z1_ = {};
  bg_detail_s_0_ = {}; bg_detail_v_0_ = {}; bg_detail_s_1_ = {}; bg_detail_v_1_ = {};
  bg_detail_fp32_0_ = {}; bg_detail_fp32_1_ = {};
  bgl_alpha_scan_ = {}; bgl_stem_prep_ = {}; bgl_std_ = {};
  bgl_detail_f16_ = {}; bgl_settle_ = {}; bgl_head_ = {}; bgl_dual_pack_ = {}; bgl_dual_unpack_ = {};
  p_alpha_scan_ = {}; p_stem_prep_ = {}; p_stem_conv_ = {}; p_half_down_ = {};
  p_condmix_inp_ = {}; p_condmix_dw_ = {}; p_condmix_out_ = {};
  p_quarter_down_ = {}; p_look_qk_ = {}; p_look_attn_ = {};
  p_quarter_up_conv_ = {}; p_quarter_up_add_ = {};
  p_film_apply_ = {}; p_detail_stage_ = {}; p_detail_s_f16_ = {}; p_detail_v_f16_ = {};
  p_settle_ = {}; p_head_out_ = {}; p_dual_pack_ = {}; p_dual_unpack_ = {};
  device_ = {}; queue_ = {};
}

bool Upscaler::create_pipelines(std::string* err) {
  auto u_entry = [](uint32_t b) {
    wgpu::BindGroupLayoutEntry e{};
    e.binding = b; e.visibility = wgpu::ShaderStage::Compute;
    e.buffer.type = wgpu::BufferBindingType::Uniform;
    e.buffer.hasDynamicOffset = true;
    e.buffer.minBindingSize = sizeof(UniformParams);
    return e;
  };
  auto ro_buf = [](uint32_t b) {
    wgpu::BindGroupLayoutEntry e{};
    e.binding = b; e.visibility = wgpu::ShaderStage::Compute;
    e.buffer.type = wgpu::BufferBindingType::ReadOnlyStorage;
    return e;
  };
  auto rw_buf = [](uint32_t b) {
    wgpu::BindGroupLayoutEntry e{};
    e.binding = b; e.visibility = wgpu::ShaderStage::Compute;
    e.buffer.type = wgpu::BufferBindingType::Storage;
    return e;
  };
  auto ro_tex = [](uint32_t b) {
    wgpu::BindGroupLayoutEntry e{};
    e.binding = b; e.visibility = wgpu::ShaderStage::Compute;
    e.texture.sampleType = wgpu::TextureSampleType::Float;
    e.texture.viewDimension = wgpu::TextureViewDimension::e2D;
    return e;
  };
  auto wo_tex = [](uint32_t b) {
    wgpu::BindGroupLayoutEntry e{};
    e.binding = b; e.visibility = wgpu::ShaderStage::Compute;
    e.storageTexture.access = wgpu::StorageTextureAccess::WriteOnly;
    e.storageTexture.format = wgpu::TextureFormat::RGBA8Unorm;
    e.storageTexture.viewDimension = wgpu::TextureViewDimension::e2D;
    return e;
  };

  {
    const wgpu::BindGroupLayoutEntry e[3] = {u_entry(0), ro_tex(1), rw_buf(2)};
    const wgpu::BindGroupLayoutDescriptor d{.label = "scout21-bgl-alpha", .entryCount = 3, .entries = e};
    bgl_alpha_scan_ = device_.CreateBindGroupLayout(&d);
  }
  {
    const wgpu::BindGroupLayoutEntry e[6] = {u_entry(0), ro_buf(1), ro_tex(2), ro_buf(3), rw_buf(4), rw_buf(5)};
    const wgpu::BindGroupLayoutDescriptor d{.label = "scout21-bgl-prep", .entryCount = 6, .entries = e};
    bgl_stem_prep_ = device_.CreateBindGroupLayout(&d);
  }
  {
    const wgpu::BindGroupLayoutEntry e[7] = {u_entry(0), ro_buf(1), ro_buf(2), ro_buf(3), rw_buf(4), rw_buf(5), ro_buf(6)};
    const wgpu::BindGroupLayoutDescriptor d{.label = "scout21-bgl-std", .entryCount = 7, .entries = e};
    bgl_std_ = device_.CreateBindGroupLayout(&d);
  }
  {
    const wgpu::BindGroupLayoutEntry e[6] = {u_entry(0), ro_buf(1), ro_buf(2), ro_buf(3), rw_buf(4), rw_buf(5)};
    const wgpu::BindGroupLayoutDescriptor d{.label = "scout21-bgl-detail-f16", .entryCount = 6, .entries = e};
    bgl_detail_f16_ = device_.CreateBindGroupLayout(&d);
  }
  {
    const wgpu::BindGroupLayoutEntry e[6] = {u_entry(0), ro_buf(1), ro_tex(2), ro_buf(3), ro_buf(4), rw_buf(5)};
    const wgpu::BindGroupLayoutDescriptor d{.label = "scout21-bgl-settle", .entryCount = 6, .entries = e};
    bgl_settle_ = device_.CreateBindGroupLayout(&d);
  }
  {
    const wgpu::BindGroupLayoutEntry e[8] = {
        u_entry(0), ro_buf(1), ro_tex(2), ro_buf(3), ro_buf(4), ro_buf(5), ro_buf(6), wo_tex(7)};
    const wgpu::BindGroupLayoutDescriptor d{.label = "scout21-bgl-head", .entryCount = 8, .entries = e};
    bgl_head_ = device_.CreateBindGroupLayout(&d);
  }

  {
    const wgpu::BindGroupLayoutEntry e[3] = {ro_tex(0), ro_tex(1), wo_tex(2)};
    const wgpu::BindGroupLayoutDescriptor d{.label = "scout21-bgl-dpack", .entryCount = 3, .entries = e};
    bgl_dual_pack_ = device_.CreateBindGroupLayout(&d);
  }
  {
    const wgpu::BindGroupLayoutEntry e[3] = {ro_tex(0), wo_tex(1), wo_tex(2)};
    const wgpu::BindGroupLayoutDescriptor d{.label = "scout21-bgl-dunpack", .entryCount = 3, .entries = e};
    bgl_dual_unpack_ = device_.CreateBindGroupLayout(&d);
  }
  p_dual_pack_ = make_pipe(device_, bgl_dual_pack_, "", kDualIa8PackWgsl, "scout21-dual-pack");
  p_dual_unpack_ = make_pipe(device_, bgl_dual_unpack_, "", kDualIa8UnpackWgsl, "scout21-dual-unpack");

    p_alpha_scan_ = make_pipe(device_, bgl_alpha_scan_, kCommonWgsl, kAlphaScanWgsl, "scout21-alpha-scan");
  if (use_f16_) {
    p_stem_prep_       = make_pipe(device_, bgl_stem_prep_,  kCommonF16Wgsl, kStemPrepF16Wgsl,      "scout21-stem-prep-f16");
    p_stem_conv_       = make_pipe(device_, bgl_std_,        kCommonF16Wgsl, kStemConvF16Wgsl,      "scout21-stem-conv-f16");
    p_half_down_       = make_pipe(device_, bgl_std_,        kCommonF16Wgsl, kHalfDownF16Wgsl,      "scout21-half-down-f16");
    p_condmix_inp_     = make_pipe(device_, bgl_std_,        kCommonF16Wgsl, kCondMixInpF16Wgsl,    "scout21-cm-inp-f16");
    p_condmix_dw_      = make_pipe(device_, bgl_std_,        kCommonF16Wgsl, kCondMixDwF16Wgsl,     "scout21-cm-dw-f16");
    p_condmix_out_     = make_pipe(device_, bgl_std_,        kCommonF16Wgsl, kCondMixOutF16Wgsl,    "scout21-cm-out-f16");
    p_quarter_down_    = make_pipe(device_, bgl_std_,        kCommonF16Wgsl, kQuarterDownF16Wgsl,   "scout21-q-down-f16");
    p_look_qk_         = make_pipe(device_, bgl_std_,        kCommonF16Wgsl, kLookQkF16Wgsl,        "scout21-look-qk-f16");
    p_look_attn_       = make_pipe(device_, bgl_std_,        kCommonF16Wgsl, kLookAttnF16Wgsl,      "scout21-look-attn-f16");
    p_quarter_up_conv_ = make_pipe(device_, bgl_std_,        kCommonF16Wgsl, kQuarterUpConvF16Wgsl, "scout21-q-up-conv-f16");
    p_quarter_up_add_  = make_pipe(device_, bgl_std_,        kCommonF16Wgsl, kQuarterUpAddF16Wgsl,  "scout21-q-up-add-f16");
    p_film_apply_      = make_pipe(device_, bgl_std_,        kCommonF16Wgsl, kFilmApplyF16Wgsl,     "scout21-film-apply-f16");
    p_detail_s_f16_    = make_pipe(device_, bgl_detail_f16_, kCommonF16Wgsl, kDetailSF16Wgsl,       "scout21-detail-s-f16");
    p_detail_v_f16_    = make_pipe(device_, bgl_detail_f16_, kCommonF16Wgsl, kDetailVF16Wgsl,       "scout21-detail-v-f16");
    p_settle_          = make_pipe(device_, bgl_settle_,     kCommonF16Wgsl, kSettleF16Wgsl,        "scout21-settle-f16");
    p_head_out_        = make_pipe(device_, bgl_head_,       kCommonF16Wgsl, kHeadOutF16Wgsl,       "scout21-head-out-f16");
  } else {
    p_stem_prep_       = make_pipe(device_, bgl_stem_prep_, kCommonWgsl, kStemPrepWgsl,      "scout21-stem-prep");
    p_stem_conv_       = make_pipe(device_, bgl_std_,       kCommonWgsl, kStemConvWgsl,      "scout21-stem-conv");
    p_half_down_       = make_pipe(device_, bgl_std_,       kCommonWgsl, kHalfDownWgsl,      "scout21-half-down");
    p_condmix_inp_     = make_pipe(device_, bgl_std_,       kCommonWgsl, kCondMixInpWgsl,    "scout21-cm-inp");
    p_condmix_dw_      = make_pipe(device_, bgl_std_,       kCommonWgsl, kCondMixDwWgsl,     "scout21-cm-dw");
    p_condmix_out_     = make_pipe(device_, bgl_std_,       kCommonWgsl, kCondMixOutWgsl,    "scout21-cm-out");
    p_quarter_down_    = make_pipe(device_, bgl_std_,       kCommonWgsl, kQuarterDownWgsl,   "scout21-q-down");
    p_look_qk_         = make_pipe(device_, bgl_std_,       kCommonWgsl, kLookQkWgsl,        "scout21-look-qk");
    p_look_attn_       = make_pipe(device_, bgl_std_,       kCommonWgsl, kLookAttnWgsl,      "scout21-look-attn");
    p_quarter_up_conv_ = make_pipe(device_, bgl_std_,       kCommonWgsl, kQuarterUpConvWgsl, "scout21-q-up-conv");
    p_quarter_up_add_  = make_pipe(device_, bgl_std_,       kCommonWgsl, kQuarterUpAddWgsl,  "scout21-q-up-add");
    p_film_apply_      = make_pipe(device_, bgl_std_,       kCommonWgsl, kFilmApplyWgsl,     "scout21-film-apply");
    p_detail_stage_    = make_pipe(device_, bgl_std_,       kCommonWgsl, kDetailStageWgsl,   "scout21-detail");
    p_settle_          = make_pipe(device_, bgl_settle_,    kCommonWgsl, kSettleWgsl,        "scout21-settle");
    p_head_out_        = make_pipe(device_, bgl_head_,      kCommonWgsl, kHeadOutWgsl,       "scout21-head-out");
  }

  if (!p_alpha_scan_ || !p_head_out_) {
    if (err) *err = "Failed to compile Scout V2.1 WGSL compute pipelines.";
    return false;
  }
  return true;
}

bool Upscaler::init(const wgpu::Device& device, const wgpu::Queue& queue, const char* weights_bin_path,
                    std::string* err, bool force_fp32) {
  if (!weights_bin_path || !*weights_bin_path) {
    if (err) *err = "Invalid weights_bin_path.";
    return false;
  }
  std::ifstream f(weights_bin_path, std::ios::binary | std::ios::ate);
  if (!f.is_open()) {
    if (err) *err = std::string("Cannot open Scout V2.1 weights: ") + weights_bin_path;
    return false;
  }
  const auto sz = f.tellg();
  if (sz < 64) {
    if (err) *err = "Scout V2.1 weights file truncated (<64 bytes).";
    return false;
  }
  std::vector<uint8_t> raw(static_cast<size_t>(sz));
  f.seekg(0);
  f.read(reinterpret_cast<char*>(raw.data()), sz);
  if (!f) {
    if (err) *err = "Failed reading Scout V2.1 weights file.";
    return false;
  }
  return init_from_memory(device, queue, raw.data(), raw.size(), err, force_fp32);
}

bool Upscaler::init_from_memory(const wgpu::Device& device, const wgpu::Queue& queue, const uint8_t* raw_data,
                                size_t raw_size, std::string* err, bool force_fp32) {
  release();
  if (!device || !queue || !raw_data || raw_size < 64) {
    if (err) *err = "Invalid device/queue/weights buffer.";
    return false;
  }
  if (std::memcmp(raw_data, "SC21", 4) != 0) {
    if (err) *err = "Invalid Scout V2.1 weights file/magic.";
    return false;
  }
  uint32_t hdr[16]{};
  std::memcpy(hdr, raw_data, 64);
  const uint32_t ver = hdr[1];
  c1_ = hdr[2]; c2_ = hdr[3]; c4_ = hdr[4]; cutoff_ = hdr[5];
  const uint32_t nt = hdr[6];
  const uint32_t total_elems = hdr[7];
  std::memcpy(&margins_[0], &hdr[8], 4);
  std::memcpy(&margins_[1], &hdr[9], 4);
  if (ver != 1u || c1_ != 32u || c2_ != 64u || c4_ != 128u) {
    if (err) *err = "Unsupported Scout V2.1 version or channel layout.";
    return false;
  }
  const size_t data_off = 64u + size_t(nt) * 96u;
  if (raw_size < data_off + size_t(total_elems) * 2u) {
    if (err) *err = "Scout V2.1 payload truncated.";
    return false;
  }

  struct TInfo { uint32_t off; uint32_t n; };
  std::unordered_map<std::string, TInfo> tbl;
  for (uint32_t i = 0; i < nt; ++i) {
    const uint8_t* e = raw_data + 64u + size_t(i) * 96u;
    char name[65]{};
    std::memcpy(name, e, 64);
    uint32_t meta[8]{};
    std::memcpy(meta, e + 64, 32);
    tbl.emplace(std::string(name), TInfo{meta[0], meta[1]});
  }

  const bool env_fp32 = [] { const char* e = std::getenv("EOP_SCOUT_FP32"); return e && e[0] == '1'; }();
  use_f16_ = !force_fp32 && !env_fp32 && device.HasFeature(wgpu::FeatureName::ShaderF16);

  const uint16_t* src16 = reinterpret_cast<const uint16_t*>(raw_data + data_off);

  device_ = device;
  queue_ = queue;

  if (use_f16_) {
    // Pack all weights into ONE vec4<f16>-aligned vector (all offsets in units of vec4<f16>!)
    std::vector<uint16_t> w16;
    w16.reserve(total_elems + 1024u);

    auto get_src = [&](const char* name, uint32_t want_n, const uint16_t*& ptr) -> bool {
      auto it = tbl.find(name);
      if (it == tbl.end() || it->second.n != want_n) {
        if (err) *err = std::string("Missing/mismatched tensor: ") + name;
        return false;
      }
      ptr = src16 + it->second.off;
      return true;
    };
    auto append_raw4 = [&](const char* name, uint32_t want_n, uint32_t& dst_off4) -> bool {
      const uint16_t* p = nullptr;
      if (!get_src(name, want_n, p)) return false;
      dst_off4 = uint32_t(w16.size() / 4u);
      w16.insert(w16.end(), p, p + want_n);
      while (w16.size() % 4u != 0u) w16.push_back(0u);
      return true;
    };
    // V3 Packers: 4-oc / 8-oc blocks for 4-pixel-per-thread register blocking (4x weight reuse!)
    // [OC, IC, 3, 3] -> [OC/4, 9, IC, 4]
    auto append_conv3x3_oc4 = [&](const char* name, uint32_t oc, uint32_t ic, uint32_t& dst_off4) -> bool {
      const uint16_t* p = nullptr;
      if (!get_src(name, oc * ic * 9u, p)) return false;
      dst_off4 = uint32_t(w16.size() / 4u);
      for (uint32_t o4 = 0; o4 < oc / 4u; ++o4)
        for (uint32_t tap = 0; tap < 9u; ++tap)
          for (uint32_t ic_i = 0; ic_i < ic; ++ic_i)
            for (uint32_t l = 0; l < 4u; ++l)
              w16.push_back(p[((o4 * 4u + l) * ic + ic_i) * 9u + tap]);
      return true;
    };
    // [OC, IC, 3, 3] -> [OC, 9, IC] (detail.vector 8x8)
    auto append_conv3x3 = [&](const char* name, uint32_t oc, uint32_t ic, uint32_t& dst_off4) -> bool {
      const uint16_t* p = nullptr;
      if (!get_src(name, oc * ic * 9u, p)) return false;
      dst_off4 = uint32_t(w16.size() / 4u);
      for (uint32_t o = 0; o < oc; ++o)
        for (uint32_t tap = 0; tap < 9u; ++tap)
          for (uint32_t ii = 0; ii < ic; ++ii)
            w16.push_back(p[(o * ic + ii) * 9u + tap]);
      return true;
    };
    // [OC, IC] -> [OC/4, IC, 4]
    auto append_mat4 = [&](const char* name, uint32_t oc, uint32_t ic, uint32_t& dst_off4) -> bool {
      const uint16_t* p = nullptr;
      if (!get_src(name, oc * ic, p)) return false;
      dst_off4 = uint32_t(w16.size() / 4u);
      for (uint32_t o4 = 0; o4 < oc / 4u; ++o4)
        for (uint32_t ic_i = 0; ic_i < ic; ++ic_i)
          for (uint32_t l = 0; l < 4u; ++l)
            w16.push_back(p[(o4 * 4u + l) * ic + ic_i]);
      return true;
    };
    // [OC, IC] -> [OC/8, IC, 8]
    auto append_mat8 = [&](const char* name, uint32_t oc, uint32_t ic, uint32_t& dst_off4) -> bool {
      const uint16_t* p = nullptr;
      if (!get_src(name, oc * ic, p)) return false;
      dst_off4 = uint32_t(w16.size() / 4u);
      for (uint32_t o8 = 0; o8 < oc / 8u; ++o8)
        for (uint32_t ic_i = 0; ic_i < ic; ++ic_i)
          for (uint32_t l = 0; l < 8u; ++l)
            w16.push_back(p[(o8 * 8u + l) * ic + ic_i]);
      return true;
    };
    // Paired [2*H, IC] -> [H/4, IC, 8 (4 A + 4 B)]
    auto append_mat4_pair = [&](const char* name, uint32_t half_oc, uint32_t ic, uint32_t& dst_off4) -> bool {
      const uint16_t* p = nullptr;
      if (!get_src(name, 2u * half_oc * ic, p)) return false;
      dst_off4 = uint32_t(w16.size() / 4u);
      for (uint32_t o4 = 0; o4 < half_oc / 4u; ++o4)
        for (uint32_t ic_i = 0; ic_i < ic; ++ic_i) {
          for (uint32_t l = 0; l < 4u; ++l) w16.push_back(p[(o4 * 4u + l) * ic + ic_i]);
          for (uint32_t l = 0; l < 4u; ++l) w16.push_back(p[(half_oc + o4 * 4u + l) * ic + ic_i]);
        }
      return true;
    };
    auto append_dw = [&](const char* name, uint32_t c, uint32_t kk, uint32_t& dst_off4) -> bool {
      const uint16_t* p = nullptr;
      if (!get_src(name, c * kk, p)) return false;
      dst_off4 = uint32_t(w16.size() / 4u);
      for (uint32_t tap = 0; tap < kk; ++tap)
        for (uint32_t ch = 0; ch < c; ++ch)
          w16.push_back(p[ch * kk + tap]);
      return true;
    };
    // quarter_down [128, 256] -> [16 oc8, 4 sub_q, 64 c, 8 o]
    auto append_qdown_oc8 = [&](const char* name, uint32_t& dst_off4) -> bool {
      const uint16_t* p = nullptr;
      if (!get_src(name, 128u * 256u, p)) return false;
      dst_off4 = uint32_t(w16.size() / 4u);
      for (uint32_t o8 = 0; o8 < 16u; ++o8)
        for (uint32_t sub = 0; sub < 4u; ++sub)
          for (uint32_t c = 0; c < 64u; ++c)
            for (uint32_t l = 0; l < 8u; ++l)
              w16.push_back(p[(o8 * 8u + l) * 256u + c * 4u + sub]);
      return true;
    };
    // film_head [256, 64] -> [4 sub_q, 8 oc4, 64 ic, 8 (4 gam + 4 bet)]
    auto append_film_w = [&](uint32_t& dst_off4) -> bool {
      const uint16_t* p = nullptr;
      if (!get_src("film_head.weight", 256u * 64u, p)) return false;
      dst_off4 = uint32_t(w16.size() / 4u);
      for (uint32_t sub = 0; sub < 4u; ++sub)
        for (uint32_t o4 = 0; o4 < 8u; ++o4)
          for (uint32_t ic_i = 0; ic_i < 64u; ++ic_i) {
            for (uint32_t l = 0; l < 4u; ++l) w16.push_back(p[((o4 * 4u + l) * 4u + sub) * 64u + ic_i]);
            for (uint32_t l = 0; l < 4u; ++l) w16.push_back(p[((32u + o4 * 4u + l) * 4u + sub) * 64u + ic_i]);
          }
      return true;
    };
    // film_head.bias [256] -> [4 sub_q, 8 oc4, 8 (4 gam + 4 bet)]
    auto append_film_b = [&](uint32_t& dst_off4) -> bool {
      const uint16_t* p = nullptr;
      if (!get_src("film_head.bias", 256u, p)) return false;
      dst_off4 = uint32_t(w16.size() / 4u);
      for (uint32_t sub = 0; sub < 4u; ++sub)
        for (uint32_t o4 = 0; o4 < 8u; ++o4) {
          for (uint32_t l = 0; l < 4u; ++l) w16.push_back(p[(o4 * 4u + l) * 4u + sub]);
          for (uint32_t l = 0; l < 4u; ++l) w16.push_back(p[(32u + o4 * 4u + l) * 4u + sub]);
        }
      return true;
    };
    auto append_settle_w = [&](uint32_t& dst_off4) -> bool {
      const uint16_t* p = nullptr;
      if (!get_src("settle.weight", 48u * 32u, p)) return false;
      dst_off4 = uint32_t(w16.size() / 4u);
      for (uint32_t grp = 0; grp < 6u; ++grp)
        for (uint32_t ic_i = 0; ic_i < 32u; ++ic_i) {
          for (uint32_t o = 0; o < 4u; ++o) w16.push_back(p[(grp * 4u + o) * 32u + ic_i]);
          for (uint32_t o = 0; o < 4u; ++o) w16.push_back(p[(24u + grp * 4u + o) * 32u + ic_i]);
        }
      return true;
    };
    auto append_head_w = [&](uint32_t& dst_off4) -> bool {
      const uint16_t* p = nullptr;
      if (!get_src("head.weight", 384u * 32u, p)) return false;
      dst_off4 = uint32_t(w16.size() / 4u);
      for (uint32_t ph = 0; ph < 16u; ++ph)
        for (uint32_t ic_i = 0; ic_i < 32u; ++ic_i)
          for (uint32_t o = 0; o < 24u; ++o)
            w16.push_back(p[(ph * 24u + o) * 32u + ic_i]);
      return true;
    };
    auto append_lut = [&](uint32_t& dst_off4) -> bool {
      const uint16_t* p = nullptr;
      if (!get_src("codec.lut", 76u * 402u, p)) return false;
      dst_off4 = uint32_t(w16.size() / 4u);
      for (uint32_t r = 0; r < 76u; ++r) {
        const uint16_t* row = p + r * 402u;
        w16.insert(w16.end(), row, row + 18u);
        w16.push_back(0u); w16.push_back(0u);
        w16.insert(w16.end(), row + 18u, row + 402u);
      }
      return true;
    };
    auto append_rel = [&](uint32_t& dst_off4) -> bool {
      const uint16_t* p = nullptr;
      if (!get_src("quarter_look.rel", 4u * 361u, p)) return false;
      dst_off4 = uint32_t(w16.size() / 4u);
      for (uint32_t h = 0; h < 4u; ++h) {
        const uint16_t* row = p + h * 361u;
        w16.insert(w16.end(), row, row + 361u);
        w16.push_back(0u); w16.push_back(0u); w16.push_back(0u);
      }
      return true;
    };

    bool ok = true;
    ok &= append_raw4("phase_table", 512, off_.phase_table);
    ok &= append_raw4("gain", 8, off_.gain);
    ok &= append_lut(off_.codec_lut);
    ok &= append_conv3x3_oc4("stem_conv.weight", 32, 32, off_.stem_w);
    ok &= append_raw4("stem_conv.bias", 32, off_.stem_b);
    ok &= append_raw4("stem_act.weight", 32, off_.stem_act);
    ok &= append_conv3x3_oc4("half_down.weight", 64, 32, off_.half_down_w);
    ok &= append_raw4("half_down.bias", 64, off_.half_down_b);
    for (int ii = 0; ii < 3; ++ii) {
      std::string p = "half_pre." + std::to_string(ii) + ".";
      ok &= append_raw4((p + "gate").c_str(), 64, off_.half_pre[ii].gate);
      ok &= append_mat4_pair((p + "inp.weight").c_str(), 64, 64, off_.half_pre[ii].inp_w);
      ok &= append_raw4((p + "inp.bias").c_str(), 128, off_.half_pre[ii].inp_b);
      ok &= append_dw((p + "dw.weight").c_str(), 64, 9, off_.half_pre[ii].dw_w);
      ok &= append_raw4((p + "dw.bias").c_str(), 64, off_.half_pre[ii].dw_b);
      ok &= append_mat8((p + "out.weight").c_str(), 64, 64, off_.half_pre[ii].out_w);
    }
    ok &= append_qdown_oc8("quarter_down.weight", off_.quarter_down_w);
    ok &= append_raw4("quarter_down.bias", 128, off_.quarter_down_b);
    for (int ii = 0; ii < 3; ++ii) {
      std::string p = "quarter_blocks." + std::to_string(ii) + ".";
      ok &= append_raw4((p + "gate").c_str(), 128, off_.quarter_blocks[ii].gate);
      ok &= append_mat4_pair((p + "inp.weight").c_str(), 128, 128, off_.quarter_blocks[ii].inp_w);
      ok &= append_raw4((p + "inp.bias").c_str(), 256, off_.quarter_blocks[ii].inp_b);
      ok &= append_dw((p + "dw.weight").c_str(), 128, 25, off_.quarter_blocks[ii].dw_w);
      ok &= append_raw4((p + "dw.bias").c_str(), 128, off_.quarter_blocks[ii].dw_b);
      ok &= append_mat8((p + "out.weight").c_str(), 128, 128, off_.quarter_blocks[ii].out_w);
    }
    ok &= append_rel(off_.look_rel);
    ok &= append_raw4("quarter_look.gain", 128, off_.look_gain);
    ok &= append_mat4_pair("quarter_look.qk.weight", 64, 128, off_.look_qk_w);
    ok &= append_mat8("quarter_up.weight", 64, 128, off_.quarter_up_w);
    ok &= append_raw4("quarter_up.bias", 64, off_.quarter_up_b);
    ok &= append_raw4("half_post.0.gate", 64, off_.half_post.gate);
    ok &= append_mat4_pair("half_post.0.inp.weight", 64, 64, off_.half_post.inp_w);
    ok &= append_raw4("half_post.0.inp.bias", 128, off_.half_post.inp_b);
    ok &= append_dw("half_post.0.dw.weight", 64, 9, off_.half_post.dw_w);
    ok &= append_raw4("half_post.0.dw.bias", 64, off_.half_post.dw_b);
    ok &= append_mat8("half_post.0.out.weight", 64, 64, off_.half_post.out_w);
    ok &= append_film_w(off_.film_w);
    ok &= append_film_b(off_.film_b);
    for (int ii = 0; ii < 2; ++ii) {
      std::string p = "detail." + std::to_string(ii) + ".";
      ok &= append_conv3x3_oc4((p + "shape.weight").c_str(), 32, 32, off_.detail[ii].shape_w);
      ok &= append_raw4((p + "shape.bias").c_str(), 32, off_.detail[ii].shape_b);
      ok &= append_mat4((p + "energy.weight").c_str(), 32, 8, off_.detail[ii].energy_w);
      ok &= append_conv3x3((p + "vector.weight").c_str(), 8, 8, off_.detail[ii].vector_w);
    }
    ok &= append_settle_w(off_.settle_w);
    ok &= append_raw4("settle.bias", 48, off_.settle_b);
    ok &= append_head_w(off_.head_w);
    ok &= append_raw4("head.bias", 384, off_.head_b);
    if (!ok) return false;

    weights_buf_ = make_buf(device_, uint64_t(w16.size()) * 2u,
                            wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst, "scout21-weights-f16");
    queue_.WriteBuffer(weights_buf_, 0, w16.data(), uint64_t(w16.size()) * 2u);
  } else {
    auto req = [&](const char* name, uint32_t want_n, uint32_t& dst) -> bool {
      auto it = tbl.find(name);
      if (it == tbl.end() || it->second.n != want_n) {
        if (err) *err = std::string("Missing/mismatched tensor: ") + name;
        return false;
      }
      dst = it->second.off;
      return true;
    };
    bool ok = true;
    ok &= req("phase_table", 512, off_.phase_table);
    ok &= req("gain", 8, off_.gain);
    ok &= req("codec.lut", 76 * 402, off_.codec_lut);
    ok &= req("stem_conv.weight", 32 * 32 * 9, off_.stem_w);
    ok &= req("stem_conv.bias", 32, off_.stem_b);
    ok &= req("stem_act.weight", 32, off_.stem_act);
    ok &= req("half_down.weight", 64 * 32 * 9, off_.half_down_w);
    ok &= req("half_down.bias", 64, off_.half_down_b);
    for (int i = 0; i < 3; ++i) {
      std::string p = "half_pre." + std::to_string(i) + ".";
      ok &= req((p + "gate").c_str(), 64, off_.half_pre[i].gate);
      ok &= req((p + "inp.weight").c_str(), 128 * 64, off_.half_pre[i].inp_w);
      ok &= req((p + "inp.bias").c_str(), 128, off_.half_pre[i].inp_b);
      ok &= req((p + "dw.weight").c_str(), 64 * 9, off_.half_pre[i].dw_w);
      ok &= req((p + "dw.bias").c_str(), 64, off_.half_pre[i].dw_b);
      ok &= req((p + "out.weight").c_str(), 64 * 64, off_.half_pre[i].out_w);
    }
    ok &= req("quarter_down.weight", 128 * 256, off_.quarter_down_w);
    ok &= req("quarter_down.bias", 128, off_.quarter_down_b);
    for (int i = 0; i < 3; ++i) {
      std::string p = "quarter_blocks." + std::to_string(i) + ".";
      ok &= req((p + "gate").c_str(), 128, off_.quarter_blocks[i].gate);
      ok &= req((p + "inp.weight").c_str(), 256 * 128, off_.quarter_blocks[i].inp_w);
      ok &= req((p + "inp.bias").c_str(), 256, off_.quarter_blocks[i].inp_b);
      ok &= req((p + "dw.weight").c_str(), 128 * 25, off_.quarter_blocks[i].dw_w);
      ok &= req((p + "dw.bias").c_str(), 128, off_.quarter_blocks[i].dw_b);
      ok &= req((p + "out.weight").c_str(), 128 * 128, off_.quarter_blocks[i].out_w);
    }
    ok &= req("quarter_look.rel", 4 * 19 * 19, off_.look_rel);
    ok &= req("quarter_look.gain", 128, off_.look_gain);
    ok &= req("quarter_look.qk.weight", 128 * 128, off_.look_qk_w);
    ok &= req("quarter_up.weight", 64 * 128, off_.quarter_up_w);
    ok &= req("quarter_up.bias", 64, off_.quarter_up_b);
    ok &= req("half_post.0.gate", 64, off_.half_post.gate);
    ok &= req("half_post.0.inp.weight", 128 * 64, off_.half_post.inp_w);
    ok &= req("half_post.0.inp.bias", 128, off_.half_post.inp_b);
    ok &= req("half_post.0.dw.weight", 64 * 9, off_.half_post.dw_w);
    ok &= req("half_post.0.dw.bias", 64, off_.half_post.dw_b);
    ok &= req("half_post.0.out.weight", 64 * 64, off_.half_post.out_w);
    ok &= req("film_head.weight", 256 * 64, off_.film_w);
    ok &= req("film_head.bias", 256, off_.film_b);
    for (int i = 0; i < 2; ++i) {
      std::string p = "detail." + std::to_string(i) + ".";
      ok &= req((p + "shape.weight").c_str(), 32 * 32 * 9, off_.detail[i].shape_w);
      ok &= req((p + "shape.bias").c_str(), 32, off_.detail[i].shape_b);
      ok &= req((p + "energy.weight").c_str(), 32 * 8, off_.detail[i].energy_w);
      ok &= req((p + "vector.weight").c_str(), 8 * 8 * 9, off_.detail[i].vector_w);
    }
    ok &= req("settle.weight", 48 * 32, off_.settle_w);
    ok &= req("settle.bias", 48, off_.settle_b);
    ok &= req("head.weight", 384 * 32, off_.head_w);
    ok &= req("head.bias", 384, off_.head_b);
    if (!ok) return false;

    std::vector<float> wf32(total_elems);
    for (uint32_t i = 0; i < total_elems; ++i) wf32[i] = fp16_to_fp32(src16[i]);
    weights_buf_ = make_buf(device_, uint64_t(total_elems) * 4u,
                            wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst, "scout21-weights-f32");
    queue_.WriteBuffer(weights_buf_, 0, wf32.data(), uint64_t(total_elems) * 4u);
  }

  uniform_buf_ = make_buf(device_, uint64_t(kNumUniformSlots) * kMaxDispatchesPerCall * kUniformSlotStride,
                          wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst, "scout21-uniforms");
  meta_buf_ = make_buf(device_, 16u, wgpu::BufferUsage::Storage, "scout21-meta");

  if (!create_pipelines(err)) { release(); return false; }
  if (!ensure_scratch(256, 256)) {
    if (err) *err = "Failed allocating Scout V2.1 GPU scratch ring.";
    release();
    return false;
  }

  ready_ = true;
  std::fprintf(stderr, "[scout-v2.1] initialized %s single-pass Dawn WebGPU upscaler (%u folded params / 742.4 KiB FP16) from %s\n",
               use_f16_ ? "F16-VEC4" : "FP32", total_elems, "memory");
  return true;
}

void Upscaler::rebuild_static_bind_groups() {
  auto make_std = [&](const wgpu::Buffer& in_a, const wgpu::Buffer& in_b,
                      const wgpu::Buffer& out_a, const wgpu::Buffer& out_b) {
    const wgpu::BindGroupEntry e[7] = {
        {.binding = 0, .buffer = uniform_buf_, .offset = 0, .size = sizeof(UniformParams)},
        {.binding = 1, .buffer = weights_buf_, .offset = 0, .size = wgpu::kWholeSize},
        {.binding = 2, .buffer = in_a, .offset = 0, .size = wgpu::kWholeSize},
        {.binding = 3, .buffer = in_b, .offset = 0, .size = wgpu::kWholeSize},
        {.binding = 4, .buffer = out_a, .offset = 0, .size = wgpu::kWholeSize},
        {.binding = 5, .buffer = out_b, .offset = 0, .size = wgpu::kWholeSize},
        {.binding = 6, .buffer = meta_buf_, .offset = 0, .size = wgpu::kWholeSize},
    };
    const wgpu::BindGroupDescriptor d{.layout = bgl_std_, .entryCount = 7, .entries = e};
    return device_.CreateBindGroup(&d);
  };
  auto make_det = [&](const wgpu::Buffer& in_s, const wgpu::Buffer& in_v,
                      const wgpu::Buffer& out_s, const wgpu::Buffer& out_v) {
    const wgpu::BindGroupEntry e[6] = {
        {.binding = 0, .buffer = uniform_buf_, .offset = 0, .size = sizeof(UniformParams)},
        {.binding = 1, .buffer = weights_buf_, .offset = 0, .size = wgpu::kWholeSize},
        {.binding = 2, .buffer = in_s, .offset = 0, .size = wgpu::kWholeSize},
        {.binding = 3, .buffer = in_v, .offset = 0, .size = wgpu::kWholeSize},
        {.binding = 4, .buffer = out_s, .offset = 0, .size = wgpu::kWholeSize},
        {.binding = 5, .buffer = out_v, .offset = 0, .size = wgpu::kWholeSize},
    };
    const wgpu::BindGroupDescriptor d{.layout = bgl_detail_f16_, .entryCount = 6, .entries = e};
    return device_.CreateBindGroup(&d);
  };

  bg_stem_conv_        = make_std(buf_s0_, buf_v0_, buf_s1_, buf_v1_);
  bg_half_down_        = make_std(buf_s1_, buf_v0_, buf_z0_, buf_z1_);
  bg_cm_inp_z0_        = make_std(buf_z0_, buf_v0_, buf_tmp_a_, buf_tmp_g_);
  bg_cm_inp_z1_        = make_std(buf_z1_, buf_v0_, buf_tmp_a_, buf_tmp_g_);
  bg_cm_inp_q0_        = make_std(buf_q0_, buf_v0_, buf_tmp_a_, buf_tmp_g_);
  bg_cm_inp_q1_        = make_std(buf_q1_, buf_v0_, buf_tmp_a_, buf_tmp_g_);
  bg_cm_dw_            = make_std(buf_tmp_a_, buf_tmp_g_, buf_tmp_u_, buf_v1_);
  bg_cm_out_z0_to_z1_  = make_std(buf_tmp_u_, buf_z0_, buf_z1_, buf_v1_);
  bg_cm_out_z1_to_z0_  = make_std(buf_tmp_u_, buf_z1_, buf_z0_, buf_v1_);
  bg_cm_out_q0_to_q1_  = make_std(buf_tmp_u_, buf_q0_, buf_q1_, buf_v1_);
  bg_cm_out_q1_to_q0_  = make_std(buf_tmp_u_, buf_q1_, buf_q0_, buf_v1_);
  bg_q_down_z1_        = make_std(buf_z1_, buf_v0_, buf_q0_, buf_q1_);
  bg_look_qk_          = make_std(buf_q0_, buf_v0_, buf_tmp_a_, buf_tmp_g_);
  bg_look_attn_        = make_std(buf_q0_, buf_tmp_a_, buf_q1_, buf_tmp_g_);
  bg_q_up_conv_        = make_std(buf_q0_, buf_v0_, buf_tmp_u_, buf_v1_);
  bg_q_up_add_z1_to_z0_= make_std(buf_tmp_u_, buf_z1_, buf_z0_, buf_v1_);
  bg_film_z0_          = make_std(buf_s1_, buf_z0_, buf_s0_, buf_v1_);
  bg_film_z1_          = make_std(buf_s1_, buf_z1_, buf_s0_, buf_v1_);

  if (use_f16_) {
    bg_detail_s_0_ = make_det(buf_s0_, buf_v0_, buf_s1_, buf_v1_);
    bg_detail_v_0_ = make_det(buf_s1_, buf_v0_, buf_s0_, buf_v1_);
    bg_detail_s_1_ = make_det(buf_s1_, buf_v1_, buf_s0_, buf_v0_);
    bg_detail_v_1_ = make_det(buf_s0_, buf_v1_, buf_s1_, buf_v0_);
  } else {
    bg_detail_fp32_0_ = make_std(buf_s0_, buf_v0_, buf_s1_, buf_v1_);
    bg_detail_fp32_1_ = make_std(buf_s1_, buf_v1_, buf_s0_, buf_v0_);
  }
}

bool Upscaler::ensure_scratch(uint32_t w, uint32_t h) {
  const uint32_t px = std::max<uint32_t>(w * h, 64u * 64u);
  if (cap_pixels_ >= px) return true;
  cap_pixels_ = std::max<uint32_t>(px, cap_pixels_ * 2u);
  const uint64_t p1 = cap_pixels_;
  const uint64_t p2 = std::max<uint64_t>((p1 + 3u) / 4u + 256u, 1024u);
  const uint64_t p4 = std::max<uint64_t>((p1 + 15u) / 16u + 256u, 1024u);
  const uint64_t fbytes = use_f16_ ? 2u : 4u;
  const auto S = wgpu::BufferUsage::Storage;

  buf_s0_      = make_buf(device_, p1 * 32u * fbytes, S, "scout21-s0");
  buf_s1_      = make_buf(device_, p1 * 32u * fbytes, S, "scout21-s1");
  buf_v0_      = make_buf(device_, p1 * 24u * 4u,     S, "scout21-v0");
  buf_v1_      = make_buf(device_, p1 * 24u * 4u,     S, "scout21-v1");
  buf_z0_      = make_buf(device_, p2 * 64u * fbytes, S, "scout21-z0");
  buf_z1_      = make_buf(device_, p2 * 64u * fbytes, S, "scout21-z1");
  buf_q0_      = make_buf(device_, p4 * 128u * fbytes, S, "scout21-q0");
  buf_q1_      = make_buf(device_, p4 * 128u * fbytes, S, "scout21-q1");
  const uint64_t tmp_elems = std::max<uint64_t>(p2 * 64u, p4 * 128u);
  buf_tmp_a_   = make_buf(device_, tmp_elems * fbytes, S, "scout21-tmp-a");
  buf_tmp_g_   = make_buf(device_, tmp_elems * fbytes, S, "scout21-tmp-g");
  buf_tmp_u_   = make_buf(device_, tmp_elems * fbytes, S, "scout21-tmp-u");
  buf_settled_ = make_buf(device_, p1 * 4u * 4u,       S, "scout21-settled");
  if (!buf_settled_) return false;
  rebuild_static_bind_groups();
  return true;
}

bool Upscaler::encode(const wgpu::CommandEncoder& enc, const wgpu::TextureView& src_view,
                      const wgpu::TextureView& dst_view_4x, const UpscaleParams& p) {
  if (!enc) return false;
  return encode_impl(&enc, nullptr, nullptr, nullptr, 0u, src_view, dst_view_4x, p, 0u, {});
}

bool Upscaler::encode_impl(const wgpu::CommandEncoder* single_enc, const wgpu::Instance* pace_instance,
                           const wgpu::Texture* copy_dst_tex, const wgpu::Buffer* copy_rb, uint32_t copy_bpr,
                           const wgpu::TextureView& src_view, const wgpu::TextureView& dst_view_4x,
                           const UpscaleParams& p, uint32_t pace_yield_us,
                           const std::function<bool()>& should_cancel) {
  if (!ready_ || !src_view || !dst_view_4x || p.width == 0u || p.height == 0u) return false;
  if (!single_enc && !pace_instance) return false;
  if (!ensure_scratch(p.width, p.height)) return false;

  const uint32_t W = p.width, H = p.height;
  const uint32_t zw = (W + 1u) / 2u, zh = (H + 1u) / 2u;
  const uint32_t qw = (zw + 1u) / 2u, qh = (zh + 1u) / 2u;
  const bool run_quarter = std::min(W, H) >= cutoff_;

  const uint32_t slot = (uniform_slot_++) % kNumUniformSlots;
  const uint32_t slot_base = slot * kMaxDispatchesPerCall * kUniformSlotStride;
  std::vector<uint8_t> ustage(kMaxDispatchesPerCall * kUniformSlotStride, 0);
  uint32_t u_idx = 0;

  UniformParams base_u{};
  base_u.w = W; base_u.h = H; base_u.zw = zw; base_u.zh = zh; base_u.qw = qw; base_u.qh = qh;
  base_u.fmt_id = p.format_id;
  base_u.ak_ov = p.alpha_kind_override >= 0 ? uint32_t(p.alpha_kind_override) : 0xFFFFFFFFu;
  base_u.bu = p.border_u; base_u.bv = p.border_v;
  base_u.lut_off = off_.codec_lut;
  base_u.m0_bits = f32_bits(margins_[0]);
  base_u.m1_bits = f32_bits(margins_[1]);

  auto push_u = [&](const UniformParams& up) -> uint32_t {
    const uint32_t off = slot_base + u_idx * kUniformSlotStride;
    std::memcpy(ustage.data() + size_t(u_idx) * kUniformSlotStride, &up, sizeof(up));
    ++u_idx;
    return off;
  };

  // Pre-build only the 4 texture-dependent BindGroups (all 31 internal BindGroups are cached!)
  wgpu::BindGroup bg_alpha, bg_prep, bg_settle, bg_head;
  {
    const wgpu::BindGroupEntry e[3] = {
        {.binding = 0, .buffer = uniform_buf_, .offset = 0, .size = sizeof(UniformParams)},
        {.binding = 1, .textureView = src_view},
        {.binding = 2, .buffer = meta_buf_, .offset = 0, .size = wgpu::kWholeSize},
    };
    const wgpu::BindGroupDescriptor d{.layout = bgl_alpha_scan_, .entryCount = 3, .entries = e};
    bg_alpha = device_.CreateBindGroup(&d);
  }
  {
    const wgpu::BindGroupEntry e[6] = {
        {.binding = 0, .buffer = uniform_buf_, .offset = 0, .size = sizeof(UniformParams)},
        {.binding = 1, .buffer = weights_buf_, .offset = 0, .size = wgpu::kWholeSize},
        {.binding = 2, .textureView = src_view},
        {.binding = 3, .buffer = meta_buf_, .offset = 0, .size = wgpu::kWholeSize},
        {.binding = 4, .buffer = buf_s0_, .offset = 0, .size = wgpu::kWholeSize},
        {.binding = 5, .buffer = buf_v0_, .offset = 0, .size = wgpu::kWholeSize},
    };
    const wgpu::BindGroupDescriptor d{.layout = bgl_stem_prep_, .entryCount = 6, .entries = e};
    bg_prep = device_.CreateBindGroup(&d);
  }
  {
    const wgpu::BindGroupEntry e[6] = {
        {.binding = 0, .buffer = uniform_buf_, .offset = 0, .size = sizeof(UniformParams)},
        {.binding = 1, .buffer = weights_buf_, .offset = 0, .size = wgpu::kWholeSize},
        {.binding = 2, .textureView = src_view},
        {.binding = 3, .buffer = buf_s0_, .offset = 0, .size = wgpu::kWholeSize},
        {.binding = 4, .buffer = meta_buf_, .offset = 0, .size = wgpu::kWholeSize},
        {.binding = 5, .buffer = buf_settled_, .offset = 0, .size = wgpu::kWholeSize},
    };
    const wgpu::BindGroupDescriptor d{.layout = bgl_settle_, .entryCount = 6, .entries = e};
    bg_settle = device_.CreateBindGroup(&d);
  }
  {
    const wgpu::BindGroupEntry e[8] = {
        {.binding = 0, .buffer = uniform_buf_, .offset = 0, .size = sizeof(UniformParams)},
        {.binding = 1, .buffer = weights_buf_, .offset = 0, .size = wgpu::kWholeSize},
        {.binding = 2, .textureView = src_view},
        {.binding = 3, .buffer = buf_s0_, .offset = 0, .size = wgpu::kWholeSize},
        {.binding = 4, .buffer = buf_v0_, .offset = 0, .size = wgpu::kWholeSize},
        {.binding = 5, .buffer = buf_settled_, .offset = 0, .size = wgpu::kWholeSize},
        {.binding = 6, .buffer = meta_buf_, .offset = 0, .size = wgpu::kWholeSize},
        {.binding = 7, .textureView = dst_view_4x},
    };
    const wgpu::BindGroupDescriptor d{.layout = bgl_head_, .entryCount = 8, .entries = e};
    bg_head = device_.CreateBindGroup(&d);
  }

  struct DispatchCmd {
    wgpu::ComputePipeline pipe;
    wgpu::BindGroup bg;
    uint32_t uoff, gx, gy, gz;
  };
  std::vector<DispatchCmd> cmds;
  cmds.reserve(48);
  auto dispatch = [&](const wgpu::ComputePipeline& pipe, const wgpu::BindGroup& bg, uint32_t uoff,
                      uint32_t gx, uint32_t gy, uint32_t gz) {
    cmds.push_back(DispatchCmd{pipe, bg, uoff, gx, gy, gz});
  };
  auto flush_cmds = [&]() -> bool {
    queue_.WriteBuffer(uniform_buf_, slot_base, ustage.data(), size_t(u_idx) * kUniformSlotStride);
    if (single_enc) {
      const wgpu::ComputePassDescriptor cpd{.label = "scout21-single-pass"};
      auto pass = single_enc->BeginComputePass(&cpd);
      for (const auto& c : cmds) {
        pass.SetPipeline(c.pipe);
        pass.SetBindGroup(0, c.bg, 1, &c.uoff);
        pass.DispatchWorkgroups(c.gx, c.gy, c.gz);
      }
      pass.End();
      return true;
    }
    auto emit_copy = [&](wgpu::CommandEncoder& enc) {
      if (copy_dst_tex && copy_rb && *copy_dst_tex && *copy_rb) {
        wgpu::TexelCopyTextureInfo ct_src{};
        ct_src.texture = *copy_dst_tex;
        wgpu::TexelCopyBufferInfo ct_dst{};
        ct_dst.buffer = *copy_rb;
        ct_dst.layout.bytesPerRow = copy_bpr;
        ct_dst.layout.rowsPerImage = H * 4u;
        wgpu::Extent3D oext{W * 4u, H * 4u, 1};
        enc.CopyTextureToBuffer(&ct_src, &ct_dst, &oext);
      }
    };
    if (pace_yield_us == 0u) {
      if (should_cancel && should_cancel()) return false;
      auto enc = device_.CreateCommandEncoder();
      auto pass = enc.BeginComputePass();
      for (const auto& c : cmds) {
        pass.SetPipeline(c.pipe);
        pass.SetBindGroup(0, c.bg, 1, &c.uoff);
        pass.DispatchWorkgroups(c.gx, c.gy, c.gz);
      }
      pass.End();
      emit_copy(enc);
      auto cb = enc.Finish();
      queue_.Submit(1, &cb);
      return true;
    }
#if defined(__ANDROID__)
    constexpr size_t kChunk = 4u;
#else
    constexpr size_t kChunk = 6u;
#endif
    for (size_t i = 0; i < cmds.size(); i += kChunk) {
      if (should_cancel && should_cancel()) return false;
      const size_t end = std::min(cmds.size(), i + kChunk);
      const auto t0 = std::chrono::steady_clock::now();
      auto enc = device_.CreateCommandEncoder();
      auto pass = enc.BeginComputePass();
      for (size_t j = i; j < end; ++j) {
        const auto& c = cmds[j];
        pass.SetPipeline(c.pipe);
        pass.SetBindGroup(0, c.bg, 1, &c.uoff);
        pass.DispatchWorkgroups(c.gx, c.gy, c.gz);
      }
      pass.End();
      if (end == cmds.size()) emit_copy(enc);
      auto cb = enc.Finish();
      queue_.Submit(1, &cb);
      if (end < cmds.size()) {
        pace_instance->WaitAny(
            queue_.OnSubmittedWorkDone(wgpu::CallbackMode::WaitAnyOnly,
                                       [](wgpu::QueueWorkDoneStatus, wgpu::StringView) {}),
            UINT64_MAX);
        if (should_cancel && should_cancel()) return false;
        const auto chunk_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                  std::chrono::steady_clock::now() - t0).count();
        const uint32_t sleep_us = (chunk_us < 1000)
            ? (pace_yield_us / 4u)
            : std::max<uint32_t>(pace_yield_us, uint32_t(std::min<int64_t>(chunk_us, 8000)));
        if (sleep_us > 0u) std::this_thread::sleep_for(std::chrono::microseconds(sleep_us));
      }
    }
    return true;
  };

#ifdef SCOUT_V21_STANDALONE
  int prof_cut = 99;
  if (const char* pc = std::getenv("EOP_SCOUT_PROFILE_CUT"); pc && *pc) prof_cut = std::atoi(pc);
  auto prof_stop = [&](int stage) -> bool {
    if (stage < prof_cut) return false;
    flush_cmds();
    return true;
  };
#else
  auto prof_stop = [](int) -> bool { return false; };
#endif
  // 0. Alpha scan & 1. Stem prep
  dispatch(p_alpha_scan_, bg_alpha, push_u(base_u), 1, 1, 1);
  dispatch(p_stem_prep_,  bg_prep,  push_u(base_u), div_up(W, 8), div_up(H, 8), 1);

  if (prof_stop(1)) return true;
  // 2. Stem conv (s0 -> s1)
  {
    auto u = base_u;
    u.w_off = off_.stem_w; u.b_off = off_.stem_b; u.act_off = off_.stem_act; u.g_off = off_.phase_table;
    dispatch(p_stem_conv_, bg_stem_conv_, push_u(u), use_f16_ ? div_up(W, 16) : div_up(W, 8), use_f16_ ? div_up(H, 4) : div_up(H, 8), 2u);
  }

  if (prof_stop(2)) return true;
  // 3. Half down (s1 -> z0)
  {
    auto u = base_u;
    u.w_off = off_.half_down_w; u.b_off = off_.half_down_b;
    dispatch(p_half_down_, bg_half_down_, push_u(u), div_up(zw, 8), use_f16_ ? div_up(zh, 4) : div_up(zh, 8), 4u);
  }

  const uint32_t half_lut_sh = use_f16_ ? 5u : 18u;
  const uint32_t q_lut_sh    = use_f16_ ? 37u : 146u;

  auto run_cm = [&](const Offsets::CondMixOff& cm, uint32_t sw, uint32_t sh, uint32_t C, uint32_t K,
                    uint32_t lut_sh, const wgpu::BindGroup& bg_inp, const wgpu::BindGroup& bg_out) {
    const uint32_t c_arg = use_f16_ ? (C / 4u) : C;
    const uint32_t gz = C / 16u;
    {
      auto u = base_u; u.w = sw; u.h = sh; u.c_in = c_arg; u.c_out = c_arg; u.k_size = K;
      u.w_off = cm.inp_w; u.b_off = cm.inp_b; u.flag0 = lut_sh;
      dispatch(p_condmix_inp_, bg_inp, push_u(u), div_up(sw, 8), use_f16_ ? div_up(sh, 4) : div_up(sh, 8), gz);
    }
    {
      auto u = base_u; u.w = sw; u.h = sh; u.c_in = c_arg; u.c_out = c_arg; u.k_size = K;
      u.w_off = cm.dw_w; u.b_off = cm.dw_b;
      dispatch(p_condmix_dw_, bg_cm_dw_, push_u(u), div_up(sw, 8), div_up(sh, 8), gz);
    }
    {
      auto u = base_u; u.w = sw; u.h = sh; u.c_in = c_arg; u.c_out = c_arg;
      u.w_off = cm.out_w; u.g_off = cm.gate;
      dispatch(p_condmix_out_, bg_out, push_u(u), div_up(sw, 8), use_f16_ ? div_up(sh, 4) : div_up(sh, 8), use_f16_ ? (C / 32u) : gz);
    }
  };

  if (prof_stop(3)) return true;
  // 4. half_pre[0..2]: z0 -> z1 -> z0 -> z1
  run_cm(off_.half_pre[0], zw, zh, 64, 3, half_lut_sh, bg_cm_inp_z0_, bg_cm_out_z0_to_z1_);
  run_cm(off_.half_pre[1], zw, zh, 64, 3, half_lut_sh, bg_cm_inp_z1_, bg_cm_out_z1_to_z0_);
  run_cm(off_.half_pre[2], zw, zh, 64, 3, half_lut_sh, bg_cm_inp_z0_, bg_cm_out_z0_to_z1_);

  if (prof_stop(4)) return true;
  // 5. Quarter branch (if min(W, H) >= 32)
  bool z_in_z1 = true;
  if (run_quarter) {
    {
      auto u = base_u; u.w_off = off_.quarter_down_w; u.b_off = off_.quarter_down_b;
      dispatch(p_quarter_down_, bg_q_down_z1_, push_u(u), div_up(qw, 8), use_f16_ ? div_up(qh, 4) : div_up(qh, 8), use_f16_ ? 4u : 8u);
    }
    run_cm(off_.quarter_blocks[0], qw, qh, 128, 5, q_lut_sh, bg_cm_inp_q0_, bg_cm_out_q0_to_q1_);
    run_cm(off_.quarter_blocks[1], qw, qh, 128, 5, q_lut_sh, bg_cm_inp_q1_, bg_cm_out_q1_to_q0_);
    {
      auto u = base_u; u.w_off = off_.look_qk_w;
      dispatch(p_look_qk_, bg_look_qk_, push_u(u), div_up(qw, 8), use_f16_ ? div_up(qh, 4) : div_up(qh, 8), 4u);
    }
    {
      auto u = base_u; u.w_off = off_.look_rel; u.g_off = off_.look_gain;
      dispatch(p_look_attn_, bg_look_attn_, push_u(u), div_up(qw, 8), div_up(qh, 8), 4);
    }
    run_cm(off_.quarter_blocks[2], qw, qh, 128, 5, q_lut_sh, bg_cm_inp_q1_, bg_cm_out_q1_to_q0_);
    {
      auto u = base_u; u.w_off = off_.quarter_up_w; u.b_off = off_.quarter_up_b;
      dispatch(p_quarter_up_conv_, bg_q_up_conv_, push_u(u), div_up(qw, 8), use_f16_ ? div_up(qh, 4) : div_up(qh, 8), use_f16_ ? 2u : 4u);
    }
    {
      auto u = base_u;
      dispatch(p_quarter_up_add_, bg_q_up_add_z1_to_z0_, push_u(u), div_up(zw, 8), div_up(zh, 8), 4);
    }
    z_in_z1 = false; // z is now in z0
  }

  if (prof_stop(5)) return true;
  // 6. half_post[0]: z_cur -> z_alt
  if (z_in_z1) {
    run_cm(off_.half_post, zw, zh, 64, 3, half_lut_sh, bg_cm_inp_z1_, bg_cm_out_z1_to_z0_);
    z_in_z1 = false;
  } else {
    run_cm(off_.half_post, zw, zh, 64, 3, half_lut_sh, bg_cm_inp_z0_, bg_cm_out_z0_to_z1_);
    z_in_z1 = true;
  }

  if (prof_stop(6)) return true;
  // 7. pixel_shuffle(2) FiLM: s1 * (1 + 0.25*tanh(gam)) + bet -> s0
  {
    auto u = base_u; u.w_off = off_.film_w; u.b_off = off_.film_b;
    dispatch(p_film_apply_, z_in_z1 ? bg_film_z1_ : bg_film_z0_, push_u(u), use_f16_ ? div_up(zw, 8) : div_up(W, 8), use_f16_ ? div_up(zh, 4) : div_up(H, 8), 2u);
  }

  if (prof_stop(7)) return true;
  // 8. Detail stages 0 & 1
  if (use_f16_) {
    {
      auto u = base_u;
      u.w_off = off_.detail[0].shape_w; u.b_off = off_.detail[0].shape_b;
      u.g_off = off_.detail[0].energy_w; u.act_off = off_.detail[0].vector_w;
      dispatch(p_detail_s_f16_, bg_detail_s_0_, push_u(u), div_up(W, 16), div_up(H, 4), 2);
      dispatch(p_detail_v_f16_, bg_detail_v_0_, push_u(u), div_up(W, 8), div_up(H, 8), 1);
    }
    {
      auto u = base_u;
      u.w_off = off_.detail[1].shape_w; u.b_off = off_.detail[1].shape_b;
      u.g_off = off_.detail[1].energy_w; u.act_off = off_.detail[1].vector_w;
      dispatch(p_detail_s_f16_, bg_detail_s_1_, push_u(u), div_up(W, 16), div_up(H, 4), 2);
      dispatch(p_detail_v_f16_, bg_detail_v_1_, push_u(u), div_up(W, 8), div_up(H, 8), 1);
    }
  } else {
    {
      auto u = base_u;
      u.w_off = off_.detail[0].shape_w; u.b_off = off_.detail[0].shape_b;
      u.g_off = off_.detail[0].energy_w; u.act_off = off_.detail[0].vector_w;
      dispatch(p_detail_stage_, bg_detail_fp32_0_, push_u(u), div_up(W, 8), div_up(H, 8), 1);
    }
    {
      auto u = base_u;
      u.w_off = off_.detail[1].shape_w; u.b_off = off_.detail[1].shape_b;
      u.g_off = off_.detail[1].energy_w; u.act_off = off_.detail[1].vector_w;
      dispatch(p_detail_stage_, bg_detail_fp32_1_, push_u(u), div_up(W, 8), div_up(H, 8), 1);
    }
  }

  if (prof_stop(8)) return true;
  // 9. Convex 5x5 settle
  {
    auto u = base_u; u.w_off = off_.settle_w; u.b_off = off_.settle_b;
    dispatch(p_settle_, bg_settle, push_u(u), div_up(W, 8), div_up(H, 8), 1);
  }

  if (prof_stop(9)) return true;
  // 10. 16-phase head -> direct textureStore to 4W x 4H RGBA8 texture
  {
    auto u = base_u; u.w_off = off_.head_w; u.b_off = off_.head_b; u.g_off = off_.gain;
    if (use_f16_) {
      dispatch(p_head_out_, bg_head, push_u(u), div_up(W, 4), div_up(H, 4), 4);
    } else {
      dispatch(p_head_out_, bg_head, push_u(u), div_up(W, 8), div_up(H, 8), 1);
    }
  }

  return flush_cmds();
}

bool Upscaler::encode_dual_ia8(const wgpu::CommandEncoder& enc, const wgpu::TextureView& src_rg,
                               const wgpu::TextureView& src_ba, const wgpu::TextureView& dst_rg_4x,
                               const wgpu::TextureView& dst_ba_4x, const UpscaleParams& p) {
  if (!ready_ || !enc || !src_rg || !src_ba || !dst_rg_4x || !dst_ba_4x || p.width == 0u || p.height == 0u) return false;
  const uint32_t W = p.width, H = p.height;
  wgpu::TextureDescriptor td1{};
  td1.label = "scout21-dual-joint-1x";
  td1.size = {W, H, 1};
  td1.format = wgpu::TextureFormat::RGBA8Unorm;
  td1.usage = wgpu::TextureUsage::StorageBinding | wgpu::TextureUsage::TextureBinding;
  auto joint_1x = device_.CreateTexture(&td1);
  auto j1_view = joint_1x.CreateView();

  wgpu::TextureDescriptor td4{};
  td4.label = "scout21-dual-joint-4x";
  td4.size = {W * 4u, H * 4u, 1};
  td4.format = wgpu::TextureFormat::RGBA8Unorm;
  td4.usage = wgpu::TextureUsage::StorageBinding | wgpu::TextureUsage::TextureBinding;
  auto joint_4x = device_.CreateTexture(&td4);
  auto j4_view = joint_4x.CreateView();

  // 1. Pack (RG, BA) -> true joint RGBA8 1x
  {
    const wgpu::BindGroupEntry e[3] = {
        {.binding = 0, .textureView = src_rg},
        {.binding = 1, .textureView = src_ba},
        {.binding = 2, .textureView = j1_view},
    };
    const wgpu::BindGroupDescriptor d{.layout = bgl_dual_pack_, .entryCount = 3, .entries = e};
    auto pass = enc.BeginComputePass();
    pass.SetPipeline(p_dual_pack_);
    pass.SetBindGroup(0, device_.CreateBindGroup(&d));
    pass.DispatchWorkgroups(div_up(W, 8), div_up(H, 8), 1);
    pass.End();
  }
  // 2. Run ONE Scout V2.1 F16-VEC4 upscale on true joint RGBA8!
  if (!encode(enc, j1_view, j4_view, p)) return false;
  // 3. Unpack joint RGBA8 4x -> (RG_4x, BA_4x)
  {
    const wgpu::BindGroupEntry e[3] = {
        {.binding = 0, .textureView = j4_view},
        {.binding = 1, .textureView = dst_rg_4x},
        {.binding = 2, .textureView = dst_ba_4x},
    };
    const wgpu::BindGroupDescriptor d{.layout = bgl_dual_unpack_, .entryCount = 3, .entries = e};
    auto pass = enc.BeginComputePass();
    pass.SetPipeline(p_dual_unpack_);
    pass.SetBindGroup(0, device_.CreateBindGroup(&d));
    pass.DispatchWorkgroups(div_up(W * 4u, 8), div_up(H * 4u, 8), 1);
    pass.End();
  }
  return true;
}


bool Upscaler::upscale_single_tile(const wgpu::Instance& instance, const uint8_t* src_rgba, const UpscaleParams& params,
                                   std::vector<uint8_t>& out_rgba_4x, std::string* err,
                                   uint32_t pace_yield_us, const std::function<bool()>& should_cancel) {
  if (should_cancel && should_cancel()) return false;
  const uint32_t W = params.width, H = params.height;
  const uint32_t ow = W * 4u, oh = H * 4u;

  wgpu::TextureDescriptor st_d{};
  st_d.size = {W, H, 1};
  st_d.format = wgpu::TextureFormat::RGBA8Unorm;
  st_d.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst;
  auto src_tex = device_.CreateTexture(&st_d);

  wgpu::TexelCopyTextureInfo dst_copy{};
  dst_copy.texture = src_tex;
  wgpu::TexelCopyBufferLayout layout{};
  layout.bytesPerRow = W * 4u;
  layout.rowsPerImage = H;
  wgpu::Extent3D ext{W, H, 1};
  queue_.WriteTexture(&dst_copy, src_rgba, size_t(W) * H * 4u, &layout, &ext);

  wgpu::TextureDescriptor dt_d{};
  dt_d.size = {ow, oh, 1};
  dt_d.format = wgpu::TextureFormat::RGBA8Unorm;
  dt_d.usage = wgpu::TextureUsage::StorageBinding | wgpu::TextureUsage::CopySrc;
  auto dst_tex = device_.CreateTexture(&dt_d);

  const uint32_t bpr = ((ow * 4u) + 255u) & ~255u;
  const uint64_t rb_sz = uint64_t(bpr) * oh;
  auto rb = make_buf(device_, rb_sz, wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::MapRead, "scout21-readback");

  if (!encode_impl(nullptr, &instance, &dst_tex, &rb, bpr, src_tex.CreateView(), dst_tex.CreateView(),
                   params, pace_yield_us, should_cancel)) {
    if (err && !(should_cancel && should_cancel())) *err = "Scout V2.1 encode failed";
    return false;
  }

  wgpu::MapAsyncStatus st = wgpu::MapAsyncStatus::Error;
  instance.WaitAny(rb.MapAsync(wgpu::MapMode::Read, 0, rb_sz, wgpu::CallbackMode::WaitAnyOnly,
                               [&](wgpu::MapAsyncStatus s, wgpu::StringView) { st = s; }),
                   UINT64_MAX);
  if (st != wgpu::MapAsyncStatus::Success) {
    if (err) *err = "Scout V2.1 readback map failed";
    return false;
  }
  if (should_cancel && should_cancel()) {
    rb.Unmap();
    return false;
  }
  const auto* mapped = static_cast<const uint8_t*>(rb.GetConstMappedRange(0, rb_sz));
  out_rgba_4x.resize(size_t(ow) * oh * 4u);
  for (uint32_t y = 0; y < oh; ++y) {
    std::memcpy(out_rgba_4x.data() + size_t(y) * ow * 4u, mapped + size_t(y) * bpr, size_t(ow) * 4u);
  }
  rb.Unmap();
  return true;
}

bool Upscaler::upscale_rgba8(const wgpu::Instance& instance, const uint8_t* src_rgba, const UpscaleParams& params,
                             std::vector<uint8_t>& out_rgba_4x, std::string* err,
                             uint32_t pace_yield_us, const std::function<bool()>& should_cancel) {
  if (!ready_ || !instance || !src_rgba || params.width == 0u || params.height == 0u) {
    if (err) *err = "Scout V2.1 upscaler not ready or empty input";
    return false;
  }
  const uint32_t W = params.width, H = params.height;
  const uint32_t kTileCore = 512u;
  constexpr uint32_t kTilePad = 16u;
  if (W <= kTileCore && H <= kTileCore) {
    return upscale_single_tile(instance, src_rgba, params, out_rgba_4x, err, pace_yield_us, should_cancel);
  }

  // Resolve whole-image alpha_kind once so opaque & cutout tiles on a large atlas share identical conditioning.
  UpscaleParams eff_params = params;
  if (eff_params.alpha_kind_override < 0) {
    uint8_t mn = 255u, mx = 0u;
    bool any_mid = false;
    const size_t npix = size_t(W) * H;
    for (size_t i = 0; i < npix; ++i) {
      const uint8_t a = src_rgba[i * 4u + 3u];
      if (a < mn) mn = a;
      if (a > mx) mx = a;
      if (a > 1u && a < 254u) any_mid = true;
    }
    if (mn == 255u) eff_params.alpha_kind_override = 0;
    else if (mn == mx) eff_params.alpha_kind_override = (mn == 0u) ? 3 : 4;
    else eff_params.alpha_kind_override = any_mid ? 2 : 1;
  }

  const uint32_t ow = W * 4u, oh = H * 4u;
  out_rgba_4x.assign(size_t(ow) * oh * 4u, 0u);
  std::vector<uint8_t> tile_in, tile_out;
  for (uint32_t ty = 0; ty < H; ty += kTileCore) {
    const uint32_t core_h = std::min(kTileCore, H - ty);
    const uint32_t th = core_h + 2u * kTilePad;
    for (uint32_t tx = 0; tx < W; tx += kTileCore) {
      if (should_cancel && should_cancel()) return false;
      const uint32_t core_w = std::min(kTileCore, W - tx);
      const uint32_t tw = core_w + 2u * kTilePad;
      tile_in.resize(size_t(tw) * th * 4u);
      for (uint32_t y = 0; y < th; ++y) {
        const uint32_t sy = uint32_t(border_idx_cpu(int32_t(ty) - int32_t(kTilePad) + int32_t(y), int32_t(H), eff_params.border_v));
        for (uint32_t x = 0; x < tw; ++x) {
          const uint32_t sx = uint32_t(border_idx_cpu(int32_t(tx) - int32_t(kTilePad) + int32_t(x), int32_t(W), eff_params.border_u));
          std::memcpy(tile_in.data() + (size_t(y) * tw + x) * 4u,
                      src_rgba + (size_t(sy) * W + sx) * 4u, 4u);
        }
      }
      UpscaleParams tp = eff_params;
      tp.width = tw; tp.height = th;
      tp.border_u = kBorderClamp; tp.border_v = kBorderClamp;
      if (!upscale_single_tile(instance, tile_in.data(), tp, tile_out, err, pace_yield_us, should_cancel)) return false;
      const uint32_t crop_x = kTilePad * 4u;
      const uint32_t crop_y = kTilePad * 4u;
      const uint32_t copy_w = core_w * 4u;
      const uint32_t copy_h = core_h * 4u;
      for (uint32_t y = 0; y < copy_h; ++y) {
        std::memcpy(out_rgba_4x.data() + (size_t(ty * 4u + y) * ow + tx * 4u) * 4u,
                    tile_out.data() + (size_t(crop_y + y) * (tw * 4u) + crop_x) * 4u,
                    size_t(copy_w) * 4u);
      }
    }
  }
  return true;
}

bool Upscaler::upscale_dual_ia8_rgba8(const wgpu::Instance& instance, const uint8_t* src_rg_rgba,
                                      const uint8_t* src_ba_rgba, const UpscaleParams& params,
                                      std::vector<uint8_t>& out_rg_4x, std::vector<uint8_t>& out_ba_4x,
                                      std::string* err, uint32_t pace_yield_us,
                                      const std::function<bool()>& should_cancel) {
  if (!src_rg_rgba || !src_ba_rgba || params.width == 0u || params.height == 0u) return false;
  const size_t n1 = size_t(params.width) * params.height;
  std::vector<uint8_t> joint_1x(n1 * 4u);
  for (size_t i = 0; i < n1; ++i) {
    joint_1x[i * 4u + 0u] = src_rg_rgba[i * 4u + 3u];
    joint_1x[i * 4u + 1u] = src_rg_rgba[i * 4u + 0u];
    joint_1x[i * 4u + 2u] = src_ba_rgba[i * 4u + 3u];
    joint_1x[i * 4u + 3u] = src_ba_rgba[i * 4u + 0u];
  }
  std::vector<uint8_t> joint_4x;
  if (!upscale_rgba8(instance, joint_1x.data(), params, joint_4x, err, pace_yield_us, should_cancel)) return false;
  const size_t n4 = size_t(params.width) * 4u * params.height * 4u;
  out_rg_4x.resize(n4 * 4u);
  out_ba_4x.resize(n4 * 4u);
  for (size_t i = 0; i < n4; ++i) {
    const uint8_t r = joint_4x[i * 4u + 0u];
    const uint8_t g = joint_4x[i * 4u + 1u];
    const uint8_t b = joint_4x[i * 4u + 2u];
    const uint8_t a = joint_4x[i * 4u + 3u];
    out_rg_4x[i * 4u + 0u] = g; out_rg_4x[i * 4u + 1u] = g; out_rg_4x[i * 4u + 2u] = g; out_rg_4x[i * 4u + 3u] = r;
    out_ba_4x[i * 4u + 0u] = a; out_ba_4x[i * 4u + 1u] = a; out_ba_4x[i * 4u + 2u] = a; out_ba_4x[i * 4u + 3u] = b;
  }
  return true;
}

}  // namespace aurora::gfx::scout_v21
