#pragma once
// Time left and charge read straight off the voltage.
//
// The user's six discharges to the shut-down (2026-11-26..29, 28 to 64 min)
// all show the same thing: once the inflation after a charge is gone (~8
// min), the pad's reading falls in a straight line to the cut-off, at a pace
// set by the load (0.55-0.66 units a minute at full brightness, 0.35 dim),
// and the cut-off reads higher under a light load (less sag). So the minutes
// left are the reading's distance to the cut-off over that pace, and the
// charge is that distance against a full charge's. Played back over those
// discharges (tests/battery_test --csv), each predicted from the others: the
// time left off by ~4 min on average, the percentage by ~3.5 points, where
// the charge filter (tracker.cpp) was off by 10-17 min and ~11 points.
//
// `rel` is the load against the pad at full brightness and nothing else
// (1), as the drain model weighs the features.
#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace app::battery {

class VoltTrack {
 public:
  struct Point {
    double minutesLeft;  // before the shut-down
    double raw;          // the reading
    double rel;          // the load then
  };

  double Cut(double rel) const { return cut_ + lighter_ * (1 - Clamp(rel)); }
  double PerMin(double rel) const { return slope_ * scale_ * Clamp(rel); }  // reading lost per minute
  double MinutesLeft(double raw, double rel) const;
  double Pct(double raw, double rel) const;  // 0..100
  double RawAt(double pct, double rel) const {  // (Pct's inverse)
    const double c = Cut(rel);
    return c + std::max(0.0, pct) / 100 * (full_ - c);
  }

  // This discharge as it goes (a reading every ~30 s, minutes since it
  // started): a pace far off what was learned (another battery, a new one
  // lasting hours) takes over the learned one. Within what the user's
  // discharges showed (0.7-1.6 times the learned pace over 15 min) the
  // learned one stays: following it made them worse (2.9 -> 3.4 min).
  void SessionStart();
  void Add(double minutes, double raw, double rel);
  double scale() const { return scale_; }

  // A discharge that ran to the shut-down, its points (a minute each) from
  // the unplugging on; `fromFull`: it started from a confirmed full charge.
  void Learn(const std::vector<Point>& pts, bool fromFull);

  bool Parse(const std::string& key, double v);
  std::string Serialize() const;
  int runs() const { return runs_; }

 private:
  static double Clamp(double rel) { return rel < 0.15 ? 0.15 : rel > 3 ? 3 : rel; }
  // Defaults: fitted on the user's discharges (a worn battery, ~42 min at
  // full brightness).
  double slope_ = 0.6;    // reading per minute at rel 1
  double cut_ = 141.0;    // reading at the cut-off at rel 1
  double lighter_ = 8;    // the cut-off reads this much higher at no load
  double full_ = 166;     // the reading a full charge starts from, once relaxed (extrapolated)
  int runs_ = 0;
  struct Seen {
    double t, raw, rel;
  };
  std::vector<Seen> seen_;  // this discharge, past its first minutes
  double scale_ = 1;        // its own pace against the learned one, when far off
};

}  // namespace app::battery
