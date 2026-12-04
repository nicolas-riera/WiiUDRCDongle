// Persistence (battery.ini, battery.csv), the history and the figures shown.
#include "battery/tracker_internal.h"

#include <cmath>
#include <cstdio>
#include <format>
#include <fstream>
#include <string>

namespace app {

using namespace battery;
using namespace battery::detail;

void BatteryTracker::Reset() {
  learned_ = {};
  model_ = DrainModel();
  curve_ = OcvCurve();
  states_ = StateMap();
  usual_ = {1, 0.8, 0.03, 0, 0.05};
  history_.clear();
  std::error_code ec;
  std::filesystem::remove(csv_, ec);
  const auto sessionsCsv = ini_.parent_path() / L"battery_sessions.csv";
  std::filesystem::remove(sessionsCsv, ec);
  sessions_ = SessionLog(sessionsCsv);
  modelOn_ = false;
  chargePct_ = -1;
  chargeT_ = 0;
  lastSoc_ = -1;
  lastVar_ = 0;
  unplugT_ = 0;
  leftRaw_ = 0;
  chargeDoneT_ = 0;
  lastRecord_ = 0;
  seedRate_ = 0;
  Save();
}

// A point a minute: the graph's, and the readings behind it (raw x10, level,
// estimate x10, the load) for looking into the battery later.
void BatteryTracker::Record(int64_t now, bool force) {
  if (!force && now - lastRecord_ < 60) return;
  lastRecord_ = now;
  BatteryPoint p{now, state_ == PowerState::Battery ? pct_ : state_ == PowerState::Full ? 100 : -1, state_};
  history_.push_back(p);
  // The load over the minute (the motor runs in bursts: the last sample is
  // either 0 or 1), what the learning reads back.
  Features x = lastX_;
  if (recS_ > 0)
    for (int k = 0; k < kFeatures; ++k) x[k] = recX_[k] / recS_;
  recX_ = {};
  recS_ = 0;
  if (FILE* f = _wfopen(csv_.c_str(), L"ab")) {
    // (then the time left shown, the cut-off reading it went down to, the rate seen:
    // to look into the estimate later)
    double span = 0;
    const double seen = state_ == PowerState::Battery ? ObservedRate(now, &span) : -1;
    fprintf(f, "%lld,%d,%c,%d,%d,%d,%.2f,%.3f,%d,%.3f,%d,%.1f,%.3f\n", (long long)p.t, p.pct, StateChar(p.state),
            (int)std::lround(rawEma_ * 10), (int)level_,
            state_ == PowerState::Battery && modelOn_ ? (int)std::lround(model_.soc() * 10) : -1, x[kScreen],
            x[kVibration], (int)std::lround(x[kCamera]), x[kSpeaker],
            state_ == PowerState::Battery ? (int)std::lround(minutesLeft_) : -1, cutShown_, seen);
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
  s.learnedHours = model_.learnedMinutes() / 60;
  const double usual = std::max(0.02, model_.Rate(usual_));
  if (model_.learnedMinutes() >= 30) s.fullMinutes = (int)std::lround(100 / usual);
  // A full charge in use (the usual load drawn meanwhile).
  if (learned_.chargePctPerH > 0) {
    const double fast = ChargeNetPerH(0, model_.Rate(usual_));
    s.chargeMinutes = (int)std::lround((kTaperPct / fast + (100 - kTaperPct) / (fast * kTaperFactor)) * 60);
  }
  s.healthPct = HealthPct();
  for (int f = 0; f < kFeatures; ++f) s.share[f] = model_.weight(f) * usual_[f] / usual;
  s.fastSessions = sessions_.FlaggedSince(Now() - 7 * 24 * 3600, 'H');
  return s;
}

void BatteryTracker::Load() {
  std::ifstream in(ini_);
  std::string line;
  bool haveModel = false, haveCurve = false;
  double oldMin = 0, oldPct = 0, oldEmpty = 0, oldCharge = 0;
  while (std::getline(in, line)) {
    auto eq = line.find('=');
    if (eq == std::string::npos) continue;
    std::string k = line.substr(0, eq);
    double d = atof(line.c_str() + eq + 1);
    if (states_.Parse(k, line.substr(eq + 1)) || volt_.Parse(k, d)) continue;
    if (model_.Parse(k, d)) haveModel = true;
    else if (curve_.Parse(k, d)) haveCurve = true;
    else if (k == "chargerPctPerH") learned_.chargePctPerH = d;
    else if (k == "chargePctPerH") oldCharge = d;  // (older file: in use, the drain taken off)
    else if (k == "chargeSessions") learned_.chargeSessions = (int)d;
    else if (k == "rawEmpty") oldEmpty = d;  // (older file: the reading at shutdown)
    else if (k == "drainMin") oldMin = d;
    else if (k == "drainPct") oldPct = d;
    else if (k.starts_with("usual") && k.size() == 6 && k[5] >= '0' && k[5] < '0' + kFeatures) usual_[k[5] - '0'] = d;
    else if (k == "lastT") lastT_ = (int64_t)d;
    else if (k == "lastState") lastState_ = CharState(line[eq + 1]);
    else if (k == "lastPct") lastPct_ = (int)d;
    else if (k == "chargeT") chargeT_ = (int64_t)d;
    else if (k == "chargePct") chargePct_ = (int)d;
    else if (k == "chargeEst") chargeEst_ = d;
    else if (k == "lastSoc") lastSoc_ = d;
    else if (k == "lastVar") lastVar_ = d;
    else if (k == "unplugT") unplugT_ = (int64_t)d;
    else if (k == "leftRaw") leftRaw_ = d;
    else if (k == "chargeDoneT") chargeDoneT_ = (int64_t)d;
  }
  // An older file: its single drain figure loosely seeds the base, its
  // shut-down reading the bottom of the curve.
  if (!haveModel && oldMin >= 30 && oldPct > 0) model_.SeedBase(oldPct / oldMin, usual_);
  if (!haveCurve && oldEmpty) curve_.LearnEmpty(oldEmpty);
  if (!learned_.chargePctPerH && oldCharge > 0) learned_.chargePctPerH = oldCharge + model_.Rate(usual_) * 60 / kFullRateFactor;

  int64_t since = Now() - kKeepHistoryS;
  size_t total = 0;
  std::vector<std::string> kept;
  {
    std::ifstream h(csv_);
    while (std::getline(h, line)) {
      ++total;
      long long t;
      int pct;
      char c;
      if (sscanf(line.c_str(), "%lld,%d,%c", &t, &pct, &c) == 3 && t >= since) {
        history_.push_back({(int64_t)t, pct, CharState(c)});
        kept.push_back(line);
      }
    }
  }
  if (total > history_.size() + 1000) {  // trim old points (the lines kept whole)
    if (FILE* f = _wfopen(csv_.c_str(), L"wb")) {
      for (auto& l : kept) fprintf(f, "%s\n", l.c_str());
      fclose(f);
    }
  }
}

void BatteryTracker::Save() const {
  std::string o = model_.Serialize();
  o += curve_.Serialize();
  o += states_.Serialize();
  o += volt_.Serialize();
  o += std::format("chargerPctPerH={}\nchargeSessions={}\n", learned_.chargePctPerH, learned_.chargeSessions);
  for (int f = 0; f < kFeatures; ++f) o += std::format("usual{}={}\n", f, usual_[f]);
  o += std::format(
      "lastT={}\nlastState={}\nlastPct={}\nchargeT={}\nchargePct={}\nchargeEst={}\nlastSoc={}\nlastVar={}\nunplugT={}\n"
      "chargeDoneT={}\nleftRaw={}\n",
      lastT_, StateChar(lastState_), lastPct_, chargeT_, chargePct_, chargeEst_, lastSoc_, lastVar_, unplugT_, chargeDoneT_,
      leftRaw_);
  std::ofstream(ini_, std::ios::binary | std::ios::trunc) << o;
}

}  // namespace app
