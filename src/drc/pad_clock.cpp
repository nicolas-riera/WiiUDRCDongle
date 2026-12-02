#include "drc/pad_clock.h"

#include <cmath>
#include <vector>

namespace drc {

void PadClock::Reset() {
  std::lock_guard l(mu_);
  samples_.clear();
  lastN_ = -1;
}

void PadClock::Add(uint16_t seq, uint64_t tsf, double ourUs) {
  if (!tsf) return;
  std::lock_guard l(mu_);
  int64_t n = seq;
  if (lastN_ >= 0) {
    const int16_t d = (int16_t)(seq - (uint16_t)lastN_);
    // (a pad reconnecting starts over: a jump back or far ahead starts a new line)
    if (d <= 0 || d > 2000 || (!samples_.empty() && tsf < samples_.back().tsf)) samples_.clear(), n = seq;
    else n = lastN_ + d;
  }
  lastN_ = n;
  samples_.push_back({n, tsf, ourUs});
  while (samples_.size() > 20000) samples_.pop_front();
}

double PadClock::Fit::atTsf(uint64_t tsf, int reports) const {
  const double d = (double)(int64_t)(tsf - t0) - t0Frac, c = periodUs * reports;
  const double r = std::fmod(d, c);
  return r < 0 ? r + c : r;
}

PadClock::Fit PadClock::Get(double windowS) const {
  Fit f;
  std::vector<Sample> s;
  {
    std::lock_guard l(mu_);
    if (samples_.size() < 200) return f;
    const uint64_t from = samples_.back().tsf - (uint64_t)(windowS * 1e6);
    for (auto it = samples_.rbegin(); it != samples_.rend() && it->tsf >= from; ++it) s.push_back(*it);
  }
  if (s.size() < 200) return f;
  const int64_t n0 = s.back().n;
  const uint64_t t0 = s.back().tsf;
  auto lsq = [&](const std::vector<std::pair<double, double>>& pts, double& slope, double& icpt) {
    double sx = 0, sy = 0, sxx = 0, sxy = 0;
    for (auto& [x, y] : pts) sx += x, sy += y, sxx += x * x, sxy += x * y;
    const double m = (double)pts.size(), den = m * sxx - sx * sx;
    if (den <= 0) return false;
    slope = (m * sxy - sx * sy) / den;
    icpt = (sy - slope * sx) / m;
    return true;
  };
  // The earliest arrival of each ~0.5 s (90 reports): the reports that waited
  // least. Fitted on the TSF, then on our clock with the same reports.
  std::vector<std::pair<double, double>> pts;
  for (auto& x : s) pts.emplace_back((double)(x.n - n0), (double)(int64_t)(x.tsf - t0));
  double slope = 0, icpt = 0;
  if (!lsq(pts, slope, icpt)) return f;
  std::vector<size_t> picked;
  for (int pass = 0; pass < 2; ++pass) {
    std::vector<std::pair<double, double>> mins;
    picked.clear();
    const double span = pts.front().first;  // (newest first)
    for (double b = 0; b <= span; b += 90) {
      double bestR = 1e18;
      size_t best = 0;
      for (size_t i = 0; i < pts.size(); ++i)
        if (pts[i].first >= b && pts[i].first < b + 90) {
          const double r = pts[i].second - slope * pts[i].first;
          if (r < bestR) bestR = r, best = i;
        }
      if (bestR < 1e17) mins.push_back(pts[best]), picked.push_back(best);
    }
    if (mins.size() < 8 || !lsq(mins, slope, icpt)) return f;
  }
  std::vector<std::pair<double, double>> ours;
  for (size_t i : picked) ours.emplace_back(pts[i].first, s[i].ourUs - s.back().ourUs);
  double oslope = 0, oicpt = 0;
  if (!lsq(ours, oslope, oicpt)) return f;
  f.periodOurUs = oslope;
  f.ok = slope > 4000 && slope < 7000;
  f.periodUs = slope;
  f.count = (int)s.size();
  f.spanS = (double)(int64_t)(s.front().tsf - t0) / 1e6;
  f.t0 = t0;
  f.t0Frac = icpt;
  return f;
}

}  // namespace drc
