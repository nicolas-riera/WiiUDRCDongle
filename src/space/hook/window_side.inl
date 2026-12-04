// Which side a new window is on; claims; WinEvents.
// (part of space_hook.cpp, inside its anonymous namespace)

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
    HookThread(GetWindowThreadProcessId(h, nullptr));  // (told late, on the worker: still the window's thread)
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
