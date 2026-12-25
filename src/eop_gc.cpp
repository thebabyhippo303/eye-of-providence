// SPDX-License-Identifier: GPL-3.0-only
// Eye of Providence: the GameCube offscreen backend (eop_open("gc")). A packet (NGXF v1, <providence/gx_frame.h>) is
// GX FIFO commands as the console's GPU reads them. They go through the real GX front end and gxcore's planner (the
// same code as the windowed renderer, which touches no GPU); this file only puts the planner's draws on the context's
// own device: a pipeline per draw state from gxcore's WGSL, the uploads, an EFB target and the display copy. No
// aurora state is used, so a context never meets a window session's globals.
//
// Drawn: direct, indexed and display-list geometry, with textures, palettes, display lists and indexed arrays in the
// packet's guest RAM block; textures in every format the console decodes (palettes through their TLUT) with the
// planner's samplers; depth (reversed Z), blending, logic ops and constant destination alpha, write masks, culling and
// every scissor rectangle (eop_gc_raster.hpp and eop_gc_pixels.hpp); the EFB copies as the window makes them
// (eop_gc_copy.hpp): texture copies, which later draws read at their address instead of guest RAM, and the
// display copy with its vertical filter, gamma, half scale and intensity. Refused with their reasons: the matrix
// palette, which the FIFO planner never produces; anything the RAM block does not hold.
#include "eop_backend.hpp"
#include "eop_validation.hpp"
#include "eop_gc_pixels.hpp"
#include "eop_gc_efb_format.hpp"   // what the EFB keeps in each pixel format
#include "eop_gc_z16.hpp"          // and an RGB565_Z16 EFB's 16-bit depth
#include "eop_gc_copy.hpp"     // the EFB copies
#include "eop_gc_texdecode.hpp"
#include "texture_decode.hpp"   // ngx::decode_texture_rgba8, as the windowed renderer decodes
#include <providence/gx_frame.h>

#include "nimbus/aurora_recomp/retail_gx_frontend.hpp"
#include <nimbus/gxcore/gxcore.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

namespace eop {
namespace {

namespace gx = nimbus::gxcore;

constexpr auto kMagic = EOP_GX_MAGIC;
constexpr std::uint32_t kVersion = EOP_GX_VERSION, kHeaderBytes = sizeof(EopGxHeader);
constexpr unsigned kEfbWidth = 640, kEfbHeight = 528;   // the console's embedded frame buffer
constexpr std::uint32_t kMaxFifoBytes = 64u << 20, kMaxRamBytes = 24u << 20;   // (24 MiB: the console's main memory)

// The packet's guest RAM block as the front end and planner resolve addresses (physical: address & 0x1FFFFFFF).
struct GuestBlock {
  const std::uint8_t* data = nullptr;
  std::uint32_t base = 0, size = 0;
  std::set<std::uint32_t> device_images{};
  std::size_t publishes = 0;
};

// Only a completed copy declaration may satisfy a later texture binding.
// Vertex arrays, palettes and lists still require genuine caller-supplied bytes.
bool device_image(void* user, std::uint32_t address, bool publish) {
  auto& block = *static_cast<GuestBlock*>(user);
  if (!publish) return block.device_images.count(address) != 0;
  block.device_images.insert(address);
  ++block.publishes;
  return true;
}

bool resolve_block(void* user, std::uint32_t address, std::uint32_t size, NimbusGuestSpace space, NimbusGuestUse use,
                   NimbusHostRange* out) {
  const auto* b = static_cast<const GuestBlock*>(user);
  const std::uint32_t physical = address & 0x1FFFFFFFu;
  if (!b->data || size == 0u || physical < b->base || physical - b->base >= b->size || size > b->size - (physical - b->base)) return false;
  out->data = const_cast<std::uint8_t*>(b->data + (physical - b->base));
  out->address = address;
  out->size = size;
  out->available = b->size - (physical - b->base);
  out->space = space;
  out->resource = use;
  return true;
}

// The size of the GX command at pos (0: unknown opcode, or it runs past end). A draw's size comes from the vertex
// layout `fe` holds at that point, so `fe` must have taken every command before it.
std::size_t command_size(const std::uint8_t* f, std::size_t pos, std::size_t end, nimbus::aurora_recomp::RetailGxFrontend& fe) {
  const std::uint8_t op = f[pos];
  std::size_t n = 0;
  if (op == 0x00 || op == 0x48) n = 1;
  else if (op == 0x08) n = 6;
  else if (op == 0x61 || op == 0x20 || op == 0x28 || op == 0x30 || op == 0x38) n = 5;
  else if (op == 0x10 && pos + 5 <= end) n = 5 + 4 * (((std::uint32_t(f[pos + 1]) << 8 | f[pos + 2]) & 0xFu) + 1);
  else if (op == 0x40) n = 9;
  else if (op >= 0x80 && op < 0xC0 && pos + 3 <= end) {
    const std::uint32_t vs = fe.draw_vertex_size(op & 7u);
    n = vs ? 3 + std::size_t(f[pos + 1] << 8 | f[pos + 2]) * vs : 0;
  }
  return n && pos + n <= end ? n : 0;
}

// The LOD bias, which WebGPU samplers do not have: every gxcore textureSample(texN, sampN, coordinate) of a draw's
// shader becomes textureSampleBias with map N's bias from eop_lod_bias (group 0, binding 2; texN is the map's texture
// binding / 2). Offscreen only: the window's gxcore shaders are not changed (the GameCube games keep their proven
// pipelines, verify_precompile.py EXEMPT), and the window still drops the bias.
std::string with_lod_bias(const std::string& wgsl) {
  std::string out;
  const std::string head = "textureSample(tex";
  std::size_t at = 0, found;
  bool any = false;
  while ((found = wgsl.find(head, at)) != std::string::npos) {
    out.append(wgsl, at, found - at);
    std::size_t i = found + head.size();
    const std::size_t digits = i;
    while (i < wgsl.size() && std::isdigit(static_cast<unsigned char>(wgsl[i]))) ++i;
    const std::string n = wgsl.substr(digits, i - digits);
    const std::string mid = ", samp" + n + ", ";
    const std::size_t coord = i + mid.size(), close = wgsl.find(')', coord);
    bool simple = !n.empty() && n.size() == 1 && n[0] < '8' && wgsl.compare(i, mid.size(), mid) == 0 && close != std::string::npos;
    for (std::size_t c = coord; simple && c < close; ++c)
      simple = std::isalnum(static_cast<unsigned char>(wgsl[c])) || wgsl[c] == '_';
    if (!simple) {   // (not a gxcore map sample: left as it is)
      out += head;
      at = found + head.size();
      continue;
    }
    const unsigned map = unsigned(n[0] - '0');
    out += "textureSampleBias(tex" + n + mid + wgsl.substr(coord, close - coord) + ", eop_lod_bias[" + std::to_string(map / 4u) +
           "][" + std::to_string(map % 4u) + "])";
    at = close + 1;
    any = true;
  }
  out.append(wgsl, at, std::string::npos);
  // textureSampleGrad(texN, sampN, uv, dx, dy) (an indirect stage with utclod: the LOD from other derivatives): the bias
  // scales both derivatives by 2^bias.
  std::string grad;
  const std::string ghead = "textureSampleGrad(tex";
  std::size_t gat = 0;
  while ((found = out.find(ghead, gat)) != std::string::npos) {
    grad.append(out, gat, found - gat);
    std::size_t i = found + ghead.size();
    const std::size_t digits = i;
    while (i < out.size() && std::isdigit(static_cast<unsigned char>(out[i]))) ++i;
    const std::string n = out.substr(digits, i - digits);
    const std::string mid = ", samp" + n + ", ";
    const std::size_t args = i + mid.size(), close = out.find(')', args);
    bool simple = n.size() == 1 && n[0] < '8' && out.compare(i, mid.size(), mid) == 0 && close != std::string::npos;
    std::string part[3];
    unsigned parts = 0;
    for (std::size_t c = args; simple && c < close; ++c) {
      if (out[c] == ',') { simple = ++parts < 3; continue; }
      if (out[c] == ' ') continue;
      simple = std::isalnum(static_cast<unsigned char>(out[c])) || out[c] == '_';
      part[parts] += out[c];
    }
    if (!simple || parts != 2) {   // (not a gxcore map sample: left as it is)
      grad += ghead;
      gat = found + ghead.size();
      continue;
    }
    const unsigned map = unsigned(n[0] - '0');
    const std::string k = " * exp2(eop_lod_bias[" + std::to_string(map / 4u) + "][" + std::to_string(map % 4u) + "])";
    grad += "textureSampleGrad(tex" + n + mid + part[0] + ", " + part[1] + k + ", " + part[2] + k + ")";
    gat = close + 1;
    any = true;
  }
  grad.append(out, gat, std::string::npos);
  if (any) grad += "\n@group(0) @binding(2) var<uniform> eop_lod_bias: array<vec4f, 2>;\n";
  return grad;
}

// Texture and palette loads the RAM block cannot satisfy. The front end keeps a map's (or a TMEM palette slot's) old
// binding when its new image or palette does not resolve, as the windowed renderer must (a live game goes on, a frame
// late at worst); a packet's frame would draw with the previous texture, so it is refused instead.
// Fed every BP write after the checking front end took it: `state` holds the registers as they now stand.
class TextureLoads {
 public:
  explicit TextureLoads(const GuestBlock& block) : block_(block) {}

  // A BP write (op 0x61) at `where`; an error when it fails now.
  std::string bp_write(const std::uint8_t* c, const NimbusGxShadow& state, const std::string& where) {
    const std::uint8_t reg = c[1];
    // (the register as the front end applied it: a BP_MASK write before it keeps the masked bits' old value)
    const std::uint32_t value = state.bp.value[reg];
    char at[96];
    if (reg == NIMBUS_GXBP_COPY_GO && !(value & NIMBUS_GXCOPY_TO_XFB)) {
      if (!state.copy.has_addr)
        return "a texture copy " + where + " has no programmed destination";
      if (++texture_copies_ != block_.publishes)
        return "the texture copy " + where + " has an invalid destination or format";
      return {};
    }
    if (reg == NIMBUS_GXBP_TLUT_GO) {
      const std::uint32_t lines = (value >> 10) & 0x7FFu;
      if (lines == 0u || !state.bp.set[NIMBUS_GXBP_TLUT_SRC]) return {};   // (no load: the front end ignores it)
      const std::uint32_t address = (state.bp.value[NIMBUS_GXBP_TLUT_SRC] & 0x1FFFFFu) << 5, bytes = lines * 32u;
      if (holds(address, bytes)) {
        loaded_[value & 0x3FFu] = true;
        return {};
      }
      std::snprintf(at, sizeof at, "(0x%08X, %u bytes, TMEM slot %u)", address, bytes, value & 0x3FFu);
      return "the palette (TLUT) load " + where + " " + at + " is not inside the packet's RAM block: the slot would keep its previous palette";
    }
    if (bank(reg, NIMBUS_GXBP_SETTLUT) < 8u) {
      settlut_[bank(reg, NIMBUS_GXBP_SETTLUT)] = where;
      return {};
    }
    const std::uint32_t map = bank(reg, NIMBUS_GXBP_IMAGE3) < 8u ? bank(reg, NIMBUS_GXBP_IMAGE3) : bank(reg, NIMBUS_GXBP_IMAGE0);
    if (map >= 8u) return {};
    const bool address_write = bank(reg, NIMBUS_GXBP_IMAGE3) < 8u;
    const std::uint8_t r0 = reg_of(NIMBUS_GXBP_IMAGE0, map), r3 = reg_of(NIMBUS_GXBP_IMAGE3, map);
    pending_[map].clear();
    if (!state.bp.set[r0] || !state.bp.set[r3]) return {};   // (bound once both are written)
    const std::uint32_t image0 = state.bp.value[r0], address = (state.bp.value[r3] & 0x1FFFFFu) << 5;
    if (address_write) {   // (where each map was pointed at each address, for image_note)
      std::vector<std::string>& sets = image_sets_[map][address];
      if (std::find(sets.begin(), sets.end(), where) == sets.end()) sets.push_back(where);
    }
    const std::uint16_t w = std::uint16_t((image0 & 0x3FFu) + 1u), h = std::uint16_t(((image0 >> 10) & 0x3FFu) + 1u);
    const std::uint32_t format = (image0 >> 20) & 0xFu;
    std::uint32_t bytes = 0;
    if (nimbus_gxs_texture_bytes(w, h, format, &bytes) &&
        (holds(address, bytes) || block_.device_images.count(address))) return {};
    std::snprintf(at, sizeof at, "(0x%08X, format %u, %ux%u, %u bytes)", address, format, w, h, bytes);
    std::string why = "the texture map " + std::to_string(map) + " image set " + where + " " + at +
                      " is not inside the packet's RAM block: the map would keep its previous image";
    // An address write commits the map. A size or format write usually precedes its address (GXLoadTexObj): it fails
    // only if a draw comes while the map still does not resolve.
    if (address_write) return why;
    pending_[map] = std::move(why);
    return {};
  }

  // A draw command: the first map still left unresolved by a size or format write, if any. Also notes each
  // colour-index map whose palette slot no load has filled (for palette_note).
  std::string draw(const NimbusGxShadow& state) {
    for (std::uint32_t map = 0; map < 8u; ++map) {
      const std::uint8_t r0 = reg_of(NIMBUS_GXBP_IMAGE0, map), r3 = reg_of(NIMBUS_GXBP_IMAGE3, map);
      const std::uint8_t rt = reg_of(NIMBUS_GXBP_SETTLUT, map);
      if (!state.bp.set[r0] || !state.bp.set[r3]) continue;
      const std::uint32_t format = (state.bp.value[r0] >> 20) & 0xFu;
      if (format < 8u || format > 10u) continue;
      // (slot 1024: no SETTLUT written)
      const std::uint32_t slot = state.bp.set[rt] ? state.bp.value[rt] & 0x3FFu : 1024u;
      if (slot < 1024u && loaded_[slot]) continue;
      std::vector<std::string>& where = unloaded_[map][slot];
      if (slot < 1024u && std::find(where.begin(), where.end(), settlut_[map]) == where.end()) where.push_back(settlut_[map]);
    }
    for (const std::string& why : pending_)
      if (!why.empty()) return why;
    return {};
  }

  // A list of command positions: all of them when few, else the first, the count and the last.
  static std::string positions(const std::vector<std::string>& where) {
    if (where.size() > 3u)
      return where.front() + " (" + std::to_string(where.size()) + " writes, the last " + where.back() + ")";
    std::string at;
    for (std::size_t i = 0; i < where.size(); ++i) at += (i ? i + 1 == where.size() ? " and " : ", " : "") + where[i];
    return at;
  }

  // Where texture map `map` was pointed at `address` (its IMAGE3 writes), for a refusal of that texture.
  std::string image_note(std::uint32_t map, std::uint32_t address) const {
    if (map >= 8u) return {};
    const auto found = image_sets_[map].find(address & 0x1FFFFFFFu);
    if (found == image_sets_[map].end()) return {};
    const std::string at = positions(found->second);
    char addr[16];
    std::snprintf(addr, sizeof addr, "0x%08X", address & 0x1FFFFFFFu);
    return "texture map " + std::to_string(map) + " (" + addr + ", its image set " + at + ")";
  }

  // Why map `map` of a draw has no palette, when the stream gives one answer (empty when it does not).
  std::string palette_note(std::uint32_t map) const {
    if (map >= 8u || unloaded_[map].size() != 1u) return {};
    const auto& [slot, where] = *unloaded_[map].begin();
    if (slot == 1024u) return "no SETTLUT was written for texture map " + std::to_string(map);
    return "texture map " + std::to_string(map) + "'s SETTLUT (" + positions(where) + ") names TMEM slot " + std::to_string(slot) +
           ", which no TLUT load before the draw filled";
  }

 private:
  static std::uint32_t bank(std::uint8_t reg, std::uint32_t first) {
    const std::uint32_t low = reg - first, high = reg - (first + 0x20u);
    return low < 4u ? low : high < 4u ? high + 4u : 8u;
  }
  static std::uint8_t reg_of(std::uint32_t first, std::uint32_t map) { return std::uint8_t(first + (map < 4u ? map : map + 0x1Cu)); }
  bool holds(std::uint32_t address, std::uint32_t bytes) const {
    const std::uint32_t physical = address & 0x1FFFFFFFu;
    return block_.data && bytes && physical >= block_.base && physical - block_.base < block_.size &&
           bytes <= block_.size - (physical - block_.base);
  }
  const GuestBlock& block_;
  std::size_t texture_copies_ = 0;
  std::string pending_[8];
  std::string settlut_[8];                    // where each map's SETTLUT was last written
  std::map<std::uint32_t, std::vector<std::string>> unloaded_[8];   // each map's empty palette slots seen at a draw, with
                                                                    // the SETTLUT writes that named them
  bool loaded_[1024] = {};                    // TMEM palette slots a TLUT load filled
  std::map<std::uint32_t, std::vector<std::string>> image_sets_[8];   // each map's image addresses, with their IMAGE3 writes
};

// One texture map of a draw, decoded as the windowed renderer decodes it (one level, RGBA8), and its sampler
// (aurora's sampler_from_plan: the planner's host wrap / filter / LOD values; no anisotropy offscreen).
// copy_address: an EFB copy made earlier in the packet to the texture's address, whose texels the map reads (no levels).
struct MapImage {
  std::uint32_t binding = 0, width = 0, height = 0;
  std::vector<std::vector<std::uint8_t>> levels;   // level 0 first, each RGBA8 at (width >> i) x (height >> i), at least 1
  wgpu::SamplerDescriptor sampler;
  bool from_copy = false;
  std::uint32_t copy_address = 0;
  float lod_bias = 0.f;   // the sampler's LOD bias (MODE0, 1/32 steps; 0 without mipmaps)
  bool mipmapped = false;   // (the sampler's mip mode is not "none")
  // With GPU texture decode: the raw levels (whole tiles, in the packet's RAM block) instead of `levels`, and the
  // texture the decode writes (made when the frame is encoded).
  struct Raw { const std::uint8_t* texels; std::uint32_t bytes, width, height; };
  std::vector<Raw> raw;
  std::uint32_t format = 0, tlut_format = 0, tlut_entries = 0;
  const std::uint8_t* tlut = nullptr;
  mutable wgpu::Texture gpu;
};
wgpu::SamplerDescriptor sampler_of(const gx::PlanSampler& s);
const char* decode_map(const gx::PlanTexture& t, const gx::PlanSampler& s, MapImage& out, bool gpu = false) {
  if (!t.valid || !t.data || t.width == 0 || t.height == 0) return "a texture the packet's RAM block does not hold";
  if (t.available < t.size) return "a texture that runs past the end of the RAM block";
  const bool palette = t.format == 8u || t.format == 9u || t.format == 10u;   // (CI4, CI8, CI14x2)
  if (palette && (!t.has_tlut || !t.tlut_data)) return "a palette texture whose palette (TLUT) the RAM block does not hold";
  out.width = t.width;
  out.height = t.height;
  out.sampler = sampler_of(s);
  // Mip levels follow level 0 in memory, each padded to whole tiles (ngx::tex_data_size); sampling reaches up to the
  // sampler's max LOD, so ceil(max LOD) + 1 levels are decoded (one without mipmapping). The windowed renderer uploads
  // level 0 only.
  const std::uint32_t wanted = s.host_mip != 2u && s.mip_count > 1u ? s.mip_count + 1u : s.host_mip != 2u && s.host_lod_max > 0.f ? 2u : 1u;
  const auto* bytes = static_cast<const std::uint8_t*>(t.data);
  // (the compute pass reads whole tiles: a level 0 short only by rows below the image, which the CPU decoder takes,
  // is decoded on the CPU)
  gpu = gpu && ngx::tex_data_size(t.format, t.width, t.height) != 0u && ngx::tex_data_size(t.format, t.width, t.height) <= t.available;
  out.format = t.format;
  out.tlut_format = t.tlut_format;
  out.tlut_entries = palette ? t.tlut_entries : 0u;
  out.tlut = palette ? static_cast<const std::uint8_t*>(t.tlut_data) : nullptr;
  std::size_t offset = 0;
  for (std::uint32_t level = 0; level < wanted; ++level) {
    const std::uint32_t w = std::max(1u, t.width >> level), h = std::max(1u, t.height >> level);
    const std::size_t need = level == 0 && !gpu ? t.size : ngx::tex_data_size(t.format, w, h);
    if (need == 0 || offset + need > t.available) {
      if (level == 0) return "a texture that runs past the end of the RAM block";
      return "a mipmapped texture whose level the sampler can reach is not in the RAM block";
    }
    if (gpu) {
      out.raw.push_back({bytes + offset, std::uint32_t(need), w, h});
      offset += need;
      if (w == 1u && h == 1u) break;
      continue;
    }
    std::vector<std::uint8_t> rgba(std::size_t(w) * h * 4u);
    if (!ngx::decode_texture_rgba8(t.format, w, h, bytes + offset, need, palette ? static_cast<const std::uint8_t*>(t.tlut_data) : nullptr,
                                   t.tlut_format, t.tlut_entries, rgba.data()))
      return "a texture in a format or size the decoder refuses";
    out.levels.push_back(std::move(rgba));
    offset += need;
    if (w == 1u && h == 1u) break;
  }
  return nullptr;
}
wgpu::SamplerDescriptor sampler_of(const gx::PlanSampler& s) {
  const auto wrap = [](std::uint8_t code) {
    return code == 2 ? wgpu::AddressMode::MirrorRepeat : code == 1 ? wgpu::AddressMode::Repeat : wgpu::AddressMode::ClampToEdge;
  };
  wgpu::SamplerDescriptor d{};
  d.addressModeU = wrap(s.host_address_u);
  d.addressModeV = wrap(s.host_address_v);
  d.addressModeW = wgpu::AddressMode::Repeat;
  d.magFilter = s.host_mag ? wgpu::FilterMode::Linear : wgpu::FilterMode::Nearest;
  d.minFilter = s.host_min ? wgpu::FilterMode::Linear : wgpu::FilterMode::Nearest;
  d.mipmapFilter = s.host_mip == 1u ? wgpu::MipmapFilterMode::Linear : wgpu::MipmapFilterMode::Nearest;
  d.lodMinClamp = std::max(0.f, s.host_lod_min);
  d.lodMaxClamp = std::max(d.lodMinClamp, s.host_lod_max);
  return d;
}

std::uint32_t le32(const unsigned char* p) { return p[0] | p[1] << 8 | p[2] << 16 | std::uint32_t(p[3]) << 24; }

struct Draw { gx::DrawPlan plan; std::vector<MapImage> maps; };
struct Copy { gx::EfbCopyCommand copy; };
using Event = std::variant<Draw, Copy>;

const char* unsupported(const gx::DrawPlan& p, bool compact) {
  if (p.palette_slots || !p.subdraws.empty()) return "a matrix-palette draw (not supported in this version)";
  if (p.gpu_decode) return "a draw left for GPU vertex decode";
  // (the layout the sink was asked for: compact only with GcOptions::compact_vertices)
  const std::uint32_t stride = p.compact_vertices ? gx::compact_vertex_layout(p.pipeline.shader).stride : gx::kVertexStrideBytes;
  if ((p.compact_vertices && !compact) || p.vertex_stride != stride) return "a draw in a vertex layout this context was not opened for";
  return nullptr;
}

class GcBackend final : public Backend {
 public:
  GcBackend(const Gpu& gpu, unsigned scale, const GcOptions& options)
      : gpu_(gpu), scale_(scale), options_(options), copier_(gpu.device, scale), formats_(gpu.device) {
    wgpu::Limits limits{};
    gpu_.device.GetLimits(&limits);
    if (limits.maxInterStageShaderVariables && limits.maxInterStageShaderVariables != WGPU_LIMIT_U32_UNDEFINED)
      inter_stage_limit_ = limits.maxInterStageShaderVariables;
    wgpu::TextureDescriptor d{};
    d.size = {kEfbWidth * scale_, kEfbHeight * scale_, 1};
    d.format = wgpu::TextureFormat::RGBA8Unorm;
    d.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding;
    d.usage |= wgpu::TextureUsage::CopySrc;   // (the logic snapshot and the copies read it)
    d.label = "eop gc EFB";
    efb_ = gpu_.device.CreateTexture(&d);
    d.format = wgpu::TextureFormat::Depth32Float;
    d.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding;   // (depth copies read it)
    d.label = "eop gc EFB depth";
    depth_ = gpu_.device.CreateTexture(&d);
  }

  bool submit(const void* data, size_t bytes, std::string& error) override {
    const auto* p = static_cast<const unsigned char*>(data);
    if (!p || bytes < kHeaderBytes) return fail(error, "NGXF: the packet is shorter than its 32-byte header");
    if (std::memcmp(p, kMagic, 8) != 0) return fail(error, "NGXF: bad magic (not NGXFRM01)");
    const std::uint32_t version = le32(p + 8), fifo = le32(p + 12), ram_base = le32(p + 16), ram = le32(p + 20);
    if (version != kVersion) return fail(error, "NGXF: version " + std::to_string(version) + " is not supported (1 is)");
    if (le32(p + 24) != 0 || le32(p + 28) != 0) return fail(error, "NGXF: the reserved header fields must be 0");
    if (fifo == 0 || fifo > kMaxFifoBytes) return fail(error, "NGXF: fifo_bytes must be 1 to 64 MiB");
    if (ram > kMaxRamBytes) return fail(error, "NGXF: the RAM block is at most 24 MiB");
    if (std::uint64_t(kHeaderBytes) + fifo + ram != bytes)
      return fail(error, "NGXF: the packet is " + std::to_string(bytes) + " bytes; its header describes " +
                             std::to_string(std::uint64_t(kHeaderBytes) + fifo + ram));
    if ((ram_base & ~0x1FFFFFFFu) != 0u || std::uint64_t(ram_base) + ram > 0x20000000u)
      return fail(error, "NGXF: ram_base is a physical address, and the block must end below 0x20000000");
    GuestBlock block{ram ? p + kHeaderBytes + fifo : nullptr, ram_base, ram};
    NimbusGuestMap guest{};
    nimbus_guest_map_init(&guest, resolve_block, &block);

    // The packet contract (libogc's GX interface): a display list is 32-byte aligned in address and size,
    // lies in the RAM block, ends on a command boundary and calls no other list. Checked before the frame is parsed, by
    // walking the stream with every list's commands in line (a checking front end takes them all, so each draw's size
    // comes from the state at its point). The windowed renderer's own behaviour is not touched.
    TextureLoads loads(block);
    {
      const std::uint8_t* f = p + kHeaderBytes;
      nimbus::aurora_recomp::RetailGxFrontend check(guest);
      check.set_device_images(device_image, &block);
      check.set_record_fifo_bytes(false);
      // after the checking front end took command c: a texture or palette load that failed, or a draw with a map left
      // unresolved
      const auto texture_check = [&](const std::uint8_t* c, const std::string& where) {
        if (c[0] == 0x61) return loads.bp_write(c, check.state(), where);
        if (c[0] >= 0x80 && c[0] < 0xC0) return loads.draw(check.state());
        return std::string();
      };
      for (std::size_t pos = 0; pos < fifo;) {
        const std::size_t n = command_size(f, pos, fifo, check);
        if (n == 0) break;   // (an unknown or cut command: the parse below says what)
        if (f[pos] != 0x40) {
          if (!check.write_and_flush({f + pos, n}, nullptr)) break;
          const std::string why = texture_check(f + pos, "at FIFO byte " + std::to_string(pos));
          if (!why.empty()) return fail(error, "NGXF: " + why);
          pos += n;
          continue;
        }
        const std::uint32_t list = std::uint32_t(f[pos + 1]) << 24 | f[pos + 2] << 16 | f[pos + 3] << 8 | f[pos + 4];
        const std::uint32_t size = std::uint32_t(f[pos + 5]) << 24 | f[pos + 6] << 16 | f[pos + 7] << 8 | f[pos + 8];
        const std::uint32_t physical = list & 0x1FFFFFFFu;
        char call[80];
        std::snprintf(call, sizeof call, "at FIFO byte %zu (0x%08X, %u bytes)", pos, list, size);
        if (((list | size) & 31u) != 0u)
          return fail(error, std::string("NGXF: the display list called ") + call + " is not 32-byte aligned: its address and size must both be");
        if (size == 0u || physical < ram_base || physical - ram_base >= ram || size > ram - (physical - ram_base))
          return fail(error, std::string("NGXF: the display list called ") + call + " is not inside the packet's RAM block");
        const std::uint8_t* l = block.data + (physical - ram_base);
        for (std::size_t lp = 0; lp < size;) {
          if (l[lp] == 0x40)
            return fail(error, std::string("NGXF: the display list called ") + call + " calls another list at list byte " +
                                   std::to_string(lp) + ": nested display lists are not part of the packet contract");
          const std::size_t m = command_size(l, lp, size, check);
          if (m == 0)
            return fail(error, std::string("NGXF: the display list called ") + call + " does not end on a command boundary: its command at list byte " +
                                   std::to_string(lp) + " runs past the list's end");
          if (!check.write_and_flush({l + lp, m}, nullptr)) break;   // (the parse below names the failure)
          const std::string why = texture_check(l + lp, "at list byte " + std::to_string(lp) + " of the display list called " + call);
          if (!why.empty()) return fail(error, "NGXF: " + why);
          lp += m;
        }
        pos += n;
      }
    }

    // the whole frame through the real front end and planner, in command order
    std::vector<Event> events;
    // Start the render pass with an empty registry. Otherwise a copy near
    // the end of a packet could shadow an earlier guest texture load.
    block.device_images.clear();
    block.publishes = 0;
    nimbus::aurora_recomp::RetailGxFrontend frontend(guest);
    frontend.set_device_images(device_image, &block);
    frontend.set_record_fifo_bytes(false);   // (the windowed renderer's FIFO accounting, capped at 256 KiB a frame: not needed here)
    gx::PlanningSink sink;
    sink.set_guest_resolver(&guest);
    sink.set_window_adjustments(false);
    sink.set_compact_vertices(options_.compact_vertices);
    // The whole packet is planned before anything is drawn. Texels the front end only lent (PlanTexture::host_serial: a
    // TMEM preload) are gone by then, so they are kept here, one copy for all the draws that read it.
    struct Planned {
      std::vector<Event>& events;
      std::unordered_map<std::uint64_t, std::vector<std::uint8_t>> lent;
    } planned{events, {}};
    sink.set_plan_observer([](const gx::DrawPlan& d, void* u) {
      auto& to = *static_cast<Planned*>(u);
      to.events.push_back(Draw{d});
      gx::DrawPlan& plan = std::get<Draw>(to.events.back()).plan;
      const auto keep = [&](gx::PlanTexture& t) {
        if (!t.valid || t.host_serial == 0u || t.data == nullptr) return;
        const auto [copy, first] = to.lent.try_emplace(t.host_serial);
        const auto* bytes = static_cast<const std::uint8_t*>(t.data);
        if (first) copy->second.assign(bytes, bytes + t.available);
        t.data = copy->second.data();
      };
      keep(plan.primary);
      for (std::uint32_t t = 0; t < 8u; ++t) keep(plan.textures[t]);
    }, &planned);
    sink.set_copy_observer([](const gx::EfbCopyCommand& c, void* u) { static_cast<std::vector<Event>*>(u)->push_back(Copy{c}); }, &events);
    if (!frontend.write_and_flush({p + kHeaderBytes, fifo}, &sink)) {
      // which top-level command failed: the stream again, one command at a time, through a fresh front end on the same
      // RAM (no sink: only the parse and its state); the first one it refuses is the one (the last
      // display-list call in the stream is not necessarily the failing one)
      const std::uint8_t* f = p + kHeaderBytes;
      const auto be32 = [&](std::size_t at) { return std::uint32_t(f[at]) << 24 | f[at + 1] << 16 | f[at + 2] << 8 | f[at + 3]; };
      std::size_t at = fifo;
      {
        GuestBlock diagnostic{block.data, block.base, block.size};
        NimbusGuestMap diagnostic_map{};
        nimbus_guest_map_init(&diagnostic_map, resolve_block, &diagnostic);
        nimbus::aurora_recomp::RetailGxFrontend again(diagnostic_map);
        again.set_device_images(device_image, &diagnostic);
        again.set_record_fifo_bytes(false);
        for (std::size_t pos = 0; pos < fifo;) {
          const std::size_t n = command_size(f, pos, fifo, again);
          if (n == 0 || !again.write_and_flush({f + pos, n}, nullptr)) { at = pos; break; }
          pos += n;
        }
      }
      if (at + 9 <= fifo && f[at] == 0x40) {
        const std::uint32_t list = be32(at + 1), size = be32(at + 5), physical = list & 0x1FFFFFFFu;
        char call[80];
        std::snprintf(call, sizeof call, "at FIFO byte %zu (0x%08X, %u bytes)", at, list, size);
        if (((list | size) & 31u) != 0u)
          return fail(error, std::string("NGXF: the display list called ") + call + " is not 32-byte aligned: its address and size must both be");
        if (size == 0u || physical < ram_base || physical - ram_base >= ram || size > ram - (physical - ram_base))
          return fail(error, std::string("NGXF: the display list called ") + call + " is not inside the packet's RAM block");
        if (!frontend.last_error())
          return fail(error, std::string("NGXF: the display list called ") + call +
                                 " could not be run: lists nest at most 4 deep and must end on a command boundary");
      }
      if (frontend.last_error())
        return fail(error, std::string("NGXF: the FIFO does not parse: ") + frontend.last_error() + " at FIFO byte " +
                               std::to_string(at < fifo ? at : frontend.last_error_offset()));
      if (at < fifo) {
        char op[48];
        std::snprintf(op, sizeof op, "command 0x%02X at FIFO byte %zu", unsigned(f[at]), at);
        return fail(error, std::string("NGXF: the GX front end refused the ") + op + " without naming a reason");
      }
      return fail(error, "NGXF: the GX front end refused the stream without naming a reason");
    }
    sink.end_frame();
    if (sink.failure_reason()) return fail(error, std::string("NGXF: ") + sink.failure_reason());
    if (frontend.pending_fifo_size() != 0) return fail(error, "NGXF: the FIFO ends inside a command");
    const Copy* display = nullptr;
    std::set<std::uint32_t> copied;   // the physical destinations of the texture copies so far
    for (Event& e : events) {
      if (auto* d = std::get_if<Draw>(&e)) {
        if (d->plan.culled) continue;
        if (!d->plan.ok)
          return fail(error, std::string("NGXF: GX draw planning failed: ") +
                             (d->plan.skip_reason ? d->plan.skip_reason : "no draw plan"));
        if (const char* why = unsupported(d->plan, options_.compact_vertices)) return fail(error, std::string("NGXF: ") + why);
        if (display) return fail(error, "NGXF: draws after the display copy (one frame per packet)");
        // above scale 1 a 2D rectangle still fills whole console pixels, as in the windowed renderer
        if (float rows[2][4]; scale_ > 1u && gx::pixels::whole_pixel_edges(d->plan, .5 / scale_, rows))
          std::memcpy(d->plan.constants.projection, rows, sizeof rows);
        // and a repeating map does not show its other edge at the border of a 2D piece
        if (scale_ > 1u) gx::pixels::clamp_maps(d->plan, gx::pixels::whole_texel_edges(d->plan));
        // its textures, decoded now (the RAM block is the packet's: it is read before submit returns), bound by the
        // rule the WGSL follows: one map at 0 / 1, several maps t at 2t / 2t+1
        const gx::ShaderKey& sk = d->plan.pipeline.shader;
        // A stage that reads a texture the front end could not find (its image address outside the RAM block: the
        // windowed renderer goes on without it, a live game must not stop) is refused here: no picture is better than a
        // wrong one.
        if (!sk.textured && sk.tev_valid) {
          const std::uint32_t live = std::min<std::uint32_t>(sk.num_tev_stages, gx::kMaxTevStages);
          for (std::uint32_t st = 0; st < live; ++st)
            if (sk.tev_stages[st].tevorders_enable)
              return fail(error, "NGXF: a draw reads texture map " + std::to_string(sk.tev_stages[st].tevorders_texmap & 7u) +
                                     " but its image is not in the packet's RAM block");
        }
        if (sk.textured) {
          const std::uint32_t used = gx::used_texmap_mask(sk);
          for (std::uint32_t t = 0; t < 8u; ++t) {
            if (!(used & (1u << t))) continue;
            const bool one = gx::texmap_popcount(used) <= 1u || d->plan.texmap_mask == 0u;
            MapImage m;
            m.binding = gx::texmap_texture_binding(used, t);
            m.lod_bias = (one ? d->plan.primary.sampler : d->plan.samplers[t]).host_lod_bias;
            m.mipmapped = (one ? d->plan.primary.sampler : d->plan.samplers[t]).host_mip != 2u;
            const gx::PlanTexture& tex = one ? d->plan.primary : d->plan.textures[t];
            const gx::PlanSampler& smp = one ? d->plan.primary.sampler : d->plan.samplers[t];
            if (!tex.valid)
              return fail(error, "NGXF: a draw reads unbound texture map " + std::to_string(t));
            if (copied.count(tex.address & 0x1FFFFFFFu)) {
              // an EFB copy to this address earlier in the packet wins over guest RAM, whatever the map's format and size,
              // as in the windowed renderer (a texture copy's texels exist only on the GPU)
              m.from_copy = true;
              m.copy_address = tex.address;
              m.sampler = sampler_of(smp);
            } else if (const char* why = decode_map(tex, smp, m, options_.gpu_texture_decode)) {
              const std::string note = tex.format >= 8u && tex.format <= 10u && !tex.has_tlut ? loads.palette_note(t) : std::string();
              const std::string image = loads.image_note(t, tex.address);
              return fail(error, std::string("NGXF: ") + why + (image.empty() ? "" : " (" + image + ")") +
                                     (note.empty() ? "" : ": " + note));
            }
            d->maps.push_back(std::move(m));
          }
        }
      } else {
        const auto& c = std::get<Copy>(e);
        if (const char* why = gx_copy::Copier::unsupported(c.copy, true)) return fail(error, std::string("NGXF: ") + why);
        const bool is_display = c.copy.format == 0xFu;
        if (display) return fail(error, is_display ? "NGXF: more than one display copy (one frame per packet)"
                                                   : "NGXF: a texture copy after the display copy (one frame per packet)");
        if (is_display) display = &c;
        else copied.insert(c.copy.dest_address & 0x1FFFFFFFu);
      }
    }
    if (!display) return fail(error, "NGXF: the packet has no display copy, so it shows no picture");

    // the GPU work, in command order: the draws into the EFB, and each copy between two EFB passes (eop_gc_copy.hpp);
    // the display copy, last, makes the picture
    // Commands target the back texture. Publish it only if validation succeeds.
    const auto status = checked_frame(gpu_.instance, gpu_.device, 10000000000ull,
                                      [&] { return encode_frame(events, error); });
    if (!status.answered) return fail(error, "NGXF: no response from GPU validation.");
    if (status.invalid)
      return fail(error, std::string("NGXF: the GPU refused the frame's commands: ") +
                         (status.reason[0] ? status.reason : "validation error"));
    if (status.threw) return fail(error, "NGXF: could not encode the frame.");
    if (!status.encoded) return false;
    copier_.commit();
    picture_ = copier_.picture();
    width_ = copier_.width();
    height_ = copier_.height();
    drawn_ = true;
    return true;
  }

  // The frame's GPU work after submit's checks: the encoder, the passes and copies, and the queue submit.
  bool encode_frame(const std::vector<Event>& events, std::string& error) {
    copier_.begin_frame();
    wgpu::CommandEncoder enc = gpu_.device.CreateCommandEncoder();
    std::vector<wgpu::Buffer> keep;
    bool first = true;
    const auto begin = [&] {
      wgpu::RenderPassColorAttachment ca{};
      ca.view = efb_.CreateView();
      ca.loadOp = first ? wgpu::LoadOp::Clear : wgpu::LoadOp::Load;   // an EFB nothing was drawn to reads as black
      ca.storeOp = wgpu::StoreOp::Store;
      ca.clearValue = {0, 0, 0, 1};
      wgpu::RenderPassDepthStencilAttachment da{};
      da.view = depth_.CreateView();
      da.depthLoadOp = first ? wgpu::LoadOp::Clear : wgpu::LoadOp::Load;   // (the far plane: reversed Z, as the windowed renderer clears)
      da.depthStoreOp = wgpu::StoreOp::Store;
      da.depthClearValue = 0.f;
      wgpu::RenderPassDescriptor rpd{.colorAttachmentCount = 1, .colorAttachments = &ca, .depthStencilAttachment = &da};
      first = false;
      return enc.BeginRenderPass(&rpd);
    };
    // GPU texture decode: every raw level of the frame in batches before the first pass (or, when the device cannot
    // take one, the CPU decoder's levels written as before)
    {
      std::vector<gx_texdecode::Job> jobs;
      for (const Event& e : events) {
        const auto* d = std::get_if<Draw>(&e);
        if (!d || !d->plan.ok) continue;
        for (const MapImage& m : d->maps) {
          if (m.raw.empty()) continue;
          wgpu::TextureDescriptor td{};
          td.size = {m.width, m.height, 1};
          td.format = wgpu::TextureFormat::RGBA8Unorm;
          td.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst;
          td.mipLevelCount = std::uint32_t(m.raw.size());
          td.label = "eop gc texture (GPU decode)";
          m.gpu = gpu_.device.CreateTexture(&td);
          for (std::uint32_t level = 0; level < m.raw.size(); ++level)
            jobs.push_back({m.raw[level].texels, m.raw[level].bytes, m.tlut, m.tlut_entries, m.tlut_format, m.format,
                            m.raw[level].width, m.raw[level].height, m.gpu, level});
        }
      }
      if (!texdecode_.encode(enc, jobs, keep))
        for (const gx_texdecode::Job& j : jobs) {
          std::vector<std::uint8_t> rgba(std::size_t(j.width) * j.height * 4u);
          if (!ngx::decode_texture_rgba8(j.format, j.width, j.height, j.texels, j.texel_bytes, j.tlut, j.tlut_format,
                                         j.tlut_entries, rgba.data()))
            return fail(error, "NGXF: a texture in a format or size the decoder refuses");
          wgpu::TexelCopyTextureInfo dst{.texture = j.texture, .mipLevel = j.level};
          wgpu::TexelCopyBufferLayout layout{.bytesPerRow = j.width * 4u, .rowsPerImage = j.height};
          const wgpu::Extent3D extent{j.width, j.height, 1};
          gpu_.queue.WriteTexture(&dst, rgba.data(), rgba.size(), &layout, &extent);
        }
    }
    wgpu::RenderPassEncoder pass = begin();
    // efb_requantize: what draws through the blend unit wrote since their results were last kept in the EFB's bits (one
    // format), kept again only before something reads it: a draw reading the destination there, a copy, a format change
    gx_pixels::Region dirty{};
    std::uint8_t dirty_format = 0;
    const auto settle = [&] {
      if (dirty.empty()) return;
      pass.End();
      if (!previous_) previous_ = gx_pixels::scratch(gpu_.device, efb_);
      formats_.requantize(enc, efb_, previous_, dirty, dirty_format, keep);
      pass = begin();
      dirty = {};
    };
    // The EFB's pixel format (PE control) so far: when the frame changes it, the EFB's bits are read in the new one before
    // anything uses them (eop_gc_efb_format.hpp), its blend results kept first in the old one. The first use sets it.
    std::uint8_t efb_format = 0xFFu;
    const auto use_format = [&](std::uint8_t f) {
      if (efb_format != 0xFFu && f != efb_format) {
        settle();
        pass.End();
        if (!previous_) previous_ = gx_pixels::scratch(gpu_.device, efb_);
        formats_.reinterpret(enc, efb_, previous_, efb_format, f, keep);
        pass = begin();
      }
      efb_format = f;
    };
    for (const Event& e : events) {
      if (const auto* d = std::get_if<Draw>(&e)) {
        if (!d->plan.ok) continue;
        use_format(d->plan.pipeline.shader.efb_pixel_format);
        const std::uint8_t format = d->plan.pipeline.shader.efb_pixel_format;
        const bool unit = options_.efb_requantize && gx_efb::blends_unit(d->plan, dualSource());
        const gx_pixels::Region area = unit || !dirty.empty() ? gx_efb::draw_region(d->plan, scale_) : gx_pixels::Region{};
        if (!dirty.empty() && ((unit && format != dirty_format) ||
                               (gx_efb::reads_destination(d->plan, dualSource()) && dirty.overlaps(area))))
          settle();
        if (!encode_draw(enc, pass, *d, keep, error)) { pass.End(); return false; }
        if (unit && !area.empty()) {
          if (dirty.empty()) dirty = area, dirty_format = format;
          else dirty.include(area);
        }
        continue;
      }
      const gx::EfbCopyCommand& c = std::get<Copy>(e).copy;
      use_format(c.efb_pixel_format);
      settle();
      pass.End();
      if (!copier_.encode(enc, c, gx_copy::Efb{efb_, depth_}, keep, error)) return fail(error, "NGXF: " + error);
      if (c.format == 0xFu) break;   // (the display copy is the packet's last event)
      pass = begin();
    }
    const wgpu::CommandBuffer cb = enc.Finish();
    gpu_.queue.Submit(1, &cb);
    return true;
  }

  // The copies as the console writes them into RAM (gx_copy.h; eop_gc_copy.hpp Copier::read_copy)
  bool capture_copies(unsigned flags, std::string& error) override {
    if (flags & ~unsigned(EOP_GC_CAPTURE_TEXTURES | EOP_GC_CAPTURE_DISPLAY)) return fail(error, "capture: unknown flags");
    copier_.set_capture(flags);
    return true;
  }
  unsigned copy_count() const override { return copier_.copy_count(); }
  bool read_copy(unsigned i, EopGcCopyInfo& info, void* dst, size_t cap, size_t& bytes, std::string& error) override {
    return copier_.read_copy(i, info, dst, cap, bytes, error);
  }

  unsigned width() const override { return drawn_ ? width_ : 0; }
  unsigned height() const override { return drawn_ ? height_ : 0; }

  bool read_rgba8(std::vector<uint8_t>& rgba, std::string& error) override {
    if (!drawn_) return fail(error, "nothing has been drawn yet");
    return read_texture(gpu_, picture_, width_, height_, rgba, error);
  }

 private:
  static bool fail(std::string& error, const std::string& why) {
    error = why;
    return false;
  }

  // One planner draw, as the windowed renderer records it: its pipeline, constants, vertices, indices, viewport and
  // scissor (gxcore_draw.cpp record_plan_draw / build_draw_pipeline), on this context's device.
  bool encode_draw(wgpu::CommandEncoder& enc, wgpu::RenderPassEncoder& pass, const Draw& draw, std::vector<wgpu::Buffer>& keep, std::string& error) {
    const gx::DrawPlan& plan = draw.plan;
    const std::size_t vbytes = std::size_t(plan.vertex_count) * plan.vertex_stride;
    if (plan.indices.empty() || vbytes == 0 || plan.vertices.size() * sizeof(float) < vbytes) return true;   // nothing to draw
    const wgpu::RenderPipeline& pipe = pipeline(plan.pipeline, plan.compact_vertices,
                                                  gx_z16::mode(plan.efb_pixel_format, plan.efb_z_format),
                                                  plan.field_mask);
    if (!pipe) return fail(error, "NGXF: the draw's shader did not compile on this device");
    auto upload = [&](wgpu::BufferUsage usage, const void* src, std::size_t n) {
      wgpu::BufferDescriptor bd{.usage = usage | wgpu::BufferUsage::CopyDst, .size = (n + 3) & ~std::size_t(3)};
      wgpu::Buffer b = gpu_.device.CreateBuffer(&bd);
      std::vector<unsigned char> padded(bd.size, 0);
      std::memcpy(padded.data(), src, n);
      gpu_.queue.WriteBuffer(b, 0, padded.data(), padded.size());
      keep.push_back(b);
      return b;
    };
    const wgpu::Buffer vb = upload(wgpu::BufferUsage::Vertex, plan.vertices.data(), vbytes);
    const wgpu::Buffer ib = upload(wgpu::BufferUsage::Index, plan.indices.data(), plan.indices.size() * sizeof(std::uint16_t));
    const wgpu::Buffer vc = upload(wgpu::BufferUsage::Uniform, &plan.constants, sizeof plan.constants);
    const auto& key = plan.pipeline;
    const bool ordered = gx_pixels::ordered(key, dualSource());
    wgpu::BindGroup groups[4]{};
    // group 0: the destination read (ordered draws) and the maps' LOD biases (textured draws), or empty
    std::vector<wgpu::BindGroupEntry> zero;
    if (ordered) {
      if (!previous_) previous_ = gx_pixels::scratch(gpu_.device, efb_);
      zero.push_back({.binding = 0, .textureView = previous_.CreateView()});
      if (key.shader.use_dst_alpha && !key.shader.tev_valid)
        zero.push_back({.binding = 1, .buffer = upload(wgpu::BufferUsage::Uniform, &plan.pixel_constants.alpha_ref[3], 4), .size = 4});
    }
    if (key.shader.textured) {
      float bias[8]{};
      // At scale N the GPU measures LOD on the N-times larger target, log2(N) finer than the console: a mipmapped map
      // from guest RAM (console size) gets it back, so it samples the console's level. An EFB copy is already N times
      // larger and keeps its own LOD.
      const float scale_lod = std::log2(float(scale_));
      for (const MapImage& m : draw.maps)
        bias[(m.binding / 2u) & 7u] = m.lod_bias + (m.mipmapped && !m.from_copy ? scale_lod : 0.f);
      zero.push_back({.binding = 2, .buffer = upload(wgpu::BufferUsage::Uniform, bias, sizeof bias), .size = sizeof bias});
    }
    if (zero.empty()) {
      groups[0] = empty_groups_[&pipe];
    } else {
      wgpu::BindGroupDescriptor desc{.layout = pipe.GetBindGroupLayout(0), .entryCount = zero.size(), .entries = zero.data()};
      groups[0] = gpu_.device.CreateBindGroup(&desc);
    }
    wgpu::BindGroupEntry ve{.binding = 0, .buffer = vc, .size = sizeof plan.constants};
    wgpu::BindGroupDescriptor vd{.layout = pipe.GetBindGroupLayout(1), .entryCount = 1, .entries = &ve};
    groups[1] = gpu_.device.CreateBindGroup(&vd);
    if (plan.pipeline.shader.tev_valid) {
      // The shader uses native EFB coordinates for the Z plane but physical
      // fragment coordinates for the range-fog viewport width.
      gx::PixelShaderConstants psc = plan.pixel_constants;
      psc.efbscale[0] = psc.efbscale[1] = 1.f / float(scale_);
      psc.fogf[3] *= float(scale_);   // (range fog divides the fragment's x, in target pixels, by this viewport width)
      const wgpu::Buffer pc = upload(wgpu::BufferUsage::Uniform, &psc, sizeof psc);
      wgpu::BindGroupEntry pe{.binding = 0, .buffer = pc, .size = sizeof psc};
      wgpu::BindGroupDescriptor pd{.layout = pipe.GetBindGroupLayout(2), .entryCount = 1, .entries = &pe};
      groups[2] = gpu_.device.CreateBindGroup(&pd);
    }
    if (!draw.maps.empty()) {   // (group 3 after the pixel constants on a TEV draw, else group 2)
      std::vector<wgpu::BindGroupEntry> ents;
      for (const MapImage& m : draw.maps) {
        if (m.from_copy) {   // an EFB copy's texture (submit made sure the copy comes first)
          const gx_copy::CopyTexture* t = copier_.texture_at(m.copy_address);
          if (!t) return fail(error, "NGXF: a draw reads an EFB copy that was not made");
          ents.push_back({.binding = m.binding, .textureView = t->view});
          ents.push_back({.binding = m.binding + 1u, .sampler = gpu_.device.CreateSampler(&m.sampler)});
          continue;
        }
        if (m.gpu) {   // (decoded by the compute pass before the first render pass)
          ents.push_back({.binding = m.binding, .textureView = m.gpu.CreateView()});
          ents.push_back({.binding = m.binding + 1u, .sampler = gpu_.device.CreateSampler(&m.sampler)});
          continue;
        }
        wgpu::TextureDescriptor td{};
        td.size = {m.width, m.height, 1};
        td.format = wgpu::TextureFormat::RGBA8Unorm;
        td.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst;
        td.mipLevelCount = std::uint32_t(m.levels.size());
        td.label = "eop gc texture";
        const wgpu::Texture tex = gpu_.device.CreateTexture(&td);
        for (std::uint32_t level = 0; level < m.levels.size(); ++level) {
          const std::uint32_t w = std::max(1u, m.width >> level), h = std::max(1u, m.height >> level);
          wgpu::TexelCopyTextureInfo dst{.texture = tex, .mipLevel = level};
          wgpu::TexelCopyBufferLayout layout{.bytesPerRow = w * 4u, .rowsPerImage = h};
          const wgpu::Extent3D extent{w, h, 1};
          gpu_.queue.WriteTexture(&dst, m.levels[level].data(), m.levels[level].size(), &layout, &extent);
        }
        ents.push_back({.binding = m.binding, .textureView = tex.CreateView()});
        ents.push_back({.binding = m.binding + 1u, .sampler = gpu_.device.CreateSampler(&m.sampler)});
      }
      const std::uint32_t group = plan.pipeline.shader.tev_valid ? 3u : 2u;
      wgpu::BindGroupDescriptor td{.layout = pipe.GetBindGroupLayout(group), .entryCount = ents.size(), .entries = ents.data()};
      groups[group] = gpu_.device.CreateBindGroup(&td);
    }
    auto bind = [&] {
      pass.SetPipeline(pipe);
      for (unsigned i=0; i<4; ++i)
        if (groups[i]) pass.SetBindGroup(i, groups[i]);
      pass.SetVertexBuffer(0, vb);
      pass.SetIndexBuffer(ib, wgpu::IndexFormat::Uint16);
    };
    if (ordered) {
      gx_pixels::drawOrdered(enc, pass, efb_, depth_, previous_, plan, scale_, bind);
    } else {
      bind();
      gx_raster::draw(pass, plan, scale_);
    }
    return true;
  }

  // The fixed vertex layout follows the windowed planner. The layout comes
  // from the shader. Group zero is reserved for destination reads.
  bool dualSource() const { return gpu_.device.HasFeature(wgpu::FeatureName::DualSourceBlending); }

  const wgpu::RenderPipeline& pipeline(const gx::PipelineKey& key, bool compact, unsigned z16, uint8_t field_mask) {
    const std::string id = std::string(reinterpret_cast<const char*>(&key), sizeof key) +
                           (compact ? 'c' : 'f') + char('0' + z16) + char('0' + field_mask);
    wgpu::RenderPipeline& p = pipelines_[id];
    if (p) return p;
    gx::WgslOptions generator;
    generator.indirect_bump_same_stage = generator.indirect_texdims_by_unit = generator.indirect_utclod_lod_only = true;
    generator.max_inter_stage_locations = inter_stage_limit_;
    generator.field_mask = field_mask;
    generator.efb_scale = static_cast<uint8_t>(scale_);
    generator.texgen_q_divide = !options_.window_texgen_q;   // (the hardware's q division; see WgslOptions)
    generator.efb_rgb565 = true;   // (an RGB565_Z16 EFB keeps 5/6/5: eop_gc_efb_format.hpp)
    std::string wgsl = gx_pixels::shader(key, dualSource(), compact, generator);
    if (key.shader.textured) wgsl = with_lod_bias(wgsl);
    wgsl = gx_z16::with_depth(wgsl, z16);   // (an RGB565_Z16 EFB: the depth's 16-bit code; eop_gc_z16.hpp)
    wgpu::ShaderSourceWGSL src;
    src.code = wgsl.c_str();
    wgpu::ShaderModuleDescriptor md{.nextInChain = &src, .label = "eop gc draw"};
    const wgpu::ShaderModule m = gpu_.device.CreateShaderModule(&md);
    std::vector<wgpu::VertexAttribute> attrs;
    auto fixed = [&](std::uint32_t offset, wgpu::VertexFormat f, std::uint32_t loc) {
      attrs.push_back(wgpu::VertexAttribute{.format = f, .offset = offset, .shaderLocation = loc});
    };
    fixed(gx::kVertexPosOffset, wgpu::VertexFormat::Float32x3, 0);
    fixed(gx::kVertexPosMtxOffset, wgpu::VertexFormat::Uint32, 1);
    fixed(gx::kVertexColor0Offset, wgpu::VertexFormat::Float32x4, 2);
    fixed(gx::kVertexColor1Offset, wgpu::VertexFormat::Float32x4, 3);
    for (std::uint32_t t = 0; t < gx::kMaxTexGens; ++t) fixed(gx::kVertexUvOffset + 8u * t, wgpu::VertexFormat::Float32x2, 4u + t);
    bool emboss = false;   // (aurora's build_draw_pipeline: an emboss texgen reads the normal, binormal and tangent)
    for (std::uint32_t i = 0; i < key.shader.num_tex_gens && i < gx::kMaxTexGens; ++i)
      if (key.shader.tex_gens[i].texgentype == static_cast<std::uint8_t>(gx::TexGenType::EmbossMap)) emboss = true;
    if ((key.shader.lit_valid != 0u || emboss || gx::normal_texgen(key.shader)) && key.shader.has_vertex_normal != 0u)
      fixed(gx::kVertexNormalOffset, wgpu::VertexFormat::Float32x3, 12);
    if (key.shader.has_tex_mtx_idx != 0u) fixed(gx::kVertexTexMtxIdxOffset, wgpu::VertexFormat::Uint32x2, 13);
    if (emboss && key.shader.has_vertex_binormal != 0u) fixed(gx::kVertexBinormalOffset, wgpu::VertexFormat::Float32x3, 14);
    if (emboss && key.shader.has_vertex_tangent != 0u) fixed(gx::kVertexTangentOffset, wgpu::VertexFormat::Float32x3, 15);
    if (compact) {   // the window's compact attributes (gxcore_draw.cpp build_draw_pipeline): the same locations, packed
      const gx::CompactVertexLayout layout = gx::compact_vertex_layout(key.shader);
      attrs.resize(2);
      const auto add = [&](std::int32_t offset, wgpu::VertexFormat f, std::uint32_t loc) {
        if (offset >= 0) fixed(std::uint32_t(offset), f, loc);
      };
      add(layout.color0, wgpu::VertexFormat::Unorm8x4, 2);
      add(layout.color1, wgpu::VertexFormat::Unorm8x4, 3);
      for (std::uint32_t t = 0; t < gx::kMaxTexGens; ++t) add(layout.uv[t], wgpu::VertexFormat::Float32x2, 4u + t);
      add(layout.normal, wgpu::VertexFormat::Float32x3, 12);
      add(layout.texmtxidx, wgpu::VertexFormat::Uint32x2, 13);
      add(layout.binormal, wgpu::VertexFormat::Float32x3, 14);
      add(layout.tangent, wgpu::VertexFormat::Float32x3, 15);
    }
    wgpu::VertexBufferLayout vl{};
    vl.arrayStride = compact ? gx::compact_vertex_layout(key.shader).stride : gx::kVertexStrideBytes;
    vl.stepMode = wgpu::VertexStepMode::Vertex;
    vl.attributeCount = attrs.size();
    vl.attributes = attrs.data();
    wgpu::ColorTargetState target{.format = wgpu::TextureFormat::RGBA8Unorm};
    wgpu::FragmentState fs{.module = m, .entryPoint = "fs_main", .targetCount = 1, .targets = &target};
    wgpu::RenderPipelineDescriptor rp{};
    rp.label = "eop gc draw";
    rp.vertex.module = m;
    rp.vertex.entryPoint = "vs_main";
    rp.vertex.bufferCount = 1;
    rp.vertex.buffers = &vl;
    // Pipeline attachment state is valid until CreateRenderPipeline returns.
    wgpu::BlendState blend{};
    wgpu::DepthStencilState depth{};
    gx_raster::configure(key, dualSource(), target, blend, depth, rp);
    gx_pixels::blendOutput(key, dualSource(), target, blend);
    rp.fragment = &fs;
    rp.layout = layout(key);
    p = gpu_.device.CreateRenderPipeline(&rp);
    if (p && !gx_pixels::ordered(key, dualSource()) && !key.shader.textured) {   // (its empty group 0, made once)
      wgpu::BindGroupDescriptor d{.layout = p.GetBindGroupLayout(0), .entryCount = 0};
      empty_groups_[&p] = gpu_.device.CreateBindGroup(&d);
    }
    return p;
  }

  // The pipeline layout, explicit as the windowed renderer's (gxcore_draw.cpp build_draw_pipeline,
  // texture_bind_group_layout): an auto layout keeps only the bindings the shader reads, so a map bound to a TEV that
  // samples nothing from it would not fit it. 0: the destination read (eop_gc_pixels.hpp) or empty;
  // 1: the vertex constants; 2: the pixel constants on a TEV draw; then the used maps' textures and samplers.
  wgpu::PipelineLayout layout(const gx::PipelineKey& key) {
    const gx::ShaderKey& sk = key.shader;
    const bool ordered = gx_pixels::ordered(key, dualSource());
    const std::uint32_t used = sk.textured ? gx::texture_layout_mask(gx::used_texmap_mask(sk)) & 0xFFu : 0u;
    const std::uint32_t id = (ordered ? 0x1000u : 0u) | (sk.use_dst_alpha && !sk.tev_valid ? 0x800u : 0u) |
                             (sk.tev_valid ? 0x200u : 0u) | (sk.textured ? 0x100u | used : 0u);
    wgpu::PipelineLayout& cached = layouts_[id];
    if (cached) return cached;
    const auto group = [&](std::vector<wgpu::BindGroupLayoutEntry> e) {
      wgpu::BindGroupLayoutDescriptor d{.entryCount = e.size(), .entries = e.data()};
      return gpu_.device.CreateBindGroupLayout(&d);
    };
    const auto uniform = [](std::uint32_t binding, wgpu::ShaderStage stages) {
      wgpu::BindGroupLayoutEntry e{.binding = binding, .visibility = stages};
      e.buffer.type = wgpu::BufferBindingType::Uniform;
      return e;
    };
    const wgpu::ShaderStage both = wgpu::ShaderStage::Vertex | wgpu::ShaderStage::Fragment;
    std::vector<wgpu::BindGroupLayout> groups;
    std::vector<wgpu::BindGroupLayoutEntry> zero;
    if (ordered) {
      wgpu::BindGroupLayoutEntry prior{.binding = 0, .visibility = wgpu::ShaderStage::Fragment};
      prior.texture.sampleType = wgpu::TextureSampleType::UnfilterableFloat;   // (read with textureLoad only)
      prior.texture.viewDimension = wgpu::TextureViewDimension::e2D;
      zero.push_back(prior);
      if (sk.use_dst_alpha && !sk.tev_valid) zero.push_back(uniform(1, wgpu::ShaderStage::Fragment));
    }
    if (sk.textured) zero.push_back(uniform(2, wgpu::ShaderStage::Fragment));   // (eop_lod_bias)
    groups.push_back(group(zero));
    groups.push_back(group({uniform(0, both)}));
    if (sk.tev_valid) groups.push_back(group({uniform(0, both)}));
    if (sk.textured) {
      std::vector<wgpu::BindGroupLayoutEntry> maps;
      for (std::uint32_t t = 0; t < 8u; ++t) {
        if (!((used >> t) & 1u)) continue;
        const std::uint32_t at = gx::texmap_texture_binding(used, t);
        wgpu::BindGroupLayoutEntry tex{.binding = at, .visibility = wgpu::ShaderStage::Fragment};
        tex.texture.sampleType = wgpu::TextureSampleType::Float;
        tex.texture.viewDimension = wgpu::TextureViewDimension::e2D;
        wgpu::BindGroupLayoutEntry smp{.binding = at + 1u, .visibility = wgpu::ShaderStage::Fragment};
        smp.sampler.type = wgpu::SamplerBindingType::Filtering;
        maps.push_back(tex);
        maps.push_back(smp);
      }
      groups.push_back(group(maps));
    }
    wgpu::PipelineLayoutDescriptor d{.bindGroupLayoutCount = groups.size(), .bindGroupLayouts = groups.data()};
    cached = gpu_.device.CreatePipelineLayout(&d);
    return cached;
  }

  Gpu gpu_;
  unsigned scale_;
  std::uint32_t inter_stage_limit_ = 16;
  GcOptions options_;
  gx_texdecode::Decoder texdecode_{gpu_.device};
  std::map<std::uint32_t, wgpu::PipelineLayout> layouts_;
  wgpu::Texture efb_, depth_, picture_, previous_;
  gx_copy::Copier copier_;
  gx_efb::Formats formats_;   // (after the blend unit, and between formats: eop_gc_efb_format.hpp)
  std::map<std::string, wgpu::RenderPipeline> pipelines_;   // (std::map: the pipelines never move, so &p is stable)
  std::map<const wgpu::RenderPipeline*, wgpu::BindGroup> empty_groups_;
  unsigned width_ = 0, height_ = 0;
  bool drawn_ = false;
};

}  // namespace

std::unique_ptr<Backend> make_gc(const Gpu& gpu, unsigned scale, std::string& error) {
  if (scale < 1 || scale > 8) {
    error = "gc: scale is 1 to 8";
    return nullptr;
  }
  GcOptions options;
#if defined(EOP_GX_COMPUTE_TEXTURES) && EOP_GX_COMPUTE_TEXTURES
  options.gpu_texture_decode = true;
#endif
  return std::make_unique<GcBackend>(gpu, scale, options);
}

std::unique_ptr<Backend> make_gc(const Gpu& gpu, unsigned scale, const GcOptions& options, std::string& error) {
  if (scale < 1 || scale > 8) {
    error = "gc: scale is 1 to 8";
    return nullptr;
  }
  return std::make_unique<GcBackend>(gpu, scale, options);
}

}  // namespace eop
