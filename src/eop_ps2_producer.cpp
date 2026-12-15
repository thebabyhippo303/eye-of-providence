// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// Standalone GIF to NGSF producer. The primitive assembly, palette handling,
// page ownership and upload layout rules come from Nimbus 2.4's GS collector.
#if defined(__GNUC__)
#pragma GCC visibility push(default)
#endif
#include <providence/ps2_producer.h>
#if defined(__GNUC__)
#pragma GCC visibility pop
#endif
#include <providence/raster_frame.h>
#include "eop_error.h"
#include "eop_gs_transfer.hpp"
#include <gscore/gs_upload_map.h>
#define GSL_TABLES nimbus_gif_address_tables
#include <gscore/gs_layout.h>
#undef GSL_TABLES
#define XXH_INLINE_ALL
#include <xxhash.h>
#if defined(__SSE2__)
#include <emmintrin.h>
#elif defined(__aarch64__)
#include <arm_neon.h>
#endif
#include <algorithm>
#include <array>
#include <bitset>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <utility>
#include <vector>

// Only address conversion tables are shared. Their values depend solely on
// the storage format, and are initialized once before any producer reads them.
GslTables nimbus_gif_address_tables;

namespace {
using std::isfinite;
struct Stream {
  // State here belongs to this stream, including all materialization caches.
  uint64_t gs_priv[16]{};
  uint8_t partial[4][16]{};
  unsigned held[4]{};
  EopPs2Display display{};
  uint32_t events{};
  bool active{};
  bool broken{};
  std::vector<uint8_t> sealed;
  std::vector<uint8_t> download;
  std::weak_ptr<eop::GsConnection> renderer;
  // Use one set of format and ownership rules for all input streams.
  enum : uint32_t {
    Feature_UPLOADS = 1,
    Feature_RELAYOUT = 2,
    Feature_CLUT_DRAW = 4,
    Feature_MERGE = 8,
    Feature_FASTCLUT = 16,
    Feature_FASTSCAN = 64,
    Feature_CMEMO = 128,
    Feature_IDXTGT = 256,
    Feature_DISPH = 512,
    Feature_UPSTART = 1024,
    Feature_CLUT_ON_TARGET = 4096
  };
  static constexpr uint32_t features = Feature_UPLOADS | Feature_RELAYOUT | Feature_CLUT_DRAW |
                                       Feature_FASTCLUT | Feature_FASTSCAN | Feature_IDXTGT | Feature_DISPH |
                                       Feature_UPSTART | Feature_CLUT_ON_TARGET;

  static void* allocate(size_t n) {
    if (void* storage = std::malloc(n ? n : 1))
      return storage;
    throw std::bad_alloc();
  }
  static void* resize_buffer(void* ptr, size_t n) {
    if (void* storage = std::realloc(ptr, n ? n : 1))
      return storage;
    throw std::bad_alloc();
  }
  static void* grow(void* ptr, uint32_t* capacity, uint64_t need) {
    if (need <= *capacity)
      return ptr;
    if (need > UINT32_MAX)
      throw std::length_error("GS buffer exceeds the packet size limit.");
    const uint64_t next =
        std::min<uint64_t>(UINT32_MAX, std::max<uint64_t>(need, std::max<uint64_t>(65536, 2ull * *capacity)));
    void* data = resize_buffer(ptr, next);
    *capacity = static_cast<uint32_t>(next);
    return data;
  }

  typedef struct RawV {
    int32_t xr, yr;
    float x, y, z;
    float s, t, q;
    uint32_t rgba;
    uint16_t fog;
  } RawV;
  typedef struct GifPath {
    uint64_t tag[2];
    uint32_t nloop, nreg, flg, reg_idx, active, eop, img_first;
    uint64_t regs;
  } GifPath;

  struct Ps2Gs {

    NimbusGsState st;
    NimbusGsStateExt ext;
    int st_dirty;
    uint32_t prim, rgba;
    uint32_t q_bits;
    float s, t, q;
    uint16_t fog;
    uint64_t bitbltbuf, trxpos, trxreg, trxdir;
    int trx_active;

    NimbusGsVertex* vtx;
    uint32_t nvtx, cap_vtx;

    RawV vq[3];
    uint32_t vq_n;
    uint32_t batch_prim, batch_path;
    uint32_t last_state_id, last_target_key_id, last_tex_id;
    uint64_t last_target_key[2];

    uint8_t* rec;
    uint32_t rec_bytes, rec_cap, rec_count;
    uint8_t* blob;
    uint32_t blob_bytes, blob_cap;
    uint32_t ids;
    uint64_t frame_seq;
    uint32_t unsupported;
    GifPath path[4];
    uint64_t draws, transfers, frames, verts_out;
    uint32_t ctx_tex_id[2];
  };
  Ps2Gs core{};
  static void blob_room(Ps2Gs* g, uint64_t bytes) {
    g->blob = static_cast<uint8_t*>(grow(g->blob, &g->blob_cap, bytes));
  }
  // A draw's last target and the palette-page cache are per-stream.
  struct {
    uint32_t bp, fbw, psm, zbp, zpsm, zw, col, ep, fr;
    int x0, y0, x1, y1;
  } lm;
  uint64_t kfr = ~0ull, ksc = ~0ull;
  uint32_t kgen = ~0u;
  int khas = 0;
  struct {
    uint64_t fr, sc;
    uint32_t gen, ok;
    int has;
  } kc[16];

  // Packet payloads use offsets from the beginning of the aligned blob.
  uint32_t blob_add(Ps2Gs* g, const void* src, uint32_t bytes) {
    if (bytes > UINT32_MAX - 15u)
      throw std::length_error("GS blob alignment exceeds NGSF size.");
    uint32_t a = (bytes + 15u) & ~15u;
    blob_room(g, uint64_t(g->blob_bytes) + a);
    uint32_t off = g->blob_bytes;
    memcpy(g->blob + off, src, bytes);
    if (a > bytes)
      memset(g->blob + off + bytes, 0, a - bytes);
    g->blob_bytes += a;
    return off;
  }
  void rec_add(Ps2Gs* g, uint16_t kind, uint16_t flags, const void* payload, uint32_t bytes) {
    uint32_t total = 8u + bytes;
    g->rec = (uint8_t*)grow(g->rec, &g->rec_cap, uint64_t(g->rec_bytes) + total);
    NimbusGsRecord h = {kind, flags, total};
    memcpy(g->rec + g->rec_bytes, &h, 8);
    memcpy(g->rec + g->rec_bytes + 8, payload, bytes);
    g->rec_bytes += total;
    g->rec_count++;
  }
  uint32_t cur_ctx(Ps2Gs* g) {
    uint32_t p = (g->st.prmodecont & 1u) ? g->prim : g->st.prmode;
    return (p >> 9) & 1u;
  }

// Track the newest target owner per 8 KiB page and the upload history of each 256-byte block.
#define DG_MAXUP 4096
  typedef struct DgUp {
    uint32_t id, dbp, dbw, dpsm, x, y, w, h, bytes, blk_total, blk_live, seq;
    uint64_t hash;
    uint8_t* data;
    uint8_t live, sent, complete, abs;
    uint64_t ckey;
  } DgUp;
  typedef struct DgOwner {
    uint8_t tkind, tdepth, pad[2];
    uint32_t tseq, tframe, tbp, tfbw, tpsm, useq, gen;
  } DgOwner;
#define DG_BL 6
  typedef struct DgBlock {
    uint16_t s[DG_BL];
  } DgBlock;
#define DG_MAXTILE 4096
#define DG_MEMO 4096
  typedef struct DgMemo {
    uint64_t key;
    NimbusGsTexSrc r;
  } DgMemo;
  typedef struct DgTile {
    uint32_t x, y, w, h;
    uint8_t complete;
  } DgTile;
  typedef struct DgState {
    DgUp up[DG_MAXUP];
    DgOwner own[512];
    DgBlock blk[16384];
    uint32_t next_id, seq, gen, free_hint;
    struct {
      int active;
      uint32_t dbp, dbw, dpsm, x, y, w, h, need, got, cap;
      uint8_t* buf;
    } pend;
    struct {
      uint32_t n, dbp, dbw, dpsm, W, H, bpp;
      size_t cap;
      uint8_t* buf;
      uint32_t tmp_cap;
      uint8_t* tmp;
      DgTile t[DG_MAXTILE];
    } comp;
    uint16_t clut_hw[512];
    uint32_t cbp0, cbp1;
    uint64_t clut_gid[32];
    uint32_t up_epoch;
    uint32_t clut_blob_off;
    uint8_t clut_blob_ok;
    uint16_t clut_base_hw[512];
    uint32_t clut_base_blob_off;
    uint8_t clut_base_blob_ok;
    DgMemo memo[DG_MEMO];
    uint32_t last_tex[2];
    uint64_t last_sig[2];
    uint8_t sig_ok[2];
    int lb[2][4];
    int resend_all;
    uint64_t n_up, n_dedup, n_free, n_src[4], n_mixed, n_rt_write, n_unres, n_clut, n_clut_miss, n_clut_skip,
        n_blk_evict, n_overflow;
  } DgState;
  DgState g_dg;

// Cache repacked textures when the write and sample layouts differ.
#define DG_MAXDER 1024
#define DG_DER_BYTES (48u << 20)
  typedef struct DgDer {
    uint64_t key, hash;
    uint32_t id, bytes, lru;
    uint8_t live, sent, complete;
    uint8_t* data;
  } DgDer;
  DgDer g_der[DG_MAXDER];
  uint16_t g_der_head[2048], g_der_link[DG_MAXDER];
  uint32_t der_bucket(uint64_t key) { return (uint32_t)(key >> 17) & 2047u; }
  DgDer* der_find(uint64_t key) {
    for (uint32_t i = g_der_head[der_bucket(key)]; i; i = g_der_link[i - 1u]) {
      DgDer* x = &g_der[i - 1u];
      if (x->live && x->key == key)
        return x;
    }
    return nullptr;
  }
  void der_link(uint32_t i) {
    const uint32_t hb = der_bucket(g_der[i].key);
    g_der_link[i] = g_der_head[hb];
    g_der_head[hb] = (uint16_t)(i + 1u);
  }
  void der_unlink(uint32_t i) {
    for (uint16_t* q = &g_der_head[der_bucket(g_der[i].key)]; *q; q = &g_der_link[*q - 1u])
      if (*q == i + 1u) {
        *q = g_der_link[i];
        return;
      }
  }
  uint32_t g_der_next, g_der_tick, g_der_pend[DG_MAXDER], g_der_npend;
  uint64_t g_der_built, g_der_hits, g_der_mixed, g_der_partial, g_der_evict, g_der_big, g_der_bytes,
      g_der_live_bytes, g_der_part;
  void der_free(Ps2Gs* g, DgDer* e) {
    if (!e->live)
      return;
    if (features & Feature_FASTSCAN)
      der_unlink((uint32_t)(e - g_der));
    if (e->sent) {
      if (g) {
        uint32_t fr[2] = {e->id, 0};
        rec_add(g, NGS_UPLOAD_FREE, 0, fr, sizeof fr);
      } else if (g_der_npend < DG_MAXDER)
        g_der_pend[g_der_npend++] = e->id;
    }
    g_der_live_bytes -= e->bytes;
    free(e->data);
    memset(e, 0, sizeof *e);
  }
  void der_reset(void) {
    for (uint32_t i = 0; i < DG_MAXDER; i++)
      der_free(nullptr, &g_der[i]);
  }
  typedef struct DgRelMemo {
    uint64_t key, der_key;
    uint32_t der_idx, der_id;
  } DgRelMemo;
  DgRelMemo g_relmemo[DG_MEMO];
  DgRelMemo g_relmemo_w[DG_MEMO];
  uint64_t g_relmemo_hits, g_relmemo_w_hits;
  uint32_t g_rel_mark[DG_MAXUP], g_rel_epoch;
  uint64_t g_rel_scan2, g_rel_scan2_used;

  // Block signatures and cache generation tags.
  uint64_t g_bh[16384];
  uint32_t g_fresh[512];
  uint64_t cm_mix(uint64_t h, uint64_t v) {
    h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    h *= 0xFF51AFD7ED558CCDull;
    return h ^ (h >> 33);
  }
  void cm_ckey(DgUp* u) {
    u->ckey = cm_mix(cm_mix(cm_mix(u->hash, ((uint64_t)u->dbp << 32) | ((uint64_t)u->dbw << 16) | u->dpsm),
                            ((uint64_t)u->x << 48) | ((uint64_t)u->y << 32) | ((uint64_t)u->w << 16) | u->h),
                     (uint64_t)u->abs) |
              1u;
  }
  void cm_block(uint32_t a) {
    const DgBlock* b = &g_dg.blk[a];
    uint64_t h = 0;
    if (b->s[0]) {
      h = cm_mix(0x6A09E667F3BCC909ull, a);
      for (uint32_t i = 0; i < DG_BL && b->s[i]; i++)
        h = cm_mix(h, g_dg.up[b->s[i] - 1u].ckey);
      h |= 1u;
    }
    g_bh[a] = h;
  }
#define CM_N 2048u
#define CM_WAYS 4u
#define CM_PG 32u
  typedef struct DgCWay {
    uint64_t chash, der_key;
    uint32_t der_idx, der_id, lru;
  } DgCWay;
  typedef struct DgCMemo {
    uint64_t pk;
    uint32_t np, tick;
    uint16_t page[CM_PG];
    uint32_t mask[CM_PG];
    DgCWay w[CM_WAYS];
  } DgCMemo;
  DgCMemo* g_cmemo;
  uint64_t g_cm_hits, g_cm_refused, g_cm_stale, g_cm_kept, g_cm_nomatch;
  uint64_t cm_pkey(uint32_t tbp, uint32_t tbw, uint32_t psm, uint32_t w, uint32_t h) {
    return cm_mix(((uint64_t)tbp << 32) | ((uint64_t)tbw << 16) | psm, ((uint64_t)w << 32) | h) | 1u;
  }
  uint64_t cm_subset(const DgCMemo* e) {
    uint64_t h = 0x243F6A8885A308D3ull;
    for (uint32_t k = 0; k < e->np; k++) {
      const uint32_t base = (uint32_t)(e->page[k] & 511u) * 32u;
      uint32_t m = e->mask[k];
      while (m) {
        const uint32_t b = (uint32_t)__builtin_ctz(m);
        m &= m - 1u;
        h = cm_mix(h, g_bh[base + b]);
      }
    }
    return h | 1u;
  }
  int cm_fresh(const DgCMemo* e) {
    for (uint32_t k = 0; k < e->np; k++) {
      const uint32_t p = e->page[k] & 511u;
      if (g_dg.own[p].tkind == 2 && (g_fresh[p] & e->mask[k]) != e->mask[k])
        return 0;
    }
    return 1;
  }
  void cm_reset(void) {
    memset(g_bh, 0, sizeof g_bh);
    memset(g_fresh, 0, sizeof g_fresh);
    if (g_cmemo)
      memset(g_cmemo, 0, CM_N * sizeof *g_cmemo);
  }
  uint64_t g_ts_calls, g_ts_same, g_ts_memo, g_ts_scan;

  // Retire an immutable upload only after its final live block is replaced.
  void dg_free_up(Ps2Gs* g, uint32_t slot) {
    DgUp* u = &g_dg.up[slot];
    if (!u->live)
      return;
    if (u->sent) {
      const uint32_t retired[2] = {u->id, 0};
      rec_add(g, NGS_UPLOAD_FREE, 0, retired, sizeof retired);
    }
    free(u->data);
    u->data = nullptr;
    u->sent = 0;
    u->live = 0;
    --g_dg.n_up;
    ++g_dg.n_free;
  }
  void dg_unref(Ps2Gs* g, uint32_t slot) {
    DgUp* u = &g_dg.up[slot];
    if (u->blk_live && --u->blk_live == 0)
      dg_free_up(g, slot);
  }
  uint64_t g_own_ver = 1, g_sig_ver[2], g_ts_fast;
  void dg_own_tgt(Ps2Gs* g, uint32_t phys, uint32_t seq, uint8_t depth, uint32_t bp, uint32_t fbw,
                  uint32_t psm) {
    DgOwner* o = &g_dg.own[phys & 511u];
    if (o->tkind != 2 || o->tdepth != depth || o->tbp != bp || o->tfbw != fbw || o->tpsm != psm ||
        !(o->tseq >= o->useq))
      g_own_ver++;
    o->tkind = 2;
    o->tseq = seq;
    o->tframe = (uint32_t)g->frames;
    o->tdepth = depth;
    o->tbp = bp;
    o->tfbw = fbw;
    o->tpsm = psm;
    if (features & Feature_CMEMO)
      g_fresh[phys & 511u] = 0;
  }

  // Walk the pages and blocks of a rectangle, including unaligned bases.
  using DgPageFn = void (Stream::*)(void*, uint32_t);
  void dg_each_page(uint32_t psm, uint32_t bp, uint32_t bw, int x0, int y0, int x1, int y1, DgPageFn fn,
                    void* c) {
    const uint32_t cls = gsu_class(psm);
    if (!cls)
      return;
    if (x0 < 0)
      x0 = 0;
    if (y0 < 0)
      y0 = 0;
    if (x1 > 2048)
      x1 = 2048;
    if (y1 > 2048)
      y1 = 2048;
    if (x1 <= x0 || y1 <= y0)
      return;
    if (bp % 32u) {
      const uint32_t bwp = gsu_bwpx(cls), bhp = gsu_bhpx(cls);
      uint64_t seen[8];
      memset(seen, 0, sizeof seen);
      for (uint32_t by = (uint32_t)y0 & ~(bhp - 1u); (int)by < y1; by += bhp)
        for (uint32_t bx = (uint32_t)x0 & ~(bwp - 1u); (int)bx < x1; bx += bwp) {
          const uint32_t phys = (gsu_block(bp, bw, cls, bx, by) / 32u) & 511u;
          if (!((seen[phys >> 6] >> (phys & 63u)) & 1u)) {
            seen[phys >> 6] |= 1ull << (phys & 63u);
            (this->*fn)(c, phys);
          }
        }
      return;
    }
    const uint32_t pw = gsu_pw(cls), ph = gsu_ph(cls), ppr = gsu_ppr(bw, cls), base = bp / 32u;
    for (uint32_t ty = (uint32_t)y0 / ph; ty <= (uint32_t)(y1 - 1) / ph; ty++)
      for (uint32_t tx = (uint32_t)x0 / pw; tx <= (uint32_t)(x1 - 1) / pw; tx++)
        (this->*fn)(c, (base + ty * ppr + tx) & 511u);
  }
  using DgBlockFn = void (Stream::*)(void*, uint32_t, int);
  typedef struct GsuShift {
    uint32_t bp, ppr, lpw, lph, mpw, mph, lbw, lbh, lcols;
    const uint8_t* arr;
  } GsuShift;
  void gsu_shift_init(GsuShift* f, uint32_t bp, uint32_t bw, uint32_t cls) {
    const uint32_t pw = gsu_pw(cls), ph = gsu_ph(cls), bwp = gsu_bwpx(cls), bhp = gsu_bhpx(cls);
    f->bp = bp;
    f->ppr = gsu_ppr(bw, cls);
    f->lpw = (uint32_t)__builtin_ctz(pw);
    f->lph = (uint32_t)__builtin_ctz(ph);
    f->mpw = pw - 1u;
    f->mph = ph - 1u;
    f->lbw = (uint32_t)__builtin_ctz(bwp);
    f->lbh = (uint32_t)__builtin_ctz(bhp);
    f->lcols = (uint32_t)__builtin_ctz(pw / bwp);
    f->arr = gsu_blk[cls - 1];
  }
  inline uint32_t gsu_shift_row(const GsuShift* f, uint32_t v, uint32_t* brow) {
    *brow = ((v & f->mph) >> f->lbh) << f->lcols;
    return (v >> f->lph) * f->ppr;
  }
  inline uint32_t gsu_shift_at(const GsuShift* f, uint32_t prow, uint32_t brow, uint32_t u) {
    return f->bp + ((u >> f->lpw) + prow) * 32u + f->arr[brow + ((u & f->mpw) >> f->lbw)];
  }
  void dg_each_block(uint32_t psm, uint32_t bp, uint32_t bw, int x0, int y0, int x1, int y1, DgBlockFn fn,
                     void* c) {
    const uint32_t cls = gsu_class(psm);
    if (!cls)
      return;
    if (x0 < 0)
      x0 = 0;
    if (y0 < 0)
      y0 = 0;
    if (x1 > 2048)
      x1 = 2048;
    if (y1 > 2048)
      y1 = 2048;
    if (x1 <= x0 || y1 <= y0)
      return;
    const uint32_t bwp = gsu_bwpx(cls), bhp = gsu_bhpx(cls);
    if (features & Feature_FASTSCAN) {
      GsuShift f;
      gsu_shift_init(&f, bp, bw, cls);
      for (uint32_t by = (uint32_t)y0 & ~(bhp - 1u); (int)by < y1; by += bhp) {
        uint32_t brow;
        const uint32_t prow = gsu_shift_row(&f, by, &brow);
        for (uint32_t bx = (uint32_t)x0 & ~(bwp - 1u); (int)bx < x1; bx += bwp)
          (this->*fn)(c, gsu_shift_at(&f, prow, brow, bx) & 16383u,
                      (int)bx >= x0 && (int)by >= y0 && (int)(bx + bwp) <= x1 && (int)(by + bhp) <= y1);
      }
      return;
    }
    for (uint32_t by = (uint32_t)y0 & ~(bhp - 1u); (int)by < y1; by += bhp)
      for (uint32_t bx = (uint32_t)x0 & ~(bwp - 1u); (int)bx < x1; bx += bwp)
        (this->*fn)(c, gsu_block(bp, bw, cls, bx, by) & 16383u,
                    (int)bx >= x0 && (int)by >= y0 && (int)(bx + bwp) <= x1 && (int)(by + bhp) <= y1);
  }
  typedef struct DgOwnCtx {
    Ps2Gs* g;
    uint8_t kind, depth;
    uint32_t slot, seq, bp, fbw, psm;
  } DgOwnCtx;
  void dg_own_cb(void* c, uint32_t phys) {
    DgOwnCtx* o = (DgOwnCtx*)c;
    dg_own_tgt(o->g, phys, o->seq, o->depth, o->bp, o->fbw, o->psm);
  }
  uint64_t g_up_tgt_edit, g_up_tgt_reuse;

// Palette storage and the current source of each texture binding.
#define CLUTC_N 128u
  typedef struct ClutC {
    uint64_t key;
    uint16_t hw[512], base[512];
  } ClutC;
  ClutC* g_clutc;
  uint64_t g_clutc_hits, g_clutc_fills;
  uint32_t g_clutbuf_ver;
  typedef struct TkRec {
    int ok, has_base;
    uint64_t tex0;
    uint32_t rt, ver, id;
    NimbusGsTexture rec;
    NimbusGsTexBase base;
  } TkRec;
  TkRec g_tk;
  int g_tk_deferred;
  typedef struct TkVirt {
    int pending, has_base;
    uint32_t vid, alias;
    NimbusGsTexture rec;
    NimbusGsTexBase base;
    NimbusGsTexSrc src;
    int has_src;
  } TkVirt;
  TkVirt g_tk_def;
  TkVirt g_vt[2];
#define TS_LAST 256u
  struct {
    uint32_t id;
    NimbusGsTexSrc s;
  } g_ts_last[TS_LAST];
  struct {
    int ok;
    uint32_t rec_off, rec_end, blob_end, voff, vbytes, vamin, vamax;
    NimbusGsDraw d;
  } g_mg;
  uint64_t g_mg_joined, g_tk_kept, g_tk_named, g_tk_late;
  uint32_t g_ts_kind[2];
  typedef struct DgOvlPage {
    uint32_t val[2048], seq[2048], mark[2048];
  } DgOvlPage;
  DgOvlPage* g_ovl[512];
  uint64_t g_ovl_px, g_ovl_draws, g_ovl_skipped, g_ovl_clut_entries;
  uint32_t g_ovl_gen[512];
  uint64_t g_ovl_clut_skip;
  uint8_t g_clut_pg[512];
  uint32_t g_clut_gen;
  uint64_t g_tex_base_recs;

  // Identify target overlaps and transfer ownership in draw order.
  typedef struct DgLiveTgt {
    const DgOwner* hit;
    uint32_t frames_now, cls;
  } DgLiveTgt;
  void dg_tgt_cb(void* c, uint32_t phys) {
    DgLiveTgt* t = (DgLiveTgt*)c;
    const DgOwner* o = &g_dg.own[phys & 511u];
    if (o->tkind == 2 && !o->tdepth && gsu_class(o->tpsm) == t->cls && t->frames_now - o->tframe <= 2u &&
        (!t->hit || o->tseq > t->hit->tseq))
      t->hit = o;
  }
  typedef struct DgClaim {
    Ps2Gs* g;
    uint32_t slot, seq, oseq;
  } DgClaim;
  void dg_claim_cb(void* c, uint32_t a, int full) {
    DgClaim* k = (DgClaim*)c;
    DgState* d = &g_dg;
    DgBlock* b = &d->blk[a];
    DgOwner* o = &d->own[a >> 5];
    const uint16_t me = (uint16_t)(k->slot + 1u);
    int changed = 0;
    {
      const DgUp* m = &d->up[k->slot];
      for (uint32_t i = 0; i < DG_BL && b->s[i];) {
        const DgUp* u = &d->up[b->s[i] - 1u];
        if (b->s[i] == me || u->dbp != m->dbp || u->dbw != m->dbw || u->dpsm != m->dpsm || u->x < m->x ||
            u->y < m->y || u->x + u->w > m->x + m->w || u->y + u->h > m->y + m->h) {
          i++;
          continue;
        }
        const uint32_t old = b->s[i] - 1u;
        memmove(&b->s[i], &b->s[i + 1], (DG_BL - 1u - i) * sizeof b->s[0]);
        b->s[DG_BL - 1] = 0;
        dg_unref(k->g, old);
        changed = 1;
      }
    }
    if (full)
      for (uint32_t i = 0; i < DG_BL && b->s[i];) {
        if (b->s[i] == me) {
          i++;
          continue;
        }
        const uint32_t old = b->s[i] - 1u;
        memmove(&b->s[i], &b->s[i + 1], (DG_BL - 1u - i) * sizeof b->s[0]);
        b->s[DG_BL - 1] = 0;
        dg_unref(k->g, old);
        changed = 1;
      }
    if (b->s[0] != me) {
      uint32_t i = 0;
      while (i < DG_BL && b->s[i] && b->s[i] != me)
        i++;
      if (i == DG_BL) {
        i = DG_BL - 1u;
        dg_unref(k->g, b->s[i] - 1u);
        b->s[i] = 0;
        d->n_blk_evict++;
      }
      if (b->s[i] != me) {
        b->s[i] = me;
        d->up[k->slot].blk_live++;
      }
      memmove(&b->s[1], &b->s[0], i * sizeof b->s[0]);
      b->s[0] = me;
      changed = 1;
    }
    if (changed || (o->tkind == 2 && o->tseq > k->oseq))
      o->gen = ++d->gen;
    o->useq = k->seq;
    g_own_ver++;
    if (features & Feature_CMEMO) {
      cm_block(a);
      g_fresh[(a >> 5) & 511u] |= 1u << (a & 31u);
    }
  }
  typedef struct DgDrop {
    Ps2Gs* g;
    uint32_t slot;
  } DgDrop;
  void dg_drop_cb(void* c, uint32_t a, int full) {
    (void)full;
    DgDrop* k = (DgDrop*)c;
    DgState* d = &g_dg;
    DgBlock* b = &d->blk[a];
    const uint16_t me = (uint16_t)(k->slot + 1u);
    for (uint32_t i = 0; i < DG_BL && b->s[i]; i++)
      if (b->s[i] == me) {
        memmove(&b->s[i], &b->s[i + 1], (DG_BL - 1u - i) * sizeof b->s[0]);
        b->s[DG_BL - 1] = 0;
        d->own[a >> 5].gen = ++d->gen;
        g_own_ver++;
        if (features & Feature_CMEMO) {
          cm_block(a);
          g_fresh[(a >> 5) & 511u] &= ~(1u << (a & 31u));
        }
        dg_unref(k->g, k->slot);
        return;
      }
  }
  uint32_t dg_alloc_slot(Ps2Gs* g) {
    DgState* d = &g_dg;
    for (uint32_t i = 0; i < DG_MAXUP; i++) {
      const uint32_t s = (d->free_hint + i) % DG_MAXUP;
      if (!d->up[s].live) {
        d->free_hint = (s + 1u) % DG_MAXUP;
        return s;
      }
    }
    uint32_t old = 0;
    for (uint32_t i = 1; i < DG_MAXUP; i++)
      if (d->up[i].seq < d->up[old].seq)
        old = i;
    const uint32_t dp = d->up[old].dpsm, db = d->up[old].dbp, dw = d->up[old].dbw;
    const int x0 = (int)d->up[old].x, y0 = (int)d->up[old].y, x1 = x0 + (int)d->up[old].w,
              y1 = y0 + (int)d->up[old].h;
    DgDrop dc = {g, old};
    dg_each_block(dp, db, dw, x0, y0, x1, y1, &Stream::dg_drop_cb, &dc);
    d->n_overflow++;
    if (d->up[old].live)
      dg_free_up(g, old);
    return old;
  }
  void dg_clut_mark(const DgUp* u) {
    if (!(features & Feature_CLUT_DRAW) || gsu_class(u->dpsm) != 1u || !u->w || !u->h || u->w * u->h > 256u)
      return;
    const uint32_t pa = (gsu_block(u->dbp, u->dbw, 1u, u->x, u->y) >> 5) & 511u,
                   pb = (gsu_block(u->dbp, u->dbw, 1u, u->x + u->w - 1u, u->y + u->h - 1u) >> 5) & 511u;
    if (!g_clut_pg[pa]) {
      g_clut_pg[pa] = 1;
      g_clut_gen++;
    }
    if (!g_clut_pg[pb]) {
      g_clut_pg[pb] = 1;
      g_clut_gen++;
    }
  }

  // Commit a complete upload, deduplicating identical bytes still present in GS memory.
  void dg_commit(Ps2Gs* g, uint32_t dbp, uint32_t dbw, uint32_t dpsm, uint32_t x, uint32_t y, uint32_t w,
                 uint32_t rows, const uint8_t* src, uint8_t complete) {
    DgState* d = &g_dg;
    const uint32_t cls = gsu_class(dpsm), bits = gsu_bits(dpsm);
    if (!cls || !bits || !w || !rows)
      return;
    d->up_epoch++;
    const uint32_t bytes = (uint32_t)(((uint64_t)w * rows * bits + 7u) / 8u);
    const uint64_t hash = XXH64(src, bytes, 0);
    d->seq++;
    uint32_t slot = DG_MAXUP;
    {
      const DgBlock* b0 =
          &d->blk[gsu_block(dbp, dbw, cls, x & ~(gsu_bwpx(cls) - 1u), y & ~(gsu_bhpx(cls) - 1u)) & 16383u];
      for (uint32_t i = 0; i < DG_BL && b0->s[i]; i++) {
        const DgUp* u = &d->up[b0->s[i] - 1u];
        if (u->dbp == dbp && u->dbw == dbw && u->dpsm == dpsm && u->x == x && u->y == y && u->w == w &&
            u->h == rows && u->hash == hash && u->bytes == bytes && !std::memcmp(u->data, src, bytes)) {
          slot = b0->s[i] - 1u;
          break;
        }
      }
    }
    const int dedup = slot != DG_MAXUP;
    if (!dedup) {
      slot = dg_alloc_slot(g);
      DgUp* u = &d->up[slot];
      memset(u, 0, sizeof *u);
      u->id = ++d->next_id;
      u->dbp = dbp;
      u->dbw = dbw;
      u->dpsm = dpsm;
      u->x = x;
      u->y = y;
      u->w = w;
      u->h = rows;
      u->bytes = bytes;
      u->hash = hash;
      u->complete = complete;
      u->seq = d->seq;
      u->live = 1;
      d->n_up++;
      u->data = (uint8_t*)allocate(bytes ? bytes : 1);
      memcpy(u->data, src, bytes);
    } else
      d->n_dedup++;
    DgUp* u = &d->up[slot];
    const uint32_t oseq = dedup ? u->seq : 0u;
    if (!u->sent || d->resend_all) {
      NimbusGsUpload r;
      memset(&r, 0, sizeof r);
      r.id = u->id;
      r.dbp_block = u->dbp;
      r.dbw = u->dbw;
      r.dpsm = u->dpsm;
      r.x = (uint16_t)u->x;
      r.y = (uint16_t)u->y;
      r.w = (uint16_t)u->w;
      r.h = (uint16_t)u->h;
      r.data_bytes = u->bytes;
      r.data_blob_off = blob_add(g, u->data, u->bytes);
      r.hash = u->hash;
      r.flags = u->complete;
      rec_add(g, NGS_UPLOAD, 0, &r, sizeof r);
      u->sent = 1;
    }
    DgLiveTgt lt = {nullptr, (uint32_t)g->frames, cls};
    dg_each_page(u->dpsm, u->dbp, u->dbw, (int)u->x, (int)u->y, (int)(u->x + u->w), (int)(u->y + u->h),
                 &Stream::dg_tgt_cb, &lt);
    int reuse = 0;
    uint32_t ustart = u->dbp;
    if ((features & Feature_UPSTART) && cls) {
      const uint32_t ppr = gsu_ppr(u->dbw, cls);
      if (ppr)
        ustart = u->dbp + 32u * ((u->y / gsu_ph(cls)) * ppr + u->x / gsu_pw(cls));
    }
    if ((features & Feature_UPLOADS) && lt.hit &&
        !(u->dbw == lt.hit->tfbw && ustart >= lt.hit->tbp && (ustart - lt.hit->tbp) % 32u == 0)) {
      reuse = 1;
      g_up_tgt_reuse++;
    }
    struct {
      uint32_t bp, fbw, psm;
      int ok;
    } dsp = {0, 0, 0, 0};
    if (!lt.hit)
      for (int cc = 0; cc < 2 && !dsp.ok; cc++) {
        const uint64_t df = gs_priv[cc ? 9 : 7];
        const uint32_t fbp = (uint32_t)(df & 0x1FF) * 32u, fbw = (uint32_t)((df >> 9) & 0x3F),
                       fpsm = (uint32_t)((df >> 15) & 0x1F);
        if (!fbw || gsu_class(fpsm) != cls || gsu_class(fpsm) == 0 || u->dbw != fbw || u->dbp < fbp ||
            (((int64_t)u->dbp - (int64_t)fbp) % 32) != 0)
          continue;
        const uint32_t ppr = gsu_ppr(fbw, cls);
        uint32_t rows = 15u * 32u / gsu_ph(cls) + 1u;
        if (features & Feature_DISPH) {
          const uint64_t dd = gs_priv[cc ? 10 : 8];
          const uint32_t lines = ((uint32_t)((dd >> 44) & 0x7FFu) + 1u) / ((uint32_t)((dd >> 27) & 3u) + 1u);
          if (lines)
            rows = (lines + gsu_ph(cls) - 1u) / gsu_ph(cls);
        }
        if ((u->dbp - fbp) / 32u >= ppr * rows)
          continue;
        dsp.bp = fbp;
        dsp.fbw = fbw * 64u;
        dsp.psm = fpsm;
        dsp.ok = 1;
      }
    if (dsp.ok) {
      NimbusGsRtWrite rw;
      memset(&rw, 0, sizeof rw);
      rw.up_id = u->id;
      rw.tgt_bp_block = dsp.bp;
      rw.tgt_fbw = dsp.fbw;
      rw.tgt_psm = dsp.psm;
      rw.tgt_depth = 0;
      rec_add(g, NGS_RT_WRITE, 0, &rw, sizeof rw);
      d->n_rt_write++;
      g_dg.seq++;
      DgOwnCtx oc2 = {g, 2, 0, 0, g_dg.seq, dsp.bp, dsp.fbw / 64u, dsp.psm};
      dg_each_page(u->dpsm, u->dbp, u->dbw, (int)u->x, (int)u->y, (int)(u->x + u->w), (int)(u->y + u->h),
                   &Stream::dg_own_cb, &oc2);
      if (!u->blk_live)
        dg_free_up(g, slot);
      return;
    }
    if (lt.hit && !reuse) {
      NimbusGsRtWrite rw;
      memset(&rw, 0, sizeof rw);
      rw.up_id = u->id;
      rw.tgt_bp_block = lt.hit->tbp;
      rw.tgt_fbw = lt.hit->tfbw * 64u;
      rw.tgt_psm = lt.hit->tpsm;
      rw.tgt_depth = lt.hit->tdepth;
      rec_add(g, NGS_RT_WRITE, 0, &rw, sizeof rw);
      d->n_rt_write++;
      if (!(features & (Feature_UPLOADS | Feature_CLUT_ON_TARGET))) {
        if (!u->blk_live)
          dg_free_up(g, slot);
        return;
      }
      g_up_tgt_edit++;
      u->abs = (features & Feature_UPLOADS) ? 1 : 2;
      u->seq = d->seq;
      if (features & Feature_CMEMO)
        cm_ckey(u);
      DgClaim ck = {g, slot, d->seq, oseq};
      dg_each_block(u->dpsm, u->dbp, u->dbw, (int)u->x, (int)u->y, (int)(u->x + u->w), (int)(u->y + u->h),
                    &Stream::dg_claim_cb, &ck);
      if (!dedup)
        u->blk_total = u->blk_live;
      if (!u->blk_live)
        dg_free_up(g, slot);
      return;
    }
    u->abs = 0;
    u->seq = d->seq;
    if (features & Feature_CMEMO)
      cm_ckey(u);
    dg_clut_mark(u);
    DgClaim ck = {g, slot, d->seq, oseq};
    dg_each_block(u->dpsm, u->dbp, u->dbw, (int)u->x, (int)u->y, (int)(u->x + u->w), (int)(u->y + u->h),
                  &Stream::dg_claim_cb, &ck);
    if (!dedup)
      u->blk_total = u->blk_live;
  }

  // Combine adjacent upload regions before they are exposed to a draw.
  void dg_comp_flush(Ps2Gs* g) {
    DgState* d = &g_dg;
    if (!d->comp.n)
      return;
    const uint32_t n = d->comp.n, bpp = d->comp.bpp, W = d->comp.W;
    d->comp.n = 0;
    uint32_t x0 = 0xFFFFFFFFu, y0 = 0xFFFFFFFFu, x1 = 0, y1 = 0;
    uint64_t area = 0;
    for (uint32_t i = 0; i < n; i++) {
      const DgTile* t = &d->comp.t[i];
      if (t->x < x0)
        x0 = t->x;
      if (t->y < y0)
        y0 = t->y;
      if (t->x + t->w > x1)
        x1 = t->x + t->w;
      if (t->y + t->h > y1)
        y1 = t->y + t->h;
      area += (uint64_t)t->w * t->h;
    }
    if (n == 1 || area != (uint64_t)(x1 - x0) * (y1 - y0)) {
      for (uint32_t i = 0; i < n; i++) {
        const DgTile* t = &d->comp.t[i];
        const uint32_t need = t->w * t->h * bpp;
        if (need > d->comp.tmp_cap) {
          d->comp.tmp_cap = need;
          d->comp.tmp = (uint8_t*)resize_buffer(d->comp.tmp, need);
        }
        for (uint32_t r = 0; r < t->h; r++)
          memcpy(d->comp.tmp + (size_t)r * t->w * bpp, d->comp.buf + ((size_t)(t->y + r) * W + t->x) * bpp,
                 (size_t)t->w * bpp);
        dg_commit(g, d->comp.dbp, d->comp.dbw, d->comp.dpsm, t->x, t->y, t->w, t->h, d->comp.tmp, t->complete);
      }
      return;
    }
    const uint32_t w = x1 - x0, h = y1 - y0, need = w * h * bpp;
    if (need > d->comp.tmp_cap) {
      d->comp.tmp_cap = need;
      d->comp.tmp = (uint8_t*)resize_buffer(d->comp.tmp, need);
    }
    for (uint32_t r = 0; r < h; r++)
      memcpy(d->comp.tmp + (size_t)r * w * bpp, d->comp.buf + ((size_t)(y0 + r) * W + x0) * bpp,
             (size_t)w * bpp);
    dg_commit(g, d->comp.dbp, d->comp.dbw, d->comp.dpsm, x0, y0, w, h, d->comp.tmp, 0);
  }
  void dg_finish_upload(Ps2Gs* g) {
    DgState* d = &g_dg;
    if (!d->pend.active)
      return;
    d->pend.active = 0;
    const uint32_t cls = gsu_class(d->pend.dpsm), bits = gsu_bits(d->pend.dpsm), w = d->pend.w;
    if (!cls || !bits || !w || !d->pend.h)
      return;
    uint32_t rows = (uint32_t)(((uint64_t)d->pend.got * 8u / bits) / w);
    if (rows > d->pend.h)
      rows = d->pend.h;
    if (!rows)
      return;
    const uint8_t complete = rows == d->pend.h;
    if (bits < 8) {
      dg_comp_flush(g);
      dg_commit(g, d->pend.dbp, d->pend.dbw, d->pend.dpsm, d->pend.x, d->pend.y, w, rows, d->pend.buf,
                complete);
      return;
    }
    const uint32_t bpp = bits / 8u, W = d->pend.dbw * 64u > d->pend.x + w ? d->pend.dbw * 64u : d->pend.x + w;
    if (d->comp.n &&
        (d->comp.dbp != d->pend.dbp || d->comp.dbw != d->pend.dbw || d->comp.dpsm != d->pend.dpsm ||
         d->comp.n >= DG_MAXTILE || W != d->comp.W || d->pend.y + rows > d->comp.H))
      dg_comp_flush(g);
    if (!d->comp.n) {
      const uint32_t H = d->pend.y + rows > 1024u ? d->pend.y + rows : 1024u;
      const size_t need = (size_t)W * H * bpp;
      if (need > d->comp.cap) {
        d->comp.cap = need;
        d->comp.buf = (uint8_t*)resize_buffer(d->comp.buf, need);
      }
      d->comp.dbp = d->pend.dbp;
      d->comp.dbw = d->pend.dbw;
      d->comp.dpsm = d->pend.dpsm;
      d->comp.W = W;
      d->comp.H = H;
      d->comp.bpp = bpp;
    }
    for (uint32_t r = 0; r < rows; r++)
      memcpy(d->comp.buf + ((size_t)(d->pend.y + r) * W + d->pend.x) * bpp, d->pend.buf + (size_t)r * w * bpp,
             (size_t)w * bpp);
    DgTile* t = &d->comp.t[d->comp.n++];
    t->x = d->pend.x;
    t->y = d->pend.y;
    t->w = w;
    t->h = rows;
    t->complete = complete;
  }
  void dg_begin_upload(Ps2Gs* g) {
    DgState* d = &g_dg;
    dg_finish_upload(g);
    const uint64_t bb = g->bitbltbuf, tp = g->trxpos, tr = g->trxreg;
    d->pend.dbp = (uint32_t)((bb >> 32) & 0x3FFF);
    d->pend.dbw = (uint32_t)((bb >> 48) & 0x3F);
    d->pend.dpsm = (uint32_t)((bb >> 56) & 0x3F);
    d->pend.x = (uint32_t)((tp >> 32) & 0x7FF);
    d->pend.y = (uint32_t)((tp >> 48) & 0x7FF);
    d->pend.w = (uint32_t)(tr & 0xFFF);
    d->pend.h = (uint32_t)((tr >> 32) & 0xFFF);
    const uint32_t bits = gsu_bits(d->pend.dpsm);
    if (!bits || !d->pend.w || !d->pend.h || !gsu_class(d->pend.dpsm)) {
      d->pend.active = 0;
      return;
    }
    d->pend.need = (uint32_t)(((uint64_t)d->pend.w * d->pend.h * bits + 7u) / 8u);
    d->pend.got = 0;
    if (d->pend.need > d->pend.cap) {
      d->pend.cap = d->pend.need;
      d->pend.buf = (uint8_t*)resize_buffer(d->pend.buf, d->pend.cap);
    }
    d->pend.active = 1;
  }
  // A target can change between two commands in one GIF tag. Seal only the
  // work before the transfer, execute it synchronously, then resume the path.
  void read_target(std::vector<uint8_t>& bytes) {
    const auto link = renderer.lock();
    if (!link)
      throw std::runtime_error("Reading a GS render target needs an attached PS2 renderer.");
    NimbusGsRbMark mark{};
    mark.bitbltbuf_lo = uint32_t(core.bitbltbuf);
    mark.bitbltbuf_hi = uint32_t(core.bitbltbuf >> 32);
    mark.trxpos_lo = uint32_t(core.trxpos);
    mark.trxpos_hi = uint32_t(core.trxpos >> 32);
    mark.trxreg_lo = uint32_t(core.trxreg);
    mark.trxreg_hi = uint32_t(core.trxreg >> 32);
    rec_add(&core, NGS_RB_MARK, 0, &mark, sizeof mark);
    const uint64_t key = ngs_rb_key(core.bitbltbuf, core.trxpos, core.trxreg);
    std::vector<uint8_t> hidden;
    finish_packet(hidden, true);
    eop::gs_download(*link, hidden, core.frame_seq, key, bytes);
  }

  struct TransferRegion {
    unsigned base, width, format, left, top;

    std::bitset<512> pages(unsigned w, unsigned h) const {
      std::bitset<512> result;
      const unsigned layout = gsu_class(format);
      const unsigned bw = gsu_bwpx(layout), bh = gsu_bhpx(layout);
      for (unsigned y = top - top % bh; y < top + h; y += bh)
        for (unsigned x = left - left % bw; x < left + w; x += bw)
          result.set((gsu_block(base, width, layout, x, y) >> 5) & 511u);
      return result;
    }

    // A nibble is the smallest addressable transfer unit. High channel
    // formats address a byte or nibble in the alpha field of a CT32 word.
    unsigned nibble(unsigned x, unsigned y) const {
      const int layout = gsl_storage(format);
      const uint32_t addr = gsl_addr(layout, base, width, left + x, top + y);
      if (layout == GSL_T4) return addr;
      const unsigned high = format == 0x1b || format == 0x24 ? 6u : format == 0x2c ? 7u : 0u;
      return 2u * addr + high;
    }
  };

  // The destination can alias later reads from the source, even when the
  // two buffer addresses differ. Remember writes only on shared GS pages.
  static void transfer_order(std::vector<uint8_t>& pixels, const TransferRegion& src, const TransferRegion& dst,
                             unsigned w, unsigned h, unsigned direction) {
    const auto shared = src.pages(w, h) & dst.pages(w, h);
    if (shared.none()) return;
    constexpr unsigned nibbles = 8192u * 2u;
    struct Page {
      uint8_t data[8192]{};
      std::bitset<nibbles> written;
    };
    std::array<std::unique_ptr<Page>,512> pages;
    const unsigned bits = gsu_bits(src.format);
    const auto read = [bits](const uint8_t* bytes, size_t offset) {
      if (bits == 4) return (unsigned(bytes[offset >> 1]) >> ((offset & 1u) * 4u)) & 15u;
      uint32_t value = 0;
      std::memcpy(&value, bytes + (offset >> 1), bits/8);
      return value;
    };
    const auto write = [bits](uint8_t* bytes, size_t offset, uint32_t value) {
      if (bits == 4) {
        const unsigned shift = (offset & 1u) * 4u;
        uint8_t& byte = bytes[offset >> 1];
        byte = uint8_t((byte & ~(15u << shift)) | ((value & 15u) << shift));
      } else {
        std::memcpy(bytes + (offset >> 1), &value, bits/8);
      }
    };
    for (unsigned row = 0; row < h; ++row) {
      const unsigned y = direction & 1u ? h - 1 - row : row;
      for (unsigned col = 0; col < w; ++col) {
        const unsigned x = direction & 2u ? w - 1 - col : col;
        const size_t offset = (size_t(y) * w + x) * (bits / 4u);
        const unsigned from = src.nibble(x,y), to = dst.nibble(x,y);
        const auto& page = pages[from / nibbles];
        if (page && page->written.test(from % nibbles))
          write(pixels.data(), offset, read(page->data, from % nibbles));
        if (!shared.test(to / nibbles)) continue;
        auto& target = pages[to / nibbles];
        if (!target) target = std::make_unique<Page>();
        write(target->data, to % nibbles, read(pixels.data(), offset));
        target->written.set(to % nibbles);
      }
    }
  }


  // Resolve uploads in command order. Read a target only when its contents
  // are newer. Update block ownership after applying the transfer order.
  void local_transfer(Ps2Gs* g) {
    const uint64_t b = g->bitbltbuf, position = g->trxpos;
    const unsigned src = b & 0x3fffu, sw = (b >> 16) & 63u, fmt = (b >> 24) & 63u;
    const unsigned dst = (b >> 32) & 0x3fffu, dw = (b >> 48) & 63u, to = (b >> 56) & 63u;
    const unsigned sx = position & 2047u, sy = (position >> 16) & 2047u;
    const unsigned dx = (position >> 32) & 2047u, dy = (position >> 48) & 2047u;
    const unsigned w = g->trxreg & 4095u, h = (g->trxreg >> 32) & 4095u;
    const unsigned bits = gsu_bits(fmt);
    const bool local = g->trxdir == 2;
    if (!w || !h)
      throw std::runtime_error("GS transfers need a nonempty rectangle.");
    if (!bits || (local && bits != gsu_bits(to)))
      throw std::runtime_error("GS local transfer needs compatible pixel sizes.");
    if (sx + w > 2048u || sy + h > 2048u || (local && (dx + w > 2048u || dy + h > 2048u)))
      throw std::runtime_error("GS transfer crosses a coordinate boundary.");
    std::vector<uint8_t> pixels((size_t(w) * h * bits + 7) / 8);
    bool target = false;
    for (unsigned y = 0; y < h && !target; ++y) {
      for (unsigned x = 0; x < w; ++x) {
        uint32_t raw = 0, sequence = 0;
        const uint32_t physical = gsu_block(src, sw, gsu_class(fmt), sx + x, sy + y) & 16383u;
        const auto& owner = g_dg.own[physical >> 5];
        const bool known = dg_read_px_seq(src, sw, fmt, sx + x, sy + y, &raw, &sequence);
        if (owner.tkind == 2 && owner.tseq >= sequence) {
          target = true;
          break;
        }
        if (!known) throw std::runtime_error("The requested GS memory has no upload or render target.");
        size_t index = size_t(y) * w + x;
        if (bits == 4) pixels[index >> 1] |= uint8_t((raw & 15u) << ((index & 1u) * 4u));
        else std::memcpy(&pixels[index * (bits / 8u)], &raw, bits / 8u);
      }
    }
    if (target) {
      if (fmt > 2 && fmt != 0x0a)
        throw std::runtime_error("The GS target readback path supports 16-, 24- and 32-bit color surfaces.");
      read_target(pixels);
    }
    if (local) {
      transfer_order(pixels, {src,sw,fmt,sx,sy}, {dst,dw,to,dx,dy}, w, h, unsigned(position >> 59) & 3u);
      dg_commit(g, dst, dw, to, dx, dy, w, h, pixels.data(), 1);
    } else {
      download.swap(pixels);
    }
    ++g->transfers;
  }

  void image_bytes(Ps2Gs* g, const uint8_t* qw, uint32_t bytes) {
    DgState* d = &g_dg;
    if (!d->pend.active)
      return;
    uint32_t add = bytes;
    if (add > d->pend.need - d->pend.got)
      add = d->pend.need - d->pend.got;
    memcpy(d->pend.buf + d->pend.got, qw, add);
    d->pend.got += add;
    if (d->pend.got >= d->pend.need)
      dg_finish_upload(g);
  }
  uint64_t dg_mix(uint64_t h, uint64_t v) {
    h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    h *= 0xFF51AFD7ED558CCDull;
    return h ^ (h >> 33);
  }
  int dg_read_px(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y, uint32_t* out) {
    DgState* d = &g_dg;
    const uint32_t cls = gsu_class(psm);
    const DgBlock* b = &d->blk[gsu_block(bp, bw, cls, x, y) & 16383u];
    for (uint32_t i = 0; i < DG_BL && b->s[i]; i++) {
      const DgUp* u = &d->up[b->s[i] - 1u];
      if (gsu_class(u->dpsm) != cls || u->abs == 1)
        continue;
      uint32_t X, Y;
      if (gsu_map(bp, bw, cls, u->dbp, u->dbw, cls, x, y, &X, &Y) &&
          gsu_fetch(u->data, u->dpsm, u->x, u->y, u->w, u->h, X, Y, out))
        return 1;
    }
    return 0;
  }
  int dg_read_px_seq(uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y, uint32_t* out,
                     uint32_t* seq) {
    DgState* d = &g_dg;
    const uint32_t cls = gsu_class(psm);
    const DgBlock* b = &d->blk[gsu_block(bp, bw, cls, x, y) & 16383u];
    for (uint32_t i = 0; i < DG_BL && b->s[i]; i++) {
      const DgUp* u = &d->up[b->s[i] - 1u];
      if (gsu_class(u->dpsm) != cls || u->abs == 1)
        continue;
      uint32_t X, Y;
      if (gsu_map(bp, bw, cls, u->dbp, u->dbw, cls, x, y, &X, &Y) &&
          gsu_fetch(u->data, u->dpsm, u->x, u->y, u->w, u->h, X, Y, out)) {
        *seq = u->seq;
        return 1;
      }
    }
    return 0;
  }

  // Load the CLUT, taking account of the current owner of each palette entry.
  void dg_clut_load(Ps2Gs* g, uint32_t psm, uint32_t cbp, uint32_t cpsm, uint32_t csm, uint32_t csa,
                    uint32_t cld) {
    (void)g;
    DgState* d = &g_dg;
    if (!(psm == 0x13 || psm == 0x14 || psm == 0x1B || psm == 0x24 || psm == 0x2C))
      return;
    int load = 0;
    switch (cld) {
    case 0:
      break;
    case 1:
      load = 1;
      break;
    case 2:
      load = 1;
      d->cbp0 = cbp;
      break;
    case 3:
      load = 1;
      d->cbp1 = cbp;
      break;
    case 4:
      if (d->cbp0 != cbp) {
        load = 1;
        d->cbp0 = cbp;
      }
      break;
    case 5:
      if (d->cbp1 != cbp) {
        load = 1;
        d->cbp1 = cbp;
      }
      break;
    default:
      break;
    }
    if (!load || csm)
      return;
    const int t8 = psm == 0x13 || psm == 0x1B, c32 = cpsm == 0 || cpsm == 1;
    const uint32_t n = t8 ? 256u : 16u, cp = c32 ? 0u : (cpsm == 0xA ? 0xAu : 2u);
    const uint32_t ccls = gsu_class(cp), nw = t8 ? 16u : 8u, nh = t8 ? 16u : 2u;
    const DgBlock* b0 = &d->blk[gsu_block(cbp, 1, ccls, 0, 0) & 16383u];
    const DgUp* pu = b0->s[0] ? &d->up[b0->s[0] - 1u] : nullptr;
    if (pu && (pu->abs == 1 || pu->dbp != cbp || gsu_class(pu->dpsm) != ccls || pu->x || pu->y || pu->w < nw ||
               pu->h < nh || pu->blk_live != pu->blk_total))
      pu = nullptr;
    uint32_t grp[32], ng = 0;
    if (c32) {
      if (t8)
        for (uint32_t i = 0; i < 32u; i++)
          grp[ng++] = i;
      else {
        grp[ng++] = csa & 15u;
        grp[ng++] = 16u + (csa & 15u);
      }
    } else if (t8)
      for (uint32_t i = 0; i < 16u; i++)
        grp[ng++] = ((csa & 31u) + i) & 31u;
    else
      grp[ng++] = csa & 31u;
    uint64_t key =
        pu ? dg_mix(dg_mix(pu->id, ((uint64_t)cbp << 32) | ((uint64_t)cp << 8) | (uint64_t)t8), csa) | 1u : 0u;
    const int ovl = (features & Feature_CLUT_DRAW) && c32 && g_ovl[(gsu_block(cbp, 1, ccls, 0, 0) >> 5) & 511u];
    if (ovl && key) {
      const uint32_t lx = t8 ? 15u : 7u, ly = t8 ? 15u : 1u;
      const uint32_t p0 = (gsl_addr(GSL_CT32, cbp, 1, 0, 0) >> 13) & 511u,
                     p1 = (gsl_addr(GSL_CT32, cbp, 1, lx, ly) >> 13) & 511u;
      key = dg_mix(dg_mix(key, ((uint64_t)g_ovl_gen[p0] << 32) | g_ovl_gen[p1]), pu->seq) | 1u;
    }
    if (key) {
      uint32_t same = 0;
      for (uint32_t i = 0; i < ng; i++)
        same += d->clut_gid[grp[i]] == key;
      if (same == ng) {
        if (ovl) {
          if (!(features & Feature_FASTCLUT)) {
            d->clut_blob_ok = 0;
            d->clut_base_blob_ok = 0;
          }
          g_ovl_clut_skip++;
        }
        d->n_clut++;
        d->n_clut_skip++;
        return;
      }
    }
    d->clut_blob_ok = 0;
    d->clut_base_blob_ok = 0;
    g_clutbuf_ver++;
    if ((features & Feature_FASTCLUT) && key && g_clutc && g_clutc[key % CLUTC_N].key == key) {
      const ClutC* e = &g_clutc[key % CLUTC_N];
      if (ng == 32u && (features & Feature_FASTSCAN)) {
        memcpy(d->clut_hw, e->hw, sizeof d->clut_hw);
        if (features & Feature_CLUT_DRAW)
          memcpy(d->clut_base_hw, e->base, sizeof d->clut_base_hw);
        for (uint32_t i = 0; i < 32u; i++)
          d->clut_gid[i] = key;
      } else
        for (uint32_t i = 0; i < ng; i++) {
          memcpy(&d->clut_hw[grp[i] * 16u], &e->hw[grp[i] * 16u], 32u);
          if (features & Feature_CLUT_DRAW)
            memcpy(&d->clut_base_hw[grp[i] * 16u], &e->base[grp[i] * 16u], 32u);
          d->clut_gid[grp[i]] = key;
        }
      d->n_clut++;
      g_clutc_hits++;
      return;
    }
    for (uint32_t j = 0; j < n; j++) {
      const uint32_t x = t8 ? (j & 15u) : (j & 7u), y = t8 ? (j >> 4) : (j >> 3);
      uint32_t v, useq = 0;
      int got =
          pu ? (gsu_fetch(pu->data, pu->dpsm, pu->x, pu->y, pu->w, pu->h, x, y, &v) ? (useq = pu->seq, 1) : 0)
             : (ovl ? dg_read_px_seq(cbp, 1, cp, x, y, &v, &useq) : dg_read_px(cbp, 1, cp, x, y, &v));
      const uint32_t vb = got ? v : 0u;
      if (ovl) {
        const uint32_t aa = gsl_addr(GSL_CT32, cbp, 1, x, y);
        const DgOvlPage* P = g_ovl[(aa >> 13) & 511u];
        const uint32_t ww = (aa & 8191u) >> 2;
        if (P && P->seq[ww] && P->seq[ww] > useq) {
          v = P->val[ww];
          got = 1;
          g_ovl_clut_entries++;
        }
      }
      if (!got) {
        d->n_clut_miss++;
        key = 0;
        continue;
      }
      const uint32_t sub = j & 0x18u, i = t8 ? ((sub == 0x08u || sub == 0x10u) ? (j ^ 0x18u) : j) : j;
      if (c32) {
        const uint32_t slot = ((t8 ? 0u : (csa & 15u) * 16u) + i) & 255u;
        d->clut_hw[slot] = (uint16_t)v;
        d->clut_hw[256 + slot] = (uint16_t)(v >> 16);
        if (features & Feature_CLUT_DRAW) {
          d->clut_base_hw[slot] = (uint16_t)vb;
          d->clut_base_hw[256 + slot] = (uint16_t)(vb >> 16);
        }
      } else {
        d->clut_hw[((csa & 31u) * 16u + i) & 511u] = (uint16_t)v;
        if (features & Feature_CLUT_DRAW)
          d->clut_base_hw[((csa & 31u) * 16u + i) & 511u] = (uint16_t)v;
      }
    }
    for (uint32_t i = 0; i < ng; i++)
      d->clut_gid[grp[i]] = key;
    d->n_clut++;
    if ((features & Feature_FASTCLUT) && key) {
      if (!g_clutc)
        g_clutc = (ClutC*)calloc(CLUTC_N, sizeof *g_clutc);
      if (g_clutc) {
        ClutC* e = &g_clutc[key % CLUTC_N];
        e->key = key;
        for (uint32_t i = 0; i < ng; i++) {
          memcpy(&e->hw[grp[i] * 16u], &d->clut_hw[grp[i] * 16u], 32u);
          memcpy(&e->base[grp[i] * 16u], &d->clut_base_hw[grp[i] * 16u], 32u);
        }
        g_clutc_fills++;
      }
    }
  }

  // Resolve each sampled block to the latest eligible upload or render target.
  typedef struct DgScan {
    uint32_t cnt, none, up, tgt, n_ids, overflow, tbp, tbw, tcls, mism;
    int u0, v0, u1, v1;
    uint32_t ids[8];
    uint32_t mis_slot, newest_up, newest_tgt;
    DgOwner t;
    uint64_t sig;
    struct {
      DgOwner o;
      uint32_t n;
    } tc[4];
    uint32_t ntc;
    uint32_t upo, empty, fidx;
  } DgScan;
  void dg_sig_cb(void* c, uint32_t phys) {
    uint64_t* h = (uint64_t*)c;
    const DgOwner* o = &g_dg.own[phys & 511u];
    *h = dg_mix(*h, (uint64_t)o->gen << 8 | 2);
    if (o->tkind == 2)
      *h = dg_mix(*h, ((uint64_t)o->tbp << 32) | ((uint64_t)o->tfbw << 8) | (uint64_t)o->tpsm << 1 | o->tdepth |
                          (o->tseq >= o->useq ? 4u : 0u));
  }
  void dg_scan_cb(void* c, uint32_t a, int full) {
    (void)full;
    DgScan* s = (DgScan*)c;
    const DgBlock* b = &g_dg.blk[a];
    const DgOwner* o = &g_dg.own[a >> 5];
    s->cnt++;
    uint32_t block_up = 0, block_oth = 0;
    for (uint32_t i = 0; i < DG_BL && b->s[i]; i++) {
      const uint32_t slot = b->s[i] - 1u;
      const DgUp* u = &g_dg.up[slot];
      if (u->abs) {
        if (gsu_class(u->dpsm) != s->tcls && u->seq > block_oth)
          block_oth = u->seq;
        continue;
      }
      if (gsu_class(u->dpsm) != s->tcls) {
        s->mism++;
        s->mis_slot = slot + 1u;
        if (u->seq > block_oth)
          block_oth = u->seq;
        continue;
      }
      if (u->seq > block_up)
        block_up = u->seq;
      int have = 0;
      for (uint32_t k = 0; k < s->n_ids; k++)
        if (s->ids[k] == slot) {
          have = 1;
          break;
        }
      if (!have) {
        if (s->n_ids < 8)
          s->ids[s->n_ids++] = slot;
        else {
          s->overflow++;
          uint32_t m = 0;
          for (uint32_t k = 1; k < 8; k++)
            if (g_dg.up[s->ids[k]].seq < g_dg.up[s->ids[m]].seq)
              m = k;
          if (g_dg.up[s->ids[m]].seq < u->seq)
            s->ids[m] = slot;
        }
      }
    }
    if (block_oth && !block_up && !(o->tkind == 2 && o->tseq >= block_oth))
      s->upo++;
    else if (!block_oth && !block_up && o->tkind != 2)
      s->empty++;
    const int tgt =
        o->tkind == 2 && o->tseq >= block_up && (!block_up || s->fidx || gsu_class(o->tpsm) == s->tcls);
    if (tgt) {
      s->tgt++;
      uint32_t k = 0;
      for (; k < s->ntc; k++)
        if (s->tc[k].o.tbp == o->tbp && s->tc[k].o.tfbw == o->tfbw && s->tc[k].o.tpsm == o->tpsm &&
            s->tc[k].o.tdepth == o->tdepth)
          break;
      if (k == s->ntc && k < 4) {
        s->tc[k].o = *o;
        s->tc[k].n = 0;
        s->ntc++;
      }
      if (k < 4) {
        s->tc[k].n++;
        if (o->tseq >= s->tc[k].o.tseq)
          s->tc[k].o = *o;
      }
    } else if (block_up) {
      s->up++;
      if (block_up > s->newest_up)
        s->newest_up = block_up;
    } else
      s->none++;
  }
  int dg_up_cover(const DgUp* u, uint32_t tbp, uint32_t tbw, uint32_t tcls, int u0, int v0, int u1, int v1) {
    const int x0 = (int)u->x, y0 = (int)u->y, x1 = x0 + (int)u->w, y1 = y0 + (int)u->h;
    if (u->dbp == tbp && u->dbw == tbw) {
      if (x1 <= u0 || x0 >= u1 || y1 <= v0 || y0 >= v1)
        return 0;
      return (x0 <= u0 && y0 <= v0 && x1 >= u1 && y1 >= v1) ? 3 : 1;
    }
    const int bw = (int)gsu_bwpx(tcls), bh = (int)gsu_bhpx(tcls);
    int any = 0, all = 1;
    for (int v = v0 & ~(bh - 1); v < v1; v += bh)
      for (int x = u0 & ~(bw - 1); x < u1; x += bw) {
        uint32_t X, Y;
        if (!gsu_map(tbp, tbw, tcls, u->dbp, u->dbw, tcls, (uint32_t)x, (uint32_t)v, &X, &Y)) {
          all = 0;
          continue;
        }
        const int xx = (int)X, yy = (int)Y;
        if (xx + bw > x0 && xx < x1 && yy + bh > y0 && yy < y1)
          any = 1;
        if (xx < x0 || yy < y0 || xx + bw > x1 || yy + bh > y1)
          all = 0;
      }
    return any ? (all ? 3 : 1) : 0;
  }
  void sort_sources(uint32_t* ids, size_t count) {
    std::stable_sort(ids, ids + count,
                     [this](uint32_t a, uint32_t b) { return g_dg.up[a].seq < g_dg.up[b].seq; });
  }
  int dg_uv_bounds(Ps2Gs* g, uint32_t ctx, uint32_t w, uint32_t h, int fst, float* mn_u, float* mn_v,
                   float* mx_u, float* mx_v) {
    float a = 1e30f, b = 1e30f, c = -1e30f, e = -1e30f;
    int any = 0;
    (void)ctx;
    for (uint32_t i = 0; i < g->nvtx; i++) {
      const NimbusGsVertex* v = &g->vtx[i];
      const int kind = (int)v->pos[3];
      float s[2], t[2], q[2];
      int np = 1;
      if (kind == 1) {
        s[0] = v->sp1[0];
        t[0] = v->sp1[1];
        q[0] = v->sp2[0];
        s[1] = v->sp1[2];
        t[1] = v->sp1[3];
        q[1] = v->sp2[1];
        np = 2;
      } else if (kind == 2) {
        s[0] = v->sp1[0];
        t[0] = v->sp1[1];
        q[0] = v->sp2[0];
      } else {
        s[0] = v->stqf[0];
        t[0] = v->stqf[1];
        q[0] = v->stqf[2];
      }
      for (int k = 0; k < np; k++) {
        float u, vv;
        if (fst) {
          u = s[k];
          vv = t[k];
        } else {
          if (!(q[k] > 0.0f))
            continue;
          u = s[k] / q[k] * (float)w;
          vv = t[k] / q[k] * (float)h;
        }
        if (!(u == u) || !(vv == vv))
          continue;
        if (u < a)
          a = u;
        if (u > c)
          c = u;
        if (vv < b)
          b = vv;
        if (vv > e)
          e = vv;
        any = 1;
      }
    }
    *mn_u = a;
    *mn_v = b;
    *mx_u = c;
    *mx_v = e;
    return any;
  }
  typedef struct DgRel {
    uint32_t n, over, tgt_newer, none, tgt_older, same;
    uint32_t ids[16];
    uint16_t pidx[512];
    uint32_t np;
    uint32_t pages[512];
    uint32_t tcls, cnt, upo;
  } DgRel;
  void dg_rel_cb(void* c, uint32_t a, int full) {
    (void)full;
    DgRel* s = (DgRel*)c;
    const DgBlock* b = &g_dg.blk[a];
    const DgOwner* o = &g_dg.own[a >> 5];
    uint32_t newest = 0, block_up = 0, block_oth = 0;
    const uint32_t pg = (a >> 5) & 511u;
    if (!s->pidx[pg]) {
      s->pages[s->np] = pg;
      s->pidx[pg] = (uint16_t)(++s->np);
    }
    for (uint32_t i = 0; i < DG_BL && b->s[i]; i++) {
      const uint32_t slot = b->s[i] - 1u;
      const DgUp* u = &g_dg.up[slot];
      if (u->seq > newest)
        newest = u->seq;
      if (u->abs || gsu_class(u->dpsm) != s->tcls) {
        if (gsu_class(u->dpsm) != s->tcls && u->seq > block_oth)
          block_oth = u->seq;
      } else if (u->seq > block_up)
        block_up = u->seq;
      int have = 0;
      for (uint32_t k = 0; k < s->n; k++)
        if (s->ids[k] == slot) {
          have = 1;
          break;
        }
      if (!have) {
        if (s->n < 16)
          s->ids[s->n++] = slot;
        else
          s->over++;
      }
    }
    s->cnt++;
    if (block_oth && !block_up && !(o->tkind == 2 && o->tseq >= block_oth))
      s->upo++;
    if (!newest) {
      s->none++;
      return;
    }
    if (o->tkind == 2 && o->tseq >= newest)
      s->tgt_newer++;
    else if (o->tkind == 2)
      s->tgt_older++;
  }
  DgRel g_rel;
  void cm_mask_cb(void* c, uint32_t a, int full) {
    (void)full;
    DgCMemo* e = (DgCMemo*)c;
    const uint32_t i = g_rel.pidx[(a >> 5) & 511u];
    if (i && i <= CM_PG)
      e->mask[i - 1u] |= 1u << (a & 31u);
  }
  void cm_store(uint32_t di, uint32_t psm, uint32_t tbp, uint32_t tbw, uint32_t w, uint32_t h) {
    const uint64_t pk = cm_pkey(tbp, tbw, psm, w, h);
    DgCMemo* e = &g_cmemo[pk % CM_N];
    if (e->pk != pk) {
      memset(e, 0, sizeof *e);
      e->pk = pk;
      e->np = g_rel.np;
      for (uint32_t k = 0; k < g_rel.np; k++)
        e->page[k] = (uint16_t)g_rel.pages[k];
      dg_each_block(psm, tbp, tbw, 0, 0, (int)w, (int)h, &Stream::cm_mask_cb, e);
    }
    const uint64_t ch = cm_subset(e);
    DgCWay* x = nullptr;
    for (uint32_t j = 0; j < CM_WAYS && !x; j++)
      if (e->w[j].chash == ch)
        x = &e->w[j];
    for (uint32_t j = 0; j < CM_WAYS && !x; j++)
      if (!e->w[j].chash)
        x = &e->w[j];
    if (!x) {
      x = &e->w[0];
      for (uint32_t j = 1; j < CM_WAYS; j++)
        if (e->w[j].lru < x->lru)
          x = &e->w[j];
    }
    x->chash = ch;
    x->der_idx = di;
    x->der_id = g_der[di].id;
    x->der_key = g_der[di].key;
    x->lru = ++e->tick;
    g_cm_kept++;
  }
  void dg_rel_scan2(uint32_t psm, uint32_t tbp, uint32_t tbw, uint32_t w, uint32_t h, int u0, int v0, int u1,
                    int v1, uint32_t* ucnt, uint32_t* uupo, uint32_t* uempty) {
    DgRel* s = &g_rel;
    memset(s, 0, sizeof *s);
    s->tcls = gsu_class(psm);
    *ucnt = *uupo = *uempty = 0;
    const uint32_t cls = gsu_class(psm);
    if (!cls)
      return;
    int x1 = (int)w, y1 = (int)h;
    if (x1 > 2048)
      x1 = 2048;
    if (y1 > 2048)
      y1 = 2048;
    if (x1 <= 0 || y1 <= 0)
      return;
    if (++g_rel_epoch == 0) {
      memset(g_rel_mark, 0, sizeof g_rel_mark);
      g_rel_epoch = 1;
    }
    const uint32_t ep = g_rel_epoch, bwp = gsu_bwpx(cls), bhp = gsu_bhpx(cls);
    GsuShift f;
    gsu_shift_init(&f, tbp, tbw, cls);
    for (uint32_t by = 0; (int)by < y1; by += bhp) {
      const int yin = (int)(by + bhp) > v0 && (int)by < v1;
      uint32_t brow;
      const uint32_t prow = gsu_shift_row(&f, by, &brow);
      for (uint32_t bx = 0; (int)bx < x1; bx += bwp) {
        const uint32_t a = gsu_shift_at(&f, prow, brow, bx) & 16383u;
        const DgBlock* b = &g_dg.blk[a];
        const DgOwner* o = &g_dg.own[a >> 5];
        const uint32_t pg = (a >> 5) & 511u;
        if (!s->pidx[pg]) {
          s->pages[s->np] = pg;
          s->pidx[pg] = (uint16_t)(++s->np);
        }
        uint32_t newest = 0, block_up = 0, block_oth = 0;
        for (uint32_t i = 0; i < DG_BL && b->s[i]; i++) {
          const uint32_t slot = b->s[i] - 1u;
          const DgUp* u = &g_dg.up[slot];
          const uint32_t ucls = gsu_class(u->dpsm);
          if (u->seq > newest)
            newest = u->seq;
          if (u->abs || ucls != cls) {
            if (ucls != cls && u->seq > block_oth)
              block_oth = u->seq;
          } else if (u->seq > block_up)
            block_up = u->seq;
          if (ucls == cls)
            s->same++;
          if (g_rel_mark[slot] != ep) {
            if (s->n < 16) {
              s->ids[s->n++] = slot;
              g_rel_mark[slot] = ep;
            } else
              s->over++;
          }
        }
        s->cnt++;
        const int upo = block_oth && !block_up && !(o->tkind == 2 && o->tseq >= block_oth);
        if (upo)
          s->upo++;
        if (yin && (int)(bx + bwp) > u0 && (int)bx < u1) {
          (*ucnt)++;
          if (upo)
            (*uupo)++;
          else if (!block_oth && !block_up && o->tkind != 2)
            (*uempty)++;
        }
        if (!newest) {
          s->none++;
          continue;
        }
        if (o->tkind == 2 && o->tseq >= newest)
          s->tgt_newer++;
        else if (o->tkind == 2)
          s->tgt_older++;
      }
    }
  }
  void dg_der_use(Ps2Gs* g, DgDer* e, uint32_t tbp, uint32_t tbw, uint32_t psm, uint32_t w, uint32_t h,
                  NimbusGsTexSrc* r) {
    e->lru = ++g_der_tick;
    const uint64_t hash = e->hash;
    if (!e->sent) {
      NimbusGsUpload u;
      memset(&u, 0, sizeof u);
      u.id = e->id;
      u.dbp_block = tbp;
      u.dbw = tbw;
      u.dpsm = psm;
      u.x = 0;
      u.y = 0;
      u.w = (uint16_t)w;
      u.h = (uint16_t)h;
      u.data_bytes = e->bytes;
      u.data_blob_off = blob_add(g, e->data, e->bytes);
      u.hash = hash;
      u.flags = e->complete;
      rec_add(g, NGS_UPLOAD, 0, &u, sizeof u);
      e->sent = 1;
    }
    r->kind = NGS_SRC_UPLOAD;
    r->n_up = 1;
    r->up_id[0] = e->id;
    r->flags = 0;
    if (!e->complete)
      r->flags |= NGS_SRC_F_PARTIAL;
    else if (psm == 0 || psm == 0x13 || psm == 0x14) {
      r->flags |= NGS_SRC_F_KEYED;
      r->texel_hash = hash;
    }
  }

  // Reconstruct mixed-format textures through the physical GS storage layout.
  int dg_relayout(Ps2Gs* g, uint32_t tbp, uint32_t tbw, uint32_t psm, uint32_t w, uint32_t h, NimbusGsTexSrc* r,
                  uint32_t* der_idx, int* all_upo, int prescanned) {
    const int ts = gsl_storage(psm);
    const uint32_t tbits = gsu_bits(psm);
    if (!ts || !tbits || (uint64_t)w * h > (1u << 20)) {
      g_der_big++;
      return 0;
    }
    if (!prescanned) {
      memset(&g_rel, 0, sizeof g_rel);
      g_rel.tcls = gsu_class(psm);
      dg_each_block(psm, tbp, tbw, 0, 0, (int)w, (int)h, &Stream::dg_rel_cb, &g_rel);
    }
#define rel g_rel
    if (rel.tgt_newer || rel.over || !rel.n) {
      g_der_mixed++;
      return 0;
    }
    sort_sources(rel.ids, rel.n);
    uint64_t key =
        dg_mix(dg_mix(((uint64_t)tbp << 32) | ((uint64_t)tbw << 16) | psm, ((uint64_t)w << 32) | h), rel.n);
    for (uint32_t i = 0; i < rel.n; i++) {
      const DgUp* u = &g_dg.up[rel.ids[i]];
      key = dg_mix(dg_mix(dg_mix(key, u->hash), ((uint64_t)u->dbp << 32) | ((uint64_t)u->dbw << 16) | u->dpsm),
                   ((uint64_t)u->x << 48) | ((uint64_t)u->y << 32) | ((uint64_t)u->w << 16) | u->h);
    }
    key |= 1u;
    DgDer* e = (features & Feature_FASTSCAN) ? der_find(key) : nullptr;
    DgDer* fr = nullptr;
    DgDer* old = nullptr;
    if (!e)
      for (uint32_t i = 0; i < DG_MAXDER; i++) {
        DgDer* x = &g_der[i];
        if (x->live && x->key == key) {
          e = x;
          break;
        }
        if (!x->live) {
          if (!fr)
            fr = x;
        } else if (!old || x->lru < old->lru)
          old = x;
      }
    if (e)
      g_der_hits++;
    else {
      if (!fr) {
        der_free(g, old);
        g_der_evict++;
        g_dg.sig_ok[0] = g_dg.sig_ok[1] = 0;
        fr = old;
      }
      while (g_der_live_bytes > DG_DER_BYTES) {
        DgDer* lo = nullptr;
        for (uint32_t i = 0; i < DG_MAXDER; i++) {
          DgDer* x = &g_der[i];
          if (x->live && x != fr && (!lo || x->lru < lo->lru))
            lo = x;
        }
        if (!lo)
          break;
        der_free(g, lo);
        g_der_evict++;
        g_dg.sig_ok[0] = g_dg.sig_ok[1] = 0;
      }
      uint8_t* mem = (uint8_t*)calloc((size_t)rel.np, 8192u * 2u);
      uint8_t* wr = mem ? mem + (size_t)rel.np * 8192u : nullptr;
      const uint32_t bytes = (uint32_t)(((uint64_t)w * h * tbits + 7u) / 8u);
      uint8_t* out = mem ? (uint8_t*)calloc(1, bytes ? bytes : 1) : nullptr;
      if (!mem || !out) {
        free(mem);
        free(out);
        throw std::bad_alloc();
      }
      for (uint32_t k = 0; k < rel.n; k++) {
        DgUp* u = &g_dg.up[rel.ids[k]];
        const int us = gsl_storage(u->dpsm);
        if (!us || !u->data)
          continue;
        for (uint32_t Y = u->y; Y < u->y + u->h; Y++)
          for (uint32_t X = u->x; X < u->x + u->w; X++) {
            uint32_t raw;
            if (!gsu_fetch(u->data, u->dpsm, u->x, u->y, u->w, u->h, X, Y, &raw))
              continue;
            const uint32_t a = gsl_addr(us, u->dbp, u->dbw, X, Y), by = gsl_byte_of(us, a),
                           li = rel.pidx[(by >> 13) & 511u];
            if (!li)
              continue;
            uint8_t* m = mem + (size_t)(li - 1u) * 8192u + (by & 8191u);
            uint8_t* f = wr + (m - mem);
            switch (u->dpsm) {
            case 0x00:
            case 0x30:
              m[0] = (uint8_t)raw;
              m[1] = (uint8_t)(raw >> 8);
              m[2] = (uint8_t)(raw >> 16);
              m[3] = (uint8_t)(raw >> 24);
              f[0] = f[1] = f[2] = f[3] = 1;
              break;
            case 0x01:
            case 0x31:
              m[0] = (uint8_t)raw;
              m[1] = (uint8_t)(raw >> 8);
              m[2] = (uint8_t)(raw >> 16);
              f[0] = f[1] = f[2] = 1;
              break;
            case 0x1B:
              m[3] = (uint8_t)raw;
              f[3] = 1;
              break;
            case 0x24:
              m[3] = (uint8_t)((m[3] & 0xF0u) | (raw & 15u));
              f[3] = 1;
              break;
            case 0x2C:
              m[3] = (uint8_t)((m[3] & 0x0Fu) | ((raw & 15u) << 4));
              f[3] = 1;
              break;
            case 0x02:
            case 0x0A:
            case 0x32:
            case 0x3A:
              m[0] = (uint8_t)raw;
              m[1] = (uint8_t)(raw >> 8);
              f[0] = f[1] = 1;
              break;
            case 0x13:
              m[0] = (uint8_t)raw;
              f[0] = 1;
              break;
            case 0x14:
              if (a & 1u)
                m[0] = (uint8_t)((m[0] & 0x0Fu) | ((raw & 15u) << 4));
              else
                m[0] = (uint8_t)((m[0] & 0xF0u) | (raw & 15u));
              f[0] = 1;
              break;
            default:
              break;
            }
          }
      }
      int complete = 1;
      for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
          const uint32_t a = gsl_addr(ts, tbp, tbw, x, y), by = gsl_byte_of(ts, a),
                         li = rel.pidx[(by >> 13) & 511u];
          uint32_t v = 0;
          if (li) {
            const uint8_t* m = mem + (size_t)(li - 1u) * 8192u + (by & 8191u);
            const uint8_t* f = wr + (m - mem);
            switch (psm) {
            case 0x00:
            case 0x30:
              v = (uint32_t)m[0] | (uint32_t)m[1] << 8 | (uint32_t)m[2] << 16 | (uint32_t)m[3] << 24;
              if (!(f[0] && f[1] && f[2] && f[3]))
                complete = 0;
              break;
            case 0x01:
            case 0x31:
              v = (uint32_t)m[0] | (uint32_t)m[1] << 8 | (uint32_t)m[2] << 16;
              if (!(f[0] && f[1] && f[2]))
                complete = 0;
              break;
            case 0x1B:
              v = m[3];
              if (!f[3])
                complete = 0;
              break;
            case 0x24:
              v = m[3] & 15u;
              if (!f[3])
                complete = 0;
              break;
            case 0x2C:
              v = m[3] >> 4;
              if (!f[3])
                complete = 0;
              break;
            case 0x02:
            case 0x0A:
            case 0x32:
            case 0x3A:
              v = (uint32_t)m[0] | (uint32_t)m[1] << 8;
              if (!(f[0] && f[1]))
                complete = 0;
              break;
            case 0x13:
              v = m[0];
              if (!f[0])
                complete = 0;
              break;
            case 0x14:
              v = (a & 1u) ? (uint32_t)(m[0] >> 4) : (uint32_t)(m[0] & 15u);
              if (!f[0])
                complete = 0;
              break;
            default:
              break;
            }
          } else
            complete = 0;
          const uint64_t n = (uint64_t)y * w + x;
          switch (tbits) {
          case 32:
            out[n * 4] = (uint8_t)v;
            out[n * 4 + 1] = (uint8_t)(v >> 8);
            out[n * 4 + 2] = (uint8_t)(v >> 16);
            out[n * 4 + 3] = (uint8_t)(v >> 24);
            break;
          case 24:
            out[n * 3] = (uint8_t)v;
            out[n * 3 + 1] = (uint8_t)(v >> 8);
            out[n * 3 + 2] = (uint8_t)(v >> 16);
            break;
          case 16:
            out[n * 2] = (uint8_t)v;
            out[n * 2 + 1] = (uint8_t)(v >> 8);
            break;
          case 8:
            out[n] = (uint8_t)v;
            break;
          case 4:
            out[n >> 1] = (uint8_t)((n & 1u) ? ((out[n >> 1] & 0x0Fu) | ((v & 15u) << 4))
                                             : ((out[n >> 1] & 0xF0u) | (v & 15u)));
            break;
          default:
            break;
          }
        }
      free(mem);
      e = fr;
      memset(e, 0, sizeof *e);
      g_der_next = (g_der_next + 1u) & 0x7FFFFFFFu;
      if (!g_der_next)
        g_der_next = 1u;
      e->key = key;
      e->id = 0x80000000u | g_der_next;
      e->bytes = bytes;
      e->data = out;
      e->live = 1;
      e->complete = (uint8_t)complete;
      e->hash = XXH64(out, bytes, 0);
      if (features & Feature_FASTSCAN)
        der_link((uint32_t)(e - g_der));
      g_der_built++;
      g_der_bytes += bytes;
      g_der_live_bytes += bytes;
      if (!complete)
        g_der_partial++;
    }
    *der_idx = (uint32_t)(e - g_der);
    *all_upo = rel.cnt && rel.upo == rel.cnt;
    dg_der_use(g, e, tbp, tbw, psm, w, h, r);
    return 1;
#undef rel
  }
  int ts_same(const NimbusGsTexSrc* a, const NimbusGsTexSrc* b) {
    if (a->kind != b->kind || a->n_up != b->n_up || a->flags != b->flags || a->texel_hash != b->texel_hash ||
        a->clut_hash != b->clut_hash)
      return 0;
    if (a->tgt_bp_block != b->tgt_bp_block || a->tgt_fbw != b->tgt_fbw || a->tgt_psm != b->tgt_psm ||
        a->tgt_depth != b->tgt_depth)
      return 0;
    for (uint32_t i = 0; i < a->n_up && i < 8u; i++)
      if (a->up_id[i] != b->up_id[i])
        return 0;
    return 1;
  }
  const NimbusGsTexSrc* ts_last(uint32_t id) {
    return g_ts_last[id % TS_LAST].id == id ? &g_ts_last[id % TS_LAST].s : nullptr;
  }
  void ts_materialize(Ps2Gs* g, uint32_t c) {
    TkVirt* v = &g_vt[c];
    if (!v->pending)
      return;
    v->pending = 0;
    rec_add(g, NGS_TEXTURE, 0, &v->rec, sizeof v->rec);
    if (v->has_base) {
      rec_add(g, NGS_TEX_BASE, 0, &v->base, sizeof v->base);
      g_tex_base_recs++;
    }
    if (v->has_src) {
      rec_add(g, NGS_TEXSRC, 0, &v->src, sizeof v->src);
      g_ts_last[v->vid % TS_LAST].id = v->vid;
      g_ts_last[v->vid % TS_LAST].s = v->src;
    }
    g_tk_late++;
  }
  void ts_emit(Ps2Gs* g, uint32_t ctx, const NimbusGsTexSrc* r) {
    g_ts_kind[ctx & 1u] = r->kind;
    if (features & Feature_MERGE) {
      TkVirt* v = &g_vt[ctx];
      if (v->pending && r->texture_id == v->vid) {
        const NimbusGsTexSrc* a = ts_last(v->alias);
        if (a && ts_same(a, r)) {
          v->src = *r;
          v->has_src = 1;
          g_tk_named++;
          return;
        }
        v->src = *r;
        v->has_src = 0;
        ts_materialize(g, ctx);
      }
      for (uint32_t c = 0; c < 2u; c++)
        if (g_vt[c].pending && g_vt[c].alias == r->texture_id)
          ts_materialize(g, c);
    }
    rec_add(g, NGS_TEXSRC, 0, r, sizeof *r);
    if (features & Feature_MERGE) {
      g_ts_last[r->texture_id % TS_LAST].id = r->texture_id;
      g_ts_last[r->texture_id % TS_LAST].s = *r;
    }
  }

  // Emit a source record when the identity, sampling bounds or page ownership changes.
  void dg_texsrc(Ps2Gs* g, uint32_t ctx, uint32_t tex_id, int fst) {
    if (g_der_npend) {
      for (uint32_t i = 0; i < g_der_npend; i++) {
        uint32_t fr[2] = {g_der_pend[i], 0};
        rec_add(g, NGS_UPLOAD_FREE, 0, fr, sizeof fr);
      }
      g_der_npend = 0;
    }
    g_ts_calls++;
    DgState* d = &g_dg;
    const uint64_t tex0 = ctx ? g->st.tex0_2 : g->st.tex0_1, cl = ctx ? g->st.clamp_2 : g->st.clamp_1;
    const uint32_t tbp = (uint32_t)(tex0 & 0x3FFF), tbw = (uint32_t)((tex0 >> 14) & 0x3F),
                   psm = (uint32_t)((tex0 >> 20) & 0x3F);
    uint32_t tw = (uint32_t)((tex0 >> 26) & 0xF), th = (uint32_t)((tex0 >> 30) & 0xF);
    if (tw > 10)
      tw = 10;
    if (th > 10)
      th = 10;
    const uint32_t w = 1u << tw, h = 1u << th;
    float mnu, mnv, mxu, mxv;
    int u0 = 0, v0 = 0, u1 = (int)w, v1 = (int)h;
    const int all_known = d->sig_ok[ctx] && d->last_tex[ctx] == tex_id && d->lb[ctx][0] == 0 &&
                          d->lb[ctx][1] == 0 && d->lb[ctx][2] == (int)w && d->lb[ctx][3] == (int)h;
    if (!all_known && dg_uv_bounds(g, ctx, w, h, fst, &mnu, &mnv, &mxu, &mxv)) {
      const uint32_t wms = (uint32_t)(cl & 3u), wmt = (uint32_t)((cl >> 2) & 3u);
      int a = (int)floorf(mnu) - 1, c = (int)ceilf(mxu) + 1, b = (int)floorf(mnv) - 1, e = (int)ceilf(mxv) + 1;
      if ((wms == 0 || wms == 3) && (a < 0 || c > (int)w)) {
        a = 0;
        c = (int)w;
      }
      if ((wmt == 0 || wmt == 3) && (b < 0 || e > (int)h)) {
        b = 0;
        e = (int)h;
      }
      if (wms == 2) {
        const int rl = (int)((cl >> 4) & 0x3FF), rh = (int)((cl >> 14) & 0x3FF) + 1;
        if (a < rl)
          a = rl;
        if (c > rh)
          c = rh;
      }
      if (wmt == 2) {
        const int rl = (int)((cl >> 24) & 0x3FF), rh = (int)((cl >> 34) & 0x3FF) + 1;
        if (b < rl)
          b = rl;
        if (e > rh)
          e = rh;
      }
      if (a < 0)
        a = 0;
      if (b < 0)
        b = 0;
      if (c > (int)w)
        c = (int)w;
      if (e > (int)h)
        e = (int)h;
      if (c > a && e > b) {
        u0 = a;
        u1 = c;
        v0 = b;
        v1 = e;
      }
    }
    uint64_t page_sig = 0x51ED27ull;
    dg_each_page(psm, tbp, tbw, u0, v0, u1, v1, &Stream::dg_sig_cb, &page_sig);
    struct {
      uint64_t sig;
    } sc;
    sc.sig = page_sig;
    if (d->sig_ok[ctx] && d->last_tex[ctx] == tex_id && d->last_sig[ctx] == sc.sig && u0 >= d->lb[ctx][0] &&
        v0 >= d->lb[ctx][1] && u1 <= d->lb[ctx][2] && v1 <= d->lb[ctx][3]) {
      g_ts_same++;
      g_sig_ver[ctx] = g_own_ver;
      return;
    }
    if (d->sig_ok[ctx] && d->last_tex[ctx] == tex_id) {
      if (u0 > d->lb[ctx][0])
        u0 = d->lb[ctx][0];
      if (v0 > d->lb[ctx][1])
        v0 = d->lb[ctx][1];
      if (u1 < d->lb[ctx][2])
        u1 = d->lb[ctx][2];
      if (v1 < d->lb[ctx][3])
        v1 = d->lb[ctx][3];
    }
    d->lb[ctx][0] = u0;
    d->lb[ctx][1] = v0;
    d->lb[ctx][2] = u1;
    d->lb[ctx][3] = v1;
    d->last_tex[ctx] = tex_id;
    d->last_sig[ctx] = sc.sig;
    d->sig_ok[ctx] = 1;
    g_sig_ver[ctx] = g_own_ver;
    const uint64_t mk = dg_mix(dg_mix(dg_mix(page_sig, ((uint64_t)tbp << 32) | ((uint64_t)tbw << 16) | psm),
                                      ((uint64_t)(uint32_t)u0 << 32) | (uint32_t)v0),
                               ((uint64_t)(uint32_t)u1 << 32) | (uint32_t)v1) |
                        1u;
    DgMemo* mm = &d->memo[mk % DG_MEMO];
    if (mm->key == mk) {
      NimbusGsTexSrc rr = mm->r;
      rr.texture_id = tex_id;
      d->n_src[rr.kind]++;
      g_ts_memo++;
      ts_emit(g, ctx, &rr);
      return;
    }
    uint64_t rk = 0, wk = 0;
    if ((features & Feature_RELAYOUT) && (psm == 0x13 || psm == 0x14)) {
      uint64_t whole = 0x2E1A7ull;
      dg_each_page(psm, tbp, tbw, 0, 0, (int)w, (int)h, &Stream::dg_sig_cb, &whole);
      wk = dg_mix(dg_mix(whole, ((uint64_t)tbp << 32) | ((uint64_t)tbw << 16) | psm), ((uint64_t)w << 32) | h) |
           1u;
      rk = dg_mix(mk, whole) | 1u;
      for (int pass = 0; pass < 2; pass++) {
        const DgRelMemo* rm = pass ? &g_relmemo[rk % DG_MEMO] : &g_relmemo_w[wk % DG_MEMO];
        if (rm->key != (pass ? rk : wk) || rm->der_idx >= DG_MAXDER)
          continue;
        DgDer* e = &g_der[rm->der_idx];
        if (!e->live || e->id != rm->der_id || e->key != rm->der_key)
          continue;
        NimbusGsTexSrc rr;
        memset(&rr, 0, sizeof rr);
        g_der_hits++;
        dg_der_use(g, e, tbp, tbw, psm, w, h, &rr);
        rr.texture_id = tex_id;
        rr.used_u0 = (uint16_t)u0;
        rr.used_v0 = (uint16_t)v0;
        rr.used_u1 = (uint16_t)u1;
        rr.used_v1 = (uint16_t)v1;
        d->n_src[1]++;
        if (pass)
          g_relmemo_hits++;
        else
          g_relmemo_w_hits++;
        ts_emit(g, ctx, &rr);
        return;
      }
    }
    int rel_done = 0;
    if ((features & (Feature_RELAYOUT | Feature_FASTSCAN)) == (Feature_RELAYOUT | Feature_FASTSCAN) &&
        (psm == 0x13 || psm == 0x14) && gsl_storage(psm) && gsu_bits(psm) && (uint64_t)w * h <= (1u << 20)) {
      if (features & Feature_CMEMO) {
        if (!g_cmemo)
          g_cmemo = (DgCMemo*)calloc(CM_N, sizeof *g_cmemo);
        const uint64_t pk = cm_pkey(tbp, tbw, psm, w, h);
        DgCMemo* e = g_cmemo ? &g_cmemo[pk % CM_N] : nullptr;
        if (e && e->pk == pk) {
          if (!cm_fresh(e))
            g_cm_refused++;
          else {
            const uint64_t ch = cm_subset(e);
            int matched = 0;
            for (uint32_t j = 0; j < CM_WAYS; j++) {
              DgCWay* x = &e->w[j];
              if (x->chash != ch || x->der_idx >= DG_MAXDER)
                continue;
              matched = 1;
              DgDer* dd = &g_der[x->der_idx];
              if (!dd->live || dd->id != x->der_id || dd->key != x->der_key) {
                g_cm_stale++;
                continue;
              }
              NimbusGsTexSrc rr;
              memset(&rr, 0, sizeof rr);
              g_der_hits++;
              dg_der_use(g, dd, tbp, tbw, psm, w, h, &rr);
              x->lru = ++e->tick;
              if (rk) {
                DgRelMemo* rm = &g_relmemo[rk % DG_MEMO];
                rm->key = rk;
                rm->der_idx = x->der_idx;
                rm->der_id = dd->id;
                rm->der_key = dd->key;
              }
              if (wk) {
                DgRelMemo* rm = &g_relmemo_w[wk % DG_MEMO];
                rm->key = wk;
                rm->der_idx = x->der_idx;
                rm->der_id = dd->id;
                rm->der_key = dd->key;
              }
              rr.texture_id = tex_id;
              rr.used_u0 = (uint16_t)u0;
              rr.used_v0 = (uint16_t)v0;
              rr.used_u1 = (uint16_t)u1;
              rr.used_v1 = (uint16_t)v1;
              d->n_src[1]++;
              g_cm_hits++;
              ts_emit(g, ctx, &rr);
              return;
            }
            if (!matched)
              g_cm_nomatch++;
          }
        }
      }
      uint32_t ucnt, uupo, uempty;
      dg_rel_scan2(psm, tbp, tbw, w, h, u0, v0, u1, v1, &ucnt, &uupo, &uempty);
      g_rel_scan2++;
      if (uupo && uupo + uempty == ucnt) {
        NimbusGsTexSrc r;
        memset(&r, 0, sizeof r);
        r.texture_id = tex_id;
        r.tgt_bp_block = 0;
        r.used_u0 = (uint16_t)u0;
        r.used_v0 = (uint16_t)v0;
        r.used_u1 = (uint16_t)u1;
        r.used_v1 = (uint16_t)v1;
        uint32_t di = 0;
        int all_upo = 0;
        if (dg_relayout(g, tbp, tbw, psm, w, h, &r, &di, &all_upo, 1)) {
          if (rk) {
            DgRelMemo* rm = &g_relmemo[rk % DG_MEMO];
            rm->key = rk;
            rm->der_idx = di;
            rm->der_id = g_der[di].id;
            rm->der_key = g_der[di].key;
          }
          if (wk && all_upo) {
            DgRelMemo* rm = &g_relmemo_w[wk % DG_MEMO];
            rm->key = wk;
            rm->der_idx = di;
            rm->der_id = g_der[di].id;
            rm->der_key = g_der[di].key;
          }
          if ((features & Feature_CMEMO) && g_cmemo && all_upo && !g_rel.same && g_rel.np <= CM_PG)
            cm_store(di, psm, tbp, tbw, w, h);
          r.texture_id = tex_id;
          r.used_u0 = (uint16_t)u0;
          r.used_v0 = (uint16_t)v0;
          r.used_u1 = (uint16_t)u1;
          r.used_v1 = (uint16_t)v1;
          d->n_src[1]++;
          g_rel_scan2_used++;
          ts_emit(g, ctx, &r);
          return;
        }
        rel_done = 1;
      }
    }
    g_ts_scan++;
    DgScan full;
    DgScan* fs = &full;
    memset(fs, 0, sizeof full);
    fs->tbp = tbp;
    fs->tbw = tbw;
    fs->tcls = gsu_class(psm);
    fs->u0 = u0;
    fs->v0 = v0;
    fs->u1 = u1;
    fs->v1 = v1;
    fs->fidx = (features & Feature_IDXTGT) && (psm == 0x1B || psm == 0x24 || psm == 0x2C);
    dg_each_block(psm, tbp, tbw, u0, v0, u1, v1, &Stream::dg_scan_cb, fs);
#define sc full
    NimbusGsTexSrc r;
    memset(&r, 0, sizeof r);
    r.texture_id = tex_id;
    r.tgt_bp_block = 0;
    r.used_u0 = (uint16_t)u0;
    r.used_v0 = (uint16_t)v0;
    r.used_u1 = (uint16_t)u1;
    r.used_v1 = (uint16_t)v1;
    const uint32_t tcls = gsu_class(psm);
    if ((features & Feature_RELAYOUT) && (psm == 0x13 || psm == 0x14) && sc.upo &&
        sc.upo + sc.empty == sc.cnt) {
      uint32_t di = 0;
      int all_upo = 0;
      if (!rel_done && dg_relayout(g, tbp, tbw, psm, w, h, &r, &di, &all_upo, 0)) {
        if (rk) {
          DgRelMemo* rm = &g_relmemo[rk % DG_MEMO];
          rm->key = rk;
          rm->der_idx = di;
          rm->der_id = g_der[di].id;
          rm->der_key = g_der[di].key;
        }
        if (wk && all_upo) {
          DgRelMemo* rm = &g_relmemo_w[wk % DG_MEMO];
          rm->key = wk;
          rm->der_idx = di;
          rm->der_id = g_der[di].id;
          rm->der_key = g_der[di].key;
        }
        r.texture_id = tex_id;
        r.used_u0 = (uint16_t)u0;
        r.used_v0 = (uint16_t)v0;
        r.used_u1 = (uint16_t)u1;
        r.used_v1 = (uint16_t)v1;
        d->n_src[1]++;
        ts_emit(g, ctx, &r);
        return;
      }
      memset(&r, 0, sizeof r);
      r.texture_id = tex_id;
      r.used_u0 = (uint16_t)u0;
      r.used_v0 = (uint16_t)v0;
      r.used_u1 = (uint16_t)u1;
      r.used_v1 = (uint16_t)v1;
    } else if (sc.upo)
      g_der_part++;
    int exact_tgt = 0;
    {
      int best = -1;
      uint64_t bs = 0;
      for (uint32_t k = 0; k < sc.ntc; k++) {
        const DgOwner* o = &sc.tc[k].o;
        const int ex = o->tbp == tbp && !o->tdepth && gsu_class(o->tpsm) == tcls;
        const uint64_t sv = ((uint64_t)ex << 40) + sc.tc[k].n;
        if (best < 0 || sv > bs) {
          best = (int)k;
          bs = sv;
          exact_tgt = ex;
        }
      }
      if (best >= 0) {
        sc.t = sc.tc[best].o;
        sc.newest_tgt = sc.t.tseq;
      }
    }
    if (!sc.up && !sc.tgt) {
      r.kind = NGS_SRC_NONE;
      d->n_src[0]++;
      if (sc.mism)
        r.flags |= NGS_SRC_F_REINTERP;
    } else {
      int use_up = sc.up != 0;
      if (sc.up && sc.tgt) {
        r.flags |= NGS_SRC_F_MIXED;
        d->n_mixed++;
        use_up = !exact_tgt || sc.newest_up > sc.newest_tgt;
        if ((features & Feature_IDXTGT) && exact_tgt && (psm == 0x1B || psm == 0x24 || psm == 0x2C))
          use_up = 0;
      }
      if (use_up) {
        sort_sources(sc.ids, sc.n_ids);
        if (sc.n_ids > 1) {
          uint32_t kept[8], nk = 0;
          for (int i = (int)sc.n_ids - 1; i >= 0; i--) {
            const int cv = dg_up_cover(&d->up[sc.ids[i]], tbp, tbw, tcls, u0, v0, u1, v1);
            if (!cv)
              continue;
            kept[nk++] = sc.ids[i];
            if (cv & 2)
              break;
          }
          if (nk) {
            sc.n_ids = nk;
            for (uint32_t i = 0; i < nk; i++)
              sc.ids[i] = kept[nk - 1u - i];
          }
        }
        r.kind = NGS_SRC_UPLOAD;
        r.n_up = sc.n_ids;
        for (uint32_t i = 0; i < sc.n_ids; i++)
          r.up_id[i] = d->up[sc.ids[i]].id;
        if (sc.overflow) {
          r.flags |= NGS_SRC_F_PARTIAL;
          d->n_overflow++;
        }
        if (sc.none)
          r.flags |= NGS_SRC_F_PARTIAL;
        if (sc.mism)
          r.flags |= NGS_SRC_F_REINTERP;
        if (sc.n_ids == 1 && (psm == 0 || psm == 0x13 || psm == 0x14)) {
          const DgUp* u = &d->up[sc.ids[0]];
          if (u->dbp == tbp && u->dpsm == psm && !u->x && !u->y && u->complete && u->blk_live == u->blk_total) {
            r.flags |= NGS_SRC_F_KEYED;
            r.texel_hash = u->hash;
          }
        }
        d->n_src[1]++;
      } else {
        r.kind = NGS_SRC_TARGET;
        r.tgt_bp_block = sc.t.tbp;
        r.tgt_fbw = sc.t.tfbw * 64u;
        r.tgt_psm = sc.t.tpsm;
        r.tgt_depth = sc.t.tdepth;
        if (gsu_class(sc.t.tpsm) != tcls || (int64_t)tbp % 32 != (int64_t)sc.t.tbp % 32)
          r.flags |= NGS_SRC_F_REINTERP;
        d->n_src[2]++;
      }
    }
    mm->key = mk;
    mm->r = r;
    ts_emit(g, ctx, &r);
#undef sc
  }
  void dg_resend_front(Ps2Gs* g) {
    DgState* d = &g_dg;
    d->resend_all = 0;
    uint32_t n = 0;
    for (uint32_t i = 0; i < DG_MAXDER; i++)
      g_der[i].sent = 0;
    for (uint32_t i = 0; i < DG_MAXUP; i++)
      if (d->up[i].live)
        n++;
    if (!n)
      return;
    const uint32_t rs = 8u + (uint32_t)sizeof(NimbusGsUpload);
    std::vector<uint8_t> prefix(size_t(n) * rs);
    uint8_t* tmp = prefix.data();
    uint32_t tb = 0;
    for (uint32_t i = 0; i < DG_MAXUP; i++) {
      DgUp* u = &d->up[i];
      if (!u->live)
        continue;
      NimbusGsUpload r;
      memset(&r, 0, sizeof r);
      r.id = u->id;
      r.dbp_block = u->dbp;
      r.dbw = u->dbw;
      r.dpsm = u->dpsm;
      r.x = (uint16_t)u->x;
      r.y = (uint16_t)u->y;
      r.w = (uint16_t)u->w;
      r.h = (uint16_t)u->h;
      r.data_bytes = u->bytes;
      r.data_blob_off = blob_add(g, u->data, u->bytes);
      r.hash = u->hash;
      r.flags = u->complete;
      NimbusGsRecord h = {NGS_UPLOAD, 0, rs};
      memcpy(tmp + tb, &h, 8);
      memcpy(tmp + tb + 8, &r, sizeof r);
      tb += rs;
      u->sent = 1;
    }
    g->rec = (uint8_t*)grow(g->rec, &g->rec_cap, uint64_t(g->rec_bytes) + tb);
    memmove(g->rec + tb, g->rec, g->rec_bytes);
    memcpy(g->rec, tmp, tb);
    g->rec_bytes += tb;
    g->rec_count += n;
  }

  // Name the pages updated by this draw after accounting for scissor and depth masks.
  void dg_mark_draw(Ps2Gs* g, uint32_t ctx, const NimbusGsTarget* tg) {
    if (!g->nvtx)
      return;
    float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
#if defined(__SSE2__)
    {
      __m128 lo = _mm_set1_ps(1e30f), hi = _mm_set1_ps(-1e30f);
      for (uint32_t i = 0; i < g->nvtx; i++) {
        const __m128 p = _mm_loadu_ps(g->vtx[i].pos);
        lo = _mm_min_ps(p, lo);
        hi = _mm_max_ps(p, hi);
      }
      float l[4], h[4];
      _mm_storeu_ps(l, lo);
      _mm_storeu_ps(h, hi);
      x0 = l[0];
      y0 = l[1];
      x1 = h[0];
      y1 = h[1];
    }
#elif defined(__aarch64__)
    {
      float32x4_t lo = vdupq_n_f32(1e30f), hi = vdupq_n_f32(-1e30f);
      for (uint32_t i = 0; i < g->nvtx; i++) {
        const float32x4_t p = vld1q_f32(g->vtx[i].pos);
        lo = vminnmq_f32(lo, p);
        hi = vmaxnmq_f32(hi, p);
      }
      x0 = vgetq_lane_f32(lo, 0);
      y0 = vgetq_lane_f32(lo, 1);
      x1 = vgetq_lane_f32(hi, 0);
      y1 = vgetq_lane_f32(hi, 1);
    }
#else
    for (uint32_t i = 0; i < g->nvtx; i++) {
      const float* p = g->vtx[i].pos;
      if (p[0] < x0)
        x0 = p[0];
      if (p[0] > x1)
        x1 = p[0];
      if (p[1] < y0)
        y0 = p[1];
      if (p[1] > y1)
        y1 = p[1];
    }
#endif
    const uint64_t sc = ctx ? g->st.scissor_2 : g->st.scissor_1;
    int ix0 = (int)floorf(x0), iy0 = (int)floorf(y0), ix1 = (int)ceilf(x1), iy1 = (int)ceilf(y1);
    const int sx0 = (int)(sc & 0x7FF), sx1 = (int)((sc >> 16) & 0x7FF) + 1, sy0 = (int)((sc >> 32) & 0x7FF),
              sy1 = (int)((sc >> 48) & 0x7FF) + 1;
    if (ix0 < sx0)
      ix0 = sx0;
    if (iy0 < sy0)
      iy0 = sy0;
    if (ix1 > sx1)
      ix1 = sx1;
    if (iy1 > sy1)
      iy1 = sy1;
    if (ix1 <= ix0 || iy1 <= iy0)
      return;
    {
      const uint32_t ep = g_dg.up_epoch + 1u, fr = (uint32_t)g->frames, cl = gsu_class(tg->fb_psm),
                     zl = gsu_class(tg->z_psm), col = tg->fbmsk != 0xFFFFFFFFu;
      const uint32_t zw = (((ctx ? g->st.test_2 : g->st.test_1) >> 16) & 1u) && !tg->zmsk;
      const int ok = cl && (!zw || (zl && gsu_pw(zl) == gsu_pw(cl) && gsu_ph(zl) == gsu_ph(cl))) &&
                     !(tg->fbp_block % 32u) && !(tg->zbp_block % 32u);
      if (ok && lm.ep == ep && lm.fr == fr && lm.bp == tg->fbp_block && lm.fbw == tg->fbw &&
          lm.psm == tg->fb_psm && lm.zbp == tg->zbp_block && lm.zpsm == tg->z_psm && lm.zw == zw &&
          lm.col == col && ix0 >= lm.x0 && iy0 >= lm.y0 && ix1 <= lm.x1 && iy1 <= lm.y1)
        return;
      if (ok) {
        const int pw = (int)gsu_pw(cl), ph = (int)gsu_ph(cl);
        lm.ep = ep;
        lm.fr = fr;
        lm.bp = tg->fbp_block;
        lm.fbw = tg->fbw;
        lm.psm = tg->fb_psm;
        lm.zbp = tg->zbp_block;
        lm.zpsm = tg->z_psm;
        lm.zw = zw;
        lm.col = col;
        lm.x0 = (ix0 / pw) * pw;
        lm.y0 = (iy0 / ph) * ph;
        lm.x1 = ((ix1 + pw - 1) / pw) * pw;
        lm.y1 = ((iy1 + ph - 1) / ph) * ph;
      } else
        lm.ep = 0u;
    }
    g_dg.seq++;
    if (tg->fbmsk != 0xFFFFFFFFu) {
      DgOwnCtx oc = {g, 2, 0, 0, g_dg.seq, tg->fbp_block, tg->fbw / 64u, tg->fb_psm};
      dg_each_page(tg->fb_psm, tg->fbp_block, tg->fbw / 64u, ix0, iy0, ix1, iy1, &Stream::dg_own_cb, &oc);
    }
    const uint64_t tst = ctx ? g->st.test_2 : g->st.test_1;
    if (((tst >> 16) & 1u) && !tg->zmsk) {
      DgOwnCtx oc = {g, 2, 1, 0, g_dg.seq, tg->zbp_block, tg->fbw / 64u, tg->z_psm};
      dg_each_page(tg->z_psm, tg->zbp_block, tg->fbw / 64u, ix0, iy0, ix1, iy1, &Stream::dg_own_cb, &oc);
    }
  }

  // Capture texture descriptors and the current hardware palette.
  void emit_texture(Ps2Gs* g, uint64_t tex0, uint32_t rt) {
    const int keep = (features & Feature_MERGE);
    g_tk_deferred = 0;
    NimbusGsTexture tx;
    memset(&tx, 0, sizeof tx);
    tx.id = ++g->ids;
    tx.tbp0_block = (uint32_t)(tex0 & 0x3FFFu);
    tx.tbw = (uint32_t)((tex0 >> 14) & 0x3F);
    tx.psm = (uint32_t)((tex0 >> 20) & 0x3F);
    uint32_t tw = (uint32_t)((tex0 >> 26) & 0xF), th = (uint32_t)((tex0 >> 30) & 0xF);
    tx.w = (uint16_t)(1u << (tw > 10 ? 10 : tw));
    tx.h = (uint16_t)(1u << (th > 10 ? 10 : th));
    tx.tcc = (uint8_t)((tex0 >> 34) & 1);
    tx.tfx = (uint8_t)((tex0 >> 35) & 3);
    tx.cbp_block = (uint32_t)((tex0 >> 37) & 0x3FFF);
    tx.cpsm = (uint8_t)((tex0 >> 51) & 0xF);
    tx.csm = (uint8_t)((tex0 >> 55) & 1);
    tx.csa = (uint16_t)((tex0 >> 56) & 0x1F);
    tx.cld = (uint16_t)((tex0 >> 61) & 7);
    tx.rt_id = rt;
    dg_comp_flush(g);
    dg_clut_load(g, tx.psm, tx.cbp_block, tx.cpsm, tx.csm, tx.csa, tx.cld);
    if (keep && g_tk.ok && g_tk.tex0 == tex0 && g_tk.rt == rt && g_tk.ver == g_clutbuf_ver) {
      memset(&g_tk_def, 0, sizeof g_tk_def);
      g_tk_def.vid = tx.id;
      g_tk_def.alias = g_tk.id;
      g_tk_def.rec = g_tk.rec;
      g_tk_def.rec.id = tx.id;
      g_tk_def.has_base = g_tk.has_base;
      g_tk_def.base = g_tk.base;
      g_tk_def.base.texture_id = tx.id;
      g->last_tex_id = tx.id;
      g_tk_deferred = 1;
      g_tk_kept++;
      return;
    }
    if (tx.psm == 0x13 || tx.psm == 0x14 || tx.psm == 0x1B || tx.psm == 0x24 || tx.psm == 0x2C) {
      {
        if (!g_dg.clut_blob_ok) {
          g_dg.clut_blob_off = blob_add(g, g_dg.clut_hw, sizeof g_dg.clut_hw);
          g_dg.clut_blob_ok = 1;
        }
        tx.clut_blob_off = g_dg.clut_blob_off;
        tx.clut_blob_bytes = sizeof g_dg.clut_hw;
      }
    }
    int has_base = 0;
    if ((features & Feature_CLUT_DRAW) &&
        (tx.psm == 0x13 || tx.psm == 0x14 || tx.psm == 0x1B || tx.psm == 0x24 || tx.psm == 0x2C) &&
        (tx.cpsm == 0 || tx.cpsm == 1)) {
      const int t8 = tx.psm == 0x13 || tx.psm == 0x1B;
      const uint32_t s0 = t8 ? 0u : (tx.csa & 15u) * 16u, n = t8 ? 256u : 16u;
      has_base = memcmp(&g_dg.clut_hw[s0], &g_dg.clut_base_hw[s0], n * 2u) ||
                 memcmp(&g_dg.clut_hw[256u + s0], &g_dg.clut_base_hw[256u + s0], n * 2u);
    }
    rec_add(g, NGS_TEXTURE, 0, &tx, sizeof tx);
    if (has_base) {
      NimbusGsTexBase tb;
      memset(&tb, 0, sizeof tb);
      tb.texture_id = tx.id;
      tb.flags = (tx.flags & 1u);
      {
        if (!g_dg.clut_base_blob_ok) {
          g_dg.clut_base_blob_off = blob_add(g, g_dg.clut_base_hw, sizeof g_dg.clut_base_hw);
          g_dg.clut_base_blob_ok = 1;
        }
        tb.clut_blob_off = g_dg.clut_base_blob_off;
        tb.clut_blob_bytes = sizeof g_dg.clut_base_hw;
      }
      rec_add(g, NGS_TEX_BASE, 0, &tb, sizeof tb);
      g_tex_base_recs++;
      if (keep)
        g_tk.base = tb;
    }
    g->last_tex_id = tx.id;
    if (keep) {
      g_tk.ok = 1;
      g_tk.tex0 = tex0;
      g_tk.rt = rt;
      g_tk.ver = g_clutbuf_ver;
      g_tk.id = tx.id;
      g_tk.rec = tx;
      g_tk.has_base = has_base;
    }
  }
  void mg_varange(const Ps2Gs* g, uint32_t* lo, uint32_t* hi) {
    uint32_t a0 = 255, a1 = 0;
    for (uint32_t i = 0; i < g->nvtx; i++) {
      const uint32_t a = g->vtx[i].col >> 24;
      if (a < a0)
        a0 = a;
      if (a > a1)
        a1 = a;
    }
    *lo = a0;
    *hi = a1;
  }
  int mg_ct16(uint64_t fr) {
    const uint32_t psm = (uint32_t)((fr >> 24) & 0x3F);
    return psm == 0x02u || psm == 0x0Au;
  }
  int mg_join(Ps2Gs* g, const NimbusGsDraw* d, uint64_t fr) {
    if (!g_mg.ok || g->rec_bytes != g_mg.rec_end || g->blob_bytes != g_mg.blob_end || mg_ct16(fr))
      return 0;
    const NimbusGsDraw* p = &g_mg.d;
    if (p->state_id != d->state_id || p->target_id != d->target_id || p->texture_id != d->texture_id ||
        p->prim_type != d->prim_type || p->context != d->context || p->path != d->path ||
        p->flags != d->flags || p->prim_reg != d->prim_reg)
      return 0;
    {
      uint32_t lo, hi;
      mg_varange(g, &lo, &hi);
      if (lo != g_mg.vamin || hi != g_mg.vamax)
        return 0;
    }
    {
      const uint32_t at = g_mg.voff + g_mg.vbytes, end = at + d->vtx_bytes, al = (end + 15u) & ~15u;
      blob_room(g, al);
      memcpy(g->blob + at, g->vtx, d->vtx_bytes);
      if (al > end)
        memset(g->blob + end, 0, al - end);
      g->blob_bytes = al;
    }
    g_mg.vbytes += d->vtx_bytes;
    g_mg.d.vertex_count += d->vertex_count;
    g_mg.d.vtx_bytes += d->vtx_bytes;
    g_mg.blob_end = g->blob_bytes;
    memcpy(g->rec + g_mg.rec_off + 8u, &g_mg.d, sizeof g_mg.d);
    g_mg_joined++;
    return 1;
  }
  void mg_tk_note(uint32_t c) {
    if (g_tk_deferred) {
      g_vt[c] = g_tk_def;
      g_vt[c].pending = 1;
    } else
      g_vt[c].pending = 0;
  }
  void mg_note(Ps2Gs* g, const NimbusGsDraw* d, uint32_t rec_off, uint32_t ctx, uint32_t prm, uint64_t fr) {
    g_mg.ok = !mg_ct16(fr);
    g_mg.d = *d;
    g_mg.rec_off = rec_off;
    g_mg.rec_end = g->rec_bytes;
    g_mg.blob_end = g->blob_bytes;
    g_mg.voff = d->vtx_blob_off;
    g_mg.vbytes = d->vtx_bytes;
    (void)ctx;
    (void)prm;
    mg_varange(g, &g_mg.vamin, &g_mg.vamax);
  }
  uint32_t ovl_blend(uint32_t cs, uint32_t cd, uint64_t alpha, int abe, int colclamp, int pabe, int fba) {
    const int as = (int)(cs >> 24), ad = (int)(cd >> 24);
    uint32_t out = cs;
    if (abe && !(pabe && as < 0x80)) {
      const int a = (int)(alpha & 3u), b = (int)((alpha >> 2) & 3u), c = (int)((alpha >> 4) & 3u),
                dd = (int)((alpha >> 6) & 3u), fix = (int)((alpha >> 32) & 0xFFu);
      const int C = c == 0 ? as : c == 1 ? ad : fix;
      uint32_t r = 0;
      for (int k = 0; k < 3; k++) {
        const int sv = (int)((cs >> (8 * k)) & 255u), dv = (int)((cd >> (8 * k)) & 255u);
        const int A = a == 0   ? sv
                      : a == 1 ? dv
                               : 0,
                  B = b == 0   ? sv
                      : b == 1 ? dv
                               : 0,
                  D = dd == 0   ? sv
                      : dd == 1 ? dv
                                : 0;
        int o = (((A - B) * C) >> 7) + D;
        o = colclamp ? (o < 0 ? 0 : o > 255 ? 255 : o) : (o & 255);
        r |= (uint32_t)o << (8 * k);
      }
      out = r | (cs & 0xFF000000u);
    }
    if (fba)
      out |= 0x80000000u;
    return out;
  }
  int dg_page_has_clut(uint32_t phys) { return g_clut_pg[phys & 511u]; }

  // Apply flat sprite writes to palette memory.
  void dg_ovl_draw(Ps2Gs* g, uint32_t ctx, uint32_t prm) {
    const uint64_t fr = ctx ? g->st.frame_2 : g->st.frame_1;
    const uint32_t fpsm = (uint32_t)((fr >> 24) & 0x3F);
    if (gsu_class(fpsm) != 1u || fpsm == 0x01)
      return;
    const uint32_t fbp = (uint32_t)((fr & 0x1FF) * 32u), fbw = (uint32_t)((fr >> 16) & 0x3F),
                   fbmsk = (uint32_t)(fr >> 32);
    if (!fbw)
      return;
    const uint64_t sc = ctx ? g->st.scissor_2 : g->st.scissor_1;
    const int sx0 = (int)(sc & 0x7FF), sx1 = (int)((sc >> 16) & 0x7FF), sy0 = (int)((sc >> 32) & 0x7FF),
              sy1 = (int)((sc >> 48) & 0x7FF);
    {
      if (fr != kfr || sc != ksc || g_clut_gen != kgen) {
        const uint32_t ki = (uint32_t)(dg_mix(fr, sc) & 15u);
        if ((features & Feature_FASTSCAN) && kc[ki].ok && kc[ki].fr == fr && kc[ki].sc == sc &&
            kc[ki].gen == g_clut_gen) {
          kfr = fr;
          ksc = sc;
          kgen = g_clut_gen;
          khas = kc[ki].has;
        } else {
          kfr = fr;
          ksc = sc;
          kgen = g_clut_gen;
          khas = 0;
          for (int y = sy0 & ~31; y <= sy1 && !khas; y += 32)
            for (int x = sx0 & ~63; x <= sx1 && !khas; x += 64)
              khas =
                  (features & Feature_FASTSCAN)
                      ? dg_page_has_clut((fbp / 32u + ((uint32_t)y >> 5) * fbw + ((uint32_t)x >> 6)) & 511u)
                      : dg_page_has_clut((gsl_addr(GSL_CT32, fbp, fbw, (uint32_t)x, (uint32_t)y) >> 13) & 511u);
          if (features & Feature_FASTSCAN) {
            kc[ki].fr = fr;
            kc[ki].sc = sc;
            kc[ki].gen = g_clut_gen;
            kc[ki].has = khas;
            kc[ki].ok = 1;
          }
        }
      }
      if (!khas)
        return;
    }
    const uint64_t tst = ctx ? g->st.test_2 : g->st.test_1;
    const int ate = (int)(tst & 1u), atst = (int)((tst >> 1) & 7u), aref = (int)((tst >> 4) & 0xFFu),
              afail = (int)((tst >> 12) & 3u), date = (int)((tst >> 14) & 1u), datm = (int)((tst >> 15) & 1u);
    const int zte = (int)((tst >> 16) & 1u), ztst = (int)((tst >> 17) & 3u);
    if ((g->batch_prim & 7u) != 6u || ((prm >> 4) & 1u) || ((prm >> 5) & 1u) || (zte && ztst != 1)) {
      g_ovl_skipped++;
      return;
    }
    if (zte && ztst == 0)
      return;
    int lx = INT32_MAX, ly = INT32_MAX, hx = INT32_MIN, hy = INT32_MIN;
    for (uint32_t i = 0; i < g->nvtx; i++) {
      const int x = (int)floorf(g->vtx[i].pos[0]), y = (int)floorf(g->vtx[i].pos[1]);
      if (x < lx)
        lx = x;
      if (y < ly)
        ly = y;
      if (x + 1 > hx)
        hx = x + 1;
      if (y + 1 > hy)
        hy = y + 1;
    }
    if (lx < sx0)
      lx = sx0;
    if (ly < sy0)
      ly = sy0;
    if (hx > sx1 + 1)
      hx = sx1 + 1;
    if (hy > sy1 + 1)
      hy = sy1 + 1;
    if (hx <= lx || hy <= ly || (int64_t)(hx - lx) * (hy - ly) > 65536)
      return;
    g_dg.seq++;
    const uint32_t seq = g_dg.seq;
    uint32_t cand[16384];
    uint32_t nc = 0;
    uint32_t done[64];
    uint32_t nd = 0;
    for (int py = ly & ~31; py < hy; py += 32)
      for (int px = lx & ~63; px < hx; px += 64) {
        const uint32_t page = (gsl_addr(GSL_CT32, fbp, fbw, (uint32_t)px, (uint32_t)py) >> 13) & 511u;
        if (!dg_page_has_clut(page))
          continue;
        for (uint32_t b = page * 32u; b < page * 32u + 32u; b++)
          for (uint32_t k = 0; k < DG_BL && g_dg.blk[b].s[k]; k++) {
            const uint32_t slot = g_dg.blk[b].s[k] - 1u;
            const DgUp* u = &g_dg.up[slot];
            if (gsu_class(u->dpsm) != 1u || u->abs || u->w * u->h > 256u)
              continue;
            int seen = 0;
            for (uint32_t t = 0; t < nd; t++)
              if (done[t] == slot) {
                seen = 1;
                break;
              }
            if (seen)
              continue;
            if (nd < 64u)
              done[nd++] = slot;
            for (uint32_t uy = u->y; uy < u->y + u->h; uy++)
              for (uint32_t ux = u->x; ux < u->x + u->w; ux++) {
                uint32_t X, Y;
                if (!gsu_map(u->dbp, u->dbw, 1u, fbp, fbw, 1u, ux, uy, &X, &Y))
                  continue;
                if ((int)X < lx || (int)X >= hx || (int)Y < ly || (int)Y >= hy || nc >= 16384u)
                  continue;
                const uint32_t a = gsl_addr(GSL_CT32, fbp, fbw, X, Y), pg = (a >> 13) & 511u,
                               w = (a & 8191u) >> 2;
                DgOvlPage* P = g_ovl[pg];
                if (!P) {
                  P = g_ovl[pg] = (DgOvlPage*)calloc(1, sizeof *P);
                  if (!P)
                    throw std::bad_alloc();
                }
                if (P->mark[w] == seq)
                  continue;
                P->mark[w] = seq;
                cand[nc++] = X | Y << 16;
              }
          }
      }
    if (!nc)
      return;
    const uint64_t alpha = ctx ? g->st.alpha_2 : g->st.alpha_1;
    const int abe = (int)((prm >> 6) & 1u);
    const int colclamp = (int)(g->st.colclamp & 1u), pabe = (int)(g->st.pabe & 1u),
              fba = (int)((ctx ? g->st.fba_2 : g->st.fba_1) & 1u);
    g_ovl_draws++;
    for (uint32_t i = 0; i + 6 <= g->nvtx; i += 6) {
      const NimbusGsVertex* q = &g->vtx[i];
      const uint32_t cs = q->fcol;
      const int64_t x0 = (int64_t)q->sp0[0], y0 = (int64_t)q->sp0[1], x1 = (int64_t)q->sp0[2],
                    y1 = (int64_t)q->sp0[3];
      const int64_t ax = x0 < x1 ? x0 : x1, bx = x0 < x1 ? x1 : x0, ay = y0 < y1 ? y0 : y1,
                    by = y0 < y1 ? y1 : y0;
      int px0 = (int)((ax + 15) >> 4), px1 = (int)((bx + 15) >> 4) - 1, py0 = (int)((ay + 15) >> 4),
          py1 = (int)((by + 15) >> 4) - 1;
      if (px0 < sx0)
        px0 = sx0;
      if (py0 < sy0)
        py0 = sy0;
      if (px1 > sx1)
        px1 = sx1;
      if (py1 > sy1)
        py1 = sy1;
      const int as = (int)(cs >> 24);
      int pass = 1;
      if (ate)
        switch (atst) {
        case 0:
          pass = 0;
          break;
        case 1:
          pass = 1;
          break;
        case 2:
          pass = as < aref;
          break;
        case 3:
          pass = as <= aref;
          break;
        case 4:
          pass = as == aref;
          break;
        case 5:
          pass = as >= aref;
          break;
        case 6:
          pass = as > aref;
          break;
        default:
          pass = as != aref;
          break;
        }
      if (!pass && (afail == 0 || afail == 2))
        continue;
      const uint32_t keep_alpha = (!pass && afail == 3) ? 0xFF000000u : 0u;
      for (uint32_t c = 0; c < nc; c++) {
        const int x = (int)(cand[c] & 0xFFFFu), y = (int)(cand[c] >> 16);
        if (x < px0 || x > px1 || y < py0 || y > py1)
          continue;
        const uint32_t a = gsl_addr(GSL_CT32, fbp, fbw, (uint32_t)x, (uint32_t)y), page = (a >> 13) & 511u,
                       w = (a & 8191u) >> 2;
        uint32_t cd = 0, useq = 0;
        const int up = g_dg.blk[(a >> 8) & 16383u].s[0]
                           ? dg_read_px_seq(fbp, fbw, fpsm, (uint32_t)x, (uint32_t)y, &cd, &useq)
                           : 0;
        DgOvlPage* P = g_ovl[page];
        if (P && P->seq[w] && P->seq[w] > useq)
          cd = P->val[w];
        else if (!up)
          cd = 0;
        if (date && (int)(cd >> 31) != datm)
          continue;
        const uint32_t m = fbmsk | keep_alpha,
                       v = (ovl_blend(cs, cd, alpha, abe, colclamp, pabe, fba) & ~m) | (cd & m);
        P->val[w] = v;
        P->seq[w] = seq;
        g_ovl_px++;
        g_ovl_gen[page]++;
      }
    }
  }

  // Finalize a primitive batch before a register change, transfer or field boundary.
  void flush_draw(Ps2Gs* g) {
    if (!g->nvtx)
      return;
    dg_comp_flush(g);
    if (g->st_dirty || !g->last_state_id) {
      g->st.id = ++g->ids;
      rec_add(g, NGS_STATE, 0, &g->st, sizeof g->st);
      g->ext.state_id = g->st.id;
      rec_add(g, NGS_STATE_EXT, 0, &g->ext, sizeof g->ext);
      g->last_state_id = g->st.id;
      g->st_dirty = 0;
    }
    uint32_t ctx = (g->batch_prim >> 9) & 1u;
    if (!(g->st.prmodecont & 1u))
      ctx = (g->st.prmode >> 9) & 1u;
    uint64_t fr = ctx ? g->st.frame_2 : g->st.frame_1, zb = ctx ? g->st.zbuf_2 : g->st.zbuf_1;
    if (fr != g->last_target_key[0] || zb != g->last_target_key[1] || !g->last_target_key_id) {
      NimbusGsTarget tg;
      memset(&tg, 0, sizeof tg);
      tg.id = ++g->ids;
      tg.fbp_block = (uint32_t)((fr & 0x1FF) * 32);
      tg.fbw = (uint32_t)(((fr >> 16) & 0x3F) * 64);
      tg.fb_psm = (uint32_t)((fr >> 24) & 0x3F);
      tg.fbmsk = (uint32_t)(fr >> 32);
      tg.zbp_block = (uint32_t)((zb & 0x1FF) * 32);
      tg.z_psm = (uint32_t)(((zb >> 24) & 0xF) | 0x30);
      tg.zmsk = (uint32_t)((zb >> 32) & 1);
      rec_add(g, NGS_TARGET, 0, &tg, sizeof tg);
      g->last_target_key[0] = fr;
      g->last_target_key[1] = zb;
      g->last_target_key_id = tg.id;
    }
    uint32_t prm = (g->st.prmodecont & 1u) ? g->batch_prim : g->st.prmode;
    uint32_t tex = NIMBUS_GS_NONE;
    if ((prm >> 4) & 1u) {
      if (!g->ctx_tex_id[ctx]) {
        emit_texture(g, ctx ? g->st.tex0_2 : g->st.tex0_1, NIMBUS_GS_NONE);
        g->ctx_tex_id[ctx] = g->last_tex_id;
        mg_tk_note(ctx);
      }
      tex = g->ctx_tex_id[ctx];
    }
    if (tex != NIMBUS_GS_NONE) {
      dg_texsrc(g, ctx, tex, (int)((prm >> 8) & 1u));
      if (g_vt[ctx].pending && g_vt[ctx].vid == tex) {
        if (!g_vt[ctx].has_src)
          ts_materialize(g, ctx);
        else
          tex = g_vt[ctx].alias;
      }
    }
    NimbusGsDraw d;
    memset(&d, 0, sizeof d);
    d.state_id = g->last_state_id;
    d.target_id = g->last_target_key_id;
    d.texture_id = tex;
    {
      uint32_t pt = g->batch_prim & 7u;
      d.prim_type = (uint8_t)(pt == 6 ? 6 : pt <= 2 ? 0 : 3);
    }
    d.context = (uint8_t)ctx;
    d.path = (uint8_t)g->batch_path;
    d.flags = (uint8_t)((prm >> 3) & 0xFF);
    d.prim_reg = g->batch_prim | (prm & 0x7F8u);
    d.vertex_count = g->nvtx;
    d.vtx_bytes = g->nvtx * (uint32_t)sizeof(NimbusGsVertex);
    const uint64_t mg_test = ctx ? g->st.test_2 : g->st.test_1;
    const uint32_t mg_atst = (uint32_t)((mg_test >> 1) & 7u);
    const int mg_split = (mg_test & 1u) && mg_atst != 0u && mg_atst != 1u && ((mg_test >> 12) & 3u) != 0u;
    const int mg_ok =
        (features & Feature_MERGE) && !mg_split && !(tex != NIMBUS_GS_NONE && g_ts_kind[ctx] == NGS_SRC_TARGET);
    if (!mg_ok || !mg_join(g, &d, fr)) {
      d.vtx_blob_off = blob_add(g, g->vtx, d.vtx_bytes);
      const uint32_t ro = g->rec_bytes;
      rec_add(g, NGS_DRAW, 0, &d, sizeof d);
      if (mg_ok)
        mg_note(g, &d, ro, ctx, prm, fr);
      else
        g_mg.ok = 0;
    }
    if (features & Feature_CLUT_DRAW)
      dg_ovl_draw(g, ctx, prm);
    {
      NimbusGsTarget tgm;
      tgm.fbp_block = (uint32_t)((fr & 0x1FF) * 32);
      tgm.fbw = (uint32_t)(((fr >> 16) & 0x3F) * 64);
      tgm.fb_psm = (uint32_t)((fr >> 24) & 0x3F);
      tgm.fbmsk = (uint32_t)(fr >> 32);
      tgm.zbp_block = (uint32_t)((zb & 0x1FF) * 32);
      tgm.z_psm = (uint32_t)(((zb >> 24) & 0xF) | 0x30);
      tgm.zmsk = (uint32_t)((zb >> 32) & 1);
      dg_mark_draw(g, ctx, &tgm);
    }
    g->nvtx = 0;
    g->draws++;
  }
  void state_write(Ps2Gs* g, uint64_t* slot, uint64_t v) {
    if (*slot != v) {
      flush_draw(g);
      *slot = v;
      g->st_dirty = 1;
    }
  }
  void state_write32(Ps2Gs* g, uint32_t* slot, uint32_t v) {
    if (*slot != v) {
      flush_draw(g);
      *slot = v;
      g->st_dirty = 1;
    }
  }

  // Produce the same 88-byte vertices the GS renderer consumes.
  NimbusGsVertex* vtx_room(Ps2Gs* g, uint32_t n) {
    g->vtx = (NimbusGsVertex*)grow(g->vtx, &g->cap_vtx, (uint64_t(g->nvtx) + n) * sizeof(NimbusGsVertex));
    NimbusGsVertex* o = &g->vtx[g->nvtx];
    g->nvtx += n;
    g->verts_out += n;
    memset(o, 0, n * sizeof *o);
    return o;
  }
  void zscale(Ps2Gs* g, uint32_t ctx, float* dscale, float* zmax) {
    uint64_t zb = ctx ? g->st.zbuf_2 : g->st.zbuf_1;
    uint32_t zpsm = (uint32_t)(((zb >> 24) & 0xF) | 0x30);
    *zmax = zpsm == 0x30 ? 4294967295.0f : zpsm == 0x31 ? 16777215.0f : 65535.0f;
    *dscale = zpsm == 0x30 ? 1.0f / 4294967296.0f : 1.0f / 16777216.0f;
  }
  float zdepth(float z, float dscale, float zmax) {
    z = z < 0.0f ? 0.0f : z;
    z = floorf(z);
    if (z > zmax)
      z = zmax;
    return z * dscale;
  }
  void begin_batch(Ps2Gs* g, uint32_t path) {
    if (g->nvtx && g->batch_path != path)
      flush_draw(g);
    if (!g->nvtx) {
      g->batch_prim = g->prim;
      g->batch_path = path;
    }
  }
  void emit_tri(Ps2Gs* g, uint32_t ctx, const RawV* a, const RawV* b, const RawV* c) {
    float ds, zm;
    zscale(g, ctx, &ds, &zm);
    NimbusGsVertex* o = vtx_room(g, 3);
    const RawV* in[3] = {a, b, c};
    for (int i = 0; i < 3; i++) {
      o[i].pos[0] = in[i]->x;
      o[i].pos[1] = in[i]->y;
      o[i].pos[2] = zdepth(in[i]->z, ds, zm);
      o[i].pos[3] = 0.0f;
      o[i].stqf[0] = in[i]->s;
      o[i].stqf[1] = in[i]->t;
      o[i].stqf[2] = in[i]->q;
      o[i].stqf[3] = (float)in[i]->fog;
      o[i].col = in[i]->rgba;
      o[i].fcol = c->rgba;
      o[i].sp2[3] = in[i]->z;
    }
  }
  void emit_quad6(Ps2Gs* g, float x0, float y0, float x1, float y1, const NimbusGsVertex* proto) {
    NimbusGsVertex* o = vtx_room(g, 6);
    const float xs[6] = {x0, x1, x0, x1, x1, x0}, ys[6] = {y0, y0, y1, y0, y1, y1};
    for (int i = 0; i < 6; i++) {
      o[i] = *proto;
      o[i].pos[0] = xs[i];
      o[i].pos[1] = ys[i];
    }
  }
  void emit_sprite(Ps2Gs* g, uint32_t ctx, const RawV* a, const RawV* b) {
    int64_t x0 = a->xr, x1 = b->xr, y0 = a->yr, y1 = b->yr;
    int64_t lx = x0 < x1 ? x0 : x1, hx = x0 < x1 ? x1 : x0, ly = y0 < y1 ? y0 : y1, hy = y0 < y1 ? y1 : y0;
    if (lx == hx || ly == hy)
      return;
    float ds, zm;
    zscale(g, ctx, &ds, &zm);
    NimbusGsVertex o;
    memset(&o, 0, sizeof o);
    o.pos[2] = zdepth(b->z, ds, zm);
    o.pos[3] = 1.0f;
    o.fcol = b->rgba;
    o.col = b->rgba;
    o.sp0[0] = (float)x0;
    o.sp0[1] = (float)y0;
    o.sp0[2] = (float)x1;
    o.sp0[3] = (float)y1;
    o.sp1[0] = a->s;
    o.sp1[1] = a->t;
    o.sp1[2] = b->s;
    o.sp1[3] = b->t;
    o.sp2[0] = a->q;
    o.sp2[1] = b->q;
    o.sp2[2] = (float)b->fog;
    o.sp2[3] = b->z;
    o.stqf[0] = b->s;
    o.stqf[1] = b->t;
    o.stqf[2] = b->q;
    o.stqf[3] = (float)b->fog;
    emit_quad6(g, (float)lx / 16.0f, (float)ly / 16.0f, (float)hx / 16.0f, (float)hy / 16.0f, &o);
  }
  void emit_pixel(Ps2Gs* g, float ds, float zm, int32_t px, int32_t py, double z, uint32_t col, double s,
                  double t, double q, double fog) {
    if (px < -64 || py < -64 || px > 2112 || py > 2112)
      return;
    NimbusGsVertex o;
    memset(&o, 0, sizeof o);
    o.pos[2] = zdepth((float)z, ds, zm);
    o.pos[3] = 2.0f;
    o.fcol = col;
    o.col = col;
    o.sp1[0] = (float)s;
    o.sp1[1] = (float)t;
    o.sp2[0] = (float)q;
    o.sp2[2] = (float)fog;
    o.sp2[3] = (float)z;
    o.stqf[0] = (float)s;
    o.stqf[1] = (float)t;
    o.stqf[2] = (float)q;
    o.stqf[3] = (float)fog;
    emit_quad6(g, (float)px - 0.5f, (float)py - 0.5f, (float)px + 0.5f, (float)py + 0.5f, &o);
  }
  int clamp255i(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }
  void emit_line(Ps2Gs* g, uint32_t ctx, int iip, const RawV* a, const RawV* b) {
    float ds, zm;
    zscale(g, ctx, &ds, &zm);
    double dx = (double)b->x - a->x, dy = (double)b->y - a->y;
    int n = (int)fmax(fabs(dx), fabs(dy));
    if (n < 1)
      n = 1;
    if (n > 2048)
      return;
    for (int i = 0; i < n; i++) {
      double f = (double)i / n;
      uint32_t col = b->rgba;
      if (iip) {
        int o[4];
        for (int k = 0; k < 4; k++) {
          int ca = (int)((a->rgba >> (8 * k)) & 255), cb = (int)((b->rgba >> (8 * k)) & 255);
          o[k] = clamp255i((int)(ca + (cb - ca) * f));
        }
        col = (uint32_t)o[0] | ((uint32_t)o[1] << 8) | ((uint32_t)o[2] << 16) | ((uint32_t)o[3] << 24);
      }
      emit_pixel(g, ds, zm, (int32_t)floor(a->x + dx * f + 0.5), (int32_t)floor(a->y + dy * f + 0.5),
                 a->z + ((double)b->z - a->z) * f, col, a->s + (b->s - a->s) * f, a->t + (b->t - a->t) * f,
                 a->q + (b->q - a->q) * f, a->fog + ((double)b->fog - a->fog) * f);
    }
  }

  // ADC vertices advance the primitive window without kicking a primitive.
  void add_vertex(Ps2Gs* g, uint64_t v, int has_f, int adc, uint32_t path) {
    begin_batch(g, path);
    uint32_t ctx = cur_ctx(g);
    uint64_t off = ctx ? g->st.xyoffset_2 : g->st.xyoffset_1;
    RawV r;
    r.xr = (int32_t)(v & 0xFFFF) - (int32_t)(off & 0xFFFF);
    r.yr = (int32_t)((v >> 16) & 0xFFFF) - (int32_t)((off >> 32) & 0xFFFF);
    r.x = (float)r.xr / 16.0f;
    r.y = (float)r.yr / 16.0f;
    if (has_f) {
      r.z = (float)((v >> 32) & 0xFFFFFF);
      r.fog = (uint16_t)((v >> 56) & 0xFF);
    } else {
      r.z = (float)(uint32_t)(v >> 32);
      r.fog = g->fog;
    }
    r.s = g->s;
    r.t = g->t;
    r.q = g->q;
    r.rgba = g->rgba;
    uint32_t prim = g->batch_prim & 7u;
    RawV* Q = g->vq;
    if (g->vq_n < 3)
      Q[g->vq_n++] = r;
    else if (prim == 5) {
      Q[1] = Q[2];
      Q[2] = r;
    } else {
      Q[0] = Q[1];
      Q[1] = Q[2];
      Q[2] = r;
    }
    int iip = (int)(((g->st.prmodecont & 1u) ? g->batch_prim : g->st.prmode) >> 3) & 1;
    switch (prim) {
    case 0:
      if (!adc) {
        float ds, zm;
        zscale(g, ctx, &ds, &zm);
        emit_pixel(g, ds, zm, (int32_t)floorf(r.x + 0.5f), (int32_t)floorf(r.y + 0.5f), r.z, r.rgba, r.s, r.t,
                   r.q, r.fog);
      }
      g->vq_n = 0;
      break;
    case 1:
      if (g->vq_n >= 2) {
        if (!adc)
          emit_line(g, ctx, iip, &Q[g->vq_n - 2], &Q[g->vq_n - 1]);
        g->vq_n = 0;
      }
      break;
    case 2:
      if (g->vq_n >= 2 && !adc)
        emit_line(g, ctx, iip, &Q[g->vq_n - 2], &Q[g->vq_n - 1]);
      break;
    case 3:
      if (g->vq_n >= 3) {
        if (!adc)
          emit_tri(g, ctx, &Q[0], &Q[1], &Q[2]);
        g->vq_n = 0;
      }
      break;
    case 4:
    case 5:
      if (g->vq_n >= 3 && !adc)
        emit_tri(g, ctx, &Q[0], &Q[1], &Q[2]);
      break;
    case 6:
      if (g->vq_n >= 2) {
        if (!adc)
          emit_sprite(g, ctx, &Q[g->vq_n - 2], &Q[g->vq_n - 1]);
        g->vq_n = 0;
      }
      break;
    default:
      break;
    }
  }

  // GS register dispatch. Unmapped addresses have no effect.
  int gs_register(uint32_t r) {
    switch (r) {
    case 0x00:
    case 0x01:
    case 0x02:
    case 0x03:
    case 0x04:
    case 0x05:
    case 0x06:
    case 0x07:
    case 0x08:
    case 0x09:
    case 0x0A:
    case 0x0C:
    case 0x0D:
    case 0x14:
    case 0x15:
    case 0x16:
    case 0x17:
    case 0x18:
    case 0x19:
    case 0x1A:
    case 0x1B:
    case 0x1C:
    case 0x22:
    case 0x34:
    case 0x35:
    case 0x36:
    case 0x37:
    case 0x3B:
    case 0x3D:
    case 0x3F:
    case 0x40:
    case 0x41:
    case 0x42:
    case 0x43:
    case 0x44:
    case 0x45:
    case 0x46:
    case 0x47:
    case 0x48:
    case 0x49:
    case 0x4A:
    case 0x4B:
    case 0x4C:
    case 0x4D:
    case 0x4E:
    case 0x4F:
    case 0x50:
    case 0x51:
    case 0x52:
    case 0x53:
    case 0x54:
    case 0x60:
    case 0x61:
    case 0x62:
      return 1;
    default:
      return 0;
    }
  }
  void gs_reg(Ps2Gs* g, uint32_t r, uint64_t v, uint32_t path) {
    switch (r) {
    case 0x00:
      flush_draw(g);
      g->prim = (uint32_t)(v & 0x7FF);
      g->vq_n = 0;
      break;
    case 0x01:
      g->rgba = (uint32_t)v;
      g->q_bits = (uint32_t)(v >> 32);
      memcpy(&g->q, &g->q_bits, 4);
      break;
    case 0x02: {
      uint32_t a = (uint32_t)v, b = (uint32_t)(v >> 32);
      memcpy(&g->s, &a, 4);
      memcpy(&g->t, &b, 4);
      break;
    }
    case 0x03:
      g->s = (float)(v & 0x3FFF) / 16.0f;
      g->t = (float)((v >> 16) & 0x3FFF) / 16.0f;
      break;
    case 0x04:
      add_vertex(g, v, 1, 0, path);
      break;
    case 0x05:
      add_vertex(g, v, 0, 0, path);
      break;
    case 0x0C:
      add_vertex(g, v, 1, 1, path);
      break;
    case 0x0D:
      add_vertex(g, v, 0, 1, path);
      break;
    case 0x06:
      state_write(g, &g->st.tex0_1, v);
      emit_texture(g, v, NIMBUS_GS_NONE);
      g->ctx_tex_id[0] = g->last_tex_id;
      mg_tk_note(0);
      break;
    case 0x07:
      state_write(g, &g->st.tex0_2, v);
      emit_texture(g, v, NIMBUS_GS_NONE);
      g->ctx_tex_id[1] = g->last_tex_id;
      mg_tk_note(1);
      break;
    case 0x08:
      state_write(g, &g->st.clamp_1, v);
      break;
    case 0x09:
      state_write(g, &g->st.clamp_2, v);
      break;
    case 0x0A:
      g->fog = (uint16_t)((v >> 56) & 0xFF);
      break;
    case 0x0F:
      break;
    case 0x14:
      state_write(g, &g->st.tex1_1, v);
      break;
    case 0x15:
      state_write(g, &g->st.tex1_2, v);
      break;
    case 0x16: {
      uint64_t t = (g->st.tex0_1 & ~(0xFFFFFFFull << 37)) | (v & (0xFFFFFFFull << 37));
      state_write(g, &g->st.tex0_1, t);
      emit_texture(g, t, NIMBUS_GS_NONE);
      g->ctx_tex_id[0] = g->last_tex_id;
      mg_tk_note(0);
      break;
    }
    case 0x17: {
      uint64_t t = (g->st.tex0_2 & ~(0xFFFFFFFull << 37)) | (v & (0xFFFFFFFull << 37));
      state_write(g, &g->st.tex0_2, t);
      emit_texture(g, t, NIMBUS_GS_NONE);
      g->ctx_tex_id[1] = g->last_tex_id;
      mg_tk_note(1);
      break;
    }
    case 0x18:
      state_write(g, &g->st.xyoffset_1, v);
      break;
    case 0x19:
      state_write(g, &g->st.xyoffset_2, v);
      break;
    case 0x1A:
      state_write32(g, &g->st.prmodecont, (uint32_t)(v & 1));
      break;
    case 0x1B:
      state_write32(g, &g->st.prmode, (uint32_t)(v & 0x7FF));
      break;
    case 0x1C:
      state_write(g, &g->ext.texclut, v);
      break;
    case 0x22:
      state_write(g, &g->ext.scanmsk, v);
      break;
    case 0x34:
      state_write(g, &g->st.miptbp1_1, v);
      break;
    case 0x35:
      state_write(g, &g->ext.miptbp1_2, v);
      break;
    case 0x36:
      state_write(g, &g->st.miptbp2_1, v);
      break;
    case 0x37:
      state_write(g, &g->ext.miptbp2_2, v);
      break;
    case 0x3B: {
      uint64_t cur = ((uint64_t)g->st.texa_hi << 32) | g->st.texa_lo;
      if (cur != v) {
        flush_draw(g);
        g->st.texa_lo = (uint32_t)v;
        g->st.texa_hi = (uint32_t)(v >> 32);
        g->st_dirty = 1;
      }
      break;
    }
    case 0x3D:
      state_write(g, &g->st.fogcol, v);
      break;
    case 0x3F:
      flush_draw(g);
      g->st.texflush = v;
      break;
    case 0x40:
      state_write(g, &g->st.scissor_1, v);
      break;
    case 0x41:
      state_write(g, &g->st.scissor_2, v);
      break;
    case 0x42:
      state_write(g, &g->st.alpha_1, v);
      break;
    case 0x43:
      state_write(g, &g->st.alpha_2, v);
      break;
    case 0x44: {
      uint32_t lo = (uint32_t)v, hi = (uint32_t)(v >> 32);
      state_write32(g, &g->st.dimx_lo, lo);
      state_write32(g, &g->st.dimx_hi, hi);
      break;
    }
    case 0x45:
      state_write32(g, &g->st.dthe, (uint32_t)(v & 1));
      break;
    case 0x46:
      state_write32(g, &g->st.colclamp, (uint32_t)(v & 1));
      break;
    case 0x47:
      state_write(g, &g->st.test_1, v);
      break;
    case 0x48:
      state_write(g, &g->st.test_2, v);
      break;
    case 0x49:
      state_write32(g, &g->st.pabe, (uint32_t)(v & 1));
      break;
    case 0x4A:
      state_write32(g, &g->st.fba_1, (uint32_t)(v & 1));
      break;
    case 0x4B:
      state_write32(g, &g->st.fba_2, (uint32_t)(v & 1));
      break;
    case 0x4C:
      state_write(g, &g->st.frame_1, v);
      break;
    case 0x4D:
      state_write(g, &g->st.frame_2, v);
      break;
    case 0x4E:
      state_write(g, &g->st.zbuf_1, v);
      break;
    case 0x4F:
      state_write(g, &g->st.zbuf_2, v);
      break;
    case 0x50:
      flush_draw(g);
      g->bitbltbuf = v;
      break;
    case 0x51:
      flush_draw(g);
      g->trxpos = v;
      break;
    case 0x52:
      flush_draw(g);
      g->trxreg = v;
      break;
    case 0x53: {
      flush_draw(g);
      g->trxdir = v & 3;
      dg_finish_upload(g);
      if (g->trxdir != 0)
        dg_comp_flush(g);
      if (g->trxdir == 1 || g->trxdir == 2)
        local_transfer(g);
      if (g->trxdir == 0) {
        g->trx_active = 1;
        g->transfers++;
        dg_begin_upload(g);
      }
      break;
    }
    case 0x54:
      if (!g_dg.pend.active)
        throw std::runtime_error("HWREG without an active GS transfer.");
      image_bytes(g, reinterpret_cast<const uint8_t*>(&v), 8);
      break;
    case 0x60:
    case 0x61:
    case 0x62:
      break;
    case 0x7F:
      break;
    case 0xEE:
      break;
    default:
      if (!gs_register(r))
        break;
      throw std::runtime_error("Unsupported GS register.");
    }
    if (r == 0x61)
      events |= 2;
    if (r == 0x60)
      events |= 1;
  }

  // Each input path keeps a separate GIFtag and register cursor across calls.
  void gif_feed(uint32_t pathno, const uint8_t* q, uint32_t nqw) {
    Ps2Gs* g = &core;
    GifPath* p = &g->path[pathno];
    uint32_t i = 0;
    while (i < nqw) {
      if (!p->active) {
        memcpy(p->tag, q + 16 * i, 16);
        i++;
        p->nloop = (uint32_t)(p->tag[0] & 0x7FFF);
        p->eop = (uint32_t)((p->tag[0] >> 15) & 1);
        uint32_t pre = (uint32_t)((p->tag[0] >> 46) & 1), prim = (uint32_t)((p->tag[0] >> 47) & 0x7FF);
        p->flg = (uint32_t)((p->tag[0] >> 58) & 3);
        p->nreg = (uint32_t)((p->tag[0] >> 60) & 0xF);
        if (!p->nreg)
          p->nreg = 16;
        p->regs = p->tag[1];
        p->reg_idx = 0;
        p->img_first = 1;
        if (pre && p->flg == 0)
          gs_reg(g, 0x00, prim, pathno);
        if (p->nloop)
          p->active = 1;
        continue;
      }
      if (p->flg == 0) {
        uint64_t lo, hi;
        memcpy(&lo, q + 16 * i, 8);
        memcpy(&hi, q + 16 * i + 8, 8);
        i++;
        uint32_t rd = (uint32_t)((p->regs >> (4 * p->reg_idx)) & 0xF);
        uint32_t w[4];
        memcpy(w, &lo, 8);
        memcpy(w + 2, &hi, 8);
        switch (rd) {
        case 0x0:
          gs_reg(g, 0x00, lo, pathno);
          break;
        case 0x1:
          g->rgba = (w[0] & 0xFF) | ((w[1] & 0xFF) << 8) | ((w[2] & 0xFF) << 16) | ((w[3] & 0xFF) << 24);
          memcpy(&g->q, &g->q_bits, 4);
          break;
        case 0x2:
          memcpy(&g->s, &w[0], 4);
          memcpy(&g->t, &w[1], 4);
          memcpy(&g->q, &w[2], 4);
          g->q_bits = w[2];
          break;
        case 0x3:
          g->s = (float)(w[0] & 0x3FFF) / 16.0f;
          g->t = (float)(w[1] & 0x3FFF) / 16.0f;
          break;
        case 0x4: {
          uint64_t v = (uint64_t)(w[0] & 0xFFFF) | ((uint64_t)(w[1] & 0xFFFF) << 16) |
                       ((uint64_t)((w[2] >> 4) & 0xFFFFFF) << 32) | ((uint64_t)((w[3] >> 4) & 0xFF) << 56);
          gs_reg(g, ((w[3] >> 15) & 1) ? 0x0C : 0x04, v, pathno);
          break;
        }
        case 0x5: {
          uint64_t v = (uint64_t)(w[0] & 0xFFFF) | ((uint64_t)(w[1] & 0xFFFF) << 16) | ((uint64_t)w[2] << 32);
          gs_reg(g, ((w[3] >> 15) & 1) ? 0x0D : 0x05, v, pathno);
          break;
        }
        case 0xA:
          g->fog = (uint16_t)((w[3] >> 4) & 0xFF);
          break;
        case 0xE:
          gs_reg(g, (uint32_t)(hi & 0xFF), lo, pathno);
          break;
        case 0xF:
          break;
        default:
          gs_reg(g, rd, lo, pathno);
          break;
        }
        if (++p->reg_idx >= p->nreg) {
          p->reg_idx = 0;
          if (--p->nloop == 0)
            p->active = 0;
        }
      } else if (p->flg == 1) {
        uint64_t v[2];
        memcpy(v, q + 16 * i, 16);
        i++;
        for (int h = 0; h < 2 && p->active; h++) {
          uint32_t rd = (uint32_t)((p->regs >> (4 * p->reg_idx)) & 0xF);
          if (rd != 0xF && rd != 0xE)
            gs_reg(g, rd, v[h], pathno);
          if (++p->reg_idx >= p->nreg) {
            p->reg_idx = 0;
            if (--p->nloop == 0)
              p->active = 0;
          }
          if (h == 0 && !p->active)
            break;
        }
      } else {
        uint32_t n = nqw - i < p->nloop ? nqw - i : p->nloop;
        image_bytes(g, q + 16 * i, n * 16u);
        p->img_first = 0;
        i += n;
        p->nloop -= n;
        if (!p->nloop)
          p->active = 0;
      }
    }
  }
  void prime() {
    static std::once_flag initialized;
    std::call_once(initialized, [] { gsl_init(); });
    core.q = 1.0f;
    core.q_bits = 0x3f800000u;
    g_dg.resend_all = 1;
  }

  ~Stream() {
    std::free(core.vtx);
    std::free(core.blob);
    std::free(core.rec);
    for (auto& up : g_dg.up)
      std::free(up.data);
    std::free(g_dg.pend.buf);
    std::free(g_dg.comp.buf);
    std::free(g_dg.comp.tmp);
    for (auto& packed : g_der)
      std::free(packed.data);
    for (auto* page : g_ovl)
      std::free(page);
    std::free(g_cmemo);
    std::free(g_clutc);
  }

  void begin(const EopPs2Display& state) {
    display = state;
    gs_priv[0] = state.pmode;
    gs_priv[2] = state.smode2;
    gs_priv[7] = state.dispfb1;
    gs_priv[8] = state.display1;
    gs_priv[9] = state.dispfb2;
    gs_priv[10] = state.display2;
    gs_priv[14] = state.bgcolor;
    active = true;
    events = 0;
  }

  // Never borrow memory from a writer. Accumulate at most one unfinished
  // quadword per path. Whole runs use the decoder's native little-endian order.
  void append(unsigned path, const uint8_t* bytes, size_t size) {
    unsigned& used = held[path];
    if (used) {
      unsigned n = static_cast<unsigned>(std::min<size_t>(size, 16 - used));
      std::memcpy(partial[path] + used, bytes, n);
      used += n;
      bytes += n;
      size -= n;
      if (used < 16)
        return;
      gif_feed(path, partial[path], 1);
      used = 0;
    }
    while (size >= 16) {
      const uint32_t count = static_cast<uint32_t>(std::min<size_t>(size / 16, 65536));
      gif_feed(path, bytes, count);
      bytes += 16u * count;
      size -= 16u * count;
    }
    if (size) {
      std::memcpy(partial[path], bytes, size);
      used = static_cast<unsigned>(size);
    }
  }

  const char* incomplete() const {
    for (unsigned i = 1; i <= 3; ++i) {
      if (held[i])
        return "The GIF stream ends inside a quadword. Feed the remaining bytes.";
      if (core.path[i].active)
        return "The GIF tag still expects payload. Feed the missing quadwords.";
    }
    if (g_dg.pend.active && g_dg.pend.got < g_dg.pend.need)
      return "The GS host upload is incomplete. Supply the remaining IMAGE or HWREG data.";
    return nullptr;
  }

  void finish() { finish_packet(sealed, false); }

  void finish_packet(std::vector<uint8_t>& output, bool hidden) {
    Ps2Gs* g = &core;
    flush_draw(g);
    dg_finish_upload(g);
    dg_comp_flush(g);
    if (g_dg.resend_all)
      dg_resend_front(g);
    if (!hidden) {
      NimbusGsDisplay2 d{};
      d.pmode = display.pmode;
      d.smode2 = display.smode2;
      d.dispfb1 = display.dispfb1;
      d.display1 = display.display1;
      d.dispfb2 = display.dispfb2;
      d.display2 = display.display2;
      d.bgcolor = display.bgcolor;
      d.target_id = NIMBUS_GS_NONE;
      rec_add(g, NGS_DISPLAY2, 0, &d, sizeof d);
    }
    const uint64_t records = (uint64_t(g->rec_bytes) + 15u) & ~uint64_t(15u);
    const uint64_t total = sizeof(NimbusGsFrameHeader) + uint64_t(g->blob_bytes) + records;
    if (total > UINT32_MAX)
      throw std::length_error("GS frame exceeds NGSF size.");
    NimbusGsFrameHeader h{};
    h.magic = NIMBUS_GS_FRAME_MAGIC;
    h.version = NIMBUS_GS_STREAM_VERSION_3;
    h.header_bytes = sizeof h;
    h.total_bytes = static_cast<uint32_t>(total);
    h.record_bytes = g->rec_bytes;
    h.blob_offset = sizeof h;
    h.blob_bytes = g->blob_bytes;
    h.record_count = g->rec_count;
    h.field = display.field;
    h.flags = hidden ? NGS_FRAME_HIDDEN : 0;
    h.frame_seq = ++g->frame_seq;
    h.display_target = NIMBUS_GS_NONE;
    h.unsupported = g->unsupported;
    if (h.unsupported)
      throw std::runtime_error("GS state cannot be represented by this stream.");
    // Keep the committed packet available while the next field is being built.
    output.resize(total);
    std::memcpy(output.data(), &h, sizeof h);
    if (h.blob_bytes)
      std::memcpy(output.data() + sizeof h, g->blob, h.blob_bytes);
    auto* records_out = output.data() + sizeof h + h.blob_bytes;
    std::memcpy(records_out, g->rec, h.record_bytes);
    std::memset(records_out + h.record_bytes, 0, records - h.record_bytes);
    g->rec_bytes = g->rec_count = g->blob_bytes = 0;
    g->last_state_id = g->last_target_key_id = g->unsupported = 0;
    g->ctx_tex_id[0] = g->ctx_tex_id[1] = 0;
    g_dg.sig_ok[0] = g_dg.sig_ok[1] = 0;
    g_dg.resend_all = 0;
    g_dg.clut_blob_ok = g_dg.clut_base_blob_ok = 0;
    g_tk.ok = g_mg.ok = 0;
    g_vt[0].pending = g_vt[1].pending = 0;
    if (!hidden) {
      ++g->frames;
      active = false;
    }
  }
};
} // namespace

struct EopPs2Producer {
  std::unique_ptr<Stream> stream;
  char error[240]{};
};
namespace {
int report(EopPs2Producer* p, const char* message) {
  if (p)
    std::snprintf(p->error, sizeof p->error, "%s", message);
  return eop_internal_error(message);
}
void clear_error(EopPs2Producer* p) {
  p->error[0] = 0;
  eop_internal_error(nullptr);
}
template <class Op> int run(EopPs2Producer* p, Op op) noexcept {
  if (!p)
    return report(nullptr, "A PS2 producer is required.");
  Stream& s = *p->stream;
  if (s.broken)
    return report(p, "Reset the PS2 producer after a decode failure.");
  try {
    op(s);
    clear_error(p);
    return 1;
  } catch (const std::exception& ex) {
    s.broken = true;
    return report(p, ex.what());
  } catch (...) {
    s.broken = true;
    return report(p, "PS2 GIF decoding failed.");
  }
}
} // namespace

extern "C" int eop_ps2_producer_reset(EopPs2Producer* p) {
  if (!p)
    return report(nullptr, "Reset requires a PS2 producer.");
  try {
    auto state = std::make_unique<Stream>();
    state->prime();
    if (p->stream) state->renderer = p->stream->renderer;
    p->stream = std::move(state);
    clear_error(p);
    return 1;
  } catch (...) {
    return report(p, "Could not allocate the PS2 GS state.");
  }
}

extern "C" EopPs2Producer* eop_ps2_producer_open() {
  auto p = std::unique_ptr<EopPs2Producer>(new (std::nothrow) EopPs2Producer);
  if (!p) {
    report(nullptr, "Could not allocate the PS2 producer.");
    return nullptr;
  }
  return eop_ps2_producer_reset(p.get()) ? p.release() : nullptr;
}
extern "C" void eop_ps2_producer_close(EopPs2Producer* p) {
  delete p;
  eop_internal_error(nullptr);
}
extern "C" int eop_ps2_producer_attach(EopPs2Producer* p, EopContext* ctx) {
  if (!p) return report(nullptr, "Attach requires a PS2 producer.");
  if (p->stream->active || p->stream->core.frame_seq)
    return report(p, "Attach before the first GS field or after reset.");
  try {
    auto weak = eop::gs_connection(ctx);
    if (ctx && weak.expired()) return report(p, "Attach requires a PS2 renderer.");
    p->stream->renderer = std::move(weak);
    clear_error(p);
    return 1;
  } catch (...) {
    return report(p, "Could not attach the PS2 renderer.");
  }
}

extern "C" int eop_ps2_producer_readback(EopPs2Producer* p, void* dst, size_t cap, size_t* bytes) {
  if (bytes) *bytes = 0;
  if (!p || !bytes) return report(p, "PS2 readback needs a producer and a byte count.");
  const auto& data = p->stream->download;
  if (data.empty()) return report(p, "No completed local-to-host transfer.");
  *bytes = data.size();
  if (dst && cap) {
    if (cap < data.size()) return report(p, "PS2 readback buffer is too small.");
    std::memcpy(dst, data.data(), data.size());
  }
  clear_error(p);
  return 1;
}

extern "C" int eop_ps2_producer_begin(EopPs2Producer* p, const EopPs2Display* d) {
  if (!p || !d)
    return report(p, "A PS2 producer and display registers are required.");
  if (p->stream->active)
    return report(p, "Finish the open GS field or reset the producer.");
  return run(p, [&](Stream& s) { s.begin(*d); });
}
extern "C" int eop_ps2_producer_feed(EopPs2Producer* p, unsigned path, const void* data, size_t size) {
  if (!p || !p->stream->active)
    return report(p, "Begin a PS2 field before feeding a GIF path.");
  if (path < 1 || path > 3)
    return report(p, "GIF paths are numbered 1 through 3.");
  if (!data || !size)
    return report(p, "GIF input is empty.");
  return run(p, [&](Stream& s) { s.append(path, static_cast<const uint8_t*>(data), size); });
}
extern "C" const void* eop_ps2_producer_finish(EopPs2Producer* p, size_t* size) {
  if (size)
    *size = 0;
  if (!p || !p->stream->active || !size) {
    report(p, "Finish requires an open GS field and a byte count.");
    return nullptr;
  }
  if (const char* why = p->stream->incomplete()) {
    report(p, why);
    return nullptr;
  }
  if (!run(p, [](Stream& s) { s.finish(); }))
    return nullptr;
  *size = p->stream->sealed.size();
  return p->stream->sealed.data();
}
extern "C" const char* eop_ps2_producer_last_error(const EopPs2Producer* p) {
  return p ? p->error : "No PS2 producer.";
}
