// Charging: the charger's own rate (fast to 80 %, tapering above) less what
// the pad drains meanwhile (asleep or screen off it charges faster than in a
// game that vibrates), the charger's rate learned from charges followed to
// the end.
#include "battery/tracker_internal.h"

#include <cmath>

namespace app {

using namespace battery::detail;

// % per hour at this charge with the pad drawing drainPerMin. Up to 80 % the
// charger's current less the pad's; above, the cell's voltage is held and
// that current tapers (to 40 %). The learned figure is the charger's
// whole-charge average (0 -> 100, nothing drawn).
// Until a charge is followed to the end, the default figure is what a charge
// takes in use (the pad drawing its usual load meanwhile).
double BatteryTracker::ChargerPerH() const {
  if (learned_.chargePctPerH > 0) return learned_.chargePctPerH;
  return kDefaultChargePctPerH + model_.Rate(usual_) * 60 / kFullRateFactor;
}

double BatteryTracker::ChargeNetPerH(double pct, double drainPerMin) const {
  const double avg = ChargerPerH();
  const double fast = std::max(4.0, avg * kFullRateFactor - kChargeDrainShare * drainPerMin * 60);
  return pct < kTaperPct ? fast : fast * kTaperFactor;
}

// dtS seconds of charging at the load just observed.
void BatteryTracker::ChargeStep(double dtS) {
  if (dtS <= 0) return;
  const double d = model_.Rate(lastX_);
  chargeDrain_ += d * dtS / 60;
  chargeMin_ += dtS / 60;
  if (chargeEst_ >= 0) chargeEst_ = std::min(100.0, chargeEst_ + ChargeNetPerH(chargeEst_, d) * dtS / 3600);
}

double BatteryTracker::ChargePctAt(int64_t) const { return chargeEst_; }

// At the load now (it changes: the estimate follows).
int BatteryTracker::MinutesToFull(int64_t) const {
  if (chargeEst_ < 0) return -1;
  const double d = model_.Rate(lastX_);
  double h = 0, p = chargeEst_;
  if (p < kTaperPct) {
    h += (kTaperPct - p) / ChargeNetPerH(p, d);
    p = kTaperPct;
  }
  h += (100 - p) / ChargeNetPerH(p, d);
  return std::max(1, (int)std::lround(h * 60));
}

// A real end of charge (the pad full after charging, or full for a minute):
// the charger's rate, from a known starting point and the drain the pad had
// meanwhile. `endT`: when it said full.
void BatteryTracker::LearnCharge(int64_t endT) {
  if (!chargeT_) return;
  chargeDoneT_ = endT;  // (unplugged from now on: 100 %, whatever top-ups follow)
  const double h = (endT - chargeT_) / 3600.0;
  if (chargePct_ >= 0 && chargePct_ < kTaperPct && h > 10 / 60.0 && h < 12) {
    const double d = chargeMin_ > 0 ? chargeDrain_ / chargeMin_ * 60 : 0;  // % per hour drawn
    // (80 - c) / f + 20 / (0.4 f) = h, f = 1.3 g - s d: the charger's g.
    const double fast = (kTaperPct - chargePct_ + (100 - kTaperPct) / kTaperFactor) / h;
    const double rate = (fast + kChargeDrainShare * d) / kFullRateFactor;
    learned_.chargePctPerH = learned_.chargePctPerH ? (learned_.chargePctPerH + rate) / 2 : rate;
    ++learned_.chargeSessions;
  }
  chargeT_ = 0;
  chargePct_ = -1;
  chargeEst_ = -1;
  Save();
}

}  // namespace app
