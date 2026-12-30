// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// PS2 frame job and GX-thread glue for the live renderer (lane GS). Used by live_graphics.cpp through ps2_graphics_hooks.hpp only
// when the renderer is built with NIMBUS_ENABLE_PS2_GS=ON. Mirrors psp_graphics.hpp.
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <chrono>
#include <deque>
#include <memory>
#include <mutex>
#include <vector>
#include "ps2_graphics.h"
#include "gscore/gs_renderer.hpp"
#include "webgpu/gpu.hpp"

namespace nimbus::sagas {
// A queued frame: owns the producer's reference; the bytes go back to the host (release) when the last holder drops it.
struct Ps2Frame {
  NimbusGsFrameRef ref{};
  int64_t arrive_ns = 0;   // 2.4: when the host handed it over (CLOCK_MONOTONIC; present_schedule.hpp)
  explicit Ps2Frame(const NimbusGsFrameRef& r) : ref(r) {}
  ~Ps2Frame() { if (ref.release) ref.release(ref.user, ref.frame); }
  Ps2Frame(const Ps2Frame&) = delete;
  Ps2Frame& operator=(const Ps2Frame&) = delete;
};
struct Ps2FrameJob { std::shared_ptr<Ps2Frame> frame; };

// Host-side picture grab: armed on the host thread, served on the GX thread right after the next frame renders. Output only.
struct Ps2Grab {
  std::mutex m; std::condition_variable cv; int state = 0;   // 0 idle, 1 armed, 2 ready, 3 failed
  std::vector<uint8_t> rgba; unsigned w = 0, h = 0;
  NimbusPs2GfxStats stats{}; uint64_t rendered = 0;
};

// GX-thread owner of gscore in the live process (aurora::webgpu::g_device / g_queue).
class Ps2Graphics {
 public:
  Ps2Graphics();
  ~Ps2Graphics();
  bool render(const Ps2Frame&, unsigned scale, unsigned tier);
  void preload_pack();   // the compressed pack, whole, on the loading screen (pre_gate), before the gate opens
  aurora::webgpu::TextureWithSampler picture() const;
  void set_resolver(NimbusPs2GfxTextureResolver, void* user);
  // The performance options selected by the player (settings menu,
  // default all off = the exact picture) and which of them the running game has (gs_precompile.hpp kPerf*: 1 native glow,
  // 4 over-bright blends by hardware, 8 low alpha test dropped; "every other frame" was removed on the). Read every frame (ps2_graphics_hooks.hpp).
  void set_perf_options(bool native_glow, bool fast_bright, bool fast_cutout) { perf_options_ = (native_glow ? 1u : 0u) | (fast_bright ? 4u : 0u) | (fast_cutout ? 8u : 0u); }
  unsigned perf_options_available() const;
  void set_depth_blur(bool on) { depth_blur_ = on; }   // 2.1 (Budokai Tenkaichi 3, F1 "Distance blur", default off): the game's blur of distant things
  void reset();
  void clear_ai_cache();
  // 2.0 GS B3: before play (the pipeline gate): create the GS renderer and build its prewarm keys and whole warm list on the creation pool.
  // game_id: the PS2 game of this session. Its own choices (gscore/gs_precompile.hpp kGameChoices: the stencil rule) go to the core with
  // every frame; an id without a row aborts (there is no default).
  void prepare(const char* game_id);   // AOT precompile: builds the PS2 core's whole boot pipeline set (before the lock)
  void boot_counts(std::size_t* pipelines, std::size_t* shader_modules) const;   // what prepare() built on this device
  bool new_picture();   // 2.1 (the HUD shows actual fps on every game): the renderer drew something since the last call (a repeated field did not)
  bool read(std::vector<uint8_t>* rgba, unsigned* w, unsigned* h);
  void stats(NimbusPs2GfxStats* out) const;
  bool pack_loaded() const { return resolver_ || pack_ || pre_ok_; }
  uint64_t pack_replaced() const;   // unique textures replaced from the HD pack so far (the settings summary)
  uint64_t pack_keys() const;
 private:
  std::unique_ptr<gscore::GsRenderer> r_;
  NimbusPs2GfxTextureResolver resolver_ = nullptr; void* resolver_user_ = nullptr;
  // HD pack (GS step 3): NIMBUS_PS2_TEX_PACK = <root> with Nx tier folders of tex1_{W}x{H}_{payload}[_{clut}]_{psm}.png|webp + manifest.json
  // (keys_version 2); same loader as the PSP packs (async decode on workers, derived cache file per tier).
  std::unique_ptr<class PspTexPack> pack_; bool pack_tried_ = false, cache_started_ = false, pre_ok_ = false, pre_tried_ = false; int pre_state_ = 0;   /* pre_ok_ (2.2): a compressed pack, resident in the renderer */
  gscore::StencilRule stencil_rule_ = gscore::StencilRule::Unset;   // the game's choice (prepare); Unset = no game yet: the core draws no frame
  uint32_t gs21_ = 0;   // 2.1: the behaviours the game opts into (gs_precompile.hpp kGs21*; prepare)
  bool depth_blur_ = false; uint32_t perf_options_ = 0;
  uint64_t drawn_seen_ = 0;   // 2.1: the renderer's draw count at the last new_picture() (HUD FPS)
};
// What nimbus::precompile::build_boot_set_for hands the PS2 builder: the front end and the game id (as PspBootArgs).
struct Ps2BootArgs { Ps2Graphics* gfx; const char* game_id; };
void ps2_stats_from(const gscore::GsRenderStats& s, NimbusPs2GfxStats* o);
// PS2-only pad bits for port `port` (L2 0x2000, R2 0x4000, L3 0x8000, R3 0x0080); renderer thread.
}  // namespace nimbus::sagas
