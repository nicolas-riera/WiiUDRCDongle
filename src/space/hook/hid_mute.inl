// Steam and the virtual Pro Controller (the pad, through usbip): while the pad
// shows an app that is not Steam's, Steam reads it at rest
// (Shared::muteVirtualPad). The controller is plugged for every app of the
// Second espace (games outside Steam, the web read it), but Steam would
// drive the PC's mouse with it (its desktop configuration applies to any
// window it does not know).
// Only in steam.exe: its handles on the controller are known from their
// opening (the device's serial), their input reports neutralized as they
// complete (ReadFile at once, or GetOverlappedResult[Ex] for a pending read).
// (part of space_hook.cpp, inside its anonymous namespace)

constexpr wchar_t kVpadSerial[] = L"WIIUDRCPAD01";  // (win/switch_pro.cpp)

struct VpadRead {
  HANDLE h;
  OVERLAPPED* ol;
  uint8_t* buf;
  DWORD len;
};
std::mutex g_vpadMu;
std::vector<HANDLE> g_vpadHandles;  // (g_vpadMu) Steam's handles on the virtual controller
std::vector<VpadRead> g_vpadReads;  // (g_vpadMu) its reads still pending
std::atomic<int> g_vpadCount{0};

decltype(&CreateFileW) oCreateFileW;
decltype(&ReadFile) oReadFile;
decltype(&GetOverlappedResult) oGetOverlappedResult;
decltype(&GetOverlappedResultEx) oGetOverlappedResultEx;
decltype(&CloseHandle) oCloseHandle;
using HidSerialFn = BOOLEAN(WINAPI*)(HANDLE, PVOID, ULONG);

bool VpadHandle(HANDLE h) {
  if (!g_vpadCount) return false;
  std::lock_guard l(g_vpadMu);
  return std::find(g_vpadHandles.begin(), g_vpadHandles.end(), h) != g_vpadHandles.end();
}

// An input report as the controller sends it at rest: no button, sticks
// centred, no rotation (the accelerometer left as it is: gravity).
void MuteVpadReport(uint8_t* b, DWORD n) {
  space::Shared* sh = g_sh;
  if (!sh || !sh->muteVirtualPad || !b || n < 12) return;
  switch (b[0]) {
    case 0x21:  // subcommand reply (the state, then the reply)
    case 0x30:  // full state (+ 3 IMU samples)
    case 0x31:
      b[3] = b[4] = b[5] = 0;
      for (int s = 0; s < 2; ++s) {  // two 12-bit 2048s
        b[6 + 3 * s] = 0x00;
        b[7 + 3 * s] = 0x08;
        b[8 + 3 * s] = 0x80;
      }
      if (b[0] != 0x21)
        for (int k = 0; k < 3; ++k)
          if (13 + 12 * k + 12 <= (int)n) memset(b + 13 + 12 * k + 6, 0, 6);
      break;
    case 0x3f:  // simple HID mode: buttons, hat, 16-bit sticks
      b[1] = b[2] = 0;
      b[3] = 0x08;
      for (int i = 4; i + 1 < 12; i += 2) b[i] = 0x00, b[i + 1] = 0x80;
      break;
    default:
      break;
  }
}

void VpadReadDone(HANDLE h, OVERLAPPED* ol, DWORD got) {
  VpadRead r{};
  {
    std::lock_guard l(g_vpadMu);
    auto it = std::find_if(g_vpadReads.begin(), g_vpadReads.end(),
                           [&](const VpadRead& v) { return v.h == h && v.ol == ol; });
    if (it == g_vpadReads.end()) return;
    r = *it;
    g_vpadReads.erase(it);
  }
  MuteVpadReport(r.buf, std::min(got, r.len));
}

HANDLE WINAPI HkCreateFileW(LPCWSTR path, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp,
                            DWORD flags, HANDLE tmpl) {
  HANDLE h = oCreateFileW(path, access, share, sa, disp, flags, tmpl);
  if (h == INVALID_HANDLE_VALUE || !path || _wcsnicmp(path, L"\\\\?\\hid#", 8)) return h;
  wchar_t low[160];
  size_t i = 0;
  for (; path[i] && i + 1 < std::size(low); ++i) low[i] = (wchar_t)towlower(path[i]);
  low[i] = 0;
  if (!wcsstr(low, L"vid_057e&pid_2009")) return h;
  const DWORD err = GetLastError();
  static HidSerialFn serialFn = [] {
    HMODULE m = LoadLibraryW(L"hid.dll");
    return m ? (HidSerialFn)GetProcAddress(m, "HidD_GetSerialNumberString") : nullptr;
  }();
  wchar_t serial[64] = {};
  if (serialFn && serialFn(h, serial, sizeof serial - sizeof(wchar_t)) && !wcscmp(serial, kVpadSerial)) {
    {
      std::lock_guard l(g_vpadMu);
      g_vpadHandles.push_back(h);
      g_vpadCount = (int)g_vpadHandles.size();
    }
    // (Logged with the lock released: the trace file's fclose goes through
    // HkCloseHandle, which takes it again. Held, it killed Steam as soon as
    // Big Picture opened the controller, 2026-12-07.)
    HookLog("hook: Steam opened the virtual controller (%p)", (void*)h);
  }
  SetLastError(err);
  return h;
}

BOOL WINAPI HkReadFile(HANDLE h, LPVOID buf, DWORD len, LPDWORD read, LPOVERLAPPED ol) {
  if (!VpadHandle(h)) return oReadFile(h, buf, len, read, ol);
  if (ol) {
    std::lock_guard l(g_vpadMu);
    std::erase_if(g_vpadReads, [&](const VpadRead& v) { return v.ol == ol; });
    g_vpadReads.push_back({h, ol, (uint8_t*)buf, len});
  }
  const BOOL r = oReadFile(h, buf, len, read, ol);
  const DWORD err = GetLastError();
  if (r) {  // done at once
    const DWORD got = read ? *read : ol ? (DWORD)ol->InternalHigh : 0;
    if (ol) VpadReadDone(h, ol, got);
    else MuteVpadReport((uint8_t*)buf, got);
  } else if (ol && err != ERROR_IO_PENDING) {
    std::lock_guard l(g_vpadMu);
    std::erase_if(g_vpadReads, [&](const VpadRead& v) { return v.ol == ol; });
  }
  SetLastError(err);
  return r;
}

BOOL WINAPI HkGetOverlappedResult(HANDLE h, LPOVERLAPPED ol, LPDWORD n, BOOL wait) {
  const BOOL r = oGetOverlappedResult(h, ol, n, wait);
  if (r && ol && g_vpadCount) {
    const DWORD err = GetLastError();
    VpadReadDone(h, ol, n ? *n : (DWORD)ol->InternalHigh);
    SetLastError(err);
  }
  return r;
}

BOOL WINAPI HkGetOverlappedResultEx(HANDLE h, LPOVERLAPPED ol, LPDWORD n, DWORD ms, BOOL alertable) {
  const BOOL r = oGetOverlappedResultEx(h, ol, n, ms, alertable);
  if (r && ol && g_vpadCount) {
    const DWORD err = GetLastError();
    VpadReadDone(h, ol, n ? *n : (DWORD)ol->InternalHigh);
    SetLastError(err);
  }
  return r;
}

BOOL WINAPI HkCloseHandle(HANDLE h) {
  if (g_vpadCount && VpadHandle(h)) {
    std::lock_guard l(g_vpadMu);
    std::erase(g_vpadHandles, h);
    std::erase_if(g_vpadReads, [&](const VpadRead& v) { return v.h == h; });
    g_vpadCount = (int)g_vpadHandles.size();
  }
  return oCloseHandle(h);
}

// Keys Steam types while the pad has Big Picture / its game (the overlay's
// controller navigation, a configuration's key bindings): for the pad's
// window, never the PC's foreground one.
using SendInputFn = UINT(WINAPI*)(UINT, LPINPUT, int);
SendInputFn oNtUserSendInput;
UINT WINAPI HkNtUserSendInput(UINT n, LPINPUT in, int cb) {
  space::Shared* sh = g_sh;
  HWND focus = sh && sh->focusHwnd ? (HWND)(uintptr_t)sh->focusHwnd : nullptr;
  if (!focus || !IsWindow(focus) || !in || cb != (int)sizeof(INPUT)) return oNtUserSendInput(n, in, cb);
  DWORD pid = 0;
  GetWindowThreadProcessId(focus, &pid);
  static std::mutex mu;
  static DWORD viewPid = 0;
  static space::SharedView view;
  static ULONGLONG loggedAt = 0;
  static UINT keys = 0, others = 0;
  std::lock_guard l(mu);
  if (pid != viewPid) {
    view.Close();
    viewPid = space::OpenShared(pid, &view) ? pid : 0;
  }
  for (UINT i = 0; i < n; ++i) {
    if (in[i].type != INPUT_KEYBOARD) {
      ++others;  // (mouse: Steam's desktop configuration, the pad's apps get the touch screen)
      continue;
    }
    const KEYBDINPUT& k = in[i].ki;
    UINT vk = k.wVk;
    if (!vk && (k.dwFlags & KEYEVENTF_SCANCODE)) vk = MapVirtualKeyW(k.wScan, MAPVK_VSC_TO_VK_EX);
    if (!vk || (k.dwFlags & KEYEVENTF_UNICODE)) {
      ++others;
      continue;
    }
    space::InputEvent e{(k.dwFlags & KEYEVENTF_KEYUP) ? space::InputType::KeyUp : space::InputType::KeyDown};
    e.vk = vk;
    if (viewPid) view.Send(e);
    ++keys;
  }
  const ULONGLONG now = GetTickCount64();
  if (now - loggedAt > 3000) {
    loggedAt = now;
    HookLog("hook: Steam typed %u key events, %u other inputs, for the pad's window %p (pid %lu%s)", keys, others,
            (void*)focus, pid, viewPid ? "" : ", not joined: dropped");
    keys = others = 0;
  }
  return n;  // (none for the PC)
}

bool IsSteamClient() {
  wchar_t exe[MAX_PATH];
  if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) return false;
  const wchar_t* base = wcsrchr(exe, L'\\');
  return !_wcsicmp(base ? base + 1 : exe, L"steam.exe");
}

void HookVirtualPadReads() {
  if (!IsSteamClient()) return;
  Hook(L"kernelbase", "CreateFileW", (void*)HkCreateFileW, &oCreateFileW);
  Hook(L"kernelbase", "ReadFile", (void*)HkReadFile, &oReadFile);
  Hook(L"kernelbase", "GetOverlappedResult", (void*)HkGetOverlappedResult, &oGetOverlappedResult);
  Hook(L"kernelbase", "GetOverlappedResultEx", (void*)HkGetOverlappedResultEx, &oGetOverlappedResultEx);
  Hook(L"kernelbase", "CloseHandle", (void*)HkCloseHandle, &oCloseHandle);
  Hook(L"win32u", "NtUserSendInput", (void*)HkNtUserSendInput, &oNtUserSendInput);
}
