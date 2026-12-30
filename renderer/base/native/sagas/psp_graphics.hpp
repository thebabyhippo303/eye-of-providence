// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// PSP frame job and compositor glue for the live renderer (lane GECORE, ADR-2 decision 3). Used by live_graphics.cpp
// through psp_graphics_hooks.hpp only when the renderer is built with NIMBUS_ENABLE_PSP_GE=ON.
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>
#include "psp_graphics.h"
#include "psp_grab_request.hpp"
#include "gecore/ge_renderer.hpp"
#include "webgpu/gpu.hpp"
#include "touch_hud_plan.hpp"   // LOOK2: TOUCH's plan

namespace nimbus::gecore { class GeRenderer; }
namespace nimbus::sagas {
// A queued frame: owns the producer's reference; the bytes go back to the host (release) when the last holder drops it.
struct PspFrame {
  NimbusGeFrameRef ref{};
  std::shared_ptr<gecore::GePreFrame> pre;   // PERF: vertex fetch done on the decode thread (nullptr = decode on the GX thread)
  explicit PspFrame(const NimbusGeFrameRef& r) : ref(r) {}
  ~PspFrame() { if (ref.release) ref.release(ref.user, ref.frame); }
  PspFrame(const PspFrame&) = delete;
  PspFrame& operator=(const PspFrame&) = delete;
};
struct PspFrameJob { std::shared_ptr<PspFrame> frame; };

// Host-side picture grab: optionally bound to an exact console field, served on
// the GX thread and read by the host. Output only; nothing feeds back to the guest.
struct PspGrab : PspGrabRequest {
  std::mutex m; std::condition_variable cv;
  std::vector<uint8_t> rgba; unsigned w = 0, h = 0;
  NimbusPspGfxStats stats{}; uint64_t rendered = 0;          // updated after every rendered frame
};

class PspTexPack;   // HD-RUNTIME: psp_texpack.h
class TranslationPack;

// GX-thread of the GE renderer in the live process (aurora::webgpu::g_device / g_queue).
class PspGraphics {
 public:
  PspGraphics();
  ~PspGraphics();
  // Renders the frame at the given scale/tier; false = invalid frame (counted, previous picture kept).
  // outline: OUTLINE scale cap of the ink-outline chain (GeRenderOptions::outline_scale; 0 = original 1x mask).
  bool render(const PspFrame&, unsigned scale, unsigned tier, unsigned outline = 0, unsigned ink_width = 2, bool shadows = true, bool ki = true);
  // PERF: called on the decode thread before the job is queued; fills frame.pre (NIMBUS_PSP_GE_PREDECODE=0 disables).
  static void predecode(PspFrame& frame);
  // The picture for aurora::webgpu::set_present_override (texture == nullptr before the first displayed frame).
  aurora::webgpu::TextureWithSampler picture() const;
  void set_resolver(NimbusPspGfxTextureResolver, void* user);
  // 2.2 LOCALPLAY: false for console 2's renderer of a one-window LOCAL 2 PLAYERS session (its frames are not counted for this host's back-pressure wait)
  void set_counts_done(bool v) { counts_done_ = v; }
  void reset();
  void clear_ai_cache();
  void set_text_language(int language) { text_language_ = language == 1 ? 1 : 0; }
  // AOT precompile (plan step 3): before play: create the GE renderer, whose constructor builds EVERY pipeline of the PSP core (the boot
  // set). Nothing is created after it (nimbus::pipes::lock()). Reached through nimbus::precompile::build_boot_set_for(Console::PSP, game id, PspBootArgs).
  void prepare();
  static uint8_t psp_row_class();   // 2.2 (MERGE lane B1): the FASTROWS device class from the adapter (adreno / mali / desktop)
  void prepare(const char* game_id);   // LOOK (2.0): also the game's look profile (game_looks.hpp)
  // Called only by the explicit loading barrier, never from render(). Every
  // linked HD/English image, including every tier/mip, enters GPU stock here.
  bool prepare_packs(const char* game_id);
  bool pack_failed() const;
  // What the boot set of this device holds (pipelines incl. the 12 utility ones, shader modules); 0, 0 before prepare().
  void boot_counts(std::size_t* pipelines, std::size_t* shader_modules) const;
  // LOOK (2.0): the look for the next frames: level 0 Classic, 1 Remastered, 2 Enhanced; strength set 1/2/3 (2 ships); lite: device fallbacks.
  void set_look(int level, int strength, int lite) { look_level_ = level; look_strength_ = strength; look_lite_ = lite; }
  // LOOK2 (2.0): the race export's values (CAM's nimbus_psp_graphics_race, stored by live_graphics.cpp): driving -1 never reported, 0/1.
  void set_race(float kmh, int driving, float top_kmh) { race_kmh_ = kmh; race_driving_ = driving; race_top_ = top_kmh; }
  // LOOK2 (2.0): touch HUD this frame (the touch layer decides: Live::psp_touch_hud = touchhud::pack(plan), and the plan with the move values);
  // only games with a touch HUD row (game_looks.hpp) act on it.
  void set_touch_hud(int packed, const touchhud::Plan& plan) { touch_hud_ = packed; thud_plan_ = plan; }
  // Tools/host: synchronous picture readback / stats snapshot (GX thread only).
  bool read(std::vector<uint8_t>* rgba, unsigned* w, unsigned* h);
  void stats(NimbusPspGfxStats* out) const;
 private:
  std::unique_ptr<gecore::GeRenderer> r_;
  NimbusPspGfxTextureResolver resolver_ = nullptr; void* resolver_user_ = nullptr;
  bool counts_done_ = true;   // 2.2 LOCALPLAY
  const struct GameLookRow* look_row_ = nullptr; int look_level_ = 1, look_strength_ = 2, look_lite_ = 0;   // LOOK (2.0)
  float race_kmh_ = 0.f, race_top_ = 0.f; int race_driving_ = -1;   // LOOK2
  const struct GameTouchHudRow* thud_row_ = nullptr; int touch_hud_ = 0; touchhud::Plan thud_plan_{};   // LOOK2
  bool prepare_translation(const char* game_id);
  void audit_pack(const char* stage,uint64_t field=0) const;
  std::unique_ptr<TranslationPack> translation_; bool translation_tried_ = false; int text_language_ = 0, previous_base_tier_ = -1;
  std::unique_ptr<PspTexPack> pack_; bool pack_tried_ = false, packs_prepared_ = false, cache_prepared_ = false, pack_error_logged_ = false;
  const NgeTexKeyIndex* translation_index_ = nullptr;
  std::vector<gecore::GeReplacement> resident_; // immutable GPU images retained for the session
};
// DEMO-4VIEW (2026-11-06): env-gated recording aids, output only (no guest state, digests or timing are touched; GX thread only).
// NIMBUS_PSP_LOOK_SCHEDULE="FIELD=C|R,..." forces the look per console field (C = Classic, R = Remastered; before the first entry the menu look stays).
// NIMBUS_PSP_CAPTURE="FROM-TO:WxH:PATH" writes one raw rgb24 WxH picture per field FROM..TO to PATH (a FIFO for ffmpeg is fine; gaps repeat the last picture).
bool psp_demo_look_classic(uint64_t field, bool menu_classic);
void psp_demo_capture(PspGraphics& g, uint64_t field);
// AOT precompile: the front-end argument of nimbus::gecore::precompile::build_boot_set / boot_counts (include/nimbus/precompile_registry.hpp).
struct PspBootArgs { PspGraphics* gfx; const char* game_id; };
}  // namespace nimbus::sagas
