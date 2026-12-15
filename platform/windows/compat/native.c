// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#include "native.h"
#ifdef _WIN32
void *nimbus_win_reserve(void *preferred, size_t bytes) {
  // VirtualAlloc never replaces an existing allocation. Exact placement is
  // mandatory when a core exports sagas_fixed_ram_base.
  void *p = VirtualAlloc(preferred, bytes, MEM_RESERVE, PAGE_NOACCESS);
  if(p && preferred && p != preferred) { VirtualFree(p, 0, MEM_RELEASE); return NULL; }
  return p;
}
int nimbus_win_commit(void *address, size_t bytes) {
  return VirtualAlloc(address, bytes, MEM_COMMIT, PAGE_READWRITE) == address;
}
void nimbus_win_release(void *address) { if(address) VirtualFree(address, 0, MEM_RELEASE); }
HMODULE nimbus_win_load(const wchar_t *path) {
  return LoadLibraryExW(path, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
}
#endif
