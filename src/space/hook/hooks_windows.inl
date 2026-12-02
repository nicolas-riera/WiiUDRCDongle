// Hooks: placement, showing, focus, activation, foreground.
// (part of space_hook.cpp, inside its anonymous namespace)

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
  if (Tracing() && !(f & SWP_NOSIZE) && (IsPad(h) || IsPad(GetAncestor(h, GA_ROOT))))
    HookLog("trace: geometry: SetWindowPos %p%s %d,%d %dx%d flags %#x", (void*)h, IsPad(h) ? "" : " (child)", x, y, cx, cy, f);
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
void LeftForParent(HWND child, HWND parent);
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
  LeftForParent(child, parent);
  return r;
}

// A pad window put in another window (by this program, or by another one:
// WebView2's page, created by its browser process, goes into the app's
// window from the app's process): no longer a window of its own.
void LeftForParent(HWND child, HWND parent) {
  DWORD ex;
  HWND next = nullptr;
  bool place = false;
  RECT placed{};
  {
    std::lock_guard l(g_mu);
    auto it = std::find_if(g_wins.begin(), g_wins.end(), [&](auto& w) { return w.h == child; });
    if (it == g_wins.end()) return;
    // In another program's window: that one is on the pad too (cloaked
    // there): never reported hidden to us (Chromium stops drawing a page
    // whose window it believes hidden: the app showed white).
    DWORD pid = 0;
    HWND root = GetAncestor(parent, GA_ROOT);
    GetWindowThreadProcessId(root, &pid);
    if (root && pid != GetCurrentProcessId()) g_hosts.insert(root);
    // Put there by another program: the pad's geometry it got meanwhile
    // (parked: 40 px into its holder, WebView2's page cut off) undone: its
    // holder's whole client area, as WebView2's page is (what it believes
    // of its place is the PC's, not its holder's).
    // (moved below, out of the lock: its thread may be waiting for it)
    if (pid != GetCurrentProcessId()) place = GetClientRect(parent, &placed) != FALSE;
    ex = it->origKnown ? it->origEx : ((DWORD)GetWindowLongW(child, GWL_EXSTYLE) & ~WS_EX_TOOLWINDOW);
    g_wins.erase(it);
    if (g_main == child) g_main = nullptr;
    if (!g_main) {
      ChooseMain();
      next = g_main;
    }
  }
  if (place) {
    ++t_internal;
    oSetWindowPos(child, nullptr, placed.left, placed.top, placed.right - placed.left, placed.bottom - placed.top,
                  SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS);
    --t_internal;
    HookLog("hook: window %p given back its place %ld,%ld %ldx%ld in %p", (void*)child, placed.left, placed.top,
            placed.right - placed.left, placed.bottom - placed.top, (void*)parent);
  }
  BOOL off = FALSE;
  DwmSetWindowAttribute(child, DWMWA_CLOAK, &off, sizeof off);
  ++t_internal;
  // Already a child (put there by another program): DWM uncloaks top-level
  // windows only, and a cloaked child hides all it holds (WebView2's page
  // stayed white). Top-level for a moment (still cloaked: never seen), to
  // be uncloaked, then put back.
  DWORD cloaked = 0;
  if (SUCCEEDED(oDwmGetWindowAttribute(child, DWMWA_CLOAKED, &cloaked, sizeof cloaked)) && (cloaked & 1)) {
    HWND holder = GetAncestor(child, GA_PARENT);
    if (holder && holder != GetDesktopWindow() && oNtSetParent(child, nullptr)) {
      DwmSetWindowAttribute(child, DWMWA_CLOAK, &off, sizeof off);
      oNtSetParent(child, holder);
      HookLog("hook: window %p uncloaked out of %p for a moment", (void*)child, (void*)holder);
    }
  }
  oNtSetWindowLongPtr(child, GWL_EXSTYLE, (LONG_PTR)ex, FALSE);
  --t_internal;
  HookLog("hook: window %p put in %p: no longer a pad window", (void*)child, (void*)parent);
  if (next) PostMessageW(next, g_shownMsg, 0x5350, 0);  // (its geometry, activation)
  PublishWindows();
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
