// Offline simulation of the battery estimator (no pad needed).
//
// A "true" pad: its own voltage curve (a little off the estimator's), its own
// drain per load feature, a voltage sag under load, a cut-off. Scenarios:
//  1. a healthy battery: full charge, 3 h on battery, short charge, restart;
//  2. a worn battery played with and without vibration, sessions from full to
//     shut-down: the drain per feature is learned, the time left follows the
//     load, a session much heavier than usual is flagged.
//  3. replay: `battery_test --replay app.log [battery.ini]` runs the app log's
//     readings (from what that battery.ini had learned).
#include "battery/battery.h"
#include "drc/input.h"

#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <vector>

using namespace app;

namespace {
int g_fail = 0;
#define CHECK(c, ...)                             \
  do {                                            \
    if (!(c)) {                                   \
      ++g_fail;                                   \
      printf("FAIL line %d: %s  ", __LINE__, #c); \
      printf(__VA_ARGS__);                        \
      printf("\n");                               \
    }                                             \
  } while (0)

// The true curve: the estimator's default shape (a pad like the user's), or
// the textbook S (a pad whose curve must be learned).
bool g_sCurve = false;
double OcvTrue(double s) {
  if (!g_sCurve) return battery::OcvCurve().Raw(s) + 1.5;
  static const double kX[] = {0, 6, 14, 30, 50, 68, 84, 95, 100};
  static const double kV[] = {0, 0.11, 0.24, 0.37, 0.52, 0.66, 0.81, 0.93, 1};
  s = std::fmax(0, std::fmin(100, s));
  double x = 1;
  for (int i = 1; i < 9; ++i)
    if (s <= kX[i]) {
      x = kV[i - 1] + (kV[i] - kV[i - 1]) * (s - kX[i - 1]) / (kX[i] - kX[i - 1]);
      break;
    }
  return 141 + x * 21;
}
// The pad's level follows its loaded voltage.
int LevelFromRaw(double raw) {
  double s = 0;
  while (s < 100 && OcvTrue(s + 0.5) <= raw) s += 0.5;
  return s <= 5 ? 2 : s <= 15 ? 3 : s < 45 ? 4 : s < 70 ? 5 : 6;
}
int LevelFromSoc(double s) { return s <= 5 ? 2 : s <= 15 ? 3 : s < 45 ? 4 : s < 70 ? 5 : 6; }

struct Truth {
  double w[5];   // % per minute per feature
  double rho;    // raw per % per minute
  double cut;    // loaded raw at which the pad shuts down
};

struct Sim {
  BatteryTracker bt;
  Truth tr;
  int64_t t;
  double soc;          // truth
  double charged = 0;  // time since unplug (s), for the inflation
  double vibS = 0, spkS = 0;
  int seq = 0;
  bool off = false;    // shut down empty
  double levelRaw = 0;
  int prevLvl = 9;
  Sim(std::filesystem::path d, double s0, Truth truth)
      : bt(d), tr(truth), t(1790000000)  /* (fixed: the runs repeat) */, soc(s0) {}

  double Noise() { return ((seq++ * 7919) % 101 - 50) / 50.0 * 0.8; }  // +-0.8 raw, deterministic

  // minutes on battery at a brightness and a vibration duty (bursts: the
  // motor on for `duty` of each 2 min).
  BatteryView Battery(int minutes, int backlight, double duty, bool afterCharge, int* lastPct, bool* monotonic,
                      int* maxPct) {
    BatteryView v;
    for (int s = 0; s < minutes * 60 && !off; s += 5) {
      t += 5;
      const bool motor = std::fmod((double)t, 120.0) < duty * 120;
      const double x[5] = {1, backlight / 5.0, motor ? 1.0 : 0.0, 0, 0};
      double rate = 0;
      for (int f = 0; f < 5; ++f) rate += tr.w[f] * x[f];
      soc -= rate * 5 / 60.0;
      if (motor) vibS += 5;
      if (afterCharge) charged += 5;
      const double infl = afterCharge ? 9 * std::exp(-charged / 400.0) : 0;
      const double raw = OcvTrue(soc) - tr.rho * rate + infl + Noise();
      if (raw <= tr.cut || soc <= 0) {  // the pad cuts off
        off = true;
        if (getenv("BT_VERBOSE")) printf("    cut off: soc %.1f raw %.1f rate %.2f\n", soc, raw, rate);
        bt.DisconnectedAt(t);
        break;
      }
      levelRaw = levelRaw ? levelRaw + (raw - levelRaw) * (1 - std::exp(-5 / 60.0)) : raw;  // (filtered by the pad)
      int lvl = afterCharge && charged < 600 ? LevelFromSoc(soc + 25) : LevelFromRaw(levelRaw);
      if (getenv("BT_STATES") && lvl < prevLvl) printf("    truth: level %d at %.0f %% (rate %.2f)\n", lvl, soc, rate);
      prevLvl = lvl;
      PadLoad load;
      load.backlight = backlight;
      load.vibrationS = vibS;
      load.speakerS = spkS;
      v = bt.UpdateAt(t, (uint8_t)lvl, (uint8_t)std::lround(raw), 0, load);
      if (v.pct > *maxPct) *maxPct = v.pct;
      if (*lastPct >= 0 && v.pct > *lastPct) *monotonic = false;
      *lastPct = v.pct;
    }
    return v;
  }
  BatteryView Charge(int minutes, bool* gotFull) {
    BatteryView v;
    off = false;
    for (int s = 0; s < minutes * 60; s += 5) {
      t += 5;
      double rate = soc < 80 ? 52.0 : 20.8;  // %/h truth: ~2.5 h for 0 -> 100
      soc = std::fmin(100, soc + rate * 5 / 3600.0);
      bool full = soc >= 100;
      uint8_t power = full ? 0x81 : 0xC1;  // external (+ charging bit)
      v = bt.UpdateAt(t, 0, (uint8_t)std::lround(OcvTrue(soc) + 16 + Noise()), power);
      if (v.state == PowerState::Full) *gotFull = true;
    }
    charged = 0;
    return v;
  }
};

std::filesystem::path FreshDir(const wchar_t* name) {
  auto dir = std::filesystem::temp_directory_path() / name;
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir);
  return dir;
}

void PrintModel(const BatteryTracker& bt) {
  const auto& m = bt.model();
  const auto st = bt.Stats();
  printf("  model: base %.3f screen %.3f vib %.3f cam %.3f spk %.3f  rho %.2f  learned %.1f h  full %d min  health %d %%"
         "  fast sessions %d\n",
         m.weight(0), m.weight(1), m.weight(2), m.weight(3), m.weight(4), m.rho(), st.learnedHours, st.fullMinutes,
         st.healthPct, st.fastSessions);
  if (getenv("BT_STATES")) {
    printf("  states: %d discharges\n", bt.states().discharges());
    for (int l = 2; l <= 6; ++l) {
      double s, v;
      if (bt.states().Edge(l, 0, &s, &v)) printf("    level %d starts at %.0f %% (sd %.0f)\n", l, s, std::sqrt(v));
    }
  }
}

void Healthy() {
  printf("== healthy battery\n");
  auto dir = FreshDir(L"battery_test_healthy");
  // 200 min at brightness 4: base 0.38 + screen 0.15 x 0.8.
  Sim sim(dir, 60, {{0.38, 0.15, 0.25, 0.08, 0.1}, 3, 137});
  bool mono = true, gotFull = false;
  int last = -1, maxPct = 0;

  // 1. Start at 60 % on battery for 10 min, then a full charge.
  auto v = sim.Battery(10, 4, 0, false, &last, &mono, &maxPct);
  printf("start: truth %.1f shown %d\n", sim.soc, v.pct);
  CHECK(std::abs(v.pct - sim.soc) <= 15, "initial estimate %d vs %.1f", v.pct, sim.soc);
  v = sim.Charge(180, &gotFull);
  CHECK(gotFull && v.state == PowerState::Full, "should be full");

  // 2. Five minutes full, then unplug: must not drop below ~90, then decay.
  sim.Charge(5, &gotFull);
  last = -1;
  mono = true;
  maxPct = 0;
  v = sim.Battery(1, 4, 0, true, &last, &mono, &maxPct);
  printf("unplug after full: truth %.1f shown %d\n", sim.soc, v.pct);
  CHECK(v.pct >= 97 && v.pct <= 100, "after full charge shown %d", v.pct);

  // 3. 2 h 50 on battery down to ~15 %: monotonic, tracks the truth.
  int worst = 0;
  for (int m = 0; m < 170; m += 10) {
    v = sim.Battery(10, 4, 0, true, &last, &mono, &maxPct);
    worst = std::max(worst, (int)std::lround(std::abs(v.pct - sim.soc)));
    printf("  +%3d min: truth %5.1f shown %3d left %d min\n", m + 10, sim.soc, v.pct, v.minutesLeft);
  }
  printf("worst error %d, monotonic %d\n", worst, (int)mono);
  CHECK(mono, "percentage went up on battery");
  // (The shown charge follows the voltage since 2026-12-04, fitted on the
  // user's real discharges, the reference: battery_test --csv. This pad's
  // voltage reads 9 units high after a charge, the user's ~2: it reads low
  // here for the first half hour.)
  CHECK(worst <= 18, "worst error %d", worst);
  PrintModel(sim.bt);

  // 4. Plug at about 15 %, charge 25 min, unplug: not 100, near the truth.
  CHECK(sim.soc > 5 && sim.soc < 25, "scenario: truth at plug %.1f", sim.soc);
  double atPlug = sim.soc;
  v = sim.Charge(2, &gotFull);  // plug flap handled; charging now
  v = sim.Charge(23, &gotFull);
  printf("charging: %d min to full\n", v.minutesToFull);
  last = -1;
  mono = true;
  maxPct = 0;
  v = sim.Battery(1, 4, 0, true, &last, &mono, &maxPct);
  printf("unplug after short charge: from %.1f truth %.1f shown %d\n", atPlug, sim.soc, v.pct);
  CHECK(v.pct < 100 && v.pct >= sim.soc - 12 && v.pct <= sim.soc + 14, "shown %d truth %.1f", v.pct, sim.soc);
  for (int m = 0; m < 30; m += 5) {
    v = sim.Battery(5, 4, 0, true, &last, &mono, &maxPct);
    printf("  +%2d min: truth %5.1f shown %3d\n", m + 5 + 1, sim.soc, v.pct);
  }
  CHECK(mono, "percentage went up after the short charge");
  CHECK(maxPct < 70, "max shown %d truth %.1f", maxPct, sim.soc);

  // 5. Restart in the middle of a session: state is carried over.
  int before = v.pct;
  {
    BatteryTracker again(dir);
    auto w = again.UpdateAt(sim.t + 10, (uint8_t)LevelFromSoc(sim.soc), (uint8_t)std::lround(OcvTrue(sim.soc) - 2), 0);
    printf("after restart: before %d now %d\n", before, w.pct);
    CHECK(std::abs(w.pct - before) <= 3, "restart %d vs %d", w.pct, before);
  }

  // 6. Turned off, charged full while off (the app sees nothing), turned on
  // 2 h later: 100 %, not the old figure nor 99. (The readings are the user's
  // pad's, which the shown charge is fitted on: 167 just charged full,
  // 2026-12-07; this simulated pad's curve tops out lower.)
  sim.bt.DisconnectedAt(sim.t + 20);
  const auto dir80 = FreshDir(L"battery_test_healthy80");
  std::filesystem::copy(dir, dir80, std::filesystem::copy_options::overwrite_existing);
  {
    BatteryTracker again(dir);
    BatteryView w;
    const int64_t t0 = sim.t + 2 * 3600;
    for (int s = 0; s < 120; s += 5) w = again.UpdateAt(t0 + s, 6, 167, 0);
    printf("charged while off: before %d now %d\n", before, w.pct);
    CHECK(w.pct == 100, "charged full while off: shown %d", w.pct);
  }
  // 7. The same, charged only to ~80 % while off: the voltage's figure, not 100.
  {
    BatteryTracker again(dir80);
    BatteryView w;
    const int64_t t0 = sim.t + 2 * 3600;
    for (int s = 0; s < 120; s += 5) w = again.UpdateAt(t0 + s, 6, 161, 0);
    printf("charged to 80 while off: now %d\n", w.pct);
    CHECK(w.pct < 95, "charged to 80 while off: shown %d", w.pct);
  }
  std::error_code ec;
  std::filesystem::remove_all(dir80, ec);
  std::filesystem::remove_all(dir, ec);
}

// A short top-up ending in a "full" flap, unplugged; days later, plugged in
// nearly empty, the pad again says "full" for an instant: a new charge from
// there, not the old one resumed ("full in 1 min" at 5 %, 2026-12-07). (The
// readings are the user's pad's.)
void StaleCharge() {
  printf("== stale charge resumed by the plug-in flap\n");
  auto dir = FreshDir(L"battery_test_stale");
  {
    BatteryTracker bt(dir);
    int64_t t = 1790000000;
    for (int s = 0; s < 600; s += 5) bt.UpdateAt(t += 5, 6, 163, 0);             // on battery
    for (int s = 0; s < 180; s += 5) bt.UpdateAt(t += 5, 0, 170, 0xC1);          // a top-up
    for (int s = 0; s < 10; s += 5) bt.UpdateAt(t += 5, 0, 170, 0x81);           // "full" a moment
    t += 3 * 86400;                                                              // days later
    for (int s = 0; s < 1800; s += 5) bt.UpdateAt(t += 5, s < 1500 ? 4 : 2, 145, 0);  // down to the red
    for (int s = 0; s < 10; s += 5) bt.UpdateAt(t += 5, 0, 168, 0x81);           // plug-in flap
    BatteryView v;
    for (int s = 0; s < 60; s += 5) v = bt.UpdateAt(t += 5, 0, 169, 0xC1);
    printf("plugged in nearly empty: %d min to full\n", v.minutesToFull);
    CHECK(v.state == PowerState::Charging && v.minutesToFull >= 60, "nearly empty: %d min to full", v.minutesToFull);
  }
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

// Down to the red, 6 min on the charger, unplugged: the voltage reads high
// for minutes (161, like ~76 %). The charge shown and the time left agree
// and fall as the pad drains (20 % beside 1 h 05, 2026-12-07; the readings
// are the user's pad's).
void ShortCharge() {
  printf("== short charge from the red, unplugged\n");
  auto dir = FreshDir(L"battery_test_short");
  {
    BatteryTracker bt(dir);
    int64_t t = 1790000000;
    PadLoad load;
    load.backlight = 3;
    for (int s = 0; s < 1500; s += 5) {  // 163 down to 146, then the pad blinking
      const double raw = 163 - 17.0 * s / 1500;
      bt.UpdateAt(t += 5, s < 1200 ? 5 : 2, (uint8_t)std::lround(raw), 0, load);
    }
    for (int s = 0; s < 10; s += 5) bt.UpdateAt(t += 5, 0, 168, 0x81, load);  // plug-in flap
    for (int s = 0; s < 360; s += 5) bt.UpdateAt(t += 5, 0, (uint8_t)(170 + s / 45), 0xC1, load);
    BatteryView v, first;
    for (int s = 0; s < 600; s += 5) {
      v = bt.UpdateAt(t += 5, 6, (uint8_t)std::lround(161 - 4.0 * s / 600), 0, load);
      if (s == 60) first = v;
    }
    printf("unplugged: %d %% %d min left, 9 min later %d %% %d min left\n", first.pct, first.minutesLeft, v.pct,
           v.minutesLeft);
    CHECK(first.pct >= 5 && first.pct <= 40, "after a short charge: %d %%", first.pct);
    CHECK(first.minutesLeft <= 30, "after a short charge: %d min left beside %d %%", first.minutesLeft, first.pct);
    CHECK(v.pct < first.pct && v.minutesLeft < first.minutesLeft, "frozen: %d %% %d min", v.pct, v.minutesLeft);
  }
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

// Charged to ~85 %, unplugged, turned off, charged full in the dock while
// off, turned on 5 h 45 later: 100 %, not the 85 it was left at (82 % shown,
// 2026-12-08; the user's charger rate and readings).
void ChargedOffFromHigh() {
  printf("== charged full while off, from a high charge\n");
  auto dir = FreshDir(L"battery_test_offhigh");
  if (FILE* f = _wfopen((dir / L"battery.ini").c_str(), L"w")) {
    fputs("chargerPctPerH=157.3\n", f);
    fclose(f);
  }
  {
    BatteryTracker bt(dir);
    int64_t t = 1790000000;
    PadLoad load;
    load.backlight = 3;
    for (int s = 0; s < 300; s += 5) bt.UpdateAt(t += 5, 5, 150, 0, load);
    for (int s = 0; s < 10; s += 5) bt.UpdateAt(t += 5, 0, 168, 0x81, load);  // plug-in flap
    for (int s = 0; s < 1080; s += 5) bt.UpdateAt(t += 5, 0, 175, 0xC1, load);
    BatteryView v;
    for (int s = 0; s < 30; s += 5) v = bt.UpdateAt(t += 5, 6, 166, 0, load);
    const int left = v.pct;
    bt.DisconnectedAt(t += 20);  // turned off
    t += 5 * 3600 + 45 * 60;
    for (int s = 0; s < 120; s += 5) v = bt.UpdateAt(t += 5, 6, 168, 0, load);
    printf("left at %d %%, charged full while off: %d %%\n", left, v.pct);
    CHECK(left >= 75 && left < 100, "scenario: left at %d %%", left);
    CHECK(v.pct == 100, "charged full while off from %d %%: shown %d", left, v.pct);
  }
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

void Worn() {
  printf("== worn battery, vibration\n");
  auto dir = FreshDir(L"battery_test_worn");
  // Like the user's pad (2026-11-24: ~45 min from full, raw 168 -> 141): base 1.5,
  // screen 0.4 (x0.8), the motor 1.2 % per minute running all the time, a
  // moderate sag. ~55 min without vibration, ~40 with the motor half the time.
  g_sCurve = true;
  Sim sim(dir, 100, {{1.5, 0.4, 1.2, 0.15, 0.2}, 2, 139});
  bool gotFull = false;
  double worstLeft = 0;
  double sumPctErr = 0, sumLeftErr = 0;  // after learning (cycles 4+): mean over every minute
  int nErr = 0;
  for (int cycle = 0; cycle < 8; ++cycle) {
    sim.Charge(200, &gotFull);
    sim.Charge(3, &gotFull);
    const double duty = cycle % 2 ? 0.5 : 0.05;
    const int backlight = cycle % 3 == 2 ? 2 : 4;
    bool mono = true;
    int last = -1, maxPct = 0, minutes = 0;
    BatteryView v, mid;
    int midAt = -1;
    double midSoc = 0;
    const int64_t t0 = sim.t;
    std::vector<std::pair<double, int>> track;  // (truth, shown) and the time left shown, a minute each
    std::vector<int> lefts;
    double cellErr = 0, modelErr = 0;
    int cellN = 0, modelN = 0;
    while (!sim.off && minutes < 400) {
      v = sim.Battery(1, backlight, duty, true, &last, &mono, &maxPct);
      ++minutes;
      if (!sim.off) {
        if (sim.bt.lastStateSoc() >= 0) cellErr += std::abs(sim.bt.lastStateSoc() - sim.soc), ++cellN;
        if (getenv("BT_CELLS") && cycle == atoi(getenv("BT_CELLS")) && sim.bt.lastStateSoc() >= 0)
          printf("      min %d truth %.0f cell %.0f sd %.0f rawU %.1f filter %.0f\n", minutes, sim.soc, sim.bt.lastStateSoc(),
                 std::sqrt(sim.bt.lastStateVar()), sim.bt.lastStateRaw(), sim.bt.model().soc());
        modelErr += std::abs(sim.bt.model().soc() - sim.soc), ++modelN;
        track.push_back({sim.soc, v.pct});
        lefts.push_back(v.minutesLeft);
      }
      if (minutes == 15) {
        mid = v;
        midAt = minutes;
        midSoc = sim.soc;
      }
    }
    const double lasted = (sim.t - t0) / 60.0;
    double pe = 0, le = 0;
    int ln = 0;
    for (size_t i = 0; i < track.size(); ++i) {
      pe += std::abs(track[i].first - track[i].second);
      if (i >= 20 && lefts[i] >= 0) le += std::abs(lefts[i] - (lasted - (i + 1))), ++ln;  // (once relaxed)
    }
    pe /= std::max<size_t>(1, track.size());
    le /= std::max(1, ln);
    if (getenv("BT_STATES"))
      printf("    learned states: %d minutes, off by %.1f %%; the filter off by %.1f %%\n", cellN,
             cellErr / std::max(1, cellN), modelErr / std::max(1, modelN));
    printf("  mean error over the cycle: %.1f %% shown, %.1f min left\n", pe, le);
    if (cycle >= 4) sumPctErr += pe, sumLeftErr += le, ++nErr;
    const double predicted = midAt + mid.minutesLeft;
    const double err = std::abs(predicted - lasted) / lasted;
    if (cycle >= 4) worstLeft = std::max(worstLeft, err);
    printf("cycle %d: duty %.2f brightness %d lasted %.0f min; at 15 min (truth %.0f %%) shown %d %%, %d min left -> "
           "%.0f (%+.0f %%) %s\n",
           cycle, duty, backlight, lasted, midSoc, mid.pct, mid.minutesLeft, predicted, 100 * (predicted - lasted) / lasted,
           mono ? "" : "NOT MONOTONIC");
    CHECK(mono, "cycle %d not monotonic", cycle);
    PrintModel(sim.bt);
  }
  printf("after learning: mean error %.1f %% shown, %.1f min left\n", sumPctErr / nErr, sumLeftErr / nErr);
  // (at 15 min: the voltage still relaxing from the charge, trusted little)
  CHECK(worstLeft < 0.25, "time left off by %.0f %% after learning", worstLeft * 100);
  const auto& m = sim.bt.model();
  CHECK(std::abs(m.weight(2) - 1.2) < 0.5, "vibration weight %.2f (truth 1.2)", m.weight(2));
  const auto st = sim.bt.Stats();
  CHECK(st.healthPct >= 15 && st.healthPct <= 40, "health %d", st.healthPct);

  // A session much heavier than usual (the motor all the time, a weight the
  // model has not seen that high): flagged.
  sim.Charge(200, &gotFull);
  sim.Charge(3, &gotFull);
  sim.tr.w[0] *= 1.8;  // (an anomaly: something else drains)
  bool mono = true;
  int last = -1, maxPct = 0;
  while (!sim.off) sim.Battery(1, 4, 0.05, true, &last, &mono, &maxPct);
  printf("heavy session: fast sessions %d\n", sim.bt.Stats().fastSessions);
  if (getenv("BT_VERBOSE")) {
    std::ifstream f(dir / L"battery_sessions.csv");
    for (std::string l; std::getline(f, l);) printf("    %s\n", l.c_str());
  }
  PrintModel(sim.bt);
  {
    std::ifstream f(dir / L"battery_sessions.csv");
    std::string l, lastLine;
    while (std::getline(f, l)) lastLine = l;
    CHECK(!lastLine.empty() && lastLine.back() == 'H', "the heavy session was not flagged: %s", lastLine.c_str());
  }
  // The model off for this use (a dim screen drains less than learned, the
  // real case of 2026-12-02: 5 min left shown, the curve saying 20): the
  // time left must follow what the charge does, once it was followed a while.
  {
    sim.tr.w[0] /= 1.8;
    for (double k : {0.7, 1.35}) {
      sim.Charge(200, &gotFull);
      sim.Charge(3, &gotFull);
      sim.tr.w[0] *= k;
      int lastP = -1, maxP = 0;
      bool mono2 = true;
      std::vector<int> lefts;
      const int64_t t0 = sim.t;
      std::vector<std::array<double, 4>> rows;  // truth, shown, filter, rate
      while (!sim.off) {
        auto v = sim.Battery(1, 2, 0.05, true, &lastP, &mono2, &maxP);
        lefts.push_back(v.minutesLeft);
        rows.push_back({sim.soc, (double)v.pct, sim.bt.model().soc(), 0});
      }
      if (getenv("BT_OFF"))
        for (size_t i = 0; i < rows.size(); i += 5)
          printf("    +%3zu min: truth %5.1f shown %3.0f filter %5.1f left %3d (really %.0f)\n", i + 1, rows[i][0],
                 rows[i][1], rows[i][2], lefts[i], (sim.t - t0) / 60.0 - (i + 1));
      const double lasted = (sim.t - t0) / 60.0;
      double le = 0;
      int ln = 0;
      for (size_t i = 25; i < lefts.size(); ++i)
        if (lefts[i] >= 0) le += std::abs(lefts[i] - (lasted - (i + 1))), ++ln;
      printf("model off (drain x%.2f): lasted %.0f min, time left off by %.1f min on average after 25 min\n", k,
             lasted, le / std::max(1, ln));
      sim.tr.w[0] /= k;
    }
    sim.tr.w[0] *= 1.8;
  }
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

// The app log's periodic lines: "HH:MM:SS.mmm GamePad : batterie niveau L brut R alim 0xPP -> ..."
int Replay(const char* path, const char* ini) {
  auto dir = FreshDir(L"battery_test_replay");
  if (ini) std::filesystem::copy_file(ini, dir / L"battery.ini");  // (starting from what an app had learned)
  BatteryTracker bt(dir);
  PrintModel(bt);
  std::ifstream in(path);
  std::string line;
  int64_t t0 = (int64_t)time(nullptr) - 24 * 3600, last = -1;
  int n = 0;
  while (std::getline(in, line)) {
    auto p = line.find("batterie niveau");
    if (p == std::string::npos) continue;
    int h, mi, s, lvl, raw, pw;
    if (sscanf(line.c_str(), "%d:%d:%d", &h, &mi, &s) != 3) continue;
    if (sscanf(line.c_str() + p, "batterie niveau %d brut %d alim 0x%x", &lvl, &raw, &pw) != 3) continue;
    const int64_t t = t0 + h * 3600 + mi * 60 + s;
    auto v = bt.UpdateAt(t, (uint8_t)lvl, (uint8_t)raw, (uint8_t)pw);
    if (t - last >= 60) {
      printf("%02d:%02d level %d raw %3d -> %s %3d %% left %d min, soc %.1f\n", h, mi, lvl, raw,
             v.state == PowerState::Battery ? "battery" : v.state == PowerState::Charging ? "charging" : "full", v.pct,
             v.state == PowerState::Charging ? v.minutesToFull : v.minutesLeft, bt.model().soc());
      last = t;
    }
    ++n;
  }
  PrintModel(bt);
  printf("%d readings\n", n);
  return 0;
}
// The app's history (battery.csv, a point per minute) played back as the pad's
// readings every 5 s, from nothing learned: on each discharge that ran to the
// shut-down, how far the time left and the percentage shown were from what
// happened. `battery_test --csv battery.csv [-v]`
int ReplayCsv(const char* path, bool verbose) {
  struct Row {
    int64_t t;
    char st;
    double raw, screen, vib, spk;
    int level, cam;
  };
  std::vector<Row> rows;
  {
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
      Row r{};
      long long t;
      int pct, raw10, soc10;
      if (sscanf(line.c_str(), "%lld,%d,%c,%d,%d,%d,%lf,%lf,%d,%lf", &t, &pct, &r.st, &raw10, &r.level, &soc10,
                 &r.screen, &r.vib, &r.cam, &r.spk) != 10)
        continue;
      r.t = t;
      r.raw = raw10 / 10.0;
      rows.push_back(r);
    }
  }
  auto dir = FreshDir(L"battery_test_csv");
  BatteryTracker bt(dir);
  PadLoad load;
  struct Shown {
    int64_t t;
    int left, pct;
  };
  std::vector<Shown> run;  // the current discharge, as shown
  int64_t runT0 = 0;
  double sumAbs = 0, sumBias = 0, sumPct = 0;
  int n = 0, runs = 0;
  auto endRun = [&](int64_t endT, bool toShutDown) {
    if (getenv("BT_DEBUG")) printf("end of a run: %zu points, to the shut-down %d\n", run.size(), (int)toShutDown);
    if (toShutDown && run.size() > 20) {
      ++runs;
      const double total = (endT - runT0) / 60.0;
      double a = 0, b = 0, p = 0;
      int k = 0;
      std::string trace;
      for (size_t i = 0; i < run.size(); ++i) {
        const Shown& s = run[i];
        const double really = (endT - s.t) / 60.0;
        if (s.left < 0) continue;
        a += std::abs(s.left - really), b += s.left - really;
        p += std::abs(s.pct - 100.0 * really / total);  // (as if it had been full at the start)
        ++k;
        if (verbose && i % 4 == 0) trace += std::format(" {:.0f}:{}/{}%", really, s.left, s.pct);
      }
      printf("run of %4.1f min: time left off by %4.1f min on average (bias %+5.1f), %% off by %4.1f%s\n", total,
             a / std::max(1, k), b / std::max(1, k), p / std::max(1, k), k ? "" : " (nothing shown)");
      if (verbose) printf("   really:shown/pct%s\n", trace.c_str());
      sumAbs += a, sumBias += b, sumPct += p, n += k;
    }
    run.clear();
  };
  int64_t prevT = 0;
  char prevSt = 0;
  for (size_t i = 0; i < rows.size(); ++i) {
    const Row& r = rows[i];
    if (prevT && r.t - prevT > 150) {  // the pad was away
      if (prevSt == 'B') endRun(prevT + 60, rows[i - 1].level <= 3);
      bt.DisconnectedAt(prevT + 60);
    }
    // The minute up to this point, every 5 s (the raw between this point and the next one).
    const Row* next = i + 1 < rows.size() && rows[i + 1].t - r.t <= 150 ? &rows[i + 1] : nullptr;
    for (int s = 0; s < 60; s += 5) {
      const int64_t t = r.t + s;
      double raw = r.raw;
      if (next && next->raw > 0 && raw > 0) raw += (next->raw - raw) * s / 60.0;
      uint8_t power = r.st == 'B' ? 0 : r.st == 'C' ? (drc::PWR_USB | drc::PWR_CHARGING) : drc::PWR_USB;
      load.backlight = (int)std::lround(r.screen * 5);
      load.camera = r.cam != 0;
      load.vibrationS += r.vib * 5;
      load.speakerS += r.spk * 5;
      if (r.st == 'B' && raw <= 0) continue;  // (no reading yet)
      auto v = bt.UpdateAt(t, r.st == 'B' ? (uint8_t)r.level : 0, (uint8_t)std::lround(raw), power, load);
      if (r.st == 'B' && s == 0) {
        if (run.empty()) runT0 = t;
        run.push_back({t, v.minutesLeft, v.pct});
      }
    }
    // Plugged in: at the end (its lowest level, the reading at the cut-off), or before.
    if (r.st != 'B' && prevSt == 'B') endRun(prevT + 60, rows[i - 1].level <= 3 && rows[i - 1].raw < 146);
    prevT = r.t, prevSt = r.st;
  }
  if (prevSt == 'B') endRun(prevT + 60, rows.back().level <= 3);
  printf("%d runs to the shut-down: time left off by %.1f min on average (bias %+.1f), %% off by %.1f\n", runs,
         sumAbs / std::max(1, n), sumBias / std::max(1, n), sumPct / std::max(1, n));
  PrintModel(bt);
  return 0;
}
}  // namespace

int main(int argc, char** argv) {
  if (argc >= 3 && !strcmp(argv[1], "--csv")) return ReplayCsv(argv[2], argc >= 4 && !strcmp(argv[3], "-v"));
  // --replay app.log [battery.ini]
  if (argc >= 3 && !strcmp(argv[1], "--replay")) return Replay(argv[2], argc >= 4 ? argv[3] : nullptr);
  Healthy();
  Worn();
  StaleCharge();
  ShortCharge();
  ChargedOffFromHigh();
  printf(g_fail ? "FAILED (%d)\n" : "OK\n", g_fail);
  return g_fail ? 1 : 0;
}
