#!/bin/bash
# Copyright (c) 2026 The Nimbus Project.
# SPDX-License-Identifier: GPL-3.0-only
# GS 2.0: build and run mask_test.cpp against the tree's netplay_ui.hpp (g++ and the vendored ImGui / SDL3 headers only). Exit 0 = all pass.
set -eu; T=$(cd "$(dirname "$0")" && pwd); ROOT=$(cd "$T/../../../.." && pwd); S=$ROOT/renderer/base/native/sagas; R3=${EOP_VENDOR:-$ROOT/third_party/renderer}; I=$R3/imgui-1.91.9b-docking
W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
g++ -std=c++20 -O1 -I"$S" -I"$I" -I"$R3/SDL3-3.4.10/include" "$T/mask_test.cpp" "$I/imgui.cpp" "$I/imgui_draw.cpp" "$I/imgui_tables.cpp" "$I/imgui_widgets.cpp" -o "$W/t"
"$W/t"
