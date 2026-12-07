// The tracker: power states, battery sessions, and the filter fed with the
// readings and the load.
#include "battery/tracker_internal.h"
#include "drc/input.h"

#include <cmath>

namespace app {

using namespace battery;
using namespace battery::detail;

BatteryTracker::BatteryTracker(std::filesystem::path dir)
    : ini_(dir / L"battery.ini"), csv_(dir / L"battery.csv"), sessions_(dir / L"battery_sessions.csv") {
  Load();
}

// "0 %" is the cut-off at the usual load; a heavier one sags the reading to
// the cut-off sooner.
double BatteryTracker::CutSoc(double rate) const {
  return curve_.Soc(curve_.empty() + model_.rho() * (rate - model_.Rate(usual_)));
}

int BatteryTracker::HealthPct() const {
  if (model_.learnedMinutes() < 30) return -1;
  const double autonomy = 100 / std::max(0.02, model_.Rate(kRefLoad));
  return std::clamp((int)std::lround(autonomy / kNewAutonomyMin * 100), 1, 100);
}

BatteryView BatteryTracker::Update(uint8_t level, uint8_t raw, uint8_t power, const PadLoad& load) {
  return UpdateAt(Now(), level, raw, power, load);
}

BatteryView BatteryTracker::UpdateAt(int64_t now, uint8_t level, uint8_t raw, uint8_t power, const PadLoad& load) {
  BatteryView v;
  if (!raw) return v;  // no input report yet
  bool external = (power & (drc::PWR_AC | drc::PWR_USB)) || level == 0;
  const PowerState st =
      (power & drc::PWR_CHARGING) ? PowerState::Charging : external ? PowerState::Full : PowerState::Battery;
  level_ = level;
  // The state shown follows the pad at once (the user wants it instant). At
  // plug-in the pad may say "full" for a moment: a "full" shorter than a
  // minute does not count as a full charge when unplugging.
  if (st != pendingSt_) {
    pendingSt_ = st;
    pendingSince_ = now;
  }

  // A long gap means the pad was off: whatever ran before is over.
  if (state_ == PowerState::Battery && lastT_ && now - lastT_ > kGapS) {
    CloseSession(lastT_, 'D');
    state_ = PowerState::Unknown;
  }

  if (st != state_) {
    PowerState prev = state_ != PowerState::Unknown ? state_ : (now - lastT_ < 600 ? lastState_ : PowerState::Unknown);
    if (state_ == PowerState::Battery) {
      CloseSession(now, 'P');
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
        // Plugged in while off (shut down empty, turned off): where it was
        // left on battery (off, it hardly drains).
        if (chargePct_ < 0 && lastState_ == PowerState::Battery && lastPct_ >= 0 && now - lastT_ < 12 * 3600)
          chargePct_ = lastPct_;
        // The charger topping up a charge the pad finished: still full.
        // (only while it stayed plugged in: a charge finished long ago, the
        // pad used elsewhere since and plugged in empty, showed 100 % and a
        // few minutes to full)
        const bool stillPlugged =
            prev == PowerState::Full || (prev == PowerState::Unknown && lastState_ != PowerState::Battery &&
                                         lastT_ && now - lastT_ < 600);
        if (chargeDoneT_ && stillPlugged) chargePct_ = 100;
        else chargeDoneT_ = 0;
        chargeEst_ = chargePct_;
        chargeDrain_ = chargeMin_ = 0;
      }
    } else if (st == PowerState::Full) {
      fullSinceT_ = now;  // (a charge ending, or plugged in already full)
      // After charging a while: the end of the charge, even if the charger
      // tops up a minute later (the pad says charging again).
      if (prev == PowerState::Charging && chargeT_ && now - chargeT_ >= kChargeDoneMinS) LearnCharge(now);
    } else if (st == PowerState::Battery) {
      StartBattery(now, prev, raw);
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
    case PowerState::Battery:
      // (past the unplug flaps: a finished charge no longer counts)
      if (chargeDoneT_ && now - sessBegin_ > 120) chargeDoneT_ = 0;
      Sample(now, raw, load);
      OnBattery(now, raw, v);
      break;
    case PowerState::Full:
      v.pct = 100;
      if (fullSinceT_ && now - fullSinceT_ >= kFullConfirmS) {  // (not the plug-in flap)
        lastPct_ = 100;
        LearnCharge(fullSinceT_);
      }
      if (chargeDoneT_) lastPct_ = 100;
      break;
    case PowerState::Charging:
      ChargeStep(Observe(now, load));
      v.minutesToFull = MinutesToFull(now);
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

// Unplugged, or connected on battery: where the charge starts from.
void BatteryTracker::StartBattery(int64_t now, PowerState prev, uint8_t raw) {
  sessBegin_ = now;
  volt_.SessionStart();
  voltRel_ = -1;
  fullLearned_ = false;
  rawEma_ = 0;
  pct_ = -1;
  lastDropT_ = now;
  modelOn_ = false;
  stepX_ = {};
  stepS_ = stepRaw_ = 0;
  stepN_ = 0;
  sampleT_ = 0;
  vibS_ = spkS_ = -1;
  cusumUp_ = cusumDown_ = 0;
  vibPeak_ = 0;
  minRaw_ = 0;
  minutesLeft_ = -1;
  socTrail_.clear();
  recent_ = usual_;
  cycle_.clear();
  cycleDrain_ = 0;
  edgeLevel_ = 0;
  lastStateSoc_ = -1;
  afterCharge_ = prev == PowerState::Full || prev == PowerState::Charging;
  // Charged while off (the app saw nothing of it): the voltage reads far
  // above the charge it was left at. Carrying on showed 54 % on a pad just
  // charged full (2026-12-04); read it off the voltage, inflated as after
  // unplugging.
  // (Compared as readings: the percentage stops at 100, which a pad left at
  // 82 % could never clear by 20 points. Charged full overnight in the dock,
  // it showed 82 %, 2026-12-08.)
  const double rel0 = VoltRel(usual_);
  const double readPct = raw > 100 ? volt_.Pct(raw, rel0) : 0;
  const bool chargedOff = !afterCharge_ && lastState_ == PowerState::Battery && lastPct_ >= 0 && raw > 100 &&
                          raw >= volt_.RawAt(lastPct_ + kChargedOffPct, rel0) && readPct >= kChargedOffMin;
  chargedOff_ = chargedOff;
  if (chargedOff) {
    afterCharge_ = true;
    chargeT_ = 0;  // (whatever charge was followed before is long over)
  }
  // (or the pad finished the charge, the charger topping up since: 22 % shown
  // after 82 min on the charger, the pad full at 72 min, 2026-11-26)
  const bool realFull = (prev == PowerState::Full && fullSinceT_ && now - fullSinceT_ >= kFullConfirmS) ||
                        (afterCharge_ && chargeDoneT_);
  sessFromFull_ = realFull;  // (a confirmed full charge calibrates "100 %")
  if (afterCharge_) unplugT_ = now;
  double s0 = -1, var = 0;
  if (realFull) {
    // A confirmed full charge: the only way to show 100 % after unplugging.
    s0 = 100;
    var = 4;
  } else if (afterCharge_ && chargeT_ && chargePct_ >= 0) {
    // Unplugged before full: where it started plus what the charge added
    // (the voltage and the pad's level read high for minutes after
    // charging: a short charge at 39 % showed 85-100 %, 2026-11-23).
    s0 = std::min(99.0, ChargePctAt(now));
    var = 25 + std::pow(0.25 * std::max(0.0, s0 - chargePct_), 2);
  } else if (!chargedOff && (prev == PowerState::Unknown || prev == PowerState::Battery) &&
             lastState_ == PowerState::Battery &&
             now - lastT_ < 6 * 3600 &&
             lastPct_ >= 0) {
    // Back after a gap (app restart, pad off for a moment): carry on.
    s0 = lastSoc_ >= 0 ? lastSoc_ : lastPct_;
    var = std::max(lastVar_, 9.0) + 4;
    pct_ = lastPct_;
    if (unplugT_ && now - unplugT_ < kRelaxedS + 300) {  // still relaxing from a charge
      afterCharge_ = true;
      sessBegin_ = unplugT_;
    }
  }
  startSoc_ = afterCharge_ && !chargedOff ? s0 : -1;
  drainSince_ = 0;
  if (s0 >= 0) {
    model_.StartSession(s0, var);
    modelOn_ = true;
    sessions_.Begin(now, s0, model_);
    if (pct_ < 0) pct_ = (int)std::lround(s0);
  }
  // On battery: whatever charge was followed is over. Kept, the plug-in flap
  // ("full" for an instant) resumed it: a charge left at 99.8 % three days
  // before, plugged in at 5 %, showed "full in 1 min", 2026-12-07.
  chargeT_ = 0;
  chargePct_ = -1;
  chargeEst_ = -1;
}

// One reading on battery: the load since the last one, gathered for the step.
// What the pad does now (whatever the power state); seconds since the last.
double BatteryTracker::Observe(int64_t now, const PadLoad& load) {
  const double dt = sampleT_ ? (double)std::clamp<int64_t>(now - sampleT_, 0, kGapS) : 0;
  sampleT_ = now;
  Features x{1, std::clamp(load.backlight / 5.0, 0.0, 1.0), lastX_[kVibration], load.camera ? 1.0 : 0.0,
             lastX_[kSpeaker]};
  if (dt > 0 && vibS_ >= 0) {
    double d = load.vibrationS - vibS_;
    if (d < 0) d = load.vibrationS;  // (counter restarted)
    x[kVibration] = std::clamp(d / dt, 0.0, 1.0);
    double e = load.speakerS - spkS_;
    if (e < 0) e = load.speakerS;
    x[kSpeaker] = std::clamp(e / dt * std::clamp(load.volume, 0.0, 1.0), 0.0, 1.0);
    vibPeak_ *= std::exp(-dt / 600);
    if (d > 0) vibPeak_ = 1;
  }
  vibS_ = load.vibrationS;
  spkS_ = load.speakerS;
  lastX_ = x;
  for (int f = 0; f < kFeatures; ++f) recX_[f] += x[f] * dt;
  recS_ += dt;
  return dt;
}

void BatteryTracker::Sample(int64_t now, uint8_t raw, const PadLoad& load) {
  const double dt = Observe(now, load);
  const Features& x = lastX_;
  if (dt > 0) {
    for (int f = 0; f < kFeatures; ++f) stepX_[f] += x[f] * dt;
    stepS_ += dt;
  }
  stepRaw_ += raw;
  ++stepN_;
  // The lowest reading lately, drifting back up over a minute.
  minRaw_ = minRaw_ ? std::min<double>(raw, minRaw_ + dt / 60) : raw;
}

void BatteryTracker::OnBattery(int64_t now, uint8_t raw, BatteryView& v) {
  int lo, hi;
  Band(level_, &lo, &hi);
  const double since = afterCharge_ ? (double)(now - sessBegin_) : 1e9;
  const bool relaxed = since >= kRelaxedS;
  (void)hi;
  if (!modelOn_) {
    // Nothing known: from the voltage (freed of the inflation and of the sag
    // at the usual load), within the pad's level band.
    const double inflated = afterCharge_ ? kInflateRaw * std::exp(-since / kRelaxTauS) : 0;
    double z = curve_.Soc(raw - inflated);
    if (afterCharge_ && !sessFromFull_) z = std::min(z, 90.0);  // no full charge seen: no claim above that
    warnLevel_ = level_;
    z = std::clamp(z, relaxed ? (double)lo : 0.0, (double)WarnCap(level_));
    model_.StartSession(z, kVoltVar * (afterCharge_ ? 3 : 1));
    modelOn_ = true;
    sessions_.Begin(now, z, model_);
  }
  if (stepS_ >= kStepS) Step(now);

  // Shown: the charge read off the voltage (volt_track.h). (The filter's
  // estimate, carried forward since its last step, was off by ~11 points on
  // the user's discharges; it still learns the drain per feature.)
  const double rel = voltRel_ >= 0 ? voltRel_ : VoltRel(recent_);
  double s = volt_.Pct(rawEma_, rel);
  // (Charged while off: no charge was seen to stop early either, and the
  // pad is most often left on the charger until done. The voltage alone says
  // whether it is full: capped, a pad charged full showed 99 %, 2026-12-07.)
  if (afterCharge_ && !sessFromFull_ && !chargedOff_) s = std::min(s, 99.0);
  // While the voltage still reads high after a charge: where the charge got
  // to, less what the pad drew since. (Read off the voltage, 6 min on the
  // charger from 5 % read like 76 %, and the time left showed 1 h 05 beside
  // 20 %, 2026-12-07.)
  if (startSoc_ >= 0 && !relaxed) s = std::min(s, std::max(0.0, startSoc_ - drainSince_));
  // The pad's warnings are hard evidence: its red LED means <= 15 %,
  // blinking <= 5 % (left before it cuts off). Its other levels only teach
  // the filter (see Step).
  // (a warning counts once it lasted 30 s: a dip under load flickers it)
  if (level_ >= warnLevel_ || level_ == 0) {
    warnLevel_ = level_;
    warnT_ = 0;
  } else if (!warnT_) {
    warnT_ = now;
  } else if (now - warnT_ >= 30) {
    warnLevel_ = level_;
    warnT_ = 0;
  }
  const int cap = WarnCap(warnLevel_);
  s = std::min(s, (double)cap);
  if (pct_ > cap) {
    pct_ = cap;
    lastDropT_ = now;
  }
  // On battery it only goes down, by one point at a time, so a reading
  // catching up does not show as a fall.
  const int target = (int)std::lround(s);
  if (pct_ < 0) {
    pct_ = target;
  } else if (target < pct_ && now - lastDropT_ >= (pct_ - target > 3 ? kFastDropStepS : kDropStepS)) {
    --pct_;
    lastDropT_ = now;
  }
  lastSoc_ = model_.soc();
  lastVar_ = model_.socVar();
  v.pct = pct_;

  // Time left: the reading's distance to the cut-off at the load lately,
  // over the pace it falls at that load (volt_track.h; the filter's figure
  // was off by 10-17 min on the user's discharges). Smoothed over a couple
  // of minutes so it does not jump with each burst. Never more than the
  // charge shown leaves: the two agree (a reading still inflated by a charge,
  // the pad's warnings).
  cutShown_ = volt_.Cut(rel);
  const double m = volt_.MinutesLeft(std::min(rawEma_, volt_.RawAt(std::min<double>(s, pct_), rel)), rel);
  const double el = leftT_ ? std::max(0.0, (now - leftT_) / 60.0) : 0;
  leftT_ = now;
  if (minutesLeft_ < 0) {
    minutesLeft_ = m;
  } else {
    const double aged = minutesLeft_ - el;
    minutesLeft_ = aged + (m - aged) * (1 - std::exp(-el / 2));
  }
  v.minutesLeft = (int)std::lround(std::max(0.0, minutesLeft_));
  const bool changed = lastPct_ != pct_;
  lastPct_ = pct_;
  if (changed) Save();  // (a restart carries on from the very last one)
}

// A filter step over the readings gathered (~30 s).
void BatteryTracker::Step(int64_t now) {
  if (!modelOn_ || stepS_ <= 0) {
    stepX_ = {};
    stepS_ = stepRaw_ = 0;
    stepN_ = 0;
    return;
  }
  const double dt = stepS_ / 60;
  Features x;
  for (int f = 0; f < kFeatures; ++f) x[f] = stepX_[f] / stepS_;
  const double raw = stepN_ ? stepRaw_ / stepN_ : rawEma_;
  lastRaw_ = raw;
  stepX_ = {};
  stepS_ = stepRaw_ = 0;
  stepN_ = 0;

  model_.Predict(dt, x);
  sessions_.Add(dt, x);
  if (startSoc_ >= 0) drainSince_ += model_.Rate(x) * dt;
  const double rel = VoltRel(x);
  voltRel_ = voltRel_ < 0 ? rel : voltRel_ + (rel - voltRel_) * (1 - std::exp(-dt / 4));
  volt_.Add((now - sessBegin_) / 60.0, raw, voltRel_);
  for (int f = 0; f < kFeatures; ++f) {
    usual_[f] += (x[f] - usual_[f]) * (1 - std::exp(-dt / kUsualTauMin));
    recent_[f] += (x[f] - recent_[f]) * (1 - std::exp(-dt / kRecentTauMin));
  }

  // The voltage, minus the inflation that decays after a charge, trusted
  // little while it is inflated.
  const double since = afterCharge_ ? (double)(now - sessBegin_) : 1e9;
  const bool relaxed = since >= kRelaxedS;
  const double inflated = afterCharge_ ? kInflateRaw * std::exp(-since / kRelaxTauS) : 0;
  const double e =
      model_.UpdateVoltage(raw - inflated, kRawVar * (1 + 30 * std::exp(-since / kRelaxTauS)), x, usual_, curve_);
  // The reading brought to the usual load, along a discharge from full.
  const double atUsual = raw - inflated + model_.rho() * (model_.Rate(x) - model_.Rate(usual_));
  if (sessFromFull_) {
    cycleDrain_ += model_.Rate(x) * dt;
    if (since >= 600) cycle_.push_back({cycleDrain_, atUsual});
  }

  // A lasting drift of the voltage away from the model: the drain changed
  // (a much heavier game, the battery giving up). Let the weights move.
  if (relaxed) {
    const double c = std::clamp(e, -4.0, 4.0);
    cusumUp_ = std::max(0.0, cusumUp_ + c - kCusumSlack);
    cusumDown_ = std::max(0.0, cusumDown_ - c - kCusumSlack);
    if (cusumUp_ > kCusumAlarm || cusumDown_ > kCusumAlarm) {
      model_.Loosen(kLoosen);
      sessions_.Alarm();
      cusumUp_ = cusumDown_ = 0;
    }
  }

  // The pad's level band, as a reading: it also teaches the drain (a level
  // falling sooner than the model expects means a faster drain).
  // The pad works its level out of the voltage under load, which only ever
  // reads low: a level proves the charge is at least its band's bottom (once
  // relaxed: it reads high after a charge). Its top is no proof (a dip under
  // load lowers the level), but for its warnings, which mean the cut-off is
  // near whatever the charge at rest.
  int lo, hi;
  Band(level_, &lo, &hi);
  if (model_.soc() > WarnCap(warnLevel_)) model_.UpdateSoc(WarnCap(warnLevel_), kLevelVar, false);
  if (relaxed && model_.soc() < lo) model_.UpdateSoc(lo, kLevelVar, false);
  // What past discharges showed this state and this level to be worth.
  if (relaxed) UseLearnedStates(atUsual, model_.Rate(x) - model_.Rate(usual_));

  if (relaxed) socTrail_.push_back({now, model_.soc()});  // (inflated after a charge: corrected up, not a rate)
  while (!socTrail_.empty() && now - socTrail_.front().first > kSeenWindowS) socTrail_.erase(socTrail_.begin());

  // A confirmed full charge calibrates the top of the curve: once the
  // inflation is gone, the reading at the modelled charge (still ~85 %).
  if (sessFromFull_ && !fullLearned_ && since >= 900 && model_.soc() >= 75) {
    curve_.LearnTop(model_.soc(), atUsual);
    fullLearned_ = true;
    Save();
  }
}

// The slope of the charge over the last minutes (least squares), once it
// covers a few of them; -1 before (or the charge going up: a correction).
double BatteryTracker::ObservedRate(int64_t now, double* spanMin) const {
  *spanMin = 0;
  if (socTrail_.size() < 6) return -1;
  const double t0 = (double)socTrail_.front().first;
  *spanMin = ((double)socTrail_.back().first - t0) / 60;
  if (*spanMin < kSeenMinMin || now - socTrail_.back().first > 120) return -1;
  double st = 0, ss = 0, stt = 0, sts = 0;
  const double n = (double)socTrail_.size();
  for (auto& [t, s] : socTrail_) {
    const double x = (t - t0) / 60.0;
    st += x, ss += s, stt += x * x, sts += x * s;
  }
  const double den = n * stt - st * st;
  if (den <= 0) return -1;
  const double slope = (n * sts - st * ss) / den;  // % per minute (negative: going down)
  return -slope > 0.01 ? -slope : -1;
}

void BatteryTracker::CloseSession(int64_t endT, char reason) {
  Step(endT);
  if (modelOn_) {
    auto r = sessions_.End(endT, model_.soc(), reason, HealthPct());
    // Several sessions in a row draining faster than explained: the battery
    // is wearing, not an accident.
    if (r && r->flag == 'H' && sessions_.FastInARow(3)) model_.Loosen(kLoosen);
  }
  modelOn_ = false;
  Save();
}

void BatteryTracker::Disconnected() { DisconnectedAt(Now()); }

void BatteryTracker::DisconnectedAt(int64_t now) {
  if (state_ == PowerState::Battery) {
    // Gone while very low (the pad's level blinking, or a reading at the
    // cut-off: a worn battery cuts off on a dip under load, its level still
    // higher): it shut down empty. That is where this load cuts it off, and
    // the reading it cut off at.
    const bool empty =
        (level_ <= 2 && level_ >= 1) || (minRaw_ > 100 && minRaw_ <= curve_.empty() + 1.5 && pct_ <= 60);
    if (empty && modelOn_ && minRaw_ > 100) {
      Step(now);
      Features peak = recent_;
      peak[kVibration] = std::max(peak[kVibration], vibPeak_);
      const double end = CutSoc(model_.Rate(peak));
      model_.UpdateSoc(end, kEmptyVar);
      // A whole discharge from full: the true charge along it is the share
      // of its drain still to come.
      if (sessFromFull_ && cycle_.size() >= 20 && cycleDrain_ > 0) {
        std::vector<std::pair<double, double>> pts;
        for (auto& [d, r] : cycle_) pts.push_back({100 - (100 - end) * d / cycleDrain_, r});
        curve_.LearnCycle(pts);
      }
      curve_.LearnEmpty(minRaw_);  // the reading it cut off at
      LearnDischarge(now, end);
      CloseSession(now, 'E');
    } else {
      CloseSession(now, 'D');
    }
    // Down to the cut-off (its last level, the reading at it): the line the
    // voltage followed, learned. (Its own test: a worn battery cuts off at
    // level 3 under a light load, which the one above misses.)
    const double rel = voltRel_ >= 0 ? voltRel_ : VoltRel(recent_);
    if (level_ >= 1 && level_ <= 3 && rawEma_ > 100 && rawEma_ - volt_.Cut(rel) < 4) LearnVolt(now);
  }
  state_ = PowerState::Unknown;
  rawTick_ = 0;
  Save();
}

}  // namespace app
