#pragma once
// Locates optional Wii U system files in the user's own Cemu installation
// (font, menu sounds). Nothing from the console is shipped with the app: if no
// dump is found, the UI falls back to Windows fonts and stays silent.
#include <filesystem>
#include <optional>

namespace ui {

struct WiiAssets {
  std::filesystem::path cemuDir;
  std::filesystem::path mlc;            // mlc01
  std::filesystem::path fontStd;        // CafeStd.ttf (shared font title)
  std::filesystem::path menuSounds;     // Wii U Menu cafe_barista_men.bfsar
  std::filesystem::path menuPack;       // Wii U Menu Men2.pack (floating icons background)
  bool found() const { return !mlc.empty(); }
};

// `hint`: Cemu folder chosen by the user (may be empty). Otherwise looks in
// usual places (%APPDATA%\Cemu, X:\Cemu, X:\Programmes\Cemu, Program Files...).
WiiAssets FindWiiAssets(const std::filesystem::path& hint = {});

}  // namespace ui
