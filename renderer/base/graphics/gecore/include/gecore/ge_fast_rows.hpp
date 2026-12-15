// Copyright (c) 2026 The Nimbus Project. All rights reserved.
// Whole PSP shader shapes and versioned boot identities; no hash is an identity.
#pragma once
#include "gecore/ge_regs.hpp"
#include <array>
#include <cstdint>
#include <span>
#include <optional>
#include <string_view>
#include <utility>
namespace nimbus::gecore::fastrows {
// Fixed-width, tagged words preserve all selector values. No hash is an identity.
// Words unused by a family are always zero. WGSL extraction contract is in PLAN.md.
enum class Family : uint32_t { Draw=1, Reinterpret=2, StencilSync=3, FixedUtility=4, Look=5 };
enum class TextureRoute : uint32_t { None=0, Guest=1, RenderTarget=2, Pack=3 };
struct Shape {
  std::array<uint32_t,32> words{};
  constexpr bool operator==(const Shape&)const=default;
};
inline Shape draw_shape(const GeUniforms& u,TextureRoute route,uint32_t sampler_key,uint32_t debug_class) {
  Shape s;s.words[0]=uint32_t(Family::Draw);
  for(unsigned i=0;i<4;i++)s.words[1+i]=u.flags[i];
  for(unsigned i=0;i<4;i++)s.words[5+i]=u.lights[i];
  for(unsigned i=0;i<3;i++)s.words[9+i]=u.envmap[i];
  s.words[12]=u.atest[0];s.words[13]=u.ctest[0];s.words[14]=u.rmw[0];s.words[15]=u.rmw2[1];s.words[16]=u.extra[3];
  s.words[17]=uint32_t(route);s.words[18]=(u.rtrect[2]<0.f?1u:0u)|(u.rtrect[3]<0.f?2u:0u);
  s.words[19]=sampler_key;s.words[20]=debug_class;
  s.words[21]=u.rmw[3];s.words[22]=u.rmw2[0];
  return s;
}
// Canonical family selectors copied from the actual finalized reinterpret UBO,
// never guessed from the original guest draw. Bounds/addresses/palette pixels stay numeric uniforms.
struct ReinterpretSelectors {
 uint32_t target_psm=0,texture_psm=0,swizzled=0,clut_psm=0,clut_entries=0;
 uint32_t clut_shift=0,clut_mask=0,clut_start=0,cmode_word=0;
 uint32_t target_scale=0,out_scale=0,scene_scale=0;
};
constexpr Shape reinterpret_shape(const ReinterpretSelectors& r) {
 Shape s;s.words[0]=uint32_t(Family::Reinterpret);
 s.words[1]=r.target_psm;s.words[2]=r.texture_psm;s.words[3]=r.swizzled;s.words[4]=r.clut_psm;s.words[5]=r.clut_entries;
 s.words[6]=r.clut_shift;s.words[7]=r.clut_mask;s.words[8]=r.clut_start;s.words[9]=r.cmode_word;
 s.words[10]=r.target_scale;s.words[11]=r.out_scale;s.words[12]=r.scene_scale;return s;
}
constexpr Shape sync_shape(uint32_t bit,uint32_t psm) {Shape s;s.words[0]=uint32_t(Family::StencilSync);s.words[1]=bit;s.words[2]=psm;return s;}
// Separate identity domain prevents exact rows overflowing legacy 3-bit variants.
// Event/cache serialization is explicitly four little-endian u32 words, not C++ POD bytes.
enum class IdentityKind : uint32_t { Base=0, Exact=1, FixedUtility=2 };
enum class NativeProgram : uint8_t { Main=0, Dual=1, Rmw=2, Reinterpret=3, StencilSync=4, Blit=5, BlitAA=6, IdMin=7, IdMax=8, ScaleBlit=9, LookPre=10, LookDown=11, LookUp=12, LookPost=13 };
inline constexpr uint32_t kIdentitySchema=0x47520003u; // v3 adds an explicit fixed-utility domain, preserving full row indices.
inline constexpr uint8_t kDesktop=1,kAdreno=2,kMali=4,kAllClasses=7;
struct Identity {
 IdentityKind kind=IdentityKind::Base;
 uint32_t choice=0; // full u32 base variant or exact table index, never uint8_t
 uint8_t topology=0,has_depth=0,program=0,blend=kDynamicBlend;
 constexpr bool operator==(const Identity&)const=default;
 constexpr std::array<uint32_t,4> words()const {
  return {kIdentitySchema,uint32_t(topology)|(uint32_t(has_depth)<<8)|(uint32_t(program)<<16)|(uint32_t(blend)<<24),choice,uint32_t(kind)};
 }
};
// Explicit little-endian bytes; no host-endian memcpy and no POD padding.
constexpr std::array<uint8_t,16> serialize(const Identity& id) {
 std::array<uint8_t,16> out{};const auto w=id.words();
 for(unsigned i=0;i<4;i++)for(unsigned b=0;b<4;b++)out[i*4+b]=uint8_t(w[i]>>(8*b));return out;
}
constexpr std::optional<Identity> deserialize(const std::array<uint8_t,16>& bytes) {
 std::array<uint32_t,4> w{};for(unsigned i=0;i<4;i++)for(unsigned b=0;b<4;b++)w[i]|=uint32_t(bytes[i*4+b])<<(8*b);
 if(w[0]!=kIdentitySchema||w[3]>2)return std::nullopt;
 Identity id{IdentityKind(w[3]),w[2],uint8_t(w[1]),uint8_t(w[1]>>8),uint8_t(w[1]>>16),uint8_t(w[1]>>24)};
 if(id.topology>2||id.has_depth>1)return std::nullopt;
 if(id.program>uint8_t(NativeProgram::LookPost))return std::nullopt;
 if(id.kind==IdentityKind::Base&&(id.choice>=kVariantCount||id.program>2))return std::nullopt;
 if(id.kind==IdentityKind::FixedUtility&&(id.choice!=0||id.program<uint8_t(NativeProgram::Blit)||id.program>uint8_t(NativeProgram::ScaleBlit)))return std::nullopt;
 return id;
}
constexpr Shape look_shape(bool bloom,bool speed) {Shape s;s.words[0]=uint32_t(Family::Look);s.words[1]=bloom;s.words[2]=speed;return s;}
constexpr Shape fixed_shape(NativeProgram p) {Shape s;s.words[0]=uint32_t(Family::FixedUtility);s.words[1]=uint32_t(p);return s;}
struct ExactUse {Shape shape;uint8_t topology=0,has_depth=0,program=0,blend=kDynamicBlend,classes=0;};
// This follows PS2 exact_row: whole shape, actual pass program/depth/topology,
// canonical baked blend, physical class. Hash lookup may accelerate only with full equality.
constexpr std::optional<uint32_t> exact_row(std::span<const ExactUse> rows,const Shape& shape,uint8_t topology,uint8_t depth,uint8_t program,uint8_t blend,uint8_t device_class_bit) {
 if(uint64_t(rows.size())>uint64_t(UINT32_MAX)+1u)return std::nullopt;
 for(size_t i=0;i<rows.size();++i){const auto& r=rows[i];if((r.classes&device_class_bit)&&r.shape==shape&&r.topology==topology&&r.has_depth==depth&&r.program==program&&r.blend==blend)return uint32_t(i);}return std::nullopt;
}
constexpr Identity old_collision_a{IdentityKind::Exact,8,0,0,0,0};
constexpr Identity old_collision_b{IdentityKind::Base,0,0,0,0,1};
static_assert(old_collision_a.words()!=old_collision_b.words());
static_assert(Identity{IdentityKind::Exact,0xffffffffu}.words()[2]==0xffffffffu);

struct Use {
 Shape shape;
 uint8_t topology=0,has_depth=0,program=0,blend=kDynamicBlend;
 constexpr bool operator==(const Use&)const=default;
};
struct RowSet {
 std::string_view game,version;
 std::span<const ExactUse> finite,harvested;
 constexpr size_t size() const {return finite.size()+harvested.size();}
 constexpr const ExactUse& operator[](size_t i)const{return i<finite.size()?finite[i]:harvested[i-finite.size()];}
};
constexpr bool supported(const ExactUse& row,const BootCaps& caps,uint8_t physical_class) {
 if(!(row.classes&physical_class)||row.program>uint8_t(NativeProgram::LookPost))return false;
 if(row.shape.words[0]!=uint32_t(Family::Draw))return true;
 if(row.program>2)return false;
 StaticKey sk{row.topology,row.has_depth,row.program,0,row.blend};
 return in_boot_set(sk,caps);
}
// The PipelineKey of a row's own pass: its static class with the row's blend entry fed back as key fields (the
// gecore_cpu_tests kRows reachability pattern). build_row_pipelines resolves THIS key: a key rebuilt without blend
// state resolves to blend entry 0 on a fixed-blend device, so every row failed the blend check and none was built
// (the phones in the d58 harvest: 280 pipelines, 0 of them rows).
constexpr PipelineKey row_key(const ExactUse& row,const BootCaps& caps) {
 PipelineKey k;k.topology=row.topology;k.has_depth=row.has_depth;
 k.rmw=row.program==uint8_t(Program::Rmw)?1:0;k.dual=row.program==uint8_t(Program::Dual)?1:0;
 if(!caps.dynamic_blend&&!k.rmw&&row.blend!=kDynamicBlend) {
  const unsigned n=k.dual?kDualBlendCount:kMainBlendCount;
  if(row.blend<n){const BlendTuple t=(k.dual?kDualBlends:kMainBlends)[row.blend].t;
   k.blend=t.enabled;k.blend_op=t.op;k.src=t.src;k.dst=t.dst;k.alpha_op=t.alpha;k.write_mask=t.mask;}
 }
 return k;
}
constexpr std::optional<uint32_t> exact_row(const RowSet& rows,const Use& use,const BootCaps& caps,uint8_t physical_class) {
 if(rows.size()>uint64_t(UINT32_MAX)+1u)return std::nullopt;
 for(size_t i=0;i<rows.size();++i){const auto& r=rows[i];if(supported(r,caps,physical_class)&&r.shape==use.shape&&r.topology==use.topology&&r.has_depth==use.has_depth&&r.program==use.program&&r.blend==use.blend)return uint32_t(i);}return std::nullopt;
}
constexpr size_t boot_rows(const RowSet& rows,const BootCaps& caps,uint8_t physical_class,bool draws) {
 size_t n=0;for(size_t i=0;i<rows.size();++i)if((rows[i].shape.words[0]==uint32_t(Family::Draw))==draws&&supported(rows[i],caps,physical_class))++n;return n;
}
constexpr Identity identity(const Use& u,IdentityKind kind,uint32_t choice=0){return {kind,choice,u.topology,u.has_depth,u.program,u.blend};}
// Full equality keys for maps; a digest only chooses a bucket. std::map uses the serialized complete identity below.
constexpr bool operator<(const Identity& a,const Identity& b){return serialize(a)<serialize(b);}
constexpr bool operator<(const Use& a,const Use& b){if(a.shape.words!=b.shape.words)return a.shape.words<b.shape.words;return std::array{a.topology,a.has_depth,a.program,a.blend}<std::array{b.topology,b.has_depth,b.program,b.blend};}
} // namespace nimbus::gecore::fastrows