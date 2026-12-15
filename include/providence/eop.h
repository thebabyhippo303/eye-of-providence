// SPDX-License-Identifier: GPL-3.0-only
// Eye of Providence: the public C API. A host hands the renderer whole frame packets and reads the pictures back. It
// draws offscreen: no window, no game, no game ID, no Nimbus installation. The packet formats are documented beside
// this header (raster_frame.h, portable_frame.h, agb_frame.h, gx_frame.h).
#pragma once
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif

#define EOP_API_VERSION 3u   /* v2 added the host cache. v3 adds producers and GX copy readback. */
// The version the library was built with. A host needs eop_api_version() >= the EOP_API_VERSION it was built with.
unsigned eop_api_version(void);

typedef struct EopContext EopContext;

// console: "ps2" (NGSF v3, raster_frame.h), "psp" (NGEF v1, portable_frame.h), "gba" (NAGB v1, agb_frame.h); "gc" (NGXF v1, gx_frame.h).
// scale: 1 (native resolution) to 8. No game ID, environment setup, cache path or working-directory writes are
// required, and the library writes no output files by default. (The Vulkan loader and drivers may still read their
// own environment settings and keep their own shader caches.) NULL on failure, including no supported Vulkan device.
EopContext* eop_open(const char* console, unsigned scale);
// Shader collection, chosen by the host per game (each game can have its own store). The renderer asks load for data
// it can reuse and offers store the data it produced, so a host can keep it where and how it likes: files, a database,
// nothing. Keys and data are opaque local backend blobs (not one entry per game shader, and not portable between
// machines or drivers); a key's data never changes. Generic pipelines are still built at open.
typedef struct EopCache {
  void* user;   // passed back to both callbacks; must stay valid until eop_close returns
  // Copies the data for key into dst. Returns 0 when the key is unknown; otherwise the data's full size, having
  // copied it only when that size <= capacity (with dst NULL or capacity too small it copies nothing and returns the
  // size, and the renderer asks again with room). NULL: the renderer never loads.
  size_t (*load)(const void* key, size_t key_size, void* dst, size_t capacity, void* user);
  // Data the renderer produced: the host copies what it wants to keep before returning. NULL: nothing is offered.
  void (*store)(const void* key, size_t key_size, const void* data, size_t size, void* user);
} EopCache;
// As eop_open, with the host's cache. The struct is copied; both callbacks may be called from renderer worker threads,
// at the same time, until eop_close returns. cache NULL is exactly eop_open. (API version 2.)
EopContext* eop_open_cached(const char* console, unsigned scale, const EopCache* cache);

// Optional per-context GameCube choices (API v3). Flags can be combined.
// This call takes an explicit selection. With zero flags it uses the CPU
// texture decoder, fixed vertex layout and native blend-unit result precision.
// The usual eop_open and eop_open_cached use the library's build defaults.
#define EOP_GC_GPU_TEXTURES 1u      /* run supported texture and palette decoding on the GPU */
#define EOP_GC_COMPACT_VERTICES 2u  /* pack the vertex inputs needed by each draw */
#define EOP_GC_ROUND_BLENDS 4u      /* round blended colors to the EFB format between dependent draws */
EopContext* eop_gc_open(unsigned scale, unsigned flags, const EopCache* cache);

// One whole frame packet, as its header describes it. The bytes are copied before the call returns. A frame from
// any producer is drawn: no game rules are applied unless a host asks for a profile (not part of this API).
// 1 = accepted, 0 = refused (bad or truncated data, a frame for another console).
int eop_submit(EopContext* ctx, const void* bytes, size_t size);
// Waits until every submitted frame is drawn. 1 = done, 0 = timed out or the device was lost.
int eop_wait(EopContext* ctx, unsigned timeout_ms);
// The last drawn picture as RGBA8, rows top to bottom, w * h * 4 bytes, alpha 255 where the console showed the pixel.
// Size query: with dst NULL or cap 0 it sets *w and *h and returns 1, or returns 0 with *w = *h = 0 when nothing has
// been drawn yet. Otherwise it returns 1 when the picture was written, 0 when cap < w * h * 4 (*w and *h still set)
// or nothing has been drawn yet. It waits for drawing in progress, as eop_wait does.
int eop_read_rgba8(EopContext* ctx, void* dst, size_t cap, unsigned* w, unsigned* h);
// Waits for submitted work, then releases the device and everything else; the process can exit at once after.
// NULL is allowed.
void eop_close(EopContext* ctx);
// Why the last eop_* call that failed on this thread failed (eop_open included); "" when none has. Never NULL. The
// string belongs to the library and stays valid until the next eop_* call on the same thread.
const char* eop_last_error(void);

// One context is used from one thread at a time. Different contexts may be used from different threads.

#ifdef __cplusplus
}
#endif
