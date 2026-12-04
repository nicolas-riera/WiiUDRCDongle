// Time left and charge read straight off the voltage (see volt_track.h).
#include "battery/volt_track.h"

#include <algorithm>
#include <cmath>
#include <format>

namespace app::battery {

namespace {
constexpr double kInflatedMin = 8;     // the first minutes after unplugging read high: not learned from
constexpr double kPaceWindowMin = 15;  // this discharge's own pace, over that long
}

double VoltTrack::MinutesLeft(double raw, double rel) const {
  return std::max(0.0, raw - Cut(rel)) / PerMin(rel);
}

double VoltTrack::Pct(double raw, double rel) const {
  const double c = Cut(rel);
  if (full_ <= c + 1) return 0;
  return std::clamp(100 * (raw - c) / (full_ - c), 0.0, 100.0);
}

void VoltTrack::SessionStart() {
  seen_.clear();
  scale_ = 1;
}

void VoltTrack::Add(double minutes, double raw, double rel) {
  if (minutes < kInflatedMin || raw < 100) return;
  seen_.push_back({minutes, raw, Clamp(rel)});
  while (!seen_.empty() && seen_.front().t < minutes - kPaceWindowMin) seen_.erase(seen_.begin());
  if (seen_.size() < 20 || seen_.back().t - seen_.front().t < kPaceWindowMin * 0.8) return;
  // The reading's pace over the window (least squares), per unit of load.
  double n = 0, st = 0, sr = 0, stt = 0, str = 0, load = 0;
  for (const Seen& s : seen_) n += 1, st += s.t, sr += s.raw, stt += s.t * s.t, str += s.t * s.raw, load += s.rel;
  const double var = n * stt - st * st;
  if (var <= 1e-9) return;
  const double pace = -(n * str - st * sr) / var / (load / n);
  const double ratio = pace / slope_;
  if (ratio < 0.55 || ratio > 1.8) scale_ += (std::clamp(ratio, 0.1, 4.0) - scale_) * 0.3;
  else scale_ += (1 - scale_) * 0.3;
}

// The straight line the reading followed down to the cut-off, its load
// taken off: raw - lighter * (1 - rel) = cut + slope * rel * minutesLeft.
void VoltTrack::Learn(const std::vector<Point>& pts, bool fromFull) {
  if (pts.size() < 20) return;
  const double total = pts.front().minutesLeft;
  double n = 0, sx = 0, sy = 0, sxx = 0, sxy = 0, relSum = 0;
  for (const Point& p : pts) {
    relSum += Clamp(p.rel);
    if (total - p.minutesLeft < kInflatedMin) continue;
    const double x = Clamp(p.rel) * p.minutesLeft;
    const double y = p.raw - lighter_ * (1 - Clamp(p.rel));
    n += 1, sx += x, sy += y, sxx += x * x, sxy += x * y;
  }
  const double var = n * sxx - sx * sx;
  if (n < 12 || var <= 1e-6) return;
  const double slope = (n * sxy - sx * sy) / var;
  const double cut = (sy - slope * sx) / n;
  if (slope < 0.2 || slope > 1.5 || cut < 125 || cut > 155) return;  // (not a discharge this model reads)
  // Each new discharge counts as much as the ones before together, down to a quarter.
  const double w = std::max(0.25, 1.0 / (runs_ + 2));
  slope_ += (slope - slope_) * w;
  cut_ += (cut - cut_) * w;
  if (fromFull) {
    const double rel = relSum / pts.size();
    const double full = cut + lighter_ * (1 - Clamp(rel)) + slope * Clamp(rel) * total;
    if (full > cut + 5 && full < 200) full_ += (full - full_) * w;
  }
  ++runs_;
}

bool VoltTrack::Parse(const std::string& key, double v) {
  if (key == "voltSlope") slope_ = v;
  else if (key == "voltCut") cut_ = v;
  else if (key == "voltLighter") lighter_ = v;
  else if (key == "voltFull") full_ = v;
  else if (key == "voltRuns") runs_ = (int)v;
  else return false;
  return true;
}

std::string VoltTrack::Serialize() const {
  return std::format("voltSlope={}\nvoltCut={}\nvoltLighter={}\nvoltFull={}\nvoltRuns={}\n", slope_, cut_, lighter_,
                     full_, runs_);
}

}  // namespace app::battery
