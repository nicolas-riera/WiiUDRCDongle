#pragma once
// "Second espace": the picture of a program's pad window for the GamePad.
// Windows.Graphics.Capture of its main window (client area) and of its
// popups (menus, dialogs, drawn over it where they are), scaled into the
// 854x480 picture (Lanczos, black bars if the shape differs) and converted
// to I420 on the GPU. Frames are delivered when the windows change, at most
// one per pad refresh.
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace space {

// A window's picture as DWM has it (PrintWindow, full content: a cloaked
// window too), scaled into w x h BGRA (black bars). False: none (empty, or
// all black: a game drawing past DWM's copy).
bool WindowPicture(HWND h, int w, int ht, std::vector<uint8_t>& bgra);

class WindowCapture {
 public:
  using OnFrame = std::function<void(std::vector<uint8_t>&& i420)>;
  using Logger = std::function<void(const std::string&)>;
  explicit WindowCapture(Logger log) : log_(std::move(log)) {}
  ~WindowCapture() { Stop(); }

  // Captures `main` (and the popups listed by SetPopups) for `onFrame`.
  void Start(HWND main, OnFrame onFrame);
  void Stop();
  bool running() const { return thread_.joinable(); }
  HWND target() const { return main_; }
  // The program's other visible windows to draw over the main one (topmost last).
  void SetPopups(const std::vector<HWND>& popups);
  void Repeat();  // delivers the last frame again
  // Pad picture position (0..1 across the 854x480 frame) -> client pixels of
  // the main window. False in the black bars.
  bool MapToClient(float x, float y, POINT* pt) const;
  // Last picture as BGRA (w x h, scaled), for the PC window's previews.
  bool Preview(int w, int h, std::vector<uint8_t>& bgra) const;

 private:
  void Run();
  void Log(const std::string& s) const {
    if (log_) log_(s);
  }

  Logger log_;
  OnFrame onFrame_;
  HWND main_ = nullptr;
  std::thread thread_;
  std::atomic<bool> stop_{false}, repeat_{false};
  HANDLE wake_ = nullptr;
  mutable std::mutex mu_;
  std::vector<HWND> popups_;
  bool popupsChanged_ = false;
  // Picture area inside the 854x480 frame, and the client size it shows.
  std::atomic<float> dstX_{0}, dstY_{0}, dstW_{854}, dstH_{480};
  std::atomic<int> srcW_{854}, srcH_{480};
  std::vector<uint8_t> last_;  // I420 (mu_)
};

}  // namespace space
