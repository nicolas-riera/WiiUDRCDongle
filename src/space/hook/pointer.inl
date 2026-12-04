// The pad's finger as a touch pointer (WM_POINTER*), for windows that read
// pointers: Chrome and Electron (dragging scrolls the page, as a finger on a
// touch screen). Which windows do is found out on their first touch: one that
// asks about the pointer while handling it and does not hand it to
// DefWindowProc reads them; the others keep the mouse messages. The pointer's
// data is what the pointer functions answer for its id.
// (WinUI 3 islands read a pointer of their input site once, then leave it:
// not yet.)
// (part of space_hook.cpp, inside its anonymous namespace)

constexpr UINT32 kPadPointerId = 0x5AD;  // (fits the message's 16-bit id)
HANDLE const kPadPointerDevice = (HANDLE)(uintptr_t)0x5AD0;

POINTER_TOUCH_INFO g_ptr{};           // the next message's data
std::atomic<bool> g_ptrQueried{false};  // the window asked about it
std::atomic<bool> g_ptrDefault{false};  // ... or gave it to DefWindowProc
// What a window does with them (found on its first touch): reads them only
// (Chrome), or hands them to DefWindowProc (as Windows' then: touch input,
// mouse messages; it may have read them first: Unity), or neither (a dialog's
// DefDlgProc: the mouse messages, from the input thread).
enum class PtrUse { Mouse, Reads, Default };
std::map<HWND, PtrUse> g_ptrWindows;
HWND g_ptrTarget = nullptr;           // the window being touched (it has the pointer until lifted)
UINT32 g_ptrFrame = 0;

bool PadId(UINT32 id, const char* fn) {
  if (id != kPadPointerId) return false;
  if (Tracing()) HookLog("trace: pointer read: %s", fn);
  g_ptrQueried = true;
  return true;
}

RECT PadDisplayRect() {
  MONITORINFO mi{sizeof mi};
  HWND h = g_ptr.pointerInfo.hwndTarget;
  GetMonitorInfoW(MonitorFromWindow(h ? h : GetDesktopWindow(), MONITOR_DEFAULTTOPRIMARY), &mi);
  return mi.rcMonitor;
}

// The pointer's state for the next message.
void SetPadPointer(HWND target, POINT s, POINTER_FLAGS flags, POINTER_BUTTON_CHANGE_TYPE change) {
  POINTER_INFO& p = g_ptr.pointerInfo;
  p.pointerType = PT_TOUCH;
  p.pointerId = kPadPointerId;
  p.frameId = ++g_ptrFrame;
  p.pointerFlags = flags | POINTER_FLAG_PRIMARY | POINTER_FLAG_CONFIDENCE;
  p.sourceDevice = kPadPointerDevice;
  p.hwndTarget = target;
  p.ptPixelLocation = p.ptPixelLocationRaw = s;
  const RECT d = PadDisplayRect();
  p.ptHimetricLocation = p.ptHimetricLocationRaw = POINT{s.x - d.left, s.y - d.top};
  p.dwTime = GetTickCount();
  p.historyCount = 1;
  p.InputData = 0;
  p.dwKeyStates = 0;
  LARGE_INTEGER q;
  QueryPerformanceCounter(&q);
  p.PerformanceCount = (UINT64)q.QuadPart;
  p.ButtonChangeType = change;
  g_ptr.touchFlags = TOUCH_FLAG_NONE;
  g_ptr.touchMask = TOUCH_MASK_CONTACTAREA;
  g_ptr.rcContact = RECT{s.x - 4, s.y - 4, s.x + 4, s.y + 4};
  g_ptr.rcContactRaw = g_ptr.rcContact;
  g_ptr.orientation = 0;
  g_ptr.pressure = 0;
}

// Windows refuses pointer messages sent or posted by a program: one of ours
// is posted instead and becomes the pointer message as the window's thread
// takes it from its queue (WH_GETMESSAGE): handled as real input is, in
// order, and the pointer functions answer that very message's data.
struct QueuedPointer {
  UINT msg;  // 0: a marker (the messages before it were handled)
  WPARAM w;
  LPARAM l;
  POINTER_TOUCH_INFO info;
  LPARAM extra = 0;    // what GetMessageExtraInfo answers while it is handled (touch's mouse messages)
  TOUCHINPUT touch{};  // WM_TOUCH: its one contact
};
std::map<LPARAM, QueuedPointer> g_ptrQueue;  // (under g_mu) by sequence number
LPARAM g_ptrSeq = 0;
HANDLE g_ptrMarked = CreateEventW(nullptr, FALSE, FALSE, nullptr);
std::atomic<LPARAM> g_ptrMarkedSeq{0};  // the last marker the window handled
thread_local POINTER_TOUCH_INFO t_ptr{};
thread_local bool t_ptrSet = false;
thread_local TOUCHINPUT t_touch{};  // the WM_TOUCH being handled
const POINTER_TOUCH_INFO& CurPtr() { return t_ptrSet ? t_ptr : g_ptr; }

// Windows' own controls (the list box, dialogs...: their class procedure is
// user32's, through ntdll) hand pointer messages to DefWindowProc inside
// user32, never through its export: their touch is played as they take it.
bool DefaultInsideUser32(HWND h) {
  static const HMODULE user32 = GetModuleHandleW(L"user32.dll"), ntdll = GetModuleHandleW(L"ntdll.dll");
  const auto proc = (LPCWSTR)GetClassLongPtrW(h, GCLP_WNDPROC);
  HMODULE m = nullptr;
  return proc &&
         GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, proc, &m) &&
         (m == user32 || m == ntdll);
}
void PromotePadPointer(HWND h, UINT msg);  // (touch.inl)

// (WH_GETMESSAGE, the window's thread)
void TakePadPointer(MSG* m) {
  QueuedPointer q{};
  {
    std::lock_guard l(g_mu);
    auto it = g_ptrQueue.find(m->lParam);
    if (it == g_ptrQueue.end()) {
      m->message = WM_NULL;
      return;
    }
    q = it->second;
    g_ptrQueue.erase(it);
  }
  if (!q.msg) {
    g_ptrMarkedSeq = m->lParam;
    SetEvent(g_ptrMarked);
    m->message = WM_NULL;
    return;
  }
  t_ptr = q.info;
  t_ptrSet = true;
  t_touch = q.touch;
  t_padExtra = q.extra;
  // The buttons as they are while it is handled (GetKeyState).
  switch (q.msg) {
    case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: SetKey(VK_LBUTTON, true); g_buttons |= MK_LBUTTON; break;
    case WM_LBUTTONUP: SetKey(VK_LBUTTON, false); g_buttons &= ~MK_LBUTTON; break;
    case WM_RBUTTONDOWN: SetKey(VK_RBUTTON, true); g_buttons |= MK_RBUTTON; break;
    case WM_RBUTTONUP: SetKey(VK_RBUTTON, false); g_buttons &= ~MK_RBUTTON; break;
  }
  if (q.msg == WM_TOUCH) {
    // (Windows does not dispatch a WM_TOUCH it did not make: its window
    // procedure gets it as the message is taken, in its place)
    const bool wide = IsWindowUnicode(m->hwnd) != FALSE;
    const auto proc = (WNDPROC)(wide ? GetWindowLongPtrW(m->hwnd, GWLP_WNDPROC) : GetWindowLongPtrA(m->hwnd, GWLP_WNDPROC));
    m->message = WM_NULL;
    if (proc) wide ? CallWindowProcW(proc, m->hwnd, WM_TOUCH, q.w, q.l) : CallWindowProcA(proc, m->hwnd, WM_TOUCH, q.w, q.l);
    t_padExtra = 0;
    return;
  }
  m->message = q.msg;
  m->wParam = q.w;
  m->lParam = q.l;
  if (q.msg >= WM_POINTERUPDATE && q.msg <= WM_POINTERUP && DefaultInsideUser32(m->hwnd)) {
    g_ptrDefault = true;
    PromotePadPointer(m->hwnd, q.msg);
  }
}

LPARAM QueuePadPointer(HWND target, UINT msg, LPARAM l) {
  const POINTER_FLAGS f = g_ptr.pointerInfo.pointerFlags;
  WORD mf = 0;
  if (f & POINTER_FLAG_NEW) mf |= POINTER_MESSAGE_FLAG_NEW;
  if (f & POINTER_FLAG_INRANGE) mf |= POINTER_MESSAGE_FLAG_INRANGE;
  if (f & POINTER_FLAG_INCONTACT) mf |= POINTER_MESSAGE_FLAG_INCONTACT;
  if (f & POINTER_FLAG_FIRSTBUTTON) mf |= POINTER_MESSAGE_FLAG_FIRSTBUTTON;
  if (f & POINTER_FLAG_PRIMARY) mf |= POINTER_MESSAGE_FLAG_PRIMARY;
  if (f & POINTER_FLAG_CONFIDENCE) mf |= POINTER_MESSAGE_FLAG_CONFIDENCE;
  if (Tracing() && msg != WM_POINTERUPDATE) HookLog("trace: pointer message %#x flags %#x", msg, mf);
  LPARAM seq;
  {
    std::lock_guard lk(g_mu);
    if (g_ptrQueue.size() > 512) g_ptrQueue.clear();  // (a window that stopped reading its queue)
    seq = ++g_ptrSeq;
    g_ptrQueue[seq] = {msg, MAKEWPARAM(kPadPointerId, mf), l, g_ptr};
  }
  PostMessageW(target, g_pointerMsg, 0x5350, seq);
  return seq;
}
void SendPadPointer(HWND target, UINT msg, POINT s) { QueuePadPointer(target, msg, MAKELPARAM(s.x, s.y)); }

// What Windows makes of the touch for a window (its mouse messages, WM_TOUCH):
// queued the same way, in order with the rest.
void QueuePadMessage(HWND target, UINT msg, WPARAM w, LPARAM l, LPARAM extra, const TOUCHINPUT* touch = nullptr) {
  LPARAM seq;
  {
    std::lock_guard lk(g_mu);
    if (g_ptrQueue.size() > 512) g_ptrQueue.clear();
    seq = ++g_ptrSeq;
    QueuedPointer& q = g_ptrQueue[seq];
    q = {msg, w, l, {}, extra};
    if (touch) q.touch = *touch;
  }
  PostMessageW(target, g_pointerMsg, 0x5350, seq);
}

// Waits until the window has handled what was queued for it (300 ms at
// most: the pad's input thread waits meanwhile). A late marker of an earlier
// wait does not count for this one.
bool PadPointerHandled(HWND target) {
  const LPARAM mine = QueuePadPointer(target, 0, 0);
  const ULONGLONG until = GetTickCount64() + 300;
  for (;;) {
    if (g_ptrMarkedSeq >= mine) return true;
    const ULONGLONG now = GetTickCount64();
    if (now >= until) return false;
    WaitForSingleObject(g_ptrMarked, (DWORD)(until - now));
  }
}

constexpr POINTER_FLAGS kInContact = POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT | POINTER_FLAG_FIRSTBUTTON;

// The finger down on `target`: true if the window takes pointer messages
// (it has the touch until lifted; what it hands to DefWindowProc becomes
// Windows' touch input and mouse messages there, see touch.inl), false for
// the mouse messages from here.
bool PadPointerDown(HWND hit, POINT s) {
  if (g_ptrWindows.size() > 256) g_ptrWindows.clear();
  HWND target = hit;
  auto it = g_ptrWindows.find(target);
  if (it != g_ptrWindows.end() && it->second == PtrUse::Mouse) return false;
  if (Tracing()) {
    HWND root = GetAncestor(target, GA_ROOT);
    RECT real{}, virt{};
    oGetWindowRect(root, &real);
    {
      std::lock_guard l(g_mu);
      if (Managed* m = Find(root); m && m->virtValid) virt = VirtScreenRect(*m);
    }
    HookLog("trace: touch at %ld,%ld: window really at %ld,%ld %ldx%ld, believed at %ld,%ld %ldx%ld", s.x, s.y, real.left,
            real.top, real.right - real.left, real.bottom - real.top, virt.left, virt.top, virt.right - virt.left,
            virt.bottom - virt.top);
  }
  SetPadPointer(target, s, POINTER_FLAG_NEW | kInContact, POINTER_CHANGE_NONE);
  SendPadPointer(target, WM_POINTERENTER, s);
  g_ptrQueried = false;
  g_ptrDefault = false;
  SetPadPointer(target, s, POINTER_FLAG_DOWN | kInContact, POINTER_CHANGE_FIRSTBUTTON_DOWN);
  SendPadPointer(target, WM_POINTERDOWN, s);
  g_ptrTarget = target;
  if (it != g_ptrWindows.end()) return true;
  if (!PadPointerHandled(target)) {  // (busy: found out next time; it gets them when it can)
    if (Tracing()) HookLog("trace: window %p busy: pointers not found out", (void*)target);
    return true;
  }
  const PtrUse use = g_ptrDefault ? PtrUse::Default : g_ptrQueried ? PtrUse::Reads : PtrUse::Mouse;
  g_ptrWindows[target] = use;
  if (Tracing())
    HookLog("trace: window %p: pointers %s (asked %d, default %d)", (void*)target,
            use == PtrUse::Reads ? "read" : use == PtrUse::Default ? "to DefWindowProc" : "ignored",
            (int)g_ptrQueried, (int)g_ptrDefault);
  if (use != PtrUse::Mouse) return true;
  // It never handled them: the contact is closed, the mouse messages instead.
  SetPadPointer(target, s, POINTER_FLAG_UP, POINTER_CHANGE_FIRSTBUTTON_UP);
  SendPadPointer(target, WM_POINTERUP, s);
  SetPadPointer(target, s, POINTER_FLAG_NONE, POINTER_CHANGE_NONE);
  SendPadPointer(target, WM_POINTERLEAVE, s);
  g_ptrTarget = nullptr;
  return false;
}

// The window takes the touch (pointer messages), as found on an earlier touch.
bool PadPointerWindow(HWND h) {
  auto it = g_ptrWindows.find(h);
  return it != g_ptrWindows.end() && it->second != PtrUse::Mouse;
}

// The window being touched reads the pointer only (Chrome): no mouse messages.
bool PadPointerReadsOnly(HWND h) {
  auto it = g_ptrWindows.find(h);
  return it != g_ptrWindows.end() && it->second == PtrUse::Reads;
}

bool PadPointerMove(POINT s) {
  if (!g_ptrTarget) return false;
  if (!IsWindow(g_ptrTarget)) return g_ptrTarget = nullptr, true;
  SetPadPointer(g_ptrTarget, s, POINTER_FLAG_UPDATE | kInContact, POINTER_CHANGE_NONE);
  SendPadPointer(g_ptrTarget, WM_POINTERUPDATE, s);
  return true;
}

bool PadPointerUp(POINT s) {
  if (!g_ptrTarget) return false;
  HWND t = g_ptrTarget;
  g_ptrTarget = nullptr;
  if (!IsWindow(t)) return true;
  SetPadPointer(t, s, POINTER_FLAG_UP, POINTER_CHANGE_FIRSTBUTTON_UP);
  SendPadPointer(t, WM_POINTERUP, s);
  SetPadPointer(t, s, POINTER_FLAG_NONE, POINTER_CHANGE_NONE);
  SendPadPointer(t, WM_POINTERLEAVE, s);
  return true;
}

// ---------------------------------------------------------------- what the program reads about it
using GetPointerTypeFn = BOOL(WINAPI*)(UINT32, POINTER_INPUT_TYPE*);
GetPointerTypeFn oGetPointerType;
BOOL WINAPI HkGetPointerType(UINT32 id, POINTER_INPUT_TYPE* t) {
  if (!PadId(id, "GetPointerType")) return oGetPointerType(id, t);
  if (t) *t = CurPtr().pointerInfo.pointerType;
  return TRUE;
}

using GetPointerCursorIdFn = BOOL(WINAPI*)(UINT32, UINT32*);
GetPointerCursorIdFn oGetPointerCursorId;
BOOL WINAPI HkGetPointerCursorId(UINT32 id, UINT32* c) {
  if (!PadId(id, "GetPointerCursorId")) return oGetPointerCursorId(id, c);
  if (c) *c = 0;
  return TRUE;
}

using GetPointerInfoFn = BOOL(WINAPI*)(UINT32, POINTER_INFO*);
GetPointerInfoFn oGetPointerInfo;
BOOL WINAPI HkGetPointerInfo(UINT32 id, POINTER_INFO* p) {
  if (!PadId(id, "GetPointerInfo")) return oGetPointerInfo(id, p);
  if (p) *p = CurPtr().pointerInfo;
  return TRUE;
}

using GetPointerTouchInfoFn = BOOL(WINAPI*)(UINT32, POINTER_TOUCH_INFO*);
GetPointerTouchInfoFn oGetPointerTouchInfo;
BOOL WINAPI HkGetPointerTouchInfo(UINT32 id, POINTER_TOUCH_INFO* p) {
  if (!PadId(id, "GetPointerTouchInfo")) return oGetPointerTouchInfo(id, p);
  if (p) *p = CurPtr();
  return TRUE;
}

// One entry (one pointer, no history): the arrays' forms.
template <typename T>
BOOL OneEntry(UINT32* count, T* out, const T& v) {
  if (!count) return SetLastError(ERROR_INVALID_PARAMETER), FALSE;
  if (!out) return *count = 1, TRUE;
  if (*count < 1) return *count = 1, SetLastError(ERROR_INSUFFICIENT_BUFFER), FALSE;
  *out = v;
  *count = 1;
  return TRUE;
}

using GetPointerArrayFn = BOOL(WINAPI*)(UINT32, UINT32*, POINTER_INFO*);
using GetTouchArrayFn = BOOL(WINAPI*)(UINT32, UINT32*, POINTER_TOUCH_INFO*);
GetPointerArrayFn oGetPointerFrameInfo, oGetPointerInfoHistory;
GetTouchArrayFn oGetPointerFrameTouchInfo, oGetPointerTouchInfoHistory;
BOOL WINAPI HkGetPointerFrameInfo(UINT32 id, UINT32* n, POINTER_INFO* p) {
  return PadId(id, "GetPointerFrameInfo") ? OneEntry(n, p, CurPtr().pointerInfo) : oGetPointerFrameInfo(id, n, p);
}
BOOL WINAPI HkGetPointerInfoHistory(UINT32 id, UINT32* n, POINTER_INFO* p) {
  return PadId(id, "GetPointerInfoHistory") ? OneEntry(n, p, CurPtr().pointerInfo) : oGetPointerInfoHistory(id, n, p);
}
BOOL WINAPI HkGetPointerFrameTouchInfo(UINT32 id, UINT32* n, POINTER_TOUCH_INFO* p) {
  return PadId(id, "GetPointerFrameTouchInfo") ? OneEntry(n, p, CurPtr()) : oGetPointerFrameTouchInfo(id, n, p);
}
BOOL WINAPI HkGetPointerTouchInfoHistory(UINT32 id, UINT32* n, POINTER_TOUCH_INFO* p) {
  return PadId(id, "GetPointerTouchInfoHistory") ? OneEntry(n, p, CurPtr()) : oGetPointerTouchInfoHistory(id, n, p);
}

using GetPointerHistory2Fn = BOOL(WINAPI*)(UINT32, UINT32*, UINT32*, POINTER_INFO*);
using GetTouchHistory2Fn = BOOL(WINAPI*)(UINT32, UINT32*, UINT32*, POINTER_TOUCH_INFO*);
GetPointerHistory2Fn oGetPointerFrameInfoHistory;
GetTouchHistory2Fn oGetPointerFrameTouchInfoHistory;
template <typename T>
BOOL OneFrame(UINT32* entries, UINT32* pointers, T* out, const T& v) {
  if (!entries || !pointers) return SetLastError(ERROR_INVALID_PARAMETER), FALSE;
  if (!out) return *entries = *pointers = 1, TRUE;
  if (*entries < 1 || *pointers < 1) return *entries = *pointers = 1, SetLastError(ERROR_INSUFFICIENT_BUFFER), FALSE;
  *out = v;
  *entries = *pointers = 1;
  return TRUE;
}
BOOL WINAPI HkGetPointerFrameInfoHistory(UINT32 id, UINT32* e, UINT32* n, POINTER_INFO* p) {
  return PadId(id, "GetPointerFrameInfoHistory") ? OneFrame(e, n, p, CurPtr().pointerInfo) : oGetPointerFrameInfoHistory(id, e, n, p);
}
BOOL WINAPI HkGetPointerFrameTouchInfoHistory(UINT32 id, UINT32* e, UINT32* n, POINTER_TOUCH_INFO* p) {
  return PadId(id, "GetPointerFrameTouchInfoHistory") ? OneFrame(e, n, p, CurPtr()) : oGetPointerFrameTouchInfoHistory(id, e, n, p);
}

using GetPointerPenInfoFn = BOOL(WINAPI*)(UINT32, POINTER_PEN_INFO*);
GetPointerPenInfoFn oGetPointerPenInfo;
BOOL WINAPI HkGetPointerPenInfo(UINT32 id, POINTER_PEN_INFO* p) {
  if (!PadId(id, "GetPointerPenInfo")) return oGetPointerPenInfo(id, p);
  SetLastError(ERROR_DATATYPE_MISMATCH);
  return FALSE;
}

using GetPointerInputTransformFn = BOOL(WINAPI*)(UINT32, UINT32, INPUT_TRANSFORM*);
GetPointerInputTransformFn oGetPointerInputTransform;
BOOL WINAPI HkGetPointerInputTransform(UINT32 id, UINT32 n, INPUT_TRANSFORM* t) {
  if (!PadId(id, "GetPointerInputTransform")) return oGetPointerInputTransform(id, n, t);
  for (UINT32 i = 0; t && i < n; ++i) {
    t[i] = {};
    t[i]._11 = t[i]._22 = t[i]._33 = t[i]._44 = 1.f;
  }
  return TRUE;
}

using SkipPointerFrameMessagesFn = BOOL(WINAPI*)(UINT32);
SkipPointerFrameMessagesFn oSkipPointerFrameMessages;
BOOL WINAPI HkSkipPointerFrameMessages(UINT32 id) { return PadId(id, "SkipPointerFrameMessages") ? TRUE : oSkipPointerFrameMessages(id); }

// The pad's touch "screen": the monitor it is parked on, in pixels.
using GetPointerDeviceFn = BOOL(WINAPI*)(HANDLE, POINTER_DEVICE_INFO*);
GetPointerDeviceFn oGetPointerDevice;
BOOL WINAPI HkGetPointerDevice(HANDLE dev, POINTER_DEVICE_INFO* d) {
  if (dev != kPadPointerDevice) return oGetPointerDevice(dev, d);
  if (Tracing()) HookLog("trace: pointer read: GetPointerDevice");
  if (!d) return FALSE;
  *d = {};
  d->displayOrientation = 0;  // (not rotated)
  d->device = kPadPointerDevice;
  d->pointerDeviceType = POINTER_DEVICE_TYPE_TOUCH;
  HWND h = g_ptr.pointerInfo.hwndTarget;
  d->monitor = MonitorFromWindow(h ? h : GetDesktopWindow(), MONITOR_DEFAULTTOPRIMARY);
  d->startingCursorId = 0;
  d->maxActiveContacts = 1;
  wcscpy_s(d->productString, L"Wii U GamePad");
  return TRUE;
}

using GetPointerDeviceRectsFn = BOOL(WINAPI*)(HANDLE, RECT*, RECT*);
GetPointerDeviceRectsFn oGetPointerDeviceRects;
BOOL WINAPI HkGetPointerDeviceRects(HANDLE dev, RECT* devRect, RECT* dispRect) {
  if (dev != kPadPointerDevice) return oGetPointerDeviceRects(dev, devRect, dispRect);
  if (Tracing()) HookLog("trace: pointer read: GetPointerDeviceRects");
  const RECT d = PadDisplayRect();
  if (devRect) *devRect = RECT{0, 0, d.right - d.left, d.bottom - d.top};
  if (dispRect) *dispRect = d;
  return TRUE;
}

using GetPointerDevicePropertiesFn = BOOL(WINAPI*)(HANDLE, UINT32*, POINTER_DEVICE_PROPERTY*);
GetPointerDevicePropertiesFn oGetPointerDeviceProperties;
BOOL WINAPI HkGetPointerDeviceProperties(HANDLE dev, UINT32* n, POINTER_DEVICE_PROPERTY* p) {
  if (dev != kPadPointerDevice) return oGetPointerDeviceProperties(dev, n, p);
  if (Tracing()) HookLog("trace: pointer read: GetPointerDeviceProperties");
  if (n) *n = 0;
  return TRUE;
}

// A touch screen, to the program: Chromium (Chrome, Steam's Big Picture,
// Electron) and others only take touch input for real when Windows says
// there is one (an integrated, multi-touch digitizer, ready), and list its
// device.
using GetSystemMetricsFn = int(WINAPI*)(int);
GetSystemMetricsFn oGetSystemMetrics;
// (and the screen's size: the pad's, see small_screen.inl)
int SmallScreenMetric(int i, int v) {
  space::Shared* sh = g_sh;
  if (!SmallScreen() || !sh) return v;
  switch (i) {
    case SM_CXSCREEN: case SM_CXFULLSCREEN: case SM_CXMAXIMIZED: case SM_CXVIRTUALSCREEN: return sh->clientW & ~15;  // (see SmallW)
    case SM_CYSCREEN: case SM_CYFULLSCREEN: case SM_CYMAXIMIZED: case SM_CYVIRTUALSCREEN: return sh->clientH;
    case SM_CMONITORS: return 1;
    case SM_XVIRTUALSCREEN: return sh->parkX;  // (see SmallRect)
    case SM_YVIRTUALSCREEN: return sh->parkY;
    default: return v;
  }
}
int WINAPI HkGetSystemMetrics(int i) {
  const int v = SmallScreenMetric(i, oGetSystemMetrics(i));
  if (i == SM_DIGITIZER) return v | NID_INTEGRATED_TOUCH | NID_MULTI_INPUT | NID_READY;
  if (i == SM_MAXIMUMTOUCHES) return std::max(v, 10);
  return v;
}
using GetSystemMetricsForDpiFn = int(WINAPI*)(int, UINT);
GetSystemMetricsForDpiFn oGetSystemMetricsForDpi;
int WINAPI HkGetSystemMetricsForDpi(int i, UINT dpi) {
  const int v = SmallScreenMetric(i, oGetSystemMetricsForDpi(i, dpi));
  if (i == SM_DIGITIZER) return v | NID_INTEGRATED_TOUCH | NID_MULTI_INPUT | NID_READY;
  if (i == SM_MAXIMUMTOUCHES) return std::max(v, 10);
  return v;
}
using GetPointerDevicesFn = BOOL(WINAPI*)(UINT32*, POINTER_DEVICE_INFO*);
GetPointerDevicesFn oGetPointerDevices;
BOOL WINAPI HkGetPointerDevices(UINT32* count, POINTER_DEVICE_INFO* devs) {
  if (!count) return oGetPointerDevices(count, devs);
  UINT32 n = 0;
  if (!oGetPointerDevices(&n, nullptr)) n = 0;
  if (!devs) return *count = n + 1, TRUE;
  if (*count < n + 1) return *count = n + 1, SetLastError(ERROR_INSUFFICIENT_BUFFER), FALSE;
  UINT32 got = n;
  if (n && !oGetPointerDevices(&got, devs)) got = 0;
  HkGetPointerDevice(kPadPointerDevice, &devs[got]);
  *count = got + 1;
  return TRUE;
}

// A pointer message of the pad's that reached DefWindowProc: Windows' own
// handling of it, played (touch.inl): WM_TOUCH, the mouse messages.
bool PadPointerMessage(UINT m, WPARAM w) {
  return m >= WM_POINTERUPDATE && m <= WM_POINTERLEAVE && GET_POINTERID_WPARAM(w) == kPadPointerId;
}
using DefWindowProcFn = LRESULT(WINAPI*)(HWND, UINT, WPARAM, LPARAM);
DefWindowProcFn oDefWindowProcW, oDefWindowProcA;
LRESULT WINAPI HkDefWindowProcW(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (PadPointerMessage(m, w)) return g_ptrDefault = true, PromotePadPointer(h, m), 0;
  return oDefWindowProcW(h, m, w, l);
}
LRESULT WINAPI HkDefWindowProcA(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (PadPointerMessage(m, w)) return g_ptrDefault = true, PromotePadPointer(h, m), 0;
  return oDefWindowProcA(h, m, w, l);
}

void HookPointerFunctions() {
  Hook(L"user32", "GetPointerType", (void*)HkGetPointerType, &oGetPointerType);
  Hook(L"user32", "GetPointerCursorId", (void*)HkGetPointerCursorId, &oGetPointerCursorId);
  Hook(L"user32", "GetPointerInfo", (void*)HkGetPointerInfo, &oGetPointerInfo);
  Hook(L"user32", "GetPointerTouchInfo", (void*)HkGetPointerTouchInfo, &oGetPointerTouchInfo);
  Hook(L"user32", "GetPointerFrameInfo", (void*)HkGetPointerFrameInfo, &oGetPointerFrameInfo);
  Hook(L"user32", "GetPointerInfoHistory", (void*)HkGetPointerInfoHistory, &oGetPointerInfoHistory);
  Hook(L"user32", "GetPointerFrameTouchInfo", (void*)HkGetPointerFrameTouchInfo, &oGetPointerFrameTouchInfo);
  Hook(L"user32", "GetPointerTouchInfoHistory", (void*)HkGetPointerTouchInfoHistory, &oGetPointerTouchInfoHistory);
  Hook(L"user32", "GetPointerFrameInfoHistory", (void*)HkGetPointerFrameInfoHistory, &oGetPointerFrameInfoHistory);
  Hook(L"user32", "GetPointerFrameTouchInfoHistory", (void*)HkGetPointerFrameTouchInfoHistory,
       &oGetPointerFrameTouchInfoHistory);
  Hook(L"user32", "GetPointerPenInfo", (void*)HkGetPointerPenInfo, &oGetPointerPenInfo);
  Hook(L"user32", "GetPointerInputTransform", (void*)HkGetPointerInputTransform, &oGetPointerInputTransform);
  Hook(L"user32", "SkipPointerFrameMessages", (void*)HkSkipPointerFrameMessages, &oSkipPointerFrameMessages);
  Hook(L"user32", "GetPointerDevice", (void*)HkGetPointerDevice, &oGetPointerDevice);
  Hook(L"user32", "GetPointerDeviceRects", (void*)HkGetPointerDeviceRects, &oGetPointerDeviceRects);
  Hook(L"user32", "GetPointerDeviceProperties", (void*)HkGetPointerDeviceProperties, &oGetPointerDeviceProperties);
  Hook(L"user32", "GetSystemMetrics", (void*)HkGetSystemMetrics, &oGetSystemMetrics);
  Hook(L"user32", "GetSystemMetricsForDpi", (void*)HkGetSystemMetricsForDpi, &oGetSystemMetricsForDpi);
  Hook(L"user32", "GetPointerDevices", (void*)HkGetPointerDevices, &oGetPointerDevices);
  Hook(L"user32", "DefWindowProcW", (void*)HkDefWindowProcW, &oDefWindowProcW);
  Hook(L"user32", "DefWindowProcA", (void*)HkDefWindowProcA, &oDefWindowProcA);
}
