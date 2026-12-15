// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// PSP pack load/status snapshot: preparation runs behind the loading barrier;
// gameplay only reads resident stock metadata. UI snapshots are mutex-guarded.
#pragma once
#include <cstdint>
#include <string>
#include <vector>
namespace nimbus::sagas {
struct PspTexPackStatus {
  bool configured = false;      // a pack path was given (NIMBUS_PSP_TEX_PACK)
  bool tried = false;           // the renderer has tried to open it
  bool loaded = false;          // all compressed images GPU-resident before play
  std::string path;             // the configured path
  std::string message;          // why it was refused (loaded == false) or the info line (loaded == true)
  std::vector<unsigned> tiers;  // tier folders found
  uint64_t keys = 0, hits = 0, misses = 0, pending = 0, decode_failures = 0;
  uint64_t preloaded_images=0,preload_bytes=0;double preload_ms=0;
  bool async = false, mips = false;
  // PACK-CACHE: the derived cache of the tier in use (0 off, 1 building, 2 ready, 3 failed: see PspTexPackCacheInfo)
  int cache_state = 0; unsigned cache_tier = 0; uint32_t cache_done = 0, cache_total = 0; uint64_t cache_bytes = 0; double cache_build_ms = 0, cache_load_ms = 0; bool cache_zstd = false;
  std::string cache_path, cache_message;
};
PspTexPackStatus psp_texpack_status();
}  // namespace nimbus::sagas
