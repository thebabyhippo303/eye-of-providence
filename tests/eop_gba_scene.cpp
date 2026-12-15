// SPDX-License-Identifier: GPL-3.0-only
// eop_open("gba")'s backend on its own device (aurora's window globals stay empty): the original scene (examples/scene_gba)
// drawn by the console's GPU compositor, read back and checked; the --dawn edit changes only the sky; the same packet twice
// gives the same picture; scale 2 is scale 1 doubled; every malformed packet is refused with its own reason.
//   eop_gba_scene EYE.nagb DAWN.nagb [OUT_DIR]   (OUT_DIR: eye.rgba and dawn.rgba, raw 240x160 RGBA8, for a baseline)
#include "../src/eop_backend.hpp"
#include <providence/agb_frame.h>
#include "../renderer/base/native/sagas/agb_compositor.h"
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace aurora::webgpu { wgpu::Device g_device; wgpu::Queue g_queue; wgpu::Instance g_instance; }   // left empty on purpose

namespace {
unsigned failures = 0;
void check(bool ok, const std::string& what) { std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str()); failures += !ok; }
std::vector<uint8_t> load(const char* path) { std::ifstream f(path, std::ios::binary); return {std::istreambuf_iterator<char>(f), {}}; }
unsigned c8(unsigned v) { return (v * 255 + 15) / 31; }   // the console's 5-bit colour as 8 bits, rounded (a GPU's unorm
bool near(unsigned got, unsigned want) { return got + 1 >= want && got <= want + 1; }   // rounding may differ by 1 between vendors
struct Site { const char* name; unsigned x, y; unsigned night[3], dawn[3]; };

bool open_gpu(eop::Gpu& gpu) {
  const wgpu::InstanceFeatureName feature = wgpu::InstanceFeatureName::TimedWaitAny;
  const wgpu::InstanceDescriptor id{.requiredFeatureCount = 1, .requiredFeatures = &feature};
  gpu.instance = wgpu::CreateInstance(&id);
  const wgpu::RequestAdapterOptions options{.backendType = wgpu::BackendType::Vulkan};
  auto a = gpu.instance.RequestAdapter(&options, wgpu::CallbackMode::WaitAnyOnly,
      [&](wgpu::RequestAdapterStatus s, wgpu::Adapter v, wgpu::StringView) { if (s == wgpu::RequestAdapterStatus::Success) gpu.adapter = std::move(v); });
  gpu.instance.WaitAny(a, 5000000000);
  if (!gpu.adapter) return false;
  wgpu::DeviceDescriptor dd;
  dd.SetUncapturedErrorCallback([](const wgpu::Device&, wgpu::ErrorType, wgpu::StringView m) { std::fprintf(stderr, "GPU: %.*s\n", int(m.length), m.data); ++failures; });
  auto d = gpu.adapter.RequestDevice(&dd, wgpu::CallbackMode::WaitAnyOnly,
      [&](wgpu::RequestDeviceStatus s, wgpu::Device v, wgpu::StringView) { if (s == wgpu::RequestDeviceStatus::Success) gpu.device = std::move(v); });
  gpu.instance.WaitAny(d, 5000000000);
  if (!gpu.device) return false;
  gpu.queue = gpu.device.GetQueue();
  wgpu::AdapterInfo info; gpu.adapter.GetInfo(&info);
  std::printf("GPU %.*s\n", int(info.device.length), info.device.data);
  return true;
}
bool draw(eop::Backend& b, const std::vector<uint8_t>& packet, std::vector<uint8_t>& rgba) {
  std::string error;
  if (!b.submit(packet.data(), packet.size(), error) || !b.read_rgba8(rgba, error)) { std::printf("  %s\n", error.c_str()); return false; }
  return true;
}
}  // namespace

int main(int argc, char** argv) {
  if (argc != 3 && argc != 4) { std::fprintf(stderr, "usage: %s EYE.nagb DAWN.nagb [OUT_DIR]\n", argv[0]); return 2; }
  const auto eye = load(argv[1]), dawn = load(argv[2]);
  check(eye.size() == sizeof(EopAgbHeader) + sizeof(EopAgbSpan) && dawn.size() == eye.size(), "both packets are one 160-line span");
  eop::Gpu gpu;
  if (!open_gpu(gpu)) { std::puts("FAIL no Vulkan device"); return 1; }
  {
    std::string error;
    auto one = eop::make_gba(gpu, 1, error);
    check(one && one->width() == 240 && one->height() == 160, "make_gba on the context's own device, 240x160 at scale 1" + (error.empty() ? "" : ": " + error));
    if (!one) return 1;
    std::vector<uint8_t> a, b, c;
    check(draw(*one, eye, a) && draw(*one, dawn, b) && draw(*one, eye, c), "eye, dawn, eye drawn and read back in one context");
    check(!a.empty() && a == c, "the same packet twice gives the same picture");
    if (argc == 4)
      for (auto [name, image] : {std::pair{"/eye.rgba", &a}, std::pair{"/dawn.rgba", &b}}) {
        std::ofstream out(std::string(argv[3]) + name, std::ios::binary);
        out.write(reinterpret_cast<const char*>(image->data()), std::streamsize(image->size()));
      }
    const Site sites[] = {
      {"sky, top row", 9, 1, {c8(1), c8(1), c8(6)}, {c8(10), c8(6), c8(12)}},
      {"star", 3, 3, {c8(31), c8(31), c8(24)}, {c8(31), c8(28), c8(20)}},
      {"sky, bottom row", 4, 150, {c8(6), c8(7), c8(18)}, {c8(31), c8(25), c8(12)}},
      {"sky through the sprite's corner", 90, 38, {c8(2), c8(2), c8(9)}, {c8(16), c8(8), c8(10)}},
      {"pyramid brick", 120, 150, {c8(22), c8(17), c8(9)}, {c8(22), c8(17), c8(9)}},
      {"Eye, pupil", 120, 48, {c8(2), c8(2), c8(6)}, {c8(2), c8(2), c8(6)}},
      {"Eye, iris", 124, 48, {c8(4), c8(19), c8(19)}, {c8(4), c8(19), c8(19)}},
      {"Eye, white", 132, 48, {c8(31), c8(30), c8(26)}, {c8(31), c8(30), c8(26)}},
      {"Eye, gold, inside", 120, 28, {c8(14), c8(10), c8(2)}, {c8(14), c8(10), c8(2)}},
      {"Eye, gold edge over the pyramid (OBJ priority)", 120, 67, {c8(31), c8(25), c8(8)}, {c8(31), c8(25), c8(8)}},
    };
    for (const Site& s : sites) {
      const uint8_t* p = a.data() + (s.y * 240 + s.x) * 4;
      const uint8_t* q = b.data() + (s.y * 240 + s.x) * 4;
      bool ok = p[3] == 255 && q[3] == 255;
      for (unsigned k = 0; k < 3; k++) ok &= near(p[k], s.night[k]) && near(q[k], s.dawn[k]);
      check(ok, std::string(s.name) + " (" + std::to_string(s.x) + "," + std::to_string(s.y) + "): night " + std::to_string(p[0]) + "," +
                std::to_string(p[1]) + "," + std::to_string(p[2]) + " dawn " + std::to_string(q[0]) + "," + std::to_string(q[1]) + "," + std::to_string(q[2]));
    }
    // The edit changes only the sky: every unchanged pixel lies in the pyramid's or the Eye's box, and those hold most of them.
    unsigned changed = 0, stray = 0;
    for (unsigned y = 0; y < 160; y++)
      for (unsigned x = 0; x < 240; x++) {
        const bool same = !std::memcmp(a.data() + (y * 240 + x) * 4, b.data() + (y * 240 + x) * 4, 4);
        const bool shapes = (x >= 88 && x < 152 && y >= 8 && y < 72) || (x >= 24 && x < 216 && y >= 64);
        changed += !same;
        stray += same && !shapes;
      }
    check(stray == 0 && changed > 20000 && changed < 38400, "--dawn changed " + std::to_string(changed) + " sky pixels, " + std::to_string(stray) + " unchanged outside the shapes");

    // Scale 2 is scale 1 doubled (original tiles, nearest).
    auto two = eop::make_gba(gpu, 2, error);
    std::vector<uint8_t> d;
    bool doubled = two && two->width() == 480 && two->height() == 320 && draw(*two, eye, d);
    for (unsigned y = 0; doubled && y < 320; y++)
      for (unsigned x = 0; x < 480; x++)
        if (std::memcmp(d.data() + (y * 480 + x) * 4, a.data() + ((y / 2) * 240 + x / 2) * 4, 4)) { doubled = false; break; }
    check(doubled, "scale 2 (480x320) is scale 1 doubled");

    // Malformed packets: each refused with its own reason, and the context still draws afterwards.
    auto refused = [&](std::vector<uint8_t> p, const char* expect, const char* name) {
      std::string why;
      const bool no = !one->submit(p.data(), p.size(), why);
      check(no && why.find(expect) != std::string::npos, std::string("refused: ") + name + " -> \"" + why + "\"");
    };
    auto put16 = [](std::vector<uint8_t>& p, size_t at, unsigned v) { p[at] = uint8_t(v); p[at + 1] = uint8_t(v >> 8); };
    auto put32 = [](std::vector<uint8_t>& p, size_t at, uint32_t v) { for (unsigned i = 0; i < 4; i++) p[at + i] = uint8_t(v >> (8 * i)); };
    { auto p = eye; p[0] = 'X'; refused(p, "bad magic", "bad magic"); }
    { auto p = eye; put32(p, 8, 2); refused(p, "version 2", "version 2"); }
    { auto p = eye; put32(p, 12, 0); refused(p, "span_count", "span_count 0"); }
    { auto p = eye; put32(p, 12, 161); refused(p, "span_count", "span_count 161"); }
    { auto p = eye; p.pop_back(); refused(p, "short", "one byte short"); }
    { auto p = eye; p.push_back(0); refused(p, "follow the last span", "a trailing byte"); }
    { auto p = eye; put32(p, 16 + 4, 7); refused(p, "reserved", "reserved field 7"); }
    { auto p = eye; put16(p, 16 + 2, 0); refused(p, "0 lines", "a span of 0 lines"); }
    { auto p = eye; put16(p, 16 + 2, 159); refused(p, "end at line 159", "lines 0..158 only"); }
    {   // two spans: 0..79 then 81..159 (a gap), and 0..80 then 80..159 (an overlap)
      std::vector<uint8_t> two_spans(eye.begin(), eye.end());
      two_spans.insert(two_spans.end(), eye.begin() + 16, eye.end());
      put32(two_spans, 12, 2);
      auto gap = two_spans; put16(gap, 16 + 2, 80); put16(gap, 16 + sizeof(EopAgbSpan), 81); put16(gap, 16 + sizeof(EopAgbSpan) + 2, 79);
      refused(gap, "gap", "a gap between spans");
      auto over = two_spans; put16(over, 16 + 2, 81); put16(over, 16 + sizeof(EopAgbSpan), 80); put16(over, 16 + sizeof(EopAgbSpan) + 2, 80);
      refused(over, "overlap", "overlapping spans");
      auto good = two_spans; put16(good, 16 + 2, 80); put16(good, 16 + sizeof(EopAgbSpan), 80); put16(good, 16 + sizeof(EopAgbSpan) + 2, 80);
      std::vector<uint8_t> e;
      check(draw(*one, good, e) && e == a, "two spans 0..79 and 80..159 of the same memory draw the one-span picture");
    }
    std::vector<uint8_t> after;
    check(draw(*one, eye, after) && after == a, "after the refusals the context still draws the same picture");
  }   // the backends go before the device
  std::printf("GBA scene: %u failed\n", failures);
  return failures ? 1 : 0;
}
