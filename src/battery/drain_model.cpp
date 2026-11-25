#include "battery/drain_model.h"

#include <algorithm>
#include <cmath>
#include <format>

namespace app::battery {

namespace {
constexpr int N = DrainModel::N;

// A new pad (1500 mAh, ~5.5 Wh; 1 W is ~0.3 % per minute): ~1 W of base, the
// backlight up to ~0.5 W, the motor ~0.6 W, the camera ~0.25 W, the speaker
// ~0.3 W. About 3.5 h at the usual brightness. Wide spreads: the user's
// battery may be far from new (health is learned through the base).
constexpr double kPrior[N] = {0, 0.30, 0.15, 0.20, 0.08, 0.10, 2.5};
constexpr double kPriorSd[N] = {0, 0.40, 0.15, 0.35, 0.10, 0.10, 1.5};
constexpr double kMin[N] = {0, 0.05, 0, 0, 0, 0, 0};
constexpr double kMax[N] = {100, 4, 2, 5, 1.5, 1.5, 20};
// Drift of the weights per minute on battery, relative to their prior spread
// (ageing, uses the features do not capture): ~25 % of it over 10 h of use.
constexpr double kDrift = 0.008;
constexpr double kSocNoisePerMin = 0.3;  // unmodelled load, %^2 per minute

double& At(std::array<double, N * N>& m, int i, int j) { return m[i * N + j]; }
double At(const std::array<double, N * N>& m, int i, int j) { return m[i * N + j]; }
}  // namespace

DrainModel::DrainModel() {
  for (int i = 0; i < N; ++i) {
    th_[i] = kPrior[i];
    At(P_, i, i) = kPriorSd[i] * kPriorSd[i];
  }
  th_[kS] = 50;
  At(P_, kS, kS) = 2500;
}

void DrainModel::SeedBase(double rate, const Features& usual) {
  double other = 0;
  for (int f = 1; f < kFeatures; ++f) other += th_[kW + f] * usual[f];
  const double base = std::clamp(rate - other, kMin[kW], 2.0);
  th_[kW] = (kPrior[kW] + base) / 2;  // halfway: that figure came from a cruder estimate
  At(P_, kW, kW) = std::max(At(P_, kW, kW), std::pow(0.5 * th_[kW], 2));
  CapToPrior();
}

void DrainModel::StartSession(double soc, double var) {
  th_[kS] = std::clamp(soc, 0.0, 100.0);
  for (int j = 0; j < N; ++j) At(P_, kS, j) = At(P_, j, kS) = 0;
  At(P_, kS, kS) = std::max(var, 0.25);
}

double DrainModel::Rate(const Features& x) const {
  double r = 0;
  for (int f = 0; f < kFeatures; ++f) r += th_[kW + f] * x[f];
  return r;
}

double DrainModel::RateSd(const Features& x) const {
  double v = 0;
  for (int i = 0; i < kFeatures; ++i)
    for (int j = 0; j < kFeatures; ++j) v += x[i] * x[j] * At(P_, kW + i, kW + j);
  return std::sqrt(std::max(0.0, v));
}

void DrainModel::Predict(double dt, const Features& x) {
  if (dt <= 0) return;
  // s' = s - (w . x) dt: F is the identity but for row s.
  std::array<double, N> f{};  // row s of F
  f[kS] = 1;
  for (int i = 0; i < kFeatures; ++i) f[kW + i] = -x[i] * dt;
  th_[kS] -= Rate(x) * dt;
  // P' = F P F^T + Q, F differing from I in row s only.
  std::array<double, N> fp{};  // (F P) row s
  for (int j = 0; j < N; ++j)
    for (int k = 0; k < N; ++k) fp[j] += f[k] * At(P_, k, j);
  double ss = 0;
  for (int k = 0; k < N; ++k) ss += fp[k] * f[k];
  for (int j = 0; j < N; ++j) At(P_, kS, j) = At(P_, j, kS) = fp[j];
  At(P_, kS, kS) = ss + kSocNoisePerMin * dt;
  for (int i = kW; i < N; ++i) At(P_, i, i) += std::pow(kPriorSd[i] * kDrift, 2) * dt;
  CapToPrior();
  minutes_ += dt;
  Constrain();
}

// h = curve(s) - rho (P(x) - P(usual)):
//   dh/ds = curve'(s), dh/dw_i = -rho (x_i - u_i), dh/drho = -(P(x) - P(usual))
// At the usual load the sag plays no part: it cannot explain a drift.
double DrainModel::UpdateVoltage(double raw, double var, const Features& x, const Features& usual, const OcvCurve& c) {
  const double extra = Rate(x) - Rate(usual);
  const double h = c.Raw(th_[kS]) - th_[kRho] * extra;
  std::array<double, N> H{};
  H[kS] = c.Slope(th_[kS]);
  for (int i = 0; i < kFeatures; ++i) H[kW + i] = -th_[kRho] * (x[i] - usual[i]);
  H[kRho] = -extra;
  double hph = 0;
  for (int i = 0; i < N; ++i)
    for (int j = 0; j < N; ++j) hph += H[i] * At(P_, i, j) * H[j];
  const double nu = raw - h, s = hph + var;
  // Robust: a reading far off (a glitch, a motor burst) counts for less.
  const double nis = nu * nu / s;
  const double r = nis > 9 ? var + (s * nis / 9 - s) : var;
  Update(H, nu, r);
  return nu / std::sqrt(s);
}

void DrainModel::UpdateSoc(double z, double var, bool learn) {
  std::array<double, N> H{};
  H[kS] = 1;
  Update(H, z - th_[kS], var, learn);
}

void DrainModel::UpdateDischarge(const Features& integral, double total, double var) {
  std::array<double, N> H{};
  double expected = 0;
  for (int f = 0; f < kFeatures; ++f) {
    H[kW + f] = integral[f];
    expected += th_[kW + f] * integral[f];
  }
  if (expected <= 0 || total <= 0) return;
  Update(H, total - expected, var);
}

void DrainModel::Update(const std::array<double, N>& H, double nu, double r, bool learn) {
  std::array<double, N> ph{};  // P H^T
  for (int i = 0; i < N; ++i)
    for (int j = 0; j < N; ++j) ph[i] += At(P_, i, j) * H[j];
  double s = r;
  for (int i = 0; i < N; ++i) s += H[i] * ph[i];
  if (s <= 0) return;
  std::array<double, N> K{};
  for (int i = 0; i < N; ++i) K[i] = learn || i == kS ? ph[i] / s : 0;  // (a gain of 0: those stay as they are)
  for (int i = 0; i < N; ++i) th_[i] += K[i] * nu;
  // Joseph form, P = (I - K H) P (I - K H)^T + K r K^T: stays symmetric and
  // positive whatever the rounding.
  std::array<double, N * N> A{}, AP{}, out{};
  for (int i = 0; i < N; ++i)
    for (int j = 0; j < N; ++j) At(A, i, j) = (i == j ? 1 : 0) - K[i] * H[j];
  for (int i = 0; i < N; ++i)
    for (int j = 0; j < N; ++j) {
      double v = 0;
      for (int k = 0; k < N; ++k) v += At(A, i, k) * At(P_, k, j);
      At(AP, i, j) = v;
    }
  for (int i = 0; i < N; ++i)
    for (int j = i; j < N; ++j) {
      double v = 0;
      for (int k = 0; k < N; ++k) v += At(AP, i, k) * At(A, j, k);
      v += K[i] * r * K[j];
      At(out, i, j) = At(out, j, i) = v;
    }
  P_ = out;
  Constrain();
}

void DrainModel::Loosen(double factor) {
  const double k = std::sqrt(std::max(1.0, factor));
  for (int i = kW; i < N; ++i)
    for (int j = 0; j < N; ++j) {
      At(P_, i, j) *= k;
      At(P_, j, i) *= k;
    }
  CapToPrior();
}

// The spread of a weight never exceeds its prior one (a feature never used
// would otherwise grow without bound). Scaling row and column keeps P valid.
void DrainModel::CapToPrior() {
  for (int i = kW; i < N; ++i) {
    const double cap = kPriorSd[i] * kPriorSd[i];
    if (At(P_, i, i) <= cap) continue;
    const double k = std::sqrt(cap / At(P_, i, i));
    for (int j = 0; j < N; ++j) {
      At(P_, i, j) *= k;
      At(P_, j, i) *= k;
    }
  }
}

void DrainModel::Constrain() {
  th_[kS] = std::clamp(th_[kS], 0.0, 100.0);
  for (int i = kW; i < N; ++i) th_[i] = std::clamp(th_[i], kMin[i], kMax[i]);
}

std::string DrainModel::Serialize() const {
  std::string o = std::format("drainMinutes={}\n", minutes_);
  for (int i = kW; i < N; ++i) o += std::format("drainW{}={}\n", i, th_[i]);
  for (int i = kW; i < N; ++i)
    for (int j = i; j < N; ++j) o += std::format("drainP{}_{}={}\n", i, j, At(P_, i, j));
  return o;
}

bool DrainModel::Parse(const std::string& k, double v) {
  int i = 0, j = 0;
  if (k == "drainMinutes") {
    minutes_ = v;
  } else if (sscanf(k.c_str(), "drainW%d", &i) == 1 && i >= kW && i < N && k.find('_') == std::string::npos) {
    th_[i] = std::isfinite(v) ? std::clamp(v, kMin[i], kMax[i]) : kPrior[i];
  } else if (sscanf(k.c_str(), "drainP%d_%d", &i, &j) == 2 && i >= kW && j >= i && j < N) {
    if (std::isfinite(v)) At(P_, i, j) = At(P_, j, i) = v;
  } else {
    return false;
  }
  return true;
}

}  // namespace app::battery
