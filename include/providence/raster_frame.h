// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Little-endian NGSF v3. See docs/packets.md and examples/scene.cpp.
// The older transfer declarations are also part of the v3 wire format.
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#ifdef __cplusplus
extern "C" {
#endif

#define NIMBUS_GS_STREAM_VERSION 3u
#define NIMBUS_GS_FRAME_MAGIC 0x4653474Eu       /* bytes 'N','G','S','F' */
#define NIMBUS_GS_NONE 0xFFFFFFFFu

typedef struct NimbusGsFrameHeader {            /* 64 bytes */
  uint32_t magic;
  uint16_t version, header_bytes;
  uint32_t total_bytes;
  uint32_t record_bytes;
  uint32_t blob_offset, blob_bytes;             /* 16-aligned */
  uint32_t record_count;
  uint8_t  console;                             /* 0..1 */
  uint8_t  view;                                /* split-screen view index (0 = full screen) */
  uint8_t  flags;                               /* NGS_FRAME_* */
  uint8_t  reserved0;
  uint64_t field;                               /* vblank count */
  uint64_t frame_seq;
  uint32_t display_target;                      /* target id presented by DISPFB1/2 */
  uint32_t unsupported;
  uint64_t reserved1;
} NimbusGsFrameHeader;

enum { NGS_FRAME_BLANK = 1, NGS_FRAME_REPEAT = 2, NGS_FRAME_HIDDEN = 4 /* the part of a field drawn before a guest readback: rendered, read back (NGS_RB_MARK), never presented */ };

typedef struct NimbusGsRecord { uint16_t kind, flags; uint32_t bytes; } NimbusGsRecord;

enum NimbusGsRecordKind {
  NGS_STATE = 1,        /* NimbusGsState: GS general + privileged registers */
  NGS_TARGET = 2,       /* NimbusGsTarget: FRAME_1/2 + ZBUF_1/2 becomes current */
  NGS_TEXTURE = 3,      /* NimbusGsTexture: TEX0/TEX1/CLUT snapshot */
  NGS_DRAW = 4,         /* NimbusGsDraw: vertex batch from PATH1 (XGKICK), PATH2 (DIRECT) or PATH3 (GIF) */
  NGS_CLEAR = 5,        /* NimbusGsClear: full-screen or scissor clear */
  NGS_TRANSFER = 6,     /* NimbusGsTransfer: BITBLTBUF + TRXPOS + TRXREG + TRXDIR (Host->Local, Local->Local) */
  NGS_CLUT_PASS = 7,    /* NimbusGsClutPass: ObjDraw_AddClutPass (render into a model's 256-entry CLUT block) */
  NGS_DISPLAY = 8,      /* NimbusGsDisplay: PCRTC DISPFB1/2 + DISPLAY1/2 + PMODE */
  NGS_UNSUPPORTED = 9
};

/* GS general registers (context 1 & 2) + privileged PCRTC registers. */
typedef struct NimbusGsState {                  /* 256 bytes */
  uint32_t id;
  uint32_t prmodecont, prmode, texa_lo, texa_hi, fba_1, fba_2, pabe, colclamp, dthe, dimx_lo, dimx_hi;
  uint64_t frame_1, frame_2;
  uint64_t zbuf_1, zbuf_2;
  uint64_t xyoffset_1, xyoffset_2;
  uint64_t scissor_1, scissor_2;
  uint64_t test_1, test_2;
  uint64_t alpha_1, alpha_2;
  uint64_t tex0_1, tex0_2;
  uint64_t tex1_1, tex1_2;
  uint64_t clamp_1, clamp_2;
  uint64_t miptbp1_1, miptbp2_1;
  uint64_t fogcol, texflush;
  uint64_t pmode, smode2, dispfb1, dispfb2;
} NimbusGsState;

typedef struct NimbusGsTarget {                 /* 32 bytes */
  uint32_t id;
  uint32_t fbp_block, fbw, fb_psm, fbmsk;       /* fbp_block = FBP * 32 (in 256B blocks), fbw in pixels */
  uint32_t zbp_block, z_psm, zmsk;              /* zbp_block = ZBP * 32 (e.g. 0x1C00 for page 0xE0) */
} NimbusGsTarget;

/* GS PSM codes: 0x00 PSMCT32, 0x01 PSMCT24, 0x02 PSMCT16, 0x0A PSMCT16S,
 * 0x13 PSMT8, 0x14 PSMT4, 0x1B PSMT8H (bits 31..24 of PSMCT32/PSMZ24!), 0x24 PSMT4HL, 0x2C PSMT4HH,
 * 0x30 PSMZ32, 0x31 PSMZ24, 0x32 PSMZ16, 0x3A PSMZ16S. */
typedef struct NimbusGsTexture {                /* 80 bytes */
  uint32_t id;
  uint32_t tbp0_block, tbw, psm;
  uint16_t w, h;                                /* 2^TW, 2^TH */
  uint8_t  tcc, tfx, cpsm, csm;                 /* TEX0 fields */
  uint32_t cbp_block;
  uint16_t csa, cld;
  uint64_t version;
  uint64_t texel_hash;                          /* xxh64 of unswizzled level-0 texels */
  uint64_t clut_hash;                           /* xxh64 of CSM1-unswizzled CLUT entries (16 or 256) */
  uint32_t texel_blob_off, texel_blob_bytes;
  uint32_t clut_blob_off, clut_blob_bytes;
  uint32_t rt_id;                               /* != NIMBUS_GS_NONE when sampling a frame/depth target (incl. PSMT8H!) */
  uint32_t flags;
} NimbusGsTexture;

/* One 88-byte vertex layout is shared by the packet producer and GPU.
 * Primitives arrive assembled: NGS_DRAW prim_type 3 = triangle list (3 vertices each, kind 0), 6 = sprite quads (6 vertices each,
 * kind 1: two triangles over the sprite's box, the sprite's data in sp0/sp1/sp2 of every corner), 0 = pixel quads (6 vertices each,
 * kind 2: one pixel of a point or line, attributes in fcol/sp1/sp2). ADC (XYZ3) vertices never reach the stream: they only feed the
 * primitive window. Depth: pos[2] = z scaled to 0..1 by the ZBUF format at kick time; sp2[3] = the raw z as float (the exact paths). */
typedef struct NimbusGsVertex {                 /* 88 bytes */
  float    pos[4];                              /* x, y in target pixels (XYOFFSET removed), depth 0..1, kind (0 tri, 1 sprite, 2 pixel; the renderer may retag 3/4) */
  float    stqf[4];                             /* s, t, q, fog */
  uint32_t col, fcol;                           /* RGBA (0x80 = 1.0) and the flat RGBA of the kicking vertex */
  float    sp0[4], sp1[4], sp2[4];              /* sprite: x0 y0 x1 y1 (1/16 px); s0 t0 s1 t1; q0 q1 fog zraw. pixel: sp1 = s t, sp2 = q - fog zraw. tri: sp2[3] = zraw */
} NimbusGsVertex;

typedef struct NimbusGsDraw {                   /* 32 bytes */
  uint32_t state_id, target_id, texture_id;
  uint8_t  prim_type;                           /* 0 point, 1 line, 2 linestrip, 3 tri, 4 tristrip, 5 trifan, 6 sprite */
  uint8_t  context;                             /* 0 = context 1, 1 = context 2 */
  uint8_t  path;                                /* 1 = PATH1 (VU1 XGKICK), 2 = PATH2 (VIF1 DIRECT), 3 = PATH3 (GIF) */
  uint8_t  flags;                               /* IIP (Gouraud), TME, FGE, ABE, AA1, FST (UV vs STQ), CTXT, FIX */
  uint32_t prim_reg;                            /* full 11-bit PRIM / PRMODE word */
  uint32_t vertex_count;
  uint32_t vtx_blob_off, vtx_bytes;             /* array of NimbusGsVertex */
} NimbusGsDraw;

typedef struct NimbusGsDisplay {                /* 32 bytes */
  uint32_t fbp1_block, fbw1, psm1;
  uint32_t fbp2_block, fbw2, psm2;
  uint32_t pmode, smode2;
} NimbusGsDisplay;

#define NIMBUS_GS_ASSERT(c, m) _Static_assert(c, m)
#ifdef __cplusplus
#undef NIMBUS_GS_ASSERT
#define NIMBUS_GS_ASSERT(c, m) static_assert(c, m)
#endif
NIMBUS_GS_ASSERT(sizeof(NimbusGsFrameHeader) == 64, "NimbusGsFrameHeader size");
NIMBUS_GS_ASSERT(sizeof(NimbusGsRecord) == 8, "NimbusGsRecord size");
NIMBUS_GS_ASSERT(sizeof(NimbusGsState) == 256, "NimbusGsState size");
NIMBUS_GS_ASSERT(sizeof(NimbusGsTarget) == 32, "NimbusGsTarget size");
NIMBUS_GS_ASSERT(sizeof(NimbusGsTexture) == 80, "NimbusGsTexture size");
NIMBUS_GS_ASSERT(sizeof(NimbusGsVertex) == 88, "NimbusGsVertex size");
NIMBUS_GS_ASSERT(sizeof(NimbusGsDraw) == 32, "NimbusGsDraw size");
NIMBUS_GS_ASSERT(sizeof(NimbusGsDisplay) == 32, "NimbusGsDisplay size");

/* Texture replacement key (KEYS-V2 compatible with GameCube and PSP!):
 *   tex1_{W}x{H}_{xxh64(texels)}[_{xxh64(clut)}]_{psm}
 * Writes at most 80 bytes including NUL; returns length. */
static inline size_t nimbus_gs_texture_key(char out[80], unsigned w, unsigned h, uint64_t texels,
                                           int has_clut, uint64_t clut, unsigned psm) {
  static const char hx[] = "0123456789abcdef";
  char* p = out; const char* s = "tex1_"; while (*s) *p++ = *s++;
  unsigned v[2] = {w, h};
  for (int k = 0; k < 2; k++) {
    char t[12]; int n = 0; unsigned x = v[k];
    do { t[n++] = (char)('0' + x % 10u); x /= 10u; } while (x && n < 11);
    while (n) *p++ = t[--n];
    *p++ = k ? '_' : 'x';
  }
  for (int i = 15; i >= 0; i--) *p++ = hx[(texels >> (i * 4)) & 15u];
  if (has_clut) {
    *p++ = '_';
    for (int i = 15; i >= 0; i--) *p++ = hx[(clut >> (i * 4)) & 15u];
  }
  *p++ = '_';
  {
    char t[12]; int n = 0; unsigned x = psm;
    do { t[n++] = (char)('0' + x % 10u); x /= 10u; } while (x && n < 11);
    while (n) *p++ = t[--n];
  }
  *p = 0;
  return (size_t)(p - out);
}


/* Transfer and display records were introduced in revision 2. The declarations
 * remain part of revision 3. For eop_submit use NIMBUS_GS_STREAM_VERSION_3 and
 * assembled vertices. Revision 1 and 2 frame headers are rejected. */
#define NIMBUS_GS_STREAM_VERSION_2 2u
#define NIMBUS_GS_STREAM_VERSION_3 3u   /* assembled GPU vertices (NimbusGsVertex 88 B); v1/v2 frames are refused */

enum NimbusGsRecordKindV2 {
  NGS_VRAM_IMAGE = 10,  /* NimbusGsVramImage: raw (already swizzled) local-memory bytes; keyframes for captures / state loads / host start */
  NGS_DISPLAY2 = 11,    /* NimbusGsDisplay2: the full PCRTC set (adds DISPLAY1/2 = position + size, BGCOLOR); supersedes NGS_DISPLAY */
  NGS_STATE_EXT = 12    /* NimbusGsStateExt: GS registers v1's NimbusGsState lacks; applies to the state record with that id */
};

/* NGS_TRANSFER payload (48 bytes). Emitted in stream order at every GIF IMAGE chunk (TRXDIR 0, bytes in the blob, exactly as the
 * IMAGE quadwords delivered them) and at every TRXDIR 2 write (local->local, no bytes). TRXDIR 1 (local->host) is emitted with no
 * bytes so the renderer can count it. Preserve transfer order when producing a packet. */
typedef struct NimbusGsTransfer {
  uint64_t bitbltbuf, trxpos, trxreg;           /* the register values in force (raw 64-bit GS words) */
  uint32_t trxdir;                              /* 0 host->local, 1 local->host, 2 local->local */
  uint32_t data_blob_off, data_bytes;           /* host->local only; data_bytes is a multiple of 16 */
  uint32_t flags;                               /* NGS_TRANSFER_CONTINUE: same transfer as the previous record (cursor continues) */
  uint32_t reserved[2];
} NimbusGsTransfer;
enum { NGS_TRANSFER_CONTINUE = 1 };

/* NGS_VRAM_IMAGE payload (16 bytes): bytes [vram_offset, vram_offset + bytes) of the 4 MB local memory replaced by the blob. */
typedef struct NimbusGsVramImage {
  uint32_t vram_offset, bytes, blob_off, flags;
} NimbusGsVramImage;

/* Legacy queued-frame interface. The offscreen eop_submit API instead takes
 * the packet bytes and a size. It never takes ownership of the caller's buffer. */
typedef struct NimbusGsFrameRef {
  const NimbusGsFrameHeader* frame;
  void (*release)(void* user, const NimbusGsFrameHeader* frame);
  void* user;
} NimbusGsFrameRef;

typedef struct NimbusGsDisplay2 {               /* 64 bytes: raw 64-bit privileged registers */
  uint64_t pmode, smode2, dispfb1, display1, dispfb2, display2, bgcolor;
  uint32_t target_id;                           /* gscore target presented (NIMBUS_GS_NONE = resolve from DISPFB) */
  uint32_t reserved;
} NimbusGsDisplay2;

typedef struct NimbusGsStateExt {               /* 64 bytes */
  uint32_t state_id, reserved0;
  uint64_t texclut;                             /* CSM2 CLUT position (CBW, COU, COV) */
  uint64_t scanmsk;
  uint64_t miptbp1_2, miptbp2_2;                /* context 2 mip bases (v1 has context 1 only) */
  uint64_t fog_unused, reserved1, reserved2;
} NimbusGsStateExt;


/* Upload records extend the vocabulary of the v3 frame. Each GIF IMAGE
 * transfer becomes an immutable upload containing its original raster-order
 * pixels. Follow a texture record with a TEXSRC that identifies the relevant
 * uploads and page-aligned origin, a render target, or no source. The producer
 * remains responsible for tracking console memory.
 * The V4 suffix on the enum names the extension, not a new frame version. */
enum NimbusGsRecordKindV4 {
  NGS_UPLOAD = 13,       /* NimbusGsUpload (+ data in the blob): announced once, kept by the renderer until NGS_UPLOAD_FREE */
  NGS_UPLOAD_FREE = 14,  /* NimbusGsUploadFree: no live page maps to this upload any more */
  NGS_TEXSRC = 15,       /* NimbusGsTexSrc: follows the NGS_TEXTURE of the same id */
  NGS_RT_WRITE = 16,     /* NimbusGsRtWrite: an upload that landed on a live render target (applied to the target's pixels) */
  NGS_RB_MARK = 17,      /* NimbusGsRbMark: a guest readback (TRXDIR 1) was served at this point of the stream */
  NGS_TEX_BASE = 18      /* Optional NimbusGsTexBase follows the NGS_TEXTURE with the same id. It holds the original
                            uploaded palette before any sprite writes. HD texture keys refer to that palette. */
};
typedef struct NimbusGsUpload {                 /* 48 bytes */
  uint32_t id;                                  /* stable across frames; 0 = invalid */
  uint32_t dbp_block, dbw, dpsm;                /* BITBLTBUF destination (block address, width in 64-pixel units, PSM) */
  uint16_t x, y, w, h;                          /* DSAX, DSAY, RRW, RRH */
  uint32_t data_blob_off, data_bytes;           /* pixels in raster order exactly as the IMAGE data carried them (4 bit: low nibble first) */
  uint64_t hash;                                /* xxh64 seed 0 of the first ceil(w*h*bits/8) bytes: the KEYS-V2 upload hash */
  uint32_t flags, reserved;
} NimbusGsUpload;
typedef struct NimbusGsUploadFree { uint32_t id, reserved; } NimbusGsUploadFree;
enum { NGS_SRC_NONE = 0, NGS_SRC_UPLOAD = 1, NGS_SRC_TARGET = 2 };
typedef struct NimbusGsTexSrc {                 /* 88 bytes */
  uint64_t texel_hash, clut_hash;               /* KEYS-V2 identity when NGS_SRC_F_KEYED (clut_hash 0 for CT32) */
  uint32_t texture_id;                          /* the NGS_TEXTURE record this resolves */
  uint32_t kind;                                /* NGS_SRC_* */
  uint32_t n_up;                                /* NGS_SRC_UPLOAD: uploads covering the texture, oldest first (newest overwrites) */
  uint32_t flags;                               /* NGS_SRC_F_* */
  uint32_t up_id[8];
  uint32_t tgt_bp_block, tgt_fbw, tgt_psm, tgt_depth;   /* NGS_SRC_TARGET: the render target holding the texels (address key; fbw in pixels) */
  uint16_t used_u0, used_v0, used_u1, used_v1;  /* the texel rectangle the draws sample (exclusive end): TEX0 may declare more than the game uses */
} NimbusGsTexSrc;
enum { NGS_SRC_F_MIXED = 1 /* pages had several kinds of writer; the newest was chosen */, NGS_SRC_F_REINTERP = 2 /* PSM class differs from the source: GPU reinterpretation */,
       NGS_SRC_F_PARTIAL = 4 /* some pages unwritten */, NGS_SRC_F_KEYED = 8 /* texel_hash / clut_hash are the KEYS-V2 identity of this texture */ };
typedef struct NimbusGsRtWrite {                /* 32 bytes: upload `up_id` is applied onto the target at (dst_x, dst_y) */
  uint32_t up_id, tgt_bp_block, tgt_fbw, tgt_psm;
  uint32_t tgt_depth, dst_x_y; uint32_t reserved[2];
} NimbusGsRtWrite;
typedef struct NimbusGsRbMark { uint32_t bitbltbuf_lo, bitbltbuf_hi, trxpos_lo, trxpos_hi, trxreg_lo, trxreg_hi, reserved[2]; } NimbusGsRbMark;
typedef struct NimbusGsTexBase { uint32_t texture_id, clut_blob_off, clut_blob_bytes, flags; } NimbusGsTexBase;   /* 16 bytes; the blob holds 512 CLUT halfwords */
NIMBUS_GS_ASSERT(sizeof(NimbusGsUpload) == 48, "NimbusGsUpload size");
NIMBUS_GS_ASSERT(sizeof(NimbusGsTexSrc) == 88, "NimbusGsTexSrc size");
NIMBUS_GS_ASSERT(sizeof(NimbusGsRtWrite) == 32, "NimbusGsRtWrite size");
NIMBUS_GS_ASSERT(sizeof(NimbusGsRbMark) == 32, "NimbusGsRbMark size");
NIMBUS_GS_ASSERT(sizeof(NimbusGsTexBase) == 16, "NimbusGsTexBase size");
/* Native BT3 mesh batches, negotiated with nimbus_ps2_gfx_native_vu_version.
 * The raw 48-byte vertices and constants go to GPU transforms/clipping, before
 * CPU VU/GIF expansion. Existing games and stream records are unchanged.
 * Protocol 3, resident meshes: NimbusGsVuDraw.mode / NimbusGsVuInput.mode bits 0..7 the mode, 8..15 the console side's mesh
 * epoch, 16..31 the mesh id (0: none). The first use of an id carries the vertex bytes, later uses have vtx_bytes 0; a new
 * epoch ends every earlier id. */
enum { NGS_VU_DRAW = 19, NGS_VU_STAGE = 4, NGS_VU_SHADOW = 6, NGS_VU_MODEL = 8, NGS_VU_TOON = 9, NGS_VU_FLAT = 10, NGS_VU_ENV = 11, NGS_VU_COLOURED = 12, NGS_VU_RIGID = 13 };
typedef struct NimbusGsVuDraw {
  NimbusGsDraw draw;
  uint32_t mode, constants_blob_off, constants_bytes, reserved;
} NimbusGsVuDraw;
typedef struct NimbusGsVuInput {
  uint32_t mode, count, prim, reserved;
  uint64_t tex0, reserved2;
  float constants[24][4];
  /* count * 48 vertex bytes follow */
} NimbusGsVuInput;
NIMBUS_GS_ASSERT(sizeof(NimbusGsVuDraw) == 48, "native VU record size");
NIMBUS_GS_ASSERT(sizeof(NimbusGsVuInput) == 416, "native VU queue header size");
/* where the records start: a frame built in place has its blob first (blob_offset = 64) and the records after it */
static inline uint32_t ngs_record_offset(const NimbusGsFrameHeader* f) { return f->blob_offset == 64u && f->blob_bytes ? 64u + ((f->blob_bytes + 15u) & ~15u) : 64u; }
/* names one grab: raw BITBLTBUF, TRXPOS, TRXREG */
static inline uint64_t ngs_rb_key(uint64_t bb, uint64_t tp, uint64_t tr) { uint64_t h = bb * 0x9E3779B97F4A7C15ull; h = (h ^ tp) * 0xFF51AFD7ED558CCDull; h = (h ^ tr) * 0xC4CEB9FE1A85EC53ull; return (h ^ (h >> 29)) | 1u; }
NIMBUS_GS_ASSERT(sizeof(NimbusGsDisplay2) == 64, "NimbusGsDisplay2 size");
NIMBUS_GS_ASSERT(sizeof(NimbusGsStateExt) == 64, "NimbusGsStateExt size");
NIMBUS_GS_ASSERT(sizeof(NimbusGsTransfer) == 48, "NimbusGsTransfer size");
NIMBUS_GS_ASSERT(sizeof(NimbusGsVramImage) == 16, "NimbusGsVramImage size");
#ifdef __cplusplus
}
#endif
