#pragma once
// GamePad emulator: a PC window that stands in for the real GamePad, to test
// the GamePad UI without it. Shows the frames the pad would display (with its
// backlight), plays the GamePad sounds on the PC and sends input reports like
// the pad does (~180 per second): mouse = touch screen, keyboard, an XInput
// controller, or clicks on the drawn buttons. Its menu sets the fake battery.
#include "app/controller.h"
#include "ui/gfx.h"

#include <windows.h>

#include <atomic>
#include <mutex>
#include <thread>
#include <vector>

namespace app {

class EmulatorWindow {
 public:
  explicit EmulatorWindow(Controller& ctl);
  ~EmulatorWindow();
  void Show();
  LRESULT Handle(UINT m, WPARAM w, LPARAM l);

 private:
  static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l);
  void Paint();
  void BuildMenu();
  void OnCommand(int id);
  void Close();
  void InputThread();
  void AudioThread();
  D2D1_POINT_2F ToLayout(LPARAM l) const;
  void MouseDown(D2D1_POINT_2F p);
  void MouseMove(D2D1_POINT_2F p);
  void MouseUp();
  void Key(UINT vk, UINT scan, bool down);
  void SetScale(float s);

  Controller& ctl_;
  HWND hwnd_ = nullptr;
  ui::ComPtr<ID2D1HwndRenderTarget> rt_;
  ui::ComPtr<ID2D1Bitmap> screen_;
  std::vector<uint8_t> i420_, bgra_;
  uint64_t seq_ = 0;
  bool fresh_ = false;
  float scale_ = 1.f;  // layout units -> DIPs

  // Input, shared with the input thread.
  std::mutex inMutex_;
  uint32_t keyButtons_ = 0, mouseButtons_ = 0, padButtons_ = 0;
  bool keyPower_ = false, mousePower_ = false;
  float keyStick_[4]{}, mouseStick_[4]{}, padStick_[4]{};  // lx, ly, rx, ry
  bool touch_ = false;
  float touchX_ = 0, touchY_ = 0;
  uint32_t keyDirs_ = 0;  // keyboard stick directions (bit per key)
  // Mouse interaction.
  enum class Drag { None, Touch, Button, LStick, RStick } drag_ = Drag::None;
  D2D1_POINT_2F stickOrigin_{};
  std::thread inputThread_, audioThread_;
  std::atomic<bool> stop_{false};
  bool xinput_ = false;  // an XInput controller is connected (for the hint)
};

}  // namespace app
