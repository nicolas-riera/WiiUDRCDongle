// Charging: the charge curve (fast to 80 %, then tapering), and its rate
// learned from charges followed to the end.
#include "battery/tracker_internal.h"

#include <cmath>

namespace app {

using namespace battery::detail;

// The learned figure is the whole-charge average (% per hour, 0 -> 100).
double BatteryTracker::ChargePctAt(int64_t now) const {
  if (chargePct_ < 0 || !chargeT_) return -1;
  double avg = learned_.chargePctPerH > 0 ? learned_.chargePctPerH : kDefaultChargePctPerH;
  double r1 = avg * kFullRateFactor, r2 = r1 * kTaperFactor;
  double h = std::max<int64_t>(0, now - chargeT_) / 3600.0, c = chargePct_;
  if (c < kTaperPct) {
    double t1 = (kTaperPct - c) / r1;
    if (h <= t1) return c + r1 * h;
    return std::min(100.0, kTaperPct + r2 * (h - t1));
  }
  return std::min(100.0, c + r2 * h);
}

int BatteryTracker::MinutesToFull(int64_t now) const {
  const double est = ChargePctAt(now);
  if (est < 0) return -1;
  double avg = learned_.chargePctPerH > 0 ? learned_.chargePctPerH : kDefaultChargePctPerH;
  double r1 = avg * kFullRateFactor, r2 = r1 * kTaperFactor;
  double h = est < kTaperPct ? (kTaperPct - est) / r1 + (100 - kTaperPct) / r2 : (100 - est) / r2;
  return std::max(1, (int)std::lround(h * 60));
}

// A real end of charge (full for a minute): learn its rate from a known
// starting point.
void BatteryTracker::LearnCharge(int64_t now) {
  if (!fullSinceT_ || now - fullSinceT_ < kFullConfirmS || !chargeT_) return;
  double h = (fullSinceT_ - chargeT_) / 3600.0;
  if (chargePct_ >= 0 && chargePct_ < kTaperPct && h > 10 / 60.0 && h < 12) {
    // Whole-charge average from the modelled shape (130 / r1 hours for 0 -> 100).
    double rate = (kTaperPct - chargePct_ + (100 - kTaperPct) / kTaperFactor) / h / kFullRateFactor;
    learned_.chargePctPerH = learned_.chargePctPerH ? (learned_.chargePctPerH + rate) / 2 : rate;
    ++learned_.chargeSessions;
  }
  chargeT_ = 0;
  chargePct_ = -1;
  Save();
}

}  // namespace app
