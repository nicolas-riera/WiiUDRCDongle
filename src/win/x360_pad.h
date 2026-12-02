#pragma once
// Emulated wired Xbox 360 controller (USB, 045e:028e) served over USB/IP:
// Windows' own driver (xusb22) takes it, the games read it with XInput.
// Written from the controller's publicly documented USB protocol: one
// vendor interface (ff/5d/01), 20-byte input reports on EP 0x81, rumble
// (00 08 00 big small ...) and LED (01 03 n) reports on EP 0x01.
#include "win/virtual_pad.h"

#include <windows.h>

#include <atomic>
#include <mutex>
#include <thread>

namespace win {

class X360Pad : public VirtualPad {
 public:
  X360Pad();
  ~X360Pad() override;

  bool Plug(std::wstring* error) override;
  void Unplug() override;
  bool plugged() const override { return server_.attached(); }
  void Update(const drc::InputState& s, uint32_t suppressedButtons) override;
  std::function<void(const std::string&)> trace;  // (diagnostics: the USB exchanges)

  // UsbDevice
  Info info() const override;
  bool Control(const uint8_t setup[8], const std::vector<uint8_t>& out, std::vector<uint8_t>& in) override;
  void Out(uint8_t ep, const uint8_t* data, size_t len) override;

 private:
  std::vector<uint8_t> Report();
  void ReportLoop();

  UsbIpServer server_;
  std::thread reporter_;
  std::atomic<bool> stopReports_{false};
  std::mutex mutex_;
  drc::InputState state_;
  uint32_t suppressed_ = 0;
  std::vector<uint8_t> last_;  // (reporter thread) the last report sent
  ULONGLONG lastAt_ = 0;
  bool rumbleOn_ = false;
  int traced_ = 0;
  bool greeted_ = false;
};

}  // namespace win
