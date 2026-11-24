#pragma once
// "Second espace": state shared between the app (host) and the module it
// injects into programs whose windows go to the GamePad (space_hook.dll).
// One file mapping per process, named kSharedName + pid, created before the
// module is attached (by the host, or by a hooked parent for its children).
#include <windows.h>

#include <cstdint>

namespace space {

inline constexpr wchar_t kSharedName[] = L"Local\\WiiUDRCSpace.";   // + pid
inline constexpr wchar_t kInputEventName[] = L"Local\\WiiUDRCSpaceIn.";  // + pid
inline constexpr uint32_t kSharedVersion = 8;
inline constexpr int kMaxWindows = 32;
inline constexpr int kInputRing = 256;
inline constexpr int kMaxChildren = 16;

enum class InputType : uint32_t {
  None,
  MouseMove,   // x, y: pixels from the top-left of the pad's picture (the main window's client area)
  MouseDown,   // + button (0 left, 1 right, 2 middle)
  MouseUp,
  Wheel,       // delta (WHEEL_DELTA units), vertical; button = 1: horizontal
  KeyDown,     // vk, ch (UTF-16 unit to type, 0 = none)
  KeyUp,
  Char,        // ch only
  Activate,    // (re)send the activation messages; vk / delta: low / high half of the
               // pad window to show instead of the current one (0: the current one)
  Close,       // put the windows back where the program believes they are, then WM_CLOSE
  Release,     // claim mode: the program's pad windows are closed, the module goes idle
  HideMode,    // vk 0: the main pad window hidden by DWM cloaking; 1: fully transparent and
               // click-through instead (games whose presents a cloaked window drops)
  Detach,      // the program stays (no window left: OneNote, tray programs): its windows are
               // given back to the PC as they are, the module goes idle for good
};

struct InputEvent {
  InputType type;
  int32_t x, y;
  int32_t button;
  int32_t delta;
  uint32_t vk;
  uint32_t ch;
};

struct WindowInfo {
  uint64_t hwnd;      // a top-level window of the program on the pad (cloaked)
  uint32_t visible;   // shown by the program
  uint32_t popup;     // owned popup (menu, tooltip, dialog...)
};

// XInput-shaped controller state for the program (the pad's buttons/sticks).
struct PadState {
  uint32_t packet;
  uint16_t buttons;  // XINPUT_GAMEPAD_* bits
  uint8_t lt, rt;
  int16_t lx, ly, rx, ry;
};

enum class Mode : uint32_t {
  Full,   // started for the pad: every window of the process goes to the pad
  Claim,  // already running on the PC (Steam, a browser...): only the windows
          // claimed for the pad (see claim*) and the ones they own
};

struct Shared {
  uint32_t version;
  uint32_t hookReady;      // set by the hook once attached
  Mode mode;
  // Host -> hook: the size the program's main window must have (client area,
  // physical pixels) and where it is kept (on a monitor, cloaked: off-screen
  // windows are not composed, so nothing could be captured).
  int32_t clientW, clientH;
  int32_t parkX, parkY;
  uint32_t padConnected;   // 1: XInput user 0 is the pad; 2: the real XInput (a Steam game: the pad through
                           // the virtual controller and Steam Input, which its overlay takes over)
  uint64_t pcForeground;   // the PC's foreground window (given back if the program ever takes it)
  PadState pad;
  // Claim mode: the next top-level window shown whose title contains
  // claimTitle (empty: any unowned one) goes to the pad, while claimUntil
  // (GetTickCount64) is not past. An existing window can be claimed by handle.
  uint64_t claimUntil;
  wchar_t claimTitle[64];
  uint64_t claimHwnd;
  // Programs this one starts go to the pad too (games started by Steam, a
  // launcher's game): the hook injects itself before they run.
  uint32_t adoptChildren;
  // Input ring (host writes head, hook reads tail).
  volatile LONG inHead;
  volatile LONG inTail;
  InputEvent in[kInputRing];
  // Hook -> host.
  volatile LONG windowsSeq;  // bumped after each change of the list below
  uint64_t mainHwnd;         // the window shown on the pad
  uint32_t windowCount;
  WindowInfo windows[kMaxWindows];
  volatile LONG closed;      // all its pad windows gone
  volatile LONG childCount;  // processes started and adopted (pids)
  uint32_t children[kMaxChildren];
  char log[512];             // last hook message (diagnostics)
  volatile LONG logSeq;
  volatile LONG minimizedSeq;  // the program minimized its main window (the pad goes back to its app list)
  volatile LONG elevationAsked;  // it asked to start a program as administrator (refused)
  // Host -> hook: every thread of the program is told this window is the
  // foreground one (0: the real one). Steam while Big Picture is on the pad:
  // it gives its controllers Big Picture's configuration, not the desktop's
  // (which drives the PC's mouse).
  uint64_t focusHwnd;
  // Host -> hook (Steam): its reads of the virtual controller see it at rest
  // (the pad shows an app that is not Steam's: hook/hid_mute.inl).
  uint32_t muteVirtualPad;
  // Host -> hook: the module's latest build (same version), put into the
  // programs this one starts (Steam's games) rather than the build this
  // program loaded once: they get the fixes without Steam restarting.
  wchar_t hookPath[260];
};

}  // namespace space
