#pragma once
// GamePad camera -> Windows: a virtual webcam named "Wii U GamePad"
// (MFCreateVirtualCamera + WiiUDRCCamera.dll, which runs in the Windows Camera
// Frame Server). Frames are handed over through the shared section
// Global\WiiUDRCDongle.Camera (src/vcam/vcam_shared.h); the DLL also reports
// there whether an app has the camera open.
//
// Call Start() when the pad connects and Stop() when it leaves; the camera
// then appears and disappears with it.
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace win {

class VirtualCamera {
 public:
  using Logger = std::function<void(const std::string&)>;
  VirtualCamera();
  ~VirtualCamera();  // Stop()
  VirtualCamera(const VirtualCamera&) = delete;
  VirtualCamera& operator=(const VirtualCamera&) = delete;

  void SetLogger(Logger log);

  // WiiUDRCCamera.dll (next to the exe) is registered machine-wide (HKLM),
  // pointing at that very file. A per-user (HKCU) registration does NOT count:
  // the Windows Camera Frame Server (LOCAL SERVICE) cannot see it.
  bool IsRegistered() const;
  // Makes the DLL registered. With `allowElevation` it runs an elevated
  // `regsvr32` (UAC prompt, once per process) and drops any per-user entry;
  // without it only the per-user entry is written (returns true, but Start()
  // will most likely fail until an admin registration is done).
  bool Register(bool allowElevation);
  // Removes the per-user registration.
  void Unregister();

  // Creates and starts the camera (synchronous, ~100 ms).
  bool Start();
  // Removes the camera.
  void Stop();
  bool Started() const;

  // NV12 frame (Y plane then interleaved UV, stride = width), even sizes up
  // to 1280x720. Any thread. Cheap no-op while the shared section is missing.
  // `live`: a new picture (not a repeat of the last one, not black); the
  // webcam shows black from its start until it gets one.
  void PushFrame(const uint8_t* nv12, int width, int height, bool live = false);
  // An app currently has the camera open (set by the DLL).
  bool InUse();

 private:
  struct Impl;
  std::unique_ptr<Impl> m_;
};

}  // namespace win
