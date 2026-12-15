// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// 2.2 (the GvsG standard): the PS2 side of "the whole linked pack is resident before play". The design is the PSP one, copied
// (psp_texpack.cpp PspTexPack::image_info / preload_bytes / preload_all on the GvG tree): every image of every tier folder is a finished
// DX10 DDS (gecore/ge_pack_blocks.hpp: BC7 on desktops, ASTC on Android, RGBA8 for a marked original-pixel exception, whole level chain),
// read once here on the load path and handed to the renderer's stock (gscore pack_preload_*). No PNG / WebP, no decode, no cache file, no
// worker. No pack reads occur in play. PS2 header words 60 and 64 store the decoded alpha minimum and original size,
// and word 68 holds flags. A preprocessed palette variant uses <key>@<full CLUT hash>.dds instead of <key>.dds.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <cstdlib>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include "../../graphics/gecore/include/gecore/ge_pack_blocks.hpp"
#include "gscore/gs_renderer.hpp"
#include "psp_texpack.h"

namespace nimbus::sagas {
// 0: not a compressed pack (no tex1_*.dds in a tier folder: the caller's older path decides); 1: every image resident; -1: refused (message)
inline int ps2_pack_preload(const std::string& path, int keys_version, gscore::GsRenderer& r, std::string* message) {
  namespace fs = std::filesystem;
  auto fail = [&](const std::string& why) { if (message) *message = why; return -1; };
  auto tier_of = [](const std::string& name) -> unsigned {
    if (name.size() < 2 || name.back() != 'x') return 0u; unsigned n = 0;
    for (size_t i = 0; i + 1 < name.size(); i++) { if (name[i] < '0' || name[i] > '9') return 0u; n = n * 10 + unsigned(name[i] - '0'); if (n > 99) return 0u; }
    return n >= 2 && n <= 16 ? n : 0u; };
  std::error_code ec; const fs::path base(path); if (!fs::is_directory(base, ec)) return 0;
  const char* subs[] = {"", "rgb-v2", "textures", "textures/rgb-v2", "upscaled", "textures/upscaled"}; fs::path found;
  for (const char* s : subs) {
    fs::path c = *s ? base / s : base; if (!fs::is_directory(c, ec)) continue;
    for (const auto& e : fs::directory_iterator(c, ec)) if (e.is_directory(ec) && tier_of(e.path().filename().string())) { found = c; break; }
    if (!found.empty()) break;
  }
  if (found.empty()) return 0;
  struct File { std::string name; fs::path file; uint64_t size; };
  std::vector<std::pair<unsigned, std::vector<File>>> tiers; uint64_t total = 0; size_t other = 0;
  for (const auto& e : fs::directory_iterator(found, ec)) {
    const unsigned t = e.is_directory(ec) ? tier_of(e.path().filename().string()) : 0; if (!t) continue;
    std::vector<File> files;
    for (fs::recursive_directory_iterator it(e.path(), fs::directory_options::none, ec), end; !ec && it != end; it.increment(ec)) {
      const fs::directory_entry& f = *it; const std::string fn = f.path().filename().string();
      if (!fn.empty() && fn[0] == '.') { if (f.is_directory(ec)) it.disable_recursion_pending(); continue; }
      if (f.is_symlink(ec) || !f.is_regular_file(ec) || fn.compare(0, 5, "tex1_") != 0) continue;
      if (fn.size() > 9 && fn.compare(fn.size() - 4, 4, ".dds") == 0) { std::error_code e2; const uint64_t sz = f.file_size(e2); if (e2 || sz <= 148) return fail("cannot stat pack DDS " + f.path().string()); files.push_back({fn.substr(0, fn.size() - 4), f.path(), sz}); total += sz - 148; }
      else other++;
    }
    ec.clear();
    std::sort(files.begin(), files.end(), [](const File& a, const File& b) { return a.name < b.name; });
    for (size_t i = 1; i < files.size(); i++) if (files[i].name == files[i - 1].name) return fail("duplicate compressed pack texture key: " + files[i].name);
    if (!files.empty()) tiers.emplace_back(t, std::move(files));
  }
  if (tiers.empty()) return 0;   // a PNG / WebP pack
  if (other) return fail("a compressed pack holds finished offline DDS for every image (including original exceptions); found " + std::to_string(other) + " other tex1_ files");
  std::sort(tiers.begin(), tiers.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  {   // the manifest, as PspTexPack::open reads it
    std::string mtext; bool have = false;
    for (fs::path d : {found, found.parent_path(), found.parent_path().parent_path(), base, base / "textures"}) {
      if (d.empty() || !fs::is_regular_file(d / "manifest.json", ec)) continue;
      std::ifstream in(d / "manifest.json", std::ios::binary); mtext.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()); have = bool(in) || in.eof(); if (have) break;
    }
    if (!have) return fail("HD pack was made for an older key scheme: rebuild (no manifest.json)");
    std::string why; if (!psp_texpack_check_keys_version(mtext.data(), mtext.size(), keys_version, false, &why)) return fail(why);
  }
  // ps2-bake.tsv (pack root, beside manifest.json; read here, never in play): per file the alpha range of the BAKED texels before compression
  // (columns pack_alpha_lo / pack_alpha_hi, found by name). A draw decides by these (opaque, fixed-function blend, alpha test that cannot
  // fail), not by what the codec made of single texels.
  struct Baked { unsigned lo, hi; }; std::unordered_map<std::string, Baked> baked;
  for (fs::path d : {found, found.parent_path(), base}) {
    std::ifstream in(d / "ps2-bake.tsv"); if (!in) continue;
    std::string line; int cf = -1, cl = -1, ch = -1;
    auto split = [](const std::string& l) { std::vector<std::string> v; size_t a = 0; for (;;) { const size_t b = l.find('\t', a); v.push_back(l.substr(a, b == std::string::npos ? b : b - a)); if (b == std::string::npos) break; a = b + 1; } return v; };
    if (std::getline(in, line)) { const auto h = split(line); for (size_t i = 0; i < h.size(); i++) { if (h[i] == "file") cf = int(i); else if (h[i] == "pack_alpha_lo") cl = int(i); else if (h[i] == "pack_alpha_hi") ch = int(i); } }
    if (cf < 0 || cl < 0 || ch < 0) return fail("ps2-bake.tsv lacks the file / pack_alpha_lo / pack_alpha_hi columns");
    while (std::getline(in, line)) { if (!line.empty() && line.back() == '\r') line.pop_back(); const auto v = split(line); if (int(v.size()) <= std::max(cf, std::max(cl, ch))) continue;
      const unsigned lo = unsigned(std::atoi(v[size_t(cl)].c_str())), hi = unsigned(std::atoi(v[size_t(ch)].c_str())); if (lo > hi || hi > 255) return fail("ps2-bake.tsv has an invalid alpha range for " + v[size_t(cf)]);
      baked[v[size_t(cf)]] = Baked{lo, hi}; }
    break;
  }
  const auto start = std::chrono::steady_clock::now(); std::string why;
  if (!r.pack_preload_begin(total, &why)) return fail(why);
  uint64_t images = 0, variants = 0, exact = 0; std::vector<uint8_t> file;
  for (const auto& tf : tiers) for (const File& f : tf.second) {
    file.resize(size_t(f.size)); std::ifstream in(f.file, std::ios::binary); in.read(reinterpret_cast<char*>(file.data()), std::streamsize(file.size()));
    gecore::PackDdsInfo d;
    if (!in || in.peek() != std::char_traits<char>::eof() || !gecore::parse_pack_dds_header(file.data(), file.size(), file.size(), &d, &why)) return fail("pack DDS is unreadable: " + f.name + " " + why);
    auto u = [&](unsigned a) { return uint32_t(file[a]) | uint32_t(file[a + 1]) << 8 | uint32_t(file[a + 2]) << 16 | uint32_t(file[a + 3]) << 24; };
    unsigned kw = 0, kh = 0;
    if (std::sscanf(f.name.c_str(), "tex1_%ux%u_", &kw, &kh) != 2 || !kw || !kh || uint64_t(kw) * tf.first != d.logical_w || uint64_t(kh) * tf.first != d.logical_h) return fail("pack DDS dimensions differ from key x tier: " + f.name);
    const uint32_t amin = u(60), osz = u(64), fl = u(68);
    if (!(fl & 1u) || amin > d.alpha_max || osz != (kw | kh << 16) || ((fl >> 8) & 255u) != tf.first) return fail("pack DDS lacks the PS2 contract words (alpha minimum, original size, baked flags, tier): " + f.name);
    gscore::GsPackImage im; im.blocks = file.data() + 148; im.block_bytes = d.bytes; im.w = d.logical_w; im.h = d.logical_h; im.physical_w = d.w; im.physical_h = d.h; im.levels = d.levels; im.format = unsigned(d.format); im.alpha_max = d.alpha_max; im.alpha_min = amin; im.ps2_flags = fl;
    // The bounds a draw decides by are the BAKED texels' side of the GS alpha MSB where the header states it (word 68 bit 5: every texel of
    // every level >= 0x80 before compression; bit 6: every texel < 0x80; word 32: the baked level-0 maximum): block compression moves a texel a
    // few steps (0x80 decodes to 0x7C..0x83), and a bound taken from the decoded texels would turn an opaque texture into a blended one.
    if ((fl & 0x20u) && im.alpha_min < 0x80u) im.alpha_min = 0x80u;
    if ((fl & 0x40u) && im.alpha_max > 0x7Fu) im.alpha_max = 0x7Fu;
    if (d.source_alpha_max <= 0x80u && im.alpha_max > 0x80u) im.alpha_max = 0x80u;
    if (im.alpha_min > im.alpha_max) im.alpha_min = im.alpha_max;
    {   // the bake table's row of this file ("<tier>x/<path under the tier folder>", '/' separators), when the pack has one
      const std::string rel = std::to_string(tf.first) + "x/" + f.file.lexically_relative(found / (std::to_string(tf.first) + "x")).generic_string();
      const auto bi = baked.find(rel);
      if (bi != baked.end()) { im.alpha_min = bi->second.lo; im.alpha_max = bi->second.hi; im.alpha_exact = true; exact++; }
      else if (!baked.empty()) return fail("ps2-bake.tsv has no row for " + rel);
    }
    if (!r.pack_preload_texture(f.name.c_str(), tf.first, im, &why)) return fail("compressed pack upload failed for " + std::to_string(tf.first) + "x/" + f.name + ": " + why);
    images++; if (f.name.find('@') != std::string::npos) variants++;
  }
  if (!r.pack_preload_finish(&why)) return fail(why);
  char buf[320]; std::snprintf(buf, sizeof buf, "all %llu offline-compressed pack images (%llu palette variants, %llu with baked alpha bounds) uploaded with full mip chains before play: %llu bytes in %.0f ms", (unsigned long long)images, (unsigned long long)variants, (unsigned long long)exact, (unsigned long long)total, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
  if (message) *message = buf; return 1;
}
}  // namespace nimbus::sagas
