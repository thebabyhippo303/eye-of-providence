#!/bin/bash
# Copyright (c) 2026 The Nimbus Project.
# SPDX-License-Identifier: GPL-3.0-only
# run_touch_gate.sh [OUT.json] : builds and runs the touch input gate (touch_gate.cpp) against the touch headers in SAGAS_DIR (default: this tree's
# renderer/base/native/sagas) and the PSP host's menu step (host-n6/nimbushost_psp_nav.h). Writes the record (format nimbus.touchgate.v1) to OUT.json
# (default ./touchgate.json). Exit 0 = pass. A mutated copy of the headers can be tested by pointing SAGAS_DIR / HOST_DIR at it (never edit the tree for that).
set -eu
T=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$T/../../../.." && pwd)
SAGAS_DIR=${SAGAS_DIR:-$ROOT/renderer/base/native/sagas}; HOST_DIR=${HOST_DIR:-$T}
R3=${EOP_VENDOR:-$ROOT/third_party/renderer}; I=$R3/imgui-1.91.9b-docking; SDL=$R3/SDL3-3.4.10/include; [ -d "$SDL" ] || SDL=$R3/SDL3-inc
OUT=${1:-$PWD/touchgate.json}
W=$(mktemp -d "${TMPDIR:-/tmp}/touchgate.XXXXXX"); trap 'rm -rf "$W"' EXIT
nice -n 10 g++ -std=c++20 -O1 -Wall -Wno-unused-function -DSAGAS_DIR_STR="\"$SAGAS_DIR\"" -I"$SAGAS_DIR" -I"$HOST_DIR" -I"$ROOT/renderer/base/graphics/aurora/include" -I"$ROOT/runtime/nimbus-cpu-psp/include" -I"$ROOT/runtime/nimbus-psp-hle/include" -I"$I" -I"$SDL" \
  "$T/touch_gate.cpp" "$I/imgui.cpp" "$I/imgui_draw.cpp" "$I/imgui_tables.cpp" "$I/imgui_widgets.cpp" -o "$W/touch_gate"
echo "headers: $SAGAS_DIR (android_touch.hpp $(sha256sum "$SAGAS_DIR/android_touch.hpp" | cut -c1-16), input_map.hpp $(sha256sum "$SAGAS_DIR/input_map.hpp" | cut -c1-16), psp_input.hpp $(sha256sum "$SAGAS_DIR/psp_input.hpp" | cut -c1-16)); host nav $(sha256sum "$HOST_DIR/nimbushost_psp_nav.h" | cut -c1-16)"
"$W/touch_gate" "$OUT"
