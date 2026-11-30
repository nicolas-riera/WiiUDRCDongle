// Stick calibration checks: a resting stick off the nominal centre reads 0
// and reaches full travel both ways; optionally replays raw readings
// (u16 x 4 per report, as the pad sends them) and prints what was learned.
#include "drc/stick_cal.h"

#include <cmath>
#include <cstdio>
#include <vector>

static int g_fail = 0;

static void Check(const char* name, bool ok) {
  printf("%-44s %s\n", name, ok ? "OK" : "FAIL");
  g_fail += !ok;
}

int main(int argc, char** argv) {
  {
    drc::StickCalibration c;
    drc::InputState s;
    int64_t t = 0;
    auto feed = [&](int lx, int ly, int rx, int ry, int n) {
      for (int i = 0; i < n; ++i, t += 5) {
        s.rawSticks[0] = (uint16_t)(lx + (i & 1)), s.rawSticks[1] = (uint16_t)ly;
        s.rawSticks[2] = (uint16_t)(rx + (i % 3 == 0)), s.rawSticks[3] = (uint16_t)ry;
        c.Apply(s, t);
      }
    };
    feed(2127, 2091, 1994, 1942, 600);  // the user's pad at rest, 3 s
    Check("rest reads 0", s.lx == 0 && s.ly == 0 && s.rx == 0 && s.ry == 0);
    feed(2127, 2091, 1994, 1942 + 1000, 20);
    Check("up 1000 from the real centre is full", s.ry > 0.99f);
    feed(2127, 2091, 1994, 1942 + 500, 20);
    Check("half up reads about half", std::abs(s.ry - 0.48f) < 0.06f);
    feed(2127, 2091, 1994, 1942 + 1220, 20);  // pushed to its gate: travel learned
    feed(2127, 2091, 1994, 1942 + 1000, 20);
    Check("after a full push, 1000 up is not full", s.ry > 0.75f && s.ry < 0.9f);
    feed(2127, 2091, 1994, 1942 - 1150, 20);
    Check("down full", s.ry < -0.99f);
    feed(2127, 2091, 1994 + 850, 1942 + 850, 20);  // diagonal: round limit
    Check("diagonal stays within the circle", std::hypot(s.rx, s.ry) <= 1.0001f);
    feed(2127, 2091, 1994 + 500, 1942, 20);
    Check("a diagonal does not learn the travel", std::abs(s.rx - 0.48f) < 0.06f);
    feed(2127, 2091, 1994, 1942 + 60, 20);
    Check("small push near rest stays small", s.ry >= 0 && s.ry < 0.03f);
    // Held still off centre for 1 s: not taken for the centre.
    feed(2127, 2091, 1994, 1942 + 300, 200);
    feed(2127, 2091, 1994, 1942, 100);
    Check("held 1 s off centre: centre kept", s.ry == 0);
    printf("%s", c.Serialize().c_str());
  }
  if (argc > 1) {
    FILE* f = fopen(argv[1], "rb");
    if (!f) return 2;
    drc::StickCalibration c;
    drc::InputState s;
    uint16_t r[4];
    int64_t t = 0;
    double peak[4][2] = {};
    while (fread(r, 2, 4, f) == 4) {
      for (int i = 0; i < 4; ++i) s.rawSticks[i] = r[i];
      c.Apply(s, t += 5);
      float v[4] = {s.lx, s.ly, s.rx, s.ry};
      for (int i = 0; i < 4; ++i) peak[i][0] = std::min<double>(peak[i][0], v[i]), peak[i][1] = std::max<double>(peak[i][1], v[i]);
    }
    fclose(f);
    printf("replay %s:\n%s", argv[1], c.Serialize().c_str());
    for (int i = 0; i < 4; ++i) printf("axis%d range %.3f .. %.3f\n", i, peak[i][0], peak[i][1]);
  }
  printf(g_fail ? "\n%d failed\n" : "\nAll pass.\n", g_fail);
  return g_fail ? 1 : 0;
}
