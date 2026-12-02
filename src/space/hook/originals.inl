// Originals of the hooked functions, pad window geometry and placement.
// (part of space_hook.cpp, inside its anonymous namespace)

// ---------------------------------------------------------------- originals
// win32u syscall stubs: every path goes through them, user32's own internal
// calls too (a dialog created visible is shown and activated from inside
// user32 / the kernel, never through user32!ShowWindow).
using NtCreateWindowExFn = HWND(NTAPI*)(DWORD exStyle, void* cls, void* clsVer, void* name, DWORD style, int x, int y,
                                       int w, int h, HWND parent, HMENU menu, HINSTANCE inst, void* param, DWORD flags,
                                       void* a15, void* a16, void* a17);
NtCreateWindowExFn oNtCreateWindowEx;
decltype(&SetWindowPos) oSetWindowPos;  // (NtUserSetWindowPos: same signature)
decltype(&MoveWindow) oMoveWindow;      // (NtUserMoveWindow)
decltype(&ShowWindow) oShowWindow;      // (NtUserShowWindow)
decltype(&ShowWindowAsync) oShowWindowAsync;
decltype(&SetWindowPlacement) oSetWindowPlacement;
decltype(&GetWindowPlacement) oGetWindowPlacement;
decltype(&SetForegroundWindow) oNtSetForegroundWindow;
decltype(&GetWindowRect) oGetWindowRect;
decltype(&DwmGetWindowAttribute) oDwmGetWindowAttribute;
decltype(&IsZoomed) oIsZoomed;
decltype(&IsIconic) oIsIconic;
decltype(&GetForegroundWindow) oGetForegroundWindow;
decltype(&SetForegroundWindow) oSetForegroundWindow;
decltype(&BringWindowToTop) oBringWindowToTop;
decltype(&GetActiveWindow) oGetActiveWindow;
decltype(&GetCursorPos) oGetCursorPos;
decltype(&SetCursorPos) oSetCursorPos;
decltype(&ClipCursor) oClipCursor;
decltype(&GetClipCursor) oGetClipCursor;
using XInputGetStateFn = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
using XInputGetCapsFn = DWORD(WINAPI*)(DWORD, DWORD, XINPUT_CAPABILITIES*);
using SetLongFn = LONG_PTR(NTAPI*)(HWND, int, LONG_PTR, BOOL);
SetLongFn oNtSetWindowLong, oNtSetWindowLongPtr;

Managed* Find(HWND h) {
  for (auto& w : g_wins)
    if (w.h == h) return &w;
  return nullptr;
}

bool IsPad(HWND h) {  // a pad window of ours, or a child of one
  if (!h) return false;
  std::lock_guard l(g_mu);
  return Find(h) || Find(GetAncestor(h, GA_ROOT));
}
bool IsHost(HWND h) {  // another program's pad window holding one of ours
  if (!h) return false;
  std::lock_guard l(g_mu);
  if (g_hosts.count(h) && !IsWindow(h)) g_hosts.erase(h);
  return g_hosts.count(h) != 0;
}

// The program's view is the pad's: the message being handled is for a pad
// window, or every visible window of a program started for the pad is.
bool Virt() {
  space::Shared* sh = g_sh;
  if (!sh) return false;
  if (t_padCtx) return true;
  if (sh->mode != space::Mode::Full) return false;
  std::lock_guard l(g_mu);
  // (only windows really on the PC now: one hidden or gone whose event was
  // missed kept a game believing it was in the background — Sonic Racing
  // CrossWorlds muted itself)
  std::erase_if(g_pcShown, [](HWND h) { return !IsWindow(h) || !IsWindowVisible(h); });
  return g_pcShown.empty();
}

// The keyboard's state as the pad's: a program started for the pad never
// reads the PC's keys (a game polling them from its own loop: the PC's typing
// played Geometry Dash), even with a window of its own on the PC.
bool KeysVirt() {
  space::Shared* sh = g_sh;
  return sh && (t_padCtx || sh->mode == space::Mode::Full);
}

bool IsTopLevel(HWND h) {
  if (!IsWindow(h)) return false;
  if (GetWindowLongW(h, GWL_STYLE) & WS_CHILD) return false;
  HWND parent = GetAncestor(h, GA_PARENT);
  return parent == GetDesktopWindow();  // (message-only windows have another parent)
}

void Cloak(HWND h) {
  BOOL on = TRUE;
  DwmSetWindowAttribute(h, DWMWA_CLOAK, &on, sizeof on);
}

void PublishWindows() {
  space::Shared* sh = g_sh;
  if (!sh) return;
  std::lock_guard l(g_mu);
  uint32_t n = 0;
  for (auto& w : g_wins) {
    if (n >= (uint32_t)space::kMaxWindows) break;
    sh->windows[n++] = {(uint64_t)(uintptr_t)w.h, w.shown ? 1u : 0u, w.popup ? 1u : 0u};
  }
  sh->windowCount = n;
  sh->mainHwnd = (uint64_t)(uintptr_t)g_main;
  InterlockedIncrement(&sh->windowsSeq);
}

// Workspace <-> screen offset of the monitor a rect is on (rcNormalPosition is
// in workspace coordinates).
POINT WorkOffset(const RECT& r) {
  MONITORINFO mi{sizeof mi};
  GetMonitorInfoW(MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST), &mi);
  return {mi.rcWork.left - mi.rcMonitor.left, mi.rcWork.top - mi.rcMonitor.top};
}

RECT VirtScreenRect(const Managed& m) {
  RECT r = m.virt.rcNormalPosition;
  POINT o = WorkOffset(r);
  OffsetRect(&r, o.x, o.y);
  if (m.virt.showCmd == SW_SHOWMAXIMIZED) {
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST), &mi);
    return mi.rcWork;  // (close enough: the frame overhang is not reported)
  }
  return r;
}

void SetVirtFromScreenRect(Managed& m, const RECT& screen) {
  RECT r = screen;
  POINT o = WorkOffset(r);
  OffsetRect(&r, -o.x, -o.y);
  m.virt.rcNormalPosition = r;
}

// Windows that take the pad's size: resizable ones, and borderless ones
// (games, Big Picture: they fill whatever they get). A fixed-size window
// (a dialog) keeps its own size: the picture is scaled to fit the pad.
Managed* Find(HWND h);
// Sized to the pad: a resizable window, or a borderless one covering a whole
// screen where the program put it (a borderless fullscreen game, Big Picture).
// Other borderless windows (splash screens, fixed layouts) keep their size:
// the capture scales them (Google Earth's splash, stretched, was drawn twice).
bool PadSized(HWND h) {
  Managed* m = Find(h);
  if (m && m->ownSize) return false;
  DWORD st = (DWORD)GetWindowLongW(h, GWL_STYLE);
  if (st & WS_THICKFRAME) return true;
  if (!(st & WS_POPUP) || (st & WS_CAPTION) == WS_CAPTION) return false;
  RECT r{};
  if (m && m->virtValid) r = VirtScreenRect(*m);
  else oGetWindowRect(h, &r);
  MONITORINFO mi{sizeof mi};
  GetMonitorInfoW(MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST), &mi);
  return r.right - r.left >= mi.rcWork.right - mi.rcWork.left - 2 &&  // (the work area at least)
         r.bottom - r.top >= mi.rcWork.bottom - mi.rcWork.top - 2;
}

// The pad's geometry, for real: client area clientW x clientH at the park spot.
void ApplyPadGeometry(HWND h) {
  space::Shared* sh = g_sh;
  if (!sh) return;
  ++t_internal;
  RECT wr, cr;
  oGetWindowRect(h, &wr);
  GetClientRect(h, &cr);
  int bw = (wr.right - wr.left) - (cr.right - cr.left);
  int bh = (wr.bottom - wr.top) - (cr.bottom - cr.top);
  // Client area at the park spot: the frame sticks out above / left of it.
  POINT c0{0, 0};
  ClientToScreen(h, &c0);
  int dx = c0.x - wr.left, dy = c0.y - wr.top;
  const bool sized = PadSized(h);
  UINT f = SWP_NOACTIVATE | SWP_NOOWNERZORDER | (sized ? 0 : SWP_NOSIZE);
  oSetWindowPos(h, HWND_BOTTOM, sh->parkX - dx, sh->parkY - dy, sh->clientW + bw, sh->clientH + bh, f);
  if (sized) {
    // Its frame computed anew meanwhile (maximized / restored: Office's
    // borders change): once more with the frame it has now.
    GetClientRect(h, &cr);
    if (cr.right != sh->clientW || cr.bottom != sh->clientH) {
      oGetWindowRect(h, &wr);
      bw = (wr.right - wr.left) - cr.right, bh = (wr.bottom - wr.top) - cr.bottom;
      c0 = {0, 0};
      ClientToScreen(h, &c0);
      dx = c0.x - wr.left, dy = c0.y - wr.top;
      oSetWindowPos(h, HWND_BOTTOM, sh->parkX - dx, sh->parkY - dy, sh->clientW + bw, sh->clientH + bh, f);
    }
  }
  if (sized) {
    // Refused (it forces its own size, as fullscreen games do): left at its
    // size, only moved off the screen's exact rectangle (a window covering a
    // whole screen may be flipped straight to it, past the composition: not
    // captured, and not hidden either).
    GetClientRect(h, &cr);
    bool moveOnly = false;
    {
    std::lock_guard l(g_mu);
    Managed* m = Find(h);
    if (m && (cr.right != sh->clientW || cr.bottom != sh->clientH)) {
      // (twice the same refusal: a window changing its style in between
      // reports a size of the moment)
      // (only borderless windows: a resizable one is never left at another size)
      const bool resizable = (GetWindowLongW(h, GWL_STYLE) & WS_THICKFRAME) != 0;
      if (!resizable && !m->ownSize && cr.right == m->refusedW && cr.bottom == m->refusedH) {
        m->ownSize = true;
        HookLog("hook: window %p keeps its own size %ldx%ld", (void*)h, cr.right, cr.bottom);
      }
      m->refusedW = cr.right, m->refusedH = cr.bottom;
      moveOnly = true;
    } else if (m) {
      m->refusedW = m->refusedH = 0;
    }
    }
    if (moveOnly) {
      oGetWindowRect(h, &wr);
      c0 = {0, 0};
      ClientToScreen(h, &c0);
      dx = c0.x - wr.left, dy = c0.y - wr.top;
      oSetWindowPos(h, HWND_BOTTOM, sh->parkX - dx, sh->parkY - dy, 0, 0,
                    SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOSIZE);
    }
    // Its size as it last heard it, if no longer its client area's: told
    // again. (Going fullscreen, Qt drops its frame first: told 870x519, the
    // frame's size, it missed the change to the pad's 854x480, Windows seeing
    // the client area unchanged then; Eden laid its game out 870x519, the
    // picture's top behind a black band, its bottom cut off.)
    GetClientRect(h, &cr);
    const LPARAM now = MAKELPARAM(cr.right, cr.bottom);
    LPARAM seen = -1;
    WPARAM kind = SIZE_RESTORED;
    {
      std::lock_guard l(g_mu);
      if (Managed* m = Find(h)) {
        seen = m->sizeSeen;
        if (m->virtValid && m->virt.showCmd == SW_SHOWMAXIMIZED) kind = SIZE_MAXIMIZED;
      }
    }
    if (seen != -1 && seen != now) {
      HookLog("hook: window %p told its size %ldx%ld again (it had %dx%d)", (void*)h, cr.right, cr.bottom,
              LOWORD(seen), HIWORD(seen));
      SendMessageTimeoutW(h, WM_SIZE, kind, now, SMTO_ABORTIFHUNG, 1000, nullptr);
    }
  }
  --t_internal;
}

void PutBackForReal(HWND h) {  // before a close: what the program believes, still cloaked
  WINDOWPLACEMENT wp;
  {
    std::lock_guard l(g_mu);
    Managed* m = Find(h);
    if (!m || !m->virtValid) return;
    wp = m->virt;
  }
  ++t_internal;  // (not under g_mu: it sends the window messages)
  // Normal position for real; "maximized" stays virtual (IsZoomed and
  // GetWindowPlacement report it): showing it maximized would activate it.
  wp.showCmd = SW_SHOWNOACTIVATE;
  wp.flags = 0;
  oSetWindowPlacement(h, &wp);
  --t_internal;
}
