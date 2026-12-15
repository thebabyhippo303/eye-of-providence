// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// gecore_replay: plays a .gecap capture through the GE decoder (byte-identical replay, digest-checked) and the gecore
// WebGPU renderer offscreen, writing PNG frames and a digest log. Lets the PSP rendering be tested before the host runs.
//   gecore_replay <capture.gecap> [--out DIR] [--scale N] [--first A] [--last B] [--every K] [--hist] [--tier T]
//   env: GECORE_BACKEND=vulkan|gl|null, GECORE_ADAPTER=<adapter name substring>
// Output lines: frame <i> seq <s> batch <xxh64 of the batch> image <xxh64 of RGBA> draws .. unsupported ..; with --hist the
// decoder's executed-command histogram over the replayed frames (what the game really uses: prioritise from this).
// Exit: 0 ok, 1 usage/IO, 2 a batch digest did not match the capture, 3 GPU failure.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#include "gecap.h"
#include "gecore/ge_renderer.hpp"
#include "gecore_gpu_util.hpp"
#include "psp_texpack.h"   // HD-RUNTIME
#include "game_looks.hpp"   // LOOK (2.0): --look

// --trace: one line per record of a frame with the state the renderer interprets (diagnostics for real captures).
static void trace_frame(const NimbusGeFrameHeader* f) {
  using namespace nimbus::gecore;
  std::vector<const NimbusGeState*> states; std::vector<const NimbusGeTexture*> tex;
  auto put = [](auto& v, uint32_t id, auto p) { if (id >= v.size()) v.resize(size_t(id) + 1, nullptr); v[id] = p; };
  unsigned n = 0;
  for (const NimbusGeRecord* r = nimbus_ge_first(f); r; r = nimbus_ge_next(f, r), n++) {
    const void* p = nimbus_ge_payload(r);
    switch (r->kind) {
      case NGE_STATE: { auto* s = static_cast<const NimbusGeState*>(p); put(states, s->id, s); break; }
      case NGE_TEXTURE: {
        auto* t = static_cast<const NimbusGeTexture*>(p); put(tex, t->id, t);
        std::printf("%5u TEX  id=%u psm=%u swz=%u lv=%u addr=%08x bufw=%u %ux%u clut=%08x cpsm=%u shift=%u mask=%02x start=%u n=%u rt=%d flags=%x\n", n, t->id, t->psm, t->swizzle, t->levels,
                    t->addr[0], t->bufw[0], t->w[0], t->h[0], t->clut_addr, t->clut_psm, t->clut_shift, t->clut_mask, t->clut_start, t->clut_entries, int(t->rt_id), t->flags);
        if (t->clut_blob_bytes && (t->rt_id != NIMBUS_GE_NONE || (t->clut_addr >> 24) == 4)) {   // CLUTs of render-target textures / VRAM CLUTs
          const uint8_t* c = reinterpret_cast<const uint8_t*>(f) + t->clut_blob_off; std::printf("        clut bytes:");
          for (uint32_t i = 0; i < std::min<uint32_t>(t->clut_blob_bytes, 64); i++) std::printf("%s%02x", (i & 3) ? "" : " ", c[i]);
          std::printf("%s (%u bytes)\n", t->clut_blob_bytes > 64 ? " ..." : "", t->clut_blob_bytes);
          if (t->clut_blob_bytes > 256) { std::printf("        clut bytes 256..:"); for (uint32_t i = 256; i < std::min<uint32_t>(t->clut_blob_bytes, 320); i++) std::printf("%s%02x", (i & 3) ? "" : " ", c[i]); std::printf("\n"); }
        }
        break;
      }
      case NGE_TARGET: { auto* t = static_cast<const NimbusGeTarget*>(p);
        std::printf("%5u TGT  id=%u fb=%08x/%u psm=%u z=%08x/%u %ux%u flags=%x\n", n, t->id, t->fb_addr, t->fb_stride, t->fb_psm, t->z_addr, t->z_stride, t->width, t->height, t->flags); break; }
      case NGE_CLEAR: { auto* c = static_cast<const NimbusGeClear*>(p);
        std::printf("%5u CLR  tgt=%u flags=%x (%u,%u)-(%u,%u) color=%08x z=%u\n", n, c->target_id, c->flags, c->x0, c->y0, c->x1, c->y1, c->color, c->depth); break; }
      case NGE_TRANSFER: { auto* x = static_cast<const NimbusGeTransfer*>(p);
        std::printf("%5u TRX  %08x/%u (%u,%u) -> %08x/%u (%u,%u) %ux%u bpp %u\n", n, x->src_addr, x->src_stride, x->sx, x->sy, x->dst_addr, x->dst_stride, x->dx, x->dy, x->w, x->h, x->bpp); break; }
      case NGE_DISPLAY: { auto* d = static_cast<const NimbusGeDisplay*>(p); std::printf("%5u DISP fb=%08x/%u psm=%u tgt=%d\n", n, d->fb_addr, d->stride, d->psm, int(d->target_id)); break; }
      case NGE_DRAW: {
        auto* d = static_cast<const NimbusGeDraw*>(p);
        if (d->state_id >= states.size() || !states[d->state_id]) break;
        const NimbusGeState& s = *states[d->state_id];
        auto a = [&](unsigned op) { return ge_arg(s, op); };
        std::printf("%5u DRAW prim=%u n=%u vt=%06x tex=%d tgt=%u clr=%x | ABE=%u ALPHA=%04x FIX=%06x/%06x PMSK=%06x/%02x LOE=%u LOP=%u ATE=%u ATST=%06x CTE=%u ZTE=%u ZTST=%u ZMSK=%u STE=%u STST=%06x SOP=%06x TFUNC=%05x TME=%u TFLT=%03x TWRAP=%03x LTE=%u FGE=%u DTE=%u AAE=%u CPE=%u BCE=%u TMAP=%03x SHADE=%u\n",
                    n, d->prim, d->vertex_count, d->vtype, int(d->texture_id), d->target_id, d->clear, a(OP_ABE) & 1, a(OP_ALPHA), a(OP_SFIX), a(OP_DFIX), a(OP_PMSKC), a(OP_PMSKA) & 0xFF,
                    a(OP_LOE) & 1, a(OP_LOP) & 15, a(OP_ATE) & 1, a(OP_ATST), a(OP_CTE) & 1, a(OP_ZTE) & 1, a(OP_ZTST) & 7, a(OP_ZMSK) & 1, a(OP_STE) & 1, a(OP_STST), a(OP_SOP), a(OP_TFUNC),
                    a(OP_TME) & 1, a(OP_TFLT), a(OP_TWRAP), a(OP_LTE) & 1, a(OP_FGE) & 1, a(OP_DTE) & 1, a(OP_AAE) & 1, a(OP_CPE) & 1, a(OP_BCE) & 1, a(OP_TMAP), a(OP_SHADE) & 1);
        break;
      }
      case NGE_UNSUPPORTED: { auto* u = static_cast<const NimbusGeUnsupported*>(p); std::printf("%5u UNS  op=%x arg=%06x count=%u\n", n, u->opcode, u->arg, u->count); break; }
      default: break;
    }
  }
}

static std::map<std::string, int> g_keylog;   // HD-RUNTIME --keylog: key -> resolved (1) / missed (0)
int main(int argc, char** argv) {
  if (argc < 2) { std::fprintf(stderr, "usage: gecore_replay <capture.gecap> [--out DIR] [--scale N] [--first A] [--last B] [--every K] [--hist] [--tier T] [--trace FRAME] [--pack DIR [--unversioned] [--legacy-keys]]\n"); return 1; }
  std::string out = "gecore-replay"; unsigned scale = 1, every = 1, tier = 0; long first = 0, last = -1, trace = -1; bool hist = false;
  std::string pack_dir, keylog; bool unversioned = false, legacy_keys = false; std::vector<std::string> dumps; bool perf = false; int look_s = 0, look_lite = 0, loops = 1; float look_kmh = 0; bool ki_off = false, look_ident = false, touch_hud = false, look_noglow = false; std::vector<double> cpu_ms, gpu_ms; struct FI { double cpu, up, res; long idx; uint64_t uploads; }; std::vector<FI> frame_info; bool want_mips = false, want_async = false; int pace_ms = 0, dump_frames = 0, perf_from = 2;   // HD-LIVE-2 flags
  for (int i = 2; i < argc; i++) {
    if (!std::strcmp(argv[i], "--trace") && i + 1 < argc) { trace = std::atol(argv[++i]); continue; }
    if (!std::strcmp(argv[i], "--dump-target") && i + 1 < argc) { dumps.push_back(argv[++i]); continue; }
    if (!std::strcmp(argv[i], "--look") && i + 1 < argc) { look_s = std::atoi(argv[++i]); continue; }   // LOOK: the game-table look of UCES00422, strength set 1/2/3
    if (!std::strcmp(argv[i], "--look-kmh") && i + 1 < argc) { look_kmh = float(std::atof(argv[++i])); continue; }   // LOOK: speed fed to the speed blur (dev stub)
    if (!std::strcmp(argv[i], "--look-lite") && i + 1 < argc) { look_lite = std::atoi(argv[++i]); continue; }   // LOOK: device fallbacks (bit 0 lite bloom, bit 1 aniso 4x)
    if (!std::strcmp(argv[i], "--look-identity")) { look_ident = true; continue; }   // LOOK: every effect at zero (HUD-path exactness check)
    if (!std::strcmp(argv[i], "--ki-off")) { ki_off = true; continue; }
    if (!std::strcmp(argv[i], "--look-noglow")) { look_noglow = true; continue; }   // LOOK: Enhanced without the game's after-image / glow composite (nitrous test)
    if (!std::strcmp(argv[i], "--touch-hud")) { touch_hud = true; continue; }   // LOOK2: the game table's touch HUD rules of UCES00422 (HUD art hidden, map relocated)
    if (!std::strcmp(argv[i], "--loops") && i + 1 < argc) { loops = std::max(1, std::atoi(argv[++i])); continue; }   // replay the capture N times (benches)
    if (!std::strcmp(argv[i], "--perf")) { perf = true; continue; }   // wait for the GPU after every frame: per-frame CPU / GPU ms, no PNGs   // fb:psm:stride:w:h (hex fb), after the --last frame
    if (!std::strcmp(argv[i], "--out") && i + 1 < argc) out = argv[++i];
    else if (!std::strcmp(argv[i], "--scale") && i + 1 < argc) scale = unsigned(std::atoi(argv[++i]));
    else if (!std::strcmp(argv[i], "--first") && i + 1 < argc) first = std::atol(argv[++i]);
    else if (!std::strcmp(argv[i], "--last") && i + 1 < argc) last = std::atol(argv[++i]);
    else if (!std::strcmp(argv[i], "--every") && i + 1 < argc) every = std::max(1, std::atoi(argv[++i]));
    else if (!std::strcmp(argv[i], "--tier") && i + 1 < argc) tier = unsigned(std::atoi(argv[++i]));
    else if (!std::strcmp(argv[i], "--hist")) hist = true;
    else if (!std::strcmp(argv[i], "--pack") && i + 1 < argc) pack_dir = argv[++i];   // HD pack: tier = --tier, default Auto (= --scale)
    else if (!std::strcmp(argv[i], "--keylog") && i + 1 < argc) keylog = argv[++i];
    else if (!std::strcmp(argv[i], "--unversioned")) unversioned = true;
    else if (!std::strcmp(argv[i], "--legacy-keys")) legacy_keys = true;
    else if (!std::strcmp(argv[i], "--perf-from") && i + 1 < argc) perf_from = std::atoi(argv[++i]);   // first frame counted by --perf (default 2; 0 includes the first-use uploads)
    else if (!std::strcmp(argv[i], "--mips")) want_mips = true;           // HD-LIVE-2: replacement mip chains (trilinear on non-alpha-tested linear draws), as the live renderer does
    else if (!std::strcmp(argv[i], "--async")) want_async = true;         // accepted legacy switch; all pack stages still complete before replay
    else if (!std::strcmp(argv[i], "--pace") && i + 1 < argc) pace_ms = std::atoi(argv[++i]);   // sleep after every frame (16 = 60 fps wall clock so async decodes finish like live)
  }
  std::filesystem::create_directories(out);
  GecapReader* rd = gecap_reader_open(argv[1]); if (!rd) { std::fprintf(stderr, "cannot open %s\n", argv[1]); return 1; }
  NgeOptions o{}; gecap_reader_options(rd, &o); NgeMem mem = gecap_replay_mem(rd); NgeDecoder* dec = nge_dec_create(&mem, &o);
  GpuCtx gpu; if (!gpu_open(gpu)) { std::fprintf(stderr, "no GPU\n"); return 3; }
  std::printf("GPU adapter: %s (%s), group %s\n", gpu.adapter_name.c_str(), gpu.driver.c_str(), gpu_group(gpu).c_str());
  nimbus::gecore::GeRenderer r(gpu.device, gpu.queue); nimbus::gecore::GeRenderOptions ro; ro.scale = std::clamp(scale, 1u, 8u); ro.tier = tier;
  std::unique_ptr<nimbus::sagas::PspTexPack> pack;
  struct PackBinding { nimbus::sagas::PspTexPack* pack=nullptr; nimbus::gecore::GeRenderer* renderer=nullptr; std::vector<nimbus::gecore::GeReplacement> images; } binding;
  if (!pack_dir.empty()) {
    std::string msg; pack = nimbus::sagas::PspTexPack::open(pack_dir, &msg, unversioned,true); std::printf("pack: %s\n", msg.c_str());
    if (!pack) { std::fprintf(stderr,"pack preload FAILED: %s\n",msg.c_str()); return 4; }
    if (!tier) ro.tier = ro.scale > 1 ? ro.scale : 0;
    binding.pack=pack.get(); binding.renderer=&r; pack->set_mips(true); pack->set_async(false);
    if (want_async) std::printf("--async: pack preparation still completes before replay draws\n");
    uint64_t required=0;if(!pack->preload_bytes(&required,&msg)){std::fprintf(stderr,"pack preload FAILED: %s\n",msg.c_str());return 4;}
    if (!r.begin_pack_preload(&msg,required)) { std::fprintf(stderr,"pack preload FAILED: %s\n",msg.c_str()); return 4; }
    auto upload=[](void* user,const char*,unsigned,const nimbus::sagas::PspTexPack::Result& image,uint64_t* id,std::string* why) {
      auto& b=*static_cast<PackBinding*>(user); nimbus::gecore::GeReplacement pixels,stock;
      pixels.w=image.w;pixels.h=image.h;pixels.levels=image.levels;pixels.blocks=image.blocks;pixels.block_bytes=image.block_bytes;pixels.format=image.format;pixels.alpha_max=image.alpha_max;pixels.physical_w=image.physical_w;pixels.physical_h=image.physical_h;
      if(!b.renderer->preload_pack_texture(pixels,&stock,why))return false;
      b.images.push_back(std::move(stock));*id=b.images.size();return true;
    };
    const bool prepared=pack->preload_all(upload,&binding,&msg);std::string gpu_msg;
    const bool completed=r.finish_pack_preload(&gpu_msg);
    if(!prepared||!completed){std::fprintf(stderr,"pack preload FAILED: %s %s\n",msg.c_str(),gpu_msg.c_str());return 4;}
    ro.resolver=[](void* user,const char* key,unsigned tier,nimbus::gecore::GeReplacement* out) {
      auto& b=*static_cast<PackBinding*>(user);nimbus::sagas::PspTexPack::Result image;
      const bool hit=b.pack->resolve_preloaded(key,tier,&image)==1;auto& observed=g_keylog[key];observed=std::max(observed,hit?1:0);
      if(!hit)return false;
      if(!image.resident_id||image.resident_id>b.images.size()){*out={};return true;}
      *out=b.images[size_t(image.resident_id-1)];return true;
    };
    ro.resolver_user=&binding;if(!legacy_keys)ro.key_index=pack->index();
  }
  if (look_s > 0) {   // LOOK: as psp_graphics.cpp sets it for UCES00422 in Enhanced
    const auto* row = nimbus::sagas::game_look("UCES00422"); r.prepare_look(); ro.look = nimbus::sagas::game_look_params(*row, look_s, look_lite, look_kmh); ro.ki_style = false; ro.linear_present = true;
    if (look_noglow) ro.look.keep_game_glow = false;
    if (std::getenv("NIMBUS_LOOK_KEEP_FEEDBACK")) ro.look.drop_feedback = false;   // dev: the game's nitrous feedback drawn (A/B)
    if (look_ident) { auto& L = ro.look; L.bloom = 0; L.sat = 1; L.contrast = 0; L.split = 0; L.sharpen = 0; L.aa = 0; L.speed = 0; L.dither = 0; L.aniso = 0; L.bias_floor = -100.f; L.drop_feedback = false; }
    std::printf("look: set %d lite %d kmh %.0f -> bloom %.2f sat %.2f speed %.3f aniso %u bias floor %.2f bloom levels %u%s\n", look_s, look_lite, look_kmh, ro.look.bloom, ro.look.sat, ro.look.speed, ro.look.aniso, ro.look.bias_floor, ro.look.bloom_levels, look_ident ? " (identity)" : "");
  }
  if (ki_off) ro.ki_style = false;
  if (touch_hud) ro.touch_hud = nimbus::sagas::game_touch_hud_params(*nimbus::sagas::game_touch_hud("UCES00422"), nimbus::sagas::game_touch_hud_dev_plan());   // LOOK2: the T1 plan with every value proven
  r.set_options(ro);
  GecapFrameResult fr; long idx = 0; int rc = 0; uint64_t cmd_hist[256] = {0}, unk_hist[256] = {0};
  for (int loop_i = 0; loop_i < loops; loop_i++) {   // --loops: the same capture again (texture caches warm)
  if (loop_i > 0) { gecap_reader_close(rd); nge_dec_destroy(dec); rd = gecap_reader_open(argv[1]); gecap_reader_options(rd, &o); mem = gecap_replay_mem(rd); dec = nge_dec_create(&mem, &o); idx = 0; }
  while (gecap_replay_next(rd, dec, &fr) > 0) {
    if (!fr.match) { std::printf("frame %ld: BATCH DIGEST MISMATCH (capture %016llx, replay %016llx)\n", idx, (unsigned long long)fr.expected_digest, (unsigned long long)fr.digest); rc = 2; }
    for (int k = 0; k < 256; k++) { cmd_hist[k] += fr.delta.cmd_hist[k]; unk_hist[k] += fr.delta.unknown_hist[k]; }
    if (idx == trace) trace_frame(static_cast<const NimbusGeFrameHeader*>(fr.frame));
    const auto before = r.stats();
    const bool ok = r.render(static_cast<const NimbusGeFrameHeader*>(fr.frame), fr.frame_bytes);
    if (perf) {
      // GPU time = submit -> work done, measured synchronously (the frame's single Submit is the last queue operation)
      const auto g0 = std::chrono::steady_clock::now();
      auto fut = gpu.queue.OnSubmittedWorkDone(wgpu::CallbackMode::WaitAnyOnly, [](wgpu::QueueWorkDoneStatus, wgpu::StringView) {});
      gpu.instance.WaitAny(fut, 10000000000ull);
      const double g = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - g0).count();
      if (!(static_cast<const NimbusGeFrameHeader*>(fr.frame)->flags & NGE_FRAME_REPEAT) && idx >= perf_from) { cpu_ms.push_back(r.stats().cpu_ms_last); gpu_ms.push_back(g); frame_info.push_back({r.stats().cpu_ms_last, r.stats().hd_upload_ms - before.hd_upload_ms, r.stats().hd_resolve_ms - before.hd_resolve_ms, idx, r.stats().texture_uploads - before.texture_uploads}); }
    }
    const auto& st = r.stats();
    if (!perf && idx >= first && (last < 0 || idx <= last) && ((idx - first) % every) == 0) {
      std::vector<uint8_t> px; unsigned w = 0, h = 0; uint64_t img = 0;
      if (r.read_picture(gpu.instance, &px, &w, &h)) {
        img = nimbus::gecore::ge_image_digest(px.data(), px.size());
        char name[512]; std::snprintf(name, sizeof name, "%s/frame%05ld_%ux.png", out.c_str(), idx, ro.scale); write_png(name, px, w, h);
      }
      std::printf("frame %ld seq %llu batch %016llx image %016llx %s draws %llu clears %llu trx %llu unsupported %llu rtt %llu tex-uploads %llu cpu %.2f ms\n", idx,
                  (unsigned long long)fr.frame_seq, (unsigned long long)fr.digest, (unsigned long long)img, ok ? "ok" : "INVALID",
                  (unsigned long long)(st.draws - before.draws), (unsigned long long)(st.clears - before.clears), (unsigned long long)(st.transfers - before.transfers),
                  (unsigned long long)(st.unsupported_records - before.unsupported_records), (unsigned long long)(st.rtt_binds - before.rtt_binds),
                  (unsigned long long)(st.texture_uploads - before.texture_uploads), st.cpu_ms_last);
    }
    if (idx == last && !dumps.empty()) {
      for (auto& spec : dumps) {
        unsigned fb = 0, psm = 0, stride = 0, w = 0, h = 0;
        if (std::sscanf(spec.c_str(), "%x:%u:%u:%u:%u", &fb, &psm, &stride, &w, &h) != 5) continue;
        std::vector<uint8_t> px;
        if (!r.read_target(gpu.instance, fb, psm, stride, 0, 0, w, h, &px)) { std::printf("dump %s: no such target\n", spec.c_str()); continue; }
        const unsigned W = w * ro.scale, H = h * ro.scale; std::vector<uint8_t> rgb(px.size()), alpha(px.size());
        uint64_t ah[256] = {0};
        for (size_t i = 0; i < size_t(W) * H; i++) { std::memcpy(&rgb[i * 4], &px[i * 4], 3); rgb[i * 4 + 3] = 255; const uint8_t a = px[i * 4 + 3]; ah[a]++; alpha[i * 4] = alpha[i * 4 + 1] = alpha[i * 4 + 2] = a; alpha[i * 4 + 3] = 255; }
        char name[512]; std::snprintf(name, sizeof name, "%s/target_%08x_%u_rgb.png", out.c_str(), fb, psm); write_png(name, rgb, W, H);
        std::snprintf(name, sizeof name, "%s/target_%08x_%u_alpha.png", out.c_str(), fb, psm); write_png(name, alpha, W, H);
        std::printf("dump %08x psm %u: alpha histogram (value:count, top 12):", fb, psm);
        std::vector<std::pair<uint64_t, int>> v; for (int a = 0; a < 256; a++) if (ah[a]) v.push_back({ah[a], a}); std::sort(v.rbegin(), v.rend());
        for (size_t k = 0; k < v.size() && k < 12; k++) std::printf(" %02x:%llu", v[k].second, (unsigned long long)v[k].first); std::printf("\n");
      }
    }
    if (pace_ms) std::this_thread::sleep_for(std::chrono::milliseconds(pace_ms));
    std::free(fr.frame); idx++;
  }
  }
  if (touch_hud) std::printf("touch HUD stats: frames %llu, draws hidden %llu, draws moved %llu, closing-run draws kept %llu (of which no rule %llu)\n", (unsigned long long)r.touch_hud_stat(0), (unsigned long long)r.touch_hud_stat(1), (unsigned long long)r.touch_hud_stat(2), (unsigned long long)r.touch_hud_stat(3), (unsigned long long)r.touch_hud_stat(4));
  if (look_s > 0) std::printf("look stats: look frames %llu, closing 2D draws moved %llu, reads of a target whose HUD moved %llu, extra sub-passes %llu, nitrous feedback draws dropped %llu\n", (unsigned long long)r.look_stat(0), (unsigned long long)r.look_stat(1), (unsigned long long)r.look_stat(2), (unsigned long long)r.look_stat(3), (unsigned long long)r.look_stat(4));
  if (hist) {
    std::vector<std::pair<uint64_t, int>> v; for (int k = 0; k < 256; k++) if (cmd_hist[k]) v.push_back({cmd_hist[k], k});
    std::sort(v.rbegin(), v.rend());
    std::printf("command histogram over %ld frames (opcode name count):\n", idx);
    for (auto& [n, k] : v) std::printf("  %02X %-10s %llu%s\n", k, nge_op_name(unsigned(k)), (unsigned long long)n, unk_hist[k] ? "  (UNSUPPORTED)" : "");
  }
  if (perf && !cpu_ms.empty()) {
    auto q = [](std::vector<double> v, double p) { std::sort(v.begin(), v.end()); return v[std::min(v.size() - 1, size_t(p * double(v.size())))]; };
    std::printf("perf scale %u: %zu drawn frames  CPU record+encode+submit median %.2f p95 %.2f ms  GPU (submit->done) median %.2f p95 %.2f ms\n", ro.scale, cpu_ms.size(),
                q(cpu_ms, 0.5), q(cpu_ms, 0.95), q(gpu_ms, 0.5), q(gpu_ms, 0.95));
    { auto v = cpu_ms; std::sort(v.rbegin(), v.rend()); std::printf("perf worst CPU frames (ms):"); for (size_t k = 0; k < v.size() && k < 8; k++) std::printf(" %.1f", v[k]); std::printf("\n");
      auto fi = frame_info; std::sort(fi.begin(), fi.end(), [](const FI& a, const FI& b) { return a.cpu > b.cpu; });
      for (size_t k = 0; k < fi.size() && k < 4; k++) std::printf("perf worst#%zu frame %ld: cpu %.1f ms (hd upload %.1f, hd resolve %.1f, new textures %llu)\n", k, fi[k].idx, fi[k].cpu, fi[k].up, fi[k].res, (unsigned long long)fi[k].uploads); }
  }
  const auto& a = r.stats().approx;
  std::printf("totals: frames %llu draws %llu skipped %llu pipelines %llu; approximations: blend-abs %llu blend-double %llu logic-op %llu pixel-mask %llu texture-missing %llu rtt-format %llu transfer-no-bytes %llu patches %llu dither %llu\n",
              (unsigned long long)r.stats().frames, (unsigned long long)r.stats().draws, (unsigned long long)r.stats().draws_skipped, (unsigned long long)r.stats().pipelines,
              (unsigned long long)a.blend_abs, (unsigned long long)a.blend_double, (unsigned long long)a.logic_op, (unsigned long long)a.pixel_mask_partial,
              (unsigned long long)a.texture_missing, (unsigned long long)a.rtt_format, (unsigned long long)a.transfer_no_bytes, (unsigned long long)a.patches, (unsigned long long)a.dither);
  const auto& S = r.stats();
  std::printf("gecore-2: rmw draws %llu snapshots %llu; reinterprets %llu (reused %llu, alias-resolved %llu); alpha passes %llu; stencil syncs %llu; target rescales %llu; uniform blocks %llu passes %llu\n",
              (unsigned long long)S.rmw_draws, (unsigned long long)S.rmw_snapshots, (unsigned long long)S.rtt_reinterprets, (unsigned long long)S.rtt_reinterpret_hits, (unsigned long long)S.rtt_alias_resolved,
              (unsigned long long)S.alpha_passes, (unsigned long long)S.stencil_syncs, (unsigned long long)S.target_rescales, (unsigned long long)S.uniform_blocks, (unsigned long long)S.passes);
  std::printf("unsupported/approx counters: rmw-overlap %llu stencil-fail-ops %llu stencil-small-incr %llu rtt-partial %llu rtt-levels %llu clut-in-target %llu blend-16bit %llu lod-slope %llu aa %llu aa-lines %llu cpe-off %llu depth-range %llu dither-unquantised %llu unsupported-records %llu\n",
              (unsigned long long)a.rmw_overlap, (unsigned long long)a.stencil_fail_ops, (unsigned long long)a.stencil_small_incr, (unsigned long long)a.rtt_partial,
              (unsigned long long)a.rtt_levels, (unsigned long long)a.clut_in_target, (unsigned long long)a.blend_16bit, (unsigned long long)a.lod_slope,
              (unsigned long long)a.antialias, (unsigned long long)a.aa_lines, (unsigned long long)a.clip_planes, (unsigned long long)a.depth_clamp, (unsigned long long)a.dither,
              (unsigned long long)a.unsupported_records);
  if (pack) {
    static const char* cn[6] = {"nodata", "static", "uv", "region", "fb", "unclassified"};
    uint64_t td = 0, tr = 0; for (int c = 0; c < 6; c++) { td += S.hd_draws[c][0] + S.hd_draws[c][1]; tr += S.hd_draws[c][1]; }
    std::printf("hd: textured draws %llu replaced %llu (%.2f%%) tier %ux; uv-scaled textures %llu bad-aspect %llu legacy-key hits %llu\n", (unsigned long long)td, (unsigned long long)tr,
                td ? 100.0 * double(tr) / double(td) : 0.0, pack->pick_tier(ro.tier), (unsigned long long)S.hd_uvscaled, (unsigned long long)S.hd_bad_aspect, (unsigned long long)S.hd_legacy_hits);
    for (int c = 0; c < 6; c++) std::printf("hd class %-12s draws orig %llu repl %llu | distinct textures orig %llu repl %llu\n", cn[c], (unsigned long long)S.hd_draws[c][0], (unsigned long long)S.hd_draws[c][1],
                                           (unsigned long long)S.hd_keys[c][0], (unsigned long long)S.hd_keys[c][1]);
    const auto& ps = pack->stats();
    std::printf("hd-live2: deferred-by-budget %llu | mips %d async %d | mip draws %llu, alpha-tested draws kept level 0 %llu, pending resolves %llu (async jobs %llu), mip build %.1f ms, render-thread decode+mip %.1f ms, worker decode %.1f ms; TOTAL texture cpu on render thread: resolve %.1f ms + upload %.1f ms + originals built while pending %.1f ms\n",
                (unsigned long long)S.hd_deferred, int(want_mips), int(want_async), (unsigned long long)S.hd_mip_draws, (unsigned long long)S.hd_mip_draws_skipped_atest, (unsigned long long)ps.pending_returns, (unsigned long long)ps.async_jobs,
                ps.mip_ms, ps.render_thread_decode_ms, ps.decode_ms, S.hd_resolve_ms, S.hd_upload_ms, S.hd_pending_orig_ms);
    std::printf("hd pack: lookups %llu hits %llu (fallback %llu) misses %llu decode-fail %llu bad-size %llu; decoded %.1f MB in %.1f ms (PNG), lookup %.1f ms; renderer resolve %.1f ms upload %.1f ms; uploaded %.1f MB; live textures %.1f MB (HD %.1f MB, %llu textures)\n",
                (unsigned long long)ps.lookups, (unsigned long long)ps.hits, (unsigned long long)ps.fallback_hits, (unsigned long long)ps.misses, (unsigned long long)ps.decode_failures, (unsigned long long)ps.bad_size,
                double(ps.bytes_decoded) / 1048576.0, ps.decode_ms, ps.lookup_ms, S.hd_resolve_ms, S.hd_upload_ms, double(S.hd_bytes_uploaded) / 1048576.0,
                double(S.tex_live_bytes) / 1048576.0, double(S.hd_live_bytes) / 1048576.0, (unsigned long long)S.hd_live_textures);
  }
  if (!keylog.empty()) { FILE* kf = std::fopen(keylog.c_str(), "w"); if (kf) { for (auto& kv : g_keylog) std::fprintf(kf, "%s\t%d\n", kv.first.c_str(), kv.second); std::fclose(kf); } }
  if (gpu.errors) { std::printf("WebGPU validation errors: %u\n", gpu.errors); rc = rc ? rc : 3; }
  nge_dec_destroy(dec); gecap_reader_close(rd);
  return rc;
}
