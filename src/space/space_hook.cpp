// space_hook.dll: put into programs whose windows go to the GamePad ("Second
// espace"): started for the pad (attached before their first instruction
// runs, every window of theirs is the pad's), or already running on the PC
// (Steam, a browser: only the windows claimed for the pad, and those they own).
//
//  - A pad window is cloaked (DWM) the moment it is created: never drawn on
//    the PC's screens, never hit by the PC's mouse, left out of Alt+Tab and
//    (created as a tool window) of the taskbar, but still composed by DWM so
//    the host can capture it (Windows.Graphics.Capture). Off-screen windows
//    are not composed: they are parked on a monitor instead.
//  - The main pad window gets the pad's size (client area); the program never
//    sees it: the placement it sets or reads (SetWindowPos, MoveWindow,
//    SetWindowPlacement, ShowWindow, GetWindowPlacement, GetWindowRect,
//    IsZoomed, IsIconic) is kept apart, so what it saves for its next run on
//    the PC is what it would have saved without us; and before the window
//    closes it is put back there for real (still cloaked).
//  - Fake focus: the program believes its pad window is in the foreground
//    (activation messages, GetForegroundWindow, GetActiveWindow, GetFocus)
//    while the PC keeps the real focus. Its input comes from the host (mouse,
//    keys, XInput user 0). In a program with windows on both sides, what it
//    asks about the cursor, keys, focus is answered for the side whose message
//    its thread is handling.
//  - Programs it starts go to the pad too when asked (games started by Steam,
//    launchers): created suspended, the module is put into them first.
#include <windows.h>
#include <shellapi.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <xinput.h>

#include <MinHook.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cwctype>
#include <mutex>
#include <map>
#include <set>
#include <vector>

#include "space/space_inject.h"

namespace {

space::Shared* volatile g_sh = nullptr;  // null: not attached (every hook passes through)
HANDLE g_inEvent = nullptr;
HMODULE g_self = nullptr;
wchar_t g_selfPath[MAX_PATH];
std::recursive_mutex g_mu;
bool g_hooked = false;
thread_local int t_internal = 0;  // > 0 while we move windows ourselves
POINT g_cursor{};                 // the pad's pointer, screen coordinates
UINT g_adoptMsg = 0;              // (registered) adopt the window on its own thread
UINT g_shownMsg = 0;              // (registered, posted) a main pad window was shown: its geometry, activation

struct Managed {
  HWND h;
  bool popup;            // owned / tool / menu window: not a pad main window
  bool shown = false;
  bool subclassed = false;
  WINDOWPLACEMENT virt{sizeof(WINDOWPLACEMENT)};  // what the program believes
  bool virtValid = false;
  // Its own WS_EX_TOOLWINDOW / WS_EX_APPWINDOW: for real every pad window is a
  // tool window (the taskbar never lists it; cloaking alone does not keep it
  // off the taskbar), what the program reads is its own choice.
  DWORD origEx = 0;
  bool origKnown = false;
  bool activated = false;  // the activation messages were sent
  bool ownSize = false;    // refuses the pad's size (a fullscreen game): kept at its own, only moved
  LONG refusedW = 0, refusedH = 0;  // the size it kept when last refusing
};
std::vector<Managed> g_wins;
HWND g_main = nullptr;
std::set<HWND> g_pcShown;     // the program's visible top-level windows on the PC
ULONGLONG g_foreignAt = 0;    // last WM_COPYDATA from another process (a launch forwarded from the PC)

// Creation in progress on this thread (top-level windows, innermost last).
struct Creating {
  DWORD ex;
  bool pad;
};
thread_local std::vector<Creating> t_creating;
// The message this thread handles is for a pad window (WH_GETMESSAGE).
thread_local bool t_padCtx = false;
thread_local bool t_ourKillFocus = false;  // a WM_KILLFOCUS of the pad's virtual focus (let through)

constexpr DWORD kTaskbarBits = WS_EX_TOOLWINDOW | WS_EX_APPWINDOW;
DWORD RealExStyle(DWORD wanted) { return (wanted & ~WS_EX_APPWINDOW) | WS_EX_TOOLWINDOW; }

void HookLog(const char* fmt, ...) {
  space::Shared* sh = g_sh;
  char buf[512];
  va_list a;
  va_start(a, fmt);
  vsnprintf(buf, sizeof buf, fmt, a);
  va_end(a);
  if (const char* lf = getenv("SPACE_LOG")) {
    if (FILE* f = fopen(lf, "a")) {
      fprintf(f, "%lu [%lu] %s\n", GetTickCount(), GetCurrentProcessId(), buf);
      fclose(f);
    }
  }
  OutputDebugStringA(buf);
  if (!sh) return;
  memcpy(sh->log, buf, sizeof buf);
  InterlockedIncrement(&sh->logSeq);
}
bool Tracing() {
  static int on = getenv("SPACE_LOG") ? 1 : 0;
  return on;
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

// The program's view is the pad's: the message being handled is for a pad
// window, or every visible window of a program started for the pad is.
bool Virt() {
  space::Shared* sh = g_sh;
  if (!sh) return false;
  if (t_padCtx) return true;
  if (sh->mode != space::Mode::Full) return false;
  std::lock_guard l(g_mu);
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

void SendActivation(HWND h);

void PadShownNow(HWND h);
// Minimize / maximize / restore of a main pad window (its own caption
// buttons, a double click on its title bar, its system menu): only what the
// program believes changes. Minimized, the pad shows its app list again (the
// program keeps running); shown again, it is restored.
Managed* MainManaged(HWND h);
bool PadSysCommand(HWND h, UINT cmd) {
  space::Shared* sh = g_sh;
  int before, now;
  {
    std::lock_guard l(g_mu);
    Managed* m = MainManaged(h);
    if (!m || !sh) return false;
    before = m->virt.showCmd;
    if (cmd == SC_MINIMIZE) {
      if (before != SW_SHOWMINIMIZED) {
        if (before == SW_SHOWMAXIMIZED) m->virt.flags |= WPF_RESTORETOMAXIMIZED;
        else m->virt.flags &= ~WPF_RESTORETOMAXIMIZED;
      }
      m->virt.showCmd = SW_SHOWMINIMIZED;
    } else if (cmd == SC_MAXIMIZE) {
      m->virt.showCmd = SW_SHOWMAXIMIZED;
    } else {  // SC_RESTORE
      m->virt.showCmd = before == SW_SHOWMINIMIZED && (m->virt.flags & WPF_RESTORETOMAXIMIZED) ? SW_SHOWMAXIMIZED
                                                                                              : SW_SHOWNORMAL;
    }
    now = m->virt.showCmd;
  }
  if (now == SW_SHOWMINIMIZED) {
    HookLog("hook: window %p minimized (pad: back to the list)", (void*)h);
    InterlockedIncrement(&sh->minimizedSeq);
    return true;
  }
  if (now != before) {
    HookLog("hook: window %p %s", (void*)h, now == SW_SHOWMAXIMIZED ? "maximized" : "restored");
    // Its frame as the program now computes it (maximized: no borders), the
    // client area still the pad's.
    ++t_internal;
    oSetWindowPos(h, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    --t_internal;
    ApplyPadGeometry(h);
    RECT cr{};
    GetClientRect(h, &cr);
    SendMessageTimeoutW(h, WM_SIZE, now == SW_SHOWMAXIMIZED ? SIZE_MAXIMIZED : SIZE_RESTORED,
                        MAKELPARAM(cr.right, cr.bottom), SMTO_ABORTIFHUNG, 2000, nullptr);
  }
  return true;
}

LRESULT CALLBACK MainSubclass(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR) {
  if (m == WM_NCDESTROY) {
    RemoveWindowSubclass(h, MainSubclass, 1);
    return DefSubclassProc(h, m, w, l);
  }
  bool ours;
  {
    std::lock_guard lk(g_mu);
    ours = Find(h) != nullptr;
  }
  // (never the program's window procedure under g_mu: its other threads may
  // wait for it while it waits for them — Access hung on exit)
  if (!ours) return DefSubclassProc(h, m, w, l);  // (given back to the PC)
  if (m == g_shownMsg && g_shownMsg && w == 0x5350) {  // (if the thread's message hook missed it)
    PadShownNow(h);
    return 0;
  }
  switch (m) {
    case WM_ACTIVATEAPP:
      if (!w) return 0;  // fake focus: never deactivated
      break;
    case WM_ACTIVATE:
      if (LOWORD(w) == WA_INACTIVE) return 0;
      break;
    case WM_KILLFOCUS:
      // The real focus going back to the PC (a game that took the foreground
      // as it started): a fullscreen game minimizes itself on it (GLFW's
      // auto-iconify: Geometry Dash). Its focus on the pad is virtual.
      if (!t_ourKillFocus) return 0;
      break;
    case WM_NCACTIVATE:
      w = TRUE;
      break;
    case WM_MOUSEACTIVATE:
      return MA_NOACTIVATE;
    case WM_SYSCOMMAND:
      switch (w & 0xFFF0) {
        case SC_MINIMIZE:
        case SC_MAXIMIZE:
        case SC_RESTORE:
          if (PadSysCommand(h, (UINT)(w & 0xFFF0))) return 0;
          break;
      }
      break;
    case WM_QUERYENDSESSION: {
      PutBackForReal(h);
      LRESULT r = DefSubclassProc(h, m, w, l);
      if (IsWindow(h) && !r) ApplyPadGeometry(h);  // (refused)
      return r;
    }
    // (WM_CLOSE: left as it is on the pad; the program may ask a question
    // first, "save the changes?", shown on the pad over its window. What it
    // reads of its placement meanwhile is what it believes; put back for real
    // at WM_DESTROY, once it really goes.)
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
  if (g_main && IsWindow(g_main)) {
    if (Managed* m = Find(g_main); m && m->shown) return;
  }
  g_main = nullptr;
  for (auto it = g_wins.rbegin(); it != g_wins.rend(); ++it)  // (the last shown)
    if (it->shown && !it->popup) {
      g_main = it->h;
      break;
    }
}

// A main window shown: placement noted now; its pad geometry and activation
// once the program handles its messages again (posted: done here, inside a
// WinEvent callback, the program's reactions to them would go unseen, as
// Windows does not report events raised during a callback).
void OnPadShown(Managed* m) {
  HWND h = m->h;
  if (!m->virtValid) {  // where it would be on the PC: as created / restored by the program
    ++t_internal;
    oGetWindowPlacement(h, &m->virt);
    --t_internal;
    m->virtValid = true;
  }
  if (!m->subclassed && GetWindowThreadProcessId(h, nullptr) == GetCurrentThreadId())
    m->subclassed = SetWindowSubclass(h, MainSubclass, 1, 0);
  PostMessageW(h, g_shownMsg, 0x5350, 0);
}

// (on the window's thread, from its message queue)
void PadShownNow(HWND h) {
  bool activate = false;
  {
    std::lock_guard l(g_mu);
    Managed* m = Find(h);
    if (!m || !m->shown || m->popup) return;
    if (!m->subclassed) m->subclassed = SetWindowSubclass(h, MainSubclass, 1, 0);
    HWND before = g_main;
    ChooseMain();
    if (g_main != h) {
      // Another one chosen meanwhile: its own geometry and activation.
      if (g_main && g_main != before) PostMessageW(g_main, g_shownMsg, 0x5350, 0);
      return;
    }
    activate = before != h || !m->activated;
    m->activated = true;
  }
  ApplyPadGeometry(h);  // (not under g_mu: it sends the window messages)
  PublishWindows();
  if (activate) SendActivation(h);
}

// Programs with windows on both sides: per-thread message hooks tell which
// side the thread is working for, and adopt windows on their own thread.
std::set<DWORD> g_hookedThreads;
void PadShownNow(HWND h);
LRESULT CALLBACK GetMsgProc(int code, WPARAM w, LPARAM l) {
  if (code == HC_ACTION && w == PM_REMOVE) {
    MSG* m = (MSG*)l;
    t_padCtx = m->hwnd && IsPad(m->hwnd);
    if (m->message == g_shownMsg && g_shownMsg && m->wParam == 0x5350) {
      PadShownNow(m->hwnd);
      m->message = WM_NULL;  // (ours: not for the program)
    }
  }
  return CallNextHookEx(nullptr, code, w, l);
}
void AdoptHere(HWND h);
LRESULT CALLBACK CallWndProc(int code, WPARAM w, LPARAM l) {
  if (code == HC_ACTION) {
    const CWPSTRUCT* c = (const CWPSTRUCT*)l;
    if (c->message == WM_COPYDATA) {
      DWORD pid = 0;
      GetWindowThreadProcessId((HWND)c->wParam, &pid);
      if (pid != GetCurrentProcessId()) g_foreignAt = GetTickCount64();
    } else if (c->message == g_adoptMsg && g_adoptMsg && c->wParam == 0x5350) {
      AdoptHere(c->hwnd);
    }
  }
  return CallNextHookEx(nullptr, code, w, l);
}
void HookThread(DWORD tid) {
  {
    std::lock_guard l(g_mu);
    if (!g_hookedThreads.insert(tid).second) return;
  }
  SetWindowsHookExW(WH_GETMESSAGE, GetMsgProc, g_self, tid);
  SetWindowsHookExW(WH_CALLWNDPROC, CallWndProc, g_self, tid);
}

// ---------------------------------------------------------------- which side a new window is on
// Titles compared without case, any kind of space alike ("Steam : mode
// Big Picture" has no-break spaces in French).
std::wstring Folded(const wchar_t* s) {
  std::wstring r;
  for (; s && *s; ++s) {
    wchar_t c = *s;
    if (c == 0xA0 || c == 0x202F || c == 0x2009 || c == 0x2007 || c == 9) c = L' ';
    r += (wchar_t)towlower(c);
  }
  return r;
}

// Claim mode, the PC's windows of the program as they were (Steam shows its
// library window when Big Picture closes, hides it when it opens): for a
// moment around a claim and a release, they are neither shown nor hidden.
// (From an attach until its claim is made or given up, then 3 s; 8 s after a
// release. Never longer: the user opens the program's windows on the PC.)
ULONGLONG g_quietUntil = 0;
bool g_quietArmed = false;  // quiet while the host's claim is pending
std::set<HWND> g_attachVisible;
std::set<HWND> g_attachAll;
std::set<HWND> g_keptHidden;  // windows whose show was left undone (quiet period): the program believes them shown  // the program's top-level windows when the host joined it
bool Quiet() {
  space::Shared* sh = g_sh;
  if (!sh || sh->mode != space::Mode::Claim) return false;
  const ULONGLONG now = GetTickCount64();
  if (g_quietArmed) {
    if (now <= sh->claimUntil) return true;
    g_quietArmed = false;
  }
  return now < g_quietUntil;
}

bool ClaimArmed(const wchar_t* title, bool consume) {
  space::Shared* sh = g_sh;
  if (!sh || GetTickCount64() > sh->claimUntil) return false;
  if (sh->claimTitle[0] && (!title || Folded(title).find(Folded(sh->claimTitle)) == std::wstring::npos)) return false;
  if (consume) {
    sh->claimUntil = 0;
    g_quietArmed = false;
    g_quietUntil = GetTickCount64() + 3000;
  }
  return true;
}

// A window the program may show as a main window (not a helper, not an IME).
bool Eligible(DWORD style, DWORD ex, int w, int h) {
  if (style & WS_CHILD) return false;
  if (ex & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) return false;
  return w == CW_USEDEFAULT || (w >= 200 && h >= 100);
}

bool PadOwner(HWND owner) {
  if (!owner) return false;
  return IsPad(owner);
}

// New top-level window, unowned or owned.
bool DecideNew(HWND owner, const wchar_t* title, DWORD style, DWORD ex, int w, int h) {
  space::Shared* sh = g_sh;
  if (!sh) return false;
  if (owner) return PadOwner(owner) || (sh->mode == space::Mode::Full && Virt());
  if (Eligible(style, ex, w, h) && ClaimArmed(title, true)) return true;
  if (sh->mode != space::Mode::Full) return false;
  // A window asked for from the PC (another instance forwarding its command
  // line): the PC's.
  if (GetTickCount64() - g_foreignAt < 3000) return false;
  return true;
}

// Reads a LARGE_UNICODE_STRING (NtUserCreateWindowEx's window name).
const wchar_t* LargeString(void* p, wchar_t* buf, size_t n) {
  struct LargeStr {
    ULONG Length;
    ULONG MaximumLength : 31;
    ULONG bAnsi : 1;
    void* Buffer;
  };
  auto* s = (LargeStr*)p;
  if (!s || s->bAnsi || !s->Buffer) return nullptr;
  size_t len = std::min<size_t>(s->Length / 2, n - 1);
  memcpy(buf, s->Buffer, len * 2);
  buf[len] = 0;
  return buf;
}

void Register(HWND h, bool popup, DWORD origEx, bool origKnown) {
  std::lock_guard l(g_mu);
  if (Find(h)) return;
  Managed m{h, popup};
  m.origEx = origEx;
  m.origKnown = origKnown;
  g_wins.push_back(m);
}

// An existing window of ours goes to the pad (claimed when shown): on its
// own thread (subclassing needs it).
void AdoptHere(HWND h) {
  if (!g_sh || !IsWindow(h)) return;
  {
    std::lock_guard l(g_mu);
    if (Find(h)) return;
  }
  Cloak(h);
  ++t_internal;
  DWORD ex = (DWORD)GetWindowLongPtrW(h, GWL_EXSTYLE);
  oNtSetWindowLongPtr(h, GWL_EXSTYLE, (LONG_PTR)RealExStyle(ex), FALSE);
  bool kept;
  {
    std::lock_guard l(g_mu);
    kept = g_keptHidden.erase(h) != 0;
  }
  // Its show was left undone while the claim was pending (shown before it
  // had the title asked for: Big Picture while Steam starts): shown now,
  // for the pad.
  if (kept && !IsWindowVisible(h)) oShowWindow(h, SW_SHOWNOACTIVATE);
  --t_internal;
  Register(h, GetWindow(h, GW_OWNER) != nullptr, ex, true);
  {
    std::lock_guard l(g_mu);
    g_pcShown.erase(h);
    Managed* m = Find(h);
    m->shown = IsWindowVisible(h) != FALSE;
    if (m->shown && !m->popup) OnPadShown(m);
  }
  HookLog("hook: window %p claimed for the pad", (void*)h);
  PublishWindows();
}
void Adopt(HWND h) {
  if (GetWindowThreadProcessId(h, nullptr) == GetCurrentThreadId()) AdoptHere(h);
  else {
    HookThread(GetWindowThreadProcessId(h, nullptr));
    SendMessageTimeoutW(h, g_adoptMsg, 0x5350, 0, SMTO_NORMAL, 2000, nullptr);
  }
}

// About to be shown, not ours yet: claimed now?
void MaybeClaimOnShow(HWND h) {
  if (!g_sh || t_internal) return;
  {
    std::lock_guard l(g_mu);
    if (Find(h)) return;
  }
  if (!IsTopLevel(h) || GetWindow(h, GW_OWNER)) return;
  RECT r;
  oGetWindowRect(h, &r);
  wchar_t title[128] = {};
  GetWindowTextW(h, title, 128);
  if (!Eligible((DWORD)GetWindowLongW(h, GWL_STYLE), (DWORD)GetWindowLongW(h, GWL_EXSTYLE), r.right - r.left,
                r.bottom - r.top))
    return;
  // A window the user has open on the PC is never taken (a single-instance
  // program asked again only brings its own window forward: VRCX).
  {
    std::lock_guard l(g_mu);
    if (g_attachVisible.count(h) || g_pcShown.count(h)) return;
  }
  if (!ClaimArmed(title, true)) return;
  Adopt(h);
}

// In-context WinEvent hook: runs in the thread that created / shows the window.
void CALLBACK OnWinEvent(HWINEVENTHOOK, DWORD ev, HWND h, LONG obj, LONG child, DWORD, DWORD) {
  space::Shared* sh = g_sh;
  if (!sh) return;
  if (ev == EVENT_SYSTEM_FOREGROUND) {
    // Taken anyway (granted by Windows to a freshly started program): give
    // the PC its foreground window back at once.
    HWND pc = (HWND)(uintptr_t)sh->pcForeground;
    bool ours;
    {
      std::lock_guard l(g_mu);
      ours = Find(h) != nullptr;
    }
    // (only while it is still ours: the user may have clicked a PC window
    // since)
    if (ours && pc && IsWindow(pc) && pc != h && oGetForegroundWindow() == h) {
      oSetForegroundWindow(pc);
      HookLog("hook: foreground taken by %p, given back to %p", (void*)h, (void*)pc);
    }
    return;
  }
  if (obj != OBJID_WINDOW || child != CHILDID_SELF || !h) return;
  if (ev == EVENT_OBJECT_CREATE) {
    HookThread(GetCurrentThreadId());
    if (!IsTopLevel(h)) return;
    bool pad;
    DWORD ex = (DWORD)GetWindowLongW(h, GWL_EXSTYLE);
    bool known = false;
    if (!t_creating.empty()) {  // (through NtUserCreateWindowEx: decided there)
      pad = t_creating.back().pad;
      ex = t_creating.back().ex;
      known = true;
    } else {  // created by the system (menus...): the side of what the thread works for
      HWND owner = GetWindow(h, GW_OWNER);
      pad = owner ? PadOwner(owner) : Virt();
    }
    if (!pad) return;
    Cloak(h);  // before it is ever shown
    if (!known && !(ex & WS_EX_TOOLWINDOW)) {
      ++t_internal;
      oNtSetWindowLongPtr(h, GWL_EXSTYLE, (LONG_PTR)RealExStyle(ex), FALSE);
      --t_internal;
    }
    wchar_t cls[64] = {};
    GetClassNameW(h, cls, 64);
    Register(h, GetWindow(h, GW_OWNER) || (ex & WS_EX_TOOLWINDOW) || !wcscmp(cls, L"#32768"), ex, known);
    PublishWindows();
  } else if (ev == EVENT_OBJECT_NAMECHANGE) {
    // A window shown (or kept hidden) under another title that now has the
    // one asked for.
    if (obj != OBJID_WINDOW || child != CHILDID_SELF || !sh->claimUntil || GetTickCount64() > sh->claimUntil) return;
    bool candidate;
    {
      std::lock_guard l(g_mu);
      candidate = g_keptHidden.count(h) != 0;
    }
    if (candidate || IsWindowVisible(h)) MaybeClaimOnShow(h);
  } else if (ev == EVENT_OBJECT_DESTROY) {
    std::lock_guard l(g_mu);
    g_pcShown.erase(h);
    g_keptHidden.erase(h);
    auto it = std::find_if(g_wins.begin(), g_wins.end(), [&](auto& w) { return w.h == h; });
    if (it == g_wins.end()) return;
    g_wins.erase(it);
    if (g_main == h) g_main = nullptr, ChooseMain();
    PublishWindows();
    bool anyMain = std::any_of(g_wins.begin(), g_wins.end(), [](auto& w) { return !w.popup; });
    if (!anyMain) InterlockedExchange(&sh->closed, 1);
  } else if (ev == EVENT_OBJECT_SHOW || ev == EVENT_OBJECT_HIDE) {
    bool show = ev == EVENT_OBJECT_SHOW;
    if (show) MaybeClaimOnShow(h);
    HWND next = nullptr;
    {
      std::lock_guard l(g_mu);
      Managed* m = Find(h);
      if (!m) {
        if (IsTopLevel(h)) {
          if (show) g_pcShown.insert(h);
          else g_pcShown.erase(h);
        }
        return;
      }
      m->shown = show;
      if (show && !m->popup) OnPadShown(m);
      else if (!show && h == g_main) {
        g_main = nullptr;
        ChooseMain();
        next = g_main;
      }
    }
    if (next) PostMessageW(next, g_shownMsg, 0x5350, 0);  // (its geometry, on its thread)
    PublishWindows();
  } else if (ev == EVENT_OBJECT_LOCATIONCHANGE) {
    if (t_internal) return;
    {
      std::lock_guard l(g_mu);
      if (h != g_main) return;
    }
    // Moved by something we did not see (window manager, DeferWindowPos...):
    // back to the pad's geometry.
    RECT cr;
    GetClientRect(h, &cr);
    POINT c0{0, 0};
    ClientToScreen(h, &c0);
    if (c0.x != sh->parkX || c0.y != sh->parkY ||
        (PadSized(h) && (cr.right != sh->clientW || cr.bottom != sh->clientH)))
      ApplyPadGeometry(h);
  }
}

// ---------------------------------------------------------------- windows of other processes
// A pad window of another process (Steam bringing its Big Picture window
// forward from steam.exe): left where it is, never activated.
bool ForeignPad(HWND h) {
  if (!h) return false;
  DWORD pid = 0;
  GetWindowThreadProcessId(h, &pid);
  if (!pid || pid == GetCurrentProcessId()) return false;
  static std::mutex mu;
  static HWND lastH = nullptr;
  static bool lastR = false;
  static ULONGLONG lastAt = 0;
  std::lock_guard l(mu);
  ULONGLONG now = GetTickCount64();
  if (h == lastH && now - lastAt < 1000) return lastR;
  bool r = false;
  space::SharedView v;
  if (space::OpenShared(pid, &v)) {
    for (uint32_t i = 0; i < v.sh->windowCount && i < (uint32_t)space::kMaxWindows; ++i)
      if (v.sh->windows[i].hwnd == (uint64_t)(uintptr_t)h) r = true;
    v.Close();
  }
  lastH = h, lastR = r, lastAt = now;
  return r;
}

// ---------------------------------------------------------------- hooks
Managed* MainManaged(HWND h) {  // the program's own calls about a non-popup pad window
  if (t_internal) return nullptr;
  Managed* m = Find(h);
  if (!m || m->popup) return nullptr;
  if (!m->virtValid) {  // first call about it: where it is now is where the program put it
    ++t_internal;
    oGetWindowPlacement(h, &m->virt);
    --t_internal;
    m->virtValid = true;
  }
  return m;
}

// A show / hide of a PC window left undone (quiet period): the program is
// told the window is as it was. It believed it shown and never showed it
// again (SDL marks a window shown whatever happens: Steam's library could no
// longer be opened after Big Picture closed).
void KeptAsWas(HWND h, bool visible) {
  {
    std::lock_guard l(g_mu);
    if (!visible) g_keptHidden.insert(h);
  }
  PostMessageW(h, WM_SHOWWINDOW, visible ? TRUE : FALSE, 0);
}

BOOL WINAPI HkSetWindowPos(HWND h, HWND after, int x, int y, int cx, int cy, UINT f) {
  if (!g_sh || t_internal) return oSetWindowPos(h, after, x, y, cx, cy, f);
  if (f & SWP_SHOWWINDOW) MaybeClaimOnShow(h);
  std::unique_lock l(g_mu);
  Managed* m = MainManaged(h);
  if (!m) {
    bool popup = Find(h) != nullptr;
    l.unlock();
    // Popups of the program may be placed anywhere; they just never come on top
    // of the PC's windows (they are cloaked anyway) nor take the focus.
    if (popup) f |= SWP_NOACTIVATE;
    else if (ForeignPad(h)) f |= SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOMOVE | SWP_NOSIZE;
    else if (Quiet() && (f & (SWP_SHOWWINDOW | SWP_HIDEWINDOW)) && IsTopLevel(h)) {
      const bool visible = IsWindowVisible(h) != FALSE;
      if ((f & SWP_SHOWWINDOW) ? !visible : visible) KeptAsWas(h, visible);
      f &= ~(SWP_SHOWWINDOW | SWP_HIDEWINDOW);
      f |= SWP_NOACTIVATE | SWP_NOZORDER;
    }
    return oSetWindowPos(h, after, x, y, cx, cy, f);
  }
  RECT r = VirtScreenRect(*m);
  if (!(f & SWP_NOMOVE)) OffsetRect(&r, x - r.left, y - r.top);
  if (!(f & SWP_NOSIZE)) r.right = r.left + cx, r.bottom = r.top + cy;
  if (m->virt.showCmd != SW_SHOWMAXIMIZED) SetVirtFromScreenRect(*m, r);
  const bool ownSize = !(f & SWP_NOSIZE) && !PadSized(h);
  l.unlock();
  // Real: only what does not concern geometry / z-order / activation.
  UINT keep = f & (SWP_SHOWWINDOW | SWP_HIDEWINDOW | SWP_FRAMECHANGED | SWP_NOREDRAW | SWP_NOCOPYBITS | SWP_DEFERERASE |
                   SWP_ASYNCWINDOWPOS);
  // A window not sized to the pad (a dialog, a splash) gets the size it asks
  // for (sized after its creation: a dialog created 0 x 0 stayed so); only
  // its place stays what it believes.
  BOOL ok = oSetWindowPos(h, nullptr, 0, 0, ownSize ? cx : 0, ownSize ? cy : 0,
                          keep | SWP_NOMOVE | (ownSize ? 0 : SWP_NOSIZE) | SWP_NOZORDER | SWP_NOACTIVATE);
  if ((f & SWP_FRAMECHANGED) || ownSize) ApplyPadGeometry(h);
  return ok;
}

BOOL WINAPI HkMoveWindow(HWND h, int x, int y, int cx, int cy, BOOL repaint) {
  if (g_sh) {
    bool ours = false, ownSize = false;
    {
      std::lock_guard l(g_mu);
      if (Managed* m = MainManaged(h)) {
        ours = true;
        if (m->virt.showCmd != SW_SHOWMAXIMIZED) SetVirtFromScreenRect(*m, RECT{x, y, x + cx, y + cy});
        ownSize = !PadSized(h);
      }
    }
    if (ours) {
      if (ownSize) {  // (its size for real, as above)
        ++t_internal;
        oSetWindowPos(h, nullptr, 0, 0, cx, cy, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        --t_internal;
        ApplyPadGeometry(h);
      }
      return TRUE;
    }
  }
  return oMoveWindow(h, x, y, cx, cy, repaint);
}

int RealShowCmd(int cmd) {
  switch (cmd) {
    case SW_HIDE: return SW_HIDE;
    default: return SW_SHOWNOACTIVATE;  // (minimized too: keeps rendering for the pad)
  }
}

BOOL WINAPI HkShowWindow(HWND h, int cmd) {
  if (!g_sh || t_internal) return oShowWindow(h, cmd);
  if (Tracing()) HookLog("trace: ShowWindow %p %d (fg %p)", (void*)h, cmd, (void*)oGetForegroundWindow());
  if (cmd != SW_HIDE) MaybeClaimOnShow(h);
  std::unique_lock l(g_mu);
  if (Managed* m = MainManaged(h)) {
    switch (cmd) {
      case SW_MAXIMIZE: m->virt.showCmd = SW_SHOWMAXIMIZED; break;
      case SW_MINIMIZE: case SW_SHOWMINIMIZED: case SW_SHOWMINNOACTIVE: case SW_FORCEMINIMIZE:
        if (m->virt.showCmd != SW_SHOWMINIMIZED) {
          if (m->virt.showCmd == SW_SHOWMAXIMIZED) m->virt.flags |= WPF_RESTORETOMAXIMIZED;
          else m->virt.flags &= ~WPF_RESTORETOMAXIMIZED;
          m->virt.showCmd = SW_SHOWMINIMIZED;
          if (g_sh) InterlockedIncrement(&g_sh->minimizedSeq);
        }
        break;
      case SW_RESTORE: case SW_SHOWNORMAL: m->virt.showCmd = SW_SHOWNORMAL; break;
      default: break;
    }
    l.unlock();
    return oShowWindow(h, RealShowCmd(cmd));
  }
  if (Find(h)) {  // a popup: shown without taking the focus
    l.unlock();
    if (cmd == SW_SHOW || cmd == SW_SHOWNORMAL || cmd == SW_RESTORE) cmd = SW_SHOWNOACTIVATE;
    return oShowWindow(h, cmd);
  }
  l.unlock();
  if (ForeignPad(h)) return oShowWindow(h, RealShowCmd(cmd));
  if (Quiet() && IsTopLevel(h)) {
    bool was;
    {
      std::lock_guard l2(g_mu);
      was = g_attachVisible.count(h) != 0;
    }
    if (cmd == SW_HIDE ? was : !was) {
      HookLog("hook: PC window %p kept %s", (void*)h, was ? "shown" : "hidden");
      KeptAsWas(h, was);
      return was ? TRUE : FALSE;
    }
  }
  return oShowWindow(h, cmd);
}

BOOL WINAPI HkShowWindowAsync(HWND h, int cmd) {
  if (g_sh && !t_internal) {
    bool ours;
    {
      std::lock_guard l(g_mu);
      ours = Find(h) != nullptr;
    }
    if (ours || ForeignPad(h)) return oShowWindowAsync(h, RealShowCmd(cmd));
    if (Quiet() && IsTopLevel(h)) {
      const bool visible = IsWindowVisible(h) != FALSE;
      if ((cmd == SW_HIDE) == visible) KeptAsWas(h, visible);
      return TRUE;
    }
  }
  return oShowWindowAsync(h, cmd);
}

// Pad windows are created hidden (the kernel would show and activate them
// during the creation), then shown without activation.
// A pad window made the child of another window (OneNote creates its page
// window top-level, then puts it in its frame): no longer a window of its own.
// Uncloaked (a cloaked child hides all it contains: OneNote's page stayed
// blank) and its own extended style given back.
using NtSetParentFn = HWND(NTAPI*)(HWND, HWND);
NtSetParentFn oNtSetParent;
HWND NTAPI HkNtSetParent(HWND child, HWND parent) {
  // Uncloaked while still top-level (DWM takes it from top-level windows
  // only: made a child first, it stayed cloaked, and all it holds unseen).
  if (g_sh && parent && parent != GetDesktopWindow() && parent != HWND_MESSAGE && IsPad(child) &&
      IsTopLevel(child)) {
    BOOL off = FALSE;
    DwmSetWindowAttribute(child, DWMWA_CLOAK, &off, sizeof off);
  }
  HWND r = oNtSetParent(child, parent);
  if (!r || !g_sh || !parent || parent == GetDesktopWindow() || parent == HWND_MESSAGE) return r;
  DWORD ex;
  HWND next = nullptr;
  {
    std::lock_guard l(g_mu);
    auto it = std::find_if(g_wins.begin(), g_wins.end(), [&](auto& w) { return w.h == child; });
    if (it == g_wins.end()) return r;
    ex = it->origKnown ? it->origEx : ((DWORD)GetWindowLongW(child, GWL_EXSTYLE) & ~WS_EX_TOOLWINDOW);
    g_wins.erase(it);
    if (g_main == child) g_main = nullptr;
    if (!g_main) {
      ChooseMain();
      next = g_main;
    }
  }
  BOOL off = FALSE;
  DwmSetWindowAttribute(child, DWMWA_CLOAK, &off, sizeof off);
  ++t_internal;
  oNtSetWindowLongPtr(child, GWL_EXSTYLE, (LONG_PTR)ex, FALSE);
  --t_internal;
  HookLog("hook: window %p put in %p: no longer a pad window", (void*)child, (void*)parent);
  if (next) PostMessageW(next, g_shownMsg, 0x5350, 0);  // (its geometry, activation)
  PublishWindows();
  return r;
}

HWND NTAPI HkNtCreateWindowEx(DWORD exStyle, void* cls, void* clsVer, void* name, DWORD style, int x, int y, int w,
                              int h, HWND parent, HMENU menu, HINSTANCE inst, void* param, DWORD flags, void* a15,
                              void* a16, void* a17) {
  // (Top-level: not a child, `parent` is then its owner if any; or a child of
  // the desktop itself, as combo boxes' drop-down lists.)
  HWND desk = GetDesktopWindow();
  bool top = g_sh && parent != HWND_MESSAGE && (!(style & WS_CHILD) || !parent || parent == desk);
  if (!top)
    return oNtCreateWindowEx(exStyle, cls, clsVer, name, style, x, y, w, h, parent, menu, inst, param, flags, a15, a16,
                             a17);
  HookThread(GetCurrentThreadId());  // (its message hooks, before any of its windows shows)
  wchar_t tb[128];
  const wchar_t* title = LargeString(name, tb, 128);
  HWND owner = parent == desk || (style & WS_CHILD) ? nullptr : parent;
  bool pad = DecideNew(owner, title, style, exStyle, w, h);
  bool show = pad && (style & WS_VISIBLE);
  if (show) style &= ~WS_VISIBLE;
  const DWORD wantedEx = exStyle;
  t_creating.push_back({exStyle, pad});
  if (pad) exStyle = RealExStyle(exStyle);
  HWND r = oNtCreateWindowEx(exStyle, cls, clsVer, name, style, x, y, w, h, parent, menu, inst, param, flags, a15, a16,
                             a17);
  t_creating.pop_back();
  if (r && pad) {
    // (normally done by the CREATE event; not reported when created during
    // another WinEvent callback)
    bool known;
    {
      std::lock_guard l(g_mu);
      known = Find(r) != nullptr;
    }
    if (!known) {
      Cloak(r);
      wchar_t cn[64] = {};
      GetClassNameW(r, cn, 64);
      Register(r, owner || (wantedEx & WS_EX_TOOLWINDOW) || !wcscmp(cn, L"#32768"), wantedEx, true);
      PublishWindows();
    }
  }
  if (r && show) oShowWindow(r, SW_SHOWNOACTIVATE);
  return r;
}

// Virtual focus: pad windows are never really activated (Windows would give
// them the PC's foreground whenever the PC has been left alone for a while),
// focus and activation are played out with their messages.
using HwndFn = HWND(WINAPI*)(HWND);
HwndFn oNtSetFocus, oNtSetActiveWindow;
decltype(&GetFocus) oGetFocus;
HWND g_vfocus = nullptr, g_vactive = nullptr;

HWND WINAPI HkNtSetFocus(HWND h) {
  HWND old = g_vfocus;
  if (g_sh && (h ? IsPad(h) : (IsPad(old) && Virt()))) {
    if (old == h) return old;
    g_vfocus = h;
    if (old && IsWindow(old)) {
      t_ourKillFocus = true;
      SendMessageW(old, WM_KILLFOCUS, (WPARAM)h, 0);
      t_ourKillFocus = false;
    }
    if (h) SendMessageW(h, WM_SETFOCUS, (WPARAM)old, 0);
    return old;
  }
  return oNtSetFocus(h);
}

HWND WINAPI HkNtSetActiveWindow(HWND h) {
  if (g_sh && IsPad(h)) {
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
  if (g_sh && IsPad(h)) {
    HWND old = g_vcapture;
    g_vcapture = h;
    if (old && old != h && IsWindow(old)) SendMessageW(old, WM_CAPTURECHANGED, 0, (LPARAM)h);
    return old;
  }
  return oNtSetCapture(h);
}

BOOL WINAPI HkReleaseCapture() {
  if (HWND old = g_vcapture; old && Virt()) {
    g_vcapture = nullptr;
    if (IsWindow(old)) SendMessageW(old, WM_CAPTURECHANGED, 0, 0);
    return TRUE;
  }
  return oReleaseCapture();
}

bool OnThisThread(HWND h) { return h && IsWindow(h) && GetWindowThreadProcessId(h, nullptr) == GetCurrentThreadId(); }

HWND WINAPI HkGetCapture() {
  if (Virt() && OnThisThread(g_vcapture)) return g_vcapture;
  return oGetCapture();
}

HWND WINAPI HkGetFocus() {
  if (Virt() && OnThisThread(g_vfocus)) return g_vfocus;
  return oGetFocus();
}

void SendActivation(HWND h) {
  g_vactive = h;
  // (from the worker too: never stuck behind a busy program thread)
  SendMessageTimeoutW(h, WM_ACTIVATEAPP, TRUE, 0, SMTO_ABORTIFHUNG, 2000, nullptr);
  SendMessageTimeoutW(h, WM_NCACTIVATE, TRUE, 0, SMTO_ABORTIFHUNG, 2000, nullptr);
  SendMessageTimeoutW(h, WM_ACTIVATE, WA_ACTIVE, 0, SMTO_ABORTIFHUNG, 2000, nullptr);  // (DefWindowProc / dialogs set the focus: virtual)
  if (!g_vfocus || !IsWindow(g_vfocus) || GetAncestor(g_vfocus, GA_ROOT) != h) HkNtSetFocus(h);
}

BOOL WINAPI HkNtSetForegroundWindow(HWND h) {
  if (g_sh) {
    if (IsPad(h) || ForeignPad(h)) return TRUE;
    // A program asked from the pad for a window it already has (no new
    // window): its PC window is not brought forward.
    if (GetTickCount64() <= g_sh->claimUntil || Quiet()) return TRUE;
  }
  return oNtSetForegroundWindow(h);
}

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
BOOL WINAPI HkGetWindowRect(HWND h, LPRECT r) {
  if (g_sh && GetWindowThreadProcessId(h, nullptr) == GetCurrentThreadId()) {
    std::lock_guard l(g_mu);
    if (Managed* m = MainManaged(h)) {
      *r = VirtScreenRect(*m);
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

BOOL WINAPI HkSetForegroundWindow(HWND h) {
  if (g_sh && (IsPad(h) || ForeignPad(h))) return TRUE;  // never steals the PC's focus
  return oSetForegroundWindow(h);
}

BOOL WINAPI HkBringWindowToTop(HWND h) {
  if (g_sh && (IsPad(h) || ForeignPad(h))) return TRUE;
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

BOOL WINAPI HkSetCursorPos(int x, int y) {  // the PC's pointer stays where the PC user put it
  if (!Virt()) return oSetCursorPos(x, y);
  g_cursor = {x, y};
  return TRUE;
}

// XInput: user 0 is the pad, the PC's own controllers are not seen.
XInputGetStateFn oXGetState[5];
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
  if (!Virt()) return oXGetState[I] ? oXGetState[I](u, s) : ERROR_DEVICE_NOT_CONNECTED;
  return PadState(u, s);
}
template <int I>
DWORD WINAPI HkXGetCaps(DWORD u, DWORD f, XINPUT_CAPABILITIES* c) {
  if (!Virt()) return oXGetCaps[I] ? oXGetCaps[I](u, f, c) : ERROR_DEVICE_NOT_CONNECTED;
  return PadCaps(u, c);
}
XInputGetStateFn oXGetStateEx[5];
template <int I>
DWORD WINAPI HkXGetStateEx(DWORD u, XINPUT_STATE* s) {
  if (!Virt()) return oXGetStateEx[I] ? oXGetStateEx[I](u, s) : ERROR_DEVICE_NOT_CONNECTED;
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
    space::SharedView v;  // (kept open: the host opens it by name)
    std::wstring err;
    if (space::CreateShared(pi->dwProcessId, &init, &v) && space::Inject(pi->hProcess, g_selfPath, v.sh, 8000, &err)) {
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
    if (copy[i].dwFlags & (RIDEV_INPUTSINK | RIDEV_EXINPUTSINK)) {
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

// The pad window under a screen point: the topmost shown one (popups,
// dialogs over the main window), else the main window.
HWND TopAt(POINT s, HWND main) {
  std::vector<HWND> shown;
  {
    std::lock_guard l(g_mu);
    for (auto& w : g_wins)
      if (w.shown && w.h != main) shown.push_back(w.h);
  }
  if (shown.empty()) return main;
  for (HWND h = GetTopWindow(nullptr); h; h = GetWindow(h, GW_HWNDNEXT)) {
    if (h == main) break;
    if (std::find(shown.begin(), shown.end(), h) == shown.end()) continue;
    RECT r;
    oGetWindowRect(h, &r);
    if (PtInRect(&r, s)) return h;
  }
  return main;
}

// Hiding a pad window from the PC: DWM cloaking (it is still composed, so
// captured; the PC never draws it nor hits it), or, for programs whose
// presents a cloaked window drops (OpenGL / older Direct3D games: the system
// reports it occluded), fully transparent and click-through: composed and
// captured as any window, invisible and out of the PC mouse's way.
void SetHideMode(HWND h, uint32_t mode) {
  if (!h) return;
  ++t_internal;
  DWORD ex = (DWORD)GetWindowLongPtrW(h, GWL_EXSTYLE);
  if (mode == 1) {
    oNtSetWindowLongPtr(h, GWL_EXSTYLE, (LONG_PTR)(ex | WS_EX_LAYERED | WS_EX_TRANSPARENT), FALSE);
    SetLayeredWindowAttributes(h, 0, 0, LWA_ALPHA);
    BOOL off = FALSE;
    DwmSetWindowAttribute(h, DWMWA_CLOAK, &off, sizeof off);
  } else {
    Cloak(h);
    oNtSetWindowLongPtr(h, GWL_EXSTYLE, (LONG_PTR)(ex & ~(WS_EX_LAYERED | WS_EX_TRANSPARENT)), FALSE);
  }
  --t_internal;
  HookLog("hook: window %p hidden by %s", (void*)h, mode == 1 ? "transparency" : "cloaking");
}

// The program outlived its close without a window left (OneNote stays in the
// background; ended, it asks next time how to start): given back to the PC.
// Its windows are the PC's again (not cloaked, its own extended style, its
// placement as it believes it, still hidden), it is no longer managed, and
// what it does from now on is left alone (claim mode with nothing claimed).
// One window given back to the PC: not cloaked, its own extended style, its
// placement as it believes it; `hide`: hidden first (a window the program
// had in the background, in its tray, before the pad took it).
void GiveBack(const Managed& w, bool hide) {
  if (!IsWindow(w.h)) return;
  ++t_internal;
  if (hide) oShowWindow(w.h, SW_HIDE);
  const bool visible = IsWindowVisible(w.h) != FALSE;
  if (!w.popup && w.virtValid) {
    WINDOWPLACEMENT wp = w.virt;
    wp.length = sizeof wp;
    wp.flags = 0;
    wp.showCmd = visible ? SW_SHOWNOACTIVATE : SW_HIDE;
    oSetWindowPlacement(w.h, &wp);
  }
  const DWORD ex = w.origKnown ? w.origEx : ((DWORD)GetWindowLongW(w.h, GWL_EXSTYLE) & ~WS_EX_TOOLWINDOW);
  oNtSetWindowLongPtr(w.h, GWL_EXSTYLE, (LONG_PTR)(ex & ~(WS_EX_LAYERED | WS_EX_TRANSPARENT)), FALSE);
  BOOL off = FALSE;
  DwmSetWindowAttribute(w.h, DWMWA_CLOAK, &off, sizeof off);
  --t_internal;
}

void DetachAll() {
  space::Shared* sh = g_sh;
  if (!sh) return;
  std::vector<Managed> wins;
  {
    std::lock_guard l(g_mu);
    wins.swap(g_wins);
    g_main = nullptr;
    g_pcShown.clear();
    sh->adoptChildren = 0;
    sh->claimUntil = 0;
    sh->claimTitle[0] = 0;
    sh->mode = space::Mode::Claim;
    g_quietArmed = false;
    g_quietUntil = 0;
  }
  for (auto& w : wins) GiveBack(w, false);
  HookLog("hook: detached (%zu windows given back to the PC)", wins.size());
  PublishWindows();
}

int g_buttons = 0;  // MK_* held
LRESULT g_ncDown = 0;  // a caption button / the title bar / a border pressed (played on release)
HWND g_ncDownWnd = nullptr;

void Dispatch(const space::InputEvent& e) {
  HWND main;
  {
    std::lock_guard l(g_mu);
    main = g_main;
  }
  if (e.type == space::InputType::Detach) {
    DetachAll();
    return;
  }
  if (e.type == space::InputType::Release) {
    g_quietArmed = false;
    g_quietUntil = GetTickCount64() + 8000;
    // Windows opened for the pad are closed; one the program already had
    // (hidden in its tray) goes back to the PC as it was, hidden.
    std::vector<HWND> tops;
    std::vector<Managed> back;
    {
      std::lock_guard l(g_mu);
      for (auto it = g_wins.begin(); it != g_wins.end();) {
        bool had = g_attachAll.count(it->h) != 0;
        if (had) {
          back.push_back(*it);
          if (g_main == it->h) g_main = nullptr;
          it = g_wins.erase(it);
          continue;
        }
        if (!it->popup) tops.push_back(it->h);
        ++it;
      }
      if (!back.empty() && !g_main) ChooseMain();
    }
    for (auto& w : back) GiveBack(w, true);
    if (!back.empty()) {
      HookLog("hook: %zu window(s) it had before given back to the PC", back.size());
      PublishWindows();
      bool anyMain;
      {
        std::lock_guard l(g_mu);
        anyMain = std::any_of(g_wins.begin(), g_wins.end(), [](auto& w) { return !w.popup; });
      }
      if (!anyMain) InterlockedExchange(&g_sh->closed, 1);
    }
    for (HWND h : tops) PostMessageW(h, WM_CLOSE, 0, 0);
    return;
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
      HWND target = g_vcapture && IsWindow(g_vcapture) ? g_vcapture : ChildAt(TopAt(s, main), s);
      POINT c = s;
      ScreenToClient(target, &c);
      if (Tracing() && e.type != space::InputType::MouseMove) {
        wchar_t cls[64] = {};
        GetClassNameW(target, cls, 64);
        HookLog("trace: mouse %d at %ld,%ld -> %p %ls %ld,%ld", (int)e.type, (long)e.x, (long)e.y, (void*)target, cls, c.x, c.y);
      }
      static const UINT downMsg[3] = {WM_LBUTTONDOWN, WM_RBUTTONDOWN, WM_MBUTTONDOWN};
      static const UINT upMsg[3] = {WM_LBUTTONUP, WM_RBUTTONUP, WM_MBUTTONUP};
      static const int mk[3] = {MK_LBUTTON, MK_RBUTTON, MK_MBUTTON};
      static const UINT vkb[3] = {VK_LBUTTON, VK_RBUTTON, VK_MBUTTON};
      int b = std::clamp(e.button, 0, 2);
      LPARAM lp = MAKELPARAM(c.x, c.y);
      // Non-client area (title bar, borders): the NC messages, screen coordinates.
      // (never waits long: the program's thread may be busy)
      DWORD_PTR hitR = HTCLIENT;
      if (!SendMessageTimeoutW(target, WM_NCHITTEST, 0, MAKELPARAM(s.x, s.y), SMTO_ABORTIFHUNG, 300, &hitR))
        hitR = HTCLIENT;
      LRESULT hit = (LRESULT)hitR;
      if (Tracing() && e.type != space::InputType::MouseMove)
        HookLog("trace: hit test %lld at screen %ld,%ld", (long long)hit, s.x, s.y);
      bool nc = hit != HTCLIENT && hit != HTNOWHERE && hit != HTTRANSPARENT && hit != HTERROR;
      LPARAM slp = MAKELPARAM(s.x, s.y);
      if (e.type == space::InputType::MouseMove) {
        if (nc) PostMessageW(target, WM_NCMOUSEMOVE, hit, slp);
        else PostMessageW(target, WM_MOUSEMOVE, g_buttons, lp);
      } else if (e.type == space::InputType::MouseDown) {
        SetKey(vkb[b], true);
        g_buttons |= mk[b];
        // Caption buttons, the title bar, the borders: Windows would track the
        // real mouse in a modal loop (the click never ends there, the program
        // hangs in it). Played out instead: the button's command when the
        // finger is lifted over it, a double tap on the title bar maximizes or
        // restores, moving and sizing are not for the pad.
        if (nc && b == 0 && (hit == HTMINBUTTON || hit == HTMAXBUTTON || hit == HTCLOSE || hit == HTCAPTION ||
                             (hit >= HTSIZEFIRST && hit <= HTSIZELAST) || hit == HTGROWBOX)) {
          g_ncDown = hit;
          g_ncDownWnd = target;
          PostMessageW(target, WM_NCMOUSEMOVE, hit, slp);
          break;
        }
        g_ncDown = 0;
        if (nc) {
          PostMessageW(target, WM_NCMOUSEMOVE, hit, slp);
          PostMessageW(target, downMsg[b] - WM_LBUTTONDOWN + WM_NCLBUTTONDOWN, hit, slp);
        } else {
          PostMessageW(target, WM_MOUSEMOVE, g_buttons & ~mk[b], lp);
          PostMessageW(target, downMsg[b], g_buttons, lp);
        }
      } else if (e.type == space::InputType::MouseUp) {
        SetKey(vkb[b], false);
        g_buttons &= ~mk[b];
        if (b == 0 && g_ncDown) {
          const LRESULT down = g_ncDown;
          g_ncDown = 0;
          HWND top = GetAncestor(g_ncDownWnd, GA_ROOT);
          if (hit != down || target != g_ncDownWnd || !top) break;
          WPARAM cmd = 0;
          if (hit == HTMINBUTTON) cmd = SC_MINIMIZE;
          else if (hit == HTCLOSE) cmd = SC_CLOSE;
          else if (hit == HTMAXBUTTON) cmd = IsZoomed(top) ? SC_RESTORE : SC_MAXIMIZE;
          else if (hit == HTCAPTION) {
            static ULONGLONG lastUp = 0;
            const ULONGLONG now = GetTickCount64();
            if (now - lastUp < GetDoubleClickTime()) cmd = IsZoomed(top) ? SC_RESTORE : SC_MAXIMIZE, lastUp = 0;
            else lastUp = now;
          }
          if (cmd) {
            HookLog("hook: caption command %#llx", (unsigned long long)cmd);
            PostMessageW(top, WM_SYSCOMMAND, cmd, slp);
          }
          break;
        }
        if (nc) PostMessageW(target, upMsg[b] - WM_LBUTTONUP + WM_NCLBUTTONUP, hit, slp);
        else PostMessageW(target, upMsg[b], g_buttons, lp);
        if (!g_buttons) PadPointerLeft();  // (a finger: no hover once lifted)
      } else {
        PostMessageW(target, e.button ? WM_MOUSEHWHEEL : WM_MOUSEWHEEL, MAKEWPARAM(g_buttons, (short)e.delta), slp);
      }
      break;
    }
    case space::InputType::KeyDown:
    case space::InputType::KeyUp:
    case space::InputType::Char: {
      HWND focus = g_vfocus && IsWindow(g_vfocus) ? g_vfocus : main;
      UINT sc = MapVirtualKeyW(e.vk, MAPVK_VK_TO_VSC);
      bool ext = e.vk == VK_LEFT || e.vk == VK_RIGHT || e.vk == VK_UP || e.vk == VK_DOWN || e.vk == VK_DELETE ||
                 e.vk == VK_INSERT || e.vk == VK_HOME || e.vk == VK_END || e.vk == VK_PRIOR || e.vk == VK_NEXT;
      LPARAM base = 1 | (sc << 16) | (ext ? 1u << 24 : 0);
      if (e.type != space::InputType::Char) SetKey(e.vk, e.type == space::InputType::KeyDown);
      if (e.type == space::InputType::KeyDown) {
        PostMessageW(focus, WM_KEYDOWN, e.vk, base);
        if (e.ch) PostMessageW(focus, WM_CHAR, e.ch, base);
      } else if (e.type == space::InputType::KeyUp) {
        PostMessageW(focus, WM_KEYUP, e.vk, base | (1u << 30) | (1u << 31));
      } else if (e.ch) {
        PostMessageW(focus, WM_CHAR, e.ch, 1);
      }
      break;
    }
    case space::InputType::Activate: {
      HWND want = (HWND)(uintptr_t)(((uint64_t)(uint32_t)e.delta << 32) | (uint32_t)e.vk);
      if (want && want != main) {
        bool switched = false;
        {
          std::lock_guard l(g_mu);
          Managed* m = Find(want);
          if (m && !m->popup && m->shown) {  // another pad window of the program on the pad
            g_main = want;
            switched = true;
          }
        }
        if (switched) {
          ApplyPadGeometry(want);
          PublishWindows();
          main = want;
        }
      }
      bool minimized = false;
      {
        std::lock_guard l(g_mu);
        if (Managed* m = Find(main)) minimized = m->virt.showCmd == SW_SHOWMINIMIZED;
      }
      if (minimized) PadSysCommand(main, SC_RESTORE);
      SendActivation(main);
      break;
    }
    case space::InputType::HideMode:
      SetHideMode(main, e.vk);
      break;
    case space::InputType::Detach:
      DetachAll();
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

// Safety net, a few times a second: what the events may have missed (they
// are not reported during another WinEvent callback). Pad windows shown or
// hidden meanwhile are taken into account; a visible window of a program
// started for the pad that is neither a pad window nor one the PC asked for
// goes to the pad (never left on the PC's screen).
void Reconcile() {
  space::Shared* sh = g_sh;
  if (!sh) return;
  std::vector<HWND> shown, adopt;
  bool changed = false;
  {
    std::lock_guard l(g_mu);
    for (auto& w : g_wins) {
      bool vis = IsWindowVisible(w.h) != FALSE;
      if (vis == w.shown) continue;
      w.shown = vis;
      changed = true;
      if (vis && !w.popup) shown.push_back(w.h);
      if (!vis && w.h == g_main) g_main = nullptr;
    }
    if (changed) ChooseMain();
    // None chosen while one is shown (its window left for another's, put in
    // another window...): chosen now, with its geometry and activation.
    if (!g_main) {
      ChooseMain();
      if (Tracing()) {
        static ULONGLONG last = 0;
        if (GetTickCount64() - last > 2000) {
          last = GetTickCount64();
          HookLog("trace: reconcile: no main, %zu windows, chosen %p", g_wins.size(), (void*)g_main);
        }
      }
      if (g_main) shown.push_back(g_main), changed = true;
    }
    // Chosen without the host told (chosen while another window's "shown"
    // was handled): published, with its geometry and activation.
    if ((uint64_t)(uintptr_t)g_main != sh->mainHwnd) {
      if (g_main) shown.push_back(g_main);
      changed = true;
    }
  }
  if (sh->mode == space::Mode::Full) {
    struct Ctx {
      std::vector<HWND>* out;
    } c{&adopt};
    EnumWindows(
        [](HWND h, LPARAM p) -> BOOL {
          DWORD pid = 0;
          GetWindowThreadProcessId(h, &pid);
          if (pid != GetCurrentProcessId() || !IsWindowVisible(h)) return TRUE;
          std::lock_guard l(g_mu);
          if (!Find(h) && !g_pcShown.count(h)) ((Ctx*)p)->out->push_back(h);
          return TRUE;
        },
        (LPARAM)&c);
  }
  for (HWND h : shown) PostMessageW(h, g_shownMsg, 0x5350, 0);
  for (HWND h : adopt) {
    HookLog("hook: window %p shown unseen: taken to the pad", (void*)h);
    Cloak(h);  // (at once; adopted on its own thread)
    Adopt(h);
  }
  if (changed) PublishWindows();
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
  SetWinEventHook(EVENT_OBJECT_NAMECHANGE, EVENT_OBJECT_NAMECHANGE, g_self, OnWinEvent, GetCurrentProcessId(), 0,
                  WINEVENT_INCONTEXT);
  if (!hk1 || !hk2 || !hk3) HookLog("hook: SetWinEventHook failed %lu", GetLastError());
  if (g_sh) InterlockedExchange((LONG*)&g_sh->hookReady, 1);
  for (;;) {
    DWORD w = MsgWaitForMultipleObjects(1, &g_inEvent, FALSE, 250, QS_ALLINPUT);
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
    space::Shared* sh = g_sh;
    if (!sh) continue;
    (void)w;  // (the queue read every turn: a sender may not have the event)
    {
      while (sh->inTail != sh->inHead) {
        space::InputEvent e = sh->in[sh->inTail % space::kInputRing];
        InterlockedIncrement(&sh->inTail);
        Dispatch(e);
      }
    }
    Reconcile();
    if (HWND h = (HWND)(uintptr_t)sh->claimHwnd) {  // an existing window claimed by the host
      sh->claimHwnd = 0;
      DWORD pid = 0;
      GetWindowThreadProcessId(h, &pid);
      if (pid == GetCurrentProcessId()) Adopt(h);
    }
    HookXInput<0>();
    HookXInput<1>();
    HookXInput<2>();
    HookXInput<3>();
    HookXInput<4>();
  }
}

// Threads that already have windows (attached to a running program).
void HookExistingThreads() {
  EnumWindows(
      [](HWND h, LPARAM) -> BOOL {
        DWORD pid = 0;
        DWORD tid = GetWindowThreadProcessId(h, &pid);
        if (pid == GetCurrentProcessId()) {
          HookThread(tid);
          std::lock_guard l(g_mu);
          g_attachAll.insert(h);
          if (IsWindowVisible(h) && !Find(h)) g_pcShown.insert(h), g_attachVisible.insert(h);
        }
        return TRUE;
      },
      0);
}

void InstallHooks() {
  MH_Initialize();
  LoadLibraryW(L"user32.dll");  // (pulls win32u in)
  g_adoptMsg = RegisterWindowMessageW(L"WiiUDRCSpaceAdopt");
  g_shownMsg = RegisterWindowMessageW(L"WiiUDRCSpaceShown");
  Hook(L"win32u", "NtUserCreateWindowEx", (void*)HkNtCreateWindowEx, &oNtCreateWindowEx);
  Hook(L"win32u", "NtUserSetWindowPos", (void*)HkSetWindowPos, &oSetWindowPos);
  Hook(L"win32u", "NtUserSetParent", (void*)HkNtSetParent, &oNtSetParent);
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
  Hook(L"kernelbase", "CreateProcessInternalW", (void*)HkCreateProcessInternalW, &oCreateProcessInternalW);
  Hook(L"dwmapi", "DwmGetWindowAttribute", (void*)HkDwmGetWindowAttribute, &oDwmGetWindowAttribute);
  Hook(L"user32", "EnumWindows", (void*)HkEnumWindows, &oEnumWindows);
  LoadLibraryW(L"shell32.dll");
  Hook(L"shell32", "ShellExecuteExW", (void*)HkShellExecuteExW, &oShellExecuteExW);
  Hook(L"user32", "SetWindowsHookExW", (void*)HkSetWindowsHookExW, &oSetWindowsHookExW);
  Hook(L"user32", "SetWindowsHookExA", (void*)HkSetWindowsHookExA, &oSetWindowsHookExA);
  Hook(L"user32", "UnhookWindowsHookEx", (void*)HkUnhookWindowsHookEx, &oUnhookWindowsHookEx);
  Hook(L"user32", "TrackMouseEvent", (void*)HkTrackMouseEvent, &oTrackMouseEvent);
  Hook(L"user32", "ChangeDisplaySettingsExW", (void*)HkCdsExW, &oCdsExW);
  Hook(L"user32", "ChangeDisplaySettingsExA", (void*)HkCdsExA, &oCdsExA);
  Hook(L"user32", "ChangeDisplaySettingsW", (void*)HkCdsW, &oCdsW);
  Hook(L"user32", "ChangeDisplaySettingsA", (void*)HkCdsA, &oCdsA);
  Hook(L"user32", "RegisterRawInputDevices", (void*)HkRegisterRawInputDevices, &oRegisterRawInputDevices);
  MH_EnableHook(MH_ALL_HOOKS);
}

}  // namespace

// Run by the host (or a hooked parent) in a thread of its own, outside the
// loader lock, after the module is loaded; again for each new attachment
// (the module stays in a program that keeps running, idle in between).
extern "C" __declspec(dllexport) DWORD WINAPI SpaceAttach(LPVOID) {
  wchar_t mn[64], en[64];
  space::SharedNames(GetCurrentProcessId(), mn, en);
  HANDLE map = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, mn);
  if (!map) return 1;
  auto* sh = (space::Shared*)MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(space::Shared));
  if (!sh) return 2;
  HANDLE ev = OpenEventW(SYNCHRONIZE, FALSE, en);
  if (g_hooked) {  // attached again: same section (kept alive by our view)
    if (sh != g_sh) {
      g_inEvent = ev ? ev : g_inEvent;
      g_sh = sh;
    }
    {
      std::lock_guard l(g_mu);
      g_attachVisible.clear();
    }
    HookExistingThreads();
    if (sh->mode == space::Mode::Claim) g_quietArmed = sh->claimUntil != 0, g_quietUntil = GetTickCount64() + 3000;
    InterlockedExchange((LONG*)&sh->hookReady, 1);
    return 0;
  }
  g_inEvent = ev ? ev : CreateEventW(nullptr, FALSE, FALSE, nullptr);
  g_sh = sh;
  g_hooked = true;
  InstallHooks();
  oGetCursorPos(&g_cursor);
  HookExistingThreads();
  if (sh->mode == space::Mode::Claim) g_quietArmed = sh->claimUntil != 0, g_quietUntil = GetTickCount64() + 3000;
  CloseHandle(CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr));
  return 0;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) {
    g_self = inst;
    GetModuleFileNameW(inst, g_selfPath, MAX_PATH);
    DisableThreadLibraryCalls(inst);
  }
  return TRUE;
}
