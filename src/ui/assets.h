#pragma once
// Wii U system files (font, menu sounds, floating icons, HOME Menu sounds),
// from the user's own Cemu dump. The build embeds them in the exe (from
// assets/wiiu, git-ignored), which writes them out to the app's folder
// (%APPDATA%\WiiUDRCDongle\wiiu) and reads them from there. A build without
// them imports them once from a Cemu installation instead; without either, the
// UI falls back to Windows fonts and stays silent.
#include <filesystem>
#include <optional>
#include <vector>

namespace ui {

struct WiiAssets {
  std::filesystem::path cemuDir;
  std::filesystem::path mlc;            // mlc01
  std::filesystem::path fontStd;        // CafeStd.ttf (shared font title)
  std::filesystem::path menuSounds;     // Wii U Menu cafe_barista_men.bfsar
  std::filesystem::path menuPack;       // Wii U Menu Men2.pack (floating icons background)
  std::vector<std::filesystem::path> homeSounds;  // HOME Menu SE_HBM_*.dsp, keyboard SE_SKB_*.dsp (played by file name)
  std::filesystem::path waitRing;       // HOME Menu LoadingIcon.szs (the "Please wait..." ring)
  bool found() const { return !fontStd.empty() || !menuSounds.empty() || !menuPack.empty(); }
};

// The app's own copies; anything missing is imported first from Cemu.
// `hint`: Cemu folder chosen by the user (may be empty). Otherwise looks in
// usual places (%APPDATA%\Cemu, X:\Cemu, X:\Programmes\Cemu, Program Files...).
WiiAssets FindWiiAssets(const std::filesystem::path& hint = {});

}  // namespace ui
