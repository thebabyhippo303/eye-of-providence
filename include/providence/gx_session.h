/* Copyright (c) 2026 The Nimbus Project.
 * SPDX-License-Identifier: GPL-3.0-only
 * <providence/gx_session.h>: the window session behind the GameCube / Wii typed GX interface, as libsagas_live_graphics
 * exports it (the same calls the Nimbus 2.4 hosts made). Everything here was exported before this header existed; the
 * header only declares it. Types and layouts are those of the renderer's own live_io.h (which now includes this file),
 * so a change on either side fails the renderer's build.
 *
 * A host, in order (see examples/gx_session_host.c and docs/gx-session.md):
 *   void* gx = sagas_gx_graphics_open(ram, ram_bytes, output_dir, "vulkan");   NULL: no session
 *   sagas_gx_loading_wait(gx);                        the host is ready; 1 once the renderer is, 0 on failure
 *   const NimbusGxApi* api = nimbus_gx_api(NIMBUS_GX_API_VERSION);              <providence/gx_api.h>
 *   NimbusGxStream* s = api->attach(gx);              then per frame: ngx_bp / ngx_cp / ngx_xf / ngx_draw ...,
 *   api->publish(s); sagas_gx_stream_present(gx, xfb_address);                  the frame's display copy shown
 *   api->detach(gx); sagas_gx_graphics_close(gx);
 * Guest RAM (textures, arrays, display lists, the XFB) is the host's; the renderer reads it through the pointer given
 * at open or by sagas_gx_graphics_attach_ram. Optional NIMBUS_GX_NO_FIFO builds take typed records only:
 * raw gather-pipe bytes (sagas_gx_stream_write or NGX_FIFO_BYTES) are dropped and counted. */
#ifndef EOP_GX_SESSION_H
#define EOP_GX_SESSION_H

#include <stddef.h>
#include <stdint.h>
#include "gx_api.h"

#ifdef __cplusplus
extern "C" {
#endif
// Explicit POD boundary; never share SDK controller or CPUState structures.
typedef struct SagasLivePad { uint32_t port,buttons;int32_t x,y,cx,cy;uint32_t l,r;int32_t error; } SagasLivePad;
typedef void (*SagasLiveInput)(const SagasLivePad*);
// Native GX stream sync: the renderer consumed a PE token (BP 0x47/0x48) or a
// draw-done (BP 0x45). Called on the renderer's GX thread.
// stream_offset: native-stream byte offset just past the token command (or the
// display-list call that contained it), so a host can model CP breakpoints.
typedef void (*SagasGxTokenCallback)(void* user, uint32_t token, int interrupt, uint64_t stream_offset);
typedef void (*SagasGxFinishCallback)(void* user);
// Key press in the renderer window (SDL keycode, modifier mask); called on the
// renderer thread, so hosts should only record the request.
typedef void (*SagasHotkeyCallback)(void* user, int key, int mod);
// Settings the in-game menu changes that the host applies. The renderer owns
// the struct (sagas_gx_graphics_controls); the host polls it.
typedef struct SagasControls {
  volatile double speed;        // 1.0 = full speed, 0 = unlimited
  volatile int paused;          // menu open or user pause
  volatile int save_request;    // 1: save a state now
  volatile int load_request;    // 1: load load_path (empty: latest)
  char load_path[512];
  // Cheats (F1 menu -> Cheats): the menu edits user/cheats/<GAMEID>.ini and bumps cheats_gen; the host
  // reloads the list, applies the enabled codes once per video field while cheats_enabled, writes
  // user/cheats/<GAMEID>.status and sets cheats_ack = cheats_gen. 0 = vanilla (nothing applied).
  volatile int cheats_enabled;
  volatile unsigned cheats_gen, cheats_ack;
  char game_id[8];              // disc game ID (host fills it at boot), e.g. "GAME01"
  // Frame rate (F1 menu -> Speed / FPS): 0 = the game's own, 60 = true 60 fps (the host patches the game's frame
  // interval once per field, see fps60_field in host.c). Applies at once; replays follow their recording instead.
  volatile int frame_rate;
  // Emulated CPU clock in percent (F1 -> Speed / FPS), 0 = Auto (stock at 30 fps, enough for 60 in the 60 fps mode).
  volatile int cpu_clock;
  // 2.0 (LOOK / CAM, layout CAM-LOG 02:03): renderer -> PSP host. look_abi = 0x4E4C4B31 ("NLK1") once the renderer fills the two fields below.
  volatile int look_abi;
  volatile int look;        // 0 Classic, 1 Remastered, 2 Enhanced (the level psp_graphics set_look() uses), updated every frame
  volatile int chase_cam;   // Ridge Racer 2 Enhanced chase camera 1..3 from the settings menu; 0 = not set (the host then uses 2)
} SagasControls;

// Host statistics for the renderer's session diagnostics (dev builds), once per second through
// sagas_gx_host_stats when the renderer exports it.
typedef struct SagasHostStats {
  double emu_seconds;    // emulated time so far
  double speed;          // emulated / wall over the last second
  double cpu_busy;       // CPU thread busy share of the second (not sleeping, not waiting on the GPU)
  double gpu_wait;       // share of the second the CPU thread waited for a GPU token
  double idle_skip;      // share of emulated time skipped as idle (game waiting on interrupts)
  char scene[96];        // last world / level file the game opened (OSReport "Open(): ..."), "" if none yet
  unsigned long long field;  // video field count (the gameplay recording's time base)
  int rec_segment;       // gameplay recording segment being written (0 = not recording)
} SagasHostStats;

// Nimbus Netplay statistics (version 1: the layout of the host's nimbushost_netplay.h NpStats; the host hands one per
// second through sagas_gx_netplay_stats when the renderer exports it). A later layout gets a new export name
// (sagas_gx_netplay_stats2) so old hosts keep working; extensible text fields travel through user/netplay.status.
#define SAGAS_NETPLAY_STATS_VERSION 1
typedef struct NpStats {
  int active, is_host, delay_fields, peers;
  double ping_ms, ping_p95_ms;
  unsigned long long field, stalls, stall_ms, bytes_in, bytes_out;
  char state[32];        // "running", "waiting for peer", "peer paused", "DESYNC", "resyncing", "ended", ...
  char peer_name[32];
  char message[96];      // what to show (desync / disconnect / refusal text)
  char path[8];          // v2: "direct" / "punched" / "relay"
  double relay_ms;       // v2
  char code4[8];         // v2
  int slot, slot_count;  // v3 (N-peer)
  char peer_names[4][32];
  char peer_states[4][12];
  double peer_ping_ms[4];
  char relay_name[32];   // v4: relay catalog name ("Kansas City"), "" when direct/unknown
} NpStats;
// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only

/* ---- the session ---- */
/* A session owns the renderer threads and its window. ram / size: guest physical RAM, borrowed (it may be NULL / 0
   while the host prepares, and attached later); output: a writable folder for the session's files; backend:
   "vulkan". NULL when it could not open. */
void* sagas_gx_graphics_open(const void* ram, unsigned size, const char* output, const char* backend);
void sagas_gx_graphics_attach_ram(void* g, const void* ram, unsigned size);
/* Signals that the host is ready and waits for the renderer's initialization: 1 ready, 0 failure. */
int sagas_gx_loading_wait(void* g);
void sagas_gx_loading_progress(void* g, const char* label, double fraction);
int sagas_gx_graphics_closed(void* opaque);                           /* 1 once the renderer failed or was closed */
void sagas_gx_graphics_close(void* opaque);

/* ---- frames ---- */
/* The typed stream: <providence/gx_api.h> (nimbus_gx_api). A frame is shown when the host presents the XFB address
   its display copy wrote: */
void sagas_gx_stream_present(void* opaque, unsigned address);
void sagas_gx_stream_reset(void* opaque);                             /* drops the stream's state (a reset or load) */
void sagas_gx_stream_set_sync(void* opaque, SagasGxTokenCallback token, SagasGxFinishCallback finish, void* user);
void sagas_gx_stream_sync(void* opaque);
/* GXPeekZ: the depth (Z24) at EFB pixel (x, y) of 640 x 528, from the latest depth snapshot (one presented frame old;
   every call keeps snapshots coming). Returns 0 until the first snapshot (or without depth read-back), 1 with *z set.
   Since 0.1.3. */
int sagas_gx_efb_peek_z(void* opaque, unsigned x, unsigned y, unsigned* z);
/* Raw GameCube FIFO bytes, in program order with typed records (ignored by NIMBUS_GX_NO_FIFO builds): */
void sagas_gx_stream_write(void* opaque, const void* bytes, unsigned size);
/* Low-level synchronous entry for one complete FIFO command with a known size.
 * Use stream_write for a byte stream. Do not mix these synchronous calls with
 * an active asynchronous stream. The feed and present calls return 1 on success. */
int sagas_gx_graphics_feed(void* opaque, const void* bytes, unsigned size);
int sagas_gx_graphics_native_list(void* opaque, unsigned address, const void* bytes, unsigned size);
int sagas_gx_graphics_present(void* opaque, unsigned address);
/* Guest RAM write tracking (NimbusRamTracker, <providence/gx_api.h>): lets the renderer keep a GPU copy of guest RAM. */
void sagas_gx_ram_tracker(void* g, const NimbusRamTracker* t);

/* ---- the host's side of the window ---- */
SagasControls* sagas_gx_graphics_controls(void* opaque);              /* owned by the renderer; the host polls it */
unsigned sagas_gx_graphics_controls_size(void);                       /* sizeof(SagasControls) in the library */
void sagas_gx_graphics_set_input(void* opaque, SagasLiveInput callback);
void sagas_gx_pad_rumble(void* opaque, int port, unsigned cmd);       /* port 0..3; cmd: 0=stop, 1=rumble, 2=stop-hard */
void sagas_gx_graphics_set_hotkey(void* opaque, SagasHotkeyCallback callback, void* user);
void sagas_gx_graphics_content_aspect(void* opaque, unsigned width, unsigned height);
void sagas_gx_graphics_frame_count(void* opaque, unsigned long long count);
void sagas_gx_graphics_max_speed(void* opaque, double speed);
void sagas_gx_graphics_metrics(void* opaque, double fps, double vps, double speed);
void sagas_gx_graphics_target_fps(void* opaque, double fps);
void sagas_gx_host_stats(void* g, const SagasHostStats* st);
void sagas_gx_netplay_stats(void* g, const NpStats* st);
unsigned long sagas_gx_state_save(void* opaque, void* out, unsigned long cap);
void sagas_gx_audio_push(void* opaque, int channel, const unsigned char* be_rl, unsigned frames, unsigned rate,
                         unsigned volume_l, unsigned volume_r);
int sagas_gx_audio_queued_ms(int channel, unsigned rate);
int sagas_gx_audio_ratio(int channel, float ratio); /* play a channel a hair faster (> 1) or slower, at most 2 %, to keep its queue level; 1 = taken */
void sagas_gx_set_texture_pack(void* g, const char* dir);
void sagas_gx_set_movie_pack(void* g, const char* dir);
void sagas_gx_movie_prepare(void* g, const char* name);
void sagas_gx_movie_frame(void* g, const char* name, int frame);
int sagas_gx_precompile_due(const char* shader_cache_dir);            /* no session needed */

/* ---- the PS2 and PSP sessions' frame hand-off (the same library; their hosts use them) ---- */
int sagas_gx_ps2_readback_get(unsigned long long seq, unsigned char* dst, size_t cap, unsigned timeout_us);
int sagas_gx_ps2_readback_peek(unsigned long long key, unsigned long long min_seq, unsigned char* dst, size_t cap);
unsigned long long sagas_gx_ps2_wait_rendered(unsigned long long target, unsigned timeout_us);
void sagas_gx_psp_hold(int on);
int sagas_gx_psp_ready(void);
unsigned long long sagas_gx_psp_wait_rendered(unsigned long long target, unsigned timeout_us);

#ifdef __cplusplus
}
#endif

#endif
