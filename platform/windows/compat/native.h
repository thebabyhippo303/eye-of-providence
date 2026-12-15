// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Explicit platform boundary; do not globally rename mmap/signal/pthread APIs.
#ifdef _WIN32
#include <windows.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
void *nimbus_win_reserve(void *preferred, size_t bytes);
int nimbus_win_commit(void *address, size_t bytes);
void nimbus_win_release(void *address);
HMODULE nimbus_win_load(const wchar_t *absolute_path);
#ifdef __cplusplus
}
#endif
#endif
