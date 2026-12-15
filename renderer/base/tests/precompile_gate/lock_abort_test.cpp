// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// AOT boot lock test: after nimbus::pipes::lock every pipeline or shader-module creation aborts BEFORE the
// creation function runs, and an asynchronous completion aborts too. Each case runs in a child process; the parent checks how it died.
#include <sys/wait.h>
#include <unistd.h>

#include <csignal>
#include <cstdio>
#include <cstdlib>

#include "../../include/nimbus/pipeline_events.hpp"

namespace {
int checks = 0, failed = 0;
void check(bool ok, const char* what) {
  checks++;
  if (!ok) { failed++; std::printf("FAIL: %s\n", what); }
}
// Runs fn in a child. Returns the terminating signal (0 if it exited), exit code in *code.
template <class F>
int in_child(F&& fn, int* code) {
  std::fflush(stdout);
  const pid_t pid = fork();
  if (pid == 0) {
    if (!std::freopen("/dev/null", "w", stderr)) _exit(99);   // the fatal line is expected; keep the test output clean
    fn();
    _exit(0);
  }
  int status = 0;
  waitpid(pid, &status, 0);
  *code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  return WIFSIGNALED(status) ? WTERMSIG(status) : 0;
}
}  // namespace

int main() {
  namespace np = nimbus::pipes;
  int code = 0;
  const int key = 0x1234;

  // 1. before the lock: creations run, return their value and are counted
  check(!np::locked(), "not locked at start");
  check(np::timed(np::kGe, "t", &key, sizeof key, [] { return 41; }) == 41, "timed() returns the creation's value before the lock");
  check(np::timed_module(np::kGe, "m", [] { return 42; }) == 42, "timed_module() returns the module before the lock");
  check(np::before_total() == 1, "one pipeline counted before the lock");
  check(np::modules_total() == 1, "one shader module counted before the lock");

  // 2. a child that never locks exits normally (the harness itself works)
  check(in_child([&] { (void)np::timed(np::kGs, "t", &key, sizeof key, [] { return 1; }); }, &code) == 0 && code == 0, "no lock: a creation in a child exits 0");

  // 3. after the lock: a synchronous pipeline creation aborts and its creation function is NEVER called
  check(in_child([&] { np::lock(); (void)np::timed(np::kGe, "generic", &key, sizeof key, []() -> int { _exit(7); }); }, &code) == SIGABRT,
        "locked: timed() aborts before the creation function runs (SIGABRT, not exit 7)");
  // 4. after the lock: a shader-module creation aborts and its creation function is never called
  check(in_child([&] { np::lock(); (void)np::timed_module(np::kAurora, "gxcore", []() -> int { _exit(7); }); }, &code) == SIGABRT,
        "locked: timed_module() aborts before the creation function runs");
  // 5. after the lock: an asynchronous completion aborts
  check(in_child([&] { np::lock(); np::created(np::kGs, "spec-async", &key, sizeof key, 1, 2, true); }, &code) == SIGABRT, "locked: an async completion aborts");
  // 6. after the lock: the guard in front of an async request aborts
  check(in_child([&] { np::lock(); np::guard(np::kGe, "pipeline", "spec-async", &key, sizeof key); }, &code) == SIGABRT, "locked: guard() aborts");
  // 7. after the lock: the RAII Scope aborts in its constructor
  check(in_child([&] { np::lock(); np::Scope sc(np::kPost, "movie", nullptr, 0); _exit(7); }, &code) == SIGABRT, "locked: Scope aborts in its constructor");
  // 8. after the lock: module_created (a module that finished late) aborts
  check(in_child([&] { np::lock(); np::module_created(np::kPost, "late"); }, &code) == SIGABRT, "locked: module_created() aborts");
  // 9. lock() is idempotent and locked() reports it
  check(in_child([&] { np::lock(); np::lock(); _exit(np::locked() ? 5 : 6); }, &code) == 0 && code == 5, "lock() twice is harmless and locked() is true");

  std::printf("aot lock test: %d checks, %d failed\n", checks, failed);
  return failed ? 1 : 0;
}
