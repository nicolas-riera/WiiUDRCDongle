// Input from the host: touch, mouse, keys, buttons.
// (part of space_hook.cpp, inside its anonymous namespace)

// ---------------------------------------------------------------- input from the host
// The window the real mouse would hit, as Windows finds it: the topmost
// visible, enabled child under the point at each level (its window region
// too). WS_EX_TRANSPARENT alone is no click-through (only with WS_EX_LAYERED:
// the Remote Desktop control's input window is transparent and on top of its
// picture), and a child answering HTTRANSPARENT lets the one below it have it.
// A disabled child: its parent gets the click.
HWND ChildAt(HWND top, POINT screen) {
  HWND cur = top;
  for (int depth = 0; depth < 64; ++depth) {
    HWND hit = nullptr;
    for (HWND ch = GetWindow(cur, GW_CHILD); ch; ch = GetWindow(ch, GW_HWNDNEXT)) {
      const DWORD st = (DWORD)GetWindowLongW(ch, GWL_STYLE), ex = (DWORD)GetWindowLongW(ch, GWL_EXSTYLE);
      if (!(st & WS_VISIBLE) || (st & WS_DISABLED)) continue;
      if ((ex & (WS_EX_LAYERED | WS_EX_TRANSPARENT)) == (WS_EX_LAYERED | WS_EX_TRANSPARENT)) continue;
      RECT r;
      if (!oGetWindowRect(ch, &r) || !PtInRect(&r, screen)) continue;
      HRGN rgn = CreateRectRgn(0, 0, 0, 0);
      const int kind = GetWindowRgn(ch, rgn);
      const bool out = kind != ERROR && !PtInRegion(rgn, screen.x - r.left, screen.y - r.top);
      DeleteObject(rgn);
      if (out) continue;
      DWORD_PTR ht = HTCLIENT;
      if (SendMessageTimeoutW(ch, WM_NCHITTEST, 0, MAKELPARAM(screen.x, screen.y), SMTO_ABORTIFHUNG, 200, &ht) &&
          (LRESULT)ht == HTTRANSPARENT)
        continue;
      hit = ch;
      break;
    }
    if (!hit) return cur;
    cur = hit;
  }
  return cur;
}

// The pad window under a screen point: the topmost shown popup over the
// main window (menus, tooltips, lists), else the main window. (Its other
// windows, dialogs included, are apps of their own on the pad: never.)
HWND TopAt(POINT s, HWND main) {
  std::vector<HWND> shown;
  {
    std::lock_guard l(g_mu);
    for (auto& w : g_wins)
      if (w.shown && w.h != main && w.popup &&
          ((DWORD)GetWindowLongW(w.h, GWL_STYLE) & WS_CAPTION) != WS_CAPTION)
        shown.push_back(w.h);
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

// Keys from the pad: marked (a reserved bit of their lParam); their
// characters, in order, given by TranslateMessage.
constexpr LPARAM kPadKeyMark = 1 << 28;
struct PadChar {
  UINT vk;
  wchar_t ch;
};
std::deque<PadChar> g_padChars;
using TranslateMessageFn = BOOL(WINAPI*)(const MSG*);
TranslateMessageFn oTranslateMessage;
BOOL WINAPI HkTranslateMessage(const MSG* m) {
  if (!m || m->message != WM_KEYDOWN || !(m->lParam & kPadKeyMark)) return oTranslateMessage(m);
  wchar_t ch = 0;
  {
    std::lock_guard l(g_mu);
    for (auto it = g_padChars.begin(); it != g_padChars.end(); ++it)
      if (it->vk == (UINT)m->wParam) {
        ch = it->ch;
        g_padChars.erase(it);
        break;
      }
  }
  MSG plain = *m;
  plain.lParam &= ~kPadKeyMark;
  if (!ch) return oTranslateMessage(&plain);  // (Windows' own: Backspace, Tab...)
  PostMessageW(m->hwnd, WM_CHAR, ch, plain.lParam);
  return TRUE;
}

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
      // The finger on a window that reads pointers: it has the touch until lifted.
      if (e.type == space::InputType::MouseMove && PadPointerMove(s)) break;
      if (e.type == space::InputType::MouseUp && e.button == 0 && g_ptrTarget) {
        // (its mouse messages, if any, come from its DefWindowProc: touch.inl)
        const bool readsOnly = PadPointerReadsOnly(g_ptrTarget);
        PadPointerUp(s);
        if (readsOnly) PadPointerLeft();
        break;
      }
      HWND target = g_vcapture && IsWindow(g_vcapture) ? g_vcapture : ChildAt(TopAt(s, main), s);
      POINT c = s;
      ScreenToClient(target, &c);
      if (Tracing() && e.type != space::InputType::MouseMove) {
        wchar_t cls[64] = {};
        GetClassNameW(target, cls, 64);
        HookLog("trace: mouse %d at %ld,%ld -> %p %ls %ld,%ld", (int)e.type, (long)e.x, (long)e.y, (void*)target, cls, c.x, c.y);
      }
      // (a finger has no hover: a window that takes the touch gets none)
      if (e.type == space::InputType::MouseMove && !g_buttons && PadPointerWindow(target)) break;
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
        // The finger on the client area: a touch (touch.inl), or the mouse
        // messages for a window that takes no pointer messages.
        if (!nc && b == 0 && PadPointerDown(target, s)) break;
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
        // Its character comes when the program translates the key (as
        // Windows' would: once, and only for programs that ask for it).
        {
          std::lock_guard l(g_mu);
          if (g_padChars.size() > 64) g_padChars.pop_front();
          g_padChars.push_back({e.vk, (wchar_t)e.ch});
        }
        PostMessageW(focus, WM_KEYDOWN, e.vk, base | kPadKeyMark);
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
          // another pad window of the program on the pad (a dialog too: a title bar)
          if (m && m->shown && (!m->popup || ((DWORD)GetWindowLongW(want, GWL_STYLE) & WS_CAPTION) == WS_CAPTION)) {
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
