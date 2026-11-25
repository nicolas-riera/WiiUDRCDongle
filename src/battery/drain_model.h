#pragma once
// What drains the GamePad's battery, learned from the pad's own readings.
//
// An extended Kalman filter over seven numbers:
//   s        this session's state of charge (%)
//   w[0..4]  drain per load feature, % per minute: base (radio, chips),
//            screen backlight (at full brightness), vibration (motor running
//            all the time), camera, speaker (full volume, loud sound all the
//            time)
//   rho      the voltage sag under load, raw units per % per minute drawn: a
//            worn battery's internal resistance. It makes the reading drop
//            when the motor starts, and the pad cut off early under a heavy
//            load.
// Time and the load predict s. Three things correct it, and through their
// correlation with s they also correct the weights and the sag: the voltage
// reading, the pad's own level, and the anchors (a confirmed full charge, the
// pad shutting down empty). The weights and the sag carry over from session
// to session with a slow drift (the battery ages, the use changes): they are
// learned over the long term.
#include <array>
#include <string>

#include "battery/ocv.h"

namespace app::battery {

enum Feature { kBase, kScreen, kVibration, kCamera, kSpeaker, kFeatures };
using Features = std::array<double, kFeatures>;

class DrainModel {
 public:
  static constexpr int N = kFeatures + 2;
  static constexpr int kS = 0, kW = 1, kRho = 1 + kFeatures;  // state indices

  DrainModel();  // a new battery's priors

  // An older single drain figure (% per minute at the usual load): moves the
  // base prior (loosely), for a battery nothing else is known about yet.
  void SeedBase(double ratePerMin, const Features& usual);

  // A battery session starts: s known to within var (%^2), unrelated to the
  // weights so far.
  void StartSession(double soc, double var);
  // dtMin minutes at the mean load x.
  void Predict(double dtMin, const Features& x);
  // A voltage reading (raw, freed of any post-charge inflation) at load x,
  // var its noise (raw^2). The curve is at the usual load: a heavier load
  // reads lower by rho x the extra drain. Returns the innovation over its
  // expected spread (for change detection); large ones count for less.
  double UpdateVoltage(double raw, double var, const Features& x, const Features& usual, const OcvCurve& c);
  // A direct reading of the state of charge. An anchor (the pad shutting
  // down) also teaches the weights; a weak hint (the pad's level, which moves
  // with the load) only corrects the charge (learn = false).
  void UpdateSoc(double z, double var, bool learn = true);
  // A whole discharge seen in hindsight: `total` % went at the loads whose
  // integral (feature x minutes) is given, to within var (%^2). Teaches the
  // weights directly, whatever restarts cut the session meanwhile.
  void UpdateDischarge(const Features& integral, double total, double var);
  // Lets the weights and the sag move faster (a change of drain was seen).
  void Loosen(double factor);

  double soc() const { return th_[kS]; }
  double socVar() const { return P_[kS * N + kS]; }
  double weight(int f) const { return th_[kW + f]; }
  double rho() const { return th_[kRho]; }
  double Rate(const Features& x) const;     // % per minute at load x
  double RateSd(const Features& x) const;   // its uncertainty
  double learnedMinutes() const { return minutes_; }

  // Persistence: the weights, the sag and their covariance.
  std::string Serialize() const;  // key=value lines
  bool Parse(const std::string& key, double v);

 private:
  void Update(const std::array<double, N>& H, double nu, double r, bool learn = true);
  void Constrain();
  void CapToPrior();

  std::array<double, N> th_{};
  std::array<double, N * N> P_{};
  double minutes_ = 0;  // time on battery learned from
};

}  // namespace app::battery
