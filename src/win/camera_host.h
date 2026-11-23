#pragma once
// The "Wii U GamePad" webcam's life in the app: present while the pad is
// connected (removed 15 s after it leaves, so short reconnections keep it
// for the apps using it), whether an app uses it polled for the pad's camera
// and its indicator. All Media Foundation calls run on its own thread.
// Needs WiiUDRCCamera.dll registered once by an admin (--register-camera).
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <deque>
#include <vector>

namespace win {

class CameraHost {
 public:
  using Logger = std::function<void(const std::string&)>;
  explicit CameraHost(Logger log);
  ~CameraHost();  // removes the camera

  void SetPadPresent(bool present);
  // NV12 frame (any thread).
  void PushFrame(const uint8_t* nv12, int width, int height);
  // A camera frame as the pad sends it (any thread): decoded on its thread.
  void PushPadFrame(std::vector<uint8_t> frame, bool idr);
  // A pad frame was lost on the way (counted; decoding goes on: the pad's
  // camera only sends a key frame when it starts, and asking for one means
  // restarting its stream, which restarts the pad's own video decoder too).
  void PadFrameLost() { lost_ = true; }
  // Called (from its thread) when an app starts / stops using the camera.
  std::function<void(bool inUse)> onUsage;
  bool inUse() const { return inUse_; }

 private:
  void Run();
  Logger log_;
  std::thread thread_;
  std::mutex mutex_;
  std::condition_variable cv_;
  bool stop_ = false, wantPresent_ = false;
  std::atomic<bool> inUse_{false}, lost_{false};
  std::atomic<void*> cam_{nullptr};  // VirtualCamera*, while started
  struct PadFrame {
    std::vector<uint8_t> data;
    bool idr;
    uint64_t at;  // GetTickCount64 when it arrived
  };
  std::deque<PadFrame> padFrames_;  // (under mutex_)
};

}  // namespace win
