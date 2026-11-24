#include "battery/sessions.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <string>

namespace app::battery {

namespace {
constexpr int64_t kKeepS = 30LL * 24 * 3600;
constexpr double kJudgeMin = 10;  // shorter sessions say too little
constexpr char kHeader[] =
    "start,end,minutes,soc0,soc1,predicted,base,screen,vibration,camera,speaker,alarms,health,reason,flag";
}  // namespace

SessionLog::SessionLog(std::filesystem::path csv) : csv_(std::move(csv)) { Load(); }

void SessionLog::Begin(int64_t now, double soc, const DrainModel& m) {
  start_ = now;
  soc0_ = soc;
  minutes_ = 0;
  xInt_ = {};
  alarms_ = 0;
  for (int f = 0; f < kFeatures; ++f) w0_[f] = m.weight(f);
}

void SessionLog::Add(double dt, const Features& x) {
  if (!active() || dt <= 0) return;
  minutes_ += dt;
  for (int f = 0; f < kFeatures; ++f) xInt_[f] += x[f] * dt;
}

void SessionLog::Forget() { start_ = 0; }

std::optional<SessionRecord> SessionLog::End(int64_t now, double soc, char reason, int healthPct) {
  if (!active()) return std::nullopt;
  SessionRecord r;
  r.start = start_;
  r.end = now;
  r.minutes = minutes_;
  r.soc0 = soc0_;
  r.soc1 = soc;
  r.alarms = alarms_;
  r.healthPct = healthPct;
  r.reason = reason;
  for (int f = 0; f < kFeatures; ++f) {
    r.predicted += w0_[f] * xInt_[f];
    r.load[f] = minutes_ > 0 ? xInt_[f] / minutes_ : 0;
  }
  start_ = 0;
  if (minutes_ < kJudgeMin || soc0_ < 0 || soc < 0) return std::nullopt;
  const double used = soc0_ - soc, margin = std::max(6.0, 0.4 * r.predicted);
  if (used - r.predicted > margin) r.flag = 'H';
  else if (r.predicted - used > margin) r.flag = 'L';
  recent_.push_back(r);
  const bool fresh = !std::filesystem::exists(csv_);
  if (FILE* f = _wfopen(csv_.c_str(), L"ab")) {
    if (fresh) fprintf(f, "%s\n", kHeader);
    fprintf(f, "%lld,%lld,%.1f,%.1f,%.1f,%.1f,%.3f,%.3f,%.3f,%.3f,%.3f,%d,%d,%c,%c\n", (long long)r.start,
            (long long)r.end, r.minutes, r.soc0, r.soc1, r.predicted, r.load[0], r.load[1], r.load[2], r.load[3],
            r.load[4], r.alarms, r.healthPct, r.reason, r.flag);
    fclose(f);
  }
  return r;
}

int SessionLog::FlaggedSince(int64_t t, char flag) const {
  return (int)std::count_if(recent_.begin(), recent_.end(), [&](const SessionRecord& r) { return r.end >= t && r.flag == flag; });
}

bool SessionLog::FastInARow(int n) const {
  if ((int)recent_.size() < n) return false;
  return std::all_of(recent_.end() - n, recent_.end(), [](const SessionRecord& r) { return r.flag == 'H'; });
}

void SessionLog::Load() {
  std::ifstream in(csv_);
  std::string line;
  const int64_t since = (int64_t)time(nullptr) - kKeepS;
  size_t total = 0;
  while (std::getline(in, line)) {
    ++total;
    SessionRecord r;
    long long a, b;
    if (sscanf(line.c_str(), "%lld,%lld,%lf,%lf,%lf,%lf,%lf,%lf,%lf,%lf,%lf,%d,%d,%c,%c", &a, &b, &r.minutes, &r.soc0,
               &r.soc1, &r.predicted, &r.load[0], &r.load[1], &r.load[2], &r.load[3], &r.load[4], &r.alarms,
               &r.healthPct, &r.reason, &r.flag) != 15)
      continue;
    r.start = a;
    r.end = b;
    if (r.end >= since) recent_.push_back(r);
  }
  if (total > recent_.size() + 500) {  // trim the old ones
    if (FILE* f = _wfopen(csv_.c_str(), L"wb")) {
      fprintf(f, "%s\n", kHeader);
      for (auto& r : recent_)
        fprintf(f, "%lld,%lld,%.1f,%.1f,%.1f,%.1f,%.3f,%.3f,%.3f,%.3f,%.3f,%d,%d,%c,%c\n", (long long)r.start,
                (long long)r.end, r.minutes, r.soc0, r.soc1, r.predicted, r.load[0], r.load[1], r.load[2], r.load[3],
                r.load[4], r.alarms, r.healthPct, r.reason, r.flag);
      fclose(f);
    }
  }
}

}  // namespace app::battery
