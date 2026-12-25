// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// Independent ownership and transport contracts; every resource is synthetic.
#include "native_draw.hpp"
#include "native_fixture.hpp"
#include "nimbus/aurora_recomp/retail_gx_frontend.hpp"

#include <nimbus/gxcore/pixel_ops.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {
namespace core = nimbus::gxcore;
namespace native = nimbus::sagas;
namespace packets = nimbus::aurora_recomp;

void check(bool condition, const char* description) {
  if (!condition) throw std::runtime_error(description);
}

bool bytes_equal(const void* actual, const std::vector<std::uint8_t>& expected) {
  return actual != nullptr && std::memcmp(actual, expected.data(), expected.size()) == 0;
}

void normal_coordinate_source() {
  core::ShaderKey key{};
  key.num_tex_gens = 1;
  key.tex_gens[0].texgentype = static_cast<std::uint8_t>(core::TexGenType::Regular);
  key.tex_gens[0].sourcerow = static_cast<std::uint8_t>(core::TexSourceRow::Normal);
  key.tex_gens[0].inputform = 1;
  key.has_vertex_normal = 1;
  const auto layout = core::compact_vertex_layout(key);
  check(layout.normal >= 0, "unlit normal texgen must transport vertex normals");
  for (bool compact : {false, true}) {
    const auto shader = core::draw_shader_wgsl(key, compact);
    check(shader.find("src = vec4f(in.rawnormal, 1.0)") != std::string::npos,
          "normal texgen must use the vertex normal rather than a fixed direction");
    check(shader.find("@location(12) rawnormal") != std::string::npos,
          "normal texgen input must be declared even without lighting");
  }
  key.has_vertex_normal = 0;
  const auto cached = core::draw_shader_wgsl(key, true);
  check(cached.find("src = vec4f(vsc.cached_normal.xyz, 1.0)") != std::string::npos,
        "missing vertex normals must use the cached normal");
  check(cached.find("cached_normal: vec4f") != std::string::npos,
        "cached normal texgen requires the uniform member");
  key.tex_gens[0].sourcerow = static_cast<std::uint8_t>(core::TexSourceRow::Geom);
  key.has_vertex_normal = 1;
  check(core::compact_vertex_layout(key).normal < 0,
        "position-only unlit texgen must retain its existing compact layout");
}

void rejected_xf_does_not_poison_following_commands() {
  packets::RetailGxFrontend frontend;
  frontend.reset(nullptr);
  // The list splitter sees one word here. A reader accepting the full count instead waits for 17.
  const std::array<std::uint8_t, 9> malformed{0x10,0x00,0x10,0x00,0x00,0,0,0,0};
  const bool rejected=!frontend.write_and_flush(malformed,nullptr);
  if(!rejected) {
    const std::array<std::uint8_t,5> subsequent{0x61,0x40,0,0,0xfe};
    for(unsigned i=0;i<14;++i) if(!frontend.write_and_flush(subsequent,nullptr)) {
      std::fprintf(stderr,"reproducer: opcode=%u, buffered=%zu after valid BP %u\n",frontend.last_error_opcode(),frontend.pending_fifo_size(),i+1);
      break;
    }
  }
  check(rejected, "invalid XF count must fail immediately");
  check(frontend.pending_fifo_size()==0, "a rejected complete command must not poison the next list");
  const std::array<std::uint8_t, 5> bp{0x61,0x40,0,0,0xfe};
  for(unsigned i=0;i<14;++i)
    check(frontend.write_and_flush(bp,nullptr), "valid commands following a rejected list must remain readable");
  check(frontend.state().bp.value[0x40]==0xfe, "following BP value must be preserved");
  std::array<std::uint8_t,69> largest{};
  largest[0]=0x10;largest[2]=15;largest[3]=4;
  std::fill(largest.begin()+5,largest.end(),0xfe);
  check(frontend.write_and_flush(largest,nullptr), "the maximum legal 16-word XF command must work");
  check(frontend.pending_fifo_size()==0, "maximum legal XF must be fully consumed");
  const std::array<std::uint8_t,9> wrapped{0x10,0xff,0xff,0,0,0,0,0,0};
  check(!frontend.write_and_flush(wrapped,nullptr), "oversized XF counts must not wrap to a short command");
  check(frontend.write_and_flush(bp,nullptr), "valid BP must survive rejection of an oversized XF count");
  // Real fragmented XF commands are still allowed. Payload bytes that resemble opcodes are data.
  const std::array<std::uint8_t, 9> valid{0x10,0,0,0,0,0xfe,0x61,0x10,0x48};
  check(frontend.write_and_flush(std::span(valid).first(6),nullptr), "valid XF prefix must buffer");
  check(frontend.pending_fifo_size()==6, "valid incomplete XF must remain pending");
  check(frontend.write_and_flush(std::span(valid).subspan(6),nullptr), "valid XF suffix must finish");
  check(frontend.pending_fifo_size()==0, "complete XF must leave no pending bytes");
  check(frontend.write_and_flush(bp,nullptr), "BP after complete fragmented XF must succeed");
}

void texel_snapshots() {
  std::vector<std::uint8_t> guest{3, 7, 11, 19, 29, 43, 61, 83};
  const auto first_contents = guest;
  std::shared_ptr<const std::vector<std::uint8_t>> first, changed;
  {
    native::TexelCache cache;
    std::uint64_t first_hash = 0, repeated_hash = 0, changed_hash = 0;
    first = cache.get(guest.data(), guest.size(), first_hash);
    const auto repeated = cache.get(guest.data(), guest.size(), repeated_hash);
    check(first && first_hash != 0, "texel cache must publish owned bytes and a hash");
    check(first == repeated && first_hash == repeated_hash, "unchanged small texture must reuse its snapshot");
    guest[3] ^= 0x5a;
    changed = cache.get(guest.data(), guest.size(), changed_hash);
    check(changed && *changed == guest, "a changed small texture must publish the new bytes");
    check(first != changed && *first == first_contents, "invalidation must preserve an older draw's snapshot");
  }
  std::fill(guest.begin(), guest.end(), 0);
  check(*first == first_contents, "texel snapshot must outlive its source and its cache");
  check((*changed)[3] == std::uint8_t(first_contents[3] ^ 0x5a), "new snapshot must also outlive the cache");
}

core::DrawPlan textured_triangle(const std::vector<std::uint8_t>& image,
                                 const std::vector<std::uint8_t>& palette) {
  core::DrawPlan plan;
  plan.ok = true;
  plan.vertex_count = 3;
  plan.vertices.assign(3 * core::kVertexFloats, 0.f);
  for (unsigned vertex = 0; vertex != 3; ++vertex)
    plan.vertices[vertex * core::kVertexFloats] = float(vertex);
  plan.indices = {0, 1, 2};
  plan.primary.valid = true;
  plan.primary.address = 0x80010000;
  plan.primary.size = static_cast<std::uint32_t>(image.size());
  plan.primary.format = 8; // One synthetic C4 block, two RGB565 palette entries.
  plan.primary.width = plan.primary.height = 8;
  plan.primary.data = image.data();
  plan.primary.available = plan.primary.size;
  plan.primary.has_tlut = true;
  plan.primary.tlut_address = 0x80020000;
  plan.primary.tlut_format = 1;
  plan.primary.tlut_entries = 2;
  plan.primary.tlut_data = palette.data();
  plan.primary.tlut_available = static_cast<std::uint32_t>(palette.size());
  // The primary image aliases a used map. Both views must stay owned after
  // transport, and callers must not pay for two palette copies.
  plan.texmap_mask = 1u << 3;
  auto& map = plan.textures[3];
  map.valid = true;
  map.address = plan.primary.address;
  map.size = plan.primary.size;
  map.format = plan.primary.format;
  map.width = plan.primary.width;
  map.height = plan.primary.height;
  map.data = plan.primary.data;
  map.available = plan.primary.available;
  map.has_tlut = true;
  map.tlut_address = plan.primary.tlut_address;
  map.tlut_format = plan.primary.tlut_format;
  map.tlut_entries = plan.primary.tlut_entries;
  map.tlut_data = plan.primary.tlut_data;
  map.tlut_available = plan.primary.tlut_available;
  return plan;
}

void prepared_ownership() {
  std::optional<native::PreparedDraw> batch, header;
  const std::vector<std::uint8_t> image(32, 0x12);
  const std::vector<std::uint8_t> palette{0xf8, 0, 0x07, 0xe0};
  {
    auto guest_image = image;
    auto guest_palette = palette;
    native::TexelCache cache;
    auto input = std::make_unique<core::DrawPlan>(textured_triangle(guest_image, guest_palette));
    const auto* heap_slot = input.get();
    batch = native::PreparedDraw::capture(std::move(input), cache);
    check(batch.has_value() && !input, "heap-plan capture must transfer ownership");
    check(&batch->plan() == heap_slot, "heap-plan capture must retain the original slot");
    check(batch->plan().primary.data == batch->plan().textures[3].data, "aliased texture views must share owned texels");
    check(batch->plan().primary.tlut_data == batch->plan().textures[3].tlut_data, "aliased palette views must share owned bytes");
    header = batch->header_copy();
    check(header.has_value(), "an ordinary captured batch must support a rebatch header");
    check(header->plan().vertex_count == 0 && header->plan().vertices.empty() && header->plan().indices.empty(),
          "a rebatch header must carry no geometry");
    check(batch->plan().vertex_count == 3 && batch->plan().indices.size() == 3,
          "making a rebatch header must preserve the original geometry");
    std::fill(guest_image.begin(), guest_image.end(), 0xdd);
    std::fill(guest_palette.begin(), guest_palette.end(), 0xee);
  }
  check(bytes_equal(batch->plan().primary.data, image) && bytes_equal(batch->plan().primary.tlut_data, palette),
        "captured plan must survive destruction of guest bytes and texel cache");
  bool transported = false;
  std::thread consumer([owned = std::move(*batch), &transported, &image, &palette]() mutable {
    transported = owned.plan().vertex_count == 3 && bytes_equal(owned.plan().primary.data, image) &&
                  bytes_equal(owned.plan().primary.tlut_data, palette);
  });
  batch.reset();
  consumer.join();
  check(transported, "moving a prepared draw across threads must preserve all resource views");
  check(bytes_equal(header->plan().primary.data, image) && bytes_equal(header->plan().primary.tlut_data, palette),
        "header resources must survive destruction of the original batch");
}

void deferred_and_invalid_resources() {
  std::vector<std::uint8_t> image(32, 0x23), palette{0xf8, 0, 0x07, 0xe0};
  native::TexelCache cache;
  auto deferred = native::PreparedDraw::capture(textured_triangle(image, palette), cache, true);
  check(deferred.has_value(), "deferred texture capture must accept valid views");
  image[4] = 0x91;
  const auto expected_at_decode = image;
  check(deferred->capture_textures(cache), "decode stage must capture deferred texels");
  image.assign(32, 0x44);
  check(deferred->capture_textures(cache), "capturing already-owned textures must be idempotent");
  check(bytes_equal(deferred->plan().primary.data, expected_at_decode), "deferred capture must own bytes from the decode boundary");

  auto bad = textured_triangle(image, palette);
  bad.ok = false;
  check(!native::PreparedDraw::capture(std::move(bad), cache), "a skipped plan cannot become a prepared draw");
  bad = textured_triangle(image, palette);
  bad.textures[3].available = bad.textures[3].size - 1;
  check(!native::PreparedDraw::capture(std::move(bad), cache), "used texel spans must fit their available bytes");
  bad = textured_triangle(image, palette);
  bad.primary.tlut_available = 1;
  check(!native::PreparedDraw::capture(std::move(bad), cache), "primary palette spans must be validated even with an aliased map");
  bad = textured_triangle(image, palette);
  bad.textures[3].data = nullptr;
  check(!native::PreparedDraw::capture(std::move(bad), cache), "a used texture cannot have a null source");
}

void captured_guest_snapshot(bool indexed_color) {
  std::unique_ptr<native::NativeDraw> captured;
  core::DrawPlan baseline;
  std::vector<std::uint8_t> expected_image, expected_palette;
  {
    native::test::Fixture guest(indexed_color);
    core::GapCounters counters;
    core::CarriedNbt attributes;
    core::ZFreezePlane slope;
    baseline = guest.state.build_draw_plan(guest.draw, counters, {&attributes, &slope});
    if (!baseline.ok) throw std::runtime_error(std::string("synthetic baseline rejected: ") +
                                              (baseline.skip_reason ? baseline.skip_reason : "no reason"));
    expected_image = guest.texture;
    expected_palette = guest.palette;
    captured = native::NativeDraw::capture(guest.state, guest.draw);
    check(bool(captured), "valid synthetic guest draw must be capturable");
    guest.overwrite(); // State, indices, array bytes, image and TLUT all change.
  }
  core::GapCounters counters;
  core::CarriedNbt attributes;
  core::ZFreezePlane slope;
  const auto owned = captured->build(counters, attributes, slope);
  check(owned.ok, "owned draw must remain plannable after guest storage is destroyed");
  check(owned.vertex_count == baseline.vertex_count && owned.indices == baseline.indices &&
        owned.vertices.size() == baseline.vertices.size(), "ownership capture must preserve topology and geometry size");
  check(std::memcmp(owned.vertices.data(), baseline.vertices.data(), baseline.vertices.size() * sizeof(float)) == 0,
        "owned vertices must equal the plan made before guest mutation");
  check(std::memcmp(&owned.pipeline, &baseline.pipeline, sizeof(owned.pipeline)) == 0,
        "guest state changes must not alter a captured pipeline");
  check(bytes_equal(owned.primary.data, expected_image), "owned draw must retain texture bytes");
  if (indexed_color) check(bytes_equal(owned.primary.tlut_data, expected_palette), "owned draw must retain its palette");
}

void invalid_native_capture() {
  native::test::Fixture guest;
  auto bad = guest.draw;
  bad.vertex_payload.pop_back();
  check(!native::NativeDraw::capture(guest.state, bad), "incomplete vertex payload must be rejected");
  bad = guest.draw;
  bad.array_input_count = 17;
  check(!native::NativeDraw::capture(guest.state, bad), "array input count must fit the public fixed array");
  bad = guest.draw;
  bad.arrays[0].host_available = bad.arrays[0].span_size - 1;
  check(!native::NativeDraw::capture(guest.state, bad), "guest array capture must enforce its readable span");
  bad = guest.draw;
  bad.array_input_count = 2;
  bad.arrays[1] = bad.arrays[0];
  check(!native::NativeDraw::capture(guest.state, bad), "duplicate array attributes must be rejected");
  bad = guest.draw;
  bad.texture.resolved = bad.textures[0].resolved = false;
  check(!native::NativeDraw::capture(guest.state, bad), "selected unresolved images cannot enter the native queue");
}

class RetainingSink final : public native::NativePlanSink {
public:
  bool accept = true;
  std::vector<native::PreparedDraw> received;
  bool submit_plan(native::PreparedDraw draw) override {
    if (!accept) return false;
    received.push_back(std::move(draw));
    return true;
  }
};

void queue_transport() {
  RetainingSink sink;
  native::NativeDrawQueue queue(sink, 2);
  check(!queue.submit(nullptr), "queue cannot accept an empty owned draw");
  check(!queue.wait(1), "waiting for an unsubmitted ticket must fail immediately");
  std::uint64_t last = 0;
  for (unsigned i = 0; i != 2; ++i) {
    native::test::Fixture guest;
    auto draw = native::NativeDraw::capture(guest.state, guest.draw);
    check(bool(draw), "queue vector must start with a valid owned draw");
    guest.overwrite();
    std::uint64_t ticket = 0;
    check(queue.submit(std::move(draw), &ticket), "queue must accept an owned draw");
    check(ticket == last + 1, "native queue tickets must follow submission order");
    last = ticket;
  }
  check(queue.wait(last) && queue.drain(), "waiting must cover planning and sink submission");
  queue.close();
  queue.close();
  check(sink.received.size() == 2 && queue.stats().draws == 2, "queue must deliver each accepted draw exactly once");
  for (const auto& draw : sink.received) {
    check(draw.plan().ok && draw.plan().vertex_count == 4, "sink must retain a complete planned quad");
    const auto* bytes = static_cast<const std::uint8_t*>(draw.plan().primary.data);
    check(bytes && bytes[0] == 0xf8 && bytes[1] == 0, "queued resources must outlive both producer and worker job");
  }
  native::test::Fixture guest;
  check(!queue.submit(native::NativeDraw::capture(guest.state, guest.draw)), "closed queue must reject new work");

  RetainingSink rejecting;
  rejecting.accept = false;
  native::NativeDrawQueue failed(rejecting, 1);
  std::uint64_t ticket = 0;
  check(failed.submit(native::NativeDraw::capture(guest.state, guest.draw), &ticket), "failure vector must be admitted first");
  check(!failed.wait(ticket) && !failed.drain(), "sink failure must propagate to all completion waits");
  check(!failed.submit(native::NativeDraw::capture(guest.state, guest.draw)), "failed queue must reject subsequent work");
  failed.close();
}

// A flat rectangle in EFB pixels under an orthographic projection of 640 x 528 units.
core::DrawPlan flat_rectangle(float x0, float y0, float x1, float y1) {
  core::DrawPlan plan;
  plan.ok = plan.viewport_valid = true;
  const float viewport[6] = {320.f, -264.f, 16777215.f, 342.f + 320.f, 342.f + 264.f, 16777215.f};
  std::copy(std::begin(viewport), std::end(viewport), plan.viewport);
  auto& c = plan.constants;
  for (unsigned r = 0; r < 3; ++r) c.posnormalmatrix[r][r] = 1.f;
  c.projection[0][0] = 2.f / 640.f;
  c.projection[0][3] = -1.f;
  c.projection[1][1] = -2.f / 528.f;
  c.projection[1][3] = 1.f;
  c.projection[2][2] = c.projection[3][3] = 1.f;
  c.pixelcentercorrection[0] = 1.f / 12.f / viewport[0];
  c.pixelcentercorrection[1] = 1.f / 12.f / viewport[1];
  plan.pipeline.shader.dualtex_enabled = 1;
  plan.vertex_count = 4;
  plan.vertices.assign(4 * core::kVertexFloats, 0.f);
  const float corners[4][2] = {{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}};
  for (unsigned i = 0; i < 4; ++i)
    std::copy_n(corners[i], 2, plan.vertices.data() + i * core::kVertexFloats);
  plan.indices = {0, 1, 2, 0, 2, 3};
  return plan;
}

// The EFB position along one axis that a projection row gives a coordinate (of a vertex at depth z).
double efb_position(const core::DrawPlan& plan, const float row[4], unsigned axis, double at, double z = 0) {
  const auto& last = plan.constants.projection[3];
  const double clip = (row[axis] * at + row[2] * z + row[3]) / (last[2] * z + last[3]);
  return plan.viewport[3 + axis] - 342.0 + (clip - plan.constants.pixelcentercorrection[axis]) * plan.viewport[axis];
}

// The same rectangle inside a scissor box.
core::DrawPlan clipped_rectangle(float x0, float y0, float x1, float y1, const int (&box)[4]) {
  auto plan = flat_rectangle(x0, y0, x1, y1);
  plan.scissor_valid = true;
  plan.scissor_rect_count = 1;
  auto& scissor = plan.scissor_rects[0];
  scissor.x0 = box[0], scissor.y0 = box[1], scissor.x1 = box[2], scissor.y1 = box[3];
  return plan;
}

// A 2D piece with a repeating 8x8 map, `texels` of it from (s, t) over the rectangle.
core::DrawPlan window_piece(float x0, float y0, float x1, float y1, float s0, float t0, float s1, float t1) {
  auto plan = flat_rectangle(x0, y0, x1, y1);
  auto& shader = plan.pipeline.shader;
  shader.textured = shader.tev_valid = shader.num_tex_gens = shader.num_tev_stages = 1;
  shader.tex_gens[0].enabled = 1;
  shader.tex_gens[0].sourcerow = 5;
  shader.tex_gens[0].postmtx_index = 61;
  shader.tev_stages[0].tevorders_enable = 1;
  auto& c = plan.constants;
  for (unsigned r = 0; r < 3; ++r) {
    c.texmatrices[r][r] = 1.f;
    c.posttransformmatrices[61 + r][r] = 1.f;
  }
  plan.primary.valid = true;
  plan.primary.width = plan.primary.height = 8;
  auto& sampler = plan.primary.sampler;
  sampler.valid = true;
  sampler.host_address_u = sampler.host_address_v = sampler.host_mag = sampler.host_min = 1;
  plan.texcoords[0].valid = true;
  plan.texcoords[0].scale_s = plan.texcoords[0].scale_t = 8;
  const float corners[4][2] = {{s0, t0}, {s1, t0}, {s1, t1}, {s0, t1}};
  for (unsigned i = 0; i < 4; ++i)
    for (unsigned a = 0; a < 2; ++a)
      plan.vertices.data()[i * core::kVertexFloats + core::kVertexUvOffset / 4 + a] = corners[i][a] / 8.f;
  return plan;
}

void pieces_keep_their_edges() {
  const auto clamps = [](const core::DrawPlan& plan, unsigned s, unsigned t, const char* what) {
    const auto maps = core::pixels::whole_texel_edges(plan);
    check(maps.s == s && maps.t == t, what);
  };
  clamps(window_piece(32, 336, 40, 344, 0, 0, 8, 8), 1, 1, "a corner that shows its whole map must be clamped");
  clamps(window_piece(32, 336, 40, 432, 0, 0, 8, 96), 1, 0, "a side piece repeats its map along the side only");
  clamps(window_piece(40, 336, 600, 432, 0, 0, 560, 96), 0, 0, "a filling repeats its map both ways");
  clamps(window_piece(600, 336, 608, 344, 8, 0, 0, 8), 1, 1, "a mirrored corner must be clamped as well");
  clamps(window_piece(32, 336, 48, 352, 0, 0, 8, 8), 0, 0, "an enlarged map is filtered on the console too");
  clamps(window_piece(32, 336, 36, 340, 2, 2, 6, 6), 0, 0, "a part from the map's middle has no edge to keep");
  clamps(window_piece(32, 336, 40, 344, 4, 0, 12, 8), 0, 1, "a map that repeats inside the piece must go on repeating");
  auto plan = window_piece(32, 336, 40, 344, 0, 0, 8, 8);
  plan.primary.sampler.host_mag = plan.primary.sampler.host_min = 0;
  clamps(plan, 0, 0, "without filtering there is nothing to clamp");
  plan = window_piece(32, 336, 40, 344, 0, 0, 8, 8);
  plan.texcoords[0].scale_s = 640;
  clamps(plan, 0, 0, "a mask over a larger coordinate must go on repeating");
  plan = window_piece(32, 336, 40, 344, 0, 0, 8, 8);
  plan.constants.projection[3][2] = -1.f;
  plan.constants.projection[3][3] = 0.f;
  clamps(plan, 0, 0, "a surface in the scene keeps its sampler");
  plan = window_piece(32, 336, 40, 344, 0, 0, 8, 8);
  plan.pipeline.shader.num_tex_gens = plan.pipeline.shader.num_tev_stages = 2;
  plan.pipeline.shader.tex_gens[1] = plan.pipeline.shader.tex_gens[0];
  plan.pipeline.shader.tev_stages[1].tevorders_enable = plan.pipeline.shader.tev_stages[1].tevorders_texcoord = 1;
  plan.texcoords[1] = plan.texcoords[0];
  plan.constants.texmatrices[3][0] = plan.constants.texmatrices[4][1] = 1.f;
  clamps(plan, 1, 1, "two stages that read the map the same way");
  plan.constants.texmatrices[3][0] = 2.f;
  clamps(plan, 0, 1, "one stage repeats the map: it must go on repeating");
  // A building that fades with a mask of 8x8 texels over the screen's 640x448
  auto building = window_piece(32, 336, 40, 344, 0, 0, 8, 8);
  building.pipeline.color_update = 1;
  building.pipeline.shader.alpha_comp0 = std::uint8_t(core::CompareMode::Greater);
  building.pipeline.shader.alpha_comp1 = std::uint8_t(core::CompareMode::Greater);
  auto& mask = building.primary.sampler;
  mask.wrap_s = mask.wrap_t = 1;
  check(!core::pixels::screen_door(building), "a map at its own size is no mask");
  building.texcoords[0].scale_s = 640, building.texcoords[0].scale_t = 448;
  check(core::pixels::screen_door(building), "a small map repeated over the screen is a mask");
  mask.wrap_t = 0;
  check(!core::pixels::screen_door(building), "a map that does not repeat is no mask");
  mask.wrap_t = 1;
  building.pipeline.shader.alpha_comp0 = building.pipeline.shader.alpha_comp1 = std::uint8_t(core::CompareMode::Always);
  check(!core::pixels::screen_door(building), "without an alpha test nothing is cut out");
  auto side = window_piece(32, 336, 40, 432, 0, 0, 8, 96);
  core::pixels::clamp_maps(side, core::pixels::whole_texel_edges(side));
  check(side.primary.sampler.host_address_u == 0 && side.primary.sampler.host_address_v == 1, "the clamp must reach the sampler");
}

void rectangles_reach_the_border() {
  float rows[2][4];
  constexpr int screen[4] = {0, 0, 640, 480}, corner[4] = {128, 64, 384, 320};
  constexpr double slack = 1.0 / 128;
  // Every sixteenth of a pixel for both edges, at the border of the area and inside it.
  for (const int* box : {screen, corner})
    for (int inset = 0; inset < 8; inset += 4)
      for (unsigned first = 0; first < 16; ++first)
        for (unsigned last = 0; last < 16; ++last) {
          const float from[2] = {float(box[0] + inset) + float(first) / 16.f, float(box[1] + inset) + float(first) / 16.f};
          const float to[2] = {float(box[2] - inset) - float(last) / 16.f, float(box[3] - inset) - float(last) / 16.f};
          const auto plan = clipped_rectangle(from[0], from[1], to[0], to[1], box == screen ? screen : corner);
          const bool moves = core::pixels::whole_pixel_edges(plan, 0., rows);
          if (!moves) std::memcpy(rows, plan.constants.projection, sizeof rows);
          check(!moves || inset == 0, "a rectangle inside the area must keep its edges");
          for (unsigned axis = 0; axis < 2; ++axis) {
            const float* original = plan.constants.projection[axis];
            const double lo = efb_position(plan, original, axis, from[axis]), hi = efb_position(plan, original, axis, to[axis]);
            const double lo2 = efb_position(plan, rows[axis], axis, from[axis]), hi2 = efb_position(plan, rows[axis], axis, to[axis]);
            check(lo2 <= lo + slack && hi2 >= hi - slack, "a rectangle must not lose a pixel it covered");
            check(lo2 >= lo - .5 - slack && hi2 <= hi + .5 + slack, "an edge must move by half a pixel at most");
            const int begin = box[axis], end = box[axis + 2];
            if (begin + .5 >= lo + slack) check(lo2 <= begin + slack, "the area's first pixel must be filled whole");
            if (end - .5 < hi - slack) check(hi2 >= end - slack, "the area's last pixel must be filled whole");
          }
        }

  // RenderWare's wipe of a shadow texture in the EFB's corner: moved by half a pixel through the position matrix. The
  // far edges lie inside the area and stay.
  auto shadow = clipped_rectangle(0.f, 0.f, 128.f, 128.f, screen);
  shadow.constants.posnormalmatrix[0][3] = shadow.constants.posnormalmatrix[1][3] = .5f;
  check(core::pixels::whole_pixel_edges(shadow, 0., rows), "a wipe moved by half a pixel must reach the EFB's edge");
  for (unsigned axis = 0; axis < 2; ++axis) {
    check(std::fabs(efb_position(shadow, rows[axis], axis, .5)) < 1.0 / 256, "the wipe must start at the first pixel's edge");
    check(std::fabs(efb_position(shadow, rows[axis], axis, 128.5) - (128.5 - 1.0 / 12)) < 1.0 / 256,
          "the wipe's far edge must stay");
  }
  // The same corners as a strip, and any kind of paint: at the border there is no neighbour.
  shadow.indices = {0, 1, 3, 1, 3, 2};
  check(core::pixels::whole_pixel_edges(shadow, 0., rows), "the order of the triangles must not matter");
  shadow.pipeline.blend_enable = shadow.pipeline.src_factor = shadow.pipeline.dst_factor = 1;
  shadow.pipeline.shader.textured = 1;
  check(core::pixels::whole_pixel_edges(shadow, 0., rows), "a blended picture must reach the border as well");

  const auto refused = [&](const char* what, auto&& change) {
    auto plan = clipped_rectangle(.5f, .5f, 640.5f, 480.5f, screen);
    check(core::pixels::whole_pixel_edges(plan, 0., rows), "the unchanged rectangle must qualify");
    change(plan);
    check(!core::pixels::whole_pixel_edges(plan, 0., rows), what);
  };
  refused("a logic operation must keep its edges", [](auto& p) { p.pipeline.logic_op_enable = 1; });
  refused("a slanted shape must keep its edges", [](auto& p) { p.vertices[0] += 2.f; });
  refused("a rectangle tilted in depth must keep its edges", [](auto& p) {
    p.vertices[1 * core::kVertexFloats + 2] = p.vertices[2 * core::kVertexFloats + 2] = -.01f;
  });
  refused("two triangles on one side must keep their edges", [](auto& p) { p.indices = {0, 1, 2, 0, 1, 2}; });
  refused("a triangle must keep its edges", [](auto& p) { p.indices = {0, 1, 2}; });
  // A menu drawn through a camera, every vertex 200 units away: its picture ends .37 pixels before the right border.
  auto menu = clipped_rectangle(0.f, 0.f, 0.f, 0.f, screen);
  auto& camera = menu.constants.projection;
  std::memset(camera, 0, sizeof camera);
  camera[0][0] = 1.5f, camera[1][1] = 2.f, camera[2][2] = -.01f, camera[2][3] = -1.f, camera[3][2] = -1.f;
  const auto object = [&](double pixel, unsigned axis) {
    const double ndc = (pixel + 342.0 - menu.viewport[3 + axis]) / menu.viewport[axis] + menu.constants.pixelcentercorrection[axis];
    return float(ndc * 200.0 / camera[axis][axis]);
  };
  const float x[2] = {object(320.0, 0), object(639.63, 0)}, y[2] = {object(8.0, 1), object(440.0, 1)};
  for (unsigned i = 0; i < 4; ++i) {
    float* vertex = menu.vertices.data() + i * core::kVertexFloats;
    vertex[0] = x[i == 1 || i == 2], vertex[1] = y[i >= 2], vertex[2] = -200.f;
  }
  check(core::pixels::whole_pixel_edges(menu, .1, rows), "a flat picture behind a camera must reach the border");
  check(std::fabs(efb_position(menu, rows[0], 0, x[1], -200.0) - 640.0) < 1.0 / 128, "its edge must lie on the border");
  check(std::fabs(efb_position(menu, rows[0], 0, x[0], -200.0) - 320.0) < 1.0 / 128 &&
            std::fabs(efb_position(menu, rows[1], 1, y[0], -200.0) - 8.0) < 1.0 / 128,
        "its other edges must stay");
  menu.vertices[1 * core::kVertexFloats + 2] = menu.vertices[2 * core::kVertexFloats + 2] = -201.f;
  check(!core::pixels::whole_pixel_edges(menu, 0., rows), "a surface that leads away from the camera must keep its edges");
  // An edge a twelfth of a pixel short misses no sample at 5x, and one .42 pixels short does.
  check(!core::pixels::whole_pixel_edges(clipped_rectangle(0.f, 0.f, 640.f, 480.f, screen), .5 / 5, rows),
        "a picture that covers every sample must not be stretched");
  check(core::pixels::whole_pixel_edges(clipped_rectangle(0.f, 0.f, 640.f, 480.f, screen), .5 / 6, rows),
        "a sample on the edge itself counts as missed");
  check(core::pixels::whole_pixel_edges(clipped_rectangle(.5f, .5f, 640.5f, 480.5f, screen), .5 / 5, rows),
        "a picture that misses samples must reach the border");
  // Nothing to do on whole pixels without the correction, and nothing at a border whose pixels the console does not fill.
  auto exact = clipped_rectangle(0.f, 0.f, 640.f, 480.f, screen);
  exact.pipeline.shader.dualtex_enabled = 0;
  check(!core::pixels::whole_pixel_edges(exact, 0., rows), "a rectangle on whole pixels must stay as it is");
  check(!core::pixels::whole_pixel_edges(clipped_rectangle(8.f, -8.f, 632.f, .4f, screen), 0., rows),
        "a rectangle that ends before the first pixel's center must stay as it is");
}
} // namespace

int main() {
  try {
    rectangles_reach_the_border();
    pieces_keep_their_edges();
    rejected_xf_does_not_poison_following_commands();
    normal_coordinate_source();
    texel_snapshots();
    prepared_ownership();
    deferred_and_invalid_resources();
    captured_guest_snapshot(false);
    captured_guest_snapshot(true);
    invalid_native_capture();
    queue_transport();
    std::puts("native draw: owned texels/palettes, capture/move/defer, guest mutation, invalid spans and queue contracts passed");
    return 0;
  } catch (const std::exception& error) {
    std::fprintf(stderr, "native draw contract failed: %s\n", error.what());
    return 1;
  }
}
