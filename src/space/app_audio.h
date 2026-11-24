#pragma once
// The Second espace's sound on the GamePad: each program started for the pad
// (and what it starts) is captured on its own (Windows' process loopback,
// float), brought back up from the -100 dB its session plays at on the PC
// (AppVolume) and mixed for the pad.
#include <windows.h>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "space/app_volume.h"
#include "win/pcm_fifo.h"

namespace space {

class AppAudio {
 public:
  using Logger = std::function<void(const std::string&)>;
  explicit AppAudio(Logger log);
  ~AppAudio() { Stop(); }
  // Captures ended, the programs' volumes on the PC put back (MixInto adds
  // nothing after).
  void Stop();

  // The programs started for the pad (all of them: each captured with what
  // it starts, the ones started by another of them through it).
  void SetPrograms(const std::set<DWORD>& pids);
  // GamePad audio thread: adds their sound into `mix` (stereo s16).
  bool MixInto(int16_t* mix, size_t frames);

 private:
  struct Capture;
  void Run();
  void Log(const std::string& s) {
    if (log_) log_(s);
  }
  Logger log_;
  AppVolume volume_;
  std::mutex mutex_;
  std::set<DWORD> wanted_;  // roots: the programs whose parent is not one of them
  std::vector<std::shared_ptr<Capture>> captures_;
  std::atomic<bool> stop_{false};
  HANDLE wake_ = nullptr;
  std::thread thread_;
};

}  // namespace space
