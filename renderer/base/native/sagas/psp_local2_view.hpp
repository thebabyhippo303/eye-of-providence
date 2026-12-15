// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// psp_local2_view.hpp (2.2 LOCALPLAY lane): console 2's picture and pad in console 1's window, for a ONE-WINDOW PSP LOCAL 2
// PLAYERS session (Android: the app has one window; Linux: the dev switch NIMBUS_PSP_LOCAL2_ONE_WINDOW of nimbushost_psp_local2.h).
// The wire is psp_local2_wire.h. This side listens on 127.0.0.1:PORT (NIMBUS_PSP_LOCAL2_VIEW="PORT/TOKEN", set by console 1's host before it
// opens this renderer), accepts console 2's remote-gfx library once (token checked), and then:
//   - FRAME: the GE frame is copied into its own buffer (a PspFrame that frees it), pre-decoded on this thread, queued for the GX thread;
//   - PADREQ: answered at once with player 2's pad of the next field (pad_source, the renderer's second PSP input engine);
//   - RACE: stored for console 2's look;
//   - the GX thread renders a queued frame with the second PspGraphics and calls rendered(): ACK n goes back (console 2's back-pressure);
//   - STATE (speed / pause / look) goes back whenever it changes, so console 2 pauses and runs at the speed console 1's menu sets.
// Nothing here runs unless the variable is set; every other start (single player, online, two-window local) never creates the thread.
#include "psp_graphics.hpp"
#include "psp_local2_wire.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#if !defined(_WIN32)
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace nimbus::sagas {

class PspLocal2View {
 public:
  std::function<void()> wake;                        // GX thread: a frame is queued
  std::function<void(std::uint8_t out[8])> pad_source;  // player 2's pad of the next field (called on this view's thread)
  std::function<Nl2vState()> state_source;           // the menu's speed / pause / look, polled on this view's thread
  ~PspLocal2View() { stop(); }
  bool active() const { return started_.load(std::memory_order_acquire); }
  bool connected() const { return connected_.load(std::memory_order_acquire); }
#if defined(_WIN32)
  bool start(const char*) { return false; }   // Windows keeps the two-window local mode (nimbushost_psp_local2.h)
  void stop() {}
  std::shared_ptr<PspFrame> pop() { return {}; }
  void rendered() {}
  void race(float* kmh, int* driving, float* top) const { *kmh = 0.f; *driving = -1; *top = 0.f; }
#else
  // spec "PORT/TOKEN"
  bool start(const char* spec) {
    if (active() || !spec || !*spec) return false;
    char tok[20] = {0}; unsigned port = 0;
    if (std::sscanf(spec, "%u/%19s", &port, tok) != 2 || !port || port > 65535) { std::fprintf(stderr, "[local2-view] bad NIMBUS_PSP_LOCAL2_VIEW '%s'\n", spec); return false; }
    std::snprintf(token_, sizeof token_, "%s", tok);
    lfd_ = ::socket(AF_INET, SOCK_STREAM, 0); if (lfd_ < 0) return false;
    int one = 1; ::setsockopt(lfd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(std::uint16_t(port)); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(lfd_, reinterpret_cast<sockaddr*>(&a), sizeof a) || ::listen(lfd_, 1)) { std::fprintf(stderr, "[local2-view] cannot listen on 127.0.0.1:%u\n", port); ::close(lfd_); lfd_ = -1; return false; }
    started_.store(true, std::memory_order_release); stop_.store(false);
    th_ = std::thread([this] { run(); });
    std::fprintf(stderr, "[local2-view] console 2's picture: listening on 127.0.0.1:%u\n", port);
    return true;
  }
  void stop() {
    if (!active()) return;
    stop_.store(true);
    { std::lock_guard<std::mutex> lk(send_m_); if (cfd_ >= 0) ::shutdown(cfd_, SHUT_RDWR); }
    if (lfd_ >= 0) ::shutdown(lfd_, SHUT_RDWR);
    if (th_.joinable()) th_.join();
    if (cfd_ >= 0) ::close(cfd_); if (lfd_ >= 0) ::close(lfd_); cfd_ = lfd_ = -1;
    { std::lock_guard<std::mutex> lk(q_m_); q_.clear(); }
    started_.store(false, std::memory_order_release); connected_.store(false);
  }
  // GX thread
  std::shared_ptr<PspFrame> pop() { std::lock_guard<std::mutex> lk(q_m_); if (q_.empty()) return {}; auto f = std::move(q_.front()); q_.pop_front(); return f; }
  void rendered() { const std::uint64_t n = ++rendered_; send(NL2V_ACK, &n, sizeof n); }
  void race(float* kmh, int* driving, float* top) const { std::lock_guard<std::mutex> lk(race_m_); *kmh = race_.kmh; *driving = race_.driving; *top = race_.top_kmh; }
 private:
  static void free_frame(void*, const NimbusGeFrameHeader* f) { std::free(const_cast<NimbusGeFrameHeader*>(f)); }
  bool read_all(void* p, std::size_t n) {
    auto* b = static_cast<std::uint8_t*>(p);
    while (n) {
      pollfd pf{cfd_, POLLIN, 0}; const int pr = ::poll(&pf, 1, 100);
      if (stop_.load()) return false; if (pr < 0) return false; if (pr == 0) { push_state(false); continue; }
      const ssize_t r = ::recv(cfd_, b, n, 0); if (r <= 0) return false; b += r; n -= std::size_t(r);
    }
    return true;
  }
  void send(std::uint32_t type, const void* p, std::uint32_t n) {
    std::lock_guard<std::mutex> lk(send_m_); if (cfd_ < 0) return;
    const Nl2vHead h{type, n}; std::uint8_t buf[sizeof h + 64]; if (n > 64) return;
    std::memcpy(buf, &h, sizeof h); if (n) std::memcpy(buf + sizeof h, p, n);
    std::size_t off = 0, all = sizeof h + n; while (off < all) { const ssize_t w = ::send(cfd_, buf + off, all - off, MSG_NOSIGNAL); if (w <= 0) return; off += std::size_t(w); }
  }
  void push_state(bool force) {
    if (!state_source) return; const Nl2vState s = state_source();
    if (!force && std::memcmp(&s, &last_state_, sizeof s) == 0) return;
    last_state_ = s; send(NL2V_STATE, &s, sizeof s);
  }
  void run() {
    while (!stop_.load()) {   // one console 2 per session; a reconnect (it restarted) is accepted the same way
      pollfd pf{lfd_, POLLIN, 0}; const int pr = ::poll(&pf, 1, 200); if (pr <= 0) continue;
      const int fd = ::accept(lfd_, nullptr, nullptr); if (fd < 0) continue;
      int one = 1; ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
      { std::lock_guard<std::mutex> lk(send_m_); cfd_ = fd; }
      Nl2vHead h{}; Nl2vHello hello{};
      if (!read_all(&h, sizeof h) || h.type != NL2V_HELLO || h.bytes != sizeof hello || !read_all(&hello, sizeof hello) || hello.magic != NL2V_MAGIC ||
          std::strncmp(hello.token, token_, sizeof hello.token)) {
        std::fprintf(stderr, "[local2-view] a connection without the session's token: closed\n");
        std::lock_guard<std::mutex> lk(send_m_); ::close(cfd_); cfd_ = -1; continue;
      }
      connected_.store(true); std::fprintf(stderr, "[local2-view] console 2 connected\n");
      std::memset(&last_state_, 0xff, sizeof last_state_); push_state(true);
      for (;;) {
        if (!read_all(&h, sizeof h)) break;
        if (h.type == NL2V_FRAME) {
          if (h.bytes < sizeof(NimbusGeFrameHeader) || h.bytes > NL2V_MAX_FRAME) { std::fprintf(stderr, "[local2-view] bad frame size %u\n", h.bytes); break; }
          void* b = std::malloc(h.bytes); if (!b) break;
          if (!read_all(b, h.bytes)) { std::free(b); break; }
          const NimbusGeFrameRef ref{static_cast<const NimbusGeFrameHeader*>(b), &PspLocal2View::free_frame, nullptr};
          auto f = std::make_shared<PspFrame>(ref); PspGraphics::predecode(*f);
          { std::lock_guard<std::mutex> lk(q_m_); q_.push_back(std::move(f)); }
          if (wake) wake();
        } else if (h.type == NL2V_PADREQ && h.bytes == 0) {
          std::uint8_t pad[8] = {0, 0, 0, 0, 128, 128, 0, 0}; if (pad_source) pad_source(pad); send(NL2V_PAD, pad, sizeof pad); push_state(false);
        } else if (h.type == NL2V_RACE && h.bytes == sizeof(Nl2vRace)) {
          Nl2vRace r{}; if (!read_all(&r, sizeof r)) break; std::lock_guard<std::mutex> lk(race_m_); race_ = r;
        } else { std::fprintf(stderr, "[local2-view] unknown message %u (%u bytes): closed\n", h.type, h.bytes); break; }
      }
      connected_.store(false); std::fprintf(stderr, "[local2-view] console 2 disconnected\n");
      std::lock_guard<std::mutex> lk(send_m_); if (cfd_ >= 0) ::close(cfd_); cfd_ = -1;
    }
  }
  int lfd_ = -1, cfd_ = -1; char token_[20] = {0};
  std::thread th_; std::atomic<bool> stop_{false};
  std::mutex q_m_, send_m_; mutable std::mutex race_m_;
  std::deque<std::shared_ptr<PspFrame>> q_;
  std::uint64_t rendered_ = 0; Nl2vRace race_{0.f, 0.f, -1, 0}; Nl2vState last_state_{};
#endif
  std::atomic<bool> started_{false}, connected_{false};   // (outside the platform split: active() / connected() read them on every platform; Windows has no one-window view and they stay false)
};

}  // namespace nimbus::sagas
