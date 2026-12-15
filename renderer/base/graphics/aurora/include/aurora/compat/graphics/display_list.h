// SPDX-License-Identifier: MIT
// Derived from encounter/aurora (05495810ba4bc906f4f9a131cb5792011b3f35c4).
#ifndef EOP_COMPAT_GRAPHICS_DISPLAY_LIST_H
#define EOP_COMPAT_GRAPHICS_DISPLAY_LIST_H

#include <aurora/compat/types.h>

#ifdef __cplusplus
extern "C" {
#endif

void GXBeginDisplayList(void* list, u32 size);
u32 GXEndDisplayList(void);
void GXCallDisplayList(const void* list, u32 nbytes);

#ifdef __cplusplus
}
#endif

#endif
