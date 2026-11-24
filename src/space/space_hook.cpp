// space_hook.dll: loaded into every program launched on the GamePad
// ("Second espace"), before its first instruction runs.
//
//  - Every top-level window of the program is cloaked (DWM) the moment it is
//    created: never drawn on the PC's screens, never hit by the PC's mouse,
//    left out of Alt+Tab and the taskbar, but still composed by DWM so the
//    host can capture it (Windows.Graphics.Capture). Off-screen windows are
//    not composed: the windows are parked on a monitor instead.
//  - The main window gets the pad's size (client area); the program never
//    sees it: the placement it sets or reads (SetWindowPos, MoveWindow,
//    SetWindowPlacement, ShowWindow, GetWindowPlacement, GetWindowRect,
//    IsZoomed, IsIconic) is kept apart, so what it saves for its next run on
//    the PC is what it would have saved without us; and before the window
//    closes it is put back there for real (still cloaked).
//  - Fake focus: the program believes it is in the foreground (activation
//    messages, GetForegroundWindow, GetActiveWindow) while the PC keeps the
//    real focus. Its input comes from the host (mouse, keys, XInput user 0).
#include <windows.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <xinput.h>

#include <MinHook.h>

#include <algorithm>
#include <cstdio>
#include <mutex>
#include <vector>

#include "space/space_shared.h"

namespace {

space::Shared* g_sh = nullptr;
HANDLE g_inEvent = nullptr;
HMODULE g_self = nullptr;
std::recursive_mutex g_mu;
thread_local int t_internal = 0;  // > 0 while we move windows ourselves
POINT g_cursor{};                 // the pad's pointer, screen coordinates

struct Managed {
  HWND h;
  bool popup;            // owned / tool / menu window: not the pad's main window
  bool shown = false;
  bool subclassed = false;
  WINDOWPLACEMENT virt{sizeof(WINDOWPLACEMENT)};  // what the program believes
  bool virtValid = false;
  // Its own WS_EX_TOOLWINDOW / WS_EX_APPWINDOW: for real every top-level
  // window is a tool window (the taskbar never lists it; cloaking alone does
  // not keep it off the taskbar), what the program reads is its own choice.
  DWORD origEx = 0;
  bool origKnown = false;
};
thread_local DWORD t_createEx = 0;
thread_local bool t_creatingTop = false;
constexpr DWORD kTaskbarBits = WS_EX_TOOLWINDOW | WS_EX_APPWINDOW;
DWORD RealExStyle(DWORD wanted) { return (wanted & ~WS_EX_APPWINDOW) | WS_EX_TOOLWINDOW; }
std::vector<Managed> g_wins;
HWND g_main = nullptr;

void HookLog(const char* fmt, ...) {
  if (!g_sh) return;
  char buf[512];
  va_list a;
  va_start(a, fmt);
  vsnprintf(buf, sizeof buf, fmt, a);
  va_end(a);
  memcpy(g_sh->log, buf, sizeof buf);
  if (const char* lf = getenv("SPACE_LOG")) {
    if (FILE* f = fopen(lf, "a")) {
      fprintf(f, "%lu %s\n", GetTickCount(), buf);
      fclose(f);
    }
  }
  InterlockedIncrement(&g_sh->logSeq);
  OutputDebugStringA(buf);
}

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
decltype(&IsZoomed) oIsZoomed;
decltype(&IsIconic) oIsIconic;
decltype(&GetForegroundWindow) oGetForegroundWindow;
decltype(&SetForegroundWindow) oSetForegroundWindow;
decltype(&BringWindowToTop) oBringWindowToTop;
decltype(&GetActiveWindow) oGetActiveWindow;
decltype(&GetCursorPos) oGetCursorPos;
decltype(&SetCursorPos) oSetCursorPos;
using XInputGetStateFn = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
using XInputGetCapsFn = DWORD(WINAPI*)(DWORD, DWORD, XINPUT_CAPABILITIES*);

Managed* Find(HWND h) {
  for (auto& w : g_wins)
    if (w.h == h) return &w;
  return nullptr;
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
  if (!g_sh) return;
  std::lock_guard l(g_mu);
  uint32_t n = 0;
  for (auto& w : g_wins) {
    if (n >= (uint32_t)space::kMaxWindows) break;
    g_sh->windows[n++] = {(uint64_t)(uintptr_t)w.h, w.shown ? 1u : 0u, w.popup ? 1u : 0u};
  }
  g_sh->windowCount = n;
  g_sh->mainHwnd = (uint64_t)(uintptr_t)g_main;
  InterlockedIncrement(&g_sh->windowsSeq);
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

// The pad's geometry, for real: client area clientW x clientH at the park spot.
void ApplyPadGeometry(HWND h) {
  if (!g_sh) return;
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
  oSetWindowPos(h, HWND_BOTTOM, g_sh->parkX - dx, g_sh->parkY - dy, g_sh->clientW + bw, g_sh->clientH + bh,
                SWP_NOACTIVATE | SWP_NOOWNERZORDER);
  --t_internal;
}

void PutBackForReal(HWND h) {  // before a close: what the program believes, still cloaked
  std::lock_guard l(g_mu);
  Managed* m = Find(h);
  if (!m || !m->virtValid) return;
  ++t_internal;
  WINDOWPLACEMENT wp = m->virt;
  // Normal position for real; "maximized" stays virtual (IsZoomed and
  // GetWindowPlacement report it): showing it maximized would activate it.
  wp.showCmd = SW_SHOWNOACTIVATE;

  wp.flags = 0;
  oSetWindowPlacement(h, &wp);
  --t_internal;
}

void SendActivation(HWND h);

LRESULT CALLBACK MainSubclass(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR) {
  switch (m) {
    case WM_ACTIVATEAPP:
      if (!w) return 0;  // fake focus: never deactivated
      break;
    case WM_ACTIVATE:
      if (LOWORD(w) == WA_INACTIVE) return 0;
      break;
    case WM_NCACTIVATE:
      w = TRUE;
      break;
    case WM_MOUSEACTIVATE:
      return MA_NOACTIVATE;
    case WM_CLOSE:
    case WM_QUERYENDSESSION: {
      PutBackForReal(h);
      LRESULT r = DefSubclassProc(h, m, w, l);
      if (IsWindow(h) && m == WM_CLOSE) ApplyPadGeometry(h);  // (close cancelled)
      return r;
    }
    case WM_DESTROY:
      PutBackForReal(h);
      break;
    case WM_NCDESTROY:
      RemoveWindowSubclass(h, MainSubclass, 1);
      break;
  }
  return DefSubclassProc(h, m, w, l);
}

void ChooseMain() {
  if (g_main && IsWindow(g_main)) return;
  g_main = nullptr;
  for (auto& w : g_wins)
    if (w.shown && !w.popup) {
      g_main = w.h;
      break;
    }
}

// In-context WinEvent hook: runs in the thread that created / shows the window.
void CALLBACK OnWinEvent(HWINEVENTHOOK, DWORD ev, HWND h, LONG obj, LONG child, DWORD, DWORD) {
  if (ev == EVENT_SYSTEM_FOREGROUND) {
    // Taken anyway (granted by Windows to a freshly started program): give
    // the PC its foreground window back at once.
    HWND pc = g_sh ? (HWND)(uintptr_t)g_sh->pcForeground : nullptr;
    bool ours;
    {
      std::lock_guard l(g_mu);
      ours = Find(h) != nullptr;
    }
    if (ours && pc && IsWindow(pc)) {
      oSetForegroundWindow(pc);
      HookLog("hook: foreground taken by %p, given back to %p", (void*)h, (void*)pc);
    }
    return;
  }
  if (obj != OBJID_WINDOW || child != CHILDID_SELF || !h) return;
  if (ev == EVENT_OBJECT_CREATE) {
    if (!IsTopLevel(h)) return;
    Cloak(h);  // before it is ever shown
    std::lock_guard l(g_mu);
    if (!Find(h)) {
      Managed m{h};
      wchar_t cls[64] = {};
      GetClassNameW(h, cls, 64);
      DWORD ex = (DWORD)GetWindowLongW(h, GWL_EXSTYLE);
      if (t_creatingTop) {
        ex = t_createEx;
        m.origEx = ex;
        m.origKnown = true;
      } else {  // (created by the system: menus...)
        ex = (DWORD)GetWindowLongW(h, GWL_EXSTYLE);
        if (!(ex & WS_EX_TOOLWINDOW)) SetWindowLongW(h, GWL_EXSTYLE, (LONG)RealExStyle(ex));
      }
      m.popup = GetWindow(h, GW_OWNER) || (ex & WS_EX_TOOLWINDOW) || !wcscmp(cls, L"#32768");
      g_wins.push_back(m);
    }
    PublishWindows();
  } else if (ev == EVENT_OBJECT_DESTROY) {
    std::lock_guard l(g_mu);
    auto it = std::find_if(g_wins.begin(), g_wins.end(), [&](auto& w) { return w.h == h; });
    if (it == g_wins.end()) return;
    g_wins.erase(it);
    if (g_main == h) g_main = nullptr, ChooseMain();
    PublishWindows();
    if (g_wins.empty() && g_sh) InterlockedExchange(&g_sh->closed, 1);
  } else if (ev == EVENT_OBJECT_SHOW || ev == EVENT_OBJECT_HIDE) {
    std::lock_guard l(g_mu);
    Managed* m = Find(h);
    if (!m) return;
    m->shown = ev == EVENT_OBJECT_SHOW;
    if (m->shown && !m->popup) {
      if (!m->virtValid) {  // where it would be on the PC: as created / restored by the program
        oGetWindowPlacement(h, &m->virt);
        m->virtValid = true;
      }
      if (!m->subclassed) m->subclassed = SetWindowSubclass(h, MainSubclass, 1, 0);
      HWND before = g_main;
      ChooseMain();
      if (g_main == h) {
        ApplyPadGeometry(h);
        if (before != h) SendActivation(h);
      }
    }
    PublishWindows();
  } else if (ev == EVENT_OBJECT_LOCATIONCHANGE) {
    if (t_internal) return;
    std::lock_guard l(g_mu);
    if (h != g_main) return;
    // Moved by something we did not see (window manager, DeferWindowPos...):
    // back to the pad's geometry.
    RECT wr, cr;
    oGetWindowRect(h, &wr);
    GetClientRect(h, &cr);
    POINT c0{0, 0};
    ClientToScreen(h, &c0);
    if (c0.x != g_sh->parkX || c0.y != g_sh->parkY || cr.right != g_sh->clientW || cr.bottom != g_sh->clientH)
      ApplyPadGeometry(h);
  }
}

// ---------------------------------------------------------------- hooks
Managed* MainManaged(HWND h) {  // the program's own calls about a non-popup managed window
  if (t_internal) return nullptr;
  Managed* m = Find(h);
  if (!m || m->popup) return nullptr;
  if (!m->virtValid) {  // first call about it: where it is now is where the program put it
    oGetWindowPlacement(h, &m->virt);
    m->virtValid = true;
  }
  return m;
}

BOOL WINAPI HkSetWindowPos(HWND h, HWND after, int x, int y, int cx, int cy, UINT f) {
  std::unique_lock l(g_mu);
  Managed* m = MainManaged(h);
  if (!m) {
    l.unlock();
    // Popups of the program may be placed anywhere; they just never come on top
    // of the PC's windows (they are cloaked anyway) nor take the focus.
    if (!t_internal && Find(h)) f |= SWP_NOACTIVATE;
    return oSetWindowPos(h, after, x, y, cx, cy, f);
  }
  RECT r = VirtScreenRect(*m);
  if (!(f & SWP_NOMOVE)) OffsetRect(&r, x - r.left, y - r.top);
  if (!(f & SWP_NOSIZE)) r.right = r.left + cx, r.bottom = r.top + cy;
  if (m->virt.showCmd != SW_SHOWMAXIMIZED) SetVirtFromScreenRect(*m, r);
  l.unlock();
  // Real: only what does not concern geometry / z-order / activation.
  UINT keep = f & (SWP_SHOWWINDOW | SWP_HIDEWINDOW | SWP_FRAMECHANGED | SWP_NOREDRAW | SWP_NOCOPYBITS | SWP_DEFERERASE |
                   SWP_ASYNCWINDOWPOS);
  BOOL ok = oSetWindowPos(h, nullptr, 0, 0, 0, 0, keep | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
  if (f & SWP_FRAMECHANGED) ApplyPadGeometry(h);
  return ok;
}

BOOL WINAPI HkMoveWindow(HWND h, int x, int y, int cx, int cy, BOOL repaint) {
  {
    std::lock_guard l(g_mu);
    if (Managed* m = MainManaged(h)) {
      if (m->virt.showCmd != SW_SHOWMAXIMIZED) SetVirtFromScreenRect(*m, RECT{x, y, x + cx, y + cy});
      return TRUE;
    }
  }
  return oMoveWindow(h, x, y, cx, cy, repaint);
}

int RealShowCmd(int cmd) {
  switch (cmd) {
    case SW_HIDE: return SW_HIDE;
    case SW_MINIMIZE: case SW_SHOWMINIMIZED: case SW_SHOWMINNOACTIVE: case SW_FORCEMINIMIZE:
      return SW_SHOWNOACTIVATE;  // keeps rendering for the pad
    default: return SW_SHOWNOACTIVATE;
  }
}

BOOL WINAPI HkShowWindow(HWND h, int cmd) {
  if (getenv("SPACE_LOG")) HookLog("trace: ShowWindow %p %d internal %d (fg %p)", (void*)h, cmd, t_internal, (void*)oGetForegroundWindow());
  {
    std::unique_lock l(g_mu);
    if (Managed* m = MainManaged(h)) {
      switch (cmd) {
        case SW_MAXIMIZE: m->virt.showCmd = SW_SHOWMAXIMIZED; break;
        case SW_MINIMIZE: case SW_SHOWMINIMIZED: case SW_SHOWMINNOACTIVE: case SW_FORCEMINIMIZE:
          m->virt.showCmd = SW_SHOWMINIMIZED; break;
        case SW_RESTORE: case SW_SHOWNORMAL: m->virt.showCmd = SW_SHOWNORMAL; break;
        default: break;
      }
      l.unlock();
      return oShowWindow(h, RealShowCmd(cmd));
    }
    if (!t_internal && Find(h)) {  // a popup: shown without taking the focus
      l.unlock();
      if (cmd == SW_SHOW || cmd == SW_SHOWNORMAL || cmd == SW_RESTORE) cmd = SW_SHOWNOACTIVATE;
      return oShowWindow(h, cmd);
    }
  }
  return oShowWindow(h, cmd);
}

BOOL WINAPI HkShowWindowAsync(HWND h, int cmd) {
  {
    std::lock_guard l(g_mu);
    if (!t_internal && Find(h)) return oShowWindowAsync(h, RealShowCmd(cmd) == SW_HIDE ? SW_HIDE : SW_SHOWNOACTIVATE);
  }
  return oShowWindowAsync(h, cmd);
}

// Top-level windows are created hidden (the kernel would show and activate
// them during the creation), then shown without activation.
HWND NTAPI HkNtCreateWindowEx(DWORD exStyle, void* cls, void* clsVer, void* name, DWORD style, int x, int y, int w,
                              int h, HWND parent, HMENU menu, HINSTANCE inst, void* param, DWORD flags, void* a15,
                              void* a16, void* a17) {
  bool top = !(style & WS_CHILD) && (!parent || parent == GetDesktopWindow());
  bool show = top && (style & WS_VISIBLE);
  if (show) style &= ~WS_VISIBLE;
  bool wasCreating = t_creatingTop;
  DWORD wasEx = t_createEx;
  if (top) {
    t_creatingTop = true;
    t_createEx = exStyle;
    exStyle = RealExStyle(exStyle);
  }
  HWND r = oNtCreateWindowEx(exStyle, cls, clsVer, name, style, x, y, w, h, parent, menu, inst, param, flags, a15, a16,
                             a17);
  t_creatingTop = wasCreating;
  t_createEx = wasEx;
  if (r && show) oShowWindow(r, SW_SHOWNOACTIVATE);

  return r;
}

// Virtual focus: the program's windows are never really activated (Windows
// would give them the PC's foreground whenever the PC has been left alone
// for a while), focus and activation are played out with their messages.
using HwndFn = HWND(WINAPI*)(HWND);
HwndFn oNtSetFocus, oNtSetActiveWindow;
decltype(&GetFocus) oGetFocus;
HWND g_vfocus = nullptr, g_vactive = nullptr;

bool OursRoot(HWND h) {
  std::lock_guard l(g_mu);
  return h && Find(GetAncestor(h, GA_ROOT)) != nullptr;
}

HWND WINAPI HkNtSetFocus(HWND h) {
  HWND old = g_vfocus;
  if (h ? OursRoot(h) : OursRoot(old)) {
    if (old == h) return old;
    g_vfocus = h;
    if (old && IsWindow(old)) SendMessageW(old, WM_KILLFOCUS, (WPARAM)h, 0);
    if (h) SendMessageW(h, WM_SETFOCUS, (WPARAM)old, 0);
    return old;
  }
  return oNtSetFocus(h);
}

HWND WINAPI HkNtSetActiveWindow(HWND h) {
  if (OursRoot(h)) {
    HWND old = g_vactive;
    g_vactive = GetAncestor(h, GA_ROOT);
    return old;
  }
  return oNtSetActiveWindow(h);
}

// Mouse capture, virtual too: a real one would grab the PC's own mouse.
HwndFn oNtSetCapture;
decltype(&ReleaseCapture) oReleaseCapture;
decltype(&GetCapture) oGetCapture;
HWND g_vcapture = nullptr;

HWND WINAPI HkNtSetCapture(HWND h) {
  if (OursRoot(h)) {
    HWND old = g_vcapture;
    g_vcapture = h;
    if (old && old != h && IsWindow(old)) SendMessageW(old, WM_CAPTURECHANGED, 0, (LPARAM)h);
    return old;
  }
  return oNtSetCapture(h);
}

BOOL WINAPI HkReleaseCapture() {
  if (HWND old = g_vcapture) {
    g_vcapture = nullptr;
    if (IsWindow(old)) SendMessageW(old, WM_CAPTURECHANGED, 0, 0);
    return TRUE;
  }
  return oReleaseCapture();
}

HWND WINAPI HkGetCapture() {
  HWND c = g_vcapture;
  if (c && IsWindow(c) && GetWindowThreadProcessId(c, nullptr) == GetCurrentThreadId()) return c;
  return oGetCapture();
}

HWND WINAPI HkGetFocus() {
  HWND f = g_vfocus;
  if (f && IsWindow(f) && GetWindowThreadProcessId(f, nullptr) == GetCurrentThreadId()) return f;
  return oGetFocus();
}

void SendActivation(HWND h) {
  g_vactive = h;
  SendMessageW(h, WM_ACTIVATEAPP, TRUE, 0);
  SendMessageW(h, WM_NCACTIVATE, TRUE, 0);
  SendMessageW(h, WM_ACTIVATE, WA_ACTIVE, 0);  // (DefWindowProc / dialogs set the focus: virtual)
  if (!g_vfocus || !IsWindow(g_vfocus)) HkNtSetFocus(h);
}

BOOL WINAPI HkNtSetForegroundWindow(HWND h) {

  {
    std::lock_guard l(g_mu);
    if (Find(h)) return TRUE;
  }
  return oNtSetForegroundWindow(h);
}

// GWL_EXSTYLE as the program set it (see Managed::origEx).
using SetLongFn = LONG_PTR(NTAPI*)(HWND, int, LONG_PTR, BOOL);
SetLongFn oNtSetWindowLong, oNtSetWindowLongPtr;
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
  if (idx == GWL_EXSTYLE && !t_internal) {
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
  {
    std::unique_lock l(g_mu);
    Managed* m = Find(h);
    if (!t_internal && m && !m->popup) {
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
  {
    std::lock_guard l(g_mu);
    if (Managed* m = MainManaged(h)) {
      *wp = m->virt;
      wp->length = sizeof(WINDOWPLACEMENT);
      return TRUE;
    }
  }
  return oGetWindowPlacement(h, wp);
}

BOOL WINAPI HkGetWindowRect(HWND h, LPRECT r) {
  {
    std::lock_guard l(g_mu);
    if (Managed* m = MainManaged(h)) {
      *r = VirtScreenRect(*m);
      return TRUE;
    }
  }
  return oGetWindowRect(h, r);
}

BOOL WINAPI HkIsZoomed(HWND h) {
  {
    std::lock_guard l(g_mu);
    if (Managed* m = MainManaged(h)) return m->virt.showCmd == SW_SHOWMAXIMIZED;
  }
  return oIsZoomed(h);
}

BOOL WINAPI HkIsIconic(HWND h) {
  {
    std::lock_guard l(g_mu);
    if (Managed* m = MainManaged(h)) return m->virt.showCmd == SW_SHOWMINIMIZED;
  }
  return oIsIconic(h);
}

HWND WINAPI HkGetForegroundWindow() {
  std::lock_guard l(g_mu);
  return g_main ? g_main : oGetForegroundWindow();
}

BOOL WINAPI HkSetForegroundWindow(HWND h) {
  std::lock_guard l(g_mu);
  return Find(h) ? TRUE : oSetForegroundWindow(h);  // never steals the PC's focus
}

BOOL WINAPI HkBringWindowToTop(HWND h) {
  std::lock_guard l(g_mu);
  return Find(h) ? TRUE : oBringWindowToTop(h);
}

HWND WINAPI HkGetActiveWindow() {
  HWND a = g_vactive;
  if (a && IsWindow(a) && GetWindowThreadProcessId(a, nullptr) == GetCurrentThreadId()) return a;
  return oGetActiveWindow();
}

BOOL WINAPI HkGetCursorPos(LPPOINT p) {
  if (!p) return FALSE;
  *p = g_cursor;
  return TRUE;
}

decltype(&GetMessagePos) oGetMessagePos;
DWORD WINAPI HkGetMessagePos() {  // (the pad's pointer, as GetCursorPos)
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
  uint8_t k = g_keys[vk & 0xff];
  if ((vk == VK_CAPITAL || vk == VK_NUMLOCK || vk == VK_SCROLL)) return (SHORT)((k & 0x80 ? 0x8000 : 0) | (oGetKeyState(vk) & 1));
  return (SHORT)((k & 0x80 ? 0x8000 : 0) | (k & 1));
}
SHORT WINAPI HkGetAsyncKeyState(int vk) { return (SHORT)(g_keys[vk & 0xff] & 0x80 ? 0x8000 : 0); }
BOOL WINAPI HkGetKeyboardState(PBYTE out) {
  if (!out) return FALSE;
  memcpy(out, g_keys, 256);
  for (int vk : {VK_CAPITAL, VK_NUMLOCK, VK_SCROLL}) out[vk] = (uint8_t)((out[vk] & 0x80) | (oGetKeyState(vk) & 1));
  return TRUE;
}

BOOL WINAPI HkSetCursorPos(int x, int y) {  // the PC's pointer stays where the PC user put it
  g_cursor = {x, y};
  return TRUE;
}

// XInput: user 0 is the pad, the PC's own controllers are not seen.
XInputGetStateFn oXGetState[5];
XInputGetCapsFn oXGetCaps[5];

DWORD PadState(DWORD user, XINPUT_STATE* s) {
  if (user != 0 || !g_sh || !g_sh->padConnected) return ERROR_DEVICE_NOT_CONNECTED;
  if (!s) return ERROR_BAD_ARGUMENTS;
  space::PadState p = g_sh->pad;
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
  if (user != 0 || !g_sh || !g_sh->padConnected) return ERROR_DEVICE_NOT_CONNECTED;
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
DWORD WINAPI HkXGetState(DWORD u, XINPUT_STATE* s) { return PadState(u, s); }
template <int I>
DWORD WINAPI HkXGetCaps(DWORD u, DWORD, XINPUT_CAPABILITIES* c) { return PadCaps(u, c); }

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
    void* dummy;
    MH_CreateHook((void*)p, (void*)&HkXGetState<I>, &dummy);
    MH_EnableHook((void*)p);
  }
  if (auto p = GetProcAddress(m, "XInputGetCapabilities")) {
    MH_CreateHook((void*)p, (void*)&HkXGetCaps<I>, (void**)&oXGetCaps[I]);
    MH_EnableHook((void*)p);
  }
  HookLog("hook: XInput hooked in %ls", kXInputDlls[I]);
}

template <typename T>
bool Hook(LPCWSTR mod, LPCSTR name, void* detour, T* orig) {
  void* target = nullptr;
  if (MH_CreateHookApi(mod, name, detour, (void**)orig) != MH_OK) {
    HookLog("hook: %s not hooked", name);
    return false;
  }
  (void)target;
  return true;
}

// ---------------------------------------------------------------- input from the host
HWND ChildAt(HWND top, POINT screen) {
  HWND cur = top;
  for (;;) {
    POINT c = screen;
    ScreenToClient(cur, &c);
    HWND ch = ChildWindowFromPointEx(cur, c, CWP_SKIPINVISIBLE | CWP_SKIPTRANSPARENT);
    if (!ch || ch == cur) return cur;
    cur = ch;
  }
}

int g_buttons = 0;  // MK_* held

void Dispatch(const space::InputEvent& e) {
  HWND main;
  {
    std::lock_guard l(g_mu);
    main = g_main;
  }
  if (!main) return;
  switch (e.type) {
    case space::InputType::MouseMove:
    case space::InputType::MouseDown:
    case space::InputType::MouseUp:
    case space::InputType::Wheel: {
      POINT s{e.x, e.y};
      ClientToScreen(main, &s);
      g_cursor = s;
      HWND target = g_vcapture && IsWindow(g_vcapture) ? g_vcapture : ChildAt(main, s);
      POINT c = s;
      ScreenToClient(target, &c);
      if (getenv("SPACE_LOG") && e.type != space::InputType::MouseMove) {
        wchar_t cls[64] = {};
        GetClassNameW(target, cls, 64);
        HookLog("trace: mouse %d at %ld,%ld -> %p %ls %ld,%ld", (int)e.type, (long)e.x, (long)e.y, (void*)target, cls, c.x, c.y);
      }

      static const UINT downMsg[3] = {WM_LBUTTONDOWN, WM_RBUTTONDOWN, WM_MBUTTONDOWN};
      static const UINT upMsg[3] = {WM_LBUTTONUP, WM_RBUTTONUP, WM_MBUTTONUP};
      static const int mk[3] = {MK_LBUTTON, MK_RBUTTON, MK_MBUTTON};
      int b = std::clamp(e.button, 0, 2);
      LPARAM lp = MAKELPARAM(c.x, c.y);
      if (e.type == space::InputType::MouseMove) {
        PostMessageW(target, WM_MOUSEMOVE, g_buttons, lp);
      } else if (e.type == space::InputType::MouseDown) {
        static const UINT vkb[3] = {VK_LBUTTON, VK_RBUTTON, VK_MBUTTON};
        SetKey(vkb[b], true);
        g_buttons |= mk[b];
        PostMessageW(target, WM_MOUSEMOVE, g_buttons & ~mk[b], lp);
        PostMessageW(target, downMsg[b], g_buttons, lp);
      } else if (e.type == space::InputType::MouseUp) {
        static const UINT vkb[3] = {VK_LBUTTON, VK_RBUTTON, VK_MBUTTON};
        SetKey(vkb[b], false);
        g_buttons &= ~mk[b];
        PostMessageW(target, upMsg[b], g_buttons, lp);
      } else {
        PostMessageW(target, e.button ? WM_MOUSEHWHEEL : WM_MOUSEWHEEL, MAKEWPARAM(g_buttons, (short)e.delta),
                     MAKELPARAM(s.x, s.y));
      }
      break;
    }
    case space::InputType::KeyDown:
    case space::InputType::KeyUp:
    case space::InputType::Char: {
      GUITHREADINFO gi{sizeof gi};
      (void)gi;
      HWND focus = g_vfocus && IsWindow(g_vfocus) ? g_vfocus : main;
      UINT sc = MapVirtualKeyW(e.vk, MAPVK_VK_TO_VSC);
      if (e.type != space::InputType::Char) SetKey(e.vk, e.type == space::InputType::KeyDown);
      if (e.type == space::InputType::KeyDown) {
        PostMessageW(focus, WM_KEYDOWN, e.vk, 1 | (sc << 16));
        if (e.ch) PostMessageW(focus, WM_CHAR, e.ch, 1 | (sc << 16));
      } else if (e.type == space::InputType::KeyUp) {
        PostMessageW(focus, WM_KEYUP, e.vk, 1 | (sc << 16) | (1u << 30) | (1u << 31));
      } else if (e.ch) {
        PostMessageW(focus, WM_CHAR, e.ch, 1);
      }
      break;
    }
    case space::InputType::Activate:
      SendActivation(main);
      break;
    case space::InputType::Close: {
      std::vector<HWND> tops;
      {
        std::lock_guard l(g_mu);
        for (auto& w : g_wins)
          if (!w.popup) tops.push_back(w.h);
      }
      for (HWND h : tops) PostMessageW(h, WM_CLOSE, 0, 0);  // (put back for real on WM_CLOSE)
      break;
    }
    default: break;
  }
}

DWORD WINAPI Worker(LPVOID) {
  // In-context: the callback runs synchronously in the thread that creates the
  // window, before it can be shown.
  HWINEVENTHOOK hk1 = SetWinEventHook(EVENT_OBJECT_CREATE, EVENT_OBJECT_HIDE, g_self, OnWinEvent,
                                      GetCurrentProcessId(), 0, WINEVENT_INCONTEXT);
  HWINEVENTHOOK hk2 = SetWinEventHook(EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE, g_self, OnWinEvent,
                                      GetCurrentProcessId(), 0, WINEVENT_INCONTEXT);
  HWINEVENTHOOK hk3 = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, g_self, OnWinEvent,
                                      GetCurrentProcessId(), 0, WINEVENT_INCONTEXT);
  if (!hk1 || !hk2 || !hk3) HookLog("hook: SetWinEventHook failed %lu", GetLastError());
  if (g_sh) InterlockedExchange((LONG*)&g_sh->hookReady, 1);
  for (;;) {
    DWORD w = MsgWaitForMultipleObjects(1, &g_inEvent, FALSE, 250, QS_ALLINPUT);
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
    if (w == WAIT_OBJECT_0 && g_sh) {
      while (g_sh->inTail != g_sh->inHead) {
        space::InputEvent e = g_sh->in[g_sh->inTail % space::kInputRing];
        InterlockedIncrement(&g_sh->inTail);
        Dispatch(e);
      }
    }
    HookXInput<0>();
    HookXInput<1>();
    HookXInput<2>();
    HookXInput<3>();
    HookXInput<4>();
  }
}

void Init() {
  wchar_t name[64];
  swprintf(name, 64, L"%ls%lu", space::kSharedName, GetCurrentProcessId());
  HANDLE map = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name);
  if (map) g_sh = (space::Shared*)MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(space::Shared));
  swprintf(name, 64, L"%ls%lu", space::kInputEventName, GetCurrentProcessId());
  g_inEvent = OpenEventW(SYNCHRONIZE, FALSE, name);
  if (!g_inEvent) g_inEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  MH_Initialize();
  LoadLibraryW(L"user32.dll");  // (pulls win32u in)
  Hook(L"win32u", "NtUserCreateWindowEx", (void*)HkNtCreateWindowEx, &oNtCreateWindowEx);
  Hook(L"win32u", "NtUserSetWindowPos", (void*)HkSetWindowPos, &oSetWindowPos);
  Hook(L"win32u", "NtUserMoveWindow", (void*)HkMoveWindow, &oMoveWindow);
  Hook(L"win32u", "NtUserShowWindow", (void*)HkShowWindow, &oShowWindow);
  Hook(L"win32u", "NtUserShowWindowAsync", (void*)HkShowWindowAsync, &oShowWindowAsync);
  Hook(L"win32u", "NtUserSetWindowPlacement", (void*)HkSetWindowPlacement, &oSetWindowPlacement);
  Hook(L"win32u", "NtUserGetWindowPlacement", (void*)HkGetWindowPlacement, &oGetWindowPlacement);
  Hook(L"win32u", "NtUserSetForegroundWindow", (void*)HkNtSetForegroundWindow, &oNtSetForegroundWindow);
  Hook(L"win32u", "NtUserSetWindowLong", (void*)HkNtSetWindowLong, &oNtSetWindowLong);
  Hook(L"win32u", "NtUserSetWindowLongPtr", (void*)HkNtSetWindowLongPtr, &oNtSetWindowLongPtr);
  Hook(L"user32", "GetWindowLongW", (void*)HkGetWindowLongW, &oGetWindowLongW);
  Hook(L"user32", "GetWindowLongPtrW", (void*)HkGetWindowLongPtrW, &oGetWindowLongPtrW);

  Hook(L"win32u", "NtUserSetFocus", (void*)HkNtSetFocus, &oNtSetFocus);
  Hook(L"win32u", "NtUserSetActiveWindow", (void*)HkNtSetActiveWindow, &oNtSetActiveWindow);
  Hook(L"user32", "GetWindowRect", (void*)HkGetWindowRect, &oGetWindowRect);
  Hook(L"user32", "IsZoomed", (void*)HkIsZoomed, &oIsZoomed);
  Hook(L"user32", "IsIconic", (void*)HkIsIconic, &oIsIconic);
  Hook(L"user32", "GetForegroundWindow", (void*)HkGetForegroundWindow, &oGetForegroundWindow);
  Hook(L"user32", "SetForegroundWindow", (void*)HkSetForegroundWindow, &oSetForegroundWindow);
  Hook(L"user32", "BringWindowToTop", (void*)HkBringWindowToTop, &oBringWindowToTop);
  Hook(L"user32", "GetActiveWindow", (void*)HkGetActiveWindow, &oGetActiveWindow);
  Hook(L"user32", "GetFocus", (void*)HkGetFocus, &oGetFocus);
  Hook(L"win32u", "NtUserSetCapture", (void*)HkNtSetCapture, &oNtSetCapture);
  Hook(L"user32", "ReleaseCapture", (void*)HkReleaseCapture, &oReleaseCapture);
  Hook(L"user32", "GetCapture", (void*)HkGetCapture, &oGetCapture);

  Hook(L"user32", "GetCursorPos", (void*)HkGetCursorPos, &oGetCursorPos);
  Hook(L"user32", "SetCursorPos", (void*)HkSetCursorPos, &oSetCursorPos);
  Hook(L"user32", "GetMessagePos", (void*)HkGetMessagePos, &oGetMessagePos);
  Hook(L"user32", "GetKeyState", (void*)HkGetKeyState, &oGetKeyState);
  Hook(L"user32", "GetAsyncKeyState", (void*)HkGetAsyncKeyState, &oGetAsyncKeyState);
  Hook(L"user32", "GetKeyboardState", (void*)HkGetKeyboardState, &oGetKeyboardState);


  MH_EnableHook(MH_ALL_HOOKS);
  oGetCursorPos(&g_cursor);
  CloseHandle(CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr));
}

}  // namespace

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) {
    g_self = inst;
    DisableThreadLibraryCalls(inst);
    Init();
  }
  return TRUE;
}
