#include "drc/session.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <ctime>
#include <cmath>
#include <format>

namespace drc {

using namespace std::chrono_literals;

namespace {
constexpr uint16_t PORT_VSTRM = 50020, PORT_ASTRM = 50021, PORT_INPUT = 50022, PORT_CMD = 50023, PORT_MSG = 50010;
constexpr uint16_t PAD_VSTRM = 50120, PAD_ASTRM = 50121, PAD_CMD = 50123;
enum : uint16_t { CMD_QUERY = 0, CMD_QUERY_ACK = 1, CMD_REPLY = 2, CMD_REPLY_ACK = 3 };
enum : uint16_t { Q_GENERIC = 0, Q_UVCUAC = 1, Q_TIME = 2 };
constexpr int kCmdTimeoutMs = 1000, kCmdMaxRetries = 10;
// 288 frames = one packet every 6 ms at 48 kHz. libdrc uses 384 (8 ms), but
// that makes 1572-byte IP packets, beyond the Ethernet MTU the AIC firmware
// is built for: under continuous audio it wedged (USB TX timeouts until the
// dongle was unplugged).
constexpr size_t kAudioFrames = 288;
constexpr int kAudioPeriodMs = 6;
constexpr size_t kVstrmMaxPayload = 1400;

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
  // UVC/UAC defaults (libdrc): mic sampling rate 16 kHz, everything else off.
  uvc_[12] = 16000 >> 8;
  uvc_[13] = 16000 & 0xff;
  ip_.BindUdp(PORT_INPUT, [this](net::Ipv4, uint16_t, const uint8_t* p, size_t n, uint64_t) { OnInputPacket(p, n); });
  ip_.BindUdp(PORT_CMD, [this](net::Ipv4, uint16_t, const uint8_t* p, size_t n, uint64_t) {
    loop_.Post([this, b = Bytes(p, p + n)] { OnCmd(b.data(), b.size()); });
  });
  ip_.BindUdp(PORT_MSG, [this](net::Ipv4, uint16_t, const uint8_t* p, size_t n, uint64_t) {
    if (n == 4 && memcmp(p, "\1\0\0\0", 4) == 0) {
      ++idrRequests;
      loop_.Post([this] {
        if (onIdrRequest) onIdrRequest();
      });
    }
  });
  ip_.BindUdp(PORT_ASTRM, [this](net::Ipv4, uint16_t, const uint8_t* p, size_t n, uint64_t) { OnAstrm(p, n); });
  ip_.BindUdp(PORT_VSTRM, [this](net::Ipv4, uint16_t, const uint8_t* p, size_t n, uint64_t) { OnVstrm(p, n); });
}

Session::~Session() {
  Stop();
  CloseHandle(audioWake_);
}

void Session::Start(net::Ipv4 padIp) {
  padIp_ = padIp;
  active_ = true;
  vstrmInit_ = false;
  lastInputTick_ = NowMs();
  loop_.Post([this] {
    SendTime();
    FetchDeviceInfo();
    SendUvcUac();
    ArmWatchdog();
  });
  EnsureAudioThread();
}

void Session::Stop() {
  if (!active_.exchange(false)) return;
  audioStop_ = true;
  SetEvent(audioWake_);
  if (audioThread_.joinable()) audioThread_.join();
  audioStop_ = false;
  loop_.Post([this] {
    loop_.Cancel(uvcTimer_);
    loop_.Cancel(watchdog_);
    uvcTimer_ = watchdog_ = 0;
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
  ip_.SendUdp(padIp_, PORT_CMD, PAD_CMD, pkt.data(), pkt.size(), 5);
}

void Session::OnCmd(const uint8_t* p, size_t n) {
  if (n < 8) return;
  uint16_t type = (uint16_t)(p[0] | (p[1] << 8)), qtype = (uint16_t)(p[2] | (p[3] << 8));
  uint16_t size = (uint16_t)(p[4] | (p[5] << 8)), seq = (uint16_t)(p[6] | (p[7] << 8));
  if (type == CMD_REPLY) {  // always ack replies
    uint8_t ack[8] = {CMD_REPLY_ACK, 0, (uint8_t)qtype, (uint8_t)(qtype >> 8), 0, 0, (uint8_t)seq, (uint8_t)(seq >> 8)};
    ip_.SendUdp(padIp_, PORT_CMD, PAD_CMD, ack, sizeof(ack), 5);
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

void Session::Generic(uint8_t service, uint8_t method, const Bytes& payload, Reply cb) {
  Bytes g(12, 0);
  g[0] = 0x7e;
  g[1] = 0x01;
  g[3] = 0x08;  // final fragment
  g[5] = 0x40;  // query flag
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
  Query(Q_UVCUAC, Bytes(uvc_.begin(), uvc_.end()), nullptr);
  uvcTimer_ = loop_.After(1s, [this] { SendUvcUac(); });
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
    if (CrcOk(b + 0x103, 1)) d.region = b[0x103];
    if (CrcOk(b + 0x200, 1)) d.language = b[0x200];
    d.valid = true;
    device_ = d;
    Log(std::format("GamePad : EEPROM lue (UIC 0x{:08x}, région {}, langue {})", d.uicFirmware, d.region,
                    d.language));
    if (onDeviceInfo) onDeviceInfo(d);
  });
}

void Session::SetBrightness(int level) { Generic(5, 0x14, {(uint8_t)std::clamp(level, 1, 5)}); }
void Session::SetSensorBar(bool on) { Generic(5, 0x01, {(uint8_t)(on ? 1 : 0)}); }
void Session::PowerOff() { Generic(4, 0x01, {0x06}); }
void Session::SetMicrophone(bool on) {
  loop_.Post([this, on] { uvc_[4] = on ? 1 : 0; });
}
void Session::SetCamera(bool on) {
  loop_.Post([this, on] {
    uvc_[14] = on ? 1 : 0;
    uvc_[15] = on ? 1 : 0;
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

void Session::SetAudioActive(bool on) {
  audioActive_ = on;
  if (on) SetEvent(audioWake_);
}

void Session::PushAudio(const int16_t* stereo, size_t frames) {
  std::lock_guard l(audioMutex_);
  if (audio_.size() > 48000 * 2 / 5) audio_.erase(audio_.begin(), audio_.begin() + frames * 2);  // cap ~200 ms
  audio_.insert(audio_.end(), stereo, stereo + frames * 2);
}

void Session::EnsureAudioThread() {
  if (audioThread_.joinable() || !active_) return;
  // Audio to the pad is off until the GamePad stops rejecting the video
  // whenever astrm audio packets flow (under investigation). DRC_AUDIO=1
  // turns it on for tests.
  static const bool enabled = [] {
    char v[8] = {};
    return GetEnvironmentVariableA("DRC_AUDIO", v, sizeof(v)) && v[0] == '1';
  }();
  if (!enabled) return;
  audioThread_ = std::thread(&Session::AudioThread, this);
}

void Session::AudioThread() {
  SetThreadDescription(GetCurrentThread(), L"drc-audio");
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
  // Packets are paced on the sample count, not on a periodic timer: a 6 ms
  // Windows timer really fires ~2 % slower, which starved the pad (crackles)
  // while the timestamps, taken from the clock, ran ahead of the samples and
  // threw its A/V clock off (video rejected). The timer only wakes us up.
  HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
  LARGE_INTEGER due;
  due.QuadPart = -10000LL;  // 1 ms
  SetWaitableTimer(timer, &due, 1, nullptr, nullptr, FALSE);
  LARGE_INTEGER freq, t0;
  QueryPerformanceFrequency(&freq);
  QueryPerformanceCounter(&t0);
  constexpr uint32_t kPacketUs = (uint32_t)(kAudioFrames * 1000000 / 48000);  // 6000
  uint64_t sent = 0;
  std::vector<int16_t> pcm(kAudioFrames * 2);
  audioTsAnchored_ = false;
  static const bool tone = [] {
    char v[8] = {};
    return GetEnvironmentVariableA("DRC_TONE", v, sizeof(v)) && v[0] == '1';
  }();
  {
    char v[16] = {};
    if (GetEnvironmentVariableA("DRC_ATS", v, sizeof(v))) audioTsShift = atoi(v);
  }
  double ph = 0;
  while (!audioStop_ && active_) {
    WaitForSingleObject(timer, 100);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    uint64_t elapsedUs = (uint64_t)((now.QuadPart - t0.QuadPart) * 1000000 / freq.QuadPart);
    uint64_t dueCount = elapsedUs / kPacketUs + 1;
    if (dueCount > sent + 8) sent = dueCount - 1;  // stalled (>48 ms): don't burst
    while (sent < dueCount) {
      ++sent;
      bool vib = vibrate_, aud = audioActive_;
      {
        std::lock_guard l(audioMutex_);
        if (aud && audio_.size() >= pcm.size()) {
          std::copy(audio_.begin(), audio_.begin() + pcm.size(), pcm.begin());
          audio_.erase(audio_.begin(), audio_.begin() + pcm.size());
        } else {
          std::fill(pcm.begin(), pcm.end(), 0);
        }
      }
      if (tone) {  // diagnostics: DRC_TONE=1, continuous 440 Hz
        for (size_t i = 0; i < kAudioFrames; ++i) {
          int16_t v = (int16_t)(8000 * sin(ph));
          ph += 2 * 3.14159265358979 * 440 / 48000;
          pcm[2 * i] = pcm[2 * i + 1] = v;
        }
        ph = fmod(ph, 2 * 3.14159265358979);
      }
      uint8_t pkt[8 + kAudioFrames * 4];
      uint16_t seq = (uint16_t)(astrmSeq_++ & 0x3ff);
      // format 1 (PCM 48 kHz) <<5 | mono 0 | vibrate <<3 | type 0 (audio) | seq hi
      pkt[0] = (uint8_t)((1 << 5) | (vib ? 0x08 : 0) | ((seq >> 8) & 3));
      pkt[1] = (uint8_t)seq;
      uint16_t size = (uint16_t)(kAudioFrames * 4);
      pkt[2] = (uint8_t)(size >> 8);
      pkt[3] = (uint8_t)size;
      // Exact cadence (+6000 µs per packet) anchored on the radio TSF and
      // slewed slowly, like the video timestamps.
      int32_t atsShift = audioTsShift;
      uint32_t actual = (uint32_t)ap_.TsfNow() + (uint32_t)atsShift;
      int32_t err = (int32_t)(actual - audioTs_);
      if (!audioTsAnchored_ || err > 5000 || err < -5000) {
        audioTsAnchored_ = true;
        audioTs_ = actual;
      } else if (err > 200 || err < -200) {
        audioTs_ += err > 0 ? 20 : (uint32_t)-20;
      }
      uint32_t ts = atsShift == INT32_MIN ? 0 : audioTs_;
      audioTs_ += kPacketUs;
      memcpy(pkt + 4, &ts, 4);
      memcpy(pkt + 8, pcm.data(), size);
      // TID 5 like everything else: the console sends all its streams on it.
      ip_.SendUdp(padIp_, PORT_ASTRM, PAD_ASTRM, pkt, sizeof(pkt), 5);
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
    if (now - lastTsfLog_ > 2000) {
      lastTsfLog_ = now;
      uint32_t local = (uint32_t)ap_.TsfNow();
      Log(std::format("micro : horodatage pad {} / TSF local {} (écart {} µs)", padTs, local, (int32_t)(local - padTs)));
    }
  }
  uint16_t size = (uint16_t)((p[2] << 8) | p[3]);
  if (8 + (size_t)size > n) return;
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

void Session::SendVideoFrame(const std::array<std::span<const uint8_t>, 5>& chunks, bool idr, uint32_t ts) {
  std::lock_guard l(videoMutex_);
  // astrm video format packet first (libdrc).
  uint8_t fmt[8 + 24] = {0x04, 0, 0, 24, 0x00, 0x00, 0x10, 0x00};  // type=video format, ts header 0x00100000
  {
    // Shares the audio packets' sequence: libdrc leaves it at 0, which is fine
    // without audio, but with audio running the pad sees the sequence jump
    // back on every frame and rejects the video (and garbles the audio).
    // libdrc leaves it at 0 (default); DRC_VF_SEQSHARE=1 shares the audio's.
    static const bool share = [] {
      char v[8] = {};
      return GetEnvironmentVariableA("DRC_VF_SEQSHARE", v, sizeof(v)) && v[0] == '1';
    }();
    if (share) {
      uint16_t seq = (uint16_t)(astrmSeq_++ & 0x3ff);
      fmt[0] |= (uint8_t)((seq >> 8) & 3);
      fmt[1] = (uint8_t)seq;
    }
  }
  const uint8_t body[24] = {0, 0, 0, 0, 0x80, 0x3e, 0, 0, 0x80, 0x3e, 0, 0, 0x80, 0x3e, 0, 0, 0x80, 0x3e, 0, 0, 0, 0, 0, 0};
  memcpy(fmt + 8, body, 24);
  memcpy(fmt + 8, &ts, 4);
  ip_.SendUdp(padIp_, PORT_ASTRM, PAD_ASTRM, fmt, sizeof(fmt), 5);

  bool init = !vstrmInit_;
  vstrmInit_ = true;
  uint8_t pkt[16 + kVstrmMaxPayload];
  for (size_t c = 0; c < 5; ++c) {
    const uint8_t* data = chunks[c].data();
    size_t left = chunks[c].size();
    bool first = true;
    do {
      size_t sz = std::min(left, kVstrmMaxPayload);
      bool last = sz == left;
      uint16_t seq = vstrmSeq_;
      vstrmSeq_ = (vstrmSeq_ + 1) % 1024;
      memset(pkt, 0, 16);
      pkt[0] = (uint8_t)(0xF0 | ((seq >> 8) & 3));  // magic F, type 0
      pkt[1] = (uint8_t)seq;
      pkt[2] = (uint8_t)((init ? 0x80 : 0) | (c == 0 && first ? 0x40 : 0) | (last ? 0x20 : 0) |
                         (c == 4 && last ? 0x10 : 0) | 0x08 /* has timestamp */ | ((sz >> 8) & 7));
      pkt[3] = (uint8_t)sz;
      pkt[4] = (uint8_t)(ts >> 24);
      pkt[5] = (uint8_t)(ts >> 16);
      pkt[6] = (uint8_t)(ts >> 8);
      pkt[7] = (uint8_t)ts;
      int o = 8;
      pkt[o++] = 0x83;  // force decoding
      pkt[o++] = 0x85;  // MB rows per chunk
      pkt[o++] = 6;
      if (idr) pkt[o++] = 0x80;
      pkt[o++] = 0x82;  // frame rate: 59.94 Hz
      pkt[o++] = 0x00;
      memcpy(pkt + 16, data, sz);
      ip_.SendUdp(padIp_, PORT_VSTRM, PAD_VSTRM, pkt, 16 + sz, 5);
      data += sz;
      left -= sz;
      first = false;
    } while (left);
  }
}

void Session::OnVstrm(const uint8_t* p, size_t n) {
  // Camera from the pad: same vstrm framing. Reassemble one frame and hand the
  // concatenated payload over (decoding comes with the camera support).
  if (n < 16) return;
  uint16_t seq = (uint16_t)(((p[0] & 3) << 8) | p[1]);
  bool begin = p[2] & 0x40, end = p[2] & 0x10;
  size_t sz = ((size_t)(p[2] & 7) << 8) | p[3];
  if (16 + sz > n) return;
  bool idr = false;
  for (int i = 8; i < 16; ++i)
    if (p[i] == 0x80) idr = true;
  std::lock_guard l(videoMutex_);
  if (begin) {
    camPackets_.clear();
    camFirst_ = seq;
  }
  if (camFirst_ < 0) return;
  camPackets_[seq] = Bytes(p + 16, p + 16 + sz);
  if (!end) return;
  Bytes frame;
  for (int s = camFirst_;; s = (s + 1) % 1024) {
    auto it = camPackets_.find((uint16_t)s);
    if (it == camPackets_.end()) {
      camFirst_ = -1;
      return;  // incomplete
    }
    frame.insert(frame.end(), it->second.begin(), it->second.end());
    if (s == seq) break;
  }
  camFirst_ = -1;
  if (onCameraFrame) onCameraFrame(frame, idr);
}

}  // namespace drc
