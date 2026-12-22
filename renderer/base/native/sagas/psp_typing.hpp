// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Typing on a real keyboard into a name field of the PSP (its on-screen keyboard). The host says once per emulated field whether such a
// field is open and takes what was typed since; the thread that reads the window's events fills it. No SDL here, so a test can run it.
//
// While a field is open the keyboard types and presses no PSP buttons. The arrow keys still move the PSP's own keyboard, and Esc, Tab and
// the F keys keep their jobs in the window. Text arrives as UTF-16 code units, the form the PSP stores it in; Backspace and Enter arrive as
// kErase and kDone. A key that is still down when the field closes reaches the game only after it was let go: the Enter that ends a name
// must not press Start.
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>
namespace nimbus::sagas::psp {
class Typing {
 public:
  static constexpr std::uint16_t kErase = 8, kDone = 13;
  static constexpr std::size_t kKeys = 512, kMost = 256;   // kMost: units kept while the host takes none

  // Host thread, once per emulated field. Returns how many units were written to `out`; what does not fit waits for the next call.
  unsigned exchange(bool open, std::uint16_t* out, unsigned cap) {
    std::lock_guard<std::mutex> lock(m_);
    if (!open) { units_.clear(); open_.store(false, std::memory_order_release); return 0; }
    if (!open_.load(std::memory_order_relaxed)) { units_.clear(); open_.store(true, std::memory_order_release); return 0; }
    const std::size_t n = out ? std::min<std::size_t>(units_.size(), cap) : 0;
    std::copy_n(units_.begin(), n, out);
    units_.erase(units_.begin(), units_.begin() + std::ptrdiff_t(n));
    return unsigned(n);
  }
  bool open() const { return open_.load(std::memory_order_acquire); }

  // Event thread. True when the key belongs to the text: it must then reach neither the hotkeys nor the game.
  bool key(int scancode, bool down, bool repeat) {
    if (scancode <= 0 || std::size_t(scancode) >= kKeys) return false;
    bool& mine = mine_[std::size_t(scancode)];
    if (!down) { const bool was = mine; mine = false; return was; }   // the release of a key pressed before the field opened is not ours
    if (!open() || !types(scancode)) { mine = false; return false; }
    if (repeat && !mine) { skip_text_ = true; return true; }          // still held from before the field opened: it types nothing
    skip_text_ = false; mine = true;
    if (scancode == kBackspace) push(kErase);
    else if ((scancode == kReturn || scancode == kKeypadEnter) && !repeat) push(kDone);
    return true;
  }
  // Event thread: text from the window system (UTF-8), after the key that made it. Broken UTF-8 is left out.
  void text(const char* utf8) {
    if (!utf8 || !open()) return;
    if (skip_text_) { skip_text_ = false; return; }
    const auto* p = reinterpret_cast<const unsigned char*>(utf8);
    while (*p) {
      std::uint32_t c = *p++; int more = c < 0x80 ? 0 : (c >> 5) == 6 ? 1 : (c >> 4) == 14 ? 2 : (c >> 3) == 30 ? 3 : -1;
      if (more < 0) continue;
      if (more) c &= 0x3Fu >> more;
      const int length = more;
      while (more && (*p & 0xC0) == 0x80) { c = (c << 6) | (*p++ & 0x3Fu); more--; }
      static constexpr std::uint32_t kLeast[4] = {0, 0x80, 0x800, 0x10000};
      if (more || c < kLeast[length] || c > 0x10FFFF || (c >= 0xD800 && c < 0xE000) || c < 0x20 || c == 0x7F) continue;
      if (c < 0x10000) push(std::uint16_t(c));
      else { c -= 0x10000; push(std::uint16_t(0xD800 + (c >> 10)), std::uint16_t(0xDC00 + (c & 0x3FF))); }
    }
  }
  // Event thread, each time the keyboard is read for the PSP buttons: takes out the keys that belong to the text.
  void filter(bool (&keys)[kKeys]) {
    const bool typing = open();
    for (std::size_t i = 0; i < kKeys; i++) {
      if (typing) { held_[i] = keys[i] && types(int(i)); if (held_[i]) keys[i] = false; }
      else if (held_[i]) { held_[i] = keys[i]; keys[i] = false; }
    }
  }
  // Keys that type or edit. Everything else keeps its job while a field is open.
  static constexpr bool types(int scancode) {
    return !(scancode == kEscape || scancode == kTab || (scancode >= kF1 && scancode <= kF12) || (scancode >= kF13 && scancode <= kF24) ||
             (scancode >= kRight && scancode <= kUp));
  }
  // SDL scancodes (USB HID usage numbers).
  static constexpr int kReturn = 40, kEscape = 41, kBackspace = 42, kTab = 43, kF1 = 58, kF12 = 69, kRight = 79, kUp = 82, kKeypadEnter = 88,
                       kF13 = 104, kF24 = 115;

 private:
  void push(std::uint16_t unit) { std::lock_guard<std::mutex> lock(m_); if (units_.size() < kMost) units_.push_back(unit); }
  void push(std::uint16_t high, std::uint16_t low) {   // a pair is kept whole or not at all
    std::lock_guard<std::mutex> lock(m_); if (units_.size() + 2 <= kMost) { units_.push_back(high); units_.push_back(low); } }
  std::mutex m_;
  std::vector<std::uint16_t> units_;
  std::atomic<bool> open_{false};
  std::array<bool, kKeys> mine_{}, held_{};
  bool skip_text_ = false;
};
}  // namespace nimbus::sagas::psp
