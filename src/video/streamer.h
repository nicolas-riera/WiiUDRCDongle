#pragma once
// Feeds the GamePad screen the way the Wii U console does
// (docs/console-stream.md): a 59.94 Hz thread takes the latest pushed frame at
// each tick, stamps it with the radio TSF of that tick, sends its video format
// packet 0.9 ms later, encodes it and has the session send its chunks from
// 3 ms after the tick (6 ms on the console), one every 2.78 ms. Without a source it shows black.
// Once a still picture is fully refined, the cached all-skip frame is sent
// without encoding.
#include "drc/session.h"
#include "video/h264_encoder.h"

#include <windows.h>

#include <atomic>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace video {

class Streamer {
 public:
  explicit Streamer(drc::Session& session);
  ~Streamer();

  void Start();  // GamePad connected
  void Stop();
  bool running() const { return thread_.joinable(); }

  // Thread-safe. `i420` must be kI420Size bytes.
  void PushFrame(std::vector<uint8_t> i420);
  void ShowBlack();
  void RequestIdr() { idr_ = true; }
  // Every frame an IDR from `fromMs` to `toMs` from now (the pad's camera
  // switching takes its decoder's reference picture at some moment in there).
  void IdrWindow(int fromMs, int toMs) {
    const int64_t now = GetTickCount64();
    idrFrom_ = now + fromMs;
    idrTo_ = now + toMs;
  }
  // No frame from `fromMs` to `toMs` from now, or until the pad asks for an
  // IDR: a camera switch restarts its decoder (it asks for an IDR 60-90 ms
  // after the command, with the console too, 2026-11-23 22:50); a frame
  // decoded meanwhile came out as garbage (a shifted band, coloured mush).
  // Without a frame it keeps showing the last one; the IDR follows at once.
  void HoldWindow(int fromMs, int toMs) {
    const int64_t now = GetTickCount64();
    holdFrom_ = now + fromMs;
    holdTo_ = now + toMs;
  }
  // Diagnostics: 0 = normal, 1 = answer every IDR request at once, 2 = IDR only.
  std::atomic<int> idrMode{0};
  // Diagnostics: shift added to the video timestamps (µs). 0 = capture time,
  // like the console.
  std::atomic<int> tsShiftUs{0};
  // Encoder diagnostics: entry QP of the last frame with changes, macroblocks
  // still being refined, totals of refined macroblocks and reused skip frames.
  std::atomic<int> lastQpEntry{0}, pendingMbs{0}, idrChunkBytes{0};
  std::atomic<uint64_t> streamResets{0};
  std::atomic<uint64_t> phaseSteps{0};  // send phase moves to bring a stuck pad back
  std::atomic<int> onTimeScalePct{100};
  std::atomic<int> rateScalePct{100};
  std::atomic<int32_t> maxTsErrUs{0};      // largest stamp error vs the TSF estimate (diagnostics)
  std::atomic<uint64_t> tsReanchors{0};   // stamp jumps (error > 5 ms)  // P budget left by the sustained rate cap
  std::atomic<int64_t> maxLagUs{0};  // worst video packet lag behind its due time (diagnostics)  // P budget kept so that frames leave within their period
  std::atomic<int> resetShiftUs{0};  // stamp offset chosen by the last stream reset
  const uint64_t createdMs_ = GetTickCount64();  // (with the dongle's session, as its access point starts)
  uint64_t lastKickMs_ = 0;  // last forced reconnection (kept across connections)
  std::atomic<uint64_t> padKicks{0};  // reconnections forced because the pad refused every frame  // stream restarted because the pad refused every frame
  std::atomic<uint64_t> refinedMbs{0}, skipFrames{0};
  std::atomic<uint64_t> congestionSkips{0};  // ticks without a frame because the radio was backed up
  std::atomic<int> linkScalePct{100};        // budget kept for the radio's current speed
  std::atomic<int> encSpeed{0}, loadScalePct{100};  // encoder effort / budget kept while the CPU is busy
  // Latency (diagnostics, reset by the reader): age of each new picture when
  // its tick takes it (push -> tick), and tick -> last chunk handed over.
  std::atomic<int64_t> ageSumUs{0}, ageMaxUs{0}, ageCount{0}, encSumUs{0};

  // Statistics: frames sent, frames actually encoded, last encode time (µs).
  std::atomic<uint64_t> sent{0}, encoded{0}, idrs{0}, idrsDropped{0};
  std::atomic<int64_t> lastEncodeUs{0}, maxEncodeUs{0}, maxSendUs{0};  // diagnostics
  // Diagnostics. bytesSent is cumulative; the max values are reset by the reader.
  std::atomic<uint64_t> bytesSent{0}, maxFrameBytes{0}, maxChunkBytes{0}, lastFrameBytes{0};
  std::function<void(int us)> onSlowEncode;  // streamer thread, diagnostics
  // Diagnostics: changing it recreates the encoder (next frame is an IDR).
  void SetTuning(const EncoderTuning& t, bool pir) {
    std::lock_guard l(frameMutex_);
    tuning_ = t;
    pir_ = pir;
    ++tuningGen_;
  }

 private:
  EncoderTuning tuning_;
  bool pir_ = true;
  uint64_t tuningGen_ = 0;
  void Run();

  drc::Session& session_;
  std::thread thread_;
  std::atomic<bool> stop_{false};
  std::atomic<int64_t> idrFrom_{0}, idrTo_{0}, holdFrom_{0}, holdTo_{0};
  std::atomic<bool> idr_{true};
  HANDLE timer_ = nullptr;

  std::mutex frameMutex_;
  std::vector<uint8_t> pending_;  // latest pushed frame, not yet encoded
  uint64_t pushed_ = 0;           // generation of pending_
  int64_t pushedQpc_ = 0;         // when pending_ was pushed
};

}  // namespace video
