#pragma once
// The PC settings window (Direct2D, custom drawn): dongle and GamePad status,
// pairing, home-menu combination, dongle driver, app options.
#include "app/controller.h"
#include "app/monitor_windows.h"
#include "ui/assets.h"
#include "ui/gfx.h"

#include <windows.h>

#include <memory>
#include <string>
#include <vector>

namespace app {

class SettingsWindow {
 public:
  SettingsWindow(Controller& ctl, const ui::WiiAssets& assets);
  ~SettingsWindow();
  void Show();
  void Refresh();  // status changed
  bool visible() const { return hwnd_ && IsWindowVisible(hwnd_); }

 private:
  struct Button {
    D2D1_RECT_F r;
    int id;
    std::wstring label;
    bool enabled = true;
    bool primary = false;
    bool check = false, checked = false;  // checkbox style
  };
  static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l);
  LRESULT Handle(UINT m, WPARAM w, LPARAM l);
  void Paint();
  void Layout(ui::Canvas& c);
  void DrawButton(ui::Canvas& c, const Button& b);
  void Click(int id);
  int HitTest(float x, float y) const;
  void RefreshDriverState();

  Controller& ctl_;
  ui::WiiAssets assets_;
  HWND hwnd_ = nullptr;
  ui::ComPtr<ID2D1HwndRenderTarget> rt_;
  std::vector<Button> buttons_;
  int hover_ = -1, pressed_ = -1;
  bool tracking_ = false;
  float dpi_ = 96;
  int driverState_ = 0;  // usb::DriverState
  std::unique_ptr<PreviewWindow> preview_;
  std::unique_ptr<DiagWindow> diag_;
};

}  // namespace app
