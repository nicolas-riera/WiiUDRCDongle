#include "ui/assets.h"

#include <windows.h>
#include <shlobj.h>

#include <cstring>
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

// The HOME Menu's (hbm) opening / closing sounds: standalone .dsp files in
// its Hbm.pack (an uncompressed SARC archive), extracted into `own`.
const char* kHomeSounds[] = {"SE_HBM_APPER", "SE_HBM_DISAPPEAR", "SE_HBM_DISAPPEAR_OFF"};
// And its waiting ring's layout (textures of the "Please wait..." ring).
const char* kWaitRing = "LoadingIcon.szs";

uint32_t Be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
uint16_t Be16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }

// The software keyboard's sounds: standalone .dsp files in its swkbd.pack.
const char* kKeyboardSounds[] = {"SE_SKB_APPEAR_KEYBOARD", "SE_SKB_BTN_MODE_CLOSE", "SE_SKB_KEY_GLYPH_DOWN",
                                 "SE_SKB_KEY_DELETE_UP",   "SE_SKB_KEY_ENTER_UP",   "SE_SKB_KEY_CAPS_ON_UP",
                                 "SE_SKB_KEY_CAPS_OFF_UP", "SE_SKB_SELECT_CURSOR",  "SE_SKB_KEY_CHANGE_UP"};

// Files of a big-endian SARC archive (header 20 B, SFAT: 12 B + 16 B per node,
// SFNT: 8 B + names): `wanted` (path in it, file name) are written into `own`.
// The number written.
int ExtractFromSarc(const fs::path& pack, const std::vector<std::pair<std::string, std::string>>& wanted,
                    const fs::path& own) {
  std::error_code ec;
  std::ifstream f(pack, std::ios::binary);
  std::vector<uint8_t> d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
  if (d.size() < 40 || memcmp(d.data(), "SARC", 4) != 0 || Be16(d.data() + 6) != 0xfeff) return 0;
  const size_t dataOff = Be32(d.data() + 12), sfat = 20;
  if (memcmp(d.data() + sfat, "SFAT", 4) != 0) return 0;
  const size_t nodes = Be16(d.data() + sfat + 6), sfnt = sfat + 12 + nodes * 16;
  if (sfnt + 8 > d.size() || dataOff > d.size()) return 0;
  int written = 0;
  for (size_t i = 0; i < nodes; ++i) {
    const uint8_t* n = d.data() + sfat + 12 + i * 16;
    uint32_t attr = Be32(n + 4), start = Be32(n + 8), end = Be32(n + 12);
    size_t nameOff = sfnt + 8 + (attr & 0xffff) * 4;
    if (!(attr >> 24) || nameOff >= dataOff || end < start || dataOff + end > d.size()) continue;
    std::string name((const char*)d.data() + nameOff, strnlen((const char*)d.data() + nameOff, dataOff - nameOff));
    for (auto& [inPack, file] : wanted) {
      if (name != inPack) continue;
      fs::path to = own / file, tmp = to;
      tmp += L".part";
      {
        std::ofstream o(tmp, std::ios::binary);
        o.write((const char*)d.data() + dataOff + start, end - start);
        if (!o) continue;
      }
      fs::rename(tmp, to, ec);
      if (!ec) ++written;
    }
  }
  return written;
}

bool ExtractKeyboardSounds(const fs::path& mlc, const fs::path& own) {
  std::error_code ec;
  for (auto& e : fs::directory_iterator(mlc / "sys" / "title" / "0005001b", ec)) {
    fs::path pack = e.path() / "content" / "00" / "swkbd" / "swkbd.pack";
    if (!Exists(pack)) continue;
    std::vector<std::pair<std::string, std::string>> wanted;
    for (const char* s : kKeyboardSounds)
      wanted.push_back({std::string("Common/Sound/swkbd/") + s + ".dsp", std::string(s) + ".dsp"});
    return ExtractFromSarc(pack, wanted, own) == (int)std::size(kKeyboardSounds);
  }
  return false;
}

bool ExtractHomeSounds(const fs::path& mlc, const fs::path& own) {
  std::error_code ec;
  fs::path pack;
  for (auto& e : fs::directory_iterator(mlc / "sys" / "title" / "00050030", ec)) {
    fs::path p = e.path() / "content" / "Common" / "Package" / "Hbm.pack";
    if (Exists(p)) {
      pack = p;
      break;
    }
  }
  if (pack.empty()) return false;
  std::vector<std::pair<std::string, std::string>> wanted;  // (in the pack, file name)
  for (const char* want : kHomeSounds)
    wanted.push_back({std::string("Common/Sound/Hbm/") + want + ".dsp", std::string(want) + ".dsp"});
  wanted.push_back({std::string("Common/Layout/") + kWaitRing, kWaitRing});
  return ExtractFromSarc(pack, wanted, own) == (int)std::size(kHomeSounds) + 1;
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

// The files embedded in the exe at build time (RCDATA 1000 + index in this
// list: the order of WIIU_ASSETS in CMakeLists.txt) are written out to `own`
// when missing or different.
static void WriteBundled(const fs::path& own) {
  static const wchar_t* kBundled[] = {L"CafeStd.ttf",      L"cafe_barista_men.bfsar", L"Men2.pack",
                                      L"SE_HBM_APPER.dsp", L"SE_HBM_DISAPPEAR.dsp",   L"SE_HBM_DISAPPEAR_OFF.dsp",
                                      L"LoadingIcon.szs",
                                      // (the software keyboard's sounds)
                                      L"SE_SKB_APPEAR_KEYBOARD.dsp", L"SE_SKB_BTN_MODE_CLOSE.dsp", L"SE_SKB_KEY_GLYPH_DOWN.dsp",
                                      L"SE_SKB_KEY_DELETE_UP.dsp", L"SE_SKB_KEY_ENTER_UP.dsp", L"SE_SKB_KEY_CAPS_ON_UP.dsp",
                                      L"SE_SKB_KEY_CAPS_OFF_UP.dsp", L"SE_SKB_SELECT_CURSOR.dsp", L"SE_SKB_KEY_CHANGE_UP.dsp"};
  for (int i = 0; i < (int)std::size(kBundled); ++i) {
    const wchar_t* name = kBundled[i];
    HRSRC r = FindResourceW(nullptr, MAKEINTRESOURCEW(1000 + i), RT_RCDATA);
    if (!r) continue;
    HGLOBAL g = LoadResource(nullptr, r);
    const void* data = g ? LockResource(g) : nullptr;
    const DWORD size = SizeofResource(nullptr, r);
    if (!data || !size) continue;
    const fs::path to = own / name;
    std::error_code ec;
    if (Exists(to) && fs::file_size(to, ec) == size) continue;
    fs::create_directories(own, ec);
    fs::path tmp = to;
    tmp += L".part";
    {
      std::ofstream o(tmp, std::ios::binary);
      o.write((const char*)data, size);
      if (!o) continue;
    }
    fs::rename(tmp, to, ec);
    if (ec) fs::remove(tmp, ec);
  }
}

WiiAssets FindWiiAssets(const fs::path& hint) {
  const fs::path own = KnownFolder(FOLDERID_RoamingAppData) / "WiiUDRCDongle" / "wiiu";
  WriteBundled(own);
  const fs::path font = own / "CafeStd.ttf", sounds = own / "cafe_barista_men.bfsar", pack = own / "Men2.pack";
  auto homeSoundsThere = [&] {
    for (const char* n : kHomeSounds)
      if (!Exists(own / (std::string(n) + ".dsp"))) return false;
    return Exists(own / kWaitRing);
  };
  auto keyboardSoundsThere = [&] {
    for (const char* n : kKeyboardSounds)
      if (!Exists(own / (std::string(n) + ".dsp"))) return false;
    return true;
  };
  if (!Exists(font) || !Exists(sounds) || !Exists(pack) || !homeSoundsThere() || !keyboardSoundsThere()) {
    WiiAssets cemu = FindInCemu(hint);
    if (cemu.found()) {
      std::error_code ec;
      fs::create_directories(own, ec);
      if (!Exists(font)) Import(cemu.fontStd, font);
      if (!Exists(sounds)) Import(cemu.menuSounds, sounds);
      if (!Exists(pack)) Import(cemu.menuPack, pack);
      if (!homeSoundsThere()) ExtractHomeSounds(cemu.mlc, own);
      if (!keyboardSoundsThere()) ExtractKeyboardSounds(cemu.mlc, own);
    }
  }
  WiiAssets a;
  if (Exists(font)) a.fontStd = font;
  if (Exists(sounds)) a.menuSounds = sounds;
  if (Exists(pack)) a.menuPack = pack;
  for (const char* n : kHomeSounds)
    if (fs::path p = own / (std::string(n) + ".dsp"); Exists(p)) a.homeSounds.push_back(p);
  for (const char* n : kKeyboardSounds)
    if (fs::path p = own / (std::string(n) + ".dsp"); Exists(p)) a.homeSounds.push_back(p);
  if (fs::path p = own / kWaitRing; Exists(p)) a.waitRing = p;
  if (a.found()) a.mlc = own;
  return a;
}

}  // namespace ui
