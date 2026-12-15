// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#include "nimbus/gx_recomp.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static unsigned char bytes[1024];
static bool mapped(void* user, u32 address, u32 size, NimbusGuestSpace space,
                   NimbusGuestUse resource, NimbusHostRange* out) {
    (void)user;
    if ((u64)address + size > 0x04000000u || size > sizeof bytes) return false;
    *out = (NimbusHostRange){bytes, address, size, sizeof bytes, space, resource};
    return true;
}

int main(void) {
    NimbusGuestMap memory;
    nimbus_guest_map_init(&memory, mapped, NULL);
    NimbusGxShadow gx;
    nimbus_gxs_init(&gx, &memory);
    const u32 addresses[] = {0u, 0x20u, 0x0077b020u, 0x02000000u, 0x03fffe00u};
    for (unsigned a = 0; a < sizeof addresses / sizeof addresses[0]; ++a) {
      const u32 address = addresses[a];
      for (u32 upper = 0; upper < 8; ++upper) {
        const u32 encoded = (address >> 5) | (upper << 21);
        NimbusGxImage image;
        assert(nimbus_gxs_bind_image(&gx, 0, 7u | (7u << 10), encoded, &image));
        assert(image.base == address);
        assert(nimbus_gxs_load_palette(&gx, 512, encoded, 2, 256));
        assert(gx.tex.palette[512].base == address);
        assert(nimbus_gxs_bp_command(&gx, NIMBUS_GXBP_COPY_DEST, encoded));
        assert(gx.copy.addr == address);
    }
    }
    const u32 address = 0x0077b020u;
    // Captured BK1 sequence: an earlier palette must be replaced by the load
    // whose reserved bits are set, rather than surviving a failed range lookup.
    assert(nimbus_gxs_bp_command(&gx, NIMBUS_GXBP_TLUT_SRC, 0x03b57cu));
    assert(nimbus_gxs_bp_command(&gx, NIMBUS_GXBP_TLUT_GO, 0x004200u));
    assert(gx.tex.palette[512].base == 0x0076af80u);
    assert(nimbus_gxs_bp_command(&gx, NIMBUS_GXBP_TLUT_SRC, 0x63bd81u));
    assert(nimbus_gxs_bp_command(&gx, NIMBUS_GXBP_TLUT_GO, 0x004200u));
    assert(gx.tex.palette[512].base == address);
    puts("BP address reserved bits and BK1 palette replacement: PASS");
}
