// SPDX-License-Identifier: MIT
// Derived from encounter/aurora (05495810ba4bc906f4f9a131cb5792011b3f35c4).
#ifndef EOP_COMPAT_GRAPHICS_EXTENSIONS_H
#define EOP_COMPAT_GRAPHICS_EXTENSIONS_H
// Extra types for PC
#ifdef TARGET_PC
#include <aurora/compat/graphics/structures.h>
#include <aurora/compat/types.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  float r;
  float g;
  float b;
  float a;
} GXColorF32;

void GXDestroyTexObj(GXTexObj* obj);
void GXDestroyTlutObj(GXTlutObj* obj);
void GXDestroyCopyTex(void* dest);

void GXColor4f32(float r, float g, float b, float a);

#ifdef __cplusplus
}
#endif
#endif

#endif
