// The pad's screen, for Remote Desktop: it sizes its session from the
// screen's, its work area at that (a white bar where the taskbar is, under
// its full-screen window, shrunk onto the pad). Its program is told every
// screen is the pad's (854x480 at its origin, no taskbar): monitor info,
// display settings, screen metrics and DXGI outputs; the session is the
// pad's own size, sharp. Remote Desktop clients started for the pad only.
// (Once for every fullscreen program, 494e4dc: undone, BALLxPIT rendered at
// 854x480 looked too coarse and the Steam overlay did not fit in it.)
// (part of space_hook.cpp, inside its anonymous namespace)

// Its width a multiple of 16: at the pad's 854, Remote Desktop drew only
// its session's taskbar, the desktop above stayed white (its graphics
// pipeline works in 16-pixel blocks). 848: 3 pixels of black either side.
LONG SmallW() {
  space::Shared* sh = g_sh;
  return sh ? sh->clientW & ~15 : 0;
}

// Where that screen is: where its window really is (the pad's client area,
// at the park spot), and where it is told its window is (GetWindowRect: the
// real place). Told the screen at 0,0 while its window was elsewhere, Remote
// Desktop in full screen laid its session out at the bottom of the pad, its
// connection bar under it.
RECT SmallRect() {
  space::Shared* sh = g_sh;
  if (!sh) return {};
  return {sh->parkX, sh->parkY, sh->parkX + SmallW(), sh->parkY + sh->clientH};
}

void ShrinkMonitorInfo(MONITORINFO* mi) {
  space::Shared* sh = g_sh;
  if (!SmallScreen() || !sh || !mi) return;
  mi->rcMonitor = SmallRect();
  mi->rcWork = mi->rcMonitor;
}

using GetMonitorInfoWFn = BOOL(WINAPI*)(HMONITOR, LPMONITORINFO);
using GetMonitorInfoAFn = BOOL(WINAPI*)(HMONITOR, LPMONITORINFO);
GetMonitorInfoWFn oGetMonitorInfoW;
GetMonitorInfoAFn oGetMonitorInfoA;
BOOL WINAPI HkGetMonitorInfoW(HMONITOR m, LPMONITORINFO mi) {
  const BOOL r = oGetMonitorInfoW(m, mi);
  if (r) ShrinkMonitorInfo(mi);
  return r;
}
BOOL WINAPI HkGetMonitorInfoA(HMONITOR m, LPMONITORINFO mi) {
  const BOOL r = oGetMonitorInfoA(m, mi);
  if (r) ShrinkMonitorInfo(mi);
  return r;
}

template <class DM>
void ShrinkMode(DWORD mode, DM* dm) {
  space::Shared* sh = g_sh;
  if (!SmallScreen() || !sh || !dm || (mode != ENUM_CURRENT_SETTINGS && mode != ENUM_REGISTRY_SETTINGS)) return;
  dm->dmPelsWidth = SmallW();
  dm->dmPelsHeight = sh->clientH;
  dm->dmPosition = {sh->parkX, sh->parkY};
}
using EnumDsExWFn = BOOL(WINAPI*)(LPCWSTR, DWORD, DEVMODEW*, DWORD);
using EnumDsExAFn = BOOL(WINAPI*)(LPCSTR, DWORD, DEVMODEA*, DWORD);
using EnumDsWFn = BOOL(WINAPI*)(LPCWSTR, DWORD, DEVMODEW*);
using EnumDsAFn = BOOL(WINAPI*)(LPCSTR, DWORD, DEVMODEA*);
EnumDsExWFn oEnumDsExW;
EnumDsExAFn oEnumDsExA;
EnumDsWFn oEnumDsW;
EnumDsAFn oEnumDsA;
BOOL WINAPI HkEnumDsExW(LPCWSTR d, DWORD mode, DEVMODEW* dm, DWORD f) {
  const BOOL r = oEnumDsExW(d, mode, dm, f);
  if (r) ShrinkMode(mode, dm);
  return r;
}
BOOL WINAPI HkEnumDsExA(LPCSTR d, DWORD mode, DEVMODEA* dm, DWORD f) {
  const BOOL r = oEnumDsExA(d, mode, dm, f);
  if (r) ShrinkMode(mode, dm);
  return r;
}
BOOL WINAPI HkEnumDsW(LPCWSTR d, DWORD mode, DEVMODEW* dm) {
  const BOOL r = oEnumDsW(d, mode, dm);
  if (r) ShrinkMode(mode, dm);
  return r;
}
BOOL WINAPI HkEnumDsA(LPCSTR d, DWORD mode, DEVMODEA* dm) {
  const BOOL r = oEnumDsA(d, mode, dm);
  if (r) ShrinkMode(mode, dm);
  return r;
}

// IDXGIOutput::GetDesc (vtable slot 7): its desktop rectangle.
using OutputGetDescFn = HRESULT(STDMETHODCALLTYPE*)(void*, DXGI_OUTPUT_DESC*);
OutputGetDescFn oOutputGetDesc;
HRESULT STDMETHODCALLTYPE HkOutputGetDesc(void* self, DXGI_OUTPUT_DESC* d) {
  const HRESULT hr = oOutputGetDesc(self, d);
  space::Shared* sh = g_sh;
  if (SUCCEEDED(hr) && d && sh && SmallScreen()) {
    d->DesktopCoordinates = SmallRect();
  }
  return hr;
}

void HookDxgiOutputs() {
  HMODULE dxgi = LoadLibraryW(L"dxgi.dll");
  if (!dxgi) return;
  using CreateFactoryFn = HRESULT(WINAPI*)(REFIID, void**);
  auto create = (CreateFactoryFn)GetProcAddress(dxgi, "CreateDXGIFactory1");
  IDXGIFactory1* f = nullptr;
  if (!create || FAILED(create(__uuidof(IDXGIFactory1), (void**)&f)) || !f) return;
  IDXGIAdapter1* a = nullptr;
  for (UINT i = 0; !oOutputGetDesc && f->EnumAdapters1(i, &a) == S_OK; ++i) {
    IDXGIOutput* o = nullptr;
    if (a->EnumOutputs(0, &o) == S_OK && o) {
      void* fn = (*(void***)o)[7];
      if (MH_CreateHook(fn, (void*)HkOutputGetDesc, (void**)&oOutputGetDesc) == MH_OK) MH_EnableHook(fn);
      o->Release();
    }
    a->Release();
  }
  f->Release();
}

// Remote Desktop's own programs: the classic client and the Windows App's.
bool IsRemoteDesktop() {
  wchar_t path[MAX_PATH];
  if (!GetModuleFileNameW(nullptr, path, MAX_PATH)) return false;
  const wchar_t* base = wcsrchr(path, L'\\');
  base = base ? base + 1 : path;
  return !_wcsicmp(base, L"mstsc.exe") || !_wcsicmp(base, L"msrdc.exe");
}

void HookSmallScreen() {
  Hook(L"user32", "GetMonitorInfoW", (void*)HkGetMonitorInfoW, &oGetMonitorInfoW);
  Hook(L"user32", "GetMonitorInfoA", (void*)HkGetMonitorInfoA, &oGetMonitorInfoA);
  Hook(L"user32", "EnumDisplaySettingsExW", (void*)HkEnumDsExW, &oEnumDsExW);
  Hook(L"user32", "EnumDisplaySettingsExA", (void*)HkEnumDsExA, &oEnumDsExA);
  Hook(L"user32", "EnumDisplaySettingsW", (void*)HkEnumDsW, &oEnumDsW);
  Hook(L"user32", "EnumDisplaySettingsA", (void*)HkEnumDsA, &oEnumDsA);
  if (IsRemoteDesktop()) {
    HookDxgiOutputs();
    g_smallScreen = true;
    HookLog("hook: Remote Desktop: its screens are the pad's");
  }
}
