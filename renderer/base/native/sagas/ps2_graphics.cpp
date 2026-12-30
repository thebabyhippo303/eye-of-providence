// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// Live-renderer glue of the PS2 GS path (lane GS): the GX-thread owner of gscore on Aurora's device.
#include "ps2_graphics.hpp"
#include "gfx/ai_upscale.hpp"
#include "../../include/nimbus/dev_env.hpp"   // 2.2 NOPROF: dev / capture / profiling switches, NULL in a final release renderer
#include "gscore/gs_boot.hpp"
#include "gscore/gs_precompile.hpp"   // AOT precompile: build_boot_set / boot_counts of the PS2 core
#include <cstdlib>
#include <string>
#include "psp_texpack.h"
#include "ps2_pack_preload.hpp"   // 2.2
#include "../../include/nimbus/pipeline_events.hpp"   // gate_open (the pack preload is a load-path step)
#include "../../include/nimbus/pack_preload_only.hpp"   // 2.2 per game
#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_keyboard.h>
#include "../../graphics/gscore/src/gs_hw.hpp"
#include "gfx/render_worker.hpp"   // 2.1 (kGs21SubmitThread): aurora's render worker is the PS2 core's submit thread (as it is the GameCube games')
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <vector>
#ifdef NIMBUS_RENDERER_TREE_HASH
#define NIMBUS_PS2_TREE_HASH_STR NIMBUS_RENDERER_TREE_HASH
#else
#define NIMBUS_PS2_TREE_HASH_STR "unstamped"
#endif

namespace nimbus::sagas {
namespace {
// Frame-completion signal for the PS2 host's back-pressure wait (sagas_gx_ps2_wait_rendered). Output only.
std::mutex g_done_m; std::condition_variable g_done_cv; std::atomic<uint64_t> g_done{0}; std::atomic<int> g_done_waiters{0};
// Guest readback result: the GX thread posts the pixels of the hidden frame `seq`; the console thread blocks on them.
std::mutex g_rb_m; std::condition_variable g_rb_cv; uint64_t g_rb_seq = 0, g_rb_key = 0; std::vector<uint8_t> g_rb_px;
void rb_post(uint64_t seq, uint64_t key, std::vector<uint8_t>&& px) { std::lock_guard<std::mutex> lk(g_rb_m); if (seq < g_rb_seq) return; g_rb_seq = seq; g_rb_key = key; g_rb_px = std::move(px); g_rb_cv.notify_all(); }   // never older than what is held
struct DoneSignal {
  ~DoneSignal() {
    g_done.fetch_add(1, std::memory_order_seq_cst);
    if (g_done_waiters.load(std::memory_order_seq_cst)) { std::lock_guard<std::mutex> lk(g_done_m); g_done_cv.notify_all(); }
  }
};
// 2.1 (kGs21SubmitThread; gs_hw.cpp SubCmd): the recorded GPU work of such a game is replayed and submitted on aurora's render worker, the one thread
// that already submits the present blit, so the blit of a picture always follows the packets that drew it (one FIFO). No-op for other games.
void ps2_submit_on_render_worker(void*, std::function<void()>&& work) { aurora::gfx::render_worker::enqueue_work(std::move(work)); }
void ps2_set_submit_exec(gscore::GsRenderer& r) { gscore::GsSubmitExec e; e.enqueue = &ps2_submit_on_render_worker; r.set_submit_exec(e); }
std::deque<aurora::gfx::ai_upscale::AsyncResult> g_ps2_ai_pending_out;
bool ps2_ai_enqueue(void* user, uint64_t key, uint8_t mode,
                    const uint8_t* src_rgba, uint32_t w, uint32_t h,
                    uint32_t format_id, uint32_t border_u, uint32_t border_v,
                    int32_t alpha_kind_override) {
  if (!src_rgba || w == 0u || h == 0u) return false;
  aurora::gfx::ai_upscale::AsyncRequest req{};
  req.mode = aurora::gfx::ai_upscale::AiMode(mode);
  req.key = key;
  req.tag = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(user));
  req.width = w;
  req.height = h;
  req.format_id = format_id;
  req.alpha_kind_override = alpha_kind_override;
  req.border_u = border_u;
  req.border_v = border_v;
  req.rgba.assign(src_rgba, src_rgba + size_t(w) * h * 4u);
  return aurora::gfx::ai_upscale::submit_async(std::move(req));
}
bool ps2_ai_poll(void*, uint8_t mode, uint64_t* out_key,
                 uint32_t* out_w, uint32_t* out_h, std::vector<uint8_t>* out_rgba) {
  const auto want_mode = aurora::gfx::ai_upscale::AiMode(mode);
  const uint64_t cur_gen = aurora::gfx::ai_upscale::current_generation();
  auto pop_one = [&]() -> bool {
    while (!g_ps2_ai_pending_out.empty()) {
      auto r = std::move(g_ps2_ai_pending_out.front());
      g_ps2_ai_pending_out.pop_front();
      if (r.generation != cur_gen || r.mode != want_mode) continue;
      *out_key = r.key;
      if (r.ok) {
        *out_w = r.width_4x;
        *out_h = r.height_4x;
        *out_rgba = std::move(r.rgba_4x);
      } else {
        *out_w = 0; *out_h = 0; out_rgba->clear();
      }
      return true;
    }
    return false;
  };
  if (pop_one()) return true;
  std::vector<aurora::gfx::ai_upscale::AsyncResult> batch;
  if (aurora::gfx::ai_upscale::poll_completed(batch, 2u, 4u * 1024u * 1024u) == 0u) return false;
  for (auto& r : batch) {
    if (r.generation != cur_gen || r.mode != want_mode) continue;
    g_ps2_ai_pending_out.push_back(std::move(r));
  }
  return pop_one();
}
void ps2_ai_cancel(void*) {
  g_ps2_ai_pending_out.clear();
}
}  // namespace
void ps2_stats_from(const gscore::GsRenderStats& s, NimbusPs2GfxStats* o) {
  const auto& c = s.core;
  *o = NimbusPs2GfxStats{s.frames, c.draws, c.draws_skipped, c.prims, c.pixels, c.transfers, c.transfer_bytes, c.clut_loads, c.textures, c.unsupported_records,
    s.invalid_frames, s.repeats, s.presented, c.mipmap_ignored + c.dither_ignored + c.aa1_ignored + c.z32_precision + c.pmode_both + c.transfer_psm_mismatch,
    c.skipped_total(), 0, s.cpu_ms_last};
}
Ps2Graphics::Ps2Graphics() = default;
Ps2Graphics::~Ps2Graphics() = default;
void Ps2Graphics::set_resolver(NimbusPs2GfxTextureResolver fn, void* user) { resolver_ = fn; resolver_user_ = user; }
void Ps2Graphics::reset() { r_.reset(); pre_tried_ = false; pre_state_ = 0; pre_ok_ = false; aurora::gfx::ai_upscale::set_hd_pack_loaded(false); }   // (the stock of a preloaded pack goes with the renderer)
void Ps2Graphics::clear_ai_cache() { if (r_) r_->clear_ai_cache(); }
void Ps2Graphics::prepare(const char* game_id) {
  nimbus::packs::set_game(game_id ? game_id : "");   // 2.2 per game: a preload-only game takes a finished compressed pack only
  const auto rule = gscore::precompile::stencil_for(game_id ? game_id : "");
  if (stencil_rule_ != rule)
    std::fprintf(stderr, "[ps2] stencil rule: %s\n", gscore::stencil_rule_name(rule));
  stencil_rule_ = rule;
  if (const char* e = NIMBUS_DEVENV("GSCORE_DEV_STENCIL_RULE"); e && *e && gscore::precompile::game_gs21(game_id ? game_id : "")) {   // 2.1 dev A/B (a game with a 2.1 row only)
    const std::string v = e; stencil_rule_ = v == "keep" ? gscore::StencilRule::Keep : v == "live" ? gscore::StencilRule::Live : gscore::StencilRule::LiveBuffer;
    std::fprintf(stderr, "[ps2] dev GSCORE_DEV_STENCIL_RULE: stencil rule now %s\n", gscore::stencil_rule_name(stencil_rule_)); }
  gs21_ = gscore::precompile::game_gs21(game_id ? game_id : "");   // 2.1 (Infinite World, Super DBZ: no row = 2.0's behaviour)
  if (const char* off = NIMBUS_DEVENV("GSCORE_GS21_OFF"); off && *off && gs21_) { gs21_ = uint32_t(gs21_ & ~uint32_t(std::strtoul(off, nullptr, 0))); std::fprintf(stderr, "[ps2] dev GSCORE_GS21_OFF: renderer behaviours now %#x\n", unsigned(gs21_)); }   // 2.1 dev A/B (a game with no row is untouched)
  if (!aurora::webgpu::g_device) return;
  // AOT precompile (plan step 4): the renderer's constructor builds every pipeline of the PS2 core (the boot set of this device); nothing later.
  if (!r_) { r_ = std::make_unique<gscore::GsRenderer>(aurora::webgpu::g_device, aurora::webgpu::g_queue, gs21_); ps2_set_submit_exec(*r_); }   // 2.1: the game's shader texts; its submit thread
}
// Load the completed texture pack before play. The
// compressed pack (finished BC7 / ASTC DDS) of NIMBUS_PS2_TEX_PACK is made resident WHOLE here, on the loading screen, called from the front end's
// pre_gate() right after the game's boot set, before nimbus::pipes::open_gate(). A load-path function only: once play has begun it does nothing.
// The GPU core must exist for it: the options without a resolver create it (scale and tier are set again by the first frame; the stock is kept).
void Ps2Graphics::preload_pack() {
  if (nimbus::pipes::gate_open()) return;
  if (resolver_ || pre_tried_ || !r_) return;
  pre_tried_ = true;
  const char* pe = std::getenv("NIMBUS_PS2_TEX_PACK"); if (!pe || !*pe) return;
  std::string msg;
  gscore::GsRenderOptions o0 = r_->options(); o0.scale = std::clamp(o0.scale, 1u, 8u); o0.stencil_rule = stencil_rule_; o0.gs21 = gs21_; o0.depth_blur = depth_blur_; o0.perf_options = perf_options_; o0.resolver = nullptr; o0.resolver_user = nullptr; r_->set_options(o0);
  const int pk = ps2_pack_preload(pe, NGE_KEYS_VERSION, *r_, &msg); pre_state_ = pk;
  if (pk) { pre_ok_ = pk > 0; std::fprintf(stderr, "[ps2] compressed texture pack %s (before play): %s%s\n", pe, pk > 0 ? "" : "REFUSED (originals are drawn): ", msg.c_str()); }
}
void Ps2Graphics::boot_counts(std::size_t* pipelines, std::size_t* shader_modules) const {
  if (!r_) { *pipelines = 0; *shader_modules = 0; return; }
  const gscore::BootCaps caps = r_->boot_caps();
  *pipelines = r_->boot_draw_pipelines() + gscore::boot_utility_pipelines(caps); *shader_modules = gscore::boot_shader_modules(caps);
  *pipelines += gscore::precompile::native_effect_pipelines(gs21_);   // 2.1: the native effect pipelines of the game (SLUS21678: outline, depth tone)
}
bool Ps2Graphics::new_picture() { const gscore::GsHwStats* h = r_ ? r_->hw_stats() : nullptr; if (!h) return true; const uint64_t d = h->draws; const bool n = d != drawn_seen_; drawn_seen_ = d; return n; }
uint64_t Ps2Graphics::pack_replaced() const { const gscore::GsHwStats* h = r_ ? r_->hw_stats() : nullptr; return h ? h->hd_unique : 0; }
uint64_t Ps2Graphics::pack_keys() const { return pack_ ? pack_->key_count() : (pre_ok_ && r_ ? r_->pack_preload_count() : 0); }
bool Ps2Graphics::render(const Ps2Frame& f, unsigned scale, unsigned tier) {
  const DoneSignal done_on_return;
  const bool hidden = f.ref.frame && (f.ref.frame->flags & NGS_FRAME_HIDDEN); const uint64_t hidden_seq = f.ref.frame ? f.ref.frame->frame_seq : 0;
  if (!aurora::webgpu::g_device || !f.ref.frame) { if (hidden) rb_post(hidden_seq, 0, {}); return false; }
  if (!r_) {
    r_ = std::make_unique<gscore::GsRenderer>(aurora::webgpu::g_device, aurora::webgpu::g_queue, gs21_); ps2_set_submit_exec(*r_);   // 2.1: its submit thread
    std::fprintf(stderr, "[ps2] gscore renderer: NGSF v1/v2, %s path, KEYS-V2, tree %s\n", r_->options().path == gscore::GsPath::Hw ? "HW (WebGPU)" : "soft", NIMBUS_PS2_TREE_HASH_STR);
  }
  if (!resolver_ && !pack_tried_) {   // HD pack from NIMBUS_PS2_TEX_PACK (refused packs are logged once: originals are drawn)
    pack_tried_ = true;
    if (const char* pe = std::getenv("NIMBUS_PS2_TEX_PACK"); pe && *pe) {
      std::string msg;
      {   // 2.2 (the GvsG standard): a compressed pack (finished DDS) was made resident whole by preload_pack, on the loading screen,
          // before the gate opened (read and upload before play, not at the first frame). Nothing of it is read or uploaded here.
        const int pk = pre_state_;
        if (pk) pe = nullptr;
        else if (nimbus::packs::preload_only()) {   // per game: this game loads only a finished compressed pack, whole, before play
          std::fprintf(stderr, "[ps2] texture pack %s: REFUSED (originals are drawn): this game takes a finished compressed pack only (BC7 / ASTC DDS, loaded whole before play); this folder is not one\n", pe);
          pe = nullptr; }
      }
      if (pe) pack_ = PspTexPack::open(pe, &msg);
      if (pe) {
      if (!std::getenv("NIMBUS_PS2_HD_PREFETCH")) {   // GS run 5 (doc 7 item 10): HD prefetch list default ON, next to the pack (NIMBUS_PS2_HD_PREFETCH=0 disables)
        const std::string pf = std::string(pe) + "/.nimbus-ps2-prefetch.txt";
#ifdef _WIN32
        _putenv_s("NIMBUS_PS2_HD_PREFETCH", pf.c_str());
#else
        setenv("NIMBUS_PS2_HD_PREFETCH", pf.c_str(), 0);
#endif
      }
      std::fprintf(stderr, "[ps2] texture pack %s: %s\n", pe, msg.c_str());
      }
      if (pack_) {
        const char* sy = NIMBUS_DEVENV("NIMBUS_PS2_TEX_SYNC");
        // 2.0 2026-11-11 (the async swap-in was a stutter fix, obsolete with the boot shader set): the pack is read when a texture is
        // first drawn, so the HD texture shows from its first frame and the original never pops in. NIMBUS_PS2_TEX_SYNC=0: the old async decode.
        pack_->set_mips(false); pack_->set_async(sy && sy[0] == '0');
        std::fprintf(stderr, "[ps2] HD textures: made before their first draw, no swap-in%s\n", (sy && sy[0] == '0') ? " - OFF: NIMBUS_PS2_TEX_SYNC=0" : "");
        { const char* cf = NIMBUS_DEVENV("NIMBUS_PS2_HD_CLUT_FALLBACK");   // GS run 4: no palette-less fallbacks on PS2 (toon ramps), =1 restores
          pack_->set_clut_fallback(cf && cf[0] == '1'); }
        const char* cd = NIMBUS_DEVENV("NIMBUS_PS2_TEX_CACHE_DIR"); const char* co = NIMBUS_DEVENV("NIMBUS_PS2_TEX_CACHE");
        // Derived cache (PSP PACK-CACHE placement: <pack>/.nimbus-cache, built in the background, never blocking a frame). Infinite World's
        // 8.5k-image pack decodes to ~5.1 GB for the 2x tier (raw RGBA8 + mips), which a handheld must not write: on Android the cache is
        // OFF by default (async WebP decode on worker threads, decode-ahead) unless NIMBUS_PS2_TEX_CACHE=1; desktops keep it on.
#if defined(__ANDROID__)
        const bool cache_on = co && co[0] == '1';
#else
        const bool cache_on = !(co && co[0] == '0');
#endif
        pack_->set_cache(cache_on, cd ? cd : ""); if (!cache_on) cache_started_ = true;   // never begin a build
        std::fprintf(stderr, "[ps2] texture cache %s (NIMBUS_PS2_TEX_CACHE=%s)\n", cache_on ? "on" : "off: async decode only", co ? co : "unset");
        std::fprintf(stderr, "[ps2] texture pack: keys_version %d, manifest hash %s, %zu keys, root %s\n", pack_->keys_version(), pack_->manifest_hash().c_str(), pack_->key_count(), pack_->root().c_str());
      }
    }
  }
  gscore::GsRenderOptions o = r_->options(); o.scale = std::clamp(scale, 1u, 8u); o.tier = tier; o.stencil_rule = stencil_rule_; o.gs21 = gs21_; o.depth_blur = depth_blur_; o.perf_options = perf_options_;   // (Unset when prepare() never ran: the core refuses the frame)
  if (resolver_ && !nimbus::packs::preload_only()) {   // host resolver (copied before the call returns); never for a preload-only game
    o.resolver = [](void* u, const char* key, unsigned t, gscore::GsReplacement* out) -> bool {
      auto* self = static_cast<Ps2Graphics*>(u); const uint8_t* px = nullptr; uint32_t w = 0, h = 0;
      if (!self->resolver_(self->resolver_user_, key, t, &px, &w, &h) || !px) return false;
      out->rgba = px; out->w = w; out->h = h; return true; };
    o.resolver_user = this;
  } else if (pack_) {
    if (tier && !cache_started_) { cache_started_ = true; const bool ok = pack_->cache_begin(tier); std::fprintf(stderr, "[ps2] texture cache: %s for tier %u\n", ok ? "READY (mapped)" : "building in the background (async decodes meanwhile)", tier); }
    o.resolver = [](void* u, const char* key, unsigned t, gscore::GsReplacement* out) -> bool {
      PspTexPack::Result r; const int k = static_cast<PspTexPack*>(u)->resolve_ex(key, t, &r);
      if (k == 2) { out->pending = true; return false; }
      if (k != 1 || !r.rgba) return false;
      out->rgba = r.rgba; out->w = r.w; out->h = r.h; out->levels = 1; return true; };
    o.resolver_user = pack_.get();
  } else { o.resolver = nullptr; o.resolver_user = nullptr; }
  // Live AI upscaling: hard-locked OFF whenever any HD texture pack, preloaded pack, or resolver is loaded.
  const bool hd_pack = bool(resolver_) || bool(pack_) || pre_ok_;
  aurora::gfx::ai_upscale::set_hd_pack_loaded(hd_pack);
  const auto ai_m = hd_pack ? aurora::gfx::ai_upscale::AiMode::Off : aurora::gfx::ai_upscale::effective_mode();
  o.ai = {};
  if (ai_m != aurora::gfx::ai_upscale::AiMode::Off) {
    o.ai.mode = uint8_t(ai_m);
    o.ai.max_dim = aurora::gfx::ai_upscale::max_dim(ai_m);
    o.ai.max_pixels = aurora::gfx::ai_upscale::max_pixels(ai_m);
    o.ai.upload_budget = aurora::gfx::ai_upscale::frame_budget(ai_m);
    o.ai.upload_bytes_budget = 4ull << 20;
    o.ai.enqueue = &ps2_ai_enqueue;
    o.ai.poll = &ps2_ai_poll;
    o.ai.cancel = &ps2_ai_cancel;
    o.ai.user = this;
  }
  r_->set_options(o);
#ifndef NIMBUS_FINAL_RELEASE   // 2.2 NOPROF: render timers, stats lines, the frame-interval log and the picture hash: dev / test renderers only
  static double g_render_ms = 0; const auto rT0 = std::chrono::steady_clock::now();
  const double queue_ms = f.ref.frame->reserved1 ? double(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(rT0.time_since_epoch()).count()) - f.ref.frame->reserved1) / 1e6 : 0.0;
#endif
  const bool ok = r_->render(f.ref.frame, f.ref.frame->total_bytes);
  { std::vector<uint8_t> px; uint64_t rs = 0, rk = 0; const bool got = r_->take_readback(&px, &rs, &rk); if (hidden && !got) px.clear(); if (hidden) rb_post(hidden_seq, rk, std::move(px)); else if (got && !px.empty()) rb_post(rs, rk, std::move(px)); }
#ifndef NIMBUS_FINAL_RELEASE
  if (hidden) { g_render_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - rT0).count(); return ok; }   // a hidden frame is not a picture: no frame statistics
  g_render_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - rT0).count();
#else
  if (hidden) return ok;   // a hidden frame is not a picture
#endif
  if (!ok) { static int shown = 0; if (shown++ < 3) std::fprintf(stderr, "[ps2] frame rejected (validate)\n"); }
#ifndef NIMBUS_FINAL_RELEASE   // 2.2 NOPROF: render timers, stats lines, the frame-interval log and the picture hash: dev / test renderers only
  if (const gscore::GsHwStats* h = r_->hw_stats(); h && (r_->stats().frames % 300) == 0) {   // HD replacement hit rate (textured draws with an upload key)
    static uint64_t p_hit = 0, p_miss = 0, p_nokey = 0, p_pend = 0;
    const uint64_t dh = h->tex_hd - p_hit, dm = h->hd_misses - p_miss, dn = h->hd_no_key - p_nokey, dp = h->hd_pending - p_pend;
    p_hit = h->tex_hd; p_miss = h->hd_misses; p_nokey = h->hd_no_key; p_pend = h->hd_pending;
    if (tier && (resolver_ || pack_ || pre_ok_)) std::fprintf(stderr, "[ps2] HD tier %u last 300 frames: replaced %llu, keyed misses %llu, pending %llu, no key %llu -> hit %.2f%% of keyed draws | total replaced %llu misses %llu\n", tier,
      (unsigned long long)dh, (unsigned long long)dm, (unsigned long long)dp, (unsigned long long)dn, dh + dm ? 100.0 * double(dh) / double(dh + dm) : 0.0, (unsigned long long)h->tex_hd, (unsigned long long)h->hd_misses);
    if (tier && (resolver_ || pack_ || pre_ok_)) std::fprintf(stderr, "[ps2] HD alpha MSB: textures %llu, with clamped texels %llu, texels clamped %llu | alpha-0 RGB restored: textures %llu, texels %llu\n",   // GS run 5
      (unsigned long long)h->hd_msb_textures, (unsigned long long)h->hd_msb_fixed_textures, (unsigned long long)h->hd_msb_texels, (unsigned long long)h->hd_a0_textures, (unsigned long long)h->hd_a0_texels);
    { static uint64_t pb = 0, ph = 0, pi = 0, pbi = 0; const auto& cs2 = r_->stats().core;
      std::fprintf(stderr, "[ps2] uploads last 300 frames: %.1f/frame, %.2f MB/frame | hashed %.1f/frame identical %.1f/frame (%.2f MB/frame identical)\n", double(cs2.transfers) / double(r_->stats().frames) , double(cs2.transfer_bytes - pb) / 300 / 1048576.0, double(cs2.uploads_hashed - ph) / 300, double(cs2.uploads_identical - pi) / 300, double(cs2.bytes_identical - pbi) / 300 / 1048576.0);
      pb = cs2.transfer_bytes; ph = cs2.uploads_hashed; pi = cs2.uploads_identical; pbi = cs2.bytes_identical; }
    { static double p[12] = {}; const auto& cs = r_->stats().core; const double c[12] = {g_render_ms, cs.ms_transfers, cs.ms_clut, h->ms_draw, h->ms_select, h->ms_ensure, h->ms_before, h->ms_flush, h->ms_present, h->ms_tex_cpu, h->ms_pipeline, 0};
      std::fprintf(stderr, "[ps2] gx ms/frame (last 300): render %.2f | transfers %.2f clut %.2f | draw %.2f (incl. select %.2f, tex cpu %.2f, ensure %.2f) | before-cpu-mem %.2f | flush %.2f | present %.2f | pipeline %.2f\n",
        (c[0] - p[0]) / 300, (c[1] - p[1]) / 300, (c[2] - p[2]) / 300, (c[3] - p[3]) / 300, (c[4] - p[4]) / 300, (c[9] - p[9]) / 300, (c[5] - p[5]) / 300, (c[6] - p[6]) / 300, (c[7] - p[7]) / 300, (c[8] - p[8]) / 300, (c[10] - p[10]) / 300);
      for (int i = 0; i < 12; i++) p[i] = c[i]; }
    std::fprintf(stderr, "[ps2] hw: draws ff %llu rmw %llu | tex cpu %llu gpu %llu rt %llu | passes %llu | skipped %llu\n", (unsigned long long)h->draws_ff, (unsigned long long)h->draws_rmw,
      (unsigned long long)h->tex_cpu_decodes, (unsigned long long)h->tex_gpu_decodes, (unsigned long long)h->tex_rt_direct, (unsigned long long)h->passes, (unsigned long long)h->skipped);
    std::fprintf(stderr, "[ps2] bg1 creates %llu\n", (unsigned long long)h->bg1_creates);
    if (h->tex_rt_index || h->shuffles || h->shuffle_refused || h->present_other_scale || h->rt_write_split || h->rb_inside || h->alpha_only_unblended || h->fix_copy_unblended)   // 2.1
      std::fprintf(stderr, "[ps2] hw 2.1: index reads of a colour target %llu (16-bit views folded %llu) | shuffles %llu (proofs %llu over %llu pixels, refused %llu, 16-bit views dropped %llu) | pictures from a display buffer at another scale %llu | target writes split into the next buffer %llu | guest readbacks inside a target %llu | HD draws with a palette tint %llu (refused %llu) | alpha-only draws drawn without blending %llu | FIX 0x80 copies drawn without blending %llu\n",
        (unsigned long long)h->tex_rt_index, (unsigned long long)h->tex_view16_folded, (unsigned long long)h->shuffles, (unsigned long long)h->shuffle_proofs, (unsigned long long)h->shuffle_px, (unsigned long long)h->shuffle_refused, (unsigned long long)h->view16_dropped, (unsigned long long)h->present_other_scale, (unsigned long long)h->rt_write_split, (unsigned long long)h->rb_inside, (unsigned long long)h->hd_tinted, (unsigned long long)h->hd_tint_refused, (unsigned long long)h->alpha_only_unblended, (unsigned long long)h->fix_copy_unblended);
    std::fprintf(stderr, "[ps2] hw2: passes %llu (clears %llu) rmw batches %llu stencil runs %llu fills %llu | date draws %llu layers %llu | maint %llu dead %llu invalid %llu | snap copies %llu skipped %llu merges %llu | draw calls %llu\n",
      (unsigned long long)h->passes, (unsigned long long)h->clears, (unsigned long long)h->rmw_batches, (unsigned long long)h->stencil_runs, (unsigned long long)h->stencil_fills, (unsigned long long)h->date_stencil, (unsigned long long)h->date_layers,
      (unsigned long long)h->stencil_maint, (unsigned long long)h->stencil_dead, (unsigned long long)h->stencil_invalid, (unsigned long long)h->tex_feedback_copies, (unsigned long long)h->snap_skipped, (unsigned long long)h->merges, (unsigned long long)h->draw_calls);
    std::fprintf(stderr, "[ps2] hw3: rmw why: exact %llu colclamp-off %llu pabe %llu ct16 %llu Ad %llu unmappable %llu fix>80 %llu As>80 %llu date %llu fbmsk %llu | xff %llu folded %llu dual %llu two-pass %llu\n",
      (unsigned long long)h->rmw_why[0], (unsigned long long)h->rmw_why[1], (unsigned long long)h->rmw_why[2], (unsigned long long)h->rmw_why[3], (unsigned long long)h->rmw_why[4], (unsigned long long)h->rmw_why[5], (unsigned long long)h->rmw_why[6], (unsigned long long)h->rmw_why[7], (unsigned long long)h->rmw_why[8], (unsigned long long)h->rmw_why[9],
      (unsigned long long)h->xff, (unsigned long long)h->blend_folded, (unsigned long long)h->alpha_dual, (unsigned long long)h->alpha_two_pass);
  }
  { // GS run 3: frame-rate log for the FPS gate (wall interval between rendered frames on this thread; GPU back-pressure included)
    static std::vector<double> iv; static auto last = std::chrono::steady_clock::now(); static bool have = false; static uint64_t first_field = 0;
    const auto now = std::chrono::steady_clock::now();
    if (!have || f.ref.frame->field < first_field) { first_field = f.ref.frame->field; if (have) { have = false; iv.clear(); } }
    if (have) iv.push_back(std::chrono::duration<double, std::milli>(now - last).count());
    if (const gscore::GsHwStats* h2 = r_->hw_stats()) {   // dev: frames slower than NIMBUS_PS2_SLOW_MS, with where the time went (a wall gap with little render time means the console side was late)
      static const double slow = [] { const char* e = NIMBUS_DEVENV("NIMBUS_PS2_SLOW_MS"); return e ? std::atof(e) : 0.0; }();
      static double pr = 0, pt = 0, pp = 0, pf = 0, ppr = 0, pff = 0, pfw = 0, pfs = 0, phd = 0, prf = 0, prw = 0; static uint64_t phm = 0; static uint64_t pd = 0, ph = 0, ptm = 0, ptp = 0, ppa = 0, pdc = 0, psu = 0;
      const double wall = have ? std::chrono::duration<double, std::milli>(now - last).count() : 0.0;
      if (slow > 0 && wall >= slow) std::fprintf(stderr, "[slow] t=%.6f frame %llu wall %.1f queue %.1f render %.1f | tex cpu %.1f pipeline %.1f flush %.1f present %.1f (finish %.1f writes %.1f submit %.1f) | hd new %llu %.1f ms | grab flush %.1f gpu wait %.1f | new tex %llu %.1f MP passes %llu calls %llu submits %llu | decodes %llu hd %llu\n", std::chrono::duration<double>(now.time_since_epoch()).count(), (unsigned long long)r_->stats().frames, wall, queue_ms, g_render_ms - pr, h2->ms_tex_cpu - pt, h2->ms_pipeline - pp, h2->ms_flush - pf, h2->ms_present - ppr, h2->ms_fl_finish - pff, h2->ms_fl_writes - pfw, h2->ms_fl_submit - pfs, (unsigned long long)(h2->hd_made - phm), h2->ms_hd - phd, h2->ms_rb_flush - prf, h2->ms_rb_wait - prw, (unsigned long long)(h2->tex_made - ptm), double(h2->tex_made_px - ptp) / 1e6, (unsigned long long)(h2->passes - ppa), (unsigned long long)(h2->draw_calls - pdc), (unsigned long long)(h2->submits - psu), (unsigned long long)(h2->tex_cpu_decodes - pd), (unsigned long long)(h2->tex_hd - ph));
      pr = g_render_ms; pt = h2->ms_tex_cpu; pp = h2->ms_pipeline; pf = h2->ms_flush; ppr = h2->ms_present; pff = h2->ms_fl_finish; pfw = h2->ms_fl_writes; pfs = h2->ms_fl_submit; phd = h2->ms_hd; prf = h2->ms_rb_flush; prw = h2->ms_rb_wait; phm = h2->hd_made; ptm = h2->tex_made; ptp = h2->tex_made_px; ppa = h2->passes; pdc = h2->draw_calls; psu = h2->submits; pd = h2->tex_cpu_decodes; ph = h2->tex_hd; }
    last = now; have = true;
    if (iv.size() >= 300) {
      std::vector<double> sv = iv; std::sort(sv.begin(), sv.end()); double sum = 0; for (double v : iv) sum += v;
      const double p99 = sv[std::min(sv.size() - 1, sv.size() * 99 / 100)];
      std::fprintf(stderr, "[ps2] fps last %zu frames: avg %.1f, 1%% low %.1f (p99 interval %.2f ms, max %.2f ms) scale %u\n", iv.size(), 1000.0 * double(iv.size()) / sum, 1000.0 / p99, p99, sv.back(), r_->options().scale);
      if (gs21_ & (gscore::precompile::kGs21Rows | gscore::precompile::kGs21OwnRows)) std::fprintf(stderr, "[ps2] game timing: fields %llu..%llu wall %.3f ms game-fps %.3f\n",
        (unsigned long long)first_field, (unsigned long long)f.ref.frame->field, sum, 500.0 * double(f.ref.frame->field - first_field) / sum);
      first_field = f.ref.frame->field; iv.clear();
    }
  }
  { // GS run 5: determinism check (dev/QA): NIMBUS_PS2_HASH_EVERY=N logs an FNV-1a 64 of the presented picture every N frames (stalls on the readback)
    static const unsigned every = [] { const char* e = NIMBUS_DEVENV("NIMBUS_PS2_HASH_EVERY"); return e ? unsigned(std::atoi(e)) : 0u; }();
    if (every && ok && (r_->stats().frames % every) == 0) {
      std::vector<uint8_t> px; unsigned pw = 0, ph = 0;
      if (read(&px, &pw, &ph)) { uint64_t hsh = 1469598103934665603ull; for (uint8_t b : px) { hsh ^= b; hsh *= 1099511628211ull; }
        std::fprintf(stderr, "[ps2] picture hash frame %llu %ux%u %016llx\n", (unsigned long long)r_->stats().frames, pw, ph, (unsigned long long)hsh); }
    }
  }
  const auto& st = r_->stats();
  if ((st.frames % 600) == 1) std::fprintf(stderr, "[ps2] frames %llu draws %llu skipped %llu (unsupported %llu) pixels %llu transfers %llu cpu %.2f ms\n",
    (unsigned long long)st.frames, (unsigned long long)st.core.draws, (unsigned long long)st.core.skipped_total(), (unsigned long long)st.core.unsupported_records,
    (unsigned long long)st.core.pixels, (unsigned long long)st.core.transfers, st.cpu_ms_last);
#endif
  return ok;
}
unsigned Ps2Graphics::perf_options_available() const { return gscore::precompile::perf_options_available(gs21_); }
aurora::webgpu::TextureWithSampler Ps2Graphics::picture() const {
  if (!r_ || !r_->picture()) return {};
  return {.texture = r_->picture(), .view = r_->picture_view(), .size = {r_->picture_width(), r_->picture_height(), 1}, .format = wgpu::TextureFormat::RGBA8Unorm, .sampler = r_->picture_sampler()};
}
bool Ps2Graphics::read(std::vector<uint8_t>* rgba, unsigned* w, unsigned* h) {
  if (!r_ || !r_->picture()) return false;
  return r_->read_picture(aurora::webgpu::g_instance, rgba, w, h);
}
void Ps2Graphics::stats(NimbusPs2GfxStats* o) const { if (!r_ || !o) return; ps2_stats_from(r_->stats(), o); }
}  // namespace nimbus::sagas

// Blocks until at least `target` PS2 frames have been handled by the GX thread or `timeout_us` passed; returns the count.
// Guest readback: copies the pixels of hidden frame `seq` (the console thread already queued it). 1 ok, -1 the renderer had nothing to give, 0 timed out.
extern "C" __attribute__((visibility("default"))) int sagas_gx_ps2_readback_get(unsigned long long seq, unsigned char* dst, size_t cap, unsigned timeout_us) {
  using namespace nimbus::sagas;
  std::unique_lock<std::mutex> lk(g_rb_m);
  if (!g_rb_cv.wait_for(lk, std::chrono::microseconds(timeout_us), [&] { return g_rb_seq >= seq; })) return 0;
  if (g_rb_seq != seq || g_rb_px.empty()) return -1;
  std::memcpy(dst, g_rb_px.data(), std::min(cap, g_rb_px.size())); return 1;
}
// The newest finished grab of this region, if it is recent enough. 1 = dst filled. Never waits.
extern "C" __attribute__((visibility("default"))) int sagas_gx_ps2_readback_peek(unsigned long long key, unsigned long long min_seq, unsigned char* dst, size_t cap) {
  using namespace nimbus::sagas;
  std::lock_guard<std::mutex> lk(g_rb_m);
  if (g_rb_key != key || g_rb_seq < min_seq || g_rb_px.empty()) return 0;
  std::memcpy(dst, g_rb_px.data(), std::min(cap, g_rb_px.size())); return 1;
}
extern "C" __attribute__((visibility("default"))) unsigned long long sagas_gx_ps2_wait_rendered(unsigned long long target, unsigned timeout_us) {
  using namespace nimbus::sagas;
  uint64_t d = g_done.load(std::memory_order_seq_cst);
  if (d >= target || !timeout_us) return d;
  g_done_waiters.fetch_add(1, std::memory_order_seq_cst);
  {
    std::unique_lock<std::mutex> lk(g_done_m);
    g_done_cv.wait_for(lk, std::chrono::microseconds(timeout_us), [&] { return g_done.load(std::memory_order_seq_cst) >= target; });
  }
  g_done_waiters.fetch_sub(1, std::memory_order_seq_cst);
  return g_done.load(std::memory_order_seq_cst);
}

// AOT precompile (plan step 4): the PS2 core's entries in the registry (include/nimbus/precompile_registry.hpp).
namespace nimbus::gscore::precompile {
void build_boot_set(void* front_end) { auto* a = static_cast<nimbus::sagas::Ps2BootArgs*>(front_end); a->gfx->prepare(a->game_id); }
void boot_counts(void* front_end, std::size_t* pipelines, std::size_t* shader_modules) { static_cast<nimbus::sagas::Ps2BootArgs*>(front_end)->gfx->boot_counts(pipelines, shader_modules); }
}  // namespace nimbus::gscore::precompile
