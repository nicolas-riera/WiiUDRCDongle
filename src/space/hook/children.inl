// Programs it starts: to the pad too.
// (part of space_hook.cpp, inside its anonymous namespace)

// ---------------------------------------------------------------- programs it starts
using CreateProcessInternalWFn = BOOL(WINAPI*)(HANDLE, LPCWSTR, LPWSTR, LPSECURITY_ATTRIBUTES, LPSECURITY_ATTRIBUTES,
                                                BOOL, DWORD, LPVOID, LPCWSTR, LPSTARTUPINFOW, LPPROCESS_INFORMATION,
                                                PHANDLE);
CreateProcessInternalWFn oCreateProcessInternalW;

std::wstring Lower(std::wstring s) {
  for (auto& c : s) c = (wchar_t)towlower(c);
  return s;
}

// The program a command line starts (app name, else its first token).
std::wstring ChildImage(LPCWSTR app, LPCWSTR cmd) {
  if (app && *app) return app;
  if (!cmd) return {};
  std::wstring c = cmd;
  size_t a = c.find_first_not_of(L" \t");
  if (a == std::wstring::npos) return {};
  if (c[a] == L'"') {
    size_t b = c.find(L'"', a + 1);
    return c.substr(a + 1, b == std::wstring::npos ? std::wstring::npos : b - a - 1);
  }
  size_t b = c.find_first_of(L" \t", a);
  return c.substr(a, b == std::wstring::npos ? std::wstring::npos : b - a);
}

bool AdoptableChild(LPCWSTR app, LPCWSTR cmd) {
  space::Shared* sh = g_sh;
  if (!sh || !sh->adoptChildren) return false;
  std::wstring c = cmd ? Lower(cmd) : L"";
  if (c.find(L"--type=") != std::wstring::npos) return false;  // (Chromium / Electron / CEF helpers)
  std::wstring img = Lower(ChildImage(app, cmd));
  std::wstring name = img.substr(img.find_last_of(L"\\/") + 1);
  static const wchar_t* kSkip[] = {L"werfault.exe", L"conhost.exe", L"crashpad_handler.exe", L"steamwebhelper.exe",
                                   L"steamerrorreporter.exe", L"steamerrorreporter64.exe", L"gldriverquery.exe",
                                   L"gldriverquery64.exe", L"vulkandriverquery.exe", L"vulkandriverquery64.exe",
                                   L"steamservice.exe", L"cmd.exe", L"reg.exe", L"rundll32.exe"};
  for (auto* s : kSkip)
    if (name == s) return false;
  if (sh->mode == space::Mode::Claim) {
    // (Steam: its own helpers live next to it; games in steamapps)
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring dir = Lower(self);
    dir = dir.substr(0, dir.find_last_of(L'\\') + 1);
    if (img.rfind(dir, 0) == 0 && img.find(L"\\steamapps\\") == std::wstring::npos) return false;
  }
  return true;
}

BOOL WINAPI HkCreateProcessInternalW(HANDLE tok, LPCWSTR app, LPWSTR cmd, LPSECURITY_ATTRIBUTES pa,
                                     LPSECURITY_ATTRIBUTES ta, BOOL inherit, DWORD flags, LPVOID env, LPCWSTR dir,
                                     LPSTARTUPINFOW si, LPPROCESS_INFORMATION pi, PHANDLE newTok) {
  if (!AdoptableChild(app, cmd))
    return oCreateProcessInternalW(tok, app, cmd, pa, ta, inherit, flags, env, dir, si, pi, newTok);
  BOOL ok = oCreateProcessInternalW(tok, app, cmd, pa, ta, inherit, flags | CREATE_SUSPENDED, env, dir, si, pi, newTok);
  if (!ok || !pi) return ok;
  space::Shared* sh = g_sh;
  std::wstring img = ChildImage(app, cmd);
  BOOL wow = FALSE;
  IsWow64Process(pi->hProcess, &wow);
  bool adopted = false;
  if (sh && !wow) {
    space::Shared init = *sh;
    init.mode = space::Mode::Full;
    init.adoptChildren = 1;
    init.claimUntil = 0;
    init.claimHwnd = 0;
    // (Steam's: the foreground it is told is not its games'; they read the pad's XInput first)
    init.focusHwnd = 0;
    init.muteVirtualPad = 0;
    init.padConnected = 0;
    space::SharedView v;  // (kept open: the host opens it by name)
    std::wstring err;
    // The host's latest build of this version if there is one, else ours.
    const wchar_t* dll = g_selfPath;
    wchar_t latest[260];
    wcsncpy_s(latest, sh->hookPath, _TRUNCATE);
    if (latest[0] && GetFileAttributesW(latest) != INVALID_FILE_ATTRIBUTES) {
      const wchar_t* a = wcsrchr(latest, L'\\');
      const wchar_t* b = wcsrchr(g_selfPath, L'\\');
      wchar_t prefix[32];
      swprintf(prefix, 32, L"space_hook-v%u-", space::kSharedVersion);
      if (a && b && !_wcsnicmp(a + 1, prefix, wcslen(prefix))) dll = latest;
    }
    if (space::CreateShared(pi->dwProcessId, &init, &v) && space::Inject(pi->hProcess, dll, v.sh, 8000, &err)) {
      adopted = true;
      LONG n = sh->childCount;
      if (n < space::kMaxChildren) {
        sh->children[n] = pi->dwProcessId;
        InterlockedIncrement(&sh->childCount);
      }
    }
    HookLog("hook: started %ls (pid %lu) %s %ls", img.c_str(), pi->dwProcessId, adopted ? "for the pad" : "ON THE PC:",
            err.c_str());
  } else {
    HookLog("hook: started %ls (pid %lu, 32-bit) on the PC", img.c_str(), pi->dwProcessId);
  }
  if (!(flags & CREATE_SUSPENDED)) ResumeThread(pi->hThread);
  return ok;
}

// A program started for the pad never changes the PC's display mode (a
// fullscreen game would switch the PC's screen): the change is reported done.
using CdsExWFn = LONG(WINAPI*)(LPCWSTR, DEVMODEW*, HWND, DWORD, LPVOID);
using CdsExAFn = LONG(WINAPI*)(LPCSTR, DEVMODEA*, HWND, DWORD, LPVOID);
CdsExWFn oCdsExW;
CdsExAFn oCdsExA;
bool PadProgram() {
  space::Shared* sh = g_sh;
  return sh && sh->mode == space::Mode::Full;
}
LONG WINAPI HkCdsExW(LPCWSTR dev, DEVMODEW* dm, HWND h, DWORD f, LPVOID p) {
  if (PadProgram()) {
    if (dm) HookLog("hook: display mode change %lux%lu refused (reported done)", dm->dmPelsWidth, dm->dmPelsHeight);
    return DISP_CHANGE_SUCCESSFUL;
  }
  return oCdsExW(dev, dm, h, f, p);
}
LONG WINAPI HkCdsExA(LPCSTR dev, DEVMODEA* dm, HWND h, DWORD f, LPVOID p) {
  if (PadProgram()) return DISP_CHANGE_SUCCESSFUL;
  return oCdsExA(dev, dm, h, f, p);
}
// Raw input in the background (RIDEV_INPUTSINK): a program started for the
// pad would get the PC's keyboard and mouse. Registered for its (pad)
// foreground only.
decltype(&RegisterRawInputDevices) oRegisterRawInputDevices;
BOOL WINAPI HkRegisterRawInputDevices(PCRAWINPUTDEVICE devs, UINT n, UINT size) {
  if (!PadProgram() || !devs || size != sizeof(RAWINPUTDEVICE) || n > 64) return oRegisterRawInputDevices(devs, n, size);
  RAWINPUTDEVICE copy[64];
  bool sink = false;
  for (UINT i = 0; i < n; ++i) {
    copy[i] = devs[i];
    // Keyboard, mouse, pointer only: a controller read in the background
    // still comes (the window of a pad program is never the PC's foreground
    // one: the Steam overlay took no controller input, games reading their
    // controller as raw input neither).
    const bool pcDevice = copy[i].usUsagePage == 0x01 && (copy[i].usUsage == 0x01 || copy[i].usUsage == 0x02 ||
                                                          copy[i].usUsage == 0x06 || copy[i].usUsage == 0x07);
    if (pcDevice && (copy[i].dwFlags & (RIDEV_INPUTSINK | RIDEV_EXINPUTSINK))) {
      copy[i].dwFlags &= ~(RIDEV_INPUTSINK | RIDEV_EXINPUTSINK);
      sink = true;
    }
  }
  if (sink) HookLog("hook: raw input in the background refused (the PC's keyboard and mouse are not the pad's)");
  return oRegisterRawInputDevices(copy, n, size);
}

decltype(&ChangeDisplaySettingsW) oCdsW;
decltype(&ChangeDisplaySettingsA) oCdsA;
LONG WINAPI HkCdsW(DEVMODEW* dm, DWORD f) { return PadProgram() ? DISP_CHANGE_SUCCESSFUL : oCdsW(dm, f); }
LONG WINAPI HkCdsA(DEVMODEA* dm, DWORD f) { return PadProgram() ? DISP_CHANGE_SUCCESSFUL : oCdsA(dm, f); }

// Leaving / hovering a pad window, as the program asks to be told
// (TrackMouseEvent): Windows would answer at once from the real cursor, which
// is not over it (winit, egui: the pointer "left" right away, every click
// ignored: ArtCraft Launcher). Played by the pad's pointer instead: the
// finger lifted, it has left.
decltype(&TrackMouseEvent) oTrackMouseEvent;
std::map<HWND, DWORD> g_mouseTrack;  // window -> TME_LEAVE / TME_HOVER asked (g_mu)
BOOL WINAPI HkTrackMouseEvent(LPTRACKMOUSEEVENT t) {
  if (!t || t->cbSize < sizeof(TRACKMOUSEEVENT) || !g_sh || !IsPad(t->hwndTrack)) return oTrackMouseEvent(t);
  std::lock_guard l(g_mu);
  if (t->dwFlags & TME_QUERY) {
    auto it = g_mouseTrack.find(t->hwndTrack);
    t->dwFlags = it == g_mouseTrack.end() ? 0 : it->second;
    return TRUE;
  }
  const DWORD f = t->dwFlags & (TME_LEAVE | TME_HOVER | TME_NONCLIENT);
  if (t->dwFlags & TME_CANCEL) {
    auto it = g_mouseTrack.find(t->hwndTrack);
    if (it != g_mouseTrack.end() && !(it->second &= ~f)) g_mouseTrack.erase(it);
  } else if (f) {
    g_mouseTrack[t->hwndTrack] |= f;
  }
  return TRUE;
}
// (the pad's pointer went away: the leave asked for, once)
void PadPointerLeft() {
  std::vector<std::pair<HWND, DWORD>> left;
  {
    std::lock_guard l(g_mu);
    for (auto& [h, f] : g_mouseTrack)
      if (f & TME_LEAVE) left.push_back({h, f});
    g_mouseTrack.clear();
  }
  for (auto& [h, f] : left) PostMessageW(h, (f & TME_NONCLIENT) ? WM_NCMOUSELEAVE : WM_MOUSELEAVE, 0, 0);
}

// Low-level keyboard / mouse hooks see (and may swallow) all the PC's input:
// a program started for the pad gets the pad's input only. Windows Sandbox's
// client, believing it had the focus, kept every key the PC typed. Reported
// installed, never installed.
using SetHookWFn = HHOOK(WINAPI*)(int, HOOKPROC, HINSTANCE, DWORD);
SetHookWFn oSetWindowsHookExW, oSetWindowsHookExA;
decltype(&UnhookWindowsHookEx) oUnhookWindowsHookEx;
std::atomic<uintptr_t> g_fakeHookNext{0x53500000};
std::set<HHOOK> g_fakeHooks;
HHOOK FakeLowLevelHook(int id) {
  HHOOK h = (HHOOK)(g_fakeHookNext += 16);
  {
    std::lock_guard l(g_mu);
    g_fakeHooks.insert(h);
  }
  HookLog("hook: low-level %s hook not installed (the PC's input is not for the pad)",
          id == WH_KEYBOARD_LL ? "keyboard" : "mouse");
  return h;
}
HHOOK WINAPI HkSetWindowsHookExW(int id, HOOKPROC p, HINSTANCE m, DWORD tid) {
  if ((id == WH_KEYBOARD_LL || id == WH_MOUSE_LL) && PadProgram()) return FakeLowLevelHook(id);
  return oSetWindowsHookExW(id, p, m, tid);
}
HHOOK WINAPI HkSetWindowsHookExA(int id, HOOKPROC p, HINSTANCE m, DWORD tid) {
  if ((id == WH_KEYBOARD_LL || id == WH_MOUSE_LL) && PadProgram()) return FakeLowLevelHook(id);
  return oSetWindowsHookExA(id, p, m, tid);
}
BOOL WINAPI HkUnhookWindowsHookEx(HHOOK h) {
  {
    std::lock_guard l(g_mu);
    if (g_fakeHooks.erase(h)) return TRUE;
  }
  return oUnhookWindowsHookEx(h);
}

// A program started for the pad asking for a program as administrator (the
// "runas" verb: WizTree, installers): Windows would ask on the PC's secure
// desktop and start it there, out of the pad's reach. Refused (as if the user
// said no), the host tells the user.
using ShellExecuteExWFn = BOOL(WINAPI*)(SHELLEXECUTEINFOW*);
ShellExecuteExWFn oShellExecuteExW;
BOOL WINAPI HkShellExecuteExW(SHELLEXECUTEINFOW* i) {
  space::Shared* sh = g_sh;
  if (sh && sh->mode == space::Mode::Full && i && i->lpVerb && !_wcsicmp(i->lpVerb, L"runas")) {
    HookLog("hook: administrator start refused: %ls", i->lpFile ? i->lpFile : L"?");
    InterlockedIncrement(&sh->elevationAsked);
    SetLastError(ERROR_CANCELLED);
    return FALSE;
  }
  return oShellExecuteExW(i);
}

// Chromium (Chrome, Edge, Electron apps, Steam's Big Picture) stops drawing a
// window it believes hidden: cloaked, or covered by other windows (its
// occlusion tracker walks the windows in z-order, and a pad window sits at the
// bottom, under the PC's). For the program, its pad windows are not cloaked
// and come first in that order.
decltype(&DwmGetWindowAttribute) oDwmGetWindowAttribute;
HRESULT WINAPI HkDwmGetWindowAttribute(HWND h, DWORD attr, PVOID pv, DWORD cb) {
  HRESULT hr = oDwmGetWindowAttribute(h, attr, pv, cb);
  // (a child of a pad window too: DWM reports it cloaked by inheritance, and
  // OneNote's page, Office's controls asked about their own child window)
  if (SUCCEEDED(hr) && attr == DWMWA_CLOAKED && pv && cb >= sizeof(DWORD) && g_sh && *(DWORD*)pv &&
      (IsPad(h) || IsPad(GetAncestor(h, GA_ROOT))))
    *(DWORD*)pv = 0;
  return hr;
}
decltype(&EnumWindows) oEnumWindows;
BOOL WINAPI HkEnumWindows(WNDENUMPROC proc, LPARAM lp) {
  if (!g_sh) return oEnumWindows(proc, lp);
  std::vector<HWND> all;
  oEnumWindows([](HWND h, LPARAM p) -> BOOL { ((std::vector<HWND>*)p)->push_back(h); return TRUE; }, (LPARAM)&all);
  {
    std::lock_guard l(g_mu);
    std::stable_partition(all.begin(), all.end(), [](HWND h) { return Find(h) != nullptr; });
  }
  for (HWND h : all)
    if (!proc(h, lp)) break;
  return TRUE;
}

template <typename T>
bool Hook(LPCWSTR mod, LPCSTR name, void* detour, T* orig) {
  if (MH_CreateHookApi(mod, name, detour, (void**)orig) != MH_OK) {
    HookLog("hook: %s not hooked", name);
    return false;
  }
  return true;
}
