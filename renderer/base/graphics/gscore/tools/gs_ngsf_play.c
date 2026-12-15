/* Copyright (c) 2026 The Nimbus Project.
 * SPDX-License-Identifier: GPL-3.0-only */
/* gs_ngsf_play: dev tool. Plays an .ngsf stream (NGSF frames back to back) through a Nimbus renderer module in a real window,
 * exactly the way the PS2 host hands frames over (dlopen + sagas_gx_graphics_open + nimbus_ps2_graphics_frame + sagas_gx_stream_present,
 * 59.94 Hz pacing, back-pressure on sagas_gx_ps2_wait_rendered). Template for CORE's host-n6 PS2 graphics glue.
 * usage: gs_ngsf_play RENDERER.so STREAM.ngsf [--loops N] [--shot FRAME:PATH.png] [--out DIR] [--api vulkan|opengl] [--uncapped] */
#define _GNU_SOURCE
#include <stdio.h>
#ifdef _WIN32
#include <windows.h>
#define dlopen(p, f) ((void*)LoadLibraryA(p))
#define dlsym(h, s) ((void*)GetProcAddress((HMODULE)(h), s))
static const char* dlerror(void) { static char b[32]; snprintf(b, sizeof b, "error %lu", (unsigned long)GetLastError()); return b; }
#define setenv(k, v, o) _putenv_s(k, v)
#define RTLD_NOW 0
#define RTLD_LOCAL 0
#else
#include <dlfcn.h>
#endif
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "raster_frame.h"

typedef struct { uint64_t frames, draws, draws_skipped, prims, pixels, transfers, transfer_bytes, clut_loads, textures, unsupported_records, invalid_frames,
                 repeats, presented, approximations, skipped_total, reserved; double cpu_ms_last; } Stats; /* = NimbusPs2GfxStats */

static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
static void sleep_until(uint64_t t) { uint64_t n = now_ns(); if (t > n) { struct timespec s = { (time_t)((t - n) / 1000000000ull), (long)((t - n) % 1000000000ull) }; nanosleep(&s, NULL); } }
static void on_token(void* u, uint32_t t, int i, uint64_t o) { (void)u; (void)t; (void)i; (void)o; }
static void on_finish(void* u) { (void)u; }
static void release_free(void* user, const NimbusGsFrameHeader* f) { (void)user; free((void*)f); }

/* tiny PNG (stored deflate) */
static uint32_t crc_t[256];
static uint32_t crc(const uint8_t* p, size_t n, uint32_t c) { if (!crc_t[1]) for (uint32_t i = 0; i < 256; i++) { uint32_t k = i; for (int j = 0; j < 8; j++) k = (k & 1) ? 0xEDB88320u ^ (k >> 1) : k >> 1; crc_t[i] = k; }
  for (size_t i = 0; i < n; i++) c = crc_t[(c ^ p[i]) & 255] ^ (c >> 8); return c; }
static void be32(FILE* f, uint32_t v) { uint8_t b[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v }; fwrite(b, 1, 4, f); }
static void chunk(FILE* f, const char* t, const uint8_t* d, size_t n) { be32(f, (uint32_t)n); fwrite(t, 1, 4, f); if (n) fwrite(d, 1, n, f); uint32_t c = crc((const uint8_t*)t, 4, 0xFFFFFFFFu); c = crc(d, n, c); be32(f, c ^ 0xFFFFFFFFu); }
static int write_png(const char* path, const uint8_t* rgba, unsigned w, unsigned h) {
  size_t raw_n = (size_t)h * (w * 4 + 1); uint8_t* raw = malloc(raw_n); if (!raw) return 0;
  for (unsigned y = 0; y < h; y++) { raw[(size_t)y * (w * 4 + 1)] = 0; memcpy(raw + (size_t)y * (w * 4 + 1) + 1, rgba + (size_t)y * w * 4, (size_t)w * 4); }
  size_t blocks = raw_n / 65535 + 1; uint8_t* z = malloc(raw_n + blocks * 5 + 6); size_t zn = 0; z[zn++] = 0x78; z[zn++] = 0x01;
  uint32_t a = 1, b = 0; for (size_t i = 0; i < raw_n; i++) { a = (a + raw[i]) % 65521; b = (b + a) % 65521; }
  for (size_t off = 0; off < raw_n;) { size_t n = raw_n - off > 65535 ? 65535 : raw_n - off; int last = off + n >= raw_n;
    z[zn++] = (uint8_t)last; z[zn++] = (uint8_t)n; z[zn++] = (uint8_t)(n >> 8); z[zn++] = (uint8_t)~n; z[zn++] = (uint8_t)(~n >> 8); memcpy(z + zn, raw + off, n); zn += n; off += n; }
  uint32_t ad = (b << 16) | a; z[zn++] = (uint8_t)(ad >> 24); z[zn++] = (uint8_t)(ad >> 16); z[zn++] = (uint8_t)(ad >> 8); z[zn++] = (uint8_t)ad;
  FILE* f = fopen(path, "wb"); if (!f) { free(raw); free(z); return 0; }
  static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', 13, 10, 26, 10 }; fwrite(sig, 1, 8, f);
  uint8_t ih[13] = { (uint8_t)(w >> 24), (uint8_t)(w >> 16), (uint8_t)(w >> 8), (uint8_t)w, (uint8_t)(h >> 24), (uint8_t)(h >> 16), (uint8_t)(h >> 8), (uint8_t)h, 8, 6, 0, 0, 0 };
  chunk(f, "IHDR", ih, 13); chunk(f, "IDAT", z, zn); chunk(f, "IEND", NULL, 0); fclose(f); free(raw); free(z); return 1;
}

#ifndef GS_PLAY_MAIN
#define GS_PLAY_MAIN main
#endif
static int g_fps_log = 0;   /* Android host wrapper: one fps line per second in native.log */
static volatile int g_quit = 0;
int GS_PLAY_MAIN(int argc, char** argv) {
  if (argc < 3) { fprintf(stderr, "usage: gs_ngsf_play RENDERER.so STREAM.ngsf [--loops N] [--shot FRAME:PATH] [--out DIR] [--api vulkan] [--uncapped]\n"); return 2; }
  long loops = 0; uint64_t shot_at = UINT64_MAX; const char* shot_path = NULL; const char* out = "."; const char* api = "vulkan"; int uncapped = 0;
  for (int i = 3; i < argc; i++) {
    if (!strcmp(argv[i], "--loops") && i + 1 < argc) loops = atol(argv[++i]);
    else if (!strcmp(argv[i], "--shot") && i + 1 < argc) { char* e; shot_at = strtoull(argv[++i], &e, 0); if (*e == ':') shot_path = e + 1; }
    else if (!strcmp(argv[i], "--out") && i + 1 < argc) out = argv[++i];
    else if (!strcmp(argv[i], "--api") && i + 1 < argc) api = argv[++i];
    else if (!strcmp(argv[i], "--uncapped")) uncapped = 1;
  }
  /* load the whole stream (dev tool) */
  FILE* f = fopen(argv[2], "rb"); if (!f) { perror(argv[2]); return 1; }
  fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
  uint8_t* all = malloc((size_t)sz); if (!all || fread(all, 1, (size_t)sz, f) != (size_t)sz) { fprintf(stderr, "read failed\n"); return 1; } fclose(f);
  size_t nfr = 0, cap = 64; size_t* offs = malloc(cap * sizeof *offs);
  for (size_t o = 0; o + sizeof(NimbusGsFrameHeader) <= (size_t)sz;) { NimbusGsFrameHeader h; memcpy(&h, all + o, sizeof h);
    if (h.magic != NIMBUS_GS_FRAME_MAGIC || h.total_bytes < sizeof h || o + h.total_bytes > (size_t)sz) { fprintf(stderr, "bad frame at offset %zu\n", o); return 1; }
    if (nfr == cap) { cap *= 2; offs = realloc(offs, cap * sizeof *offs); } offs[nfr++] = o; o += h.total_bytes; }
  fprintf(stderr, "[play] %zu frames from %s\n", nfr, argv[2]);
  void* lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL); if (!lib) { fprintf(stderr, "dlopen %s: %s\n", argv[1], dlerror()); return 1; }
  void* (*open_fn)(const void*, unsigned, const char*, const char*) = (void* (*)(const void*, unsigned, const char*, const char*))dlsym(lib, "sagas_gx_graphics_open");
  void (*set_sync)(void*, void*, void*, void*) = (void (*)(void*, void*, void*, void*))dlsym(lib, "sagas_gx_stream_set_sync");
  void (*aspect)(void*, unsigned, unsigned) = (void (*)(void*, unsigned, unsigned))dlsym(lib, "sagas_gx_graphics_content_aspect");
  void (*present)(void*, unsigned) = (void (*)(void*, unsigned))dlsym(lib, "sagas_gx_stream_present");
  int (*closed)(void*) = (int (*)(void*))dlsym(lib, "sagas_gx_graphics_closed");
  void (*close_fn)(void*) = (void (*)(void*))dlsym(lib, "sagas_gx_graphics_close");
  void (*metrics)(void*, double, double, double) = (void (*)(void*, double, double, double))dlsym(lib, "sagas_gx_graphics_metrics");
  int (*frame_fn)(void*, const NimbusGsFrameRef*) = (int (*)(void*, const NimbusGsFrameRef*))dlsym(lib, "nimbus_ps2_graphics_frame");
  void (*grab_arm)(void*) = (void (*)(void*))dlsym(lib, "nimbus_ps2_graphics_grab_arm");
  int (*grab_get)(void*, unsigned char*, size_t, unsigned*, unsigned*, unsigned) = (int (*)(void*, unsigned char*, size_t, unsigned*, unsigned*, unsigned))dlsym(lib, "nimbus_ps2_graphics_grab_get");
  int (*info)(void*, Stats*, unsigned long long*) = (int (*)(void*, Stats*, unsigned long long*))dlsym(lib, "nimbus_ps2_graphics_info");
  unsigned long long (*wait_rendered)(unsigned long long, unsigned) = (unsigned long long (*)(unsigned long long, unsigned))dlsym(lib, "sagas_gx_ps2_wait_rendered");
  if (!open_fn || !set_sync || !present || !frame_fn) { fprintf(stderr, "%s: not a PS2-enabled renderer (no nimbus_ps2_graphics_frame)\n", argv[1]); return 1; }
  static uint8_t ram[0x01800000]; memcpy(ram, "SLUS21842", 9);
  setenv("NIMBUS_GAME_ID", "SLUS21842", 0); setenv("NIMBUS_GAME_TITLE", "Dragon Ball Z: Infinite World (gscore NGSF player)", 0);
  void* gx = open_fn(ram, sizeof ram, out, api); if (!gx) { fprintf(stderr, "renderer did not open\n"); return 1; }
  set_sync(gx, (void*)on_token, (void*)on_finish, NULL);
  if (aspect) aspect(gx, 4, 3);
  uint64_t t0 = now_ns(), next = t0, handed = 0, refused = 0, stat_t = t0, stat_f = 0; int shot_done = 0;
  for (long loop = 0; loops <= 0 || loop < loops; loop++) {
    for (size_t i = 0; i < nfr; i++) {
      if ((closed && closed(gx)) || g_quit) goto done;
      const NimbusGsFrameHeader* src = (const NimbusGsFrameHeader*)(all + offs[i]);
      NimbusGsFrameHeader* cp = malloc(src->total_bytes); memcpy(cp, src, src->total_bytes);
      const int want_shot = !shot_done && shot_path && handed == shot_at;
      if (want_shot && grab_arm) {   /* let the queue drain so the grab serves this frame */
        if (wait_rendered) while (wait_rendered(handed - refused, 50000) < handed - refused) {}
        grab_arm(gx);
      }
      NimbusGsFrameRef ref = { cp, release_free, NULL };
      if (!frame_fn(gx, &ref)) { refused++; free(cp); }
      present(gx, 0);
      handed++;
      if (want_shot && grab_get) {
        static uint8_t buf[2048 * 2048 * 4 * 4]; unsigned w = 0, h = 0; shot_done = 1;
        if (grab_get(gx, buf, sizeof buf, &w, &h, 20000) && w && h && write_png(shot_path, buf, w, h)) fprintf(stderr, "[play] screenshot %s (%ux%u) at frame %" PRIu64 "\n", shot_path, w, h, handed - 1);
        else fprintf(stderr, "[play] screenshot FAILED\n");
      }
      if (wait_rendered) { unsigned long long target = handed - refused > 3 ? handed - refused - 3 : 0; while (wait_rendered(target, 50000) < target) if (closed && closed(gx)) goto done; }
      const uint64_t t = now_ns();
      if (metrics && t - stat_t >= 1000000000ull) { double fps = (double)(handed - stat_f) * 1e9 / (double)(t - stat_t); metrics(gx, fps, fps, fps / 59.94); if (g_fps_log) fprintf(stderr, "[play] fps %.1f (handed %" PRIu64 ")\n", fps, handed); stat_t = t; stat_f = handed; }
      if (!uncapped) { next += 16683333ull; if (now_ns() < next) sleep_until(next); else if (now_ns() - next > 100000000ull) next = now_ns(); }
    }
  }
done:
  if (wait_rendered) wait_rendered(handed - refused, 2000000);
  if (info) { Stats s; unsigned long long rd = 0; memset(&s, 0, sizeof s); info(gx, &s, &rd);
    fprintf(stderr, "[play] handed %" PRIu64 " refused %" PRIu64 " rendered %llu | frames %" PRIu64 " draws %" PRIu64 " prims %" PRIu64 " pixels %" PRIu64 " transfers %" PRIu64 " clut %" PRIu64 " | skipped %" PRIu64 " (unsupported %" PRIu64 ", invalid %" PRIu64 ") approx %" PRIu64 " | %.2f s\n",
            handed, refused, rd, s.frames, s.draws, s.prims, s.pixels, s.transfers, s.clut_loads, s.skipped_total, s.unsupported_records, s.invalid_frames, s.approximations, (double)(now_ns() - t0) / 1e9); }
  if (close_fn) close_fn(gx);
  free(all); free(offs);
  return 0;
}
