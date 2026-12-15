// Copyright (c) 2026 The Nimbus Project.
// SPDX-License-Identifier: GPL-3.0-only
// HD-LIVE-2: the PSP internal-resolution menu list per platform. Handhelds (Android: RP5 / RG Slide class) offer 1x-5x (RENDER-PERF r4: renderer-side 2v2 fields/s on the RP5
// 5x 134, 6x 107, 8x 72); 6x-8x are hidden there, except the one the user already has saved (kept visible, labelled, so a stored choice is never silently lost). Desktop: 1x-8x.
#pragma once
#include <cctype>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
namespace nimbus::sagas {
// 2.3.5 Bug 38: weaker Mali GPUs (e.g. RG Slide Mali-G57) default psp_scale to 2x so full-screen alpha beams hold 100% speed; Adreno / desktop keep 3x.
inline int psp_default_scale(std::string_view adapter_device) {
  for (size_t i = 0; i + 4 <= adapter_device.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(adapter_device[i])) == 'm' &&
        std::tolower(static_cast<unsigned char>(adapter_device[i + 1])) == 'a' &&
        std::tolower(static_cast<unsigned char>(adapter_device[i + 2])) == 'l' &&
        std::tolower(static_cast<unsigned char>(adapter_device[i + 3])) == 'i')
      return 2;
  }
  return 3;
}
inline std::vector<std::pair<int, std::string>> psp_scale_items(bool handheld, int saved) {
  static const char* const names[8] = {"1x - 480 x 272 (original)", "2x - 960 x 544", "3x - 1440 x 816", "4x - 1920 x 1088", "5x - 2400 x 1360", "6x - 2880 x 1632", "7x - 3360 x 1904", "8x - 3840 x 2176"};
  std::vector<std::pair<int, std::string>> v;
  for (int s = 1; s <= 8; s++) {
    if (handheld && s > 5) { if (s != saved) continue; v.push_back({s, std::string(names[s - 1]) + " - MAY SLOW THE GAME"}); continue; }
    v.push_back({s, names[s - 1]});
  }
  return v;
}
}  // namespace nimbus::sagas
