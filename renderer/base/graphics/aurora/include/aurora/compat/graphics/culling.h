// SPDX-License-Identifier: MIT
// Derived from encounter/aurora (05495810ba4bc906f4f9a131cb5792011b3f35c4).
#ifndef EOP_COMPAT_GRAPHICS_CULLING_H
#define EOP_COMPAT_GRAPHICS_CULLING_H

#include <aurora/compat/types.h>

#ifdef __cplusplus
extern "C" {
#endif

void GXSetScissor(u32 left, u32 top, u32 wd, u32 ht);
void GXSetCullMode(GXCullMode mode);
void GXSetCoPlanar(GXBool enable);

#ifdef __cplusplus
}
#endif

#endif
