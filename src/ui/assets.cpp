#include "ui/assets.h"

#include <windows.h>
#include <shlobj.h>

#include <fstream>
#include <regex>
#include <sstream>
#include <vector>

namespace fs = std::filesystem;

namespace ui {

namespace {
bool Exists(const fs::path& p) {
  std::error_code ec;
  return fs::exists(p, ec);
}

fs::path KnownFolder(REFKNOWNFOLDERID id) {
  PWSTR p = nullptr;
  fs::path r;
  if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &p))) r = p;
  CoTaskMemFree(p);
  return r;
}

// mlc01 location of a Cemu install: <mlc_path> in settings.xml, else <dir>\mlc01.
fs::path MlcOf(const fs::path& cemuDir) {
  for (const fs::path& settings : {cemuDir / "settings.xml", KnownFolder(FOLDERID_RoamingAppData) / "Cemu" / "settings.xml"}) {
    std::ifstream f(settings);
    if (!f) continue;
    std::stringstream ss;
    ss << f.rdbuf();
    std::smatch m;
    std::string s = ss.str();
    if (std::regex_search(s, m, std::regex("<mlc_path>([^<]+)</mlc_path>"))) {
      fs::path p = fs::u8path(m[1].str());
      if (Exists(p / "sys")) return p;
    }
  }
  if (Exists(cemuDir / "mlc01" / "sys")) return cemuDir / "mlc01";
  return {};
}

// Title ids of the Wii U Menu per region (JPN, USA, EUR) and the shared font.
const char* kMenuTitles[] = {"10040000", "10040100", "10040200"};

fs::path FirstExisting(const fs::path& mlc, const char* hi, std::initializer_list<const char*> los, const fs::path& rel) {
  for (const char* lo : los) {
    fs::path p = mlc / "sys" / "title" / hi / lo / "content" / rel;
    if (Exists(p)) return p;
  }
  return {};
}
}  // namespace

namespace {
// Where Cemu keeps them.
WiiAssets FindInCemu(const fs::path& hint) {
  std::vector<fs::path> candidates;
  if (!hint.empty()) candidates.push_back(hint);
  candidates.push_back(KnownFolder(FOLDERID_RoamingAppData) / "Cemu");
  candidates.push_back(KnownFolder(FOLDERID_LocalAppData) / "Cemu");
  candidates.push_back(KnownFolder(FOLDERID_ProgramFiles) / "Cemu");
  DWORD drives = GetLogicalDrives();
  for (int i = 0; i < 26; ++i) {
    if (!(drives & (1u << i))) continue;
    wchar_t root[] = {(wchar_t)(L'A' + i), L':', L'\\', 0};
    UINT type = GetDriveTypeW(root);
    if (type != DRIVE_FIXED) continue;
    for (const wchar_t* sub : {L"Cemu", L"Programmes\\Cemu", L"Programs\\Cemu", L"Program Files\\Cemu", L"Games\\Cemu",
                               L"Jeux\\Cemu", L"Emulateurs\\Cemu", L"Emulators\\Cemu"})
      candidates.push_back(fs::path(root) / sub);
  }

  WiiAssets a;
  for (auto& dir : candidates) {
    fs::path mlc = MlcOf(dir);
    if (mlc.empty()) continue;
    a.cemuDir = dir;
    a.mlc = mlc;
    break;
  }
  if (a.mlc.empty()) return a;
  a.fontStd = FirstExisting(a.mlc, "0005001b", {"10042400"}, "CafeStd.ttf");
  for (const char* t : kMenuTitles) {
    fs::path p = a.mlc / "sys" / "title" / "00050010" / t / "content" / "Common" / "Sound" / "Men" / "cafe_barista_men.bfsar";
    if (Exists(p)) {
      a.menuSounds = p;
      break;
    }
  }
  for (const char* t : kMenuTitles) {
    fs::path p = a.mlc / "sys" / "title" / "00050010" / t / "content" / "Common" / "Package" / "Men2.pack";
    if (Exists(p)) {
      a.menuPack = p;
      break;
    }
  }
  return a;
}

// Copies `from` to `to` (through a temporary file: never half a file).
bool Import(const fs::path& from, const fs::path& to) {
  if (from.empty()) return false;
  std::error_code ec;
  fs::path tmp = to;
  tmp += L".part";
  fs::copy_file(from, tmp, fs::copy_options::overwrite_existing, ec);
  if (ec) return false;
  fs::rename(tmp, to, ec);
  if (ec) fs::remove(tmp, ec);
  return !ec;
}
}  // namespace

WiiAssets FindWiiAssets(const fs::path& hint) {
  const fs::path own = KnownFolder(FOLDERID_RoamingAppData) / "WiiUDRCDongle" / "wiiu";
  const fs::path font = own / "CafeStd.ttf", sounds = own / "cafe_barista_men.bfsar", pack = own / "Men2.pack";
  if (!Exists(font) || !Exists(sounds) || !Exists(pack)) {
    WiiAssets cemu = FindInCemu(hint);
    if (cemu.found()) {
      std::error_code ec;
      fs::create_directories(own, ec);
      if (!Exists(font)) Import(cemu.fontStd, font);
      if (!Exists(sounds)) Import(cemu.menuSounds, sounds);
      if (!Exists(pack)) Import(cemu.menuPack, pack);
    }
  }
  WiiAssets a;
  if (Exists(font)) a.fontStd = font;
  if (Exists(sounds)) a.menuSounds = sounds;
  if (Exists(pack)) a.menuPack = pack;
  if (a.found()) a.mlc = own;
  return a;
}

}  // namespace ui
