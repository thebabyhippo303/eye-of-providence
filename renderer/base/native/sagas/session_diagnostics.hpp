// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Session diagnostics (dev builds): a constant, low-cost recording of how the game runs while someone plays, written
// as one JSON report per session for tuning the next CPU core and the renderer.
//
// Cost: one timestamp per presented frame (into a small per-second buffer) and one sample per second; the file is
// rewritten every 60 s (a few hundred KB after hours of play) so it survives a crash. Nothing runs when disabled.
//
// Report (schema nimbus.session-diagnostics.v1): build versions, system (CPU, GPU + driver, RAM, OS, display),
// settings, one sample per second (speed, game FPS, present rate, headroom, CPU/GX/GPU thread loads, frame time
// p50/p99/max, texture uploads, mid-game shader compiles, memory, host CPU-thread busy / GPU-wait / idle-skip shares,
// scene), events (hitches over 50 ms, slowdowns under 95% speed with the limiting thread, scene changes, look and
// resolution changes, state loads), and a summary with the scenes ranked by their lowest headroom.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace nimbus::sagas {

struct DiagHost {  // copy of the host's SagasHostStats (live_io.h), kept here so this header stands alone
  double emu_seconds = 0, speed = 0, cpu_busy = -1, gpu_wait = -1, idle_skip = -1;
  std::uint64_t field = 0; int rec_segment = 0;  // where this is in the gameplay recording (replay up to it)
  std::string scene;
};

class SessionDiagnostics {
public:
  struct Sample {
    double t, speed, fps, present_hz, max, cpu, gx, gpu, ft_p50, ft_p99, ft_max;
    double host_cpu, host_gpu_wait, host_idle;
    double gpu_busy_ms;  // GPU busy time in this second (SAGAS_GPU_PROF timing on), -1 when not measured
    std::uint32_t frames, tex_uploads, shader_compiles, scale;
    std::uint64_t rss_mb, tex_mb;
    bool menu, paused;
    int scene;  // index into scenes_
  };
  struct Event { double t; std::string kind, detail; };

  bool enabled() const { return enabled_; }
  const std::string& path() const { return path_; }

  // dir: report folder (created); header: ready-made JSON object members for "build", "system" and "settings".
  void begin(const std::string& dir, const std::string& build_json, const std::string& system_json, const std::string& settings_json) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    char name[64];
    const std::time_t now = std::time(nullptr);
    std::strftime(name, sizeof name, "session-%Y%m%d-%H%M%S.json", std::localtime(&now));
    path_ = (std::filesystem::path(dir) / name).string();
    started_utc_ = utc();
    build_ = build_json; system_ = system_json; settings_ = settings_json;
    start_ = last_flush_ = std::chrono::steady_clock::now();
    enabled_ = true;
    prune(dir, 20);
  }

  // Every presented frame (cheap: one timestamp).
  void frame() {
    if (!enabled_) return;
    const auto now = std::chrono::steady_clock::now();
    if (have_last_) {
      const double ms = std::chrono::duration<double, std::milli>(now - last_frame_).count();
      if (frame_ms_.size() < 4096) frame_ms_.push_back(float(ms));
      if (ms > 50 && !suppress_) pending_hitches_.push_back({now_s(), ms});
    }
    last_frame_ = now; have_last_ = true;
  }
  // Pauses, menus and loads produce long gaps that are not hitches: frame timing restarts after them.
  void gap() { have_last_ = false; }
  void set_suppress(bool on) { suppress_ = on; if (on) have_last_ = false; }

  void host(const DiagHost& h) {
    host_ = h;
    if (!enabled_) return;
    if (!h.scene.empty() && (scene_names_.empty() || h.scene != scene_names_[cur_scene_])) {
      auto it = std::find(scene_names_.begin(), scene_names_.end(), h.scene);
      cur_scene_ = int(it == scene_names_.end() ? (scene_names_.push_back(h.scene), scene_names_.size() - 1) : it - scene_names_.begin());
      event("scene", h.scene);
    }
  }

  void event(const std::string& kind, const std::string& detail) {
    if (enabled_ && events_.size() < 20000) events_.push_back({now_s(), kind, detail});
  }

  // Once per second.
  // gpu_busy_ms: GPU busy ms in the last second when the GPU profiler times frames, else -1.
  void sample(double speed, double fps, double present_hz, double max, double cpu, double gx, double gpu, bool menu, bool paused,
              std::uint32_t tex_uploads, std::uint32_t shader_compiles, std::uint32_t scale, std::uint64_t tex_bytes,
              double gpu_busy_ms = -1.0) {
    if (!enabled_) return;
    Sample s{};
    s.t = now_s(); s.speed = speed; s.fps = fps; s.present_hz = present_hz; s.max = max; s.cpu = cpu; s.gx = gx; s.gpu = gpu;
    std::vector<float> ft = std::move(frame_ms_); frame_ms_.clear();
    s.frames = std::uint32_t(ft.size());
    if (!ft.empty()) {
      std::sort(ft.begin(), ft.end());
      s.ft_p50 = ft[ft.size() / 2]; s.ft_p99 = ft[std::min(ft.size() - 1, size_t(std::ceil(ft.size() * 0.99)) - 1)]; s.ft_max = ft.back();
    }
    s.host_cpu = host_.cpu_busy; s.host_gpu_wait = host_.gpu_wait; s.host_idle = host_.idle_skip; s.gpu_busy_ms = gpu_busy_ms;
    s.tex_uploads = tex_uploads; s.shader_compiles = shader_compiles; s.scale = scale;
    s.rss_mb = rss_mb(); s.tex_mb = tex_bytes >> 20; s.menu = menu; s.paused = paused; s.scene = scene_names_.empty() ? -1 : cur_scene_;
    // Hitches: attribute each to what happened in its second.
    for (const auto& [t, ms] : pending_hitches_) {
      char d[256];
      std::snprintf(d, sizeof d, "%.0f ms frame at field %llu (recording seg %d); this second: %u texture uploads, %u shader compiles, loads cpu %.0f%% gx %.0f%% gpu %.0f%%, host gpu-wait %.0f%%",
                    ms, (unsigned long long)host_.field, host_.rec_segment, tex_uploads, shader_compiles, cpu * 100, gx * 100, gpu * 100, s.host_gpu_wait * 100);
      events_.push_back({t, "hitch", d});
    }
    pending_hitches_.clear();
    // Slowdowns: consecutive seconds under 95% while playing at full speed, with the limiting thread.
    const bool slow = !menu && !paused && speed > 0.05 && speed < 0.95 && target_speed_ == 1.0;
    if (slow) {
      if (slow_start_ < 0) slow_start_ = s.t;
      slow_secs_++;
      // The game's CPU thread waiting on the renderer (GPU tokens, deterministic syncs: host gpu_wait) or a GPU the
      // profiler shows nearly always busy means the renderer limits: a saturated GX or submission thread, else the GPU
      // itself (e.g. an iGPU at a high internal resolution). Otherwise the busiest thread.
      int lim;
      if (host_.gpu_wait > 0.25 || gpu_busy_ms > 850.0) {
        lim = gx >= 0.9 ? 1 : gpu >= 0.9 ? 2 : 3;
      } else {
        const double worst = std::max({cpu, gx, gpu});
        lim = worst == gx ? 1 : worst == gpu ? 2 : 0;
      }
      slow_limit_[lim]++;
      slow_min_ = std::min(slow_min_, speed);
    } else if (slow_start_ >= 0) close_slowdown();
    samples_.push_back(s);
    if (std::chrono::steady_clock::now() - last_flush_ > std::chrono::seconds(60)) flush();
  }
  void set_target_speed(double v) { target_speed_ = v; }

  void flush() {
    if (!enabled_ || path_.empty()) return;
    last_flush_ = std::chrono::steady_clock::now();
    const std::string tmp = path_ + ".tmp";
    {
      std::ofstream o(tmp);
      write(o);
    }
    std::error_code ec;
    std::filesystem::rename(tmp, path_, ec);
  }
  void finish() { if (slow_start_ >= 0) close_slowdown(); event("end", "session closed"); flush(); }

private:
  static std::string utc() { char b[32]; std::time_t t = std::time(nullptr); std::strftime(b, sizeof b, "%Y-%m-%dT%H:%M:%SZ", std::gmtime(&t)); return b; }
  double now_s() const { return std::chrono::duration<double>(std::chrono::steady_clock::now() - start_).count(); }
  static std::uint64_t rss_mb() {
    std::ifstream f("/proc/self/statm"); std::uint64_t size = 0, rss = 0; f >> size >> rss;
    return rss * 4096 >> 20;
  }
  static std::string esc(const std::string& s) {
    std::string r;
    for (char c : s) {
      if (c == '"' || c == '\\') { r += '\\'; r += c; }
      else if (c == '\n') r += "\\n";
      else if (c >= 0x20) r += c;
    }
    return r;
  }
  static void prune(const std::string& dir, size_t keep) {
    std::vector<std::filesystem::path> v; std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(dir, ec))
      if (e.path().filename().string().rfind("session-", 0) == 0 && e.path().extension() == ".json") v.push_back(e.path());
    std::sort(v.begin(), v.end());
    while (v.size() > keep) { std::filesystem::remove(v.front(), ec); v.erase(v.begin()); }
  }
  void close_slowdown() {
    char d[200];
    static const char* names[] = {"CPU (game code)", "GX (command parsing)", "GPU (submission)", "GPU (rendering)"};
    const int lim = int(std::max_element(slow_limit_, slow_limit_ + 4) - slow_limit_);
    std::snprintf(d, sizeof d, "%d s under 95%% (lowest %.0f%%), limited by %s", slow_secs_, slow_min_ * 100, names[lim]);
    events_.push_back({slow_start_, "slowdown", std::string(d) + " (recording seg " + std::to_string(host_.rec_segment) + ", ends field " + std::to_string(host_.field) + ")"});
    slow_start_ = -1; slow_secs_ = 0; slow_min_ = 1; slow_limit_[0] = slow_limit_[1] = slow_limit_[2] = slow_limit_[3] = 0;
  }
  void write(std::ostream& o) const {
    o << "{\"schema\":\"nimbus.session-diagnostics.v1\",\"started_utc\":\"" << started_utc_ << "\",\"saved_utc\":\"" << utc() << "\",";
    o << "\"build\":{" << build_ << "},\"system\":{" << system_ << "},\"settings\":{" << settings_ << "},";
    // summary
    double played = 0, full = 0, sum_max = 0, sum_cpu = 0, sum_gx = 0, sum_gpu = 0; int n = 0, hitches = 0, slowdowns = 0; double worst_frame = 0;
    std::map<int, std::pair<double, int>> scene_min;  // scene -> (lowest headroom, seconds)
    for (const auto& s : samples_) {
      if (s.menu || s.paused || s.speed <= 0.05) continue;
      ++n; played += 1; if (s.speed >= 0.97) full += 1;
      sum_max += s.max > 0 ? s.max : 0; sum_cpu += std::max(0.0, s.cpu); sum_gx += std::max(0.0, s.gx); sum_gpu += std::max(0.0, s.gpu);
      worst_frame = std::max(worst_frame, s.ft_max);
      auto& sm = scene_min[s.scene];
      if (s.frames > 0 && s.max > 1.01 && (sm.first == 0 || s.max < sm.first)) sm.first = s.max;  // skip unmeasured seconds
      sm.second++;
    }
    for (const auto& e : events_) { hitches += e.kind == "hitch"; slowdowns += e.kind == "slowdown"; }
    char buf[512];
    std::snprintf(buf, sizeof buf,
                  "\"summary\":{\"seconds_played\":%.0f,\"full_speed_pct\":%.1f,\"mean_headroom\":%.2f,\"mean_load_cpu\":%.3f,\"mean_load_gx\":%.3f,"
                  "\"mean_load_gpu\":%.3f,\"hitches\":%d,\"slowdowns\":%d,\"worst_frame_ms\":%.1f,",
                  played, played > 0 ? 100 * full / played : 0, n ? sum_max / n : 0, n ? sum_cpu / n : 0, n ? sum_gx / n : 0, n ? sum_gpu / n : 0,
                  hitches, slowdowns, worst_frame);
    o << buf << "\"scenes_by_lowest_headroom\":[";
    std::vector<std::pair<double, std::pair<int, int>>> ranked;
    for (const auto& [sc, v] : scene_min) ranked.push_back({v.first, {sc, v.second}});
    std::sort(ranked.begin(), ranked.end());
    for (size_t i = 0; i < ranked.size(); i++) {
      const int sc = ranked[i].second.first;
      std::snprintf(buf, sizeof buf, "%s{\"scene\":\"%s\",\"lowest_headroom\":%.2f,\"seconds\":%d}", i ? "," : "",
                    esc(sc >= 0 && sc < int(scene_names_.size()) ? scene_names_[sc] : "(unknown: no world loaded yet this session)").c_str(), ranked[i].first, ranked[i].second.second);
      o << buf;
    }
    o << "]},\"scenes\":[";
    for (size_t i = 0; i < scene_names_.size(); i++) o << (i ? "," : "") << '"' << esc(scene_names_[i]) << '"';
    o << "],\"sample_fields\":[\"t\",\"speed\",\"fps\",\"present_hz\",\"headroom\",\"load_cpu\",\"load_gx\",\"load_gpu\",\"frame_ms_p50\",\"frame_ms_p99\","
         "\"frame_ms_max\",\"frames\",\"host_cpu_busy\",\"host_gpu_wait\",\"host_idle_skip\",\"tex_uploads\",\"shader_compiles\",\"scale\",\"rss_mb\","
         "\"tex_mb\",\"menu\",\"paused\",\"scene\",\"gpu_busy_ms\"],\"samples\":[";
    for (size_t i = 0; i < samples_.size(); i++) {
      const auto& s = samples_[i];
      std::snprintf(buf, sizeof buf, "%s[%.1f,%.3f,%.1f,%.1f,%.2f,%.3f,%.3f,%.3f,%.1f,%.1f,%.1f,%u,%.3f,%.3f,%.3f,%u,%u,%u,%llu,%llu,%d,%d,%d,%.1f]",
                    i ? "," : "", s.t, s.speed, s.fps, s.present_hz, s.max, s.cpu, s.gx, s.gpu, s.ft_p50, s.ft_p99, s.ft_max, s.frames,
                    s.host_cpu, s.host_gpu_wait, s.host_idle, s.tex_uploads, s.shader_compiles, s.scale,
                    (unsigned long long)s.rss_mb, (unsigned long long)s.tex_mb, s.menu ? 1 : 0, s.paused ? 1 : 0, s.scene,
                    s.gpu_busy_ms);
      o << buf;
    }
    o << "],\"events\":[";
    for (size_t i = 0; i < events_.size(); i++)
      o << (i ? "," : "") << "{\"t\":" << int(events_[i].t * 10) / 10.0 << ",\"kind\":\"" << events_[i].kind << "\",\"detail\":\"" << esc(events_[i].detail) << "\"}";
    o << "]}\n";
  }

  bool enabled_ = false, have_last_ = false, suppress_ = false;
  std::string path_, started_utc_, build_, system_, settings_;
  std::chrono::steady_clock::time_point start_, last_flush_, last_frame_;
  std::vector<float> frame_ms_;
  std::vector<std::pair<double, double>> pending_hitches_;
  std::vector<Sample> samples_;
  std::vector<Event> events_;
  std::vector<std::string> scene_names_;
  int cur_scene_ = 0;
  DiagHost host_;
  double target_speed_ = 1.0, slow_start_ = -1, slow_min_ = 1;
  int slow_secs_ = 0, slow_limit_[4]{};
};

}  // namespace nimbus::sagas
