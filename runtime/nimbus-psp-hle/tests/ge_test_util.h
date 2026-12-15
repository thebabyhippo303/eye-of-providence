// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nimbus_ge_decoder.h"
#include "nimbus_ge_texdec.h"

#define RAM_BASE 0x08000000u
#define RAM_BYTES (4u << 20)       /* tests use 4 MB of RAM at 0x08000000 and 2 MB VRAM */
#define VRAM_BASE_ 0x04000000u
#define VRAM_BYTES_ 0x200000u
typedef struct TMem { uint8_t* ram; uint8_t* vram; unsigned reads, writes; uint64_t ver; } TMem;
static int tm_ptr(TMem* m, uint32_t a, uint32_t n, uint8_t** p) {
  a &= 0x0FFFFFFFu;
  if (a >= RAM_BASE && (uint64_t)a - RAM_BASE + n <= RAM_BYTES) { *p = m->ram + (a - RAM_BASE); return 0; }
  if (a >= VRAM_BASE_ && (uint64_t)a - VRAM_BASE_ + n <= VRAM_BYTES_) { *p = m->vram + (a - VRAM_BASE_); return 0; }
  return -1;
}
static int tm_read(void* u, uint32_t a, void* d, uint32_t n) { TMem* m = (TMem*)u; uint8_t* p; m->reads++; if (tm_ptr(m, a, n, &p)) return -1; memcpy(d, p, n); return 0; }
static int tm_write(void* u, uint32_t a, const void* s, uint32_t n) { TMem* m = (TMem*)u; uint8_t* p; m->writes++; if (tm_ptr(m, a, n, &p)) return -1; memcpy(p, s, n); return 0; }
static void tm_init(TMem* m) { memset(m, 0, sizeof *m); m->ram = (uint8_t*)calloc(1, RAM_BYTES); m->vram = (uint8_t*)calloc(1, VRAM_BYTES_); }
static void tm_free(TMem* m) { free(m->ram); free(m->vram); }
static NgeMem tm_mem(TMem* m) { NgeMem r = {tm_read, tm_write, NULL, m, NULL, NULL}; return r; }
static void tm_put(TMem* m, uint32_t a, const void* s, uint32_t n) { uint8_t* p; if (!tm_ptr(m, a, n, &p)) memcpy(p, s, n); }
static void tm_w32(TMem* m, uint32_t a, uint32_t v) { tm_put(m, a, &v, 4); }

#define C(op, arg) ((((uint32_t)(op)) << 24) | ((uint32_t)(arg) & 0xFFFFFFu))
#define OP_NOP 0x00
#define OP_VADDR 0x01
#define OP_IADDR 0x02
#define OP_PRIM 0x04
#define OP_BEZIER 0x05
#define OP_SPLINE 0x06
#define OP_BBOX 0x07
#define OP_JUMP 0x08
#define OP_BJUMP 0x09
#define OP_CALL 0x0A
#define OP_RET 0x0B
#define OP_END 0x0C
#define OP_SIGNAL 0x0E
#define OP_FINISH 0x0F
#define OP_BASE 0x10
#define OP_VTYPE 0x12
#define OP_OFFSETADDR 0x13
#define OP_ORIGIN 0x14
#define OP_TME 0x1E
#define OP_BOFS 0x2A
#define OP_BONE 0x2B
#define OP_MW0 0x2C
#define OP_WMS 0x3A
#define OP_WORLD 0x3B
#define OP_VMS 0x3C
#define OP_VIEW 0x3D
#define OP_PMS 0x3E
#define OP_PROJ 0x3F
#define OP_TMS 0x40
#define OP_TMATRIX 0x41
#define OP_FBP 0x9C
#define OP_FBW 0x9D
#define OP_ZBP 0x9E
#define OP_ZBW 0x9F
#define OP_TBP0 0xA0
#define OP_TBW0 0xA8
#define OP_CBP 0xB0
#define OP_CBPH 0xB1
#define OP_TRXSBP 0xB2
#define OP_TRXSBW 0xB3
#define OP_TRXDBP 0xB4
#define OP_TRXDBW 0xB5
#define OP_TSIZE0 0xB8
#define OP_TMAP 0xC0
#define OP_TMODE 0xC2
#define OP_TPSM 0xC3
#define OP_CLOAD 0xC4
#define OP_CMODE 0xC5
#define OP_CLEAR 0xD3
#define OP_SCISSOR1 0xD4
#define OP_SCISSOR2 0xD5
#define OP_PSM 0xD2
#define OP_TRXKICK 0xEA
#define OP_TRXSPOS 0xEB
#define OP_TRXDPOS 0xEC
#define OP_TRXSIZE 0xEE
#define OP_PSUB 0x36
#define OP_PPRIM 0x37
#define PRIM(t, n) C(OP_PRIM, ((t) << 16) | (n))
#define P_POINTS 0
#define P_LINES 1
#define P_LSTRIP 2
#define P_TRIS 3
#define P_TSTRIP 4
#define P_TFAN 5
#define P_SPRITES 6
/* VTYPE field helpers (pspgu.h shifts) */
#define VT_TEX(n) (n)
#define VT_COL(n) ((n) << 2)
#define VT_NRM(n) ((n) << 5)
#define VT_POS(n) ((n) << 7)
#define VT_WGT(n) ((n) << 9)
#define VT_IDX(n) ((n) << 11)
#define VT_NWGT(n) (((n) - 1) << 14)
#define VT_MORPH(n) (((n) - 1) << 18)
#define VT_THROUGH (1u << 23)

typedef struct Asm { uint32_t* w; uint32_t n, cap, base; } Asm;
static void asm_init(Asm* a, uint32_t base) { a->cap = 4096; a->w = (uint32_t*)calloc(a->cap, 4); a->n = 0; a->base = base; }
static void asm_free(Asm* a) { free(a->w); }
static void emit(Asm* a, uint32_t c) { if (a->n == a->cap) { a->cap *= 2; a->w = (uint32_t*)realloc(a->w, a->cap * 4); } a->w[a->n++] = c; }
static uint32_t asm_pc(const Asm* a) { return a->base + a->n * 4; }
static void asm_load(const Asm* a, TMem* m) { tm_put(m, a->base, a->w, a->n * 4); }

static const NimbusGeRecord* find_rec(const void* frame, unsigned kind, unsigned nth) {
  const NimbusGeFrameHeader* h = (const NimbusGeFrameHeader*)frame;
  for (const NimbusGeRecord* r = nimbus_ge_first(h); r; r = nimbus_ge_next(h, r)) if (r->kind == kind && nth-- == 0) return r;
  return NULL;
}
static unsigned count_rec(const void* frame, unsigned kind) {
  const NimbusGeFrameHeader* h = (const NimbusGeFrameHeader*)frame; unsigned n = 0;
  for (const NimbusGeRecord* r = nimbus_ge_first(h); r; r = nimbus_ge_next(h, r)) if (r->kind == kind) n++;
  return n;
}
