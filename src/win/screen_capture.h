#pragma once
// Screen capture for the GamePad "Duplication" mode: DXGI Desktop Duplication
// of one monitor, scaled to 854x480 on the GPU (Lanczos-3, black bars when
// the aspect ratio differs) with the mouse pointer drawn in, then converted to
// I420 (BT.601 limited). Frames are delivered only when the screen changes.
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace win {

struct MonitorInfo {
  HMONITOR handle = nullptr;
  std::wstring name;  // "Écran 1 — DELL U2720Q" when known
  RECT rect{};        // desktop coordinates (physical pixels)
  bool primary = false;
};
std::vector<MonitorInfo> ListMonitors();
// Small preview of a monitor (GDI copy), BGRA w x h, letterboxed on black.
bool MonitorThumbnail(const MonitorInfo& m, int w, int h, std::vector<uint8_t>& bgra);

class ScreenCapture {
 public:
  using OnFrame = std::function<void(std::vector<uint8_t>&& i420)>;
  using Logger = std::function<void(const std::string&)>;
  explicit ScreenCapture(Logger log) : log_(std::move(log)) {}
  ~ScreenCapture() { Stop(); }

  bool Start(const MonitorInfo& m, OnFrame onFrame);
  void Stop();
  bool running() const { return thread_.joinable(); }
  // Delivers the last frame again (e.g. after a popup covered it).
  void Repeat();
  // Picture coordinates (0..1 across the 854x480 frame) -> desktop pixels.
  // False in the black bars.
  bool MapToScreen(float x, float y, POINT* pt) const;

 private:
  void Run();
  void Log(const std::string& s) {
    if (log_) log_(s);
  }

  Logger log_;
  OnFrame onFrame_;
  MonitorInfo mon_;
  std::thread thread_;
  std::atomic<bool> stop_{false}, repeat_{false};
  // Picture area inside the 854x480 frame.
  std::atomic<float> dstX_{0}, dstY_{0}, dstW_{854}, dstH_{480};
  std::mutex lastMutex_;
  std::vector<uint8_t> last_;
};

}  // namespace win
