// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
// Copy a failure message into the caller's eop_last_error slot, or clear the slot with NULL.
// The return value is always zero so C producers may use it directly at a failure site.
#if defined(__GNUC__)
__attribute__((visibility("hidden")))
#endif
int eop_internal_error(const char* reason);
#ifdef __cplusplus
}
#endif
