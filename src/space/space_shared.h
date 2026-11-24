#pragma once
// "Second espace": state shared between the app (host) and the module it
// injects into every program launched on the GamePad (space_hook.dll).
// One file mapping per process, named kSharedName + pid, created by the host
// before the program's first instruction runs.
#include <windows.h>

#include <cstdint>

namespace space {

inline constexpr wchar_t kSharedName[] = L"Local\\WiiUDRCSpace.";   // + pid
inline constexpr wchar_t kInputEventName[] = L"Local\\WiiUDRCSpaceIn.";  // + pid
inline constexpr uint32_t kSharedVersion = 1;
inline constexpr int kMaxWindows = 32;
inline constexpr int kInputRing = 256;

enum class InputType : uint32_t {
  None,
  MouseMove,   // x, y: client pixels of the main window
  MouseDown,   // + button (0 left, 1 right, 2 middle)
  MouseUp,
  Wheel,       // delta (WHEEL_DELTA units), vertical; button = 1: horizontal
  KeyDown,     // vk, ch (UTF-16 unit to type, 0 = none)
  KeyUp,
  Char,        // ch only
  Activate,    // (re)send the activation messages
  Close,       // put the windows back where the program believes they are, then WM_CLOSE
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
  uint64_t hwnd;      // a top-level window of the program (cloaked)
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

struct Shared {
  uint32_t version;
  uint32_t hookReady;      // set by the hook once its hooks are in place
  // Host -> hook: the size the program's main window must have (client area,
  // physical pixels) and where it is kept (on a monitor, cloaked: off-screen
  // windows are not composed, so nothing could be captured).
  int32_t clientW, clientH;
  int32_t parkX, parkY;
  uint32_t padConnected;   // 1: XInput user 0 is the pad
  uint64_t pcForeground;   // the PC's foreground window (given back if the program ever takes it)
  PadState pad;
  // Input ring (host writes head, hook reads tail).
  volatile LONG inHead;
  volatile LONG inTail;
  InputEvent in[kInputRing];
  // Hook -> host.
  volatile LONG windowsSeq;  // bumped after each change of the list below
  uint64_t mainHwnd;         // the window shown on the pad
  uint32_t windowCount;
  WindowInfo windows[kMaxWindows];
  volatile LONG closed;      // all windows gone
  char log[512];             // last hook message (diagnostics)
  volatile LONG logSeq;
};

}  // namespace space
