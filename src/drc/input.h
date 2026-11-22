#pragma once
// GamePad input report (UDP 50022, 128 bytes, ~180 Hz). Layout from libdrc
// (BSD) and the libdrc reverse-engineering docs.
#include <array>
#include <cstdint>
#include <string>

namespace drc {

enum Button : uint32_t {
  BTN_SYNC = 0x0001, BTN_HOME = 0x0002, BTN_MINUS = 0x0004, BTN_PLUS = 0x0008,
  BTN_R = 0x0010, BTN_L = 0x0020, BTN_ZR = 0x0040, BTN_ZL = 0x0080,
  BTN_DOWN = 0x0100, BTN_UP = 0x0200, BTN_RIGHT = 0x0400, BTN_LEFT = 0x0800,
  BTN_Y = 0x1000, BTN_X = 0x2000, BTN_B = 0x4000, BTN_A = 0x8000,
  BTN_TV = 0x200000, BTN_R3 = 0x400000, BTN_L3 = 0x800000,
};

enum PowerStatus : uint8_t {
  PWR_AC = 0x01, PWR_BUTTON = 0x02, PWR_CHARGING = 0x40, PWR_USB = 0x80,
};

struct TouchCalibration {
  int ref1x = 20, ref1y = 20, ref2x = 834, ref2y = 460;      // screen points
  int raw1x = 195, raw1y = 3818, raw2x = 3877, raw2y = 373;  // panel readings
};

struct InputState {
  uint16_t seq = 0;
  uint32_t buttons = 0;          // Button mask
  uint8_t power = 0;             // PowerStatus mask
  uint8_t battery = 0;           // raw charge level
  // Battery state (3 bits in touch point 9): 0 charging, 1 unknown, 2 very
  // low, 3 low, 4 medium, 5 high, 6 full.
  uint8_t batteryLevel = 1;
  float lx = 0, ly = 0, rx = 0, ry = 0;  // sticks, -1..1 (y up = +)
  uint16_t rawSticks[4]{};
  uint8_t volume = 0;            // volume slider (raw)
  int16_t accel[3]{};            // raw accelerometer
  int32_t gyro[3]{};             // raw gyroscope (roll, yaw, pitch), s24
  int16_t magnet[3]{};           // raw magnetometer
  bool touched = false;
  float touchX = 0, touchY = 0;  // 0..1 on the 854x480 screen
  uint16_t touchRawX = 0, touchRawY = 0;
  uint16_t touchPressure = 0;
  uint8_t micStatus = 0, ircStatus = 0, nfcStatus = 0;
  uint8_t firmwareVersion = 0;   // UIC firmware (byte 127 is ~version)
};

// Parses a 128-byte report. Returns false if malformed.
bool ParseInput(const uint8_t* p, size_t n, const TouchCalibration& cal, InputState& out);

// Human-readable button set: "L + ↓ + −".
std::wstring ButtonsText(uint32_t buttons);

}  // namespace drc
