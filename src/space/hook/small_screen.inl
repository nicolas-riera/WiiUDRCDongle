// The pad's screen, for programs that size their window from the screen's: a
// borderless fullscreen window that keeps the monitor's size (Unity games,
// Remote Desktop in full screen) is drawn for 1920x1080 and shrunk on the pad
// (the Steam overlay in it tiny), Remote Desktop's session sized to the work
// area left a white bar where the taskbar is. Once such a window refuses the
// pad's size, the program is told every screen is the pad's (854x480 at its
// origin, no taskbar): monitor info, display settings, screen metrics and
// DXGI outputs; its windows are told the display changed, and fit it.
// Only programs started for the pad (full mode).
// (part of space_hook.cpp, inside its anonymous namespace)

void ShrinkMonitorInfo(MONITORINFO* mi) {
  space::Shared* sh = g_sh;
  if (!SmallScreen() || !sh || !mi) return;
  mi->rcMonitor.right = mi->rcMonitor.left + sh->clientW;
  mi->rcMonitor.bottom = mi->rcMonitor.top + sh->clientH;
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
  dm->dmPelsWidth = sh->clientW;
  dm->dmPelsHeight = sh->clientH;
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
    d->DesktopCoordinates.right = d->DesktopCoordinates.left + sh->clientW;
    d->DesktopCoordinates.bottom = d->DesktopCoordinates.top + sh->clientH;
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

// The program's windows told the display changed, fitted to the pad again.
DWORD WINAPI SmallScreenThread(LPVOID) {
  space::Shared* sh = g_sh;
  if (!sh) return 0;
  HookDxgiOutputs();
  g_smallScreen = true;
  std::vector<HWND> wins;
  {
    std::lock_guard l(g_mu);
    for (auto& m : g_wins)
      if (!m.popup) {
        m.ownSize = false;
        m.refusedW = m.refusedH = 0;
        wins.push_back(m.h);
      }
  }
  HookLog("hook: a window keeps the screen's size: the program's screens are the pad's (%ldx%ld)", sh->clientW,
          sh->clientH);
  for (HWND h : wins) {
    PostMessageW(h, WM_DISPLAYCHANGE, 32, MAKELPARAM(sh->clientW, sh->clientH));
    PostMessageW(h, WM_SETTINGCHANGE, SPI_SETWORKAREA, 0);
  }
  // (a window that does not follow on its own is sized again: its program
  // now finds the pad's size is the screen's)
  Sleep(500);
  for (HWND h : wins)
    if (IsWindow(h)) ApplyPadGeometry(h);
  return 0;
}

void StartSmallScreen() {
  space::Shared* sh = g_sh;
  if (!sh || sh->mode != space::Mode::Full || g_smallScreenAsked.exchange(true)) return;
  CloseHandle(CreateThread(nullptr, 0, SmallScreenThread, nullptr, 0, nullptr));
}

void HookSmallScreen() {
  Hook(L"user32", "GetMonitorInfoW", (void*)HkGetMonitorInfoW, &oGetMonitorInfoW);
  Hook(L"user32", "GetMonitorInfoA", (void*)HkGetMonitorInfoA, &oGetMonitorInfoA);
  Hook(L"user32", "EnumDisplaySettingsExW", (void*)HkEnumDsExW, &oEnumDsExW);
  Hook(L"user32", "EnumDisplaySettingsExA", (void*)HkEnumDsExA, &oEnumDsExA);
  Hook(L"user32", "EnumDisplaySettingsW", (void*)HkEnumDsW, &oEnumDsW);
  Hook(L"user32", "EnumDisplaySettingsA", (void*)HkEnumDsA, &oEnumDsA);
}
