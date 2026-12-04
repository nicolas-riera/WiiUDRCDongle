// Safety net, worker thread, hook installation.
// (part of space_hook.cpp, inside its anonymous namespace)

// Safety net, a few times a second: what the events may have missed (they
// are not reported during another WinEvent callback). Pad windows shown or
// hidden meanwhile are taken into account; a visible window of a program
// started for the pad that is neither a pad window nor one the PC asked for
// goes to the pad (never left on the PC's screen).
void Reconcile() {
  space::Shared* sh = g_sh;
  if (!sh) return;
  std::vector<HWND> shown, adopt, contained;
  bool changed = false;
  {
    std::lock_guard l(g_mu);
    for (auto& w : g_wins)
      if (IsWindow(w.h) && !IsTopLevel(w.h)) contained.push_back(w.h);
  }
  // Put in another window behind our back (from another process).
  for (HWND h : contained) LeftForParent(h, GetAncestor(h, GA_PARENT));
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
  // In context, these need the module in the system's table of hook modules
  // (32 for the whole session). Full, they are told afterwards instead, on
  // this thread: windows are cloaked a moment later (Reconcile meanwhile).
  struct Range {
    DWORD from, to;
  } const ranges[] = {{EVENT_OBJECT_CREATE, EVENT_OBJECT_HIDE},
                      {EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE},
                      {EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND},
                      {EVENT_OBJECT_NAMECHANGE, EVENT_OBJECT_NAMECHANGE}};
  bool late = false;
  DWORD why = 0;
  for (const Range& r : ranges) {
    if (!late && SetWinEventHook(r.from, r.to, g_self, OnWinEvent, GetCurrentProcessId(), 0, WINEVENT_INCONTEXT))
      continue;
    if (!late) why = GetLastError(), late = true;
    if (!SetWinEventHook(r.from, r.to, nullptr, OnWinEvent, GetCurrentProcessId(), 0, WINEVENT_OUTOFCONTEXT))
      HookLog("hook: SetWinEventHook failed %lu", GetLastError());
  }
  if (late)
    HookLog("hook: window events told late (%lu: Windows' table of hook modules is full until the PC restarts)", why);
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
  g_pointerMsg = RegisterWindowMessageW(L"WiiUDRCSpacePointer");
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
  Hook(L"user32", "ClipCursor", (void*)HkClipCursor, &oClipCursor);
  Hook(L"user32", "GetClipCursor", (void*)HkGetClipCursor, &oGetClipCursor);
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
  HookPointerFunctions();
  HookTouchFunctions();
  Hook(L"user32", "TranslateMessage", (void*)HkTranslateMessage, &oTranslateMessage);
  HookVirtualPadReads();
  HookSmallScreen();
  MH_EnableHook(MH_ALL_HOOKS);
}
