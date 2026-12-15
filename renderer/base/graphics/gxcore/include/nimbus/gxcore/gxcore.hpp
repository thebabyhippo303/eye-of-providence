// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// The GX core's public API: GxCoreState mirrors the GX registers a draw depends on and plans draws from them
// (DrawPlan, shader.hpp); PlanningSink is the render sink that turns the retail front end's render packets into
// plans and EFB copies, in stream order. The plan building itself lives in plan.cpp, the register capture in
// state.cpp, the sink in gxcore.cpp.
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>
#include <utility>

#include "nimbus/gxcore/shader.hpp"                // DrawPlan, EfbCopyCommand, the constant blocks
#include "nimbus/aurora_recomp/render_sink.hpp"  // ConsumedDraw, render packets, DrawAssembler
#include "nimbus/gxcore/vertex_walk.hpp"           // WalkMemo
#include "nimbus/gxcore/counters.hpp"              // GapCounters

namespace nimbus::gxcore {

// Per-vertex values that carry over from draw to draw, in arrival order, the way the hardware keeps the last
// normal, tangent and binormal it loaded: each vector is the model-space value of the final vertex of the last
// draw whose format carried it, and a later draw whose format lacks one reads the stored one. All zero until
// the first draw supplies them. Owned by the sink (not part of any register copy) and updated by plan building.
struct CarriedNbt {
  float normal[3]{}, tangent[3]{}, binormal[3]{};
};

// Depth plane of the z-freeze reference triangle, in screen space: z = f0 + dfdx * x + dfdy * y. Any triangle
// draw with z-freeze off refreshes it (once z-freeze has been seen); while GEN_MODE's z-freeze bit is set, draws
// read it instead of interpolating their own depth. A frozen draw that finds no valid plane is counted as
// GapCounters::zfreeze_ignored and keeps its normal depth.
struct ZFreezePlane {
  float dfdx = 0.f, dfdy = 0.f, f0 = 0.f;
  bool valid{};
};

// The cross-draw values planning reads and advances: the carried N/B/T and the z-freeze plane. Either may be null
// (not kept).
struct DrawCarry {
  CarriedNbt* attrs = nullptr;
  ZFreezePlane* zslope = nullptr;
};

// One primitive's geometry, for appending to a plan built under identical GX
// state. arrays[] is indexed by CP attribute (0 pos, 1 nrm, 2-3 color, 4-11 tex).
struct DrawGeometry {
  struct Array {
    const std::uint8_t* data = nullptr;
    std::uint64_t available = 0;
    std::uint32_t stride{};
  };
  // primitive: the GX primitive opcode (command byte & 0xF8); vtx_fmt: the VAT format index (command byte & 7);
  // current_pn_matrix: the MatrixIndexA position matrix slot for vertices without PNMTXIDX.
  std::uint32_t primitive{}, vtx_fmt{};
  std::uint32_t vertex_count{}, current_pn_matrix{};
  const std::uint8_t* payload = nullptr;  // the primitive's vertex bytes (payload_size of them)
  std::size_t payload_size = 0;
  Array arrays[16]{};
  std::uint32_t palette_slot = 0;  // matrix-palette batch: this draw's slot (DeferredVertices::Draw::slot)
  // Nonzero: a value the producer changes whenever `arrays` change (the live fast path), so defer_draw_geometry can
  // tell "same bindings" without comparing the 384 bytes. 0 = unknown (compare).
  std::uint64_t arrays_stamp = 0;
  // Nonzero: a key that recurs only with the same payload bytes (a resident display list's draw: list version << 24 |
  // its draw number in the list, from 1), so what is derived from the payload - its walk and index ranges, the GPU
  // decode's per-list form - may be kept under it.
  std::uint64_t range_key = 0;
  // The payload's guest physical address when it lies in guest RAM (a display list's draw), else kMirrorNone (0xFFFFFFFF):
  // the GPU decode may read the vertex stream from the GPU's copy of guest RAM there.
  std::uint32_t payload_phys = 0xFFFFFFFFu;
};

// Primitives recorded on the producer and decoded later on the submission
// thread. payload holds the raw primitive bytes; arrays still point into guest
// RAM, so the owner must finish decoding before the game may rewrite them
// (i.e. before its next draw-sync token or draw-done is acknowledged).
struct DeferredVertices {
  // Consecutive draws almost always share their array bindings; each distinct
  // set is stored once and draws refer to it by index.
  struct Arrays {
    DrawGeometry::Array a[16]{};
  };
  struct Draw {
    std::uint32_t vcd_lo = 0, vcd_hi = 0, vat[3]{};  // the CP vertex format the payload was written in
    std::uint32_t vertex_count = 0;
    std::uint32_t current_pn_matrix = 0;
    std::uint32_t arrays_index = 0;
    std::size_t payload_offset = 0;
    std::size_t payload_size = 0;
    // Lazy topology: indices for this draw are generated later (materialize_deferred_indices), off the GX thread.
    std::uint8_t primitive = 0;     // GX primitive opcode (& 0xF8)
    std::uint8_t index_lazy = 0;    // 1 = indices not yet in plan.indices
    std::uint8_t flat = 0;          // flat shading: rotate each triangle (provoking vertex)
    std::uint16_t index_first = 0;  // plan vertex number of this draw's first vertex
    std::uint8_t slot = 0;          // matrix-palette slot (DrawGeometry::palette_slot)
    std::uint64_t range_key = 0;    // DrawGeometry::range_key
    std::uint32_t stream_phys = 0xFFFFFFFFu;  // DrawGeometry::payload_phys
    // C3: a display list's draw keeps its vertex bytes in guest RAM (payload_ext, not copied into `payload`); like the
    // array bindings, they are read only before the sync that follows the draw is acknowledged. Null: in `payload`.
    const std::uint8_t* payload_ext = nullptr;
  };
  std::vector<std::uint8_t> payload;
  std::vector<Draw> draws;
  std::vector<Arrays> array_sets;
  std::uint32_t vertex_count = 0;
  std::uint64_t arrays_stamp = 0;  // DrawGeometry::arrays_stamp of the last draw (its bindings = array_sets.back())
  std::size_t index_cursor = 0;   // draws before this one have their indices in plan.indices
  std::size_t index_pending = 0;  // indices still to generate (lazy draws past index_cursor)
  bool empty() const { return draws.empty(); }
};

// A deferred draw's vertex bytes: the piece's own copy, or (C3, a display list's draw) its bytes in guest RAM.
inline const std::uint8_t* draw_payload(const DeferredVertices& piece, const DeferredVertices::Draw& d) {
  return d.payload_ext != nullptr ? d.payload_ext : piece.payload.data() + d.payload_offset; }
// The bytes readable from draw_payload: up to the end of the piece's copy, or the draw's own size.
inline std::size_t draw_payload_avail(const DeferredVertices& piece, const DeferredVertices::Draw& d) {
  return d.payload_ext != nullptr ? d.payload_size
                                  : (d.payload_offset < piece.payload.size() ? piece.payload.size() - d.payload_offset : 0u); }

// Appends the indices of every lazy draw in `deferred` (in draw order) to plan.indices. Called on the submission
// thread before upload, and on the GX thread before anything else appends indices to the same plan.
void materialize_deferred_indices(DrawPlan& plan, DeferredVertices& deferred);
// SAGAS_GEO_CENSUS=1 (diagnostic): the decode thread marks each presented frame here (in stream order); see plan.cpp.
void geo_census_frame();
// F2: back to the default DrawPlan state, keeping the vector buffers' capacity (contents cleared), for building a
// recycled plan in place with build_draw_plan_into.
void reset_draw_plan(DrawPlan& plan);
// Widescreen detection for the Auto aspect ratio: votes from perspective projections (GX thread), read and cleared by
// the presenter once a frame (see vote_widescreen in plan.cpp).
struct WidescreenVotes { std::atomic<std::uint32_t> wide{0}, normal{0}; };
WidescreenVotes& widescreen_votes();
void vote_widescreen(const float projection[6], const float viewport[6]);
// Stylized looks (plan.cpp tags; tev.cpp/wgsl.cpp shaders): cel shading of fighters and anime effects, 0 = off.
// Set live by the renderer's menu (F1 > Video); NIMBUS_CEL / NIMBUS_AFX in the environment override it.
void set_stylize(std::uint8_t cel_mode, std::uint8_t afx_mode);

// Append the decoded vertices of `deferred` to `out`, in `plan`'s layout.
bool decode_deferred_vertices(const DrawPlan& plan,
                              const DeferredVertices& deferred,
                              PlanVertices& out, DecodeScratch& scratch);
// S1b snapshot buffer: sizes round up to a power of two from 4 KiB and freed buffers go back to the freeing thread's
// pool (up to 64 per size, 64 MiB in all), so the decode thread reuses them instead of allocating a block per piece.
struct SnapshotBuffer {
  std::uint8_t* p = nullptr;  // owned; get()
  std::uint8_t cls = 0;       // pool class (0xFF: outside the pool)
  SnapshotBuffer() = default;
  SnapshotBuffer(SnapshotBuffer&& o) noexcept : p(o.p), cls(o.cls) { o.p = nullptr; }
  SnapshotBuffer& operator=(SnapshotBuffer&& o) noexcept { std::swap(p, o.p); std::swap(cls, o.cls); return *this; }
  SnapshotBuffer(const SnapshotBuffer&) = delete;
  SnapshotBuffer& operator=(const SnapshotBuffer&) = delete;
  ~SnapshotBuffer() { release(); }
  std::uint8_t* reset(std::size_t bytes);  // a buffer of at least `bytes` (nullptr for 0); the old one is released
  std::uint8_t* get() const { return p; }
  void release();
};
// S1 (ack by snapshot): copies the guest array spans a CPU decode of `piece` will read into `owned` and points the
// piece's bindings at the copy, so the decode may run after the sync is acknowledged. False (nothing changed): a span
// past its binding's end or over 64 MiB; the piece is then decoded before the ack.
bool snapshot_deferred_arrays(DeferredVertices& piece, SnapshotBuffer& owned, DecodeScratch& scratch);
// S1 is off where a decode must read the bindings as they are: SAGAS_GPU_DECODE=2 (verify) and SAGAS_GEO_RESIDENT=1.
bool deferred_snapshot_supported();

// Matrix-derived vertex constants exactly as build_draw_plan loads them: raw XF
// matrix rows + current position/normal matrix, and per-texgen matrix rows.
void load_matrix_constants(VertexShaderConstants& c,
                           const nimbus::aurora_recomp::ConsumedDraw& draw);
void load_texgen_matrices(VertexShaderConstants& c, const ShaderKey& key,
                          const nimbus::aurora_recomp::ConsumedDraw& draw,
                          GapCounters* counters);

// How build_draw_plan treats the draw's own vertices (F1, LEADS.md B1 follow-up).
enum class PlanGeometry : std::uint8_t {
  Fixed,     // decode now, in the fixed layout (PlanningSink may repack it: compact_plan_vertices)
  Deferred,  // none: the caller defers the primitive (defer_draw_geometry), decoded on the decode thread
  Compact,   // decode now, straight into the compact layout (no repack)
};

// The GX register state a draw is planned from: the BP registers (mirrored by address), the TEV and konst colors
// they carry, the CP vertex descriptor and attribute tables. XF state and array bindings travel with each
// ConsumedDraw instead. Plain data: copying it is a snapshot (the sink and native capture both do).
class GxCoreState final {
public:
  // Planning a draw. counters tallies what the plan could not express exactly. carry.attrs (may be null) supplies the
  // N/B/T a vertex format lacks and takes the draw's last N/B/T; carry.zslope (may be null) is the z-freeze reference
  // plane, read by frozen draws and refreshed by the others once z-freeze has been seen. geometry picks how the plan
  // holds the draw's own geometry (F1, live direct draws; see PlanGeometry). Deferred: plan the draw's state only.
  // The plan comes back with no vertices or indices (vertex_count 0; *carry.attrs feeds the uniform, not advanced,
  // a non-frozen draw captures no z-slope, draws_planned is not counted) and the caller hands the primitive to
  // defer_draw_geometry next, exactly like the batch's later draws: it advances N/B/T + z-slope in stream order and
  // the decode thread decodes the vertices. Compact: decode now, straight into the compact layout. Lines/points (CPU
  // expansion), and for Deferred a payload that does not match the walk, are planned as Fixed (vertex_count > 0,
  // layout fixed).
  //
  // F2: build into `plan` (default-constructed, or reset by reset_draw_plan), no copy on the way out.
  void build_draw_plan_into(DrawPlan& plan, const nimbus::aurora_recomp::ConsumedDraw& draw, GapCounters& counters,
                            DrawCarry carry = {}, PlanGeometry geometry = PlanGeometry::Fixed) const;
  // The same plan, returned by value.
  DrawPlan build_draw_plan(const nimbus::aurora_recomp::ConsumedDraw& draw, GapCounters& counters, DrawCarry carry = {},
                           PlanGeometry geometry = PlanGeometry::Fixed) const;

  // Mirrors one register write (BpReg, CpVcd, CpVat; the other kinds are handled downstream).
  void apply(const nimbus::aurora_recomp::RenderStatePacket& state);
  // Every byte a plan built under this state depends on: the register mirror, the colours decoded from it and the
  // z-freeze flag (the walk memos are caches, not state). Appended to `out` (a plan cache key part).
  void append_state_bytes(std::vector<std::uint8_t>& out) const;
  // Back to power-on: nothing written, every color zero, no walk memo.
  void reset();
  // Packet players must not inherit a window's filters, field history or aspect votes.
  void set_window_adjustments(bool enabled) { window_adjustments_ = enabled; }

  // Append a primitive drawn with exactly the state `plan` was built from (no
  // register write in between). Decodes and indexes it as build_draw_plan
  // would, and advances the same N/B/T and z-slope caches. Lines/points and
  // anything over the 16-bit index range return false with `plan` unchanged.
  bool append_draw_geometry(DrawPlan& plan, const DrawGeometry& geometry, GapCounters& counters,
                            DrawCarry carry = {}) const;

  // As append_draw_geometry, but only indexes the primitive and advances the
  // cross-draw caches now; its vertices are recorded into `deferred` and
  // plan.vertex_count counts them before they exist in plan.vertices.
  bool defer_draw_geometry(DrawPlan& plan, const DrawGeometry& geometry, DeferredVertices& deferred,
                           GapCounters& counters, DrawCarry carry = {}) const;

  // BP addresses of texture map `unit`'s registers, unit 0-7 (other values are not meaningful). The eight maps
  // sit in two banks of four: TX_SETMODE0 0x80-0x83 / 0xA0-0xA3, TX_SETMODE1 0x84-0x87 / 0xA4-0xA7,
  // TX_SETIMAGE1 0x8C-0x8F / 0xAC-0xAF, TX_SETIMAGE2 0x90-0x93 / 0xB0-0xB3 (maps 0-3 / maps 4-7). Defined below
  // the class.
  static std::uint8_t tex_mode0_reg(std::uint32_t unit);
  static std::uint8_t tex_mode1_reg(std::uint32_t unit);
  static std::uint8_t tex_image1_reg(std::uint32_t unit);
  static std::uint8_t tex_image2_reg(std::uint32_t unit);

  // The z-freeze reference plane from the last triangle of `plan` (built under this state), or from three
  // vertices in either vertex layout (position at offset 0, position matrix row at offset 12). False with
  // *dest unchanged when there is no usable triangle or viewport.
  bool capture_z_slope(const DrawPlan& plan, ZFreezePlane* dest) const;
  bool capture_z_slope_from(const DrawPlan& plan, const float* const verts[3], ZFreezePlane* dest) const;

  // BP register `reg` as mirrored: its value (0 until written), and whether any write to it has been seen.
  std::uint32_t bp_value(std::uint8_t reg) const { return bp_regs_[reg]; }
  bool bp_written(std::uint8_t reg) const { return bp_valid_[reg]; }

private:
  // Map `unit`'s register `offset` within its bank (0x80 for maps 0-3, 0xA0 for maps 4-7).
  static std::uint8_t tex_bank_reg(std::uint32_t unit, std::uint32_t offset);

  bool window_adjustments_ = true;
  // BP register file: values by address, and the addresses written at least once.
  std::uint32_t bp_regs_[256] = {};
  bool bp_valid_[256] = {};
  // Field de-jitter (plan.cpp): display copies seen (BP 0x52 with copy-to-XFB) and the last one's source height.
  // The per-viewport lock itself lives in plan.cpp, outside this state, because the planning sink copies the registers
  // at every draw.
  std::uint64_t display_copies_ = 0;
  std::uint32_t field_lines_ = 0;
  void note_display_copy() { ++display_copies_; field_lines_ = bp_valid_[0x4A] ? (((bp_regs_[0x4A] >> 10) & 0x3FFu) + 1u) : 0u; }
  // CP: the vertex descriptor halves, then the vertex attribute tables (format 0-7, groups A, B, C) and the groups
  // written (bit g of vat_valid_[format]).
  std::uint32_t vcd_lo_{}, vcd_hi_{};
  bool vcd_lo_valid_{}, vcd_hi_valid_{};
  std::uint32_t vat_[8][3] = {};
  std::uint8_t vat_valid_[8] = {};
  // TEV colour registers (PREV, REG0-2) and konst colours (K0-K3) decoded from the BP 0xE0-0xE7 pairs: signed 11-bit
  // R, G, B, A each.
  std::int32_t tev_color_[4][4] = {};
  std::int32_t konst_color_[4][4] = {};
  // Set once GEN_MODE enables zfreeze. Until then no draw reads the cached
  // depth slope, so draws skip computing it (a frozen draw that finds no
  // slope falls back to normal depth, as before).
  bool zfreeze_seen_ = false;
  // Walk memos of append_draw_geometry / defer_draw_geometry (GX thread: this object's owner).
  mutable WalkMemo append_walk_memo_;
  mutable WalkMemo defer_walk_memo_;
};

inline std::uint8_t GxCoreState::tex_bank_reg(std::uint32_t unit, std::uint32_t offset) {
  const std::uint32_t bank_base = unit >= 4u ? 0xA0u : 0x80u;
  return static_cast<std::uint8_t>(bank_base + offset + (unit & 3u));
}
// Offsets within a bank: MODE0 +0, MODE1 +4, IMAGE1 +12, IMAGE2 +16.
inline std::uint8_t GxCoreState::tex_mode0_reg(std::uint32_t unit) { return tex_bank_reg(unit, 0u); }
inline std::uint8_t GxCoreState::tex_mode1_reg(std::uint32_t unit) { return tex_bank_reg(unit, 4u); }
inline std::uint8_t GxCoreState::tex_image1_reg(std::uint32_t unit) { return tex_bank_reg(unit, 12u); }
inline std::uint8_t GxCoreState::tex_image2_reg(std::uint32_t unit) { return tex_bank_reg(unit, 16u); }

// The GX core as a render sink. Render packets go to the wrapped consuming sink, which assembles draws (guest
// arrays and textures resolved) and reports each finished one; the sink plans it against the registers as of
// its draw packet and hands the plan to the observers. State packets update the live registers in stream order;
// a copy-target packet first finishes the open draw, then reaches the copy observer as an EfbCopyCommand.
class PlanningSink final : public nimbus::aurora_recomp::PacketSink {
public:
  // Observers (a null function turns one off). Copy: a resolved copy-target packet, once the draw still being
  // assembled has been flushed, so the copied EFB includes that draw and the GPU side copies at the same point of the
  // command order. Plan: every plan. Owned: every plan, by rvalue (the 7 KB plan is not copied in). Snapshot: the
  // registers and the draw, synchronously at span completion, before borrowed bytes can change.
  using CopyObserver = void (*)(const EfbCopyCommand&, void*);
  using PlanObserver = void (*)(const DrawPlan&, void*);
  using OwnedPlanObserver = void (*)(DrawPlan&&, void*);
  using SnapshotObserver = void (*)(const GxCoreState&, const nimbus::aurora_recomp::ConsumedDraw&, void*);
  // F2: plans built in place in a heap plan the observer can keep. `take` supplies a recycled plan (null: a new one);
  // the sink resets it, builds the draw into it and hands the observer the owning pointer. An observer that moves it
  // out keeps it; otherwise the sink reuses it for the next plan. When set, the owned observer is not called.
  using PlanTake = std::unique_ptr<DrawPlan> (*)(void*);
  using PooledPlanObserver = void (*)(std::unique_ptr<DrawPlan>&, void*);
  void set_copy_observer(CopyObserver fn, void* user) { copy_hook_ = {fn, user}; }
  void set_plan_observer(PlanObserver fn, void* user) { plan_hook_ = {fn, user}; }
  void set_owned_plan_observer(OwnedPlanObserver fn, void* user) { owned_hook_ = {fn, user}; }
  void set_snapshot_observer(SnapshotObserver fn, void* user) { snapshot_hook_ = {fn, user}; }
  void set_pooled_plan_observer(PooledPlanObserver fn, PlanTake take, void* user) {
    pooled_hook_ = {fn, user};
    plan_take_ = take;
  }

  PlanningSink();
  bool submit_packet(const nimbus::aurora_recomp::RenderPacket& packet) override;
  // Why the consuming sink rejected the stream (null while it has not).
  const char* failure_reason() const { return consumer_.failure_reason(); }
  // End of a frame (present, end of a capture): finishes the draw still being assembled, so its plan is out.
  void end_frame() { finish_open_draw(); }

  // Guest address resolver for arrays, textures and TLUTs (forwarded to the consuming sink).
  void set_guest_resolver(const NimbusGuestMap* resolver) { consumer_.set_guest_resolver(resolver); }
  // Live renderers emit plans in the compact vertex layout; reference and test consumers keep the fixed layout
  // (default).
  void set_window_adjustments(bool enabled) {
    regs_.set_window_adjustments(enabled);
    draw_regs_.set_window_adjustments(enabled);
  }
  void set_compact_vertices(bool enabled) { compact_vertices_ = enabled; }

  // BP-DIRECT: a state change the frontend applied without a packet (RetailGxFrontend::load_bp_direct); what
  // submit_packet does for a pure-state BP packet.
  void apply_direct_state(const nimbus::aurora_recomp::RenderStatePacket& state) { regs_.apply(state); }
  // geometry: as build_draw_plan (Compact and Deferred apply only with compact vertices on; else Fixed). A
  // state-only plan gets its vertex layout up front (no repack). Returns true when the plan observers got a
  // state-only plan: the caller must then defer_direct_geometry() this draw into the batch that plan starts.
  bool submit_direct_draw(nimbus::aurora_recomp::ConsumedDraw& draw, PlanGeometry geometry = PlanGeometry::Fixed);
  // Fast paths for a primitive that follows the last direct draw with no state packet in between: extend that
  // draw's plan in place (decoded now / recorded for the decode thread).
  bool append_direct_geometry(DrawPlan& plan, const DrawGeometry& geometry) {
    return regs_.append_draw_geometry(plan, geometry, counters_, carry());
  }
  bool defer_direct_geometry(DrawPlan& plan, const DrawGeometry& geometry, DeferredVertices& deferred) {
    return regs_.defer_draw_geometry(plan, geometry, deferred, counters_, carry());
  }
  // Plan cache key of a live direct draw: every input its plan takes besides its own geometry and the XF matrix rows
  // a rebatch reloads - the live registers, the cached N/B/T and z-slope, the consumer's bindings. Queued state is
  // applied first, as submit_direct_draw does. Appended to `out`.
  void append_plan_key(std::vector<std::uint8_t>& out);
  // The palette bytes of the bound paletted textures (a plan cache key tail: a TLUT reload with new colours from
  // the same place must not match the old state).
  void append_palette_key(std::vector<std::uint8_t>& out) const { consumer_.append_palette_bytes(out); }

private:
  template <class Fn>
  struct Hook {
    Fn fn = nullptr;
    void* user = nullptr;
  };
  DrawCarry carry() { return {&cached_attrs_, &cached_zslope_}; }
  void finish_open_draw() { consumer_.report_open_draw(); }  // the consumer reports the draw it is assembling
  // Plans `draw` against `state` and hands the plan out (the pooled observer, else the plan and owned ones). True
  // when it went out state-only (Deferred).
  bool plan_out(const GxCoreState& state, const nimbus::aurora_recomp::ConsumedDraw& draw, PlanGeometry geometry);
  std::unique_ptr<DrawPlan> pooled_plan();  // F2: the spare, a taken one (reset) or a new one

  GxCoreState regs_;       // registers as the stream has written them so far
  GxCoreState draw_regs_;  // registers as of the last draw packet: what its assembled draw is planned from
  nimbus::aurora_recomp::DrawAssembler consumer_{/*streaming=*/true};
  GapCounters counters_ = {};
  CarriedNbt cached_attrs_{};
  ZFreezePlane cached_zslope_{};
  bool compact_vertices_ = false;
  Hook<CopyObserver> copy_hook_;
  Hook<PlanObserver> plan_hook_;
  Hook<OwnedPlanObserver> owned_hook_;
  Hook<SnapshotObserver> snapshot_hook_;
  Hook<PooledPlanObserver> pooled_hook_;
  PlanTake plan_take_ = nullptr;           // with pooled_hook_.user
  std::unique_ptr<DrawPlan> spare_plan_;  // F2: the last plan its observer did not keep (a merged draw)
};

}  // namespace nimbus::gxcore
