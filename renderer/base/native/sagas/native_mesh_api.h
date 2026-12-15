// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#ifndef SAGAS_NATIVE_MESH_API_H
#define SAGAS_NATIVE_MESH_API_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define SAGAS_NATIVE_MESH_ABI 1u
/* Guest addresses are explicit 32-bit identifiers, never CPUState pointers. */
typedef struct SagasNativeMesh {
 uint32_t abi_size,abi_version,instance,node,matrix,positions,texcoords;
 uint32_t list_address,list_size,flags;
} SagasNativeMesh;
typedef int (*SagasNativeMeshPublish)(void*,const SagasNativeMesh*);
typedef void (*SagasSetNativeMeshPublisher)(void*,SagasNativeMeshPublish);
#ifdef __cplusplus
}
#endif
#endif
