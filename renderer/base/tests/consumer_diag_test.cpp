// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// Rule 6.4. Dev: the diagnostic name is compiled in. Final: the macro drops it.
#include "nimbus/consumer_diag.hpp"
#include <cstdio>
int main() {
  const char* v = NIMBUS_DIAG_GETENV("NIMBUS_DIAGNOSTICS");
#if defined(NIMBUS_FINAL_RELEASE) && NIMBUS_FINAL_RELEASE
  if (v != nullptr || kConsumerDiagnostics) return 1;
  std::puts("final: diagnostics compiled out");
#else
  if (!kConsumerDiagnostics) return 1;
  (void)v;
  std::puts("dev: diagnostics compiled in");
#endif
  return 0;
}
