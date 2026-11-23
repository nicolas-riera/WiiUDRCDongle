#include "app/battery.h"

#include "drc/input.h"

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
constexpr int kWarmupS = 180;           // voltage settles after connecting
constexpr int kGapS = 180;              // longer without update = pad was off
constexpr double kMaxLearnMin = 1200;   // keep ~20 h of drain history (recent weighs more)
constexpr int kKeepHistoryS = 7 * 24 * 3600;
constexpr double kDefaultChargePctPerH = 40;  // ~2.5 h for a full charge, until learned
constexpr int kFullConfirmS = 60;       // "full" must last this long (it flaps at plug-in)
constexpr int kDropStepS = 20;          // the displayed percentage drops 1 point per 20 s at most

// Model priors. The original 1500 mAh battery lasts 3-5 h, ~3.5 h typically.
constexpr double kPriorAutonomyMin = 210;
constexpr double kMinRate = 0.2, kMaxRate = 1.2;  // sane drain range, % per minute
constexpr double kVoltVar = 64;          // voltage-to-SoC error variance, (8 %)^2, under load
constexpr double kProcVarPerMin = 0.25;  // drift of the model-based estimate, %^2 per minute
constexpr double kRelaxTauS = 500;       // inflated voltage after a charge relaxes in ~10-20 min
constexpr double kInflateRaw = 9;        // raw units the voltage reads high right after unplugging
constexpr int kRelaxedS = 1200;          // after this long the level band is trusted again
constexpr double kTaperPct = 80;         // charging slows down above this
constexpr double kTaperFactor = 0.4;     // charge rate above kTaperPct relative to below
// Fast-phase rate / whole-charge average: 0 -> 100 takes 80/r1 + 20/(0.4 r1) = 130/r1 hours.
constexpr double kFullRateFactor = 1.3;

int64_t Now() { return (int64_t)time(nullptr); }

// Percentage range each 3-bit level can stand for (very low .. full). The
// pad's own warnings: level 3 (red LED) is ~15 %, level 2 (blinking) ~5 %.
void Band(int level, int* lo, int* hi) {
  static const int kLo[] = {0, 0, 0, 5, 15, 45, 70}, kHi[] = {100, 100, 5, 15, 60, 85, 100};
  level = std::clamp(level, 0, 6);
  *lo = kLo[level];
  *hi = kHi[level];
}

// Li-ion open-circuit curve: normalized voltage (0 = learned empty .. 1 = full)
// to state of charge. Steep near empty, flat in the middle, steep near full.
constexpr double kCurveX[] = {0, 0.10, 0.22, 0.35, 0.50, 0.65, 0.80, 0.92, 1};
constexpr double kCurveS[] = {0, 6, 14, 30, 50, 68, 84, 95, 100};
double SocFromX(double x) {
  x = std::clamp(x, 0.0, 1.0);
  for (int i = 1; i < 9; ++i)
    if (x <= kCurveX[i])
      return kCurveS[i - 1] + (kCurveS[i] - kCurveS[i - 1]) * (x - kCurveX[i - 1]) / (kCurveX[i] - kCurveX[i - 1]);
  return 100;
}
double XFromSoc(double s) {
  s = std::clamp(s, 1.0, 100.0);
  for (int i = 1; i < 9; ++i)
    if (s <= kCurveS[i])
      return kCurveX[i - 1] + (kCurveX[i] - kCurveX[i - 1]) * (s - kCurveS[i - 1]) / (kCurveS[i] - kCurveS[i - 1]);
  return 1;
}

char StateChar(PowerState s) { return s == PowerState::Battery ? 'B' : s == PowerState::Charging ? 'C' : s == PowerState::Full ? 'F' : 'U'; }
PowerState CharState(char c) {
  return c == 'B' ? PowerState::Battery : c == 'C' ? PowerState::Charging : c == 'F' ? PowerState::Full : PowerState::Unknown;
}
}  // namespace

BatteryTracker::BatteryTracker(std::filesystem::path dir) : ini_(dir / L"battery.ini"), csv_(dir / L"battery.csv") { Load(); }

double BatteryTracker::VoltSoc(double raw) const {
  double full = learned_.rawFull ? learned_.rawFull : kRawFull;
  double empty = learned_.rawEmpty ? learned_.rawEmpty : kRawEmpty;
  if (full < empty + 8) full = empty + 8;
  return SocFromX((raw - empty) / (full - empty));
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

// Drain rate the model integrates: the 3.5 h prior, moving to this pad's
// measured rate as more time on battery is learned.
double BatteryTracker::ModelRate() const {
  double total = 0, learned = DrainPerMin(&total);
  const double prior = 100.0 / kPriorAutonomyMin;
  if (learned <= 0) return prior;
  return std::clamp(prior + (learned - prior) * std::min(1.0, total / 180.0), kMinRate, kMaxRate);
}

// Charge estimate: fast up to 80 %, then slower (constant-voltage phase). The
// learned figure is the whole-charge average (% per hour, 0 -> 100).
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

BatteryView BatteryTracker::Update(uint8_t level, uint8_t raw, uint8_t power) { return UpdateAt(Now(), level, raw, power); }

BatteryView BatteryTracker::UpdateAt(int64_t now, uint8_t level, uint8_t raw, uint8_t power) {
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
    } else if (st == PowerState::Full) {
      fullSinceT_ = now;  // (a charge ending, or plugged in already full)
    } else if (st == PowerState::Battery) {
      sessBegin_ = now;
      sessT_ = 0;
      sessPct_ = -1;
      fullLearned_ = false;
      rawEma_ = 0;
      pct_ = -1;
      soc_ = -1;
      socVar_ = 0;
      lastModelT_ = now;
      lastDropT_ = now;
      afterCharge_ = prev == PowerState::Full || prev == PowerState::Charging;
      const bool realFull = prev == PowerState::Full && fullSinceT_ && now - fullSinceT_ >= kFullConfirmS;
      sessFromFull_ = realFull;  // (a confirmed full charge calibrates "100 %")
      if (afterCharge_) unplugT_ = now;
      if (realFull) {
        // A confirmed full charge: the only way to show 100 % after unplugging.
        soc_ = 100;
        socVar_ = 4;
      } else if ((prev == PowerState::Charging || prev == PowerState::Full) && chargeT_ && chargePct_ >= 0) {
        // Unplugged before full: where it started plus what the charge added
        // (the voltage and the pad's level read high for minutes after
        // charging: a short charge at 39 % showed 85-100 %, 2026-11-23).
        soc_ = std::min(99.0, ChargePctAt(now));
        socVar_ = 25 + std::pow(0.25 * std::max(0.0, soc_ - chargePct_), 2);
      } else if (prev == PowerState::Unknown && lastState_ == PowerState::Battery && now - lastT_ < 6 * 3600 &&
                 lastPct_ >= 0) {
        // Back after a gap (app restart, pad off for a moment): carry on.
        soc_ = lastSoc_ >= 0 ? lastSoc_ : lastPct_;
        socVar_ = std::max(lastVar_, 9.0) + 4;
        pct_ = lastPct_;
        if (unplugT_ && now - unplugT_ < kRelaxedS + 300) {  // still relaxing from a charge
          afterCharge_ = true;
          sessBegin_ = unplugT_;
        }
      }
      if (pct_ < 0 && soc_ >= 0) pct_ = (int)std::lround(soc_);
    }
    if (st != PowerState::Charging && prev == PowerState::Charging && st != PowerState::Full) chargeT_ = 0;
    state_ = st;
    Record(now, true);
  }

  // Raw reading, smoothed over about a minute (it moves with the load).
  double dt = rawTick_ ? (double)std::max<int64_t>(0, now - rawTick_) : 0;
  rawTick_ = now;
  if (!rawEma_ || dt > 120) rawEma_ = raw;
  else rawEma_ += (raw - rawEma_) * (1 - std::exp(-dt / 60.0));

  switch (st) {
    case PowerState::Battery: {
      int lo, hi;
      Band(level, &lo, &hi);
      const double since = afterCharge_ ? (double)(now - sessBegin_) : 1e9;
      const bool relaxed = since >= kRelaxedS;
      // Voltage measurement, minus the inflation that decays after a charge.
      const double inflated = afterCharge_ ? kInflateRaw * std::exp(-since / kRelaxTauS) : 0;
      double z = VoltSoc(rawEma_ - inflated);
      if (afterCharge_ && !sessFromFull_) z = std::min(z, 90.0);  // no full charge seen: no claim above that
      if (soc_ < 0) {
        soc_ = std::clamp(z, (double)lo, (double)hi);
        socVar_ = kVoltVar * (afterCharge_ ? 3 : 1);
      } else {
        // Predict: time x drain rate. Update: the voltage, weighted by how
        // little the model can be trusted, and little while it is inflated.
        const double dtm = std::clamp<double>((double)(now - lastModelT_), 0, kGapS) / 60.0;
        soc_ = std::max(0.0, soc_ - ModelRate() * dtm);
        socVar_ = std::min(400.0, socVar_ + kProcVarPerMin * dtm);
        const double r = kVoltVar * (1 + 30 * std::exp(-since / kRelaxTauS));
        const double k = socVar_ / (socVar_ + r);
        soc_ += k * (z - soc_);
        socVar_ *= 1 - k;
      }
      lastModelT_ = now;
      // The pad's level is hard evidence: its red LED means <= 15 %, blinking
      // <= 5 %. Its lower bound is only trusted once relaxed (it reads high
      // after a charge).
      if (soc_ > hi) {
        soc_ = hi;
        socVar_ = std::min(socVar_, 36.0);
        if (pct_ > hi) {
          pct_ = hi;
          lastDropT_ = now;
        }
      }
      if (afterCharge_ && !sessFromFull_) soc_ = std::min(soc_, 99.0);
      if (pct_ >= 0) soc_ = std::min(soc_, pct_ + 0.49);  // on battery it only goes down
      if (relaxed && soc_ < lo) {
        soc_ = lo;
        socVar_ = std::min(socVar_, 36.0);
        if (pct_ >= 0 && pct_ < lo) pct_ = lo;  // the level proves it is higher
      }
      // Display: down by at most one point per kDropStepS, so a reading
      // catching up does not show as a fall.
      const int target = (int)std::lround(soc_);
      if (pct_ < 0) {
        pct_ = target;
      } else if (target < pct_ && now - lastDropT_ >= kDropStepS) {
        --pct_;
        lastDropT_ = now;
      }
      lastSoc_ = soc_;
      lastVar_ = socVar_;
      if (!sessT_ && now - sessBegin_ >= (afterCharge_ ? kRelaxedS : kWarmupS)) {
        sessT_ = now;
        sessPct_ = pct_;
      }
      // A confirmed full charge calibrates "100 %": once the inflation is gone, the raw reading
      // at the modelled charge (still ~90 %) is extrapolated to full along the curve.
      if (sessFromFull_ && !fullLearned_ && since >= 900 && soc_ >= 80) {
        const double empty = learned_.rawEmpty ? learned_.rawEmpty : kRawEmpty;
        const double full = empty + (rawEma_ - inflated - empty) / XFromSoc(soc_);
        if (full > 148 && full < 175) learned_.rawFull = learned_.rawFull ? (learned_.rawFull + full) / 2 : full;
        fullLearned_ = true;
        Save();
      }
      v.pct = pct_;
      v.minutesLeft = (int)std::lround(pct_ / ModelRate());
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
      break;
    case PowerState::Charging:
      if (double est = ChargePctAt(now); est >= 0) {
        double avg = learned_.chargePctPerH > 0 ? learned_.chargePctPerH : kDefaultChargePctPerH;
        double r1 = avg * kFullRateFactor, r2 = r1 * kTaperFactor;
        double h = est < kTaperPct ? (kTaperPct - est) / r1 + (100 - kTaperPct) / r2 : (100 - est) / r2;
        v.minutesToFull = std::max(1, (int)std::lround(h * 60));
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

void BatteryTracker::Disconnected() { DisconnectedAt(Now()); }

void BatteryTracker::DisconnectedAt(int64_t now) {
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
  soc_ = lastSoc_ = -1;
  socVar_ = lastVar_ = 0;
  unplugT_ = 0;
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
    else if (k == "lastSoc") lastSoc_ = d;
    else if (k == "lastVar") lastVar_ = d;
    else if (k == "unplugT") unplugT_ = (int64_t)d;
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
    << "\nchargePct=" << chargePct_ << "\nlastSoc=" << lastSoc_ << "\nlastVar=" << lastVar_
    << "\nunplugT=" << unplugT_ << "\n";
  std::ofstream(ini_, std::ios::binary | std::ios::trunc) << o.str();
}

}  // namespace app
