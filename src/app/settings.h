#pragma once
// User settings, stored in %APPDATA%\WiiUDRCDongle\settings.ini.
#include <cstdint>
#include <filesystem>
#include <string>

namespace app {

struct Settings {
  bool enabled = true;          // radio on (GamePad can connect)
  bool autostart = true;        // start with Windows
  int brightness = 4;           // GamePad backlight 1..5
  uint32_t homeCombo = 0;       // 0 = default (L + Down + Minus)
  std::wstring cemuDir;         // where to find the Wii U font/sounds (empty = auto)
  bool sounds = true;
  bool sensorBar = false;       // GamePad IR emitter
  int virtualPad = 0;           // the PC's controller for the pad: 0 Switch Pro, 1 Xbox 360
  int startMode = 0;            // pad::Mode shown on a fresh connection (0 = menu)
  bool aod = true;              // GamePad sleep shows the clock (always-on display)
  int autoSleepMin = 3;         // home menu idle (no mode open) -> sleep; 0 = never
  int autoOffMin = 30;          // on battery, no input (menu or mode) -> pad off; 0 = never
  bool wakeOnStart = false;     // turn the GamePad on when the app starts
  int windowZoom = 100;         // PC settings window zoom, % (Ctrl + wheel)

  uint32_t combo() const;
  static uint32_t DefaultCombo();

  void Load();
  void Save() const;
  static std::filesystem::path Dir();
};

// HKCU\...\Run entry.
void SetAutostart(bool on);
bool AutostartEnabled();

// "L + ↓ + −"
std::wstring ComboText(uint32_t buttons);

}  // namespace app
