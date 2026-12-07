#pragma once
// GamePad battery: charge state, percentage, time left, and what drains it.
//
// The pad reports only two things about its battery: a 3-bit level (on
// battery only; 0 on external power) and a raw byte that follows the battery
// voltage, inflated while charging and for a while after. The tracker turns
// them into a percentage that only goes down on battery, and a time left.
//
// The drain is learned per load feature (drain_model.h): screen brightness,
// vibration, camera, speaker, and the base. It is learned from the user's own
// sessions over the long term, together with the voltage sag of a worn
// battery (which makes the pad cut off early when the motor runs). Each
// session is judged against what its load explains (sessions.h). The time
// left uses the recent load (a game that vibrates a lot drains faster) and
// the cut-off it brings forward.
//
// Files in %APPDATA%\WiiUDRCDongle:
//   battery.ini           the learned model and the state, for restarts
//   battery.csv           a point per minute: the graph, and the readings
//   battery_sessions.csv  one line per session on battery
// Not thread-safe: call from one thread (the app's UI thread).
#include <cstdint>
#include <filesystem>
#include <vector>

#include "battery/drain_model.h"
#include "battery/sessions.h"
#include "battery/state_map.h"
#include "battery/volt_track.h"

namespace app {

enum class PowerState : uint8_t { Unknown, Battery, Charging, Full };

// What the pad is doing, as the app knows it. The counters only ever grow
// (they may restart from 0 when the pad reconnects).
struct PadLoad {
  int backlight = 4;        // 1..5, 0 = display off
  bool camera = false;
  double vibrationS = 0;    // seconds the motor was asked to run
  double speakerS = 0;      // seconds of sound, weighted by its loudness (0..1)
  double volume = 1;        // the pad's volume slider, 0..1
};

struct BatteryView {
  PowerState state = PowerState::Unknown;
  int pct = -1;            // on battery (and 100 when full); -1 while charging or unknown
  int minutesLeft = -1;    // on battery, at the recent load
  int minutesToFull = -1;  // while charging
};

struct BatteryPoint {
  int64_t t;  // unix seconds
  int pct;    // -1 while charging
  PowerState state;
};

struct BatteryStats {
  double learnedHours = 0;  // time on battery the model learned from
  int fullMinutes = -1;     // a full charge at the usual load, -1 = not learned yet
  int chargeMinutes = -1;   // full charge from empty, -1 = not learned
  int healthPct = -1;       // capacity left against a new battery (estimated), -1 = not yet
  // Share of the usual drain (0..1): base, screen, vibration, camera, speaker.
  battery::Features share{};
  int fastSessions = 0;     // last 7 days: sessions that drained far faster than their load explains
};

class BatteryTracker {
 public:
  explicit BatteryTracker(std::filesystem::path dir);

  // Call on every change and periodically (every few seconds) while connected.
  BatteryView Update(uint8_t level, uint8_t raw, uint8_t power, const PadLoad& load = {});
  // Same with an explicit clock (unix seconds), for tests.
  BatteryView UpdateAt(int64_t now, uint8_t level, uint8_t raw, uint8_t power, const PadLoad& load = {});
  void DisconnectedAt(int64_t now);
  // The pad left (turned off, out of range or empty).
  void Disconnected();
  // Forget everything learned, and the history.
  void Reset();

  std::vector<BatteryPoint> History(int64_t since) const;
  BatteryStats Stats() const;
  const battery::DrainModel& model() const { return model_; }
  const battery::StateMap& states() const { return states_; }
  double lastStateSoc() const { return lastStateSoc_; }
  double lastStateVar() const { return lastStateVar_; }
  double lastStateRaw() const { return lastStateRaw_; }  // (diagnostics: the last learned state's charge, -1 none)

 private:
  struct Learned {
    double chargePctPerH = 0;  // the charger's own rate, whole-charge average (nothing drawn meanwhile), 0 = unknown
    int chargeSessions = 0;
  };

  // tracker.cpp
  void StartBattery(int64_t now, PowerState prev, uint8_t raw);
  void OnBattery(int64_t now, uint8_t raw, BatteryView& v);
  double Observe(int64_t now, const PadLoad& load);
  void Sample(int64_t now, uint8_t raw, const PadLoad& load);
  void Step(int64_t now);  // one filter step over the samples gathered
  void CloseSession(int64_t endT, char reason);
  // A discharge that ran to the shut-down: learned in hindsight from the
  // history file (whatever restarts cut it), `end` the charge left at the
  // cut-off. (learn.cpp)
  void LearnDischarge(int64_t now, double end);
  std::vector<battery::StatePoint> LastDischarge(bool* fromFull) const;
  // The learned states as evidence for the filter (learn.cpp).
  void UseLearnedStates(double rawAtUsual, double extra);
  // The time left and charge shown come off the voltage (volt_track.h).
  double VoltRel(const battery::Features& x) const;  // the load against full brightness alone
  void LearnVolt(int64_t now);  // a discharge that ran to the shut-down (learn.cpp)
  double CutSoc(double rate) const;  // charge left when the pad cuts off at that drain
  int HealthPct() const;
  // charge.cpp
  double ChargePctAt(int64_t now) const;  // the charge so far, -1 unknown
  double ChargerPerH() const;
  double ChargeNetPerH(double pct, double drainPerMin) const;
  void ChargeStep(double dtS);
  void LearnCharge(int64_t now);
  int MinutesToFull(int64_t now) const;
  // store.cpp
  void Record(int64_t now, bool force);
  void Load();
  void Save() const;

  std::filesystem::path ini_, csv_;
  Learned learned_;
  battery::DrainModel model_;
  battery::OcvCurve curve_;
  battery::SessionLog sessions_;
  battery::StateMap states_;  // what each level and reading was worth, in hindsight
  battery::VoltTrack volt_;
  double voltRel_ = -1;       // the load lately (~4 min), for the time left
  double lastStateSoc_ = -1, lastStateVar_ = 0, lastStateRaw_ = 0;
  int edgeLevel_ = 0;         // the lasting level the filter last heard about (0: none yet)
  std::vector<BatteryPoint> history_;

  PowerState state_ = PowerState::Unknown;
  uint8_t level_ = 1;
  double rawEma_ = 0;
  int64_t rawTick_ = 0;
  int pct_ = -1;              // displayed percentage on battery
  int64_t lastT_ = 0;         // last update while connected (unix s)
  PowerState lastState_ = PowerState::Unknown;  // persisted, for restarts
  int lastPct_ = -1;
  int64_t sessBegin_ = 0;     // battery session: unplug / connect time
  bool sessFromFull_ = false, fullLearned_ = false;
  bool modelOn_ = false;      // the filter has this session's start
  int64_t chargeT_ = 0;       // charge session start
  int chargePct_ = -1;        // percentage when the charge started (-1 unknown)
  double chargeEst_ = -1;     // the charge now, integrated with the pad's drain meanwhile
  double chargeDrain_ = 0, chargeMin_ = 0;  // the pad's drain over this charge (%), its length
  int plugPct_ = -1;          // percentage when it left the battery (plug-in)
  int64_t plugT_ = 0;
  int64_t lastRecord_ = 0;
  // Power state debouncing: plugging/unplugging flaps between charging, full
  // and battery for a few seconds.
  PowerState pendingSt_ = PowerState::Unknown;
  int64_t pendingSince_ = 0;
  bool afterCharge_ = false;  // battery session right after a charge (readings inflated)
  bool chargedOff_ = false;   // this session follows a charge done while the pad was off
  double startSoc_ = -1;      // the charge it was unplugged at, when known (-1: not)
  double drainSince_ = 0;     // drawn since then, per the drain model (%)
  int64_t lastDropT_ = 0;     // last time the displayed percentage went down
  double lastSoc_ = -1, lastVar_ = 0;  // persisted for restarts
  int64_t unplugT_ = 0;       // last unplug after a charge (the voltage relaxes for ~20 min)
  int64_t fullSinceT_ = 0;    // "full" reported since (it flaps at plug-in)
  int64_t chargeDoneT_ = 0;   // the pad finished a charge then (top-ups since: still full when unplugged)

  // The load: long-term usual (persisted), recent (this session), and the
  // samples gathered for the next filter step.
  battery::Features usual_{1, 0.8, 0.03, 0, 0.05};
  battery::Features recent_{};
  battery::Features lastX_{1, 0.8, 0, 0, 0};
  battery::Features recX_{};  // the load since the last history point (feature x seconds)
  double recS_ = 0;
  int64_t sampleT_ = 0;
  double vibS_ = -1, spkS_ = -1;  // last counters seen
  battery::Features stepX_{};     // integral over the step (feature x seconds)
  double stepS_ = 0, stepRaw_ = 0;
  int stepN_ = 0;
  double lastRaw_ = 0;            // mean raw of the last step
  double minRaw_ = 0;             // lowest reading lately (the cut-off happens at a dip)
  int warnLevel_ = 6;             // the pad's level, once lasting (its warnings flicker on dips)
  int64_t warnT_ = 0;
  double vibPeak_ = 0;            // the motor ran lately (1), fading over ~10 min
  double cusumUp_ = 0, cusumDown_ = 0;  // change detection on the voltage innovations
  double minutesLeft_ = -1;       // smoothed
  int64_t leftT_ = 0;
  double cutShown_ = 0;           // (diagnostics: the cut-off the time left was taken down to)
  // The charge after each filter step (voltage and level corrections in):
  // how fast it really went lately, against what the load predicts.
  std::vector<std::pair<int64_t, double>> socTrail_;
  double ObservedRate(int64_t now, double* spanMin) const;  // % per minute, -1 not enough
  double seedRate_ = 0;           // older single drain figure, migrated once
  // A discharge from a confirmed full charge: (drain so far, reading at the
  // usual load) along it, to learn the curve if it runs to the shut-down.
  std::vector<std::pair<double, double>> cycle_;
  double cycleDrain_ = 0;
};

}  // namespace app
