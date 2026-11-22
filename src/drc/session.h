#pragma once
// One connected GamePad: all its UDP services (input, cmd, msg, astrm, vstrm).
// Ports (console side / pad side): vstrm 50020/50120, astrm 50021/50121,
// input 50022, cmd 50023/50123, msg 50010 (pad -> console).
#include "core/event_loop.h"
#include "drc/input.h"
#include "net/ip.h"

#include <windows.h>

#include <array>
#include <atomic>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace drc {

struct DeviceInfo {
  bool valid = false;
  TouchCalibration touch;
  int16_t accel0g[3]{}, accel1g[3]{};
  int32_t gyroZero[3]{}, gyroRot[3]{};
  uint8_t volumeMin = 0, volumeMax = 0;
  uint8_t region = 0, language = 0;
  uint32_t uicFirmware = 0;
};

class Session {
 public:
  using Logger = std::function<void(const std::string&)>;
  using Bytes = std::vector<uint8_t>;
  using Reply = std::function<void(bool ok, const Bytes& payload)>;

  Session(net::IpStack& ip, net::AccessPoint& ap, core::EventLoop& loop, Logger log);
  ~Session();

  void Start(net::Ipv4 padIp);
  void Stop();
  bool active() const { return active_; }

  // ---- events (input/mic/camera: radio RX thread; others: loop thread)
  std::function<void(const InputState&)> onInput;
  std::function<void()> onIdrRequest;
  std::function<void(const int16_t* pcm, size_t samples, int rate, bool mono)> onMic;
  std::function<void(const Bytes& annexB, bool idr)> onCameraFrame;
  std::function<void(const DeviceInfo&)> onDeviceInfo;
  std::function<void()> onTimeout;  // no input for a while

  // ---- commands
  void Generic(uint8_t service, uint8_t method, const Bytes& payload, Reply cb = nullptr);
  void SetBrightness(int level);         // 1..5
  void SetSensorBar(bool on);
  void PowerOff();
  void SetMicrophone(bool on);           // via UVC/UAC state
  void SetCamera(bool on);
  void SetVibration(bool on);            // through the astrm vibrate flag
  void SetTvRemoteIds(const std::array<uint8_t, 5>& id1, const std::array<uint8_t, 5>& id2);
  void IrCommand(const Bytes& payload, Reply cb);     // IRCOM (service 5, method 0x11)
  void NfcCommand(const Bytes& payload, Reply cb);    // ICTAG (service 5, method 0x10)

  // ---- media out
  // Interleaved stereo s16 at 48 kHz. Paced internally (384 frames / 8 ms).
  void PushAudio(const int16_t* stereo, size_t frames);
  void SetAudioActive(bool on);
  // One encoded frame: 5 chunks of CABAC slice data (no NAL/slice header).
  // `ts`: presentation timestamp (TSF µs, low 32 bits), regular from frame to
  // frame: the pad paces its display on it.
  void SendVideoFrame(const std::array<std::span<const uint8_t>, 5>& chunks, bool idr, uint32_t ts);

  uint64_t TsfAtQpc(int64_t qpc) const;  // radio TSF estimate (µs)
  const DeviceInfo& device() const { return device_; }
  std::atomic<uint64_t> idrRequests{0}, audioPackets{0};  // diagnostics
  // Diagnostics: shift added to audio timestamps (µs); INT32_MIN = send 0.
  std::atomic<int32_t> audioTsShift{0};
  const InputState& lastInput() const { return lastInput_; }

 private:
  struct CmdState {
    uint16_t queryType;
    Bytes payload;
    Reply cb;
    int retries = 0;
    int state = 1;  // expected next packet type: 1 = query ack, 2 = reply
    core::EventLoop::TimerId timer = 0;
  };

  void Query(uint16_t type, const Bytes& payload, Reply cb);
  void SendCmd(uint16_t seq);
  void OnCmd(const uint8_t* p, size_t n);
  void OnInputPacket(const uint8_t* p, size_t n);
  void OnAstrm(const uint8_t* p, size_t n);
  void OnVstrm(const uint8_t* p, size_t n);
  void SendUvcUac();
  void SendTime();
  void FetchDeviceInfo();
  void ArmWatchdog();
  void AudioThread();
  void EnsureAudioThread();
  void Log(const std::string& s) {
    if (log_) log_(s);
  }

  net::IpStack& ip_;
  net::AccessPoint& ap_;
  core::EventLoop& loop_;
  Logger log_;
  std::atomic<bool> active_{false};
  net::Ipv4 padIp_ = 0;

  // cmd
  std::mutex cmdMutex_;
  std::map<uint16_t, CmdState> cmds_;
  uint16_t cmdSeq_ = 0;
  core::EventLoop::TimerId uvcTimer_ = 0;
  std::array<uint8_t, 48> uvc_{};

  // input
  DeviceInfo device_;
  InputState lastInput_;
  std::atomic<int64_t> lastInputTick_{0};
  core::EventLoop::TimerId watchdog_ = 0;

  // audio out
  std::mutex audioMutex_;
  std::deque<int16_t> audio_;
  std::atomic<bool> audioActive_{false}, vibrate_{false}, audioStop_{false};
  std::thread audioThread_;
  HANDLE audioWake_ = nullptr;  // auto-reset: audio or vibration enabled / stop
  // One sequence counter for every astrm packet we send, audio and video
  // format alike (the pad tracks it across both).
  std::atomic<uint32_t> astrmSeq_{0};
  uint32_t audioTs_ = 0;  // audio thread only
  bool audioTsAnchored_ = false;
  int64_t lastTsfLog_ = 0;

  // video out / camera in
  std::mutex videoMutex_;
  uint16_t vstrmSeq_ = 0;
  bool vstrmInit_ = false;
  std::map<uint16_t, Bytes> camPackets_;
  int camFirst_ = -1;
  uint8_t camFrameNum_ = 0;
};

}  // namespace drc
