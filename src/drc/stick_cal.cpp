#include "drc/stick_cal.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <format>
#include <fstream>
#include <numbers>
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
constexpr char kEol = 10;  // (line end)
}  // namespace

StickCalibration::StickCalibration() {
  for (auto& g : gate_) std::fill(std::begin(g), std::end(g), 1.f);
}

// The edge's reach that way, between the two nearest of the 16 directions.
float StickCalibration::Gate(int k, double angle) const {
  constexpr double kStep = 2 * std::numbers::pi / 16;
  double f = angle / kStep;
  f -= std::floor(f / 16) * 16;  // 0..16
  const int i = (int)f % 16, j = (i + 1) % 16;
  const double t = f - std::floor(f);
  return (float)(gate_[k][i] * (1 - t) + gate_[k][j] * t);
}

void StickCalibration::SetManual(const Manual& m) {
  std::lock_guard l(manualMutex_);
  manual_ = m;
  manualPending_ = true;
  resetPending_[m.stick & 1] = false;
}

void StickCalibration::ResetManual(int k) {
  std::lock_guard l(manualMutex_);
  resetPending_[k & 1] = true;
  if (manualPending_ && (manual_.stick & 1) == (k & 1)) manualPending_ = false;
}

// What the UI asked for, at the next reading (the radio's thread).
void StickCalibration::TakeManual() {
  std::lock_guard l(manualMutex_);
  for (int k = 0; k < 2; ++k) {
    if (!resetPending_[k]) continue;
    resetPending_[k] = false;
    if (!hasManual_[k]) continue;
    for (int j = 0; j < 2; ++j) {
      Axis& a = axes_[2 * k + j];
      const Learned& b = before_[2 * k + j];
      a.center = b.known ? b.center : kNominal;
      a.known = b.known;
      a.lo = b.lo;
      a.hi = b.hi;
    }
    std::fill(std::begin(gate_[k]), std::end(gate_[k]), 1.f);
    still_[k] = {};
    hasManual_[k] = false;
    dirty_ = true;
    savedMs_ = 0;
    if (log_) log_(std::format("GamePad: {} stick calibration by hand reset", kStickName[k]));
  }
  if (!manualPending_) return;
  manualPending_ = false;
  const Manual& m = manual_;
  const int k = std::clamp(m.stick, 0, 1);
  for (int j = 0; j < 2; ++j) {
    Axis& a = axes_[2 * k + j];
    if (!hasManual_[k]) before_[2 * k + j] = {a.center, a.lo, a.hi, a.known};
    a.center = m.center[j];
    a.known = true;
    a.lo = std::clamp(m.travel[2 * j] * kTravelUse, 0.0, kMaxTravel);
    a.hi = std::clamp(m.travel[2 * j + 1] * kTravelUse, 0.0, kMaxTravel);
  }
  for (int j = 0; j < 16; ++j) gate_[k][j] = std::clamp(m.gate[j], 0.7f, 1.3f);
  still_[k] = {};
  hasManual_[k] = true;
  dirty_ = true;
  savedMs_ = 0;
  if (log_)
    log_(std::format("GamePad: {} stick calibrated by hand: centre {:.0f}, {:.0f}; travel x {:.0f}/{:.0f}, "
                     "y {:.0f}/{:.0f}",
                     kStickName[k], m.center[0], m.center[1], m.travel[0], m.travel[1], m.travel[2], m.travel[3]));
}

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
  for (int k = 0; k < 2; ++k) {
    if (!hasManual_[k]) continue;
    o += std::format("manual{}=1{}", k, kEol);
    for (int j = 0; j < 2; ++j) {
      const Learned& b = before_[2 * k + j];
      o += std::format("before{}={:.1f} {:.0f} {:.0f}{}", 2 * k + j, b.known ? b.center : 0.0, b.lo, b.hi, kEol);
    }
  }
  for (int k = 0; k < 2; ++k) {
    bool round = true;
    for (float g : gate_[k]) round = round && g == 1.f;
    if (round) continue;
    o += std::format("gate{}=", k);
    for (int j = 0; j < 16; ++j) o += std::format("{}{:.3f}", j ? " " : "", gate_[k][j]);
    o += '\n';
  }
  return o;
}

void StickCalibration::Parse(const std::string& text) {
  std::istringstream in(text);
  std::string line;
  while (std::getline(in, line)) {
    int i;
    double c, lo, hi;
    int flag;
    if (sscanf(line.c_str(), "manual%d=%d", &i, &flag) == 2 && i >= 0 && i < 2) {
      hasManual_[i] = flag != 0;
      continue;
    }
    if (sscanf(line.c_str(), "before%d=%lf %lf %lf", &i, &c, &lo, &hi) == 4 && i >= 0 && i < 4) {
      Learned& b = before_[i];
      b.known = c > 0 && std::abs(c - kNominal) < kNearNominal;
      b.center = b.known ? c : kNominal;
      b.lo = std::clamp(lo, 0.0, kMaxTravel);
      b.hi = std::clamp(hi, 0.0, kMaxTravel);
      continue;
    }
    if (line.rfind("gate", 0) == 0) {
      float g[16];
      int k;
      std::istringstream gs(line.substr(4));
      char eq = 0;
      if (!(gs >> k >> eq) || eq != '=' || k < 0 || k > 1) continue;
      int n = 0;
      while (n < 16 && gs >> g[n]) ++n;
      if (n == 16)
        for (int j = 0; j < 16; ++j) gate_[k][j] = std::clamp(g[j], 0.7f, 1.3f);
      continue;
    }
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
  TakeManual();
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
    // The edge reached a little short of (or past) straight ahead in some
    // directions: scaled so that the edge is full all around.
    const double r = std::hypot(f[0], f[1]), m = r / Gate(k, std::atan2(f[1], f[0]));
    const double dz = known ? kDeadZone : kDeadZoneUnknown;
    const double g = m <= dz ? 0 : std::min(1.0, (m - dz) / (1 - dz)) / r;
    *out[2 * k] = (float)(f[0] * g);
    *out[2 * k + 1] = (float)(f[1] * g);
  }
  Save(nowMs);
}

}  // namespace drc
