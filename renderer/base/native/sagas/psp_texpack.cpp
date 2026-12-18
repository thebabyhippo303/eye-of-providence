// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#include "psp_texpack.h"
#include "../../include/nimbus/pack_preload_only.hpp"   // 2.2 per game: this (the old, decode-at-first-draw pack) refuses for a preload-only game
#include "../../include/nimbus/dev_env.hpp"   // 2.2 NOPROF: dev / capture / profiling switches, NULL in a final release renderer
#include "../../graphics/gecore/include/gecore/ge_mip_chain.hpp"
#include "../../graphics/gecore/include/gecore/ge_pack_keys.hpp"
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <png.h>
#if defined(NIMBUS_TEXPACK_ZSTD)
#include <zstd.h>
#endif
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>
#else
#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif
#if defined(__ANDROID__)   // Android packs hold WebP (lossy RGB, lossless alpha) and PNG fallbacks: AImageDecoder like agb_assets.cpp
#include <android/imagedecoder.h>
#endif

namespace fs = std::filesystem;
namespace nimbus::sagas {
namespace {
using Clock = std::chrono::steady_clock;
double ms_since(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

// "Nx" with N in 2..16 (the tier folder rule shared with the other games)
unsigned tier_of(const std::string& name) {
  if (name.size() < 2 || name.back() != 'x') return 0;
  unsigned n = 0;
  for (size_t i = 0; i + 1 < name.size(); i++) { if (name[i] < '0' || name[i] > '9') return 0; n = n * 10 + unsigned(name[i] - '0'); if (n > 99) return 0; }
  return n >= 2 && n <= 16 ? n : 0;
}
bool has_prefix(const std::string& s, const char* p) { return s.compare(0, std::strlen(p), p) == 0; }

bool read_file(const fs::path& p, std::string* out) {
  std::ifstream f(p, std::ios::binary); if (!f) return false;
  std::ostringstream ss; ss << f.rdbuf(); *out = ss.str(); return true;
}
uint64_t fnv64(const void* d, size_t n, uint64_t h = 1469598103934665603ull) {
  const unsigned char* p = static_cast<const unsigned char*>(d); for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; } return h;
}

// Decode a PNG to straight RGBA8 (no gamma, no alpha change). Returns false on any error.
bool decode_png(const fs::path& path, std::vector<uint8_t>* rgba, uint32_t* w, uint32_t* h) {
  FILE* fp = std::fopen(path.string().c_str(), "rb"); if (!fp) return false;
  png_structp pn = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
  png_infop info = pn ? png_create_info_struct(pn) : nullptr;
  if (!pn || !info) { if (pn) png_destroy_read_struct(&pn, nullptr, nullptr); std::fclose(fp); return false; }
  std::vector<png_bytep> rows;
  if (setjmp(png_jmpbuf(pn))) { png_destroy_read_struct(&pn, &info, nullptr); std::fclose(fp); return false; }
  png_init_io(pn, fp); png_read_info(pn, info);
  png_uint_32 W = png_get_image_width(pn, info), H = png_get_image_height(pn, info);
  const int ct = png_get_color_type(pn, info), bd = png_get_bit_depth(pn, info);
  if (W == 0 || H == 0 || W > 16384 || H > 16384) png_error(pn, "size");
  if (ct == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(pn);
  if (ct == PNG_COLOR_TYPE_GRAY && bd < 8) png_set_expand_gray_1_2_4_to_8(pn);
  if (png_get_valid(pn, info, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(pn);
  if (bd == 16) png_set_strip_16(pn);
  if (ct == PNG_COLOR_TYPE_GRAY || ct == PNG_COLOR_TYPE_GRAY_ALPHA) png_set_gray_to_rgb(pn);
  if (!(ct & PNG_COLOR_MASK_ALPHA) && !png_get_valid(pn, info, PNG_INFO_tRNS)) png_set_add_alpha(pn, 0xFF, PNG_FILLER_AFTER);
  png_read_update_info(pn, info);
  if (png_get_rowbytes(pn, info) != size_t(W) * 4) png_error(pn, "format");
  rgba->resize(size_t(W) * H * 4); rows.resize(H);
  for (png_uint_32 y = 0; y < H; y++) rows[y] = rgba->data() + size_t(y) * W * 4;
  png_read_image(pn, rows.data()); png_read_end(pn, nullptr);
  png_destroy_read_struct(&pn, &info, nullptr); std::fclose(fp);
  *w = W; *h = H; return true;
}

#if defined(__ANDROID__)
bool decode_android(const fs::path& path, std::vector<uint8_t>* rgba, uint32_t* w, uint32_t* h) {
  const int fd = open(path.c_str(), O_RDONLY); if (fd < 0) return false;
  AImageDecoder* dec = nullptr; if (AImageDecoder_createFromFd(fd, &dec) != ANDROID_IMAGE_DECODER_SUCCESS) { close(fd); return false; }
  const AImageDecoderHeaderInfo* info = AImageDecoder_getHeaderInfo(dec);
  const unsigned W = unsigned(AImageDecoderHeaderInfo_getWidth(info)), H = unsigned(AImageDecoderHeaderInfo_getHeight(info));
  bool ok = W && H && W <= 16384 && H <= 16384;
  if (ok) ok = AImageDecoder_setAndroidBitmapFormat(dec, ANDROID_BITMAP_FORMAT_RGBA_8888) == ANDROID_IMAGE_DECODER_SUCCESS;
  if (ok) ok = AImageDecoder_setUnpremultipliedRequired(dec, true) == ANDROID_IMAGE_DECODER_SUCCESS;   // straight RGBA: alpha stays in the original 0..M range
  if (ok) { rgba->resize(size_t(W) * H * 4); ok = AImageDecoder_decodeImage(dec, rgba->data(), size_t(W) * 4, rgba->size()) == ANDROID_IMAGE_DECODER_SUCCESS; }
  AImageDecoder_delete(dec); close(fd); if (ok) { *w = W; *h = H; } return ok;
}
#endif
bool decode_image(const fs::path& path, std::vector<uint8_t>* rgba, uint32_t* w, uint32_t* h) {
#if defined(__ANDROID__)
  return decode_android(path, rgba, w, h);
#else
  return decode_png(path, rgba, w, h);   // WebP (Android packs) is not decoded on desktop: such a file counts as a decode failure
#endif
}

size_t chain_bytes(uint32_t w, uint32_t h, unsigned levels) {
  size_t n = 0; for (unsigned l = 0; l < levels; l++) n += size_t(std::max(1u, w >> l)) * std::max(1u, h >> l) * 4; return n;
}

// ---------------------------------------------------------------------------------------------------------------------------------
// PACK-CACHE: cache file format v1 ("NPSPTXC1"), native little-endian, one file per tier:
//   [0, 4096)            CacheHeader (256 bytes used, rest zero)
//   [4096, index_off)    image data, each entry 64-byte aligned: level 0 then each mip level, tightly packed (the layout resolve_ex hands out)
//   [index_off, ...)     CacheEntry[count], sorted by key name
//   [strings_off, ...)   key names (no terminator), referenced by name_off/name_len
// texel_format 0 = RGBA8 straight alpha (alpha in the original 0..M range); 1 = BC7, 2 = ASTC 4x4 are reserved for the KTX2/UASTC pack v2
// (GPU block data per level, same chain order). codec 0 = raw (served straight from the mapping), 1 = zstd frame of the whole chain.
// status 0 = ok, 1 = the source image could not be decoded, 2 = wrong size (not tier x stored size): both are cached misses.
// Validity: magic + version + header_hash, keys_version == NGE_KEYS_VERSION, tier, manifest hash, file-list fingerprint (sorted name+size+mtime
// of the tier folder), count, file size. Anything else = rebuild (the tier folders are the source; the cache is derived).
constexpr char kMagic[8] = {'N', 'P', 'S', 'P', 'T', 'X', 'C', '1'};
constexpr uint32_t kVersion = 1, kDataOff = 4096, kAlign = 64, kMipFilterBox1 = 1;
struct CacheHeader {
  char magic[8]; uint32_t version, header_bytes, keys_version, tier, count, flags;   // flags bit0: mip chains present
  uint64_t manifest_hash, files_fp, index_off, strings_off, strings_bytes, data_off, file_bytes, raw_bytes;
  uint32_t mip_filter, codecs;   // codecs: bit0 raw entries present, bit1 zstd entries present
  uint64_t build_us, reserved[13];
  uint64_t header_hash;          // FNV-1a 64 of every byte before this field
};
static_assert(sizeof(CacheHeader) == 224, "cache header layout");
struct CacheEntry {
  uint32_t name_off, name_len, w, h;
  uint16_t levels; uint8_t texel_format, codec; uint32_t status;
  uint64_t off, stored_bytes;
};
static_assert(sizeof(CacheEntry) == 40, "cache entry layout");

struct MappedFile {
  const uint8_t* p = nullptr; size_t n = 0;
#if defined(_WIN32)
  HANDLE fh = INVALID_HANDLE_VALUE, mh = nullptr;
#endif
  bool open(const fs::path& path) {
#if defined(_WIN32)
    fh = CreateFileW(path.wstring().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (fh == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz; if (!GetFileSizeEx(fh, &sz) || sz.QuadPart <= 0) return false; n = size_t(sz.QuadPart);
    mh = CreateFileMappingW(fh, nullptr, PAGE_READONLY, 0, 0, nullptr); if (!mh) return false;
    p = static_cast<const uint8_t*>(MapViewOfFile(mh, FILE_MAP_READ, 0, 0, 0)); return p != nullptr;
#else
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC); if (fd < 0) return false;
    struct stat sb; if (fstat(fd, &sb) != 0 || sb.st_size <= 0) { ::close(fd); return false; }
    n = size_t(sb.st_size); void* m = mmap(nullptr, n, PROT_READ, MAP_SHARED, fd, 0); ::close(fd);
    if (m == MAP_FAILED) { n = 0; return false; }
    p = static_cast<const uint8_t*>(m); return true;
#endif
  }
  ~MappedFile() {
#if defined(_WIN32)
    if (p) UnmapViewOfFile(p); if (mh) CloseHandle(mh); if (fh != INVALID_HANDLE_VALUE) CloseHandle(fh);
#else
    if (p) munmap(const_cast<uint8_t*>(p), n);
#endif
  }
};
struct Cache {
  MappedFile map; const CacheHeader* hd = nullptr; const CacheEntry* ents = nullptr; const char* names = nullptr;
  std::unordered_map<std::string_view, uint32_t> idx; std::string path;
};
struct CacheExpect { uint32_t tier = 0, count = 0; uint64_t manifest_hash = 0, files_fp = 0; };

std::unique_ptr<Cache> load_cache(const fs::path& path, const CacheExpect& ex, std::string* why) {
  if (nimbus::packs::preload_only()) return nullptr;   // per game (nimbus/pack_preload_only.hpp)
  auto say = [&](const std::string& m) { if (why) *why = m; return nullptr; };
  std::error_code ec; if (!fs::is_regular_file(path, ec)) return say("no cache file");
  auto c = std::make_unique<Cache>(); c->path = path.string();
  if (!c->map.open(path)) return say("cannot map " + path.string());
  if (c->map.n < kDataOff) return say("cache file too short");
  const auto* h = reinterpret_cast<const CacheHeader*>(c->map.p);
  if (std::memcmp(h->magic, kMagic, 8) != 0 || h->version != kVersion || h->header_bytes != sizeof(CacheHeader)) return say("not a v1 cache file");
  if (fnv64(h, offsetof(CacheHeader, header_hash)) != h->header_hash) return say("cache header damaged");
  if (h->keys_version != uint32_t(NGE_KEYS_VERSION)) return say("cache made for another key scheme");
  if (h->tier != ex.tier || h->count != ex.count) return say("cache is for another tier / image count");
  if (h->manifest_hash != ex.manifest_hash) return say("pack manifest changed");
  if (h->files_fp != ex.files_fp) return say("pack files changed");
  if (h->file_bytes != c->map.n || h->mip_filter != kMipFilterBox1) return say("cache file size / mip filter mismatch (incomplete write?)");
  if (h->index_off < h->data_off || h->index_off + uint64_t(h->count) * sizeof(CacheEntry) > h->strings_off || h->strings_off + h->strings_bytes > c->map.n) return say("cache index out of range");
  c->hd = h; c->ents = reinterpret_cast<const CacheEntry*>(c->map.p + h->index_off); c->names = reinterpret_cast<const char*>(c->map.p + h->strings_off);
  c->idx.reserve(h->count * 2);
  for (uint32_t i = 0; i < h->count; i++) {
    const CacheEntry& e = c->ents[i];
    if (uint64_t(e.name_off) + e.name_len > h->strings_bytes) return say("cache entry name out of range");
    if (e.status == 0 && (e.off < h->data_off || e.off + e.stored_bytes > h->index_off || e.levels < 1 || e.levels > 16 || e.texel_format != 0 || e.codec > 1)) return say("cache entry out of range");
    if (e.status == 0 && e.codec == 0 && e.stored_bytes != chain_bytes(e.w, e.h, e.levels)) return say("cache entry size mismatch");
    c->idx.emplace(std::string_view(c->names + e.name_off, e.name_len), i);
  }
#if !defined(_WIN32)
  // a small cache (the 2x lite tier on a phone) is read ahead by the kernel so first uses do not fault on storage; big ones fault in on demand
  const long pages = sysconf(_SC_PHYS_PAGES), psz = sysconf(_SC_PAGESIZE);
  if (pages > 0 && psz > 0 && uint64_t(c->map.n) <= uint64_t(pages) * uint64_t(psz) / 4) madvise(const_cast<uint8_t*>(c->map.p), c->map.n, MADV_WILLNEED);
#endif
  return c;
}

void lower_this_thread(const char* name) {
#if defined(__linux__) || defined(__ANDROID__)
  pthread_setname_np(pthread_self(), name);
  setpriority(PRIO_PROCESS, pid_t(syscall(SYS_gettid)), 10);   // background build: below the game's threads
#elif defined(_WIN32)
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL); (void)name;
#else
  (void)name;
#endif
}

struct BuildSpec {
  unsigned tier = 0; CacheExpect ex; fs::path dir, out; std::vector<std::pair<std::string, std::string>> files;   // sorted (stem, file name)
  bool zstd = false; int zlevel = 1; unsigned threads = 2;
};
struct Builder {
  BuildSpec spec; std::thread th; std::atomic<bool> cancel{false}, finished{false}; std::atomic<uint32_t> done{0};
  std::unique_ptr<Cache> result; std::string message; double build_ms = 0, load_ms = 0; bool ok = false;
};

// Decode every image of the tier (N low-priority threads), write tmp, fsync, rename, map the result.
void run_build(Builder& B) {
  if (nimbus::packs::preload_only()) return;   // per game
  lower_this_thread("psp-texcache");
  const BuildSpec& S = B.spec; const auto t0 = Clock::now();
  std::error_code ec; fs::create_directories(S.out.parent_path(), ec);
  char sfx[48]; std::snprintf(sfx, sizeof sfx, ".tmp%lld", (long long)std::chrono::steady_clock::now().time_since_epoch().count());
  const fs::path tmp = S.out.string() + sfx;
  FILE* f = std::fopen(tmp.string().c_str(), "wb");
  auto fail = [&](const std::string& m) { if (f) std::fclose(f); f = nullptr; fs::remove(tmp, ec); B.message = m; B.ok = false; B.build_ms = ms_since(t0); B.finished = true; };
  if (!f) return fail("cannot write the texture cache in " + S.out.parent_path().string());
  std::vector<CacheEntry> ents(S.files.size()); std::string names;
  for (size_t i = 0; i < S.files.size(); i++) { ents[i] = CacheEntry{}; ents[i].name_off = uint32_t(names.size()); ents[i].name_len = uint32_t(S.files[i].first.size()); names += S.files[i].first; }
  { std::vector<uint8_t> zero(kDataOff, 0); if (std::fwrite(zero.data(), 1, zero.size(), f) != zero.size()) return fail("cache write failed (disk full?)"); }
  std::mutex wm; uint64_t pos = kDataOff, raw_total = 0; bool werr = false; uint32_t codecs = 0; std::atomic<size_t> next{0};
  auto worker = [&] {
    lower_this_thread("psp-texcache");
    std::vector<uint8_t> px, z;
    for (;;) {
      if (B.cancel.load(std::memory_order_relaxed)) return;
      const size_t i = next.fetch_add(1); if (i >= S.files.size()) return;
      CacheEntry& e = ents[i]; uint32_t W = 0, H = 0;
      unsigned kw = 0, kh = 0; if (std::sscanf(S.files[i].first.c_str(), "tex1_%ux%u_", &kw, &kh) != 2) kw = kh = 0;
      if (!decode_image(S.dir / S.files[i].second, &px, &W, &H)) { e.status = 1; B.done++; continue; }
      e.w = W; e.h = H;
      if (kw && (W != kw * S.tier || H != kh * S.tier)) { e.status = 2; B.done++; continue; }
      e.levels = uint16_t(gecore::append_pack_mips(&px, W, H)); e.texel_format = 0;
      const uint8_t* src = px.data(); size_t n = px.size(); e.codec = 0;
#if defined(NIMBUS_TEXPACK_ZSTD)
      if (S.zstd) {
        z.resize(ZSTD_compressBound(px.size())); const size_t zn = ZSTD_compress(z.data(), z.size(), px.data(), px.size(), S.zlevel);
        if (!ZSTD_isError(zn) && zn < px.size() - px.size() / 16) { src = z.data(); n = zn; e.codec = 1; }
      }
#endif
      std::lock_guard<std::mutex> lk(wm);
      if (werr) return;
      const uint64_t pad = (kAlign - pos % kAlign) % kAlign; static const uint8_t zeros[kAlign] = {};
      if ((pad && std::fwrite(zeros, 1, pad, f) != pad) || std::fwrite(src, 1, n, f) != n) { werr = true; return; }
      e.off = pos + pad; e.stored_bytes = n; pos = e.off + n; raw_total += px.size(); codecs |= e.codec ? 2u : 1u; B.done++;
    }
  };
  std::vector<std::thread> ws; for (unsigned i = 0; i < std::max(1u, S.threads); i++) ws.emplace_back(worker);
  for (auto& t : ws) t.join();
  if (B.cancel) return fail("cancelled");
  if (werr) return fail("cache write failed (disk full?) in " + S.out.parent_path().string());
  const uint64_t pad = (kAlign - pos % kAlign) % kAlign; static const uint8_t zeros[kAlign] = {};
  CacheHeader h{}; std::memcpy(h.magic, kMagic, 8); h.version = kVersion; h.header_bytes = sizeof(CacheHeader); h.keys_version = uint32_t(NGE_KEYS_VERSION);
  h.tier = S.tier; h.count = uint32_t(ents.size()); h.flags = 1; h.manifest_hash = S.ex.manifest_hash; h.files_fp = S.ex.files_fp;
  h.data_off = kDataOff; h.index_off = pos + pad; h.strings_off = h.index_off + ents.size() * sizeof(CacheEntry); h.strings_bytes = names.size();
  h.file_bytes = h.strings_off + h.strings_bytes; h.raw_bytes = raw_total; h.mip_filter = kMipFilterBox1; h.codecs = codecs;
  h.build_us = uint64_t(ms_since(t0) * 1000.0);
  h.header_hash = fnv64(&h, offsetof(CacheHeader, header_hash));
  bool ok = (!pad || std::fwrite(zeros, 1, pad, f) == pad) && std::fwrite(ents.data(), sizeof(CacheEntry), ents.size(), f) == ents.size() &&
            std::fwrite(names.data(), 1, names.size(), f) == names.size() && std::fseek(f, 0, SEEK_SET) == 0 && std::fwrite(&h, sizeof h, 1, f) == 1 && std::fflush(f) == 0;
#if defined(_WIN32)
  ok = ok && _commit(_fileno(f)) == 0;
#else
  ok = ok && fsync(fileno(f)) == 0;
#endif
  ok = std::fclose(f) == 0 && ok; f = nullptr;
  if (!ok) return fail("cache write failed (disk full?) in " + S.out.parent_path().string());
#if defined(_WIN32)
  fs::remove(S.out, ec);   // (rename does not replace on Windows; the old file is not mapped: it failed validation)
#endif
  fs::rename(tmp, S.out, ec); if (ec) return fail("cannot rename the texture cache into place: " + ec.message());
  B.build_ms = ms_since(t0);
  const auto l0 = Clock::now(); std::string why; B.result = load_cache(S.out, S.ex, &why); B.load_ms = ms_since(l0);
  B.ok = bool(B.result); B.message = B.ok ? "built" : "built but did not validate: " + why;
  B.finished = true;
}

bool dir_writable(const fs::path& d) {
  std::error_code ec; fs::create_directories(d, ec); if (!fs::is_directory(d, ec)) return false;
  const fs::path probe = d / ".nimbus-write-probe"; FILE* f = std::fopen(probe.string().c_str(), "wb"); if (!f) return false;
  std::fclose(f); fs::remove(probe, ec); return true;
}
}  // namespace

int psp_texpack_check_keys_version(const char* text, size_t n, int renderer_version, bool allow_unversioned, std::string* msg) {
  auto say = [&](const char* m) { if (msg) *msg = m; };
  const std::string s(text ? text : "", text ? n : 0);
  const size_t k = s.find("\"keys_version\"");
  if (k == std::string::npos) {
    if (allow_unversioned) { say("HD pack has no keys_version (accepted: unversioned override)"); return 1; }
    say("HD pack was made for an older key scheme: rebuild (manifest has no keys_version)"); return 0;
  }
  size_t i = s.find(':', k); if (i == std::string::npos) { say("HD pack manifest is damaged (keys_version without a value)"); return 0; }
  i++; while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) i++;
  if (i >= s.size() || s[i] < '0' || s[i] > '9') { say("HD pack manifest keys_version is not a number"); return 0; }
  long v = 0; while (i < s.size() && s[i] >= '0' && s[i] <= '9' && v < 100000) v = v * 10 + (s[i++] - '0');
  if (i < s.size() && (s[i] == '.' || s[i] == '"' || s[i] == 'e')) { say("HD pack manifest keys_version is not an integer"); return 0; }
  if (v < renderer_version) { say("HD pack was made for an older key scheme: rebuild"); return 0; }
  if (v > renderer_version) { say("This HD pack requires a newer version of Eye of Providence."); return 0; }
  say("HD pack keys_version accepted"); return 1;
}

struct PspTexPack::Impl { NIMBUS_TP_PS2_MEMBER
  std::string root, manifest_path, manifest_hash = "none"; int keys_version = 0; uint64_t manifest_h64 = 0;
  std::vector<unsigned> tiers;
  std::unordered_map<unsigned, std::unordered_map<std::string, std::string>> files;   // tier -> key stem -> file name
  std::unordered_map<unsigned, fs::path> dirs;
  std::unordered_map<unsigned, uint64_t> files_fp;   // tier -> fingerprint of the sorted (name, size) list
  NgeTexKeyIndex* index = nullptr;
  std::unordered_map<unsigned, std::unordered_map<std::string, PspTexPack::Result>> prepared;
  bool prepared_all = false, gpu_blocks = false;
  std::unordered_map<unsigned,std::unordered_map<std::string,gecore::PackDdsInfo>> block_info;
  std::vector<uint8_t> buf; PspTexPackStats st;
  std::unordered_set<std::string> miss_set; std::vector<std::string> missed;
  // async decode (HD-LIVE-2): the stand-in while the tier's cache is being built
  struct Job { enum S { Queued, Running, Done, Failed } s = Queued; fs::path path; unsigned kw = 0, kh = 0, tier = 0; bool mips = true; std::vector<uint8_t> data; uint32_t w = 0, h = 0, levels = 1; };
  bool async = false, mips = true, stop = false;
  std::mutex m; std::condition_variable cv; std::deque<std::shared_ptr<Job>> q; std::unordered_map<std::string, std::shared_ptr<Job>> jobs; std::vector<std::thread> workers; bool workers_on = false;
  // PACK-CACHE (render thread unless noted)
  bool cache_on = false; fs::path cache_dir; bool cache_dir_local = false;
  std::unordered_map<unsigned, std::unique_ptr<Cache>> caches; std::unordered_set<unsigned> cache_tried; std::deque<unsigned> build_q;
  std::shared_ptr<Builder> builder;
  mutable std::mutex im; PspTexPackCacheInfo info; std::shared_ptr<Builder> info_builder;   // im guards info / info_builder (UI thread reads)

  void work() {
    if (nimbus::packs::preload_only()) return;   // per game
    for (;;) {
      std::shared_ptr<Job> j;
      { std::unique_lock<std::mutex> lk(m); cv.wait(lk, [&] { return stop || !q.empty(); }); if (stop) return; j = q.front(); q.pop_front(); j->s = Job::Running; }
      std::vector<uint8_t> px; uint32_t W = 0, H = 0; const auto t0 = Clock::now();
      bool ok = decode_image(j->path, &px, &W, &H) && (!j->kw || (W == j->kw * j->tier && H == j->kh * j->tier));
      const double dms = ms_since(t0); unsigned lv = 1; double mms = 0;
      if (ok && j->mips) { const auto t1 = Clock::now(); lv = gecore::append_pack_mips(&px, W, H); mms = ms_since(t1); }
      std::lock_guard<std::mutex> lk(m);
      st.decode_ms += dms; st.mip_ms += mms; if (!ok) { st.decode_failures++; }
      if (ok) { j->data = std::move(px); j->w = W; j->h = H; j->levels = lv; j->s = Job::Done; } else j->s = Job::Failed;
    }
  }
  void start_workers() {
    if (workers_on) return;
    for (auto& t : workers) if (t.joinable()) t.join();   // stopped earlier (cache arrived), long finished
    workers.clear(); { std::lock_guard<std::mutex> lk(m); stop = false; } workers_on = true;
    for (int i = 0; i < 2; i++) workers.emplace_back([this] {
#if defined(__linux__) || defined(__ANDROID__)
      pthread_setname_np(pthread_self(), "psp-texpack");   // profilers: not the render thread (std::thread inherits the creator's name)
#endif
      work(); });
  }
  void stop_workers() {   // no join: a worker finishing its current decode exits right after (joined on the next start or in the destructor)
    if (!workers_on) return;
    { std::lock_guard<std::mutex> lk(m); stop = true; q.clear(); jobs.clear(); } cv.notify_all(); workers_on = false;
  }
  void note_miss(const std::string& k, unsigned t) {
    static const size_t cap = [] { const char* e = NIMBUS_DEVENV("NIMBUS_PSP_TEX_MISS_MAX"); return e && *e ? size_t(std::max(64L, std::atol(e))) : size_t(256); }();   // FIX17 item 6: raise to list every run-time-only key
    if (missed.size() >= cap || !miss_set.insert(k).second) return;
    missed.push_back(k);
    if (missed.size() <= (cap > 256 ? cap : 64)) std::fprintf(stderr, "[psp] texpack miss %zu (tier %ux): %s\n", missed.size(), t, k.c_str());
  }
  fs::path cache_file(unsigned t) const {
    char n[64];
    if (cache_dir_local) std::snprintf(n, sizeof n, "psp-%ux.nptc", t);
    else std::snprintf(n, sizeof n, "psp-%016llx-%ux.nptc", (unsigned long long)fnv64(root.data(), root.size()), t);
    return cache_dir / n;
  }
  CacheExpect expect(unsigned t) { CacheExpect e; e.tier = t; e.count = uint32_t(files[t].size()); e.manifest_hash = manifest_h64; e.files_fp = files_fp[t]; return e; }
  std::shared_ptr<Builder> make_builder(unsigned t) {
    auto b = std::make_shared<Builder>(); BuildSpec& S = b->spec; S.tier = t; S.ex = expect(t); S.dir = dirs[t]; S.out = cache_file(t);
    for (const auto& kv : files[t]) S.files.emplace_back(kv.first, kv.second);
    std::sort(S.files.begin(), S.files.end());
    // storage: raw RGBA8 + mips unless the free space is short (then zstd per image); NIMBUS_PSP_TEX_CACHE_CODEC=raw|zstd forces one
    uint64_t est = 0; for (const auto& f : S.files) { unsigned kw = 0, kh = 0; if (std::sscanf(f.first.c_str(), "tex1_%ux%u_", &kw, &kh) == 2) est += chain_bytes(kw * t, kh * t, 32); }
    const char* ce = std::getenv("NIMBUS_PSP_TEX_CACHE_CODEC"); const std::string codec = ce ? ce : "auto";
    std::error_code ec; fs::create_directories(cache_dir, ec); const auto sp = fs::space(cache_dir, ec);
    {  // leftovers of a build that was killed with the process (a live build rewrites its tmp file continuously: only files idle > 5 min go)
      const std::string pre = S.out.filename().string() + ".tmp"; const auto now = fs::file_time_type::clock::now();
      for (const auto& e : fs::directory_iterator(cache_dir, ec)) {
        std::error_code e2; const std::string fn = e.path().filename().string();
        if (fn.rfind(pre, 0) == 0 && e.is_regular_file(e2) && now - e.last_write_time(e2) > std::chrono::minutes(5)) fs::remove(e.path(), e2);
      }
    }
#if defined(NIMBUS_TEXPACK_ZSTD)
    S.zstd = codec == "zstd" || (codec != "raw" && !ec && sp.available < est + (uint64_t(2) << 30));
#endif
    if (const char* zl = NIMBUS_DEVENV("NIMBUS_PSP_TEX_CACHE_ZLEVEL")) S.zlevel = std::max(1, std::min(19, std::atoi(zl)));
    const unsigned hw = std::max(1u, std::thread::hardware_concurrency());
    S.threads = std::max(1u, std::min(4u, hw / 2));
    if (const char* th = NIMBUS_DEVENV("NIMBUS_PSP_TEX_CACHE_THREADS")) S.threads = unsigned(std::max(1, std::min(16, std::atoi(th))));
    std::fprintf(stderr, "[psp] texture cache: building %ux (%zu images, %.0f MB decoded with mips, %s, %u threads) -> %s\n", t, S.files.size(), est / 1048576.0,
                 S.zstd ? "zstd" : "raw RGBA8", S.threads, S.out.string().c_str());
    return b;
  }
  void set_info_locked(unsigned t) {   // info for tier t from the render thread's state (caller holds im)
    const bool failed_here = info.state == PspTexPackCacheInfo::Failed && info.tier == t;
    info.tier = t; info.zstd = false; info.done = info.total = 0;
    auto c = caches.find(t);
    if (c != caches.end()) { info.state = PspTexPackCacheInfo::Ready; info.path = c->second->path; info.file_bytes = c->second->hd->file_bytes; info.raw_bytes = c->second->hd->raw_bytes; info.zstd = (c->second->hd->codecs & 2) != 0; info_builder.reset(); return; }
    if (builder && builder->spec.tier == t) { info.state = PspTexPackCacheInfo::Building; info.path = builder->spec.out.string(); info.total = uint32_t(builder->spec.files.size()); info.zstd = builder->spec.zstd; info_builder = builder; return; }
    info_builder.reset();
    if (!failed_here) info.state = cache_on ? PspTexPackCacheInfo::Building : PspTexPackCacheInfo::Off;
  }
  // Poll the background build; returns the ready cache of tier t (loads it from disk, or queues its build, the first time t is asked for).
  Cache* cache_for(unsigned t) {
    if (builder && builder->finished.load(std::memory_order_acquire)) {
      if (builder->th.joinable()) builder->th.join();
      const unsigned bt = builder->spec.tier;
      std::lock_guard<std::mutex> lk(im);
      if (builder->ok) {
        caches[bt] = std::move(builder->result); info.build_ms = builder->build_ms; info.load_ms = builder->load_ms;
        std::fprintf(stderr, "[psp] texture cache %ux ready: built in %.1f s, %.1f MB on disk (%.1f MB decoded), mapped in %.1f ms: %s\n", bt, builder->build_ms / 1000.0,
                     caches[bt]->hd->file_bytes / 1048576.0, caches[bt]->hd->raw_bytes / 1048576.0, builder->load_ms, caches[bt]->path.c_str());
      } else {
        info.state = PspTexPackCacheInfo::Failed; info.tier = bt; info.message = builder->message;
        std::fprintf(stderr, "[psp] texture cache %ux NOT built: %s (the pack keeps decoding at run time)\n", bt, builder->message.c_str());
      }
      builder.reset(); info_builder.reset();
      if (!build_q.empty()) { const unsigned nt = build_q.front(); build_q.pop_front(); builder = make_builder(nt); auto* b = builder.get(); builder->th = std::thread([b] { run_build(*b); }); }
      set_info_locked(t);
    }
    auto it = caches.find(t); if (it != caches.end()) { if (workers_on) stop_workers(); return it->second.get(); }
    if (!cache_tried.insert(t).second) return nullptr;
    // first time this tier is asked for: map an existing cache, else build it in the background
    const auto l0 = Clock::now(); std::string why; auto c = load_cache(cache_file(t), expect(t), &why); const double lms = ms_since(l0);
    std::lock_guard<std::mutex> lk(im);
    if (c) {
      std::fprintf(stderr, "[psp] texture cache %ux: mapped %s (%u images, %.1f MB, %s) in %.2f ms\n", t, c->path.c_str(), c->hd->count, c->hd->file_bytes / 1048576.0,
                   (c->hd->codecs & 2) ? "zstd" : "raw", lms);
      info.load_ms = lms; info.build_ms = 0; Cache* r = (caches[t] = std::move(c)).get(); set_info_locked(t); return r;
    }
    std::fprintf(stderr, "[psp] texture cache %ux: %s -> building it in the background (originals/run-time decode until it is ready)\n", t, why.c_str());
    if (!builder) { builder = make_builder(t); auto* b = builder.get(); builder->th = std::thread([b] { run_build(*b); }); }
    else build_q.push_back(t);
    set_info_locked(t); return nullptr;
  }
};
PspTexPack::PspTexPack() : p_(new Impl) {}
PspTexPack::~PspTexPack() {
  if (p_) {
    if (p_->builder) { p_->builder->cancel = true; if (p_->builder->th.joinable()) p_->builder->th.join(); }
    { std::lock_guard<std::mutex> lk(p_->m); p_->stop = true; } p_->cv.notify_all(); for (auto& t : p_->workers) if (t.joinable()) t.join();
  }
  if (p_ && p_->index) nge_texkey_index_free(p_->index);
}
void PspTexPack::set_mips(bool on) { p_->mips = on; }
bool PspTexPack::async() const { return p_->async; }
void PspTexPack::set_async(bool on) {
  Impl& I = *p_; if (on == I.async) return;
  I.async = on; if (!on) I.stop_workers();   // (started lazily by resolve_ex, only while a tier has no ready cache)
}
void PspTexPack::set_cache(bool on, const std::string& dir) {
  Impl& I = *p_; I.cache_on = on; if (!on) return;
  if (!dir.empty()) { I.cache_dir = dir; I.cache_dir_local = false; }
  else if (const char* e = NIMBUS_DEVENV("NIMBUS_PSP_TEX_CACHE_DIR"); e && *e) { I.cache_dir = e; I.cache_dir_local = false; }
  else if (dir_writable(fs::path(I.root) / ".nimbus-cache")) { I.cache_dir = fs::path(I.root) / ".nimbus-cache"; I.cache_dir_local = true; }
  else if (const char* fb = NIMBUS_DEVENV("NIMBUS_PSP_TEX_CACHE_FALLBACK"); fb && *fb) { I.cache_dir = fb; I.cache_dir_local = false; }
  else {
    const char* x = std::getenv("XDG_CACHE_HOME"); const char* h = std::getenv("HOME");
#if defined(_WIN32)
    if (!h) h = std::getenv("LOCALAPPDATA");
#endif
    I.cache_dir = (x && *x) ? fs::path(x) / "nimbus" / "psp-texcache" : (h && *h) ? fs::path(h) / ".cache" / "nimbus" / "psp-texcache" : fs::temp_directory_path() / "nimbus-psp-texcache";
    I.cache_dir_local = false;
  }
  std::lock_guard<std::mutex> lk(I.im); I.info.path = I.cache_dir.string();
}
bool PspTexPack::cache_prepare(unsigned wanted_tier) {
  Impl& I = *p_; if (!I.cache_on) return false;
  const unsigned t = pick_tier(wanted_tier); if (!t) return false;
  const auto t0 = Clock::now(); auto last = t0; unsigned last_done = ~0u;
  for (;;) {
    if (I.cache_for(t)) return true;
    const auto info = cache_info();
    if (info.state == PspTexPackCacheInfo::Failed) return false;
    if (ms_since(last) > 2000 || info.done != last_done) { if (ms_since(last) > 2000) { last = Clock::now(); last_done = info.done; std::fprintf(stderr, "[psp] texture cache %ux: building %u/%u images (%.0f s)\n", t, info.done, info.total, ms_since(t0) / 1000.0); } }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
}
bool PspTexPack::cache_begin(unsigned wanted_tier) {
  Impl& I = *p_; if (!I.cache_on) return false;
  const unsigned t = pick_tier(wanted_tier); if (!t) return false;
  return I.cache_for(t) != nullptr;
}
PspTexPackCacheInfo PspTexPack::cache_info() const {
  std::lock_guard<std::mutex> lk(p_->im); PspTexPackCacheInfo r = p_->info;
  if (r.state == PspTexPackCacheInfo::Building && p_->info_builder) r.done = p_->info_builder->done.load(std::memory_order_relaxed);
  return r;
}
bool PspTexPack::build_cache_now(unsigned tier, std::string* message) {
  Impl& I = *p_; if (!I.cache_on) set_cache(true);
  if (I.dirs.find(tier) == I.dirs.end()) { if (message) *message = "no such tier"; return false; }
  I.cache_tried.insert(tier);
  if (I.builder) { I.builder->cancel = true; if (I.builder->th.joinable()) I.builder->th.join(); I.builder.reset(); std::lock_guard<std::mutex> lk(I.im); I.info_builder.reset(); }
  if (I.caches.count(tier)) { if (message) *message = "already mapped"; return true; }
  {  // a valid cache on disk is kept (the tool and pack installers call this unconditionally)
    const auto l0 = Clock::now(); std::string why; auto c = load_cache(I.cache_file(tier), I.expect(tier), &why);
    if (c) { std::lock_guard<std::mutex> lk(I.im); I.info.load_ms = ms_since(l0); I.info.build_ms = 0; I.caches[tier] = std::move(c); I.set_info_locked(tier); if (message) *message = "valid cache kept"; return true; }
  }
  auto b = I.make_builder(tier); run_build(*b);
  if (message) *message = b->message;
  if (!b->ok) return false;
  std::lock_guard<std::mutex> lk(I.im); I.info.build_ms = b->build_ms; I.info.load_ms = b->load_ms;
  I.caches[tier] = std::move(b->result); I.set_info_locked(tier); return true;
}
const std::vector<std::string>& PspTexPack::missed_keys() const { return p_->missed; }
const std::vector<unsigned>& PspTexPack::tiers() const { return p_->tiers; }
const NgeTexKeyIndex* PspTexPack::index() const { return p_->index; }
int PspTexPack::keys_version() const { return p_->keys_version; }
const std::string& PspTexPack::manifest_hash() const { return p_->manifest_hash; }
const std::string& PspTexPack::root() const { return p_->root; }
const PspTexPackStats& PspTexPack::stats() const { return p_->st; }
void PspTexPack::reset_stats() { p_->st = PspTexPackStats(); }
size_t PspTexPack::key_count() const { return p_->tiers.empty() ? 0 : p_->files[p_->tiers.back()].size(); }
unsigned PspTexPack::pick_tier(unsigned wanted) const {
  return gecore::ge_pack_pick_tier(p_->tiers,wanted);
}

std::unique_ptr<PspTexPack> PspTexPack::open(const std::string& path, std::string* message, bool allow_unversioned, bool gpu_blocks) {
  auto say = [&](const std::string& m) { if (message) *message = m; };
  std::error_code ec; const fs::path base(path);
  if (!fs::is_directory(base, ec)) { say("HD pack folder not found: " + path); return nullptr; }
  // candidate tier roots
  const char* subs[] = {"", "rgb-v2", "textures", "textures/rgb-v2", "upscaled", "textures/upscaled"};
  fs::path found;
  for (const char* s : subs) {
    fs::path c = *s ? base / s : base; if (!fs::is_directory(c, ec)) continue;
    for (const auto& e : fs::directory_iterator(c, ec)) if (e.is_directory(ec) && tier_of(e.path().filename().string())) { found = c; break; }
    if (!found.empty()) break;
  }
  if (found.empty()) { say("HD pack has no tier folders (2x..16x) under " + path); return nullptr; }
  auto pack = std::unique_ptr<PspTexPack>(new PspTexPack);
  Impl& I = *pack->p_; I.root = found.string(); I.gpu_blocks=gpu_blocks;
  // manifest: next to the tiers or up to two levels above (and the pack argument itself)
  std::string mtext; fs::path mp;
  for (fs::path d : {found, found.parent_path(), found.parent_path().parent_path(), base, base / "textures"}) {
    if (!d.empty() && fs::is_regular_file(d / "manifest.json", ec) && read_file(d / "manifest.json", &mtext)) { mp = d / "manifest.json"; break; }
  }
  if (mp.empty()) {
    if (!allow_unversioned) { say("HD pack was made for an older key scheme: rebuild (no manifest.json)"); return nullptr; }
  } else {
    std::string why; if (!psp_texpack_check_keys_version(mtext.data(), mtext.size(), NGE_KEYS_VERSION, allow_unversioned, &why)) { say(why); return nullptr; }
    I.manifest_path = mp.string();
    { const uint64_t h = fnv64(mtext.data(), mtext.size()); I.manifest_h64 = h; char hb[24]; std::snprintf(hb, sizeof hb, "%016llx", (unsigned long long)h); I.manifest_hash = hb; }
  }
  I.keys_version = NGE_KEYS_VERSION;
  I.index = nge_texkey_index_new();
  size_t nfiles = 0;
  for (const auto& e : fs::directory_iterator(found, ec)) {
    const unsigned t = e.is_directory(ec) ? tier_of(e.path().filename().string()) : 0; if (!t) continue;
    auto& m = I.files[t]; I.dirs[t] = e.path();
    std::vector<std::pair<std::string, uint64_t>> listing;   // PACK-CACHE: the cache is valid for exactly this (relative path, size, mtime) list
    // 2.0 GS B2: files may sit in subfolders of the tier folder (sdcardfs makes one folder of 8,000+ files slow to fill on
    // Android). The tier folder is walked recursively: no symlinks followed or loaded, names starting with '.' skipped (files and
    // folders, so .nimbus-cache stays out), the same tex1_ + .png/.webp filter. Paths are stored relative to the tier folder with '/'
    // and sorted before insertion, so "the first file found per key wins" is deterministic. A flat pack lists exactly as before
    // (relative path = file name): same index, same cache fingerprint, same cache file.
    std::vector<std::pair<std::string, uint64_t>> found_files;
    for (fs::recursive_directory_iterator it(e.path(), fs::directory_options::none, ec), end; !ec && it != end; it.increment(ec)) {
      const fs::directory_entry& f = *it; const std::string fn = f.path().filename().string();
      if (!fn.empty() && fn[0] == '.') { if (f.is_directory(ec)) it.disable_recursion_pending(); continue; }
      if (f.is_symlink(ec) || !f.is_regular_file(ec)) continue;
      const bool png_ = fn.size() > 9 && fn.compare(fn.size() - 4, 4, ".png") == 0, webp_ = fn.size() > 10 && fn.compare(fn.size() - 5, 5, ".webp") == 0;
      const bool dds_=fn.size()>9 && fn.compare(fn.size()-4,4,".dds")==0;
      if(gpu_blocks && has_prefix(fn,"tex1_") && (png_||webp_)){say("PSP runtime packs require finished offline DDS for every image (including original exceptions); found "+fn);return nullptr;}
      if (!has_prefix(fn, "tex1_") || (gpu_blocks ? !dds_ : (!png_ && !webp_))) continue;   // "_mipN" siblings are not loaded (no mips in packs)
      std::error_code ec2, ec3; const uint64_t sz = f.file_size(ec2); const auto mt = f.last_write_time(ec3);
      found_files.emplace_back(f.path().lexically_relative(e.path()).generic_string(), (ec2 ? 0 : sz) ^ (ec3 ? 0 : uint64_t(mt.time_since_epoch().count()) * 0x9E3779B97F4A7C15ull));   // size + mtime
    }
    ec.clear();
    std::sort(found_files.begin(), found_files.end());
    for (const auto& ff : found_files) {
      const std::string& rel = ff.first; const size_t slash = rel.find_last_of('/'); const std::string fn = slash == std::string::npos ? rel : rel.substr(slash + 1);
      const bool short_ext = fn.compare(fn.size() - 4, 4, ".png") == 0 || fn.compare(fn.size()-4,4,".dds")==0;
      const auto added=m.emplace(fn.substr(0, fn.size() - (short_ext ? 4 : 5)), rel);
      if(gpu_blocks&&!added.second){say("duplicate compressed pack texture key: "+fn);return nullptr;}nfiles++;
      nge_texkey_index_add_name(I.index, fn.substr(0,fn.size()-(short_ext?4:5)).c_str());
      listing.emplace_back(rel, ff.second);
    }
    std::sort(listing.begin(), listing.end()); uint64_t fp = fnv64("NPSPTXC-files", 13);
    for (const auto& l : listing) { fp = fnv64(l.first.data(), l.first.size(), fp); fp = fnv64("\0", 1, fp); fp = fnv64(&l.second, sizeof l.second, fp); }
    I.files_fp[t] = fp;
    if (!m.empty()) I.tiers.push_back(t);
  }
  std::sort(I.tiers.begin(), I.tiers.end());
  if (I.tiers.empty() || !nfiles) { say("HD pack has tier folders but no supported tex1_ image files"); return nullptr; }
  char buf[256]; std::snprintf(buf, sizeof buf, "HD pack %s: %zu files, %zu static images, tiers", I.root.c_str(), nfiles, nge_texkey_index_count(I.index));
  std::string m = buf; for (unsigned t : I.tiers) m += " " + std::to_string(t) + "x";
  say(m); return pack;
}

std::unique_ptr<PspTexPack> PspTexPack::open_from_env(std::string* message) {
  const char* e = std::getenv("NIMBUS_PSP_TEX_PACK"); if (!e || !*e) { if (message) *message = "NIMBUS_PSP_TEX_PACK not set"; return nullptr; }
  const char* game = std::getenv("NIMBUS_GAME_ID");
  const bool gvg = game && (std::strcmp(game, "NPJH50107") == 0 || std::strcmp(game, "NPHG00087") == 0);   // the preload-only PSP games: a finished compressed pack, no cache
  const char* ov = NIMBUS_DEVENV("NIMBUS_PSP_TEX_ALLOW_UNVERSIONED");
  auto p = open(e, message, ov && *ov && *ov != '0', gvg);
  if (p) {
    if (gvg) p->set_cache(false);
    else { const char* c = NIMBUS_DEVENV("NIMBUS_PSP_TEX_CACHE"); p->set_cache(!(c && c[0] == '0')); }
  }
  return p;
}

bool PspTexPack::image_info(const char* key,unsigned tier,Result* out,std::string* message) {
  auto& I=*p_;if(!I.gpu_blocks||!key||!out){if(message)*message="PSP runtime pack is not offline compressed DDS";return false;}
  auto ti=I.files.find(tier);if(ti==I.files.end())return false;auto image=ti->second.find(key);if(image==ti->second.end())return false;
  auto& info=I.block_info[tier];auto it=info.find(key);
  if(it==info.end()) {
    const auto path=I.dirs.at(tier)/image->second;std::error_code ec;const auto size=fs::file_size(path,ec);
    if(ec){if(message)*message="cannot stat pack DDS "+path.string();return false;}
    uint8_t header[148];std::ifstream input(path,std::ios::binary);input.read(reinterpret_cast<char*>(header),sizeof header);I.st.load_read_calls++;I.st.load_read_bytes+=uint64_t(input.gcount());
    gecore::PackDdsInfo parsed;if(!input||!gecore::parse_pack_dds_header(header,sizeof header,size,&parsed,message))return false;
    unsigned kw=0,kh=0;if(std::sscanf(key,"tex1_%ux%u_",&kw,&kh)!=2||!kw||!kh||uint64_t(kw)*tier!=parsed.logical_w||uint64_t(kh)*tier!=parsed.logical_h){if(message)*message="pack DDS dimensions differ from key x tier";return false;}
    if(!gecore::pack_format_is_target(parsed.format)){if(message)*message="pack DDS format is not the required BC7 desktop / ASTC Android format";return false;}
    it=info.emplace(key,parsed).first;
  }
  const auto& i=it->second;*out={};out->w=i.logical_w;out->h=i.logical_h;out->physical_w=i.w;out->physical_h=i.h;out->levels=i.levels;out->block_bytes=i.bytes;out->format=i.format;out->alpha_max=i.alpha_max;out->source_alpha_max=i.source_alpha_max;return true;
}
bool PspTexPack::preload_bytes(uint64_t* bytes,std::string* message) {
  if(!bytes)return false;*bytes=0;auto& I=*p_;
  for(unsigned tier:I.tiers)for(const auto& file:I.files.at(tier)){Result i;if(!image_info(file.first.c_str(),tier,&i,message))return false;if(UINT64_MAX-*bytes<i.block_bytes){if(message)*message="pack byte total overflow";return false;}*bytes+=i.block_bytes;}
  return true;
}
bool PspTexPack::preloaded() const { return p_->prepared_all; }
bool PspTexPack::preload_all(PreloadUpload upload, void* user, std::string* message) {
  Impl& I=*p_;if(I.prepared_all){if(message)*message="every compressed image already prepared";return true;}
  auto fail=[&](const std::string& why){I.prepared.clear();I.prepared_all=false;if(message)*message=why;return false;};
  if(!upload||!I.gpu_blocks)return fail("PSP pack preload requires offline compressed DDS and GPU uploader; no runtime RGBA fallback");
  uint64_t total=0;if(!preload_bytes(&total,message))return false;
  const auto start=Clock::now();I.stop_workers();for(auto& worker:I.workers)if(worker.joinable())worker.join();I.workers.clear();I.async=false;I.cache_on=false;
  decltype(I.prepared) prepared;uint64_t images=0,mips=0,original_images=0,original_bytes=0;
  try {
    for(unsigned tier:I.tiers){
      std::vector<std::string> keys;for(const auto& f:I.files.at(tier))keys.push_back(f.first);std::sort(keys.begin(),keys.end());
      for(const auto& key:keys){
        Result image;if(!image_info(key.c_str(),tier,&image,message))return false;
        std::vector<uint8_t> file(size_t(148+image.block_bytes));std::ifstream input(I.dirs.at(tier)/I.files.at(tier).at(key),std::ios::binary);
        input.read(reinterpret_cast<char*>(file.data()),std::streamsize(file.size()));I.st.load_read_calls++;I.st.load_read_bytes+=uint64_t(input.gcount());
        gecore::PackDdsInfo check;std::string why;
        if(!input||input.peek()!=std::char_traits<char>::eof()||!gecore::parse_pack_dds_header(file.data(),file.size(),file.size(),&check,&why)||check.logical_w!=image.w||check.logical_h!=image.h||check.w!=image.physical_w||check.h!=image.physical_h||check.levels!=image.levels||check.format!=image.format||check.alpha_max!=image.alpha_max||check.source_alpha_max!=image.source_alpha_max)
          return fail("pack DDS changed or is unreadable before upload: "+key+" "+why);
        image.blocks=file.data()+148;uint64_t resident=0;
        if(!upload(user,key.c_str(),tier,image,&resident,&why)||!resident)return fail("PSP compressed pack upload failed for "+std::to_string(tier)+"x/"+key+": "+why);
        image.blocks=nullptr;image.resident_id=resident;prepared[tier].emplace(key,image);images++;mips+=image.levels;if(image.format==gecore::GePackFormat::RGBA8Original){original_images++;original_bytes+=image.block_bytes;}
      }
    }
  }catch(const std::exception& e){return fail(std::string("PSP compressed preload failed: ")+e.what());}catch(...){return fail("PSP compressed preload failed");}
  I.prepared=std::move(prepared);I.prepared_all=true;I.st.preloaded_images=images;I.st.preload_bytes=total;I.st.preloaded_mips=mips;I.st.original_images=original_images;I.st.original_bytes=original_bytes;I.st.compressed_images=images-original_images;I.st.compressed_bytes=total-original_bytes;I.st.preload_ms=ms_since(start);
  if(message)*message="all "+std::to_string(images)+" offline-compressed pack images uploaded with full mip chains before play";
  return true;
}
int PspTexPack::resolve_preloaded(const char* key, unsigned wanted, Result* out) {
  Impl& I = *p_; I.st.lookups++;
  const unsigned tier = pick_tier(wanted);
  if (!I.prepared_all || !key || !out || !tier) { I.st.misses++; return 0; }
  const auto by_tier = I.prepared.find(tier);
  if (by_tier == I.prepared.end()) { I.st.misses++; return 0; }
  auto image = by_tier->second.find(key); bool fallback = false;
  if (image == by_tier->second.end() NIMBUS_TP_PS2_GUARD(I)) {
    const auto plain = gecore::ge_pack_strip_clut(key);
    if (!plain.empty()) { image = by_tier->second.find(plain); fallback = image != by_tier->second.end(); }
  }
  if (image == by_tier->second.end()) { I.st.misses++; I.note_miss(key, tier); return 0; }
  *out = image->second; I.st.hits++; I.st.per_tier_hits[tier]++; if (fallback) I.st.fallback_hits++;
  return 1;
}

bool PspTexPack::resolve(const char* key, unsigned wanted, const uint8_t** rgba, uint32_t* w, uint32_t* h) {
  const bool m = p_->mips; p_->mips = false;   // plain resolve(): level 0 only (gecore tools, external resolvers), always synchronous
  const bool a = p_->async; p_->async = false;
  Result r; const int rc = resolve_ex(key, wanted, &r); p_->mips = m; p_->async = a;
  if (rc != 1) return false;
  *rgba = r.rgba; *w = r.w; *h = r.h; return true;
}

int PspTexPack::resolve_ex(const char* key, unsigned wanted, Result* out) {
  if (nimbus::packs::preload_only()) return 0;   // per game
  Impl& I = *p_; if(I.gpu_blocks)return 0; const auto t0 = Clock::now(); I.st.lookups++;
  const unsigned t = pick_tier(wanted); if (!t || !key) { I.st.misses++; return 0; }
  const std::string k(key);
  // PACK-CACHE: a ready cache answers every lookup from the mapping (no decode, no workers)
  if (I.cache_on) {
    if (Cache* c = I.cache_for(t)) {
      auto ci = c->idx.find(std::string_view(k)); bool fallback = false;
      if (ci == c->idx.end() NIMBUS_TP_PS2_GUARD(I)) { const std::string f = gecore::ge_pack_strip_clut(k); if (!f.empty()) { ci = c->idx.find(std::string_view(f)); fallback = ci != c->idx.end(); } }
      if (ci == c->idx.end()) { I.st.misses++; I.st.lookup_ms += ms_since(t0); I.note_miss(k, t); return 0; }
      const CacheEntry& e = c->ents[ci->second];
      if (e.status == 1) { I.st.decode_failures++; I.st.misses++; I.st.lookup_ms += ms_since(t0); return 0; }
      if (e.status != 0) { I.st.bad_size++; I.st.misses++; I.st.lookup_ms += ms_since(t0); return 0; }
      const unsigned lv = I.mips ? e.levels : 1u; const uint8_t* px = c->map.p + e.off;
      if (e.codec == 1) {
#if defined(NIMBUS_TEXPACK_ZSTD)
        const auto z0 = Clock::now(); const size_t raw = chain_bytes(e.w, e.h, e.levels); I.buf.resize(raw);
        if (ZSTD_decompress(I.buf.data(), raw, px, size_t(e.stored_bytes)) != raw) { I.st.decode_failures++; I.st.misses++; return 0; }
        I.st.cache_unpack_ms += ms_since(z0); px = I.buf.data();
#else
        I.st.decode_failures++; I.st.misses++; return 0;
#endif
      }
      I.st.lookup_ms += ms_since(t0); I.st.hits++; I.st.cache_hits++; I.st.cache_bytes += chain_bytes(e.w, e.h, lv); if (fallback) I.st.fallback_hits++; I.st.per_tier_hits[t]++;
      out->rgba = px; out->w = e.w; out->h = e.h; out->levels = lv; return 1;
    }
  }
  auto& m = I.files[t]; bool fallback = false;
  auto it = m.find(k);
  if (it == m.end() NIMBUS_TP_PS2_GUARD(I)) { const std::string f = gecore::ge_pack_strip_clut(k); if (!f.empty()) { it = m.find(f); fallback = it != m.end(); } }
  if (it == m.end()) { I.st.misses++; I.st.lookup_ms += ms_since(t0); I.note_miss(k, t); return 0; }
  I.st.lookup_ms += ms_since(t0);
  // HD files are exactly tier x stored size of the key's WxH; anything else is a pack bug: refuse the file (original is drawn)
  unsigned kw = 0, kh = 0; if (std::sscanf(key, "tex1_%ux%u_", &kw, &kh) != 2) kw = kh = 0;
  const fs::path file = I.dirs[t] / it->second;
  if (I.async) {
    I.start_workers();
    const std::string id = std::to_string(t) + "/" + it->second;
    std::unique_lock<std::mutex> lk(I.m); auto jt = I.jobs.find(id);
    if (jt == I.jobs.end()) {
      auto j = std::make_shared<Impl::Job>(); j->path = file; j->kw = kw; j->kh = kh; j->tier = t; j->mips = I.mips;
      I.jobs.emplace(id, j); I.q.push_back(j); I.st.async_jobs++; I.st.pending_returns++; lk.unlock(); I.cv.notify_one(); return 2;
    }
    auto j = jt->second;
    if (j->s == Impl::Job::Queued || j->s == Impl::Job::Running) { I.st.pending_returns++; return 2; }
    I.jobs.erase(jt);
    if (j->s == Impl::Job::Failed) { I.st.misses++; return 0; }
    I.buf = std::move(j->data); I.st.bytes_decoded += I.buf.size();
    I.st.hits++; if (fallback) I.st.fallback_hits++; I.st.per_tier_hits[t]++;
    out->rgba = I.buf.data(); out->w = j->w; out->h = j->h; out->levels = j->levels; return 1;
  }
  const auto t1 = Clock::now(); uint32_t W = 0, H = 0;
  if (!decode_image(file, &I.buf, &W, &H)) { I.st.decode_failures++; I.st.misses++; return 0; }
  I.st.decode_ms += ms_since(t1); I.st.bytes_decoded += I.buf.size();
  if (kw && (W != kw * t || H != kh * t)) { I.st.bad_size++; I.st.misses++; return 0; }
  unsigned lv = 1; if (I.mips) { const auto t2 = Clock::now(); lv = gecore::append_pack_mips(&I.buf, W, H); I.st.mip_ms += ms_since(t2); }
  I.st.render_thread_decode_ms += ms_since(t1);
  I.st.hits++; if (fallback) I.st.fallback_hits++; I.st.per_tier_hits[t]++;
  out->rgba = I.buf.data(); out->w = W; out->h = H; out->levels = lv; return 1;
}

int PspTexPack::resolver_cb(void* user, const char* key, uint32_t tier, const uint8_t** rgba, uint32_t* w, uint32_t* h) {
  return user && static_cast<PspTexPack*>(user)->resolve(key, tier, rgba, w, h) ? 1 : 0;
}
}  // namespace nimbus::sagas
#ifdef NIMBUS_PS2_GS
void nimbus::sagas::PspTexPack::set_clut_fallback(bool on) { p_->clut_fallback = on; }   // GS 1.8 run 4
#endif
