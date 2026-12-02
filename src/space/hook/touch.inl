// The pad's finger as Windows' own touch input reaches a window that hands
// its pointer messages to DefWindowProc (most of them: Win32 controls, Unity,
// dialogs' owners): what DefWindowProc then does, played on the window's
// thread, in order with the rest of its input.
// - A window registered for touch (RegisterTouchWindow: Unity's games) gets
//   WM_TOUCH, and the mouse messages at once, marked as touch's (programs
//   tell them by GetMessageExtraInfo and keep only one of the two).
// - Any other gets the mouse messages as Windows' gestures make them: a tap
//   is a click (a second one on the spot, soon, a double click), a drag a
//   mouse drag, except over what scrolls (a scroll bar its way): the content
//   follows the finger, and keeps going a little when it is flicked; a finger
//   held still a second is a right click (unless the window turned press and
//   hold off).
// (part of space_hook.cpp, inside its anonymous namespace)

constexpr LPARAM kTouchSignature = (LPARAM)0xFF515780;  // MI_WP_SIGNATURE | touch's
#ifdef _WIN64
constexpr uintptr_t kPadTouchTag = 0x5AD5AD0000000000ull, kPadTouchMask = 0xFFFFFF0000000000ull;
#else
constexpr uintptr_t kPadTouchTag = 0x5AD00000u, kPadTouchMask = 0xFFF00000u;
#endif
constexpr ULONGLONG kPressAndHoldMs = 1000;
constexpr uintptr_t kTabletDisablePressAndHold = 0x1;  // (tpcshrd.h's TABLET_DISABLE_PRESSANDHOLD)

struct Promotion {
  enum State { Idle, Pending, Down, Dragging, Panning } state = Idle;
  HWND h = nullptr;          // the window touched
  bool touchWindow = false;  // registered for WM_TOUCH
  LPARAM extra = 0;          // the mouse messages' extra info (touch's, for programs that read the touch)
  bool pressAndHold = true;
  POINT origin{}, last{};
  ULONGLONG downAt = 0;
  // Panning: the window scrolled, its bar, where it was, its units per pixel.
  HWND scroller = nullptr;
  int bar = SB_VERT;
  int startPos = 0;
  double unitsPerPx = 0;
  double offset = 0;           // the finger's way along the bar's axis since the pan started
  double velocity = 0;         // pixels per ms (flick)
  ULONGLONG lastMoveAt = 0;
  // The finger's last positions along the axis, by the pad's clock (ms):
  // its speed as it is lifted.
  struct Sample {
    double t, pos;
  };
  Sample samples[16]{};
  int sampleCount = 0;
  UINT_PTR fling = 0;          // its thread timer while the content glides on
  ULONGLONG flingAt = 0;
};
std::recursive_mutex g_promoMu;
Promotion g_promo;
struct LastClick {
  HWND h = nullptr;
  ULONGLONG at = 0;
  POINT pt{};
} g_lastClick;
uintptr_t g_touchSeq = 0;

int Dpi(HWND h) {
  const UINT d = GetDpiForWindow(h);
  return d ? (int)d : 96;
}

// Where the mouse messages go: the window that captured the mouse, else
// the one under the point.
HWND MouseTarget(POINT s) {
  if (g_vcapture && IsWindow(g_vcapture)) return g_vcapture;
  HWND main;
  {
    std::lock_guard l(g_mu);
    main = g_main;
  }
  return main ? ChildAt(TopAt(s, main), s) : g_promo.h;
}

void PostMouse(HWND target, UINT msg, WPARAM keys, POINT s) {
  if (!target) return;
  POINT c = s;
  ScreenToClient(target, &c);
  QueuePadMessage(target, msg, keys, MAKELPARAM(c.x, c.y), g_promo.extra);
}

// The left button down at `s`: a double click when it follows a click on
// the same window, soon and close by, and the window takes them.
void PostLeftDown(HWND target, POINT s) {
  const ULONGLONG now = GetTickCount64();
  const int tol = std::max(GetSystemMetrics(SM_CXDOUBLECLK), MulDiv(20, Dpi(target), 96));
  const bool dbl = g_lastClick.h == target && now - g_lastClick.at <= GetDoubleClickTime() &&
                   std::abs(s.x - g_lastClick.pt.x) <= tol && std::abs(s.y - g_lastClick.pt.y) <= tol &&
                   (GetClassLongPtrW(target, GCL_STYLE) & CS_DBLCLKS);
  g_lastClick = dbl ? LastClick{} : LastClick{target, now, s};
  PostMouse(target, WM_MOUSEMOVE, 0, s);
  PostMouse(target, dbl ? WM_LBUTTONDBLCLK : WM_LBUTTONDOWN, MK_LBUTTON, s);
  if (Tracing()) HookLog("trace: touch: left %s on %p", dbl ? "double click" : "down", (void*)target);
}

// What scrolls under the finger along the axis: the window or a parent of
// it with that scroll bar, enabled, with somewhere to go.
HWND Scroller(HWND h, int bar) {
  for (HWND w = h; w; w = GetAncestor(w, GA_PARENT)) {
    if (w == GetDesktopWindow()) break;
    const DWORD st = (DWORD)GetWindowLongW(w, GWL_STYLE);
    if (st & (bar == SB_VERT ? WS_VSCROLL : WS_HSCROLL)) {
      SCROLLINFO si{sizeof si, SIF_ALL};
      SCROLLBARINFO sb{sizeof sb};
      if (GetScrollInfo(w, bar, &si) && si.nMax - si.nMin + 1 > (int)std::max(si.nPage, 1u) &&
          !(GetScrollBarInfo(w, bar == SB_VERT ? OBJID_VSCROLL : OBJID_HSCROLL, &sb) &&
            (sb.rgstate[0] & (STATE_SYSTEM_UNAVAILABLE | STATE_SYSTEM_INVISIBLE))))
        return w;
    }
    if (!(st & WS_CHILD)) break;
  }
  return nullptr;
}

int ScrollPos(HWND w, int bar) {
  SCROLLINFO si{sizeof si, SIF_POS};
  return GetScrollInfo(w, bar, &si) ? si.nPos : 0;
}

void StartPan(Promotion& p, int bar, HWND scroller) {
  p.state = Promotion::Panning;
  p.scroller = scroller;
  p.bar = bar;
  SCROLLINFO si{sizeof si, SIF_ALL};
  GetScrollInfo(scroller, bar, &si);
  p.startPos = si.nPos;
  RECT rc{};
  GetClientRect(scroller, &rc);
  const int extent = bar == SB_VERT ? rc.bottom - rc.top : rc.right - rc.left;
  // A page is what the window shows: as many units as its pixels (lines,
  // items, pixels); without one, a line every 20 pixels or so.
  p.unitsPerPx = si.nPage && extent > 0 ? (double)si.nPage / extent : 1.0 / MulDiv(20, Dpi(scroller), 96);
  p.offset = 0;
  p.velocity = 0;
  p.sampleCount = 0;
  if (Tracing())
    HookLog("trace: touch: panning %p (%s bar, pos %d, page %u, %.3f units/px)", (void*)scroller,
            bar == SB_VERT ? "vertical" : "horizontal", si.nPos, si.nPage, p.unitsPerPx);
}

// The content where the finger took it: line by line (as the program
// scrolls them), until there; false once it goes no further.
bool PanTo(Promotion& p) {
  if (!IsWindow(p.scroller)) return false;
  SCROLLINFO si{sizeof si, SIF_ALL};
  if (!GetScrollInfo(p.scroller, p.bar, &si)) return false;
  const int maxPos = si.nMax - (int)std::max(si.nPage, 1u) + 1;
  const int want = std::clamp(p.startPos - (int)std::lround(p.offset * p.unitsPerPx), si.nMin, std::max(si.nMin, maxPos));
  const UINT msg = p.bar == SB_VERT ? WM_VSCROLL : WM_HSCROLL;
  for (int i = 0; i < 64; ++i) {
    const int cur = ScrollPos(p.scroller, p.bar);
    if (cur == want) return true;
    DWORD_PTR r;
    SendMessageTimeoutW(p.scroller, msg, cur < want ? SB_LINEDOWN : SB_LINEUP, 0, SMTO_ABORTIFHUNG, 200, &r);
    const int now = ScrollPos(p.scroller, p.bar);
    if (now == cur) return false;                       // (at its end, or it does not scroll by lines)
    if ((now - want) * (cur - want) < 0) return true;   // (a line further than the finger: close enough)
  }
  return true;
}

void EndPan(Promotion& p) {
  DWORD_PTR r;
  if (IsWindow(p.scroller))
    SendMessageTimeoutW(p.scroller, p.bar == SB_VERT ? WM_VSCROLL : WM_HSCROLL, SB_ENDSCROLL, 0, SMTO_ABORTIFHUNG, 200, &r);
  p.scroller = nullptr;
}

void StopFling(Promotion& p) {
  if (!p.fling) return;
  KillTimer(nullptr, p.fling);
  p.fling = 0;
  EndPan(p);
}

// A flick: the content glides on, slowing down (the window's thread timer).
void CALLBACK FlingStep(HWND, UINT, UINT_PTR id, DWORD) {
  std::lock_guard l(g_promoMu);
  Promotion& p = g_promo;
  if (id != p.fling) return (void)KillTimer(nullptr, id);
  const ULONGLONG now = GetTickCount64();
  const double dt = (double)std::min<ULONGLONG>(now - p.flingAt, 50);
  p.flingAt = now;
  p.offset += p.velocity * dt;
  p.velocity *= std::pow(0.996, dt);
  if (!PanTo(p) || std::abs(p.velocity) < 0.03) StopFling(p);
}

TOUCHINPUT PadTouchInput(POINT s, DWORD flags) {
  TOUCHINPUT t{};
  t.x = s.x * 100;
  t.y = s.y * 100;
  t.hSource = kPadPointerDevice;
  t.dwID = kPadPointerId;
  t.dwFlags = flags | TOUCHEVENTF_PRIMARY;
  t.dwMask = TOUCHINPUTMASKF_CONTACTAREA;
  t.dwTime = GetTickCount();
  t.cxContact = t.cyContact = 800;  // (8 pixels)
  return t;
}

void PostTouch(HWND h, POINT s, DWORD flags) {
  const TOUCHINPUT t = PadTouchInput(s, flags);
  const uintptr_t handle = kPadTouchTag | (++g_touchSeq & ~kPadTouchMask);
  QueuePadMessage(h, WM_TOUCH, MAKEWPARAM(1, 0), (LPARAM)handle, 0, &t);
}

// When the pad saw it (ms), not when the window got to it.
double PointerMs(const POINTER_TOUCH_INFO& p) {
  static const double freq = [] {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return (double)f.QuadPart / 1000.0;
  }();
  return (double)p.pointerInfo.PerformanceCount / freq;
}

// DefWindowProc got the pad's pointer message `msg` (the window's thread).
void PromotePadPointer(HWND h, UINT msg) {
  if (msg != WM_POINTERDOWN && msg != WM_POINTERUPDATE && msg != WM_POINTERUP) return;
  const POINTER_TOUCH_INFO& ptr = CurPtr();
  if (msg == WM_POINTERUPDATE && !(ptr.pointerInfo.pointerFlags & POINTER_FLAG_INCONTACT)) return;
  // (one window's DefWindowProc handles a message once: the frame is its id)
  static thread_local UINT32 lastFrame = 0;
  if (ptr.pointerInfo.frameId == lastFrame) return;
  lastFrame = ptr.pointerInfo.frameId;
  const POINT s = ptr.pointerInfo.ptPixelLocation;
  const ULONGLONG now = GetTickCount64();
  std::lock_guard l(g_promoMu);
  Promotion& p = g_promo;
  if (msg == WM_POINTERDOWN) {
    StopFling(p);
    const HANDLE prop = GetPropW(h, L"MicrosoftTabletPenServiceProperty");
    const HANDLE rootProp = GetPropW(GetAncestor(h, GA_ROOT), L"MicrosoftTabletPenServiceProperty");
    p = Promotion{};
    p.h = h;
    p.touchWindow = IsTouchWindow(h, nullptr) != FALSE;
    // A program that read the touch tells its mouse messages apart; one that
    // never did takes them for the mouse's (WPF's would drop them).
    p.extra = p.touchWindow || g_ptrQueried ? kTouchSignature : 0;
    p.pressAndHold = !(((uintptr_t)prop | (uintptr_t)rootProp) & kTabletDisablePressAndHold);
    p.origin = p.last = s;
    p.downAt = p.lastMoveAt = now;
    if (Tracing())
      HookLog("trace: touch: down on %p (%s, press and hold %d)", (void*)h, p.touchWindow ? "WM_TOUCH" : "gestures",
              (int)p.pressAndHold);
    if (p.touchWindow) {
      PostTouch(h, s, TOUCHEVENTF_DOWN | TOUCHEVENTF_INRANGE);
      PostLeftDown(h, s);
      p.state = Promotion::Down;
      return;
    }
    PostMouse(h, WM_MOUSEMOVE, 0, s);  // (the cursor goes there at once)
    if (!p.pressAndHold && !Scroller(h, SB_VERT) && !Scroller(h, SB_HORZ)) {
      PostLeftDown(h, s);  // (nothing to tell apart: at once)
      p.state = Promotion::Down;
    } else {
      p.state = Promotion::Pending;
    }
    return;
  }
  if (p.state == Promotion::Idle) return;
  if (msg == WM_POINTERUPDATE) {
    if (p.touchWindow) PostTouch(p.h, s, TOUCHEVENTF_MOVE | TOUCHEVENTF_INRANGE);
    if (p.state == Promotion::Pending) {
      const int slop = MulDiv(10, Dpi(p.h), 96);
      const int dx = s.x - p.origin.x, dy = s.y - p.origin.y;
      if (std::abs(dx) <= slop && std::abs(dy) <= slop) return;
      const int bar = std::abs(dy) >= std::abs(dx) ? SB_VERT : SB_HORZ;
      if (HWND sc = Scroller(p.h, bar)) {
        StartPan(p, bar, sc);
      } else {
        PostLeftDown(p.h, p.origin);
        p.state = Promotion::Dragging;
      }
    }
    if (p.state == Promotion::Panning) {
      const int d = p.bar == SB_VERT ? s.y - p.last.y : s.x - p.last.x;
      p.offset += d;
      if (p.sampleCount == 16) std::move(p.samples + 1, p.samples + 16, p.samples), --p.sampleCount;
      p.samples[p.sampleCount++] = {PointerMs(ptr), p.offset};
      p.last = s;
      p.lastMoveAt = now;
      PanTo(p);
      return;
    }
    p.last = s;
    p.lastMoveAt = now;
    PostMouse(MouseTarget(s), WM_MOUSEMOVE, MK_LBUTTON, s);
    return;
  }
  // WM_POINTERUP
  if (p.touchWindow) PostTouch(p.h, s, TOUCHEVENTF_UP);
  switch (p.state) {
    case Promotion::Pending:
      if (p.pressAndHold && now - p.downAt >= kPressAndHoldMs) {
        PostMouse(p.h, WM_MOUSEMOVE, 0, p.origin);
        PostMouse(p.h, WM_RBUTTONDOWN, MK_RBUTTON, p.origin);
        PostMouse(p.h, WM_RBUTTONUP, 0, p.origin);
        if (Tracing()) HookLog("trace: touch: press and hold: right click on %p", (void*)p.h);
      } else {
        PostLeftDown(p.h, p.origin);
        PostMouse(p.h, WM_LBUTTONUP, 0, p.origin);
      }
      break;
    case Promotion::Down:
    case Promotion::Dragging:
      PostMouse(MouseTarget(s), WM_LBUTTONUP, 0, s);
      break;
    case Promotion::Panning:
      // A flick (still moving as it was lifted): it glides on.
      // (its speed over the last 100 ms it moved)
      if (p.sampleCount >= 2) {
        const auto& last = p.samples[p.sampleCount - 1];
        int i = p.sampleCount - 2;
        while (i > 0 && last.t - p.samples[i - 1].t <= 100) --i;
        const double span = last.t - p.samples[i].t;
        if (span >= 20) p.velocity = std::clamp((last.pos - p.samples[i].pos) / span, -8.0, 8.0);
      }
      if (now - p.lastMoveAt < 60 && std::abs(p.velocity) > 0.25) {
        p.flingAt = now;
        p.fling = SetTimer(nullptr, 0, 15, FlingStep);
      }
      if (!p.fling) EndPan(p);
      break;
    default: break;
  }
  p.state = Promotion::Idle;
  PadPointerLeft();  // (a finger: no hover once lifted, after its messages)
}

// ---------------------------------------------------------------- what the program reads about it
using GetTouchInputInfoFn = BOOL(WINAPI*)(HTOUCHINPUT, UINT, PTOUCHINPUT, int);
GetTouchInputInfoFn oGetTouchInputInfo;
bool PadTouchHandle(HTOUCHINPUT h) { return ((uintptr_t)h & kPadTouchMask) == kPadTouchTag; }
BOOL WINAPI HkGetTouchInputInfo(HTOUCHINPUT h, UINT n, PTOUCHINPUT out, int size) {
  if (!PadTouchHandle(h)) return oGetTouchInputInfo(h, n, out, size);
  if (Tracing()) HookLog("trace: pointer read: GetTouchInputInfo");
  if (!out || n < 1 || size != (int)sizeof(TOUCHINPUT)) return SetLastError(ERROR_INVALID_PARAMETER), FALSE;
  out[0] = t_touch;
  return TRUE;
}
using CloseTouchInputHandleFn = BOOL(WINAPI*)(HTOUCHINPUT);
CloseTouchInputHandleFn oCloseTouchInputHandle;
BOOL WINAPI HkCloseTouchInputHandle(HTOUCHINPUT h) { return PadTouchHandle(h) ? TRUE : oCloseTouchInputHandle(h); }

using GetMessageExtraInfoFn = LPARAM(WINAPI*)();
GetMessageExtraInfoFn oGetMessageExtraInfo;
LPARAM WINAPI HkGetMessageExtraInfo() { return t_padExtra ? t_padExtra : oGetMessageExtraInfo(); }

void HookTouchFunctions() {
  Hook(L"user32", "GetTouchInputInfo", (void*)HkGetTouchInputInfo, &oGetTouchInputInfo);
  Hook(L"user32", "CloseTouchInputHandle", (void*)HkCloseTouchInputHandle, &oCloseTouchInputHandle);
  Hook(L"user32", "GetMessageExtraInfo", (void*)HkGetMessageExtraInfo, &oGetMessageExtraInfo);
}
