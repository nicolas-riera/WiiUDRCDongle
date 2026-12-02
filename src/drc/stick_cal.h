#pragma once
// Stick calibration, learned from the pad's own readings.
//
// The pad's EEPROM holds no stick calibration, and each stick rests away
// from the nominal 2050: the user's right stick at 1994 / 1942 (console
// captures, 2026-11-22), about a tenth of its travel low, so it leaned down
// and could not reach the top. Per axis, the centre is learned where the
// stick rests (perfectly still: the reading moves by a unit or two), and
// the travel each way from the furthest it went. Kept in a file across runs.
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>

#include "drc/input.h"

namespace drc {

class StickCalibration {
 public:
  using Logger = std::function<void(const std::string&)>;
  StickCalibration();
  ~StickCalibration();  // saves what is not saved yet

  // Loads what was learned before; saves there as it learns.
  void SetFile(std::filesystem::path file, Logger log);
  // Sets lx, ly, rx, ry from the raw readings, learning from them.
  // (One thread: the radio's.)
  void Apply(InputState& s, int64_t nowMs);

  // Calibrated by hand (the pad's joystick test): the rest point, the
  // furthest each way (raw units: x left, x right, y down, y up), and how
  // far a push along the edge reaches in 16 directions (from the right,
  // counter-clockwise) against those. Taken at the next reading (any thread).
  struct Manual {
    int stick = 0;  // 0 left, 1 right
    double center[2] = {};
    double travel[4] = {};
    float gate[16] = {};
  };
  void SetManual(const Manual& m);
  // Back to what was learned before the stick was calibrated by hand.
  void ResetManual(int stick);
  bool HasManual(int stick) const { return hasManual_[stick & 1]; }

  std::string Serialize() const;
  void Parse(const std::string& text);

 private:
  struct Axis {
    double center = 2050;
    double lo = 0, hi = 0;  // travel down / up from the centre (raw units)
    bool known = false;     // the centre was learned
    int winMin = 0, winMax = 0, winN = 0;
    double winSum = 0;
    int prev[2] = {-1, -1};  // the last two readings (the travel wants three alike)
  };
  struct Still {
    int64_t since = 0;  // the stick still, at the same place, since
    double at[2] = {0, 0};
  };

  static double Travel(const Axis& a, double d);
  void Learn(int stick, int64_t nowMs);
  void Save(int64_t nowMs);

  Axis axes_[4];
  Still still_[2];
  // Per stick: the edge's reach in 16 directions (1: round, as far as straight
  // ahead), the push scaled by it so that the edge is full everywhere.
  float gate_[2][16];
  float Gate(int stick, double angle) const;
  std::mutex manualMutex_;
  bool manualPending_ = false, resetPending_[2] = {};
  Manual manual_;
  // Calibrated by hand: what had been learned before (Reset goes back to it).
  std::atomic<bool> hasManual_[2] = {false, false};
  struct Learned {
    double center = 0, lo = 0, hi = 0;
    bool known = false;
  } before_[4];
  void TakeManual();
  std::filesystem::path file_;
  Logger log_;
  bool dirty_ = false;
  int64_t savedMs_ = 0;
};

}  // namespace drc
