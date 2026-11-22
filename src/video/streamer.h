#pragma once
// Feeds the GamePad screen: a paced 59.94 Hz thread that encodes the latest
// pushed frame and sends it through the session. Without a source it shows
// black. When the picture does not change the last (all-skip) P frame is
// re-sent as is, so a static screen costs no encoding at all.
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
  // Diagnostics: 0 = normal, 1 = answer every IDR request at once, 2 = IDR only.
  std::atomic<int> idrMode{0};
  // Timestamp shift vs. send time (µs). libdrc stamps a frame when it starts
  // encoding it and sends it one tick later, i.e. about one frame in the past.
  std::atomic<int> tsShiftUs{-16683};

  // Statistics: frames sent, frames actually encoded, last encode time (µs).
  std::atomic<uint64_t> sent{0}, encoded{0}, idrs{0}, idrsDropped{0};
  std::atomic<int64_t> lastEncodeUs{0}, maxEncodeUs{0};
  std::atomic<uint64_t> bytesSent{0}, maxFrameBytes{0}, maxChunkBytes{0};  // diagnostics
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
  std::atomic<bool> idr_{true};
  HANDLE timer_ = nullptr;

  std::mutex frameMutex_;
  std::vector<uint8_t> pending_;  // latest pushed frame, not yet encoded
  uint64_t pushed_ = 0;           // generation of pending_
};

}  // namespace video
