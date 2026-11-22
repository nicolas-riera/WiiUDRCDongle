#pragma once
// Two small PC windows opened from the settings window:
// - Preview: shows what the GamePad displays (the frames sent to it).
// - Diagnostics: dongle, radio, stream and USB throughput, refreshed every second.
#include "app/controller.h"
#include "ui/gfx.h"

#include <windows.h>

#include <vector>

namespace app {

class PreviewWindow {
 public:
  explicit PreviewWindow(Controller& ctl);
  ~PreviewWindow();
  void Show();
  LRESULT Handle(UINT m, WPARAM w, LPARAM l);

 private:
  static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l);
  void Paint();

  Controller& ctl_;
  HWND hwnd_ = nullptr;
  ui::ComPtr<ID2D1HwndRenderTarget> rt_;
  ui::ComPtr<ID2D1Bitmap> bitmap_;
  std::vector<uint8_t> i420_, bgra_;
  uint64_t seq_ = 0;
  bool fresh_ = false;  // bgra_ not uploaded yet
};

class DiagWindow {
 public:
  explicit DiagWindow(Controller& ctl);
  ~DiagWindow();
  void Show();
  LRESULT Handle(UINT m, WPARAM w, LPARAM l);

 private:
  static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l);
  void Paint();

  Controller& ctl_;
  HWND hwnd_ = nullptr;
  ui::ComPtr<ID2D1HwndRenderTarget> rt_;
  DiagSnapshot prev_, cur_;
  float dpi_ = 96;
};

}  // namespace app
