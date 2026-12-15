// Copyright (c) 2026 The Nimbus Project. All rights reserved.
// The Yu Yu Hakusho Forever specialization rows extend gs_boot.hpp at its marked splice.
// BootCaps.rowset 3 uses these rows together with the common rows. The other three row
// sets keep their indices. The per-profile fingerprint includes the marked code
// and this file, while the common PS2 fingerprint omits the splice.

// The device classes describe dual-source and fixed-blend capabilities. Class 3 applies
// to both. kRowDynOnly selects dynamic-blend hardware. Some devices need separate main
// and alpha-only passes where others can use a single dual-source pass.

// The counts reflect measured workloads with the original and replacement texture paths.
// The last ten rows cover additional cases observed after folding alpha, collapsing
// zero-alpha draws and reusing mode-3 textures. Each row stays on its measured class.



#pragma once
#include <cstddef>

#define NIMBUS_GS_YYH_ROW_COUNT 51
#define NIMBUS_GS_YYH_ROWS \
    {0x0011030du, 0, 1, 0, 3},   /* YYH 2.4 | main depth 1 | adreno 3240210 passes off the rows (RP5 y13 2x); mali 1260527 (Slide harvest y14b) */ \
    {0x00010016u, 1, 1, 0, 1},   /* YYH 2.4 | dual depth 1 | adreno 2699838 passes off the rows (RP5 y13 2x) */ \
    {0x0011021du, 0, 1, 0, 3},   /* YYH 2.4 | main depth 1 | adreno 1260527 passes off the rows (RP5 y13 2x); mali 1260527 (Slide harvest y14b) */ \
    {0x0011021bu, 2, 1, kRowAnyBlend, 3},   /* YYH 2.4 | rmw depth 1 | adreno 1012863 passes off the rows (RP5 y13 2x); mali 248750 (Slide harvest y14b) */ \
    {0x00910219u, 0, 1, 9, 1},   /* YYH 2.4 | main depth 1 | adreno 77940 passes off the rows (RP5 y13 2x) */ \
    {0x0091030du, 0, 1, 2, 3},   /* YYH 2.4 | main depth 1 | adreno 25565 passes off the rows (RP5 y13 2x); mali 14685 (Slide harvest y14b) */ \
    {0x0011021bu, 1, 1, 0, 1},   /* YYH 2.4 | dual depth 1 | adreno 25381 passes off the rows (RP5 y13 2x) */ \
    {0x0091021du, 0, 1, 2, 3},   /* YYH 2.4 | main depth 1 | adreno 14685 passes off the rows (RP5 y13 2x); mali 14685 (Slide harvest y14b) */ \
    {0x0091030bu, 0, 1, 2, 3},   /* YYH 2.4 | main depth 1 | adreno 14336 passes off the rows (RP5 y13 2x); mali 5991 (Slide harvest y14b) */ \
    {0x0011030bu, 1, 1, 0, 1},   /* YYH 2.4 | dual depth 1 | adreno 7152 passes off the rows (RP5 y13 2x) */ \
    {0x0091021bu, 0, 1, 2, 3},   /* YYH 2.4 | main depth 1 | adreno 6005 passes off the rows (RP5 y13 2x); mali 6005 (Slide harvest y14b) */ \
    {0x00910305u, 0, 1, 2, 1},   /* YYH 2.4 | main depth 1 | adreno 3245 passes off the rows (RP5 y13 2x) */ \
    {0x00110305u, 1, 1, 0, 1},   /* YYH 2.4 | dual depth 1 | adreno 1596 passes off the rows (RP5 y13 2x) */ \
    {0x00110305u, 0, 1, 0, 1},   /* YYH 2.4 | main depth 1 | adreno 1480 passes off the rows (RP5 y13 2x) */ \
    {0x00910203u, 0, 1, 4, 1},   /* YYH 2.4 | main depth 1 | adreno 588 passes off the rows (RP5 y13 2x) */ \
    {0x0011020bu, 0, 1, 10, 1},   /* YYH 2.4 | main depth 1 | adreno 563 passes off the rows (RP5 y13 2x) */ \
    {0x0091030bu, 0, 1, 3, 1},   /* YYH 2.4 | main depth 1 | adreno 543 passes off the rows (RP5 y13 2x) */ \
    {0x00810018u, 0, 1, 8, 3},   /* YYH 2.4 | main depth 1 | adreno 255 passes off the rows (RP5 y13 2x); mali 149 (Slide harvest y14b) */ \
    {0x00110215u, 1, 1, 0, 1},   /* YYH 2.4 | dual depth 1 | adreno 17 passes off the rows (RP5 y13 2x) */ \
    {0x0010021bu, 2, 1, kRowAnyBlend, 3},   /* YYH 2.4 | rmw depth 1 | adreno 13 passes off the rows (RP5 y13 2x); mali 13 (Slide harvest y14b) */ \
    {0x0010030bu, 2, 1, kRowAnyBlend, 3},   /* YYH 2.4 | rmw depth 1 | adreno 7 passes off the rows (RP5 y13 2x); mali 7 (Slide harvest y14b) */ \
    {0x00000000u, 0, 1, 5, 3},   /* YYH 2.4 | main depth 1 | adreno 51841, mali 51841 passes off the rows (harvest y14b) */ \
    {0x00910419u, 0, 1, 9, 3},   /* YYH 2.4 | main depth 1 | adreno 41589, mali 41589, rtx5070 1599 passes off the rows (harvest y14b) */ \
    {0x00010016u, 0, 1, 1, 2},   /* YYH 2.4 | main depth 1 | mali 1017377 passes off the rows (RG Slide, harvest y14b) */ \
    {0x01010016u, 0, 1, 5, 2},   /* YYH 2.4 | main depth 1 | mali 1017377 passes off the rows (RG Slide, harvest y14b) */ \
    {0x0111021bu, 0, 1, 5, 2},   /* YYH 2.4 | main depth 1 | mali 16265 passes off the rows (RG Slide, harvest y14b) */ \
    {0x0011030bu, 0, 1, 1, 2},   /* YYH 2.4 | main depth 1 | mali 3053 passes off the rows (RG Slide, harvest y14b) */ \
    {0x0111030bu, 0, 1, 5, 2},   /* YYH 2.4 | main depth 1 | mali 3053 passes off the rows (RG Slide, harvest y14b) */ \
    {0x00110215u, 0, 1, 1, 2},   /* YYH 2.4 | main depth 1 | mali 17 passes off the rows (RG Slide, harvest y14b) */ \
    {0x01110215u, 0, 1, 5, 2},   /* YYH 2.4 | main depth 1 | mali 17 passes off the rows (RG Slide, harvest y14b) */ \
    {0x00110305u, 0, 1, 1, 2},   /* YYH 2.4 | main depth 1 | mali 17 passes off the rows (RG Slide, harvest y14b) */ \
    {0x01110305u, 0, 1, 5, 2},   /* YYH 2.4 | main depth 1 | mali 17 passes off the rows (RG Slide, harvest y14b) */ \
    {0x00030016u, 1, 1, 0, 1 | kRowDynOnly},   /* YYH 2.4 | dual depth 1 | desktop 1017377 passes off the rows (Arc A770, harvest y14b) */ \
    {0x0013021bu, 2, 1, kRowAnyBlend, 1 | kRowDynOnly},   /* YYH 2.4 | rmw depth 1 | desktop 248763 passes off the rows (Arc A770, harvest y14b) */ \
    {0x00930419u, 0, 1, 0, 1 | kRowDynOnly},   /* YYH 2.4 | main depth 1 | desktop 41589 passes off the rows (Arc A770, harvest y14b) */ \
    {0x0093021bu, 0, 1, 0, 1 | kRowDynOnly},   /* YYH 2.4 | main depth 1 | desktop 6005 passes off the rows (Arc A770, harvest y14b) */ \
    {0x0093030bu, 0, 1, 0, 1 | kRowDynOnly},   /* YYH 2.4 | main depth 1 | desktop 5991 passes off the rows (Arc A770, harvest y14b) */ \
    {0x00830018u, 0, 1, 0, 1 | kRowDynOnly},   /* YYH 2.4 | main depth 1 | desktop 149 passes off the rows (Arc A770, harvest y14b) */ \
    {0x00130215u, 1, 1, 0, 1 | kRowDynOnly},   /* YYH 2.4 | dual depth 1 | desktop 17 passes off the rows (Arc A770, harvest y14b) */ \
    {0x00130305u, 1, 1, 0, 1 | kRowDynOnly},   /* YYH 2.4 | dual depth 1 | desktop 17 passes off the rows (Arc A770, harvest y14b) */ \
    {0x0013030bu, 2, 1, kRowAnyBlend, 1 | kRowDynOnly},   /* YYH 2.4 | rmw depth 1 | desktop 7 passes off the rows (Arc A770, harvest y14b) */ \
    {0x00000016u, 0, 1, 0, 3},   /* YYH 2.4 | main depth 1 | adreno 99880, mali 99880 passes off the rows (harvest 20261129-152428, development build) */ \
    {0x00000000u, 0, 0, 5, 3},   /* YYH 2.4 | main depth 0 | adreno 16180, mali 16180 passes off the rows (harvest 20261129-152428, development build): the zero-alpha flat draw without depth; the row above it in this table is depth 1 */ \
    {0x0011021bu, 0, 1, 5, 3},   /* YYH 2.4 | main depth 1 | adreno 4180, mali 4180 passes off the rows (harvest 20261129-152428, development build) */ \
    {0x0011021du, 0, 1, 5, 3},   /* YYH 2.4 | main depth 1 | adreno 2, mali 2 passes off the rows, pack off (harvest 20261129-152428, development build) */ \
    {0x0011030du, 0, 1, 5, 3},   /* YYH 2.4 | main depth 1 | adreno 2, mali 2 passes off the rows, pack on (harvest 20261129-152428, development build) */ \
    {0x0010030bu, 0, 1, 0, 2},   /* YYH 2.4 | main depth 1 | mali 39758 passes off the rows, pack on (RG Slide, harvest 20261129-152428, development build) */ \
    {0x00030016u, 0, 1, 0, 1 | kRowDynOnly},   /* YYH 2.4 | main depth 1 | desktop 99880 passes off the rows (Arc, harvest 20261129-152428, development build) */ \
    {0x00030000u, 0, 0, 0, 1 | kRowDynOnly},   /* YYH 2.4 | main depth 0 | desktop 16180 passes off the rows (Arc, harvest 20261129-152428, development build) */ \
    {0x0013021bu, 0, 1, 0, 1 | kRowDynOnly},   /* YYH 2.4 | main depth 1 | desktop 4180 passes off the rows (Arc, harvest 20261129-152428, development build) */ \
    {0x0013030bu, 0, 1, 0, 1 | kRowDynOnly},   /* YYH 2.4 | main depth 1 | desktop 39758 passes off the rows, pack on (Arc, harvest 20261129-152428, development build) */ \

namespace nimbus::gscore::precompile {
// pipelines SLPS25499's boot set creates on the REFERENCE device class (per-draw blend, dual source, stencil); gs_hw.cpp static_asserts it.
inline constexpr std::size_t kBootPipelinesSLPS25499 = 284;   // 282 draw (24 by rule + the shared, UN5 and YYH rows of the reference class) + 2 utility; no native effects (274 -> 280 from the ten 20370 YYH rows -> 284 from the four reference-class UN5 kRowUn5Only rows added for 20370)
// The native rows do not use a stencil. The number of shader modules
// therefore differs from the shared reference set.
inline constexpr std::size_t kBootShaderModulesSLPS25499 = 4;
}
