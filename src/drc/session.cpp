// GamePad session: set-up, start / stop, watchdog, input packets.
#include "drc/session_internal.h"

namespace drc {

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
  ip_.BindUdp(PORT_INPUT, [this](net::Ipv4, uint16_t, const uint8_t* p, size_t n, uint64_t tsf) { OnInputPacket(p, n, tsf); });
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
  padClock.Reset();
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

void Session::OnInputPacket(const uint8_t* p, size_t n, uint64_t tsf) {
  {
    std::lock_guard l(inputRawMutex_);
    lastInputRaw_.assign(p, p + n);
  }
  NoteUplink(kUpInput);
  InputState s;
  if (!ParseInput(p, n, device_.touch, s)) return;
  if (tsf) {
    // (the report's receive time on our clock: the TSF less its offset now)
    LARGE_INTEGER q, fq;
    QueryPerformanceCounter(&q);
    QueryPerformanceFrequency(&fq);
    const double nowUs = (double)q.QuadPart * 1e6 / (double)fq.QuadPart;
    if (const uint64_t tsfNow = TsfAtQpc(q.QuadPart))
      padClock.Add(s.seq, tsf, (double)(int64_t)(tsf - tsfNow) + nowUs);
  }
  lastInputTick_ = NowMs();
  sticks.Apply(s, lastInputTick_);
  lastInput_ = s;
  if (onInput) onInput(s);
}

}  // namespace drc
