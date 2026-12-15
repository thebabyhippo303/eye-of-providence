/* Copyright (c) 2026 The Nimbus Project.
 * SPDX-License-Identifier: GPL-3.0-only
 * nimbus_precompile_all: runs the renderer's FIRST-OPEN INITIALISATION the way a launcher does it:
 * loads the renderer module, opens a session with no game and NIMBUS_PRECOMPILE_ALL=1, waits until every console's boot
 * pipeline set has been built into its shared cache (the session shows the loading screen with its progress bar), closes.
 *
 *   nimbus_precompile_all <renderer module> <shader-cache folder> [backend: vulkan|gl|gles] [--force]
 *
 * It first asks the module whether the pass is due for that folder (sagas_gx_precompile_due: no marker there, or one written by
 * another renderer / Dawn build); when it is not, it does nothing and exits 0 ("not due"). --force runs the pass anyway.
 *
 * Exit 0: done, <shader-cache folder>/precompiled.json written by the renderer. The launchers do the same four calls
 * (sagas_gx_precompile_due, sagas_gx_graphics_open, sagas_gx_loading_wait, sagas_gx_graphics_close) from their own code; this tool is the reference
 * and the test runner. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <windows.h>
#define dlopen(p, f) ((void*)LoadLibraryA(p))
#define dlsym(h, s) ((void*)GetProcAddress((HMODULE)(h), s))
#define dlerror() "LoadLibrary failed"
#define RTLD_NOW 0
#define RTLD_LOCAL 0
static void set_env(const char* k, const char* v) { SetEnvironmentVariableA(k, v); _putenv_s(k, v); }
#else
#include <dlfcn.h>
static void set_env(const char* k, const char* v) { setenv(k, v, 1); }
#endif

int main(int argc, char** argv) {
  if (argc < 3) { fprintf(stderr, "usage: %s <renderer module> <shader-cache folder> [vulkan|gl|gles] [--force]\n", argv[0]); return 2; }
  const char* backend = "vulkan"; int force = 0;
  for (int i = 3; i < argc; i++) { if (!strcmp(argv[i], "--force")) force = 1; else backend = argv[i]; }
  char session[4096];
  if (snprintf(session, sizeof session, "%s/first-open", argv[2]) >= (int)sizeof session) { fprintf(stderr, "path too long\n"); return 2; }
  set_env("NIMBUS_PRECOMPILE_ALL", "1");
  set_env("NIMBUS_SHADER_CACHE_DIR", argv[2]);
  set_env("NIMBUS_GAME_ID", "");
  void* lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
  if (!lib) { fprintf(stderr, "cannot load %s: %s\n", argv[1], dlerror()); return 1; }
  void* (*open_fn)(const void*, unsigned, const char*, const char*) = (void* (*)(const void*, unsigned, const char*, const char*))dlsym(lib, "sagas_gx_graphics_open");
  int (*wait_fn)(void*) = (int (*)(void*))dlsym(lib, "sagas_gx_loading_wait");
  void (*close_fn)(void*) = (void (*)(void*))dlsym(lib, "sagas_gx_graphics_close");
  int (*due_fn)(const char*) = (int (*)(const char*))dlsym(lib, "sagas_gx_precompile_due");
  if (!open_fn || !wait_fn || !close_fn || !due_fn) { fprintf(stderr, "%s is not a Nimbus renderer module with the first-open pass\n", argv[1]); return 1; }
  if (!due_fn(argv[2]) && !force) { fprintf(stderr, "nimbus_precompile_all: not due (the caches in %s were filled by this renderer build)\n", argv[2]); return 0; }
  void* g = open_fn(NULL, 0, session, backend);   /* no game memory: the session starts on its loading screen */
  if (!g) { fprintf(stderr, "the renderer session did not open\n"); return 1; }
  const int ok = wait_fn(g);                      /* returns when the first-open initialisation is done (or the window was closed) */
  close_fn(g);
  fprintf(stderr, "nimbus_precompile_all: %s\n", ok ? "done" : "NOT finished (closed or failed)");
  return ok ? 0 : 1;
}
