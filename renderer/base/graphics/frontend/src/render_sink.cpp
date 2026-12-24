// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#include "nimbus/aurora_recomp/render_sink.hpp"

#include <algorithm>
#include <cstring>
#include <utility>

namespace nimbus::aurora_recomp {

PacketSink::~PacketSink() = default;

namespace {

// Guest ranges the sink resolves are named in whatever space their address is in.
bool resolve_auto(const NimbusGuestMap* resolver, std::uint32_t address, std::uint32_t size,
                  NimbusGuestUse what, NimbusHostRange* out) {
  return nimbus_guest_map_lookup(resolver, address, size, NIMBUS_GUEST_SPACE_AUTO, what, out);
}

template <class T>
void append_raw(std::vector<std::uint8_t>& out, const T& value) {
  const auto* bytes = reinterpret_cast<const std::uint8_t*>(&value);
  out.insert(out.end(), bytes, bytes + sizeof value);
}

}  // namespace

// ---- bindings ----

std::uint32_t DrawAssembler::bound_array_mask() const {
  std::uint32_t mask = 0;
  for (std::uint32_t a = 0; a < ConsumedDraw::kMaxArrays; ++a)
    if (arrays_[a].base_valid && arrays_[a].stride_valid) mask |= 1u << a;
  return mask;
}

void DrawAssembler::snapshot_native_bindings(ConsumedDraw& draw) const {
  draw.cull_all = cull_all_;
  draw.texture = texture_;
  std::copy(std::begin(textures_), std::end(textures_), std::begin(draw.textures));
  draw.active_array_mask |= bound_array_mask();
}

void DrawAssembler::append_binding_bytes(std::vector<std::uint8_t>& out) const {
  const auto texture = [&out](const ConsumedTexture& t) {
    const std::uint32_t words[14] = {t.valid,          t.slot,     t.address,      t.size,
                                     t.format,         t.width,    t.height,       t.resolved,
                                     t.host_available, t.has_tlut, t.tlut_address, t.tlut_format,
                                     t.tlut_entries,   t.tlut_host_available};
    const void* pointers[2] = {t.host_data, t.tlut_host_data};
    append_raw(out, words);
    append_raw(out, pointers);
    append_raw(out, t.host_serial);
  };
  const std::uint32_t head[2] = {cull_all_, bound_array_mask()};
  append_raw(out, head);
  texture(texture_);
  for (const ConsumedTexture& t : textures_) texture(t);
}

void DrawAssembler::append_palette_bytes(std::vector<std::uint8_t>& out) const {
  const auto palette = [&out](const ConsumedTexture& t) {
    const std::uint32_t n = t.has_tlut && t.tlut_host_data != nullptr
                                ? std::min<std::uint32_t>(t.tlut_entries * 2u, t.tlut_host_available)
                                : 0u;
    append_raw(out, n);
    const auto* bytes = static_cast<const std::uint8_t*>(t.tlut_host_data);
    if (n != 0u) out.insert(out.end(), bytes, bytes + n);
  };
  palette(texture_);
  for (const ConsumedTexture& t : textures_) palette(t);
}

// ---- packets ----

bool DrawAssembler::refuse(const char* why) {
  if (failure_ == nullptr) failure_ = why;  // the first one is kept
  return false;
}

void DrawAssembler::report_open_draw() {
  if (draws_.empty() || newest_reported_) return;
  newest_reported_ = true;
  if (observer_ != nullptr) observer_(draws_.back(), draw_count_, observer_user_);
}

void DrawAssembler::resolve_input(ConsumedArrayInput& input) const {
  NimbusHostRange range{};
  input.resolved = resolver_ != nullptr && input.span_size != 0u &&
                   resolve_auto(resolver_, input.base, input.span_size, NIMBUS_GUEST_USE_VERTEX_ARRAY, &range);
  input.host_data = input.resolved ? range.data : nullptr;
  input.host_available = input.resolved ? range.available : 0u;
}

// Packets come with rising sequence numbers; a refused one is remembered (the first) and the sink goes on.
bool DrawAssembler::submit_packet(const RenderPacket& packet) {
  const std::uint32_t seq = packet.sequence;
  if (any_sequence_ && seq <= last_sequence_) return refuse("packet sequence not rising");
  last_sequence_ = seq;
  any_sequence_ = true;
  if (packet.kind == RenderPacketKind::Stream) return packet.stream.size != 0u || refuse("stream packet without bytes");
  if (packet.kind == RenderPacketKind::Resource) return take_resource(packet.resource);
  if (packet.kind == RenderPacketKind::State) {
    // arrays and the cull flag are followed here; VCD / VAT / XF reach each draw through its own snapshot
    const RenderStatePacket& s = packet.state;
    if (s.kind == RenderStateKind::CullAll) {
      cull_all_ = s.value != 0u;
    } else if (s.index < ConsumedDraw::kMaxArrays) {
      if (s.kind == RenderStateKind::CpArrayBase) {
        arrays_[s.index].base = s.value;
        arrays_[s.index].base_valid = true;
      } else if (s.kind == RenderStateKind::CpArrayStride) {
        arrays_[s.index].stride = s.value;
        arrays_[s.index].stride_valid = true;
      }
    }
    return true;
  }
  if (packet.kind != RenderPacketKind::Draw) return refuse("packet without a kind");
  const RenderDrawPacket& src = packet.draw;
  if (src.vertex_count == 0u || src.vertex_size == 0u) return refuse("draw packet without vertices");
  ConsumedDraw draw{};
  static_cast<DrawTransform&>(draw) = src;
  draw.sequence = packet.sequence;
  draw.primitive = src.primitive;
  draw.vtx_fmt = src.vtx_fmt;
  draw.vertex_count = src.vertex_count;
  draw.vertex_size = src.vertex_size;
  snapshot_native_bindings(draw);
  report_open_draw();  // this draw closes the one before (all its spans are in): report it before it is let go
  if (streaming_ && !draws_.empty()) {  // only the newest is held: its payload buffer is reused
    draw.vertex_payload = std::move(draws_.back().vertex_payload);
    draw.vertex_payload.clear();
    draws_.clear();
  }
  draws_.push_back(std::move(draw));
  newest_reported_ = false;
  if (src.vertex_payload != nullptr && src.vertex_payload_size != 0u)  // borrowed for this call: the draw copies it
    draws_.back().vertex_payload.assign(src.vertex_payload, src.vertex_payload + src.vertex_payload_size);
  ++draw_count_;
  return true;
}

// Spans join the newest draw (the front end sends them right after it); textures bind and must resolve once a
// resolver is set; palette and copy packets are checked (the copy itself is the gxcore sink's).
bool DrawAssembler::take_resource(const RenderResourcePacket& r) {
  switch (r.kind) {
  case RenderResourceKind::IndexedArraySpan: {
    if (r.size == 0u || r.count == 0u) return refuse("span packet without bytes or vertices");
    if (draws_.empty() || r.index >= ConsumedDraw::kMaxArrays) return true;
    ConsumedDraw& draw = draws_.back();
    if (draw.array_input_count >= ConsumedDraw::kMaxArrays) return true;
    ConsumedArrayInput& in = draw.arrays[draw.array_input_count++];
    in.attr = r.index;
    in.indexed = true;
    in.base = arrays_[r.index].base;
    in.stride = arrays_[r.index].stride;
    in.span_size = r.size;
    in.vertex_offset = r.vertex_offset;
    in.index_size = r.index_size;
    in.element_size = r.element_size;
    resolve_input(in);
    return true;
  }
  case RenderResourceKind::DeviceImage:
  case RenderResourceKind::Texture: {
    if (r.size == 0u) return refuse("texture packet without bytes");
    ConsumedTexture t{};
    t.valid = true;
    t.slot = r.index;
    t.address = r.address;
    t.size = r.size;
    t.format = r.format;
    t.width = r.width;
    t.height = r.height;
    if (r.kind == RenderResourceKind::DeviceImage) {
      // Copy targets are bound from the renderer's texture table. A CPU
      // address here would imply that the input RAM contains the GPU result.
      t.resolved = true;
    } else if (resolver_ != nullptr) {
      NimbusHostRange image{}, palette{};
      if (r.host_data != nullptr) {  // a TMEM preload: the bytes of the load, not RAM now
        image.data = const_cast<void*>(r.host_data);
        image.available = r.host_available;
        t.host_serial = r.host_serial;
      } else if (!resolve_auto(resolver_, r.address, r.size, NIMBUS_GUEST_USE_TEXTURE, &image)) {
        texture_ = t;  // the binding still changes
        return refuse("texture outside guest memory");
      }
      t.resolved = true;
      t.host_data = image.data;
      t.host_available = image.available;
      if (r.tlut_address != 0u && r.tlut_entries != 0u &&
          resolve_auto(resolver_, r.tlut_address, r.tlut_entries * 2u, NIMBUS_GUEST_USE_TLUT, &palette)) {
        t.has_tlut = true;  // a palette only when its bytes resolve
        t.tlut_address = r.tlut_address;
        t.tlut_format = r.tlut_format;
        t.tlut_entries = r.tlut_entries;
        t.tlut_host_data = palette.data;
        t.tlut_host_available = palette.available;
      }
    }
    texture_ = t;
    if (t.slot < ConsumedDraw::kMaxTexmaps) textures_[t.slot] = t;
    return true;
  }
  case RenderResourceKind::Tlut:
    return r.size != 0u || refuse("TLUT packet without bytes");
  case RenderResourceKind::CopyDestination:  // an XFB copy may have no destination yet; a texture copy may not
    return r.size != 0u || r.format == NIMBUS_GXCOPY_XFB_FORMAT || refuse("texture copy without bytes");
  }
  return true;
}

// ---- topology ----

std::uint32_t build_topology_indices(GxPrimitive primitive, std::uint16_t first, std::uint16_t count,
                                     std::vector<std::uint16_t>* out) {
  const std::uint32_t n = topology_index_count(primitive, count);
  if (out == nullptr || n == 0u) return n;
  const std::size_t at = out->size();
  if (at + n > out->capacity()) out->reserve(std::max<std::size_t>(at + n, 2u * out->capacity()));
  out->resize(at + n);
  write_topology_indices(primitive, first, count, out->data() + at);
  return n;
}

}  // namespace nimbus::aurora_recomp
