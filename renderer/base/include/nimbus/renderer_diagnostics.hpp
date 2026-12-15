// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstdlib>

namespace nimbus::diagnostics {
// Change only messages emitted by the public API on the caller's thread.
// Errors and diagnostics in existing host sessions retain their own policy.
inline thread_local bool verbose = true;
struct PublicCall {
  const bool previous = verbose;
  PublicCall() {
    const char* opt = std::getenv("EOP_LOG");
    verbose = opt && opt[0] == '1';
  }
  ~PublicCall() { verbose = previous; }
};
}  // namespace nimbus::diagnostics
