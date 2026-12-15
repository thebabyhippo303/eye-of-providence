// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// Only the pad and memory view declarations used by the touch test.
#pragma once
#include <stdint.h>
typedef struct NimbusPspMachine NimbusPspMachine;
typedef struct NimbusPspPad { uint32_t buttons; uint8_t lx, ly, flags, reserved; } NimbusPspPad;
typedef struct NimbusPspMemoryView {
  uint8_t* base;                            /* host address of guest address 0 (after masking) */
  uint32_t mask;                            /* NIMBUS_PSP_ADDR_MASK */
  uint32_t ram_base, ram_bytes, vram_base, vram_bytes, scratch_base, scratch_bytes;
} NimbusPspMemoryView;
void nimbus_psp_machine_memory(const NimbusPspMachine*, NimbusPspMemoryView* out);
