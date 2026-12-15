#!/bin/bash
# Copyright (c) 2026 The Nimbus Project.
# SPDX-License-Identifier: GPL-3.0-only
# AOT boot lock test: compiles lock_abort_test.cpp (header-only dependency: include/nimbus/pipeline_events.hpp) and runs it.
# usage: run_lock_test.sh [BUILD_DIR]      exit 0 = every check passed
set -u
here=$(cd "$(dirname "$0")" && pwd)
out=${1:-$(mktemp -d)}
mkdir -p "$out"
${CXX:-g++} -std=c++20 -O1 -Wall -Wextra -pthread "$here/lock_abort_test.cpp" -o "$out/aot_lock_abort_test" || { echo "aot lock test: COMPILE FAILED"; exit 1; }
"$out/aot_lock_abort_test"
