#include "space/catalog.h"

#include <windows.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <propsys.h>
#include <propvarutil.h>
#include <wrl/client.h>

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "propsys.lib")

namespace space {

namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;

namespace {

std::wstring Lower(std::wstring s) {
  for (auto& c : s) c = (wchar_t)towlower(c);
  return s;
}

bool Contains(const std::wstring& hay, const wchar_t* needle) { return Lower(hay).find(needle) != std::wstring::npos; }

bool Junk(const std::wstring& name, const std::wstring& target) {
  static const wchar_t* kWords[] = {L"uninstall", L"désinstall", L"desinstall", L"uninst", L"readme", L"lisez",
                                    L"documentation", L"manual", L"manuel", L"help", L"aide", L"license", L"licence",
                                    L"release notes", L"website", L"site web", L"faq"};
  for (auto* w : kWords)
    if (Contains(name, w)) return true;
  std::wstring file = Lower(fs::path(target).filename().wstring());
  return file.rfind(L"unins", 0) == 0 || file.rfind(L"uninst", 0) == 0;
}

std::wstring Expand(const std::wstring& s) {
  wchar_t buf[MAX_PATH * 2];
  DWORD n = ExpandEnvironmentStringsW(s.c_str(), buf, MAX_PATH * 2);
  return n && n < MAX_PATH * 2 ? buf : s;
}

bool ReadLink(const fs::path& lnk, CatalogItem& it) {
  ComPtr<IShellLinkW> sl;
  if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&sl)))) return false;
  ComPtr<IPersistFile> pf;
  if (FAILED(sl.As(&pf)) || FAILED(pf->Load(lnk.c_str(), STGM_READ))) return false;
  wchar_t buf[MAX_PATH * 2] = {};
  if (FAILED(sl->GetPath(buf, MAX_PATH * 2, nullptr, SLGP_RAWPATH)) || !buf[0]) return false;
  it.target = Expand(buf);
  buf[0] = 0;
  sl->GetArguments(buf, MAX_PATH * 2);
  it.args = buf;
  buf[0] = 0;
  sl->GetWorkingDirectory(buf, MAX_PATH * 2);
  it.dir = Expand(buf);
  if (Lower(fs::path(it.target).extension().wstring()) != L".exe") return false;
  std::error_code ec;
  if (!fs::exists(it.target, ec)) {
    // 64-bit programs seen through a 32-bit view of Program Files.
    std::wstring t = it.target;
    size_t p = Lower(t).find(L"program files (x86)");
    if (p == std::wstring::npos) return false;
    t.replace(p, 19, L"Program Files");
    if (!fs::exists(t, ec)) return false;
    it.target = t;
  }
  // (no folder, or not one: VRChat Creator Companion's shortcut names its
  // exe; Explorer starts it from the exe's folder, so do we)
  if (it.dir.empty() || !fs::is_directory(it.dir, ec)) it.dir = fs::path(it.target).parent_path().wstring();
  return true;
}

bool ReadUrl(const fs::path& url, CatalogItem& it) {
  std::ifstream f(url);
  std::string line;
  while (std::getline(f, line)) {
    if (line.rfind("URL=", 0) != 0) continue;
    std::string u = line.substr(4);
    while (!u.empty() && (u.back() == '\r' || u.back() == ' ')) u.pop_back();
    if (u.rfind("steam://rungameid/", 0) != 0) return false;
    it.url.assign(u.begin(), u.end());
    return true;
  }
  return false;
}

// A packaged app's entry (its manifest's Application element) runs as a
// desktop program: full trust (Win32 packaged by the Store), not a UWP
// app (whose window ApplicationFrameHost owns).
bool FullTrust(const std::wstring& installPath, const std::wstring& appId) {
  std::ifstream f(fs::path(installPath) / L"AppxManifest.xml", std::ios::binary);
  if (!f) return false;
  std::string xml((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
  const std::string id(appId.begin(), appId.end());  // (ids are ASCII)
  for (size_t p = 0; (p = xml.find("<Application ", p)) != std::string::npos; ++p) {
    const size_t end = xml.find('>', p);
    if (end == std::string::npos) break;
    const std::string tag = xml.substr(p, end - p);
    if (tag.find("Id=\"" + id + "\"") == std::string::npos) continue;
    return tag.find("Windows.FullTrustApplication") != std::string::npos ||
           tag.find("packagedClassicApp") != std::string::npos || tag.find("win32App") != std::string::npos;
  }
  return false;
}

std::wstring ItemProp(IShellItem2* it, const wchar_t* canonical) {
  PROPERTYKEY k;
  if (FAILED(PSGetPropertyKeyFromName(canonical, &k))) return {};
  PWSTR s = nullptr;
  if (FAILED(it->GetString(k, &s)) || !s) return {};
  std::wstring r = s;
  CoTaskMemFree(s);
  return r;
}

// The Start menu's packaged apps (shell:AppsFolder), those not already there
// by a shortcut of the same name.
void AddPackagedApps(std::vector<CatalogItem>& out, std::set<std::wstring>& names) {
  ComPtr<IShellItem> folder;
  if (FAILED(SHGetKnownFolderItem(FOLDERID_AppsFolder, KF_FLAG_DEFAULT, nullptr, IID_PPV_ARGS(&folder)))) return;
  ComPtr<IEnumShellItems> en;
  if (FAILED(folder->BindToHandler(nullptr, BHID_EnumItems, IID_PPV_ARGS(&en)))) return;
  for (ComPtr<IShellItem> it; en->Next(1, it.ReleaseAndGetAddressOf(), nullptr) == S_OK;) {
    ComPtr<IShellItem2> it2;
    if (FAILED(it.As(&it2))) continue;
    const std::wstring aumid = ItemProp(it2.Get(), L"System.AppUserModel.ID");
    const size_t bang = aumid.find(L'!');
    if (bang == std::wstring::npos) continue;  // (a desktop program: its shortcut is in the list)
    PWSTR name = nullptr;
    if (FAILED(it->GetDisplayName(SIGDN_NORMALDISPLAY, &name)) || !name) continue;
    CatalogItem c;
    c.name = name;
    CoTaskMemFree(name);
    if (names.count(Lower(c.name)) || Junk(c.name, L"")) continue;
    const std::wstring path = ItemProp(it2.Get(), L"System.AppUserModel.PackageInstallPath");
    if (path.empty() || !FullTrust(path, aumid.substr(bang + 1))) continue;
    c.aumid = aumid;
    c.link = L"shell:AppsFolder\\" + aumid;
    names.insert(Lower(c.name));
    out.push_back(std::move(c));
  }
}

}  // namespace

std::vector<CatalogItem> LoadStartMenu() {
  std::vector<CatalogItem> out;
  std::set<std::wstring> seen;  // folder|name
  for (auto id : {FOLDERID_Programs, FOLDERID_CommonPrograms}) {
    PWSTR p = nullptr;
    if (FAILED(SHGetKnownFolderPath(id, 0, nullptr, &p))) continue;
    fs::path root = p;
    CoTaskMemFree(p);
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied, ec);
         it != fs::recursive_directory_iterator(); it.increment(ec)) {
      if (ec) break;
      if (!it->is_regular_file(ec)) continue;
      const fs::path& f = it->path();
      std::wstring ext = Lower(f.extension().wstring());
      if (ext != L".lnk" && ext != L".url") continue;
      CatalogItem c;
      c.name = f.stem().wstring();
      c.link = f.wstring();
      fs::path rel = fs::relative(f.parent_path(), root, ec);
      c.folder = rel.empty() || rel == L"." ? L"" : rel.begin()->wstring();  // (deeper folders: in their top one)
      if (Lower(c.folder) == L"startup" || Lower(c.folder) == L"démarrage") continue;
      bool ok = ext == L".lnk" ? ReadLink(f, c) : ReadUrl(f, c);
      if (!ok || (ext == L".lnk" && Junk(c.name, c.target))) continue;
      if (!seen.insert(Lower(c.folder) + L"|" + Lower(c.name)).second) continue;
      out.push_back(std::move(c));
    }
  }
  {
    std::set<std::wstring> names;
    for (auto& c : out) names.insert(Lower(c.name));
    AddPackagedApps(out, names);
  }
  auto key = [](const CatalogItem& c) { return Lower(c.folder.empty() ? c.name : c.folder); };
  std::sort(out.begin(), out.end(), [&](const CatalogItem& a, const CatalogItem& b) {
    std::wstring ka = key(a), kb = key(b);
    if (ka != kb) return CompareStringEx(LOCALE_NAME_USER_DEFAULT, LINGUISTIC_IGNORECASE, ka.c_str(), -1, kb.c_str(), -1,
                                         nullptr, nullptr, 0) == CSTR_LESS_THAN;
    return CompareStringEx(LOCALE_NAME_USER_DEFAULT, LINGUISTIC_IGNORECASE, a.name.c_str(), -1, b.name.c_str(), -1,
                           nullptr, nullptr, 0) == CSTR_LESS_THAN;
  });
  return out;
}

bool ShellIcon(const std::wstring& path, int size, std::vector<uint8_t>& bgra) {
  ComPtr<IShellItemImageFactory> f;
  if (FAILED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&f)))) return false;
  HBITMAP hb = nullptr;
  if (FAILED(f->GetImage({size, size}, SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK, &hb)) || !hb) return false;
  BITMAP bm{};
  GetObjectW(hb, sizeof bm, &bm);
  bool ok = false;
  if (bm.bmWidth > 0 && bm.bmHeight > 0) {
    BITMAPINFO bi{};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), bm.bmWidth, -bm.bmHeight, 1, 32, BI_RGB};
    std::vector<uint8_t> px((size_t)bm.bmWidth * bm.bmHeight * 4);
    HDC dc = GetDC(nullptr);
    ok = GetDIBits(dc, hb, 0, bm.bmHeight, px.data(), &bi, DIB_RGB_COLORS) == bm.bmHeight;
    ReleaseDC(nullptr, dc);
    if (ok) {
      // Into size x size, centred (smaller icons are not stretched).
      bgra.assign((size_t)size * size * 4, 0);
      int w = std::min<int>(bm.bmWidth, size), h = std::min<int>(bm.bmHeight, size);
      int ox = (size - w) / 2, oy = (size - h) / 2;
      bool anyAlpha = false;
      for (size_t i = 3; i < px.size(); i += 4) anyAlpha |= px[i] != 0;
      for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
          uint8_t* d = &bgra[((size_t)(y + oy) * size + x + ox) * 4];
          const uint8_t* s = &px[((size_t)y * bm.bmWidth + x) * 4];
          memcpy(d, s, 4);
          if (!anyAlpha) d[3] = 255;  // (icons without alpha: opaque)
        }
    }
  }
  DeleteObject(hb);
  return ok;
}

}  // namespace space
