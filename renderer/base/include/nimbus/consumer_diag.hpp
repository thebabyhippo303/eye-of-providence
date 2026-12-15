// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#ifndef NIMBUS_CONSUMER_DIAG_HPP
#define NIMBUS_CONSUMER_DIAG_HPP
#include <cstdlib>
// Rule 6.4: frame capture, session diagnostics, GPU/CPU profiling, slow-frame
// logging and row harvest exist only in a dev renderer. A final release build
// (CMake NIMBUS_FINAL_RELEASE=ON) compiles those names out. The player FPS
// overlay is a product feature and is not this flag.
//
// NIMBUS_DIAG_GETENV drops its argument in a final build, so the diagnostic
// name is not in the packaged library. Dev builds pass it to getenv.
#if defined(NIMBUS_FINAL_RELEASE) && NIMBUS_FINAL_RELEASE
inline constexpr bool kConsumerDiagnostics = false;
#define NIMBUS_DIAG_GETENV(name) ((const char*)nullptr)
#else
inline constexpr bool kConsumerDiagnostics = true;
#define NIMBUS_DIAG_GETENV(name) std::getenv(name)
#endif
#endif
