/* Copyright (c) 2026 The Nimbus Project.
 * SPDX-License-Identifier: GPL-3.0-only */
#pragma once
/* PS2 graphics integration contract (lane GS, Nimbus 1.8). Mirrors psp_graphics.h. Two ways in:
 *
 * 1. Inside the Nimbus renderer process (the normal case). The PS2 host resolves, with dlsym on the renderer module,
 *      int  nimbus_ps2_graphics_frame(void* renderer, const NimbusGsFrameRef* ref);
 *      void nimbus_ps2_graphics_set_texture_resolver(void* renderer, NimbusPs2GfxTextureResolver, void* user);
 *      void nimbus_ps2_graphics_grab_arm(void* renderer);  int nimbus_ps2_graphics_grab_get(...);  int nimbus_ps2_graphics_info(...);
 *      unsigned long long sagas_gx_ps2_wait_rendered(unsigned long long target, unsigned timeout_us);
 *      int sagas_gx_ps2_readback_get(unsigned long long frame_seq, unsigned char* dst, size_t cap, unsigned timeout_us);   (guest TRXDIR 1: pixels of a NGS_FRAME_HIDDEN frame)
 *    and per console frame (vblank) that this device displays:
 *      a. seal the frame's NGSF packet (console thread, runtime/nimbus-ps2-hle collector);
 *      b. nimbus_ps2_graphics_frame(renderer, &ref): 1 = queued (the renderer owns the bytes until it calls ref.release(ref.user,
 *         ref.frame) from its GX thread), 0 = refused (the host releases at once);
 *      c. sagas_gx_stream_present(renderer, 0): presents the PS2 picture (the renderer's present override, as PSP/GBA).
 *    NGS_FRAME_REPEAT frames present the previous picture (hosts should drop them before step b, as the PSP host does).
 *    Settings read by the renderer: "ps2_scale" 1..8 (Classic look = 1x), "texture_pack", "texture_tier".
 *
 * 2. Standalone (tools, tests, a host that owns its own WebGPU device): the nimbus_ps2_gfx_* functions below. All calls on one thread. */
#include <stddef.h>
#include <stdint.h>
#include "gscore/raster_frame.h"
#ifdef __cplusplus
extern "C" {
#endif

/* Replacement lookup: key = tex1_{W}x{H}_{xxh64}[_{clut}]_{psm} (nimbus_gs_texture_key); tier 1 = Remastered, 2.. = HD tiers.
 * Return 1 with RGBA8 pixels (copied before the call returns), 0 for no replacement. */
typedef int (*NimbusPs2GfxTextureResolver)(void* user, const char* key, uint32_t tier, const uint8_t** rgba, uint32_t* w, uint32_t* h);

typedef struct NimbusPs2Gfx NimbusPs2Gfx;
typedef struct NimbusPs2GfxConfig { uint32_t scale, tier, flags, reserved; } NimbusPs2GfxConfig;
enum { NIMBUS_PS2_GFX_SOFT = 1 /* force the soft (oracle) path */ };

typedef struct NimbusPs2GfxStats {
  uint64_t frames, draws, draws_skipped, prims, pixels, transfers, transfer_bytes, clut_loads, textures, unsupported_records, invalid_frames,
           repeats, presented, approximations, skipped_total, reserved;
  double cpu_ms_last;
} NimbusPs2GfxStats;

NimbusPs2Gfx* nimbus_ps2_gfx_create(void* wgpu_device, void* wgpu_queue);
void nimbus_ps2_gfx_destroy(NimbusPs2Gfx*);
void nimbus_ps2_gfx_configure(NimbusPs2Gfx*, const NimbusPs2GfxConfig*);
void nimbus_ps2_gfx_set_texture_resolver(NimbusPs2Gfx*, NimbusPs2GfxTextureResolver, void* user);
/* Renders the frame and calls ref->release before returning (also on failure). 1 drawn, 0 invalid frame. */
int nimbus_ps2_gfx_frame(NimbusPs2Gfx*, const NimbusGsFrameRef* ref);
void* nimbus_ps2_gfx_picture(NimbusPs2Gfx*, uint32_t* width, uint32_t* height);
void nimbus_ps2_gfx_stats(const NimbusPs2Gfx*, NimbusPs2GfxStats* out);

#ifdef __cplusplus
}
#endif
