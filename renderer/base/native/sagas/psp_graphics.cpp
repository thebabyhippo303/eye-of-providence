// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// Live-renderer glue of the PSP GE path : the GX-thread of the GE renderer on Aurora's device.
#include "psp_graphics.hpp"
#include "gfx/ai_upscale.hpp"
#include "../../include/nimbus/dev_env.hpp"   // 2.2 NOPROF: dev / capture / profiling switches, NULL in a final release renderer
#include "../../include/nimbus/pipeline_events.hpp"   // gate_open (the whole-pack preload is a load-path step)
#include "../../include/nimbus/pack_preload_only.hpp"   // 2.2 per game: the session's game, as the PS2 front end sets it
#include "psp_predecode_pool.hpp"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <unordered_map>
#include "gecore/ge_renderer.hpp"
#include "gecore/ge_precompile.hpp"
#include "gecore/ge_bleach_rows.hpp"   // FASTROWS per-game row sets (3.7)
#include "psp_texpack.h"
#include "psp_texpack_status.h"
#include "translation_pack.hpp"
#include "translation_status.h"
#include "game_looks.hpp"   // LOOK (2.0)
#include <mutex>
#include <atomic>
#include <chrono>
#include <condition_variable>
#ifdef NIMBUS_RENDERER_TREE_HASH
#define NIMBUS_RENDERER_TREE_HASH_STR NIMBUS_RENDERER_TREE_HASH
#else
#define NIMBUS_RENDERER_TREE_HASH_STR "unstamped"
#endif

namespace nimbus::sagas {
namespace {
struct Adapter { PspTexPack* pack = nullptr; TranslationPack* translation = nullptr; unsigned base_tier = 0; const std::vector<gecore::GeReplacement>* resident = nullptr; NimbusPspGfxTextureResolver fn = nullptr; void* user = nullptr; };
Adapter g_adapter;   // GX thread only
std::mutex g_status_m; PspTexPackStatus g_status; TranslationStatus g_translation_status;
void publish_status(const PspTexPack* pk) {
  std::lock_guard<std::mutex> lk(g_status_m);
  if (!pk) return;
  const auto& s = pk->stats(); g_status.hits = s.hits; g_status.misses = s.misses; g_status.pending = s.pending_returns; g_status.decode_failures = s.decode_failures;g_status.preloaded_images=s.preloaded_images;g_status.preload_bytes=s.preload_bytes;g_status.preload_ms=s.preload_ms;
  const auto c = pk->cache_info(); g_status.cache_state = c.state; g_status.cache_tier = c.tier; g_status.cache_done = c.done; g_status.cache_total = c.total;   // PACK-CACHE
  g_status.cache_bytes = c.file_bytes; g_status.cache_build_ms = c.build_ms; g_status.cache_load_ms = c.load_ms; g_status.cache_zstd = c.zstd; g_status.cache_path = c.path; g_status.cache_message = c.message;
  g_status.async = pk->async() && c.state != PspTexPackCacheInfo::Ready;
}
bool adapt(void* user, const char* key, unsigned tier, gecore::GeReplacement* out) {
  auto* a = static_cast<Adapter*>(user);
  if (!a) return false;
  if (a->resident) {
    PspTexPack::Result image;
    if (TranslationPack::resolve_preloaded_layer(a->translation,a->pack,key,a->base_tier,&image) != 1) return false;
    if (!image.resident_id || image.resident_id > a->resident->size()) { *out={}; return true; }
    *out = (*a->resident)[size_t(image.resident_id - 1)];
    return true;
  }
  if (a->pack) {
    PspTexPack::Result r; const int rc = a->pack->resolve_ex(key, tier, &r);
    if (rc == 2) { out->pending = true; return false; }
    if (rc != 1) return false;
    out->rgba = r.rgba; out->w = r.w; out->h = r.h; out->levels = r.levels; return true;
  }
  const uint8_t* px = nullptr; uint32_t w = 0, h = 0;
  if (!a->fn || !a->fn(a->user, key, tier, &px, &w, &h) || !px) return false;
  out->rgba = px; out->w = w; out->h = h; return true;
}
// GX-thread-only per-instance completion router so 1-window PSP Local 2-Player never drops the other console's results.
std::unordered_map<uint64_t, std::deque<aurora::gfx::ai_upscale::AsyncResult>> g_psp_ai_routed;
bool psp_ai_enqueue(void* user, uint64_t key, uint8_t mode,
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
bool psp_ai_poll(void* user, uint8_t mode, uint64_t* out_key,
                 uint32_t* out_w, uint32_t* out_h, std::vector<uint8_t>* out_rgba) {
  const uint64_t my_tag = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(user));
  const auto want_mode = aurora::gfx::ai_upscale::AiMode(mode);
  const uint64_t cur_gen = aurora::gfx::ai_upscale::current_generation();
  auto pop_mine = [&]() -> bool {
    auto it = g_psp_ai_routed.find(my_tag);
    if (it == g_psp_ai_routed.end()) return false;
    while (!it->second.empty()) {
      auto r = std::move(it->second.front());
      it->second.pop_front();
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
  if (pop_mine()) return true;
  std::vector<aurora::gfx::ai_upscale::AsyncResult> batch;
  if (aurora::gfx::ai_upscale::poll_completed(batch, 2u, 4u * 1024u * 1024u) == 0u) return false;
  for (auto& r : batch) {
    if (r.generation != cur_gen || r.mode != want_mode) continue;
    g_psp_ai_routed[r.tag].push_back(std::move(r));
  }
  return pop_mine();
}
void psp_ai_cancel(void* user) {
  g_psp_ai_routed.erase(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(user)));
}
// RENDER-PERF r5b: frame-completion signal for the PSP host's back-pressure wait (sagas_gx_psp_wait_rendered below). It counts
// PspGraphics::render() calls, i.e. the same frames as psp_grab.rendered (the hook bumps that right after render()), so the host
// thread can sleep until the GX thread is under MAX_QUEUED instead of polling nimbus_psp_graphics_info. Output only.
std::atomic<int> g_ready{0}, g_hold{0};   // FIX17: 1 once a frame was rendered and the pipeline warm list is drained (sagas_gx_psp_ready)
std::mutex g_done_m; std::condition_variable g_done_cv; std::atomic<uint64_t> g_done{0}; std::atomic<int> g_done_waiters{0};
}  // namespace
struct PspDoneSignal {
  bool counts = true;   // 2.2 LOCALPLAY: console 2's picture of a one-window LOCAL 2 PLAYERS session is not this host's frame (its own back-pressure runs over the view link)
  ~PspDoneSignal() {
    if (!counts) return;
    g_done.fetch_add(1, std::memory_order_seq_cst);
    if (g_done_waiters.load(std::memory_order_seq_cst)) { std::lock_guard<std::mutex> lk(g_done_m); g_done_cv.notify_all(); }
  }
};
PspGraphics::PspGraphics() = default;
PspGraphics::~PspGraphics() { audit_pack("destroy"); } // PspTexPack complete here.
void PspGraphics::audit_pack(const char* stage,uint64_t field) const {
  static const bool audit=[] { const char* v=std::getenv("NIMBUS_PSP_PACK_AUDIT");return v&&*v&&*v!='0'; }();
  if(!audit)return;
  const auto s=pack_?pack_->stats():PspTexPackStats{};
  const auto g=r_?r_->stats():gecore::GeFrameStats{};
  std::fprintf(stderr,"[packaudit] stage=%s field=%llu linked=%u images=%llu mips=%llu compressed_images=%llu compressed_bytes=%llu original_images=%llu original_bytes=%llu read_calls=%llu read_bytes=%llu decoded_bytes=%llu decode_ms=%.6f mip_ms=%.6f gpu_images=%llu gpu_mips=%llu gpu_bytes=%llu lookups=%llu hits=%llu\n",
    stage,(unsigned long long)field,unsigned(bool(pack_)),(unsigned long long)s.preloaded_images,(unsigned long long)s.preloaded_mips,
    (unsigned long long)s.compressed_images,(unsigned long long)s.compressed_bytes,(unsigned long long)s.original_images,(unsigned long long)s.original_bytes,
    (unsigned long long)s.load_read_calls,(unsigned long long)s.load_read_bytes,(unsigned long long)s.bytes_decoded,s.decode_ms,s.mip_ms,
    (unsigned long long)g.pack_created_images,(unsigned long long)g.pack_uploaded_mips,(unsigned long long)g.hd_bytes_uploaded,(unsigned long long)s.lookups,(unsigned long long)s.hits);
}
TranslationStatus translation_status() { std::lock_guard<std::mutex> lk(g_status_m); return g_translation_status; }
PspTexPackStatus psp_texpack_status() { std::lock_guard<std::mutex> lk(g_status_m); return g_status; }
void PspGraphics::set_resolver(NimbusPspGfxTextureResolver fn, void* user) { resolver_ = fn; resolver_user_ = user; }
void PspGraphics::reset() {
  if(packs_prepared_)audit_pack("reset");
  r_.reset(); resident_.clear(); pack_.reset(); translation_.reset();
  packs_prepared_ = pack_tried_ = translation_tried_ = pack_error_logged_ = cache_prepared_ = false;
  translation_index_ = nullptr; previous_base_tier_ = -1;
  aurora::gfx::ai_upscale::set_hd_pack_loaded(false);
}
void PspGraphics::clear_ai_cache() {
  if (r_) r_->clear_ai_cache();
}
void PspGraphics::prepare() {
  if (!aurora::webgpu::g_device) return;
  // AOT precompile: the renderer's constructor builds every pipeline of the PSP core (the boot set of this device); nothing later.
  if (!r_) r_ = std::make_unique<gecore::GeRenderer>(aurora::webgpu::g_device, aurora::webgpu::g_queue);
}
void PspGraphics::boot_counts(std::size_t* pipelines, std::size_t* shader_modules) const {
  *pipelines = r_ ? r_->boot_draw_pipelines() + gecore::precompile::kUtilityPipelines : 0;
  *shader_modules = r_ ? (r_->dual_source() ? 8u : 7u) : 0;
}
bool PspGraphics::prepare_translation(const char* game_id) {
  // Historical texture-overlay prototype is development evidence only. Product
  // English is semantic game text/UI; an internal component argument cannot
  // silently restore the discarded overlay architecture.
  const char* prototype=std::getenv("NIMBUS_DEV_TRANSLATION_OVERLAY");
  if(!prototype||std::string(prototype)!="1"){translation_tried_=true;std::lock_guard<std::mutex> lock(g_status_m);g_translation_status={};return true;}
  if (translation_tried_) { const char* path=std::getenv("NIMBUS_TRANSLATION_PACK"); return !path || !*path || bool(translation_); }
  translation_tried_=true;
  { std::lock_guard<std::mutex> lk(g_status_m); g_translation_status={}; }
  const char* path=std::getenv("NIMBUS_TRANSLATION_PACK");
  if (!path || !*path) return true; // Only the launcher's linked component path.
  std::string msg; translation_=TranslationPack::open(path,game_id?game_id:"",&msg,true);
  std::lock_guard<std::mutex> lk(g_status_m);
  g_translation_status.configured=true; g_translation_status.loaded=bool(translation_); g_translation_status.message=msg;
  if (translation_) { g_translation_status.source=translation_->source(); g_translation_status.target="en";
    g_translation_status.keys=translation_->keys(); g_translation_status.candidate=translation_->candidate(); }
  std::fprintf(stderr,"[translation] %s\n",msg.c_str());
  return bool(translation_);
}
uint8_t PspGraphics::psp_row_class() {
  const auto& d = aurora::webgpu::g_adapterInfo.device;
  std::string a = d.data ? std::string(d.data, d.length == WGPU_STRLEN ? std::strlen(d.data) : d.length) : std::string();
  for (auto& ch : a) ch = char(std::tolower(static_cast<unsigned char>(ch)));
  return a.find("adreno") != std::string::npos ? gecore::fastrows::kAdreno : a.find("mali") != std::string::npos ? gecore::fastrows::kMali : gecore::fastrows::kDesktop;
}
void PspGraphics::prepare(const char* game_id) {   // LOOK (2.0)
  nimbus::packs::set_game(game_id ? game_id : "");   // 2.2 per game (as Ps2Graphics::prepare): a game of kPreloadOnlyGames takes no old-route pack stage
  look_row_ = game_look(game_id); thud_row_ = game_touch_hud(game_id);   // LOOK2
  if (look_row_ && look_row_->enhanced_look && aurora::webgpu::g_device) {
    if (!r_) r_ = std::make_unique<gecore::GeRenderer>(aurora::webgpu::g_device, aurora::webgpu::g_queue);
    r_->prepare_look(); std::fprintf(stderr, "[look] %s: look profile (ki style off, bilinear present; Enhanced: arcade-racer post look), pipelines ready before play\n", game_id);
  }
  prepare();
  // FASTROWS (3.7): per-game exact-row profile, built on this load path before the boot lock.
  // Select the measured device class from Dawn's adapter name.
  // Adreno and Mali use their own rows. Other adapters use the desktop set.
  if (r_ && game_id) {
    gecore::GeRenderOptions o = r_->options();
    o.row_set = &gecore::fastrows::active_rows_for_game(game_id);
    o.row_class = psp_row_class();
    r_->set_options(o);
  }
}
bool PspGraphics::prepare_packs(const char* game_id) {
  auto after_gate = [] { std::fprintf(stderr, "[psp] PACK PRELOAD REFUSED: the whole-pack preload runs before the gate only\n"); return false; };
  if (nimbus::pipes::gate_open()) return after_gate();   // a load-path step
  // Order 3: the whole-pack preload is for NPJH50107 and, 2.3, NPHG00087 (the
  // two PSP games of kPreloadOnlyGames). Any other id returns without opening
  // a pack or setting packs_prepared_, so the four older PSP games stay on
  // main's lazy open and PACK-CACHE.
  if (!game_id || (std::strcmp(game_id, "NPJH50107") != 0 && std::strcmp(game_id, "NPHG00087") != 0)) return true;
  if (packs_prepared_) return true;
  bool gpu_started = false;
  auto fail = [&](const std::string& why) {
    if (gpu_started) { std::string completion; r_->finish_pack_preload(&completion); gpu_started=false; }
    resident_.clear();
    std::fprintf(stderr,"[psp] PACK PRELOAD FAILED: %s\n",why.c_str());
    { std::lock_guard<std::mutex> lock(g_status_m); g_status.loaded=false; g_status.message=why;
      if (g_translation_status.configured) { g_translation_status.loaded=false; g_translation_status.message=why; } }
    return false;
  };
  if (!r_) return fail("PSP GPU front end was not prepared on the load path");
  if (resolver_) return fail("external PSP texture resolvers require an explicit enumerable preload; no draw-triggered resolver is accepted");
  try {
    const char* path = std::getenv("NIMBUS_PSP_TEX_PACK");
    if(path&&std::string(path)=="none")path=nullptr;
    if (!pack_tried_) {
      pack_tried_=true; std::string message;
      if (path && *path) pack_=PspTexPack::open_from_env(&message);
      { std::lock_guard<std::mutex> lock(g_status_m); g_status={}; g_status.configured=path&&*path; g_status.tried=true; g_status.path=path?path:""; g_status.message=message; }
      if (path && *path && !pack_) return fail("linked PSP pack could not be opened: "+message);
      if (pack_) { pack_->set_async(false); pack_->set_mips(true); }
    }
    if (!prepare_translation(game_id)) return fail("linked English component could not be prepared");
    if (!pack_ && !translation_) { packs_prepared_=true;audit_pack("barrier"); return true; }
    std::string message;
    uint64_t total=0,part=0;
    if(pack_&&!pack_->preload_bytes(&total,&message))return fail(message);
    if(translation_&&(!translation_->preload_bytes(&part,&message)||UINT64_MAX-total<part))return fail(message.empty()?"compressed pack size overflow":message);
    total+=part;
    if (!r_->begin_pack_preload(&message,total)) return fail(message);
    gpu_started=true;
    auto upload = [](void* user,const char*,unsigned,const PspTexPack::Result& image,uint64_t* id,std::string* why) {
      auto* self=static_cast<PspGraphics*>(user); gecore::GeReplacement pixels,stock;
      pixels.w=image.w;pixels.h=image.h;pixels.levels=image.levels;pixels.blocks=image.blocks;pixels.block_bytes=image.block_bytes;pixels.format=image.format;pixels.alpha_max=image.alpha_max;pixels.physical_w=image.physical_w;pixels.physical_h=image.physical_h;
      if (!self->r_->preload_pack_texture(pixels,&stock,why)) return false;
      self->resident_.push_back(std::move(stock)); *id=self->resident_.size(); return true;
    };
    bool prepared = !pack_ || pack_->preload_all(upload,this,&message);
    if (prepared && translation_) prepared=translation_->preload_all(upload,this,&message);
    std::string gpu_message; const bool gpu_ready=r_->finish_pack_preload(&gpu_message); gpu_started=false;
    if (!prepared || !gpu_ready) { resident_.clear(); return fail(message + " " + gpu_message); }
    // Build the combined filename/key index while loading, even in Original.
    // The language menu then switches immutable pointers and bindings only.
    if (translation_) translation_index_=translation_->index_with(pack_.get());
    if (translation_ && !translation_index_) return fail("English texture index allocation failed");
    packs_prepared_=true;
    if (pack_) {
      { std::lock_guard<std::mutex> lock(g_status_m); g_status.loaded=true; g_status.tiers=pack_->tiers(); g_status.keys=pack_->key_count(); g_status.mips=true; g_status.async=false; g_status.message="all pack image stages completed before play"; }
      publish_status(pack_.get());
    }
    std::fprintf(stderr,"[psp] pack load barrier complete: %zu GPU images, %llu payload bytes, every tier and mip resident before play\n",resident_.size(),static_cast<unsigned long long>(total));
    audit_pack("barrier");
    return true;
  } catch (const std::exception& e) { return fail(std::string("PSP pack preload allocation/IO failure: ")+e.what()); }
  catch (...) { return fail("PSP pack preload allocation/IO failure"); }
}

bool PspGraphics::pack_failed() const {
  return !packs_prepared_ || bool(resolver_) || (r_ && r_->pack_failed());
}
void PspGraphics::predecode(PspFrame& frame) {
  static const bool off = NIMBUS_DEVENV("NIMBUS_PSP_GE_PREDECODE") && NIMBUS_DEVENV("NIMBUS_PSP_GE_PREDECODE")[0] == '0';
  if (off || !frame.ref.frame || (frame.ref.frame->flags & NGE_FRAME_REPEAT)) return;
  static const auto pool = std::make_shared<PspPredecodePool>();
  auto pre = pool->take();
  gecore::ge_predecode(frame.ref.frame, frame.ref.frame->total_bytes, *pre);
  frame.pre = std::move(pre);
}
bool PspGraphics::render(const PspFrame& f, unsigned scale, unsigned tier, unsigned outline, unsigned ink_width, bool shadows, bool ki) {
  const PspDoneSignal done_on_return{counts_done_};   // RENDER-PERF r5b: every return counts one handled frame (host back-pressure wait)
  if (!aurora::webgpu::g_device || !f.ref.frame) return false;
  if (!r_) {
    r_ = std::make_unique<gecore::GeRenderer>(aurora::webgpu::g_device, aurora::webgpu::g_queue);
    std::fprintf(stderr, "[psp] renderer lib: texture-key scheme NGE_KEYS_VERSION=%d, tree %s, texpack async/mips build 2026-11-05 (HD-LIVE-2)\n", int(NGE_KEYS_VERSION), NIMBUS_RENDERER_TREE_HASH_STR);
  }
  if (!nimbus::packs::preload_only() && !packs_prepared_ && !resolver_ && !pack_tried_) {   // shipped PSP games only: main's lazy open. NPJH50107 set packs_prepared_ at the barrier; a preload-only game never opens a pack here (per game)
    pack_tried_ = true; std::string msg;
    const char* pe = std::getenv("NIMBUS_PSP_TEX_PACK");
    if (pe && std::strcmp(pe, "none") == 0) pe = nullptr;
    if (pe && *pe) pack_ = PspTexPack::open_from_env(&msg);
    if (pe && *pe) std::fprintf(stderr, "[psp] %s\n", msg.c_str());
    if (pack_) std::fprintf(stderr, "[psp] texture pack: keys_version %d (renderer %d), manifest hash %s, root %s\n", pack_->keys_version(), int(NGE_KEYS_VERSION), pack_->manifest_hash().c_str(), pack_->root().c_str());
    if (pack_) {
      const char* sy = NIMBUS_DEVENV("NIMBUS_PSP_TEX_SYNC"); const char* mp = NIMBUS_DEVENV("NIMBUS_PSP_TEX_MIPS");
      pack_->set_mips(!(mp && mp[0] == '0')); pack_->set_async(!(sy && sy[0] && sy[0] != '0'));
    }
    std::lock_guard<std::mutex> lk(g_status_m);
    g_status.configured = pe && *pe; g_status.tried = true; g_status.loaded = bool(pack_); g_status.path = pe ? pe : ""; g_status.message = msg;
    if (pack_) { g_status.tiers = pack_->tiers(); g_status.keys = pack_->key_count(); g_status.async = pack_->async(); g_status.mips = true; }
  }
  const bool english = text_language_ == 1 && bool(translation_);
  const NgeTexKeyIndex* kidx = nullptr;
  if (packs_prepared_ && !resolver_) {
    kidx = english ? translation_index_ : pack_ ? pack_->index() : nullptr;
    g_adapter = {};
    g_adapter.pack = pack_.get();
    g_adapter.translation = english ? translation_.get() : nullptr;
    g_adapter.base_tier = tier;
    g_adapter.resident = &resident_;
  } else {
    NimbusPspGfxTextureResolver rfn = resolver_; void* ruser = resolver_user_;
    if (!rfn && pack_) { rfn = PspTexPack::resolver_cb; ruser = pack_.get(); kidx = pack_->index(); }
    g_adapter = {};
    g_adapter.pack = (pack_ && !resolver_) ? pack_.get() : nullptr;
    g_adapter.fn = rfn;
    g_adapter.user = ruser;
  }
  gecore::GeRenderOptions o = r_->options();
  o.text_runs = english ? translation_->text_runs() : nullptr;
  o.retain_translation_sources = bool(translation_);
  { static const bool nearest = [] { const char* e = NIMBUS_DEVENV("NIMBUS_PSP_NEAREST_PRESENT"); return e && e[0] == '1'; }(); o.linear_present = !nearest; }
  o.scale = std::clamp(scale, 1u, 8u); o.tier = english ? std::max(1u, tier) : tier; o.outline_scale = std::min(outline, 8u); o.ink_width = std::clamp(ink_width, 1u, 8u); o.shadow_enhanced = shadows; o.ki_style = ki;
  if (look_row_) {   // LOOK (2.0): Remastered and Enhanced: no ki styling, bilinear present; Enhanced: the post look (speed: dev stub NIMBUS_LOOK_KMH until the host hook exists)
    static const float dev_kmh = [] { const char* e = NIMBUS_DEVENV("NIMBUS_LOOK_KMH"); return e && *e ? float(std::atof(e)) : -1.f; }();   // dev override only
    const float kmh = dev_kmh >= 0.f ? dev_kmh : (race_driving_ == 1 ? race_kmh_ : 0.f);   // LOOK2: the real speed, only while the player drives (0 in menus, replays, results, TIME'S UP)
    o.ki_style = (look_row_->ki_off && look_level_ >= 1) ? false : ki;
    o.look = (look_level_ >= 2 && look_row_->enhanced_look) ? game_look_params(*look_row_, look_strength_, look_lite_, kmh, race_top_) : gecore::GeLookParams{};
    { static const bool keep_fb = NIMBUS_DEVENV("NIMBUS_LOOK_KEEP_FEEDBACK") != nullptr; if (keep_fb) o.look.drop_feedback = false; }   // LOOK3 dev override only (A/B, digest proof)
#ifndef NIMBUS_FINAL_RELEASE   // 2.2 NOPROF: the look line every 600 frames: dev / test renderers only
    { static unsigned n = 0; if (o.look.on && (n++ % 600) == 0) std::fprintf(stderr, "[look] speed blur: driving %d kmh %.1f top %.1f -> amount %.3f%s; nitrous feedback draws dropped so far %llu\n", race_driving_, race_kmh_, race_top_, o.look.speed, dev_kmh >= 0.f ? " (NIMBUS_LOOK_KMH override)" : "", (unsigned long long)r_->look_stat(4)); }   // LOOK2: log only
#endif
  }
  {   // LOOK2: touch HUD (renderer side): the game's HUD art hidden / the map relocated while the touch layer asks for it
    static const int dev_on = [] { const char* e = NIMBUS_DEVENV("NIMBUS_TOUCH_HUD"); return e && *e ? std::atoi(e) : -1; }();   // dev override only (1 = the T1 plan with every value proven)
    gecore::GeTouchHudParams T;
    if (thud_row_ && dev_on > 0) T = game_touch_hud_params(*thud_row_, game_touch_hud_dev_plan());
    else if (thud_row_ && dev_on < 0 && touch_hud_ != 0 && thud_plan_.active) T = game_touch_hud_params(*thud_row_, thud_plan_);
    o.touch_hud = T;
  }
  /* OUTLINE: ink-outline chain at min(outline, scale); 0 = the game's 1x mask */
  if (!nimbus::packs::preload_only() && pack_ && !resolver_ && tier && !cache_prepared_ && !packs_prepared_) {   // (per game: never for a preload-only game) PACK-CACHE: main's block, shipped PSP games only. NPJH50107 already uploaded at the barrier and must not decode the tier again.
    cache_prepared_ = true; const auto c0 = std::chrono::steady_clock::now();
    /* FIX17: non-blocking by default (background build, async stand-in decodes meanwhile); NIMBUS_PSP_TEX_CACHE_BLOCK=1 or NIMBUS_PSP_TEX_SYNC=1 keeps the old blocking prepare */
    const char* blk = NIMBUS_DEVENV("NIMBUS_PSP_TEX_CACHE_BLOCK"); const bool block = (blk && blk[0] == '1') || !pack_->async();
    const bool ok = block ? pack_->cache_prepare(tier) : pack_->cache_begin(tier);
    std::fprintf(stderr, "[psp] texture cache: %s for tier %u (%.1f s)\n", ok ? "READY (mapped)" : block ? "NOT available (run-time decode)" : "building in the background (stand-in decode meanwhile)", tier, std::chrono::duration<double>(std::chrono::steady_clock::now() - c0).count());
  }
  // tier 0 = Classic / pack off: no replacement (the live hooks already turn Auto into the internal scale)
  if (english && previous_base_tier_ >= 0 && unsigned(previous_base_tier_) != tier) {
    auto clear=r_->options(); clear.resolver=nullptr; r_->set_options(clear);
  }
  previous_base_tier_=int(tier);
  o.resolver = (pack_ || english) ? adapt : nullptr; o.resolver_user = &g_adapter; o.key_index = kidx;
  // Live AI upscaling: hard-locked OFF whenever any HD texture pack or resolver is loaded.
  const bool hd_pack = bool(pack_) || bool(resolver_);
  aurora::gfx::ai_upscale::set_hd_pack_loaded(hd_pack);
  const auto ai_m = hd_pack ? aurora::gfx::ai_upscale::AiMode::Off : aurora::gfx::ai_upscale::effective_mode();
  o.ai = {};
  if (ai_m != aurora::gfx::ai_upscale::AiMode::Off) {
    o.ai.mode = uint8_t(ai_m);
    o.ai.max_dim = aurora::gfx::ai_upscale::max_dim(ai_m);
    o.ai.max_pixels = aurora::gfx::ai_upscale::max_pixels(ai_m);
    o.ai.upload_budget = aurora::gfx::ai_upscale::frame_budget(ai_m);
    o.ai.upload_bytes_budget = 4ull << 20;
    o.ai.enqueue = &psp_ai_enqueue;
    o.ai.poll = &psp_ai_poll;
    o.ai.cancel = &psp_ai_cancel;
    o.ai.user = this;
  }
  if (o.text_runs != r_->options().text_runs || o.retain_translation_sources != r_->options().retain_translation_sources || o.scale != r_->options().scale || o.tier != r_->options().tier || o.resolver != r_->options().resolver || o.key_index != r_->options().key_index || o.outline_scale != r_->options().outline_scale || o.shadow_enhanced != r_->options().shadow_enhanced || o.ki_style != r_->options().ki_style || o.ink_width != r_->options().ink_width
      || o.linear_present != r_->options().linear_present || !gecore::same_look(o.look, r_->options().look) || !gecore::same_touch_hud(o.touch_hud, r_->options().touch_hud)
      || o.ai.mode != r_->options().ai.mode || o.ai.enqueue != r_->options().ai.enqueue) r_->set_options(o);   // LOOK: + look / present / live AI
  const bool ok = r_->render(f.ref.frame, f.ref.frame->total_bytes, f.pre.get());
  // FIX17 (netplay READY): ready once a frame was rendered. AOT precompile: every pipeline exists since prepare(): there is no warm list to drain.
  if (!g_ready.load(std::memory_order_relaxed)) g_ready.store(1, std::memory_order_release);
  if (pack_ && (r_->stats().frames % 30) == 0) publish_status(pack_.get());
  if (translation_ && (r_->stats().frames % 30) == 0) { std::lock_guard<std::mutex> lk(g_status_m); g_translation_status.hits=translation_->hits(); }
  if(r_->stats().frames==1||r_->stats().frames%300==0)audit_pack("play",f.ref.frame->field);
  return ok;
}
aurora::webgpu::TextureWithSampler PspGraphics::picture() const {
  if (!r_ || !r_->picture()) return {};
  const float* c = r_->picture_crop();   // LOOK (2.0): a look picture is cropped at the present
  return {.texture = r_->picture(), .view = r_->picture_view(), .size = {r_->picture_width(), r_->picture_height(), 1}, .format = wgpu::TextureFormat::RGBA8Unorm, .sampler = r_->picture_sampler(), .crop = {c[0], c[1], c[2], c[3]}};
}
bool PspGraphics::read(std::vector<uint8_t>* rgba, unsigned* w, unsigned* h) {
  if (!r_ || !r_->picture()) return false;
  return r_->read_picture(aurora::webgpu::g_instance, rgba, w, h);
}
void PspGraphics::stats(NimbusPspGfxStats* o) const {
  if (!r_ || !o) return;
  const auto& s = r_->stats(); const auto& a = s.approx;
  *o = NimbusPspGfxStats{s.frames, s.draws, s.draws_skipped, s.clears, s.transfers, s.transfers_gpu, s.texture_uploads, s.texture_cache_hits, s.replacements,
    s.rtt_binds, s.rtt_snapshots, s.pipelines, s.passes, s.unsupported_records, s.invalid_frames, s.display_without_target,
    a.blend_abs + a.blend_double + a.blend_two_fix + a.logic_op + a.pixel_mask_partial + a.texture_missing + a.rtt_format + a.transfer_no_bytes + a.patches, s.cpu_ms_last};
}
// DEMO-4VIEW (2026-11-06): env-gated recording aids (see psp_graphics.hpp). Unset variables = no effect.
bool psp_demo_look_classic(uint64_t field, bool menu_classic) {
  static int init = 0; static std::vector<std::pair<uint64_t, bool>> sched;
  if (!init) { init = 1; if (const char* e = NIMBUS_DEVENV("NIMBUS_PSP_LOOK_SCHEDULE"); e && *e) {
      for (const char* p = e; *p; ) { char* q; const uint64_t f = std::strtoull(p, &q, 10); if (q == p || *q != '=') break; const char c = q[1]; if (c != 'C' && c != 'R') break;
        sched.emplace_back(f, c == 'C'); p = q + 2; if (*p == ',') p++; }
      std::sort(sched.begin(), sched.end()); std::fprintf(stderr, "[psp] DEMO look schedule: %zu entries\n", sched.size()); } }
  bool c = menu_classic; for (const auto& s : sched) { if (s.first > field) break; c = s.second; }
  // NIMBUS_PSP_LOOK_FILE: first byte C or R, re-read every 250 ms (wall clock; consoles in game-frame lockstep switch together). Missing/other = no override.
  static const char* lf = NIMBUS_DEVENV("NIMBUS_PSP_LOOK_FILE"); static int fl = -1; static auto next = std::chrono::steady_clock::time_point{};
  if (lf && *lf) { const auto now = std::chrono::steady_clock::now();
    if (now >= next) { next = now + std::chrono::milliseconds(250); int v = -1; if (FILE* f = std::fopen(lf, "rb")) { const int ch = std::fgetc(f); std::fclose(f); v = ch == 'C' ? 1 : ch == 'R' ? 0 : -1; }
      if (v != fl) { fl = v; std::fprintf(stderr, "[psp] DEMO look file -> %s at field %llu\n", v == 1 ? "Classic" : v == 0 ? "Remastered" : "menu", (unsigned long long)field); } }
    if (fl >= 0) c = fl == 1; }
  return c;
}
void psp_demo_capture(PspGraphics& g, uint64_t field) {
  static int init = 0; static uint64_t from = 0, to = 0, next = 0; static unsigned ow = 0, oh = 0; static FILE* out = nullptr; static std::vector<uint8_t> last, src;
  if (!init) { init = 1; if (const char* e = NIMBUS_DEVENV("NIMBUS_PSP_CAPTURE"); e && *e) {
      unsigned long long a = 0, b = 0; int n = 0; if (std::sscanf(e, "%llu-%llu:%ux%u:%n", &a, &b, &ow, &oh, &n) == 4 && n > 0 && a <= b && ow && oh) {
        from = a; to = b; next = a; out = std::fopen(e + n, "wb"); last.assign(size_t(ow) * oh * 3, 0); }
      std::fprintf(stderr, "[psp] DEMO capture %s: fields %llu-%llu %ux%u\n", out ? "on" : "FAILED", (unsigned long long)from, (unsigned long long)to, ow, oh); } }
  if (!out || field < from || field < next) return;   // field < next: that field was already written (one picture per field)
  const uint64_t upto = std::min(field, to + 1);   // fields next..upto-1 repeat the previous picture (gaps / repeat fields not handed over)
  for (; next < upto; next++) std::fwrite(last.data(), 1, last.size(), out);
  if (field > to) { std::fclose(out); out = nullptr; std::fprintf(stderr, "[psp] DEMO capture closed at field %llu\n", (unsigned long long)field); return; }
  unsigned w = 0, h = 0;
  if (g.read(&src, &w, &h) && w && h) {   // box filter down, nearest up, to the fixed output size (the picture size changes with the look)
    for (unsigned y = 0; y < oh; y++) { const unsigned y0 = unsigned(uint64_t(y) * h / oh), y1 = std::max(y0 + 1, unsigned(uint64_t(y + 1) * h / oh));
      for (unsigned x = 0; x < ow; x++) { const unsigned x0 = unsigned(uint64_t(x) * w / ow), x1 = std::max(x0 + 1, unsigned(uint64_t(x + 1) * w / ow));
        unsigned s[3] = {0, 0, 0}, cnt = 0;
        for (unsigned yy = y0; yy < y1; yy++) for (unsigned xx = x0; xx < x1; xx++) { const uint8_t* p = &src[(size_t(yy) * w + xx) * 4]; s[0] += p[0]; s[1] += p[1]; s[2] += p[2]; cnt++; }
        uint8_t* d = &last[(size_t(y) * ow + x) * 3]; d[0] = uint8_t(s[0] / cnt); d[1] = uint8_t(s[1] / cnt); d[2] = uint8_t(s[2] / cnt); } } }
  std::fwrite(last.data(), 1, last.size(), out); next = field + 1;
  if (field == to) { std::fclose(out); out = nullptr; std::fprintf(stderr, "[psp] DEMO capture closed at field %llu\n", (unsigned long long)field); }
}
}  // namespace nimbus::sagas

// RENDER-PERF r5b: blocks until at least `target` PSP frames have been handled by the GX thread or `timeout_us` passed; returns the
// count. Exported through the sagas_gx_* wildcard of renderer_exports_psp.map (Windows: needs a line in renderer_exports_psp.def;
// without the symbol the host keeps polling). timeout_us == 0: no wait, just the count.
extern "C" __attribute__((visibility("default"))) unsigned long long sagas_gx_psp_wait_rendered(unsigned long long target, unsigned timeout_us) {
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

// FIX17 (1.8) renderer-ready barrier: 1 once the renderer has handled a frame and re-created its whole pipeline warm list (the netplay start waits for it
// on every peer). Exported through the sagas_gx_* wildcard (Linux/Android); Windows needs the line in renderer_exports_psp.def.
// AOT precompile (plan step 3): the PSP core's entries in the registry (include/nimbus/precompile_registry.hpp).
namespace nimbus::gecore::precompile {
void build_boot_set(void* front_end) { auto* a = static_cast<nimbus::sagas::PspBootArgs*>(front_end); a->gfx->prepare(a->game_id); }
void boot_counts(void* front_end, std::size_t* pipelines, std::size_t* shader_modules) { static_cast<nimbus::sagas::PspBootArgs*>(front_end)->gfx->boot_counts(pipelines, shader_modules); }
}  // namespace nimbus::gecore::precompile
extern "C" __attribute__((visibility("default"))) int sagas_gx_psp_ready(void) { return nimbus::sagas::g_ready.load(std::memory_order_acquire); }
extern "C" __attribute__((visibility("default"))) void sagas_gx_psp_hold(int on) { nimbus::sagas::g_hold.store(on, std::memory_order_release); }
