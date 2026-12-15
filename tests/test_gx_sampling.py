# SPDX-License-Identifier: GPL-3.0-only
"""Verify fixed-point, dynamic-matrix and nearest texture boundaries on the GX renderer.

Construct the test packets directly from registers, vertex data and texture
words. The independent expected values include both sides of each boundary.
"""
from __future__ import annotations

import ctypes as c
from fractions import Fraction
import sys
import struct
from typing import List, Tuple

WIDTH = 640
HEIGHT = 480
RAM_BASE = 0x00100000
EOP_GX_MAGIC = b"NGXFRM01"
EOP_GX_VERSION = 1

def rgb565(v: int) -> Tuple[int, int, int]:
    return (
        (((v >> 11) & 31) << 3) | ((v >> 13) & 7),
        (((v >> 5) & 63) << 2) | ((v >> 9) & 3),
        ((v & 31) << 3) | ((v >> 2) & 7),
    )


def nx(x: float) -> float:
    return x / 320.0 - 1.0


def ny(y: float) -> float:
    return 1.0 - y / 240.0


class Fifo:
    def __init__(self) -> None:
        self.buf = bytearray()

    def bp(self, reg: int, val: int) -> None:
        self.buf.append(0x61)
        self.buf += struct.pack(">I", ((reg & 0xFF) << 24) | (val & 0xFFFFFF))

    def cp(self, reg: int, val: int) -> None:
        self.buf.append(0x08)
        self.buf.append(reg & 0xFF)
        self.buf += struct.pack(">I", val & 0xFFFFFFFF)

    def xf(self, reg: int, count: int) -> None:
        self.buf.append(0x10)
        self.buf += struct.pack(">I", (((count - 1) & 0xFFFF) << 16) | (reg & 0xFFFF))

    def word(self, val: int) -> None:
        self.buf += struct.pack(">I", val & 0xFFFFFFFF)

    def f(self, val: float) -> None:
        self.buf += struct.pack(">f", float(val))

    def quad1(self, x0: float, y0: float, x1: float, y1: float, rgba: int,
              s0: float, t0: float, s1: float, t1: float) -> None:
        self.buf.append(0x90)
        self.buf += struct.pack(">H", 6)
        xs = (x0, x1, x1, x0, x1, x0)
        ys = (y0, y0, y1, y0, y1, y1)
        ss = (s0, s1, s1, s0, s1, s0)
        ts = (t0, t0, t1, t0, t1, t1)
        for i in range(6):
            self.f(nx(xs[i]))
            self.f(ny(ys[i]))
            self.f(0.0)
            self.word(rgba)
            self.f(ss[i])
            self.f(ts[i])

    def quad2(self, x0: float, y0: float, x1: float, y1: float, rgba: int,
              s0: float = 0.0, t0: float = 0.0, s1: float = 1.0, t1: float = 1.0) -> None:
        self.buf.append(0x90)
        self.buf += struct.pack(">H", 6)
        xs = (x0, x1, x1, x0, x1, x0)
        ys = (y0, y0, y1, y0, y1, y1)
        ss = (s0, s1, s1, s0, s1, s0)
        ts = (t0, t0, t1, t0, t1, t1)
        for i in range(6):
            self.f(nx(xs[i]))
            self.f(ny(ys[i]))
            self.f(0.0)
            self.word(rgba)
            self.f(ss[i])
            self.f(ts[i])
            self.f(ss[i])
            self.f(ts[i])


def ind_matrix(q: Fifo, m: int, ma: int, mb: int, mc: int, md: int, me: int, mf: int, exponent: int) -> None:
    s = (exponent + 17) & 0x1F
    e = lambda v: v & 0x7FF
    q.bp(0x06 + 3 * m, e(ma) | (e(mb) << 11) | ((s & 3) << 22))
    q.bp(0x07 + 3 * m, e(mc) | (e(md) << 11) | (((s >> 2) & 3) << 22))
    q.bp(0x08 + 3 * m, e(me) | (e(mf) << 11) | (((s >> 4) & 1) << 22))


def ind_cmd(bt=0, fmt=0, bias=0, bs=0, mtx=0, mid=0, sw=0, tw=0, ut=0, fb=0) -> int:
    return (
        bt | (fmt << 2) | (bias << 4) | (bs << 7) | (mtx << 9)
        | (mid << 11) | (sw << 13) | (tw << 16) | (ut << 19) | (fb << 20)
    )


def encode_rgb565_tiled(vals: List[int], side: int) -> bytes:
    out = bytearray()
    for by in range(0, side, 4):
        for bx in range(0, side, 4):
            for y in range(by, by + 4):
                for x in range(bx, bx + 4):
                    out += struct.pack(">H", vals[y * side + x] & 0xFFFF)
    return bytes(out)


def encode_rgba8_tiled(vals: List[Tuple[int, int, int, int]], side: int) -> bytes:
    """vals elements are (a, r, g, b)."""
    out = bytearray()
    for by in range(0, side, 4):
        for bx in range(0, side, 4):
            for y in range(by, by + 4):
                for x in range(bx, bx + 4):
                    a, r, _g, _b = vals[y * side + x]
                    out.append(a & 0xFF)
                    out.append(r & 0xFF)
            for y in range(by, by + 4):
                for x in range(bx, bx + 4):
                    _a, _r, g, b = vals[y * side + x]
                    out.append(g & 0xFF)
                    out.append(b & 0xFF)
    return bytes(out)


def init_common(q: Fifo, two_texcoords: bool, bg_rgb: int) -> None:
    if two_texcoords:
        q.cp(0x30, (60 << 6) | (60 << 12))
        q.cp(0x40, 0)
        q.cp(0x50, 0x2200)
        q.cp(0x60, 1 | (1 << 2))
        q.cp(0x70, 1 | (4 << 1) | (1 << 13) | (5 << 14) | (1 << 21) | (4 << 22))
        q.cp(0x80, 1 | (4 << 1))
        q.cp(0x90, 0)
    else:
        q.cp(0x30, 60 << 6)
        q.cp(0x40, 0)
        q.cp(0x50, 0x2200)
        q.cp(0x60, 1)
        q.cp(0x70, 1 | (4 << 1) | (1 << 13) | (5 << 14) | (1 << 21) | (4 << 22))
        q.cp(0x80, 0)
        q.cp(0x90, 0)
    q.xf(0, 12)
    for i in range(12):
        q.f(1.0 if i % 5 == 0 else 0.0)
    q.xf(0xF0, 12)
    for i in range(12):
        q.f(1.0 if i % 5 == 0 else 0.0)
    q.xf(0x1008, 2)
    q.word(1)
    q.word(1)
    q.xf(0x100E, 4)
    q.word(1)
    q.word(0)
    q.word(1)
    q.word(0)
    q.xf(0x1018, 2)
    q.word((60 << 6) | (60 << 12) if two_texcoords else (60 << 6))
    q.word(0)
    q.xf(0x101A, 6)
    q.f(320.0)
    q.f(-240.0)
    q.f(16777215.0)
    q.f(662.0)
    q.f(582.0)
    q.f(16777215.0)
    q.xf(0x1020, 7)
    q.f(1.0)
    q.f(0.0)
    q.f(1.0)
    q.f(0.0)
    q.f(-1.0)
    q.f(0.0)
    q.word(1)
    if two_texcoords:
        q.xf(0x103F, 1)
        q.word(2)
        q.xf(0x1040, 2)
        q.word(5 << 7)
        q.word(6 << 7)
        q.xf(0x1050, 2)
        q.word(61)
        q.word(61)
    else:
        q.xf(0x103F, 1)
        q.word(1)
        q.xf(0x1040, 1)
        q.word(5 << 7)
        q.xf(0x1050, 1)
        q.word(61)
    q.bp(0x40, 0)
    q.bp(0x41, 0x18)
    q.bp(0x43, 0)
    q.bp(0x20, (342 << 12) | 342)
    q.bp(0x21, ((342 + WIDTH - 1) << 12) | (342 + HEIGHT - 1))
    q.bp(0x59, (171 << 10) | 171)
    q.bp(0xF6, 4)
    q.bp(0xF7, 14)
    q.bp(0xF3, 0x3F0000)
    q.bp(0x00, 0x12 if two_texcoords else 0x11)
    q.bp(0x28, 0x3F | (0x3F << 12))
    q.bp(0xC0, 0x08FFFA)
    q.bp(0xC1, 0x08FFD0)
    q.bp(0x10, 0)
    q.bp(0x11, 0)
    if two_texcoords:
        q.quad2(0, 0, WIDTH, HEIGHT, (bg_rgb << 8) | 0xFF)
    else:
        q.quad1(0, 0, WIDTH, HEIGHT, (bg_rgb << 8) | 0xFF, 0, 0, 0, 0)


def finish_display_copy(q: Fifo) -> None:
    q.bp(0x10, 0)
    q.bp(0x11, 0)
    q.bp(0x00, 0x12)
    q.bp(0x49, 0)
    q.bp(0x4A, ((HEIGHT - 1) << 10) | (WIDTH - 1))
    q.bp(0x4B, 0x8000)
    q.bp(0x4D, WIDTH * 2 // 32)
    q.bp(0x4E, 256)
    q.bp(0x52, 1 << 14)


def packet(fifo: bytes, ram: bytes) -> bytes:
    hdr = bytearray(32)
    hdr[0:8] = EOP_GX_MAGIC
    struct.pack_into("<IIII", hdr, 8, EOP_GX_VERSION, len(fifo), RAM_BASE, len(ram))
    return bytes(hdr) + fifo + ram


def bind_map(q: Fifo, m: int, at: int, side: int, fmt: int, wrap_s: int, wrap_t: int, linear: bool = False) -> None:
    q.bp(0x80 + m, wrap_s | (wrap_t << 2) | ((1 << 4) | (1 << 7) if linear else 0))
    q.bp(0x84 + m, 0)
    q.bp(0x88 + m, (side - 1) | ((side - 1) << 10) | (fmt << 20))
    q.bp(0x8C + m, (0x400 * m >> 5) | (3 << 15) | (3 << 18))
    q.bp(0x90 + m, ((0x4000 + 0x400 * m) >> 5) | (3 << 15) | (3 << 18))
    q.bp(0x94 + m, (RAM_BASE + at) >> 5)


# ---- Fixture 1: Indirect S17.7 quantization boundary + off-boundary controls ----

def fixed_plane():
    big_u16 = [(i * 0x6F4B + 0x1357) & 0xFFFF for i in range(4096)]
    big_rgb = [rgb565(v) for v in big_u16]
    # Neutral indirect map (all 128) on texmap 1, 64x64 RGB565 on texmap 3
    a_itx = [(128, 0x5A, 128, 128) for _ in range(64)]
    ram = bytearray(0x2400)
    ram[0x100:0x200] = encode_rgba8_tiled(a_itx, 8)
    ram[0x400:0x2400] = encode_rgb565_tiled(big_u16, 64)

    q = Fifo()
    init_common(q, True, 0x0C1420)
    bind_map(q, 1, 0x100, 8, 6, 0, 0)
    bind_map(q, 3, 0x400, 64, 4, 1, 1)
    q.bp(0x30, 7)
    q.bp(0x31, 7)
    q.bp(0x32, 63)
    q.bp(0x33, 63)
    q.bp(0x27, 1)  # ind stage 0: map 1, coord 0
    q.bp(0x0F, 1 << 1)
    q.bp(0x25, 0)
    q.bp(0x00, 0x2 | (1 << 4) | (1 << 16))
    q.bp(0x28, 3 | (1 << 3) | 0x40 | (0x3F << 12))
    q.bp(0xC0, 0x08FFF8)
    q.bp(0xC1, 0x08FFC0)

    # Panel 0: 96x96 on 64x64 with ITW_32 on S -> exact f64 = 128, 384, ... on dx%3==1 / dy%3==1
    q.bp(0x10, ind_cmd(sw=4))
    q.quad2(16, 120, 112, 216, 0xFFFFFFFF, 0.0, 0.0, 1.0, 1.0)

    # Panel 1: 64x64 power-of-2 mid-texel control (f64 = 64, 192, ...; never on edge)
    q.bp(0x10, ind_cmd(sw=4))
    q.quad2(128, 120, 192, 184, 0xFFFFFFFF, 0.0, 0.0, 1.0, 1.0)

    # Panel 2: 64x64 off-boundary just-below-edge (-1/1024 texel = -1/65536 UV; f64 = 128*dx - 0.125 -> trunc 128*dx - 1)
    # Wait: for pixel dx (center dx+0.5), u = s0 + (dx+0.5)/64. Pick s0 = -0.5/64 - 1/65536 => u = dx/64 - 1/65536
    # => f64 = 128*dx - 0.125 -> vec2i = 128*dx - 1 -> texel (dx - 1) mod 64! MUST NOT snap to dx!
    q.bp(0x10, ind_cmd(sw=0))
    s0_m1024 = -1.0 / 128.0 - 1.0 / 65536.0
    q.quad2(208, 120, 272, 184, 0xFFFFFFFF, s0_m1024, 0.0, 1.0 + s0_m1024, 1.0)

    # Panel 3: 64x64 tight off-boundary just-below-edge (-1/4096 texel = -1/262144 UV; f64 = 128*dx - 0.03125 -> trunc 128*dx - 1)
    s0_m4096 = -1.0 / 128.0 - 1.0 / 262144.0
    q.quad2(288, 120, 352, 184, 0xFFFFFFFF, s0_m4096, 0.0, 1.0 + s0_m4096, 1.0)

    # Panel 4: 64x64 tight just-above-edge (+1/4096 texel = +1/262144 UV; f64 = 128*dx + 0.03125 -> trunc 128*dx -> texel dx)
    s0_p4096 = -1.0 / 128.0 + 1.0 / 262144.0
    q.quad2(368, 120, 432, 184, 0xFFFFFFFF, s0_p4096, 0.0, 1.0 + s0_p4096, 1.0)

    # Panel 5: 64x64 EXACT on-edge (s0 = -1/128, s1 = 1 - 1/128; at dx=1..63, u = dx/64 EXACT -> f64 = 128*dx -> texel dx)
    s0_exact = -1.0 / 128.0
    q.quad2(448, 120, 512, 184, 0xFFFFFFFF, s0_exact, 0.0, 1.0 + s0_exact, 1.0)

    finish_display_copy(q)
    encoded = packet(bytes(q.buf), bytes(ram))

    sites_1x = []
    sites_2x = []
    probes = []

    def add_p(scale, panel, role, x0, y0, dx, dy, tx, ty, note):
        rgb = list(big_rgb[(ty % 64) * 64 + (tx % 64)])
        px, py = x0 * scale + dx, y0 * scale + dy
        (sites_1x if scale == 1 else sites_2x).append([px, py, rgb])
        probes.append({"scale": scale, "panel": panel, "role": role, "px": px, "py": py, "dx": dx, "dy": dy,
                       "implied_texel": [tx % 64, ty % 64], "expected_rgb": rgb, "note": note})

    # Panel 0 (96x96 ITW_32): before/on/after dx=0/1/2 in dx<dy (dy=10) and dy=0/1/2 in dx>dy (dx=10) and diag (0,0)/(1,1)/(2,2)
    for role, dd in (("before", 0), ("on", 1), ("after", 2)):
        ts_x = (((2 * dd + 1) * 128) // 3 // 128) % 32
        tt_10 = (((2 * 10 + 1) * 128) // 3 // 128) % 64
        add_p(1, 0, role, 16, 120, dd, 10, ts_x, tt_10, "p0 96x96 ITW_32 X-axis dx<dy around f64=128")
        ts_10 = (((2 * 10 + 1) * 128) // 3 // 128) % 32
        tt_y = (((2 * dd + 1) * 128) // 3 // 128) % 64
        add_p(1, 0, role, 16, 120, 10, dd, ts_10, tt_y, "p0 96x96 ITW_32 Y-axis dx>dy around f64=128")
        add_p(1, 0, role, 16, 120, dd, dd, ts_x, tt_y, "p0 96x96 ITW_32 diag dx==dy around f64=(128,128)")

    # Panel 1 (64x64 mid-texel control)
    for dd in (1, 16, 33):
        add_p(1, 1, "control", 128, 120, dd, 10, dd % 32, 10, "p1 64x64 mid-texel control")

    # Panels 2, 3, 4, 5 at dx in {1, 8, 24, 48}, dy=10 (dx<dy and dx>dy):
    for dx_ in (1, 8, 24, 48):
        add_p(1, 2, "off_below_1_1024", 208, 120, dx_, 10, dx_ - 1, 10, "p2 -1/1024 texel below edge (must NOT snap)")
        add_p(1, 3, "off_below_1_4096", 288, 120, dx_, 10, dx_ - 1, 10, "p3 -1/4096 texel below edge (must NOT snap)")
        add_p(1, 4, "off_above_1_4096", 368, 120, dx_, 10, dx_, 10, "p4 +1/4096 texel above edge")
        add_p(1, 5, "on_exact_pow2", 448, 120, dx_, 10, dx_, 10, "p5 exact integer on pow2 quad")

    # 2x controls for Panel 0 (f64=64 mid-texel)
    for dd in (0, 1, 2):
        add_p(2, 0, "scale2_mid", 16, 120, dd, 20, (((2 * dd + 1) * 64) // 3 // 128) % 32, (((2 * 20 + 1) * 64) // 3 // 128) % 64, "p0 2x mid-texel")

    return encoded, (sites_1x, sites_2x), probes


# ---- Fixture 2: Amplified dynamic-matrix quantization boundaries (2x) ----

def dynamic_matrix():
    reg_u16 = [(i * 0x9E37 + 0x51ED) & 0xFFFF for i in range(64)]
    reg_rgb = [rgb565(v) for v in reg_u16]
    a_itx = [
        (128 + (i * 37 + 5) % 7 - 3, 0x5A, (i * 29 + 3) % 256, 128 + (i * 53 + 1) % 7 - 3)
        for i in range(64)
    ]
    ram = bytearray(0x400)
    ram[0x000:0x080] = encode_rgb565_tiled(reg_u16, 8)
    ram[0x100:0x200] = encode_rgba8_tiled(a_itx, 8)

    q = Fifo()
    init_common(q, True, 0x0C1420)
    bind_map(q, 0, 0x000, 8, 4, 1, 1)
    bind_map(q, 1, 0x100, 8, 6, 0, 0)
    q.bp(0x30, 7)
    q.bp(0x31, 7)
    q.bp(0x27, 1)
    q.bp(0x0F, 1 << 1)
    q.bp(0x25, 0)
    ind_matrix(q, 2, 0, 0, 0, 0, 0, 0, +1)
    q.bp(0x00, 0x2 | (1 << 4) | (1 << 16))
    q.bp(0x28, 0 | (0 << 3) | 0x40 | (0x3F << 12))
    q.bp(0xC0, 0x08FFF8)
    q.bp(0xC1, 0x08FFC0)

    # Panel 0: S-dynamic (X=120, Y=120, 96x96)
    q.bp(0x10, ind_cmd(bt=0, mtx=3, mid=1))
    q.quad2(120, 120, 216, 216, 0xFFFFFFFF)

    # Panel 1: T-dynamic (X=360, Y=120, 96x96)
    q.bp(0x10, ind_cmd(bt=0, mtx=3, mid=2))
    q.quad2(360, 120, 456, 216, 0xFFFFFFFF)

    finish_display_copy(q)
    encoded = packet(bytes(q.buf), bytes(ram))

    sites_1x = []
    sites_2x = []
    probes = []

    def eval_dyn(scale, x0, y0, panel, mode, role, dx, dy, note):
        w = 96 * scale
        den = 2 * w
        f8s = ((2 * dx + 1) * 1024) // den
        f8t = ((2 * dy + 1) * 1024) // den
        it = a_itx[(f8t // 128) * 8 + (f8s // 128)]
        k = it[0] if mode == "S" else it[3]
        cs = f8s + (((f8s * k) >> 8) << 1)
        ct = f8t + (((f8t * k) >> 8) << 1)
        tx, ty = (cs // 128) % 8, (ct // 128) % 8
        rgb = list(reg_rgb[ty * 8 + tx])
        px, py = x0 * scale + dx, y0 * scale + dy
        (sites_1x if scale == 1 else sites_2x).append([px, py, rgb])
        probes.append({"scale": scale, "panel": panel, "mode": mode, "role": role, "px": px, "py": py, "dx": dx, "dy": dy,
                       "f8": [f8s, f8t], "k": k, "acc": [cs, ct], "acc_mod128": [cs % 128, ct % 128],
                       "implied_texel": [tx, ty], "expected_rgb": rgb, "note": note})

    # S-dynamic 2x before/on/after (especially d=109 and d=157 where acc%128==2!)
    for d, other, note in [
        (109, 114, "S-dyn f8=584 acc=1154 (mod128=2 -> fix-1 gives 1151)"),
        (130, 150, "S-dyn f8=696 acc=1408 (mod128=0 -> fix-1 gives 1405)"),
        (142, 150, "S-dyn f8=760 acc=1536 (mod128=0 -> fix-1 gives 1535)"),
        (157, 162, "S-dyn f8=840 acc=1666 (mod128=2 -> fix-1 gives 1663)"),
    ]:
        for role, dd in (("before", d - 1), ("on", d), ("after", d + 1)):
            eval_dyn(2, 120, 120, 0, "S", role, dd, other, f"X {note}")
            eval_dyn(2, 120, 120, 0, "S", role, other, dd, f"Y {note}")
    # T-dynamic 2x before/on/after
    for d, other, note in [
        (121, 172, "T-dyn f8=648 acc=1280 (mod128=0)"),
        (130, 140, "T-dyn f8=696 acc=1408 (mod128=0)"),
        (169, 174, "T-dyn f8=904 acc=1792 (mod128=0)"),
        (181, 185, "T-dyn f8=968 acc=1920 (mod128=0)"),
    ]:
        for role, dd in (("before", d - 1), ("on", d), ("after", d + 1)):
            eval_dyn(2, 360, 120, 1, "T", role, dd, other, f"X {note}")
            eval_dyn(2, 360, 120, 1, "T", role, other, dd, f"Y {note}")
    # 1x non-crossing controls
    for role, dd in (("before", 0), ("on", 1), ("after", 2)):
        eval_dyn(1, 120, 120, 0, "S", role, dd, 10, "1x S-dyn control")
        eval_dyn(1, 360, 120, 1, "T", role, dd, 10, "1x T-dyn control")

    return encoded, (sites_1x, sites_2x), probes


# ---- Fixture 3: Direct nearest-neighbor exact edges + tight off-boundary controls ----

def wrap_tex(i: int, mode: int, n: int = 4) -> int:
    if mode == 0:
        return 0 if i < 0 else (n - 1 if i >= n else i)
    m = i % n
    rep = (i - m) // n
    return m if (mode == 1 or rep % 2 == 0) else n - 1 - m


def nearest():
    tex = [
        (((i * 52 + 8) % 256) & ~3, ((i * 116 + 200) % 256) & ~3, ((i * 180 + 64) % 256) & ~3)
        for i in range(16)
    ]
    ram = bytearray(0x100)
    rgba = [(255, r, g, b) for (r, g, b) in tex]
    ram[0:0x40] = encode_rgba8_tiled(rgba, 4)

    q = Fifo()
    init_common(q, False, 0x101418)
    q.bp(0x28, 0x40 | (0x3F << 12))
    q.bp(0xC0, 0x08FFF8)
    q.bp(0xC1, 0x08FFC0)
    q.bp(0x84, 0)
    q.bp(0x88, 3 | (3 << 10) | (6 << 20))
    q.bp(0x8C, (3 << 15) | (3 << 18))
    q.bp(0x90, (0x4000 >> 5) | (3 << 15) | (3 << 18))
    q.bp(0x94, RAM_BASE >> 5)
    q.bp(0x30, 3)
    q.bp(0x31, 3)

    # Three nearest panels (clamp, repeat, mirror) on a half-pixel-shifted grid.
    for p, mode in enumerate((0, 1, 2)):
        X = 24 + 152 * p
        q.bp(0x80, mode | (mode << 2))
        q.quad1(X + 0.5, 48.5, X + 96.5, 144.5, 0xFFFFFFFF, -0.25, -0.25, 1.25, 1.25)

    # Row 2 (Y=248): 4 tight off-boundary / sign controls on 64x64 repeat/repeat nearest quads (exact binary f32 UVs!)
    # Pixel center dx+0.5 has u = s0 + (dx+0.5)/64; with s0 = -1/128 + delta, tx = 4*u = dx/16 + 4*delta!
    q.bp(0x80, 1 | (1 << 2))  # repeat/repeat nearest
    controls = [
        # (panel, X, s0, s1, delta_texels, label)
        (3, 32,  -1.0 / 128.0 - 1.0 / 8192.0,  1.0 - 1.0 / 128.0 - 1.0 / 8192.0,  -1.0 / 2048.0, "off_below_1_2048 (-8/16384 texel)"),
        (4, 176, -1.0 / 128.0 - 1.0 / 32768.0, 1.0 - 1.0 / 128.0 - 1.0 / 32768.0, -1.0 / 8192.0, "off_below_1_8192 (-2/16384 texel)"),
        (5, 320, -0.5 - 1.0 / 128.0 - 1.0 / 8192.0, 0.5 - 1.0 / 128.0 - 1.0 / 8192.0, -1.0 / 2048.0, "neg_off_below_1_2048 (-2,-1,0,1 - 1/2048)"),
        (6, 464, -1.0 / 128.0 + 1.0 / 32768.0, 1.0 - 1.0 / 128.0 + 1.0 / 32768.0, +1.0 / 8192.0, "off_above_1_8192 (+2/16384 texel)"),
    ]
    for _p, X, s0, s1, _dt, _lbl in controls:
        q.quad1(X, 248.0, X + 64.0, 312.0, 0xFFFFFFFF, s0, 0.0, s1, 1.0)

    # Exact float values slightly to either side of texel 2. These offsets
    # are smaller than a general snapping threshold, but explicit and constant
    # across every vertex. Test both signs and an exact edge on the same draw.
    phases = [(64, -2.0**-21), (192, 0.0), (320, 2.0**-21), (448, -2.0**-22)]
    for x, phase in phases:
        u = (2.0 + phase) / 4.0
        q.quad1(x, 352, x + 64, 416, 0xFFFFFFFF, u, 0.125, u, 0.125)

    finish_display_copy(q)
    encoded = packet(bytes(q.buf), bytes(ram))

    sites_1x = []
    sites_2x = []
    probes = []

    # Row 1 probes: before/on/after at dx=15/16/17, 31/32/33, 47/48/49 in both triangles
    for p, mode in enumerate((0, 1, 2)):
        X, Y = 24 + 152 * p, 48
        for d, tx_i, y_lt, y_gt in ((16, 0, 56, 8), (32, 1, 56, 8), (48, 2, 72, 24)):
            for role, dd in (("before", d - 1), ("on", d), ("after", d + 1)):
                for tag, dx_, dy_ in (("X_lt", dd, y_lt), ("X_gt", dd, y_gt), ("Y_gt", y_lt, dd), ("Y_lt", y_gt, dd)):
                    ix = wrap_tex((dx_ - 16) // 16, mode)
                    iy = wrap_tex((dy_ - 16) // 16, mode)
                    rgb = list(tex[iy * 4 + ix])
                    sites_1x.append([X + dx_, Y + dy_, rgb])
                    probes.append({"scale": 1, "panel": p, "role": role, "px": X + dx_, "py": Y + dy_, "dx": dx_, "dy": dy_,
                                   "implied_texel": [ix, iy], "expected_rgb": rgb, "note": f"p{p} wrap={mode} {tag} around {tx_i}"})
        # Scale 2 straddling tx=1 (+/- 1/64 texel)
        for role, dd in (("before", 63), ("after", 64)):
            ix = wrap_tex((2 * dd - 63) // 64, mode)
            iy = wrap_tex((2 * 40 - 63) // 64, mode)
            rgb = list(tex[iy * 4 + ix])
            sites_2x.append([2 * X + 1 + dd, 2 * Y + 1 + 40, rgb])
            probes.append({"scale": 2, "panel": p, "role": role, "px": 2 * X + 1 + dd, "py": 2 * Y + 1 + 40,
                           "implied_texel": [ix, iy], "expected_rgb": rgb, "note": f"p{p} 2x straddle tx=1"})

    # Row 2 probes: at dx in {16, 32, 48}, dy=24 (texel y=1)
    for p, X, s0, _s1, dt, lbl in controls:
        base_tx = -2 if p == 5 else 0
        for dx_ in (16, 32, 48):
            k = base_tx + dx_ // 16
            # floor(k + dt): k - 1 if dt < 0 else k
            ix = wrap_tex(k - 1 if dt < 0 else k, 1)
            iy = wrap_tex(1, 1)  # dy=24 -> v = 24.5/64 -> ty = 1.53125 -> texel 1
            rgb = list(tex[iy * 4 + ix])
            sites_1x.append([X + dx_, 248 + 24, rgb])
            probes.append({"scale": 1, "panel": p, "role": "off_boundary_control", "px": X + dx_, "py": 248 + 24,
                           "dx": dx_, "dy": 24, "tx_exact": k + dt, "implied_texel": [ix, iy], "expected_rgb": rgb, "note": lbl})
            # Also check 2x pixel (2*X + 2*dx_ + 1, 2*248 + 48): center is dx_ + 0.75 => tx = k + 0.25/16 + dt > k!
            # And (2*X + 2*dx_, 2*248 + 48): center is dx_ + 0.25 => tx = k - 0.25/16 + dt < k!
            ix_lo = wrap_tex(k - 1, 1)
            ix_hi = wrap_tex(k, 1)
            sites_2x.append([2 * X + 2 * dx_, 2 * 248 + 48, list(tex[iy * 4 + ix_lo])])
            sites_2x.append([2 * X + 2 * dx_ + 1, 2 * 248 + 48, list(tex[iy * 4 + ix_hi])])

    for x, phase in phases:
        want = list(tex[1 if phase < 0 else 2])
        sites_1x.append([x + 36, 369, want])
        sites_2x.append([2 * (x + 36) + 1, 739, want])

    return encoded, (sites_1x, sites_2x), probes



def scaled_copies():
    """A GPU texture can have more texels than the dimensions in IMAGE0."""
    q = Fifo()
    init_common(q, True, 0x0C1420)
    ram = encode_rgba8_tiled([(128, 90, 128, 128)] * 64, 8)
    colors = ((230, 24, 20), (30, 211, 47), (18, 35, 218), (235, 163, 28))

    # Copy an exact 4x4 rectangle with four half-pixel colors in every cell.
    # Also copy an 8x8 rectangle to be read through a 4x4 descriptor.
    targets = [(0, 0, 4, 0x200000), (2, 16, 8, 0x210000)]
    for unit, left, side, offset in targets:
        step = side / 8
        for y in range(8):
            for x in range(8):
                r, g, b = colors[(x & 1) | ((y & 1) << 1)]
                color = (r << 24) | (g << 16) | (b << 8) | 255
                q.quad2(left + step * x, step * y, left + step * (x + 1), step * (y + 1), color)
        q.bp(0x49, left)
        q.bp(0x4A, (side - 1) | ((side - 1) << 10))
        q.bp(0x4B, (RAM_BASE + offset) >> 5)
        q.bp(0x4D, side // 2)
        q.bp(0x52, 3 | (6 << 4))

    bind_map(q, 1, 0, 8, 6, 0, 0)
    for unit, _, _, offset in targets:
        bind_map(q, unit, offset, 4, 6, 0, 0)
    q.bp(0x30, 7)
    q.bp(0x31, 7)
    q.bp(0x32, 3)
    q.bp(0x33, 3)
    q.bp(0x27, 1)
    q.bp(0x0F, 2)
    q.bp(0x25, 0)
    ind_matrix(q, 0, 0, 0, 0, 0, 0, 0, 0)
    q.bp(0xC0, 0x08FFF8)
    q.bp(0xC1, 0x08FFC0)
    sites = ([], [])
    for panel in range(4):
        left = 16 + 152 * panel
        indirect = panel & 1
        q.bp(0x10, indirect << 9)
        q.bp(0x00, 0x12 | (indirect << 16))
        q.bp(0x28, (panel & 2) | 0x48 | (0x3F << 12))
        q.quad2(left, 80, left + 128, 208, 0xFFFFFFFF)
        for scale in (1, 2):
            if scale == 1 and panel < 2:
                continue
            for y in range(8):
                for x in range(8):
                    color = colors[(x & 1) | ((y & 1) << 1)]
                    sites[scale - 1].append([(left + 8 + x * 16) * scale,
                                             (88 + y * 16) * scale, color])
    finish_display_copy(q)
    return packet(bytes(q.buf), ram), sites, []


def column_color(x):
    # Unique RGB565 values identify all 1024 possible columns.
    return ((x & 31) << 11) | (((x >> 5) * 2 + 1) << 5) | (((x ^ (x >> 5)) + 7) & 31)


def wide_strips(kind):
    """One RGB565 color per column, repeated vertically across four rows."""
    multiple = kind == "mixed"
    two = multiple or kind == "indirect"
    q = Fifo()
    init_common(q, two, 0x0C1420)
    ram = bytearray(encode_rgba8_tiled([(128, 90, 128, 128)] * 64, 8))
    bind_map(q, 1, 0, 8, 6, 0, 0)
    widths = [100, 48, 10, 96, 3, 37, 513] if multiple else [512, 1024]
    slots = dict(zip(widths, (0, 2, 3, 4, 5, 6, 7)))
    for width, m in slots.items():
        start = len(ram)
        for tile in range(0, width, 4):
            words = [column_color(x) if x < width else 0 for x in range(tile, tile + 4)]
            ram += struct.pack(">4H", *words) * 4
        bank = 0x80 + m if m < 4 else 0xA0 + m - 4
        q.bp(bank, 5)  # repeat both axes, nearest, without mipmaps
        q.bp(bank + 4, 0)
        q.bp(bank + 8, width - 1 | (3 << 10) | (4 << 20))
        q.bp(bank + 12, (0x400 * m >> 5) | (3 << 15) | (3 << 18))
        q.bp(bank + 16, ((0x4000 + 0x400 * m) >> 5) | (3 << 15) | (3 << 18))
        q.bp(bank + 20, (RAM_BASE + start) >> 5)
    if two:
        q.bp(0x27, 1)
        q.bp(0x0F, 2)
        q.bp(0x25, 0)
        # A zero indirect matrix exercises fixed-point conversion with no offset.
        ind_matrix(q, 0, 0, 0, 0, 0, 0, 0, 0)
        q.bp(0x30, 7)
        q.bp(0x31, 7)
    q.bp(0xC0, 0x08FFF8)
    q.bp(0xC1, 0x08FFC0)
    panels = []

    def panel(width, x, y, span, u, v, indirect):
        q.bp(0x10, (1 << 9) if indirect else 0)
        q.bp(0x00, (0x12 if two else 0x11) | (int(indirect) << 16))
        q.bp(0x32 if two else 0x30, width - 1)
        q.bp(0x33 if two else 0x31, 3)
        q.bp(0x28, slots[width] | (int(two) << 3) | 0x40 | (0x3F << 12))
        quad = q.quad2 if two else q.quad1
        quad(x, y, x + span, y + 48, 0xFFFFFFFF, u, 0, v, 1)
        panels.append((width, Fraction(x), y, span, Fraction(u), Fraction(v), indirect))

    if multiple:
        for indirect in (False, True):
            dy = 192 if indirect else 0
            for width, x, y, span in [(100, 16.5, 32, 400), (48, 432.5, 32, 192),
                                      (10, 16.5, 104, 160), (96, 200.5, 104, 192)]:
                panel(width, x, y + dy, span, 0, 1, indirect)
            y = 416 if indirect else 352
            for width, x, span in [(3, 16.5, 48), (37, 80.5, 74), (513, 192.5, 342)]:
                panel(width, x, y, span, 0, 1, indirect)
    else:
        panel(512, 16, 40, 384, 0, 1, two)
        panel(1024, 16, 112, 384, 0, 1, two)
        panel(1024, 16.5, 184, 512, 0, 1, two)
        panel(1024, 16, 256, 192, 0.5, 0.75, two)
        # The first covered center maps to 512 minus exactly 1/2048 texel.
        start = 0.5 - 2.0**-11 - 2.0**-21
        panel(1024, 240, 256, 64, start, start + 0.0625, two)
        panel(1024, 336.5, 256, 192, 0.25, 0.5, two)
        panel(1024, 24.5, 336, 384, -0.25, 1.25, two)
    finish_display_copy(q)
    return packet(bytes(q.buf), bytes(ram)), panels


def check_strips(kind, panels, scale, buf):
    # Interpolate each physical pixel center with rational arithmetic.
    # Indirect coordinates truncate to S17.7 before wrapping and sampling.
    failed = checked = 0
    for size, left, top, span, u, v, indirect in panels:
        start = int(left * scale)
        if left * scale - start > Fraction(1, 2):
            start += 1
        row = bytearray()
        for x in range(start, start + span * scale):
            dx = Fraction(2 * x + 1, 2 * scale) - left
            at = (u + dx * (v - u) / span) * size
            column = int(at * 128) // 128 if indirect else at // 1
            row.extend((*rgb565(column_color(column % size)), 255))
        for y in range(top * scale, (top + 48) * scale):
            offset = (y * WIDTH * scale + start) * 4
            actual = buf[offset:offset + len(row)]
            checked += len(row) // 4
            if actual != row:
                for i in range(0, len(row), 4):
                    if actual[i:i+4] != row[i:i+4]:
                        failed += 1
                        if failed <= 3:
                            print(kind, size, "at", start + i // 4, y, "expected", list(row[i:i+4]),
                                  "got", list(actual[i:i+4]))
    print(kind, scale, "x", checked - failed, "of", checked, "pixels")
    return failed


def verify(library: str) -> int:
    sdk = c.CDLL(library)

    def function(name, result, *args):
        entry = getattr(sdk, "eop_" + name)
        entry.restype = result
        entry.argtypes = list(args)
        return entry

    ptr, uint = c.c_void_p, c.c_uint
    open_context = function("open", ptr, c.c_char_p, uint)
    submit = function("submit", c.c_int, ptr, ptr, c.c_size_t)
    read = function("read_rgba8", c.c_int, ptr, ptr, c.c_size_t, c.POINTER(uint), c.POINTER(uint))
    error = function("last_error", c.c_char_p)
    close = function("close", None, ptr)
    failures = 0
    for scale in (1, 2):
        ctx = open_context(b"gc", scale)
        if not ctx:
            raise RuntimeError(error())
        try:
            buf = c.create_string_buffer(WIDTH * HEIGHT * scale * scale * 4)
            width, height = uint(), uint()
            for build in (fixed_plane, dynamic_matrix, nearest, scaled_copies):
                data, by_scale, probes = build()
                raw = c.create_string_buffer(data, len(data))
                if not submit(ctx, raw, len(data)) or not read(
                    ctx, buf, len(buf), c.byref(width), c.byref(height)
                ):
                    raise RuntimeError(error())
                if (width.value, height.value) != (WIDTH * scale, HEIGHT * scale):
                    raise ValueError("Unexpected GX picture size")
                sites = by_scale[scale - 1]
                missed = 0
                for x, y, expected in sites:
                    i = 4 * (y * width.value + x)
                    current = list(buf[i:i+3])
                    if current == list(expected):
                        continue
                    missed += 1
                    if missed <= 3:
                        label = next((p["role"] for p in probes if p["scale"] == scale
                                      and p["px"] == x and p["py"] == y), "pixel check")
                        print(build.__name__, label, (x, y), "expected", expected, "got", current)
                print(build.__name__, scale, "x", len(sites) - missed, "of", len(sites))
                failures += missed
            for kind in ("direct", "indirect", "mixed"):
                data, panels = wide_strips(kind)
                raw = c.create_string_buffer(data, len(data))
                if not submit(ctx, raw, len(data)) or not read(
                    ctx, buf, len(buf), c.byref(width), c.byref(height)
                ):
                    raise RuntimeError(error())
                if (width.value, height.value) != (WIDTH * scale, HEIGHT * scale):
                    raise ValueError("Unexpected GX strip size")
                failures += check_strips(kind, panels, scale, buf)
        finally:
            close(ctx)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(verify(sys.argv[1]))
