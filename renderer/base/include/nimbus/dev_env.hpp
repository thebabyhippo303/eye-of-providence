// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// Use these accessors for development, capture and profiling settings.
// A final build compiles out the corresponding environment reads.
// gscore, native/sagas; C and C++).
//   NIMBUS_DEVENV(name)    getenv(name) in a dev or test renderer; ((const char*)0) in a final release renderer (NIMBUS_FINAL_RELEASE, which
//                          renderer/base/CMakeLists.txt defines for every renderer target), so the switch can not be set by a player, the code it
//                          feeds is dead (the compiler drops it) and the switch NAME is not in the release binary.
// Always-on timers, counters and stats lines that only a log, a report or a dev tool reads sit under #ifndef NIMBUS_FINAL_RELEASE.
// Product channels that the launchers, bootstraps, the Android app or the hosts set (NIMBUS_MOVIES, NIMBUS_CORE_VERSION, NIMBUS_THEME, ...)
// are read with getenv as before. The in-game performance overlay is a product feature and takes nothing from these.
#ifndef NIMBUS_RENDERER_DEV_ENV_HPP
#define NIMBUS_RENDERER_DEV_ENV_HPP
#include <stdlib.h>
#if defined(NIMBUS_FINAL_RELEASE) && NIMBUS_FINAL_RELEASE
#define NIMBUS_DEVENV(name) ((const char*)0)
#else
#define NIMBUS_DEVENV(name) getenv(name)
#endif
#endif
