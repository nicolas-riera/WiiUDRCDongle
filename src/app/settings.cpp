#include "app/settings.h"

#include "core/dongle.h"
#include "drc/input.h"

#include <windows.h>

#include <algorithm>
#include <format>

namespace app {

namespace {
constexpr wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunValue[] = L"WiiUDRCDongle";

std::wstring Ini() { return (Settings::Dir() / L"settings.ini").wstring(); }
int GetInt(const wchar_t* key, int def) { return (int)GetPrivateProfileIntW(L"app", key, def, Ini().c_str()); }
void PutStr(const wchar_t* key, const std::wstring& v) { WritePrivateProfileStringW(L"app", key, v.c_str(), Ini().c_str()); }
}  // namespace

std::filesystem::path Settings::Dir() { return core::Dongle::StoreDir(); }

uint32_t Settings::DefaultCombo() { return drc::BTN_L | drc::BTN_DOWN | drc::BTN_MINUS; }
uint32_t Settings::combo() const { return homeCombo ? homeCombo : DefaultCombo(); }

void Settings::Load() {
  enabled = GetInt(L"enabled", 1) != 0;
  autostart = GetInt(L"autostart", 1) != 0;
  brightness = std::clamp(GetInt(L"brightness", 4), 1, 5);
  homeCombo = (uint32_t)GetInt(L"homeCombo", 0);
  sounds = GetInt(L"sounds", 1) != 0;
  sensorBar = GetInt(L"sensorBar", 0) != 0;
  virtualPad = std::clamp(GetInt(L"virtualPad", 0), 0, 1);
  startMode = std::clamp(GetInt(L"startMode", 0), 0, 4);
  aod = GetInt(L"aod", 1) != 0;
  autoSleepMin = std::clamp(GetInt(L"autoSleepMin", 3), 0, 24 * 60);
  autoOffMin = std::clamp(GetInt(L"autoOffMin", 30), 0, 24 * 60);
  wakeOnStart = GetInt(L"wakeOnStart", 0) != 0;
  windowZoom = std::clamp(GetInt(L"windowZoom", 100), 70, 160);
  wchar_t buf[MAX_PATH] = {};
  GetPrivateProfileStringW(L"app", L"cemuDir", L"", buf, MAX_PATH, Ini().c_str());
  cemuDir = buf;
}

void Settings::Save() const {
  std::error_code ec;
  std::filesystem::create_directories(Dir(), ec);
  PutStr(L"enabled", enabled ? L"1" : L"0");
  PutStr(L"autostart", autostart ? L"1" : L"0");
  PutStr(L"brightness", std::to_wstring(brightness));
  PutStr(L"homeCombo", std::to_wstring(homeCombo));
  PutStr(L"sounds", sounds ? L"1" : L"0");
  PutStr(L"sensorBar", sensorBar ? L"1" : L"0");
  PutStr(L"virtualPad", std::to_wstring(virtualPad));
  PutStr(L"startMode", std::to_wstring(startMode));
  PutStr(L"aod", aod ? L"1" : L"0");
  PutStr(L"autoSleepMin", std::to_wstring(autoSleepMin));
  PutStr(L"autoOffMin", std::to_wstring(autoOffMin));
  PutStr(L"wakeOnStart", wakeOnStart ? L"1" : L"0");
  PutStr(L"windowZoom", std::to_wstring(windowZoom));
  PutStr(L"cemuDir", cemuDir);
}

void SetAutostart(bool on) {
  HKEY k;
  if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_SET_VALUE, &k) != ERROR_SUCCESS) return;
  if (on) {
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring cmd = std::format(L"\"{}\" --tray", exe);
    RegSetValueExW(k, kRunValue, 0, REG_SZ, (const BYTE*)cmd.c_str(), (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
  } else {
    RegDeleteValueW(k, kRunValue);
  }
  RegCloseKey(k);
}

bool AutostartEnabled() {
  return RegGetValueW(HKEY_CURRENT_USER, kRunKey, kRunValue, RRF_RT_REG_SZ, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
}

std::wstring ComboText(uint32_t b) { return drc::ButtonsText(b); }

}  // namespace app
