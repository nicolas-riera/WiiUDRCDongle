// The pad as a second screen: the Virtual Display Driver, installed, and its
// monitor turned on and off (see virtual_display.h).
#include "win/virtual_display.h"

#include <windows.h>
#include <bcrypt.h>
#include <cfgmgr32.h>
#include <devguid.h>
#include <newdev.h>
#include <setupapi.h>
#include <urlmon.h>

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <regex>
#include <sstream>
#include <vector>

namespace win::vdd {

namespace fs = std::filesystem;

namespace {

// The release taken (26.12.3, 2026-12-03), its files checked against these.
constexpr wchar_t kUrl[] =
    L"https://github.com/VirtualDrivers/Virtual-Display-Driver/releases/download/26.12.3/"
    L"VirtualDisplayDriver-x64.Driver.Only.zip";
constexpr char kZipSha[] = "9238068c6288e05445381e7bfb111d71e1a554d44f5f9293d5156d181c83c066";
struct Pinned {
  const wchar_t* name;
  const char* sha;
};
constexpr Pinned kFiles[] = {
    {L"MttVDD.inf", "2cb2bbf71a3174bc37e5e12be245eb8b767b6b3aac0ab2b36da55ccc61f943b9"},
    {L"MttVDD.cat", "ee3501e3120210e16cf198b57cac55b23f4ad41a58f597199d99c47d6a5f5ac8"},
    {L"MttVDD.dll", "b0e39e6ea01171f1dca7b047d09100400f40883ce6a4fe1b37eb80ac095d7828"},
    {L"vdd_settings.xml", "f2d9d56cb62ab7f406b47b0c351aebe8b22486e7567953d591f69d439e03a535"},
};
constexpr wchar_t kHwId[] = L"Root\\MttVDD";
constexpr wchar_t kConfDir[] = L"C:\\VirtualDisplayDriver";  // (where the driver reads its settings)

std::string ReadFile(const fs::path& p) {
  std::ifstream f(p, std::ios::binary);
  std::ostringstream s;
  s << f.rdbuf();
  return s.str();
}

std::string Sha256(const std::string& data) {
  unsigned char out[32] = {};
  if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, (PUCHAR)data.data(), (ULONG)data.size(), out, 32) != 0)
    return {};
  static const char* hex = "0123456789abcdef";
  std::string r;
  for (unsigned char b : out) r += hex[b >> 4], r += hex[b & 15];
  return r;
}

bool FilesOk(const fs::path& dir) {
  for (const Pinned& f : kFiles)
    if (Sha256(ReadFile(dir / f.name)) != f.sha) return false;
  return true;
}

// The driver's device nodes (its hardware id), present or not.
template <class Fn>
void ForEachDevice(Fn fn) {
  HDEVINFO set = SetupDiGetClassDevsW(&GUID_DEVCLASS_DISPLAY, nullptr, nullptr, 0);
  if (set == INVALID_HANDLE_VALUE) return;
  SP_DEVINFO_DATA d{sizeof d};
  for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &d); ++i) {
    wchar_t ids[512] = {};
    if (!SetupDiGetDeviceRegistryPropertyW(set, &d, SPDRP_HARDWAREID, nullptr, (PBYTE)ids, sizeof ids - 4, nullptr))
      continue;
    for (const wchar_t* p = ids; *p; p += wcslen(p) + 1)
      if (!_wcsicmp(p, kHwId)) {
        fn(set, d);
        break;
      }
  }
  SetupDiDestroyDeviceInfoList(set);
}

// The instance id of the driver's device ("ROOT\DISPLAY\0002"), empty if none.
std::wstring InstanceId() {
  std::wstring id;
  ForEachDevice([&](HDEVINFO set, SP_DEVINFO_DATA& d) {
    wchar_t buf[256];
    if (id.empty() && SetupDiGetDeviceInstanceIdW(set, &d, buf, 256, nullptr)) id = buf;
  });
  return id;
}

// Our settings: the shipped file with one mode, the pad's, at 60 Hz.
std::string Settings(const std::string& sample) {
  std::string s = std::regex_replace(sample, std::regex("<global>[\\s\\S]*?</global>"),
                                     "<global>\n        <g_refresh_rate>60</g_refresh_rate>\n    </global>");
  s = std::regex_replace(s, std::regex("<resolutions>[\\s\\S]*?</resolutions>"),
                         "<resolutions>\n        <resolution>\n            <width>" + std::to_string(kWidth) +
                             "</width>\n            <height>" + std::to_string(kHeight) +
                             "</height>\n            <refresh_rate>60</refresh_rate>\n        </resolution>\n"
                             "    </resolutions>");
  s = std::regex_replace(s, std::regex("<fallback_width>\\d+</fallback_width>"),
                         "<fallback_width>" + std::to_string(kWidth) + "</fallback_width>");
  s = std::regex_replace(s, std::regex("<fallback_height>\\d+</fallback_height>"),
                         "<fallback_height>" + std::to_string(kHeight) + "</fallback_height>");
  return s;
}

}  // namespace

bool Installed() {
  bool any = false;
  ForEachDevice([&](HDEVINFO set, SP_DEVINFO_DATA& d) {
    wchar_t drv[256];
    if (SetupDiGetDeviceRegistryPropertyW(set, &d, SPDRP_DRIVER, nullptr, (PBYTE)drv, sizeof drv, nullptr)) any = true;
  });
  return any;
}

std::wstring Download(std::wstring* dirOut) {
  wchar_t base[MAX_PATH];
  if (!GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH)) return L"Dossier de l'appli introuvable.";
  const fs::path dir = fs::path(base) / L"WiiUDRCDongle" / L"vdd";
  std::error_code ec;
  fs::remove_all(dir, ec);
  fs::create_directories(dir, ec);
  const fs::path zip = dir / L"vdd.zip";
  if (FAILED(URLDownloadToFileW(nullptr, kUrl, zip.c_str(), 0, nullptr)))
    return L"Le pilote n'a pas pu être téléchargé (connexion à GitHub).";
  if (Sha256(ReadFile(zip)) != kZipSha) return L"Le fichier téléchargé n'est pas celui attendu : installation refusée.";
  wchar_t sys[MAX_PATH];
  GetSystemDirectoryW(sys, MAX_PATH);
  std::wstring cmd = L"\"" + std::wstring(sys) + L"\\tar.exe\" -xf \"" + zip.wstring() + L"\" -C \"" + dir.wstring() + L"\"";
  STARTUPINFOW si{sizeof si};
  PROCESS_INFORMATION pi{};
  if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
    return L"Le pilote n'a pas pu être décompressé.";
  WaitForSingleObject(pi.hProcess, 60000);
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  if (!FilesOk(dir)) return L"Les fichiers du pilote ne sont pas ceux attendus : installation refusée.";
  if (dirOut) *dirOut = dir.wstring();
  return {};
}

// (elevated) Checked again here: the folder is the user's.
int InstallElevated(const std::wstring& dirIn) {
  const fs::path dir = dirIn;
  if (!FilesOk(dir)) return 2;
  CreateDirectoryW(kConfDir, nullptr);
  {
    std::ofstream o(fs::path(kConfDir) / L"vdd_settings.xml", std::ios::binary | std::ios::trunc);
    o << Settings(ReadFile(dir / L"vdd_settings.xml"));
    if (!o) return 3;
  }
  if (InstanceId().empty()) {  // its root device node, as devcon / nefcon make it
    HDEVINFO set = SetupDiCreateDeviceInfoList(&GUID_DEVCLASS_DISPLAY, nullptr);
    if (set == INVALID_HANDLE_VALUE) return 4;
    SP_DEVINFO_DATA d{sizeof d};
    wchar_t ids[64] = {};
    wcscpy_s(ids, kHwId);  // (multi-string: the second terminator is the array's zeroes)
    const bool ok = SetupDiCreateDeviceInfoW(set, L"Display", &GUID_DEVCLASS_DISPLAY, nullptr, nullptr,
                                             DICD_GENERATE_ID, &d) &&
                    SetupDiSetDeviceRegistryPropertyW(set, &d, SPDRP_HARDWAREID, (const BYTE*)ids,
                                                      (DWORD)((wcslen(ids) + 2) * sizeof(wchar_t))) &&
                    SetupDiCallClassInstaller(DIF_REGISTERDEVICE, set, &d);
    SetupDiDestroyDeviceInfoList(set);
    if (!ok) return 5;
  }
  BOOL reboot = FALSE;
  const std::wstring inf = (dir / L"MttVDD.inf").wstring();
  if (!UpdateDriverForPlugAndPlayDevicesW(nullptr, kHwId, inf.c_str(), INSTALLFLAG_FORCE, &reboot)) return 6;
  return 0;
}

int UninstallElevated() {
  int rc = 0;
  ForEachDevice([&](HDEVINFO set, SP_DEVINFO_DATA& d) {
    if (!SetupDiCallClassInstaller(DIF_REMOVE, set, &d)) rc = 7;
  });
  // Its package in the driver store (oemN.inf naming its catalog).
  wchar_t win[MAX_PATH];
  GetWindowsDirectoryW(win, MAX_PATH);
  std::error_code ec;
  for (const auto& e : fs::directory_iterator(fs::path(win) / L"INF", ec)) {
    const std::wstring n = e.path().filename().wstring();
    if (_wcsnicmp(n.c_str(), L"oem", 3) || e.path().extension() != L".inf") continue;
    std::string text = ReadFile(e.path());
    std::string ascii;  // (UTF-16 or ANSI: the letters alone)
    for (char ch : text)
      if (ch) ascii += (char)std::tolower((unsigned char)ch);
    if (ascii.find("mttvdd.cat") != std::string::npos && !SetupUninstallOEMInfW(n.c_str(), SUOI_FORCEDELETE, nullptr))
      rc = 8;
  }
  DeleteFileW((fs::path(kConfDir) / L"vdd_settings.xml").c_str());
  RemoveDirectoryW(kConfDir);  // (only if nothing else is in it)
  return rc;
}

namespace {

struct Config {
  std::vector<DISPLAYCONFIG_PATH_INFO> paths;
  std::vector<DISPLAYCONFIG_MODE_INFO> modes;
};

bool Query(Config& c) {
  for (int tries = 0; tries < 3; ++tries) {
    UINT32 np = 0, nm = 0;
    if (GetDisplayConfigBufferSizes(QDC_ALL_PATHS, &np, &nm) != ERROR_SUCCESS) return false;
    c.paths.resize(np);
    c.modes.resize(nm);
    const LONG r = QueryDisplayConfig(QDC_ALL_PATHS, &np, c.paths.data(), &nm, c.modes.data(), nullptr);
    if (r == ERROR_INSUFFICIENT_BUFFER) continue;  // (changed meanwhile)
    if (r != ERROR_SUCCESS) return false;
    c.paths.resize(np);
    c.modes.resize(nm);
    return true;
  }
  return false;
}

std::wstring Upper(std::wstring s) {
  for (auto& ch : s) ch = (wchar_t)std::towupper(ch);
  return s;
}

// The paths on the driver's adapter: its device interface path names its
// instance ("\\?\ROOT#DISPLAY#0002#{...}").
bool OnVdd(const LUID& adapter, const std::wstring& key) {
  DISPLAYCONFIG_ADAPTER_NAME a{};
  a.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADAPTER_NAME;
  a.header.size = sizeof a;
  a.header.adapterId = adapter;
  if (DisplayConfigGetDeviceInfo(&a.header) != ERROR_SUCCESS) return false;
  return Upper(a.adapterDevicePath).find(key) != std::wstring::npos;
}

std::wstring GdiName(const DISPLAYCONFIG_PATH_INFO& p) {
  DISPLAYCONFIG_SOURCE_DEVICE_NAME s{};
  s.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
  s.header.size = sizeof s;
  s.header.adapterId = p.sourceInfo.adapterId;
  s.header.id = p.sourceInfo.id;
  return DisplayConfigGetDeviceInfo(&s.header) == ERROR_SUCCESS ? s.viewGdiDeviceName : L"";
}

std::wstring VddKey() {
  std::wstring id = InstanceId();
  std::replace(id.begin(), id.end(), L'\\', L'#');
  return id.empty() ? L"" : L"\\" + Upper(id) + L"#";  // (in its adapter's path: \\?\ROOT#DISPLAY#0002#{...})
}

// `paths` applied with only the modes they use (indices remapped).
LONG Apply(std::vector<DISPLAYCONFIG_PATH_INFO> paths, const std::vector<DISPLAYCONFIG_MODE_INFO>& all, UINT32 flags) {
  std::vector<DISPLAYCONFIG_MODE_INFO> modes;
  auto take = [&](UINT32& idx) {
    if (idx == DISPLAYCONFIG_PATH_MODE_IDX_INVALID || idx >= all.size()) return;
    modes.push_back(all[idx]);
    idx = (UINT32)modes.size() - 1;
  };
  for (auto& p : paths) {
    take(p.sourceInfo.modeInfoIdx);
    take(p.targetInfo.modeInfoIdx);
  }
  return SetDisplayConfig((UINT32)paths.size(), paths.data(), (UINT32)modes.size(), modes.data(),
                          SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES | flags);
}

// Where the user left the virtual screen (Windows' display settings: its
// place, its orientation). Windows keeps one layout per set of connected
// screens, and the virtual one stays connected while off: the layout saved
// when it goes off has no place for it, so its own is kept here and given
// back when it comes on again.
constexpr wchar_t kPlaceKey[] = L"Software\\WiiUDRCDongle\\SecondScreen";
struct Place {
  LONG x = 0, y = 0;
  DWORD w = 0, h = 0, rotation = 0, scaling = 0;
};

void SavePlace(const Place& p) {
  const DWORD v[] = {(DWORD)p.x, (DWORD)p.y, p.w, p.h, p.rotation, p.scaling};
  const wchar_t* names[] = {L"X", L"Y", L"Width", L"Height", L"Rotation", L"Scaling"};
  for (int i = 0; i < 6; ++i) RegSetKeyValueW(HKEY_CURRENT_USER, kPlaceKey, names[i], REG_DWORD, &v[i], 4);
}

bool LoadPlace(Place& p) {
  DWORD* out[] = {(DWORD*)&p.x, (DWORD*)&p.y, &p.w, &p.h, &p.rotation, &p.scaling};
  const wchar_t* names[] = {L"X", L"Y", L"Width", L"Height", L"Rotation", L"Scaling"};
  for (int i = 0; i < 6; ++i) {
    DWORD n = 4;
    if (RegGetValueW(HKEY_CURRENT_USER, kPlaceKey, names[i], RRF_RT_REG_DWORD, nullptr, out[i], &n) != ERROR_SUCCESS)
      return false;
  }
  // (the pad's size, either way round)
  return (p.w == (DWORD)kWidth && p.h == (DWORD)kHeight) || (p.w == (DWORD)kHeight && p.h == (DWORD)kWidth);
}

// The other screens' rectangles (sources of the active paths).
std::vector<RECT> Screens(const std::vector<DISPLAYCONFIG_PATH_INFO>& active,
                          const std::vector<DISPLAYCONFIG_MODE_INFO>& modes) {
  std::vector<RECT> r;
  for (const auto& a : active) {
    const UINT32 i = a.sourceInfo.modeInfoIdx;
    if (i >= modes.size() || modes[i].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) continue;
    const auto& sm = modes[i].sourceMode;
    r.push_back({sm.position.x, sm.position.y, sm.position.x + (LONG)sm.width, sm.position.y + (LONG)sm.height});
  }
  return r;
}

// The place still fits the others as they are now: on none of them, against
// one of them (side by side, sharing some edge).
bool Fits(const Place& p, const std::vector<RECT>& screens) {
  const RECT me{p.x, p.y, p.x + (LONG)p.w, p.y + (LONG)p.h};
  bool touches = false;
  for (const RECT& s : screens) {
    if (me.left < s.right && s.left < me.right && me.top < s.bottom && s.top < me.bottom) return false;
    const bool rows = me.top < s.bottom && s.top < me.bottom, cols = me.left < s.right && s.left < me.right;
    if ((rows && (me.left == s.right || me.right == s.left)) || (cols && (me.top == s.bottom || me.bottom == s.top)))
      touches = true;
  }
  return touches;
}

}  // namespace

bool Active(std::wstring* gdiName) {
  const std::wstring key = VddKey();
  Config c;
  if (key.size() < 3 || !Query(c)) return false;
  for (const auto& p : c.paths)
    if ((p.flags & DISPLAYCONFIG_PATH_ACTIVE) && OnVdd(p.targetInfo.adapterId, key)) {
      if (gdiName) *gdiName = GdiName(p);
      return true;
    }
  return false;
}

std::wstring SetActive(bool on, std::wstring* gdiName) {
  const std::wstring key = VddKey();
  if (key.size() < 3) return L"Le pilote d'écran virtuel n'est pas installé.";
  Config c;
  if (!Query(c)) return L"La configuration des écrans n'a pas pu être lue.";
  std::vector<DISPLAYCONFIG_PATH_INFO> active;
  const DISPLAYCONFIG_PATH_INFO* mine = nullptr;  // on already
  for (const auto& p : c.paths)
    if (p.flags & DISPLAYCONFIG_PATH_ACTIVE) {
      if (OnVdd(p.targetInfo.adapterId, key)) mine = &p;
      else active.push_back(p);
    }
  if (!on) {
    if (!mine) return {};
    const UINT32 i = mine->sourceInfo.modeInfoIdx;
    if (i < c.modes.size() && c.modes[i].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
      const auto& sm = c.modes[i].sourceMode;
      SavePlace({sm.position.x, sm.position.y, sm.width, sm.height, (DWORD)mine->targetInfo.rotation,
                 (DWORD)mine->targetInfo.scaling});
    }
    // (saved: the PC's screens as they were, after a restart too)
    const LONG r = Apply(active, c.modes, SDC_SAVE_TO_DATABASE);
    return r == ERROR_SUCCESS ? L"" : L"L'écran virtuel n'a pas pu être éteint (" + std::to_wstring(r) + L").";
  }
  if (mine) {
    if (gdiName) *gdiName = GdiName(*mine);
    return {};
  }
  // A path of the driver's adapter whose source no other screen uses.
  const DISPLAYCONFIG_PATH_INFO* pick = nullptr;
  for (const auto& p : c.paths) {
    if (!p.targetInfo.targetAvailable || !OnVdd(p.targetInfo.adapterId, key)) continue;
    const bool used = std::any_of(active.begin(), active.end(), [&](const auto& a) {
      return a.sourceInfo.id == p.sourceInfo.id && !memcmp(&a.sourceInfo.adapterId, &p.sourceInfo.adapterId, sizeof(LUID));
    });
    if (!used) {
      pick = &p;
      break;
    }
  }
  if (!pick) return L"L'écran virtuel n'est pas disponible (pilote désactivé ?).";
  // Where the user left it, if that still fits the others; else to the right
  // of them, top-aligned with the rightmost one. Theirs never move.
  const std::vector<RECT> screens = Screens(active, c.modes);
  Place place;
  if (!LoadPlace(place) || !Fits(place, screens)) {
    place = {0, 0, (DWORD)kWidth, (DWORD)kHeight, DISPLAYCONFIG_ROTATION_IDENTITY, DISPLAYCONFIG_SCALING_IDENTITY};
    bool any = false;
    for (const RECT& s : screens)
      if (!any || s.right > place.x) place.x = s.right, place.y = s.top, any = true;
  }
  DISPLAYCONFIG_PATH_INFO p = *pick;
  p.flags = DISPLAYCONFIG_PATH_ACTIVE;
  p.targetInfo.rotation = (DISPLAYCONFIG_ROTATION)place.rotation;
  p.targetInfo.scaling = (DISPLAYCONFIG_SCALING)place.scaling;
  DISPLAYCONFIG_MODE_INFO sm{};
  sm.infoType = DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE;
  sm.id = p.sourceInfo.id;
  sm.adapterId = p.sourceInfo.adapterId;
  sm.sourceMode.width = place.w;
  sm.sourceMode.height = place.h;
  sm.sourceMode.pixelFormat = DISPLAYCONFIG_PIXELFORMAT_32BPP;
  sm.sourceMode.position = {place.x, place.y};
  std::vector<DISPLAYCONFIG_MODE_INFO> modes = c.modes;
  modes.push_back(sm);
  p.sourceInfo.modeInfoIdx = (UINT32)modes.size() - 1;
  p.targetInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
  active.push_back(p);
  const LONG r = Apply(active, modes, 0);  // (not saved: off again after a restart)
  if (r != ERROR_SUCCESS) return L"L'écran virtuel n'a pas pu être allumé (" + std::to_wstring(r) + L").";
  if (gdiName) Active(gdiName);
  return {};
}

}  // namespace win::vdd
