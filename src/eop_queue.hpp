// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <webgpu/webgpu_cpp.h>
#include <cstdint>
#include <memory>

namespace eop {
// The callback can outlive a timed-out WaitAny. Keep its result off the stack.
inline bool drain(const wgpu::Instance& instance, const wgpu::Queue& queue, unsigned timeout_ms) noexcept try {
  if (!instance || !queue) return false;
  auto done = std::make_shared<bool>(false);
  auto fence = queue.OnSubmittedWorkDone(wgpu::CallbackMode::WaitAnyOnly,
      [done](wgpu::QueueWorkDoneStatus status, wgpu::StringView) {
        *done = status == wgpu::QueueWorkDoneStatus::Success;
      });
  const auto status = instance.WaitAny(fence, uint64_t(timeout_ms) * 1000000ull);
  instance.ProcessEvents();
  return status == wgpu::WaitStatus::Success && *done;
} catch (...) {
  return false;
}

inline void release(wgpu::Instance& instance, wgpu::Adapter& adapter,
                    wgpu::Device& device, wgpu::Queue& queue) {
  queue = nullptr;
  if (instance) instance.ProcessEvents();
  device = nullptr;
  adapter = nullptr;
  if (instance) instance.ProcessEvents();
  instance = nullptr;
}
}  // namespace eop
