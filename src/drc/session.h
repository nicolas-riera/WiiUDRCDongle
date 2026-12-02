#pragma once
// One connected GamePad: all its UDP services (input, cmd, msg, astrm, vstrm).
// Ports (console side / pad side): vstrm 50020/50120, astrm 50021/50121,
// input 50022, cmd 50023/50123, msg 50010 (pad -> console).
#include "core/event_loop.h"
#include "drc/input.h"
#include "drc/pad_clock.h"
#include "drc/stick_cal.h"
#include "net/ip.h"

#include <windows.h>

#include <array>
#include <atomic>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <span>
#include <format>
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
  // Wake on WLAN: the key and console address the pad uses for the wake
  // frame (see docs/console-wake-frame.md), valid if their CRCs are.
  bool wowlValid = false;
  std::array<uint8_t, 16> wowlKey{};
  std::array<uint8_t, 6> wowlMac{};
  uint8_t wowlSetting = 0, lastChannel = 0;
  std::vector<uint8_t> eeprom;  // the first 768 bytes, as read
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
  // Learned from the readings (set its file before Start).
  StickCalibration sticks;
  std::function<void()> onIdrRequest;
  std::function<void(const int16_t* pcm, size_t samples, int rate, bool mono)> onMic;
  std::function<void(const Bytes& annexB, bool idr)> onCameraFrame;
  std::function<void()> onCameraFrameLost;  // (radio RX thread)
  std::function<void(const DeviceInfo&)> onDeviceInfo;
  std::function<void()> onTimeout;  // no input for a while

  // ---- commands
  void Generic(uint8_t service, uint8_t method, const Bytes& payload, Reply cb = nullptr, uint8_t flags = 0x40);
  void SetBrightness(int level);         // 1..5
  void SetSensorBar(bool on);
  void PowerOff();
  // Screen off at the firmware level (the pad blanks its LCD, the POWER LED
  // blinks blue) and back on: service 5 methods 0x08 (video) and 0x0a
  // (sound), payload 0 off / 1 on, as the HOME Menu does (libdrc notes).
  void SetDisplay(bool on, Reply cb = nullptr);
  void SetMicrophone(bool on);           // via UVC/UAC state
  void SetCamera(bool on);
  void DiagUvc(int index, int value);   // diagnostics: one byte of the UVC/UAC state
  void SetVibration(bool on);            // through the astrm vibrate flag
  void SetTvRemoteIds(const std::array<uint8_t, 5>& id1, const std::array<uint8_t, 5>& id2);
  void IrCommand(const Bytes& payload, Reply cb);     // IRCOM (service 5, method 0x11)
  void NfcCommand(const Bytes& payload, Reply cb);    // ICTAG (service 5, method 0x10)

  // ---- media out
  // Audio: the stream runs continuously while connected and pulls each
  // packet's samples (interleaved stereo s16, 48 kHz) from `source` right
  // when it builds the packet, so sounds start on the next packet (~6 ms)
  // and nothing queues up. `source` runs on the audio thread and returns
  // false when silent (out left untouched).
  using AudioSource = std::function<bool(int16_t* stereo, size_t frames)>;
  void SetAudioSource(AudioSource source);
  // One encoded frame: 5 chunks of CABAC slice data (no NAL/slice header).
  // `ts`: presentation timestamp (TSF µs, low 32 bits), regular from frame to
  // frame: the pad paces its display on it.
  // Queued on the video pacer and sent like the console does: chunk i starts
  // at `chunk0Qpc` + i * 2.78 ms (a sixth of a frame period), its packets
  // spread over that slot, never in a burst. 0 = now.
  void SendVideoFrame(const std::array<std::span<const uint8_t>, 5>& chunks, bool idr, uint32_t ts,
                      int64_t chunk0Qpc = 0);
  // The astrm "video format" packet for the frame stamped `ts` (the console
  // sends it ~0.9 ms after that frame's capture time, before its data).
  void SendVideoFormat(uint32_t ts, int64_t dueQpc = 0);
  // One chunk (0-4, in order) of the frame stamped `ts`, its first packet due
  // at `dueQpc` (0 = now), the next ones spread over a 2.78 ms slot.
  void SendVideoChunk(int chunk, std::span<const uint8_t> data, bool idr, uint32_t ts, int64_t dueQpc);
  // Due time (QPC) of the last video packet queued: the next frame cannot
  // start before it.
  // Diagnostics: DRC_OLD bit mask, back to the 79072ca transport piece by
  // piece: 1 old video format packet, 2 old extended header order and init
  // flag on the first frame only, 4 no pacing (burst), 8 old timing (sent one
  // tick after encoding, stamped with the TSF of the tick it was encoded in),
  // 16 audio stamped with the current TSF instead of 9.8 ms earlier.
  static int OldMask();
  // Diagnostics: sends a recorded console video stream (tools/drc_replay_prep.py)
  // instead of ours, re-stamped on our TSF and re-cut to our packet size.
  void StartReplay(const std::string& path, int leadUs = -6000);
  bool replaying() const { return replaying_; }
  int64_t VideoTailQpc() {
    std::lock_guard l(videoMutex_);
    return videoTail_;
  }

  uint64_t TsfAtQpc(int64_t qpc) const;  // radio TSF estimate (µs)
  const DeviceInfo& device() const { return device_; }
  std::atomic<uint64_t> idrRequests{0}, audioPackets{0};  // diagnostics
  std::atomic<uint64_t> cameraFramesLost{0}, cameraPacketsLate{0};  // camera frames with a packet missing
  // The pad's camera frames (diagnostics: its clock vs ours): the capture
  // stamp of the last one (pad TSF, low 32 bits), its receive TSF, a count.
  std::atomic<uint32_t> camFrameTs{0};
  std::atomic<uint64_t> camFrameRxTsf{0}, camFrames{0};
  PadClock padClock;  // the pad's clock (its input reports)
  std::atomic<uint64_t> lastIdrReqTsf{0};  // receive TSF of the last IDR request (sent at the pad's vsync)
  // Diagnostics: shift added to audio timestamps (µs); INT32_MIN = send 0.
  std::atomic<int32_t> audioTsShift{0};
  std::atomic<int32_t> audioClockPpm{0};
  std::atomic<uint64_t> audioSoundPackets{0};  // diagnostics: packets carrying sound
  std::atomic<int> audioPeak{0};
  // Battery load: what was sent to the pad, in microseconds (they only grow).
  std::atomic<uint64_t> vibrationUs{0};  // the motor asked to run
  std::atomic<uint64_t> speakerUs{0};    // sound, weighted by its loudness (RMS / full scale)
  // Diagnostics: nothing goes out (video, audio) until this tick (ms), like a radio stall.
  std::atomic<int64_t> blackoutUntilMs{0};
  std::atomic<int64_t> videoCutUntilMs{0};  // diagnostics: video packets dropped until then
  bool DiagCutting() const;  // a diagnostics cut drops video packets now
  void DiagCut(int ms, bool videoOnly, int mode = 0);
  void DiagResetVideo() {  // diagnostics: vstrm sequence back to 0, next frame flagged init
    std::lock_guard l(videoMutex_);
    vstrmSeq_ = 0;
    vstrmInit_ = false;
  }
  std::atomic<int> cutState_{0};
  std::atomic<int> diagExt{0};
  std::atomic<int64_t> videoCutNoSeqUntilMs_{0};
  int64_t cutMs_ = 0, cutEndMs_ = 0;
  // Diagnostics: a generic command ("svc meth hexpayload [flags]").
  void DiagCommand(const std::string& line);
  // Diagnostics: logs the raw bytes of the last input report.
  void DiagLogInput() {
    std::string h;
    {
      std::lock_guard l(inputRawMutex_);
      for (size_t i = 0; i < lastInputRaw_.size(); ++i) h += std::format("{:02x}{}", lastInputRaw_[i], i % 16 == 15 ? " | " : " ");
    }
    Log("diagnostics: input " + h);
  }
  std::mutex inputRawMutex_;
  Bytes lastInputRaw_;               // diagnostics: max |sample| sent (reset by the reader)  // diagnostics: PC clock vs TSF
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
  void OnInputPacket(const uint8_t* p, size_t n, uint64_t tsf);
  void OnAstrm(const uint8_t* p, size_t n);
  void OnVstrm(const uint8_t* p, size_t n, uint64_t tsf);
  void SendUvcUac();
  void SendTime();
  void FetchDeviceInfo();
  void ArmWatchdog();
  void AudioThread();
  void EnsureAudioThread();
  struct PacedPacket {
    int64_t due;  // QPC
    uint16_t srcPort, dstPort;
    Bytes data;
  };
  void Pace(PacedPacket p);
  void PacerThread();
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
  core::EventLoop::TimerId beatTimer_ = 0;
  uint16_t beatSeq_ = 0;
  void SendBeat();
  std::array<uint8_t, 48> uvc_{};

  // input
  DeviceInfo device_;
  InputState lastInput_;
  std::atomic<int64_t> lastInputTick_{0};
  core::EventLoop::TimerId watchdog_ = 0;

  // audio out
  std::mutex audioMutex_;
  AudioSource audioSource_;
  std::atomic<bool> vibrate_{false}, audioStop_{false};
  std::thread audioThread_;
  HANDLE audioWake_ = nullptr;  // auto-reset: audio or vibration enabled / stop
  // One sequence counter for every astrm packet we send, audio and video
  // format alike (the pad tracks it across both).
  std::atomic<uint32_t> astrmSeq_{0};
  int64_t lastTsfLog_ = 0;

  // video out / camera in
  std::mutex videoMutex_;
  uint16_t vstrmSeq_ = 0;
public:
  // Video sequence numbers and first-frame state back to a fresh stream.
  // Also moves the video to the other TID of the video access category
  // (5 <-> 4): if the pad's block-ack reorder window on the old TID is stuck
  // waiting for a frame our firmware gave up on, a fresh TID starts clean.
  void ResetVideoStream() {
    std::lock_guard l(videoMutex_);
    vstrmSeq_ = 0;
    vstrmInit_ = false;
    videoTid_ = videoTid_ == 5 ? 4 : 5;
  }
  int VideoTid() const { return videoTid_; }
  // Video sequence numbers from 0 again; the next IDR carries the init flag.
  void RestartVideoSequence() {
    std::lock_guard l(videoMutex_);
    vstrmSeq_ = 0;
    vstrmInit_ = false;
  }
  void SetVideoTid(int t) { videoTid_ = t; }
  // Last resort when the pad refuses every frame: make it reconnect.
  void KickPad() { ap_.KickStations(); }
  void LogLine(const std::string& s) { Log(s); }
  int TxInFlight() const { return ap_.TxInFlight(); }
  int TxDelayUs() const { return ap_.TxDelayUs(); }
  bool LinkAggregating() const { return ap_.Aggregating(); }
  int StationRssi() const { return ap_.StationRssi(); }
  void NoteVideoStall() {
    uint64_t n = ap_.DataSinceKey();
    Log(std::format("video: pad refuses frames, {} data frames (0x{:x}) sent to it since its key", n, n));
  }
  // Largest delay of a video packet behind its due time since last read (us).
  std::atomic<int64_t> maxVideoLagUs{0};
  // Writes the last ~6 s of stream traffic (video, video format, audio sent;
  // IDR requests received) as a raw-IP pcap in %APPDATA%/WiiUDRCDongle for
  // tools/drc_analyze.py. Returns the path ("" if nothing was written).
  std::string DumpRecent(const char* tag);
private:
  bool vstrmInit_ = false, frameInit_ = false;
  std::atomic<int> videoTid_{5};
  // flight recorder (DumpRecent)
  struct RecPkt {
    int64_t qpc;
    uint16_t sp, dp;
    Bytes data;
  };
  std::mutex recMutex_;
  std::deque<RecPkt> rec_;
  int dumps_ = 0;
  void Record(uint16_t sp, uint16_t dp, const uint8_t* p, size_t n);
  // video pacer: packets sorted by due time
  std::mutex pacerMutex_;
  std::deque<PacedPacket> paced_;
  std::thread pacerThread_;
  HANDLE pacerWake_ = nullptr;
  std::atomic<bool> pacerStop_{false};
  int64_t videoTail_ = 0;  // due time (QPC) of the last vstrm packet queued
  std::atomic<bool> replaying_{false};
  std::thread replayThread_;
  // Camera reassembly, tolerant of packets arriving out of order.
  struct CamPkt {
    Bytes data;
    bool begin, end, idr;
    int64_t at;  // NowMs on arrival
  };
  std::map<uint16_t, CamPkt> camPkts_;
  int camNext_ = -1, camHigh_ = -1;  // seq of the next frame's first packet; highest seq seen
  void ResetCamera() { camPkts_.clear(), camNext_ = camHigh_ = -1; }
  uint8_t camFrameNum_ = 0;
  // Diagnostics: silences in what the pad sends (input, mic, camera), logged
  // when they end, to tell a radio drop (all three) from the pad pausing its
  // microphone and camera (input going on).
  enum Uplink { kUpInput, kUpMic, kUpCamera, kUpCount };
  void NoteUplink(Uplink which);
  std::atomic<int64_t> upLast_[kUpCount] = {};
  std::atomic<int64_t> upInputMaxGap_{0};  // longest input gap since the last mic / camera silence ended
};

}  // namespace drc
