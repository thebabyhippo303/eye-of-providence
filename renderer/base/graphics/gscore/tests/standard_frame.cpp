// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// Eye of Providence - original synthetic GS packet. No game data or device capture.
#include "gscore/gs_precompile.hpp"
#include "gscore/gs_renderer.hpp"
#include "gecore_gpu_util.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace {
namespace gs = nimbus::gscore;
template<class T, uint16_t Tag> struct Record {
  NimbusGsRecord meta{Tag, 0, sizeof(NimbusGsRecord) + sizeof(T)};
  T data{};
};
struct Packet {
  NimbusGsFrameHeader head{};
  Record<NimbusGsState, NGS_STATE> state;
  Record<NimbusGsTarget, NGS_TARGET> target;
  Record<NimbusGsDraw, NGS_DRAW> draw;
  Record<NimbusGsDisplay2, NGS_DISPLAY2> display;
  std::array<NimbusGsVertex,3> vertices{};
  Packet() {
    head.magic = NIMBUS_GS_FRAME_MAGIC;
    head.version = NIMBUS_GS_STREAM_VERSION_3;
    head.header_bytes = sizeof(head);
    head.total_bytes = sizeof(Packet);
    head.record_count = 4;
    head.record_bytes = sizeof(state)+sizeof(target)+sizeof(draw)+sizeof(display);
    head.blob_offset = offsetof(Packet,vertices);
    head.blob_bytes = sizeof(vertices);
    head.display_target = target.data.id = 0;
    state.data.colclamp = 1;
    state.data.scissor_1 = (63ull << 16) | (63ull << 48);
    state.data.frame_1 = 1u << 16;
    state.data.test_1 = 3u << 16; // depth test always, depth writes disabled
    target.data.fbw = 64;
    target.data.zmsk = 1;
    target.data.zbp_block = 256;
    target.data.z_psm = 0x30;
    draw.data.texture_id = NIMBUS_GS_NONE;
    draw.data.prim_type = draw.data.prim_reg = 3;
    draw.data.vertex_count = vertices.size();
    draw.data.vtx_bytes = sizeof(vertices);
    display.data.pmode = 1;
    display.data.dispfb1 = 1u << 9;
    display.data.display1 = (63ull << 32) | (63ull << 44);
    for (size_t i=0; i<vertices.size(); ++i) {
      auto& v=vertices[i];
      v.pos[0] = i==1 ? 56.f : 8.f;
      v.pos[1] = i==2 ? 56.f : 8.f;
      v.stqf[2]=1.f;
    }
  }
};
static_assert(offsetof(Packet,vertices) == sizeof(NimbusGsFrameHeader) +
              4*sizeof(NimbusGsRecord) + sizeof(NimbusGsState) +
              sizeof(NimbusGsTarget) + sizeof(NimbusGsDraw) + sizeof(NimbusGsDisplay2));

bool check(GpuCtx& gpu, const gs::precompile::GameChoice& game) {
  const auto flags=gs::precompile::game_gs21(game.id);
  gs::GsRenderer renderer(gpu.device,gpu.queue,flags);
  gs::GsRenderOptions options;
  options.gs21=flags;
  options.stencil_rule=game.stencil;
  Packet packet;
  unsigned checked=0;
  for (unsigned scale : {1u,2u}) {
    options.scale=scale;
    renderer.set_options(options);
    for (uint32_t color : {0x803264c8u,0x80ae4020u}) {
      ++packet.head.frame_seq;
      packet.head.field=packet.head.frame_seq;
      for (auto& v:packet.vertices) v.col=v.fcol=color;
      if (!renderer.render(&packet.head,sizeof(packet))) return false;
      std::vector<uint8_t> rgba;
      unsigned w=0,h=0;
      if (!renderer.read_picture(gpu.instance,&rgba,&w,&h)) return false;
      if (w!=64*scale || h!=64*scale || rgba.size()!=size_t(w)*h*4) {
        std::fprintf(stderr,"Unexpected picture at %ux: %ux%u\n",scale,w,h);
        return false;
      }
      for (auto point : {16u,54u}) {
        auto px = rgba.data()+4*(point*scale*w+point*scale);
        const uint32_t rgb=point==16 ? color : 0;
        for(unsigned c=0;c<3;++c) {
          if (px[c]!=((rgb>>(8*c))&255u)) {
            std::fprintf(stderr,"%s, scale %u, (%u,%u), channel %u: got %u expected %u\n",
                        game.id.data(),scale,point,point,c,unsigned(px[c]),(rgb>>(8*c))&255u);
            return false;
          }
        }
        checked++;
      }
    }
  }
  std::printf("%s: %u pixel comparisons across 4 frames at 1x and 2x\n",game.id.data(),checked);
  return renderer.stats().presented==4 && !renderer.stats().invalid_frames && !gpu.errors;
}
}
int main() {
  GpuCtx gpu;
  if (!gpu_open(gpu)) return 2;
  std::printf("GS offscreen device %s\n",gpu.adapter_name.c_str());
  // The generic path must work without a registered title or a stencil override.
  const gs::precompile::GameChoice generic{"generic", gs::precompile::stencil_for({})};
  unsigned failures=check(gpu, generic) ? 0u : 1u;
  for (const auto& profile : gs::precompile::kGameChoices) {
    if (!check(gpu,profile)) {
      std::fprintf(stderr,"FAIL %s\n",profile.id.data());
      ++failures;
    }
  }
  std::printf("Standard GS frames: %u failed, %u GPU errors\n",failures,gpu.errors);
  return (failures || gpu.errors) ? 1 : 0;
}
