// Hooks: extended style, key state, cursor, XInput, display modes, raw input, z-order.
// (part of space_hook.cpp, inside its anonymous namespace)

// GWL_EXSTYLE as the program set it (see Managed::origEx).
decltype(&GetWindowLongW) oGetWindowLongW;
decltype(&GetWindowLongPtrW) oGetWindowLongPtrW;

bool ExStyleOf(HWND h, DWORD* orig) {
  std::lock_guard l(g_mu);
  Managed* m = Find(h);
  if (!m || !m->origKnown) return false;
  *orig = m->origEx;
  return true;
}
LONG_PTR SetExStyle(SetLongFn real, HWND h, int idx, LONG_PTR v, BOOL ansi) {
  if (idx == GWL_EXSTYLE && !t_internal && g_sh) {
    std::unique_lock l(g_mu);
    if (Managed* m = Find(h); m && m->origKnown) {
      DWORD old = m->origEx;
      m->origEx = (DWORD)v;
      l.unlock();
      LONG_PTR prev = real(h, idx, (LONG_PTR)RealExStyle((DWORD)v), ansi);
      return ((DWORD)prev & ~kTaskbarBits) | (old & kTaskbarBits);
    }
  }
  return real(h, idx, v, ansi);
}
LONG_PTR NTAPI HkNtSetWindowLong(HWND h, int idx, LONG_PTR v, BOOL ansi) { return SetExStyle(oNtSetWindowLong, h, idx, v, ansi); }
LONG_PTR NTAPI HkNtSetWindowLongPtr(HWND h, int idx, LONG_PTR v, BOOL ansi) {
  return SetExStyle(oNtSetWindowLongPtr, h, idx, v, ansi);
}
LONG WINAPI HkGetWindowLongW(HWND h, int idx) {
  LONG r = oGetWindowLongW(h, idx);
  DWORD orig;
  if (idx == GWL_EXSTYLE && !t_internal && ExStyleOf(h, &orig)) r = (LONG)(((DWORD)r & ~kTaskbarBits) | (orig & kTaskbarBits));
  return r;
}
LONG_PTR WINAPI HkGetWindowLongPtrW(HWND h, int idx) {
  LONG_PTR r = oGetWindowLongPtrW(h, idx);
  DWORD orig;
  if (idx == GWL_EXSTYLE && !t_internal && ExStyleOf(h, &orig)) r = (LONG_PTR)(((DWORD)r & ~kTaskbarBits) | (orig & kTaskbarBits));
  return r;
}

BOOL WINAPI HkSetWindowPlacement(HWND h, const WINDOWPLACEMENT* wp) {
  if (g_sh && !t_internal) {
    std::unique_lock l(g_mu);
    Managed* m = Find(h);
    if (m && !m->popup) {
      m->virt = *wp;
      m->virt.length = sizeof(WINDOWPLACEMENT);
      m->virtValid = true;
      bool show = wp->showCmd != SW_HIDE;
      l.unlock();
      if (show) oShowWindow(h, SW_SHOWNOACTIVATE);
      return TRUE;
    }
  }
  return oSetWindowPlacement(h, wp);
}

BOOL WINAPI HkGetWindowPlacement(HWND h, WINDOWPLACEMENT* wp) {
  if (g_sh) {
    std::lock_guard l(g_mu);
    if (Managed* m = MainManaged(h)) {
      *wp = m->virt;
      wp->length = sizeof(WINDOWPLACEMENT);
      return TRUE;
    }
  }
  return oGetWindowPlacement(h, wp);
}

// Where the program believes its pad window is: for the window's own thread.
// Another thread (Chromium's occlusion tracker) gets the real rect, the
// pad's size: with its believed place and size (Chrome maximized), the pad
// window, first in z-order for it, covered the PC's Chrome window, which
// Chrome then stopped drawing.
// A window sized to the pad has the pad's size for real: its believed place,
// with that size (what it would get on a screen that small). Its believed
// size (the PC's screen, maximized or fullscreen) with a client area of the
// pad's made Qt lay its window out for the PC's screen: Eden running a game
// fullscreen drew its picture 1920x1032 in an 854x480 window, cut off.
BOOL WINAPI HkGetWindowRect(HWND h, LPRECT r) {
  if (SmallScreen()) return oGetWindowRect(h, r);  // (its screen is told where its windows really are: SmallRect)
  if (g_sh && GetWindowThreadProcessId(h, nullptr) == GetCurrentThreadId()) {
    std::lock_guard l(g_mu);
    if (Managed* m = MainManaged(h)) {
      *r = VirtScreenRect(*m);
      if (PadSized(h)) {
        RECT real;
        oGetWindowRect(h, &real);
        // Maximized or fullscreen (borderless): where it really is too. Qt
        // takes its frame margins from this rect and the client area's real
        // place (ClientToScreen): with the believed place it laid Eden's
        // game out 870x519 in the 854x480 window, cut off. (Its normal
        // placement, what it saves, stays the believed one.)
        const bool full = m->virt.showCmd == SW_SHOWMAXIMIZED ||
                          !(GetWindowLongW(h, GWL_STYLE) & (WS_CAPTION | WS_THICKFRAME));
        if (full) *r = real;
        else r->right = r->left + (real.right - real.left), r->bottom = r->top + (real.bottom - real.top);
        static int traced = 0;
        if (Tracing() && traced < 400 && ++traced)
          HookLog("trace: geometry: GetWindowRect %p -> %ld,%ld %ldx%ld%s", (void*)h, r->left, r->top, r->right - r->left,
                  r->bottom - r->top, full ? " (real)" : "");
      }
      return TRUE;
    }
  }
  return oGetWindowRect(h, r);
}

BOOL WINAPI HkIsZoomed(HWND h) {
  if (g_sh) {
    std::lock_guard l(g_mu);
    if (Managed* m = MainManaged(h)) return m->virt.showCmd == SW_SHOWMAXIMIZED;
  }
  return oIsZoomed(h);
}

BOOL WINAPI HkIsIconic(HWND h) {
  if (g_sh) {
    std::lock_guard l(g_mu);
    if (Managed* m = MainManaged(h)) return m->virt.showCmd == SW_SHOWMINIMIZED;
  }
  return oIsIconic(h);
}

HWND WINAPI HkGetForegroundWindow() {
  if (space::Shared* sh = g_sh; sh && sh->focusHwnd) {
    HWND f = (HWND)(uintptr_t)sh->focusHwnd;
    if (IsWindow(f)) return f;
  }
  if (Virt()) {
    std::lock_guard l(g_mu);
    if (g_main) return g_main;
  }
  return oGetForegroundWindow();
}

// (diagnostics: what a program brings forward among the pad's windows, once
// a window every 2 s)
void NoteForeground(const char* fn, HWND h) {
  if (space::Shared* s = g_sh; !s || s->mode != space::Mode::Claim) return;  // (Steam, a browser)
  static std::mutex mu;
  static HWND last = nullptr;
  static ULONGLONG at = 0;
  std::lock_guard l(mu);
  const ULONGLONG now = GetTickCount64();
  if (h == last && now - at < 2000) return;
  last = h, at = now;
  wchar_t cls[64] = {};
  GetClassNameW(h, cls, 64);
  space::Shared* sh = g_sh;
  HookLog("hook: %s(%p \"%ls\") kept on the pad's side (foreground told: %p)", fn, (void*)h, cls,
          sh ? (void*)(uintptr_t)sh->focusHwnd : nullptr);
}

BOOL WINAPI HkSetForegroundWindow(HWND h) {
  if (g_sh && (IsPad(h) || ForeignPad(h))) return NoteForeground("SetForegroundWindow", h), TRUE;  // never steals the PC's focus
  return oSetForegroundWindow(h);
}

BOOL WINAPI HkBringWindowToTop(HWND h) {
  if (g_sh && (IsPad(h) || ForeignPad(h))) return NoteForeground("BringWindowToTop", h), TRUE;
  return oBringWindowToTop(h);
}

HWND WINAPI HkGetActiveWindow() {
  if (Virt() && OnThisThread(g_vactive)) return g_vactive;
  return oGetActiveWindow();
}

BOOL WINAPI HkGetCursorPos(LPPOINT p) {
  if (!Virt()) return oGetCursorPos(p);
  if (!p) return FALSE;
  *p = g_cursor;
  return TRUE;
}

decltype(&GetMessagePos) oGetMessagePos;
DWORD WINAPI HkGetMessagePos() {  // (the pad's pointer, as GetCursorPos)
  if (!Virt()) return oGetMessagePos();
  return MAKELONG((short)g_cursor.x, (short)g_cursor.y);
}

// Keys and mouse buttons as the pad's input left them: the PC's own keyboard
// and mouse are not seen (a hidden game polling the keyboard would otherwise
// react to what is typed on the PC).
uint8_t g_keys[256];  // bit 7 down, bit 0 toggled
decltype(&GetKeyState) oGetKeyState;
decltype(&GetAsyncKeyState) oGetAsyncKeyState;
decltype(&GetKeyboardState) oGetKeyboardState;
void SetKey(UINT vk, bool down) {
  vk &= 0xff;
  if (down && !(g_keys[vk] & 0x80)) g_keys[vk] ^= 1;
  g_keys[vk] = (uint8_t)((g_keys[vk] & 1) | (down ? 0x80 : 0));
  UINT generic = vk == VK_LSHIFT || vk == VK_RSHIFT ? VK_SHIFT : vk == VK_LCONTROL || vk == VK_RCONTROL ? VK_CONTROL
                 : vk == VK_LMENU || vk == VK_RMENU ? VK_MENU : 0;
  if (generic) g_keys[generic] = (uint8_t)((g_keys[generic] & 1) | (down ? 0x80 : 0));
}
SHORT WINAPI HkGetKeyState(int vk) {
  if (!KeysVirt()) return oGetKeyState(vk);
  uint8_t k = g_keys[vk & 0xff];
  if ((vk == VK_CAPITAL || vk == VK_NUMLOCK || vk == VK_SCROLL)) return (SHORT)((k & 0x80 ? 0x8000 : 0) | (oGetKeyState(vk) & 1));
  return (SHORT)((k & 0x80 ? 0x8000 : 0) | (k & 1));
}
SHORT WINAPI HkGetAsyncKeyState(int vk) {
  if (!KeysVirt()) return oGetAsyncKeyState(vk);
  return (SHORT)(g_keys[vk & 0xff] & 0x80 ? 0x8000 : 0);
}
BOOL WINAPI HkGetKeyboardState(PBYTE out) {
  if (!KeysVirt()) return oGetKeyboardState(out);
  if (!out) return FALSE;
  memcpy(out, g_keys, 256);
  for (int vk : {VK_CAPITAL, VK_NUMLOCK, VK_SCROLL}) out[vk] = (uint8_t)((out[vk] & 0x80) | (oGetKeyState(vk) & 1));
  return TRUE;
}

// The PC's pointer is never confined by a pad program (Sonic Racing
// CrossWorlds kept it in a 854 x 480 rectangle of the PC's screen, where its
// window is parked): the confinement is the program's belief only.
bool ClipVirtual() {
  space::Shared* sh = g_sh;
  return sh && (sh->mode == space::Mode::Full || Virt());
}
BOOL WINAPI HkClipCursor(const RECT* r) {
  if (!ClipVirtual()) return oClipCursor(r);
  g_clipped = r != nullptr;
  if (r) g_clip = *r;
  return TRUE;
}
BOOL WINAPI HkGetClipCursor(LPRECT r) {
  if (!ClipVirtual() || !r) return oGetClipCursor(r);
  if (g_clipped) *r = g_clip;
  else r->left = GetSystemMetrics(SM_XVIRTUALSCREEN), r->top = GetSystemMetrics(SM_YVIRTUALSCREEN),
  r->right = r->left + GetSystemMetrics(SM_CXVIRTUALSCREEN), r->bottom = r->top + GetSystemMetrics(SM_CYVIRTUALSCREEN);
  return TRUE;
}

BOOL WINAPI HkSetCursorPos(int x, int y) {  // the PC's pointer stays where the PC user put it
  if (!Virt()) return oSetCursorPos(x, y);
  g_cursor = {x, y};
  return TRUE;
}

// XInput: user 0 is the pad, the PC's own controllers are not seen. A Steam
// game gets the real XInput instead (padConnected 2): the pad comes to it as
// the virtual controller through Steam Input, so Steam's overlay takes the
// controller from the game while it is open.
XInputGetStateFn oXGetState[5];
bool XPass() {
  space::Shared* sh = g_sh;
  return sh && sh->padConnected == 2;
}
XInputGetCapsFn oXGetCaps[5];

DWORD PadState(DWORD user, XINPUT_STATE* s) {
  space::Shared* sh = g_sh;
  if (user != 0 || !sh || !sh->padConnected) return ERROR_DEVICE_NOT_CONNECTED;
  if (!s) return ERROR_BAD_ARGUMENTS;
  space::PadState p = sh->pad;
  s->dwPacketNumber = p.packet;
  s->Gamepad.wButtons = p.buttons;
  s->Gamepad.bLeftTrigger = p.lt;
  s->Gamepad.bRightTrigger = p.rt;
  s->Gamepad.sThumbLX = p.lx;
  s->Gamepad.sThumbLY = p.ly;
  s->Gamepad.sThumbRX = p.rx;
  s->Gamepad.sThumbRY = p.ry;
  return ERROR_SUCCESS;
}
DWORD PadCaps(DWORD user, XINPUT_CAPABILITIES* c) {
  space::Shared* sh = g_sh;
  if (user != 0 || !sh || !sh->padConnected) return ERROR_DEVICE_NOT_CONNECTED;
  if (!c) return ERROR_BAD_ARGUMENTS;
  *c = {};
  c->Type = XINPUT_DEVTYPE_GAMEPAD;
  c->SubType = XINPUT_DEVSUBTYPE_GAMEPAD;
  c->Gamepad.wButtons = 0xF3FF;
  c->Gamepad.bLeftTrigger = c->Gamepad.bRightTrigger = 255;
  c->Gamepad.sThumbLX = c->Gamepad.sThumbLY = c->Gamepad.sThumbRX = c->Gamepad.sThumbRY = 32767;
  return ERROR_SUCCESS;
}
template <int I>
DWORD WINAPI HkXGetState(DWORD u, XINPUT_STATE* s) {
  if (!Virt() || XPass()) return oXGetState[I] ? oXGetState[I](u, s) : ERROR_DEVICE_NOT_CONNECTED;
  return PadState(u, s);
}
template <int I>
DWORD WINAPI HkXGetCaps(DWORD u, DWORD f, XINPUT_CAPABILITIES* c) {
  if (!Virt() || XPass()) return oXGetCaps[I] ? oXGetCaps[I](u, f, c) : ERROR_DEVICE_NOT_CONNECTED;
  return PadCaps(u, c);
}
XInputGetStateFn oXGetStateEx[5];
template <int I>
DWORD WINAPI HkXGetStateEx(DWORD u, XINPUT_STATE* s) {
  if (!Virt() || XPass()) return oXGetStateEx[I] ? oXGetStateEx[I](u, s) : ERROR_DEVICE_NOT_CONNECTED;
  return PadState(u, s);
}

const wchar_t* kXInputDlls[5] = {L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll", L"xinput1_2.dll",
                                 L"xinput1_1.dll"};
bool g_xHooked[5];

template <int I>
void HookXInput() {
  if (g_xHooked[I]) return;
  HMODULE m = GetModuleHandleW(kXInputDlls[I]);
  if (!m) return;
  g_xHooked[I] = true;
  if (auto p = GetProcAddress(m, "XInputGetState")) {
    MH_CreateHook((void*)p, (void*)&HkXGetState<I>, (void**)&oXGetState[I]);
    MH_EnableHook((void*)p);
  }
  if (auto p = GetProcAddress(m, (LPCSTR)100)) {  // XInputGetStateEx (guide button)
    MH_CreateHook((void*)p, (void*)&HkXGetStateEx<I>, (void**)&oXGetStateEx[I]);
    MH_EnableHook((void*)p);
  }
  if (auto p = GetProcAddress(m, "XInputGetCapabilities")) {
    MH_CreateHook((void*)p, (void*)&HkXGetCaps<I>, (void**)&oXGetCaps[I]);
    MH_EnableHook((void*)p);
  }
  HookLog("hook: XInput hooked in %ls", kXInputDlls[I]);
}
