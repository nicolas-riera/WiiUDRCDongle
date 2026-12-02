#include "win/x360_pad.h"

#include "win/usbip_client.h"

#include <algorithm>
#include <cmath>
#include <format>

namespace win {

namespace {
constexpr uint16_t kPort = 3251;  // (the Switch Pro's server takes 3241-3250)

// Vendor-specific device (ff/ff/ff), 64-byte EP0, Microsoft 045e:028e.
const uint8_t kDeviceDesc[18] = {0x12, 0x01, 0x00, 0x02, 0xff, 0xff, 0xff, 0x40, 0x5e, 0x04,
                                 0x8e, 0x02, 0x14, 0x01, 0x01, 0x02, 0x03, 0x01};

// One configuration, the controller's gamepad interface only (xusb22 needs
// no other): its class-specific descriptor (type 0x21, as on the real
// controller: the endpoints and report sizes), then EP 0x81 IN and EP 0x01
// OUT, interrupt, 32 bytes.
const uint8_t kConfigDesc[] = {
    0x09, 0x02, 0x30, 0x00, 0x01, 0x01, 0x00, 0x80, 0xfa,  // config: 1 interface, 500 mA
    0x09, 0x04, 0x00, 0x00, 0x02, 0xff, 0x5d, 0x01, 0x00,  // interface 0: ff/5d/01, 2 endpoints
    0x10, 0x21, 0x10, 0x01, 0x01, 0x24, 0x81, 0x14, 0x03, 0x00, 0x03, 0x13, 0x01, 0x00, 0x03, 0x00,
    0x07, 0x05, 0x81, 0x03, 0x20, 0x00, 0x01,  // EP 0x81 IN interrupt 32 B, 1 ms
    0x07, 0x05, 0x01, 0x03, 0x20, 0x00, 0x08,  // EP 0x01 OUT interrupt 32 B, 8 ms
};
static_assert(sizeof(kConfigDesc) == 0x30, "config descriptor length (wTotalLength)");

std::vector<uint8_t> StringDesc(const wchar_t* s) {
  std::vector<uint8_t> v = {0, 3};
  for (; *s; ++s) {
    v.push_back((uint8_t)*s);
    v.push_back((uint8_t)(*s >> 8));
  }
  v[0] = (uint8_t)v.size();
  return v;
}

void Put16(uint8_t* p, int v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
}
}  // namespace

X360Pad::X360Pad() : server_(*this, kPort, "1-1") {}

X360Pad::~X360Pad() { Unplug(); }

UsbDevice::Info X360Pad::info() const { return {0x045e, 0x028e, 0x0114, 0xff, 0xff, 0xff, 1, 0xff, 0x5d, 0x01}; }

bool X360Pad::Plug(std::wstring* error) {
  if (server_.attached()) return true;
  auto client = DetectUsbIpClient();
  if (!client.installed) {
    if (error) *error = L"usbip-win2 n'est pas installé";
    return false;
  }
  if (!server_.Start()) {
    if (error) *error = L"ports locaux 3251-3260 indisponibles";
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

void X360Pad::Unplug() {
  stopReports_ = true;
  if (reporter_.joinable()) reporter_.join();
  server_.Stop();
  last_.clear();
  greeted_ = false;
  if (rumbleOn_ && onRumble) onRumble(false);
  rumbleOn_ = false;
}

void X360Pad::Update(const drc::InputState& s, uint32_t suppressed) {
  std::lock_guard l(mutex_);
  state_ = s;
  suppressed_ = suppressed;
}

// The pad's buttons where they are on it: its B (bottom) is the Xbox A, its A
// (right) the Xbox B, Y (left) X, X (top) Y; ZL / ZR pull the triggers fully.
std::vector<uint8_t> X360Pad::Report() {
  drc::InputState s;
  uint32_t b;
  {
    std::lock_guard l(mutex_);
    s = state_;
    b = state_.buttons & ~suppressed_;
  }
  auto on = [&](uint32_t m) { return (b & m) != 0; };
  std::vector<uint8_t> r(20, 0);
  r[0] = 0x00;  // input report
  r[1] = 0x14;  // 20 bytes
  r[2] = (uint8_t)(on(drc::BTN_UP) << 0 | on(drc::BTN_DOWN) << 1 | on(drc::BTN_LEFT) << 2 | on(drc::BTN_RIGHT) << 3 |
                   on(drc::BTN_PLUS) << 4 | on(drc::BTN_MINUS) << 5 | on(drc::BTN_L3) << 6 | on(drc::BTN_R3) << 7);
  r[3] = (uint8_t)(on(drc::BTN_L) << 0 | on(drc::BTN_R) << 1 | on(drc::BTN_HOME) << 2 | on(drc::BTN_B) << 4 |
                   on(drc::BTN_A) << 5 | on(drc::BTN_Y) << 6 | on(drc::BTN_X) << 7);
  r[4] = on(drc::BTN_ZL) ? 255 : 0;
  r[5] = on(drc::BTN_ZR) ? 255 : 0;
  auto axis = [](float v) { return (int)std::lround(std::clamp(v, -1.f, 1.f) * 32767); };
  Put16(&r[6], axis(s.lx));
  Put16(&r[8], axis(s.ly));  // (up: positive, as the pad's)
  Put16(&r[10], axis(s.rx));
  Put16(&r[12], axis(s.ry));
  return r;
}

// A report when the state changes, and every 100 ms meanwhile (as the real
// controller: the driver keeps one IN transfer pending at all times).
void X360Pad::ReportLoop() {
  SetThreadDescription(GetCurrentThread(), L"x360-pad");
  HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
  LARGE_INTEGER due;
  due.QuadPart = -40000;  // 4 ms
  SetWaitableTimer(timer, &due, 4, nullptr, nullptr, FALSE);
  while (!stopReports_) {
    WaitForSingleObject(timer, 100);
    if (!server_.attached() || server_.PendingIn(1) == 0) continue;
    if (!greeted_) {
      // What the controller reports first once plugged: its LEDs
      // (flashing), the connection, its rumble, no headset.
      greeted_ = true;
      server_.SendIn(1, {0x01, 0x03, 0x0e});
      server_.SendIn(1, {0x02, 0x03, 0x00});
      server_.SendIn(1, {0x03, 0x03, 0x03});
      server_.SendIn(1, {0x08, 0x03, 0x00});
      continue;
    }
    auto r = Report();
    const ULONGLONG now = GetTickCount64();
    if (r == last_ && now - lastAt_ < 100) continue;
    if (trace && traced_ < 12) {
      ++traced_;
      trace(std::format("IN report ({} pending) lx {}", server_.PendingIn(1), (int16_t)(r[6] | r[7] << 8)));
    }
    last_ = r;
    lastAt_ = now;
    server_.SendIn(1, std::move(r));
  }
  CloseHandle(timer);
}

bool X360Pad::Control(const uint8_t setup[8], const std::vector<uint8_t>& out, std::vector<uint8_t>& in) {
  const uint8_t type = setup[0], req = setup[1];
  const uint16_t value = (uint16_t)(setup[2] | setup[3] << 8), len = (uint16_t)(setup[6] | setup[7] << 8);
  if (trace)
    trace(std::format("control {:02x} {:02x} value {:04x} index {:02x}{:02x} len {} out {}", type, req, value, setup[5],
                      setup[4], len, out.size()));
  if (type == 0x80 && req == 0x06) {  // GET_DESCRIPTOR
    const uint8_t dt = value >> 8, idx = value & 0xff;
    switch (dt) {
      case 1: in.assign(kDeviceDesc, kDeviceDesc + 18); return true;
      case 2: in.assign(kConfigDesc, kConfigDesc + sizeof kConfigDesc); return true;
      case 3:
        if (idx == 0) in = {4, 3, 0x09, 0x04};
        else if (idx == 1) in = StringDesc(L"\x00a9Microsoft Corporation");
        else if (idx == 2) in = StringDesc(L"Controller");
        else if (idx == 3) in = StringDesc(L"WIIUDRCPAD02");
        else return false;
        return true;
      default: return false;  // device qualifier etc.: full-speed only
    }
  }
  if (type == 0x80 && req == 0x00) {  // GET_STATUS
    in = {0, 0};
    return true;
  }
  if (type == 0x80 && req == 0x08) {  // GET_CONFIGURATION
    in = {1};
    return true;
  }
  // The driver's queries (vendor, IN): what the controller reports (its
  // input masks: every button, both triggers and sticks at full resolution;
  // the driver ignores what is masked), its rumble motors, its serial.
  if (type == 0xc1 && req == 0x01 && value == 0x0100) {
    in = {0x00, 0x14, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0, 0, 0, 0, 0, 0};
    in.resize(std::min<size_t>(len, in.size()));
    return true;
  }
  if (type == 0xc1 && req == 0x01 && value == 0x0000) {
    in = {0x00, 0x08, 0x00, 0xff, 0xff, 0x00, 0x00, 0x00};
    in.resize(std::min<size_t>(len, in.size()));
    return true;
  }
  if (type == 0xc0 && req == 0x01) {
    in = {0x57, 0x55, 0x44, 0x31};
    in.resize(std::min<size_t>(len, in.size()));
    return true;
  }
  if ((type & 0x80) && (type & 0x60) == 0x40) {  // other vendor queries: nothing to tell
    in.assign(std::min<size_t>(len, 20), 0);
    return true;
  }
  // SET_CONFIGURATION, SET_INTERFACE, (CLEAR_)FEATURE, vendor OUT.
  return true;
}

// Rumble: 00 08 00 <big motor> <small motor> 00 00 00; LED: 01 03 <pattern>.
void X360Pad::Out(uint8_t ep, const uint8_t* d, size_t n) {
  if (trace) {
    std::string s = std::format("out ep {} len {}:", ep, n);
    for (size_t i = 0; i < n && i < 12; ++i) s += std::format(" {:02x}", d[i]);
    trace(s);
  }
  if (ep == 1 && n >= 3 && d[0] == 0x01) {  // LED: its new pattern reported back, as the controller does
    server_.SendIn(1, {0x01, 0x03, d[2]});
    return;
  }
  if (ep != 1 || n < 5 || d[0] != 0x00) return;
  const bool on = std::max(d[3], d[4]) > 0x10;
  if (on != rumbleOn_) {
    rumbleOn_ = on;
    if (onRumble) onRumble(on);
  }
}

}  // namespace win
