// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// Standalone nimbus_ps2_gfx_* API (ps2_graphics.h part 2): no Aurora dependency; part of nimbus_gscore.
#include <cstdlib>
#include <memory>
#include "gscore/gs_precompile.hpp"
#include "gscore/gs_renderer.hpp"
#include "ps2_graphics.h"

struct NimbusPs2Gfx { std::unique_ptr<nimbus::gscore::GsRenderer> r; };
extern "C" NimbusPs2Gfx* nimbus_ps2_gfx_create(void* dev, void* queue) {
  if (!dev || !queue) return nullptr;
  auto* g = new NimbusPs2Gfx;
  const char* gid = std::getenv("NIMBUS_GAME_ID");   // 2.1: the game's shader texts are chosen when the renderer is built (gs_precompile.hpp game_gs21)
  g->r = std::make_unique<nimbus::gscore::GsRenderer>(wgpu::Device(static_cast<WGPUDevice>(dev)), wgpu::Queue(static_cast<WGPUQueue>(queue)), nimbus::gscore::precompile::game_gs21(gid ? gid : ""));
  return g;
}
extern "C" void nimbus_ps2_gfx_destroy(NimbusPs2Gfx* g) { delete g; }
extern "C" void nimbus_ps2_gfx_configure(NimbusPs2Gfx* g, const NimbusPs2GfxConfig* c) {
  if (!g || !c) return; auto o = g->r->options(); o.scale = c->scale ? c->scale : 1; o.tier = c->tier;
  o.path = (c->flags & NIMBUS_PS2_GFX_SOFT) ? nimbus::gscore::GsPath::Soft : nimbus::gscore::GsPath::Hw;
  // The standalone API has no game argument: a registered NIMBUS_GAME_ID gives that game's stencil rule (gs_precompile.hpp kGameChoices);
  // otherwise GsRenderer::set_options uses GSCORE_STENCIL_RULE if set, else Keep (also when the host never calls configure).
  if (const char* gid = std::getenv("NIMBUS_GAME_ID")) if (const auto* ch = nimbus::gscore::precompile::game_choice(gid)) { o.stencil_rule = ch->stencil; o.gs21 = nimbus::gscore::precompile::game_gs21(gid); }
  g->r->set_options(o);
}
extern "C" void nimbus_ps2_gfx_set_texture_resolver(NimbusPs2Gfx*, NimbusPs2GfxTextureResolver, void*) {}
extern "C" int nimbus_ps2_gfx_frame(NimbusPs2Gfx* g, const NimbusGsFrameRef* ref) {
  if (!ref || !ref->frame) return 0;
  const int ok = g && g->r->render(ref->frame, ref->frame->total_bytes) ? 1 : 0;
  if (ref->release) ref->release(ref->user, ref->frame);
  return ok;
}
extern "C" void* nimbus_ps2_gfx_picture(NimbusPs2Gfx* g, uint32_t* w, uint32_t* h) {
  if (!g || !g->r->picture()) return nullptr; if (w) *w = g->r->picture_width(); if (h) *h = g->r->picture_height(); return g->r->picture().Get();
}
extern "C" void nimbus_ps2_gfx_stats(const NimbusPs2Gfx* g, NimbusPs2GfxStats* o) {
  if (!g || !o) return; const auto& s = g->r->stats(); const auto& c = s.core;
  *o = NimbusPs2GfxStats{s.frames, c.draws, c.draws_skipped, c.prims, c.pixels, c.transfers, c.transfer_bytes, c.clut_loads, c.textures, c.unsupported_records,
    s.invalid_frames, s.repeats, s.presented, c.mipmap_ignored + c.dither_ignored + c.aa1_ignored + c.z32_precision + c.pmode_both + c.transfer_psm_mismatch, c.skipped_total(), 0, s.cpu_ms_last};
}
