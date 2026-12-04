#pragma once
// Constants and helpers shared by the tracker's files.
#include <algorithm>
#include <cstdint>
#include <ctime>

#include "battery/battery.h"

namespace app::battery::detail {

constexpr int kGapS = 180;               // longer without update = the pad was off
constexpr int kKeepHistoryS = 7 * 24 * 3600;
constexpr int kFullConfirmS = 60;        // "full" must last this long (it flaps at plug-in)
constexpr int kDropStepS = 20;           // the shown percentage drops 1 point per 20 s at most...
constexpr int kFastDropStepS = 5;        // ...or per 5 s when it is far behind
constexpr double kStepS = 30;            // a filter step: the readings over 30 s

// Voltage readings.
constexpr double kRawVar = 0.6;          // a 30 s mean against the curve (quantized, curve mismatch)
constexpr double kVoltVar = 64;          // state of charge from one reading, (8 %)^2
constexpr double kRelaxTauS = 500;       // inflated voltage after a charge relaxes in ~10-20 min
constexpr double kInflateRaw = 9;        // raw units the voltage reads high right after unplugging
constexpr int kRelaxedS = 1200;          // after this long the level band is trusted again
// Back on battery, the voltage reading this much above the charge it was
// left at, and at least kChargedOffMin: charged while off (a pause moves it
// by a few points; 54 % left, 96 % read after a charge, 2026-12-04). (The
// floor: a pad that shut down empty reads ~25 % once rested.)
constexpr double kChargedOffPct = 20;
constexpr double kChargedOffMin = 50;
constexpr double kLevelVar = 16;         // the pad's level band edge, (4 %)^2
constexpr double kEmptyVar = 16;         // the pad shutting down: empty, (4 %)^2

// The load.
constexpr double kUsualTauMin = 600;     // usual load: ~10 h of use
constexpr double kRecentTauMin = 12;     // recent load, for the time left
constexpr double kNewAutonomyMin = 210;  // a new battery at the usual brightness, ~3.5 h
constexpr battery::Features kRefLoad = {1, 0.8, 0, 0, 0.05};  // for the health figure

// Change detection (CUSUM) on the voltage innovations.
constexpr double kCusumSlack = 0.5, kCusumAlarm = 8, kLoosen = 4;

// Charging.
constexpr double kDefaultChargePctPerH = 40;  // ~2.5 h for a full charge, until learned
constexpr double kTaperPct = 80;         // charging slows down above this
constexpr double kTaperFactor = 0.4;     // charge rate above kTaperPct relative to below
// Fast-phase rate / whole-charge average: 0 -> 100 takes 80/r1 + 20/(0.4 r1) = 130/r1 hours.
constexpr double kFullRateFactor = 1.3;
// Share of the pad's drain that slows a charge down (the adapter powers most
// of the pad itself). All of it was taken off: in a game (~150 %/h drawn by
// the worn battery) the estimate rose 18 % in 82 min, while the pad finished
// charging 4 % -> full in 72 min (~1.7x a charge at rest, 2026-11-26).
constexpr double kChargeDrainShare = 0.5;
// "Full" after charging this long is the end of the charge (the pad's
// plug-in flap comes right after a battery state), even if the charger then
// tops up (the pad says charging again after ~50 s).
constexpr int kChargeDoneMinS = 600;

// How fast the charge went lately (diagnostics, battery.csv): over this
// window, once it covers kSeenMinMin minutes.
constexpr int64_t kSeenWindowS = 15 * 60;
constexpr double kSeenMinMin = 5;

inline int64_t Now() { return (int64_t)time(nullptr); }

// Charge each 3-bit level proves at least (it moves with the voltage under
// load, which only reads low); the top is no proof. The user's pad, full to
// shut-down in 39 min (2026-11-24): level 5 from 46 % left, 4 from 15 %, 3
// from 7 %, 2 from 3 %.
inline void Band(int level, int* lo, int* hi) {
  static const int kLo[] = {0, 0, 0, 2, 5, 12, 40}, kHi[] = {100, 100, 5, 15, 60, 85, 100};
  level = std::clamp(level, 0, 6);
  *lo = kLo[level];
  *hi = kHi[level];
}

// The pad's own warnings: red LED (level 3) at ~15 %, blinking (2) at ~5 %.
inline int WarnCap(int level) { return level == 2 ? 5 : level == 3 ? 15 : 100; }

inline char StateChar(PowerState s) {
  return s == PowerState::Battery ? 'B' : s == PowerState::Charging ? 'C' : s == PowerState::Full ? 'F' : 'U';
}
inline PowerState CharState(char c) {
  return c == 'B' ? PowerState::Battery : c == 'C' ? PowerState::Charging : c == 'F' ? PowerState::Full : PowerState::Unknown;
}

}  // namespace app::battery::detail
