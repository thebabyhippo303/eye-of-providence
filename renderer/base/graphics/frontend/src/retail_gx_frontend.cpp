// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#include "nimbus/aurora_recomp/retail_gx_frontend.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>

namespace nimbus::aurora_recomp {
namespace {

// Draw opcodes: 0x80 | primitive << 3 | VAT format, primitive 1 unused.
bool is_draw(std::uint8_t op) { return (op & 0xC0u) == 0x80u && ((op >> 3) & 7u) != 1u; }

unsigned be16(const std::uint8_t* p) { return unsigned(p[0]) << 8 | p[1]; }
std::uint32_t be32(const std::uint8_t* p) {
  return std::uint32_t(p[0]) << 24 | std::uint32_t(p[1]) << 16 | std::uint32_t(p[2]) << 8 | p[3];
}
std::uint32_t be24(const std::uint8_t* p) { return std::uint32_t(p[0]) << 16 | std::uint32_t(p[1]) << 8 | p[2]; }

// An indexed load carries 1-16 words from CP array 12 + (opcode - 0x20) / 8.
std::uint8_t indexed_words(std::uint32_t word) { return static_cast<std::uint8_t>(((word >> 12) & 15u) + 1u); }
std::uint8_t indexed_array(std::uint8_t op) { return static_cast<std::uint8_t>(12u + ((op - NIMBUS_GXOP_XF_INDEXED) >> 3)); }

// The shadow's position in a texmap bank (maps 0-3 from `first`, 4-7 0x20 higher): whether `reg` is in it.
bool in_map_bank(std::uint8_t reg, std::uint32_t first) {
  return std::uint32_t(reg) - first < 4u || std::uint32_t(reg) - (first + 0x20u) < 4u;
}

// The transform a draw executes under, from the shadow: XF matrices, lights, channels, the register window,
// viewport and projection, and which position matrices the vertices' PNMTXIDX bytes pick. `out` arrives zeroed:
// flags and masks only gain bits, and a block whose source was never written stays zero.
template <class Draw>
void snapshot_transform(Draw& out, const NimbusGxShadow& gx, const NimbusGxLayout& layout,
                        std::span<const std::uint8_t> vertices, std::uint16_t count) {
  const auto copy = [](auto& to, const auto& from) {
    static_assert(sizeof to == sizeof from, "transform block size");
    std::memcpy(&to, &from, sizeof to);
  };
  const NimbusGxXfRegs& xf = gx.xf;
  if (xf.has_viewport) copy(out.viewport, xf.viewport);
  if (xf.has_projection) {
    copy(out.projection, xf.projection);
    out.projection_type = xf.projection_kind;
  }
  out.transform_flags |= (xf.has_viewport ? kDrawTransformViewportValid : 0u) |
                         (xf.has_projection ? kDrawTransformProjectionValid : 0u);
  out.current_pn_matrix = gx.cp.pn_matrix;
  std::uint32_t picked = 0;
  if ((gx.cp.vcd[0] & 1u) != 0u && layout.size != 0u)  // PNMTXIDX: a vertex's first byte is a matrix row
    for (std::size_t at = 0, v = 0; v < count && at < vertices.size(); ++v, at += layout.size)
      if (vertices[at] / 3u < NIMBUS_GXXF_POS_COUNT) picked |= 1u << (vertices[at] / 3u);
  out.payload_pn_matrix_mask = picked;
  if (picked != 0u) out.transform_flags |= kDrawTransformPayloadPnMatrixValid;
  for (std::uint32_t m = 0; m < NIMBUS_GXXF_POS_COUNT; ++m)
    if (xf.pos_whole[m]) {
      copy(out.position_matrices[m], xf.pos[m]);
      out.position_matrix_valid_mask |= 1u << m;
    }
  copy(out.normal_matrices, xf.nrm);
  copy(out.normal_matrix_word_mask, xf.nrm_written);
  copy(out.light_words, xf.light);
  copy(out.light_word_mask, xf.light_written);
  copy(out.chan_regs, xf.chan);
  out.chan_reg_mask = xf.chan_written;
  copy(out.tex_matrices, xf.tex);
  copy(out.tex_matrix_word_mask, xf.tex_written);
  copy(out.xf_regs, xf.regs);
  out.xf_reg_mask = xf.regs_written;
  copy(out.post_matrices, xf.post);
  copy(out.post_matrix_word_mask, xf.post_written);
  out.dualtex_valid = xf.has_dualtex;
  out.dualtex_info = xf.dualtex;
}

}  // namespace

// While an entry runs: its sink takes the packets; afterwards the previous one is back. Packets made with no entry
// running (set_cp_array, load_cp_reg, a layout derived to check a native primitive) wait in held_: a stream entry
// with a sink sends them first, a native primitive's entry drops them.
struct RetailGxFrontend::Delivery {
  RetailGxFrontend& f;
  PacketSink* outer;
  bool outer_active;
  Delivery(RetailGxFrontend& front, PacketSink* sink, bool send_held = true)
      : f(front), outer(front.sink_), outer_active(front.delivering_) {
    f.sink_ = sink;
    f.delivering_ = true;
    f.sink_refused_ = false;
    f.error_.why = nullptr;
    if (sink != nullptr && send_held && !f.held_.empty()) {
      for (const RenderPacket& p : f.held_) {
        f.packet_ = p;
        f.send_packet();
      }
      f.held_.clear();
    }
  }
  ~Delivery() {
    f.sink_ = outer;
    f.delivering_ = outer_active;
  }
  // The entry's result: parsed whole and no packet refused. A delivered entry starts the recorded stream over.
  bool done(bool parsed) {
    if (!parsed || f.sink_refused_) return false;
    if (f.sink_ != nullptr) {
      nimbus_gxs_clear_stream(&f.shadow_);
      f.held_.clear();
        }
    return true;
  }
};

void RetailGxFrontend::reset(const NimbusGuestMap* host_resolver) {
  nimbus_gxs_init(&shadow_, host_resolver);
  const NimbusGxListener listener{this, &on_stream, &on_state, &on_resource};
  nimbus_gxs_listen(&shadow_, &listener);
  fifo_buffer_.clear();
  held_.clear();
  empty_draws_ = 0;
  next_sequence_ = 0;
  error_ = {};
  frame_fifo_bytes_ = last_command_offset_ = list_offset_ = 0;
  in_list_ = false;
}

void RetailGxFrontend::restart_packet_numbering() {
  next_sequence_ = 0;
}

// ---- packets ----

RenderPacket& RetailGxFrontend::open_packet(RenderPacketKind kind) {
  packet_.kind = kind;
  packet_.stream = {};
  packet_.state = {};
  packet_.resource = {};
  return packet_;
}

void RetailGxFrontend::send_packet() {
  if (sink_ == nullptr) {
    if (!delivering_ && packet_.kind != RenderPacketKind::Draw) held_.push_back(packet_);
    return;
  }
  if (sink_refused_) return;  // the entry fails; nothing after the refused packet goes out
  packet_.sequence = next_sequence_++;
  if (!sink_->submit_packet(packet_)) sink_refused_ = true;
}

void RetailGxFrontend::on_stream(void* self, const NimbusGxStreamNote* n) {
  auto& f = *static_cast<RetailGxFrontend*>(self);
  f.open_packet(RenderPacketKind::Stream).stream = {static_cast<RenderStreamKind>(n->kind), n->address, n->size,
                                                          n->space, n->total};
  f.send_packet();
}

void RetailGxFrontend::on_state(void* self, const NimbusGxStateNote* n) {
  auto& f = *static_cast<RetailGxFrontend*>(self);
  f.open_packet(RenderPacketKind::State).state = {static_cast<RenderStateKind>(n->kind), n->index, n->value, n->aux0,
                                                  n->aux1};
  f.send_packet();
}

void RetailGxFrontend::on_resource(void* self, const NimbusGxResourceNote* n) {
  auto& f = *static_cast<RetailGxFrontend*>(self);
  RenderResourcePacket& r = f.open_packet(RenderPacketKind::Resource).resource;
  r.kind = static_cast<RenderResourceKind>(n->kind);
  r.index = n->index;
  r.address = n->address;
  r.size = n->size;
  r.format = n->format;
  r.count = n->count;
  r.vtx_fmt = n->vtx_fmt;
  r.vertex_offset = n->vertex_offset;
  r.index_size = n->index_size;
  r.element_size = n->element_size;
  r.width = n->width;
  r.height = n->height;
  r.tlut_address = n->tlut_address;
  r.tlut_format = n->tlut_format;
  r.tlut_entries = n->tlut_entries;
  r.copy_src_x = n->copy_src_x;
  r.copy_src_y = n->copy_src_y;
  r.copy_clear = n->copy_clear;
  const bool image = n->kind == NIMBUS_GXN_IMAGE || n->kind == NIMBUS_GXN_DEVICE_IMAGE;
  if (!image || n->index >= NIMBUS_GXS_TEXMAPS || f.tmem_.empty()) {
    f.send_packet();
    return;
  }
  // A map bound as preloaded (IMAGE1 bit 21; TMEM offset bits 0-14 in 32-byte lines, the odd bank's in IMAGE2)
  // reads TMEM as the preloads left it.
  const std::uint32_t m = n->index;
  const std::uint32_t bank = m < 4u ? m : 0x20u + m - 4u;
  const std::uint32_t image1 = f.shadow_.bp.value[NIMBUS_GXBP_IMAGE1 + bank];
  const std::uint32_t image2 = f.shadow_.bp.value[NIMBUS_GXBP_IMAGE2 + bank];
  TmemCopyRef copy;
  if (n->kind == NIMBUS_GXN_IMAGE && (image1 & NIMBUS_GXIMAGE1_PRELOADED) != 0u && n->size != 0u) {
    copy = f.tmem_image((image1 & 0x7FFFu) << 5, (image2 & 0x7FFFu) << 5, n->size, n->format == 6u);
    r.host_data = copy->bytes.data();
    r.host_available = static_cast<std::uint32_t>(copy->bytes.size());
    r.host_serial = copy->serial;
  }
  f.send_packet();
  f.tmem_hold(m, std::move(copy));  // after the packet: the sink has let go of the map's previous image
}

// ---- small forwarders ----

bool RetailGxFrontend::load_cp_reg(std::uint8_t cp_reg, std::uint32_t word) {
  return nimbus_gxs_load_cp(&shadow_, cp_reg, word);
}

bool RetailGxFrontend::derive_vertex_layout(std::uint8_t fmt) { return nimbus_gxs_announce_layout(&shadow_, fmt); }

// A layout for a draw: kept from before, or derived now (announce: with its LAYOUT packet).
bool RetailGxFrontend::layout_for(std::uint8_t fmt, bool announce) {
  if (fmt >= NIMBUS_GXS_FORMATS) return false;
  if (shadow_.layout[fmt].ok) return true;
  return announce ? nimbus_gxs_announce_layout(&shadow_, fmt) : nimbus_gxs_layout(&shadow_, fmt);
}

std::uint32_t RetailGxFrontend::draw_vertex_size(std::uint8_t vtx_fmt) {
  return layout_for(vtx_fmt, false) ? shadow_.layout[vtx_fmt].size : 0u;
}

bool RetailGxFrontend::set_cp_array(std::uint8_t array, std::uint32_t base, std::uint8_t step) {
  return array < NIMBUS_GXS_ARRAYS && load_cp_reg(std::uint8_t(NIMBUS_GXCP_ARRAY_BASE + array), base) &&
         load_cp_reg(std::uint8_t(NIMBUS_GXCP_ARRAY_STRIDE + array), step);
}

bool RetailGxFrontend::set_cp_array_register(std::uint8_t reg, std::uint32_t value) {
  if (!fifo_buffer_.empty() || reg < NIMBUS_GXCP_ARRAY_BASE || reg >= NIMBUS_GXCP_ARRAY_STRIDE + NIMBUS_GXS_ARRAYS)
    return false;
  return nimbus_gxs_set_cp(&shadow_, reg, value, nullptr);
}

void RetailGxFrontend::reset_frame_fifo_offset() {
  frame_fifo_bytes_ = list_offset_ = 0;
  in_list_ = false;
}
void RetailGxFrontend::add_frame_fifo_bytes(std::size_t n) { frame_fifo_bytes_ += n; }
std::size_t RetailGxFrontend::frame_fifo_bytes() const { return frame_fifo_bytes_; }
std::size_t RetailGxFrontend::last_command_offset() const { return last_command_offset_; }
std::size_t RetailGxFrontend::pending_fifo_size() const { return fifo_buffer_.size(); }

bool RetailGxFrontend::fail(const char* why, std::uint8_t op, std::size_t at, Details details) {
  error_.why = why;
  error_.opcode = op;
  error_.offset = at;
  error_.detail = details;
  return false;
}

// ---- direct entries ----

bool RetailGxFrontend::load_xf_direct(const std::uint8_t* bytes, std::uint32_t size) {
  if (!fifo_buffer_.empty() || record_fifo_bytes_ || size < 5u) return false;
  const std::uint8_t op = bytes[0];
  const std::uint32_t word = be32(bytes + 1);
  if (op == NIMBUS_GXOP_XF) {
    const std::uint32_t count = (word >> 16) + 1u;
    if (count > 16u || size != 5u + 4u * count) return false;
    const auto n = static_cast<std::uint8_t>(count);
    (void)nimbus_gxs_load_xf(&shadow_, static_cast<std::uint16_t>(word), n, bytes + 5);
    return true;
  }
  return size == 5u && load_xf_indexed_direct(op, word);
}

bool RetailGxFrontend::load_xf_words_direct(std::uint16_t address, std::uint32_t n, const std::uint32_t* words) {
  if (!fifo_buffer_.empty() || record_fifo_bytes_ || n == 0u || n > 16u) return false;
  (void)nimbus_gxs_load_xf_words(&shadow_, address, static_cast<std::uint8_t>(n), words);
  return true;
}

bool RetailGxFrontend::load_xf_indexed_direct(std::uint8_t op, std::uint32_t word) {
  if (!fifo_buffer_.empty() || record_fifo_bytes_ || (op != 0x20u && op != 0x28u && op != 0x30u))
    return false;  // light loads (0x38) take the stream
  const NimbusGxArrayReg& a = shadow_.cp.array[indexed_array(op)];
  const std::uint32_t at = (word >> 16) * a.stride, n = indexed_words(word);
  NimbusGxArrayRange range{};
  if (!a.has_stride || at + 4u * n == 0u || !nimbus_gxs_array_range(&shadow_, indexed_array(op), at + 4u * n, &range))
    return false;  // the stream reports it
  (void)nimbus_gxs_load_xf(&shadow_, static_cast<std::uint16_t>(word & 0xFFFu), std::uint8_t(n),
                           static_cast<const std::uint8_t*>(range.mem.data) + at);
  return true;
}

bool RetailGxFrontend::load_bp_direct(const std::uint8_t* bytes, std::uint32_t size, std::uint8_t* reg_out,
                                      std::uint32_t* value_out) {
  if (size != 5u || bytes[0] != NIMBUS_GXOP_BP || !load_bp_value(bytes[1], be24(bytes + 2), value_out)) return false;
  *reg_out = bytes[1];
  return true;
}

bool RetailGxFrontend::load_bp_value(std::uint8_t reg, std::uint32_t value, std::uint32_t* value_out) {
  if (!fifo_buffer_.empty() || record_fifo_bytes_ || in_list_) return false;
  // registers whose write does more than the store take the stream
  if (reg == NIMBUS_GXBP_GENMODE || reg == NIMBUS_GXBP_MASK || in_map_bank(reg, NIMBUS_GXBP_IMAGE0) ||
      in_map_bank(reg, NIMBUS_GXBP_IMAGE3) || in_map_bank(reg, NIMBUS_GXBP_SETTLUT) ||
      (reg >= NIMBUS_GXBP_COPY_SRC_XY && reg <= NIMBUS_GXBP_COPY_YSCALE && reg != 0x4Cu) ||
      reg == NIMBUS_GXBP_COPY_GO || reg == NIMBUS_GXBP_TLUT_GO || reg == NIMBUS_GXBP_TMEM_GO)
    return false;
  // where a map reads TMEM: only a map that goes to preloaded texels or comes from them is bound again
  if (in_map_bank(reg, NIMBUS_GXBP_IMAGE1) && ((shadow_.bp.value[reg] | value) & NIMBUS_GXIMAGE1_PRELOADED) != 0u) return false;
  if (in_map_bank(reg, NIMBUS_GXBP_IMAGE2) &&
      (shadow_.bp.value[reg - (NIMBUS_GXBP_IMAGE2 - NIMBUS_GXBP_IMAGE1)] & NIMBUS_GXIMAGE1_PRELOADED) != 0u)
    return false;
  last_command_offset_ = frame_fifo_bytes_;
  *value_out = nimbus_gxs_set_bp(&shadow_, reg, value & 0xFFFFFFu);
  frame_fifo_bytes_ += 5u;
  return true;
}

bool RetailGxFrontend::load_bp_mask_direct(const std::uint8_t* bytes, std::uint32_t size, std::uint32_t* value_out) {
  return size == 5u && bytes[0] == NIMBUS_GXOP_BP && bytes[1] == NIMBUS_GXBP_MASK &&
         load_bp_mask_value(be24(bytes + 2), value_out);
}

bool RetailGxFrontend::load_bp_mask_value(std::uint32_t value, std::uint32_t* value_out) {
  if (!fifo_buffer_.empty() || record_fifo_bytes_ || in_list_) return false;
  last_command_offset_ = frame_fifo_bytes_;
  *value_out = nimbus_gxs_set_bp(&shadow_, NIMBUS_GXBP_MASK, value & 0xFFFFFFu);  // the mask itself is never masked
  frame_fifo_bytes_ += 5u;
  return true;
}

bool RetailGxFrontend::load_cp_direct(const std::uint8_t* bytes, std::uint32_t size, RenderStatePacket* state,
                                      bool* has_state) {
  return size == 6u && bytes[0] == NIMBUS_GXOP_CP && load_cp_value(bytes[1], be32(bytes + 2), state, has_state);
}

bool RetailGxFrontend::load_cp_value(std::uint8_t reg, std::uint32_t value, RenderStatePacket* state,
                                     bool* has_state) {
  if (!fifo_buffer_.empty() || record_fifo_bytes_ || in_list_) return false;
  if (reg >= NIMBUS_GXCP_ARRAY_BASE && reg < NIMBUS_GXCP_ARRAY_STRIDE + NIMBUS_GXS_ARRAYS)
    return false;  // array registers: set_cp_array_register or the stream
  NimbusGxStateNote note{};
  (void)nimbus_gxs_set_cp(&shadow_, reg, value, &note);
  *has_state = note.kind != 0u;
  if (*has_state) *state = {static_cast<RenderStateKind>(note.kind), note.index, note.value, note.aux0, note.aux1};
  frame_fifo_bytes_ += 6u;
  return true;
}

void RetailGxFrontend::snapshot_matrices(ConsumedDraw& out) const {
  const NimbusGxXfRegs& xf = shadow_.xf;
  std::uint32_t whole = 0;
  for (std::uint32_t m = 0; m < NIMBUS_GXXF_POS_COUNT; ++m) {
    if (xf.pos_whole[m]) {
      std::memcpy(out.position_matrices[m], xf.pos[m], sizeof xf.pos[m]);
      whole |= 1u << m;
    } else {
      std::fill(std::begin(out.position_matrices[m]), std::end(out.position_matrices[m]), 0.0f);  // not whole: zero
    }
  }
  out.position_matrix_valid_mask = whole;
  out.current_pn_matrix = shadow_.cp.pn_matrix;
  std::memcpy(out.tex_matrices, xf.tex, sizeof xf.tex);
  std::memcpy(out.tex_matrix_word_mask, xf.tex_written, sizeof xf.tex_written);
  std::memcpy(out.normal_matrices, xf.nrm, sizeof xf.nrm);
  std::memcpy(out.normal_matrix_word_mask, xf.nrm_written, sizeof xf.nrm_written);
  std::memcpy(out.xf_regs, xf.regs, sizeof xf.regs);  // matrix indices, texgen and dual-texture setup
  out.xf_reg_mask = xf.regs_written;
}

bool RetailGxFrontend::build_direct_draw(std::uint8_t command, std::uint16_t count,
                                         std::span<const std::uint8_t> vertices, ConsumedDraw& draw) {
  if (!is_draw(command) || count == 0u || !fifo_buffer_.empty()) return false;
  const std::uint8_t fmt = command & 7u;
  if (!layout_for(fmt, false)) return false;
  const NimbusGxLayout& layout = shadow_.layout[fmt];
  if (layout.size == 0u || std::uint64_t(count) * layout.size != vertices.size() ||
      layout.fields > ConsumedDraw::kMaxArrays)
    return false;
  draw.primitive = command & 0xF8u;
  draw.vtx_fmt = fmt;
  draw.vertex_count = count;
  draw.vertex_size = layout.size;
  draw.vertex_payload.assign(vertices.begin(), vertices.end());
  for (std::uint32_t i = 0; i < layout.fields; ++i) {
    const NimbusGxIndexField& f = layout.field[i];
    if (!f.ok || f.array >= NIMBUS_GXS_ARRAYS) return false;
    const NimbusGxArrayReg& reg = shadow_.cp.array[f.array];
    std::uint32_t span = 0;  // with the stride register as it stands (0 until written)
    NimbusGxArrayRange range{};
    if (!nimbus_gxs_index_span(vertices.data(), layout.size, count, f.at, f.width, reg.stride, f.elem, f.bias, &span) ||
        !nimbus_gxs_array_range(&shadow_, f.array, span, &range))
      return false;
    ConsumedArrayInput& in = draw.arrays[i];
    in = {.host_data = range.mem.data, .host_available = range.mem.available, .attr = f.array, .base = reg.base,
          .stride = range.stride, .span_size = span, .vertex_offset = f.at, .index_size = f.width,
          .element_size = f.elem, .indexed = true, .resolved = true};
    // Positions, colours and texcoords keep only the index interval they use: indices are rebased to the lowest
    // one in this draw's own payload copy, the array start moved up to match. (Normals are read whole.)
    if (f.array == 1u || f.bias != 0u) continue;
    std::uint32_t low = 0xFFFFu;
    for (std::uint32_t v = 0; v < count; ++v) {
      const std::uint8_t* p = vertices.data() + std::size_t(v) * layout.size + f.at;
      low = std::min<std::uint32_t>(low, f.width == 1u ? p[0] : be16(p));
    }
    const std::uint64_t skip = std::uint64_t(low) * range.stride;
    if (skip == 0u || skip >= span || skip >= range.mem.available) continue;
    in.host_data = static_cast<const std::uint8_t*>(range.mem.data) + skip;
    in.base += std::uint32_t(skip);
    in.span_size -= std::uint32_t(skip);
    in.host_available -= std::uint32_t(skip);
    for (std::uint32_t v = 0; v < count; ++v) {
      std::uint8_t* p = draw.vertex_payload.data() + std::size_t(v) * layout.size + f.at;
      const std::uint32_t index = (f.width == 1u ? p[0] : be16(p)) - low;
      if (f.width == 1u) {
        p[0] = std::uint8_t(index);
      } else {
        p[0] = std::uint8_t(index >> 8);
        p[1] = std::uint8_t(index);
      }
    }
  }
  draw.array_input_count = layout.fields;
  snapshot_transform(draw, shadow_, layout, vertices, count);
  count_draw();
  return true;
}

bool RetailGxFrontend::validate_native_primitive(std::uint8_t command, std::uint16_t count,
                                                 std::span<const std::uint8_t> vertices) {
  if (!is_draw(command) || count == 0u || !fifo_buffer_.empty() || !derive_vertex_layout(command & 7u)) return false;
  const NimbusGxLayout& layout = shadow_.layout[command & 7u];
  if (std::uint64_t(count) * layout.size != vertices.size()) return false;
  for (std::uint32_t i = 0; i < layout.fields; ++i) {
    const NimbusGxIndexField& f = layout.field[i];
    if (!f.ok || f.array >= NIMBUS_GXS_ARRAYS) return false;
    // every index must land in an array that is bound and resolves for the whole span
    const NimbusGxArrayReg& a = shadow_.cp.array[f.array];
    std::uint32_t span = 0;
    NimbusHostRange whole{};
    if (!nimbus_gxs_index_span(vertices.data(), layout.size, count, f.at, f.width, a.stride, f.elem, f.bias, &span) ||
        !a.has_base || !a.has_stride ||
        !nimbus_guest_map_lookup(&shadow_.resolver, a.base, span, NIMBUS_GUEST_SPACE_PHYSICAL,
                                               NIMBUS_GUEST_USE_VERTEX_ARRAY, &whole))
      return false;
  }
  return true;
}

bool RetailGxFrontend::submit_native_primitive(std::uint8_t command, std::uint16_t count,
                                               std::span<const std::uint8_t> vertices, PacketSink& sink) {
  if (!validate_native_primitive(command, count, vertices)) return false;
  Delivery delivery(*this, &sink, false);
  if (!parse_draw(command, vertices, count, last_command_offset_)) return false;
  return delivery.done(true);
}

// ---- stream entries ----

bool RetailGxFrontend::write_fifo(std::span<const std::uint8_t> bytes) {
  // buffered only: a command split across writes is parsed (and recorded) whole at the next flush
  const std::size_t had = fifo_buffer_.size();
  if (bytes.empty()) return false;
  fifo_buffer_.resize(had + bytes.size());
  std::memcpy(fifo_buffer_.data() + had, bytes.data(), bytes.size());
  return true;
}

bool RetailGxFrontend::flush(PacketSink* sink) {
  Delivery delivery(*this, sink);
  std::size_t used = 0;
  if (!parse(fifo_buffer_, 0, record_fifo_bytes_, used)) return false;  // the buffer stays for a later try
  fifo_buffer_.erase(fifo_buffer_.begin(), std::next(fifo_buffer_.begin(), std::ptrdiff_t(used)));
  return delivery.done(true);
}

bool RetailGxFrontend::write_and_flush(std::span<const std::uint8_t> bytes, PacketSink* sink) {
  if (!fifo_buffer_.empty() || bytes.empty()) return write_fifo(bytes) && flush(sink);
  Delivery delivery(*this, sink);
  std::size_t used = 0;
  if (!parse(bytes, 0, record_fifo_bytes_, used)) return false;  // a parse error buffers nothing
  if (used < bytes.size()) fifo_buffer_.insert(fifo_buffer_.end(), bytes.begin() + std::ptrdiff_t(used), bytes.end());
  return delivery.done(true);
}

bool RetailGxFrontend::write_display_list(std::span<const std::uint8_t> bytes, PacketSink* sink) {
  Delivery delivery(*this, sink);
  if (!bytes.empty()) {
    std::size_t used = 0;
    if (!nimbus_gxs_record(&shadow_, bytes.data(), std::uint32_t(bytes.size())) || !parse(bytes, 1, false, used) ||
        used != bytes.size())
      return false;
  }
  return delivery.done(true);
}

// ---- value entries: one whole command, as write_and_flush of its FIFO bytes runs it ----
// A partial command already buffered: the command's bytes are made and go behind it the same way.

bool RetailGxFrontend::count_command(std::uint32_t n) {
  static const std::uint8_t any = 0;  // the recorded stream counts bytes; it never reads them
  return !record_fifo_bytes_ || nimbus_gxs_record(&shadow_, &any, n);
}
std::size_t RetailGxFrontend::command_offset() const { return in_list_ ? list_offset_ : frame_fifo_bytes_; }
void RetailGxFrontend::end_command(std::uint32_t n) {
  if (!in_list_) frame_fifo_bytes_ += n;
}

bool RetailGxFrontend::apply_bp(std::uint8_t reg, std::uint32_t value, PacketSink* sink) {
  value &= 0xFFFFFFu;
  if (!fifo_buffer_.empty()) {
    const std::uint8_t b[5] = {NIMBUS_GXOP_BP, reg, std::uint8_t(value >> 16), std::uint8_t(value >> 8),
                               std::uint8_t(value)};
    return write_and_flush(b, sink);
  }
  Delivery delivery(*this, sink);
  if (!count_command(5u)) return false;
  last_command_offset_ = command_offset();
  bp_write(reg, value);
  end_command(5u);
  return delivery.done(true);
}

bool RetailGxFrontend::apply_cp(std::uint8_t reg, std::uint32_t value, PacketSink* sink) {
  if (!fifo_buffer_.empty()) {
    const std::uint8_t b[6] = {NIMBUS_GXOP_CP, reg, std::uint8_t(value >> 24), std::uint8_t(value >> 16),
                               std::uint8_t(value >> 8), std::uint8_t(value)};
    return write_and_flush(b, sink);
  }
  Delivery delivery(*this, sink);
  if (!count_command(6u) || !load_cp_reg(reg, value)) return false;
  end_command(6u);
  return delivery.done(true);
}

bool RetailGxFrontend::apply_xf(std::uint16_t address, std::uint32_t n, const std::uint32_t* words, PacketSink* sink) {
  if (n == 0u || n > 16u) return false;
  if (!fifo_buffer_.empty()) {
    std::uint8_t b[5 + 4 * 16];
    const std::uint32_t header = (n - 1u) << 16 | address;
    for (unsigned i = 0; i < 4u; ++i) b[1 + i] = std::uint8_t(header >> (24 - 8 * i));
    b[0] = NIMBUS_GXOP_XF;
    for (std::uint32_t w = 0; w < n; ++w)
      for (unsigned i = 0; i < 4u; ++i) b[5 + 4 * w + i] = std::uint8_t(words[w] >> (24 - 8 * i));
    return write_and_flush({b, 5u + 4u * n}, sink);
  }
  Delivery delivery(*this, sink);
  // the load is reported before its words land
  if (!count_command(5u + 4u * n) || !nimbus_gxs_note_xf(&shadow_, address, std::uint8_t(n))) return false;
  (void)nimbus_gxs_load_xf_words(&shadow_, address, std::uint8_t(n), words);
  end_command(5u + 4u * n);
  return delivery.done(true);
}

bool RetailGxFrontend::apply_xf_indexed(std::uint8_t op, std::uint32_t word, PacketSink* sink) {
  if (op != 0x20u && op != 0x28u && op != 0x30u && op != 0x38u) return false;
  if (!fifo_buffer_.empty()) {
    const std::uint8_t b[5] = {op, std::uint8_t(word >> 24), std::uint8_t(word >> 16), std::uint8_t(word >> 8),
                               std::uint8_t(word)};
    return write_and_flush(b, sink);
  }
  Delivery delivery(*this, sink);
  if (!count_command(5u) || !parse_indexed_xf(op, word, command_offset())) return false;
  end_command(5u);
  return delivery.done(true);
}

bool RetailGxFrontend::apply_draw(std::uint8_t command, std::uint16_t count, std::span<const std::uint8_t> vertices,
                                  PacketSink* sink) {
  if (!is_draw(command)) return false;
  const std::uint8_t fmt = command & 7u;
  // A draw whose bytes do not fit its layout (or one behind a buffered partial command) takes the byte path with its
  // bytes, which treats it the way it treats such bytes.
  const auto bytes_path = [&] {
    std::vector<std::uint8_t> b(3u + vertices.size());
    b[0] = command;
    b[1] = std::uint8_t(count >> 8);
    b[2] = std::uint8_t(count);
    if (!vertices.empty()) std::memcpy(b.data() + 3, vertices.data(), vertices.size());
    return write_and_flush(b, sink);
  };
  if (!fifo_buffer_.empty() || (count == 0u && !vertices.empty())) return bytes_path();
  Delivery delivery(*this, sink);
  if (count == 0u) {  // no vertices: no layout needed, nothing drawn
    if (!count_command(3u)) return false;
    ++empty_draws_;
    end_command(3u);
    return delivery.done(true);
  }
  // in the parser's order: the layout (announced when derived here), then the size it gives
  if (!layout_for(fmt, true))
    return fail("draw with underivable vertex layout", command, command_offset(), {fmt, count});
  if (std::uint64_t(count) * shadow_.layout[fmt].size != vertices.size()) return bytes_path();
  const std::uint32_t n = 3u + std::uint32_t(vertices.size());
  if (!count_command(n)) return false;
  last_command_offset_ = command_offset();
  if (!parse_draw(command, vertices, count, last_command_offset_)) return false;
  end_command(n);
  return delivery.done(true);
}

bool RetailGxFrontend::apply_invalidate_vtx(PacketSink* sink) {
  if (!fifo_buffer_.empty()) {
    const std::uint8_t b[1] = {NIMBUS_GXOP_FLUSH_VERTICES};
    return write_and_flush(b, sink);
  }
  Delivery delivery(*this, sink);
  if (!count_command(1u) || !nimbus_gxs_flush_vertices(&shadow_)) return false;
  end_command(1u);
  return delivery.done(true);
}

// A BP write through the shadow. One whose side effect cannot resolve guest memory (an image address, a copy without
// a destination) keeps its register and the stream goes on: at worst one binding is a frame late. The first few are
// logged.
void RetailGxFrontend::bp_write(std::uint8_t reg, std::uint32_t value) {
  if (!nimbus_gxs_bp_command(&shadow_, reg, value)) {
    static std::atomic<unsigned> counter{0};
    const unsigned refused = counter.fetch_add(1, std::memory_order_relaxed) + 1u;
    if (refused <= 8u)
      std::fprintf(stderr, "nimbus: BP write not applied reg=%02x value=%06x (%u)\n", reg, value, refused);
  }
  if (reg == NIMBUS_GXBP_TMEM_GO && value != 0u) tmem_preload(value);
}

// A TMEM preload (BP 0x63 after the source 0x60 and the even / odd bank lines 0x61 / 0x62): tile count bits 0-14
// (32-byte lines), type bits 15-16 (3: RGBA8, each tile a line to the even bank then a line to the odd). A load that
// runs past the end of TMEM is cut there.
void RetailGxFrontend::tmem_preload(std::uint32_t mode) {
  constexpr std::uint32_t kTmem = 1u << 20, kLine = 32u;
  const std::uint32_t lines = mode & 0x7FFFu;
  const bool rgba8 = ((mode >> 15) & 3u) == 3u;
  const std::uint32_t src = (shadow_.bp.value[0x60] & 0x1FFFFFu) << 5;
  std::uint32_t even = (shadow_.bp.value[0x61] & 0x7FFFu) * kLine, odd = (shadow_.bp.value[0x62] & 0x7FFFu) * kLine;
  const std::uint32_t bytes = lines * kLine * (rgba8 ? 2u : 1u);
  NimbusHostRange range{};
  if (lines == 0u || !nimbus_guest_map_lookup(&shadow_.resolver, src, bytes, NIMBUS_GUEST_SPACE_PHYSICAL,
                                              NIMBUS_GUEST_USE_TEXTURE, &range))
    return;
  if (tmem_.size() != kTmem) tmem_.assign(kTmem, 0u);
  const auto* from = static_cast<const std::uint8_t*>(range.data);
  const std::uint32_t have = std::min(bytes, range.available);
  if (!rgba8) {
    const std::uint32_t n = even < kTmem ? std::min(have, kTmem - even) : 0u;
    std::memcpy(tmem_.data() + even, from, n);
  } else {
    for (std::uint32_t at = 0; at + 2u * kLine <= have && even + kLine <= kTmem && odd + kLine <= kTmem;
         at += 2u * kLine, even += kLine, odd += kLine) {
      std::memcpy(tmem_.data() + even, from + at, kLine);
      std::memcpy(tmem_.data() + odd, from + at + kLine, kLine);
    }
  }
  ++tmem_generation_;
}

// The bytes of a preloaded image as TMEM holds them now, in RAM layout (RGBA8: the even and odd bank lines
// interleaved again), `size` of them; past the end of TMEM, zeros. One copy per load generation and image.
RetailGxFrontend::TmemCopyRef RetailGxFrontend::tmem_image(std::uint32_t even, std::uint32_t odd, std::uint32_t size,
                                                           bool rgba8) {
  constexpr std::uint32_t kTmem = 1u << 20, kLine = 32u;
  if (!rgba8) odd = 0u;  // only RGBA8 reads the odd bank
  TmemImage& last = tmem_last_;
  if (last.copy && last.generation == tmem_generation_ && last.even == even && last.odd == odd &&
      last.size == size && last.rgba8 == rgba8)
    return last.copy;
  const auto copy = std::make_shared<TmemCopy>();
  copy->serial = ++tmem_serial_;
  copy->bytes.assign(size, std::uint8_t{0});
  std::uint8_t* const out = copy->bytes.data();
  last = TmemImage{even, odd, size, rgba8, tmem_generation_, copy};
  if (!rgba8) {
    if (even < kTmem) std::memcpy(out, tmem_.data() + even, std::min(size, kTmem - even));
  } else {
    for (std::uint32_t at = 0; at + 2u * kLine <= size && even + kLine <= kTmem && odd + kLine <= kTmem;
         at += 2u * kLine, even += kLine, odd += kLine) {
      std::memcpy(out + at, tmem_.data() + even, kLine);
      std::memcpy(out + at + kLine, tmem_.data() + odd, kLine);
    }
  }
  return copy;
}

// Map `map` reads `copy` from now on (null: guest RAM).
void RetailGxFrontend::tmem_hold(std::uint32_t map, TmemCopyRef copy) {
  TmemBound& bound = tmem_bound_[map];
  if (bound.copy == copy) return;
  if (bound.copy && bound.draws != draw_count_) tmem_retired_.push_back(TmemRetired{std::move(bound.copy), draw_count_});
  bound = TmemBound{std::move(copy), draw_count_};
}

// A draw goes out: the copies whose maps let go two draws ago have no reader left.
void RetailGxFrontend::count_draw() {
  ++draw_count_;
  while (!tmem_retired_.empty() && tmem_retired_.front().draws + 2u <= draw_count_) tmem_retired_.pop_front();
}

// ---- the parser ----

bool RetailGxFrontend::parse(std::span<const std::uint8_t> bytes, std::uint32_t depth, bool record,
                             std::size_t& used) {
  if (depth > NIMBUS_GXS_LIST_DEPTH) return false;
  const bool top = depth == 0u && !in_list_;
  // a command's frame offset: top-level commands count from the frame's first FIFO byte, a list's commands report
  // the CALL_LIST that called them
  const auto offset_of = [&](std::size_t at) { return top ? frame_fifo_bytes_ + at : list_offset_; };
  const auto keep = [&](std::size_t at, std::size_t n) {
    return !record || nimbus_gxs_record(&shadow_, &bytes[at], static_cast<std::uint32_t>(n));
  };
  std::size_t pos = 0;
  bool partial = false;  // a trailing command not all here: it stays unconsumed
  while (pos < bytes.size() && !partial) {
    const std::uint8_t op = bytes[pos];
    const std::uint8_t* const p = &bytes[pos];
    const std::size_t left = bytes.size() - pos;
    if (is_draw(op)) {
      if (left < 3u) { partial = true; continue; }
      const std::uint16_t count = be16(p + 1);
      if (count == 0u) {  // no vertices: no layout needed, nothing drawn
        if (!keep(pos, 3)) return false;
        ++empty_draws_;
        pos += 3;
        continue;
      }
      if (!layout_for(op & 7u, true)) return fail("draw with underivable vertex layout", op, pos, {op & 7u, count});
      const std::size_t n = 3u + std::size_t(count) * shadow_.layout[op & 7u].size;
      if (left < n) { partial = true; continue; }
      if (!keep(pos, n)) return false;
      last_command_offset_ = offset_of(pos);
      if (!parse_draw(op, bytes.subspan(pos + 3, n - 3), count, last_command_offset_)) return false;
      pos += n;
      continue;
    }
    switch (op) {
    case NIMBUS_GXOP_NOP:
      if (!keep(pos, 1)) return false;
      pos += 1;
      break;
    case NIMBUS_GXOP_FLUSH_VERTICES:
      if (!keep(pos, 1) || !nimbus_gxs_flush_vertices(&shadow_)) return false;
      pos += 1;
      break;
    case NIMBUS_GXOP_CP:
      if (left < 6u) { partial = true; break; }
      if (!keep(pos, 6) || !load_cp_reg(p[1], be32(p + 2))) return false;
      pos += 6;
      break;
    case NIMBUS_GXOP_XF: {
      if (left < 5u) { partial = true; break; }
      const std::uint32_t header = be32(p + 1);
      const std::uint32_t word_count = (header >> 16) + 1u;
      // Match the typed XF entry and stream splitter. A corrupt display-list header must not
      // turn subsequent commands into a buffered payload that poisons the next top-level write.
      if (word_count > 16u) return fail("XF command exceeds 16 words", op, pos, {word_count});
      const std::size_t n = 5u + 4u * word_count;
      if (left < n) { partial = true; break; }
      // the load is reported before its words land
      if (!keep(pos, n) || !nimbus_gxs_note_xf(&shadow_, std::uint16_t(header), static_cast<std::uint8_t>(word_count))) return false;
      (void)nimbus_gxs_load_xf(&shadow_, std::uint16_t(header), static_cast<std::uint8_t>(word_count), p + 5);
      pos += n;
      break;
    }
    case 0x20: case 0x28: case 0x30: case 0x38:
      if (left < 5u) { partial = true; break; }
      if (!keep(pos, 5) || !parse_indexed_xf(op, be32(p + 1), pos)) return false;
      pos += 5;
      break;
    case NIMBUS_GXOP_CALL_LIST: {
      if (left < 9u) { partial = true; break; }
      if (!keep(pos, 9)) return false;
      const std::size_t at = pos;
      pos += 9;
      if (!call_list(be32(p + 1), be32(p + 5), op, at, offset_of(at), depth)) return false;
      break;
    }
    case NIMBUS_GXOP_BP: {
      if (left < 5u) { partial = true; break; }
      if (!keep(pos, 5)) return false;
      last_command_offset_ = offset_of(pos);
      const std::uint32_t raw = be32(p + 1);
      bp_write(std::uint8_t(raw >> 24), raw & 0xFFFFFFu);
      pos += 5;
      break;
    }
    default:
      return fail("unknown FIFO opcode", op, pos);
    }
  }
  if (top) frame_fifo_bytes_ += pos;  // top-level parses move the frame cursor by what they consumed
  used = pos;
  return true;
}

// XF words from element `index` of CP array 12-15 (A position, B normal, C texture matrices, D lights); without a
// stride there is no element and the command fails.
bool RetailGxFrontend::parse_indexed_xf(std::uint8_t op, std::uint32_t word, std::size_t at) {
  const std::uint8_t array = indexed_array(op), n = indexed_words(word);
  const std::uint32_t index = word >> 16;
  const std::uint16_t address = static_cast<std::uint16_t>(word & 0xFFFu);
  const NimbusGxArrayReg& a = shadow_.cp.array[array];
  const std::uint32_t span = a.has_stride ? index * a.stride + 4u * n : 0u;
  NimbusGxArrayRange range{};
  if (span == 0u) return fail("indexed XF load from an array with no stride", op, at, {array, index});
  if (!nimbus_gxs_array_range(&shadow_, array, span, &range))
    return fail("indexed XF load outside guest memory", op, at, {array, index, span});
  (void)nimbus_gxs_load_xf(&shadow_, address, n, static_cast<const std::uint8_t*>(range.mem.data) + index * a.stride);
  if (!nimbus_gxs_note_xf(&shadow_, address, n)) return false;  // the plain XF packet first, then the indexed one
  open_packet(RenderPacketKind::State).state = {RenderStateKind::IndexedXfLoad, array, index, address, n};
  send_packet();
  return true;
}

// A called list: resolved, its bytes counted into the recorded stream, then parsed whole one level down, its
// commands reporting the call's frame offset. An empty list does nothing.
bool RetailGxFrontend::call_list(std::uint32_t address, std::uint32_t size, std::uint8_t op, std::size_t at,
                                 std::size_t offset, std::uint32_t depth) {
  if (size == 0u) return true;
  NimbusHostRange range{};
  if (!nimbus_gxs_open_list(&shadow_, address, size, &range))
    return fail("display list outside guest memory", op, at, {size, address});
  if (!nimbus_gxs_record(&shadow_, range.data, range.size)) return false;
  const std::span<const std::uint8_t> list(static_cast<const std::uint8_t*>(range.data), range.size);
  const bool outer_in = in_list_;
  const std::size_t outer_offset = list_offset_;
  in_list_ = true;
  list_offset_ = offset;
  std::size_t used = 0;
  const bool whole = parse(list, depth + 1u, false, used) && used == list.size();
  in_list_ = outer_in;
  list_offset_ = outer_offset;
  return whole;
}

// A draw packet (vertices and the transform they draw under), then one span packet per index field: the bytes its
// indices reach into its array, which must resolve.
bool RetailGxFrontend::parse_draw(std::uint8_t command, std::span<const std::uint8_t> vertices, std::uint16_t count,
                                  std::size_t at) {
  const std::uint8_t fmt = command & 7u;
  if (count == 0u || vertices.empty()) return fail("draw without vertices", command, at, {count});
  if (!layout_for(fmt, true)) return fail("draw with underivable vertex layout", command, at, {fmt, count});
  const NimbusGxLayout& layout = shadow_.layout[fmt];
  RenderPacket& packet = open_packet(RenderPacketKind::Draw);
  packet.draw = RenderDrawPacket{};
  packet.draw.primitive = command & 0xF8u;
  packet.draw.vtx_fmt = fmt;
  packet.draw.vertex_count = count;
  packet.draw.vertex_size = layout.size;
  packet.draw.vertex_payload = vertices.data();  // borrowed: valid while the sink takes the packet
  packet.draw.vertex_payload_size = static_cast<std::uint32_t>(vertices.size());
  snapshot_transform(packet.draw, shadow_, layout, vertices, count);
  send_packet();
  count_draw();
  for (std::uint32_t i = 0; i < layout.fields; ++i) {
    const NimbusGxIndexField& f = layout.field[i];
    if (!f.ok || f.array >= NIMBUS_GXS_ARRAYS) return fail("draw with an invalid index field", command, at, {fmt, i});
    const NimbusGxArrayReg& reg = shadow_.cp.array[f.array];
    const std::uint32_t stride = reg.has_stride ? reg.stride : 0u;
    std::uint32_t span = 0;
    if (!nimbus_gxs_index_span(vertices.data(), layout.size, count, f.at, f.width, stride, f.elem, f.bias, &span))
      return fail("indexed span failed", command, at, {f.array, stride, f.at, f.width});
    NimbusGxArrayRange range{};
    if (!nimbus_gxs_array_range(&shadow_, f.array, span, &range))
      return fail("indexed array outside guest memory", command, at, {f.array, span});
    RenderResourcePacket& r = open_packet(RenderPacketKind::Resource).resource;
    r.kind = RenderResourceKind::IndexedArraySpan;
    r.index = f.array;
    r.size = span;
    r.count = count;
    r.vtx_fmt = fmt;
    r.vertex_offset = f.at;
    r.index_size = f.width;
    r.element_size = f.elem;
      send_packet();
  }
  return true;
}

}  // namespace nimbus::aurora_recomp
