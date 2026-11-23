// Offline simulation of the battery estimator (no pad needed).
// Full charge -> unplug (inflated raw) -> 3 h on battery -> plug at ~15 % ->
// charge -> unplug.
#include "app/battery.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>

using namespace app;

namespace {
int g_fail = 0;
#define CHECK(c, ...)                         \
  do {                                        \
    if (!(c)) {                               \
      ++g_fail;                               \
      printf("FAIL line %d: %s  ", __LINE__, #c); \
      printf(__VA_ARGS__);                    \
      printf("\n");                           \
    }                                         \
  } while (0)

// "True" pad: its own voltage curve (differs a little from the estimator's).
double RawFromSoc(double s, double extra) {
  static const double kX[] = {0, 6, 14, 30, 50, 68, 84, 95, 100};
  static const double kV[] = {0, 0.11, 0.24, 0.37, 0.52, 0.66, 0.81, 0.93, 1};
  s = std::fmax(0, std::fmin(100, s));
  double x = 1;
  for (int i = 1; i < 9; ++i)
    if (s <= kX[i]) {
      x = kV[i - 1] + (kV[i] - kV[i - 1]) * (s - kX[i - 1]) / (kX[i] - kX[i - 1]);
      break;
    }
  return 139 + x * 21 + extra;
}
int LevelFromSoc(double s) { return s <= 5 ? 2 : s <= 15 ? 3 : s < 45 ? 4 : s < 70 ? 5 : 6; }

struct Sim {
  BatteryTracker bt;
  int64_t t;
  double soc;  // truth
  double charged = 0;  // time since unplug (s), for the inflation
  int seq = 0;
  explicit Sim(std::filesystem::path d, double s0) : bt(d), t((int64_t)time(nullptr) - 20 * 24 * 3600), soc(s0) {}

  double Noise() { return ((seq++ * 7919) % 101 - 50) / 50.0 * 0.8; }  // +-0.8 raw, deterministic

  BatteryView Battery(int minutes, double drainPerMin, bool afterCharge, int* lastPct, bool* monotonic, int* maxPct) {
    BatteryView v;
    for (int s = 0; s < minutes * 60; s += 5) {
      t += 5;
      soc -= drainPerMin * 5 / 60.0;
      if (afterCharge) charged += 5;
      double infl = afterCharge ? 9 * std::exp(-charged / 400.0) : 0;
      int lvl = LevelFromSoc(soc + (afterCharge && charged < 600 ? 25 : 0));
      v = bt.UpdateAt(t, (uint8_t)lvl, (uint8_t)std::lround(RawFromSoc(soc, infl) + Noise()), 0);
      if (v.pct > *maxPct) *maxPct = v.pct;
      if (*lastPct >= 0 && v.pct > *lastPct) *monotonic = false;
      *lastPct = v.pct;
    }
    return v;
  }
  BatteryView Charge(int minutes, bool* gotFull) {
    BatteryView v;
    for (int s = 0; s < minutes * 60; s += 5) {
      t += 5;
      double rate = soc < 80 ? 52.0 : 20.8;  // %/h truth: ~2.5 h for 0 -> 100
      soc = std::fmin(100, soc + rate * 5 / 3600.0);
      bool full = soc >= 100;
      uint8_t power = full ? 0x81 : 0xC1;  // external (+ charging bit)
      v = bt.UpdateAt(t, 0, (uint8_t)std::lround(RawFromSoc(soc, 18) + Noise()), power);
      if (v.state == PowerState::Full) *gotFull = true;
    }
    charged = 0;
    return v;
  }
};
}  // namespace

int main() {
  auto dir = std::filesystem::temp_directory_path() / L"battery_test_dir";
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir);

  const double kDrain = 100.0 / 200;  // this pad truly lasts 3 h 20
  Sim sim(dir, 60);
  bool mono = true, gotFull = false;
  int last = -1, maxPct = 0;

  // 1. Start at 60 % on battery for 10 min, then a full charge.
  auto v = sim.Battery(10, kDrain, false, &last, &mono, &maxPct);
  printf("start: truth %.1f shown %d\n", sim.soc, v.pct);
  CHECK(std::abs(v.pct - sim.soc) <= 15, "initial estimate %d vs %.1f", v.pct, sim.soc);
  v = sim.Charge(180, &gotFull);
  CHECK(gotFull && v.state == PowerState::Full, "should be full");

  // 2. Five minutes full, then unplug: must not drop below ~90, then decay.
  sim.Charge(5, &gotFull);
  last = -1;
  mono = true;
  maxPct = 0;
  v = sim.Battery(1, kDrain, true, &last, &mono, &maxPct);
  printf("unplug after full: truth %.1f shown %d\n", sim.soc, v.pct);
  CHECK(v.pct >= 97 && v.pct <= 100, "after full charge shown %d", v.pct);

  // 3. 3 h on battery down to ~15 %: monotonic, tracks the truth.
  int worst = 0;
  for (int m = 0; m < 150; m += 10) {
    v = sim.Battery(10, kDrain, true, &last, &mono, &maxPct);
    worst = std::max(worst, (int)std::lround(std::abs(v.pct - sim.soc)));
    printf("  +%3d min: truth %5.1f shown %3d left %d min\n", m + 10, sim.soc, v.pct, v.minutesLeft);
  }
  printf("worst error %d, monotonic %d\n", worst, (int)mono);
  CHECK(mono, "percentage went up on battery");
  CHECK(worst <= 12, "worst error %d", worst);

  // 4. Plug at about 15 %, charge 25 min, unplug: not 100, near the truth.
  CHECK(sim.soc > 5 && sim.soc < 25, "scenario: truth at plug %.1f", sim.soc);
  double atPlug = sim.soc;
  v = sim.Charge(2, &gotFull);  // plug flap handled; charging now
  v = sim.Charge(23, &gotFull);
  printf("charging: shown pct %d, %d min to full\n", v.pct, v.minutesToFull);
  last = -1;
  mono = true;
  maxPct = 0;
  v = sim.Battery(1, kDrain, true, &last, &mono, &maxPct);
  printf("unplug after short charge: from %.1f truth %.1f shown %d\n", atPlug, sim.soc, v.pct);
  CHECK(v.pct < 100 && v.pct >= sim.soc - 12 && v.pct <= sim.soc + 14, "shown %d truth %.1f", v.pct, sim.soc);
  for (int m = 0; m < 30; m += 5) {
    v = sim.Battery(5, kDrain, true, &last, &mono, &maxPct);
    printf("  +%2d min: truth %5.1f shown %3d\n", m + 5 + 1, sim.soc, v.pct);
  }
  CHECK(mono, "percentage went up after the short charge");
  CHECK(maxPct < 70, "max shown %d truth %.1f", maxPct, sim.soc);

  // 5. Restart in the middle of a session: state is carried over.
  int before = v.pct;
  {
    BatteryTracker again(dir);
    auto w = again.UpdateAt(sim.t + 10, (uint8_t)LevelFromSoc(sim.soc), (uint8_t)std::lround(RawFromSoc(sim.soc, 0)), 0);
    printf("after restart: before %d now %d\n", before, w.pct);
    CHECK(std::abs(w.pct - before) <= 3, "restart %d vs %d", w.pct, before);
  }

  std::filesystem::remove_all(dir, ec);
  printf(g_fail ? "FAILED (%d)\n" : "OK\n", g_fail);
  return g_fail ? 1 : 0;
}
