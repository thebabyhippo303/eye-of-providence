/* SPDX-License-Identifier: GPL-3.0-only
 * Functions glibc gained after 2.35 that the renderer's dependencies call (BSD semantics), linked into the library
 * itself for the portable build, so it needs only what an older glibc has. Hidden: the library exports only its API. */
#include <stddef.h>
#include <string.h>
#include <wchar.h>
__attribute__((visibility("hidden"))) size_t strlcpy(char* dst, const char* src, size_t size) {
  size_t n = strlen(src);
  if (size) { size_t k = n < size - 1 ? n : size - 1; memcpy(dst, src, k); dst[k] = 0; }
  return n;
}
__attribute__((visibility("hidden"))) size_t wcslcpy(wchar_t* dst, const wchar_t* src, size_t size) {
  size_t n = wcslen(src);
  if (size) { size_t k = n < size - 1 ? n : size - 1; wmemcpy(dst, src, k); dst[k] = 0; }
  return n;
}
__attribute__((visibility("hidden"))) size_t wcslcat(wchar_t* dst, const wchar_t* src, size_t size) {
  size_t d = 0;
  while (d < size && dst[d]) d++;
  if (d == size) return size + wcslen(src);
  return d + wcslcpy(dst + d, src, size - d);
}
size_t strlcat(char* dst, const char* src, size_t size);
__attribute__((visibility("hidden"))) size_t strlcat(char* dst, const char* src, size_t size) {
  size_t d = 0;
  while (d < size && dst[d]) d++;
  if (d == size) return size + strlen(src);
  return d + strlcpy(dst + d, src, size - d);
}
/* glibc 2.38's C23 forms, which code compiled against its headers calls (they differ only in reading 0b binary numbers
 * and %b): the classic forms, which an older glibc has */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <stdint.h>
#define HIDDEN __attribute__((visibility("hidden")))
HIDDEN long __isoc23_strtol(const char* s, char** e, int b) { return strtol(s, e, b); }
HIDDEN long long __isoc23_strtoll(const char* s, char** e, int b) { return strtoll(s, e, b); }
HIDDEN unsigned long __isoc23_strtoul(const char* s, char** e, int b) { return strtoul(s, e, b); }
HIDDEN unsigned long long __isoc23_strtoull(const char* s, char** e, int b) { return strtoull(s, e, b); }
HIDDEN long __isoc23_wcstol(const wchar_t* s, wchar_t** e, int b) { return wcstol(s, e, b); }
HIDDEN int __isoc23_vsscanf(const char* s, const char* f, va_list ap) { return vsscanf(s, f, ap); }
HIDDEN int __isoc23_sscanf(const char* s, const char* f, ...) { va_list ap; va_start(ap, f); int n = vsscanf(s, f, ap); va_end(ap); return n; }
HIDDEN int __isoc23_fscanf(FILE* fp, const char* f, ...) { va_list ap; va_start(ap, f); int n = vfscanf(fp, f, ap); va_end(ap); return n; }
/* glibc 2.36's arc4random. Needed: libstdc++'s random.o (std::random_device) is linked in, and calls it. glibc's
 * arc4random never returns an error; when the kernel gives no random bytes it ends the process, and so does this.
 * getentropy (glibc 2.25) retries an interrupted call itself. */
HIDDEN uint32_t arc4random(void) {
  uint32_t v;
  if (getentropy(&v, sizeof v) != 0) {
    static const char msg[] = "fatal: cannot get entropy for arc4random\n";
    if (write(2, msg, sizeof msg - 1) < 0) {}
    abort();
  }
  return v;
}
