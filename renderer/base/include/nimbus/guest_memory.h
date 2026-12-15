// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
/* guest_memory.h - guest addresses to host bytes for the Nimbus GX front end and render sinks (C11 and C++).
 *
 * Every FIFO, display list, vertex array, texture, palette and copy target is resolved through a
 * NimbusGuestMap: inline from the host's flat RAM when the host attached one, else through the host's
 * callback.
 */
#ifndef NIMBUS_GUEST_MAP_H
#define NIMBUS_GUEST_MAP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Scalars, spelled as in nimbus-cpu r2 (nimbus_types.h) and the other Nimbus C headers; repeating a typedef of the
   same type is valid C11 and C++, so these coexist with those headers. */
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef float f32;

#ifdef __cplusplus
extern "C" {
#endif

/* How an address is to be read (AUTO: the host decides) and what the bytes are for (hosts may map or track the
   kinds differently). */
typedef enum NimbusGuestSpace {
    NIMBUS_GUEST_SPACE_AUTO, NIMBUS_GUEST_SPACE_VIRTUAL, NIMBUS_GUEST_SPACE_PHYSICAL
} NimbusGuestSpace;
typedef enum NimbusGuestUse {
    NIMBUS_GUEST_USE_GENERIC, NIMBUS_GUEST_USE_FIFO, NIMBUS_GUEST_USE_DISPLAY_LIST,
    NIMBUS_GUEST_USE_VERTEX_ARRAY, NIMBUS_GUEST_USE_TEXTURE, NIMBUS_GUEST_USE_TLUT,
    NIMBUS_GUEST_USE_COPY_DESTINATION
} NimbusGuestUse;

/* A resolved guest range: the host pointer to its first byte; the address and size asked for and the bytes readable
   from `data` on (at least `size`); the space and purpose it was resolved for. */
typedef struct NimbusHostRange {
    void *data;
    u32 address, size, available;
    NimbusGuestSpace space;
    NimbusGuestUse resource;
} NimbusHostRange;

/* The host's lookup: fills *out and returns true when [address, address + size) is mapped. */
typedef bool (*NimbusGuestMapFn)(void* user, u32 address, u32 size, NimbusGuestSpace space,
                                            NimbusGuestUse resource, NimbusHostRange* out);

typedef struct NimbusGuestMap {
    NimbusGuestMapFn resolve; /* the host's lookup, called with `user` */
    void *user;
    /* Optional flat physical RAM (a host that keeps guest RAM in one array): pointers to the host's own base and
       size, so every copy of the resolver follows RAM attached later. When set, an address resolves as
       `address & 0x1FFFFFFF` checked against the size, inline, with the results the host's lookup would give. */
    const u8* const* flat_ram;
    const u32* flat_size;
} NimbusGuestMap;

/* A resolver that asks the host: fn(user, ...) for every range; no flat RAM until the host attaches it. */
void nimbus_guest_map_init(NimbusGuestMap* out, NimbusGuestMapFn fn, void* context);
/* Out-of-line resolution: flat RAM when attached, else the host's lookup. */
bool nimbus_guest_map_lookup_slow(const NimbusGuestMap* resolver, u32 address, u32 size,
                                                NimbusGuestSpace space, NimbusGuestUse resource,
                                                NimbusHostRange* out);

/* [address, address + size) of flat RAM `base` (`total` bytes) as a resolved range; false outside it. */
static inline bool nimbus_guest_flat_range(const u8* base, u32 total, u32 address, u32 size,
                                           NimbusGuestSpace space, NimbusGuestUse resource,
                                           NimbusHostRange* out) {
    const u32 offset = address & 0x1FFFFFFFu;
    if (base == NULL || size == 0u || offset >= total || size > total - offset)
        return false;
    out->data = (void*)(base + offset);
    out->address = address;
    out->size = size;
    out->available = total - offset;
    out->space = space;
    out->resource = resource;
    return true;
}

/* Called for every array, texture and display list a draw uses: the flat-RAM case inline, the rest out of line. */
static inline bool nimbus_guest_map_lookup(const NimbusGuestMap* resolver, u32 address,
                                                         u32 size, NimbusGuestSpace space,
                                                         NimbusGuestUse resource,
                                                         NimbusHostRange* out) {
    if (resolver != NULL && resolver->flat_ram != NULL && out != NULL)
        return nimbus_guest_flat_range(*resolver->flat_ram, *resolver->flat_size, address, size, space, resource,
                                       out);
    return nimbus_guest_map_lookup_slow(resolver, address, size, space, resource, out);
}

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* NIMBUS_GUEST_MAP_H */
