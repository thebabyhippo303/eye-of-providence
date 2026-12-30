// APIS Worker V2 Real-Time Dawn WebGPU Compute Upscaler
#include "worker_v2_rt.hpp"
#include "worker_v2_wgsl.hpp"

#include <algorithm>
#include <chrono>
#include <thread>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <unordered_map>

namespace aurora::gfx::worker_v2_rt {
namespace {

constexpr uint32_t kMaxDispatchesPerCall = 128u;
constexpr uint32_t kUniformSlotStride = 256u;
constexpr uint32_t kNumSlots = 16u;

struct alignas(16) UniformParams {
  uint32_t w = 0, h = 0, zw = 0, zh = 0;
  uint32_t qw = 0, qh = 0, c_in = 0, c_out = 0;
  uint32_t k_size = 0, bu = 0, bv = 0, ak = 0;
  uint32_t is_const_a = 0, active_blk = 0, ox = 0, oy = 0;
  uint32_t w_off = 0, b_off = 0, g_off = 0, act_off = 0;
  uint32_t adaln_off = 0, flag0 = 0, m0_bits = 0, m1_bits = 0;
  uint32_t demod_w_bits = 0, blind_blk_bits = 0, px0_bits = 0, px1_bits = 0;
  uint32_t px2_bits = 0, px3_bits = 0, py0_bits = 0, py1_bits = 0;
  uint32_t py2_bits = 0, py3_bits = 0, extra0 = 0, extra1 = 0;
};
static_assert(sizeof(UniformParams) == 144);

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

uint16_t fp32_to_fp16(float f) {
  uint32_t x = 0;
  std::memcpy(&x, &f, 4);
  const uint32_t sign = (x >> 16) & 0x8000u;
  int32_t exp = int32_t((x >> 23) & 0xFFu) - 127 + 15;
  uint32_t mant = x & 0x007FFFFFu;
  if (exp <= 0) {
    if (exp < -10) return uint16_t(sign);
    mant |= 0x00800000u;
    const uint32_t shift = uint32_t(14 - exp);
    uint32_t h = mant >> shift;
    if ((mant >> (shift - 1u)) & 1u) h += 1u;
    return uint16_t(sign | h);
  }
  if (exp >= 31) return uint16_t(sign | 0x7BFFu);
  uint32_t h = (uint32_t(exp) << 10) | (mant >> 13);
  if (mant & 0x1000u) h += 1u;
  return uint16_t(sign | h);
}

uint32_t f32_bits(float v) {
  uint32_t b = 0;
  std::memcpy(&b, &v, 4);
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

float silu_f(float x) { return x / (1.0f + std::exp(-x)); }

void linear_cpu(const float* x, uint32_t in_dim, const float* w, const float* b, float* y, uint32_t out_dim) {
  for (uint32_t o = 0; o < out_dim; ++o) {
    float s = b ? b[o] : 0.0f;
    const float* row = w + size_t(o) * in_dim;
    for (uint32_t i = 0; i < in_dim; ++i) s += row[i] * x[i];
    y[o] = s;
  }
}

wgpu::Buffer make_buf(const wgpu::Device& dev, uint64_t size, wgpu::BufferUsage usage, const char* label) {
  wgpu::BufferDescriptor d{};
  d.label = label;
  d.size = std::max<uint64_t>(size, 16u);
  d.usage = usage;
  return dev.CreateBuffer(&d);
}

std::string replace_all(std::string s, const char* from, const char* to) {
  const size_t fl = std::strlen(from), tl = std::strlen(to);
  size_t pos = 0;
  while ((pos = s.find(from, pos)) != std::string::npos) {
    s.replace(pos, fl, to);
    pos += tl;
  }
  return s;
}

wgpu::ComputePipeline make_pipe(const wgpu::Device& dev, const wgpu::BindGroupLayout& bgl,
                                const char* header_wgsl, const char* body_wgsl, bool use_f16, const char* label) {
  std::string code;
  if (header_wgsl && *header_wgsl) {
    code.reserve(std::strlen(header_wgsl) + std::strlen(body_wgsl) + 4);
    code.append(header_wgsl);
    code.append("\n");
    code.append(body_wgsl);
  } else {
    code = body_wgsl;
  }
  if (!use_f16) {
    code = replace_all(std::move(code), "enable f16;\n", "");
    code = replace_all(std::move(code), "vec4<f16>", "vec4<f32>");
    code = replace_all(std::move(code), "f16(", "f32(");
  }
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

bool is_specular_alpha_mask_impl(const uint8_t* src_rgba, uint32_t W, uint32_t H) {
  if (!src_rgba || W == 0u || H == 0u) return false;
  const size_t npix = size_t(W) * H;
  uint8_t mn = 255u, mx = 0u;
  size_t n0 = 0;
  double s0[3]{}, ss0[3]{};
  for (size_t i = 0; i < npix; ++i) {
    const uint8_t a = src_rgba[i * 4u + 3u];
    if (a < mn) mn = a;
    if (a > mx) mx = a;
    if (a <= 1u) {
      ++n0;
      for (int c = 0; c < 3; ++c) {
        const double v = double(src_rgba[i * 4u + c]);
        s0[c] += v;
        ss0[c] += v * v;
      }
    }
  }
  if (mn > 1u || mn == mx || n0 < 16u) return false;
  double std0_max = 0.0, mean0 = 0.0;
  for (int c = 0; c < 3; ++c) {
    const double m = s0[c] / double(n0);
    mean0 += m;
    const double var = std::max(0.0, ss0[c] / double(n0) - m * m);
    std0_max = std::max(std0_max, std::sqrt(var));
  }
  mean0 /= 3.0;
  const bool ps2_half_ceiling = (mx == 128u);
  if (!ps2_half_ceiling && mx < 220u && (std0_max > 6.0 || mean0 > 12.0)) return true;
  const uint8_t hi_thr = ps2_half_ceiling ? 110u : 220u;
  size_t n_hi = 0;
  for (size_t i = 0; i < npix; ++i) {
    if (src_rgba[i * 4u + 3u] >= hi_thr) ++n_hi;
  }
  const double frac_hi = double(n_hi) / double(npix);
  if (frac_hi >= 0.25 || W < 5u || H < 5u) return false;
  std::vector<uint8_t> deep(npix, 0u);
  size_t n_deep = 0;
  double ds[3]{}, dss[3]{};
  for (uint32_t y = 0; y < H; ++y) {
    for (uint32_t x = 0; x < W; ++x) {
      bool ok = true;
      for (int dy = -2; dy <= 2 && ok; ++dy) {
        const uint32_t yy = uint32_t(std::clamp(int(y) + dy, 0, int(H) - 1));
        for (int dx = -2; dx <= 2; ++dx) {
          const uint32_t xx = uint32_t(std::clamp(int(x) + dx, 0, int(W) - 1));
          if (src_rgba[(size_t(yy) * W + xx) * 4u + 3u] > 1u) { ok = false; break; }
        }
      }
      if (ok) {
        const size_t idx = size_t(y) * W + x;
        deep[idx] = 1u;
        ++n_deep;
        for (int c = 0; c < 3; ++c) {
          const double v = double(src_rgba[idx * 4u + c]);
          ds[c] += v;
          dss[c] += v * v;
        }
      }
    }
  }
  if (n_deep < 16u) return false;
  double dstd_max = 0.0;
  for (int c = 0; c < 3; ++c) {
    const double m = ds[c] / double(n_deep);
    const double var = std::max(0.0, dss[c] / double(n_deep) - m * m);
    dstd_max = std::max(dstd_max, std::sqrt(var));
  }
  if (dstd_max <= 14.0) return false;
  size_t n_pairs = 0, n_edges = 0;
  for (uint32_t y = 0; y < H; ++y) {
    for (uint32_t x = 0; x < W; ++x) {
      const size_t idx = size_t(y) * W + x;
      if (!deep[idx]) continue;
      if (x + 1u < W && deep[idx + 1u]) {
        ++n_pairs;
        const int dr = std::abs(int(src_rgba[(idx + 1u) * 4u + 0u]) - int(src_rgba[idx * 4u + 0u]));
        const int dg = std::abs(int(src_rgba[(idx + 1u) * 4u + 1u]) - int(src_rgba[idx * 4u + 1u]));
        const int db = std::abs(int(src_rgba[(idx + 1u) * 4u + 2u]) - int(src_rgba[idx * 4u + 2u]));
        if (std::max({dr, dg, db}) >= 18) ++n_edges;
      }
      if (y + 1u < H && deep[idx + W]) {
        ++n_pairs;
        const int dr = std::abs(int(src_rgba[(idx + W) * 4u + 0u]) - int(src_rgba[idx * 4u + 0u]));
        const int dg = std::abs(int(src_rgba[(idx + W) * 4u + 1u]) - int(src_rgba[idx * 4u + 1u]));
        const int db = std::abs(int(src_rgba[(idx + W) * 4u + 2u]) - int(src_rgba[idx * 4u + 2u]));
        if (std::max({dr, dg, db}) >= 18) ++n_edges;
      }
    }
  }
  return n_pairs > 0 && (double(n_edges) / double(n_pairs)) > 0.015;
}

CondFeatures extract_from_rgba_impl(const uint8_t* src_rgba, uint32_t W, uint32_t H, int32_t alpha_kind_override) {
  CondFeatures out{};
  if (!src_rgba || W == 0u || H == 0u) return out;

  const size_t npix = size_t(W) * H;
  uint8_t mn = 255u, mx = 0u;
  bool any_mid = false;
  for (size_t i = 0; i < npix; ++i) {
    const uint8_t a = src_rgba[i * 4u + 3u];
    if (a < mn) mn = a;
    if (a > mx) mx = a;
    if (a > 1u && a < 254u) any_mid = true;
  }
  out.is_const_a = (mn == mx) ? 1u : 0u;
  if (alpha_kind_override >= 0) {
    out.ak = uint8_t(alpha_kind_override);
  } else if (mn == 255u) {
    out.ak = 0u;
  } else if (mn == mx) {
    out.ak = (mn == 0u) ? 3u : 4u;
  } else if (is_specular_alpha_mask_impl(src_rgba, W, H)) {
    out.ak = 0u;
  } else {
    out.ak = any_mid ? 2u : 1u;
  }

  const bool see_cutout = (out.ak == 1u) || (out.ak == 2u);
  static thread_local std::vector<float> yimg;
  yimg.resize(npix);
  for (size_t i = 0; i < npix; ++i) {
    const uint8_t a = src_rgba[i * 4u + 3u];
    if (see_cutout && a <= 1u) {
      yimg[i] = 0.0f;
    } else {
      const float r = src_rgba[i * 4u + 0u] * (1.0f / 255.0f);
      const float g = src_rgba[i * 4u + 1u] * (1.0f / 255.0f);
      const float b = src_rgba[i * 4u + 2u] * (1.0f / 255.0f);
      yimg[i] = (r + 2.0f * g + b) * 0.25f;
    }
  }

  float ex[4]{}, ey[4]{};
  if (W > 1u) {
    double sum_r[4]{}; uint64_t cnt_r[4]{};
    for (uint32_t y = 0; y < H; ++y) {
      const float* row = yimg.data() + size_t(y) * W;
      for (uint32_t x = 0; x + 1u < W; ++x) {
        const uint32_t r = x & 3u;
        sum_r[r] += std::fabs(row[x + 1u] - row[x]);
        cnt_r[r] += 1u;
      }
    }
    for (int r = 0; r < 4; ++r) ex[r] = cnt_r[r] ? float(sum_r[r] / double(cnt_r[r])) : 0.0f;
  }
  if (H > 1u) {
    double sum_r[4]{}; uint64_t cnt_r[4]{};
    for (uint32_t y = 0; y + 1u < H; ++y) {
      const uint32_t r = y & 3u;
      const float* r0 = yimg.data() + size_t(y) * W;
      const float* r1 = yimg.data() + size_t(y + 1u) * W;
      for (uint32_t x = 0; x < W; ++x) {
        sum_r[r] += std::fabs(r1[x] - r0[x]);
        cnt_r[r] += 1u;
      }
    }
    for (int r = 0; r < 4; ++r) ey[r] = cnt_r[r] ? float(sum_r[r] / double(cnt_r[r])) : 0.0f;
  }
  float d2x = 0.0f, d2y = 0.0f;
  if (H >= 3u && W >= 3u) {
    double sx = 0.0, sy = 0.0;
    for (uint32_t y = 0; y < H; ++y) {
      const float* row = yimg.data() + size_t(y) * W;
      for (uint32_t x = 0; x + 2u < W; ++x) sx += std::fabs(row[x + 2u] - 2.0f * row[x + 1u] + row[x]);
    }
    for (uint32_t y = 0; y + 2u < H; ++y) {
      const float* r0 = yimg.data() + size_t(y) * W;
      const float* r1 = yimg.data() + size_t(y + 1u) * W;
      const float* r2 = yimg.data() + size_t(y + 2u) * W;
      for (uint32_t x = 0; x < W; ++x) sy += std::fabs(r2[x] - 2.0f * r1[x] + r0[x]);
    }
    d2x = float(sx / double(size_t(H) * (W - 2u)));
    d2y = float(sy / double(size_t(H - 2u) * W));
  }

  out.feat10[0] = ex[0]; out.feat10[1] = ex[1]; out.feat10[2] = ex[2]; out.feat10[3] = ex[3];
  out.feat10[4] = ey[0]; out.feat10[5] = ey[1]; out.feat10[6] = ey[2]; out.feat10[7] = ey[3];
  out.feat10[8] = d2x;   out.feat10[9] = d2y;
  out.valid = true;
  return out;
}

}  // namespace

bool is_specular_alpha_mask(const uint8_t* src_rgba, uint32_t w, uint32_t h) {
  return is_specular_alpha_mask_impl(src_rgba, w, h);
}

CondFeatures extract_cond_features(const uint8_t* src_rgba, uint32_t w, uint32_t h, int32_t alpha_kind_override) {
  return extract_from_rgba_impl(src_rgba, w, h, alpha_kind_override);
}

CondFeatures extract_cond_features_dual_ia8(const uint8_t* src_rg_rgba, const uint8_t* src_ba_rgba,
                                            uint32_t w, uint32_t h, int32_t alpha_kind_override) {
  if (!src_rg_rgba || !src_ba_rgba || w == 0u || h == 0u) return {};
  const size_t n1 = size_t(w) * h;
  static thread_local std::vector<uint8_t> joint_1x;
  joint_1x.resize(n1 * 4u);
  for (size_t i = 0; i < n1; ++i) {
    joint_1x[i * 4u + 0u] = src_rg_rgba[i * 4u + 3u];  // R = p0.A
    joint_1x[i * 4u + 1u] = src_rg_rgba[i * 4u + 0u];  // G = p0.I
    joint_1x[i * 4u + 2u] = src_ba_rgba[i * 4u + 3u];  // B = p1.A
    joint_1x[i * 4u + 3u] = src_ba_rgba[i * 4u + 0u];  // A = p1.I
  }
  return extract_from_rgba_impl(joint_1x.data(), w, h, alpha_kind_override);
}

Upscaler::~Upscaler() { release(); }

void Upscaler::release() {
  ready_ = false;
  use_f16_ = false;
  cap_pixels_ = 0;
  cap_zp_ = 0;
  cap_qp_ = 0;
  cap_wht_blks_ = 0;
  slot_cursor_ = 0;
  weights_buf_ = nullptr;
  adaln_buf_ = nullptr;
  uniform_buf_ = nullptr;
  buf_shape28_ = buf_s0_ = buf_s1_ = buf_v0_ = buf_v1_ = nullptr;
  buf_h_in_ = buf_haar_sub_ = buf_haar_mid_ = buf_haar_out_ = nullptr;
  buf_wht_ac_ = buf_wht_rms_ = buf_wht_mid_ = buf_wht_cgate_ = nullptr;
  buf_z0_ = buf_z1_ = buf_q0_ = buf_q1_ = buf_tmp_a_ = buf_tmp_g_ = buf_tmp_u_ = buf_settled_ = nullptr;
  bg_stem_conv_ = bg_demod_adaln_ = nullptr;
  bg_haar_fwd_ = bg_haar_g0_ = bg_haar_g2_ = nullptr;
  bg_wht_fwd_ = bg_wht_g0_ = bg_wht_g2_ = nullptr;
  bg_demod_combine_ = bg_half_down_ = nullptr;
  bg_cm_inp_z0_ = bg_cm_inp_z1_ = bg_cm_inp_q0_ = bg_cm_inp_q1_ = nullptr;
  bg_cm_dw_ = bg_cm_out_z0_to_z1_ = bg_cm_out_z1_to_z0_ = bg_cm_out_q0_to_q1_ = bg_cm_out_q1_to_q0_ = nullptr;
  bg_q_down_z0_ = bg_q_down_z1_ = nullptr;
  bg_look_qk_q0_ = bg_look_attn_q0_to_q1_ = bg_look_qk_q1_ = bg_look_attn_q1_to_q0_ = nullptr;
  bg_q_up_q0_z0_to_z1_ = bg_q_up_q1_z0_to_z1_ = bg_q_up_q0_z1_to_z0_ = bg_q_up_q1_z1_to_z0_ = nullptr;
  bg_film_z0_ = bg_film_z1_ = nullptr;
  bg_detail_s_0_ = bg_detail_v_0_ = bg_detail_s_1_ = bg_detail_v_1_ = nullptr;
  bgl_stem_prep_ = bgl_std_ = bgl_demod_combine_ = bgl_detail_ = bgl_settle_ = bgl_head_ = nullptr;
  bgl_dual_pack_ = bgl_dual_unpack_ = nullptr;
  p_stem_prep_ = p_stem_conv_ = p_demod_adaln_ = p_haar_fwd_ = p_conv1x1_ = p_wht_fwd_ = p_demod_combine_ = nullptr;
  p_unshuffle_down_ = p_cm_inp_ = p_cm_dw_ = p_cm_out_ = p_look_qk_ = p_look_attn_ = p_q_up_add_ = p_film_apply_ = nullptr;
  p_detail_s_ = p_detail_v_ = p_settle_ = p_head_out_ = p_dual_pack_ = p_dual_unpack_ = nullptr;
  device_ = nullptr;
  queue_ = nullptr;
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
    const wgpu::BindGroupLayoutEntry e[4] = {u_entry(0), ro_tex(1), rw_buf(2), rw_buf(3)};
    const wgpu::BindGroupLayoutDescriptor d{.label = "wk2-bgl-prep", .entryCount = 4, .entries = e};
    bgl_stem_prep_ = device_.CreateBindGroupLayout(&d);
  }
  {
    const wgpu::BindGroupLayoutEntry e[7] = {u_entry(0), ro_buf(1), ro_buf(2), ro_buf(3), ro_buf(4), rw_buf(5), rw_buf(6)};
    const wgpu::BindGroupLayoutDescriptor d{.label = "wk2-bgl-std", .entryCount = 7, .entries = e};
    bgl_std_ = device_.CreateBindGroupLayout(&d);
  }
  {
    const wgpu::BindGroupLayoutEntry e[8] = {u_entry(0), ro_buf(1), ro_buf(2), ro_buf(3), ro_buf(4), ro_buf(5), ro_buf(6), rw_buf(7)};
    const wgpu::BindGroupLayoutDescriptor d{.label = "wk2-bgl-demod", .entryCount = 8, .entries = e};
    bgl_demod_combine_ = device_.CreateBindGroupLayout(&d);
  }
  {
    const wgpu::BindGroupLayoutEntry e[6] = {u_entry(0), ro_buf(1), ro_buf(2), ro_buf(3), rw_buf(4), rw_buf(5)};
    const wgpu::BindGroupLayoutDescriptor d{.label = "wk2-bgl-detail", .entryCount = 6, .entries = e};
    bgl_detail_ = device_.CreateBindGroupLayout(&d);
  }
  {
    const wgpu::BindGroupLayoutEntry e[5] = {u_entry(0), ro_buf(1), ro_tex(2), ro_buf(3), rw_buf(4)};
    const wgpu::BindGroupLayoutDescriptor d{.label = "wk2-bgl-settle", .entryCount = 5, .entries = e};
    bgl_settle_ = device_.CreateBindGroupLayout(&d);
  }
  {
    const wgpu::BindGroupLayoutEntry e[7] = {u_entry(0), ro_buf(1), ro_tex(2), ro_buf(3), ro_buf(4), ro_buf(5), wo_tex(6)};
    const wgpu::BindGroupLayoutDescriptor d{.label = "wk2-bgl-head", .entryCount = 7, .entries = e};
    bgl_head_ = device_.CreateBindGroupLayout(&d);
  }
  {
    const wgpu::BindGroupLayoutEntry e[3] = {ro_tex(0), ro_tex(1), wo_tex(2)};
    const wgpu::BindGroupLayoutDescriptor d{.label = "wk2-bgl-dual-pack", .entryCount = 3, .entries = e};
    bgl_dual_pack_ = device_.CreateBindGroupLayout(&d);
  }
  {
    const wgpu::BindGroupLayoutEntry e[3] = {ro_tex(0), wo_tex(1), wo_tex(2)};
    const wgpu::BindGroupLayoutDescriptor d{.label = "wk2-bgl-dual-unpack", .entryCount = 3, .entries = e};
    bgl_dual_unpack_ = device_.CreateBindGroupLayout(&d);
  }

  p_stem_prep_      = make_pipe(device_, bgl_stem_prep_,     kCommonWgsl, kStemPrepWgsl,          use_f16_, "wk2-stem-prep");
  p_stem_conv_      = make_pipe(device_, bgl_std_,           kCommonWgsl, kStemConvWgsl,          use_f16_, "wk2-stem-conv");
  p_demod_adaln_    = make_pipe(device_, bgl_std_,           kCommonWgsl, kDemodAdalnWgsl,        use_f16_, "wk2-demod-adaln");
  p_haar_fwd_       = make_pipe(device_, bgl_std_,           kCommonWgsl, kHaarFwdWgsl,           use_f16_, "wk2-haar-fwd");
  p_conv1x1_        = make_pipe(device_, bgl_std_,           kCommonWgsl, kConv1x1Wgsl,           use_f16_, "wk2-conv1x1");
  p_wht_fwd_        = make_pipe(device_, bgl_std_,           kCommonWgsl, kWhtFwdWgsl,            use_f16_, "wk2-wht-fwd");
  p_demod_combine_  = make_pipe(device_, bgl_demod_combine_, kCommonWgsl, kDemodCombineWgsl,      use_f16_, "wk2-demod-comb");
  p_unshuffle_down_ = make_pipe(device_, bgl_std_,           kCommonWgsl, kPixelUnshuffleDownWgsl,use_f16_, "wk2-down");
  p_cm_inp_         = make_pipe(device_, bgl_std_,           kCommonWgsl, kCondMixInpWgsl,        use_f16_, "wk2-cm-inp");
  p_cm_dw_          = make_pipe(device_, bgl_std_,           kCommonWgsl, kCondMixDwWgsl,         use_f16_, "wk2-cm-dw");
  p_cm_out_         = make_pipe(device_, bgl_std_,           kCommonWgsl, kCondMixOutWgsl,        use_f16_, "wk2-cm-out");
  p_look_qk_        = make_pipe(device_, bgl_std_,           kCommonWgsl, kLookQkWgsl,            use_f16_, "wk2-look-qk");
  p_look_attn_      = make_pipe(device_, bgl_std_,           kCommonWgsl, kLookAttnWgsl,          use_f16_, "wk2-look-attn");
  p_q_up_add_       = make_pipe(device_, bgl_std_,           kCommonWgsl, kQuarterUpAddWgsl,      use_f16_, "wk2-q-up");
  p_film_apply_     = make_pipe(device_, bgl_std_,           kCommonWgsl, kFilmApplyWgsl,         use_f16_, "wk2-film");
  p_detail_s_       = make_pipe(device_, bgl_detail_,        kCommonWgsl, kDetailSWgsl,           use_f16_, "wk2-detail-s");
  p_detail_v_       = make_pipe(device_, bgl_detail_,        kCommonWgsl, kDetailVWgsl,           use_f16_, "wk2-detail-v");
  p_settle_         = make_pipe(device_, bgl_settle_,        kCommonWgsl, kSettleWgsl,            use_f16_, "wk2-settle");
  p_head_out_       = make_pipe(device_, bgl_head_,          kCommonWgsl, kHeadOutWgsl,           use_f16_, "wk2-head");
  p_dual_pack_      = make_pipe(device_, bgl_dual_pack_,     nullptr,     kDualIa8PackWgsl,       false,    "wk2-dual-pack");
  p_dual_unpack_    = make_pipe(device_, bgl_dual_unpack_,   nullptr,     kDualIa8UnpackWgsl,     false,    "wk2-dual-unpack");

  if (!p_stem_prep_ || !p_head_out_ || !p_dual_pack_ || !p_dual_unpack_) {
    if (err) *err = "Failed to compile Worker V2 WGSL compute pipelines";
    return false;
  }
  return true;
}

bool Upscaler::init_from_file(const wgpu::Device& device, const wgpu::Queue& queue, const char* weights_bin_path,
                              std::string* err, bool force_fp32) {
  if (!weights_bin_path || !*weights_bin_path) {
    if (err) *err = "Empty weights path";
    return false;
  }
  std::ifstream f(weights_bin_path, std::ios::binary | std::ios::ate);
  if (!f.is_open()) {
    if (err) *err = std::string("Cannot open Worker V2 weights: ") + weights_bin_path;
    return false;
  }
  const auto sz = f.tellg();
  if (sz < 64) {
    if (err) *err = "Worker V2 weights truncated";
    return false;
  }
  std::vector<uint8_t> raw(static_cast<size_t>(sz));
  f.seekg(0);
  f.read(reinterpret_cast<char*>(raw.data()), sz);
  if (!f) {
    if (err) *err = "Failed reading Worker V2 weights";
    return false;
  }
  return init_from_memory(device, queue, raw.data(), raw.size(), err, force_fp32);
}

bool Upscaler::init_from_memory(const wgpu::Device& device, const wgpu::Queue& queue, const uint8_t* raw_data,
                                size_t raw_size, std::string* err, bool force_fp32) {
  release();
  if (!device || !queue || !raw_data || raw_size < 64) {
    if (err) *err = "Invalid device/queue/weights buffer";
    return false;
  }
  if (std::memcmp(raw_data, "WK20", 4) != 0) {
    if (err) *err = "Invalid Worker V2 weights magic (expected WK20)";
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
  n_half_pre_ = hdr[10];
  n_half_post_ = hdr[11];
  n_q_blocks_ = hdr[12];
  expand_ = (ver >= 2u && hdr[14] >= 1u) ? hdr[14] : 1u;
  is_queen_ = (ver >= 2u);
  if (ver != 1u || c1_ != 64u || c2_ != 128u || c4_ != 256u || expand_ != 1u) {
    if (err) *err = "Unsupported APIS V2 version or channel layout";
    return false;
  }
  adaln_total_vec4_ = 48u + (n_half_pre_ + n_half_post_) * (3u * c2_ / 4u) + n_q_blocks_ * (3u * c4_ / 4u);
  const size_t data_off = 64u + size_t(nt) * 96u;
  if (raw_size < data_off + size_t(total_elems) * 2u) {
    if (err) *err = "Worker V2 payload truncated";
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

  const bool env_fp32 = [] {
    const char* e = std::getenv("EOP_WORKER_FP32");
    if (!e || !*e) e = std::getenv("WORKER_V2_FP32");
    return e && e[0] == '1';
  }();
  use_f16_ = !force_fp32 && !env_fp32 && device.HasFeature(wgpu::FeatureName::ShaderF16);
  device_ = device;
  queue_ = queue;

  const uint16_t* src16 = reinterpret_cast<const uint16_t*>(raw_data + data_off);
  auto get_src = [&](const char* name, uint32_t want_n, const uint16_t*& ptr) -> bool {
    auto it = tbl.find(name);
    if (it == tbl.end() || it->second.n != want_n) {
      if (err) *err = std::string("Missing/mismatched tensor: ") + name;
      return false;
    }
    ptr = src16 + it->second.off;
    return true;
  };
  auto load_cpu_f32 = [&](const char* name, uint32_t want_n, std::vector<float>& dst) -> bool {
    const uint16_t* p = nullptr;
    if (!get_src(name, want_n, p)) return false;
    dst.resize(want_n);
    for (uint32_t i = 0; i < want_n; ++i) dst[i] = fp16_to_fp32(p[i]);
    return true;
  };

  bool ok = true;
  ok &= load_cpu_f32("phase_detector.head.0.weight", 32 * 10, cpu_w_.pd_w0);
  ok &= load_cpu_f32("phase_detector.head.0.bias", 32, cpu_w_.pd_b0);
  ok &= load_cpu_f32("phase_detector.head.2.weight", 9 * 32, cpu_w_.pd_w2);
  ok &= load_cpu_f32("phase_detector.head.2.bias", 9, cpu_w_.pd_b2);
  ok &= load_cpu_f32("cond_enc.fmt_emb.weight", 19 * 112, cpu_w_.fmt_emb);
  ok &= load_cpu_f32("cond_enc.ak_emb.weight", 8 * 48, cpu_w_.ak_emb);
  ok &= load_cpu_f32("cond_enc.blk_proj.weight", 96 * 14, cpu_w_.blk_w);
  ok &= load_cpu_f32("cond_enc.blk_proj.bias", 96, cpu_w_.blk_b);
  ok &= load_cpu_f32("cond_enc.mlp.0.weight", 192 * 256, cpu_w_.mlp_w0);
  ok &= load_cpu_f32("cond_enc.mlp.0.bias", 192, cpu_w_.mlp_b0);
  ok &= load_cpu_f32("cond_enc.mlp.2.weight", 192 * 192, cpu_w_.mlp_w2);
  ok &= load_cpu_f32("cond_enc.mlp.2.bias", 192, cpu_w_.mlp_b2);
  has_pyr_cond_ = tbl.count("pyr_cond.1.weight") > 0;
  if (has_pyr_cond_) {
    ok &= load_cpu_f32("pyr_cond.1.weight", 36 * 192, cpu_w_.pyr_w);
    ok &= load_cpu_f32("pyr_cond.1.bias", 36, cpu_w_.pyr_b);
  }
  const uint32_t pyr_cdim = has_pyr_cond_ ? 36u : 192u;

  auto load_adaln = [&](const std::string& pfx, uint32_t dim, uint32_t cdim, CpuCondWeights::AdalnW& dst) -> bool {
    dst.dim = dim; dst.cond_dim = cdim;
    return load_cpu_f32((pfx + "norm.weight").c_str(), dim, dst.norm_w) &&
           load_cpu_f32((pfx + "proj.weight").c_str(), dim * 3u * cdim, dst.proj_w) &&
           load_cpu_f32((pfx + "proj.bias").c_str(), dim * 3u, dst.proj_b);
  };
  ok &= load_adaln("stem_demod.adaln.", 64, 192, cpu_w_.stem_demod);
  cpu_w_.half_pre.resize(n_half_pre_);
  for (uint32_t i = 0; i < n_half_pre_; ++i)
    ok &= load_adaln("half_path.pre." + std::to_string(i) + ".adaln.", c2_, pyr_cdim, cpu_w_.half_pre[i]);
  cpu_w_.half_post.resize(n_half_post_);
  for (uint32_t i = 0; i < n_half_post_; ++i) {
    const std::string hp_pfx = is_queen_
        ? ("half_path.blocks." + std::to_string(i) + ".adaln.")
        : ("half_path.post." + std::to_string(i) + ".adaln.");
    ok &= load_adaln(hp_pfx, c2_, pyr_cdim, cpu_w_.half_post[i]);
  }
  cpu_w_.q_blocks.resize(n_q_blocks_);
  for (uint32_t i = 0; i < n_q_blocks_; ++i)
    ok &= load_adaln("quarter_path.blocks." + std::to_string(i) + ".adaln.", c4_, pyr_cdim, cpu_w_.q_blocks[i]);
  if (!ok) return false;

  std::vector<uint16_t> w16;
  w16.reserve(total_elems + 16384u);

  auto append_raw4 = [&](const char* name, uint32_t want_n, uint32_t& dst_off4) -> bool {
    const uint16_t* p = nullptr;
    if (!get_src(name, want_n, p)) return false;
    dst_off4 = uint32_t(w16.size() / 4u);
    w16.insert(w16.end(), p, p + want_n);
    while (w16.size() % 4u != 0u) w16.push_back(0u);
    return true;
  };
  auto append_stem3x3 = [&](uint32_t& dst_off4) -> bool {
    const uint16_t* p = nullptr;
    if (!get_src("stem_conv.weight", 64u * 28u * 9u, p)) return false;
    dst_off4 = uint32_t(w16.size() / 4u);
    for (uint32_t o4 = 0; o4 < 16u; ++o4)
      for (uint32_t tap = 0; tap < 9u; ++tap)
        for (uint32_t ic = 0; ic < 32u; ++ic)
          for (uint32_t l = 0; l < 4u; ++l)
            w16.push_back(ic < 28u ? p[((o4 * 4u + l) * 28u + ic) * 9u + tap] : 0u);
    return true;
  };
  auto append_conv3x3_oc4 = [&](const char* name, uint32_t oc, uint32_t ic, uint32_t& dst_off4) -> bool {
    const uint16_t* p = nullptr;
    if (!get_src(name, oc * ic * 9u, p)) return false;
    dst_off4 = uint32_t(w16.size() / 4u);
    for (uint32_t o4 = 0; o4 < oc / 4u; ++o4)
      for (uint32_t tap = 0; tap < 9u; ++tap)
        for (uint32_t ii = 0; ii < ic; ++ii)
          for (uint32_t l = 0; l < 4u; ++l)
            w16.push_back(p[((o4 * 4u + l) * ic + ii) * 9u + tap]);
    return true;
  };
  auto append_conv3x3_raw = [&](const char* name, uint32_t oc, uint32_t ic, uint32_t& dst_off4) -> bool {
    const uint16_t* p = nullptr;
    if (!get_src(name, oc * ic * 9u, p)) return false;
    dst_off4 = uint32_t(w16.size() / 4u);
    for (uint32_t o = 0; o < oc; ++o)
      for (uint32_t tap = 0; tap < 9u; ++tap)
        for (uint32_t ii = 0; ii < ic; ++ii)
          w16.push_back(p[(o * ic + ii) * 9u + tap]);
    return true;
  };
  auto append_mat4 = [&](const char* name, uint32_t oc, uint32_t ic, uint32_t& dst_off4) -> bool {
    const uint16_t* p = nullptr;
    if (!get_src(name, oc * ic, p)) return false;
    dst_off4 = uint32_t(w16.size() / 4u);
    for (uint32_t o4 = 0; o4 < oc / 4u; ++o4)
      for (uint32_t ii = 0; ii < ic; ++ii)
        for (uint32_t l = 0; l < 4u; ++l)
          w16.push_back(p[(o4 * 4u + l) * ic + ii]);
    return true;
  };
  auto append_mat8 = [&](const char* name, uint32_t oc, uint32_t ic, uint32_t& dst_off4) -> bool {
    const uint16_t* p = nullptr;
    if (!get_src(name, oc * ic, p)) return false;
    dst_off4 = uint32_t(w16.size() / 4u);
    for (uint32_t o8 = 0; o8 < oc / 8u; ++o8)
      for (uint32_t ii = 0; ii < ic; ++ii)
        for (uint32_t l = 0; l < 8u; ++l)
          w16.push_back(p[(o8 * 8u + l) * ic + ii]);
    return true;
  };
  auto append_mat4_pair = [&](const char* name, uint32_t half_oc, uint32_t ic, uint32_t& dst_off4) -> bool {
    const uint16_t* p = nullptr;
    if (!get_src(name, 2u * half_oc * ic, p)) return false;
    dst_off4 = uint32_t(w16.size() / 4u);
    for (uint32_t o4 = 0; o4 < half_oc / 4u; ++o4)
      for (uint32_t ii = 0; ii < ic; ++ii) {
        for (uint32_t l = 0; l < 4u; ++l) w16.push_back(p[(o4 * 4u + l) * ic + ii]);
        for (uint32_t l = 0; l < 4u; ++l) w16.push_back(p[(half_oc + o4 * 4u + l) * ic + ii]);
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
  auto append_unshuffle_down = [&](const char* name, uint32_t oc, uint32_t ic, uint32_t& dst_off4) -> bool {
    const uint16_t* p = nullptr;
    if (!get_src(name, oc * 4u * ic, p)) return false;
    dst_off4 = uint32_t(w16.size() / 4u);
    for (uint32_t o4 = 0; o4 < oc / 4u; ++o4)
      for (uint32_t sub = 0; sub < 4u; ++sub)
        for (uint32_t c = 0; c < ic; ++c)
          for (uint32_t l = 0; l < 4u; ++l)
            w16.push_back(p[(o4 * 4u + l) * (4u * ic) + c * 4u + sub]);
    return true;
  };
  auto append_q_up_w = [&](uint32_t& dst_off4) -> bool {
    const uint16_t* p = nullptr;
    if (!get_src("quarter_path.up.weight", (c2_ * 4u) * c4_, p)) return false;
    dst_off4 = uint32_t(w16.size() / 4u);
    for (uint32_t sub = 0; sub < 4u; ++sub)
      for (uint32_t o4 = 0; o4 < c2_ / 4u; ++o4)
        for (uint32_t ic = 0; ic < c4_; ++ic)
          for (uint32_t l = 0; l < 4u; ++l)
            w16.push_back(p[((o4 * 4u + l) * 4u + sub) * c4_ + ic]);
    return true;
  };
  auto append_q_up_b = [&](uint32_t& dst_off4) -> bool {
    const uint16_t* p = nullptr;
    if (!get_src("quarter_path.up.bias", c2_ * 4u, p)) return false;
    dst_off4 = uint32_t(w16.size() / 4u);
    for (uint32_t sub = 0; sub < 4u; ++sub)
      for (uint32_t o4 = 0; o4 < c2_ / 4u; ++o4)
        for (uint32_t l = 0; l < 4u; ++l)
          w16.push_back(p[(o4 * 4u + l) * 4u + sub]);
    return true;
  };
  auto append_film_w = [&](uint32_t& dst_off4) -> bool {
    const uint16_t* p = nullptr;
    if (!get_src("half_path.up.weight", 512u * c2_, p)) return false;
    dst_off4 = uint32_t(w16.size() / 4u);
    for (uint32_t sub = 0; sub < 4u; ++sub)
      for (uint32_t o4 = 0; o4 < 16u; ++o4)
        for (uint32_t ic = 0; ic < c2_; ++ic) {
          for (uint32_t l = 0; l < 4u; ++l) w16.push_back(p[((o4 * 4u + l) * 4u + sub) * c2_ + ic]);
          for (uint32_t l = 0; l < 4u; ++l) w16.push_back(p[((64u + o4 * 4u + l) * 4u + sub) * c2_ + ic]);
        }
    return true;
  };
  auto append_film_b = [&](uint32_t& dst_off4) -> bool {
    const uint16_t* p = nullptr;
    if (!get_src("half_path.up.bias", 512u, p)) return false;
    dst_off4 = uint32_t(w16.size() / 4u);
    for (uint32_t sub = 0; sub < 4u; ++sub)
      for (uint32_t o4 = 0; o4 < 16u; ++o4) {
        for (uint32_t l = 0; l < 4u; ++l) w16.push_back(p[(o4 * 4u + l) * 4u + sub]);
        for (uint32_t l = 0; l < 4u; ++l) w16.push_back(p[(64u + o4 * 4u + l) * 4u + sub]);
      }
    return true;
  };
  auto append_wht_gain = [&](uint32_t& dst_off4) -> bool {
    const uint16_t* p = nullptr;
    if (!get_src("stem_demod.wht_mode_gain", 64u * 15u, p)) return false;
    dst_off4 = uint32_t(w16.size() / 4u);
    for (uint32_t m = 0; m < 15u; ++m)
      for (uint32_t c = 0; c < 64u; ++c)
        w16.push_back(p[c * 15u + m]);
    return true;
  };
  const uint32_t n_look_heads = c4_ / 32u;
  auto append_rel = [&](const char* name, uint32_t& dst_off4) -> bool {
    const uint16_t* p = nullptr;
    if (!get_src(name, n_look_heads * 361u, p)) return false;
    dst_off4 = uint32_t(w16.size() / 4u);
    for (uint32_t h = 0; h < n_look_heads; ++h) {
      const uint16_t* row = p + h * 361u;
      w16.insert(w16.end(), row, row + 361u);
      w16.push_back(0u); w16.push_back(0u); w16.push_back(0u);
    }
    return true;
  };
  auto append_settle_w = [&](uint32_t& dst_off4) -> bool {
    const uint16_t* p = nullptr;
    if (!get_src("settle.weight", 48u * 64u, p)) return false;
    dst_off4 = uint32_t(w16.size() / 4u);
    for (uint32_t grp = 0; grp < 6u; ++grp)
      for (uint32_t ic = 0; ic < 64u; ++ic) {
        for (uint32_t o = 0; o < 4u; ++o) w16.push_back(p[(grp * 4u + o) * 64u + ic]);
        for (uint32_t o = 0; o < 4u; ++o) w16.push_back(p[(24u + grp * 4u + o) * 64u + ic]);
      }
    return true;
  };
  auto append_head_w = [&](uint32_t& dst_off4) -> bool {
    const uint16_t* p = nullptr;
    if (!get_src("head.weight", 384u * 64u, p)) return false;
    dst_off4 = uint32_t(w16.size() / 4u);
    for (uint32_t ph = 0; ph < 16u; ++ph)
      for (uint32_t ic = 0; ic < 64u; ++ic)
        for (uint32_t o = 0; o < 24u; ++o)
          w16.push_back(p[(ph * 24u + o) * 64u + ic]);
    return true;
  };

  ok &= append_raw4("phase_table", 16 * 64, off_.phase_table);
  ok &= append_raw4("gain", 8, off_.gain);
  ok &= append_stem3x3(off_.stem_w);
  ok &= append_raw4("stem_conv.bias", 64, off_.stem_b);
  ok &= append_raw4("stem_act.weight", 64, off_.stem_act);
  ok &= append_wht_gain(off_.wht_mode_gain);
  ok &= append_mat4("stem_demod.haar_gate.0.weight", 128, 256, off_.haar_g0_w);
  ok &= append_raw4("stem_demod.haar_gate.0.bias", 128, off_.haar_g0_b);
  ok &= append_mat4("stem_demod.haar_gate.2.weight", 256, 128, off_.haar_g2_w);
  ok &= append_raw4("stem_demod.haar_gate.2.bias", 256, off_.haar_g2_b);
  ok &= append_mat4("stem_demod.wht_chan_gate.0.weight", 32, 64, off_.wht_g0_w);
  ok &= append_raw4("stem_demod.wht_chan_gate.0.bias", 32, off_.wht_g0_b);
  ok &= append_mat4("stem_demod.wht_chan_gate.2.weight", 64, 32, off_.wht_g2_w);
  ok &= append_raw4("stem_demod.wht_chan_gate.2.bias", 64, off_.wht_g2_b);

  const uint32_t h2 = c2_ * expand_;
  const uint32_t h4 = c4_ * expand_;
  ok &= append_unshuffle_down("half_path.down.weight", c2_, 64, off_.half_down_w);
  ok &= append_raw4("half_path.down.bias", c2_, off_.half_down_b);
  off_.half_pre.resize(n_half_pre_);
  for (uint32_t i = 0; i < n_half_pre_; ++i) {
    std::string p = "half_path.pre." + std::to_string(i) + ".";
    ok &= append_mat4_pair((p + "inp.weight").c_str(), h2, c2_, off_.half_pre[i].inp_w);
    ok &= append_raw4((p + "inp.bias").c_str(), 2u * h2, off_.half_pre[i].inp_b);
    ok &= append_dw((p + "dw.weight").c_str(), h2, 9, off_.half_pre[i].dw_w);
    ok &= append_raw4((p + "dw.bias").c_str(), h2, off_.half_pre[i].dw_b);
    ok &= append_mat8((p + "out.weight").c_str(), c2_, h2, off_.half_pre[i].out_w);
  }
  off_.half_post.resize(n_half_post_);
  for (uint32_t i = 0; i < n_half_post_; ++i) {
    std::string p = is_queen_
        ? ("half_path.blocks." + std::to_string(i) + ".")
        : ("half_path.post." + std::to_string(i) + ".");
    ok &= append_mat4_pair((p + "inp.weight").c_str(), h2, c2_, off_.half_post[i].inp_w);
    ok &= append_raw4((p + "inp.bias").c_str(), 2u * h2, off_.half_post[i].inp_b);
    ok &= append_dw((p + "dw.weight").c_str(), h2, 9, off_.half_post[i].dw_w);
    ok &= append_raw4((p + "dw.bias").c_str(), h2, off_.half_post[i].dw_b);
    ok &= append_mat8((p + "out.weight").c_str(), c2_, h2, off_.half_post[i].out_w);
  }
  ok &= append_film_w(off_.half_up_w);
  ok &= append_film_b(off_.half_up_b);

  ok &= append_unshuffle_down("quarter_path.down.weight", c4_, c2_, off_.q_down_w);
  ok &= append_raw4("quarter_path.down.bias", c4_, off_.q_down_b);
  off_.q_blocks.resize(n_q_blocks_);
  for (uint32_t i = 0; i < n_q_blocks_; ++i) {
    std::string p = "quarter_path.blocks." + std::to_string(i) + ".";
    ok &= append_mat4_pair((p + "inp.weight").c_str(), h4, c4_, off_.q_blocks[i].inp_w);
    ok &= append_raw4((p + "inp.bias").c_str(), 2u * h4, off_.q_blocks[i].inp_b);
    ok &= append_dw((p + "dw.weight").c_str(), h4, 25, off_.q_blocks[i].dw_w);
    ok &= append_raw4((p + "dw.bias").c_str(), h4, off_.q_blocks[i].dw_b);
    ok &= append_mat8((p + "out.weight").c_str(), c4_, h4, off_.q_blocks[i].out_w);
  }
  const int look_pos[4] = {3, 6, 9, 12};
  for (int i = 0; i < 4; ++i) {
    std::string p = "quarter_path.looks." + std::to_string(look_pos[i]) + ".";
    ok &= append_rel((p + "rel").c_str(), off_.looks[i].rel);
    ok &= append_raw4((p + "gain").c_str(), c4_, off_.looks[i].gain);
    ok &= append_mat4_pair((p + "qk.weight").c_str(), c4_ / 2u, c4_, off_.looks[i].qk_w);
  }
  ok &= append_q_up_w(off_.q_up_w);
  ok &= append_q_up_b(off_.q_up_b);

  for (int i = 0; i < 4; ++i) {
    std::string p = "detail." + std::to_string(i) + ".";
    ok &= append_conv3x3_oc4((p + "shape.weight").c_str(), 64, 64, off_.detail[i].shape_w);
    ok &= append_raw4((p + "shape.bias").c_str(), 64, off_.detail[i].shape_b);
    ok &= append_mat4((p + "energy.weight").c_str(), 64, 8, off_.detail[i].energy_w);
    ok &= append_conv3x3_raw((p + "vector.weight").c_str(), 8, 8, off_.detail[i].vector_w);
  }
  ok &= append_settle_w(off_.settle_w);
  ok &= append_raw4("settle.bias", 48, off_.settle_b);
  ok &= append_head_w(off_.head_w);
  ok &= append_raw4("head.bias", 384, off_.head_b);
  if (!ok) return false;

  if (use_f16_) {
    weights_buf_ = make_buf(device_, uint64_t(w16.size()) * 2u,
                            wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst, "wk2-weights-f16");
    queue_.WriteBuffer(weights_buf_, 0, w16.data(), uint64_t(w16.size()) * 2u);
    adaln_buf_ = make_buf(device_, uint64_t(kNumSlots) * uint64_t(adaln_total_vec4_) * 8u,
                          wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst, "wk2-adaln-f16");
  } else {
    std::vector<float> wf(w16.size());
    for (size_t i = 0; i < w16.size(); ++i) wf[i] = fp16_to_fp32(w16[i]);
    weights_buf_ = make_buf(device_, uint64_t(wf.size()) * 4u,
                            wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst, "wk2-weights-f32");
    queue_.WriteBuffer(weights_buf_, 0, wf.data(), uint64_t(wf.size()) * 4u);
    adaln_buf_ = make_buf(device_, uint64_t(kNumSlots) * uint64_t(adaln_total_vec4_) * 16u,
                          wgpu::BufferUsage::Storage | wgpu::BufferUsage::CopyDst, "wk2-adaln-f32");
  }
  uniform_buf_ = make_buf(device_, uint64_t(kNumSlots) * uint64_t(kMaxDispatchesPerCall) * kUniformSlotStride,
                          wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst, "wk2-uniforms");

  if (!create_pipelines(err)) return false;
  ready_ = true;
  return true;
}

void Upscaler::eval_cpu_conditioning(const CondFeatures& feat, const UpscaleParams& p, CondEvalOut& out) const {
  float feat10[10]{};
  if (feat.valid) {
    out.ak = (p.alpha_kind_override >= 0) ? uint32_t(p.alpha_kind_override) : uint32_t(feat.ak);
    out.is_const_a = feat.is_const_a;
    std::memcpy(feat10, feat.feat10, sizeof(feat10));
  } else {
    out.ak = (p.alpha_kind_override >= 0) ? uint32_t(p.alpha_kind_override) : 0u;
    out.is_const_a = (out.ak == 0u || out.ak == 4u) ? 1u : 0u;
  }

  float h32[32], raw9[9];
  linear_cpu(feat10, 10, cpu_w_.pd_w0.data(), cpu_w_.pd_b0.data(), h32, 32);
  for (int i = 0; i < 32; ++i) h32[i] = silu_f(h32[i]);
  linear_cpu(h32, 32, cpu_w_.pd_w2.data(), cpu_w_.pd_b2.data(), raw9, 9);

  auto softmax4 = [](const float in[4], float out4[4]) -> uint32_t {
    float m = std::max(std::max(in[0], in[1]), std::max(in[2], in[3]));
    float s = 0.0f;
    uint32_t argm = 0;
    for (uint32_t i = 0; i < 4; ++i) {
      out4[i] = std::exp(in[i] - m);
      s += out4[i];
      if (in[i] > in[argm]) argm = i;
    }
    for (int i = 0; i < 4; ++i) out4[i] /= s;
    return argm;
  };
  const uint32_t blind_ox = softmax4(raw9 + 0, out.px);
  const uint32_t blind_oy = softmax4(raw9 + 4, out.py);
  out.blind_blk = 1.0f / (1.0f + std::exp(-raw9[8]));

  out.active_blk = p.is_gc_block ? 1u : 0u;
  out.ox = p.is_gc_block ? 0u : blind_ox;
  out.oy = p.is_gc_block ? 0u : blind_oy;
  const float eff_blk = p.is_gc_block ? 1.0f : out.blind_blk;
  out.demod_w = eff_blk;

  const float ex_span = std::max({feat10[0], feat10[1], feat10[2], feat10[3]}) -
                        std::min({feat10[0], feat10[1], feat10[2], feat10[3]});
  const float ey_span = std::max({feat10[4], feat10[5], feat10[6], feat10[7]}) -
                        std::min({feat10[4], feat10[5], feat10[6], feat10[7]});
  float blk14[14] = {
      eff_blk, ex_span, ey_span, feat10[8], feat10[9], p.is_gc_block ? 1.0f : 0.0f,
      out.px[0], out.px[1], out.px[2], out.px[3],
      out.py[0], out.py[1], out.py[2], out.py[3],
  };

  const uint32_t fid = std::min(p.format_id, 18u);
  const uint32_t ak_emb_id = std::min(out.ak, 7u);
  float c256[256];
  std::memcpy(c256, cpu_w_.fmt_emb.data() + size_t(fid) * 112u, 112u * sizeof(float));
  std::memcpy(c256 + 112, cpu_w_.ak_emb.data() + size_t(ak_emb_id) * 48u, 48u * sizeof(float));
  linear_cpu(blk14, 14, cpu_w_.blk_w.data(), cpu_w_.blk_b.data(), c256 + 160, 96);

  float c192a[192], cond192[192];
  linear_cpu(c256, 256, cpu_w_.mlp_w0.data(), cpu_w_.mlp_b0.data(), c192a, 192);
  for (int i = 0; i < 192; ++i) c192a[i] = silu_f(c192a[i]);
  linear_cpu(c192a, 192, cpu_w_.mlp_w2.data(), cpu_w_.mlp_b2.data(), cond192, 192);
  for (int i = 0; i < 192; ++i) cond192[i] = silu_f(cond192[i]);

  float pcond36[36]{};
  const float* pyr_cv = cond192;
  if (has_pyr_cond_) {
    float cond192_s[192];
    for (int i = 0; i < 192; ++i) cond192_s[i] = silu_f(cond192[i]);
    linear_cpu(cond192_s, 192, cpu_w_.pyr_w.data(), cpu_w_.pyr_b.data(), pcond36, 36);
    pyr_cv = pcond36;
  }

  out.adaln_f32.resize(size_t(adaln_total_vec4_) * 4u);
  float* dst = out.adaln_f32.data();
  std::vector<float> tmp(std::max(c2_, c4_) * 3u);
  auto emit_adaln = [&](const CpuCondWeights::AdalnW& aw, const float* cv) {
    const uint32_t d = aw.dim;
    linear_cpu(cv, aw.cond_dim, aw.proj_w.data(), aw.proj_b.data(), tmp.data(), d * 3u);
    for (uint32_t i = 0; i < d; ++i) dst[i] = aw.norm_w[i] * (1.0f + tmp[i]);
    for (uint32_t i = 0; i < d; ++i) dst[d + i] = tmp[d + i];
    for (uint32_t i = 0; i < d; ++i) dst[2u * d + i] = 0.5f * (1.0f + std::tanh(tmp[2u * d + i]));
    dst += 3u * d;
  };
  emit_adaln(cpu_w_.stem_demod, cond192);
  for (uint32_t i = 0; i < n_half_pre_; ++i) emit_adaln(cpu_w_.half_pre[i], pyr_cv);
  for (uint32_t i = 0; i < n_half_post_; ++i) emit_adaln(cpu_w_.half_post[i], pyr_cv);
  for (uint32_t i = 0; i < n_q_blocks_; ++i) emit_adaln(cpu_w_.q_blocks[i], pyr_cv);
}

bool Upscaler::ensure_scratch(uint32_t w, uint32_t h) {
  if (!ready_) return false;
  const uint32_t pixels = std::max<uint32_t>(w * h, 64u);
  const uint32_t zw = (w + 1u) / 2u, zh = (h + 1u) / 2u;
  const uint32_t zp = std::max<uint32_t>(zw * zh, 64u);
  const uint32_t qw = (zw + 1u) / 2u, qh = (zh + 1u) / 2u;
  const uint32_t qp = std::max<uint32_t>(qw * qh, 64u);
  const uint32_t wb = (w + 6u) / 4u;
  const uint32_t hb = (h + 6u) / 4u;
  const uint32_t wht_blks = std::max<uint32_t>(wb * hb, 16u);
  if (pixels <= cap_pixels_ && zp <= cap_zp_ && qp <= cap_qp_ && wht_blks <= cap_wht_blks_) return true;

  cap_pixels_ = std::max<uint32_t>(pixels, cap_pixels_);
  cap_zp_ = std::max<uint32_t>(zp, cap_zp_);
  cap_qp_ = std::max<uint32_t>(qp, cap_qp_);
  cap_wht_blks_ = std::max<uint32_t>(wht_blks, cap_wht_blks_);
  const uint64_t es = use_f16_ ? 2ull : 4ull;
  const uint64_t P = cap_pixels_;
  const uint64_t ZP = cap_zp_;
  const uint64_t QP = cap_qp_;
  const uint64_t WB = cap_wht_blks_;
  const auto su = wgpu::BufferUsage::Storage;

  buf_shape28_   = make_buf(device_, P * 32u * es, su, "wk2-shape28");
  buf_s0_        = make_buf(device_, P * 64u * es, su, "wk2-s0");
  buf_s1_        = make_buf(device_, P * 64u * es, su, "wk2-s1");
  buf_v0_        = make_buf(device_, P * 24u * 4u, su, "wk2-v0");
  buf_v1_        = make_buf(device_, P * 24u * 4u, su, "wk2-v1");
  buf_h_in_      = make_buf(device_, P * 64u * es, su, "wk2-h-in");
  buf_haar_sub_  = make_buf(device_, ZP * 256u * es, su, "wk2-haar-sub");
  buf_haar_mid_  = make_buf(device_, ZP * 128u * es, su, "wk2-haar-mid");
  buf_haar_out_  = make_buf(device_, ZP * 256u * es, su, "wk2-haar-out");
  buf_wht_ac_    = make_buf(device_, WB * 960u * es, su, "wk2-wht-ac");
  buf_wht_rms_   = make_buf(device_, WB * 64u * es, su, "wk2-wht-rms");
  buf_wht_mid_   = make_buf(device_, WB * 32u * es, su, "wk2-wht-mid");
  buf_wht_cgate_ = make_buf(device_, WB * 64u * es, su, "wk2-wht-cgate");
  buf_z0_        = make_buf(device_, ZP * c2_ * es, su, "wk2-z0");
  buf_z1_        = make_buf(device_, ZP * c2_ * es, su, "wk2-z1");
  buf_q0_        = make_buf(device_, QP * c4_ * es, su, "wk2-q0");
  buf_q1_        = make_buf(device_, QP * c4_ * es, su, "wk2-q1");
  const uint64_t tmp_sz = std::max(ZP * c2_ * expand_, QP * c4_ * expand_) * es;
  buf_tmp_a_     = make_buf(device_, tmp_sz, su, "wk2-tmp-a");
  buf_tmp_g_     = make_buf(device_, tmp_sz, su, "wk2-tmp-g");
  buf_tmp_u_     = make_buf(device_, tmp_sz, su, "wk2-tmp-u");
  buf_settled_   = make_buf(device_, P * 4u * 4u, su, "wk2-settled");

  rebuild_static_bind_groups();
  return true;
}

void Upscaler::rebuild_static_bind_groups() {
  auto make_std_bg = [&](const wgpu::Buffer& ia, const wgpu::Buffer& ib,
                         const wgpu::Buffer& oa, const wgpu::Buffer& ob) {
    const wgpu::BindGroupEntry e[7] = {
        {.binding = 0, .buffer = uniform_buf_, .size = sizeof(UniformParams)},
        {.binding = 1, .buffer = weights_buf_},
        {.binding = 2, .buffer = adaln_buf_},
        {.binding = 3, .buffer = ia},
        {.binding = 4, .buffer = ib},
        {.binding = 5, .buffer = oa},
        {.binding = 6, .buffer = ob},
    };
    const wgpu::BindGroupDescriptor d{.layout = bgl_std_, .entryCount = 7, .entries = e};
    return device_.CreateBindGroup(&d);
  };
  auto make_detail_bg = [&](const wgpu::Buffer& ins, const wgpu::Buffer& inv,
                            const wgpu::Buffer& outs, const wgpu::Buffer& outv) {
    const wgpu::BindGroupEntry e[6] = {
        {.binding = 0, .buffer = uniform_buf_, .size = sizeof(UniformParams)},
        {.binding = 1, .buffer = weights_buf_},
        {.binding = 2, .buffer = ins},
        {.binding = 3, .buffer = inv},
        {.binding = 4, .buffer = outs},
        {.binding = 5, .buffer = outv},
    };
    const wgpu::BindGroupDescriptor d{.layout = bgl_detail_, .entryCount = 6, .entries = e};
    return device_.CreateBindGroup(&d);
  };

  bg_stem_conv_   = make_std_bg(buf_shape28_, buf_shape28_, buf_s0_, buf_s1_);
  bg_demod_adaln_ = make_std_bg(buf_s0_, buf_s0_, buf_h_in_, buf_s1_);
  bg_haar_fwd_    = make_std_bg(buf_h_in_, buf_h_in_, buf_haar_sub_, buf_haar_mid_);
  bg_haar_g0_     = make_std_bg(buf_haar_sub_, buf_haar_sub_, buf_haar_mid_, buf_s1_);
  bg_haar_g2_     = make_std_bg(buf_haar_mid_, buf_haar_sub_, buf_haar_out_, buf_s1_);
  bg_wht_fwd_     = make_std_bg(buf_h_in_, buf_h_in_, buf_wht_ac_, buf_wht_rms_);
  bg_wht_g0_      = make_std_bg(buf_wht_rms_, buf_wht_rms_, buf_wht_mid_, buf_wht_cgate_);
  bg_wht_g2_      = make_std_bg(buf_wht_mid_, buf_wht_mid_, buf_wht_cgate_, buf_tmp_u_);
  {
    const wgpu::BindGroupEntry e[8] = {
        {.binding = 0, .buffer = uniform_buf_, .size = sizeof(UniformParams)},
        {.binding = 1, .buffer = weights_buf_},
        {.binding = 2, .buffer = adaln_buf_},
        {.binding = 3, .buffer = buf_s0_},
        {.binding = 4, .buffer = buf_haar_out_},
        {.binding = 5, .buffer = buf_wht_ac_},
        {.binding = 6, .buffer = buf_wht_cgate_},
        {.binding = 7, .buffer = buf_s1_},
    };
    const wgpu::BindGroupDescriptor d{.layout = bgl_demod_combine_, .entryCount = 8, .entries = e};
    bg_demod_combine_ = device_.CreateBindGroup(&d);
  }
  bg_half_down_ = make_std_bg(buf_s1_, buf_s1_, buf_z0_, buf_z1_);

  bg_cm_inp_z0_       = make_std_bg(buf_z0_, buf_z0_, buf_tmp_a_, buf_tmp_g_);
  bg_cm_inp_z1_       = make_std_bg(buf_z1_, buf_z1_, buf_tmp_a_, buf_tmp_g_);
  bg_cm_inp_q0_       = make_std_bg(buf_q0_, buf_q0_, buf_tmp_a_, buf_tmp_g_);
  bg_cm_inp_q1_       = make_std_bg(buf_q1_, buf_q1_, buf_tmp_a_, buf_tmp_g_);
  bg_cm_dw_           = make_std_bg(buf_tmp_a_, buf_tmp_g_, buf_tmp_u_, buf_haar_mid_);
  bg_cm_out_z0_to_z1_ = make_std_bg(buf_tmp_u_, buf_z0_, buf_z1_, buf_tmp_g_);
  bg_cm_out_z1_to_z0_ = make_std_bg(buf_tmp_u_, buf_z1_, buf_z0_, buf_tmp_g_);
  bg_cm_out_q0_to_q1_ = make_std_bg(buf_tmp_u_, buf_q0_, buf_q1_, buf_tmp_g_);
  bg_cm_out_q1_to_q0_ = make_std_bg(buf_tmp_u_, buf_q1_, buf_q0_, buf_tmp_g_);

  bg_q_down_z0_          = make_std_bg(buf_z0_, buf_z0_, buf_q0_, buf_q1_);
  bg_q_down_z1_          = make_std_bg(buf_z1_, buf_z1_, buf_q0_, buf_q1_);
  bg_look_qk_q0_         = make_std_bg(buf_q0_, buf_q0_, buf_tmp_a_, buf_tmp_g_);
  bg_look_attn_q0_to_q1_ = make_std_bg(buf_q0_, buf_tmp_a_, buf_q1_, buf_tmp_g_);
  bg_look_qk_q1_         = make_std_bg(buf_q1_, buf_q1_, buf_tmp_a_, buf_tmp_g_);
  bg_look_attn_q1_to_q0_ = make_std_bg(buf_q1_, buf_tmp_a_, buf_q0_, buf_tmp_g_);
  bg_q_up_q0_z0_to_z1_   = make_std_bg(buf_q0_, buf_z0_, buf_z1_, buf_tmp_g_);
  bg_q_up_q1_z0_to_z1_   = make_std_bg(buf_q1_, buf_z0_, buf_z1_, buf_tmp_g_);
  bg_q_up_q0_z1_to_z0_   = make_std_bg(buf_q0_, buf_z1_, buf_z0_, buf_tmp_g_);
  bg_q_up_q1_z1_to_z0_   = make_std_bg(buf_q1_, buf_z1_, buf_z0_, buf_tmp_g_);
  bg_film_z0_            = make_std_bg(buf_s1_, buf_z0_, buf_s0_, buf_tmp_g_);
  bg_film_z1_            = make_std_bg(buf_s1_, buf_z1_, buf_s0_, buf_tmp_g_);

  bg_detail_s_0_ = make_detail_bg(buf_s0_, buf_v0_, buf_s1_, buf_v1_);
  bg_detail_v_0_ = make_detail_bg(buf_s1_, buf_v0_, buf_s0_, buf_v1_);
  bg_detail_s_1_ = make_detail_bg(buf_s1_, buf_v1_, buf_s0_, buf_v0_);
  bg_detail_v_1_ = make_detail_bg(buf_s0_, buf_v1_, buf_s1_, buf_v0_);
}

bool Upscaler::encode(const wgpu::CommandEncoder& enc, const wgpu::TextureView& src_view,
                      const wgpu::TextureView& dst_view_4x, const uint8_t* src_rgba_for_cond,
                      const UpscaleParams& params) {
  const CondFeatures cf = extract_cond_features(src_rgba_for_cond, params.width, params.height,
                                                params.alpha_kind_override);
  return encode(enc, src_view, dst_view_4x, cf, params);
}

bool Upscaler::encode(const wgpu::CommandEncoder& enc, const wgpu::TextureView& src_view,
                      const wgpu::TextureView& dst_view_4x, const CondFeatures& cond,
                      const UpscaleParams& p) {
  if (!enc) return false;
  return encode_impl(&enc, nullptr, nullptr, nullptr, 0u, src_view, dst_view_4x, cond, p, 0u, {});
}

bool Upscaler::encode_impl(const wgpu::CommandEncoder* single_enc, const wgpu::Instance* pace_instance,
                           const wgpu::Texture* copy_dst_tex, const wgpu::Buffer* copy_rb, uint32_t copy_bpr,
                           const wgpu::TextureView& src_view, const wgpu::TextureView& dst_view_4x,
                           const CondFeatures& cond, const UpscaleParams& p,
                           uint32_t pace_yield_us, const std::function<bool()>& should_cancel) {
  if (!ready_ || !src_view || !dst_view_4x || p.width == 0u || p.height == 0u) return false;
  if (!single_enc && !pace_instance) return false;
  const uint32_t W = p.width, H = p.height;
  const uint32_t zw = (W + 1u) / 2u, zh = (H + 1u) / 2u;
  const uint32_t qw = (zw + 1u) / 2u, qh = (zh + 1u) / 2u;
  const uint32_t wb = (W + 6u) / 4u, hb = (H + 6u) / 4u;
  const bool run_quarter = std::min(W, H) >= cutoff_;

  if (!ensure_scratch(W, H)) return false;

  const uint32_t slot = slot_cursor_;
  slot_cursor_ = (slot_cursor_ + 1u) % kNumSlots;
  const uint32_t adaln_vec4_base = slot * adaln_total_vec4_;
  const uint64_t adaln_byte_base = uint64_t(adaln_vec4_base) * (use_f16_ ? 8ull : 16ull);
  const uint32_t uniform_byte_base = slot * kMaxDispatchesPerCall * kUniformSlotStride;

  CondEvalOut ce;
  eval_cpu_conditioning(cond, p, ce);
  if (use_f16_) {
    std::vector<uint16_t> a16(ce.adaln_f32.size());
    for (size_t i = 0; i < ce.adaln_f32.size(); ++i) a16[i] = fp32_to_fp16(ce.adaln_f32[i]);
    queue_.WriteBuffer(adaln_buf_, adaln_byte_base, a16.data(), a16.size() * 2u);
  } else {
    queue_.WriteBuffer(adaln_buf_, adaln_byte_base, ce.adaln_f32.data(), ce.adaln_f32.size() * 4u);
  }

  UniformParams base_u{};
  base_u.w = W; base_u.h = H; base_u.zw = zw; base_u.zh = zh; base_u.qw = qw; base_u.qh = qh;
  base_u.bu = p.border_u; base_u.bv = p.border_v;
  base_u.ak = ce.ak; base_u.is_const_a = ce.is_const_a;
  base_u.active_blk = ce.active_blk; base_u.ox = ce.ox; base_u.oy = ce.oy;
  base_u.m0_bits = f32_bits(margins_[0]); base_u.m1_bits = f32_bits(margins_[1]);
  base_u.demod_w_bits = f32_bits(ce.demod_w);
  base_u.blind_blk_bits = f32_bits(ce.blind_blk);
  base_u.px0_bits = f32_bits(ce.px[0]); base_u.px1_bits = f32_bits(ce.px[1]);
  base_u.px2_bits = f32_bits(ce.px[2]); base_u.px3_bits = f32_bits(ce.px[3]);
  base_u.py0_bits = f32_bits(ce.py[0]); base_u.py1_bits = f32_bits(ce.py[1]);
  base_u.py2_bits = f32_bits(ce.py[2]); base_u.py3_bits = f32_bits(ce.py[3]);

  std::vector<uint8_t> ustage(size_t(kMaxDispatchesPerCall) * kUniformSlotStride, 0u);
  uint32_t u_idx = 0;
  auto push_u = [&](const UniformParams& u) -> uint32_t {
    const uint32_t off = u_idx * kUniformSlotStride;
    std::memcpy(ustage.data() + off, &u, sizeof(u));
    ++u_idx;
    return uniform_byte_base + off;
  };

  wgpu::BindGroup bg_prep, bg_settle, bg_head;
  {
    const wgpu::BindGroupEntry e[4] = {
        {.binding = 0, .buffer = uniform_buf_, .size = sizeof(UniformParams)},
        {.binding = 1, .textureView = src_view},
        {.binding = 2, .buffer = buf_shape28_},
        {.binding = 3, .buffer = buf_v0_},
    };
    const wgpu::BindGroupDescriptor d{.layout = bgl_stem_prep_, .entryCount = 4, .entries = e};
    bg_prep = device_.CreateBindGroup(&d);
  }
  {
    const wgpu::BindGroupEntry e[5] = {
        {.binding = 0, .buffer = uniform_buf_, .size = sizeof(UniformParams)},
        {.binding = 1, .buffer = weights_buf_},
        {.binding = 2, .textureView = src_view},
        {.binding = 3, .buffer = buf_s0_},
        {.binding = 4, .buffer = buf_settled_},
    };
    const wgpu::BindGroupDescriptor d{.layout = bgl_settle_, .entryCount = 5, .entries = e};
    bg_settle = device_.CreateBindGroup(&d);
  }
  {
    const wgpu::BindGroupEntry e[7] = {
        {.binding = 0, .buffer = uniform_buf_, .size = sizeof(UniformParams)},
        {.binding = 1, .buffer = weights_buf_},
        {.binding = 2, .textureView = src_view},
        {.binding = 3, .buffer = buf_s0_},
        {.binding = 4, .buffer = buf_v0_},
        {.binding = 5, .buffer = buf_settled_},
        {.binding = 6, .textureView = dst_view_4x},
    };
    const wgpu::BindGroupDescriptor d{.layout = bgl_head_, .entryCount = 7, .entries = e};
    bg_head = device_.CreateBindGroup(&d);
  }

  struct DispatchCmd {
    wgpu::ComputePipeline pipe;
    wgpu::BindGroup bg;
    uint32_t uoff, gx, gy, gz;
  };
  std::vector<DispatchCmd> cmds;
  cmds.reserve(80);
  auto dispatch = [&](const wgpu::ComputePipeline& pipe, const wgpu::BindGroup& bg, uint32_t abs_uoff,
                      uint32_t gx, uint32_t gy, uint32_t gz) {
    cmds.push_back(DispatchCmd{pipe, bg, abs_uoff, gx, gy, gz});
  };

  // 1. Stem prep & Stem conv
  dispatch(p_stem_prep_, bg_prep, push_u(base_u), div_up(W, 8), div_up(H, 8), 1);
  {
    auto u = base_u;
    u.w_off = off_.stem_w; u.b_off = off_.stem_b; u.act_off = off_.stem_act; u.g_off = off_.phase_table;
    dispatch(p_stem_conv_, bg_stem_conv_, push_u(u), div_up(W, 16), div_up(H, 4), 4);
  }

  // 2. StemCodecDemod1x
  {
    auto u = base_u; u.adaln_off = adaln_vec4_base;
    dispatch(p_demod_adaln_, bg_demod_adaln_, push_u(u), div_up(W, 8), div_up(H, 8), 1);
  }
  dispatch(p_haar_fwd_, bg_haar_fwd_, push_u(base_u), div_up(zw, 8), div_up(zh, 8), 1);
  {
    auto u = base_u; u.w = zw; u.h = zh; u.c_in = 64; u.c_out = 32; u.flag0 = 1;
    u.w_off = off_.haar_g0_w; u.b_off = off_.haar_g0_b;
    dispatch(p_conv1x1_, bg_haar_g0_, push_u(u), div_up(zw, 8), div_up(zh, 4), 8);
  }
  {
    auto u = base_u; u.w = zw; u.h = zh; u.c_in = 32; u.c_out = 64; u.flag0 = 2;
    u.w_off = off_.haar_g2_w; u.b_off = off_.haar_g2_b;
    dispatch(p_conv1x1_, bg_haar_g2_, push_u(u), div_up(zw, 8), div_up(zh, 4), 16);
  }
  if (ce.demod_w > 0.0f) {
    {
      auto u = base_u; u.zw = wb; u.zh = hb;
      dispatch(p_wht_fwd_, bg_wht_fwd_, push_u(u), div_up(wb, 4), div_up(hb, 4), 4);
    }
    {
      auto u = base_u; u.w = wb; u.h = hb; u.c_in = 16; u.c_out = 8; u.flag0 = 1;
      u.w_off = off_.wht_g0_w; u.b_off = off_.wht_g0_b;
      dispatch(p_conv1x1_, bg_wht_g0_, push_u(u), div_up(wb, 8), div_up(hb, 4), 2);
    }
    {
      auto u = base_u; u.w = wb; u.h = hb; u.c_in = 8; u.c_out = 16; u.flag0 = 3;
      u.w_off = off_.wht_g2_w; u.b_off = off_.wht_g2_b;
      dispatch(p_conv1x1_, bg_wht_g2_, push_u(u), div_up(wb, 8), div_up(hb, 4), 4);
    }
  }
  {
    auto u = base_u; u.qw = wb; u.w_off = off_.wht_mode_gain; u.adaln_off = adaln_vec4_base;
    dispatch(p_demod_combine_, bg_demod_combine_, push_u(u), div_up(W, 8), div_up(H, 8), 1);
  }

  // 3. Half down
  {
    auto u = base_u; u.c_in = 16; u.c_out = c2_ / 4u;
    u.w_off = off_.half_down_w; u.b_off = off_.half_down_b;
    dispatch(p_unshuffle_down_, bg_half_down_, push_u(u), div_up(zw, 8), div_up(zh, 4), c2_ / 16u);
  }

  auto run_cm = [&](const Offsets::CondMixOff& cm, uint32_t adaln_off, uint32_t sw, uint32_t sh,
                    uint32_t C, uint32_t Hc, uint32_t K, const wgpu::BindGroup& bg_inp, const wgpu::BindGroup& bg_out) {
    const uint32_t C4 = C / 4u;
    const uint32_t H4 = Hc / 4u;
    {
      auto u = base_u; u.w = sw; u.h = sh; u.c_in = C4; u.c_out = H4; u.k_size = K;
      u.w_off = cm.inp_w; u.b_off = cm.inp_b; u.adaln_off = adaln_off;
      dispatch(p_cm_inp_, bg_inp, push_u(u), div_up(sw, 4), div_up(sh, 2), Hc / 16u);
    }
    {
      auto u = base_u; u.w = sw; u.h = sh; u.c_in = H4; u.c_out = H4; u.k_size = K;
      u.w_off = cm.dw_w; u.b_off = cm.dw_b;
      dispatch(p_cm_dw_, bg_cm_dw_, push_u(u), div_up(sw, 8), div_up(sh, 8), Hc / 16u);
    }
    {
      auto u = base_u; u.w = sw; u.h = sh; u.c_in = H4; u.c_out = C4;
      u.w_off = cm.out_w; u.adaln_off = adaln_off;
      dispatch(p_cm_out_, bg_out, push_u(u), div_up(sw, 2), div_up(sh, 2), C / 64u);
    }
  };

  const uint32_t adaln_z_stride = 3u * c2_ / 4u;
  const uint32_t adaln_q_stride = 3u * c4_ / 4u;
  const uint32_t adaln_post_base = adaln_vec4_base + 48u + n_half_pre_ * adaln_z_stride;
  const uint32_t adaln_q_base = adaln_post_base + n_half_post_ * adaln_z_stride;
  const uint32_t h2 = c2_ * expand_;
  const uint32_t h4 = c4_ * expand_;

  // 4. half_path.pre
  bool z_in_z1 = false;
  for (uint32_t i = 0; i < n_half_pre_; ++i) {
    run_cm(off_.half_pre[i], adaln_vec4_base + 48u + i * adaln_z_stride, zw, zh, c2_, h2, 3,
           z_in_z1 ? bg_cm_inp_z1_ : bg_cm_inp_z0_,
           z_in_z1 ? bg_cm_out_z1_to_z0_ : bg_cm_out_z0_to_z1_);
    z_in_z1 = !z_in_z1;
  }

  // 5. Quarter branch
  if (run_quarter) {
    {
      auto u = base_u; u.w = zw; u.h = zh; u.zw = qw; u.zh = qh; u.c_in = c2_ / 4u; u.c_out = c4_ / 4u;
      u.w_off = off_.q_down_w; u.b_off = off_.q_down_b;
      dispatch(p_unshuffle_down_, z_in_z1 ? bg_q_down_z1_ : bg_q_down_z0_, push_u(u),
               div_up(qw, 8), div_up(qh, 4), c4_ / 16u);
    }
    bool q_in_q0 = true;
    int look_idx = 0;
    const uint32_t qk4 = c4_ / 8u;
    const uint32_t n_heads = c4_ / 32u;
    for (uint32_t i = 0; i < n_q_blocks_; ++i) {
      run_cm(off_.q_blocks[i], adaln_q_base + i * adaln_q_stride, qw, qh, c4_, h4, 5,
             q_in_q0 ? bg_cm_inp_q0_ : bg_cm_inp_q1_,
             q_in_q0 ? bg_cm_out_q0_to_q1_ : bg_cm_out_q1_to_q0_);
      q_in_q0 = !q_in_q0;
      if ((i + 1u) % 3u == 0u && look_idx < 4) {
        const uint32_t shift = (look_idx % 2 == 0) ? 0u : 4u;
        {
          auto u = base_u; u.c_in = c4_ / 4u; u.c_out = qk4; u.w_off = off_.looks[look_idx].qk_w;
          dispatch(p_look_qk_, q_in_q0 ? bg_look_qk_q0_ : bg_look_qk_q1_, push_u(u),
                   div_up(qw, 4), div_up(qh, 2), qk4 / 4u);
        }
        {
          auto u = base_u; u.c_in = c4_ / 4u; u.c_out = qk4;
          u.w_off = off_.looks[look_idx].rel; u.g_off = off_.looks[look_idx].gain; u.flag0 = shift;
          dispatch(p_look_attn_, q_in_q0 ? bg_look_attn_q0_to_q1_ : bg_look_attn_q1_to_q0_, push_u(u),
                   div_up(qw + shift, 8), div_up(qh + shift, 8), n_heads);
        }
        q_in_q0 = !q_in_q0;
        ++look_idx;
      }
    }
    {
      auto u = base_u; u.c_in = c4_ / 4u; u.c_out = c2_ / 4u;
      u.w_off = off_.q_up_w; u.b_off = off_.q_up_b;
      const auto& bg_up = z_in_z1
          ? (q_in_q0 ? bg_q_up_q0_z1_to_z0_ : bg_q_up_q1_z1_to_z0_)
          : (q_in_q0 ? bg_q_up_q0_z0_to_z1_ : bg_q_up_q1_z0_to_z1_);
      dispatch(p_q_up_add_, bg_up, push_u(u), div_up(qw, 4), div_up(qh, 2), c2_ / 16u);
    }
    z_in_z1 = !z_in_z1;
  }

  // 6. half_path.post
  for (uint32_t i = 0; i < n_half_post_; ++i) {
    run_cm(off_.half_post[i], adaln_post_base + i * adaln_z_stride, zw, zh, c2_, h2, 3,
           z_in_z1 ? bg_cm_inp_z1_ : bg_cm_inp_z0_,
           z_in_z1 ? bg_cm_out_z1_to_z0_ : bg_cm_out_z0_to_z1_);
    z_in_z1 = !z_in_z1;
  }

  // 7. Half-Up PixelShuffle(2) FiLM
  {
    auto u = base_u; u.c_in = c2_ / 4u; u.w_off = off_.half_up_w; u.b_off = off_.half_up_b;
    dispatch(p_film_apply_, z_in_z1 ? bg_film_z1_ : bg_film_z0_, push_u(u), div_up(zw, 8), div_up(zh, 2), 4);
  }

  // 8. 4x DetailStage(64)
  for (int i = 0; i < 4; ++i) {
    auto u = base_u;
    u.w_off = off_.detail[i].shape_w; u.b_off = off_.detail[i].shape_b;
    u.g_off = off_.detail[i].energy_w; u.act_off = off_.detail[i].vector_w;
    const bool even = (i % 2 == 0);
    dispatch(p_detail_s_, even ? bg_detail_s_0_ : bg_detail_s_1_, push_u(u), div_up(W, 8), div_up(H, 4), 4);
    dispatch(p_detail_v_, even ? bg_detail_v_0_ : bg_detail_v_1_, push_u(u), div_up(W, 8), div_up(H, 8), 1);
  }

  // 9. Convex 5x5 Settle
  {
    auto u = base_u; u.w_off = off_.settle_w; u.b_off = off_.settle_b;
    dispatch(p_settle_, bg_settle, push_u(u), div_up(W, 8), div_up(H, 8), 1);
  }

  // 10. 16-phase Head -> 4W x 4H RGBA8 texture
  {
    auto u = base_u; u.w_off = off_.head_w; u.b_off = off_.head_b; u.g_off = off_.gain;
    dispatch(p_head_out_, bg_head, push_u(u), div_up(W, 4), div_up(H, 4), 4);
  }

  queue_.WriteBuffer(uniform_buf_, uniform_byte_base, ustage.data(), size_t(u_idx) * kUniformSlotStride);

  if (single_enc) {
    auto pass = single_enc->BeginComputePass();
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

  // Paced micro-chunk execution: 4 dispatches per submit (~3-6 ms/chunk on Adreno 650) with
  // OnSubmittedWorkDone + cancellation + yield so the main 60 FPS graphics queue interleaves smoothly.
#if defined(__ANDROID__)
  constexpr size_t kChunk = 2u;  // ~2-4 ms/chunk on Adreno 650 so 60 FPS graphics frames interleave smoothly
#else
  constexpr size_t kChunk = 4u;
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
      // Adaptive duty-cycle yield: tiny <1 ms chunks barely pause; heavy chunks yield >= chunk_us (capped 8 ms)
      // so background AI stays <= 45% GPU duty cycle and never starves the 60 FPS graphics queue.
      const uint32_t sleep_us = (chunk_us < 1000)
          ? (pace_yield_us / 4u)
          : std::max<uint32_t>(pace_yield_us, uint32_t(std::min<int64_t>(chunk_us, 8000)));
      if (sleep_us > 0u) std::this_thread::sleep_for(std::chrono::microseconds(sleep_us));
    }
  }
  return true;
}

bool Upscaler::encode_dual_ia8(const wgpu::CommandEncoder& enc, const wgpu::TextureView& src_rg,
                               const wgpu::TextureView& src_ba, const wgpu::TextureView& dst_rg_4x,
                               const wgpu::TextureView& dst_ba_4x, const CondFeatures& cond,
                               const UpscaleParams& p) {
  if (!ready_ || !enc || !src_rg || !src_ba || !dst_rg_4x || !dst_ba_4x || p.width == 0u || p.height == 0u)
    return false;
  const uint32_t W = p.width, H = p.height;

  wgpu::TextureDescriptor td1{};
  td1.label = "wk2-dual-joint-1x";
  td1.size = {W, H, 1};
  td1.format = wgpu::TextureFormat::RGBA8Unorm;
  td1.usage = wgpu::TextureUsage::StorageBinding | wgpu::TextureUsage::TextureBinding;
  auto joint_1x = device_.CreateTexture(&td1);
  auto j1_view = joint_1x.CreateView();

  wgpu::TextureDescriptor td4{};
  td4.label = "wk2-dual-joint-4x";
  td4.size = {W * 4u, H * 4u, 1};
  td4.format = wgpu::TextureFormat::RGBA8Unorm;
  td4.usage = wgpu::TextureUsage::StorageBinding | wgpu::TextureUsage::TextureBinding;
  auto joint_4x = device_.CreateTexture(&td4);
  auto j4_view = joint_4x.CreateView();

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
  if (!encode(enc, j1_view, j4_view, cond, p)) return false;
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


bool Upscaler::upscale_single_tile(const wgpu::Instance& instance, const uint8_t* src_rgba, const CondFeatures& cond,
                                   const UpscaleParams& params, std::vector<uint8_t>& out_rgba_4x, std::string* err,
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
  auto rb = make_buf(device_, rb_sz, wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::MapRead, "wk2-readback");

  if (!encode_impl(nullptr, &instance, &dst_tex, &rb, bpr, src_tex.CreateView(), dst_tex.CreateView(),
                   cond, params, pace_yield_us, should_cancel)) {
    if (err && !(should_cancel && should_cancel())) *err = "Worker V2 encode failed";
    return false;
  }

  wgpu::MapAsyncStatus st = wgpu::MapAsyncStatus::Error;
  instance.WaitAny(rb.MapAsync(wgpu::MapMode::Read, 0, rb_sz, wgpu::CallbackMode::WaitAnyOnly,
                               [&](wgpu::MapAsyncStatus s, wgpu::StringView) { st = s; }),
                   UINT64_MAX);
  if (st != wgpu::MapAsyncStatus::Success) {
    if (err) *err = "Worker V2 readback map failed";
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
    if (err) *err = "Worker V2 upscaler not ready or empty input";
    return false;
  }
  const uint32_t W = params.width, H = params.height;
  UpscaleParams eff_params = params;
  if (eff_params.alpha_kind_override < 0 && is_specular_alpha_mask_impl(src_rgba, W, H)) {
    eff_params.alpha_kind_override = 0;
  }
  const CondFeatures full_cond = extract_cond_features(src_rgba, W, H, eff_params.alpha_kind_override);
  const uint32_t kTileCore = 256u;
  constexpr uint32_t kTilePad = 16u;  // multiple of 8: preserves 4x4/8x8 CMPR block phase!
  if (W <= kTileCore && H <= kTileCore) {
    return upscale_single_tile(instance, src_rgba, full_cond, eff_params, out_rgba_4x, err, pace_yield_us, should_cancel);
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
      if (!upscale_single_tile(instance, tile_in.data(), full_cond, tp, tile_out, err, pace_yield_us, should_cancel)) return false;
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

}  // namespace aurora::gfx::worker_v2_rt
