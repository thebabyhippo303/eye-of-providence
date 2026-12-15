/* Copyright (c) 2026 The Nimbus Project.
 * SPDX-License-Identifier: GPL-3.0-only */
/* Lane GS dev tool: gs_ngsf_play as an Android HOST COMPONENT (libnimbus_psp_host ABI of platform/android/android_main.cpp), so a
 * debuggable twin APK can play an .ngsf stream through the PS2-enabled renderer in the real app window (MainActivity extras
 * host_file / renderer_file / env_file). Env (env_file): NIMBUS_PS2_NGSF=<stream path>, NIMBUS_PS2_NGSF_LOOPS=N, NIMBUS_PS2_NGSF_UNCAPPED=1,
 * NIMBUS_PS2_NGSF_SHOT=FRAME:PATH. The renderer path comes from the host arguments (--gfx), output dir from --gfx-out. Never shipped. */
#define GS_PLAY_MAIN gs_play_main
#include <unistd.h>
#include "gs_ngsf_play.c"
__attribute__((visibility("default"))) unsigned nimbus_android_component_api(void) { return 1; }
__attribute__((visibility("default"))) void nimbus_host_request_quit(void) { g_quit = 1; }
__attribute__((visibility("default"))) int nimbus_host_main(int argc, char** argv) {
  const char* gfx = NULL; const char* out = NULL; const char* api = "vulkan";
  for (int i = 1; i + 1 < argc; i++) { if (!strcmp(argv[i], "--gfx") || !strcmp(argv[i], "--renderer")) gfx = argv[++i];   /* GS run 5: --renderer = the PS2 launch spelling (game SLUS21842) */ else if (!strcmp(argv[i], "--gfx-out")) out = argv[++i]; else if (!strcmp(argv[i], "--api")) api = argv[++i]; }
  if (!out) out = access("out", F_OK) == 0 ? "out" : ".";   /* GS run 5: the PS2 launch passes no --gfx-out (cwd = the app data dir) */
  const char* lh = getenv("NIMBUS_PS2_LIVE_HOST");
  if (lh) {   /* GS run 5: live game - CORE's host library + core, argv from NIMBUS_PS2_LIVE_ARGS (space separated) */
    void* h = dlopen(lh, RTLD_NOW | RTLD_GLOBAL);
    int (*hm)(int, char**) = h ? (int (*)(int, char**))dlsym(h, "nimbus_host_main") : NULL;
    if (!hm) { fprintf(stderr, "[gsplay] live host %s: %s\n", lh, h ? "no nimbus_host_main" : dlerror()); return 2; }
    static char buf[4096]; const char* la = getenv("NIMBUS_PS2_LIVE_ARGS"); snprintf(buf, sizeof buf, "%s", la ? la : "");
    char* a[64]; int n = 0; a[n++] = "nimbushost-ps2";
    for (char* t = strtok(buf, " "); t && n < 58; t = strtok(NULL, " ")) a[n++] = t;
    if (gfx) { a[n++] = "--renderer"; a[n++] = (char*)gfx; }
    a[n++] = "--out"; a[n++] = (char*)out; a[n] = NULL;
    fprintf(stderr, "[gsplay] Android live host %s (%d args), renderer %s\n", lh, n, gfx ? gfx : "-");
    return hm(n, a);
  }
  const char* ng = getenv("NIMBUS_PS2_NGSF");
  if (!gfx || !ng) { fprintf(stderr, "[gsplay] need --gfx and NIMBUS_PS2_NGSF\n"); return 2; }
  const char* lp = getenv("NIMBUS_PS2_NGSF_LOOPS"); const char* sh = getenv("NIMBUS_PS2_NGSF_SHOT");
  char* a[16]; int n = 0;
  a[n++] = "gsplay"; a[n++] = (char*)gfx; a[n++] = (char*)ng; a[n++] = "--out"; a[n++] = (char*)out; a[n++] = "--api"; a[n++] = (char*)api;
  if (lp) { a[n++] = "--loops"; a[n++] = (char*)lp; }
  if (sh) { a[n++] = "--shot"; a[n++] = (char*)sh; }
  if (getenv("NIMBUS_PS2_NGSF_UNCAPPED")) a[n++] = "--uncapped";
  a[n] = NULL; g_fps_log = 1;
  fprintf(stderr, "[gsplay] Android host: renderer %s stream %s\n", gfx, ng);
  return gs_play_main(n, a);
}
