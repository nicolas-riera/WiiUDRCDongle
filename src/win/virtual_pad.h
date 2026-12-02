#pragma once
// The controller the PC's games see for the GamePad: an emulated USB device
// plugged into Windows through usbip-win2 (Switch Pro Controller, or Xbox 360
// controller for the games that only know XInput).
#include "drc/input.h"
#include "win/usbip_server.h"

#include <cstdint>
#include <functional>
#include <string>

namespace win {

class VirtualPad : public UsbDevice {
 public:
  // Plugs the controller (server + `usbip attach`). Returns false with a
  // message if usbip-win2 is missing or the attach failed.
  virtual bool Plug(std::wstring* error) = 0;
  virtual void Unplug() = 0;
  virtual bool plugged() const = 0;
  // GamePad state (thread-safe; buttons in drc::Button bits).
  virtual void Update(const drc::InputState& s, uint32_t suppressedButtons) = 0;
  // The pad's gyroscope calibration (raw at rest, raw of one turn a second).
  virtual void SetGyroCalibration(const int32_t zero[3], const int32_t turn[3]) { (void)zero, (void)turn; }
  // The pad's battery: pct 0-100 (-1 unknown), charging, full on its charger.
  virtual void SetBattery(int pct, bool charging, bool full) { (void)pct, (void)charging, (void)full; }
  std::function<void(bool on)> onRumble;
};

}  // namespace win
