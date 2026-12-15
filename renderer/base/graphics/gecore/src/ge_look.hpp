// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// Post-processing for the enhanced racing profile.
// INCLUDE FRAGMENT: included once, by ge_renderer.cpp, inside namespace nimbus::gecore after Target and Cmd (it uses them). Not a public header.
//
// What it does (only while GeRenderOptions::look.on != 0; otherwise every entry point returns at once and nothing changes):
//  - plan(): finds the frame's closing run of plain through-mode draws into ONE target that had 3D draws this frame (the game's glow composite
//    and the HUD). Menus, title and movies have no 3D draws: no plan, today's path.
//  - the encoder stops before that run (skip()); run() then draws a small bloom chain from the target (the scene without HUD) and ONE pass into the
//    target's look picture (same size and pixel grid as the target): a full-screen post draw, then the run's own draws with their own pipelines,
//    uniforms and scissors (a new sub-pass only where the run switches depth-attachment use, as the target path does). The HUD pixels are therefore
//    drawn by the same draws on the same grid as before. The run is not drawn into the target any more (counted if anything reads it later).
//  - present(): the next display shows that picture (cropped to 480x272 at the present) instead of blitting the target.
//  - adjust(): per draw, the TBIAS auto bias VALUE is floored (F_LOD_BIAS stays as the game set it) and anisotropy is requested in the sampler
//    key (bits 20, 24-28). No pipeline key changes. sampler_desc() applies the anisotropy.
// Pipelines: 5 fixed ones (look-pre, look-down, look-up, look-post, look-post-z), created by prepare() before the gate through nimbus::pipes::timed.
struct GeLook {
  wgpu::Device dev; wgpu::Queue queue; bool ready = false;
  wgpu::ShaderModule mod; wgpu::BindGroupLayout bgl; wgpu::PipelineLayout pl;
  wgpu::RenderPipeline pre, down, up, post, post_z; wgpu::Sampler lin; wgpu::Buffer ubuf;
  struct Tex { wgpu::Texture t; wgpu::TextureView v; unsigned w = 0, h = 0; };
  Tex d[4], u[3]; wgpu::Texture z; wgpu::TextureView zv; unsigned zw = 0, zh = 0;
  uint64_t frames = 0, tail_draws = 0, hud_reads = 0, subpasses = 0, feedback_dropped = 0;   // LOOK3: feedback_dropped
  Target* t = nullptr; size_t tail0 = 0; float inset[4] = {0, 0, 0, 0};   // this frame's plan

  void prepare(const wgpu::Device& device, const wgpu::Queue& q) {
    if (ready) return;
    dev = device; queue = q;
    wgpu::ShaderSourceWGSL src; src.code = kGeLookWgsl;
    const wgpu::ShaderModuleDescriptor md{.nextInChain = &src, .label = "PSP GE look"}; mod = nimbus::pipes::timed_module(nimbus::pipes::kGe, "gecore-look", [&] { return dev.CreateShaderModule(&md); });
    const wgpu::BindGroupLayoutEntry le[4] = {{.binding = 0, .visibility = wgpu::ShaderStage::Fragment, .buffer = {.type = wgpu::BufferBindingType::Uniform, .minBindingSize = 96}},
      {.binding = 1, .visibility = wgpu::ShaderStage::Fragment, .texture = {.sampleType = wgpu::TextureSampleType::Float, .viewDimension = wgpu::TextureViewDimension::e2D}},
      {.binding = 2, .visibility = wgpu::ShaderStage::Fragment, .texture = {.sampleType = wgpu::TextureSampleType::Float, .viewDimension = wgpu::TextureViewDimension::e2D}},
      {.binding = 3, .visibility = wgpu::ShaderStage::Fragment, .sampler = {.type = wgpu::SamplerBindingType::Filtering}}};
    const wgpu::BindGroupLayoutDescriptor ld{.label = "PSP GE look", .entryCount = 4, .entries = le}; bgl = dev.CreateBindGroupLayout(&ld);
    const wgpu::PipelineLayoutDescriptor pd{.label = "PSP GE look", .bindGroupLayoutCount = 1, .bindGroupLayouts = &bgl}; pl = dev.CreatePipelineLayout(&pd);
    auto mk = [&](const char* fs, wgpu::TextureFormat fmt, bool zs, const char* name) {
      const wgpu::ColorTargetState ct{.format = fmt, .writeMask = wgpu::ColorWriteMask::All};
      const wgpu::FragmentState f{.module = mod, .entryPoint = fs, .targetCount = 1, .targets = &ct};
      const wgpu::DepthStencilState ds{.format = kDepth, .depthWriteEnabled = wgpu::OptionalBool::False, .depthCompare = wgpu::CompareFunction::Always};
      const wgpu::RenderPipelineDescriptor rp{.label = name, .layout = pl, .vertex = {.module = mod, .entryPoint = "vs_full"},
        .primitive = {.topology = wgpu::PrimitiveTopology::TriangleList}, .depthStencil = zs ? &ds : nullptr, .fragment = &f};
      return nimbus::pipes::timed(nimbus::pipes::kGe, name, nullptr, 0, [&] { return dev.CreateRenderPipeline(&rp); }); };
    pre = mk("fs_pre", wgpu::TextureFormat::RGBA16Float, false, "look-pre"); down = mk("fs_down", wgpu::TextureFormat::RGBA16Float, false, "look-down");
    up = mk("fs_up", wgpu::TextureFormat::RGBA16Float, false, "look-up"); post = mk("fs_post", kColor, false, "look-post"); post_z = mk("fs_post", kColor, true, "look-post-z");
    const wgpu::SamplerDescriptor sd{.label = "PSP GE look linear", .addressModeU = wgpu::AddressMode::ClampToEdge, .addressModeV = wgpu::AddressMode::ClampToEdge,
      .magFilter = wgpu::FilterMode::Linear, .minFilter = wgpu::FilterMode::Linear};
    lin = dev.CreateSampler(&sd);
    const wgpu::BufferDescriptor bd{.label = "PSP GE look params", .usage = wgpu::BufferUsage::Uniform | wgpu::BufferUsage::CopyDst, .size = 256}; ubuf = dev.CreateBuffer(&bd);
    ready = true;
  }
  // per draw, at record time (before the uniform block is pushed and the bind group chosen)
  static void adjust(const GeLookParams& L, GeUniforms& u, uint32_t& skey) {
    if (!L.on) return;
    if (u.flags[0] & F_LOD_BIAS) { float b; std::memcpy(&b, &u.extra[0], 4); b = std::max(b, L.bias_floor); std::memcpy(&u.extra[0], &b, 4); }
    if (L.aniso > 1 && (skey & 1) && ((skey >> 8) & 1)) skey |= (1u << 20) | (std::min(L.aniso, 16u) << 24);
  }
  static void sampler_desc(uint32_t key, wgpu::SamplerDescriptor& sd) {
    if ((key >> 20) & 1) { sd.mipmapFilter = wgpu::MipmapFilterMode::Linear; sd.maxAnisotropy = uint16_t((key >> 24) & 31); }   // min/mag linear: allowed
  }
  // before the frame's uniforms are uploaded
  void plan(const GeLookParams& L, const std::vector<Cmd>& cmds) {
    t = nullptr; tail0 = cmds.size(); inset[0] = inset[1] = inset[2] = inset[3] = 0;
    if (!L.on || !ready) return;
    Target* tt = nullptr; size_t i = cmds.size();
    while (i > 0) { const Cmd& c = cmds[i - 1]; if (c.kind != Cmd::Draw || !c.thr || c.snap_src || c.dstgroup || (tt && c.tgt != tt)) break; tt = c.tgt; i--; }
    if (!tt || i == cmds.size() || tt->w < kPspW || tt->h < kPspH || tt->exact) return;
    bool has3d = false; int64_t x0 = INT64_MAX, y0 = INT64_MAX, x1 = -1, y1 = -1;
    const int64_t full = int64_t(kPspW * tt->s) * (kPspH * tt->s);
    for (size_t k = 0; k < i; k++) { const Cmd& c = cmds[k]; if (c.kind != Cmd::Draw || c.tgt != tt || c.thr) continue; has3d = true;
      const int64_t area = int64_t(c.sc[2] - c.sc[0]) * (c.sc[3] - c.sc[1]);   // a 3D view in a small scissor = the rear-view mirror: no speed blur there
      if (area > 0 && area * 3 < full) { x0 = std::min<int64_t>(x0, c.sc[0]); y0 = std::min<int64_t>(y0, c.sc[1]); x1 = std::max<int64_t>(x1, c.sc[2]); y1 = std::max<int64_t>(y1, c.sc[3]); } }
    if (!has3d) return;
    t = tt; tail0 = i; frames++; tail_draws += cmds.size() - i;
    if (x1 > x0) { const float W = float(kPspW * tt->s), H = float(kPspH * tt->s); inset[0] = float(x0) / W; inset[1] = float(y0) / H; inset[2] = float(x1) / W; inset[3] = float(y1) / H; }
  }
  bool skip(size_t i) const { return t && i >= tail0; }
  void tex(Tex& x, unsigned w, unsigned h, const char* label) {
    w = std::max(1u, w); h = std::max(1u, h); if (x.t && x.w == w && x.h == h) return;
    const wgpu::TextureDescriptor td{.label = label, .usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding,
      .dimension = wgpu::TextureDimension::e2D, .size = {w, h, 1}, .format = wgpu::TextureFormat::RGBA16Float};
    x.t = dev.CreateTexture(&td); x.v = x.t.CreateView(); x.w = w; x.h = h;
  }
  // after the target passes of the frame. tw(name) gives the pass's timestamp writes (GPU profiler) or null.
  template <class TW, class SK> void run(const GeLookParams& L, wgpu::CommandEncoder& enc, TW&& tw, const wgpu::Buffer& vbuf, const wgpu::Buffer& ibuf,
                               const wgpu::BindGroup& ub_group, const std::vector<Cmd>& cmds, uint64_t& passes, bool dynamic_blend, SK&& skip_draw) {   // LOOK2: skip_draw(i) = touch HUD hides draw i
    if (!t) return;
    const unsigned s = t->s, TW_ = t->w * s, TH_ = t->h * s;
    if (!t->look_tex || t->look_tex.GetWidth() != TW_ || t->look_tex.GetHeight() != TH_) {
      const wgpu::TextureDescriptor td{.label = "PSP GE look picture", .usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopySrc,
        .dimension = wgpu::TextureDimension::e2D, .size = {TW_, TH_, 1}, .format = kColor};
      t->look_tex = dev.CreateTexture(&td); t->look_view = t->look_tex.CreateView(); }
    if (!z || zw != TW_ || zh != TH_) { const wgpu::TextureDescriptor td{.label = "PSP GE look depth", .usage = wgpu::TextureUsage::RenderAttachment, .dimension = wgpu::TextureDimension::e2D, .size = {TW_, TH_, 1}, .format = kDepth};
      z = dev.CreateTexture(&td); zv = z.CreateView(); zw = TW_; zh = TH_; }
    const bool lite = L.bloom_levels < 4; const unsigned bw = lite ? 120 : 240, bh = lite ? 68 : 136, nl = lite ? 2 : 4;
    const float pu[24] = {float(kPspW) / float(t->w), float(kPspH) / float(t->h), 0.f, 0.f,
                          L.bloom, L.thr, L.knee, L.sharpen, L.sat, L.contrast, L.split, L.aa, L.speed, L.blur_in, L.blur_out, L.dither,
                          inset[0], inset[1], inset[2], inset[3], (lite ? 3.f : 1.5f) / float(TW_), (lite ? 3.f : 1.5f) / float(TH_), L.vp_y, 0.f};
    queue.WriteBuffer(ubuf, 0, pu, sizeof pu);
    auto group = [&](const wgpu::TextureView& a, const wgpu::TextureView& b) {
      const wgpu::BindGroupEntry be[4] = {{.binding = 0, .buffer = ubuf, .size = 96}, {.binding = 1, .textureView = a}, {.binding = 2, .textureView = b}, {.binding = 3, .sampler = lin}};
      const wgpu::BindGroupDescriptor bd{.layout = bgl, .entryCount = 4, .entries = be}; return dev.CreateBindGroup(&bd); };
    auto fsq = [&](const wgpu::TextureView& dst, const wgpu::RenderPipeline& p, const wgpu::BindGroup& g, const char* nm) {
      const wgpu::RenderPassColorAttachment a{.view = dst, .loadOp = wgpu::LoadOp::Clear, .storeOp = wgpu::StoreOp::Store, .clearValue = {0, 0, 0, 1}};
      const wgpu::RenderPassDescriptor rd{.label = nm, .colorAttachmentCount = 1, .colorAttachments = &a, .timestampWrites = tw(nm)};
      auto pe = enc.BeginRenderPass(&rd); pe.SetPipeline(p); pe.SetBindGroup(0, g); pe.Draw(3); pe.End(); passes++; };
    if (L.bloom > 0.f) {
      for (unsigned k = 0; k < nl; k++) tex(d[k], bw >> k, bh >> k, "PSP GE look bloom down");
      for (unsigned k = 0; k + 1 < nl; k++) tex(u[k], bw >> k, bh >> k, "PSP GE look bloom up");
      fsq(d[0].v, pre, group(t->view, t->view), "look bloom pre");
      for (unsigned k = 1; k < nl; k++) fsq(d[k].v, down, group(d[k - 1].v, d[k - 1].v), "look bloom down");
      for (int k = int(nl) - 2; k >= 0; k--) fsq(u[k].v, up, group(k == int(nl) - 2 ? d[nl - 1].v : u[k + 1].v, d[k].v), "look bloom up");
    }
    // LOOK3: the closing run keeps the game target's own depth-stencil (same size and grid as the look picture): HUD art masked by the stencil
    // the game wrote just before (the lap-split popup's disc) draws exactly as in the target path; depth contents stay as the game left them.
    Depth* zcur = cmds[tail0].depth; bool first = true; wgpu::RenderPassEncoder pe; DynApplied dyn;   // AOT precompile: per-draw state sent in the open pass (the post draw comes first, with its own pipeline state)
    auto open = [&](Depth* dz) {
      const wgpu::RenderPassColorAttachment a{.view = t->look_view, .loadOp = first ? wgpu::LoadOp::Clear : wgpu::LoadOp::Load, .storeOp = wgpu::StoreOp::Store, .clearValue = {0, 0, 0, 1}};
      const bool own = dz && dz->tex && dz->w * dz->s == TW_ && dz->h * dz->s == TH_;
      wgpu::RenderPassDepthStencilAttachment za{.view = zv, .depthLoadOp = wgpu::LoadOp::Clear, .depthStoreOp = wgpu::StoreOp::Discard, .depthClearValue = 0,
        .stencilLoadOp = wgpu::LoadOp::Clear, .stencilStoreOp = wgpu::StoreOp::Discard, .stencilClearValue = 0};
      if (own) { za.view = dz->view; za.depthLoadOp = za.stencilLoadOp = dz->init ? wgpu::LoadOp::Clear : wgpu::LoadOp::Load; za.depthStoreOp = za.stencilStoreOp = wgpu::StoreOp::Store; dz->init = false; }
      const wgpu::RenderPassDescriptor rd{.label = "PSP GE look picture", .colorAttachmentCount = 1, .colorAttachments = &a, .depthStencilAttachment = dz ? &za : nullptr,
        .timestampWrites = tw(first ? "look post+hud" : "look hud (sub-pass)")};
      pe = enc.BeginRenderPass(&rd); dyn.reset(); passes++; if (!first) subpasses++; first = false; zcur = dz;
      pe.SetVertexBuffer(0, vbuf); pe.SetIndexBuffer(ibuf, wgpu::IndexFormat::Uint32); pe.SetViewport(0, 0, float(TW_), float(TH_), 0, 1); };
    open(zcur);
    pe.SetPipeline(zcur ? post_z : post); pe.SetBindGroup(0, group(t->view, (L.bloom > 0.f) ? u[0].v : t->view)); pe.Draw(3);
    for (size_t k = tail0; k < cmds.size(); k++) {
      const Cmd& c = cmds[k];
      if (!L.keep_game_glow && k == tail0) continue;
      if (skip_draw(k)) continue;   // LOOK2
      if (c.depth != zcur) { pe.End(); open(c.depth); }
      const int32_t x0 = std::clamp<int32_t>(c.sc[0], 0, int32_t(TW_)), y0 = std::clamp<int32_t>(c.sc[1], 0, int32_t(TH_));
      const int32_t x1 = std::clamp<int32_t>(c.sc[2], x0, int32_t(TW_)), y1 = std::clamp<int32_t>(c.sc[3], y0, int32_t(TH_));
      if (x1 <= x0 || y1 <= y0) continue;
      pe.SetScissorRect(uint32_t(x0), uint32_t(y0), uint32_t(x1 - x0), uint32_t(y1 - y0));
      pe.SetPipeline(c.pipeline); apply_dynamic(pe, c.key, dynamic_blend, dyn); pe.SetBindGroup(0, ub_group, 1, &c.ub); pe.SetBindGroup(1, c.texgroup);
      if (c.depth) pe.SetStencilReference(c.stencil_ref);
      if (c.use_blend) { const wgpu::Color bc{c.blend[0], c.blend[1], c.blend[2], c.blend[3]}; pe.SetBlendConstant(&bc); }
      pe.DrawIndexed(c.count, 1, c.first, 0, 0);
    }
    pe.End();
    t->look_writes = t->writes; t->look_hud_moved = true;
  }
  // display: the shown target has a current look picture (nothing drew into it since)
  static bool present(const GeLookParams& L, const Target* shown) { return L.on && shown && shown->look_tex && shown->look_writes == shown->writes; }
};
