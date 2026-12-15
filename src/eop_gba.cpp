// SPDX-License-Identifier: GPL-3.0-only
// eop_open("gba"): NAGB v1 packets (providence/agb_frame.h) drawn by the console's own GPU compositor (the BG/OBJ layers,
// priorities, windows and blending of native/sagas/agb_compositor), on this context's exclusive device, never the window's.
#include "eop_backend.hpp"
#include <providence/agb_frame.h>
#include "../renderer/base/native/sagas/agb_compositor.h"
#include <cstddef>
#include <cstring>
#include <string>
#include <vector>

namespace eop {
namespace {
std::string at(const char* what, unsigned span) { return "NAGB span " + std::to_string(span) + ": " + what; }

// The packet's spans as the compositor's snapshots (pointing into the packet), or false with the reason.
bool agb_spans(const void* data, size_t bytes, std::vector<NimbusAgbGraphicsSnapshot>& out, std::string& error) {
  out.clear();
  const auto* p = static_cast<const uint8_t*>(data);
  EopAgbHeader head;
  if (!p || bytes < sizeof head) { error = "NAGB: the packet is shorter than its 16-byte header."; return false; }
  std::memcpy(&head, p, sizeof head);
  if (std::memcmp(head.magic, EOP_AGB_MAGIC, 8)) { error = "NAGB: bad magic (not a GBA frame packet)."; return false; }
  if (head.version != EOP_AGB_VERSION) { error = "NAGB: version " + std::to_string(head.version) + " is not supported (1 is)."; return false; }
  if (head.span_count < 1 || head.span_count > EOP_AGB_LINES) { error = "NAGB: span_count must be 1 to 160."; return false; }
  const size_t want = sizeof head + size_t(head.span_count) * sizeof(EopAgbSpan);
  if (bytes < want) { error = "NAGB: the packet is short: " + std::to_string(head.span_count) + " spans need " + std::to_string(want) + " bytes."; return false; }
  if (bytes > want) { error = "NAGB: " + std::to_string(bytes - want) + " bytes follow the last span."; return false; }
  unsigned line = 0;
  for (unsigned i = 0; i < head.span_count; ++i) {
    const uint8_t* s = p + sizeof head + size_t(i) * sizeof(EopAgbSpan);
    struct { uint16_t first_line, line_count; uint32_t reserved; uint64_t machine_tick; } meta;   // (EopAgbSpan's first 16 bytes;
    static_assert(sizeof meta == 16 && offsetof(EopAgbSpan, vram) == 16);                        // the memory is used where it lies)
    std::memcpy(&meta, s, 16);
    if (meta.reserved) { error = at("the reserved field is not 0.", i); return false; }
    if (!meta.line_count) { error = at("it has 0 lines.", i); return false; }
    if (meta.first_line != line) {
      error = at(meta.first_line > line ? "a gap: it starts after the previous span's last line." : "an overlap: it starts on a line already drawn.", i);
      return false;
    }
    if (unsigned(meta.first_line) + meta.line_count > EOP_AGB_LINES) { error = at("it runs past line 159.", i); return false; }
    line += meta.line_count;
    const uint8_t* m = s + 16;
    out.push_back(NimbusAgbGraphicsSnapshot{m, m + EOP_AGB_VRAM_BYTES, m + EOP_AGB_VRAM_BYTES + EOP_AGB_PALETTE_BYTES,
                                            m + EOP_AGB_VRAM_BYTES + EOP_AGB_PALETTE_BYTES + EOP_AGB_OAM_BYTES,
                                            EOP_AGB_VRAM_BYTES, EOP_AGB_PALETTE_BYTES, EOP_AGB_OAM_BYTES, EOP_AGB_IO_BYTES,
                                            meta.machine_tick, meta.first_line, meta.line_count});
  }
  if (line != EOP_AGB_LINES) { error = "NAGB: the spans end at line " + std::to_string(line) + ", not 160."; return false; }
  return true;
}

class Gba final : public Backend {
  Gpu gpu_;
  unsigned scale_;
  nimbus::sagas::AgbCompositor compositor_;
  bool drawn_ = false;

 public:
  Gba(const Gpu& gpu, unsigned scale)
      : gpu_(gpu), scale_(scale), compositor_(nimbus::sagas::AgbGpuTarget{gpu.device, gpu.queue, gpu.instance}) {}
  void prepare() { compositor_.prepare(); }
  bool submit(const void* data, size_t bytes, std::string& error) override {
    std::vector<NimbusAgbGraphicsSnapshot> spans;
    if (!agb_spans(data, bytes, spans, error)) return false;
    // Each span captured (original tiles, no replacement art), spans with the same source merged, then one whole frame.
    std::vector<std::shared_ptr<nimbus::sagas::AgbGpuScene>> scenes;
    std::shared_ptr<nimbus::sagas::AgbGpuScene> held;
    for (const auto& span : spans) {
      auto scene = nimbus::sagas::agb_capture_scene(span, nullptr, nullptr);
      if (!scene) { error = "NAGB: the compositor could not capture a span."; return false; }
      if (held && nimbus::sagas::agb_merge_scenes(*held, *scene)) continue;
      if (held) scenes.push_back(std::move(held));
      held = std::move(scene);
    }
    scenes.push_back(std::move(held));
    auto frame = nimbus::sagas::agb_build_frame(scenes);
    if (!frame || !compositor_.render(*frame, scale_, 0, false, false)) { error = "The GBA compositor did not draw the frame."; return false; }
    drawn_ = true;
    return true;
  }
  unsigned width() const override { return EOP_AGB_WIDTH * scale_; }
  unsigned height() const override { return EOP_AGB_LINES * scale_; }
  bool read_rgba8(std::vector<uint8_t>& rgba, std::string& error) override {
    if (!drawn_) { error = "No GBA frame has been drawn yet."; return false; }
    return read_texture(gpu_, compositor_.picture().texture, width(), height(), rgba, error);
  }
};
}  // namespace

std::unique_ptr<Backend> make_gba(const Gpu& gpu, unsigned scale, std::string& error) {
  if (!gpu.device || !gpu.queue || !gpu.instance) { error = "The GBA path needs a device."; return nullptr; }
  auto backend = std::make_unique<Gba>(gpu, scale);
  backend->prepare();   // (the layers' pipelines are built at open, as the window builds them before play)
  return backend;
}
}  // namespace eop
