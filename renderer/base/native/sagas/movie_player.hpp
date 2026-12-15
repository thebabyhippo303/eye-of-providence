// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// HD movie replacement. A pack folder (manifest.json "nimbus.movies.v1" + movies/<path>.ivf, AV1 8-bit 4:2:0
// BT.709 limited. Android expects movies/<path>.mp4, HEVC 8-bit 4:2:0, decoded by the
// device's HARDWARE decoder through MediaCodec) holds an upscaled copy of each game movie with the same frame numbering. The host reports which
// movie frame the game is on (sagas_gx_movie_frame); a decoder thread runs dav1d through the movie in order a few
// frames ahead and keeps the Y/U/V planes; the GPU thread uploads the planes of the frame matching the game and
// converts them to RGBA in a shader (on the CPU the conversion cost ~21 ms a 2560x1920 frame, more than decoding:
// slower machines fell behind and kept showing the original), then presents it in place of the game's picture.
// The game keeps playing its own movie underneath (timing, sound, skipping).
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace nimbus::sagas {

class MoviePlayer {
public:
  ~MoviePlayer();
  // Pack folder (manifest.json inside). Returns the number of movies listed; 0 = no pack.
  std::size_t load_pack(const std::string& dir);
  // Host, any thread: the game shows `frame` (0-based) of the disc movie `name` ("ch01_1.bik", "RRS2_OP.pmf", "OPENING.PSS"); name NULL = no movie.
  // Matched against the manifest entry names' basenames, case-insensitive; an entry name without an extension stands for <name>.bik (Sagas).
  void set_frame(const char* name, int frame);
  // Host, any thread, optional: the game is about to play the disc movie `name` (its file was opened / first read). The decoder starts on the
  // first frames now, so the HD picture is ready when the game shows frame 0 (without it the first frames show the original while the decoder
  // starts: about 7 frames on a desktop). Nothing is shown until set_frame names the movie. An unknown name (no HD version) or the player off: nothing.
  void prepare(const char* name);
  // A decoded frame: 8-bit Y (width x height) and U, V (width/2 x height/2), rows packed.
  struct Planes { const std::uint8_t *y = nullptr, *u = nullptr, *v = nullptr; std::uint32_t width = 0, height = 0; int frame = -1; };
  // GPU thread, once per present: the frame to show now (false = none / not decoded yet). Valid until the next call.
  bool current(Planes* out);
  std::size_t movies() const { return by_name_.size(); }
  // Any thread: no movie is named (neither playing nor prepared). 2.4: a PS2 host's prepare then goes to the player at once (ps2_graphics_hooks.hpp).
  bool idle() { std::lock_guard l(mutex_); return want_.empty(); }
  // Off: the game's own movie shows (nothing is decoded). Any thread; applies from the next set_frame.
  void set_enabled(bool on) { enabled_.store(on, std::memory_order_relaxed); }

private:
  struct Entry { std::string name, file; std::uint32_t frames = 0, width = 0, height = 0, fps_num = 30000, fps_den = 1001; };
  // 2.2 MOVIE (gate shape 2026-11-16 02:55): one product line per finished movie (not profiling: one line per movie,
  // release builds too): "[movies] report <name>: frames <G> in <W> s = <P>% of real time; HD <H> shown, <M> missed; decoder <name> (hardware|software)".
  // G = movie frames the game showed (first .. last reported frame), W = wall time between the first and the last of them, P = 100 x (G x fps_den / fps_num) / W;
  // H = of those frames, the ones the GPU thread presented with the exact HD frame; M = G - H. All under mutex_.
  struct Report { std::string key; int first = -1, last = -1, last_hd = -1, first_hd = -1, last_seen = -1; unsigned unpresented = 0; std::uint32_t hd = 0; std::chrono::steady_clock::time_point t_first, t_last; };
  void report_end_locked();   // prints the line for rep_ (when a movie was on) and clears it
  Report rep_;
  std::string decoder_name_;  // the decoder that runs the current movie ("dav1d", or MediaCodec's component name)
  bool decoder_hw_ = false;
  struct Decoded { int frame = -1; std::vector<std::uint8_t> yuv; };  // Y then U then V, rows packed
  void decode_main();
  bool decode_movie(const Entry& e, const std::string& key);
  bool decode_movie_mediacodec(const Entry& e, const std::string& key);   // Android: an .mp4 (HEVC) movie through MediaCodec
  // 2.2 (RP5 green noise, movie_player.cpp Android section): calibration at pack load, warm decoders, the misses' timing
  std::string rep_wait_key_; std::chrono::steady_clock::time_point rep_prepared_{}; double rep_first_out_ms_ = -1, rep_pack_ms_ = 0, rep_pack_max_ = 0;
  std::atomic<bool> mc_off_{false};   // no readable picture from this device's decoder: HD movies off for the session
#if defined(__ANDROID__)
  struct McDec;
  int mc_mode_ = -1;                  // 0 image reader, 1 output buffers, 2 off (decided by mc_calibrate)
  std::vector<McDec*> mc_decs_;      // warm decoders, one per picture size (owned: deleted in ~MoviePlayer, movie_player.cpp)
  void mc_warm_up();
  void mc_close_all();
  int mc_calibrate(const Entry& e);
  struct McFile;
  template <class Take> int mc_feed(McDec& d, McFile& f, const char* file, const std::string* key, Take&& take);
#endif
  // the shared hand-over of one decoded frame (both decoders): waits while ahead_ frames are ready, skips frames behind the game.
  // 0 = keep going, 1 = stop (switch / end), 2 = the game went back (restart). *d is filled by fill(d) only when the frame is kept.
  template <class Fill> int hand_over(int fr, const std::string& key, Fill&& fill);
  std::string dir_;
  std::unordered_map<std::string, Entry> by_name_;  // disc basename ("ch01_1.bik") -> entry
  std::mutex mutex_; std::condition_variable cv_;
  std::string want_;          // movie the game is playing ("" = none)
  int want_frame_ = -1;
  std::deque<Decoded> ready_; // decoded frames of want_, in order (at most ahead_)
  std::vector<Decoded> spare_;
  Decoded shown_;             // the frame handed to the GPU thread last
  std::string shown_movie_;
  bool stop_ = false;
  bool showing_ = false;      // want_ was named by set_frame (false while only prepared)
  std::atomic<bool> enabled_{true};
  std::thread worker_;
  static constexpr std::size_t kAhead = 3;
  // On desktops the decoder can buffer roughly a second of converted frames within
  // kDesktopAheadBytes, so a stretch of costly frames (VOL10_02.PSS frames 360..479, up to ~1 MB each) is absorbed by the frames decoded ahead of it;
  // Android keeps kAhead (its packs are decoded in hardware, and memory is short). Set per movie by the decoder thread (decode_movie), under mutex_.
  std::size_t ahead_ = kAhead;
  static constexpr std::size_t kDesktopAheadFrames = 30;
  static constexpr std::size_t kDesktopAheadBytes = std::size_t(192) << 20;
};

}  // namespace nimbus::sagas
