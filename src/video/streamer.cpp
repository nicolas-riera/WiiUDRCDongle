#include "video/streamer.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace video {

namespace {
std::vector<uint8_t> BlackFrame() {
  // Limited-range BT.601 black: Y=16, U=V=128.
  std::vector<uint8_t> f(kI420Size, (uint8_t)128);
  memset(f.data(), 16, (size_t)kWidth * kHeight);
  return f;
}
int64_t QpcNow() {
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return t.QuadPart;
}
int64_t QpcFreq() {
  LARGE_INTEGER f;
  QueryPerformanceFrequency(&f);
  return f.QuadPart;
}
}  // namespace

Streamer::Streamer(drc::Session& session) : session_(session) {
  char v[16] = {};
  if (GetEnvironmentVariableA("DRC_VTS", v, sizeof(v))) tsShiftUs = atoi(v);  // diagnostics
  timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
  if (!timer_) timer_ = CreateWaitableTimerW(nullptr, FALSE, nullptr);
}

Streamer::~Streamer() {
  Stop();
  if (timer_) CloseHandle(timer_);
}

void Streamer::Start() {
  if (thread_.joinable()) return;
  stop_ = false;
  idr_ = true;
  {
    std::lock_guard l(frameMutex_);
    if (pending_.empty()) {
      pending_ = BlackFrame();
      ++pushed_;
    }
  }
  thread_ = std::thread([this] { Run(); });
}

void Streamer::Stop() {
  if (!thread_.joinable()) return;
  stop_ = true;
  thread_.join();
}

void Streamer::PushFrame(std::vector<uint8_t> i420) {
  if (i420.size() != kI420Size) return;
  std::lock_guard l(frameMutex_);
  pending_ = std::move(i420);
  ++pushed_;
}

void Streamer::ShowBlack() { PushFrame(BlackFrame()); }

void Streamer::Run() {
  // At each 59.94 Hz tick T, as the console does (docs/console-stream.md):
  // - the latest picture is taken and stamped with the radio TSF at T (its
  //   capture time; the stamps advance by exactly 16683.33 us and are slewed
  //   slowly toward the TSF estimate, whose offset jumps);
  // - its video format packet is queued for T + 0.9 ms;
  // - it is encoded, and its chunks are queued from T + 6 ms (the session's
  //   pacer sends chunk i at +2.78 ms * i, packets spread over the slot).
  // IDR frames: the first one, then one per request of the pad (it repeats
  // its request until an IDR is decoded, so requests within idrGap frames of
  // the last IDR are already answered).
  SetThreadDescription(GetCurrentThread(), L"video-streamer");
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
  auto encp = std::make_unique<H264Encoder>();
  if (!encp->ok()) return;

  std::vector<uint8_t> current;
  bool inited = false;
  int sinceIdr = 1 << 20, idrFails = 0, frameNo = 0, lastReset = -1000, pauseTicks = 0;
  int resetShift = 0, failStart = 0, lastKick = -100000;
  // Budget factor that keeps each frame within its period. Each 1400-byte
  // packet takes ~0.5 ms to hand to the dongle: runs of 42 KB frames (fast
  // motion, 32 packets) took 17-19 ms to send, every frame left later than
  // the one before, and once they were 5-14 ms late the pad asked for IDRs
  // and refused frames (flight recordings 23:45:30, 23:45:52, 23:49:18,
  // 2026-11-22): the ~1 s freezes and the pad errors. Driven by the pacer's
  // real lag; only lowered while packets fall behind, so static pictures,
  // refinement and single page changes keep the full budget.
  double onTimeScale = 1.0;
  // Sustained rate cap (leaky bucket): with every frame on time, ~1.5 s of
  // 33-42 KB frames still made the pad ask for IDRs (flight recording
  // 23:55:18, 2026-11-22), while 25 KB frames went on for minutes. The
  // console averages 3-4 KB per frame, p99 20 KB. Frames may average
  // kRateBytes; up to kBurstBytes more go through at once (page changes).
  // (28 KB / 40 KB: Ball x Pit still froze the pad after 24 frames at the
  // 28 KB cap, flight recording 00:25:38, 2026-11-23.)
  constexpr double kRateBytes = 20000, kBurstBytes = 30000, kFullFrameBytes = 42000;
  double bucket = 0;
  bool lowLatency = !GetEnvironmentVariableA("DRC_LATE", nullptr, 0);  // diagnostics: DRC_LATE=1 sends one tick later
  constexpr int kIdrBytes0 = 5000;
  static constexpr int kIdrBytes[] = {5000, 5000, 5000, 5000};
  static constexpr double kScale[] = {1.0, 0.7, 0.6, 0.6};
  static const int idrGap = [] {  // diagnostics: DRC_IDR_GAP (frames)
    char v[8] = {};
    return GetEnvironmentVariableA("DRC_IDR_GAP", v, sizeof(v)) ? atoi(v) : 15;
  }();
  const int64_t freq = QpcFreq();
  const int64_t period = freq * 1001 / 60000;  // 59.94 Hz
  const int64_t vfmtDelay = freq * 900 / 1000000, chunk0Delay = freq * 6000 / 1000000;
  constexpr uint64_t kPeriod3 = 50050;  // 16683.33 us in thirds of us
  uint64_t ts3 = 0;
  bool anchored = false;
  int farTicks = 0;
  int idrWait = -1;  // ticks left before the IDR answering a request (-1: none)
  bool holdAfterIdr = false;
  int64_t next = QpcNow();

  int pollTicks = 0;
  while (!stop_) {
    // Diagnostics: %APPDATA%/WiiUDRCDongle/diag-replay.txt holding a replay
    // file path starts a console stream replay (deleted once read).
    if (++pollTicks >= 60) {
      pollTicks = 0;
      char p[MAX_PATH] = {};
      if (GetEnvironmentVariableA("APPDATA", p, sizeof(p))) {
        std::string trig = std::string(p) + "/WiiUDRCDongle/diag-replay.txt";
        if (FILE* f = fopen(trig.c_str(), "rb")) {
          char path[MAX_PATH] = {};
          size_t n = fread(path, 1, sizeof(path) - 1, f);
          fclose(f);
          DeleteFileA(trig.c_str());
          while (n && (unsigned char)path[n - 1] <= 32) path[--n] = 0;
          // "path|leadUs": stamps shifted from our TSF at the first packet.
          int lead = -6000;
          if (char* bar = strchr(path, '|')) *bar = 0, lead = atoi(bar + 1);
          session_.StartReplay(path, lead);
        }
      }
    }
    const int64_t tick = QpcNow();
    uint32_t target = (uint32_t)session_.TsfAtQpc(tick) + (uint32_t)(tsShiftUs.load() + resetShift);
    int32_t err = (int32_t)(target - (uint32_t)(ts3 / 3));
    if (std::abs(err) > std::abs(maxTsErrUs.load())) maxTsErrUs = err;
    // Re-anchor only on a lasting offset (10 ticks): one tick woken 14 ms
    // late re-anchored the stamps forward, then back on the next tick (steps
    // of +30.9 then +5.9 ms), and the pad stopped decoding for 65 s (flight
    // recording 00:19:07, 2026-11-23). A late tick keeps its regular stamp.
    farTicks = (err > 5000 || err < -5000) ? farTicks + 1 : 0;
    if (!anchored || farTicks >= 10) {
      farTicks = 0;
      if (anchored) ++tsReanchors;
      anchored = true;
      ts3 = (uint64_t)target * 3;
    } else if (err > 200 || err < -200) {
      ts3 += err > 0 ? 60 : (uint64_t)-60;  // 20 us
    }
    const uint32_t ts = (uint32_t)(ts3 / 3);
    ts3 += kPeriod3;
    {
      std::lock_guard l(frameMutex_);
      if (!pending_.empty()) {
        current = std::move(pending_);
        pending_.clear();
      }
    }
    if (!current.empty()) {
      bool idr = !inited;
      // How the console answers the pad's IDR requests (its capture,
      // docs/console-stream.md): from the first request it stops sending
      // frames (the video format packet still goes out every tick), sends one
      // IDR on the third tick (~35 ms), skips the tick after it, then resumes.
      // Ours sent the IDR at once followed by big refinement frames, and
      // mid-session the pad refused it, even when the request came during a
      // still picture of 130-byte frames (flight recordings 00:41:57,
      // 00:43:57, 2026-11-23). (A first try, 2026-11-22, was mixed with three
      // other changes that broke the stream.)
      bool holdOnly = false;
      if (inited && idr_ && sinceIdr >= idrGap && idrWait < 0) {
        idr_ = false;
        idrWait = 2;
      } else if (idr_ && sinceIdr < idrGap) {
        ++idrsDropped;
      }
      if (idrWait > 0) {
        --idrWait;
        holdOnly = true;
      } else if (idrWait == 0) {
        idrWait = -1;
        idr = true;
        holdAfterIdr = true;
      } else if (holdAfterIdr) {
        holdAfterIdr = false;
        holdOnly = true;
      }
      if (!inited) idr_ = false;
      if (idr) {
        // The pad repeats its request until it decodes an IDR: a request
        // within 2 s of our last IDR means that one was not taken (too big
        // for it, or lost). Each such failure makes the next IDR smaller;
        // refinement restores the picture quality right after.
        // The P frame budgets shrink too while this lasts (a P frame the
        // pad could not take is what made it ask in the first place).
        // (Smaller IDRs did not help: even 1.1 KB/chunk ones were refused
        // mid-session, and they made the startup look like 144p.)
        if (inited && sinceIdr < 120) {
          if (!idrFails) failStart = frameNo;
          idrFails = std::min(idrFails + 1, 3);
        } else {
          idrFails = 0;
        }
        // Mid-session the pad never came back from this state on its own
        // (minutes; stream resets, other stamps or another TID changed
        // nothing), while right after a connection it always does: after 4 s
        // of refusals, make it reconnect.
        // (Not in the first 15 s: the startup phase recovers by itself.)
        // (Begun in the first 15 s, when the pad normally recovers by
        // itself: after 10 s. One such state lasted 65 s, 2026-11-23.)
        const int kickAfter = failStart > 900 ? 240 : 600;
        if (idrFails >= 2 && frameNo - failStart > kickAfter && frameNo - lastKick > 1200) {
          lastKick = frameNo;
          ++padKicks;
          session_.KickPad();
        }
        // Still refused after two IDRs: the pad is stuck (seen after a 30 ms
        // radio stall: it then refused every frame, even small IDRs, for
        // minutes, while IDRs right after connecting are taken). Start the
        // stream over as at connection: new encoder, video sequence numbers
        // from 0, first-frame flags, and a short pause before the IDR.
        if (idrFails >= 2 && frameNo - lastReset > 90) {
          lastReset = frameNo;
          // (Shifting our stamps by -50..+8 ms on each reset did not help,
          // 2026-11-22 22:55: the stamps are not the cause.)
          if (frameNo - failStart < 200) session_.DumpRecent("freeze");
          encp = std::make_unique<H264Encoder>();
          session_.ResetVideoStream();
          ++streamResets;
          pauseTicks = 60;  // 1 s without video, like before a connection
        }
        encp->SetIdrChunkBytes(kIdrBytes[idrFails]);
        idrChunkBytes = kIdrBytes[idrFails];
      } else if (idrFails && sinceIdr == 600) {
        // 10 s without a request: full budgets again.
        idrFails = 0;
        encp->SetIdrChunkBytes(kIdrBytes0);
        idrChunkBytes = kIdrBytes0;
      }
      ++sinceIdr;
      if (pauseTicks > 0) {
        --pauseTicks;
        if (idr) idr_ = true;  // send it after the pause
        ++frameNo;
        goto wait;
      }
      // Like the console: the video format packet 0.9 ms after the capture
      // time, then chunk i from 6 ms + 2.78 ms * i, each sent as soon as the
      // encoder has it (DRC_OLD bit 8: libdrc timing, the whole frame one tick
      // later).
      const bool oldTiming = drc::Session::OldMask() & 8;
      const bool burst = drc::Session::OldMask() & 4;
      const int64_t slot = period / 6;
      // Low latency (default): the chunks go out as the encoder finishes
      // them, from tick + 6 ms like the console, but stamped 10.7 ms earlier,
      // so that each one reaches the pad as long after its stamp as with the
      // libdrc timing the pad accepts: 10.7 ms less latency.
      const bool early = oldTiming && lowLatency;
      const int64_t chunk0 = oldTiming && !early ? tick + period : tick + chunk0Delay;
      const uint32_t vts = early ? ts - (uint32_t)((period - chunk0Delay) * 1000000 / freq) : ts;
      ++frameNo;
      session_.SendVideoFormat(vts, oldTiming ? chunk0 : tick + vfmtDelay);
      if (holdOnly) {
        ++heldTicks;
        goto wait;
      }
      uint64_t fb = 0;
      auto sink = [&](int k, std::span<const uint8_t> data) {
        session_.SendVideoChunk(k, data, idr, vts, chunk0 + (burst ? 0 : k * slot));
        fb += data.size();
        if (data.size() > maxChunkBytes) maxChunkBytes = data.size();
      };
      {
        const int64_t lagUs = session_.maxVideoLagUs.exchange(0);
        if (lagUs > 4000) onTimeScale = std::max(0.4, onTimeScale * 0.85);
        else if (lagUs < 2000) onTimeScale = std::min(1.0, onTimeScale + 0.01);
        onTimeScalePct = (int)(onTimeScale * 100 + 0.5);
        if (lagUs > maxLagUs) maxLagUs = lagUs;
      }
      const double rateScale = std::clamp((kRateBytes + kBurstBytes - bucket) / kFullFrameBytes, 0.3, 1.0);
      rateScalePct = (int)(rateScale * 100 + 0.5);
      encp->SetBudgetScale(kScale[idrFails] * std::min(onTimeScale, rateScale));
      int64_t t0 = QpcNow();
      if (encp->Encode(current.data(), idr, sink)) {
        int64_t done = QpcNow();
        lastEncodeUs = (done - t0) * 1000000 / freq;
        if (lastEncodeUs > maxEncodeUs) maxEncodeUs = lastEncodeUs.load();
        // How late the last chunk was handed over vs. its slot (diagnostics).
        int64_t lateUs = (done - (chunk0 + 4 * slot)) * 1000000 / freq;
        if (lateUs > maxSendUs) maxSendUs = lateUs;
        bytesSent += fb;
        bucket = std::max(0.0, bucket + (double)fb - kRateBytes);
        if (fb > maxFrameBytes) maxFrameBytes = fb;
        lastFrameBytes = fb;
        const EncodeStats& es = encp->stats();
        if (es.changed && !idr) lastQpEntry = es.qpEntry;
        pendingMbs = es.pending;
        refinedMbs += es.refined;
        if (es.reused) ++skipFrames;
        ++sent;
        inited = true;
        ++encoded;
        if (idr) ++idrs, sinceIdr = 0;
      } else {
        idr_ = true;
      }
    }

  wait:
    next += period;
    int64_t now = QpcNow();
    if (next - now < freq / 1000) next = now + freq / 1000;  // late: at least 1 ms
    LARGE_INTEGER due;
    due.QuadPart = -(LONGLONG)((next - now) * 10000000 / freq);
    if (SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer_, INFINITE);
  }
  std::lock_guard l(frameMutex_);
  if (pending_.empty() && !current.empty()) {
    pending_ = std::move(current);
    ++pushed_;
  }
}

}  // namespace video
