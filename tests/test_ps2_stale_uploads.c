/* SPDX-License-Identifier: GPL-3.0-only */
/* PS2 frames that name uploads the renderer does not hold, through the public C API (eop.h, ps2_producer.h,
   raster_frame.h). One producer makes five fields from GIF streams: F1 uploads texture A (16 x 16 CT32 at DBP 0x2000) and
   draws it; F2 draws it again with no upload; F3 uploads B over A (the producer frees A) and draws; F4 uploads C over B
   and draws; F5 draws C again. Each field clears the screen and draws its sprite at its own place (x = 100 F1 ... 500 F5).
   A frame is refused by eop_submit, before any GPU work, when one of its textured draws or target writes names an
   upload that is not held at that point of the stream: the uploads earlier accepted frames left, plus the frame's own
   uploads and frees in record order. A refused frame changes nothing: the picture stays, and its uploads are not kept.
     A  F1 F2 F3 in order: all drawn (A, A, B)
     B  F1 F3 F2: F2 names A, which F3 freed: refused; the picture stays F3's; then F4 is drawn (C)
     C  F2 first on a new context: refused (A was never received)
     D  F1, then one packet of F3's records followed by F2's: F2's draw names A after F3's free: refused
     E  F1, then one packet of F2's records followed by F3's: A is still held at F2's draw: drawn (B)
     F  F1, then F2 plus a target write naming an upload never made: refused
     G  F1 F3, then F4's records followed by F2's: refused; then F5 (which names C, from the refused packet): refused;
        then F4 and F5: drawn (C, C)
     H  F2 marked REPEAT on a new context: accepted (a repeat does no work)
   Every refusal must say which upload. Exit 0: pass.
     test_ps2_stale_uploads */
#include <providence/eop.h>
#include <providence/ps2_producer.h>
#include <providence/raster_frame.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- GIF helpers (the same encodings as test_ps2_producer_raw.c) ---- */
typedef struct { uint8_t* data; size_t len, cap; } Buf;
static void put(Buf* b, const void* p, size_t n) {
  if (b->len + n > b->cap) {
    size_t c = b->cap ? b->cap * 2 : 1024;
    while (c < b->len + n) c *= 2;
    uint8_t* q = realloc(b->data, c);
    if (!q) { fprintf(stderr, "out of memory\n"); exit(2); }
    b->data = q, b->cap = c;
  }
  memcpy(b->data + b->len, p, n);
  b->len += n;
}
static void u64(Buf* b, uint64_t v) { uint8_t t[8]; for (int i = 0; i < 8; ++i) t[i] = (uint8_t)(v >> (8 * i)); put(b, t, 8); }
static void qw(Buf* b, uint64_t lo, uint64_t hi) { u64(b, lo), u64(b, hi); }
static uint64_t tag(unsigned nloop, unsigned eop, unsigned flg, unsigned nreg) {
  return (uint64_t)(nloop & 0x7FFFu) | ((uint64_t)(eop & 1u) << 15) | ((uint64_t)(flg & 3u) << 58) | ((uint64_t)(nreg & 15u) << 60);
}
static void ad(Buf* b, uint8_t reg, uint64_t v) { qw(b, v, reg); }
static uint64_t rgbaq(unsigned r, unsigned g, unsigned bl, unsigned a) { return r | (g << 8) | (bl << 16) | ((uint64_t)a << 24) | (0x3F800000ull << 32); }
static uint64_t xyz(unsigned x, unsigned y) { return ((uint64_t)(x << 4) & 0xFFFFu) | (((uint64_t)(y << 4) & 0xFFFFu) << 16) | (0x00200000ull << 32); }

static EopPs2Display display(uint64_t field) {
  EopPs2Display d;
  memset(&d, 0, sizeof d);
  d.pmode = 1, d.dispfb1 = 0x1400, d.display1 = 0x0016727F00000000ull, d.field = field;   /* 640 x 360 CT32 at FBP 0 */
  return d;
}
static void setup_and_clear(Buf* b) {
  qw(b, tag(11, 1, 0, 1), 0x0E);
  ad(b, 0x1A, 1), ad(b, 0x46, 1), ad(b, 0x40, 0x01670000027F0000ull), ad(b, 0x4C, 0x000A0000ull), ad(b, 0x47, 0x30000ull);
  ad(b, 0x4E, 0x0000000101000080ull), ad(b, 0x18, 0), ad(b, 0x00, 6), ad(b, 0x01, rgbaq(16, 24, 40, 0x80));
  ad(b, 0x05, xyz(0, 0)), ad(b, 0x05, xyz(640, 360));
}
static void upload(Buf* b, uint32_t abgr) {   /* 16 x 16 CT32, host to local, DBP 0x2000 */
  qw(b, tag(4, 1, 0, 1), 0x0E);
  ad(b, 0x50, (0x2000ull << 32) | (1ull << 48)), ad(b, 0x51, 0), ad(b, 0x52, 16ull | (16ull << 32)), ad(b, 0x53, 0);
  qw(b, tag(64, 1, 2, 0), 0);
  for (unsigned i = 0; i < 64; ++i) qw(b, abgr | ((uint64_t)abgr << 32), abgr | ((uint64_t)abgr << 32));
}
static void sprite(Buf* b, unsigned x0) {   /* textured (TBP0 0x2000, DECAL), 64 x 64 at (x0, 100) */
  qw(b, tag(10, 1, 0, 1), 0x0E);
  ad(b, 0x3F, 0), ad(b, 0x08, 5), ad(b, 0x06, 0x0000000D10006000ull), ad(b, 0x14, 0), ad(b, 0x00, 0x116);
  ad(b, 0x01, rgbaq(0x80, 0x80, 0x80, 0x80)), ad(b, 0x03, 0), ad(b, 0x05, xyz(x0, 100));
  ad(b, 0x03, 0x0000000001000100ull), ad(b, 0x05, xyz(x0 + 64, 164));
}

/* ---- packets ---- */
typedef struct { uint8_t* p; size_t n; } Packet;
static Packet copy(const void* p, size_t n) { Packet k = {malloc(n), n}; if (!k.p) exit(2); memcpy(k.p, p, n); return k; }
static uint32_t rd32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }
static void wr32(uint8_t* p, uint32_t v) { memcpy(p, &v, 4); }
static const NimbusGsFrameHeader* hdr(const Packet* k) { return (const NimbusGsFrameHeader*)(const void*)k->p; }

/* One packet from the records of several (in order), their blobs end to end (16-aligned) with each record's blob
   offsets moved; the header is the first's. extra: one more record (kind, body) appended, or kind 0. */
static Packet merge(const Packet* const* parts, int count, uint16_t extra_kind, const void* extra, uint32_t extra_bytes) {
  Buf blob = {0}, recs = {0};
  uint32_t nrec = 0;
  for (int i = 0; i < count; ++i) {
    const NimbusGsFrameHeader* f = hdr(parts[i]);
    while (blob.len % 16) put(&blob, "", 1);
    const uint32_t base = (uint32_t)blob.len;
    put(&blob, parts[i]->p + f->blob_offset, f->blob_bytes);
    uint32_t off = ngs_record_offset(f);
    for (uint32_t r = 0; r < f->record_count; ++r) {
      NimbusGsRecord rec;
      memcpy(&rec, parts[i]->p + off, sizeof rec);
      const size_t at = recs.len;
      put(&recs, parts[i]->p + off, rec.bytes);
      uint8_t* body = recs.data + at + sizeof rec;
      switch (rec.kind) {   /* the blob offsets in each record this producer writes */
        case NGS_TEXTURE: wr32(body + offsetof(NimbusGsTexture, texel_blob_off), rd32(body + offsetof(NimbusGsTexture, texel_blob_off)) + base);
                          wr32(body + offsetof(NimbusGsTexture, clut_blob_off), rd32(body + offsetof(NimbusGsTexture, clut_blob_off)) + base); break;
        case NGS_DRAW: wr32(body + offsetof(NimbusGsDraw, vtx_blob_off), rd32(body + offsetof(NimbusGsDraw, vtx_blob_off)) + base); break;
        case NGS_UPLOAD: wr32(body + offsetof(NimbusGsUpload, data_blob_off), rd32(body + offsetof(NimbusGsUpload, data_blob_off)) + base); break;
        case NGS_STATE: case NGS_STATE_EXT: case NGS_TARGET: case NGS_TEXSRC: case NGS_UPLOAD_FREE: case NGS_DISPLAY: case NGS_DISPLAY2: case NGS_RT_WRITE: break;
        default: fprintf(stderr, "merge: record kind %u has blob offsets this test does not move\n", rec.kind); exit(2);
      }
      off += rec.bytes, ++nrec;
    }
  }
  if (extra_kind) {
    NimbusGsRecord rec = {extra_kind, 0, (uint32_t)sizeof(NimbusGsRecord) + extra_bytes};
    put(&recs, &rec, sizeof rec), put(&recs, extra, extra_bytes), ++nrec;
  }
  while (blob.len % 16) put(&blob, "", 1);
  NimbusGsFrameHeader h = *hdr(parts[0]);
  h.blob_offset = 64, h.blob_bytes = (uint32_t)blob.len, h.record_bytes = (uint32_t)recs.len, h.record_count = nrec;
  h.total_bytes = (uint32_t)(64 + blob.len + recs.len);
  Packet k = {malloc(h.total_bytes), h.total_bytes};
  if (!k.p) exit(2);
  memcpy(k.p, &h, 64), memcpy(k.p + 64, blob.data, blob.len), memcpy(k.p + 64 + blob.len, recs.data, recs.len);
  free(blob.data), free(recs.data);
  return k;
}
static void describe(const char* name, const Packet* k) {   /* the upload traffic of a packet */
  const NimbusGsFrameHeader* f = hdr(k);
  uint32_t off = ngs_record_offset(f);
  printf("  %s: %zu bytes, %u records:", name, k->n, f->record_count);
  for (uint32_t r = 0; r < f->record_count; ++r) {
    NimbusGsRecord rec;
    memcpy(&rec, k->p + off, sizeof rec);
    const uint8_t* body = k->p + off + sizeof rec;
    if (rec.kind == NGS_UPLOAD) printf(" UPLOAD %u", rd32(body));
    else if (rec.kind == NGS_UPLOAD_FREE) printf(" FREE %u", rd32(body));
    else if (rec.kind == NGS_TEXSRC) {
      NimbusGsTexSrc s;
      memcpy(&s, body, sizeof s);
      printf(" TEXSRC(");
      for (uint32_t i = 0; i < s.n_up && i < 8; ++i) printf("%s%u", i ? "," : "", s.up_id[i]);
      printf(")");
    } else if (rec.kind == NGS_DRAW) printf(" DRAW");
    off += rec.bytes;
  }
  printf("\n");
}

/* ---- checks ---- */
static int failures;
static void expect(int ok, const char* what) { printf("  %s %s\n", ok ? "ok  " : "FAIL", what); failures += !ok; }
static int submit(EopContext* c, const Packet* k) { return eop_submit(c, k->p, k->n) && eop_wait(c, 10000); }
static int refused(EopContext* c, const Packet* k, const char* what) {
  const int took = eop_submit(c, k->p, k->n);
  const char* why = eop_last_error();
  const int named = !took && strstr(why, "names upload") != NULL;
  printf("  %s %s: %s%s\n", !took && named ? "ok  " : "FAIL", what, took ? "accepted" : "refused: ", took ? "" : why);
  failures += !(!took && named);
  if (took) eop_wait(c, 10000);
  return !took;
}
static int colour_at(EopContext* c, unsigned x, unsigned y, const uint8_t want[3]) {
  unsigned w = 0, h = 0;
  if (!eop_read_rgba8(c, NULL, 0, &w, &h) || !w) return 0;
  uint8_t* px = malloc((size_t)w * h * 4);
  if (!px || !eop_read_rgba8(c, px, (size_t)w * h * 4, &w, &h)) { free(px); return 0; }
  const uint8_t* p = px + ((size_t)y * w + x) * 4;
  const int ok = p[0] == want[0] && p[1] == want[1] && p[2] == want[2];
  if (!ok) printf("    (%u,%u) is %u,%u,%u, want %u,%u,%u\n", x, y, p[0], p[1], p[2], want[0], want[1], want[2]);
  free(px);
  return ok;
}
static void drawn(EopContext* c, const Packet* k, unsigned x0, const uint8_t want[3], const char* what) {
  const int took = submit(c, k);
  if (!took) printf("    refused: %s\n", eop_last_error());
  expect(took && colour_at(c, x0 + 32, 132, want), what);
}

int main(void) {
  static const uint8_t A[3] = {200, 60, 40}, B[3] = {40, 160, 220}, C[3] = {230, 200, 30};
  const uint32_t abgr[3] = {0xFF000000u | 200u | (60u << 8) | (40u << 16), 0xFF000000u | 40u | (160u << 8) | (220u << 16),
                            0xFF000000u | 230u | (200u << 8) | (30u << 16)};
  EopPs2Producer* prod = eop_ps2_producer_open();
  if (!prod) { printf("producer open failed\n"); return 1; }
  Packet F[6];
  for (unsigned i = 1; i <= 5; ++i) {
    Buf g = {0};
    setup_and_clear(&g);
    if (i == 1 || i == 3 || i == 4) upload(&g, abgr[i == 1 ? 0 : i == 3 ? 1 : 2]);
    sprite(&g, 100 * i);
    const EopPs2Display d = display(i);
    size_t n = 0;
    const void* pkt = eop_ps2_producer_begin(prod, &d) && eop_ps2_producer_feed(prod, 2, g.data, g.len) ? eop_ps2_producer_finish(prod, &n) : NULL;
    if (!pkt) { printf("producer: field %u: %s\n", i, eop_ps2_producer_last_error(prod)); return 1; }
    F[i] = copy(pkt, n);
    free(g.data);
  }
  eop_ps2_producer_close(prod);
  printf("fields from the producer:\n");
  for (unsigned i = 1; i <= 5; ++i) { char name[8]; snprintf(name, sizeof name, "F%u", i); describe(name, &F[i]); }
  const Packet* f31[] = {&F[3], &F[2]};
  const Packet* f23[] = {&F[2], &F[3]};
  const Packet* f42[] = {&F[4], &F[2]};
  const Packet* f2[] = {&F[2]};
  const Packet D = merge(f31, 2, 0, NULL, 0), E = merge(f23, 2, 0, NULL, 0), G = merge(f42, 2, 0, NULL, 0);
  NimbusGsRtWrite rt;
  memset(&rt, 0, sizeof rt);
  rt.up_id = 0x7777u, rt.tgt_fbw = 10;
  const Packet Fw = merge(f2, 1, NGS_RT_WRITE, &rt, sizeof rt);
  Packet H = copy(F[2].p, F[2].n);
  H.p[offsetof(NimbusGsFrameHeader, flags)] |= NGS_FRAME_REPEAT;
  describe("D (F3 + F2)", &D), describe("E (F2 + F3)", &E), describe("G (F4 + F2)", &G);

  EopContext* c;
  printf("A  in order\n");
  c = eop_open("ps2", 1);
  if (!c) { printf("eop_open: %s\n", eop_last_error()); return 1; }
  drawn(c, &F[1], 100, A, "F1 drawn: A");
  drawn(c, &F[2], 200, A, "F2 drawn: A, the upload F1 left");
  drawn(c, &F[3], 300, B, "F3 drawn: B");
  eop_close(c);

  printf("B  F1 F3 F2\n");
  c = eop_open("ps2", 1);
  drawn(c, &F[1], 100, A, "F1 drawn");
  drawn(c, &F[3], 300, B, "F3 drawn");
  refused(c, &F[2], "F2 (A, freed by F3)");
  expect(colour_at(c, 332, 132, B), "the picture is still F3's");
  drawn(c, &F[4], 400, C, "F4 drawn after the refusal: C");
  eop_close(c);

  printf("C  F2 on a new context\n");
  c = eop_open("ps2", 1);
  refused(c, &F[2], "F2 (A never received)");
  eop_close(c);

  printf("D  F1, then F3's records and F2's in one packet\n");
  c = eop_open("ps2", 1);
  drawn(c, &F[1], 100, A, "F1 drawn");
  refused(c, &D, "F3 + F2 (F2's draw after F3's free of A)");
  eop_close(c);

  printf("E  F1, then F2's records and F3's in one packet\n");
  c = eop_open("ps2", 1);
  drawn(c, &F[1], 100, A, "F1 drawn");
  drawn(c, &E, 300, B, "F2 + F3 drawn (A still held at F2's draw): B");
  eop_close(c);

  printf("F  a target write naming an upload never made\n");
  c = eop_open("ps2", 1);
  drawn(c, &F[1], 100, A, "F1 drawn");
  refused(c, &Fw, "F2 + RT_WRITE of upload 0x7777");
  eop_close(c);

  printf("G  a refused packet keeps none of its uploads\n");
  c = eop_open("ps2", 1);
  drawn(c, &F[1], 100, A, "F1 drawn");
  drawn(c, &F[3], 300, B, "F3 drawn");
  refused(c, &G, "F4 + F2 (F2 names A)");
  refused(c, &F[5], "F5 (names C, which only the refused packet carried)");
  drawn(c, &F[4], 400, C, "F4 drawn: C");
  drawn(c, &F[5], 500, C, "F5 drawn: C");
  eop_close(c);

  printf("H  F2 marked REPEAT on a new context\n");
  c = eop_open("ps2", 1);
  expect(submit(c, &H), "accepted (a repeat does no work)");
  eop_close(c);

  printf("%s (%d failure%s)\n", failures ? "FAIL" : "PASS", failures, failures == 1 ? "" : "s");
  for (unsigned i = 1; i <= 5; ++i) free(F[i].p);
  free(D.p), free(E.p), free(G.p), free(Fw.p), free(H.p);
  return failures != 0;
}
