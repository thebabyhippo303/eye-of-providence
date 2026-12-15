// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Vertex decoder choice (GPU or CPU decode): decided once by a short test and kept, like the graphics API choice.
//
//  - DecodeSelect: the F1 setting ("decode": 0 Auto, 1 GPU, 2 CPU), the stored answers (user/decode-probe.txt, one
//    line per internal scale, valid for one key: GPU, driver files, renderer build) and the text the F1 menu shows.
//  - DecodeBench: the test itself. It builds a synthetic frame (no game data) and runs it through the renderer's own
//    stages once with the vertices decoded on the CPU and once with the GPU decode, at the internal resolution in
//    use, and reports the frame time of each way. The test runs while the game is not drawing (the loading screen),
//    or when the player asks for it in the F1 menu.
//  - Switching decoders is done on the decode thread at a frame boundary (live_graphics.cpp decode_boundary), never
//    in the middle of a frame, and never by a measurement taken during play.
// SAGAS_GPU_DECODE=0 / 1 / 2 in the environment pins the decoder and wins over everything here (benchmarks, gates).
#include <nimbus/aurora_recomp/render_sink.hpp>
#include "../../include/nimbus/dev_env.hpp"   // 2.2 NOPROF: dev / capture / profiling switches, NULL in a final release renderer
#include <nimbus/gxcore/gpu_decode.hpp>
#include <nimbus/gxcore/gxcore.hpp>
#include "gfx/gxcore_draw.hpp"
#include <xxhash.h>
#if defined(_WIN32)
#include "host.h" // platform/windows/compat: native module/path/wait boundary
#else
#include <dlfcn.h>
#endif
#include <sys/stat.h>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

namespace nimbus::sagas {

// One stored answer: the frame time of a synthetic frame with each decoder at one internal scale.
struct DecodeAnswer {
 unsigned scale=0;double gpu_ms=0,cpu_ms=0,render_ms=0;bool gpu=true;
};

class DecodeSelect {
public:
 enum Choice{Auto=0,Gpu=1,Cpu=2};
 // SAGAS_GPU_DECODE in the environment: -1 not set (or "auto"), 0 CPU, 1 GPU, 2 verify (CPU draws, GPU is compared).
 static int env_pin(){const char* e=NIMBUS_DEVENV("SAGAS_GPU_DECODE");if(!e||!*e||std::strcmp(e,"auto")==0)return -1;return e[0]>='0'&&e[0]<='2'?e[0]-'0':-1;}
 // The GPU decoder is the default: it takes the vertex work off the CPU threads (the ones that limit the game on a slow
 // CPU, and what the real games' A/B runs favour at 1x). The CPU decoder is picked only when the GPU is the limit at the
 // resolution in use - the synthetic frame without any GPU decode takes kSaturatedMs or more - and the CPU way's frame
 // is at least 2% shorter than the GPU way's. (The synthetic frame is calibrated to cost about what a heavy game frame
 // costs; 12 ms is the point where a 60 fps picture is out of reach for the GPU alone.)
 static constexpr double kCpuMargin=0.98,kSaturatedMs=12.0;
#if defined(__ANDROID__)
 // A phone's GPU shares memory with the CPU threads, and a compute pass splits the tile GPU's frame: CPU decode won on all three games on the
 // RG Slide (Mali-G57: 241 against 233%, 108 against 102%, 210 against 202%). Here the GPU way has to be the shorter one to be picked.
 static bool pick_gpu(double gpu_ms,double cpu_ms,double render_ms){(void)render_ms;return cpu_ms>0&&gpu_ms>0&&gpu_ms<cpu_ms*kCpuMargin;}
#else
 static bool pick_gpu(double gpu_ms,double cpu_ms,double render_ms){return !(render_ms>=kSaturatedMs&&cpu_ms>0&&gpu_ms>0&&cpu_ms<gpu_ms*kCpuMargin);}
#endif

 // The key the stored answers are valid for. Anything else in the file is thrown away.
 static std::uint64_t hash64(const std::string& s){return XXH3_64bits(s.data(),s.size());}
 static std::string hex(std::uint64_t v){char b[24];std::snprintf(b,sizeof b,"%016llx",(unsigned long long)v);return b;}
 // This renderer build: the shared object's size and modification time (a rebuilt or replaced file is a new build).
 static std::string build_id(){
  Dl_info info{};std::string out="build=?";
  if(dladdr(reinterpret_cast<const void*>(&DecodeSelect::build_id),&info)&&info.dli_fname){
   struct stat st{};if(stat(info.dli_fname,&st)==0){
    out="build="+std::string(std::filesystem::path(info.dli_fname).filename().string())+":"+std::to_string((long long)st.st_size)+":"+std::to_string((long long)st.st_mtime);}}
  return out;}

 void load(const std::string& user_dir,const std::string& key_text){
  path_=user_dir+"/decode-probe.txt";key_text_=key_text;key_=hex(hash64(key_text));answers_.clear();dropped_=false;
  std::ifstream in(path_);std::string line,file_key;int version=0;
  if(!in)return;
  std::vector<DecodeAnswer> got;
  while(std::getline(in,line)){
   if(line.rfind("nimbus-decode-probe ",0)==0){version=std::atoi(line.c_str()+20);continue;}
   if(line.rfind("key ",0)==0){file_key=line.substr(4);continue;}
   unsigned sc=0;double g=0,c=0,r=0;char use[8]{};
   if(std::sscanf(line.c_str(),"scale %u gpu_ms %lf cpu_ms %lf render_ms %lf use %7s",&sc,&g,&c,&r,use)==5&&sc>=1&&sc<=64)got.push_back({sc,g,c,r,std::strcmp(use,"cpu")!=0});
  }
  if(version!=1||file_key!=key_){dropped_=!got.empty()||!file_key.empty();return;}  // another GPU, driver, build: test again
  answers_=std::move(got);}
 // The file held answers for another key (the caller logs why it tests again).
 bool dropped_old_answers()const{return dropped_;}
 const DecodeAnswer* find(unsigned scale)const{for(const auto& a:answers_)if(a.scale==scale)return &a;return nullptr;}
 void put(const DecodeAnswer& a){
  answers_.erase(std::remove_if(answers_.begin(),answers_.end(),[&](const DecodeAnswer& x){return x.scale==a.scale;}),answers_.end());
  answers_.push_back(a);std::sort(answers_.begin(),answers_.end(),[](const DecodeAnswer& x,const DecodeAnswer& y){return x.scale<y.scale;});
  save();}
 void forget_all(){answers_.clear();save();}
 const std::string& key()const{return key_;}
 const std::string& path()const{return path_;}
 const std::vector<DecodeAnswer>& answers()const{return answers_;}
 // F1 > Video: what the player is told. mode: the "decode" setting.
 static std::string describe(int mode,int pin,bool gpu_usable,const DecodeAnswer* a,unsigned scale,bool measuring,bool pending,bool applied_gpu){
  char b[400];std::string t;
  if(pin>=0){
   std::snprintf(b,sizeof b,"Set by SAGAS_GPU_DECODE=%d in the environment for this run (benchmarks and gates); this option is ignored.",pin);return b;}
  if(!gpu_usable)return "This GPU did not take the vertex decode shaders, so the CPU decodes. Nothing to choose here.";
  if(measuring)return "Measuring now: a synthetic frame is timed with each decoder (about a second)...";
  if(a){
   std::snprintf(b,sizeof b,"Measured: GPU %.2f ms vs CPU %.2f ms per frame at %ux (a plain frame of that size: %.2f ms, so the GPU is %sthe limit). ",a->gpu_ms,a->cpu_ms,a->scale,a->render_ms,a->render_ms>=kSaturatedMs?"":"not ");t=b;}
  else if(pending){
   std::snprintf(b,sizeof b,"%ux has not been measured on this GPU yet: it is measured once, now (the game pauses for about a second), and stored. ",scale);t=b;}
  else{
   std::snprintf(b,sizeof b,"No measurement at %ux yet. ",scale);t=b;}
  if(mode==Gpu)t+="You chose the GPU decoder. ";
  else if(mode==Cpu)t+="You chose the CPU decoder. ";
  else t+=std::string("Auto picked the ")+(a?(a->gpu?"GPU":"CPU"):(applied_gpu?"GPU":"CPU"))+" decoder. ";
  t+="Never switches while you play; a new GPU, driver, renderer build or resolution is measured again.";
  return t;}
 static std::string row(const DecodeAnswer& a){char b[200];std::snprintf(b,sizeof b,"scale %u gpu_ms %.4f cpu_ms %.4f render_ms %.4f use %s\n",a.scale,a.gpu_ms,a.cpu_ms,a.render_ms,a.gpu?"gpu":"cpu");return b;}
private:
 void save()const{
  if(path_.empty())return;
  std::error_code ec;std::filesystem::create_directories(std::filesystem::path(path_).parent_path(),ec);
  const std::string tmp=path_+".tmp";
  {std::ofstream o(tmp,std::ios::trunc);if(!o)return;
   o<<"nimbus-decode-probe 1\nkey "<<key_<<"\n# "<<key_text_<<"\n";for(const auto& a:answers_)o<<row(a);}
  std::filesystem::rename(tmp,path_,ec);}
 std::string path_,key_,key_text_;std::vector<DecodeAnswer> answers_;bool dropped_=false;
};


// The test. GPU thread only; the caller owns the frame (begin / end callbacks run once per synthetic frame).
// One frame of the game is hundreds of small batches (a few draws and a few dozen vertices each) plus the fills; the
// synthetic frame has that shape: NIMBUS_DECODE_BENCH_BATCHES batches (default 96) of two draws of three quads, and
// NIMBUS_DECODE_BENCH_LAYERS full-screen quads (default 80, about the GPU cost of a heavy game frame on an integrated GPU at 5x). Each way is timed as the renderer's own stages run it: the
// GX thread's batch building, the decode thread's decode of each batch (CPU: decode_deferred_vertices; GPU:
// append_gpu_decode and the index jobs), and the GPU thread's recording plus the GPU's work at the current internal
// resolution (a real frame loop, pipelined by the renderer's frame slots). A way's frame time is the slowest of those
// three stages, since the game runs them on different threads. The plans never reach the game's queues.
class DecodeBench {
public:
 struct Result{bool ok=false;double gpu_ms=0,cpu_ms=0,gx_ms=0,dec_gpu_ms=0,dec_cpu_ms=0,rec_gpu_ms=0,rec_cpu_ms=0;unsigned frames=0,batches=0,gpu_pieces=0;double seconds=0;std::string why,reps;};
 // begin: aurora_begin_frame (false: no frame can be drawn now); end: draw the caller's overlay, then aurora_end_frame.
 Result run(const std::function<bool()>& begin,const std::function<void()>& end){
  Result r;const auto t0=Clock::now();
  // Recording a plan sets the renderer's logical viewport and scissor: the game's first frame must find them as before.
  const auto saved_view=::aurora::gfx::gxcore::save_logical_view();
  struct Restore{decltype(saved_view) v;~Restore(){::aurora::gfx::gxcore::restore_logical_view(v);}} restore{saved_view};
  if(!build()){r.why="could not build the synthetic frame";return r;}
  r.batches=unsigned(protos_.size());
  r.gx_ms=produce_ms(nullptr,false);
  r.dec_cpu_ms=produce_ms(&cpu_batches_,false);
  r.dec_gpu_ms=produce_ms(&gpu_batches_,true);
  if(r.dec_gpu_ms<0||r.dec_cpu_ms<0){r.why=r.dec_cpu_ms<0?"the CPU decode failed":"the GPU decode declined the synthetic batches";return r;}
  for(const auto& b:gpu_batches_)if(b.plan->gpu_decode&&!b.plan->gpu_decode->empty())r.gpu_pieces++;
  // The frame loop on the GPU thread, each way twice, alternating (the faster of the two runs: a hiccup in one does not count).
  double q_gpu=1e9,q_cpu=1e9;unsigned frames=0;
  for(int rep=0;rep<3;rep++){
   const double a=loop_ms(gpu_batches_,begin,end,frames);if(a<0){r.why="no frame could be drawn (window not ready)";return r;}
   const double b=loop_ms(cpu_batches_,begin,end,frames);if(b<0){r.why="no frame could be drawn (window not ready)";return r;}
   char s[64];std::snprintf(s,sizeof s,"%s%.2f/%.2f",rep?" ":"",a,b);r.reps+=s;
   q_gpu=std::min(q_gpu,a);q_cpu=std::min(q_cpu,b);}
  r.rec_gpu_ms=q_gpu;r.rec_cpu_ms=q_cpu;
  r.gpu_ms=std::max({r.gx_ms,r.dec_gpu_ms,q_gpu});
  r.cpu_ms=std::max({r.gx_ms,r.dec_cpu_ms,q_cpu});
  r.frames=frames;r.seconds=std::chrono::duration<double>(Clock::now()-t0).count();r.ok=true;
  cpu_batches_.clear();gpu_batches_.clear();protos_.clear();
  return r;}

private:
 using Clock=std::chrono::steady_clock;
 struct Batch{std::unique_ptr<gxcore::DrawPlan> plan;gxcore::DeferredVertices dv;};
 static unsigned env_uint(const char* e,unsigned def){return e&&*e?unsigned(std::strtoul(e,nullptr,10)):def;}   // 2.2 NOPROF: takes the value (the callers read their dev switch with NIMBUS_DEVENV)
 static void be_float(std::vector<std::uint8_t>& out,float v){std::uint32_t u;std::memcpy(&u,&v,4);out.push_back(std::uint8_t(u>>24));out.push_back(std::uint8_t(u>>16));out.push_back(std::uint8_t(u>>8));out.push_back(std::uint8_t(u));}
 // The state the plans are built under: one textured quad format (index8 position, direct 2-float texcoord), the TEV
 // of a single textured stage, no blending, no depth test. Placed above guest RAM (24 MB) so a game's texture cache
 // entry never shares its address.
 bool build(){
  namespace ar=aurora_recomp;
  protos_.clear();cpu_batches_.clear();gpu_batches_.clear();
  state_.reset();
  auto bp=[&](unsigned i,unsigned v){state_.apply({.kind=ar::RenderStateKind::BpReg,.index=i,.value=v});};
  bp(0,1);bp(0x40,0);bp(0x41,0x18);bp(0x80,0);bp(0x84,0);
  state_.apply({.kind=ar::RenderStateKind::CpVcd,.index=0,.value=2u<<9});
  state_.apply({.kind=ar::RenderStateKind::CpVcd,.index=1,.value=1});
  state_.apply({.kind=ar::RenderStateKind::CpVat,.index=0,.value=1u|(4u<<1)|(1u<<21)|(4u<<22),.aux0=0});
  state_.apply({.kind=ar::RenderStateKind::CpVat,.index=0,.value=0,.aux0=1});
  state_.apply({.kind=ar::RenderStateKind::CpVat,.index=0,.value=0,.aux0=2});
  positions_.clear();  // 16 x 16 points over [-1, 1]
  for(unsigned y=0;y<16;y++)for(unsigned x=0;x<16;x++){be_float(positions_,-1.f+2.f*float(x)/15.f);be_float(positions_,-1.f+2.f*float(y)/15.f);be_float(positions_,0.f);}
  draw_=ar::ConsumedDraw{};
  draw_.primitive=0x80;draw_.vertex_count=4;draw_.vertex_size=9;
  const float uv[]={0,1,1,1,1,0,0,0};
  for(unsigned i=0;i<4;i++){draw_.vertex_payload.push_back(std::uint8_t(i));be_float(draw_.vertex_payload,uv[2*i]);be_float(draw_.vertex_payload,uv[2*i+1]);}
  draw_.array_input_count=1;
  draw_.arrays[0]={.host_data=positions_.data(),.host_available=std::uint32_t(positions_.size()),.attr=0,.base=0x81f10000,.stride=12,.span_size=std::uint32_t(positions_.size()),.vertex_offset=0,.index_size=1,.element_size=12,.indexed=true,.resolved=true};
  draw_.transform_flags=ar::kDrawTransformProjectionValid|ar::kDrawTransformViewportValid;
  draw_.projection[0]=draw_.projection[2]=1;draw_.projection[4]=-1;draw_.projection_type=1;
  draw_.position_matrix_valid_mask=1;draw_.position_matrices[0][0]=draw_.position_matrices[0][5]=draw_.position_matrices[0][10]=1;
  draw_.viewport[0]=320;draw_.viewport[1]=-240;draw_.viewport[2]=16777215;draw_.viewport[3]=662;draw_.viewport[4]=582;draw_.viewport[5]=16777215;
  draw_.xf_regs[0]=60u<<6;draw_.xf_regs[0x27]=1;draw_.xf_regs[0x28]=5u<<7;draw_.xf_reg_mask=(1ull<<0)|(1ull<<0x27)|(1ull<<0x28);
  draw_.tex_matrices[10][0]=draw_.tex_matrices[10][5]=draw_.tex_matrices[10][10]=1;draw_.tex_matrix_word_mask[10]=0xfff;
  texture_.assign(32,0);  // one tiled RGB565 4x4 block, four colored patches
  for(unsigned y=0;y<4;y++)for(unsigned x=0;x<4;x++){const unsigned i=4*y+x,c=y<2?(x<2?0xf800:0x07e0):(x<2?0x001f:0xffff);texture_[2*i]=std::uint8_t(c>>8);texture_[2*i+1]=std::uint8_t(c);}
  draw_.texture={.slot=0,.address=0x81f00000,.size=32,.format=4,.width=4,.height=4,.host_data=texture_.data(),.host_available=32,.valid=true,.resolved=true};
  draw_.textures[0]=draw_.texture;
  gxcore::DrawCarry carry{&attrs_,&slope_};
  templ_=gxcore::DrawPlan{};
  state_.build_draw_plan_into(templ_,draw_,counters_,carry,gxcore::PlanGeometry::Deferred);
  if(!templ_.ok||templ_.vertex_count!=0u)return false;  // a state-only plan is what the deferred decode needs
  templ_.compact_vertices=true;templ_.vertex_stride=gxcore::compact_vertex_layout(templ_.pipeline.shader).stride;
  const unsigned batches=std::clamp(env_uint(NIMBUS_DEVENV("NIMBUS_DECODE_BENCH_BATCHES"),96),1u,2000u),layers=std::min(env_uint(NIMBUS_DEVENV("NIMBUS_DECODE_BENCH_LAYERS"),80),64u);
  for(unsigned b=0;b<batches;b++)if(!add_batch(b,false))return false;
  for(unsigned l=0;l<layers;l++)if(!add_batch(l,true))return false;
  return true;}
 // One batch: a state-only plan (the template, placed by its position matrix) and its deferred draws.
 bool add_batch(unsigned n,bool layer){
  Batch b;b.plan=std::make_unique<gxcore::DrawPlan>(templ_);
  const float s=layer?1.f:0.5f;
  const float tx=layer?0.f:-0.75f+1.5f*float((n*37u)%101u)/100.f,ty=layer?0.f:-0.75f+1.5f*float((n*53u)%103u)/102.f;
  b.plan->constants.posnormalmatrix[0][0]=s;b.plan->constants.posnormalmatrix[1][1]=s;
  b.plan->constants.posnormalmatrix[0][3]=tx;b.plan->constants.posnormalmatrix[1][3]=ty;
  b.plan->constants.posnormalmatrix[2][3]=0.f;
  gxcore::DrawCarry carry{&attrs_,&slope_};
  const unsigned draws=layer?1u:2u,quads=layer?1u:3u;
  const float uv[]={0,1,1,1,1,0,0,0};
  for(unsigned d=0;d<draws;d++){
   std::vector<std::uint8_t> payload;
   for(unsigned q=0;q<quads;q++){
    unsigned corner[4];
    if(layer){corner[0]=0;corner[1]=15;corner[2]=255;corner[3]=240;}
    else{const unsigned cx=(n*7u+d*3u+q)%15u,cy=(n*5u+d*2u+q*4u)%15u,base=cy*16u+cx;corner[0]=base;corner[1]=base+1;corner[2]=base+17;corner[3]=base+16;}
    for(unsigned i=0;i<4;i++){payload.push_back(std::uint8_t(corner[i]));be_float(payload,uv[2*i]);be_float(payload,uv[2*i+1]);}
   }
   gxcore::DrawGeometry g{};
   g.primitive=0x80;g.vtx_fmt=0;g.vertex_count=quads*4u;g.current_pn_matrix=0;g.payload=payload.data();g.payload_size=payload.size();
   g.arrays[0]={positions_.data(),positions_.size(),12};g.arrays_stamp=1;
   if(!state_.defer_draw_geometry(*b.plan,g,b.dv,counters_,carry))return false;
  }
  protos_.push_back(std::move(b));return true;}
 static Batch copy_of(const Batch& p){Batch b;b.plan=std::make_unique<gxcore::DrawPlan>(*p.plan);b.dv=p.dv;return b;}
 bool finish_cpu(Batch& b){
  gxcore::materialize_deferred_indices(*b.plan,b.dv);
  return gxcore::decode_deferred_vertices(*b.plan,b.dv,b.plan->vertices,scratch_);}
 // PreparedDraw::finish with the GPU decode taken, minus the decode arenas (those belong to the game's decode thread).
 bool finish_gpu(Batch& b){
  auto& p=*b.plan;const std::size_t sf=p.vertex_stride/4u;
  p.gpu_decode=std::make_shared<gxcore::GpuDecodeBatch>();
  if(!gxcore::append_gpu_decode(p,b.dv,0,*p.gpu_decode,scratch_)){p.gpu_decode.reset();return false;}
  p.vertices.resize(std::size_t(b.dv.vertex_count)*sf);
  gxcore::reserve_gpu_indices(p,b.dv,*p.gpu_decode);
  p.gpu_decode->cpu_ranges_valid=true;
  if(!p.gpu_decode->index_jobs.empty())p.gpu_decode->index_cpu_valid=true;
  return true;}
 // ms per frame of one stage. keep == nullptr: the GX thread's part (batches built from the state, draws deferred);
 // else the decode thread's part on a fresh copy of every batch, the last round kept for the frame loop.
 double produce_ms(std::vector<Batch>* keep,bool gpu){
  constexpr int kRounds=6;double best=1e9;
  for(int round=0;round<kRounds;round++){
   if(keep==nullptr){
    const auto t=Clock::now();
    std::vector<Batch> tmp;tmp.reserve(protos_.size());
    for(const auto& p:protos_)tmp.push_back(copy_of(p));
    best=std::min(best,std::chrono::duration<double,std::milli>(Clock::now()-t).count());
    continue;}
   std::vector<Batch> work;work.reserve(protos_.size());
   for(const auto& p:protos_)work.push_back(copy_of(p));
   const auto t=Clock::now();
   for(auto& b:work)if(!(gpu?finish_gpu(b):finish_cpu(b)))return -1.0;
   best=std::min(best,std::chrono::duration<double,std::milli>(Clock::now()-t).count());
   if(round==kRounds-1)*keep=std::move(work);
  }
  return best;}
 // ms per frame of the GPU thread's loop: record every batch, end the frame; the renderer's frame slots make the time
 // between frames the slowest stage (recording or the GPU). The best sustained stretch of frames after a warm-up.
 double loop_ms(std::vector<Batch>& batches,const std::function<bool()>& begin,const std::function<void()>& end,unsigned& frames){
  constexpr unsigned kWarm=6,kMin=10,kMax=80;constexpr double kShort=0.1,kLong=0.3;
  std::vector<double> dts;Clock::time_point prev{};const auto start=Clock::now();
  for(unsigned i=0;;i++){
   if(!begin())return -1.0;
   const auto now=Clock::now();
   if(i>0&&i>=kWarm)dts.push_back(std::chrono::duration<double,std::milli>(now-prev).count());
   prev=now;
   for(auto& b:batches)if(!aurora::gfx::gxcore::record_plan_draw(*b.plan))return -1.0;
   end();frames++;
   const double el=std::chrono::duration<double>(Clock::now()-start).count();
   if(i>=kWarm+kMin&&el>=kShort)break;
   if(el>=kLong&&i>=kWarm+6)break;
   if(i>=kMax)break;
  }
  if(dts.empty())return -1.0;
  // The best sustained stretch of kWindow frames: a frame that waits on the window system for a 10 ms step (seen on a software
  // present path) does not count; where the GPU is the limit every stretch is the same.
  constexpr std::size_t kWindow=8;
  if(dts.size()<kWindow){std::sort(dts.begin(),dts.end());return dts[dts.size()/2];}
  double sum=0,best=1e18;for(std::size_t i=0;i<dts.size();i++){sum+=dts[i];if(i>=kWindow)sum-=dts[i-kWindow];if(i+1>=kWindow)best=std::min(best,sum/double(kWindow));}
  return best;}
 gxcore::GxCoreState state_;aurora_recomp::ConsumedDraw draw_;
 std::vector<std::uint8_t> positions_,texture_;
 gxcore::GapCounters counters_;gxcore::CarriedNbt attrs_{};gxcore::ZFreezePlane slope_{};
 gxcore::DrawPlan templ_;gxcore::DecodeScratch scratch_;
 std::vector<Batch> protos_,cpu_batches_,gpu_batches_;
};

}  // namespace nimbus::sagas
