// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Synthetic GE scenes for the gecore GPU tests: each scene is assembled as real GE command lists in a fake PSP memory,
// run through the GE decoder (lane L8a) while a .gecap writer records it, and sealed into NimbusGeFrame batches. The checks
// are hand-computed expectations in logical PSP pixels of the displayed picture.
#include <cstdint>
#include <string>
#include <vector>

struct PixelCheck { std::string what; unsigned x, y; int r, g, b; int tol; };
struct TargetCheck { std::string what; uint32_t fb, psm, stride; unsigned x, y; int r, g, b; int tol; };
// Every rendered pixel of an area (logical pixels, x1/y1 excluded), not only the middle of each: what 2x and up add between the PSP's pixels.
struct AreaCheck { std::string what; unsigned x0, y0, x1, y1; int r, g, b; int tol; };
// Two areas of the picture that must look the same at every scale.
struct SameCheck { std::string what; unsigned ax, ay, bx, by, w, h; int tol; };
struct GeScene {
  std::string name, gecap;                  // gecap: path of the capture written while building
  std::vector<std::vector<uint8_t>> frames; // sealed frames, in order (the picture after the last one is checked)
  std::vector<uint64_t> digests;            // decoder batch digests (xxh64 of each frame)
  std::vector<PixelCheck> checks;
  std::vector<TargetCheck> target_checks;   // offscreen render targets (render-to-texture sources)
  std::vector<AreaCheck> areas; std::vector<SameCheck> same;
  bool smoothed = false;                    // shown with the light smoothing of the display pass, as in a window (else off: the checks are for raster pixels)
  uint64_t unsupported = 0;                 // NGE_UNSUPPORTED records the decoder emitted (expected 0)
};
std::vector<GeScene> build_scenes(const std::string& outdir);
// 2.0 GS B3 (NPOT): a 16x8 8888 texture whose static key is 12x8 (smaller than the register on U only), drawn with U clamped and
// V repeating twice; *hash = the static texel hash of its 12x8 image (for the key index). Used by gecore_npot_tests.
GeScene scene_npot_hd(const std::string& outdir, uint64_t* hash);

// BC7 logical2x8 at3x ->6x24 padded8x24: repeat seam and clamp fixture.
GeScene scene_padded_hd(const std::string& outdir,uint64_t* hash);
