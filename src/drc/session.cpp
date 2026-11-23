#include "drc/session.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <ctime>
#include <cmath>
#include <filesystem>
#include <format>

namespace drc {

using namespace std::chrono_literals;

namespace {
constexpr uint16_t PORT_VSTRM = 50020, PORT_ASTRM = 50021, PORT_INPUT = 50022, PORT_CMD = 50023, PORT_MSG = 50010;
constexpr uint16_t PAD_VSTRM = 50120, PAD_ASTRM = 50121, PAD_CMD = 50123;
enum : uint16_t { CMD_QUERY = 0, CMD_QUERY_ACK = 1, CMD_REPLY = 2, CMD_REPLY_ACK = 3 };
enum : uint16_t { Q_GENERIC = 0, Q_UVCUAC = 1, Q_TIME = 2 };
constexpr int kCmdTimeoutMs = 1000, kCmdMaxRetries = 10;
// The console sends 416 stereo frames (1664 bytes) per audio packet, one
// every 8.667 ms, and video payloads of up to 1694 bytes (docs/console-stream.md).
// The AIC firmware cannot: IP packets of 1572 bytes and more wedge it at once
// (USB error 31 on both pipes until the dongle is unplugged; seen with 384-
// and 416-frame audio and 1694-byte video). So audio packets carry 288 frames
// (6 ms, 1180-byte IP packets) and video payloads 1400 bytes (1444-byte IP
// packets), both known to work; the pad does not depend on these sizes.
// Diagnostics: DRC_AUDIO_FRAMES and DRC_VPAYLOAD override them.
constexpr size_t kAudioFramesMax = 512;
size_t AudioFrames() {
  static const size_t n = [] {
    char v[16] = {};
    size_t f = GetEnvironmentVariableA("DRC_AUDIO_FRAMES", v, sizeof(v)) ? (size_t)atoi(v) : 288;
    return std::clamp<size_t>(f, 64, kAudioFramesMax);
  }();
  return n;
}
constexpr size_t kVstrmMaxPayloadLimit = 1694;
size_t VstrmPayload() {
  static const size_t n = [] {
    char v[16] = {};
    size_t f = GetEnvironmentVariableA("DRC_VPAYLOAD", v, sizeof(v)) ? (size_t)atoi(v) : 1400;
    return std::clamp<size_t>(f, 256, kVstrmMaxPayloadLimit);
  }();
  return n;
}
int OldMaskEnv() {
  // Default 8: frames stamped like libdrc relative to their arrival (the
  // streamer sends them early and stamps them 10.7 ms before their capture
  // tick), chunk by chunk spread like the console's (one chunk every
  // 2.78 ms); audio stamped 15 ms ahead (see AudioThread). Bit 16: audio
  // stamped with the current TSF (libdrc). The libdrc burst (31) limits
  // frames to ~21 KB.
  char v[16] = {};
  return GetEnvironmentVariableA("DRC_OLD", v, sizeof(v)) ? (int)strtol(v, nullptr, 0) : 8;
}
int64_t QpcNow() {
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return t.QuadPart;
}
int64_t QpcFreq() {
  static const int64_t f = [] {
    LARGE_INTEGER q;
    QueryPerformanceFrequency(&q);
    return q.QuadPart;
  }();
  return f;
}

int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

uint16_t Crc16(const uint8_t* d, size_t n) {
  uint16_t crc = 0xffff;
  for (size_t i = 0; i < n; ++i) {
    crc ^= d[i];
    for (int j = 0; j < 8; ++j) crc = (crc & 1) ? (uint16_t)((crc >> 1) ^ 0x8408) : (uint16_t)(crc >> 1);
  }
  return crc;
}
bool CrcOk(const uint8_t* d, size_t n) { return (uint16_t)(d[n] | (d[n + 1] << 8)) == Crc16(d, n); }
int16_t Le16(const uint8_t* d) { return (int16_t)(d[0] | (d[1] << 8)); }
int32_t Le24(const uint8_t* d) { return ((d[0] << 8) | (d[1] << 16) | (d[2] << 24)) >> 8; }
}  // namespace

Session::Session(net::IpStack& ip, net::AccessPoint& ap, core::EventLoop& loop, Logger log)
    : ip_(ip), ap_(ap), loop_(loop), log_(std::move(log)) {
  audioWake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  pacerWake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  // UVC/UAC state: the console's, byte for byte (decrypted capture
  // 2026-11-22, sent every second): byte 0 = 1, mic volumes 0x1600 / 0x1900,
  // mic rate 16000 little-endian (libdrc's big-endian order asked 32830 Hz),
  // camera off with its default picture settings. The pad streams its
  // microphone back with this.
  static constexpr uint8_t kConsoleUvc[48] = {
      0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x16, 0x00, 0x19, 0x00, 0x00, 0x80, 0x3e, 0x00, 0x00,
      0x00, 0x01, 0x00, 0x02, 0x9e, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x70, 0x00, 0x00, 0x00,
      0x40, 0x40, 0x03, 0x00, 0x2d, 0x00, 0x00, 0x01, 0x80, 0x00, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00};
  std::copy(std::begin(kConsoleUvc), std::end(kConsoleUvc), uvc_.begin());
  // Byte 16 (the camera's mode: 1 while the console's camera runs) set once
  // for good: each change of it resets the pad's display (a black frame,
  // sometimes a band of green garbage; the console's Mii Maker shows black
  // at that moment). The camera then starts and stops with byte 17 alone
  // (step by step, 2026-11-23 23:06).
  uvc_[16] = 1;
  ip_.BindUdp(PORT_INPUT, [this](net::Ipv4, uint16_t, const uint8_t* p, size_t n, uint64_t) { OnInputPacket(p, n); });
  ip_.BindUdp(PORT_CMD, [this](net::Ipv4, uint16_t, const uint8_t* p, size_t n, uint64_t) {
    Record(PAD_CMD, PORT_CMD, p, n);
    loop_.Post([this, b = Bytes(p, p + n)] { OnCmd(b.data(), b.size()); });
  });
  ip_.BindUdp(PORT_MSG, [this](net::Ipv4, uint16_t, const uint8_t* p, size_t n, uint64_t tsf) {
    if (n == 4 && memcmp(p, "\1\0\0\0", 4) == 0) {
      Record(50110, PORT_MSG, p, n);
      lastIdrReqTsf = tsf;
      ++idrRequests;
      loop_.Post([this] {
        if (onIdrRequest) onIdrRequest();
      });
    }
  });
  ip_.BindUdp(PORT_ASTRM, [this](net::Ipv4, uint16_t, const uint8_t* p, size_t n, uint64_t) { OnAstrm(p, n); });
  ip_.BindUdp(PORT_VSTRM, [this](net::Ipv4, uint16_t, const uint8_t* p, size_t n, uint64_t tsf) { OnVstrm(p, n, tsf); });
}

Session::~Session() {
  Stop();
  CloseHandle(audioWake_);
  CloseHandle(pacerWake_);
}

void Session::Start(net::Ipv4 padIp) {
  padIp_ = padIp;
  active_ = true;
  vstrmInit_ = false;
  lastInputTick_ = NowMs();
  for (auto& u : upLast_) u = 0;
  loop_.Post([this] {
    SendTime();
    FetchDeviceInfo();
    SendUvcUac();
    SendBeat();
    ArmWatchdog();
  });
  EnsureAudioThread();
  if (!pacerThread_.joinable()) {
    pacerStop_ = false;
    pacerThread_ = std::thread(&Session::PacerThread, this);
  }
}

void Session::Stop() {
  if (!active_.exchange(false)) return;
  audioStop_ = true;
  SetEvent(audioWake_);
  if (audioThread_.joinable()) audioThread_.join();
  audioStop_ = false;
  if (replayThread_.joinable()) replayThread_.join();
  pacerStop_ = true;
  SetEvent(pacerWake_);
  if (pacerThread_.joinable()) pacerThread_.join();
  {
    std::lock_guard l(pacerMutex_);
    paced_.clear();
  }
  loop_.Post([this] {
    loop_.Cancel(uvcTimer_);
    loop_.Cancel(watchdog_);
    loop_.Cancel(beatTimer_);
    uvcTimer_ = watchdog_ = beatTimer_ = 0;
    std::lock_guard l(cmdMutex_);
    for (auto& [seq, st] : cmds_) {
      loop_.Cancel(st.timer);
      if (st.cb) st.cb(false, {});
    }
    cmds_.clear();
  });
}

void Session::ArmWatchdog() {
  // The pad sends ~180 input reports per second; 3 s of silence means it is gone.
  watchdog_ = loop_.After(1s, [this] {
    if (!active_) return;
    if (NowMs() - lastInputTick_ > 3000) {
      Log("GamePad : plus d'entrées depuis 3 s");
      if (onTimeout) onTimeout();
      return;
    }
    ArmWatchdog();
  });
}

// ------------------------------------------------------------------ input

void Session::OnInputPacket(const uint8_t* p, size_t n) {
  {
    std::lock_guard l(inputRawMutex_);
    lastInputRaw_.assign(p, p + n);
  }
  NoteUplink(kUpInput);
  InputState s;
  if (!ParseInput(p, n, device_.touch, s)) return;
  lastInputTick_ = NowMs();
  lastInput_ = s;
  if (onInput) onInput(s);
}

// ------------------------------------------------------------------ cmd protocol

void Session::Query(uint16_t type, const Bytes& payload, Reply cb) {
  uint16_t seq;
  {
    std::lock_guard l(cmdMutex_);
    seq = cmdSeq_++;
    CmdState& st = cmds_[seq];
    st.queryType = type;
    st.payload = payload;
    st.cb = std::move(cb);
  }
  loop_.Post([this, seq] { SendCmd(seq); });
}

void Session::SendCmd(uint16_t seq) {
  Bytes pkt;
  {
    std::lock_guard l(cmdMutex_);
    auto it = cmds_.find(seq);
    if (it == cmds_.end()) return;
    CmdState& st = it->second;
    pkt = {CMD_QUERY & 0xff, 0, (uint8_t)st.queryType, (uint8_t)(st.queryType >> 8), (uint8_t)st.payload.size(),
           (uint8_t)(st.payload.size() >> 8), (uint8_t)seq, (uint8_t)(seq >> 8)};
    pkt.insert(pkt.end(), st.payload.begin(), st.payload.end());
    st.state = CMD_QUERY_ACK;
    st.timer = loop_.After(std::chrono::milliseconds(kCmdTimeoutMs), [this, seq] {
      Reply cb;
      bool retry = false;
      {
        std::lock_guard l2(cmdMutex_);
        auto it2 = cmds_.find(seq);
        if (it2 == cmds_.end()) return;
        if (it2->second.queryType == Q_UVCUAC || it2->second.retries >= 2)
          Log(std::format("cmd: query type {} seq {} unanswered for 1 s (state {}), retry {}", it2->second.queryType, seq,
                          it2->second.state, it2->second.retries + 1));
        if (++it2->second.retries >= kCmdMaxRetries) {
          cb = std::move(it2->second.cb);
          cmds_.erase(it2);
        } else {
          retry = true;
        }
      }
      if (retry)
        SendCmd(seq);
      else if (cb)
        cb(false, {});
    });
  }
  ip_.SendUdp(padIp_, PORT_CMD, PAD_CMD, pkt.data(), pkt.size(), 1);  // TID 1 like the console
  Record(PORT_CMD, PAD_CMD, pkt.data(), pkt.size());
}

void Session::OnCmd(const uint8_t* p, size_t n) {
  if (n < 8) return;
  uint16_t type = (uint16_t)(p[0] | (p[1] << 8)), qtype = (uint16_t)(p[2] | (p[3] << 8));
  uint16_t size = (uint16_t)(p[4] | (p[5] << 8)), seq = (uint16_t)(p[6] | (p[7] << 8));
  if (type == CMD_REPLY) {  // always ack replies
    uint8_t ack[8] = {CMD_REPLY_ACK, 0, (uint8_t)qtype, (uint8_t)(qtype >> 8), 0, 0, (uint8_t)seq, (uint8_t)(seq >> 8)};
    ip_.SendUdp(padIp_, PORT_CMD, PAD_CMD, ack, sizeof(ack), 1);
    Record(PORT_CMD, PAD_CMD, ack, sizeof(ack));
  }
  Reply cb;
  Bytes payload;
  {
    std::lock_guard l(cmdMutex_);
    auto it = cmds_.find(seq);
    if (it == cmds_.end() || it->second.state != type) return;
    if (type == CMD_QUERY_ACK) {
      it->second.state = CMD_REPLY;
      return;
    }
    loop_.Cancel(it->second.timer);
    cb = std::move(it->second.cb);
    cmds_.erase(it);
    payload.assign(p + 8, p + std::min<size_t>(n, 8 + (size_t)size));
  }
  if (cb) cb(true, payload);
}

void Session::Generic(uint8_t service, uint8_t method, const Bytes& payload, Reply cb, uint8_t flags) {
  Bytes g(12, 0);
  g[0] = 0x7e;
  g[1] = 0x01;
  g[3] = 0x08;  // final fragment
  g[5] = flags;  // 0x40: query
  g[6] = service;
  g[7] = method;
  g[10] = (uint8_t)(payload.size() >> 8);
  g[11] = (uint8_t)payload.size();
  g.insert(g.end(), payload.begin(), payload.end());
  Query(Q_GENERIC, g, [cb = std::move(cb)](bool ok, const Bytes& r) {
    if (!cb) return;
    if (!ok || r.size() < 12) return cb(false, {});
    uint16_t err = (uint16_t)((r[8] << 8) | r[9]);
    cb(err == 0, Bytes(r.begin() + 12, r.end()));
  });
}

void Session::SendUvcUac() {
  if (!active_) return;
  // The pad answers with its own state, as the console's capture shows
  // (2026-11-23 22:50): microphone volumes, and while its camera runs the
  // exposure and white balance its automatic control settled on; the console
  // copies them into its next command (bytes 6-9, 20-23, 40-43). Sending
  // fixed values instead set them back every second: the camera's picture
  // pumped (flicker) and its white balance never settled.
  Query(Q_UVCUAC, Bytes(uvc_.begin(), uvc_.end()), [this](bool ok, const Bytes& r) {
    if (ok && r.size() >= 12) {
      std::copy(r.begin(), r.begin() + 4, uvc_.begin() + 6);
      std::copy(r.begin() + 4, r.begin() + 8, uvc_.begin() + 20);
      std::copy(r.begin() + 8, r.begin() + 12, uvc_.begin() + 40);
    }
    // The second step of a camera switch goes once the first is answered.
    if (camStep2_ >= 0 && active_) {
      uvc_[17] = (uint8_t)camStep2_;
      camStep2_ = -1;
      loop_.Cancel(uvcTimer_);
      SendUvcUac();
    }
  });
  uvcTimer_ = loop_.After(1s, [this] { SendUvcUac(); });
}

// The console sends this every 1.035 s, always the same 96 bytes but a
// counter, from UDP 50025 to the pad's 50125, camera or not (captures of
// 2026-11-22 and 2026-11-23 22:50); its meaning is unknown, we sent nothing
// there. Sent the same way.
void Session::SendBeat() {
  if (!active_) return;
  static const uint8_t kBeat[96] = {
      0x00, 0x00, 0x00, 0x00, 0x58, 0x00, 0x00, 0x00, 0x5a, 0xa5, 0x58, 0x00, 0x00, 0x03, 0x00, 0x00,
      0xff, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x10, 0x00,
      0x10, 0x00, 0x18, 0x00, 0x20, 0x00, 0x28, 0x00, 0x30, 0x00, 0x38, 0x00, 0x40, 0x00, 0x48, 0x00,
      0x50, 0x00, 0x58, 0x00, 0x60, 0x00, 0x68, 0x00, 0x70, 0x00, 0x78, 0x00, 0x80, 0x00, 0x88, 0x00,
      0x90, 0x00, 0x98, 0x00, 0xa0, 0x00, 0xa8, 0x00, 0xb0, 0x00, 0xb8, 0x00, 0xc0, 0x00, 0xc8, 0x00,
      0xd0, 0x00, 0xd8, 0x00, 0xe0, 0x00, 0xe8, 0x00, 0xeb, 0x00, 0xeb, 0x00, 0xeb, 0x00, 0x00, 0x00};
  uint8_t b[96];
  memcpy(b, kBeat, sizeof(b));
  b[6] = (uint8_t)beatSeq_;
  b[7] = (uint8_t)(beatSeq_ >> 8);
  ++beatSeq_;
  ip_.SendUdp(padIp_, 50025, 50125, b, sizeof(b), 1);
  Record(50025, 50125, b, sizeof(b));
  beatTimer_ = loop_.After(std::chrono::milliseconds(1035), [this] { SendBeat(); });
}

void Session::SendTime() {
  // Wii U epoch: 2000-01-01 00:00:00 (local time).
  time_t now = time(nullptr);
  tm lt{};
  localtime_s(&lt, &now);
  tm epoch{};
  epoch.tm_year = 100;
  epoch.tm_mday = 1;
  time_t e = mktime(&epoch);
  int64_t secs = (int64_t)difftime(mktime(&lt), e);
  uint16_t days = (uint16_t)(secs / 86400);
  uint32_t sod = (uint32_t)(secs % 86400);
  Bytes t = {(uint8_t)days, (uint8_t)(days >> 8), 0, 0, (uint8_t)sod, (uint8_t)(sod >> 8), (uint8_t)(sod >> 16),
             (uint8_t)(sod >> 24)};
  Query(Q_TIME, t, nullptr);
}

void Session::FetchDeviceInfo() {
  Generic(5, 0x06, {}, [this](bool ok, const Bytes& r) {
    if (!ok || r.size() < 4 + 0x300) {
      Log("GamePad : lecture de l'EEPROM impossible, calibration par défaut");
      return;
    }
    DeviceInfo d;
    d.uicFirmware = (uint32_t)((r[0] << 24) | (r[1] << 16) | (r[2] << 8) | r[3]);
    const uint8_t* b = r.data() + 4;
    for (size_t off : {0x244, 0x153, 0x1d3}) {
      if (CrcOk(b + off, 16)) {
        d.touch.ref1x = Le16(b + off);
        d.touch.ref1y = Le16(b + off + 2);
        d.touch.ref2x = Le16(b + off + 4);
        d.touch.ref2y = Le16(b + off + 6);
        d.touch.raw1x = Le16(b + off + 8);
        d.touch.raw1y = Le16(b + off + 10);
        d.touch.raw2x = Le16(b + off + 12);
        d.touch.raw2y = Le16(b + off + 14);
        break;
      }
    }
    for (size_t off : {0x213, 0x11e, 0x19e}) {
      if (CrcOk(b + off, 12)) {
        for (int i = 0; i < 3; ++i) {
          d.accel0g[i] = Le16(b + off + 2 * i);
          d.accel1g[i] = Le16(b + off + 6 + 2 * i);
        }
        break;
      }
    }
    for (size_t off : {0x12c, 0x1ac}) {
      if (CrcOk(b + off, 19)) {
        for (int i = 0; i < 3; ++i) {
          d.gyroZero[i] = Le24(b + off + 3 * i);
          d.gyroRot[i] = Le24(b + off + 9 + 3 * i);
        }
        break;
      }
    }
    for (size_t off : {0x11a, 0x19a})
      if (CrcOk(b + off, 2)) {
        d.volumeMin = b[off];
        d.volumeMax = b[off + 1];
        break;
      }
    if (CrcOk(b + 0x6d, 16) && CrcOk(b + 0x7f, 6)) {
      memcpy(d.wowlKey.data(), b + 0x6d, 16);
      memcpy(d.wowlMac.data(), b + 0x7f, 6);
      d.wowlValid = true;
    }
    if (CrcOk(b + 0x87, 1)) d.wowlSetting = b[0x87];
    if (CrcOk(b + 0x8a, 1)) d.lastChannel = b[0x8a];
    d.eeprom.assign(b, b + 0x300);
    if (CrcOk(b + 0x103, 1)) d.region = b[0x103];
    if (CrcOk(b + 0x200, 1)) d.language = b[0x200];
    d.valid = true;
    device_ = d;
    Log(std::format("GamePad : EEPROM lue (UIC 0x{:08x}, région {}, langue {})", d.uicFirmware, d.region,
                    d.language));
    Log(std::format("GamePad: wake on WLAN {}, address {:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}, setting {}, last channel {}",
                    d.wowlValid ? "key valid" : "no key", d.wowlMac[0], d.wowlMac[1], d.wowlMac[2], d.wowlMac[3],
                    d.wowlMac[4], d.wowlMac[5], d.wowlSetting, d.lastChannel));
    // EEPROM field 0x18 (at 0x2a7: u16 + CRC, found by writing it). The
    // console writes 01 00 there at the start of a session (svc 5 meth 0x0c,
    // decrypted capture 2026-11-22). Our pad had it blank after pairing with
    // the dongle, and did not answer the wake frame once turned off: write
    // it as the console does, only when it differs.
    if (!(CrcOk(b + 0x2a7, 2) && b[0x2a7] == 0x01 && b[0x2a8] == 0x00)) {
      Log(std::format("GamePad: EEPROM field 0x18 is {:02x} {:02x} {:02x} {:02x}, writing 01 00 like the console",
                      b[0x2a7], b[0x2a8], b[0x2a9], b[0x2aa]));
      Generic(5, 0x0c, {0x18, 0x04, 0x01, 0x00, 0x60, 0xe9}, [this](bool ok, const Bytes&) {
        Log(ok ? "GamePad: EEPROM field 0x18 written" : "GamePad: EEPROM field 0x18 write refused");
      });
    }
    if (onDeviceInfo) onDeviceInfo(d);
  });
}

void Session::SetBrightness(int level) { Generic(5, 0x14, {(uint8_t)std::clamp(level, 1, 5)}); }
void Session::SetSensorBar(bool on) { Generic(5, 0x01, {(uint8_t)(on ? 1 : 0)}); }
// As the console does (last command of a session it ends, decrypted capture
// 2026-11-22): service 4 method 0x1a with flags 0x42. The pad then keeps
// listening for the wake frame and the HOME button turns it back on.
// (Service 4 method 0x01 payload 6, used before, is a deeper off: no wake on
// WLAN, HOME only blinks the power LED red, only the power button works.)
void Session::PowerOff() { Generic(4, 0x1a, {}, nullptr, 0x42); }
// Display and sound on are payload ff, as the console (decrypted capture,
// HOME Menu screen off / on): the pad refuses 01 for the sound.
void Session::SetDisplay(bool on, Reply cb) {
  Generic(5, 0x08, {(uint8_t)(on ? 0xff : 0)}, std::move(cb));
  Generic(5, 0x0a, {(uint8_t)(on ? 0xff : 0)});
}
void Session::SetMicrophone(bool on) {
  loop_.Post([this, on] { uvc_[4] = on ? 1 : 0; });
}
// Camera on: enable, power, power frequency, bytes 36 and 37 set and byte 17
// (auto exposure?) cleared, on top of the console's state; the pad then
// streams 640x480 at 29.97 Hz (found 2026-11-23 20:37; enable and power
// alone, or 17 / 37 alone, give nothing). Off: the console's values.
// Sent at once (not at the next 1 s send): switching the camera takes the
// pad's codec away from its decoder, whose reference picture is then lost
// (the frames after showed a green garbage band, then it asked for an IDR
// ~200 ms later); the caller sends IDRs right after.
// Camera on / off (capture of the console's Mii Maker taking a photo,
// 2026-11-23 22:50): on, it reads then sets the pad's service 4 value 8
// (0x00020fbc; the pad says 0x000207de before the first time: the camera's
// bitrate, its frames are twice as big after), then UVC/UAC byte 16 0 -> 1,
// and once the pad has answered byte 17 1 -> 0; off, the reverse. Byte 16
// stays at 1 here (see the constructor): byte 17 alone switches it. Bytes
// 14, 15, 36, 37 stay as the console has them.
void Session::SetCamera(bool on) {
  loop_.Post([this, on] {
    if ((uvc_[17] == 0) == on) return;
    {
      std::lock_guard l(videoMutex_);
      ResetCamera();  // (a new camera stream)
    }
    auto apply = [this, on] {
      uvc_[17] = on ? 0 : 1;
      camStep2_ = -1;  // (a key frame request under way: superseded)
      if (!active_) return;
      loop_.Cancel(uvcTimer_);
      SendUvcUac();
    };
    if (on && active_) {
      Generic(4, 0x09, {}, [this, apply](bool, const Bytes& r) {
        std::string h;
        for (uint8_t c : r) h += std::format("{:02x} ", c);
        Log("camera: pad value 4/8 was " + h);
        Generic(4, 0x08, {0x00, 0x02, 0x0f, 0xbc}, [apply](bool, const Bytes&) { apply(); });
      });
    } else {
      apply();
    }
  });
}
// A key frame from the pad's camera (after a lost frame: the next ones refer
// to it): its stream stopped (byte 17 to 1) and, once the pad has answered,
// started again, which starts on one. The console never needs it (no loss
// on its side); at most every 3 s.
void Session::RequestCameraKeyFrame() {
  loop_.Post([this] {
    if (!active_ || uvc_[17] != 0 || camStep2_ >= 0 || NowMs() - lastCamKeyReq_ < 3000) return;
    lastCamKeyReq_ = NowMs();
    uvc_[17] = 1;
    camStep2_ = 0;
    loop_.Cancel(uvcTimer_);
    SendUvcUac();
  });
}
void Session::DiagUvc(int index, int value) {
  if (index < 0 || index >= (int)uvc_.size()) return;
  loop_.Post([this, index, value] {
    uvc_[index] = (uint8_t)value;
    Log(std::format("diagnostics: UVC/UAC byte {} = 0x{:02x}", index, value));
  });
}
void Session::SetTvRemoteIds(const std::array<uint8_t, 5>& id1, const std::array<uint8_t, 5>& id2) {
  Bytes p(id1.begin(), id1.end());
  p.insert(p.end(), id2.begin(), id2.end());
  Generic(5, 0x18, p);
}
void Session::IrCommand(const Bytes& payload, Reply cb) { Generic(5, 0x11, payload, std::move(cb)); }
void Session::NfcCommand(const Bytes& payload, Reply cb) { Generic(5, 0x10, payload, std::move(cb)); }

// ------------------------------------------------------------------ audio

void Session::SetVibration(bool on) {
  vibrate_ = on;
  if (on) SetEvent(audioWake_);
}

void Session::SetAudioSource(AudioSource source) {
  std::lock_guard l(audioMutex_);
  audioSource_ = std::move(source);
}

void Session::EnsureAudioThread() {
  if (audioThread_.joinable() || !active_) return;
  // The audio stream runs continuously while the pad is connected. (It once
  // seemed to make the pad reject the video: that was the IDR loop, fixed in
  // the streamer.) Diagnostics: DRC_AUDIO=0 turns it off.
  static const bool enabled = [] {
    char v[8] = {};
    return !GetEnvironmentVariableA("DRC_AUDIO", v, sizeof(v)) || v[0] != '0';
  }();
  if (!enabled) return;
  audioThread_ = std::thread(&Session::AudioThread, this);
}

void Session::AudioThread() {
  SetThreadDescription(GetCurrentThread(), L"drc-audio");
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
  // Like the console: 416 frames per packet, one every 8.667 ms, stamped with
  // the capture time of the first sample, which is ~9.8 ms in the past (radio
  // TSF) when the packet goes out; the stamps advance exactly with the samples.
  // They are slewed slowly toward the TSF estimate (its offset jumps), and the
  // sending is paced on the PC clock: TSF-paced sending once left the pad
  // silent. The timer only wakes us up.
  const size_t frames = AudioFrames();
  const uint64_t period3 = frames * 3000000 / 48000;  // thirds of us: 26000 for 416 frames
  HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
  LARGE_INTEGER due;
  due.QuadPart = -10000LL;  // 1 ms
  SetWaitableTimer(timer, &due, 1, nullptr, nullptr, FALSE);
  uint64_t tsf0 = 0;
  int64_t qpc0 = 0;
  const int64_t qpcFreq = QpcFreq();
  uint64_t sent = 0;
  std::vector<int16_t> pcm(frames * 2);
  std::vector<uint8_t> pkt(8 + frames * 4);
  static const bool tone = [] {
    char v[8] = {};
    return GetEnvironmentVariableA("DRC_TONE", v, sizeof(v)) && v[0] == '1';
  }();
  {
    char v[16] = {};
    if (GetEnvironmentVariableA("DRC_ATS", v, sizeof(v))) audioTsShift = atoi(v);
  }
  double ph = 0;
  uint64_t ts3 = 0;  // next stamp, thirds of us
  bool anchored = false;
  while (!audioStop_ && active_) {
    WaitForSingleObject(timer, 100);
    uint64_t tsfNow = ap_.TsfNow();
    int64_t qpc = QpcNow();
    if (!qpc0) qpc0 = qpc, tsf0 = tsfNow;
    if (uint64_t el = tsfNow - tsf0; tsf0 && el > 10000000)
      audioClockPpm = (int32_t)(((double)(qpc - qpc0) * 1e6 / qpcFreq - (double)el) * 1e6 / (double)el);
    uint64_t elapsed3 = (uint64_t)((qpc - qpc0) * 1000000 / qpcFreq) * 3;
    uint64_t dueCount = elapsed3 / period3 + 1;
    if (dueCount > sent + 6) sent = dueCount - 1;  // stalled (>50 ms): don't burst
    while (sent < dueCount) {
      ++sent;
      bool vib = vibrate_, aud = false;
      {
        std::lock_guard l(audioMutex_);
        if (audioSource_) aud = audioSource_(pcm.data(), frames);
      }
      if (!aud) std::fill(pcm.begin(), pcm.end(), 0);
      else ++audioSoundPackets;
      {
        int peak = 0;
        for (int16_t v : pcm) peak = std::max(peak, std::abs((int)v));
        if (peak > audioPeak) audioPeak = peak;
        // Diagnostics: DRC_AUDIO_DUMP=path appends what is sent (s16 stereo 48 kHz raw).
        static FILE* dump = [] {
          char v[260] = {};
          return GetEnvironmentVariableA("DRC_AUDIO_DUMP", v, sizeof(v)) ? fopen(v, "wb") : nullptr;
        }();
        if (dump) fwrite(pcm.data(), 2, pcm.size(), dump), fflush(dump);
      }
      if (tone) {  // diagnostics: DRC_TONE=1, continuous 440 Hz
        for (size_t i = 0; i < frames; ++i) {
          int16_t v = (int16_t)(8000 * sin(ph));
          ph += 2 * 3.14159265358979 * 440 / 48000;
          pcm[2 * i] = pcm[2 * i + 1] = v;
        }
        ph = fmod(ph, 2 * 3.14159265358979);
      }
      // Audio has its own sequence; the video format packets keep seq 0.
      uint16_t seq = (uint16_t)(astrmSeq_++ & 0x3ff);
      // format 1 (PCM 48 kHz) <<5 | mono 0 | vibrate <<3 | type 0 (audio) | seq hi
      pkt[0] = (uint8_t)((1 << 5) | (vib ? 0x08 : 0) | ((seq >> 8) & 3));
      pkt[1] = (uint8_t)seq;
      uint16_t size = (uint16_t)(frames * 4);
      pkt[2] = (uint8_t)(size >> 8);
      pkt[3] = (uint8_t)size;
      int32_t shift = audioTsShift;
      // Measured on the pad: stamps 9.8 ms in the past (console) -> no sound
      // at all; stamped "now" (libdrc) -> broken, crackling sound (packets on
      // the edge of being late). 15 ms ahead leaves margin for the radio.
      // DRC_OLD bit 16: stamped "now" (read live).
      const int32_t kTsLeadUs = (OldMask() & 16) ? 0 : 15000;
      uint32_t target = (uint32_t)ap_.TsfNow() + (uint32_t)(kTsLeadUs + (shift == INT32_MIN ? 0 : shift));
      int32_t err = (int32_t)(target - (uint32_t)(ts3 / 3));
      if (!anchored || err > 5000 || err < -5000) {
        anchored = true;
        ts3 = (uint64_t)target * 3;
      } else if (err > 200 || err < -200) {
        ts3 += err > 0 ? 60 : (uint64_t)-60;  // 20 us
      }
      uint32_t ts = shift == INT32_MIN ? 0 : (uint32_t)(ts3 / 3);
      ts3 += period3;
      memcpy(pkt.data() + 4, &ts, 4);
      memcpy(pkt.data() + 8, pcm.data(), size);
      // TID 6 (voice), while the console uses 5 like its video: our dongle
      // queues audio behind the video bursts (up to 26 ms measured) and the pad
      // drops late audio (crackles); the voice queue goes first.
      if (NowMs() >= blackoutUntilMs) ip_.SendUdp(padIp_, PORT_ASTRM, PAD_ASTRM, pkt.data(), pkt.size(), 6);
      Record(PORT_ASTRM, PAD_ASTRM, pkt.data(), pkt.size());
      ++audioPackets;
    }
  }
  CloseHandle(timer);
}

void Session::OnAstrm(const uint8_t* p, size_t n) {
  // Microphone from the pad.
  if (n < 8) return;
  uint8_t format = p[0] >> 5;
  bool mono = (p[0] >> 4) & 1, isVideoFmt = (p[0] >> 2) & 1;
  if (isVideoFmt) return;
  {
    // Diagnostics: the pad stamps its packets with its TSF (synced to our
    // beacons); compare with the TSF we put on video frames.
    uint32_t padTs = (uint32_t)(p[4] | (p[5] << 8) | (p[6] << 16) | ((uint32_t)p[7] << 24));
    int64_t now = NowMs();
    if (padTs && now - lastTsfLog_ > 2000) {
      lastTsfLog_ = now;
      uint32_t local = (uint32_t)ap_.TsfNow();
      Log(std::format("micro : horodatage pad {} / TSF local {} (écart {} µs)", padTs, local, (int32_t)(local - padTs)));
    }
  }
  uint16_t size = (uint16_t)((p[2] << 8) | p[3]);
  if (8 + (size_t)size > n) return;
  // Format 6 (what the pad sends for the console's UVC/UAC state): 16 kHz
  // mono s16, 256 samples every 16 ms, stamp 0.
  if (format == 6) {
    NoteUplink(kUpMic);
    if (onMic) onMic((const int16_t*)(p + 8), size / 2, 16000, true);
    return;
  }
  if (format != 0 && format != 1) {
    static bool warned = false;
    if (!warned) Log(std::format("micro : format {} non géré", format));
    warned = true;
    return;
  }
  // The rate announced by the pad's format field is 24/48 kHz; UVC/UAC asks 16 kHz.
  if (onMic) onMic((const int16_t*)(p + 8), size / 2, format == 1 ? 48000 : 24000, mono);
}

// ------------------------------------------------------------------ video

uint64_t Session::TsfAtQpc(int64_t qpc) const { return ap_.TsfAtQpc(qpc); }

int Session::OldMask() {
  // Also read live (at most once a second) from %APPDATA%\WiiUDRCDongle\diag-old.txt,
  // so transport variants can be compared without reconnecting the pad.
  static std::atomic<int> mask{OldMaskEnv()};
  static std::atomic<int64_t> checked{0};
  int64_t now = NowMs();
  if (now - checked.load() >= 1000) {
    checked = now;
    char path[MAX_PATH] = {};
    if (GetEnvironmentVariableA("APPDATA", path, sizeof(path))) {
      strcat_s(path, "/WiiUDRCDongle/diag-old.txt");
      if (FILE* f = fopen(path, "rb")) {
        char v[16] = {};
        if (fgets(v, sizeof(v), f)) mask = (int)strtol(v, nullptr, 0);
        fclose(f);
      }
    }
  }
  return mask;
}

void Session::Pace(PacedPacket p) {
  {
    std::lock_guard l(pacerMutex_);
    auto it = std::upper_bound(paced_.begin(), paced_.end(), p.due,
                               [](int64_t d, const PacedPacket& q) { return d < q.due; });
    paced_.insert(it, std::move(p));
  }
  SetEvent(pacerWake_);
}

void Session::Record(uint16_t sp, uint16_t dp, const uint8_t* p, size_t n) {
  int64_t now = QpcNow(), keep = QpcFreq() * 6;
  std::lock_guard l(recMutex_);
  rec_.push_back({now, sp, dp, Bytes(p, p + n)});
  while (!rec_.empty() && now - rec_.front().qpc > keep) rec_.pop_front();
}

std::string Session::DumpRecent(const char* tag) {
  std::deque<RecPkt> copy;
  {
    std::lock_guard l(recMutex_);
    if (dumps_ >= 30 || rec_.empty()) return {};
    ++dumps_;
    copy = rec_;
  }
  char dir[MAX_PATH] = {};
  if (!GetEnvironmentVariableA("APPDATA", dir, sizeof(dir))) return {};
  SYSTEMTIME st;
  GetLocalTime(&st);
  std::string path = std::format("{}/WiiUDRCDongle/{}-{:02}{:02}{:02}.pcap", dir, tag, st.wHour, st.wMinute, st.wSecond);
  {
    // Keep the 40 most recent recordings.
    std::vector<std::filesystem::path> old;
    std::error_code ec;
    for (auto& e : std::filesystem::directory_iterator(std::string(dir) + "/WiiUDRCDongle", ec))
      if (e.path().extension() == ".pcap" && e.path().filename().string().rfind(tag, 0) == 0) old.push_back(e.path());
    std::sort(old.begin(), old.end(), [](const auto& x, const auto& y) {
      std::error_code e1, e2;
      return std::filesystem::last_write_time(x, e1) < std::filesystem::last_write_time(y, e2);
    });
    for (size_t i = 0; i + 40 <= old.size(); ++i) std::filesystem::remove(old[i], ec);
  }
  FILE* f = fopen(path.c_str(), "wb");
  if (!f) return {};
  // Wall clock of each packet from its QPC time.
  FILETIME ft;
  GetSystemTimePreciseAsFileTime(&ft);
  int64_t nowUs = (int64_t)((((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime) / 10 - 11644473600000000ULL);
  int64_t nowQpc = QpcNow(), fq = QpcFreq();
  const uint32_t hdr[6] = {0xa1b2c3d4, 0x00040002, 0, 0, 65535, 101};  // raw IP
  fwrite(hdr, 4, 6, f);
  for (auto& r : copy) {
    int64_t us = nowUs - (nowQpc - r.qpc) * 1000000 / fq;
    bool fromPad = r.sp >= 50100 && r.sp < 50200;  // pad ports are 501xx
    size_t len = 28 + r.data.size();
    uint8_t ip[28] = {0x45, 0, (uint8_t)(len >> 8), (uint8_t)len, 0, 0, 0, 0, 64, 17, 0, 0, 192, 168, 1,
                      (uint8_t)(fromPad ? 11 : 10), 192, 168, 1, (uint8_t)(fromPad ? 10 : 11)};
    ip[20] = (uint8_t)(r.sp >> 8), ip[21] = (uint8_t)r.sp, ip[22] = (uint8_t)(r.dp >> 8), ip[23] = (uint8_t)r.dp;
    size_t ulen = 8 + r.data.size();
    ip[24] = (uint8_t)(ulen >> 8), ip[25] = (uint8_t)ulen;
    const uint32_t rh[4] = {(uint32_t)(us / 1000000), (uint32_t)(us % 1000000), (uint32_t)len, (uint32_t)len};
    fwrite(rh, 4, 4, f);
    fwrite(ip, 1, 28, f);
    fwrite(r.data.data(), 1, r.data.size(), f);
  }
  fclose(f);
  Log("flux : enregistrement du gel écrit dans " + path);
  return path;
}

void Session::PacerThread() {
  // Sends the queued video packets at their due time. Waits use the
  // high-resolution timer (good to ~0.5 ms), plus a short spin for the rest;
  // packets are at least 250 us apart (the console's are 0.4 to 0.8 ms apart).
  SetThreadDescription(GetCurrentThread(), L"drc-video-pacer");
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
  HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
  if (!timer) timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
  const int64_t f = QpcFreq(), minGap = f / 4000, spin = f / 5000;
  int64_t lastSent = 0;
  while (!pacerStop_) {
    int64_t due = -1;
    {
      std::lock_guard l(pacerMutex_);
      if (!paced_.empty()) due = paced_.front().due;
    }
    if (due < 0) {
      WaitForSingleObject(pacerWake_, 100);
      continue;
    }
    if (!(OldMask() & 4)) due = std::max(due, lastSent + minGap);
    int64_t now = QpcNow();
    if (due - now > spin) {
      LARGE_INTEGER d;
      d.QuadPart = -(LONGLONG)((due - now - spin / 2) * 10000000 / f);
      SetWaitableTimer(timer, &d, 0, nullptr, nullptr, FALSE);
      HANDLE h[2] = {timer, pacerWake_};
      WaitForMultipleObjects(2, h, FALSE, 100);
      continue;  // re-evaluate: a packet due earlier may have come in
    }
    while (QpcNow() < due) YieldProcessor();
    PacedPacket p;
    {
      std::lock_guard l(pacerMutex_);
      if (paced_.empty()) continue;
      p = std::move(paced_.front());
      paced_.pop_front();
    }
    bool drop = NowMs() < blackoutUntilMs || (p.dstPort == PAD_VSTRM && NowMs() < videoCutUntilMs);
    // Diagnostics: cuts that start at a frame boundary (mode 1) or right
    // after a frame's first packet (mode 2), and end at a frame boundary.
    if (p.dstPort == PAD_VSTRM && p.data.size() > 2) {
      const bool begin = p.data[2] & 0x40;
      int st = cutState_;
      if (st == 1 && begin) st = 2, cutEndMs_ = NowMs() + cutMs_;
      else if (st == 3 && begin) st = 4;  // send this first packet, drop from the next one
      else if (st == 4) st = 2, cutEndMs_ = NowMs() + cutMs_;
      else if (st == 2 && NowMs() >= cutEndMs_ && begin) st = 0;
      cutState_ = st;
      if (st == 2) drop = true;
    }
    if (!drop) ip_.SendUdp(padIp_, p.srcPort, p.dstPort, p.data.data(), p.data.size(), videoTid_.load());
    lastSent = QpcNow();
    if (int64_t lag = (lastSent - p.due) * 1000000 / f; lag > maxVideoLagUs.load()) maxVideoLagUs = lag;
    Record(p.srcPort, p.dstPort, p.data.data(), p.data.size());
  }
  CloseHandle(timer);
}

void Session::StartReplay(const std::string& path, int leadUs) {
  if (replaying_) return;
  FILE* f = fopen(path.c_str(), "rb");
  if (!f) {
    Log("replay: cannot open " + path);
    return;
  }
  struct Rec {
    uint32_t t;
    uint16_t port;
    Bytes data;
  };
  std::vector<Rec> recs;
  for (;;) {
    uint8_t h[8];
    if (fread(h, 1, 8, f) != 8) break;
    Rec r;
    memcpy(&r.t, h, 4);
    r.port = (uint16_t)(h[4] | (h[5] << 8));
    uint16_t len = (uint16_t)(h[6] | (h[7] << 8));
    r.data.resize(len);
    if (fread(r.data.data(), 1, len, f) != len) break;
    recs.push_back(std::move(r));
  }
  fclose(f);
  if (recs.empty()) return;
  if (replayThread_.joinable()) replayThread_.join();
  replaying_ = true;
  Log(std::format("replay: {} packets from {}, stamps {:+} us", recs.size(), path, leadUs));
  replayThread_ = std::thread([this, leadUs, recs = std::move(recs)] {
    const int64_t fq = QpcFreq(), start = QpcNow() + fq / 20;
    const size_t maxPayload = VstrmPayload();
    // The console's stamps are ~6 ms in the past when its first packet goes out.
    uint32_t firstTs = 0;
    for (auto& r : recs)
      if (r.port == PAD_VSTRM) {
        firstTs = (uint32_t)((r.data[4] << 24) | (r.data[5] << 16) | (r.data[6] << 8) | r.data[7]);
        break;
      }
    const uint32_t off = (uint32_t)ap_.TsfAtQpc(start) + (uint32_t)leadUs - firstTs;
    for (auto& r : recs) {
      if (!active_) break;
      int64_t due = start + (int64_t)r.t * fq / 1000000;
      // Do not queue far ahead: the pacer queue stays short.
      while (active_ && due - QpcNow() > fq / 20) Sleep(5);
      if (r.port == PAD_ASTRM) {
        Bytes p = r.data;
        if (p.size() >= 12) {
          uint32_t ts;
          memcpy(&ts, p.data() + 8, 4);
          ts += off;
          memcpy(p.data() + 8, &ts, 4);
        }
        Pace({due, PORT_ASTRM, PAD_ASTRM, std::move(p)});
        continue;
      }
      const Bytes& p = r.data;
      size_t sz = ((size_t)(p[2] & 7) << 8) | p[3];
      if (16 + sz > p.size()) continue;
      uint32_t ts = (uint32_t)((p[4] << 24) | (p[5] << 16) | (p[6] << 8) | p[7]) + off;
      size_t done = 0;
      int part = 0;
      do {
        size_t n = std::min(sz - done, maxPayload);
        bool first = done == 0, last = done + n == sz;
        Bytes q(16 + n);
        memcpy(q.data(), p.data(), 16);
        uint16_t seq;
        {
          std::lock_guard l(videoMutex_);
          seq = vstrmSeq_;
          vstrmSeq_ = (vstrmSeq_ + 1) % 1024;
        }
        q[0] = (uint8_t)((p[0] & 0xFC) | ((seq >> 8) & 3));
        q[1] = (uint8_t)seq;
        uint8_t fl = p[2] & 0xF8;
        if (!first) fl &= ~0x40;           // frame begin only on the first part
        if (!last) fl &= ~(0x20 | 0x10);   // chunk / frame end only on the last part
        q[2] = (uint8_t)(fl | ((n >> 8) & 7));
        q[3] = (uint8_t)n;
        q[4] = (uint8_t)(ts >> 24);
        q[5] = (uint8_t)(ts >> 16);
        q[6] = (uint8_t)(ts >> 8);
        q[7] = (uint8_t)ts;
        memcpy(q.data() + 16, p.data() + 16 + done, n);
        Pace({due + part * (fq / 3000), PORT_VSTRM, PAD_VSTRM, std::move(q)});
        done += n;
        ++part;
      } while (done < sz);
    }
    // Let the queue drain, then hand the screen back to the streamer.
    Sleep(200);
    replaying_ = false;
    Log("replay: done");
    loop_.Post([this] {
      if (onIdrRequest) onIdrRequest();
    });
  });
}

void Session::DiagCut(int ms, bool videoOnly, int mode) {
  if (mode == 3) {  // video dropped before it gets sequence numbers (no hole)
    videoCutNoSeqUntilMs_ = NowMs() + ms;
    Log(std::format("diagnostics: video cut for {} ms, no sequence hole", ms));
    return;
  }
  if (mode) {
    cutMs_ = ms;
    cutState_ = mode == 1 ? 1 : 3;
    Log(std::format("diagnostics: video cut for {} ms, {}", ms, mode == 1 ? "from a frame start" : "from a frame's second packet"));
    return;
  }
  (videoOnly ? videoCutUntilMs : blackoutUntilMs) = NowMs() + ms;
  Log(std::format("diagnostics: {} cut for {} ms", videoOnly ? "video" : "everything", ms));
}

bool Session::DiagCutting() const { return NowMs() < blackoutUntilMs || NowMs() < videoCutUntilMs; }

void Session::DiagCommand(const std::string& line) {
  unsigned svc = 0, meth = 0, flags = 0x40;
  char hex[512] = {};
  int n = sscanf(line.c_str(), "%x %x %511s %x", &svc, &meth, hex, &flags);
  if (n < 2) return;
  Bytes pl;
  if (n >= 3 && strcmp(hex, "-") != 0)
    for (size_t i = 0; hex[i] && hex[i + 1]; i += 2) pl.push_back((uint8_t)strtoul(std::string(hex + i, 2).c_str(), nullptr, 16));
  Log(std::format("diagnostics: command svc {} meth 0x{:02x}, {} bytes, flags 0x{:02x}", svc, meth, pl.size(), flags));
  loop_.Post([this, svc, meth, pl, flags] {
    Generic((uint8_t)svc, (uint8_t)meth, pl, [this, svc, meth](bool ok, const Bytes& r) {
      std::string h;
      for (size_t i = 0; i < std::min<size_t>(r.size(), 1024); ++i) h += std::format("{:02x}", r[i]);
      Log(std::format("diagnostics: command svc {} meth 0x{:02x} -> {} {}", svc, meth, ok ? "ok" : "error", h));
    }, (uint8_t)flags);
  });
}

void Session::SendVideoFormat(uint32_t ts, int64_t dueQpc) {
  if (replaying_) return;
  if (OldMask() & 1) {  // libdrc's packet
    Bytes o = {0x04, 0, 0, 24, 0x00, 0x00, 0x10, 0x00, 0, 0, 0, 0, 0x80, 0x3e, 0, 0, 0x80, 0x3e, 0, 0,
               0x80, 0x3e, 0, 0, 0x80, 0x3e, 0, 0, 0, 0, 0, 0};
    memcpy(o.data() + 8, &ts, 4);
    Pace({dueQpc ? dueQpc : QpcNow(), PORT_ASTRM, PAD_ASTRM, std::move(o)});
    return;
  }
  // As the console: 32 bytes, seq 0, size 0, header word 0x00080000.
  Bytes fmt = {0x04, 0, 0, 0, 0x00, 0x00, 0x08, 0x00, 0, 0, 0, 0, 0x80, 0x3e, 0, 0, 0x80, 0x3e, 0, 0,
               0x08, 0x52, 0, 0, 0x08, 0x52, 0, 0, 0, 0, 0, 0};
  memcpy(fmt.data() + 8, &ts, 4);
  Pace({dueQpc ? dueQpc : QpcNow(), PORT_ASTRM, PAD_ASTRM, std::move(fmt)});
}

void Session::SendVideoFrame(const std::array<std::span<const uint8_t>, 5>& chunks, bool idr, uint32_t ts,
                             int64_t chunk0Qpc) {
  const int64_t slot = QpcFreq() * 1001 / 60000 / 6;  // 2.78 ms
  if (!chunk0Qpc) chunk0Qpc = QpcNow();
  const bool burst = OldMask() & 4;
  for (int c = 0; c < 5; ++c) SendVideoChunk(c, chunks[c], idr, ts, chunk0Qpc + (burst ? 0 : c * slot));
}

void Session::SendVideoChunk(int c, std::span<const uint8_t> chunk, bool idr, uint32_t ts, int64_t dueQpc) {
  if (NowMs() < blackoutUntilMs || NowMs() < videoCutNoSeqUntilMs_ || replaying_) return;
  const int64_t f = QpcFreq();
  const int64_t slot = f * 1001 / 60000 / 6;  // 2.78 ms
  const size_t maxPayload = VstrmPayload();
  const bool oldExt = OldMask() & 2, burst = OldMask() & 4;
  std::lock_guard l(videoMutex_);
  if (!dueQpc) dueQpc = QpcNow();
  // Packets never interleave between chunks or frames.
  dueQpc = std::max(dueQpc, videoTail_ + (burst ? 0 : f / 4000));
  if (c == 0) {
    // The console sets the "init" flag on its IDR frames.
    frameInit_ = oldExt ? !vstrmInit_ : idr;
    vstrmInit_ = true;
  }
  const uint8_t* data = chunk.data();
  size_t left = chunk.size();
  const int64_t n = (int64_t)std::max<size_t>(1, (left + maxPayload - 1) / maxPayload);
  // ~0.75 ms between packets like the console, tighter for big chunks so
  // each chunk stays within its slot.
  const int64_t gap = burst ? 0 : std::min<int64_t>(f * 3 / 4000, slot * 95 / 100 / n);
  bool first = true;
  int k = 0;
  do {
    size_t sz = std::min(left, maxPayload);
    bool last = sz == left;
    uint16_t seq = vstrmSeq_;
    vstrmSeq_ = (vstrmSeq_ + 1) % 1024;
    Bytes pkt(16 + sz, 0);
    pkt[0] = (uint8_t)(0xF0 | ((seq >> 8) & 3));  // magic F, type 0
    pkt[1] = (uint8_t)seq;
    pkt[2] = (uint8_t)((frameInit_ ? 0x80 : 0) | (c == 0 && first ? 0x40 : 0) | (last ? 0x20 : 0) |
                       (c == 4 && last ? 0x10 : 0) | 0x08 /* has timestamp */ | ((sz >> 8) & 7));
    pkt[3] = (uint8_t)sz;
    pkt[4] = (uint8_t)(ts >> 24);
    pkt[5] = (uint8_t)(ts >> 16);
    pkt[6] = (uint8_t)(ts >> 8);
    pkt[7] = (uint8_t)ts;
    int o = 8;
    if (oldExt) {
      pkt[o++] = 0x83;
      pkt[o++] = 0x85;
      pkt[o++] = 6;
      if (idr) pkt[o++] = 0x80;
      pkt[o++] = 0x82;
      pkt[o++] = 0x00;
    } else {
      // Extended header in the console's order: IDR, frame rate 59.94 Hz,
      // force decoding, 6 rows per chunk.
      if (idr) pkt[o++] = 0x80;
      pkt[o++] = 0x82;
      pkt[o++] = 0x00;
      const int ext = diagExt.load();  // diagnostics: 1 = no force-decode, 2 = unset force flag
      if (ext == 0) pkt[o++] = 0x83;
      else if (ext == 2) pkt[o++] = 0x84;
      pkt[o++] = 0x85;
      pkt[o++] = 6;
    }
    if (sz) memcpy(pkt.data() + 16, data, sz);
    videoTail_ = dueQpc + k * gap;
    Pace({videoTail_, PORT_VSTRM, PAD_VSTRM, std::move(pkt)});
    data += sz;
    left -= sz;
    first = false;
    ++k;
  } while (left);
}

void Session::NoteUplink(Uplink which) {
  const int64_t now = NowMs();
  const int64_t last = upLast_[which].exchange(now);
  if (!last) return;
  const int64_t gap = now - last;
  if (which == kUpInput) {
    if (gap > upInputMaxGap_) upInputMaxGap_ = gap;
    if (gap >= 150) Log(std::format("pad uplink: no input for {} ms", gap));
    return;
  }
  // (The mic and camera stop for good when switched off: a silence over 10 s is that.)
  if (gap < 200 || gap > 10000) return;
  const int64_t other = upLast_[which == kUpMic ? kUpCamera : kUpMic];
  Log(std::format("pad uplink: {} silent for {} ms (input meanwhile: longest gap {} ms; {} {})",
                  which == kUpMic ? "microphone" : "camera", gap, upInputMaxGap_.exchange(0),
                  which == kUpMic ? "camera last heard" : "microphone last heard",
                  other ? std::format("{} ms ago", now - other) : std::string("never")));
}

void Session::OnVstrm(const uint8_t* p, size_t n, uint64_t tsf) {
  // Camera from the pad: same vstrm framing. Reassemble one frame and hand the
  // concatenated payload over (decoding comes with the camera support).
  {
    static std::atomic<int> seen{0};
    if (seen++ < 3) {
      std::string h;
      for (size_t i = 0; i < std::min<size_t>(n, 24); ++i) h += std::format("{:02x} ", p[i]);
      Log(std::format("camera: packet {} bytes: {}", n, h));
    }
  }
  if (n < 16) return;
  NoteUplink(kUpCamera);
  uint16_t seq = (uint16_t)(((p[0] & 3) << 8) | p[1]);
  bool begin = p[2] & 0x40, end = p[2] & 0x10;
  size_t sz = ((size_t)(p[2] & 7) << 8) | p[3];
  if (16 + sz > n) return;
  bool idr = false;
  for (int i = 8; i < 16; ++i)
    if (p[i] == 0x80) idr = true;
  // Frames are put together from their packets by seq, whatever order they
  // come in (with aggregation a packet can come after the next ones: a frame
  // was counted lost when its last packet came before a middle one). A
  // packet still missing 60 ms after later ones came is lost: the frame is
  // dropped, and the next ones decode against a picture we don't have.
  bool lost = false;
  std::vector<std::pair<Bytes, bool>> out;
  {
    std::lock_guard l(videoMutex_);
    const int64_t now = NowMs();
    auto ahead = [](int from, int to) { return (to - from + 1024) % 1024; };  // distance from -> to
    if (begin) {
      camFrameTs = (uint32_t)p[4] << 24 | (uint32_t)p[5] << 16 | (uint32_t)p[6] << 8 | p[7];
      camFrameRxTsf = tsf;
      ++camFrames;
    }
    if (camHigh_ >= 0 && ahead(camHigh_, seq) >= 512) ++cameraPacketsLate;  // (behind the highest seen)
    else camHigh_ = seq;
    if (camPkts_.size() > 400) ResetCamera();
    camPkts_[seq] = {Bytes(p + 16, p + 16 + sz), begin, end, idr, now};
    if (camNext_ < 0 && begin) camNext_ = seq;
    while (camNext_ >= 0) {
      // The frame starting at camNext_, if all there.
      Bytes frame;
      int s = camNext_, last = -1;
      bool frameIdr = false;
      for (int k = 0; k < 64; ++k, s = (s + 1) % 1024) {
        auto it = camPkts_.find((uint16_t)s);
        if (it == camPkts_.end() || (k == 0 && !it->second.begin) || (k > 0 && it->second.begin)) break;
        if (k == 0) frameIdr = it->second.idr;
        frame.insert(frame.end(), it->second.data.begin(), it->second.data.end());
        if (it->second.end) {
          last = s;
          break;
        }
      }
      if (last >= 0) {
        for (int t = camNext_;; t = (t + 1) % 1024) {
          camPkts_.erase((uint16_t)t);
          if (t == last) break;
        }
        out.emplace_back(std::move(frame), frameIdr);
        camNext_ = (last + 1) % 1024;
        continue;
      }
      // Incomplete: wait, unless a packet came 60 ms ago and the hole is still
      // there. Then skip to the next frame's first packet.
      int64_t oldest = now;
      for (auto& [q, pk] : camPkts_) oldest = std::min(oldest, pk.at);
      if (now - oldest < 60) break;
      int best = -1, bestD = 1024;
      for (auto& [q, pk] : camPkts_) {
        const int d = ahead(camNext_, q);
        if (pk.begin && d > 0 && d < bestD) best = q, bestD = d;
      }
      if (best < 0) break;
      for (int t = camNext_; t != best; t = (t + 1) % 1024) camPkts_.erase((uint16_t)t);
      camNext_ = best;
      lost = true;
    }
  }
  if (onCameraFrame)
    for (auto& [f, i] : out) onCameraFrame(f, i);
  if (lost) {
    ++cameraFramesLost;
    if (onCameraFrameLost) onCameraFrameLost();
  }
}

}  // namespace drc
