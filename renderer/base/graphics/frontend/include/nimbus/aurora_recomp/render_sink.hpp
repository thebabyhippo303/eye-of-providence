// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
//
// render_sink.hpp - what a GX front end hands the renderer: render packets (byte streams, register changes, guest
// resources, draws), the PacketSink that takes them, and the consuming sink that folds them into
// ConsumedDraws - each draw with the bindings and the transform it executes under - for the planner.

#pragma once

#include "nimbus/gx_recomp.h"  // the shadow's note kinds and sizes, the guest resolver

#include <cstddef>
#include <cstdint>
#include <vector>

namespace nimbus::aurora_recomp {

// ---- packets ----

enum class RenderPacketKind : std::uint32_t { Empty, Stream, State, Resource, Draw };

// The kinds below carry the numbers of the shadow notes they come from (nimbus/gx_recomp.h).
enum class RenderStreamKind : std::uint32_t { FifoBytes = NIMBUS_GXN_FIFO, DisplayList = NIMBUS_GXN_LIST };
enum class RenderStateKind : std::uint32_t {
  CpArrayBase = NIMBUS_GXN_ARRAY_BASE, CpArrayStride = NIMBUS_GXN_ARRAY_STRIDE, CpVcd = NIMBUS_GXN_VCD,
  CpVat = NIMBUS_GXN_VAT, VertexLayout = NIMBUS_GXN_LAYOUT, BpReg = NIMBUS_GXN_BP, XfLoad = NIMBUS_GXN_XF,
  IndexedXfLoad = NIMBUS_GXN_XF_INDEXED, CullAll = NIMBUS_GXN_CULL, InvalidateVtxCache = NIMBUS_GXN_FLUSH_VERTICES
};
enum class RenderResourceKind : std::uint32_t {
  IndexedArraySpan = NIMBUS_GXN_SPAN, Texture = NIMBUS_GXN_IMAGE, Tlut = NIMBUS_GXN_PALETTE,
  CopyDestination = NIMBUS_GXN_COPY, DeviceImage = NIMBUS_GXN_DEVICE_IMAGE
};

// GX draw opcodes (hardware command bytes, the VAT format bits masked out); lines and points have no triangle form.
enum class GxPrimitive : std::uint32_t {
  Quads = 0x80, Triangles = 0x90, TriangleStrip = 0x98, TriangleFan = 0xA0, Lines = 0xA8, LineStrip = 0xB0,
  Points = 0xB8
};

// Command bytes: FIFO bytes recorded (size, running total) or a called display list (address, size, space).
struct RenderStreamPacket {
  RenderStreamKind kind{RenderStreamKind::FifoBytes};
  std::uint32_t address{}, size{}, address_space{}, total_size{};
};

// A register change; index / value / aux0 / aux1 as the shadow's NimbusGxStateNote of the same kind.
struct RenderStatePacket {
  RenderStateKind kind{RenderStateKind::CpArrayBase};
  std::uint32_t index{}, value{}, aux0{}, aux1{};
};

// Guest memory a draw depends on; fields as the shadow's NimbusGxResourceNote of the same kind.
struct RenderResourcePacket {
  RenderResourceKind kind{RenderResourceKind::IndexedArraySpan};
  std::uint32_t index{}, address{}, size{}, format{}, count{};
  std::uint32_t vtx_fmt{}, vertex_offset{}, index_size{}, element_size{};  // spans
  std::uint32_t width{}, height{};                                          // images, copies
  std::uint32_t tlut_address{}, tlut_format{}, tlut_entries{};              // colour-index images
  std::uint32_t copy_src_x{}, copy_src_y{}, copy_clear{};                   // copies
  // An image the front end already holds the bytes of (a TMEM preload): read these, not guest RAM at `address`.
  // host_serial names them, a new number for each copy, never 0. They are lent until the draws that sample them are
  // planned: unlike guest RAM they do not wait for the GPU, and another copy may lie at the same place later.
  const void* host_data{};
  std::uint32_t host_available{};
  std::uint64_t host_serial{};
};

// DrawTransform::transform_flags
inline constexpr std::uint32_t kDrawTransformViewportValid = 1u << 0;
inline constexpr std::uint32_t kDrawTransformProjectionValid = 1u << 1;
inline constexpr std::uint32_t kDrawTransformPayloadPnMatrixValid = 1u << 2;  // payload_pn_matrix_mask is not 0

// The transform a draw executes under, as the shadow held it when the draw was parsed: the XF matrices, lights,
// colour channels, the raw register window, viewport and projection, so a consumer never tracks XF state itself.
// The *_mask members have one bit per word written (one per matrix in position_matrix_valid_mask).
struct DrawTransform {
  // kDrawTransform* bits; the position matrix MatrixIndexA picks; the ones the vertices' PNMTXIDX bytes pick; the
  // position matrices loaded whole.
  std::uint32_t transform_flags{}, current_pn_matrix{}, payload_pn_matrix_mask{}, position_matrix_valid_mask{};
  float position_matrices[NIMBUS_GXXF_POS_COUNT][12] = {};
  float normal_matrices[NIMBUS_GXXF_NRM_COUNT][9] = {};
  float tex_matrices[NIMBUS_GXXF_TEX_COUNT][12] = {};
  float post_matrices[NIMBUS_GXXF_POST_ROWS][4] = {};
  std::uint16_t normal_matrix_word_mask[NIMBUS_GXXF_NRM_COUNT] = {}, tex_matrix_word_mask[NIMBUS_GXXF_TEX_COUNT] = {};
  std::uint8_t post_matrix_word_mask[NIMBUS_GXXF_POST_ROWS] = {};
  std::uint32_t light_words[NIMBUS_GXXF_LIGHTS][16] = {};
  std::uint16_t light_word_mask[NIMBUS_GXXF_LIGHTS] = {};
  std::uint32_t chan_regs[NIMBUS_GXXF_CHANS] = {}, chan_reg_mask = 0;
  std::uint32_t xf_regs[NIMBUS_GXXF_REG_COUNT] = {};
  std::uint64_t xf_reg_mask{};
  float viewport[6] = {}, projection[6] = {};
  std::uint32_t projection_type{}, dualtex_info{};
  bool dualtex_valid{};
};

// One primitive draw: its vertex bytes (borrowed: valid while the sink takes the packet) and its transform.
struct RenderDrawPacket : DrawTransform {
  std::uint32_t primitive{}, vtx_fmt{}, vertex_count{}, vertex_size{};
  const std::uint8_t* vertex_payload{};  // vertex_payload_size bytes
  std::uint32_t vertex_payload_size{};
};

// One packet of the stream a front end sends: `kind` picks the live member; `sequence` rises by one per packet.
struct RenderPacket {
  RenderPacketKind kind{RenderPacketKind::Empty};
  std::uint32_t sequence{};
  RenderDrawPacket draw;
  RenderStatePacket state;
  RenderResourcePacket resource;
  RenderStreamPacket stream;
};

// Where a front end sends its packets. submit_packet returns false when the sink refuses the packet.
class PacketSink {
 public:
  virtual ~PacketSink();
  virtual bool submit_packet(const RenderPacket&) = 0;
};

// ---- consumed draws ----

// A CP array binding as the consuming sink follows it from state packets.
struct ConsumedArrayBinding {
  std::uint32_t base = 0, stride = 0;
  bool base_valid = false, stride_valid = false;
};

// A texture binding: the image and (colour-index formats) its palette, with host pointers once resolved.
struct ConsumedTexture {
  std::uint32_t slot{}, address{}, size{}, format{}, width{}, height{};
  const void* host_data{};  // the image bytes once resolved, host_available of them
  std::uint32_t host_available{};
  std::uint64_t host_serial{};  // not 0: lent by the front end, gone after the draw is planned (RenderResourcePacket)
  std::uint32_t tlut_address{}, tlut_format{}, tlut_entries{};
  const void* tlut_host_data{};  // the palette bytes once resolved, tlut_host_available of them
  std::uint32_t tlut_host_available{};
  bool valid{}, resolved{};
  bool has_tlut{};  // only once the palette bytes resolved
};

// One indexed vertex-array input of a draw: the array range its indices reach, and where the index sits.
struct ConsumedArrayInput {
  const void* host_data{};                                   // the range, once resolved
  std::uint32_t host_available{};
  std::uint32_t attr{};                                      // CP array
  std::uint32_t base{}, stride{}, span_size{};               // bytes from base the indices reach
  std::uint32_t vertex_offset{}, index_size{}, element_size{};  // the index field
  bool indexed{}, resolved{};
};

// A draw with all it executes under: the bindings at its draw packet, its array inputs, its transform.
struct ConsumedDraw : DrawTransform {
  static constexpr std::uint32_t kMaxTexmaps = NIMBUS_GXS_TEXMAPS;
  static constexpr std::uint32_t kMaxArrays = NIMBUS_GXS_ARRAYS;
  std::uint32_t sequence{}, primitive{}, vtx_fmt{}, vertex_count{}, vertex_size{};
  std::uint32_t active_array_mask{};  // arrays with base and stride bound
  bool cull_all{};                    // the state culls everything
  ConsumedTexture texture{};          // the texture bound last
  ConsumedTexture textures[kMaxTexmaps]{};
  std::uint32_t array_input_count{};  // arrays[0, count) are this draw's inputs
  ConsumedArrayInput arrays[kMaxArrays]{};
  std::vector<std::uint8_t> vertex_payload{};  // the primitive's vertex bytes, owned
};

using ConsumedDrawObserver = void (*)(const ConsumedDraw& draw, unsigned long long draws_so_far, void* user);

// The sink the renderer runs on: follows array and texture bindings and the cull flag between packets, and turns
// each draw packet plus the span packets after it into a ConsumedDraw, reported to the observer once complete - at
// the next draw packet, or at report_open_draw (before a copy, a direct draw, the end of a frame).
class DrawAssembler : public PacketSink {
 public:
  // streaming: only the newest draw is held (its payload buffer is reused); else every draw stays until reset.
  explicit DrawAssembler(bool streaming = false) : streaming_(streaming) {}
  // Setup: the resolver for arrays, textures and palettes; streaming; the observer.
  void set_guest_resolver(const NimbusGuestMap* r) { resolver_ = r; }
  void set_streaming(bool on) { streaming_ = on; }
  void set_draw_observer(ConsumedDrawObserver fn, void* user) {
    observer_user_ = user;
    observer_ = fn;
  }
  bool submit_packet(const RenderPacket&) override;
  // Reports the draw being assembled now (before a copy, a direct draw, the end of a frame).
  void report_open_draw();
  // The first refusal's reason (null: none).
  const char* failure_reason() const { return failure_; }

  // Native draws share the bindings without packets of their own.
  void snapshot_native_bindings(ConsumedDraw& draw) const;
  // The bindings as plan-cache key bytes (field by field: no padding), and the palette bytes the bound colour-index
  // textures read now (what a plan's capture copies), each with its length.
  void append_binding_bytes(std::vector<std::uint8_t>& out) const;
  void append_palette_bytes(std::vector<std::uint8_t>& out) const;

 private:
  bool refuse(const char* why);
  bool take_resource(const RenderResourcePacket& resource);
  void resolve_input(ConsumedArrayInput& input) const;
  std::uint32_t bound_array_mask() const;

  // Setup.
  const NimbusGuestMap* resolver_{};
  ConsumedDrawObserver observer_{};
  void* observer_user_{};
  bool streaming_{};
  // Bindings followed between packets.
  ConsumedArrayBinding arrays_[ConsumedDraw::kMaxArrays]{};
  ConsumedTexture texture_{};
  ConsumedTexture textures_[ConsumedDraw::kMaxTexmaps]{};
  bool cull_all_{};
  // Draws being assembled, and the stream's bookkeeping.
  std::vector<ConsumedDraw> draws_{};
  bool newest_reported_{};
  unsigned long long draw_count_{};
  std::uint32_t last_sequence_{};
  bool any_sequence_{};
  const char* failure_{};
};

// ---- primitive topology ----

// Triangle-list indices of n vertices of a primitive: how many (0 for lines, points, unknown codes) ...
inline std::uint32_t topology_index_count(GxPrimitive primitive, std::uint32_t n) {
  if (primitive == GxPrimitive::Triangles)
    return n;
  if (primitive == GxPrimitive::Quads)
    return 6u * (n / 4u);
  const bool strip_or_fan = primitive == GxPrimitive::TriangleStrip || primitive == GxPrimitive::TriangleFan;
  if (!strip_or_fan)
    return 0u;
  return n < 3u ? n : 3u * (n - 2u);
}

// ... and the sequence itself, from vertex s0, written at w (returns the end). Short strips and fans are s0 plus a
// precomputed pattern; a strip turns every other triangle round to keep the winding.
inline constexpr std::uint32_t kTopologyPatternVerts = 256;
struct TopologyPatterns {
  std::uint16_t strip[3u * (kTopologyPatternVerts - 2u)]{}, fan[3u * (kTopologyPatternVerts - 2u)]{};
  std::uint16_t quad[6u * (kTopologyPatternVerts / 4u)]{};  // quad q: 4q 4q+1 4q+2, 4q+2 4q+3 4q
  constexpr TopologyPatterns() {
    for (std::uint32_t q = 0; q < kTopologyPatternVerts / 4u; ++q)
      for (std::uint32_t k = 0; k < 6u; ++k) quad[6u * q + k] = static_cast<std::uint16_t>(4u * q + (0x032210u >> (4u * k) & 0xFu));
    for (std::uint32_t t = 0; t + 2u < kTopologyPatternVerts; ++t) {
      const bool odd = (t & 1u) != 0u;  // triangle t: vertices t, t+1, t+2; odd ones swap the first two
      strip[3 * t] = static_cast<std::uint16_t>(odd ? t + 1u : t);
      strip[3 * t + 1] = static_cast<std::uint16_t>(odd ? t : t + 1u);
      strip[3 * t + 2] = static_cast<std::uint16_t>(t + 2u);
      fan[3 * t] = 0;
      fan[3 * t + 1] = static_cast<std::uint16_t>(t + 1u);
      fan[3 * t + 2] = static_cast<std::uint16_t>(t + 2u);
    }
  }
};
inline constexpr TopologyPatterns kTopologyPatterns{};

inline std::uint16_t* write_topology_indices(GxPrimitive primitive, std::uint16_t s0, std::uint32_t n,
                                             std::uint16_t* w) {
  const auto at = [s0](std::uint32_t v) { return static_cast<std::uint16_t>(s0 + v); };
  switch (primitive) {
  case GxPrimitive::Quads:  // each quad as (0 1 2) (2 3 0); up to kTopologyPatternVerts vertices, s0 plus the pattern
    if (n <= kTopologyPatternVerts) {  // (one add per index, which the compiler vectorizes; the scalar loop was ~1 ns each)
      const std::uint32_t count = 6u * (n / 4u);
      for (std::uint32_t i = 0; i < count; ++i) w[i] = static_cast<std::uint16_t>(s0 + kTopologyPatterns.quad[i]);
      return w + count;
    }
    for (std::uint32_t q = 0; q + 4u <= n; q += 4u, w += 6) {
      w[0] = at(q); w[1] = at(q + 1u); w[2] = at(q + 2u);
      w[3] = at(q + 2u); w[4] = at(q + 3u); w[5] = at(q);
    }
    return w;
  case GxPrimitive::Triangles:
    for (std::uint32_t v = 0; v < n; ++v) *w++ = at(v);
    return w;
  case GxPrimitive::TriangleStrip:
  case GxPrimitive::TriangleFan: {
    if (n < 3u) {  // fewer than a triangle: the vertices as they are
      for (std::uint32_t v = 0; v < n; ++v) *w++ = at(v);
      return w;
    }
    const bool strip = primitive == GxPrimitive::TriangleStrip;
    const std::uint32_t count = 3u * (n - 2u);
    if (n <= kTopologyPatternVerts) {
      const std::uint16_t* pattern = strip ? kTopologyPatterns.strip : kTopologyPatterns.fan;
      for (std::uint32_t i = 0; i < count; ++i) w[i] = static_cast<std::uint16_t>(s0 + pattern[i]);
      return w + count;
    }
    for (std::uint32_t t = 0; t + 2u < n; ++t, w += 3) {
      const bool odd = strip && (t & 1u) != 0u;
      w[0] = strip ? at(odd ? t + 1u : t) : s0;
      w[1] = strip ? at(odd ? t : t + 1u) : at(t + 1u);
      w[2] = at(t + 2u);
    }
    return w;
  }
  default:
    return w;
  }
}

// The same appended to *out (left alone when null); returns the index count.
std::uint32_t build_topology_indices(GxPrimitive primitive, std::uint16_t first, std::uint16_t count,
                                     std::vector<std::uint16_t>* out);

}  // namespace nimbus::aurora_recomp
