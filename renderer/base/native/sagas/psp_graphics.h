/* Copyright (c) 2026 The Nimbus Project.
 * SPDX-License-Identifier: GPL-3.0-only */
#pragma once
/* PSP graphics integration contract (lane GECORE, ADR-2 decision 3). Two ways in:
 *
 * 1. Inside the Nimbus renderer process (the normal case). The PSP host resolves, with dlsym on the renderer module,
 *      int nimbus_psp_graphics_frame(void* renderer, const NimbusGeFrameRef* ref);              (NIMBUS_PSP_GRAPHICS_FRAME_SYMBOL)
 *      void nimbus_psp_graphics_set_texture_resolver(void* renderer, NimbusPspGfxTextureResolver, void* user);
 *    and per console frame that this device displays:
 *      a. nge_dec_display(...) at sceDisplaySetFrameBuf, nge_dec_seal(...) at the vblank edge (decoder, console thread);
 *      b. nimbus_psp_graphics_frame(renderer, &ref): returns 1 = queued (the renderer owns the bytes until it calls
 *         ref.release(ref.user, ref.frame) from its GX thread), 0 = refused (the host releases at once);
 *      c. sagas_gx_stream_present(renderer, 0): presents the PSP picture (the renderer's present override, as the GBA path).
 *    The renderer validates every frame; NGE_FRAME_REPEAT frames present the previous picture. Internal resolution and the
 *    texture tier come from the renderer settings ("psp_scale" 1..8, Classic look = 1x and no replacement, "texture_tier").
 *
 * 2. Standalone (tools, tests, a host that owns its own WebGPU device): the nimbus_psp_gfx_* functions below. All calls on
 *    one thread. Built only with NIMBUS_ENABLE_PSP_GE=ON (graphics/gecore). */
#include <stddef.h>
#include <stdint.h>
#include "portable_frame.h"
#ifdef __cplusplus
extern "C" {
#endif

/* Load-only replacement source: key = tex1_{W}x{H}_{xxh64}[_{clut}]_{fmt}{s} (nimbus_ge_texture_key).
 * Called only by the explicit preload_texture API when rgba is NULL, never by a draw.
 * The caller enumerates every pack key/tier before preload_end; rendering only binds GPU stock. */
typedef int (*NimbusPspGfxTextureResolver)(void* user, const char* key, uint32_t tier, const uint8_t** rgba, uint32_t* w, uint32_t* h);

/* Optional live capture: arm before submitting actual_field. Returns1 accepted,
 * 0 for null renderer or an already pending request. Earlier queued fields are
 * ignored; exactly actual_field is captured. Passing it fails the request; no
 * later picture substitutes for it. Ready/failed requests may be rearmed.
 * Legacy grab_arm continues to capture the next rendered frame. */
int nimbus_psp_graphics_grab_arm_field(void* renderer,uint64_t actual_field);

/* Live renderer:1 means fatal pack preparation failure, not normal window close. */
int nimbus_psp_graphics_pack_failed(void* renderer);
/* Optional live bridge: report this core's built-in catalog capability (zero=no,
 * nonzero=yes); return the menu-requested locale,0 original Japanese or1 English.
 * Return-1 for null/uninitialized renderer: use the same saved initial language
 * until the menu owner publishes settings. Capability and request are independent;
 * a core without a catalog uses its original text. Safe to poll from the host thread. */
int nimbus_psp_graphics_text_language(void* renderer,int builtin_catalog_available);


typedef struct NimbusPspGfx NimbusPspGfx;
typedef struct NimbusPspGfxConfig {
  uint32_t scale;            /* internal resolution 1..8 (480x272 base) */
  uint32_t tier;             /* 0 Classic (no replacement), 1 Remastered, 2.. HD tiers */
  uint32_t flags;            /* NIMBUS_PSP_GFX_* */
  uint32_t reserved;
} NimbusPspGfxConfig;
enum { NIMBUS_PSP_GFX_NO_PERSISTENT_RTT = 1 /* sample render targets only when the decoder marked them (this frame) */ };

typedef struct NimbusPspGfxStats {
  uint64_t frames, draws, draws_skipped, clears, transfers, transfers_gpu, texture_uploads, texture_cache_hits, replacements,
           rtt_binds, rtt_snapshots, pipelines, passes, unsupported_records, invalid_frames, display_without_target,
           approximations;   /* sum of the approximation counters (blend ABS/double, logic ops, partial pixel masks, ...) */
  double cpu_ms_last;
} NimbusPspGfxStats;

/* device / queue: WGPUDevice / WGPUQueue handles (the C++ wgpu::Device::Get() values); the renderer adds its own references. */
NimbusPspGfx* nimbus_psp_gfx_create(void* wgpu_device, void* wgpu_queue);
void nimbus_psp_gfx_destroy(NimbusPspGfx*);
void nimbus_psp_gfx_configure(NimbusPspGfx*, const NimbusPspGfxConfig*);
void nimbus_psp_gfx_set_texture_resolver(NimbusPspGfx*, NimbusPspGfxTextureResolver, void* user);
/* Explicit load phase: begin, register EVERY offline-compressed image, then end.
 * No draw may call a CPU image resolver or create/upload pack textures. */
int nimbus_psp_gfx_preload_begin(NimbusPspGfx*);
/* Legacy RGBA registration is refused explicitly; use preload_dds. */
int nimbus_psp_gfx_preload_texture(NimbusPspGfx*,const char* key,uint32_t tier,
                                 const uint8_t* rgba,uint32_t w,uint32_t h,uint32_t levels);
/* Offline full-mip DX10 DDS, BC7 desktop / ASTC Android, Nimbus alpha/logical-size metadata. */
int nimbus_psp_gfx_preload_dds(NimbusPspGfx*,const char* key,uint32_t tier,const uint8_t* dds,size_t size);
int nimbus_psp_gfx_preload_end(NimbusPspGfx*);
/* Renders the frame and calls ref->release before returning (also on failure). 1 drawn, 0 invalid frame. */
int nimbus_psp_gfx_frame(NimbusPspGfx*, const NimbusGeFrameRef* ref);
/* The presented picture as a WGPUTexture (borrowed; valid until the next frame call) and its size; NULL before the first. */
void* nimbus_psp_gfx_picture(NimbusPspGfx*, uint32_t* width, uint32_t* height);
void nimbus_psp_gfx_stats(const NimbusPspGfx*, NimbusPspGfxStats* out);
/* Determinism gate: xxh64 of the frame bytes (decoder side; same value on every platform for the same guest run). */
uint64_t nimbus_psp_gfx_batch_digest(const NimbusGeFrameHeader* frame);

#ifdef __cplusplus
}
#endif
