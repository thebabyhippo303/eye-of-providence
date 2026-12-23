// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// The save states the menu lists: the files in the state folder that belong to the running game, the newest first.
// Every host has an ending of its own: .sgs (PSP, PS2 and the older hosts), .fnstate (GameCube), .state (GBA). The newer ones put the game's ID
// before the time ("ABCE01-20261222-224015-f1234"), so that games can share a folder.
#include <algorithm>
#include <filesystem>
#include <string>
#include <vector>
namespace nimbus::sagas {
struct StateFile {
  std::filesystem::path path;
  std::filesystem::file_time_type time;
  std::string label;
};
namespace state_name {
inline bool digits(const std::string& s, size_t at, size_t n) {
  if (s.size() < at + n) return false;
  for (size_t i = at; i < at + n; i++) if (s[i] < '0' || s[i] > '9') return false;
  return true;
}
// YYYYMMDD-HHMMSS
inline bool stamp(const std::string& s, size_t at) { return digits(s, at, 8) && s.size() > at + 8 && s[at + 8] == '-' && digits(s, at + 9, 6); }
// The six characters of a game's ID, then the time
inline bool has_game(const std::string& s) {
  if (s.size() < 22 || s[6] != '-' || !stamp(s, 7)) return false;
  for (size_t i = 0; i < 6; i++) if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'A' && s[i] <= 'Z'))) return false;
  return true;
}
inline bool other_game(const std::string& s, const std::string& id) {
  return !id.empty() && has_game(s) && s.compare(0, std::min<size_t>(id.size(), 6), id, 0, 6) != 0;
}
// The time as the player reads it. A name the player gave the file stays as it is.
inline std::string label(const std::string& s) {
  const size_t at = has_game(s) ? 7 : 0;
  if (!stamp(s, at)) return s;
  const auto part = [&](size_t from, size_t n) { return s.substr(at + from, n); };
  return part(0, 4) + "-" + part(4, 2) + "-" + part(6, 2) + "  " + part(9, 2) + ":" + part(11, 2) + ":" + part(13, 2);
}
}  // namespace state_name
inline std::vector<StateFile> state_files(const std::filesystem::path& folder, const std::string& game_id) {
  std::vector<StateFile> files;
  std::error_code ec;
  for (std::filesystem::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
    const auto& p = it->path();
    const auto ext = p.extension();
    if (ext != ".sgs" && ext != ".fnstate" && ext != ".state") continue;
    const auto bytes = p.stem().u8string();
    const std::string stem(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    if (state_name::other_game(stem, game_id)) continue;
    std::error_code te;
    const auto time = std::filesystem::last_write_time(p, te);
    files.push_back({p, te ? std::filesystem::file_time_type::min() : time, state_name::label(stem)});
  }
  std::sort(files.begin(), files.end(), [](const StateFile& a, const StateFile& b) { return a.time != b.time ? a.time > b.time : a.path > b.path; });
  return files;
}
}  // namespace nimbus::sagas
