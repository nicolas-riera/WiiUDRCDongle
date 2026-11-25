#pragma once
// What each state of the battery is worth, learned from the user's own
// discharges over the long term.
//
// A worn battery does not follow a fixed curve: how long it lasts at a level
// depends on what the pad is doing (a dim screen made a session last 66 min
// and more where bright ones lasted 38-44, 2026-11-24). Only hindsight tells
// the truth: once a discharge has run to the shut-down, the charge that was
// left at each of its minutes is the drain still to come from there (the
// drain model's rates for the load of each minute, scaled so that a
// discharge from a confirmed full charge adds up to it).
//
// Two things are learned from it:
//  - cells: the pad's level and the reading brought to the usual load (the
//    sag of a heavier load added back), by half raw unit: the charge left
//    there. Each micro-state of each level gets its own figure.
//  - edges: where each level starts, against the load at that moment (a
//    heavier load sags the voltage, so the pad drops a level with more charge
//    left): a line per level.
// Older discharges fade (the battery ages): each new one weighs as much as
// all those before it, times kKeep.
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "battery/drain_model.h"

namespace app::battery {

// A minute of a discharge, as the history file keeps it.
struct StatePoint {
  int64_t t = 0;
  int level = 0;
  double raw = 0;  // the reading (smoothed over a minute)
  Features x{};    // the load
};

class StateMap {
 public:
  // A discharge that ran to the shut-down (points in time order). endSoc: the
  // charge left when the pad cut off at its load; fromFull: it began at a
  // confirmed full charge (the drain then adds up to 100 - endSoc). usual and
  // the model give the usual load's rate and the sag. Returns the points
  // learned (0: too short or unusable).
  int Learn(const std::vector<StatePoint>& pts, double endSoc, bool fromFull, int64_t unplugT,
            const DrainModel& m, const Features& usual);

  // The charge left at that level and reading (brought to the usual load),
  // and its variance; false when that state was not seen enough.
  bool Cell(int level, double rawAtUsual, double* soc, double* var) const;
  // The charge left as the pad entered that level, at a load drawing `extra`
  // % per minute more than the usual one; false when not learned yet.
  bool Edge(int level, double extra, double* soc, double* var) const;

  int discharges() const { return discharges_; }
  // Persistence: key=value lines.
  std::string Serialize() const;
  bool Parse(const std::string& key, const std::string& value);

 private:
  struct Stat {  // weighted mean and spread
    double w = 0, mean = 0, m2 = 0;
    void Add(double v, double wt);
    void Scale(double k) { w *= k, m2 *= k; }
    double Var() const { return w > 0 ? m2 / w : 0; }
  };
  struct Line {  // weighted least squares of soc against extra drain
    double w = 0, x = 0, xx = 0, y = 0, xy = 0, yy = 0;
    void Add(double ex, double soc, double wt);
    void Scale(double k) { w *= k, x *= k, xx *= k, y *= k, xy *= k, yy *= k; }
  };
  static int Key(int level, double raw) { return level * 1000 + (int)(raw * 2 + 0.5); }

  std::map<int, Stat> cells_;
  Line edges_[7];
  int discharges_ = 0;
};

}  // namespace app::battery
