// SPDX-License-Identifier: GPL-3.0-only
// Eye of Providence: a frame with no stencil rule named, through every way a host creates and configures the PS2 core.
// The synthetic packet is standard_frame.cpp's (original, no game data). Each case runs in its own process, so an abort is seen
// as a failed case, and GSCORE_STENCIL_RULE (read once per process) can differ between cases.
#include "gscore/gs_precompile.hpp"
#include "gscore/gs_renderer.hpp"
#include "gecore_gpu_util.hpp"
#include <array>
#include <memory>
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
}  // namespace

#include "ps2_graphics.h"
#include <cstdlib>
#include <cstring>
#include <string>
#include <csignal>
#include <sys/wait.h>
#include <unistd.h>

namespace {
const uint32_t kColor = 0x803264c8u;
Packet frame() { Packet p; p.head.frame_seq = p.head.field = 1; for (auto& v : p.vertices) v.col = v.fcol = kColor; return p; }

// The triangle covers (16,16) in its colour; (54,54) stays black.
bool pixels_ok(const std::vector<uint8_t>& rgba, unsigned w, unsigned h, const char* name) {
  if (w != 64 || h != 64 || rgba.size() != size_t(w) * h * 4) { std::fprintf(stderr, "%s: picture %ux%u\n", name, w, h); return false; }
  for (unsigned point : {16u, 54u}) {
    const uint8_t* px = rgba.data() + 4 * (point * w + point);
    const uint32_t rgb = point == 16 ? kColor : 0;
    for (unsigned c = 0; c < 3; ++c)
      if (px[c] != ((rgb >> (8 * c)) & 255u)) { std::fprintf(stderr, "%s: (%u,%u) channel %u got %u\n", name, point, point, c, unsigned(px[c])); return false; }
  }
  return true;
}

// A C++ host: GsRenderer built and given options that name no stencil rule.
int cpp_host(bool set_options, gs::StencilRule want) {
  GpuCtx gpu; if (!gpu_open(gpu)) return 20;
  gs::GsRenderer r(gpu.device, gpu.queue, 0);
  if (set_options) { gs::GsRenderOptions o; o.scale = 1; r.set_options(o); }
  if (r.options().stencil_rule != want) { std::fprintf(stderr, "rule %s, wanted %s\n", gs::stencil_rule_name(r.options().stencil_rule), gs::stencil_rule_name(want)); return 21; }
  Packet p = frame();
  if (!r.render(&p.head, sizeof p)) return 22;
  std::vector<uint8_t> rgba; unsigned w = 0, h = 0;
  if (!r.read_picture(gpu.instance, &rgba, &w, &h) || !pixels_ok(rgba, w, h, "GsRenderer")) return 23;
  return gpu.errors ? 24 : 0;
}

// A C host: the standalone nimbus_ps2_gfx_* API, configured or not.
int c_host(bool configure) {
  GpuCtx gpu; if (!gpu_open(gpu)) return 30;
  std::unique_ptr<NimbusPs2Gfx, decltype(&nimbus_ps2_gfx_destroy)> holder(
      nimbus_ps2_gfx_create(gpu.device.Get(), gpu.queue.Get()), nimbus_ps2_gfx_destroy);
  NimbusPs2Gfx* g = holder.get();
  if (!g) return 31;
  if (configure) { const NimbusPs2GfxConfig c{1, 0, 0, 0}; nimbus_ps2_gfx_configure(g, &c); }
  Packet p = frame();
  NimbusGsFrameRef ref{}; ref.frame = &p.head;
  const int drawn = nimbus_ps2_gfx_frame(g, &ref);
  NimbusPs2GfxStats st{}; nimbus_ps2_gfx_stats(g, &st);
  uint32_t w = 0, h = 0; void* tex = nimbus_ps2_gfx_picture(g, &w, &h);
  if (drawn != 1 || st.presented != 1 || !tex || w != 64 || h != 64) { std::fprintf(stderr, "C API: drawn %d presented %llu picture %p %ux%u\n", drawn, (unsigned long long)st.presented, tex, w, h); return 32; }
  return gpu.errors ? 34 : 0;
}

struct Case { const char* name; const char* game_id; const char* env_rule; int (*run)(); };
void case_env(const Case& c) {
  if (c.game_id) setenv("NIMBUS_GAME_ID", c.game_id, 1); else unsetenv("NIMBUS_GAME_ID");
  if (c.env_rule) setenv("GSCORE_STENCIL_RULE", c.env_rule, 1); else unsetenv("GSCORE_STENCIL_RULE");
}
int run_case(const Case& c) {
  std::fflush(nullptr);   // (nothing buffered is copied into the child)
  const pid_t pid = fork();
  if (pid == 0) {
    case_env(c);
    alarm(120);   // (a case that hangs is ended and reported, not waited for)
    const int code = c.run();
    std::fflush(nullptr);
    _exit(code);
  }
  int status = 0; waitpid(pid, &status, 0);
  if (WIFSIGNALED(status)) { std::printf("FAIL %-52s killed by signal %d%s\n", c.name, WTERMSIG(status), WTERMSIG(status) == SIGABRT ? " (abort)" : WTERMSIG(status) == SIGALRM ? " (hung 120 s)" : ""); return 1; }
  const int code = WEXITSTATUS(status);
  std::printf("%s %-52s%s\n", code ? "FAIL" : "ok  ", c.name, code ? (" exit " + std::to_string(code)).c_str() : "");
  return code ? 1 : 0;
}
}  // namespace

int main(int argc, char** argv) {
  const Case cases[] = {
    {"C++ GsRenderer, no options, no ID", nullptr, nullptr, [] { return cpp_host(false, gs::StencilRule::Keep); }},
    {"C++ GsRenderer, options without a rule, no ID", nullptr, nullptr, [] { return cpp_host(true, gs::StencilRule::Keep); }},
    {"C++ GsRenderer, GSCORE_STENCIL_RULE=live", nullptr, "live", [] { return cpp_host(true, gs::StencilRule::Live); }},
    {"C++ GsRenderer, GSCORE_STENCIL_RULE=bogus (keep)", nullptr, "bogus", [] { return cpp_host(true, gs::StencilRule::Keep); }},
    {"C API, created only, no ID", nullptr, nullptr, [] { return c_host(false); }},
    {"C API, configured, no ID", nullptr, nullptr, [] { return c_host(true); }},
    {"C API, configured, unregistered ID 'untitled'", "untitled", nullptr, [] { return c_host(true); }},
    {"C API, configured, registered ID SLUS21678", "SLUS21678", nullptr, [] { return c_host(true); }},
  };
  const size_t n = sizeof cases / sizeof cases[0];
  if (argc == 2) {   // one case in this process (for a debugger): no fork
    const size_t i = std::strtoul(argv[1], nullptr, 10);
    if (i >= n) return 2;
    case_env(cases[i]);
    const int code = cases[i].run();
    std::printf("%s exit %d\n", cases[i].name, code);
    return code;
  }
  unsigned failed = 0;
  for (const Case& c : cases) failed += run_case(c);
  std::printf("No stencil rule named: %u of %zu cases failed\n", failed, sizeof cases / sizeof cases[0]);
  return failed ? 1 : 0;
}
