// SPDX-License-Identifier: MIT
// Derived from encounter/aurora (05495810ba4bc906f4f9a131cb5792011b3f35c4).
#ifndef EOP_COMPAT_GRAPHICS_COUNTERS_H
#define EOP_COMPAT_GRAPHICS_COUNTERS_H

#include <aurora/compat/types.h>

#ifdef __cplusplus
extern "C" {
#endif

void GXReadXfRasMetric(u32* xf_wait_in, u32* xf_wait_out, u32* ras_busy, u32* clocks);

#ifdef __cplusplus
}
#endif

#endif
