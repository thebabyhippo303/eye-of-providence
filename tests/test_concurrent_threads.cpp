// SPDX-License-Identifier: GPL-3.0-only
// Standalone CTest: two concurrent offscreen threads sharing one process and zero contexts across all four
// consoles (GC, PS2, PSP, GBA), with repeated open/produce/submit/wait/read/close lifecycles and thread-local
// eop_last_error() isolation checks. Builds all four console inputs in memory (zero external files, zero disk IO).
#include <providence/agb_frame.h>
#include <providence/eop.h>
#include <providence/gba_producer.h>
#include <providence/ps2_producer.h>
#include <providence/psp_producer.h>
#include "gx_test_fifo.hpp"
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace {

class Barrier {
  std::mutex m_;
  std::condition_variable cv_;
  unsigned total_, waiting_ = 0, gen_ = 0;
 public:
  explicit Barrier(unsigned n) : total_(n) {}
  void wait() {
    std::unique_lock<std::mutex> lk(m_);
    const unsigned g = gen_;
    if (++waiting_ == total_) {
      waiting_ = 0;
      ++gen_;
      cv_.notify_all();
    } else {
      cv_.wait(lk, [&] { return gen_ != g; });
    }
  }
};

uint64_t fnv1a(const uint8_t* p, size_t n) {
  uint64_t h = 0xCBF29CE484222325ULL;
  for (size_t i = 0; i < n; ++i) { h ^= p[i]; h *= 0x100000001B3ULL; }
  return h;
}

void wr16_le(uint8_t* p, uint16_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }
void wr32_le(uint8_t* p, uint32_t v) {
  p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24);
}
uint16_t bgr555(unsigned r, unsigned g, unsigned b) {
  return uint16_t((r & 31u) | ((g & 31u) << 5) | ((b & 31u) << 10));
}

std::vector<uint8_t> make_gc_field_packet(float y_orig) {
  GcFifo f;
  f.setup(240u, y_orig);
  f.set_untextured();
  f.quad_ndc(-1.f, 0.f, 1.f, 1.f, 0xE61E1EFFu);  // top red
  f.quad_ndc(-1.f, -1.f, 1.f, 0.f, 0x1E3CE6FFu); // bottom blue
  f.display_copy(240u);
  return f.seal();
}

std::vector<uint8_t> make_gc_palette_packet(uint16_t rgb565_entry1) {
  GcFifo f;
  f.ram_base = 0x00100000u;
  f.ram.assign(0x20000u, 0u);
  for (unsigned i = 0; i < 64u; ++i) f.ram[i] = 1u; // 8x8 CI8 all index 1
  f.ram[0x10000u + 2u] = uint8_t(rgb565_entry1 >> 8);
  f.ram[0x10000u + 3u] = uint8_t(rgb565_entry1 & 0xFFu);
  f.setup(480u, 342.f + 240.f);
  f.bp(0x64, ((f.ram_base + 0x10000u) >> 5) & 0xFFFFFFu);
  f.bp(0x65, 16u << 10);
  f.bp(0x98, 1u << 10); // RGB565 TLUT at TMEM 0
  f.cp(0x50, 0x2200); f.cp(0x60, 0x0001); f.cp(0x70, 0x16009u | (1u << 21) | (4u << 22));
  f.cp(0x80, 0); f.cp(0x90, 0);
  f.xf(0x001E, 12);
  for (unsigned i = 0; i < 12; ++i) f.f32((i % 5u == 0u) ? 1.f : 0.f);
  f.xf(0x1018, 2); f.be32(30u << 6); f.be32(0);
  f.xf(0x103F, 1); f.be32(1);
  f.xf(0x1040, 1); f.be32(5u << 7);
  f.bp(0x00, 0x11); f.bp(0x30, 7); f.bp(0x31, 7); f.bp(0x80, 0); f.bp(0x84, 0);
  f.bp(0x88, 7u | (7u << 10) | (9u << 20)); // 8x8 CI8
  f.bp(0x94, (f.ram_base >> 5) & 0xFFFFFFu);
  f.bp(0x28, 0x40); f.bp(0xC0, 0x08FFF8); f.bp(0xC1, 0x08FFC0);
  const float v[6][4] = {
      {-1.f, 1.f, 0.f, 0.f}, {1.f, 1.f, 1.f, 0.f}, {1.f, -1.f, 1.f, 1.f},
      {-1.f, 1.f, 0.f, 0.f}, {1.f, -1.f, 1.f, 1.f}, {-1.f, -1.f, 0.f, 1.f},
  };
  f.buf.push_back(0x90); f.buf.push_back(0); f.buf.push_back(6);
  for (unsigned i = 0; i < 6; ++i) {
    f.f32(v[i][0]); f.f32(v[i][1]); f.f32(-0.5f); f.be32(0xFFFFFFFFu); f.f32(v[i][2]); f.f32(v[i][3]);
  }
  f.display_copy(480u);
  return f.seal();
}

// ---- GBA in-memory cycle ----
bool run_gba_cycle(unsigned tid, unsigned scale, std::vector<uint8_t>& rgba) {
  std::vector<uint8_t> vram(EOP_AGB_VRAM_BYTES, 0u);
  uint8_t pal[EOP_AGB_PALETTE_BYTES]{}, oam[EOP_AGB_OAM_BYTES]{}, io[EOP_AGB_IO_BYTES]{};
  const uint16_t c_top = tid ? bgr555(31, 6, 4) : bgr555(4, 8, 18);
  const uint16_t c_bot = tid ? bgr555(4, 28, 12) : bgr555(2, 14, 22);
  const int er_t = tid ? 255 : 33, eg_t = tid ? 49 : 66, eb_t = tid ? 33 : 148;
  const int er_b = tid ? 33 : 16, eg_b = tid ? 230 : 115, eb_b = tid ? 99 : 181;
  for (unsigned y = 0; y < EOP_AGB_LINES; ++y)
    for (unsigned x = 0; x < EOP_AGB_WIDTH; ++x)
      wr16_le(&vram[(y * EOP_AGB_WIDTH + x) * 2u], (y < 80u) ? c_top : c_bot);
  wr16_le(io + 0x00, 0x0403u); wr16_le(io + 0x20, 0x0100u); wr16_le(io + 0x26, 0x0100u);

  EopGbaProducer* prod = eop_gba_producer_open();
  EopContext* ctx = eop_open("gba", scale);
  bool ok = (prod != nullptr && ctx != nullptr);
  if (ok) {
    eop_gba_producer_begin(prod);
    for (unsigned line = 0; line < EOP_AGB_LINES && ok; ++line) {
      wr16_le(io + 0x06, uint16_t(line));
      if (line == 80u) wr32_le(io + 0x2C, 80u << 8);
      ok = ok && eop_gba_producer_line(prod, line, vram.data(), pal, oam, io, line);
    }
    size_t nb = 0; unsigned spans = 0;
    const void* pkt = ok ? eop_gba_producer_finish(prod, &nb, &spans) : nullptr;
    unsigned w = 0, h = 0;
    ok = ok && pkt != nullptr && spans == 2u && eop_submit(ctx, pkt, nb) && eop_wait(ctx, 10000) &&
         eop_read_rgba8(ctx, rgba.data(), rgba.size(), &w, &h);
    if (ok) {
      const uint8_t* pt = &rgba[(size_t(40u * scale) * w + 120u * scale) * 4u];
      const uint8_t* pb = &rgba[(size_t(120u * scale) * w + 120u * scale) * 4u];
      ok = (w == 240u * scale && h == 160u * scale &&
            std::abs(int(pt[0]) - er_t) <= 2 && std::abs(int(pt[1]) - eg_t) <= 2 && std::abs(int(pt[2]) - eb_t) <= 2 &&
            std::abs(int(pb[0]) - er_b) <= 2 && std::abs(int(pb[1]) - eg_b) <= 2 && std::abs(int(pb[2]) - eb_b) <= 2);
    }
  }
  eop_close(ctx);
  eop_gba_producer_close(prod);
  return ok;
}

// ---- PSP in-memory raw GE cycle ----
struct PspGuest { uint8_t mem[0x10000]{}; };
int psp_read(void* u, uint32_t addr, void* dst, uint32_t n) {
  auto* g = static_cast<PspGuest*>(u);
  if (addr < 0x08800000u) return 0;
  uint32_t off = addr - 0x08800000u;
  if (off + n > sizeof g->mem) return 0;
  std::memcpy(dst, g->mem + off, n);
  return 1;
}
uint32_t ge_cmd(uint8_t op, uint32_t arg) { return (uint32_t(op) << 24) | (arg & 0x00FFFFFFu); }

bool run_psp_cycle(unsigned tid, unsigned scale, std::vector<uint8_t>& rgba) {
  PspGuest g{};
  struct Vtx { uint8_t r, g, b, a; float x, y, z; };
  const uint8_t br = tid ? 60u : 20u, bg = tid ? 20u : 40u, bb = tid ? 40u : 90u;
  const uint8_t tr = tid ? 235u : 40u, tg = tid ? 180u : 230u, tb = tid ? 30u : 80u;
  const Vtx qbg[6] = {
      {br, bg, bb, 255, 0.f, 0.f, 0.f}, {br, bg, bb, 255, 480.f, 0.f, 0.f}, {br, bg, bb, 255, 480.f, 272.f, 0.f},
      {br, bg, bb, 255, 0.f, 0.f, 0.f}, {br, bg, bb, 255, 480.f, 272.f, 0.f}, {br, bg, bb, 255, 0.f, 272.f, 0.f},
  };
  const Vtx tri[3] = {
      {tr, tg, tb, 255, 160.f, 60.f, 0.f}, {tr, tg, tb, 255, 340.f, 60.f, 0.f}, {tr, tg, tb, 255, 250.f, 220.f, 0.f},
  };
  std::memcpy(g.mem + 0x1000, qbg, sizeof qbg);
  std::memcpy(g.mem + 0x1200, tri, sizeof tri);
  uint32_t dl[16]{};
  unsigned n = 0;
  dl[n++] = ge_cmd(0x9Cu, 0u);
  dl[n++] = ge_cmd(0x9Du, (0x04u << 16) | 512u);
  dl[n++] = ge_cmd(0xD2u, 3u);
  dl[n++] = ge_cmd(0xD4u, 0u);
  dl[n++] = ge_cmd(0xD5u, (271u << 10) | 479u);
  dl[n++] = ge_cmd(0x4Cu, 0u);
  dl[n++] = ge_cmd(0x4Du, 0u);
  dl[n++] = ge_cmd(0x12u, (1u << 23) | (7u << 2) | (3u << 7));
  dl[n++] = ge_cmd(0x10u, 0x080000u);
  dl[n++] = ge_cmd(0x01u, 0x801000u);
  dl[n++] = ge_cmd(0x04u, (3u << 16) | 6u);
  const uint32_t stall = 0x08800000u + n * 4u;
  dl[n++] = ge_cmd(0x01u, 0x801200u);
  dl[n++] = ge_cmd(0x04u, (3u << 16) | 3u);
  dl[n++] = ge_cmd(0x0Fu, 1u);
  dl[n++] = ge_cmd(0x0Cu, 0u);
  std::memcpy(g.mem, dl, n * sizeof(uint32_t));

  EopPspMemory mem{&g, psp_read, nullptr};
  EopPspProducer* prod = eop_psp_producer_open(&mem, 0);
  EopContext* ctx = eop_open("psp", scale);
  bool ok = (prod != nullptr && ctx != nullptr);
  if (ok) {
    EopPspDisplay disp{0x04000000u, 512u, 3u, 1u, 1u};
    size_t nb = 0;
    ok = (eop_psp_producer_list(prod, 1u, 0x08800000u, stall) == EOP_PSP_STALLED &&
          eop_psp_producer_resume(prod, 0u) == EOP_PSP_DONE);
    const void* pkt = ok ? eop_psp_producer_finish(prod, &disp, &nb) : nullptr;
    unsigned w = 0, h = 0;
    ok = ok && pkt != nullptr && eop_submit(ctx, pkt, nb) && eop_wait(ctx, 10000) &&
         eop_read_rgba8(ctx, rgba.data(), rgba.size(), &w, &h);
    if (ok) {
      const uint8_t* pb = &rgba[(size_t(10u * scale) * w + 10u * scale) * 4u];
      const uint8_t* pt = &rgba[(size_t(120u * scale) * w + 250u * scale) * 4u];
      ok = (w == 480u * scale && h == 272u * scale &&
            pb[0] == br && pb[1] == bg && pb[2] == bb &&
            pt[0] == tr && pt[1] == tg && pt[2] == tb);
    }
  }
  eop_close(ctx);
  eop_psp_producer_close(prod);
  return ok;
}

// ---- PS2 in-memory raw GIF + attached RT TRXDIR=1 readback cycle ----
void put_qw(uint8_t* b, size_t& off, uint64_t lo, uint64_t hi) {
  for (unsigned i = 0; i < 8u; ++i) b[off++] = uint8_t(lo >> (8u * i));
  for (unsigned i = 0; i < 8u; ++i) b[off++] = uint8_t(hi >> (8u * i));
}
uint64_t ps2_rgbaq(uint8_t r, uint8_t g, uint8_t b) {
  return uint64_t(r) | (uint64_t(g) << 8) | (uint64_t(b) << 16) | (0x80ULL << 24) | (0x3F800000ULL << 32);
}
uint64_t ps2_xyz(unsigned x, unsigned y) {
  return (uint64_t(x << 4) & 0xFFFFu) | ((uint64_t(y << 4) & 0xFFFFu) << 16) | (0x00200000ULL << 32);
}

bool run_ps2_cycle(unsigned tid, unsigned scale, std::vector<uint8_t>& rgba) {
  uint8_t gif[512]{};
  size_t off = 0;
  const uint8_t br = tid ? 30u : 16u, bg = tid ? 18u : 24u, bb = tid ? 52u : 40u;
  const uint8_t rr = tid ? 225u : 45u, rg = tid ? 60u : 215u, rb = tid ? 185u : 110u;
  put_qw(gif, off, 19ULL | (1ULL << 15) | (1ULL << 60), 0x0EULL);
  put_qw(gif, off, 1ULL, 0x1AULL);
  put_qw(gif, off, 1ULL, 0x46ULL);
  put_qw(gif, off, 0x01670000027F0000ULL, 0x40ULL);
  put_qw(gif, off, 0x00000000000A0000ULL, 0x4CULL);
  put_qw(gif, off, 0x0000000000030000ULL, 0x47ULL);
  put_qw(gif, off, 0x0000000101000080ULL, 0x4EULL);
  put_qw(gif, off, 0ULL, 0x18ULL);
  put_qw(gif, off, 6ULL, 0x00ULL);
  put_qw(gif, off, ps2_rgbaq(br, bg, bb), 0x01ULL);
  put_qw(gif, off, ps2_xyz(0u, 0u), 0x05ULL);
  put_qw(gif, off, ps2_xyz(640u, 360u), 0x05ULL);
  put_qw(gif, off, 6ULL, 0x00ULL);
  put_qw(gif, off, ps2_rgbaq(rr, rg, rb), 0x01ULL);
  put_qw(gif, off, ps2_xyz(120u, 80u), 0x05ULL);
  put_qw(gif, off, ps2_xyz(280u, 220u), 0x05ULL);
  put_qw(gif, off, 10ULL << 16, 0x50ULL);
  put_qw(gif, off, 160ULL | (120ULL << 16), 0x51ULL);
  put_qw(gif, off, 8ULL | (8ULL << 32), 0x52ULL);
  put_qw(gif, off, 1ULL, 0x53ULL);

  EopPs2Display disp{};
  disp.pmode = 1ULL; disp.dispfb1 = 0x1400ULL; disp.display1 = 0x0016727F00000000ULL; disp.field = 1ULL;

  EopPs2Producer* prod = eop_ps2_producer_open();
  EopContext* ctx = eop_open("ps2", scale);
  bool ok = (prod != nullptr && ctx != nullptr && eop_ps2_producer_attach(prod, ctx));
  if (ok) {
    size_t rbsz = 0, nb = 0;
    uint8_t rbbuf[256]{};
    ok = eop_ps2_producer_begin(prod, &disp) && eop_ps2_producer_feed(prod, 2u, gif, off) &&
         eop_ps2_producer_readback(prod, rbbuf, sizeof rbbuf, &rbsz) == 1 && rbsz == sizeof rbbuf &&
         std::abs(int(rbbuf[0]) - int(rr)) <= 2 && std::abs(int(rbbuf[1]) - int(rg)) <= 2 &&
         std::abs(int(rbbuf[2]) - int(rb)) <= 2;
    const void* pkt = ok ? eop_ps2_producer_finish(prod, &nb) : nullptr;
    unsigned w = 0, h = 0;
    ok = ok && pkt != nullptr && eop_submit(ctx, pkt, nb) && eop_wait(ctx, 10000) &&
         eop_read_rgba8(ctx, rgba.data(), rgba.size(), &w, &h);
    if (ok) {
      const uint8_t* p = &rgba[(size_t(150u * scale) * w + 200u * scale) * 4u];
      ok = (w == 640u * scale && h == 360u * scale &&
            std::abs(int(p[0]) - int(rr)) <= 2 && std::abs(int(p[1]) - int(rg)) <= 2 &&
            std::abs(int(p[2]) - int(rb)) <= 2);
    }
  }
  eop_close(ctx);
  eop_ps2_producer_close(prod);
  return ok;
}

struct WorkerArgs {
  unsigned tid;
  const std::vector<uint8_t>* gc_field;
  const std::vector<uint8_t>* gc_pal;
  uint64_t exp_field_fnv;
  uint8_t exp_pal_rgb[3];
  Barrier* bar;
  int failures = 0;
};

bool run_gc_cycle(const WorkerArgs& a, std::vector<uint8_t>& rgba) {
  EopContext* ctx = eop_open("gc", 1);
  if (!ctx) return false;
  unsigned w = 0, h = 0;
  bool ok = eop_submit(ctx, a.gc_field->data(), a.gc_field->size()) && eop_wait(ctx, 10000) &&
            eop_read_rgba8(ctx, rgba.data(), rgba.size(), &w, &h) &&
            fnv1a(rgba.data(), size_t(w) * h * 4u) == a.exp_field_fnv;
  ok = ok && eop_submit(ctx, a.gc_pal->data(), a.gc_pal->size()) && eop_wait(ctx, 10000) &&
       eop_read_rgba8(ctx, rgba.data(), rgba.size(), &w, &h);
  if (ok) {
    const uint8_t* p = &rgba[(size_t(240u) * w + 320u) * 4u];
    ok = (p[0] == a.exp_pal_rgb[0] && p[1] == a.exp_pal_rgb[1] && p[2] == a.exp_pal_rgb[2]);
  }
  // Thread-local eop_last_error() check: intentional bad packet must fail on this thread only.
  const uint8_t junk[16]{};
  ok = ok && eop_submit(ctx, junk, sizeof junk) == 0 && eop_last_error()[0] != '\0';
  ok = ok && eop_submit(ctx, a.gc_field->data(), a.gc_field->size()) && eop_wait(ctx, 10000) &&
       eop_read_rgba8(ctx, rgba.data(), rgba.size(), &w, &h) &&
       fnv1a(rgba.data(), size_t(w) * h * 4u) == a.exp_field_fnv;
  eop_close(ctx);
  return ok;
}

void worker_main(WorkerArgs* a) {
  std::vector<uint8_t> rgba(1280u * 960u * 4u, 0u);
  const unsigned sc = a->tid ? 2u : 1u;

  // Phase 1: Cross-console opposite-order cycling (3 rounds x 4 consoles)
  a->bar->wait();
  for (unsigned r = 0; r < 3u; ++r) {
    if (a->tid == 0u) {
      if (!run_gc_cycle(*a, rgba))          { std::fprintf(stderr, "[T0 P1 r%u] GC FAIL\n", r);  ++a->failures; }
      if (!run_ps2_cycle(0, sc, rgba))      { std::fprintf(stderr, "[T0 P1 r%u] PS2 FAIL\n", r); ++a->failures; }
      if (!run_psp_cycle(0, sc, rgba))      { std::fprintf(stderr, "[T0 P1 r%u] PSP FAIL\n", r); ++a->failures; }
      if (!run_gba_cycle(0, sc, rgba))      { std::fprintf(stderr, "[T0 P1 r%u] GBA FAIL\n", r); ++a->failures; }
    } else {
      if (!run_gba_cycle(1, sc, rgba))      { std::fprintf(stderr, "[T1 P1 r%u] GBA FAIL\n", r); ++a->failures; }
      if (!run_gc_cycle(*a, rgba))          { std::fprintf(stderr, "[T1 P1 r%u] GC FAIL\n", r);  ++a->failures; }
      if (!run_psp_cycle(1, sc, rgba))      { std::fprintf(stderr, "[T1 P1 r%u] PSP FAIL\n", r); ++a->failures; }
      if (!run_ps2_cycle(1, sc, rgba))      { std::fprintf(stderr, "[T1 P1 r%u] PS2 FAIL\n", r); ++a->failures; }
    }
  }

  // Phase 2: Head-to-head same-console concurrent rounds
  a->bar->wait();
  for (unsigned r = 0; r < 2u; ++r)
    if (!run_gc_cycle(*a, rgba)) { std::fprintf(stderr, "[T%u P2 r%u] GC/GC FAIL\n", a->tid, r); ++a->failures; }
  a->bar->wait();
  for (unsigned r = 0; r < 2u; ++r)
    if (!run_ps2_cycle(a->tid, sc, rgba)) { std::fprintf(stderr, "[T%u P2 r%u] PS2/PS2 FAIL\n", a->tid, r); ++a->failures; }
  a->bar->wait();
  for (unsigned r = 0; r < 2u; ++r)
    if (!run_psp_cycle(a->tid, sc, rgba)) { std::fprintf(stderr, "[T%u P2 r%u] PSP/PSP FAIL\n", a->tid, r); ++a->failures; }
  a->bar->wait();
  for (unsigned r = 0; r < 2u; ++r)
    if (!run_gba_cycle(a->tid, sc, rgba)) { std::fprintf(stderr, "[T%u P2 r%u] GBA/GBA FAIL\n", a->tid, r); ++a->failures; }

  // Phase 3: Rapid concurrent open/close churn across consoles (8 cycles per thread)
  a->bar->wait();
  for (unsigned r = 0; r < 8u; ++r) {
    bool ok = false;
    switch ((r + a->tid) & 3u) {
      case 0u: ok = run_gc_cycle(*a, rgba); break;
      case 1u: ok = run_ps2_cycle(a->tid, 1u, rgba); break;
      case 2u: ok = run_psp_cycle(a->tid, 1u, rgba); break;
      case 3u: ok = run_gba_cycle(a->tid, 1u, rgba); break;
    }
    if (!ok) { std::fprintf(stderr, "[T%u P3 r%u] churn FAIL\n", a->tid, r); ++a->failures; }
  }
}

} // namespace

int main() {
  const auto f454 = make_gc_field_packet(454.f);
  const auto f455 = make_gc_field_packet(455.f);
  const auto pred = make_gc_palette_packet(0xF800u); // pure red
  const auto pblu = make_gc_palette_packet(0x001Fu); // pure blue

  uint64_t ref454 = 0, ref455 = 0;
  {
    std::vector<uint8_t> buf(640u * 480u * 4u, 0u);
    EopContext* c = eop_open("gc", 1);
    unsigned w = 0, h = 0;
    if (!c || !eop_submit(c, f454.data(), f454.size()) || !eop_wait(c, 10000) ||
        !eop_read_rgba8(c, buf.data(), buf.size(), &w, &h)) {
      std::fprintf(stderr, "GC baseline failed: %s\n", eop_last_error());
      eop_close(c);
      return 1;
    }
    ref454 = fnv1a(buf.data(), size_t(w) * h * 4u);
    if (!eop_submit(c, f455.data(), f455.size()) || !eop_wait(c, 10000) ||
        !eop_read_rgba8(c, buf.data(), buf.size(), &w, &h)) {
      std::fprintf(stderr, "GC baseline 455 failed: %s\n", eop_last_error());
      eop_close(c);
      return 1;
    }
    ref455 = fnv1a(buf.data(), size_t(w) * h * 4u);
    eop_close(c);
    if (ref454 == ref455) {
      std::fprintf(stderr, "GC baseline failed: yOrig=454 and yOrig=455 produced identical digests!\n");
      return 1;
    }
  }

  Barrier bar(2u);
  WorkerArgs a0{0u, &f454, &pred, ref454, {255u, 0u, 0u}, &bar, 0};
  WorkerArgs a1{1u, &f455, &pblu, ref455, {0u, 0u, 255u}, &bar, 0};

  std::thread t0(worker_main, &a0);
  std::thread t1(worker_main, &a1);
  t0.join();
  t1.join();

  const int total_fail = a0.failures + a1.failures;
  std::printf("eop_test_concurrent_threads (56 lifecycles, 4 consoles, 2 threads): T0_fail=%d T1_fail=%d -> %s\n",
              a0.failures, a1.failures, total_fail == 0 ? "PASS" : "FAIL");
  return total_fail ? 1 : 0;
}
