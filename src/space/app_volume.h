#pragma once
// The PC side of the Second espace's sound: its programs' audio sessions are
// turned down to -100 dB (not muted: a muted session is silent for the
// process loopback too, while a session's volume is applied in float, so the
// pad gets it back exactly, see AppAudio). Windows keeps a program's session
// volume from run to run: the volume each had is put back when it leaves the
// pad, and noted in the registry until then (a run that ended without
// putting it back puts it back when the program's session is seen again).
#include <windows.h>

#include <atomic>
#include <cstdlib>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>

namespace space {

class AppVolume {
 public:
  using Logger = std::function<void(const std::string&)>;
  // -100 dB; DRC_APP_LOW=<gain> (diagnostics) another level (1: the PC plays
  // them as they are).
  static float Low() {
    static const float v = [] {
      char s[32] = {};
      const float f = GetEnvironmentVariableA("DRC_APP_LOW", s, sizeof s) ? (float)atof(s) : 0.f;
      return f > 0 && f <= 1 ? f : 1e-5f;
    }();
    return v;
  }
  explicit AppVolume(Logger log);
  ~AppVolume() { Stop(); }
  void Stop();  // every session put back (once)

  // The programs playing for the pad: their sessions turned down, and those of
  // every process they started (the capture takes their process tree: a
  // browser's audio process, started when it first plays).
  void SetPrograms(const std::set<DWORD>& pids);
  // Every session of theirs is down (their capture can be brought back up):
  // false from the moment a program opens a new session until it is.
  bool Confirmed() const { return confirmed_; }
  void SessionCreated();  // (notification: a new session somewhere)

 private:
  void Run();
  void Pass(bool finalPass);
  void Log(const std::string& s) {
    if (log_) log_(s);
  }
  Logger log_;
  std::mutex mutex_;
  std::set<DWORD> pids_;
  std::map<std::wstring, float> lowered_;  // session identifier -> volume it had (the registry's copy)
  std::atomic<bool> stop_{false};
  std::atomic<bool> confirmed_{false};
  std::atomic<bool> dirty_{true};  // a session appeared since the last pass
  HANDLE wake_ = nullptr;
  std::thread thread_;
};

}  // namespace space
