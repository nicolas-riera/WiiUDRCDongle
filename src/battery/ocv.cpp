#include "battery/ocv.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <format>

namespace app::battery {

namespace {
constexpr int K = OcvCurve::kKnots;
// The user's pad, relaxed, at its usual load (see ocv.h).
constexpr double kDefault[K] = {141.5, 143.8, 145.3, 147.6, 149.4, 151.8, 153.8, 155.6, 157.2, 158.6, 160};
constexpr double kLearn = 0.5;  // weight of a new cycle against what was learned
}  // namespace

OcvCurve::OcvCurve() { std::copy(kDefault, kDefault + K, raw_.begin()); }

double OcvCurve::Raw(double s) const {
  s = std::clamp(s, 0.0, 100.0);
  for (int i = 1; i < K; ++i)
    if (s <= kSoc[i]) return raw_[i - 1] + (raw_[i] - raw_[i - 1]) * (s - kSoc[i - 1]) / (kSoc[i] - kSoc[i - 1]);
  return raw_[K - 1];
}

double OcvCurve::Slope(double s) const {
  const double a = std::clamp(s - 3, 0.0, 94.0), b = a + 6;
  return std::max(0.02, (Raw(b) - Raw(a)) / 6);
}

double OcvCurve::Soc(double raw) const {
  if (raw <= raw_[0]) return 0;
  for (int i = 1; i < K; ++i)
    if (raw <= raw_[i])
      return kSoc[i - 1] + (kSoc[i] - kSoc[i - 1]) * (raw - raw_[i - 1]) / std::max(1e-6, raw_[i] - raw_[i - 1]);
  return 100;
}

void OcvCurve::Monotonic() {
  for (int i = 1; i < K; ++i) raw_[i] = std::max(raw_[i], raw_[i - 1] + 0.2);
}

void OcvCurve::LearnEmpty(double raw) {
  if (raw < 120 || raw > 160) return;
  // The bottom moves, the knots above it less and less.
  const double d = (raw - raw_[0]) * kLearn;
  static const double kFade[] = {1, 0.75, 0.5, 0.25};
  for (int i = 0; i < 4; ++i) raw_[i] += d * kFade[i];
  Monotonic();
}

void OcvCurve::LearnTop(double s, double raw) {
  if (s < 70 || raw < 130 || raw > 190) return;
  const double d = (raw - Raw(s)) * kLearn;
  for (int i = 0; i < K; ++i)
    if (kSoc[i] >= 62) raw_[i] += d * std::min(1.0, (kSoc[i] - 49) / (s - 49));
  Monotonic();
}

void OcvCurve::LearnCycle(const std::vector<std::pair<double, double>>& pts) {
  // Each knot: the mean reading of the points around it.
  for (int i = 0; i < K; ++i) {
    const double lo = i ? (kSoc[i - 1] + kSoc[i]) / 2 : -1, hi = i + 1 < K ? (kSoc[i] + kSoc[i + 1]) / 2 : 101;
    double sum = 0;
    int n = 0;
    for (auto& [s, r] : pts)
      if (s > lo && s <= hi) sum += r, ++n;
    if (n >= 2) raw_[i] += (sum / n - raw_[i]) * kLearn;
  }
  Monotonic();
}

std::string OcvCurve::Serialize() const {
  std::string o;
  for (int i = 0; i < K; ++i) o += std::format("ocv{}={}\n", i, raw_[i]);
  return o;
}

bool OcvCurve::Parse(const std::string& k, double v) {
  int i;
  char rest;
  if (sscanf(k.c_str(), "ocv%d%c", &i, &rest) != 1 || i < 0 || i >= K) return false;
  if (std::isfinite(v) && v > 100 && v < 200) raw_[i] = v;
  Monotonic();
  return true;
}

}  // namespace app::battery
