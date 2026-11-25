#include "battery/state_map.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <format>

namespace app::battery {

namespace {
constexpr double kKeep = 0.75;          // what the discharges so far still weigh against a new one
constexpr double kInflatedS = 900;      // after a charge, readings stay high this long: not learned
constexpr double kMaxStepMin = 3;       // a longer gap between two points is not drained through
constexpr double kMinCellW = 2;         // minutes seen (after fading) before a state is trusted
constexpr double kCellFloorVar = 4;     // (2 %)^2: the hindsight itself is not exact
constexpr double kEdgeFloorVar = 9;     // (3 %)^2
}  // namespace

void StateMap::Stat::Add(double v, double wt) {
  if (wt <= 0) return;
  const double nw = w + wt, d = v - mean;
  mean += d * wt / nw;
  m2 += wt * d * (v - mean);
  w = nw;
}

void StateMap::Line::Add(double ex, double soc, double wt) {
  w += wt, x += wt * ex, xx += wt * ex * ex, y += wt * soc, xy += wt * ex * soc, yy += wt * soc * soc;
}

int StateMap::Learn(const std::vector<StatePoint>& pts, double endSoc, bool fromFull, int64_t unplugT,
                    const DrainModel& m, const Features& usual) {
  const size_t n = pts.size();
  if (n < 10) return 0;
  // The drain of each minute, at the rates learned so far.
  std::vector<double> drain(n, 0);
  double total = 0;
  for (size_t i = 0; i + 1 < n; ++i) {
    const double dt = std::clamp((pts[i + 1].t - pts[i].t) / 60.0, 0.0, kMaxStepMin);
    drain[i] = std::max(0.0, m.Rate(pts[i].x)) * dt;
    total += drain[i];
  }
  if (total < 5) return 0;
  // From a confirmed full charge the whole of it went: that fixes the scale
  // (the rates themselves are off by as much as the model still is).
  const double scale = fromFull ? std::clamp((100 - endSoc) / total, 0.5, 2.0) : 1.0;

  for (auto& [k, c] : cells_) c.Scale(kKeep);
  for (auto& e : edges_) e.Scale(kKeep);
  const double usualRate = m.Rate(usual);
  double left = endSoc;
  std::vector<double> soc(n);
  for (size_t i = n; i-- > 0;) {
    left += drain[i] * scale;
    soc[i] = std::min(100.0, left);
  }
  int learned = 0;
  for (size_t i = 0; i < n; ++i) {
    const StatePoint& p = pts[i];
    if (p.level < 1 || p.level > 6 || p.raw < 100) continue;
    if (unplugT && p.t - unplugT < kInflatedS) continue;
    const double extra = m.Rate(p.x) - usualRate;
    const double wt = i + 1 < n ? std::clamp((pts[i + 1].t - p.t) / 60.0, 0.0, kMaxStepMin) : 1.0;
    cells_[Key(p.level, p.raw + m.rho() * extra)].Add(soc[i], wt);
    ++learned;
    // The pad entering a lower level (and staying there: a dip under load
    // flickers it).
    if (i > 0 && p.level < pts[i - 1].level && (i + 1 >= n || pts[i + 1].level <= p.level))
      edges_[p.level].Add(extra, soc[i], 1);
  }
  ++discharges_;
  return learned;
}

bool StateMap::Cell(int level, double rawAtUsual, double* soc, double* var) const {
  // The state and its neighbours (half a raw unit either side), these
  // counting half.
  const int k = Key(level, rawAtUsual);
  double w = 0, sum = 0, sq = 0, spread = 0;
  for (int d = -1; d <= 1; ++d) {
    auto it = cells_.find(k + d);
    if (it == cells_.end() || it->second.w <= 0) continue;
    const double wt = it->second.w * (d ? 0.5 : 1);
    w += wt;
    sum += wt * it->second.mean;
    sq += wt * it->second.mean * it->second.mean;
    spread += wt * it->second.Var();
  }
  if (w < kMinCellW) return false;
  const double mean = sum / w;
  *soc = mean;
  // Its spread (the same state at different charges, other days), the spread
  // between the neighbours, and fewer minutes seen: less sure.
  *var = spread / w + std::max(0.0, sq / w - mean * mean) + kCellFloorVar + 36 / w;
  return true;
}

bool StateMap::Edge(int level, double extra, double* soc, double* var) const {
  if (level < 1 || level > 6) return false;
  const Line& e = edges_[level];
  if (e.w < 0.9) return false;
  const double mx = e.x / e.w, my = e.y / e.w;
  const double vx = e.xx / e.w - mx * mx, vy = std::max(0.0, e.yy / e.w - my * my);
  double b = 0;
  // A slope once loads far enough apart were seen at that edge (more charge
  // left when a heavier load sags it there sooner).
  if (e.w >= 1.8 && vx > 0.01) b = std::clamp((e.xy / e.w - mx * my) / vx, -10.0, 40.0);
  *soc = std::clamp(my + b * (extra - mx), 0.0, 100.0);
  const double resid = std::max(0.0, vy - b * b * vx);
  *var = resid + kEdgeFloorVar + 50 / e.w;
  return true;
}

std::string StateMap::Serialize() const {
  std::string o = std::format("stateDischarges={}\n", discharges_);
  for (auto& [k, c] : cells_)
    if (c.w >= 0.05) o += std::format("stateCell{}={:.4f},{:.3f},{:.4f}\n", k, c.w, c.mean, c.m2);
  for (int l = 1; l <= 6; ++l) {
    const Line& e = edges_[l];
    if (e.w > 0)
      o += std::format("stateEdge{}={:.4f},{:.5f},{:.5f},{:.4f},{:.5f},{:.4f}\n", l, e.w, e.x, e.xx, e.y, e.xy, e.yy);
  }
  return o;
}

bool StateMap::Parse(const std::string& k, const std::string& v) {
  int i;
  if (k == "stateDischarges") {
    discharges_ = atoi(v.c_str());
    return true;
  }
  if (sscanf(k.c_str(), "stateCell%d", &i) == 1) {
    Stat c;
    if (sscanf(v.c_str(), "%lf,%lf,%lf", &c.w, &c.mean, &c.m2) == 3 && c.w > 0 && std::isfinite(c.mean))
      cells_[i] = c;
    return true;
  }
  if (sscanf(k.c_str(), "stateEdge%d", &i) == 1) {
    Line e;
    if (i >= 1 && i <= 6 && sscanf(v.c_str(), "%lf,%lf,%lf,%lf,%lf,%lf", &e.w, &e.x, &e.xx, &e.y, &e.xy, &e.yy) == 6)
      edges_[i] = e;
    return true;
  }
  return false;
}

}  // namespace app::battery
