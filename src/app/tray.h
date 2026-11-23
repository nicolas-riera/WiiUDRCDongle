#pragma once
// Notification-area icon: a GamePad whose screen is black (not connected) or
// green (connected), a status tooltip and the right-click menu.
#include "app/controller.h"

#include <windows.h>
#include <shellapi.h>

namespace app {

class Tray {
 public:
  enum Command { kCmdNone, kCmdSettings, kCmdToggle, kCmdQuit, kCmdWake, kCmdEmulator, kCmdPadOff };

  Tray(HWND owner, UINT callbackMsg);
  ~Tray();
  void Update(const AppStatus& s, bool enabled);
  // `padOn`: the GamePad is connected ("Turn off" instead of "Turn on").
  Command ShowMenu(bool enabled, bool padOn, bool canWake);
  void Recreate();  // after Explorer restarts (TaskbarCreated)
  static HICON MakeIcon(int size, bool connected, bool off);

 private:
  NOTIFYICONDATAW nid_{};
  HICON icon_ = nullptr;
  int iconState_ = -1;
  bool added_ = false;
};

std::wstring DongleText(DongleState s);
std::wstring PadText(PadState s);

}  // namespace app
