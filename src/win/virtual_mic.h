#pragma once
// GamePad microphone -> Windows, through VB-Audio Virtual Cable (installed by
// the user; Windows has no user-mode API for a virtual microphone): the pad's
// 16 kHz mono PCM is played into "CABLE Input", and apps record it from
// "CABLE Output".
// - The cable's two endpoints are enabled while the pad is connected and put
//   back as they were once it leaves (disabled again only if they were
//   disabled before; what to restore is kept on disk, so a crash still
//   restores it at the next start).
// - Whether an app records from "CABLE Output" (an active capture session)
//   is polled for the pad's mic indicator.
// All COM work runs on its own thread.
#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace win {

class VirtualMic {
 public:
  using Logger = std::function<void(const std::string&)>;
  // `stateFile`: where the endpoints' state to restore is kept.
  VirtualMic(std::filesystem::path stateFile, Logger log);
  ~VirtualMic();  // restores the endpoints

  // The pad is connected (cable on) or gone (cable back as it was).
  void SetPadPresent(bool present);
  // PCM from the pad, any thread.
  void Push(const int16_t* pcm, size_t samples, int rate);
  // Called (from the worker thread) when an app starts / stops recording.
  std::function<void(bool inUse)> onUsage;

  bool inUse() const { return inUse_; }
  bool cableFound() const { return found_; }

 private:
  void Run();
  void Log(const std::string& s) {
    if (log_) log_(s);
  }

  std::filesystem::path stateFile_;
  Logger log_;
  std::thread thread_;
  std::mutex mutex_;
  std::condition_variable cv_;
  bool stop_ = false;
  bool wantPresent_ = false;
  std::deque<int16_t> buf_;  // 16 kHz mono from the pad
  int rate_ = 16000;
  uint64_t pushed_ = 0, written_ = 0;  // (diagnostics, under mutex_)
  int peak_ = 0;
  std::atomic<bool> inUse_{false}, found_{false};
};

}  // namespace win
