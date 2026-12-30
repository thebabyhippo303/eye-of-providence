// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// gscore WebGPU renderer. Step 2 (interim): the soft path renders into the render-side mirror and the display rectangle becomes
// the picture (ring of three textures, as gecore/GBA). The HW path (targets, uber shader, RMW, reinterpret) lands behind GsPath::Hw.
#include "../../../include/nimbus/renderer_diagnostics.hpp"
#include "gscore/gs_renderer.hpp"
#include "gs_dev_env.hpp"   // 2.2 NOPROF: dev / capture / profiling switches, NULL in a final release renderer
#include <cstdlib>
#include "gs_hw.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>

namespace nimbus::gscore {

uint64_t gs_image_digest(const uint8_t* rgba, size_t bytes) { return gs_fnv64(rgba, bytes); }

struct GsRenderer::Impl {
  wgpu::Device dev; wgpu::Queue queue;
  GsRenderOptions opt;
  GsRenderStats st;
  std::unique_ptr<GsHw> hw;
  wgpu::Texture pics[3]; wgpu::TextureView pic_views[3]; unsigned pic_w[3] = {0, 0, 0}, pic_h[3] = {0, 0, 0}; unsigned slot = 0;
  wgpu::Texture picture; wgpu::TextureView picture_view; wgpu::Sampler sampler;
  std::vector<uint8_t> rgba, staging;

  Impl(wgpu::Device d, wgpu::Queue q) : dev(std::move(d)), queue(std::move(q)) {
    wgpu::SamplerDescriptor sd{}; sd.magFilter = wgpu::FilterMode::Nearest; sd.minFilter = wgpu::FilterMode::Linear;
    sd.addressModeU = sd.addressModeV = wgpu::AddressMode::ClampToEdge; sampler = dev.CreateSampler(&sd);
  }

  void upload_picture(unsigned w, unsigned h) {
    slot = (slot + 1) % 3;
    if (!pics[slot] || pic_w[slot] != w || pic_h[slot] != h) {
      // NOTE (1.7 rule): GPU objects > 1 MB are created with their target; a 640x448 RGBA8 picture is 1.1 MB and is created once per size.
      wgpu::TextureDescriptor td{}; td.size = {w, h, 1}; td.format = wgpu::TextureFormat::RGBA8Unorm;
      td.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst | wgpu::TextureUsage::CopySrc | wgpu::TextureUsage::RenderAttachment;
      td.label = "gscore picture";
      pics[slot] = dev.CreateTexture(&td); pic_views[slot] = pics[slot].CreateView(); pic_w[slot] = w; pic_h[slot] = h;
    }
    // Upload with 256-byte rows and the staging size padded to 4 KiB (1.7 Mesa ANV lesson: odd-sized uploads spin).
    const uint32_t row = (w * 4 + 255) & ~255u; const size_t bytes = size_t(row) * h, padded = (bytes + 4095) & ~size_t(4095);
    staging.assign(padded, 0);
    for (unsigned y = 0; y < h; y++) std::memcpy(staging.data() + size_t(y) * row, rgba.data() + size_t(y) * w * 4, size_t(w) * 4);
    wgpu::TexelCopyTextureInfo dst{}; dst.texture = pics[slot];
    wgpu::TexelCopyBufferLayout lay{}; lay.bytesPerRow = row; lay.rowsPerImage = h;
    wgpu::Extent3D e{w, h, 1};
    queue.WriteTexture(&dst, staging.data(), bytes, &lay, &e);
    picture = pics[slot]; picture_view = pic_views[slot];
    st.picture_uploads++;
  }

  bool readback(const wgpu::Instance& inst, const wgpu::Texture& tex, unsigned w, unsigned h, std::vector<uint8_t>* out) {
    if (!tex || !w || !h) return false;
    // 2.1 (kGs21SubmitThread): the commands that drew the picture are submitted before this copy is (no-op without the flag).
    // GSCORE_SUBMIT_UNSAFE=1 (dev, the stress proof's failing side only): no drain.
    { static const bool unsafe = [] { const char* e = NIMBUS_DEVENV("GSCORE_SUBMIT_UNSAFE"); return e && e[0] == '1'; }(); if (hw && !unsafe) hw->drain(); }
    const uint32_t row = (w * 4 + 255) & ~255u;
    wgpu::BufferDescriptor bd{}; bd.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::MapRead; bd.size = uint64_t(row) * h;
    auto buf = dev.CreateBuffer(&bd); auto enc = dev.CreateCommandEncoder();
    wgpu::TexelCopyTextureInfo from{}; from.texture = tex;
    wgpu::TexelCopyBufferInfo to{}; to.layout.bytesPerRow = row; to.layout.rowsPerImage = h; to.buffer = buf;
    wgpu::Extent3D e{w, h, 1}; enc.CopyTextureToBuffer(&from, &to, &e); auto cb = enc.Finish(); queue.Submit(1, &cb);
    // A timed-out wait can leave the callback pending until device shutdown.
    const auto ok = std::make_shared<bool>(false);
    auto fut = buf.MapAsync(wgpu::MapMode::Read, 0, uint64_t(row) * h, wgpu::CallbackMode::WaitAnyOnly,
                            [ok](wgpu::MapAsyncStatus s, wgpu::StringView) { *ok = s == wgpu::MapAsyncStatus::Success; });
    if (inst.WaitAny(fut, 10000000000ull) != wgpu::WaitStatus::Success || !*ok) return false;
    const auto* p = static_cast<const uint8_t*>(buf.GetConstMappedRange()); out->resize(size_t(w) * h * 4);
    for (unsigned r = 0; r < h; r++) std::memcpy(out->data() + size_t(r) * w * 4, p + size_t(r) * row, size_t(w) * 4);
    buf.Unmap(); return true;
  }
};

GsRenderer::GsRenderer(wgpu::Device d, wgpu::Queue q, uint32_t gs21, StencilRule rule)
    : impl_(std::make_unique<Impl>(std::move(d), std::move(q))) {
  GsRenderOptions options;
  options.gs21 = gs21;
  options.stencil_rule = rule;
  set_options(options);
}
GsRenderer::~GsRenderer() = default;
void GsRenderer::set_options(const GsRenderOptions& o) {
  auto& I = *impl_;
  GsRenderOptions n = o; n.path = GsPath::Hw;   // the direct-to-GPU core has one path: no CPU rasteriser, no memory mirror
  static const bool env_exact = NIMBUS_DEVENV("GSCORE_EXACT") != nullptr;
  if (env_exact) n.exact = true;
  if (n.stencil_rule == StencilRule::Unset) {   // no rule named by the caller: GSCORE_STENCIL_RULE=keep|live|live-buffer if set, else Keep
    // (a registered game's front end always passes its own choice, gs_precompile.hpp kGameChoices; any other stream, a host without a game
    // ID or a replay tool, keeps stencil: the conservative rule BUILD.md promises. Before, an Unset rule ended the process at the first frame)
    static const StencilRule env_rule = [] { const char* e = NIMBUS_DEVENV("GSCORE_STENCIL_RULE"); const std::string v = e ? e : "";
      if (v == "live") return StencilRule::Live;
      if (v == "live-buffer") return StencilRule::LiveBuffer;
      if (!v.empty() && v != "keep") std::fprintf(stderr, "[gscore] GSCORE_STENCIL_RULE=%s is not keep, live or live-buffer: using keep\n", v.c_str());
      return StencilRule::Keep; }();
    n.stencil_rule = env_rule;
  }
  if (I.hw && n.scale == I.opt.scale && n.tier == I.opt.tier && n.resolver == I.opt.resolver && n.resolver_user == I.opt.resolver_user && n.exact == I.opt.exact && n.stencil_rule == I.opt.stencil_rule && n.gs21 == I.opt.gs21 && n.depth_blur == I.opt.depth_blur && n.perf_options == I.opt.perf_options && n.ai.mode == I.opt.ai.mode && n.ai.enqueue == I.opt.ai.enqueue && n.ai.poll == I.opt.ai.poll && n.ai.user == I.opt.ai.user) return;
  I.opt = n;
  if (!I.hw) { I.hw = std::make_unique<GsHw>(I.dev, I.queue, n.gs21); if (nimbus::diagnostics::verbose) std::fprintf(stderr, "[gscore] direct-to-GPU core (WebGPU) active\n"); }   // 2.1: n.gs21 picks the shader texts
  I.hw->configure(n.scale, n.exact, n.tier, n.resolver, n.resolver_user, n.stencil_rule);
  I.hw->set_gs21(n.gs21);   // 2.1
  I.hw->set_depth_blur(n.depth_blur); I.hw->set_perf_options(n.perf_options);
  I.hw->set_ai(n.ai);
}
const GsRenderOptions& GsRenderer::options() const { return impl_->opt; }
bool GsRenderer::pack_preload_begin(uint64_t expected_bytes, std::string* message) { if (!impl_->hw) { if (message) *message = "no GPU core yet"; return false; } return impl_->hw->pack_preload_begin(expected_bytes, message); }
bool GsRenderer::pack_preload_texture(const char* name, unsigned tier, const GsPackImage& image, std::string* message) { return impl_->hw && impl_->hw->pack_preload_texture(name, tier, image, message); }
bool GsRenderer::pack_preload_finish(std::string* message) { return impl_->hw && impl_->hw->pack_preload_finish(message); }
bool GsRenderer::pack_preloaded() const { return impl_->hw && impl_->hw->pack_preloaded(); }
size_t GsRenderer::pack_preload_count() const { return impl_->hw ? impl_->hw->pack_preload_count() : 0; }
bool GsRenderer::check_uploads(const NimbusGsFrameHeader* f, size_t bytes, std::string* why) const {
  const auto& I = *impl_;
  // Validate the entire record span before the upload walk reads the first ID.
  if (!gs_validate(f, bytes, why)) return false;
  if (!I.hw || (f->flags & NGS_FRAME_REPEAT)) return true;
  return I.hw->check_uploads(f, bytes, why);
}
bool GsRenderer::render(const NimbusGsFrameHeader* f, size_t bytes) {
  auto& I = *impl_;
#ifndef NIMBUS_FINAL_RELEASE   // 2.2 NOPROF: the per-frame CPU timer (read only by the stats lines): dev / test renderers only
  const auto t0 = std::chrono::steady_clock::now();
#endif
  I.st.frames++;
  if (f && (f->flags & NGS_FRAME_REPEAT) && gs_validate(f, bytes)) { I.st.repeats++; I.st.core = I.hw->core_stats(); I.st.core.repeats = I.st.repeats; return true; }   // REPEAT: keep the picture, no work
  if (!I.hw->render(f, bytes)) { I.st.invalid_frames++; I.st.core = I.hw->core_stats(); I.hw->submit(); return false; }
  if (f->flags & NGS_FRAME_HIDDEN) { I.hw->submit(); I.st.core = I.hw->core_stats(); return true; }   // the part of a field before a guest readback: nothing is shown
  wgpu::Texture pic; unsigned w = 0, h = 0;
  const bool blank = (f->flags & NGS_FRAME_BLANK) != 0;
  if (blank) I.st.blanks++;
  if (I.hw->present(blank, &pic, &w, &h)) { I.picture = pic; I.picture_view = pic.CreateView(); I.st.presented++; I.st.picture_uploads++; }
  else I.st.no_display++;
  { static const bool luma = NIMBUS_DEVENV("GSCORE_DBG_LUMA") != nullptr;   // 2.1 dev: mean grey of the four screen quarters of every picture (flicker hunts)
    if (luma && I.picture) { std::vector<uint8_t> px; const unsigned pw = I.picture.GetWidth(), ph = I.picture.GetHeight();
      if (I.readback(I.dev.GetAdapter().GetInstance(), I.picture, pw, ph, &px)) { double q[4] = {0, 0, 0, 0}; unsigned n[4] = {0, 0, 0, 0};
        for (unsigned y = 0; y < ph; y += 16) for (unsigned x = 0; x < pw; x += 16) { const uint8_t* c = &px[(size_t(y) * pw + x) * 4]; const int k = (y >= ph / 2) * 2 + (x >= pw / 2); q[k] += (c[0] + c[1] + c[2]) / 3.0; n[k]++; }
        std::fprintf(stderr, "[luma] frame %llu %.1f %.1f %.1f %.1f\n", (unsigned long long)I.st.frames, q[0] / std::max(1u, n[0]), q[1] / std::max(1u, n[1]), q[2] / std::max(1u, n[2]), q[3] / std::max(1u, n[3])); } } }
  { static const char* pngdir = NIMBUS_DEVENV("GSCORE_DBG_PNG"); static const unsigned long pngat = NIMBUS_DEVENV("GSCORE_DBG_PNG_AT") ? std::strtoul(NIMBUS_DEVENV("GSCORE_DBG_PNG_AT"), nullptr, 0) : 100;   // dev: PNGs of 8 consecutive pictures from frame N
    if (pngdir && I.picture && I.st.frames >= pngat && I.st.frames < pngat + 8) {
      std::vector<uint8_t> px; const unsigned pw = I.picture.GetWidth(), ph = I.picture.GetHeight();
      if (I.readback(I.dev.GetAdapter().GetInstance(), I.picture, pw, ph, &px)) {
        const unsigned dw = pw / 2, dh = ph / 2; std::vector<uint8_t> raw; raw.reserve(size_t(dw) * dh * 3 + dh);   // half size, RGB, stored deflate (no zlib dependency)
        for (unsigned y = 0; y < dh; y++) { raw.push_back(0); for (unsigned x = 0; x < dw; x++) { const uint8_t* q = &px[(size_t(y) * 2 * pw + x * 2) * 4]; raw.push_back(q[0]); raw.push_back(q[1]); raw.push_back(q[2]); } }
        auto crc = [](const uint8_t* d, size_t n, uint32_t c = 0xFFFFFFFFu) { for (size_t i = 0; i < n; i++) { c ^= d[i]; for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u))); } return c; };
        std::vector<uint8_t> z; z.push_back(0x78); z.push_back(0x01); uint32_t a1 = 1, b1 = 0; for (uint8_t v : raw) { a1 = (a1 + v) % 65521u; b1 = (b1 + a1) % 65521u; }
        for (size_t o = 0; o < raw.size(); ) { const size_t n = std::min<size_t>(65535, raw.size() - o); z.push_back(o + n >= raw.size() ? 1 : 0); z.push_back(uint8_t(n)); z.push_back(uint8_t(n >> 8)); z.push_back(uint8_t(~n)); z.push_back(uint8_t((~n) >> 8)); z.insert(z.end(), raw.begin() + o, raw.begin() + o + n); o += n; }
        const uint32_t ad = (b1 << 16) | a1; for (int k = 3; k >= 0; k--) z.push_back(uint8_t(ad >> (8 * k)));
        std::vector<uint8_t> out = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
        auto chunk = [&](const char* t, const std::vector<uint8_t>& d) { for (int k = 3; k >= 0; k--) out.push_back(uint8_t(d.size() >> (8 * k))); std::vector<uint8_t> td(t, t + 4); td.insert(td.end(), d.begin(), d.end()); out.insert(out.end(), td.begin(), td.end()); const uint32_t c = ~crc(td.data(), td.size()); for (int k = 3; k >= 0; k--) out.push_back(uint8_t(c >> (8 * k))); };
        std::vector<uint8_t> ih; for (uint32_t v : {dw, dh}) for (int k = 3; k >= 0; k--) ih.push_back(uint8_t(v >> (8 * k))); ih.push_back(8); ih.push_back(2); ih.push_back(0); ih.push_back(0); ih.push_back(0);
        chunk("IHDR", ih); chunk("IDAT", z); chunk("IEND", {});
        char fn[512]; std::snprintf(fn, sizeof fn, "%s/pic%05llu.png", pngdir, (unsigned long long)I.st.frames); if (FILE* f = std::fopen(fn, "wb")) { std::fwrite(out.data(), 1, out.size(), f); std::fclose(f); } } } }
  { static const bool dbgpic = NIMBUS_DEVENV("GSCORE_DBG_PICTURE") != nullptr;   // dev: read the presented picture back every 100 frames and describe it
    if (dbgpic && I.picture && (I.st.frames % 100) == 1) { std::vector<uint8_t> px; unsigned pw = I.picture.GetWidth(), ph = I.picture.GetHeight();
      if (I.readback(I.dev.GetAdapter().GetInstance(), I.picture, pw, ph, &px)) { uint64_t nz = 0, sr = 0, sg = 0, sb = 0; for (size_t i = 0; i + 3 < px.size(); i += 4) { if (px[i] | px[i + 1] | px[i + 2]) nz++; sr += px[i]; sg += px[i + 1]; sb += px[i + 2]; }
        const size_t n = px.size() / 4; std::fprintf(stderr, "[gscore] picture f%llu %ux%u non-black %.1f%% mean rgb %.1f %.1f %.1f\n", (unsigned long long)I.st.frames, pw, ph, 100.0 * double(nz) / double(n), double(sr) / double(n), double(sg) / double(n), double(sb) / double(n)); } } }
  I.st.core = I.hw->core_stats();
#ifndef NIMBUS_FINAL_RELEASE
  I.st.cpu_ms_last = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
#endif
  return true;
}
const wgpu::Texture& GsRenderer::picture() const { return impl_->picture; }
const wgpu::TextureView& GsRenderer::picture_view() const { return impl_->picture_view; }
const wgpu::Sampler& GsRenderer::picture_sampler() const { return impl_->sampler; }
unsigned GsRenderer::picture_width() const { return impl_->picture ? impl_->picture.GetWidth() : 0; }
unsigned GsRenderer::picture_height() const { return impl_->picture ? impl_->picture.GetHeight() : 0; }
const GsRenderStats& GsRenderer::stats() const { return impl_->st; }
void GsRenderer::reset() { impl_->picture = nullptr; impl_->picture_view = nullptr; if (impl_->hw) impl_->hw->reset(); }
void GsRenderer::clear_ai_cache() { if (impl_->hw) impl_->hw->clear_ai_cache(); }
BootCaps GsRenderer::boot_caps() const { return impl_->hw->boot_caps(); }   // AOT precompile (the core exists from the constructor on)
unsigned GsRenderer::boot_draw_pipelines() const { return impl_->hw->boot_draw_pipelines(); }
double GsRenderer::boot_ms() const { return impl_->hw->boot_ms(); }
const GsHwStats* GsRenderer::hw_stats() const { return impl_->hw ? &impl_->hw->stats() : nullptr; }
void GsRenderer::set_submit_exec(const GsSubmitExec& exec) { if (impl_->hw) impl_->hw->set_submit_exec(exec); }   // 2.1 (kGs21SubmitThread)
bool GsRenderer::take_readback(std::vector<uint8_t>* out, uint64_t* seq, uint64_t* key) { return impl_->hw && impl_->hw->take_readback(out, seq, key); }
bool GsRenderer::read_picture(const wgpu::Instance& inst, std::vector<uint8_t>* rgba, unsigned* w, unsigned* h) {
  if (!impl_->picture) return false; *w = impl_->picture.GetWidth(); *h = impl_->picture.GetHeight();
  return impl_->readback(inst, impl_->picture, *w, *h, rgba);
}

}  // namespace nimbus::gscore
