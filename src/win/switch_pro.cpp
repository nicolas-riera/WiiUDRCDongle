#include "win/switch_pro.h"

#include "win/usbip_client.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace win {

namespace {
constexpr uint16_t kPort = 3241;  // 3240 is often taken by usbipd-win (WSL)

const uint8_t kDeviceDesc[18] = {0x12, 0x01, 0x00, 0x02, 0x00, 0x00, 0x00, 0x40, 0x7e, 0x05,
                                 0x09, 0x20, 0x00, 0x02, 0x01, 0x02, 0x03, 0x01};

// Vendor-defined reports inside a joystick collection: games talk to the Pro
// Controller with raw reports (SDL, Steam), like with the real device.
const uint8_t kReportDesc[] = {
    0x05, 0x01, 0x09, 0x04, 0xa1, 0x01,              // Generic Desktop / Joystick / Application
    0x06, 0x00, 0xff, 0x15, 0x00, 0x26, 0xff, 0x00,  // vendor page, logical 0..255
    0x75, 0x08, 0x95, 0x3f,                          // 63 bytes per report
    0x85, 0x30, 0x09, 0x01, 0x81, 0x02,              // input 0x30: full state
    0x85, 0x21, 0x09, 0x02, 0x81, 0x02,              // input 0x21: subcommand reply
    0x85, 0x81, 0x09, 0x03, 0x81, 0x02,              // input 0x81: USB command reply
    0x85, 0x01, 0x09, 0x04, 0x91, 0x02,              // output 0x01: rumble + subcommand
    0x85, 0x10, 0x09, 0x05, 0x91, 0x02,              // output 0x10: rumble
    0x85, 0x80, 0x09, 0x06, 0x91, 0x02,              // output 0x80: USB command
    0xc0};

std::vector<uint8_t> ConfigDesc() {
  uint16_t rl = sizeof(kReportDesc);
  std::vector<uint8_t> v = {
      0x09, 0x02, 41, 0x00, 0x01, 0x01, 0x00, 0xa0, 0xfa,              // config: 1 interface, 500 mA
      0x09, 0x04, 0x00, 0x00, 0x02, 0x03, 0x00, 0x00, 0x00,            // interface 0: HID
      0x09, 0x21, 0x11, 0x01, 0x00, 0x01, 0x22, (uint8_t)rl, (uint8_t)(rl >> 8),  // HID 1.11
      0x07, 0x05, 0x81, 0x03, 0x40, 0x00, 0x08,                        // EP1 IN interrupt 64 B, 8 ms
      0x07, 0x05, 0x01, 0x03, 0x40, 0x00, 0x08,                        // EP1 OUT interrupt 64 B, 8 ms
  };
  return v;
}

std::vector<uint8_t> StringDesc(const wchar_t* s) {
  std::vector<uint8_t> v = {0, 3};
  for (; *s; ++s) {
    v.push_back((uint8_t)*s);
    v.push_back((uint8_t)(*s >> 8));
  }
  v[0] = (uint8_t)v.size();
  return v;
}

// Two 12-bit values packed in 3 bytes (stick data / stick calibration).
void Pack12(uint8_t* p, int a, int b) {
  a = std::clamp(a, 0, 4095);
  b = std::clamp(b, 0, 4095);
  p[0] = (uint8_t)a;
  p[1] = (uint8_t)((a >> 8) | ((b & 0x0f) << 4));
  p[2] = (uint8_t)(b >> 4);
}

void Put16(uint8_t* p, int v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
}
}  // namespace

SwitchPro::SwitchPro() : server_(*this, kPort, "1-1") {
  mac_ = {0x98, 0xb6, 0xe9, 0x44, 0x52, 0x55};
  InitSpi();
}

SwitchPro::~SwitchPro() { Unplug(); }

void SwitchPro::InitSpi() {
  spi_.fill(0xff);
  // 0x6020: factory IMU calibration (origins 0, standard sensitivities).
  uint8_t* imu = &spi_[0x6020];
  for (int i = 0; i < 3; ++i) Put16(imu + 2 * i, 0);
  for (int i = 0; i < 3; ++i) Put16(imu + 6 + 2 * i, 0x4000);
  for (int i = 0; i < 3; ++i) Put16(imu + 12 + 2 * i, 0);
  for (int i = 0; i < 3; ++i) Put16(imu + 18 + 2 * i, 0x343b);
  // 0x603D: factory stick calibration, centre 2048, +-1536.
  uint8_t* st = &spi_[0x603d];
  Pack12(st + 0, 1536, 1536);  // left: max above centre
  Pack12(st + 3, 2048, 2048);  //       centre
  Pack12(st + 6, 1536, 1536);  //       min below centre
  Pack12(st + 9, 2048, 2048);  // right: centre
  Pack12(st + 12, 1536, 1536); //        min below centre
  Pack12(st + 15, 1536, 1536); //        max above centre
  spi_[0x604e] = 0xff;
  // 0x6050: colours (body, buttons, left grip, right grip) — a black GamePad.
  const uint8_t colours[12] = {0x2d, 0x2d, 0x2d, 0xe6, 0xe6, 0xe6, 0x2d, 0x2d, 0x2d, 0x2d, 0x2d, 0x2d};
  memcpy(&spi_[0x6050], colours, 12);
  spi_[0x601b] = 0x01;  // colours present
  // 0x6080: 6-axis horizontal offsets + stick parameters (documented defaults).
  const uint8_t six[6] = {0x50, 0xfd, 0x00, 0x00, 0xc6, 0x0f};
  memcpy(&spi_[0x6080], six, 6);
  const uint8_t stickParams[18] = {0x0f, 0x30, 0x61, 0x96, 0x30, 0xf3, 0xd4, 0x14, 0x54,
                                   0x41, 0x15, 0x54, 0xc7, 0x79, 0x9c, 0x33, 0x36, 0x63};
  memcpy(&spi_[0x6086], stickParams, 18);
  memcpy(&spi_[0x6098], stickParams, 18);
}

UsbDevice::Info SwitchPro::info() const { return {0x057e, 0x2009, 0x0200, 0, 0, 0, 1, 3, 0, 0}; }

bool SwitchPro::Plug(std::wstring* error) {
  if (server_.attached()) return true;
  auto client = DetectUsbIpClient();
  if (!client.installed) {
    if (error) *error = L"usbip-win2 n'est pas installé";
    return false;
  }
  if (!server_.Start()) {
    if (error) *error = L"ports locaux 3241-3250 indisponibles";
    return false;
  }
  stopReports_ = false;
  if (!reporter_.joinable()) reporter_ = std::thread([this] { ReportLoop(); });
  std::wstring out;
  if (!RunUsbIp(client, L"-t " + std::to_wstring(server_.port()) + L" attach -r 127.0.0.1 -b 1-1", &out)) {
    if (error) *error = L"usbip attach a échoué : " + out;
    Unplug();
    return false;
  }
  return true;
}

void SwitchPro::Unplug() {
  stopReports_ = true;
  if (reporter_.joinable()) reporter_.join();
  server_.Stop();  // closing the connection unplugs the device on the client
  fullReports_ = false;
  if (rumbleOn_ && onRumble) onRumble(false);
  rumbleOn_ = false;
}

void SwitchPro::SetGyroCalibration(const int32_t zero[3], const int32_t turn[3]) {
  std::lock_guard l(mutex_);
  for (int i = 0; i < 3; ++i) gyroZero_[i] = zero[i], gyroTurn_[i] = turn[i];
}

void SwitchPro::Update(const drc::InputState& s, uint32_t suppressed) {
  std::lock_guard l(mutex_);
  state_ = s;
  suppressed_ = suppressed;
}

std::vector<uint8_t> SwitchPro::StateReport(uint8_t id) {
  std::vector<uint8_t> r(64, 0);
  drc::InputState s;
  uint32_t b;
  int32_t zero[3], turn[3];
  {
    std::lock_guard l(mutex_);
    s = state_;
    b = state_.buttons & ~suppressed_;
    memcpy(zero, gyroZero_, sizeof zero);
    memcpy(turn, gyroTurn_, sizeof turn);
  }
  // Gyroscope, in the Pro's units (factory sensitivity 0x343B: 0.07 deg/s a
  // unit), from the pad's calibrated turns a second. The Pro (X toward its
  // shoulder buttons, Y left, Z out of its face) is held as the pad is:
  // upright, face to the player. The pad's accelerometer reads +1 g along
  // the axis pointing up: axis 0 runs from the top edge down, 2 into the
  // screen, 1 sideways. Its gyroscope and gravity must agree, or a game
  // fusing both (Eden) drifts on its own after combined movements and sees
  // steering as tilting too (2026-11-25). Against the accelerometer's change
  // of gravity over 16 logged movements, the pad's gyroscope reads axes 1
  // and 2 the other way round from axis 0 (axis 0 flipped relative to the
  // other two: 6-25 deg off, the same signs 25-150 deg). Pivoting and tilting
  // keep the directions tested in game; steering and the sideways gravity
  // follow from them.
  auto rate = [&](int i) {
    const double dps = GyroDps(s.gyro[i], zero[i], turn[i]);
    return (int)std::clamp(dps / 0.07, -32767.0, 32767.0);
  };
  const int g0 = rate(0), g1 = rate(1), g2 = rate(2);
  r[0] = id;
  r[1] = timer_++;
  // The pad's battery (level in the high bits, 8 full to 0 empty; charging
  // 0x10; powered over USB 0x01 only on its charger: otherwise Steam and SDL
  // show the controller as wired, without a level).
  r[2] = battery_;
  auto on = [&](uint32_t m) { return (b & m) != 0; };
  r[3] = (uint8_t)(on(drc::BTN_Y) << 0 | on(drc::BTN_X) << 1 | on(drc::BTN_B) << 2 | on(drc::BTN_A) << 3 |
                   on(drc::BTN_R) << 6 | on(drc::BTN_ZR) << 7);
  r[4] = (uint8_t)(on(drc::BTN_MINUS) << 0 | on(drc::BTN_PLUS) << 1 | on(drc::BTN_R3) << 2 | on(drc::BTN_L3) << 3 |
                   on(drc::BTN_HOME) << 4 | on(drc::BTN_TV) << 5);
  r[5] = (uint8_t)(on(drc::BTN_DOWN) << 0 | on(drc::BTN_UP) << 1 | on(drc::BTN_RIGHT) << 2 | on(drc::BTN_LEFT) << 3 |
                   on(drc::BTN_L) << 6 | on(drc::BTN_ZL) << 7);
  auto axis = [](float v) { return (int)std::lround(2048 + std::clamp(v, -1.f, 1.f) * 1536); };
  Pack12(&r[6], axis(s.lx), axis(s.ly));
  Pack12(&r[9], axis(s.rx), axis(s.ry));
  r[12] = 0x0c;  // vibrator input report
  if (id == 0x30) {
    // IMU: 3 identical samples. GamePad accel is ~8192/g, the Pro's ~4096/g.
    for (int k = 0; k < 3; ++k) {
      uint8_t* p = &r[13 + 12 * k];
      Put16(p + 0, -s.accel[0] / 2);
      Put16(p + 2, -s.accel[1] / 2);
      Put16(p + 4, -s.accel[2] / 2);
      Put16(p + 6, g0);
      Put16(p + 8, -g1);
      Put16(p + 10, -g2);
    }
  }
  return r;
}

void SwitchPro::ReportLoop() {
  SetThreadDescription(GetCurrentThread(), L"switch-pro");
  HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
  LARGE_INTEGER due;
  due.QuadPart = -80000;  // 8 ms (the Pro Controller's USB report rate)
  SetWaitableTimer(timer, &due, 8, nullptr, nullptr, FALSE);
  while (!stopReports_) {
    WaitForSingleObject(timer, 100);
    if (fullReports_ && server_.attached() && server_.PendingIn(1) > 0) server_.SendIn(1, StateReport(0x30));
  }
  CloseHandle(timer);
}

bool SwitchPro::Control(const uint8_t setup[8], const std::vector<uint8_t>& out, std::vector<uint8_t>& in) {
  uint8_t type = setup[0], req = setup[1];
  uint16_t value = (uint16_t)(setup[2] | setup[3] << 8);
  if (type == 0x80 && req == 0x06) {  // GET_DESCRIPTOR (device)
    uint8_t dt = value >> 8, idx = value & 0xff;
    switch (dt) {
      case 1: in.assign(kDeviceDesc, kDeviceDesc + 18); return true;
      case 2: in = ConfigDesc(); return true;
      case 3:
        if (idx == 0) in = {4, 3, 0x09, 0x04};
        else if (idx == 1) in = StringDesc(L"Nintendo Co., Ltd.");
        else if (idx == 2) in = StringDesc(L"Pro Controller");
        else if (idx == 3) in = StringDesc(L"WIIUDRCPAD01");  // (Steam's hook knows it by it: space/hook/hid_mute.inl)
        else return false;
        return true;
      default: return false;  // device qualifier etc.: full-speed only
    }
  }
  if (type == 0x81 && req == 0x06 && (value >> 8) == 0x22) {  // HID report descriptor
    in.assign(kReportDesc, kReportDesc + sizeof(kReportDesc));
    return true;
  }
  if (type == 0x81 && req == 0x06 && (value >> 8) == 0x21) {  // HID descriptor
    auto c = ConfigDesc();
    in.assign(c.begin() + 18, c.begin() + 27);
    return true;
  }
  if (type == 0x80 && req == 0x00) {  // GET_STATUS
    in = {0, 0};
    return true;
  }
  if (type == 0x80 && req == 0x08) {  // GET_CONFIGURATION
    in = {1};
    return true;
  }
  if (type == 0x21 && req == 0x09) {  // SET_REPORT (output report via EP0)
    if (!out.empty()) HandleOutput(out.data(), out.size());
    return true;
  }
  if (type == 0xa1 && req == 0x01) {  // GET_REPORT
    in = StateReport(0x30);
    return true;
  }
  // SET_CONFIGURATION, SET_INTERFACE, SET_IDLE, SET_PROTOCOL, (CLEAR_)FEATURE.
  return true;
}

void SwitchPro::Out(uint8_t ep, const uint8_t* data, size_t len) {
  if (ep == 1 && len) HandleOutput(data, len);
}

void SwitchPro::HandleOutput(const uint8_t* d, size_t n) {
  switch (d[0]) {
    case 0x80: {  // USB commands
      if (n < 2) return;
      uint8_t c = d[1];
      if (c == 0x01) {
        std::vector<uint8_t> r(64, 0);
        r[0] = 0x81;
        r[1] = 0x01;
        r[2] = 0x00;
        r[3] = 0x03;  // Pro Controller
        for (int i = 0; i < 6; ++i) r[4 + i] = mac_[5 - i];
        server_.SendIn(1, std::move(r));
      } else if (c == 0x02 || c == 0x03) {
        std::vector<uint8_t> r(64, 0);
        r[0] = 0x81;
        r[1] = c;
        server_.SendIn(1, std::move(r));
      } else if (c == 0x04) {
        fullReports_ = true;  // HID only, no timeout
      } else if (c == 0x05) {
        fullReports_ = false;
      }
      return;
    }
    case 0x01:
    case 0x10: {
      if (n < 10) return;
      // HD rumble: left motor d[2..5], right motor d[6..9]; neutral 00 01 40 40.
      auto amp = [](const uint8_t* m) {
        int hf = (m[1] >> 1) & 0x7f, lf = (m[3] - 0x40) & 0x7f;
        return std::max(hf, lf);
      };
      bool on = std::max(amp(d + 2), amp(d + 6)) > 0x08;
      if (on != rumbleOn_) {
        rumbleOn_ = on;
        if (onRumble) onRumble(on);
      }
      if (d[0] == 0x01 && n >= 11) Subcommand(d[10], d + 11, n - 11);
      return;
    }
  }
}

void SwitchPro::ReplySub(uint8_t ack, uint8_t id, const uint8_t* data, size_t n) {
  auto r = StateReport(0x21);
  r[13] = ack;
  r[14] = id;
  if (n) memcpy(&r[15], data, std::min<size_t>(n, 64 - 15));
  server_.SendIn(1, std::move(r));
}

void SwitchPro::Subcommand(uint8_t id, const uint8_t* a, size_t n) {
  switch (id) {
    case 0x02: {  // device info
      uint8_t d[12] = {0x04, 0x33, 0x03, 0x02};
      memcpy(d + 4, mac_.data(), 6);
      d[10] = 0x01;
      d[11] = 0x01;  // colours in SPI
      ReplySub(0x82, id, d, sizeof(d));
      return;
    }
    case 0x10: {  // SPI flash read
      if (n < 5) return;
      uint32_t addr = a[0] | a[1] << 8 | a[2] << 16 | (uint32_t)a[3] << 24;
      uint8_t len = std::min<uint8_t>(a[4], 0x1d);
      uint8_t d[5 + 0x1d] = {};
      memcpy(d, a, 5);
      for (int i = 0; i < len; ++i) d[5 + i] = (addr + i) < spi_.size() ? spi_[addr + i] : 0xff;
      ReplySub(0x90, id, d, 5 + len);
      return;
    }
    case 0x03:  // input report mode (0x30 = standard full)
      if (n >= 1 && a[0] == 0x30) fullReports_ = true;
      ReplySub(0x80, id, nullptr, 0);
      return;
    case 0x04: {  // trigger buttons elapsed time
      uint8_t d[14] = {};
      ReplySub(0x83, id, d, sizeof(d));
      return;
    }
    case 0x01: {  // Bluetooth manual pairing
      uint8_t d[1] = {0x03};
      ReplySub(0x81, id, d, 1);
      return;
    }
    case 0x21: {  // NFC/IR MCU configuration: report "no MCU busy"
      uint8_t d[34] = {0x01, 0x00, 0xff, 0x00, 0x08, 0x00, 0x1b, 0x01};
      d[33] = 0xc8;
      ReplySub(0xa0, id, d, sizeof(d));
      return;
    }
    default:  // player lights, HOME light, IMU, vibration, shipment mode...
      ReplySub(0x80, id, nullptr, 0);
      return;
  }
}

}  // namespace win
