#pragma once
// PC sound -> GamePad: WASAPI loopback capture of the default playback device,
// converted to 48 kHz stereo s16 and kept in a short buffer that the GamePad
// audio stream pulls from (its own clock: the buffer is trimmed / padded to
// stay around 30 ms). Can also mute the PC device while the pad plays.
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace win {

class AudioLoopback {
 public:
  using Logger = std::function<void(const std::string&)>;
  explicit AudioLoopback(Logger log) : log_(std::move(log)) {}
  // A PC device a previous run muted and never gave back: unmuted (at start).
  static void RestoreLeftMuted(Logger log);
  ~AudioLoopback() { Stop(); }

  void Start();
  void Stop();
  // The playback device captured: the first whose name contains `name`
  // ("CABLE Input": Second écran's sound), or the default one (empty). Takes
  // effect at the next Start.
  void SetDevice(std::wstring name) { device_ = std::move(name); }
  bool running() const { return thread_.joinable(); }
  // GamePad audio thread: adds `frames` stereo frames into `mix` (s16
  // saturating). False when nothing was added.
  bool MixInto(int16_t* mix, size_t frames);
  // Mutes / restores the default playback device (the pad plays instead).
  void MutePc(bool mute);

 private:
  void Run();
  void Log(const std::string& s) {
    if (log_) log_(s);
  }
  Logger log_;
  std::wstring device_;
  std::thread thread_;
  std::atomic<bool> stop_{false};
  std::mutex mutex_;
  std::deque<int16_t> buf_;  // interleaved stereo, 48 kHz
  bool primed_ = false;
  double readPos_ = 0;  // fractional read position (drift correction)
  // Mute state we applied (to restore the user's own setting).
  std::atomic<bool> wantMute_{false};
  bool muted_ = false, wasMuted_ = false;
};

}  // namespace win
