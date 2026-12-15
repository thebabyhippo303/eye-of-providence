// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
/* Narrow native-Windows host boundary. Linux fault handling, ELF text remapping,
 * userfaultfd tracking and Linux affinity are explicitly excluded by the host
 * patch, never emulated by these helpers. Winpthreads supplies real native
 * Windows thread/mutex semantics for the canonical audio/host code. */
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0602
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <stdint.h>
#include <stddef.h>
#include <time.h>
#include <sys/types.h>
#include <direct.h>
#include <stdlib.h>
#include <io.h>
#include <fcntl.h>
#ifndef O_CLOEXEC
#define O_CLOEXEC _O_NOINHERIT
#endif
#ifdef __cplusplus
extern "C" {
#endif
void *nimbus_host_dlopen(const char *utf8_path, int flags);
void *nimbus_host_dlsym(void *module, const char *symbol);
const char *nimbus_host_dlerror(void);
int nimbus_host_dlclose(void *module);
ssize_t nimbus_host_executable(char *utf8_path, size_t capacity);
int nimbus_host_setenv(const char *key, const char *value, int overwrite);
int nimbus_host_mkdir(const char *path, int mode);
void nimbus_host_wake32(uint32_t *address);
void nimbus_host_wait32(uint32_t *address, uint32_t expected, const struct timespec *timeout);
void *nimbus_host_fixed_ram(void *address, size_t bytes);
#ifdef __cplusplus
}
#endif
/* These are module-loader flags, not POSIX mappings. NOLOAD is implemented with
 * GetModuleHandleEx; GLOBAL is rejected since Windows has no global ELF scope. */
#define RTLD_NOW 2
#define RTLD_LOCAL 0
#define RTLD_NOLOAD 4
#define dlsym nimbus_host_dlsym
#define dlopen nimbus_host_dlopen
#define dlerror nimbus_host_dlerror
#define dlclose nimbus_host_dlclose
#define setenv nimbus_host_setenv
#define mkdir nimbus_host_mkdir
#ifdef __cplusplus
extern "C" {
#endif
struct tm *nimbus_host_localtime(const time_t *value, struct tm *out);
char *nimbus_host_fullpath(const char *path, char *out, size_t capacity);
ssize_t nimbus_host_pread(int fd, void *buffer, size_t bytes, int64_t offset);
#ifdef __cplusplus
}
#endif
#define localtime_r nimbus_host_localtime
#define pread nimbus_host_pread
#ifdef __cplusplus
extern "C" {
#endif
typedef struct { const char *dli_fname; void *dli_fbase; const char *dli_sname; void *dli_saddr; } NimbusWinDlInfo;
int nimbus_host_dladdr(const void *address, NimbusWinDlInfo *info);
#ifdef __cplusplus
}
#endif
#define Dl_info NimbusWinDlInfo
#define dladdr nimbus_host_dladdr
#ifdef __cplusplus
extern "C" {
#endif
int nimbus_host_mkstemp(char *path);
int nimbus_host_replace_file(const char *source, const char *destination);
#ifdef __cplusplus
}
#endif
#define mkstemp nimbus_host_mkstemp
