// Pad windows: minimize / maximize / restore, subclassing, showing.
// (part of space_hook.cpp, inside its anonymous namespace)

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
  if (m == WM_SIZE) {
    std::lock_guard lk(g_mu);
    if (Managed* mm = Find(h)) mm->sizeSeen = l;
  }
  if (Tracing() && (m == WM_SIZE || m == WM_WINDOWPOSCHANGED || m == WM_GETMINMAXINFO || m == WM_NCCALCSIZE ||
                     m == WM_DPICHANGED || m == WM_STYLECHANGED)) {
    if (m == WM_WINDOWPOSCHANGED) {
      const WINDOWPOS* p = (const WINDOWPOS*)l;
      HookLog("trace: geometry: %p WM_WINDOWPOSCHANGED %d,%d %dx%d flags %#x", (void*)h, p->x, p->y, p->cx, p->cy, p->flags);
    } else if (m == WM_SIZE) {
      HookLog("trace: geometry: %p WM_SIZE %u %ux%u", (void*)h, (unsigned)w, LOWORD(l), HIWORD(l));
    } else {
      HookLog("trace: geometry: %p message %#x", (void*)h, m);
    }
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
void TakePadPointer(MSG* m);
LRESULT CALLBACK GetMsgProc(int code, WPARAM w, LPARAM l) {
  if (code == HC_ACTION && w == PM_REMOVE) {
    MSG* m = (MSG*)l;
    t_padCtx = m->hwnd && IsPad(m->hwnd);
    t_padExtra = 0;  // (set again for the pad's touch messages)
    if (m->message == g_shownMsg && g_shownMsg && m->wParam == 0x5350) {
      PadShownNow(m->hwnd);
      m->message = WM_NULL;  // (ours: not for the program)
    } else if (m->message == g_pointerMsg && g_pointerMsg && m->wParam == 0x5350) {
      TakePadPointer(m);  // (the pad's pointer message it stands for)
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
// A thread's hooks last as long as the thread that set them: another
// thread's are set by one that never ends. (Set by SpaceAttach's thread, which
// ends at once, those of a program attached to while running were gone
// before they served: Chrome claimed on the pad never got the finger's
// pointer messages, 2026-12-02.)
// Without a module: our own process's threads only, and no entry in the
// system's table of hook modules (32 for the whole session: full, every
// hook with a module failed with ERROR_MOD_NOT_FOUND, 2026-12-04).
void SetThreadHooks(DWORD tid) {
  if (!SetWindowsHookExW(WH_GETMESSAGE, GetMsgProc, nullptr, tid) ||
      !SetWindowsHookExW(WH_CALLWNDPROC, CallWndProc, nullptr, tid))
    HookLog("hook: thread %lu: message hooks not set (%lu)", tid, GetLastError());
}
std::vector<DWORD> g_hookQueue;  // (g_mu) threads waiting for the keeper
HANDLE g_hookWake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
HANDLE g_hookDone = CreateEventW(nullptr, TRUE, FALSE, nullptr);
DWORD WINAPI HookKeeper(LPVOID) {
  for (;;) {
    WaitForSingleObject(g_hookWake, INFINITE);
    std::vector<DWORD> q;
    {
      std::lock_guard l(g_mu);
      q.swap(g_hookQueue);
    }
    for (DWORD tid : q) SetThreadHooks(tid);
    SetEvent(g_hookDone);
  }
}
void HookThread(DWORD tid) {
  {
    std::lock_guard l(g_mu);
    if (!g_hookedThreads.insert(tid).second) return;
  }
  if (tid == GetCurrentThreadId()) return SetThreadHooks(tid);  // (a program's own thread: lives with its windows)
  static const bool keeper = (CloseHandle(CreateThread(nullptr, 0, HookKeeper, nullptr, 0, nullptr)), true);
  (void)keeper;
  {
    std::lock_guard l(g_mu);
    g_hookQueue.push_back(tid);
    ResetEvent(g_hookDone);
  }
  SetEvent(g_hookWake);
  if (WaitForSingleObject(g_hookDone, 1000) != WAIT_OBJECT_0)  // (set before the caller goes on)
    HookLog("hook: thread %lu: message hooks still not set after 1 s", tid);
}
