// SPDX-License-Identifier: GPL-3.0-only
// These optional entries describe the original Nimbus startup profiles.
// This header is included inside nimbus::precompile, after Game is defined.
inline constexpr auto kAllGames = std::to_array<Game>({
    {"GD7E70", "Dragon Ball Z: Budokai", Console::GameCube},
    {"GZ3E70", "Dragon Ball Z: Budokai 2", Console::GameCube},
    {"GZEE70", "Dragon Ball Z: Sagas", Console::GameCube},
    {"AZJE70", "Dragon Ball Z: Supersonic Warriors", Console::GBA},
    {"BDBE70", "Dragon Ball Z: Taiketsu", Console::GBA},
    {"ULUS10537", "Dragon Ball Z: Tenkaichi Tag Team", Console::PSP},
    {"ULUS10234", "Dragon Ball Z: Shin Budokai - Another Road", Console::PSP},
    {"ULUS10081", "Dragon Ball Z: Shin Budokai", Console::PSP},
    {"UCES00422", "Ridge Racer 2", Console::PSP},
    {"SLUS21842", "Dragon Ball Z: Infinite World", Console::PS2},
    {"SLUS21442", "Super Dragon Ball Z", Console::PS2},
    {"SLUS21678", "Dragon Ball Z: Budokai Tenkaichi 3", Console::PS2},
    {"SLES55605", "Naruto Shippuden: Ultimate Ninja 5", Console::PS2},
    {"NPJH50107", "Gundam vs. Gundam NEXT PLUS", Console::PSP},
    {"NPHG00087", "Bleach: Heat the Soul 7", Console::PSP},
    {"SLPS25499", "Yu Yu Hakusho Forever", Console::PS2},
});
