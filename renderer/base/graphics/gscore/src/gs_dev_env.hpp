// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// gs_dev_env.hpp (2.2 NOPROF, PARITY rule 6.4): gscore's dev-switch accessor, the renderer's one (include/nimbus/dev_env.hpp):
// NIMBUS_DEVENV(name) = getenv(name) in a dev / test renderer, ((const char*)0) in a final release renderer (NIMBUS_FINAL_RELEASE).
// gscore files read every GSCORE_* / SAGAS_GPU_PROF / dev switch through it; per-frame and per-draw timers sit under #ifndef NIMBUS_FINAL_RELEASE.
#ifndef GSCORE_GS_DEV_ENV_HPP
#define GSCORE_GS_DEV_ENV_HPP
#include "../../../include/nimbus/dev_env.hpp"
#endif
