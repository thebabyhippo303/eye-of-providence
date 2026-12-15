// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// GS pixel storage modes and the properties the renderer needs from them.
#include <cstdint>

namespace nimbus::gscore {

enum Psm : uint32_t {
  PSMCT32 = 0x00, PSMCT24 = 0x01, PSMCT16 = 0x02, PSMCT16S = 0x0A, PSMT8 = 0x13, PSMT4 = 0x14, PSMT8H = 0x1B, PSMT4HL = 0x24,
  PSMT4HH = 0x2C, PSMZ32 = 0x30, PSMZ24 = 0x31, PSMZ16 = 0x32, PSMZ16S = 0x3A
};
constexpr bool psm_is_depth(uint32_t psm) { return (psm & 0x30u) == 0x30u; }
constexpr bool psm_is_indexed(uint32_t psm) { return psm == PSMT8 || psm == PSMT4 || psm == PSMT8H || psm == PSMT4HL || psm == PSMT4HH; }
constexpr bool psm_is_16(uint32_t psm) { return psm == PSMCT16 || psm == PSMCT16S || psm == PSMZ16 || psm == PSMZ16S; }
constexpr bool psm_is_24(uint32_t psm) { return psm == PSMCT24 || psm == PSMZ24; }
constexpr bool psm_valid(uint32_t psm) { return psm == PSMCT32 || psm == PSMCT24 || psm == PSMCT16 || psm == PSMCT16S || psm == PSMT8 || psm == PSMT4 || psm == PSMT8H || psm == PSMT4HL || psm == PSMT4HH || psm == PSMZ32 || psm == PSMZ24 || psm == PSMZ16 || psm == PSMZ16S; }
constexpr uint32_t csm1_index(uint32_t i) { const uint32_t sub = i & 0x18u; return (sub == 0x08u || sub == 0x10u) ? (i ^ 0x18u) : i; }

}  // namespace nimbus::gscore
