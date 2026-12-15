// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// GP state dumps: one compact JSON object per line (JSONL) for each planned draw or EFB copy, so two renderers
// run in lockstep can be diffed event by event. Diagnostics only; nothing on the render path calls these.
#include "nimbus/gxcore/shader.hpp"

#include <cstdio>
#include <cstdint>
#include <string>

namespace nimbus::gxcore {

// Bumped whenever a field changes meaning or disappears (new fields alone do not bump it).
inline constexpr int kGpStateSchemaVersion{1};

// Per-event context the caller supplies. frame_index: the presented frame number; draw_index: the running draw count
// of the process; event_kind: "draw", "copy", or "clear" (a copy with clear set and no texture target); primitive:
// the raw primitive opcode (command byte with the 3 VAT bits masked off), known only when has_primitive is set.
struct GpStateDumpMeta final {
  std::uint32_t frame_index{}, draw_index{};
  const char* event_kind{"draw"};
  std::uint8_t primitive{};
  bool has_primitive{};
};

// The event as one JSON object in text, without the newline; empty on failure. Plans with ok == false are dumped too
// (with their skip reason).
std::string copy_state_json(const EfbCopyCommand& copy, const GpStateDumpMeta& info = GpStateDumpMeta{});
std::string plan_state_json(const DrawPlan& draw, const GpStateDumpMeta& info = GpStateDumpMeta{});

// The same object written to `stream`, followed by a newline. False when the stream is null or the write fails.
bool dump_copy_line(std::FILE* stream, const EfbCopyCommand& copy,
                               const GpStateDumpMeta& info = GpStateDumpMeta{});
bool dump_plan_line(std::FILE* stream, const DrawPlan& draw, const GpStateDumpMeta& info = GpStateDumpMeta{});

}  // namespace nimbus::gxcore
