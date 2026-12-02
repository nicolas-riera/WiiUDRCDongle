#pragma once
// Emulated Nintendo Switch Pro Controller (USB, 057e:2009) served over USB/IP.
// Implements the publicly documented USB HID protocol (handshake 0x80,
// subcommands 0x01, standard full input report 0x30, SPI flash reads for
// colours and calibration). The GamePad's state is fed with Update().
#include "drc/input.h"
#include "win/virtual_pad.h"

#include <windows.h>

#include <array>
#include <atomic>
#include <functional>
#include <mutex>
#include <thread>

namespace win {

class SwitchPro : public VirtualPad {
 public:
  SwitchPro();
  ~SwitchPro() override;

  // Plugs the controller (server + `usbip attach`). Returns false with a
  // message if usbip-win2 is missing or the attach failed.
  bool Plug(std::wstring* error) override;
  void Unplug() override;
  bool plugged() const override { return server_.attached(); }

  // GamePad state (thread-safe; buttons in drc::Button bits).
  void Update(const drc::InputState& s, uint32_t suppressedButtons) override;
  // The pad's gyroscope calibration (its EEPROM): raw value at rest, and the
  // raw value of one turn a second, per axis (roll, yaw, pitch).
  void SetGyroCalibration(const int32_t zero[3], const int32_t turn[3]) override;
  // The pad's rotation, in degrees a second, from a raw gyroscope sample and
  // its EEPROM calibration. Its "one turn a second" value reads about 3.4
  // times too few degrees: tilts of 70-95 deg integrated to 20-27 deg,
  // against the accelerometer's change of gravity (16 movements, 2026-11-24).
  static double GyroDps(int32_t raw, int32_t zero, int32_t turn) {
    return turn ? (double)(raw - zero) / turn * 360.0 * 3.4 : 0;
  }
  // The pad's battery, for the controller's: pct 0-100 (-1 unknown), charging
  // (on its charger, not full yet), full (on its charger, full).
  void SetBattery(int pct, bool charging, bool full) override {
    battery_ = full ? 0x91  // (full, on USB power: as before)
               : (uint8_t)((pct < 0 ? (charging ? 6 : 8) : pct >= 80 ? 8 : pct >= 50 ? 6 : pct >= 20 ? 4 : pct >= 5 ? 2 : 0) << 4 |
                           (charging ? 0x11 : 0x00));
  }
  // UsbDevice
  Info info() const override;
  bool Control(const uint8_t setup[8], const std::vector<uint8_t>& out, std::vector<uint8_t>& in) override;
  void Out(uint8_t ep, const uint8_t* data, size_t len) override;

 private:
  void HandleOutput(const uint8_t* d, size_t n);
  void Subcommand(uint8_t id, const uint8_t* args, size_t n);
  void ReplySub(uint8_t ack, uint8_t id, const uint8_t* data, size_t n);
  std::vector<uint8_t> StateReport(uint8_t id);
  void ReportLoop();
  void InitSpi();

  UsbIpServer server_;
  std::thread reporter_;
  std::atomic<bool> stopReports_{false};
  std::atomic<bool> fullReports_{false};
  std::atomic<uint8_t> battery_{0x91};  // input reports' byte 2: level (0-8) << 4, charging 0x10, USB power 0x01
  std::mutex mutex_;
  drc::InputState state_;
  uint32_t suppressed_ = 0;
  int32_t gyroZero_[3]{}, gyroTurn_[3]{};  // (turn 0: no calibration, no gyroscope)
  uint8_t timer_ = 0;
  bool rumbleOn_ = false;
  std::array<uint8_t, 0x10000> spi_{};
  std::array<uint8_t, 6> mac_{};
};

}  // namespace win
