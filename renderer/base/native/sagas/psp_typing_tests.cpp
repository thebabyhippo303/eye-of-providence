// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#include "psp_typing.hpp"
#include "psp_input.hpp"
#include <cassert>
#include <cstdio>
#include <string>
using nimbus::sagas::psp::Typing;
namespace {
unsigned checks = 0;
void check(bool value) { ++checks; assert(value); }
constexpr int kA = 4, kK = 14, kP = 19, kEnter = Typing::kReturn, kBack = Typing::kBackspace, kLeftArrow = 80, kShift = 225;
struct Keyboard {   // what the window does with one key: the event, its text, and the keys the pad then sees
  Typing t; bool held[Typing::kKeys] = {};
  bool press(int k, const char* text = nullptr, bool repeat = false) { held[k] = true; const bool mine = t.key(k, true, repeat); if (text) t.text(text); return mine; }
  bool release(int k) { held[k] = false; return t.key(k, false, false); }
  bool pad(int k) { bool keys[Typing::kKeys]; for (std::size_t i = 0; i < Typing::kKeys; i++) keys[i] = held[i]; t.filter(keys); return keys[k]; }
  std::u16string take(bool open = true, unsigned cap = 64) { std::uint16_t b[300]; const unsigned n = t.exchange(open, b, cap); std::u16string s; for (unsigned i = 0; i < n; i++) s += char16_t(b[i]); return s; }
};
}
int main() {
  {   // no field: every key is the game's
    Keyboard k; check(!k.press(kK, "k")); check(k.pad(kK)); check(!k.release(kK)); check(k.take(false).empty()); check(k.take(true).empty()); check(k.t.open());
    // a field: letters are typed and press nothing; the arrows still move the PSP's own keyboard
    check(k.press(kP, "p")); check(!k.pad(kP)); check(k.press(kShift)); check(k.press(kK, "K")); check(!k.press(kLeftArrow)); check(k.pad(kLeftArrow)); check(!k.pad(kK));
    check(k.take() == u"pK"); check(k.take().empty());
    // the window's own keys keep their jobs
    for (int own : {41, 43, 58, 69, 104, 115, 79, 82}) check(!k.press(own)); }
  {   // the key that opened the field is still down: it types nothing however long it is held, and neither it nor its release is taken from the game
    Keyboard k; k.press(kK, "k"); k.take(true); check(k.press(kK, "k", true)); check(k.press(kK, "k", true)); check(k.take().empty()); check(!k.pad(kK)); check(!k.release(kK));
    check(k.press(kK, "k")); check(k.take() == u"k"); }
  {   // letters and Backspace repeat while held, Enter does not
    Keyboard k; k.take(true); k.press(kA, "a"); k.press(kA, "a", true); k.release(kA); k.press(kBack); k.press(kBack, nullptr, true); k.release(kBack); k.press(kEnter); k.press(kEnter, nullptr, true);
    check(k.take() == u"aa\b\b\r"); }
  {   // Enter ends the name and the field closes while it is still down: the game sees it only when it is pressed again
    Keyboard k; k.take(true); k.press(kEnter); check(!k.pad(kEnter)); check(k.take() == u"\r"); k.take(false); check(!k.pad(kEnter)); check(!k.pad(kEnter)); check(k.release(kEnter)); check(!k.pad(kEnter));
    check(!k.press(kEnter)); check(k.pad(kEnter)); }
  {   // UTF-8 of every length becomes UTF-16; broken pieces are left out and nothing after them is lost
    Keyboard k; k.take(true); k.t.text("a\xC3\xA9\xE3\x82\xAB\xF0\x9F\x98\x80z"); check(k.take() == u"a\u00E9\u30AB\U0001F600z");
    k.t.text("a\x80" "b\xC3" "c\xE3\x82" "d\xC0\xAF" "e\xED\xA0\x80" "f\xF8\x88" "g\x01\x7Fh\xE3"); const std::u16string s = k.take(); check(s == u"abcdefgh"); }
  {   // what does not fit waits; a host that never takes anything does not fill memory; a new field starts empty
    Keyboard k; k.take(true); k.t.text("abcdef"); check(k.take(true, 4) == u"abcd"); check(k.take(true, 4) == u"ef"); check(k.t.exchange(true, nullptr, 9) == 0);
    for (int i = 0; i < 1000; i++) k.t.text("x"); check(k.take(true, 300).size() == Typing::kMost);
    for (unsigned i = 0; i + 1 < Typing::kMost; i++) k.t.text("x"); k.t.text("\xF0\x9F\x98\x80"); check(k.take(true, 300).size() == Typing::kMost - 1);   // a pair is whole or not there
    k.t.text("old"); k.take(false); check(k.take(true).empty()); }
  {   // the first window: the PSP's shape, whole multiples, room around it
    using nimbus::sagas::psp::window_scale;
    check(window_scale(1920, 1080) == 3); check(window_scale(2560, 1440) == 4); check(window_scale(3840, 2160) == 6); check(window_scale(1280, 800) == 2); check(window_scale(1366, 768) == 2);
    check(window_scale(960, 544) == 2); check(window_scale(959, 544) == 0); check(window_scale(800, 480) == 0); check(window_scale(0, 0) == 0); check(window_scale(1920, 600) == 2); check(window_scale(1080, 1920) == 2); }
  std::printf("psp_typing_tests: %u checks passed\n", checks);
  return 0;
}
