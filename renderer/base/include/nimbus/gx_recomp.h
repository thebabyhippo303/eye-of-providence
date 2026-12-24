// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
/* gx_recomp.h - the GX register shadow of the Nimbus front end (C11 and C++).
 *
 * A NimbusGxShadow holds what the front end knows about the GPU between two commands:
 *   cp      vertex arrays (base, stride), the vertex descriptor and the attribute formats of each VAT format, the
 *           matrix index;
 *   bp      the 256 BP registers (a write goes through the one-shot mask at 0xFE) and genMode's cull-everything flag;
 *   tex     each texmap's palette selection and the palettes loaded into TMEM;
 *   copy    the EFB copy registers and where the last copy went;
 *   xf      the XF memory and registers the stream loaded: matrices, lights, colour channels, viewport, projection;
 *   layout  the vertex layout of each VAT format, derived when a draw needs it.
 * Every change a renderer needs is handed to the shadow's listener the moment it happens, as a typed note
 * (stream, state or resource); the shadow keeps no event log of its own. Guest memory is only reached through the
 * shadow's NimbusGuestMap.
 *
 * Register numbers, bit fields, XF addresses and command opcodes below are public GameCube hardware facts.
 */
#ifndef NIMBUS_GX_SHADOW_H
#define NIMBUS_GX_SHADOW_H

#include "guest_memory.h" /* u8-u64, f32, the resolver; it brings stdint.h and stdbool.h along */

#ifdef __cplusplus
extern "C" {
#endif

/* ==== hardware facts ==== */

enum {                                 /* command opcodes: the first byte of a FIFO command */
    NIMBUS_GXOP_NOP = 0x00,
    NIMBUS_GXOP_CP = 0x08,             /* + reg byte + BE u32 */
    NIMBUS_GXOP_XF = 0x10,             /* + BE u32 (words - 1) << 16 | address, then the words */
    NIMBUS_GXOP_XF_INDEXED = 0x20,     /* 0x20 / 0x28 / 0x30 / 0x38 read CP arrays 12-15 */
    NIMBUS_GXOP_CALL_LIST = 0x40,      /* + BE address + BE size */
    NIMBUS_GXOP_FLUSH_VERTICES = 0x48, /* vertex cache invalidate */
    NIMBUS_GXOP_BP = 0x61,             /* + BE u32 register << 24 | value */
    NIMBUS_GXOP_DRAW = 0x80            /* 0x80-0xBF: primitive << 3 | VAT format, BE u16 vertices, vertex data */
};

enum {                                 /* CP register banks (high nibble; the low one picks a format or array) */
    NIMBUS_GXCP_MATIDX_A = 0x30, NIMBUS_GXCP_MATIDX_B = 0x40,
    NIMBUS_GXCP_VCD = 0x50,            /* 0x50 low half, 0x60 high half */
    NIMBUS_GXCP_VAT = 0x70,            /* 0x70 / 0x80 / 0x90: groups A, B, C */
    NIMBUS_GXCP_ARRAY_BASE = 0xA0, NIMBUS_GXCP_ARRAY_STRIDE = 0xB0
};

enum {                                 /* BP registers */
    NIMBUS_GXBP_GENMODE = 0x00,        /* bits 14-15: cull mode, 3 culls everything */
    NIMBUS_GXBP_PE_CONTROL = 0x43,     /* bits 0-2: EFB pixel format, 3 = Z24 (copies then read depth) */
    NIMBUS_GXBP_COPY_SRC_XY = 0x49,    /* x bits 0-9, y bits 10-19 */
    NIMBUS_GXBP_COPY_SRC_WH = 0x4A,    /* width - 1, height - 1 in the same places */
    NIMBUS_GXBP_COPY_DEST = 0x4B,      /* 32-byte units */
    NIMBUS_GXBP_COPY_STRIDE = 0x4D,    /* 32-byte units */
    NIMBUS_GXBP_COPY_YSCALE = 0x4E,    /* 9 bits, 256 = 1:1 */
    NIMBUS_GXBP_COPY_GO = 0x52,        /* the copy trigger */
    NIMBUS_GXBP_TMEM_GO = 0x63,        /* a TMEM preload: 32-byte lines bits 0-14, type bits 15-16; source and lines in 0x60-0x62 */
    NIMBUS_GXBP_TLUT_SRC = 0x64,       /* palette source, 32-byte units */
    NIMBUS_GXBP_TLUT_GO = 0x65,        /* TMEM offset bits 0-9, 16-entry lines bits 10-20: loads the palette */
    NIMBUS_GXBP_IMAGE0 = 0x88,         /* per texmap: size and format (maps 0-3 here, 4-7 at +0x20) */
    NIMBUS_GXBP_IMAGE1 = 0x8C,         /* per texmap: where the map's even TMEM bank is, and whether the game preloaded it */
    NIMBUS_GXBP_IMAGE2 = 0x90,         /* per texmap: the odd TMEM bank */
    NIMBUS_GXBP_IMAGE3 = 0x94,         /* per texmap: image address */
    NIMBUS_GXBP_SETTLUT = 0x98,        /* per texmap: palette TMEM offset and format */
    NIMBUS_GXBP_MASK = 0xFE            /* bits the next BP write may change */
};

enum {                                 /* copy trigger (BP 0x52) bits */
    NIMBUS_GXCOPY_HALVE = 1u << 9, NIMBUS_GXCOPY_SCALE_INVERT = 1u << 10, NIMBUS_GXCOPY_CLEAR = 1u << 11,
    NIMBUS_GXCOPY_TO_XFB = 1u << 14, NIMBUS_GXCOPY_INTENSITY = 1u << 15
};
#define NIMBUS_GXCOPY_XFB_FORMAT 0xFu  /* the format a copy to the XFB reports */
#define NIMBUS_GXIMAGE1_PRELOADED (1u << 21) /* IMAGE1: the map samples TMEM as the game loaded it (GXLoadTexObjPreLoaded) */

enum {                                 /* XF word addresses */
    NIMBUS_GXXF_POS = 0x000, NIMBUS_GXXF_TEX = 0x078, NIMBUS_GXXF_NRM = 0x400, NIMBUS_GXXF_POST = 0x500,
    NIMBUS_GXXF_LIGHT = 0x600,
    NIMBUS_GXXF_CHAN = 0x1009,         /* colour count, ambient / material colours, channel controls */
    NIMBUS_GXXF_DUALTEX = 0x1012,      /* bit 0: dual texture transform */
    NIMBUS_GXXF_REGS = 0x1018,         /* the raw window: matrix index A first */
    NIMBUS_GXXF_VIEWPORT = 0x101A, NIMBUS_GXXF_PROJECTION = 0x1020, NIMBUS_GXXF_PROJECTION_KIND = 0x1026
};
#define NIMBUS_GXXF_POS_COUNT 10u      /* position / normal matrices, 3x4 */
#define NIMBUS_GXXF_TEX_COUNT 11u      /* texture matrices, 3x4 (the last one the identity slot) */
#define NIMBUS_GXXF_NRM_COUNT 11u      /* normal matrices, 3x3 */
#define NIMBUS_GXXF_NRM_WORDS 0x60u    /* words kept from 0x400: ten matrices and six words of the 11th */
#define NIMBUS_GXXF_POST_ROWS 64u      /* post-transform rows, 4 words */
#define NIMBUS_GXXF_LIGHTS 8u          /* lights, 16 words */
#define NIMBUS_GXXF_CHANS 9u
#define NIMBUS_GXXF_REG_COUNT 64u

/* ==== sizes ==== */
#define NIMBUS_GXS_ARRAYS 16u          /* 0 position, 1 normal, 2-3 colours, 4-11 texcoords, 12-15 XF A-D */
#define NIMBUS_GXS_FORMATS 8u          /* VAT formats */
#define NIMBUS_GXS_TEXMAPS 8u
#define NIMBUS_GXS_TMEM_PALETTES 1024u /* palettes by 10-bit TMEM offset */
#define NIMBUS_GXS_INDEX_FIELDS 24u    /* index fields of one vertex (NBT with three indices counts three) */
#define NIMBUS_GXS_LIST_DEPTH 4u       /* nested CALL_LIST levels followed */
#define NIMBUS_GXS_STREAM_LIMIT 262144u /* FIFO bytes recorded between two clears */

/* ==== notes to the listener ==== */
/* Kinds count from 1, in the order of the render packet kinds they become. */
enum { NIMBUS_GXN_FIFO = 1, NIMBUS_GXN_LIST };
enum {
    NIMBUS_GXN_ARRAY_BASE = 1, NIMBUS_GXN_ARRAY_STRIDE, NIMBUS_GXN_VCD, NIMBUS_GXN_VAT, NIMBUS_GXN_LAYOUT,
    NIMBUS_GXN_BP, NIMBUS_GXN_XF, NIMBUS_GXN_XF_INDEXED, NIMBUS_GXN_CULL, NIMBUS_GXN_FLUSH_VERTICES
};
enum { NIMBUS_GXN_SPAN = 1, NIMBUS_GXN_IMAGE, NIMBUS_GXN_PALETTE, NIMBUS_GXN_COPY, NIMBUS_GXN_DEVICE_IMAGE };

/* Command bytes: FIFO bytes recorded (size, running total) or a display list (address, size, space). */
typedef struct NimbusGxStreamNote {
    u32 kind, address, size, space, total;
} NimbusGxStreamNote;

/* A register change. index / value / aux by kind: ARRAY_BASE / ARRAY_STRIDE (array, value), VCD (half, value),
   VAT (format, value, group), LAYOUT (format, vertex bytes, index fields), BP (register, stored value),
   XF (address, words), XF_INDEXED (array, element, address, words), CULL (0, flag), FLUSH_VERTICES. */
typedef struct NimbusGxStateNote {
    u32 kind, index, value, aux0, aux1;
} NimbusGxStateNote;

/* Guest memory a draw depends on. SPAN: array `index`, bytes `size` its indices reach over `count` vertices of
   format vtx_fmt (field at vertex_offset, index_size and element_size bytes). IMAGE: texmap `index`, address,
   bytes, format, width x height, and its palette (tlut_*) when it is a colour-index image with one loaded.
   PALETTE: TMEM offset `index`, address, bytes, format. COPY: destination, bytes, format, source x / y,
   width x height, clear flag. */
typedef struct NimbusGxResourceNote {
    u32 kind, index;
    u32 address, size, format, count;
    u32 vtx_fmt, vertex_offset, index_size, element_size;
    u32 width, height;
    u32 tlut_address, tlut_format, tlut_entries;
    u32 copy_src_x, copy_src_y, copy_clear;
} NimbusGxResourceNote;

typedef struct NimbusGxListener {
    void* user;
    void (*stream)(void* user, const NimbusGxStreamNote* note);
    void (*state)(void* user, const NimbusGxStateNote* note);
    void (*resource)(void* user, const NimbusGxResourceNote* note);
} NimbusGxListener;

/* ==== the shadow ==== */

typedef struct NimbusGxArrayReg {
    u32 base, stride;                      /* physical address of element 0, bytes between elements */
    bool has_base, has_stride;
} NimbusGxArrayReg;

typedef struct NimbusGxCpRegs {
    NimbusGxArrayReg array[NIMBUS_GXS_ARRAYS];
    u32 vcd[2];                            /* [0] CP 0x50, [1] CP 0x60 */
    u32 vat[3][NIMBUS_GXS_FORMATS];        /* [group][format]: CP 0x70 / 0x80 / 0x90 + format */
    bool vcd_set[2];
    bool vat_set[3][NIMBUS_GXS_FORMATS];
    u32 matidx_a;                          /* matrix index A as written (CP 0x30 or XF 0x1018) */
    u32 pn_matrix;                         /* the position matrix it picks: row / 3, 0 past the tenth */
} NimbusGxCpRegs;

typedef struct NimbusGxBpRegs {
    u32 value[256];
    bool set[256];
    bool cull_all;                         /* genMode's cull mode is 3 */
} NimbusGxBpRegs;

/* XF memory as written, matrices and lights word by word. *_written: one bit per word (a position matrix is
   whole once all twelve are in). Floats keep the bits the stream sent. */
typedef struct NimbusGxXfRegs {
    f32 pos[NIMBUS_GXXF_POS_COUNT][12];
    f32 tex[NIMBUS_GXXF_TEX_COUNT][12];
    f32 nrm[NIMBUS_GXXF_NRM_COUNT][9];
    f32 post[NIMBUS_GXXF_POST_ROWS][4];
    u32 light[NIMBUS_GXXF_LIGHTS][16];
    u32 chan[NIMBUS_GXXF_CHANS];
    u32 regs[NIMBUS_GXXF_REG_COUNT];
    f32 viewport[6], projection[6];
    u32 projection_kind, dualtex;
    u64 regs_written;
    u16 pos_written[NIMBUS_GXXF_POS_COUNT], tex_written[NIMBUS_GXXF_TEX_COUNT], nrm_written[NIMBUS_GXXF_NRM_COUNT];
    u16 light_written[NIMBUS_GXXF_LIGHTS], chan_written;
    u8 post_written[NIMBUS_GXXF_POST_ROWS];
    bool pos_whole[NIMBUS_GXXF_POS_COUNT];
    bool has_viewport, has_projection, has_dualtex;
} NimbusGxXfRegs;

/* EFB copy registers and the last copy. A texture copy leaves its scaled size in src_w / src_h. */
typedef struct NimbusGxCopyRegs {
    NimbusHostRange dest;         /* the last destination that resolved */
    u32 src_x, src_y, src_w, src_h;
    u32 addr, stride, yscale, xfb_lines;   /* destination and its row stride (bytes), XFB scale and lines */
    u32 format, bytes, clear;              /* of the last copy */
    bool has_addr, has_stride, has_yscale, has_xfb_lines, has_dest;
    bool depth;                            /* the last texture copy read depth */
} NimbusGxCopyRegs;

typedef struct NimbusGxPalette {
    NimbusHostRange mem;
    u32 base, bytes, format;
    u16 tmem, entries;
    bool ok;
} NimbusGxPalette;

typedef struct NimbusGxTexRegs {
    NimbusGxPalette palette[NIMBUS_GXS_TMEM_PALETTES];
    u32 lut_format[NIMBUS_GXS_TEXMAPS];    /* each texmap's SETTLUT: palette format ... */
    u16 lut_tmem[NIMBUS_GXS_TEXMAPS];      /* ... and TMEM offset */
    bool lut_set[NIMBUS_GXS_TEXMAPS];
} NimbusGxTexRegs;

/* A texmap image as resolved for its IMAGE note. */
typedef struct NimbusGxImage {
    NimbusHostRange mem;
    u32 base, bytes, format;
    u16 width, height;
} NimbusGxImage;

/* One index field of a vertex: where the index sits and what it names in its array. */
typedef struct NimbusGxIndexField {
    u32 at;                                /* byte offset of the index in the vertex */
    u32 elem;                              /* bytes one array element provides */
    u32 bias;                              /* bytes past the element's start the read begins at */
    u8 array, width;                       /* CP array, index bytes (1 or 2) */
    bool ok;
} NimbusGxIndexField;

typedef struct NimbusGxLayout {
    NimbusGxIndexField field[NIMBUS_GXS_INDEX_FIELDS]; /* in vertex order */
    u32 fields;
    u32 size;                              /* vertex bytes */
    bool ok;
} NimbusGxLayout;

/* An array range resolved for the bytes `span` its indices reach. */
typedef struct NimbusGxArrayRange {
    NimbusHostRange mem;
    u32 stride;                            /* 0 when the stride register was never written */
    u32 span;
    u8 array;
} NimbusGxArrayRange;

/* Optional address registry for a packet renderer. A copy publishes a GPU
   texture after validating its descriptor. A later image bind can name it
   without requiring a CPU pointer. Live RAM-backed hosts leave this unset. */
typedef bool (*NimbusGxDeviceImageFn)(void* user, u32 address, bool publish);

typedef struct NimbusGxShadow {
    NimbusGuestMap resolver;
    NimbusGxListener listener;
    NimbusGxCpRegs cp;
    NimbusGxBpRegs bp;
    NimbusGxXfRegs xf;
    NimbusGxCopyRegs copy;
    NimbusGxTexRegs tex;
    NimbusGxLayout layout[NIMBUS_GXS_FORMATS];
    u32 stream_bytes;                      /* FIFO bytes recorded since nimbus_gxs_clear_stream */
    NimbusGxDeviceImageFn device_image;
    void* device_image_user;
} NimbusGxShadow;

/* ==== setup ==== */
/* Zeroes *gx (listener included); copies the resolver in when one is given. */
void nimbus_gxs_init(NimbusGxShadow* gx, const NimbusGuestMap* resolver);
void nimbus_gxs_listen(NimbusGxShadow* gx, const NimbusGxListener* listener);

/* ==== helpers without state ==== */
/* Guest address without the cached / uncached window bits. */
u32 nimbus_gxs_physical(u32 guest_addr);
/* Bytes of a w x h GX texture in format code fmt (plain, Z and copy-target codes; modulo 2^32). false: no size. */
bool nimbus_gxs_texture_bytes(u16 w, u16 h, u32 fmt, u32* bytes);
/* Bytes an array must hold for the indices of n vertices of vsize bytes (index at `at`, `width` bytes): the largest
   index * stride + bias + elem, each taken modulo 2^32. */
bool nimbus_gxs_index_span(const void* vertices, u32 vsize, u16 n, u32 at, u8 width, u32 stride, u32 elem, u32 bias,
                           u32* span);

/* ==== command stream ==== */
/* Counts n recorded FIFO bytes (FIFO note); false without bytes or past NIMBUS_GXS_STREAM_LIMIT. */
bool nimbus_gxs_record(NimbusGxShadow* gx, const void* bytes, u32 n);
void nimbus_gxs_clear_stream(NimbusGxShadow* gx);
/* A display list (address and size 32-byte aligned) resolved into *list (LIST note). */
bool nimbus_gxs_open_list(NimbusGxShadow* gx, u32 address, u32 size, NimbusHostRange* list);
bool nimbus_gxs_flush_vertices(NimbusGxShadow* gx);

/* ==== CP ==== */
/* A CP register write, quiet: *note gets what nimbus_gxs_load_cp would report (kind 0: nothing). */
bool nimbus_gxs_set_cp(NimbusGxShadow* gx, u8 reg, u32 value, NimbusGxStateNote* note);
bool nimbus_gxs_load_cp(NimbusGxShadow* gx, u8 reg, u32 value);
bool nimbus_gxs_array_range(const NimbusGxShadow* gx, u8 array, u32 span, NimbusGxArrayRange* out);

/* ==== BP ==== */
/* Stores a write through the mask register (which then resets) and returns the stored value. Quiet. */
u32 nimbus_gxs_set_bp(NimbusGxShadow* gx, u8 reg, u32 value);
/* A whole BP command: the store (BP note, then CULL for genMode) and its side effects - texmap images and palette
   selections, the EFB copy registers, the copy trigger, palette loads. false: a side effect that had to resolve
   guest memory could not (an image address, a copy destination); the register is stored either way. */
bool nimbus_gxs_bp_command(NimbusGxShadow* gx, u8 reg, u32 value);
/* A copy to the XFB from the copy registers (COPY note). */
bool nimbus_gxs_copy_to_xfb(NimbusGxShadow* gx, u32 clear);
/* Resolves texmap `map` from its IMAGE0 / IMAGE3 values (IMAGE note). */
bool nimbus_gxs_bind_image(NimbusGxShadow* gx, u8 map, u32 image0, u32 image3, NimbusGxImage* out);
/* Loads `entries` palette entries from TLUT_SRC value src to TMEM offset tmem (PALETTE note). */
bool nimbus_gxs_load_palette(NimbusGxShadow* gx, u16 tmem, u32 src, u32 format, u16 entries);
/* Resolves a copy destination (COPY note with the copy registers' format, clear flag and source). */
bool nimbus_gxs_copy_target(NimbusGxShadow* gx, u32 base, u32 bytes, NimbusHostRange* out);

/* ==== XF ==== */
/* An XF load of n words at address (XF note); false for n = 0. */
bool nimbus_gxs_note_xf(NimbusGxShadow* gx, u16 address, u8 n);
/* Keeps the words of an XF load (big-endian) that land in tracked XF memory or registers; quiet. true when one did
   (the projection kind alone does not count). */
bool nimbus_gxs_load_xf(NimbusGxShadow* gx, u16 address, u8 n, const u8* words);
/* The same with the words in host order (typed producers). */
bool nimbus_gxs_load_xf_words(NimbusGxShadow* gx, u16 address, u8 n, const u32* words);

/* ==== vertex layouts ==== */
/* The layout of VAT format fmt from the CP registers, quiet; needs one VCD half written. */
bool nimbus_gxs_layout(NimbusGxShadow* gx, u8 fmt);
/* The same, with a LAYOUT note. */
bool nimbus_gxs_announce_layout(NimbusGxShadow* gx, u8 fmt);

#ifdef __cplusplus
}  /* extern "C" */
#endif

#endif /* NIMBUS_GX_SHADOW_H */
