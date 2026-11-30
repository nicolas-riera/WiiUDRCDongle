#include "drc/stick_cal.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <format>
#include <fstream>
#include <sstream>

namespace drc {

namespace {
constexpr double kNominal = 2050;     // the centre assumed until learned
constexpr double kNearNominal = 400;  // a centre further off is a stick held, not resting
constexpr double kDefaultTravel = 1000;  // full deflection until learned (the user's: 1130 to 1220)
constexpr double kTrustTravel = 800;  // a learned travel shorter than this was not a full push
constexpr double kMaxTravel = 1600;
constexpr double kTravelUse = 0.96;   // full a little before the furthest point reached
constexpr int kWindow = 64;           // ~0.35 s of reports
constexpr int kStillRange = 3;        // at rest the reading moves by a unit or two
constexpr double kNudge = 40;         // closer to the centre: refined at once
// The stick comes back to rest a few units from where it last rested (the
// user's: 1942 or 1975): the centre averages them.
constexpr double kNudgeWeight = 0.05;
constexpr double kStraight = 0.25;    // the other axis within this of its travel: a straight push
constexpr int64_t kFirstStillMs = 1000;  // no centre yet: still this long
constexpr int64_t kMoveStillMs = 3000;   // a centre far from the learned one: still this long
constexpr double kDeadZone = 0.06, kDeadZoneUnknown = 0.12;  // radial
constexpr int64_t kSaveEveryMs = 5000;

const char* kStickName[2] = {"left", "right"};
}  // namespace

// Full deflection that way (d: the reading's offset from the centre).
double StickCalibration::Travel(const Axis& a, double d) {
  const double t = d > 0 ? a.hi : a.lo;
  return t < kTrustTravel ? std::max(t, kDefaultTravel) : t;
}

void StickCalibration::SetFile(std::filesystem::path file, Logger log) {
  file_ = std::move(file);
  log_ = std::move(log);
  std::ifstream f(file_);
  std::stringstream ss;
  ss << f.rdbuf();
  Parse(ss.str());
}

std::string StickCalibration::Serialize() const {
  std::string o;
  for (int i = 0; i < 4; ++i)
    o += std::format("axis{}={:.1f} {:.0f} {:.0f}\n", i, axes_[i].known ? axes_[i].center : 0.0, axes_[i].lo,
                     axes_[i].hi);
  return o;
}

void StickCalibration::Parse(const std::string& text) {
  std::istringstream in(text);
  std::string line;
  while (std::getline(in, line)) {
    int i;
    double c, lo, hi;
    if (sscanf(line.c_str(), "axis%d=%lf %lf %lf", &i, &c, &lo, &hi) != 4 || i < 0 || i >= 4) continue;
    Axis& a = axes_[i];
    if (c > 0 && std::abs(c - kNominal) < kNearNominal) a.center = c, a.known = true;
    a.lo = std::clamp(lo, 0.0, kMaxTravel);
    a.hi = std::clamp(hi, 0.0, kMaxTravel);
  }
}

// A window over: the stick perfectly still near the middle is at rest.
void StickCalibration::Learn(int k, int64_t nowMs) {
  Axis* ax[2] = {&axes_[2 * k], &axes_[2 * k + 1]};
  Still& st = still_[k];
  double mean[2];
  bool still = true;
  for (int j = 0; j < 2; ++j) {
    mean[j] = ax[j]->winSum / ax[j]->winN;
    still = still && ax[j]->winMax - ax[j]->winMin <= kStillRange && std::abs(mean[j] - kNominal) < kNearNominal;
  }
  if (!still) {
    st.since = 0;
    return;
  }
  if (ax[0]->known && ax[1]->known && std::abs(mean[0] - ax[0]->center) < kNudge &&
      std::abs(mean[1] - ax[1]->center) < kNudge) {
    for (int j = 0; j < 2; ++j) {
      const double d = (mean[j] - ax[j]->center) * kNudgeWeight;
      ax[j]->center += d;
      if (std::abs(d) > 0.5) dirty_ = true;
    }
    st.since = 0;
    return;
  }
  // Away from the centre learned (or none yet): only once it stayed there.
  if (!st.since || std::abs(mean[0] - st.at[0]) > kStillRange || std::abs(mean[1] - st.at[1]) > kStillRange) {
    st.since = nowMs;
    st.at[0] = mean[0];
    st.at[1] = mean[1];
    return;
  }
  const bool first = !ax[0]->known || !ax[1]->known;
  if (nowMs - st.since < (first ? kFirstStillMs : kMoveStillMs)) return;
  if (log_)
    log_(std::format("GamePad: {} stick centre {} at {:.0f}, {:.0f}{}", kStickName[k], first ? "learned" : "moved",
                     mean[0], mean[1],
                     first ? "" : std::format(" (was {:.0f}, {:.0f})", ax[0]->center, ax[1]->center)));
  for (int j = 0; j < 2; ++j) {
    ax[j]->center = mean[j];
    ax[j]->known = true;
  }
  st.since = 0;
  dirty_ = true;
}

StickCalibration::~StickCalibration() {
  if (dirty_ && !file_.empty()) std::ofstream(file_, std::ios::binary | std::ios::trunc) << Serialize();
}

void StickCalibration::Save(int64_t nowMs) {
  if (!dirty_ || file_.empty() || nowMs - savedMs_ < kSaveEveryMs) return;
  savedMs_ = nowMs;
  dirty_ = false;
  std::ofstream(file_, std::ios::binary | std::ios::trunc) << Serialize();
}

void StickCalibration::Apply(InputState& s, int64_t nowMs) {
  for (int i = 0; i < 4; ++i) {
    Axis& a = axes_[i];
    const int raw = s.rawSticks[i];
    if (a.winN == 0) a.winMin = a.winMax = raw;
    a.winMin = std::min(a.winMin, raw);
    a.winMax = std::max(a.winMax, raw);
    a.winSum += raw;
    ++a.winN;
    // The travel: the furthest it went, three readings alike (no glitch),
    // pushed straight (the other axis near its centre: a diagonal stops
    // short of each axis's end on the round gate).
    const Axis& o = axes_[i ^ 1];
    const double od = s.rawSticks[i ^ 1] - o.center;
    if (a.known && o.known && std::abs(od) < kStraight * Travel(o, od) && a.prev[0] >= 0 &&
        std::abs(raw - a.prev[0]) <= 8 && std::abs(raw - a.prev[1]) <= 8) {
      const double e = std::min<double>(std::abs(raw - a.center), kMaxTravel / kTravelUse) * kTravelUse;
      double& t = raw > a.center ? a.hi : a.lo;
      if (e > t + 1) {
        t = e;
        dirty_ = true;
      }
    }
    a.prev[1] = a.prev[0];
    a.prev[0] = raw;
  }
  for (int k = 0; k < 2; ++k) {
    if (axes_[2 * k].winN >= kWindow) {
      Learn(k, nowMs);
      for (int j = 0; j < 2; ++j) {
        Axis& a = axes_[2 * k + j];
        a.winN = 0;
        a.winSum = 0;
      }
    }
  }
  // Each half of each axis scaled to its own travel; the dead zone and the
  // limit round (the gate is round), the dead zone taken off the travel so
  // the value grows from 0 instead of jumping.
  float* out[4] = {&s.lx, &s.ly, &s.rx, &s.ry};
  for (int k = 0; k < 2; ++k) {
    double f[2];
    bool known = true;
    for (int j = 0; j < 2; ++j) {
      const Axis& a = axes_[2 * k + j];
      const double d = s.rawSticks[2 * k + j] - a.center;
      f[j] = d / Travel(a, d);
      known = known && a.known;
    }
    const double m = std::hypot(f[0], f[1]);
    const double dz = known ? kDeadZone : kDeadZoneUnknown;
    const double g = m <= dz ? 0 : std::min(1.0, (m - dz) / (1 - dz)) / m;
    *out[2 * k] = (float)(f[0] * g);
    *out[2 * k + 1] = (float)(f[1] * g);
  }
  Save(nowMs);
}

}  // namespace drc
