// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
//
// The retail GX front end: parses guest FIFO commands over a NimbusGxShadow (nimbus/gx_recomp.h) and hands each
// change to an PacketSink as a render packet the moment it is parsed - the shadow's notes for register,
// stream and resource changes, the front end's own draw and span packets. Next to the stream entries (write_fifo /
// flush / write_and_flush) it has the direct entries the recompiled game code uses: typed draws
// (build_direct_draw) and single-register writes (load_xf_direct / load_bp_direct / load_cp_direct) whose packets
// no sink needs.

#pragma once

#include "nimbus/aurora_recomp/render_sink.hpp"  // packets, sinks, consumed draws
#include "nimbus/gx_recomp.h"                     // the register shadow

#include <array>
#include <cstdint>
#include <deque>
#include <memory>
#include <span>
#include <vector>

namespace nimbus::aurora_recomp {

class RetailGxFrontend final {
 public:
  RetailGxFrontend() { reset(nullptr); }
  explicit RetailGxFrontend(const NimbusGuestMap& host) { reset(&host); }
  RetailGxFrontend(const RetailGxFrontend&) = delete;  // the shadow's listener points at this object
  RetailGxFrontend& operator=(const RetailGxFrontend&) = delete;
  // Without a resolver the front end stays unresolved.
  void reset(const NimbusGuestMap* host_resolver);
  void set_device_images(NimbusGxDeviceImageFn callback, void* user) {
    shadow_.device_image = callback;
    shadow_.device_image_user = user;
  }

  // An array base / stride register write with no packet (draws read the shadow). false: let the stream take it.
  bool set_cp_array_register(std::uint8_t reg, std::uint32_t value);
  // The two CP registers of one array, with their packets.
  bool set_cp_array(std::uint8_t array, std::uint32_t base, std::uint8_t step);
  // Vertex bytes of a draw in vtx_fmt under the current VCD / VAT (0: no layout); lets a stream splitter size
  // draw commands.
  std::uint32_t draw_vertex_size(std::uint8_t vtx_fmt);
  // Derives fmt's layout again from the CP registers, with its LAYOUT packet.
  bool derive_vertex_layout(std::uint8_t fmt);
  // A matrix load (XF 0x10, or indexed 0x20 / 0x28 / 0x30) applied to the shadow with no packet (sinks ignore XF
  // packets; draws snapshot the matrices). false: not handled here.
  bool load_xf_direct(const std::uint8_t* bytes, std::uint32_t size);
  // A BP write whose only effect is the store (not genMode, the mask, a texmap / palette / copy register): stored
  // through the mask with no packet; *value is the stored value for the caller's own sink. false: use the stream.
  bool load_bp_direct(const std::uint8_t* bytes, std::uint32_t size, std::uint8_t* reg, std::uint32_t* value);
  // The BP mask register, the same way.
  bool load_bp_mask_direct(const std::uint8_t* bytes, std::uint32_t size, std::uint32_t* value);
  // A CP write other than the array registers, with no packet: *state gets the packet a stream write would have
  // sent (VCD / VAT) and *has_state says whether there is one. false: use the stream.
  bool load_cp_direct(const std::uint8_t* bytes, std::uint32_t size, RenderStatePacket* state, bool* has_state);
  bool load_cp_reg(std::uint8_t cp_reg, std::uint32_t word);
  // Value forms of the direct entries (typed producers; the byte forms decode and call them). XF words are in host
  // order, 1-16 of them; `op` of an indexed load is its opcode (0x20 / 0x28 / 0x30; 0x38 takes the stream).
  bool load_xf_words_direct(std::uint16_t address, std::uint32_t n, const std::uint32_t* words);
  bool load_xf_indexed_direct(std::uint8_t op, std::uint32_t word);
  bool load_bp_value(std::uint8_t reg, std::uint32_t value, std::uint32_t* stored);
  bool load_bp_mask_value(std::uint32_t value, std::uint32_t* stored);
  bool load_cp_value(std::uint8_t reg, std::uint32_t value, RenderStatePacket* state, bool* has_state);
  // Packet sequence numbers start again from 0.
  void restart_packet_numbering();

  void reset_frame_fifo_offset();
  void add_frame_fifo_bytes(std::size_t n);
  std::size_t frame_fifo_bytes() const;
  std::size_t last_command_offset() const;

  // Typed geometry with no FIFO parse: `draw` must arrive default-constructed (it is filled, not cleared).
  bool build_direct_draw(std::uint8_t command, std::uint16_t count, std::span<const std::uint8_t> vertices,
                         ConsumedDraw& draw);
  // The matrix part of build_direct_draw's snapshot (XF position / normal / texture matrices, the raw register
  // window, the current PN matrix), for refreshing a reused plan's matrix constants.
  void snapshot_matrices(ConsumedDraw& draw) const;
  // A cached display list's primitive, checked (layout, every index inside an array that resolves) and then sent as
  // its draw and span packets.
  bool validate_native_primitive(std::uint8_t command, std::uint16_t count, std::span<const std::uint8_t> vertices);
  bool submit_native_primitive(std::uint8_t command, std::uint16_t count, std::span<const std::uint8_t> vertices,
                               PacketSink& sink);

  // Stream entries. Packets go to `sink` while the bytes parse; a null sink takes none. A parse error, or a packet
  // the sink refuses, makes the call return false.
  bool write_fifo(std::span<const std::uint8_t> bytes);  // buffer only
  bool flush(PacketSink* sink);
  // Whole commands straight from the caller's bytes; a trailing partial command is buffered for later writes.
  bool write_and_flush(std::span<const std::uint8_t> bytes, PacketSink* sink);
  // A display list's bytes, parsed whole one level deep.
  bool write_display_list(std::span<const std::uint8_t> bytes, PacketSink* sink);
  // One whole command from its values, exactly as write_and_flush of its FIFO bytes would run it (packets, recorded
  // stream, frame offsets). XF: host-order words, 1-16. A draw's vertices must fit its layout (else its bytes are
  // made and take the byte path).
  bool apply_bp(std::uint8_t reg, std::uint32_t value, PacketSink* sink);
  bool apply_cp(std::uint8_t reg, std::uint32_t value, PacketSink* sink);
  bool apply_xf(std::uint16_t address, std::uint32_t n, const std::uint32_t* words, PacketSink* sink);
  bool apply_xf_indexed(std::uint8_t op, std::uint32_t word, PacketSink* sink);
  bool apply_draw(std::uint8_t command, std::uint16_t count, std::span<const std::uint8_t> vertices, PacketSink* sink);
  bool apply_invalidate_vtx(PacketSink* sink);
  // Off: commands are not counted into the recorded stream (no FIFO stream packet per command).
  void set_record_fifo_bytes(bool on) { record_fifo_bytes_ = on; }
  std::size_t pending_fifo_size() const;

  NimbusGxShadow& state() { return shadow_; }
  const NimbusGxShadow& state() const { return shadow_; }

  // The last parse failure: reason, opcode, stream offset and four details (their meaning depends on the reason).
  const char* last_error() const { return error_.why; }
  std::uint8_t last_error_opcode() const { return error_.opcode; }
  std::size_t last_error_offset() const { return error_.offset; }
  std::uint32_t last_error_a() const { return error_.detail[0]; }
  std::uint32_t last_error_b() const { return error_.detail[1]; }
  std::uint32_t last_error_c() const { return error_.detail[2]; }
  std::uint32_t last_error_d() const { return error_.detail[3]; }
  // Draws dropped for having no vertices.
  std::uint64_t zero_vertex_draws() const { return empty_draws_; }

 private:
  using Details = std::array<std::uint32_t, 4>;
  struct ParseError {
    const char* why = nullptr;
    std::uint8_t opcode = 0;
    std::size_t offset = 0;
    Details detail{};
  };
  // While a stream entry runs: where its packets go, and whether the sink refused one.
  struct Delivery;

  bool parse(std::span<const std::uint8_t> bytes, std::uint32_t depth, bool record, std::size_t& used);
  bool parse_draw(std::uint8_t command, std::span<const std::uint8_t> vertices, std::uint16_t count,
                  std::size_t at);
  bool parse_indexed_xf(std::uint8_t opcode, std::uint32_t word, std::size_t at);
  bool call_list(std::uint32_t address, std::uint32_t size, std::uint8_t opcode, std::size_t at,
                 std::size_t offset, std::uint32_t depth);
  bool fail(const char* why, std::uint8_t op, std::size_t at, Details details = {});
  void bp_write(std::uint8_t reg, std::uint32_t value);
  void tmem_preload(std::uint32_t mode);
  // value entries: the recorded-stream count, the command's frame offset, the frame cursor after it
  bool count_command(std::uint32_t n);
  std::size_t command_offset() const;
  void end_command(std::uint32_t n);
  bool layout_for(std::uint8_t fmt, bool announce);

  // Packets: the shadow's notes (static hooks) and the front end's own.
  static void on_stream(void* self, const NimbusGxStreamNote* note);
  static void on_state(void* self, const NimbusGxStateNote* note);
  static void on_resource(void* self, const NimbusGxResourceNote* note);
  RenderPacket& open_packet(RenderPacketKind kind);
  void send_packet();

  NimbusGxShadow shadow_;
  // TMEM (1 MiB, the even bank then the odd) as preloads (BP 0x63, GXPreLoadEntireTexture) fill it. A map bound as
  // preloaded (IMAGE1 bit 21) samples TMEM, not RAM: games reuse the RAM once a texture is loaded (Harvest Moon: A
  // Wonderful Life's font), or stream parts of a texture into TMEM. Such a bind is published with a copy of its
  // bytes from TMEM in RAM layout (tmem_image), made once per load generation and lent to the sink
  // (RenderResourcePacket::host_serial).
  std::vector<std::uint8_t> tmem_;
  std::uint64_t tmem_generation_ = 0;
  struct TmemCopy {
    std::uint64_t serial{};
    std::vector<std::uint8_t> bytes;
  };
  using TmemCopyRef = std::shared_ptr<const TmemCopy>;
  struct TmemImage {
    std::uint32_t even{}, odd{}, size{};
    bool rgba8{};
    std::uint64_t generation{};
    TmemCopyRef copy;
  };
  TmemImage tmem_last_;
  std::uint64_t tmem_serial_ = 0;
  // How long a copy lives: while a map is bound to it, and then until the draws made with it are planned. A sink may
  // hold the newest draw until the next one comes, so a copy a draw has read goes two draws after its map let go
  // (tmem_retired_: the count of draws then); one no draw has read goes at once.
  struct TmemBound {
    TmemCopyRef copy;
    std::uint64_t draws{};  // the count of draws when it was bound
  };
  struct TmemRetired {
    TmemCopyRef copy;
    std::uint64_t draws{};
  };
  std::array<TmemBound, NIMBUS_GXS_TEXMAPS> tmem_bound_{};
  std::deque<TmemRetired> tmem_retired_;
  std::uint64_t draw_count_ = 0;
  TmemCopyRef tmem_image(std::uint32_t even, std::uint32_t odd, std::uint32_t size, bool rgba8);
  void tmem_hold(std::uint32_t map, TmemCopyRef copy);
  void count_draw();
  std::vector<std::uint8_t> fifo_buffer_;  // a partial command waiting for the rest
  PacketSink* sink_ = nullptr;
  bool delivering_ = false;                // a stream entry is running
  bool sink_refused_ = false;
  std::vector<RenderPacket> held_;         // made outside an entry: sent at the next entry with a sink
  RenderPacket packet_;                    // current packet, accessed only by the producing thread
  std::uint32_t next_sequence_ = 0;
  bool record_fifo_bytes_ = true;
  std::uint64_t empty_draws_ = 0;
  ParseError error_;
  // Frame offsets: bytes this frame, the last command's offset, and the CALL_LIST offset its list's commands report.
  std::size_t frame_fifo_bytes_ = 0, last_command_offset_ = 0, list_offset_ = 0;
  bool in_list_ = false;
};

}  // namespace nimbus::aurora_recomp
