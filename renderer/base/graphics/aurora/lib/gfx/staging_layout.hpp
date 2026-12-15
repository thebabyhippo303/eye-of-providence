// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
namespace aurora::gfx {
enum class SharedStagingProfile { Default, ExternalPicture };
// Initial slices only. ByteBuffer's existing owned spill and grow_shared_buffer
// handle larger actual work; this is never a cap, omission or failure policy.
struct SharedStagingLayout {
  std::array<uint64_t,5> sizes{}; // vertex, uniform, index, storage, texture
  constexpr uint64_t offset(size_t channel) const {
    uint64_t n=0;for(size_t i=0;i<channel&&i<sizes.size();++i)n+=sizes[i];return n;
  }
  constexpr uint64_t bytes() const { return offset(sizes.size()); }
  constexpr uint64_t destinations() const { return offset(4); }
  constexpr uint64_t allocation_budget(size_t staging_count) const {
    return destinations()+bytes()*staging_count;
  }
  constexpr SharedStagingLayout external_picture() const {
    auto out=*this;
    constexpr uint64_t initial[4]={1u<<20,1u<<20,256u<<10,256u<<10};
    for(size_t i=0;i<4;i++)if(out.sizes[i]>initial[i])out.sizes[i]=initial[i];
    // Keep the existing texture slice/dedicated-upload boundary unchanged.
    return out;
  }
};
class SharedStagingState {
 public:
  constexpr explicit SharedStagingState(SharedStagingLayout defaults):defaults_(defaults),layout_(defaults){}
  constexpr bool configure(SharedStagingProfile p) {
    if(active_)return false;profile_=p;return true;
  }
  constexpr bool begin() {
    if(active_)return false;
    layout_=profile_==SharedStagingProfile::ExternalPicture?defaults_.external_picture():defaults_;
    active_=true;return true;
  }
  constexpr void end() { active_=false;profile_=SharedStagingProfile::Default;layout_=defaults_; }
  constexpr const SharedStagingLayout& layout() const { return layout_; }
  constexpr bool active() const { return active_; }
 private:
  SharedStagingLayout defaults_,layout_;
  SharedStagingProfile profile_=SharedStagingProfile::Default;
  bool active_=false;
};
// Called before Aurora initialization; shutdown restores the default profile.
// Internal C++ API, not part of the shared host/renderer POD ABI.
bool configure_shared_staging(SharedStagingProfile profile) noexcept;
} // namespace aurora::gfx
