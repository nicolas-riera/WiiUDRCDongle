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
#include <dxgi.h>
#include <xinput.h>

#include <MinHook.h>

#include <algorithm>
#include <cmath>
#include <atomic>
#include <cstdio>
#include <cwctype>
#include <deque>
#include <mutex>
#include <map>
#include <set>
#include <vector>

#include "space/space_inject.h"

namespace {
#include "space/hook/state.inl"
#include "space/hook/originals.inl"
#include "space/hook/pad_windows.inl"
#include "space/hook/window_side.inl"
#include "space/hook/foreign.inl"
#include "space/hook/hooks_windows.inl"
#include "space/hook/hooks_style.inl"
#include "space/hook/children.inl"
#include "space/hook/small_screen.inl"
#include "space/hook/pointer.inl"
#include "space/hook/input.inl"
#include "space/hook/touch.inl"
#include "space/hook/hid_mute.inl"
#include "space/hook/worker.inl"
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
  const ULONGLONG t0 = GetTickCount64();
  InstallHooks();
  const ULONGLONG t1 = GetTickCount64();
  oGetCursorPos(&g_cursor);
  HookExistingThreads();
  if (const ULONGLONG t2 = GetTickCount64(); t2 - t0 > 300 || Tracing())
    HookLog("hook: attached in %llu ms (hooks %llu ms, %zu threads with windows %llu ms)", t2 - t0, t1 - t0,
            g_hookedThreads.size(), t2 - t1);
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
