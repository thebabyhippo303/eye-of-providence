// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
/* gx_recomp.c - the GX register shadow (see nimbus/gx_recomp.h). Nimbus code, from public GameCube hardware facts:
 * the CP / BP / XF register maps, the FIFO command set, the VCD / VAT layout, GX texture tiling and format codes. */
#include <string.h>

#include "nimbus/gx_recomp.h"
#include "nimbus/yuyv_encode.h" /* XFB line count from the vertical scale */

/* ---- notes ---- */

static void say_state(NimbusGxShadow* gx, u32 kind, u32 index, u32 value, u32 aux0, u32 aux1) {
    if (gx->listener.state == NULL) return;
    const NimbusGxStateNote note = {kind, index, value, aux0, aux1};
    gx->listener.state(gx->listener.user, &note);
}

static void say_stream(NimbusGxShadow* gx, u32 kind, u32 address, u32 size, u32 space, u32 total) {
    if (gx->listener.stream == NULL) return;
    const NimbusGxStreamNote note = {kind, address, size, space, total};
    gx->listener.stream(gx->listener.user, &note);
}

static void say_resource(NimbusGxShadow* gx, const NimbusGxResourceNote* note) {
    if (gx->listener.resource != NULL) gx->listener.resource(gx->listener.user, note);
}

static bool resolve(const NimbusGxShadow* gx, u32 address, u32 size, NimbusGuestUse what,
                    NimbusHostRange* out) {
    return nimbus_guest_map_lookup(&gx->resolver, address, size, NIMBUS_GUEST_SPACE_PHYSICAL, what,
                                                 out);
}

/* BP image, TLUT and copy destinations carry a 21-bit address in 32-byte units.
   The upper three payload bits are not address bits and may retain prior register data. */
static u32 bp_address(u32 value) { return (value & 0x1FFFFFu) << 5; }

static u32 be32(const u8* p) { return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]; }

/* ---- setup and helpers ---- */

void nimbus_gxs_init(NimbusGxShadow* gx, const NimbusGuestMap* resolver) {
    if (!gx) return;
    memset(gx, 0, sizeof(NimbusGxShadow)); /* listener included */
    if (resolver) gx->resolver = *resolver;
}

void nimbus_gxs_listen(NimbusGxShadow* gx, const NimbusGxListener* listener) {
    if (gx == NULL) return;
    if (listener != NULL)
        gx->listener = *listener;
    else
        memset(&gx->listener, 0, sizeof gx->listener);
}

u32 nimbus_gxs_physical(u32 guest_addr) { return guest_addr & 0x1FFFFFFFu; }

/* Bits per texel by GX format code; 0 = no size. 0x0-0xE plain formats, 0x11-0x16 Z formats, 0x20-0x2C colour copy
   targets, 0x30-0x3C depth copy targets. A 4-bit format tiles 8x8 texels, 8-bit 8x4, 16- and 32-bit 4x4; a tile is
   32 bytes, 64 for 32-bit formats (two planes). */
static const u8 kTexelBits[0x40] = {
    [0x00] = 4,  [0x01] = 8,  [0x02] = 8,  [0x03] = 16, [0x04] = 16, [0x05] = 16, [0x06] = 32, [0x08] = 4,
    [0x09] = 8,  [0x0A] = 16, [0x0E] = 4,  [0x11] = 8,  [0x13] = 16, [0x16] = 32, [0x20] = 4,  [0x22] = 8,
    [0x23] = 16, [0x27] = 8,  [0x28] = 8,  [0x29] = 8,  [0x2A] = 8,  [0x2B] = 16, [0x2C] = 16, [0x30] = 4,
    [0x39] = 8,  [0x3A] = 8,  [0x3C] = 16,
};

bool nimbus_gxs_texture_bytes(u16 w, u16 h, u32 fmt, u32* bytes) {
    const u32 bits = fmt < sizeof kTexelBits ? kTexelBits[fmt] : 0u;
    if (bits == 0u || w == 0u || h == 0u || bytes == NULL) return false;
    const u32 tile_w = bits <= 8u ? 8u : 4u, tile_h = bits == 4u ? 8u : 4u;
    const u32 tiles = ((w + tile_w - 1u) / tile_w) * ((h + tile_h - 1u) / tile_h);
    *bytes = tiles * (bits == 32u ? 64u : 32u);
    return true;
}

bool nimbus_gxs_index_span(const void* vertices, u32 vsize, u16 n, u32 at, u8 width, u32 stride, u32 elem, u32 bias,
                           u32* span) {
    if (vertices == NULL || span == NULL || n == 0u || vsize == 0u || stride == 0u || elem == 0u) return false;
    if ((width != 1u && width != 2u) || (u64)at + width > vsize) return false;
    const u8* p = (const u8*)vertices + at;
    u32 top = 0u;
    if (width == 1u)
        for (u32 v = 0; v < n; ++v) top = p[(size_t)v * vsize] > top ? p[(size_t)v * vsize] : top;
    else
        for (u32 v = 0; v < n; ++v) {
            const u8* q = p + (size_t)v * vsize;
            const u32 index = (u32)q[0] << 8 | q[1];
            top = index > top ? index : top;
        }
    /* No wrap below 2^32 for the largest index means none for any: its need is the span. */
    if ((u64)top * stride + bias + elem <= 0xFFFFFFFFull) {
        *span = top * stride + bias + elem;
        return true;
    }
    u32 most = 0u; /* some need wraps: the largest of the wrapped needs, vertex by vertex */
    for (u32 v = 0; v < n; ++v) {
        const u8* q = p + (size_t)v * vsize;
        const u32 need = (width == 2u ? (u32)q[0] << 8 | q[1] : q[0]) * stride + bias + elem;
        most = need > most ? need : most;
    }
    *span = most;
    return true;
}

/* ---- command stream ---- */

bool nimbus_gxs_record(NimbusGxShadow* gx, const void* bytes, u32 n) {
    if (gx == NULL || bytes == NULL || n == 0u || n > NIMBUS_GXS_STREAM_LIMIT - gx->stream_bytes) return false;
    gx->stream_bytes += n;
    say_stream(gx, NIMBUS_GXN_FIFO, 0u, n, 0u, gx->stream_bytes);
    return true;
}

void nimbus_gxs_clear_stream(NimbusGxShadow* gx) {
    if (gx != NULL) gx->stream_bytes = 0u;
}

bool nimbus_gxs_open_list(NimbusGxShadow* gx, u32 address, u32 size, NimbusHostRange* list) {
    if (gx == NULL || size == 0u || ((address | size) & 31u) != 0u) return false; /* lists are 32-byte aligned */
    NimbusHostRange got;
    memset(&got, 0, sizeof got);
    if (!nimbus_guest_map_lookup(&gx->resolver, address, size, NIMBUS_GUEST_SPACE_AUTO,
                                               NIMBUS_GUEST_USE_DISPLAY_LIST, &got))
        return false;
    say_stream(gx, NIMBUS_GXN_LIST, address, size, (u32)got.space, 0u);
    if (list != NULL) *list = got;
    return true;
}

bool nimbus_gxs_flush_vertices(NimbusGxShadow* gx) {
    if (gx == NULL) return false;
    say_state(gx, NIMBUS_GXN_FLUSH_VERTICES, 0u, 0u, 0u, 0u);
    return true;
}

/* ---- CP ---- */

/* Matrix index A: bits 0-5 are a row of XF matrix memory; a position matrix spans three rows. */
static void pick_matrix(NimbusGxShadow* gx, u32 value) {
    const u32 m = (value & 63u) / 3u;
    gx->cp.matidx_a = value;
    gx->cp.pn_matrix = m < NIMBUS_GXXF_POS_COUNT ? m : 0u;
}

static void forget_layouts(NimbusGxShadow* gx) {
    for (u32 f = 0; f < NIMBUS_GXS_FORMATS; ++f) gx->layout[f].ok = false;
}

bool nimbus_gxs_set_cp(NimbusGxShadow* gx, u8 reg, u32 value, NimbusGxStateNote* note) {
    if (gx == NULL) return false;
    NimbusGxStateNote said = {0u, 0u, 0u, 0u, 0u};
    const u32 bank = reg & 0xF0u, entry = reg & 0x0Fu;
    if (bank == NIMBUS_GXCP_MATIDX_A) {
        if (entry == 0u) pick_matrix(gx, value);
    } else if ((bank == NIMBUS_GXCP_VCD || bank == NIMBUS_GXCP_VCD + 0x10u) && entry == 0u) {
        const u32 half = (bank - NIMBUS_GXCP_VCD) >> 4;
        gx->cp.vcd[half] = value;
        gx->cp.vcd_set[half] = true;
        forget_layouts(gx);  /* layouts are derived again when a draw needs one */
        said = (NimbusGxStateNote){NIMBUS_GXN_VCD, half, value, 0u, 0u};
    } else if (bank >= NIMBUS_GXCP_VAT && bank <= NIMBUS_GXCP_VAT + 0x20u && entry < NIMBUS_GXS_FORMATS) {
        const u32 group = (bank - NIMBUS_GXCP_VAT) >> 4;
        gx->cp.vat[group][entry] = value;
        gx->cp.vat_set[group][entry] = true;
        gx->layout[entry].ok = false;
        said = (NimbusGxStateNote){NIMBUS_GXN_VAT, entry, value, group, 0u};
    } else if (bank == NIMBUS_GXCP_ARRAY_BASE || bank == NIMBUS_GXCP_ARRAY_STRIDE) {
        NimbusGxArrayReg* a = &gx->cp.array[entry];
        if (bank == NIMBUS_GXCP_ARRAY_BASE) {
            a->base = value;
            a->has_base = true;
            said = (NimbusGxStateNote){NIMBUS_GXN_ARRAY_BASE, entry, value, 0u, 0u};
        } else {
            a->stride = value;
            a->has_stride = true;
            said = (NimbusGxStateNote){NIMBUS_GXN_ARRAY_STRIDE, entry, value, 0u, 0u};
        }
    } /* other registers: accepted, not kept */
    if (note != NULL) *note = said;
    return true;
}

bool nimbus_gxs_load_cp(NimbusGxShadow* gx, u8 reg, u32 value) {
    NimbusGxStateNote note;
    if (!nimbus_gxs_set_cp(gx, reg, value, &note)) return false;
    if (note.kind != 0u) say_state(gx, note.kind, note.index, note.value, note.aux0, note.aux1);
    return true;
}

bool nimbus_gxs_array_range(const NimbusGxShadow* gx, u8 array, u32 span, NimbusGxArrayRange* out) {
    if (gx == NULL || out == NULL || span == 0u || array >= NIMBUS_GXS_ARRAYS) return false;
    const NimbusGxArrayReg* a = &gx->cp.array[array];
    if (!a->has_base) return false;
    NimbusGxArrayRange got;
    memset(&got, 0, sizeof got);
    if (!resolve(gx, a->base, span, NIMBUS_GUEST_USE_VERTEX_ARRAY, &got.mem)) return false;
    got.stride = a->has_stride ? a->stride : 0u;
    got.span = span;
    got.array = array;
    *out = got;
    return true;
}

/* ---- BP ---- */

u32 nimbus_gxs_set_bp(NimbusGxShadow* gx, u8 reg, u32 value) {
    NimbusGxBpRegs* bp = &gx->bp;
    if (reg != NIMBUS_GXBP_MASK) {
        const u32 open = bp->set[NIMBUS_GXBP_MASK] ? bp->value[NIMBUS_GXBP_MASK] : 0xFFFFFFu; /* bits it may change */
        value = (bp->value[reg] & ~open & 0xFFFFFFu) | (value & open);
        bp->value[NIMBUS_GXBP_MASK] = 0xFFFFFFu; /* the mask holds for one write */
    }
    bp->value[reg] = value;
    bp->set[reg] = true;
    return value;
}

/* Texmap `map`'s register in a BP bank whose maps 0-3 start at `first` (maps 4-7 sit 0x20 higher). */
static u8 map_reg(u32 first, u32 map) { return (u8)(first + (map < 4u ? map : map + 0x1Cu)); }

/* The texmap a BP register of a per-map bank belongs to; false when it is not one. */
static bool reg_map(u8 reg, u32 first, u32* map) {
    const u32 low = (u32)reg - first, high = (u32)reg - (first + 0x20u); /* wrap to large values below the bank */
    if (low < 4u) *map = low;
    else if (high < 4u) *map = high + 4u;
    else return false;
    return true;
}

bool nimbus_gxs_bind_image(NimbusGxShadow* gx, u8 map, u32 image0, u32 image3, NimbusGxImage* out) {
    if (gx == NULL || map >= NIMBUS_GXS_TEXMAPS) return false;
    NimbusGxImage img;
    memset(&img, 0, sizeof img);
    img.width = (u16)((image0 & 0x3FFu) + 1u);
    img.height = (u16)(((image0 >> 10) & 0x3FFu) + 1u);
    img.format = (image0 >> 20) & 0xFu;
    img.base = bp_address(image3);
    if (!nimbus_gxs_texture_bytes(img.width, img.height, img.format, &img.bytes)) return false;
    const bool resident = gx->device_image && gx->device_image(gx->device_image_user, img.base, false);
    if (!resident && !resolve(gx, img.base, img.bytes, NIMBUS_GUEST_USE_TEXTURE, &img.mem)) return false;
    NimbusGxResourceNote note;
    memset(&note, 0, sizeof note);
    note.kind = resident ? NIMBUS_GXN_DEVICE_IMAGE : NIMBUS_GXN_IMAGE;
    note.index = map;
    note.address = img.base;
    note.size = img.bytes;
    note.format = img.format;
    note.width = img.width;
    note.height = img.height;
    /* colour-index images (C4, C8, C14X2) carry the palette their SETTLUT names, once it is loaded */
    const u32 tmem = gx->tex.lut_tmem[map];
    if (img.format >= 0x8u && img.format <= 0xAu && gx->tex.lut_set[map] && tmem < NIMBUS_GXS_TMEM_PALETTES &&
        gx->tex.palette[tmem].ok) {
        note.tlut_address = gx->tex.palette[tmem].base;
        note.tlut_format = gx->tex.lut_format[map];
        note.tlut_entries = gx->tex.palette[tmem].entries;
    }
    say_resource(gx, &note);
    if (out != NULL) *out = img;
    return true;
}

/* Re-resolves texmap `map` once both of its image registers were written (true until then). */
static bool rebind_map(NimbusGxShadow* gx, u32 map) {
    const u8 r0 = map_reg(NIMBUS_GXBP_IMAGE0, map), r3 = map_reg(NIMBUS_GXBP_IMAGE3, map);
    if (!gx->bp.set[r0] || !gx->bp.set[r3]) return true;
    return nimbus_gxs_bind_image(gx, (u8)map, gx->bp.value[r0], gx->bp.value[r3], NULL);
}

bool nimbus_gxs_load_palette(NimbusGxShadow* gx, u16 tmem, u32 src, u32 format, u16 entries) {
    if (gx == NULL || tmem >= NIMBUS_GXS_TMEM_PALETTES || entries == 0u) return false;
    NimbusGxPalette pal;
    memset(&pal, 0, sizeof pal);
    pal.base = bp_address(src);
    pal.bytes = (u32)entries * 2u;
    pal.format = format;
    pal.tmem = tmem;
    pal.entries = entries;
    if (!resolve(gx, pal.base, pal.bytes, NIMBUS_GUEST_USE_TLUT, &pal.mem)) return false;
    pal.ok = true;
    gx->tex.palette[tmem] = pal;
    NimbusGxResourceNote note;
    memset(&note, 0, sizeof note);
    note.kind = NIMBUS_GXN_PALETTE;
    note.index = tmem;
    note.address = pal.base;
    note.size = pal.bytes;
    note.format = format;
    say_resource(gx, &note);
    return true;
}

static void say_copy(NimbusGxShadow* gx, u32 base, u32 bytes, u32 format, u32 clear, u32 w, u32 h) {
    NimbusGxResourceNote note;
    memset(&note, 0, sizeof note);
    note.kind = NIMBUS_GXN_COPY;
    note.address = base;
    note.size = bytes;
    note.format = format;
    note.width = w & 0xFFFFu;
    note.height = h & 0xFFFFu;
    note.copy_src_x = gx->copy.src_x;
    note.copy_src_y = gx->copy.src_y;
    note.copy_clear = clear;
    say_resource(gx, &note);
}

bool nimbus_gxs_copy_target(NimbusGxShadow* gx, u32 base, u32 bytes, NimbusHostRange* out) {
    if (gx == NULL || bytes == 0u) return false;
    NimbusHostRange got;
    memset(&got, 0, sizeof got);
    if (!resolve(gx, base, bytes, NIMBUS_GUEST_USE_COPY_DESTINATION, &got)) return false;
    say_copy(gx, base, bytes, gx->copy.format, gx->copy.clear, gx->copy.src_w, gx->copy.src_h);
    if (out != NULL) *out = got;
    return true;
}

/* A box-filtered copy halves the source, rounding up. */
static u32 halved(u32 v) { return (v + 1u) / 2u; }

bool nimbus_gxs_copy_to_xfb(NimbusGxShadow* gx, u32 clear) {
    if (gx == NULL) return false;
    NimbusGxCopyRegs* c = &gx->copy;
    const u32 go = gx->bp.set[NIMBUS_GXBP_COPY_GO] ? gx->bp.value[NIMBUS_GXBP_COPY_GO] : 0u;
    u32 w = c->src_w != 0u ? c->src_w : 1u, h = c->src_h != 0u ? c->src_h : 1u; /* the stored size stays */
    if ((go & NIMBUS_GXCOPY_HALVE) != 0u) {
        w = halved(w);
        h = halved(h);
    }
    u32 scale = 256u;
    if (gx->bp.set[NIMBUS_GXBP_COPY_YSCALE]) {
        scale = gx->bp.value[NIMBUS_GXBP_COPY_YSCALE] & 0x1FFu;
        c->yscale = scale;
        c->has_yscale = true;
    } else if (c->has_yscale) {
        scale = c->yscale & 0x1FFu;
    }
    c->xfb_lines = nimbus_xfb_height_from_yscale(h, scale, (go & NIMBUS_GXCOPY_SCALE_INVERT) != 0u);
    c->has_xfb_lines = true;
    if (gx->bp.set[NIMBUS_GXBP_COPY_STRIDE]) {
        c->stride = gx->bp.value[NIMBUS_GXBP_COPY_STRIDE] << 5;
        c->has_stride = true;
    }
    /* YUYV, two bytes a pixel; rows of the programmed stride (made even) when it is wide enough */
    const u32 row = c->has_stride && c->stride >= 2u * w ? c->stride + (c->stride & 1u) : 2u * w;
    const u32 base = c->has_addr ? c->addr : 0u;
    const u32 bytes = base != 0u ? row * c->xfb_lines : 0u;
    c->format = NIMBUS_GXCOPY_XFB_FORMAT;
    c->clear = clear;
    c->bytes = bytes;
    if (base != 0u && bytes != 0u) { /* depth stays; the destination changes only when this one resolves */
        NimbusHostRange got;
        memset(&got, 0, sizeof got);
        if (resolve(gx, base, bytes, NIMBUS_GUEST_USE_COPY_DESTINATION, &got)) {
            c->dest = got;
            c->has_dest = true;
        }
    }
    say_copy(gx, base, bytes, NIMBUS_GXCOPY_XFB_FORMAT, clear, w, h);
    return true;
}

/* The GX texture format an EFB copy writes, by the trigger's 4-bit target (bit 3 of the register is its high bit,
   bits 4-6 the low three): [0] from colour, [1] when the EFB holds depth. 0xFF: no code of its own (RGBA8 / Z24X8).
   With the intensity bit, colour targets 0-3 are I4, I8, IA4, IA8 (the target itself). */
static const u8 kCopyFormat[16][2] = {
    {0x20, 0x30}, {0x28, 0x11}, {0x22, 0xFF}, {0x23, 0x13}, {0x04, 0xFF}, {0x05, 0xFF}, {0xFF, 0xFF}, {0x27, 0xFF},
    {0x28, 0x11}, {0x29, 0x39}, {0x2A, 0x3A}, {0x2B, 0x13}, {0x2C, 0x3C}, {0xFF, 0xFF}, {0xFF, 0xFF}, {0xFF, 0xFF},
};

static u32 copy_format(u32 go, bool depth) {
    const u32 target = ((go >> 4) & 7u) | (go & 8u);
    const u8 code = kCopyFormat[target][depth ? 1 : 0];
    if (depth) return code != 0xFFu ? code : 0x16u;
    if ((go & NIMBUS_GXCOPY_INTENSITY) != 0u && target <= 3u) return target;
    return code != 0xFFu ? code : 0x06u;
}

/* An EFB copy into a texture, sized in the format it writes. Depth, format and clear are kept even when the copy
   then fails; the destination changes only when it resolves. */
static bool copy_to_texture(NimbusGxShadow* gx, u32 go, u32 clear) {
    NimbusGxCopyRegs* c = &gx->copy;
    if (!c->has_addr) return false;
    const u32 src_w = c->src_w > 1u ? c->src_w : 1u, src_h = c->src_h > 1u ? c->src_h : 1u;
    const bool halve = (go & NIMBUS_GXCOPY_HALVE) != 0u;
    const u32 dst_w = halve ? halved(src_w) : src_w;
    const u32 dst_h = halve ? halved(src_h) : src_h;
    c->depth = gx->bp.set[NIMBUS_GXBP_PE_CONTROL] && (gx->bp.value[NIMBUS_GXBP_PE_CONTROL] & 7u) == 3u;
    c->format = copy_format(go, c->depth);
    c->clear = clear;
    if (!nimbus_gxs_texture_bytes((u16)dst_w, (u16)dst_h, c->format, &c->bytes)) return false;
    c->src_w = src_w;
    c->src_h = src_h;
    if (gx->device_image) {
        c->has_dest = false;
        memset(&c->dest, 0, sizeof c->dest);
        if (!gx->device_image(gx->device_image_user, c->addr, true)) return false;
        say_copy(gx, c->addr, c->bytes, c->format, clear, c->src_w, c->src_h);
        return true;
    }
    if (!nimbus_gxs_copy_target(gx, c->addr, c->bytes, &c->dest)) return false;
    c->has_dest = true;
    return true;
}

/* The copy setup registers; false when reg is none of them. */
static bool latch_copy(NimbusGxCopyRegs* c, u8 reg, u32 v) {
    switch (reg) {
    case NIMBUS_GXBP_COPY_SRC_XY: c->src_x = v & 0x3FFu; c->src_y = (v >> 10) & 0x3FFu; return true;
    case NIMBUS_GXBP_COPY_SRC_WH: c->src_w = (v & 0x3FFu) + 1u; c->src_h = ((v >> 10) & 0x3FFu) + 1u; return true;
    case NIMBUS_GXBP_COPY_DEST: c->addr = bp_address(v); c->has_addr = true; return true;
    case NIMBUS_GXBP_COPY_STRIDE: c->stride = v << 5; c->has_stride = true; return true;
    case NIMBUS_GXBP_COPY_YSCALE: c->yscale = v & 0x1FFu; c->has_yscale = true; return true;
    default: return false;
    }
}

bool nimbus_gxs_bp_command(NimbusGxShadow* gx, u8 reg, u32 value) {
    if (gx == NULL) return false;
    const u32 before = gx->bp.value[reg];
    value = nimbus_gxs_set_bp(gx, reg, value & 0xFFFFFFu);
    say_state(gx, NIMBUS_GXN_BP, reg, value, 0u, 0u);
    if (reg == NIMBUS_GXBP_GENMODE) { /* every write reports the flag: consumers keep it */
        gx->bp.cull_all = ((value >> 14) & 3u) == 3u;
        say_state(gx, NIMBUS_GXN_CULL, 0u, gx->bp.cull_all ? 1u : 0u, 0u, 0u);
        return true;
    }
    u32 map = 0u;
    /* IMAGE0 (size, format) usually comes before the map's new IMAGE3 (address): paired with the old address it may
       not resolve, and the IMAGE3 write that follows settles it - so only IMAGE3 reports a failure. */
    if (reg_map(reg, NIMBUS_GXBP_IMAGE0, &map)) {
        (void)rebind_map(gx, map);
        return true;
    }
    if (reg_map(reg, NIMBUS_GXBP_IMAGE3, &map)) return rebind_map(gx, map);
    /* IMAGE1 bit 21: the map reads TMEM as the game preloaded it, at the lines IMAGE1 and IMAGE2 give, and not RAM. A game
       that goes from such a map to an ordinary one at the address IMAGE3 still holds, or to other lines, writes only these:
       that is a new image too (Harvest Moon: A Wonderful Life's buildings after their lit windows). */
    if (reg_map(reg, NIMBUS_GXBP_IMAGE1, &map)) {
        if (before != value && ((before | value) & NIMBUS_GXIMAGE1_PRELOADED) != 0u) (void)rebind_map(gx, map);
        return true;
    }
    if (reg_map(reg, NIMBUS_GXBP_IMAGE2, &map)) {
        const u32 image1 = gx->bp.value[map_reg(NIMBUS_GXBP_IMAGE1, map)];
        if (before != value && (image1 & NIMBUS_GXIMAGE1_PRELOADED) != 0u) (void)rebind_map(gx, map);
        return true;
    }
    if (reg_map(reg, NIMBUS_GXBP_SETTLUT, &map)) {
        gx->tex.lut_tmem[map] = (u16)(value & 0x3FFu);
        gx->tex.lut_format[map] = (value >> 10) & 3u;
        gx->tex.lut_set[map] = true;
        return rebind_map(gx, map);
    }
    if (reg == NIMBUS_GXBP_COPY_GO) {
        const u32 clear = (value & NIMBUS_GXCOPY_CLEAR) != 0u ? 1u : 0u;
        return (value & NIMBUS_GXCOPY_TO_XFB) != 0u ? nimbus_gxs_copy_to_xfb(gx, clear)
                                                    : copy_to_texture(gx, value, clear);
    }
    if (latch_copy(&gx->copy, reg, value)) return true;
    if (reg == NIMBUS_GXBP_TLUT_GO) {
        const u16 tmem = (u16)(value & 0x3FFu);
        const u32 lines = (value >> 10) & 0x7FFu;
        if (lines == 0u || !gx->bp.set[NIMBUS_GXBP_TLUT_SRC]) return true;
        (void)nimbus_gxs_load_palette(gx, tmem, gx->bp.value[NIMBUS_GXBP_TLUT_SRC], 0u, (u16)(lines * 16u));
        /* maps bound before their palette arrived are published again with it */
        for (u32 m = 0; m < NIMBUS_GXS_TEXMAPS; ++m)
            if (gx->tex.lut_set[m] && gx->tex.lut_tmem[m] == tmem && !rebind_map(gx, m)) return false;
    }
    return true;
}

/* ---- XF ---- */

bool nimbus_gxs_note_xf(NimbusGxShadow* gx, u16 address, u8 n) {
    if (gx == NULL || n == 0u) return false;
    say_state(gx, NIMBUS_GXN_XF, address, n, 0u, 0u);
    return true;
}

/* XF memory below the registers: blocks of equal entries. */
typedef struct XfBlock {
    u32 first, words, entry_words;
} XfBlock;

static const XfBlock kXfBlocks[5] = {
    {NIMBUS_GXXF_POS, NIMBUS_GXXF_POS_COUNT * 12u, 12u},   {NIMBUS_GXXF_TEX, NIMBUS_GXXF_TEX_COUNT * 12u, 12u},
    {NIMBUS_GXXF_NRM, NIMBUS_GXXF_NRM_WORDS, 9u},          {NIMBUS_GXXF_POST, NIMBUS_GXXF_POST_ROWS * 4u, 4u},
    {NIMBUS_GXXF_LIGHT, NIMBUS_GXXF_LIGHTS * 16u, 16u},
};

/* Block b's storage and per-entry written bits (u16 per entry, u8 for the post rows). */
static void* block_words(NimbusGxXfRegs* xf, u32 b) {
    void* const at[5] = {xf->pos, xf->tex, xf->nrm, xf->post, xf->light};
    return at[b];
}

/* Words [rel, rel + n) of block b (host order): stored, and their bits set in each entry they touch. */
static void fill_block(NimbusGxXfRegs* xf, u32 b, u32 rel, u32 n, const u32* src) {
    u8* dst = (u8*)block_words(xf, b) + 4u * rel; /* float blocks take the words' bits as they are */
    memcpy(dst, src, 4u * (size_t)n);
    const u32 ew = kXfBlocks[b].entry_words;
    for (u32 e = rel / ew, w = rel % ew, left = n; left != 0u; ++e, w = 0u) {
        const u32 take = left < ew - w ? left : ew - w;
        const u32 bits = ((1u << take) - 1u) << w;
        switch (b) {
        case 0: xf->pos_written[e] = (u16)(xf->pos_written[e] | bits); xf->pos_whole[e] = xf->pos_written[e] == 0xFFFu; break;
        case 1: xf->tex_written[e] = (u16)(xf->tex_written[e] | bits); break;
        case 2: xf->nrm_written[e] = (u16)(xf->nrm_written[e] | bits); break;
        case 3: xf->post_written[e] = (u8)(xf->post_written[e] | bits); break;
        default: xf->light_written[e] = (u16)(xf->light_written[e] | bits); break;
        }
        left -= take;
    }
}

/* One word at a register address (0x1009 on). */
static bool load_xf_reg(NimbusGxShadow* gx, u32 addr, u32 word) {
    NimbusGxXfRegs* xf = &gx->xf;
    bool kept = false;
    f32 f;
    memcpy(&f, &word, sizeof f);
    if (addr - NIMBUS_GXXF_REGS < NIMBUS_GXXF_REG_COUNT) { /* the raw window keeps every word it covers */
        xf->regs[addr - NIMBUS_GXXF_REGS] = word;
        xf->regs_written |= (u64)1u << (addr - NIMBUS_GXXF_REGS);
        kept = true;
    }
    if (addr - NIMBUS_GXXF_CHAN < NIMBUS_GXXF_CHANS) {
        xf->chan[addr - NIMBUS_GXXF_CHAN] = word;
        xf->chan_written = (u16)(xf->chan_written | 1u << (addr - NIMBUS_GXXF_CHAN));
        kept = true;
    } else if (addr == NIMBUS_GXXF_DUALTEX) {
        xf->dualtex = word;
        xf->has_dualtex = true;
        kept = true;
    } else if (addr == NIMBUS_GXXF_REGS) {
        pick_matrix(gx, word);
        kept = true;
    } else if (addr - NIMBUS_GXXF_VIEWPORT < 6u) {
        xf->viewport[addr - NIMBUS_GXXF_VIEWPORT] = f;
        xf->has_viewport = true;
        kept = true;
    } else if (addr - NIMBUS_GXXF_PROJECTION < 6u) {
        xf->projection[addr - NIMBUS_GXXF_PROJECTION] = f;
        xf->has_projection = true;
        kept = true;
    } else if (addr == NIMBUS_GXXF_PROJECTION_KIND) {
        xf->projection_kind = word; /* kept, but it does not count as a capture */
    }
    return kept;
}

bool nimbus_gxs_load_xf_words(NimbusGxShadow* gx, u16 address, u8 n, const u32* words) {
    if (gx == NULL || n == 0u || words == NULL) return false;
    const u32 end = (u32)address + n;
    bool kept = false;
    for (u32 b = 0; b < 5u; ++b) { /* memory blocks: one run per block the load overlaps */
        const u32 lo = kXfBlocks[b].first, hi = lo + kXfBlocks[b].words;
        const u32 from = address > lo ? address : lo, to = end < hi ? end : hi;
        if (from >= to) continue;
        fill_block(&gx->xf, b, from - lo, to - from, words + (from - address));
        kept = true;
    }
    for (u32 a = address > NIMBUS_GXXF_CHAN ? address : NIMBUS_GXXF_CHAN; a < end; ++a)
        kept |= load_xf_reg(gx, a, words[a - address]);
    return kept;
}

bool nimbus_gxs_load_xf(NimbusGxShadow* gx, u16 address, u8 n, const u8* words) {
    if (gx == NULL || n == 0u || words == NULL) return false;
    u32 w[255];
    for (u32 i = 0; i < n; ++i) w[i] = be32(words + 4u * i);
    return nimbus_gxs_load_xf_words(gx, address, n, w);
}

/* ---- vertex layouts ---- */

static u32 component_bytes(u32 code) { return code < 2u ? 1u : code < 4u ? 2u : 4u; }

/* Bytes of one element of CP array `array` (0-11) under a format's VAT words, and in *fields how many index fields
   an indexed attribute of it takes. 0: the format gives no size. */
static u32 element_bytes(u32 array, const u32 vat[3], u32* fields) {
    *fields = 1u;
    if (array == 0u) return ((vat[0] & 1u) ? 3u : 2u) * component_bytes((vat[0] >> 1) & 7u);
    if (array == 1u) {
        const u32 one = 3u * component_bytes((vat[0] >> 10) & 7u);
        if ((vat[0] & (1u << 9)) == 0u) return one; /* a normal alone */
        if ((vat[0] >> 31) != 0u) {                 /* normal, binormal, tangent: an index each */
            *fields = 3u;
            return one;
        }
        return 3u * one;
    }
    if (array < 4u) {
        static const u8 colour[8] = {2, 3, 4, 2, 3, 4, 0, 0}; /* RGB565 RGB8 RGBX8 RGBA4 RGBA6 RGBA8 */
        return colour[(vat[0] >> (array == 2u ? 14u : 18u)) & 7u];
    }
    /* texture coordinates: (VAT group, bit) of each one's two-component bit; its format follows it */
    static const u8 where[8][2] = {{0, 21}, {1, 0}, {1, 9}, {1, 18}, {1, 27}, {2, 5}, {2, 14}, {2, 23}};
    const u32 w = vat[where[array - 4u][0]] >> where[array - 4u][1];
    return ((w & 1u) ? 2u : 1u) * component_bytes((w >> 1) & 7u);
}

static bool add_field(NimbusGxLayout* l, u32 array, u32 at, u32 width, u32 elem) {
    if (l->fields >= NIMBUS_GXS_INDEX_FIELDS || elem == 0u) return false;
    NimbusGxIndexField* f = &l->field[l->fields++];
    f->at = at;
    f->elem = elem;
    f->bias = 0u;
    f->array = (u8)array;
    f->width = (u8)width;
    f->ok = true;
    return true;
}

/* GX vertex order: the matrix index bytes (VCD bits 0-8, one byte each), then position, normal, colour 0 and 1
   (VCD low half, two bits each from bit 9) and texture coordinates 0-7 (high half). Attribute type 0 none,
   1 direct, 2 / 3 an 8 / 16-bit index. */
static bool derive(const NimbusGxShadow* gx, u8 fmt, NimbusGxLayout* out) {
    if (fmt >= NIMBUS_GXS_FORMATS || (!gx->cp.vcd_set[0] && !gx->cp.vcd_set[1])) return false;
    memset(out, 0, sizeof *out);
    const u32 vat[3] = {gx->cp.vat[0][fmt], gx->cp.vat[1][fmt], gx->cp.vat[2][fmt]};
    u32 at = (u32)__builtin_popcount(gx->cp.vcd[0] & 0x1FFu);
    for (u32 a = 0; a < 12u; ++a) {
        const u32 type = a < 4u ? (gx->cp.vcd[0] >> (9u + 2u * a)) & 3u : (gx->cp.vcd[1] >> (2u * (a - 4u))) & 3u;
        if (type == 0u) continue;
        u32 fields;
        const u32 elem = element_bytes(a, vat, &fields);
        if (elem == 0u) return false;
        if (type == 1u) {
            at += elem * fields;
            continue;
        }
        for (u32 k = 0; k < fields; ++k, at += type - 1u)
            if (!add_field(out, a, at, type - 1u, elem)) return false;
    }
    if (at == 0u) return false;
    out->size = at;
    out->ok = true;
    return true;
}

bool nimbus_gxs_layout(NimbusGxShadow* gx, u8 fmt) {
    if (gx == NULL || fmt >= NIMBUS_GXS_FORMATS) return false;
    NimbusGxLayout l;
    if (!derive(gx, fmt, &l)) return false;
    gx->layout[fmt] = l;
    return true;
}

bool nimbus_gxs_announce_layout(NimbusGxShadow* gx, u8 fmt) {
    if (!nimbus_gxs_layout(gx, fmt)) return false;
    say_state(gx, NIMBUS_GXN_LAYOUT, fmt, gx->layout[fmt].size, gx->layout[fmt].fields, 0u);
    return true;
}
