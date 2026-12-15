// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// PSP HD texture pack (lane HD-RUNTIME, ULUS10537): pack discovery, KEYS_VERSION check, tier selection, key index and PNG loading.
// Standalone (libpng + nimbus_ge_texkey.h only): the same object serves the live renderer glue, psp_gfx_api and the gecore tools.
// Android packs: files are .webp (lossy RGB, lossless alpha) or .png fallbacks, decoded with AImageDecoder (desktop decodes PNG only).
// Pack layout: <root>/{2x,3x,4x}/tex1_{W}x{H}_{texels}[_{clut}]_{psm}{s}.png
// (root may also be <dir>/rgb-v2, <dir>/textures/rgb-v2, ...), manifest.json next to or above the tier folders. Only folders named Nx (N = 2..16)
// count as tiers. HD files are exactly tier x stored size, alpha in the ORIGINAL texture's range (never rescaled here).
//
// Product PSP path: open(...,gpu_blocks=true) or open_from_env() accepts only
// offline BC7 (desktop) / ASTC (Android) DX10 DDS and explicitly marked
// original-pixel exceptions, all with complete baked mip chains.
// preload_all() reads these finished blocks and uploads every image on the load
// path. resolve_preloaded() is immutable GPU metadata lookup during play.
// Legacy PNG/WebP/raw/zstd APIs below remain CPU tools/PS2 only; the PSP GPU
// product path never decodes RGBA or builds a mip chain at runtime.
#pragma once
// GS 1.8 run 4 (PS2 builds only; empty otherwise, and psp_texpack.cpp keeps every line where it was, so PSP/GC builds are unchanged):
// set_clut_fallback(false) = no palette-less fallback names (strip_clut): an indexed key without its own palette variant misses.
#ifdef NIMBUS_PS2_GS
#define NIMBUS_TP_PS2_DECL void set_clut_fallback(bool on);
#define NIMBUS_TP_PS2_MEMBER bool clut_fallback = true;
#define NIMBUS_TP_PS2_GUARD(impl) && (impl).clut_fallback
#else
#define NIMBUS_TP_PS2_DECL
#define NIMBUS_TP_PS2_MEMBER
#define NIMBUS_TP_PS2_GUARD(impl)
#endif
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include "nimbus_ge_texkey.h"
#include "../../graphics/gecore/include/gecore/ge_pack_blocks.hpp"

#ifndef NGE_KEYS_VERSION   // (defined by nimbus_ge_texkey.h since HD-RUNTIME; kept as a guard for older trees)
#define NGE_KEYS_VERSION 2   /* KEYS-V2. HD-RUNTIME-REQUIREMENTS s1.1: the real constant belongs in nimbus_ge_texkey.h (patch hdruntime/keys-version.patch) */
#endif

namespace nimbus::sagas {

// 1 = accept. 0 = refuse, *msg says why (missing / non-numeric / older / newer). allow_unversioned treats a missing field as `renderer_version`.
int psp_texpack_check_keys_version(const char* manifest_text, size_t n, int renderer_version, bool allow_unversioned, std::string* msg);

struct PspTexPackStats {
  uint64_t lookups = 0, hits = 0, fallback_hits = 0, misses = 0, decode_failures = 0, bad_size = 0;
  uint64_t bytes_decoded = 0; double decode_ms = 0, lookup_ms = 0;
  uint64_t per_tier_hits[17] = {}; uint64_t pending_returns = 0, async_jobs = 0; double mip_ms = 0, render_thread_decode_ms = 0;   // render_thread_decode_ms: decode+mip time spent inside resolve() itself (sync mode)
  uint64_t load_read_calls=0,load_read_bytes=0,preloaded_mips=0,original_images=0,original_bytes=0,compressed_images=0,compressed_bytes=0;
  uint64_t preloaded_images = 0, preload_bytes = 0; double preload_ms = 0;
  uint64_t cache_hits = 0, cache_bytes = 0; double cache_unpack_ms = 0;   // PACK-CACHE: hits served from the mapped cache (bytes = level chain bytes handed out; unpack = zstd entries only)
};

// PACK-CACHE: state of the derived cache of the tier in use (thread-safe snapshot, for the Textures settings page and logs).
struct PspTexPackCacheInfo {
  enum State { Off = 0, Building = 1, Ready = 2, Failed = 3 };
  int state = Off; unsigned tier = 0;
  uint32_t done = 0, total = 0;          // images processed / in the tier (Building)
  uint64_t file_bytes = 0, raw_bytes = 0; // cache file size / decoded RGBA8 bytes incl. mips (Ready)
  double build_ms = 0, load_ms = 0;      // last build (this process) / mmap + validate + index
  bool zstd = false; std::string path, message;
};

class PspTexPack {
 public:
  // path: pack root (see header). message gets the refusal / info line. nullptr when refused or empty.
  static std::unique_ptr<PspTexPack> open(const std::string& path, std::string* message, bool allow_unversioned = false, bool gpu_blocks = false);
  // NIMBUS_PSP_TEX_PACK (explicit launcher link). Strict compressed PSP product path.
  static std::unique_ptr<PspTexPack> open_from_env(std::string* message);
  ~PspTexPack();

  const std::vector<unsigned>& tiers() const;           // ascending, e.g. {2,3,4}
  // GC rule (settings_menu graphics_summary): the largest tier not above `wanted` (internal scale / texture_tier), else the smallest tier.
  unsigned pick_tier(unsigned wanted) const;
  const NgeTexKeyIndex* index() const;                  // canonical-key static index built from the file names (all tiers)
  size_t key_count() const;                             // distinct key names in the selected-largest tier
  int keys_version() const;
  const std::string& manifest_hash() const;             // HD-LIVE-2: FNV-1a 64 of manifest.json (16 hex; "none" without a manifest): logged at start so a host/renderer/pack mismatch is obvious
  const std::string& root() const;

  // Resolve `key` for the internal scale/tier `wanted`; the RGBA8 buffer stays valid until the next resolve() on this object.
  // Lookup order: exact key, then the palette-independent fallback (key without the CLUT hash), else miss.
  bool resolve(const char* key, unsigned wanted, const uint8_t** rgba, uint32_t* w, uint32_t* h);
  // HD-LIVE-2: result of resolve_ex(). The buffer holds level 0 (w x h) followed by the box-filtered mip levels (each max(1,w>>l) x max(1,h>>l), tightly packed);
  // levels == 1 when mips are off. Valid until the next resolve()/resolve_ex() on this object (cache hits: for the pack's lifetime).
  struct Result { const uint8_t* rgba = nullptr; uint32_t w = 0, h = 0, levels = 1; uint64_t resident_id = 0; const uint8_t* blocks=nullptr; uint64_t block_bytes=0; gecore::GePackFormat format=gecore::GePackFormat::None; unsigned alpha_max=255,source_alpha_max=255,physical_w=0,physical_h=0; };
  // PSP product load barrier: visit EVERY offline-compressed image in EVERY
  // tier. Uploader returns a nonzero resident handle; any malformed/missing
  // image or GPU failure rejects the entire preparation, without fallback.
  using PreloadUpload = bool (*)(void* user, const char* key, unsigned tier,
                                const Result& pixels, uint64_t* resident_id, std::string* message);
  bool preload_all(PreloadUpload upload, void* user, std::string* message);
  // Draw path: immutable metadata lookup only. Never reads/decodes/unpacks,
  // fixes pixels, builds mips, queues work, creates textures or uploads bytes.
  // A hit has rgba==nullptr and the GPU resident_id supplied during preload.
  int resolve_preloaded(const char* key, unsigned wanted, Result* out);
  bool preloaded() const;
  // Strict DDS header inventory: no decode, no mip build. Used before GPU allocation.
  bool preload_bytes(uint64_t* bytes, std::string* message);
  bool image_info(const char* key,unsigned tier,Result* out,std::string* message);
  // 1 = hit (out filled), 0 = miss (no file / bad file: the original is drawn for good), 2 = PENDING (async mode only: the decode runs on a worker, the original is drawn
  // for now and the caller asks again later; no render-thread decode). In sync mode (default) it never returns 2. With a ready cache it never returns 2 either.
  int resolve_ex(const char* key, unsigned wanted, Result* out);
  // Async decode on 2 worker threads (call right after open(), before the first resolve). Decode-ahead: every key first seen is queued at once, FIFO, so a scene's
  // textures decode in parallel while the frame is still being recorded; completed jobs are consumed in the order the renderer asks (deterministic upload order for a given arrival set).
  // PACK-CACHE: the workers are started lazily, only while a tier has no ready cache, and stopped when the cache arrives.
  void set_async(bool on); NIMBUS_TP_PS2_DECL
  // Mip chains for replacements (default on for resolve_ex; plain resolve() never builds mips). Alpha-tested draws ignore the chain in the renderer (REQUIREMENTS s2.2).
  void set_mips(bool on);
  bool async() const;
  // PACK-CACHE. dir empty = automatic: NIMBUS_PSP_TEX_CACHE_DIR, else <pack root>/.nimbus-cache when writable, else NIMBUS_PSP_TEX_CACHE_FALLBACK,
  // else $XDG_CACHE_HOME/nimbus/psp-texcache or ~/.cache/nimbus/psp-texcache. Call after open(), before the first resolve.
  void set_cache(bool on, const std::string& dir = std::string());
  // Map the texture tier cache now. Build it first if it is missing. Blocks
  // the caller until the cache is ready (progress on stderr every 2 s); returns false when it could not be built (run-time decode stays).
  bool cache_prepare(unsigned wanted_tier);
  // FIX17 (1.8): non-blocking variant: maps a valid cache, else starts the background build (stand-in async decodes / originals meanwhile). true = already ready. Render thread.
  bool cache_begin(unsigned wanted_tier);
  PspTexPackCacheInfo cache_info() const;               // any thread
  // Blocking build + load of tier `tier`'s cache (tools/tests; the renderer builds in the background on first use). true = ready.
  bool build_cache_now(unsigned tier, std::string* message);
  // Keys asked for that the pack does not have (first 256 distinct, in first-miss order). Render thread / single-threaded callers.
  const std::vector<std::string>& missed_keys() const;
  const PspTexPackStats& stats() const;
  void reset_stats();
  // NimbusPspGfxTextureResolver (psp_graphics.h) trampoline: user = PspTexPack*.
  static int resolver_cb(void* user, const char* key, uint32_t tier, const uint8_t** rgba, uint32_t* w, uint32_t* h);

 private:
  PspTexPack();
  struct Impl;
  std::unique_ptr<Impl> p_;
};

}  // namespace nimbus::sagas
