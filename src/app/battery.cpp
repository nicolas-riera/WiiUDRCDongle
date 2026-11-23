#include "app/battery.h"

#include "drc/input.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <sstream>
#include <string>

namespace app {

namespace {
// Default calibration of the raw byte on battery (seen: 148-156 at level 5
// under load, 175-178 on the charger). Refined by learning.
constexpr double kRawFull = 160, kRawEmpty = 138;
constexpr int kWarmupS = 180;           // voltage settles after unplugging
constexpr int kGapS = 180;              // longer without update = pad was off
constexpr double kMaxLearnMin = 1200;   // keep ~20 h of drain history (recent weighs more)
constexpr int kKeepHistoryS = 7 * 24 * 3600;
constexpr double kDefaultChargePctPerH = 40;  // ~2.5 h for a full charge, until learned
constexpr int kFullConfirmS = 60;       // "full" must last this long (it flaps at plug-in)
constexpr int kDropStepS = 20;          // the displayed percentage drops 1 point per 20 s at most

int64_t Now() { return (int64_t)time(nullptr); }

// Percentage range each 3-bit level can stand for (very low .. full). The
// pad's own warnings: level 3 (red LED) is ~15 %, level 2 (blinking) ~5 %.
void Band(int level, int* lo, int* hi) {
  static const int kLo[] = {0, 0, 0, 5, 15, 45, 70}, kHi[] = {100, 100, 5, 15, 60, 85, 100};
  level = std::clamp(level, 0, 6);
  *lo = kLo[level];
  *hi = kHi[level];
}

char StateChar(PowerState s) { return s == PowerState::Battery ? 'B' : s == PowerState::Charging ? 'C' : s == PowerState::Full ? 'F' : 'U'; }
PowerState CharState(char c) {
  return c == 'B' ? PowerState::Battery : c == 'C' ? PowerState::Charging : c == 'F' ? PowerState::Full : PowerState::Unknown;
}
}  // namespace

BatteryTracker::BatteryTracker(std::filesystem::path dir) : ini_(dir / L"battery.ini"), csv_(dir / L"battery.csv") { Load(); }

int BatteryTracker::PctFromRaw(int level) const {
  double full = learned_.rawFull ? learned_.rawFull : kRawFull;
  double empty = learned_.rawEmpty ? learned_.rawEmpty : kRawEmpty;
  if (full < empty + 8) full = empty + 8;
  int pct = (int)std::lround((rawEma_ - empty) * 100 / (full - empty));
  int lo, hi;
  Band(level, &lo, &hi);
  return std::clamp(pct, lo, hi);
}

double BatteryTracker::DrainPerMin(double* totalMin) const {
  double min = learned_.drainMin, used = learned_.drainPct;
  if (state_ == PowerState::Battery && sessT_ && pct_ >= 0 && lastT_ > sessT_) {
    min += (lastT_ - sessT_) / 60.0;
    used += std::max(0, sessPct_ - pct_);
  }
  if (totalMin) *totalMin = min;
  // Enough to trust: half an hour on battery and a few percent used.
  return min >= 30 && used >= 4 ? used / min : 0;
}

BatteryView BatteryTracker::Update(uint8_t level, uint8_t raw, uint8_t power) {
  int64_t now = Now();
  uint64_t tick = GetTickCount64();
  BatteryView v;
  if (!raw) return v;  // no input report yet
  bool external = (power & (drc::PWR_AC | drc::PWR_USB)) || level == 0;
  const PowerState rs =
      (power & drc::PWR_CHARGING) ? PowerState::Charging : external ? PowerState::Full : PowerState::Battery;
  level_ = level;
  // The state shown follows the pad at once (the user wants it instant). At
  // plug-in the pad may say "full" for a moment: a "full" shorter than a
  // minute does not count as a full charge when unplugging.
  const PowerState st = rs;
  if (rs != pendingSt_) {
    pendingSt_ = rs;
    pendingSince_ = now;
  }

  // A long gap means the pad was off: whatever ran before is over.
  if (state_ == PowerState::Battery && lastT_ && now - lastT_ > kGapS) {
    CloseSession(lastT_);
    state_ = PowerState::Unknown;
  }

  if (st != state_) {
    PowerState prev = state_ != PowerState::Unknown ? state_ : (now - lastT_ < 600 ? lastState_ : PowerState::Unknown);
    if (state_ == PowerState::Battery) {
      CloseSession(now);
      // Kept through the plug-in flap: the pad says "full" for an instant
      // before "charging", which used to lose where the charge started (then
      // unplugging showed the inflated voltage: 59 %, 33 s on the charger,
      // 100 %, 2026-11-23 18:33).
      plugPct_ = lastPct_;
      plugT_ = now;
    }
    if (st == PowerState::Charging) {
      bool resumed = (prev == PowerState::Charging && chargeT_ && now - chargeT_ < 12 * 3600) ||
                     (prev == PowerState::Full && chargeT_ && now - fullSinceT_ < kFullConfirmS);  // a plug-in flap
      if (!resumed && !(lastState_ == PowerState::Charging && chargeT_ && now - lastT_ < 12 * 3600)) {
        chargeT_ = now;
        chargePct_ = prev == PowerState::Battery ? lastPct_ : plugPct_ >= 0 && now - plugT_ < 120 ? plugPct_ : -1;
      }
    } else if (st == PowerState::Full && (prev == PowerState::Charging || lastState_ == PowerState::Charging)) {
      // End of a charge (learned once "full" holds, see below).
      fullSinceT_ = now;
    } else if (st == PowerState::Full) {
      fullSinceT_ = now;
    } else if (st == PowerState::Battery) {
      sessBegin_ = now;
      sessT_ = 0;
      sessPct_ = -1;
      sessFromFull_ = prev == PowerState::Full;  // (a confirmed full charge calibrates "100 %")
      fullLearned_ = false;
      rawEma_ = 0;
      pct_ = -1;
      afterCharge_ = prev == PowerState::Full || prev == PowerState::Charging;
      lastDropT_ = now;
      const bool realFull = prev == PowerState::Full && fullSinceT_ && now - fullSinceT_ >= kFullConfirmS;
      sessFromFull_ = realFull;
      if (realFull) {
        pct_ = 100;
      } else if ((prev == PowerState::Charging || prev == PowerState::Full) && chargeT_ && chargePct_ >= 0) {
        // Unplugged before full: where it started plus what the charge added
        // (the voltage and the pad's level read high for minutes after
        // charging: a short charge at 39 % showed 85-100 %, 2026-11-23).
        double rate = learned_.chargePctPerH > 0 ? learned_.chargePctPerH : kDefaultChargePctPerH;
        pct_ = std::min(100, (int)std::lround(chargePct_ + rate * (now - chargeT_) / 3600.0));
      } else if (prev == PowerState::Unknown && lastState_ == PowerState::Battery && now - lastT_ < 6 * 3600) {
        pct_ = lastPct_;
      }
    }
    if (st != PowerState::Charging && prev == PowerState::Charging && st != PowerState::Full) chargeT_ = 0;
    state_ = st;
    Record(now, true);
  }

  // Raw reading, smoothed over about a minute (it moves with the load).
  double dt = rawTick_ ? (tick - rawTick_) / 1000.0 : 0;
  rawTick_ = tick;
  if (!rawEma_ || dt > 120) rawEma_ = raw;
  else rawEma_ += (raw - rawEma_) * (1 - std::exp(-dt / 60.0));

  switch (st) {
    case PowerState::Battery: {
      int p = PctFromRaw(level);
      int lo, hi;
      Band(level, &lo, &hi);
      // Only goes down while on battery, unless the level proves it is
      // higher; right after a charge the readings are inflated, so they are
      // not used until they settle. Drops are paced (1 point per 20 s at
      // most) so a reading catching up does not show as a fall.
      const bool settling = afterCharge_ && now - sessBegin_ < kWarmupS;
      if (pct_ < 0) {
        // Right after a charge with no known starting point: the voltage
        // reads ~9 raw units high and settles over a few minutes.
        if (afterCharge_) {
          const double inflated = 9.0 * std::exp(-(now - sessBegin_) / 150.0);
          rawEma_ -= inflated;
          p = PctFromRaw(level);
          rawEma_ += inflated;
        }
        pct_ = p;
      } else if (pct_ > hi) {
        pct_ = hi;  // the pad's level says lower (its red LED came on: 15 %, blinking: 5 %)
        lastDropT_ = now;
      } else if (!settling) {
        int target = std::clamp(std::min(pct_, p), lo, hi);
        if (target > pct_) {
          pct_ = target;
        } else if (target < pct_ && now - lastDropT_ >= kDropStepS) {
          --pct_;
          lastDropT_ = now;
        }
      }
      if (!sessT_ && now - sessBegin_ >= kWarmupS) {
        sessT_ = now;
        sessPct_ = pct_;
      }
      if (sessFromFull_ && !fullLearned_ && now - sessBegin_ >= 300 && rawEma_ > 120) {
        learned_.rawFull = learned_.rawFull ? (learned_.rawFull + rawEma_) / 2 : rawEma_;
        fullLearned_ = true;
        Save();
      }
      v.pct = pct_;
      if (double rate = DrainPerMin(nullptr); rate > 0) v.minutesLeft = (int)std::lround(pct_ / rate);
      lastPct_ = pct_;
      break;
    }
    case PowerState::Full:
      v.pct = 100;
      if (fullSinceT_ && now - fullSinceT_ >= kFullConfirmS) lastPct_ = 100;  // (not the plug-in flap)
      // A real end of charge (full for a minute): learn its rate from a known
      // starting point.
      if (fullSinceT_ && now - fullSinceT_ >= kFullConfirmS && chargeT_) {
        double h = (fullSinceT_ - chargeT_) / 3600.0;
        if (chargePct_ >= 0 && chargePct_ < 90 && h > 10 / 60.0 && h < 12) {
          double rate = (100 - chargePct_) / h;
          learned_.chargePctPerH = learned_.chargePctPerH ? (learned_.chargePctPerH + rate) / 2 : rate;
          ++learned_.chargeSessions;
        }
        chargeT_ = 0;
        chargePct_ = -1;
        Save();
      }
      break;
    case PowerState::Charging:
      if (learned_.chargePctPerH > 0 && chargePct_ >= 0) {
        double est = chargePct_ + learned_.chargePctPerH * (now - chargeT_) / 3600.0;
        v.minutesToFull = std::max(1, (int)std::lround((100 - est) * 60 / learned_.chargePctPerH));
      }
      break;
    default:
      break;
  }
  v.state = st;
  lastT_ = now;
  lastState_ = st;
  Record(now, false);
  return v;
}

void BatteryTracker::CloseSession(int64_t endT) {
  if (sessT_ && sessPct_ >= 0 && pct_ >= 0) {
    double min = (endT - sessT_) / 60.0;
    int used = sessPct_ - pct_;
    if (min >= 10 && used >= 0 && (used >= 1 || min >= 30)) {
      learned_.drainMin += min;
      learned_.drainPct += used;
      if (learned_.drainMin > kMaxLearnMin) {
        double k = kMaxLearnMin / learned_.drainMin;
        learned_.drainMin *= k;
        learned_.drainPct *= k;
      }
    }
  }
  sessT_ = 0;
  sessPct_ = -1;
  Save();
}

void BatteryTracker::Disconnected() {
  int64_t now = Now();
  if (state_ == PowerState::Battery) {
    // Gone while very low: it shut down empty, which calibrates "0 %".
    if (level_ <= 2 && level_ >= 1 && rawEma_ > 100)
      learned_.rawEmpty = learned_.rawEmpty ? (learned_.rawEmpty + rawEma_) / 2 : rawEma_;
    CloseSession(now);
  }
  state_ = PowerState::Unknown;
  rawTick_ = 0;
  Save();
}

void BatteryTracker::Reset() {
  learned_ = {};
  history_.clear();
  std::error_code ec;
  std::filesystem::remove(csv_, ec);
  sessT_ = 0;
  sessPct_ = -1;
  chargePct_ = -1;
  chargeT_ = 0;
  lastRecord_ = 0;
  Save();
}

void BatteryTracker::Record(int64_t now, bool force) {
  if (!force && now - lastRecord_ < 60) return;
  lastRecord_ = now;
  BatteryPoint p{now, state_ == PowerState::Battery ? pct_ : state_ == PowerState::Full ? 100 : -1, state_};
  history_.push_back(p);
  if (FILE* f = _wfopen(csv_.c_str(), L"ab")) {
    fprintf(f, "%lld,%d,%c\n", (long long)p.t, p.pct, StateChar(p.state));
    fclose(f);
  }
  Save();
}

std::vector<BatteryPoint> BatteryTracker::History(int64_t since) const {
  std::vector<BatteryPoint> r;
  for (auto& p : history_)
    if (p.t >= since) r.push_back(p);
  return r;
}

BatteryStats BatteryTracker::Stats() const {
  BatteryStats s;
  double min = 0;
  double rate = DrainPerMin(&min);
  s.learnedHours = min / 60;
  if (rate > 0) s.fullMinutes = (int)std::lround(100 / rate);
  if (learned_.chargePctPerH > 0) s.chargeMinutes = (int)std::lround(100 * 60 / learned_.chargePctPerH);
  return s;
}

void BatteryTracker::Load() {
  std::ifstream in(ini_);
  std::string line;
  while (std::getline(in, line)) {
    auto eq = line.find('=');
    if (eq == std::string::npos) continue;
    std::string k = line.substr(0, eq);
    double d = atof(line.c_str() + eq + 1);
    if (k == "drainMin") learned_.drainMin = d;
    else if (k == "drainPct") learned_.drainPct = d;
    else if (k == "chargePctPerH") learned_.chargePctPerH = d;
    else if (k == "chargeSessions") learned_.chargeSessions = (int)d;
    else if (k == "rawFull") learned_.rawFull = d;
    else if (k == "rawEmpty") learned_.rawEmpty = d;
    else if (k == "lastT") lastT_ = (int64_t)d;
    else if (k == "lastState") lastState_ = CharState(line[eq + 1]);
    else if (k == "lastPct") lastPct_ = (int)d;
    else if (k == "chargeT") chargeT_ = (int64_t)d;
    else if (k == "chargePct") chargePct_ = (int)d;
  }
  int64_t since = Now() - kKeepHistoryS;
  size_t total = 0;
  {
    std::ifstream h(csv_);
    while (std::getline(h, line)) {
      ++total;
      long long t;
      int pct;
      char c;
      if (sscanf(line.c_str(), "%lld,%d,%c", &t, &pct, &c) == 3 && t >= since)
        history_.push_back({(int64_t)t, pct, CharState(c)});
    }
  }
  if (total > history_.size() + 1000) {  // trim old points
    if (FILE* f = _wfopen(csv_.c_str(), L"wb")) {
      for (auto& p : history_) fprintf(f, "%lld,%d,%c\n", (long long)p.t, p.pct, StateChar(p.state));
      fclose(f);
    }
  }
}

void BatteryTracker::Save() const {
  std::ostringstream o;
  o << "drainMin=" << learned_.drainMin << "\ndrainPct=" << learned_.drainPct
    << "\nchargePctPerH=" << learned_.chargePctPerH << "\nchargeSessions=" << learned_.chargeSessions
    << "\nrawFull=" << learned_.rawFull << "\nrawEmpty=" << learned_.rawEmpty << "\nlastT=" << lastT_
    << "\nlastState=" << StateChar(lastState_) << "\nlastPct=" << lastPct_ << "\nchargeT=" << chargeT_
    << "\nchargePct=" << chargePct_ << "\n";
  std::ofstream(ini_, std::ios::binary | std::ios::trunc) << o.str();
}

}  // namespace app
