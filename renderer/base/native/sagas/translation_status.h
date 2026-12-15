// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstdint>
#include <string>
namespace nimbus::sagas {
struct TranslationStatus {
  bool configured=false, loaded=false, candidate=false;
  unsigned keys=0; std::uint64_t hits=0;
  std::string source, target, message;
};
#if defined(NIMBUS_PSP_GE) && NIMBUS_PSP_GE
TranslationStatus translation_status();
#else
inline TranslationStatus translation_status() { return {}; }
#endif
}
