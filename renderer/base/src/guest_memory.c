// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
/* guest_memory.c - the out-of-line half of the guest address resolver (guest_memory.h). */
#include "nimbus/guest_memory.h"

void nimbus_guest_map_init(NimbusGuestMap* out, NimbusGuestMapFn fn, void* context) {
    if (out != NULL)
        *out = (NimbusGuestMap){.resolve = fn, .user = context};
}

bool nimbus_guest_map_lookup_slow(const NimbusGuestMap* resolver, u32 address, u32 size,
                                                NimbusGuestSpace space, NimbusGuestUse resource,
                                                NimbusHostRange* out) {
    NimbusHostRange scratch;
    NimbusHostRange* const dst = out != NULL ? out : &scratch;
    if (!resolver)
        return false;
    if (resolver->flat_ram != NULL) /* the inline path's case, for callers without an out pointer */
        return nimbus_guest_flat_range(*resolver->flat_ram, resolver->flat_size != NULL ? *resolver->flat_size : 0u,
                                       address, size, space, resource, dst);
    const NimbusGuestMapFn lookup = resolver->resolve;
    NimbusHostRange found = {0};
    if (lookup == NULL || !lookup(resolver->user, address, size, space, resource, &found))
        return false;
    *dst = found;
    return true;
}
