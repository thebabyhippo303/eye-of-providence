// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <webgpu/webgpu_cpp.h>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace eop {
// Keep driver diagnostics bounded and copy only the first line. This is also
// used from device callbacks where allocating a string can itself fail.
template<std::size_t N>
inline void first_line(char (&out)[N], wgpu::StringView message) noexcept {
  std::size_t n = 0;
  while (message.data && n + 1 < N && n < message.length) {
    const char c = message.data[n];
    if (!c || c == '\n' || c == '\r') break;
    out[n++] = c;
  }
  out[n] = 0;
}

struct FrameStatus {
  bool answered = false;
  bool invalid = false;
  bool encoded = false;
  bool threw = false;
  char reason[240]{};
};

// There is one matching pop even when command construction throws. A timed-out
// WaitAny may leave the callback pending until a later poll or device shutdown.
template<class Encode>
inline FrameStatus checked_frame(const wgpu::Instance& instance, const wgpu::Device& device,
                                 std::uint64_t timeout_ns, Encode encode) {
  auto status = std::make_shared<FrameStatus>();
  device.PushErrorScope(wgpu::ErrorFilter::Validation);
  try {
    status->encoded = encode();
  } catch (...) {
    status->threw = true;
  }
  const auto f = device.PopErrorScope(wgpu::CallbackMode::WaitAnyOnly,
      [status](wgpu::PopErrorScopeStatus result, wgpu::ErrorType type, wgpu::StringView message) {
        status->answered = result == wgpu::PopErrorScopeStatus::Success;
        status->invalid = type != wgpu::ErrorType::NoError;
        if (status->invalid) first_line(status->reason, message);
      });
  if (instance.WaitAny(f, timeout_ns) != wgpu::WaitStatus::Success) return {};
  return *status;
}
} // namespace eop
