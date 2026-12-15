// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// Unit tests for psp_texpack (keys_version gate, tier rule, discovery, fallback name). Build: see
#include "psp_texpack.h"
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <png.h>
#include <chrono>
#include <cstring>
#include <thread>
#include <vector>
using namespace nimbus::sagas; namespace fs = std::filesystem;
static int fails = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)
static void write_png(const fs::path& p, unsigned w, unsigned h, uint8_t a) {
  FILE* f = std::fopen(p.string().c_str(), "wb"); png_structp pn = png_create_write_struct(PNG_LIBPNG_VER_STRING, 0, 0, 0); png_infop in = png_create_info_struct(pn);
  png_init_io(pn, f); png_set_IHDR(pn, in, w, h, 8, PNG_COLOR_TYPE_RGBA, 0, 0, 0); png_write_info(pn, in);
  std::vector<uint8_t> row(w * 4, a); for (unsigned y = 0; y < h; y++) png_write_row(pn, row.data()); png_write_end(pn, 0); png_destroy_write_struct(&pn, &in); std::fclose(f);
}
int main() {
  std::string m;
  CHECK(psp_texpack_check_keys_version("{\"keys_version\": 2}", 19, 2, false, &m) == 1);
  CHECK(psp_texpack_check_keys_version("{\"keys_version\": 1}", 19, 2, false, &m) == 0 && m.find("older") != std::string::npos);
  CHECK(psp_texpack_check_keys_version("{\"keys_version\": 3}", 19, 2, false, &m) == 0 && m.find("newer") != std::string::npos);
  CHECK(psp_texpack_check_keys_version("{\"a\": 1}", 8, 2, false, &m) == 0 && m.find("older") != std::string::npos);
  CHECK(psp_texpack_check_keys_version("{\"a\": 1}", 8, 2, true, &m) == 1);
  CHECK(psp_texpack_check_keys_version("{\"keys_version\": \"two\"}", 23, 2, false, &m) == 0);
  CHECK(psp_texpack_check_keys_version("{\"keys_version\": 2.5}", 21, 2, false, &m) == 0);
  const fs::path root = fs::temp_directory_path() / "psp_texpack_test"; fs::remove_all(root);
  for (int t : {2, 4}) fs::create_directories(root / "textures" / "rgb-v2" / (std::to_string(t) + "x"));
  fs::create_directories(root / "textures" / "rgb-v2" / "extra"); fs::create_directories(root / "textures" / "rgb-v2" / "1x");   // 1x and extra are not tiers
  const char* k = "tex1_8x8_0123456789abcdef_fedcba9876543210_5s"; const char* fb = "tex1_8x8_0123456789abcdef_5s";
  for (int t : {2, 4}) { const auto d = root / "textures" / "rgb-v2" / (std::to_string(t) + "x"); write_png(d / (std::string(k) + ".png"), 8 * t, 8 * t, 0x80); write_png(d / (std::string(fb) + ".png"), 8 * t, 8 * t, 0x40);
    write_png(d / "tex1_4x4_0000000000000001_5.png", 4 * t + 1, 4 * t, 255); }   // wrong size = pack bug
  { std::ofstream(root / "textures" / "manifest.json") << "{\"keys_version\": 1}"; }
  CHECK(!PspTexPack::open(root.string(), &m)); CHECK(m.find("older") != std::string::npos);
  { std::ofstream(root / "textures" / "manifest.json") << "{\"keys_version\": 2}"; }
  auto p = PspTexPack::open(root.string(), &m); CHECK(p); if (!p) return 1;
  CHECK(p->tiers().size() == 2 && p->tiers()[0] == 2 && p->tiers()[1] == 4);
  CHECK(p->pick_tier(1) == 2 && p->pick_tier(2) == 2 && p->pick_tier(3) == 2 && p->pick_tier(4) == 4 && p->pick_tier(8) == 4);
  const uint8_t* px; uint32_t w, h;
  CHECK(p->resolve(k, 3, &px, &w, &h) && w == 16 && h == 16 && px[3] == 0x80);          // 3x wanted -> 2x tier, alpha untouched (0x80)
  CHECK(p->resolve(k, 8, &px, &w, &h) && w == 32);
  CHECK(p->resolve("tex1_8x8_0123456789abcdef_1111111111111111_5s", 4, &px, &w, &h) && px[3] == 0x40);   // palette-independent fallback
  CHECK(p->stats().fallback_hits == 1);
  CHECK(!p->resolve("tex1_8x8_ffffffffffffffff_5s", 4, &px, &w, &h));
  CHECK(!p->resolve("tex1_4x4_0000000000000001_5", 4, &px, &w, &h) && p->stats().bad_size == 1);
  // PACK-CACHE: build the 2x cache, then a fresh open maps it (no decode), pointers into the mapping, same pixels/mips as the decode path
  {
    const fs::path cdir = root / "cache";
    PspTexPack::Result dr; std::vector<uint8_t> want;
    { auto q = PspTexPack::open(root.string(), &m); CHECK(q); q->set_mips(true); CHECK(q->resolve_ex(k, 2, &dr) == 1); want.assign(dr.rgba, dr.rgba + 16 * 16 * 4 + 8 * 8 * 4 + 4 * 4 * 4 + 2 * 2 * 4 + 4); CHECK(dr.levels == 5); }
    for (const char* codec : {"raw", "zstd"}) {
      setenv("NIMBUS_PSP_TEX_CACHE_CODEC", codec, 1); fs::remove_all(cdir);
      { auto q = PspTexPack::open(root.string(), &m); q->set_cache(true, cdir.string()); CHECK(q->build_cache_now(2, &m)); CHECK(q->cache_info().state == PspTexPackCacheInfo::Ready); }
      auto q = PspTexPack::open(root.string(), &m); q->set_cache(true, cdir.string()); q->set_async(true);
      PspTexPack::Result r; CHECK(q->resolve_ex(k, 2, &r) == 1); CHECK(r.w == 16 && r.levels == 5 && std::memcmp(r.rgba, want.data(), want.size()) == 0);
      CHECK(q->stats().cache_hits == 1 && q->stats().pending_returns == 0 && q->stats().async_jobs == 0);
      CHECK(q->resolve_ex("tex1_8x8_0123456789abcdef_1111111111111111_5s", 2, &r) == 1 && r.rgba[3] == 0x40 && q->stats().fallback_hits == 1);
      CHECK(q->resolve_ex("tex1_4x4_0000000000000001_5", 2, &r) == 0 && q->stats().bad_size == 1);
      CHECK(q->resolve_ex("tex1_8x8_ffffffffffffffff_5s", 2, &r) == 0 && q->missed_keys().size() == 1);
      const auto ci = q->cache_info(); CHECK(ci.state == PspTexPackCacheInfo::Ready && ci.tier == 2 && ci.zstd == (std::string(codec) == "zstd"));
      std::printf("cache %s: %llu bytes, load %.2f ms\n", codec, (unsigned long long)ci.file_bytes, ci.load_ms);
    }
    unsetenv("NIMBUS_PSP_TEX_CACHE_CODEC");
    // stale cache (pack file changed) -> refused, rebuilt in the background, async stand-in meanwhile, then served from the cache
    write_png(root / "textures" / "rgb-v2" / "2x" / (std::string(fb) + ".png"), 16, 16, 0x41);
    {
      auto q = PspTexPack::open(root.string(), &m); q->set_cache(true, cdir.string()); q->set_async(true);
      PspTexPack::Result r; int rc = q->resolve_ex(fb, 2, &r); CHECK(rc == 2 || rc == 1);
      for (int i = 0; i < 400 && rc == 2; i++) { std::this_thread::sleep_for(std::chrono::milliseconds(5)); rc = q->resolve_ex(fb, 2, &r); }
      CHECK(rc == 1 && r.rgba[3] == 0x41);
      for (int i = 0; i < 400 && q->cache_info().state != PspTexPackCacheInfo::Ready; i++) { std::this_thread::sleep_for(std::chrono::milliseconds(5)); q->resolve_ex(fb, 2, &r); }
      CHECK(q->cache_info().state == PspTexPackCacheInfo::Ready);
      const auto h0 = q->stats().cache_hits; CHECK(q->resolve_ex(k, 2, &r) == 1 && q->stats().cache_hits == h0 + 1);
    }
    // damaged cache -> refused (header hash), never crashes
    for (const auto& e : fs::directory_iterator(cdir)) { std::fstream f(e.path(), std::ios::in | std::ios::out | std::ios::binary); f.seekp(40); f.put('\x5a'); }
    { auto q = PspTexPack::open(root.string(), &m); q->set_cache(true, cdir.string()); q->set_async(false); PspTexPack::Result r; CHECK(q->resolve_ex(k, 2, &r) == 1); CHECK(q->stats().cache_hits == 0); }
  }
  fs::remove_all(root);
  std::printf("psp_texpack_tests: %d failures\n", fails); return fails != 0;
}
