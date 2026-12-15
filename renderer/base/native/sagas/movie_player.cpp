// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#include "movie_player.hpp"
#include "../../include/nimbus/dev_env.hpp"   // 2.4: the measurement overrides are dev / test only (NULL in a final release renderer)

#include <dav1d/dav1d.h>
#if defined(__ANDROID__)
#include <media/NdkImageReader.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaExtractor.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <chrono>
#endif

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <sstream>

namespace nimbus::sagas {
namespace {
std::string lower(std::string s) { for (auto& c : s) c = char(std::tolower(static_cast<unsigned char>(c))); return s; }
// Value after "key": in [from, to): a string (quoted) or a number.
std::string json_value(const std::string& j, std::size_t from, std::size_t to, const char* key) {
  const std::string k = std::string("\"") + key + "\"";
  std::size_t p = j.find(k, from);
  if (p == std::string::npos || p >= to) return {};
  p = j.find(':', p + k.size());
  if (p == std::string::npos || p >= to) return {};
  ++p;
  while (p < to && std::isspace(static_cast<unsigned char>(j[p]))) ++p;
  if (p < to && j[p] == '"') { const std::size_t e = j.find('"', p + 1); return e == std::string::npos ? std::string() : j.substr(p + 1, e - p - 1); }
  std::size_t e = p; while (e < to && (std::isdigit(static_cast<unsigned char>(j[e])) || j[e] == '-')) ++e;
  return j.substr(p, e - p);
}
std::uint32_t le32(const std::uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | std::uint32_t(p[3]) << 24; }
// I420 planes -> one packed buffer (Y w x h, then U and V at w/2 x h/2)
void copy_planes(const Dav1dPicture& pic, std::uint8_t* out) {
  const int w = pic.p.w, h = pic.p.h, cw = (w + 1) / 2, ch = (h + 1) / 2;
  for (int y = 0; y < h; ++y) std::memcpy(out + std::size_t(y) * w, static_cast<const std::uint8_t*>(pic.data[0]) + y * pic.stride[0], std::size_t(w));
  std::uint8_t* u = out + std::size_t(w) * h; std::uint8_t* v = u + std::size_t(cw) * ch;
  for (int y = 0; y < ch; ++y) {
    std::memcpy(u + std::size_t(y) * cw, static_cast<const std::uint8_t*>(pic.data[1]) + y * pic.stride[1], std::size_t(cw));
    std::memcpy(v + std::size_t(y) * cw, static_cast<const std::uint8_t*>(pic.data[2]) + y * pic.stride[1], std::size_t(cw));
  }
}
}  // namespace

MoviePlayer::~MoviePlayer() {
  { std::lock_guard l(mutex_); report_end_locked(); stop_ = true; }
  cv_.notify_all();
  if (worker_.joinable()) worker_.join();
#if defined(__ANDROID__)
  mc_close_all();
#endif
}

std::size_t MoviePlayer::load_pack(const std::string& dir) {
  std::ifstream f(dir + "/manifest.json");
  if (!f) return 0;
  std::stringstream ss; ss << f.rdbuf(); const std::string j = ss.str();
  if (j.find("nimbus.movies.v1") == std::string::npos) return 0;
  std::size_t p = j.find("\"movies\"");
  while (p != std::string::npos && (p = j.find('{', p)) != std::string::npos) {
    const std::size_t e = j.find('}', p); if (e == std::string::npos) break;
    const std::string name = json_value(j, p, e, "name"), file = json_value(j, p, e, "file");
    if (!name.empty() && !file.empty()) {
      Entry en; en.name = name; en.file = file;
      en.frames = std::uint32_t(std::strtoul(json_value(j, p, e, "frames").c_str(), nullptr, 10));
      en.width = std::uint32_t(std::strtoul(json_value(j, p, e, "width").c_str(), nullptr, 10));
      en.height = std::uint32_t(std::strtoul(json_value(j, p, e, "height").c_str(), nullptr, 10));
      const std::uint32_t fn = std::uint32_t(std::strtoul(json_value(j, p, e, "fps_num").c_str(), nullptr, 10)), fd = std::uint32_t(std::strtoul(json_value(j, p, e, "fps_den").c_str(), nullptr, 10));
      if (fn && fd) { en.fps_num = fn; en.fps_den = fd; }
      // the key is the disc file's basename as the host reports it: an entry name with an extension is used as it is ("RRS2_OP.pmf",
      // "OPENING.PSS"); Sagas' names have none and stand for its Bink files ("ch01/ch01_1" -> "ch01_1.bik"). (2.2 MOVIE: before, every key got
      // ".bik", so Ridge Racer 2's "RRS2_OP.pmf" became "rrs2_op.pmf.bik" and never matched.)
      const std::size_t slash = name.find_last_of('/');
      const std::string base = lower(slash == std::string::npos ? name : name.substr(slash + 1));
      by_name_[base.find('.') == std::string::npos ? base + ".bik" : base] = en;
    }
    p = e + 1;
  }
  dir_ = dir;
  if (!by_name_.empty() && !worker_.joinable()) worker_ = std::thread([this] { decode_main(); });
  std::fprintf(stderr, "[movies] HD pack %s: %zu movies\n", dir.c_str(), by_name_.size());
  return by_name_.size();
}

void MoviePlayer::set_frame(const char* name, int frame) {
  std::string key = name ? lower(name) : std::string();
  if (!key.empty() && (!by_name_.count(key) || !enabled_.load(std::memory_order_relaxed))) key.clear();  // no HD version (or off): the original shows
  const auto now = std::chrono::steady_clock::now();
  {
    std::lock_guard l(mutex_);
    if (key != want_) {
      report_end_locked(); want_ = key; ready_.clear();
#if !defined(__ANDROID__)
      if (key.empty()) std::vector<Decoded>().swap(spare_);   // 2.4: no movie: the deeper desktop buffer's memory is not kept idle
#endif
    }
    else if (!key.empty() && rep_.last >= 0 && frame < rep_.last) report_end_locked();   // the game went back (a replay): one line per play
    if (!key.empty() && frame >= 0) {
      if (rep_.key.empty()) { rep_.key = key; rep_.first = rep_.last = frame; rep_.t_first = rep_.t_last = now; rep_.first_hd = -1; }
      else if (frame > rep_.last) { rep_.last = frame; rep_.t_last = now; }
    }
    want_frame_ = key.empty() ? -1 : frame;
    showing_ = !key.empty();
  }
  cv_.notify_all();
}

void MoviePlayer::prepare(const char* name) {
  std::string key = name ? lower(name) : std::string();
  if (key.empty() || !by_name_.count(key) || !enabled_.load(std::memory_order_relaxed)) return;
  {
    std::lock_guard l(mutex_);
    if (key == want_) return;   // already prepared or playing
    report_end_locked(); want_ = key; ready_.clear(); want_frame_ = 0; showing_ = false;
    rep_wait_key_ = key; rep_prepared_ = std::chrono::steady_clock::now(); rep_first_out_ms_ = -1;   // 2.2: start timing (the "[movies] start" line)
  }
  cv_.notify_all();
}

bool MoviePlayer::current(Planes* out) {
  std::lock_guard l(mutex_);
  if (want_.empty() || !showing_ || mc_off_.load(std::memory_order_relaxed)) {
    shown_movie_.clear(); shown_.frame = -1;
#if !defined(__ANDROID__)
    if (want_.empty()) std::vector<std::uint8_t>().swap(shown_.yuv);   // 2.4 desktop: the last picture handed over is no longer in use (valid until this call)
#endif
    return false;
  }
  // 2.2 MOVIE diagnosis: movie frames the game moved past between two presents were never on screen at all (neither HD nor the original)
  if (rep_.key == want_ && want_frame_ != rep_.last_seen) { if (rep_.last_seen >= 0 && want_frame_ > rep_.last_seen + 1) rep_.unpresented += unsigned(want_frame_ - rep_.last_seen - 1); rep_.last_seen = want_frame_; }
  // newest decoded frame at or before the game's frame; older ones go back to the decoder
  bool took = false;
  while (!ready_.empty() && ready_.front().frame <= want_frame_) {
    if (shown_.frame >= 0) spare_.push_back(std::move(shown_));
    shown_ = std::move(ready_.front()); ready_.pop_front(); took = true;
  }
  if (took) { shown_movie_ = want_; cv_.notify_all(); }
  if (shown_movie_ != want_ || shown_.frame < 0 || want_frame_ - shown_.frame > 2) return false;  // not decoded yet
  const Entry& e = by_name_[want_];
  const std::size_t ysz = std::size_t(e.width) * e.height, csz = std::size_t((e.width + 1) / 2) * ((e.height + 1) / 2);
  if (shown_.yuv.size() < ysz + 2 * csz) return false;
  if (shown_.frame == want_frame_ && want_frame_ != rep_.last_hd && rep_.key == want_) { ++rep_.hd; rep_.last_hd = want_frame_; if (rep_.first_hd < 0) rep_.first_hd = want_frame_; }   // the exact HD frame is presented
  out->y = shown_.yuv.data(); out->u = out->y + ysz; out->v = out->u + csz;
  out->width = e.width; out->height = e.height; out->frame = shown_.frame;
  return true;
}

void MoviePlayer::report_end_locked() {
  if (rep_.key.empty() || rep_.first < 0) { rep_ = Report{}; return; }
  const auto it = by_name_.find(rep_.key);
  if (it != by_name_.end()) {
    const Entry& e = it->second;
    const std::uint32_t g = std::uint32_t(rep_.last - rep_.first + 1), h = std::min(rep_.hd, g);
    const double w = std::chrono::duration<double>(rep_.t_last - rep_.t_first).count();
    const double pct = w > 0 ? 100.0 * (double(g) * e.fps_den / e.fps_num) / w : 0.0;
    std::fprintf(stderr, "[movies] report %s: frames %u in %.3f s = %.1f%% of real time; HD %u shown, %u missed; decoder %s (%s)\n", e.name.c_str(), unsigned(g), w, pct,
                 unsigned(h), unsigned(g - h), decoder_name_.empty() ? "none" : decoder_name_.c_str(), decoder_hw_ ? "hardware" : "software");
    // 2.2 MOVIE: where the misses are (diagnosis line, not the gate's): at the start (before the first HD frame) or later; how early the movie
    // was prepared and when the decoder's first picture came, relative to the game's first movie frame; the CPU cost of packing a picture
    const unsigned at_start = rep_.first_hd < 0 ? g : unsigned(rep_.first_hd - rep_.first);
    const double prep = rep_wait_key_ == rep_.key ? std::chrono::duration<double, std::milli>(rep_prepared_ - rep_.t_first).count() : 0.0;
    std::fprintf(stderr, "[movies] start %s: prepared %+.0f ms, decoder's first picture %+.0f ms (from the game's first movie frame); missed at start %u, later %u (of all missed, %u were never presented by the display); pack %.2f ms a picture (max %.2f)\n",
                 e.name.c_str(), prep, rep_wait_key_ == rep_.key && rep_first_out_ms_ >= 0 ? prep + rep_first_out_ms_ : 0.0, at_start, unsigned(g - h) - std::min(unsigned(g - h), at_start), rep_.unpresented, rep_pack_ms_, rep_pack_max_);
  }
  rep_ = Report{};
}

void MoviePlayer::decode_main() {
#if defined(__ANDROID__)
  mc_warm_up();   // 2.2: calibration + warm decoders (movie_player.cpp, Android section)
#endif
  for (;;) {
    std::string key; Entry e;
    {
      std::unique_lock l(mutex_);
      cv_.wait(l, [&] { return stop_ || !want_.empty(); });
      if (stop_) return;
      key = want_; e = by_name_[key];
    }
    const bool done = decode_movie(e, key);  // true: reached the end (or failed) for this playback
    std::unique_lock l(mutex_);
    if (done) cv_.wait(l, [&] { return stop_ || want_ != key || want_frame_ < 0 || (ready_.empty() && shown_.frame > want_frame_ + 1); });
    if (stop_) return;
  }
}

// Decodes `key` from its first frame, keeping at most ahead_ converted frames ahead of the game. Returns true at the
// end of the file (or on an error), false when the game switched movie or went back (restart).
template <class Fill> int MoviePlayer::hand_over(int fr, const std::string& key, Fill&& fill) {
  Decoded d;
  {
    std::unique_lock l(mutex_);
    cv_.wait(l, [&] { return stop_ || want_ != key || want_frame_ < 0 || fr < want_frame_ || ready_.size() < ahead_; });
    if (stop_ || want_ != key || want_frame_ < 0) return 1;
    if (want_frame_ < fr - int(ahead_) - 30) return 2;   // the game went back
    if (fr < want_frame_ - 1) return 0;                   // behind the game: skip the conversion
    if (!spare_.empty()) { d = std::move(spare_.back()); spare_.pop_back(); }
  }
  d.frame = fr; fill(d);
  { std::lock_guard l(mutex_); if (want_ == key) ready_.push_back(std::move(d)); }
  cv_.notify_all();
  return 0;
}

#if defined(__ANDROID__)
// Software AV1 decode cost 78.8 ms on the RP5 and 151.5 ms on the RG Slide per
// 2560x1920 frame, HEVC on the hardware decoder 5.6 / 33.7 ms). The extractor reads the MP4 and the device's hardware decoder (MediaCodec's default
// for the track) decodes it; each picture is packed into the same I420 buffer the dav1d path makes and the GPU thread uploads and converts it as before.
// 2026-11-16, RP5 green noise (tools/movies/mc_probe.c on the RP5): its legacy OMX.qcom.video.decoder.hevc rendered into the image reader in the vendor
// format 0x7FA30C06 = HAL_PIXEL_FORMAT_YCbCr_420_SP_VENUS_UBWC, a COMPRESSED layout, while the AImage planes claimed linear NV12. So nothing is assumed:
//   CALIBRATION, once per session in the decoder thread at pack load: the first frames of one movie are decoded both ways, through an image reader
//     and through the decoder's own output buffers (asked for COLOR_FormatYUV420Flexible, read through the layout the decoder reports: MediaImage2
//     "image-data", else colour format 19 / 21 with stride / slice-height, cropped by "crop"). The reader is used only when its picture is BYTE-EQUAL
//     to the output buffers' one (the RG Slide: equal; the RP5: not; the reader saves the decoder's copy into linear buffers). A picture that is not
//     plausible either way (both chroma planes far below grey: a misread buffer) turns HD movies OFF for the session (the game's own movies show).
//   WARM DECODERS (the movie must be HD from its first frame; the game shows frame 0 about 5 fields after it opens the file, a cold decoder needed
//     60-185 ms for its first picture): one started decoder per picture size of the pack, kept for the session; a new movie = flush, its codec
//     configuration data (csd-0..2) queued again, its samples (first picture in 8-46 ms on the RP5 / Slide, mc_probe WARM). A warm decoder that gives
//     no picture in 1.5 s is replaced by a new one once.
namespace {
struct Mi2Plane { std::uint32_t offset; std::int32_t col_inc, row_inc; std::uint32_t h_sub, v_sub; };
struct Mi2 { std::uint32_t type, planes, width, height, bit_depth, bit_depth_allocated; Mi2Plane plane[4]; };   // MediaImage2 (media/hardware/VideoAPI.h)
// One picture's layout: Y, U, V start offsets from a base pointer, column step (1 planar, 2 semi-planar) and row step.
struct Layout { std::size_t off[3] = {0, 0, 0}; std::size_t col[3] = {1, 1, 1}, row[3] = {0, 0, 0}; };
unsigned chroma_mean(const std::uint8_t* p, std::size_t w, std::size_t h, std::size_t col, std::size_t row) {   // every 61st sample
  std::uint64_t s = 0, n = 0;
  for (std::size_t i = 0; i < w * h; i += 61) { s += p[(i / w) * row + (i % w) * col]; ++n; }
  return n ? unsigned(s / n) : 128u;
}
bool plausible(unsigned u, unsigned v) { return !(u < 48 && v < 48); }   // a misread buffer (zeros, compressed tiles) reads as deep green
// Packs one picture into Y | U | V (rows packed). Interleaved chroma (NV12 / NV21) is split 16 samples at a time.
void pack_i420(std::uint8_t* dst, const std::uint8_t* base, const Layout& L, std::size_t W, std::size_t H) {
  const std::size_t cw = (W + 1) / 2, ch = (H + 1) / 2, ysz = W * H;
  for (std::size_t y = 0; y < H; ++y) {
    const std::uint8_t* row = base + L.off[0] + y * L.row[0];
    if (L.col[0] == 1) std::memcpy(dst + y * W, row, W); else for (std::size_t x = 0; x < W; ++x) dst[y * W + x] = row[x * L.col[0]];
  }
  std::uint8_t* u = dst + ysz; std::uint8_t* v = u + cw * ch;
  const bool nv = L.col[1] == 2 && L.col[2] == 2 && L.row[1] == L.row[2] && (L.off[2] == L.off[1] + 1 || L.off[1] == L.off[2] + 1);
  if (nv) {
    const bool vu = L.off[1] > L.off[2]; const std::size_t first = std::min(L.off[1], L.off[2]);
    for (std::size_t y = 0; y < ch; ++y) {
      const std::uint8_t* row = base + first + y * L.row[1]; std::uint8_t* a = (vu ? v : u) + y * cw; std::uint8_t* b = (vu ? u : v) + y * cw;
      std::size_t x = 0;
#if defined(__aarch64__)
      for (; x + 16 <= cw; x += 16) { const uint8x16x2_t p = vld2q_u8(row + 2 * x); vst1q_u8(a + x, p.val[0]); vst1q_u8(b + x, p.val[1]); }
#endif
      for (; x < cw; ++x) { a[x] = row[2 * x]; b[x] = row[2 * x + 1]; }
    }
    return;
  }
  for (int k = 1; k < 3; ++k) {
    std::uint8_t* out = k == 1 ? u : v;
    for (std::size_t y = 0; y < ch; ++y) {
      const std::uint8_t* row = base + L.off[k] + y * L.row[k];
      if (L.col[k] == 1) std::memcpy(out + y * cw, row, cw); else for (std::size_t x = 0; x < cw; ++x) out[y * cw + x] = row[x * L.col[k]];
    }
  }
}
double ms_since(std::chrono::steady_clock::time_point t) { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count(); }
}  // namespace

// One decoder (warm or for the calibration): codec, optional image reader, the output buffers' layout.
struct MoviePlayer::McDec {
  std::uint32_t w = 0, h = 0; bool buffers = false;
  AMediaCodec* codec = nullptr; AImageReader* reader = nullptr; ANativeWindow* win = nullptr;
  Layout bl; bool bl_ok = false; std::size_t bl_need = 0; bool used = false;
  void close() { if (codec) { AMediaCodec_stop(codec); AMediaCodec_delete(codec); codec = nullptr; } if (reader) { AImageReader_delete(reader); reader = nullptr; win = nullptr; } used = false; bl_ok = false; }
  ~McDec() { close(); }
  // fmt: a track format of a movie of this size (its csd configures the decoder; each movie queues its own csd again)
  bool open(AMediaFormat* fmt, const char* mime, std::uint32_t W, std::uint32_t H, bool use_buffers) {
    close(); w = W; h = H; buffers = use_buffers;
    if (!buffers) { if (AImageReader_new(int32_t(W), int32_t(H), AIMAGE_FORMAT_YUV_420_888, 4, &reader) != AMEDIA_OK) return false; AImageReader_getWindow(reader, &win); }
    else AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_COLOR_FORMAT, 0x7F420888);   // COLOR_FormatYUV420Flexible: the decoder describes its layout
    codec = AMediaCodec_createDecoderByType(mime);
    if (!codec || AMediaCodec_configure(codec, fmt, win, nullptr, 0) != AMEDIA_OK || AMediaCodec_start(codec) != AMEDIA_OK) { close(); return false; }
    return true;
  }
  void read_layout(const char* file) {   // the output buffers' layout, from the decoder's output format
    AMediaFormat* of = AMediaCodec_getOutputFormat(codec); bl_ok = false; bl = Layout{}; bl_need = 0;
    if (!of) return;
    const std::size_t W = w, H = h, cw = (W + 1) / 2, ch = (H + 1) / 2;
    int32_t cl = 0, ct = 0, cr = 0, cb = 0; const bool crop = AMediaFormat_getRect(of, "crop", &cl, &ct, &cr, &cb);
    void* id = nullptr; size_t ids = 0;
    if (AMediaFormat_getBuffer(of, "image-data", &id, &ids) && id && ids >= sizeof(Mi2)) {
      Mi2 m; std::memcpy(&m, id, sizeof m);
      if (m.type == 1 && m.planes == 3 && m.bit_depth == 8 && m.plane[0].col_inc >= 1 && m.plane[1].h_sub == 2 && m.plane[1].v_sub == 2 && m.plane[2].h_sub == 2 && m.plane[2].v_sub == 2) {
        bl_ok = true; for (int k = 0; k < 3; ++k) { bl.off[k] = m.plane[k].offset; bl.col[k] = std::size_t(m.plane[k].col_inc); bl.row[k] = std::size_t(m.plane[k].row_inc); }
      }
    }
    int32_t cf = 0, stride = 0, slice = 0;
    if (!bl_ok && AMediaFormat_getInt32(of, AMEDIAFORMAT_KEY_COLOR_FORMAT, &cf) && (cf == 19 || cf == 21)) {
      if (!AMediaFormat_getInt32(of, "stride", &stride) || stride < int32_t(W)) stride = int32_t(W);
      if (!AMediaFormat_getInt32(of, "slice-height", &slice) || slice < int32_t(H)) slice = int32_t(H);
      const std::size_t s = std::size_t(stride), sh = std::size_t(slice);
      bl.row[0] = s; bl.off[1] = s * sh; bl_ok = true;
      if (cf == 21) { bl.col[1] = bl.col[2] = 2; bl.row[1] = bl.row[2] = s; bl.off[2] = bl.off[1] + 1; }   // NV12
      else { bl.row[1] = bl.row[2] = s / 2; bl.off[2] = bl.off[1] + (s / 2) * (sh / 2); }                // I420
    }
    if (bl_ok && crop) { bl.off[0] += std::size_t(ct) * bl.row[0] + std::size_t(cl) * bl.col[0]; for (int k = 1; k < 3; ++k) bl.off[k] += std::size_t(ct / 2) * bl.row[k] + std::size_t(cl / 2) * bl.col[k]; }
    if (bl_ok) { bl_need = bl.off[0] + (H - 1) * bl.row[0] + (W - 1) * bl.col[0] + 1; for (int k = 1; k < 3; ++k) bl_need = std::max(bl_need, bl.off[k] + (ch - 1) * bl.row[k] + (cw - 1) * bl.col[k] + 1); }
    std::fprintf(stderr, "[movies] %s: output buffers %s (%s, crop %d,%d)\n", file, bl_ok ? "readable" : "NOT readable", id ? "image-data" : "colour format", int(cl), int(ct));
    AMediaFormat_delete(of);
  }
};

// A movie file opened for decoding: extractor + its video track format.
struct MoviePlayer::McFile {
  int fd = -1; AMediaExtractor* ex = nullptr; AMediaFormat* fmt = nullptr; const char* mime = nullptr;
  bool open(const std::string& path) {
    fd = ::open(path.c_str(), O_RDONLY); if (fd < 0) return false;
    struct stat st{}; ::fstat(fd, &st); ex = AMediaExtractor_new();
    if (AMediaExtractor_setDataSourceFd(ex, fd, 0, st.st_size) != AMEDIA_OK) return false;
    for (size_t i = 0; i < AMediaExtractor_getTrackCount(ex); ++i) {
      AMediaFormat* f = AMediaExtractor_getTrackFormat(ex, i); const char* m = nullptr;
      if (AMediaFormat_getString(f, AMEDIAFORMAT_KEY_MIME, &m) && !std::strncmp(m, "video/", 6)) { AMediaExtractor_selectTrack(ex, i); fmt = f; mime = m; return true; }
      AMediaFormat_delete(f);
    }
    return false;
  }
  ~McFile() { if (fmt) AMediaFormat_delete(fmt); if (ex) AMediaExtractor_delete(ex); if (fd >= 0) ::close(fd); }
};

// Feeds `f` from its start into `d` (flushed first when it ran before) and calls take(frame, base, layout) for each picture in order:
// take returns 0 = go on, anything else = stop with that code. Returns 0 at the end of the file, take's code, 4 = no picture came (warm decoder dead),
// 5 = not readable (buffers: no layout / buffer too small).
template <class Take> int MoviePlayer::mc_feed(McDec& d, McFile& f, const char* file, const std::string* key, Take&& take) {
  const auto t_feed = std::chrono::steady_clock::now(); const bool warm = d.used; bool first_out = true;
  if (d.used) {
    AMediaCodec_flush(d.codec);
    if (d.reader) { AImage* old = nullptr; while (AImageReader_acquireNextImage(d.reader, &old) == AMEDIA_OK && old) { AImage_delete(old); old = nullptr; } }
  }
  d.used = true;
  bool in_done = false; int next = 0; auto t_last = std::chrono::steady_clock::now();
  std::vector<std::pair<void*, size_t>> csd;   // this movie's codec configuration (HEVC: csd-0 = VPS/SPS/PPS), queued first
  for (const char* k : {"csd-0", "csd-1", "csd-2"}) { void* p = nullptr; size_t n = 0; if (AMediaFormat_getBuffer(f.fmt, k, &p, &n) && p && n) csd.emplace_back(p, n); }
  std::size_t csd_i = 0;
  for (;;) {
    // every free input buffer is filled at once (the Pixel's c2.exynos takes several coded frames before its first picture; one input per
    // loop turn, with an output wait in between, added up to 40-98 ms at a movie start)
    for (int burst = 0; !in_done; ++burst) {
      const ssize_t ib = AMediaCodec_dequeueInputBuffer(d.codec, burst ? 0 : 2000);
      if (ib < 0) break;
      size_t cap = 0; uint8_t* buf = AMediaCodec_getInputBuffer(d.codec, size_t(ib), &cap);
      if (csd_i < csd.size()) { const size_t n = std::min(cap, csd[csd_i].second); std::memcpy(buf, csd[csd_i].first, n); AMediaCodec_queueInputBuffer(d.codec, size_t(ib), 0, n, 0, AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG); ++csd_i; }
      else {
        const ssize_t n = AMediaExtractor_readSampleData(f.ex, buf, cap);
        if (n < 0) { AMediaCodec_queueInputBuffer(d.codec, size_t(ib), 0, 0, 0, AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM); in_done = true; }
        else { AMediaCodec_queueInputBuffer(d.codec, size_t(ib), 0, size_t(n), uint64_t(AMediaExtractor_getSampleTime(f.ex)), 0); AMediaExtractor_advance(f.ex); }
      }
    }
    AMediaCodecBufferInfo info{};
    const ssize_t ob = AMediaCodec_dequeueOutputBuffer(d.codec, &info, 2000);
    if (ob == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) { if (d.buffers) d.read_layout(file); continue; }
    if (ob < 0) {
      if (ms_since(t_last) > 1500) return 4;   // nothing for 1.5 s: this decoder is stuck
      { std::lock_guard l(mutex_); if (stop_ || (key && (want_ != *key || want_frame_ < 0))) return 1; }
      continue;
    }
    t_last = std::chrono::steady_clock::now();
    if (first_out && key) { first_out = false; std::fprintf(stderr, "[movies] %s: %s start, first picture out of the decoder %.1f ms after the feed began\n", file, warm ? "warm" : "cold", ms_since(t_feed)); }
    const bool last = (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0, frame = info.size > 0 || !last;
    int r = 0;
    if (d.buffers) {
      if (frame) {
        if (!d.bl_ok) d.read_layout(file);
        size_t cap = 0; const uint8_t* b = AMediaCodec_getOutputBuffer(d.codec, size_t(ob), &cap);
        if (!d.bl_ok || !b || std::size_t(info.offset) + d.bl_need > cap) r = 5; else r = take(next++, b + info.offset, d.bl);
      }
      AMediaCodec_releaseOutputBuffer(d.codec, size_t(ob), false);
    } else {
      AMediaCodec_releaseOutputBuffer(d.codec, size_t(ob), frame);   // render = true: the picture goes to the image reader
      if (frame) {
        AImage* img = nullptr;   // it arrives in the reader a moment after the release
        for (int tries = 0; tries < 400; ++tries) { if (AImageReader_acquireNextImage(d.reader, &img) == AMEDIA_OK && img) break; img = nullptr; std::this_thread::sleep_for(std::chrono::microseconds(500)); }
        if (img) {
          uint8_t* data[3]; int len[3], rs[3], ps[3] = {1, 1, 1};
          for (int k = 0; k < 3; ++k) { AImage_getPlaneData(img, k, &data[k], &len[k]); AImage_getPlaneRowStride(img, k, &rs[k]); if (k) AImage_getPlanePixelStride(img, k, &ps[k]); }
          const uint8_t* base = std::min({data[0], data[1], data[2]}); Layout L;
          for (int k = 0; k < 3; ++k) { L.off[k] = std::size_t(data[k] - base); L.row[k] = std::size_t(rs[k]); L.col[k] = std::size_t(ps[k]); }
          r = take(next++, base, L);
          AImage_delete(img);
        }
      }
    }
    if (r) return r;
    t_last = std::chrono::steady_clock::now();   // take may have waited for the game (a pause, a menu): that is not a stuck decoder
    if (last) return 0;
  }
}

// Calibration (see above): decodes frame 2 of `e` both ways; 0 = image reader, 1 = output buffers, 2 = off.
int MoviePlayer::mc_calibrate(const Entry& e) {
  const std::size_t W = e.width, H = e.height, bytes = W * H + 2 * ((W + 1) / 2) * ((H + 1) / 2);
  std::vector<std::uint8_t> pic[2]; bool ok[2] = {false, false}; std::string name[2];
  for (int way = 0; way < 2; ++way) {
    McFile f; McDec d;
    if (!f.open(dir_ + "/" + e.file) || !d.open(f.fmt, f.mime, e.width, e.height, way == 1)) { std::fprintf(stderr, "[movies] calibration: %s through the %s: no decoder\n", e.file.c_str(), way ? "output buffers" : "image reader"); continue; }
    { char* nm = nullptr; AMediaCodec_getName(d.codec, &nm); name[way] = nm ? nm : "?"; if (nm) AMediaCodec_releaseName(d.codec, nm); }
    const auto t0 = std::chrono::steady_clock::now();
    const int r = mc_feed(d, f, e.file.c_str(), nullptr, [&](int fr, const std::uint8_t* base, const Layout& L) -> int {
      if (fr < 2) return 0;
      pic[way].resize(bytes); pack_i420(pic[way].data(), base, L, W, H); return 9; });
    const std::size_t cw = (W + 1) / 2, ch = (H + 1) / 2;
    if (r == 9) { const unsigned mu = chroma_mean(pic[way].data() + W * H, cw, ch, 1, cw), mv = chroma_mean(pic[way].data() + W * H + cw * ch, cw, ch, 1, cw); ok[way] = plausible(mu, mv);
      std::fprintf(stderr, "[movies] calibration: %s on %s through the %s: frame 2 in %.0f ms, chroma means %u / %u%s\n", e.file.c_str(), name[way].c_str(), way ? "output buffers" : "image reader", ms_since(t0), mu, mv, ok[way] ? "" : " (NOT plausible)"); }
    else std::fprintf(stderr, "[movies] calibration: %s through the %s: no picture (%d)\n", e.file.c_str(), way ? "output buffers" : "image reader", r);
  }
  if (ok[0] && ok[1] && pic[0] == pic[1]) { std::fprintf(stderr, "[movies] calibration: the image reader's picture is byte-equal to the output buffers': image reader\n"); return 0; }
  if (ok[1]) { std::fprintf(stderr, "[movies] calibration: the image reader's picture %s: output buffers\n", ok[0] ? "differs from the output buffers'" : "is not usable"); return 1; }
  std::fprintf(stderr, "[movies] HD movies OFF for this session: no readable picture from this device's decoder (%s); the game's own movies show\n", name[1].empty() ? "none" : name[1].c_str());
  return 2;
}

bool MoviePlayer::decode_movie_mediacodec(const Entry& e, const std::string& key) {
  if (mc_mode_ == 2) return true;
  McDec* d = nullptr;
  for (McDec* x : mc_decs_) if (x->w == e.width && x->h == e.height) d = x;
  McFile f;
  if (!f.open(dir_ + "/" + e.file)) { std::fprintf(stderr, "[movies] %s: not a readable MP4\n", e.file.c_str()); return true; }
  const bool buffers = mc_mode_ == 1;
  if (!d || !d->codec) {
    if (!d) { d = new McDec(); mc_decs_.push_back(d); }
    if (!d->open(f.fmt, f.mime, e.width, e.height, buffers)) { std::fprintf(stderr, "[movies] %s: no decoder for %s %ux%u\n", e.file.c_str(), f.mime, unsigned(e.width), unsigned(e.height)); return true; }
  }
  { char* nm = nullptr; AMediaCodec_getName(d->codec, &nm);
    // software decoders are Android's own codec2 / OMX ones (c2.android.*, OMX.google.*) or a vendor name marked .sw; every other component is the SoC's
    const std::string n = lower(nm ? nm : "");
    std::lock_guard l(mutex_); decoder_name_ = nm ? nm : "?"; decoder_hw_ = !n.empty() && n.rfind("c2.android.", 0) != 0 && n.rfind("omx.google.", 0) != 0 && n.find(".sw.") == std::string::npos && n.find("ffmpeg") == std::string::npos;
    if (nm) AMediaCodec_releaseName(d->codec, nm); }
  const std::size_t W = e.width, H = e.height, bytes = W * H + 2 * ((W + 1) / 2) * ((H + 1) / 2);
  const auto t0 = std::chrono::steady_clock::now(); double pack_ms = 0, pack_max = 0; unsigned packs = 0; bool first = true;
  auto take = [&](int fr, const std::uint8_t* base, const Layout& L) -> int {
    if (first) { first = false; std::lock_guard l(mutex_); if (rep_wait_key_ == key) rep_first_out_ms_ = ms_since(t0); }
    return hand_over(fr, key, [&](Decoded& dd) { const auto tp = std::chrono::steady_clock::now(); dd.yuv.resize(bytes); pack_i420(dd.yuv.data(), base, L, W, H);
      const double ms = ms_since(tp); pack_ms += ms; pack_max = std::max(pack_max, ms); ++packs; });
  };
  int r = mc_feed(*d, f, e.file.c_str(), &key, take);
  if (r == 4 && first) {   // the warm decoder gave nothing: a new one, once
    std::fprintf(stderr, "[movies] %s: the warm decoder gave no picture in 1.5 s: a new decoder\n", e.file.c_str());
    McFile f2; if (f2.open(dir_ + "/" + e.file) && d->open(f2.fmt, f2.mime, e.width, e.height, buffers)) r = mc_feed(*d, f2, e.file.c_str(), &key, take);
  }
  if (packs) { std::lock_guard l(mutex_); rep_pack_ms_ = pack_ms / packs; rep_pack_max_ = pack_max; }
  if (r == 5 || r == 4) { std::fprintf(stderr, "[movies] %s: decoder failed (%d)\n", e.file.c_str(), r); return true; }
  return r == 0;
}

void MoviePlayer::mc_close_all() { for (McDec* d : mc_decs_) delete d; mc_decs_.clear(); }

void MoviePlayer::mc_warm_up() {   // decoder thread, at pack load: calibration, then one started decoder per picture size
  std::vector<const Entry*> mp4;
  for (const auto& kv : by_name_) if (kv.second.file.size() > 4 && lower(kv.second.file.substr(kv.second.file.size() - 4)) == ".mp4") mp4.push_back(&kv.second);
  if (mp4.empty()) return;
  std::sort(mp4.begin(), mp4.end(), [](const Entry* a, const Entry* b) { return a->file < b->file; });
  const auto t0 = std::chrono::steady_clock::now();
  mc_mode_ = mc_calibrate(*mp4.front());
  if (mc_mode_ == 2) { mc_off_.store(true); return; }
  for (const Entry* e : mp4) {
    bool have = false; for (McDec* x : mc_decs_) have |= x->w == e->width && x->h == e->height;
    if (have) continue;
    McFile f; if (!f.open(dir_ + "/" + e->file)) continue;
    McDec* d = new McDec();
    if (!d->open(f.fmt, f.mime, e->width, e->height, mc_mode_ == 1)) { delete d; continue; }
    // primed: three pictures decoded and dropped, so the decoder's buffers exist before the first movie (the Pixel's first warm start took
    // 90-110 ms without it, later ones 50 ms)
    const int pr = mc_feed(*d, f, e->file.c_str(), nullptr, [](int fr, const std::uint8_t*, const Layout&) -> int { return fr >= 2 ? 9 : 0; });
    if (pr != 9) std::fprintf(stderr, "[movies] warm decoder %ux%u: priming gave no picture (%d)\n", unsigned(e->width), unsigned(e->height), pr);
    mc_decs_.push_back(d);
  }
  std::fprintf(stderr, "[movies] %zu warm decoder(s) through the %s, ready in %.0f ms\n", mc_decs_.size(), mc_mode_ ? "output buffers" : "image reader", ms_since(t0));
}
#endif

bool MoviePlayer::decode_movie(const Entry& e, const std::string& key) {
#if defined(__ANDROID__)
  if (e.file.size() > 4 && lower(e.file.substr(e.file.size() - 4)) == ".mp4") return decode_movie_mediacodec(e, key);   // 2.2: HEVC packs
#endif
  FILE* f = std::fopen((dir_ + "/" + e.file).c_str(), "rb");
  if (!f) { std::fprintf(stderr, "[movies] cannot open %s\n", e.file.c_str()); return true; }
  std::uint8_t hdr[32];
  if (std::fread(hdr, 1, 32, f) != 32 || std::memcmp(hdr, "DKIF", 4) != 0) { std::fclose(f); return true; }
  std::fseek(f, long(hdr[6] | hdr[7] << 8), SEEK_SET);  // header size
  // 2.4: depth and decoder threads from the machine instead of fixed (was kAhead = 3 frames, 4 threads, frame delay 2).
  // ahead: ~1 s of frames (kDesktopAheadFrames) within kDesktopAheadBytes (2048x1792: 5.5 MB a frame, 30 frames = 165 MB), at least kAhead.
  // threads: half the logical cores, 4..8, frame delay 4 ( VOL10_02 on the laptop: nt 4 / fd 2 215 fps, nt 6 / fd 4 255 fps with the
  // fastest first frames, nt 8 / fd 8 309 fps but a slower second frame; the encoder's 4-frame mini-GOPs come out in bursts).
  // Measurement overrides in dev / test renderers only: NIMBUS_MOVIE_AHEAD (still within kDesktopAheadBytes),
  // NIMBUS_MOVIE_THREADS, NIMBUS_MOVIE_FRAME_DELAY. Android's optional AV1 path keeps the 2.2 settings (4 threads, frame delay 2, kAhead).
  const std::size_t bytes = std::size_t(e.width) * e.height + 2 * std::size_t((e.width + 1) / 2) * ((e.height + 1) / 2);
#if defined(__ANDROID__)
  const long threads = 4, delay = 2, ahead = long(kAhead);
#else
  auto env_int = [](const char* v, long lo, long hi, long dflt) { const long n = v && *v ? std::strtol(v, nullptr, 10) : dflt; return std::clamp(n, lo, hi); };
  const long hw = long(std::thread::hardware_concurrency());
  const long threads = env_int(NIMBUS_DEVENV("NIMBUS_MOVIE_THREADS"), 1, 16, std::clamp(hw / 2, 4L, 8L));
  const long delay = env_int(NIMBUS_DEVENV("NIMBUS_MOVIE_FRAME_DELAY"), 1, 8, 4);
  const long cap = std::max(long(std::min(bytes ? kDesktopAheadBytes / bytes : kAhead, kDesktopAheadFrames)), long(kAhead));
  const long ahead = env_int(NIMBUS_DEVENV("NIMBUS_MOVIE_AHEAD"), 1, cap, cap);
#endif
  {
    std::lock_guard l(mutex_); decoder_name_ = "dav1d"; decoder_hw_ = false; ahead_ = std::size_t(ahead);
  }
  std::fprintf(stderr, "[movies] %s: dav1d threads %ld, frame delay %ld, ahead %ld frames (%.0f MB)\n", e.name.c_str(), threads, delay, ahead, double(ahead) * double(bytes) / 1048576.0);
  Dav1dSettings s; dav1d_default_settings(&s); s.n_threads = int(threads); s.max_frame_delay = int(delay);
  Dav1dContext* c = nullptr;
  if (dav1d_open(&c, &s) != 0) { std::fclose(f); return true; }
  int next = 0; bool restart = false, eof = false;
  auto take_pictures = [&]() -> bool {  // false: stop (switch / restart)
    for (;;) {
      Dav1dPicture pic{};
      const int r = dav1d_get_picture(c, &pic);
      if (r < 0) return true;  // EAGAIN: needs data
      const int fr = next++;
      Decoded d;
      {
        std::unique_lock l(mutex_);
        cv_.wait(l, [&] { return stop_ || want_ != key || want_frame_ < 0 || fr < want_frame_ || ready_.size() < ahead_; });
        if (stop_ || want_ != key || want_frame_ < 0) { dav1d_picture_unref(&pic); return false; }
        if (want_frame_ < fr - int(ahead_) - 30) { restart = true; dav1d_picture_unref(&pic); return false; }  // the game went back
        if (fr < want_frame_ - 1) { dav1d_picture_unref(&pic); continue; }  // behind the game: skip the conversion
        if (!spare_.empty()) { d = std::move(spare_.back()); spare_.pop_back(); }
      }
      d.frame = fr; d.yuv.resize(bytes);
      if (std::uint32_t(pic.p.w) == e.width && std::uint32_t(pic.p.h) == e.height && pic.p.layout == DAV1D_PIXEL_LAYOUT_I420 && pic.p.bpc == 8)
        copy_planes(pic, d.yuv.data());
      dav1d_picture_unref(&pic);
      { std::lock_guard l(mutex_); if (want_ == key) ready_.push_back(std::move(d)); }
      cv_.notify_all();
    }
  };
  while (!eof) {
    std::uint8_t fh[12];
    if (std::fread(fh, 1, 12, f) != 12) { eof = true; break; }
    const std::uint32_t size = le32(fh);
    Dav1dData data{};
    std::uint8_t* p = dav1d_data_create(&data, size);
    if (!p || std::fread(p, 1, size, f) != size) { dav1d_data_unref(&data); eof = true; break; }
    while (data.sz > 0) {
      const int r = dav1d_send_data(c, &data);
      if (r < 0 && r != DAV1D_ERR(EAGAIN)) { dav1d_data_unref(&data); eof = true; break; }
      if (!take_pictures()) { dav1d_data_unref(&data); goto out; }
    }
  }
  take_pictures();  // the frames still in flight (no more data: dav1d returns them, then EAGAIN)
out:
  dav1d_close(&c);
  std::fclose(f);
  return !restart && eof;
}

}  // namespace nimbus::sagas
