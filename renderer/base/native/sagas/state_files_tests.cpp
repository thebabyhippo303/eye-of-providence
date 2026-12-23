// SPDX-License-Identifier: GPL-3.0-only
// The list on the Save states page: which files it shows, in which order and under which name.
#include "state_files.hpp"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
namespace fs = std::filesystem;
namespace {
void check(bool ok, const char* what) {
  if (ok) return;
  std::fprintf(stderr, "save state list: %s\n", what);
  std::exit(1);
}
}  // namespace
int main() {
  using namespace nimbus::sagas;
  const fs::path dir = fs::temp_directory_path() / ("eop-state-files-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  check(state_files(dir, "ABCE01").empty(), "a folder that isn't there has no states");
  fs::create_directories(dir);
  check(state_files(dir, "ABCE01").empty(), "an empty folder has no states");
  const auto now = fs::file_time_type::clock::now();
  int age = 0;
  // the newest first in this list
  for (const char* name : {"ABCE01-20261222-224015-f1234.fnstate", "ABCE01-20261222-223000-p99.state", "before the boss.fnstate", "20261221-101112.sgs",
                           "XYZE99-20261222-230000-f1.fnstate", "ABCE01-20261222-225000-f5.fnstate.part", ".state-status", "notes.txt"}) {
    std::ofstream(dir / name) << "x";
    fs::last_write_time(dir / name, now - std::chrono::hours(++age));
  }
  const auto files = state_files(dir, "ABCE01");
  check(files.size() == 4, "every ending a host writes, and nothing else, and no other game's");
  check(files[0].label == "2026-12-22  22:40:15", "the time without the game's ID and the field");
  check(files[1].label == "2026-12-22  22:30:00", "the GBA host's states");
  check(files[2].label == "before the boss", "a name of the player's own stays");
  check(files[3].label == "2026-12-21  10:11:12", "the older hosts' names have no ID");
  check(files[0].path.filename() == "ABCE01-20261222-224015-f1234.fnstate", "the path the host gets back");
  check(state_files(dir, "XYZE99").size() == 3, "the other game sees its own state and the ones without an ID");
  check(state_files(dir, "").size() == 5, "a game that hasn't told its ID yet sees all of them");
  fs::last_write_time(dir / "20261221-101112.sgs", now);
  check(state_files(dir, "ABCE01")[0].label == "2026-12-21  10:11:12", "the newest is the one written last");
  fs::remove_all(dir);
  std::puts("save state list: ok");
}
