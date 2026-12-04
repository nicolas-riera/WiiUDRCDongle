// Learning over the long term: each discharge that ran to the shut-down is
// read back from the history file and taught in hindsight (the drain weights,
// and what each level and reading was worth), and what was learned serves as
// evidence for the filter during the next ones.
#include "battery/tracker_internal.h"

#include <cstdio>
#include <fstream>
#include <string>

namespace app {

using namespace battery;
using namespace battery::detail;

namespace {
constexpr int64_t kRunGapS = 300;      // points further apart: not the same discharge
constexpr double kDischargeSd = 6;     // a whole discharge's drain, known to within 6 %
// Learned, not used yet: in the simulator (tests/battery_test.cpp, a worn
// battery on an S-shaped curve) the states as evidence made the shown
// percentage worse (6.5 % mean error against 5.0) and the whole-discharge
// update pulled the vibration weight off (1.86 against 1.2). To be tuned on
// the user's own discharges first (2026-11-25).
constexpr bool kUseLearned = false;
}  // namespace

// The last run of points on battery in the history file (a minute each, with
// the readings and the load since 2026-11-24).
std::vector<StatePoint> BatteryTracker::LastDischarge(bool* fromFull) const {
  struct Row {
    int64_t t;
    char st;
    StatePoint p;
  };
  std::vector<Row> rows;
  std::ifstream in(csv_);
  std::string line;
  while (std::getline(in, line)) {
    long long t;
    int pct, raw10 = 0, level = 0, soc10, cam = 0;
    char c;
    double screen = 0, vib = 0, spk = 0;
    const int n = sscanf(line.c_str(), "%lld,%d,%c,%d,%d,%d,%lf,%lf,%d,%lf", &t, &pct, &c, &raw10, &level, &soc10,
                         &screen, &vib, &cam, &spk);
    if (n < 3) continue;
    Row r{(int64_t)t, c, {}};
    if (n == 10) r.p = {(int64_t)t, level, raw10 / 10.0, {1, screen, vib, (double)cam, spk}};
    else r.p.t = t;
    rows.push_back(r);
  }
  *fromFull = false;
  size_t end = rows.size();
  while (end > 0 && rows[end - 1].st != 'B') --end;
  size_t begin = end;
  while (begin > 0 && rows[begin - 1].st == 'B' && (begin == end || rows[begin].t - rows[begin - 1].t <= kRunGapS))
    --begin;
  if (begin > 0 && rows[begin - 1].st == 'F' && rows[begin].t - rows[begin - 1].t <= 600) *fromFull = true;
  std::vector<StatePoint> pts;
  for (size_t i = begin; i < end; ++i)
    if (rows[i].p.level) pts.push_back(rows[i].p);
  // (points without the readings: a file from before they were kept)
  if (pts.size() < (end - begin) * 9 / 10) pts.clear();
  return pts;
}

void BatteryTracker::LearnDischarge(int64_t now, double end) {
  bool fromFull = false;
  std::vector<StatePoint> pts = LastDischarge(&fromFull);
  if (pts.size() < 10 || now - pts.back().t > kRunGapS) return;
  // From a confirmed full charge, the whole drain is known: it teaches the
  // weight of each load directly (a dim screen lasting 66 min where bright
  // ones lasted 38 tells the screen's share apart from the rest).
  if (fromFull && kUseLearned) {
    Features integral{};
    for (size_t i = 0; i + 1 < pts.size(); ++i) {
      const double dt = std::clamp((pts[i + 1].t - pts[i].t) / 60.0, 0.0, 3.0);
      for (int f = 0; f < kFeatures; ++f) integral[f] += pts[i].x[f] * dt;
    }
    model_.UpdateDischarge(integral, 100 - end, kDischargeSd * kDischargeSd);
  }
  states_.Learn(pts, end, fromFull, unplugT_, model_, usual_);
}

// The load against the pad at full brightness and nothing else, as the
// drain model weighs each feature (a dim screen: ~0.6).
double BatteryTracker::VoltRel(const Features& x) const {
  const double ref = model_.Rate(Features{1, 1, 0, 0, 0});
  return ref > 0 ? model_.Rate(x) / ref : 1;
}

// A discharge that ran to the shut-down (just now): its readings, minute by
// minute from the history file, against the minutes it had left.
void BatteryTracker::LearnVolt(int64_t now) {
  bool fromFull = false;
  const std::vector<StatePoint> pts = LastDischarge(&fromFull);
  if (pts.size() < 20 || now - pts.back().t > kRunGapS) return;
  const int64_t end = pts.back().t + 60;
  std::vector<VoltTrack::Point> v;
  for (const StatePoint& p : pts)
    if (p.raw > 100) v.push_back({(end - p.t) / 60.0, p.raw, VoltRel(p.x)});
  volt_.Learn(v, fromFull);
}

void BatteryTracker::UseLearnedStates(double rawAtUsual, double extra) {
  if (!kUseLearned) return;
  double z, var;
  // This micro-state of this level, as past discharges ended up showing it.
  lastStateSoc_ = -1;
  if (states_.Cell(level_, rawAtUsual, &z, &var)) {
    lastStateSoc_ = z;
    lastStateVar_ = var;
    lastStateRaw_ = rawAtUsual;
    model_.UpdateSoc(z, var, false);
  }
  // The pad has just entered a lower level (lasting): where that level
  // started, at this load, in past discharges.
  if (edgeLevel_ && warnLevel_ >= 1 && warnLevel_ < edgeLevel_ && states_.Edge(warnLevel_, extra, &z, &var))
    model_.UpdateSoc(z, var, false);
  edgeLevel_ = warnLevel_;
}

}  // namespace app
