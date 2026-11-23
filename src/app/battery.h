#pragma once
// GamePad battery: charge state, percentage and learned autonomy.
//
// The pad reports a 3-bit level (on battery only; 0 on external power) and a
// raw byte that follows the battery voltage, inflated while charging. The
// tracker smooths the raw reading into a percentage that only goes down while
// on battery, learns how fast the user's pad drains and charges from its own
// sessions, and estimates the time left. Learning and history are kept in
// %APPDATA%\WiiUDRCDongle\battery.ini and battery.csv.
// Not thread-safe: call from one thread (the app's UI thread).
#include <cstdint>
#include <filesystem>
#include <vector>

namespace app {

enum class PowerState : uint8_t { Unknown, Battery, Charging, Full };

struct BatteryView {
  PowerState state = PowerState::Unknown;
  int pct = -1;            // on battery (and 100 when full); -1 while charging or unknown
  int minutesLeft = -1;    // on battery, once the drain rate is learned
  int minutesToFull = -1;  // while charging, once the charge rate is learned
};

struct BatteryPoint {
  int64_t t;  // unix seconds
  int pct;    // -1 while charging
  PowerState state;
};

struct BatteryStats {
  double learnedHours = 0;    // time on battery the drain rate was learned from
  int fullMinutes = -1;       // autonomy of a full charge, -1 = not learned
  int chargeMinutes = -1;     // full charge from empty, -1 = not learned
};

class BatteryTracker {
 public:
  explicit BatteryTracker(std::filesystem::path dir);

  // Call on every change and periodically (every few seconds) while connected.
  BatteryView Update(uint8_t level, uint8_t raw, uint8_t power);
  // Same with an explicit clock (unix seconds), for tests.
  BatteryView UpdateAt(int64_t now, uint8_t level, uint8_t raw, uint8_t power);
  void DisconnectedAt(int64_t now);
  // The pad left (turned off, out of range or empty).
  void Disconnected();
  // Forget everything learned, and the history.
  void Reset();

  std::vector<BatteryPoint> History(int64_t since) const;
  BatteryStats Stats() const;

 private:
  struct Learned {
    double drainMin = 0, drainPct = 0;  // accumulated time on battery / percentage used
    double chargePctPerH = 0;           // 0 = unknown
    int chargeSessions = 0;
    double rawFull = 0, rawEmpty = 0;   // 0 = default calibration
  };
  double VoltSoc(double raw) const;       // Li-ion curve between the learned empty and full raw values
  double ModelRate() const;               // drain rate the model integrates, % per minute
  double ChargePctAt(int64_t now) const;  // charge-start % plus modelled charge, -1 unknown
  void CloseSession(int64_t endT);
  void Record(int64_t now, bool force);
  void Load();
  void Save() const;
  double DrainPerMin(double* totalMin) const;

  std::filesystem::path ini_, csv_;
  Learned learned_;
  std::vector<BatteryPoint> history_;

  PowerState state_ = PowerState::Unknown;
  uint8_t level_ = 1;
  double rawEma_ = 0;
  int64_t rawTick_ = 0;
  int pct_ = -1;              // displayed percentage on battery
  int64_t lastT_ = 0;         // last update while connected (unix s)
  PowerState lastState_ = PowerState::Unknown;  // persisted, for restarts
  int lastPct_ = -1;
  int64_t sessT_ = 0;         // battery session: learning start (after warm-up)
  int sessPct_ = -1;
  int64_t sessBegin_ = 0;     // battery session: unplug / connect time
  bool sessFromFull_ = false, fullLearned_ = false;
  int64_t chargeT_ = 0;       // charge session start
  int chargePct_ = -1;        // percentage when the charge started (-1 unknown)
  int plugPct_ = -1;          // percentage when it left the battery (plug-in)
  int64_t plugT_ = 0;
  int64_t lastRecord_ = 0;
  // Power state debouncing: plugging/unplugging flaps between charging, full
  // and battery for a few seconds.
  PowerState pendingSt_ = PowerState::Unknown;
  int64_t pendingSince_ = 0;
  bool afterCharge_ = false;  // battery session right after a charge (readings inflated)
  int64_t lastDropT_ = 0;     // last time the displayed percentage went down
  // Fused estimate on battery (Kalman-style): time x drain rate predicts, the
  // relaxed voltage corrects. Variance in %^2.
  double soc_ = -1, socVar_ = 0;
  double lastSoc_ = -1, lastVar_ = 0;  // persisted for restarts
  int64_t lastModelT_ = 0;
  int64_t unplugT_ = 0;       // last unplug after a charge (the voltage relaxes for ~20 min)
  int64_t fullSinceT_ = 0;   // "full" reported since (it flaps at plug-in)
};

}  // namespace app
