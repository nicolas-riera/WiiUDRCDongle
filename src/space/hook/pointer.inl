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
std::map<HWND, bool> g_ptrWindows;    // window -> reads pointers (found on its first touch)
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
};
std::map<LPARAM, QueuedPointer> g_ptrQueue;  // (under g_mu) by sequence number
LPARAM g_ptrSeq = 0;
HANDLE g_ptrMarked = CreateEventW(nullptr, FALSE, FALSE, nullptr);
std::atomic<LPARAM> g_ptrMarkedSeq{0};  // the last marker the window handled
thread_local POINTER_TOUCH_INFO t_ptr{};
thread_local bool t_ptrSet = false;
const POINTER_TOUCH_INFO& CurPtr() { return t_ptrSet ? t_ptr : g_ptr; }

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
  m->message = q.msg;
  m->wParam = q.w;
  m->lParam = q.l;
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

// The finger down on `target`: true if the window reads pointers (it has
// the touch: no mouse message), false for the mouse messages.
bool PadPointerDown(HWND hit, POINT s) {
  if (g_ptrWindows.size() > 256) g_ptrWindows.clear();
  HWND target = hit;
  auto it = g_ptrWindows.find(target);
  if (it != g_ptrWindows.end() && !it->second) return false;
  SetPadPointer(target, s, POINTER_FLAG_NEW | kInContact, POINTER_CHANGE_NONE);
  SendPadPointer(target, WM_POINTERENTER, s);
  g_ptrQueried = false;
  g_ptrDefault = false;
  SetPadPointer(target, s, POINTER_FLAG_DOWN | kInContact, POINTER_CHANGE_FIRSTBUTTON_DOWN);
  SendPadPointer(target, WM_POINTERDOWN, s);
  if (it == g_ptrWindows.end() && !PadPointerHandled(target)) {  // (busy: found out next time)
    // The contact is closed at once (it comes after the down, whenever the
    // window gets to it): never a finger left on the window, touching later
    // on its own. This touch goes as the mouse.
    if (Tracing()) HookLog("trace: window %p busy: pointers not found out", (void*)target);
    SetPadPointer(target, s, POINTER_FLAG_UP, POINTER_CHANGE_FIRSTBUTTON_UP);
    SendPadPointer(target, WM_POINTERUP, s);
    SetPadPointer(target, s, POINTER_FLAG_NONE, POINTER_CHANGE_NONE);
    SendPadPointer(target, WM_POINTERLEAVE, s);
    g_ptrTarget = nullptr;
    return false;
  }
  const bool reads = it != g_ptrWindows.end() || (g_ptrQueried && !g_ptrDefault);
  if (it == g_ptrWindows.end()) {
    g_ptrWindows[target] = reads;
    if (Tracing())
      HookLog("trace: window %p %s pointers (asked %d, default %d)", (void*)target, reads ? "reads" : "does not read",
              (int)g_ptrQueried, (int)g_ptrDefault);
  }
  if (!reads) {  // (it never saw a touch: no leave)
    g_ptrTarget = nullptr;
    return false;
  }
  g_ptrTarget = target;
  return true;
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
    case SM_CXSCREEN: case SM_CXFULLSCREEN: case SM_CXMAXIMIZED: return sh->clientW;
    case SM_CYSCREEN: case SM_CYFULLSCREEN: case SM_CYMAXIMIZED: return sh->clientH;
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

// A pointer message of the pad's that reached DefWindowProc: the window
// does not read pointers (it gets the mouse messages instead).
bool PadPointerMessage(UINT m, WPARAM w) {
  return m >= WM_POINTERUPDATE && m <= WM_POINTERLEAVE && GET_POINTERID_WPARAM(w) == kPadPointerId;
}
using DefWindowProcFn = LRESULT(WINAPI*)(HWND, UINT, WPARAM, LPARAM);
DefWindowProcFn oDefWindowProcW, oDefWindowProcA;
LRESULT WINAPI HkDefWindowProcW(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (PadPointerMessage(m, w)) return g_ptrDefault = true, 0;
  return oDefWindowProcW(h, m, w, l);
}
LRESULT WINAPI HkDefWindowProcA(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (PadPointerMessage(m, w)) return g_ptrDefault = true, 0;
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
