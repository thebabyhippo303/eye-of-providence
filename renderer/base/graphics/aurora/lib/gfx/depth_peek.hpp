#pragma once

#include "common.hpp"

#include <vector>

namespace aurora::gfx::depth_peek {

void initialize();
void shutdown();

// Whether depth read-back runs at all (the host may have it off).
bool available() noexcept;
// One value (GXPeekZ); served after the next submit.
void request_snapshot() noexcept;
bool read_latest(uint16_t x, uint16_t y, uint32_t& z) noexcept;
// The whole frame's depth plane (Z24 in bits 0-23, width x height), once per request; served after the next submit.
bool take_plane(const uint32_t** plane, uint32_t* w, uint32_t* h) noexcept;
void request_plane() noexcept;

void encode_frame_snapshot(const wgpu::CommandEncoder& cmd, const wgpu::TextureView& depthView,
                           wgpu::Extent3D sourceSize, uint32_t msaaSamples) noexcept;
void after_submit() noexcept;

namespace testing {
void reset() noexcept;
bool snapshot_requested() noexcept;
void set_latest(uint32_t width, uint32_t height, const std::vector<uint32_t>& data);
} // namespace testing

} // namespace aurora::gfx::depth_peek
