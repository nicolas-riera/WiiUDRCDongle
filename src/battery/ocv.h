#pragma once
// The GamePad battery's voltage curve: the raw byte the pad reports (about 40
// x the cell voltage) against the state of charge, at the user's usual load
// and once relaxed (not just off the charger). A heavier load reads lower,
// a lighter one higher (the sag, see drain_model.h).
//
// The curve is learned, pad by pad. It starts as the user's own pad
// discharging from full to shut-down in duplication (2026-11-24: 39 min,
// level 5 at raw 154 with 46 % of the time left, level 4 at 148 with 15 %,
// level 3 at 145 with 7 %, level 2 at 144 with 3 %, cut-off on a dip to 141).
// A worn cell is far from the textbook S: nearly linear, flatter at the top.
// Each discharge followed from a confirmed full charge to the pad shutting
// down teaches it again: the true charge along the way is the share of the
// session's drain still to come. Each shut-down teaches its bottom.
#include <array>
#include <string>
#include <utility>
#include <vector>

namespace app::battery {

class OcvCurve {
 public:
  static constexpr int kKnots = 11;
  static constexpr double kSoc[kKnots] = {0, 3, 8, 15, 23, 36, 49, 62, 74, 87, 100};

  OcvCurve();

  double Raw(double soc) const;    // reading at a state of charge
  double Slope(double soc) const;  // raw units per %, smoothed over +-3 %
  double Soc(double raw) const;    // state of charge at a reading
  double empty() const { return raw_[0]; }
  double full() const { return raw_[kKnots - 1]; }

  // The pad shut down at this reading (its usual load): "0 %".
  void LearnEmpty(double raw);
  // A relaxed reading at a charge known well (after a confirmed full charge):
  // nudges the top of the curve.
  void LearnTop(double soc, double raw);
  // A whole discharge: (state of charge, reading) pairs along it.
  void LearnCycle(const std::vector<std::pair<double, double>>& socRaw);

  std::string Serialize() const;
  bool Parse(const std::string& key, double v);

 private:
  void Monotonic();
  std::array<double, kKnots> raw_;
};

}  // namespace app::battery
