#pragma once
// The PC settings window (Direct2D, custom drawn): dongle and GamePad status,
// pairing, home-menu combination, the Second espace's apps, dongle driver,
// app options.
//
// Laid out for a base width of 820; narrower windows scale it down (to 80 %),
// Ctrl + wheel zooms (kept). The header stays, with a tab per category
// (GamePad, Second espace, Système) that scrolls to it; the rest scrolls
// (wheel, scroll bar). Wide enough, the cards go into two columns.
//
// Files: settings_window.cpp (window, input, scrolling, zoom),
// settings_window_layout.cpp (header, sections, cards),
// settings_window_space.cpp (the Second espace card, live previews).
#include "app/controller.h"
#include "app/monitor_windows.h"
#include "ui/assets.h"
#include "ui/gfx.h"

#include <windows.h>
#include <dwmapi.h>

#include <map>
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
  enum class CardKind { Pad, Combo, Space, Driver, UsbIp, Display, App };

  static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l);
  LRESULT Handle(UINT m, WPARAM w, LPARAM l);
  void Paint();
  void Click(int id);
  int HitTest(float x, float y) const;  // layout units, window coordinates
  void RefreshDriverState();
  // Scale and scrolling (settings_window.cpp).
  float Scale() const;                   // physical pixels per layout unit
  D2D1_POINT_2F ToLayout(LPARAM l) const;
  void ScrollTo(float y, bool animate);
  void SetZoom(int percent);
  float MaxScroll() const { return std::max(0.f, contentH_ - viewH_); }
  // Layout (settings_window_layout.cpp).
  void Layout(ui::Canvas& c);
  void DrawHeader(ui::Canvas& c);
  float CardHeight(CardKind k, float w);
  void DrawCard(ui::Canvas& c, CardKind k, D2D1_RECT_F r);
  void CardPad(ui::Canvas& c, D2D1_RECT_F r);
  void CardCombo(ui::Canvas& c, D2D1_RECT_F r);
  void CardDriver(ui::Canvas& c, D2D1_RECT_F r);
  void CardUsbIp(ui::Canvas& c, D2D1_RECT_F r);
  void CardDisplay(ui::Canvas& c, D2D1_RECT_F r);
  void CardApp(ui::Canvas& c, D2D1_RECT_F r);
  void DrawButton(ui::Canvas& c, const Button& b, float dy);
  void DrawScrollBar(ui::Canvas& c);
  // Second espace card (settings_window_space.cpp): the pad's apps with a live
  // preview each (DWM thumbnails of their windows: composed by Windows, only
  // while this window shows), a Close button each, and Close all.
  float SpaceHeight(float w);
  void CardSpace(ui::Canvas& c, D2D1_RECT_F r);
  void UpdateThumbnails();
  void ClearThumbnails();

  Controller& ctl_;
  ui::WiiAssets assets_;
  HWND hwnd_ = nullptr;
  ui::ComPtr<ID2D1HwndRenderTarget> rt_;
  std::vector<Button> buttons_;      // in the scrolled content (content coordinates)
  std::vector<Button> headButtons_;  // in the header (window coordinates)
  int hover_ = -1, pressed_ = -1;
  bool tracking_ = false;
  float dpi_ = 96;
  int driverState_ = 0;  // usb::DriverState
  std::vector<space::AppView> spaceApps_;  // this paint's (Close all)
  // Layout units: the window's width and the scrolled view's height, the
  // content's height, where each section starts, the scroll.
  float width_ = 820, viewH_ = 600, contentH_ = 600;
  float sectionY_[3] = {};
  float scroll_ = 0, scrollTo_ = 0;
  bool dragging_ = false;  // the scroll bar's thumb
  float dragFrom_ = 0, dragScroll_ = 0;
  struct Thumb {
    HWND src = nullptr;
    HTHUMBNAIL id = nullptr;
    D2D1_RECT_F r{};  // (content coordinates) where it goes
  };
  std::map<int, Thumb> thumbs_;  // pad app id -> its preview
  std::unique_ptr<PreviewWindow> preview_;
  std::unique_ptr<DiagWindow> diag_;
};

}  // namespace app
