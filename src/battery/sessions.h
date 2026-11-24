#pragma once
// Battery sessions: from unplugging (or the pad connecting on battery) to
// plugging in, the pad shutting down empty, or it going away. Each one keeps
// the load it ran at, how much charge went, and what the model expected for
// that load when it started. They are kept in battery_sessions.csv.
//
// A session that drained far faster (or slower) than its load explains is
// marked. One such session is an accident (a game hammering the motor, a cold
// room). Several in a row mean the battery is wearing: the model is then let
// to move faster.
#include <cstdint>
#include <filesystem>
#include <optional>
#include <vector>

#include "battery/drain_model.h"

namespace app::battery {

struct SessionRecord {
  int64_t start = 0, end = 0;
  double minutes = 0;
  double soc0 = -1, soc1 = -1;
  double predicted = 0;  // % the model expected for this load, as it stood at the start
  Features load{};       // mean load
  int alarms = 0;        // drain changes detected during it
  int healthPct = -1;    // estimated at its end
  char reason = 'D';     // P plugged in, E shut down empty, D gone (off, out of range, app closed)
  char flag = '-';       // H drained much faster than its load explains, L much slower
};

class SessionLog {
 public:
  explicit SessionLog(std::filesystem::path csv);

  bool active() const { return start_ != 0; }
  void Begin(int64_t now, double soc, const DrainModel& m);
  void Add(double dtMin, const Features& x);
  void Alarm() { ++alarms_; }
  // Ends the session; long enough ones are judged and written down.
  std::optional<SessionRecord> End(int64_t now, double soc, char reason, int healthPct);
  void Forget();  // drop the open one, keep the file

  const std::vector<SessionRecord>& recent() const { return recent_; }
  int FlaggedSince(int64_t t, char flag) const;
  // The last n judged sessions all drained faster than explained.
  bool FastInARow(int n) const;

 private:
  void Load();

  std::filesystem::path csv_;
  std::vector<SessionRecord> recent_;  // last 30 days
  int64_t start_ = 0;
  double soc0_ = -1, minutes_ = 0;
  Features w0_{}, xInt_{};
  int alarms_ = 0;
};

}  // namespace app::battery
