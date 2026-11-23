#include "win/camera_host.h"

#include <windows.h>

#include <format>

#include "win/camera_decoder.h"
#include "win/virtual_camera.h"

namespace win {

CameraHost::CameraHost(Logger log) : log_(std::move(log)) {
  thread_ = std::thread([this] { Run(); });
}

CameraHost::~CameraHost() {
  {
    std::lock_guard l(mutex_);
    stop_ = true;
  }
  cv_.notify_all();
  if (thread_.joinable()) thread_.join();
}

void CameraHost::SetPadPresent(bool present) {
  {
    std::lock_guard l(mutex_);
    wantPresent_ = present;
  }
  cv_.notify_all();
}

void CameraHost::PushFrame(const uint8_t* nv12, int width, int height) {
  std::lock_guard l(mutex_);  // (the camera is not removed meanwhile)
  if (auto* c = (VirtualCamera*)cam_.load()) c->PushFrame(nv12, width, height);
}

void CameraHost::PushPadFrame(std::vector<uint8_t> frame, bool idr) {
  {
    std::lock_guard l(mutex_);
    // Decoding late: drop what waits, back to the next IDR if needed.
    if (padFrames_.size() > 8) padFrames_.clear();
    padFrames_.push_back({std::move(frame), idr});
  }
  cv_.notify_all();
}

void CameraHost::Run() {
  SetThreadDescription(GetCurrentThread(), L"virtual-camera");
  VirtualCamera cam;
  cam.SetLogger(log_);
  const bool registered = cam.IsRegistered();
  if (!registered && log_) log_("virtual camera: WiiUDRCCamera.dll not registered (run once: WiiUDRCDongle --register-camera)");
  bool started = false;
  uint64_t absentSince = 0, lastTry = 0, lastPoll = 0;
  CameraDecoder dec(log_);
  std::vector<uint8_t> nv12;
  bool waitIdr = false;
  uint64_t waitSince = 0, askedAt = 0;
  for (;;) {
    bool present;
    std::deque<PadFrame> frames;
    {
      std::unique_lock l(mutex_);
      cv_.wait_for(l, std::chrono::milliseconds(500), [&] { return stop_ || !padFrames_.empty(); });
      if (stop_) break;
      present = wantPresent_;
      frames.swap(padFrames_);
    }
    const uint64_t nowMs = GetTickCount64();
    if (lost_.exchange(false) && !waitIdr) {
      waitIdr = true;
      waitSince = askedAt = nowMs;
      if (onNeedKeyFrame) onNeedKeyFrame();
    }
    if (waitIdr && nowMs - askedAt > 1500) {
      // Still none: ask again; after 4 s decode on anyway (a damaged picture
      // that moves beats a still one).
      askedAt = nowMs;
      if (nowMs - waitSince > 4000) waitIdr = false;
      else if (onNeedKeyFrame) onNeedKeyFrame();
    }
    for (auto& f : frames) {
      if (f.idr && log_) log_(std::format("camera: key frame ({} bytes)", f.data.size()));
      if (waitIdr && !f.idr) continue;
      waitIdr = false;
      int w = 0, h = 0;
      if (dec.Decode(f.data, f.idr, nv12, w, h) && started) cam.PushFrame(nv12.data(), w, h);
    }
    const uint64_t now = GetTickCount64();
    if (present) absentSince = 0;
    else if (!absentSince) absentSince = now;
    if (registered && present && !started && now - lastTry > 30000) {
      lastTry = now;
      if (cam.Start()) {
        started = true;
        std::lock_guard l(mutex_);
        cam_ = &cam;
        if (log_) log_("virtual camera: \"Wii U GamePad\" present");
      }
    }
    if (started && !present && now - absentSince > 15000) {
      {
        std::lock_guard l(mutex_);
        cam_ = nullptr;
      }
      cam.Stop();
      started = false;
      lastTry = 0;
      if (log_) log_("virtual camera: removed (GamePad gone)");
    }
    if (now - lastPoll >= 500) {
      lastPoll = now;
      const bool use = started && cam.InUse();
      if (inUse_.exchange(use) != use) {
        if (log_) log_(use ? "virtual camera: an app uses the GamePad camera" : "virtual camera: no app uses the GamePad camera");
        if (onUsage) onUsage(use);
      }
    }
  }
  {
    std::lock_guard l(mutex_);
    cam_ = nullptr;
  }
  if (started) cam.Stop();
}

}  // namespace win
