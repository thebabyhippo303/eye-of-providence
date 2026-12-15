// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// Optional developer builder accelerator; never used to rasterize game pixels.
#include <stddef.h>
#include <stdint.h>
#if defined(_WIN32)
#define EXPORT __declspec(dllexport)
#else
#define EXPORT __attribute__((visibility("default")))
#endif
EXPORT uint64_t nimbus_agb_fnv_bytes(const uint8_t* p,size_t n){
 uint64_t h=UINT64_C(0xcbf29ce484222325);for(size_t i=0;i<n;i++)h=(h^p[i])*UINT64_C(0x100000001b3);return h?h:1;
}
