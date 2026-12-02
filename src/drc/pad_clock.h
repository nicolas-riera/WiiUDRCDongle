#pragma once
// The pad's own clock, from its input reports: it sends one every ~5.56 ms
// (numbered), so their receive times (radio TSF) against their numbers give
// its period. A report waits more or less for the air (never less than its
// flight), so the line is fitted on the earliest arrivals.
#include <cstdint>
#include <deque>
#include <mutex>

namespace drc {

class PadClock {
 public:
  // `ourUs`: the same receive time on our clock (QPC, µs): the TSF less
  // its offset to QPC then.
  void Add(uint16_t seq, uint64_t tsf, double ourUs);
  void Reset();
  struct Fit {
    bool ok = false;
    double periodUs = 0;     // between two reports, TSF µs
    double periodOurUs = 0;  // ... on our clock (QPC µs)
    double spanS = 0;     // the reports it was fitted on
    int count = 0;
    // Where `tsf` falls in `reports` report periods (us, 0..reports * periodUs).
    double atTsf(uint64_t tsf, int reports = 1) const;
    uint64_t t0 = 0;                   // (a report sent at t0 + k * periodUs)
    double t0Frac = 0;
  };
  // Fitted on the reports of the last `windowS` seconds.
  Fit Get(double windowS = 30) const;

 private:
  struct Sample {
    int64_t n;     // report number (unwrapped)
    uint64_t tsf;  // receive time
    double ourUs;  // (on our clock)
  };
  mutable std::mutex mu_;
  std::deque<Sample> samples_;
  int64_t lastN_ = -1;
};

}  // namespace drc
