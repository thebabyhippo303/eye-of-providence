// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// Standalone C API of the PSP GE renderer (psp_graphics.h, part 2). No Aurora dependency: any WebGPU device works.
#include <algorithm>
#include <memory>
#include <map>
#include <set>
#include <string>
#include <cstdio>
#include "gecore/ge_renderer.hpp"
#include "gecore/ge_pack_keys.hpp"
#include "psp_graphics.h"

namespace {
struct ResolverAdapter { NimbusPspGfxTextureResolver fn = nullptr; void* user = nullptr; std::map<std::pair<unsigned,std::string>,nimbus::gecore::GeReplacement> stock; std::set<unsigned> tiers; };
bool adapt(void* user, const char* key, unsigned tier, nimbus::gecore::GeReplacement* out) {
  auto* a = static_cast<ResolverAdapter*>(user); if (!a || !key || !out) return false;
  const unsigned chosen=nimbus::gecore::ge_pack_pick_tier(a->tiers,tier); if(!chosen)return false;
  auto image=a->stock.find({chosen,key});
  if(image==a->stock.end()) {
    const auto plain=nimbus::gecore::ge_pack_strip_clut(key);
    if(!plain.empty())image=a->stock.find({chosen,plain});
  }
  if(image==a->stock.end())return false;
  *out=image->second; return true;
}
}  // namespace

struct NimbusPspGfx {
  std::unique_ptr<nimbus::gecore::GeRenderer> r; ResolverAdapter resolver; nimbus::gecore::GeRenderOptions opt;
  bool preload_active=false, play_started=false, failed=false;
};

extern "C" {
NimbusPspGfx* nimbus_psp_gfx_create(void* device, void* queue) {
  if (!device || !queue) return nullptr;
  try {
    auto* g = new NimbusPspGfx;
    wgpu::Device d(static_cast<WGPUDevice>(device)); wgpu::Queue q(static_cast<WGPUQueue>(queue));   // the C++ wrappers add a reference
    g->r = std::make_unique<nimbus::gecore::GeRenderer>(d, q);
    return g;
  } catch (...) { return nullptr; }
}
void nimbus_psp_gfx_destroy(NimbusPspGfx* g) { delete g; }
void nimbus_psp_gfx_configure(NimbusPspGfx* g, const NimbusPspGfxConfig* c) {
  if (!g || !c) return;
  g->opt.scale = std::clamp(c->scale, 1u, 8u); g->opt.tier = c->tier; g->opt.persistent_rtt = !(c->flags & NIMBUS_PSP_GFX_NO_PERSISTENT_RTT);
  g->opt.resolver = (g->resolver.fn || !g->resolver.stock.empty()) ? adapt : nullptr; g->opt.resolver_user = &g->resolver; g->r->set_options(g->opt);
}
void nimbus_psp_gfx_set_texture_resolver(NimbusPspGfx* g, NimbusPspGfxTextureResolver fn, void* user) {
  if (!g) return;
  if (g->play_started || g->preload_active) { g->failed=true; std::fprintf(stderr,"PSP pack resolver changed after play began\n"); return; }
  g->resolver = {fn, user}; g->opt.resolver = fn ? adapt : nullptr; g->opt.resolver_user = &g->resolver; g->r->set_options(g->opt);
}
int nimbus_psp_gfx_preload_begin(NimbusPspGfx* g) {
  if(!g || g->play_started || g->preload_active || g->failed)return 0;
  std::string why; g->preload_active=g->r->begin_pack_preload(&why);
  if(!g->preload_active){g->failed=true;std::fprintf(stderr,"PSP pack preload failed: %s\n",why.c_str());}
  return g->preload_active?1:0;
}
int nimbus_psp_gfx_preload_texture(NimbusPspGfx* g,const char*,uint32_t,const uint8_t*,uint32_t,uint32_t,uint32_t) {
  if(g)g->failed=true;
  std::fprintf(stderr,"PSP runtime RGBA pack input is refused; provide offline BC7/ASTC full-mip DDS via preload_dds\n");return 0;
}
int nimbus_psp_gfx_preload_dds(NimbusPspGfx* g,const char* key,uint32_t tier,const uint8_t* dds,size_t size) {
  if(!g||!g->preload_active||g->play_started||g->failed||!key||!tier)return 0;
  nimbus::gecore::PackDdsInfo i;std::string why;
  if(!nimbus::gecore::parse_pack_dds_header(dds,size,size,&i,&why)){g->failed=true;std::fprintf(stderr,"PSP pack preload failed: %s\n",why.c_str());return 0;}
  nimbus::gecore::GeReplacement image,stock;image.w=i.logical_w;image.h=i.logical_h;image.physical_w=i.w;image.physical_h=i.h;image.levels=i.levels;image.blocks=dds+148;image.block_bytes=i.bytes;image.format=i.format;image.alpha_max=i.alpha_max;
  if(!g->r->preload_pack_texture(image,&stock,&why)){g->failed=true;std::fprintf(stderr,"PSP pack preload failed: %s\n",why.c_str());return 0;}
  g->resolver.stock[{tier,key}]=std::move(stock);g->resolver.tiers.insert(tier);return 1;
}
int nimbus_psp_gfx_preload_end(NimbusPspGfx* g) {
  if(!g || !g->preload_active)return 0;
  std::string why;const bool ready=g->r->finish_pack_preload(&why);g->preload_active=false;
  if(!ready || g->failed || (g->resolver.fn && g->resolver.stock.empty())){g->failed=true;std::fprintf(stderr,"PSP pack preload failed: %s\n",why.c_str());return 0;}
  g->opt.resolver=g->resolver.stock.empty()?nullptr:adapt;g->opt.resolver_user=&g->resolver;g->r->set_options(g->opt);return 1;
}
int nimbus_psp_gfx_frame(NimbusPspGfx* g, const NimbusGeFrameRef* ref) {
  if (!ref) return 0;
  int ok = 0;
  if (g && !g->failed && !g->preload_active && ref->frame) { g->play_started=true; try { ok = g->r->render(ref->frame, ref->frame->total_bytes) ? 1 : 0; } catch (...) { ok = 0; } }
  nimbus_ge_frame_ref_release(ref);   /* FIXB3C F14: release == NULL = malloc frame, was leaked (file is not compiled: COMPILED_FILES_PSP.txt) */
  return ok;
}
void* nimbus_psp_gfx_picture(NimbusPspGfx* g, uint32_t* w, uint32_t* h) {
  if (!g || !g->r->picture()) { if (w) *w = 0; if (h) *h = 0; return nullptr; }
  if (w) *w = g->r->picture_width(); if (h) *h = g->r->picture_height();
  return g->r->picture().Get();
}
void nimbus_psp_gfx_stats(const NimbusPspGfx* g, NimbusPspGfxStats* o) {
  if (!g || !o) return;
  const auto& s = g->r->stats(); const auto& a = s.approx;
  *o = NimbusPspGfxStats{s.frames, s.draws, s.draws_skipped, s.clears, s.transfers, s.transfers_gpu, s.texture_uploads, s.texture_cache_hits, s.replacements,
    s.rtt_binds, s.rtt_snapshots, s.pipelines, s.passes, s.unsupported_records, s.invalid_frames, s.display_without_target,
    a.blend_abs + a.blend_double + a.blend_two_fix + a.logic_op + a.pixel_mask_partial + a.texture_missing + a.rtt_format + a.transfer_no_bytes + a.patches, s.cpu_ms_last};
}
uint64_t nimbus_psp_gfx_batch_digest(const NimbusGeFrameHeader* f) { return f ? nimbus::gecore::ge_batch_digest(f, f->total_bytes) : 0; }
}
