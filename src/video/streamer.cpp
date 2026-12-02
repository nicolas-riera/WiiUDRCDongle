#include "video/streamer.h"

#include <algorithm>
#include <deque>
#include <cstdlib>
#include <cstring>

namespace video {

namespace {
// The pad's display clock against our frame grid, measured from its input
// reports (ppm; the grid's period is lengthened by it). Kept for the app's
// run: the same pad and PC crystals at the next connection.
double g_padDriftPpm = 0;

// The send phase putting chunk 0 (`baseUs` after the tick) 0.6 ms before
// the pad's vsync (`vsyncUs` in our period). Just before the grid, 0 is
// taken (a period later costs a frame of latency) if chunk 0 then still
// leaves by vsync +0.1 ms: the pad takes frames from vsync -1.5 to +0.3 ms
// only (vsync at +2.50..2.85 ms with phase 0: refused again and again,
// 2026-12-02 17:10-17:11).
int64_t AimPhase(int64_t vsyncUs, int64_t baseUs) {
  auto wrap = [](int64_t us) { return ((us % 16683) + 16683) % 16683; };
  const int64_t target = wrap(vsyncUs - 600 - baseUs);
  return target > 16683 - 1200 && wrap(vsyncUs - baseUs + 8341) - 8341 >= -100 ? 0 : target;
}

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
// Diagnostics: %APPDATA%/WiiUDRCDongle/diag-mode.txt, "key=value" lines read
// every second, to try IDR answering strategies without rebuilding.
struct Knobs {
  int hold = 0;         // ticks without a frame (video format packet only) before an IDR answer
  int skip = 0;         // ticks without a frame after an IDR
  int post = 0;         // frames after an IDR with budgets scaled by postPct
  int postPct = 100;
  int resets = 0;       // stream resets while the pad keeps asking (they kept it from decoding: off)
  int restore = 0;      // send phase walked back to 0 after a stall (made the stalls come back: off)
  int waitlink = 1;     // no video until the radio aggregates (see linkHold)
  int vfmtq = 0;        // send the video format packet in ticks without a frame
  int gap = -1;         // frames after an IDR during which requests count as answered (-1: default)
  int shift = 0;        // µs added to the video stamps
  int newenc = 0;       // changing it recreates the encoder (next frame is an IDR)
  int delay = 0;        // ticks of ordinary frames between a request and the IDR answer
  int ashift = 0;       // µs added to the audio stamps
  int drop = 0;         // a tick without a frame every N ticks (0: never)
  int tid = 0;          // video TID (0: unchanged)
  int kick = 1;         // forced reconnection of a pad that takes no IDR (see the stall handling)
  int dumps = 0;        // recordings at stall start / recovery (they block the pacer while copying)
  int ext = 0;          // extended header variant (diagnostics)
  int stress = 0;       // synthetic moving picture: N px of scrolling per tick (big frames)
  int reinit = 0;       // changing it restarts the video sequence at 0 with an init IDR (no pause, same TID)
  int c0 = -1;          // µs from the tick to the first chunk (-1: default)
  int slot = -1;        // µs between chunks (-1: default 2780)
  int fmax = 0;         // P frame size cap in bytes (0: default)
  int camfmax = 0;      // the same while the pad's camera runs (0: none)
  int pages = 0;        // synthetic page changes: a new random page every N ticks
  int rate = 0;         // sustained frame size in bytes (0: default)
  int burst = 0;        // extra bytes allowed at once (0: default)
  bool operator==(const Knobs&) const = default;
};
Knobs ReadKnobs(const std::string& path) {
  Knobs k;
  FILE* f = fopen(path.c_str(), "rb");
  if (!f) return k;
  char line[128];
  while (fgets(line, sizeof(line), f)) {
    char key[32] = {};
    int v = 0;
    if (sscanf(line, "%31[a-zA-Z0-9]=%d", key, &v) != 2) continue;
    std::string s = key;
    if (s == "hold") k.hold = v;
    else if (s == "skip") k.skip = v;
    else if (s == "post") k.post = v;
    else if (s == "postPct") k.postPct = v;
    else if (s == "resets") k.resets = v;
    else if (s == "restore") k.restore = v;
    else if (s == "waitlink") k.waitlink = v;
    else if (s == "vfmtq") k.vfmtq = v;
    else if (s == "gap") k.gap = v;
    else if (s == "shift") k.shift = v;
    else if (s == "newenc") k.newenc = v;
    else if (s == "delay") k.delay = v;
    else if (s == "ashift") k.ashift = v;
    else if (s == "drop") k.drop = v;
    else if (s == "tid") k.tid = v;
    else if (s == "kick") k.kick = v;
    else if (s == "dumps") k.dumps = v;
    else if (s == "reinit") k.reinit = v;
    else if (s == "ext") k.ext = v;
    else if (s == "stress") k.stress = v;
    else if (s == "rate") k.rate = v;
    else if (s == "burst") k.burst = v;
    else if (s == "c0") k.c0 = v;
    else if (s == "slot") k.slot = v;
    else if (s == "fmax") k.fmax = v;
    else if (s == "camfmax") k.camfmax = v;
    else if (s == "pages") k.pages = v;
  }
  fclose(f);
  return k;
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
  pushedQpc_ = QpcNow();
}

void Streamer::ShowBlack() { PushFrame(BlackFrame()); }

void Streamer::Run() {
  // At each 59.94 Hz tick T, as the console does (docs/console-stream.md):
  // - the latest picture is taken and stamped with the radio TSF at T (its
  //   capture time; the stamps advance by exactly 16683.33 us and are slewed
  //   slowly toward the TSF estimate, whose offset jumps);
  // - its video format packet is queued for T + 0.9 ms;
  // - it is encoded, and its chunks are queued from T + 3 ms (the session's
  //   pacer sends chunk i at +2.78 ms * i, packets spread over the slot).
  // IDR frames: the first one, then one per request of the pad (it repeats
  // its request until an IDR is decoded, so requests within idrGap frames of
  // the last IDR are already answered).
  SetThreadDescription(GetCurrentThread(), L"video-streamer");
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);  // (below the pacer's TIME_CRITICAL)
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
  // Busy CPU (a game, an encode): the encoder ran ~4x slower (frames ready
  // 10-19 ms after the tick instead of 2.5 ms), frames came late and the pad
  // refused them (2026-11-23). The encoding time is held near kEncTargetUs:
  // cheaper x264 analysis first (no IDR needed), and budgets in proportion
  // (fewer bits, less to code). Both come back once the CPU is free.
  // (The last chunk is due at tick + 14.1 ms: 8 ms of encoding leaves room.)
  constexpr double kEncTargetUs = 8000, kEncSlowUs = 8000, kEncFastUs = 3500;
  double encEwmaUs = 2500, loadScale = 1.0;
  int speed = 0, speedChangedAt = 0;
  // Sustained rate cap (leaky bucket): with every frame on time, ~1.5 s of
  // 33-42 KB frames still made the pad ask for IDRs (flight recording
  // 23:55:18, 2026-11-22), while 25 KB frames went on for minutes. The
  // console averages 3-4 KB per frame, p99 20 KB. Frames may average
  // kRateBytes; up to kBurstBytes more go through at once (page changes).
  // (28 KB / 40 KB: Ball x Pit still froze the pad after 24 frames at the
  // 28 KB cap, flight recording 00:25:38, 2026-11-23.)
  // Those freezes were the pad losing its vsync window after a late frame
  // (fixed since by aiming at its vsync). Random pages every 3 ticks,
  // 2026-11-23 20:34, 30 s each: 20 KB 9.6 Mbit/s, 28 KB 13.4 Mbit/s,
  // 34 KB 16 Mbit/s, all with 0 IDR request; 34 KB doubled the frames
  // skipped for radio backlog (visible repeats). 28 KB / 36 KB then: fewer
  // artefacts when much moves.
  constexpr double kRateBytes0 = 28000, kBurstBytes0 = 36000, kFullFrameBytes = 42000;
  double kRateBytes = kRateBytes0, kBurstBytes = kBurstBytes0;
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
  const int64_t vfmtDelay = freq * 900 / 1000000, chunk0Delay = freq * 3000 / 1000000;
  constexpr uint64_t kPeriod3 = 50050;  // 16683.33 us in thirds of us
  uint64_t ts3 = 0;
  bool anchored = false;
  int farTicks = 0;
  int64_t next = QpcNow();

  int pollTicks = 0;
  Knobs knobs;
  int quietTicks = 0, postLeft = 0, blockedTicks = 0, delayLeft = 0;
  bool delayArmed = false;
  int dropCount = 0;
  int heldTicks = 0;  // (diagnostics: ticks without a frame for the camera switch)
  int64_t stressPos = 0;
  bool holdDone = false;
  // Recovery measurement (diagnostics): from the first IDR request to the
  // last one of a run.
  uint64_t lastReqCount = session_.idrRequests;
  int64_t stallStart = 0, lastReq = 0;
  int stallHeldFrames = 0;  // frames sent unchanged while the pad refused (this stall)
  int earlyKicks = 0;  // reconnections forced in a connection's first 20 s
  int64_t firstTick = 0;  // the connection's first tick
  bool settled = false;  // the pad decoded 3 s without asking for an IDR since then
  bool stayedOn = false;  // it joined within seconds of the access point starting: it was on already
  int64_t radioBusyAt = 0;  // last tick with a long radio queue (no forced reconnection then)
  // Send phase moved while the pad refuses frames (see the stall handling).
  int64_t phaseUs = 0, lastPhaseStep = 0, phaseRestoreAt = 0;
  bool sweeping = false;  // the send phase moves (stall)
  int linkReadyFrame = 0;  // the radio aggregates (picture shown from then)
  // No video before the radio aggregates (~5 s after the association, the
  // firmware's own timer). A pad refusing frames when the aggregation
  // started stayed stuck until a forced reconnection and its connection
  // error, a whole phase sweep and a stream restart refused (12:41:59,
  // 13:06:50, 13:23:20, 2026-12-02: each time a stall began before the
  // aggregation and ran through it), while a stall begun after it ended
  // within 0.5 s (every reconnection's). The pad just turned on shows its
  // own screen ~2 s longer.
  bool linkHold = true;
  int64_t reqPhaseUs = 0;  // the pad's vsync in our period (from its IDR requests)
  // Its requests of the last 1.5 s (tick, phase): they go out at its vsyncs
  // but reach us late, more or less, when the 5 GHz band is busy (a phone
  // downloading: +2..+14 ms, 2026-11-24 22:53). The vsync is the earliest of
  // the densest cluster, not the last one heard: aiming at each late request
  // moved the send phase every 100 ms (the picture jumped up and down) while
  // the pad's own clock drifts by less than a microsecond a frame.
  std::deque<std::pair<int64_t, int64_t>> reqPhases;
  // Diagnostics: the pad's camera frames in our period (capture stamp and
  // receive time), to see whether its display follows its camera's clock
  // rather than our frames while the camera runs (its vsync drifted ~33 ppm
  // then, and it reset its display and radio every minute or so, 2026-11-23
  // 22:13-22:15).
  uint64_t lastCamFrames = 0;
  int64_t camStampPhaseUs = -1, camRxPhaseUs = -1, camLogAt = 0;
  // While the pad's camera runs, the pad's display follows the camera's
  // clock, not our frames: its vsync stays ~1.7 ms after the camera frames'
  // capture stamps, and both drifted +33.5 ppm against our grid (2.07 ->
  // 8.78 ms in 200 s, 2026-11-23 22:20-22:24); every minute or so the pad
  // reset its display (refused frames, its camera restarted, sometimes its
  // radio went silent 2 s: "signal disturbed"). So our grid follows the
  // camera then: its period is trimmed (PI loop on the stamps' phase) so
  // that the pad's vsync stays where our frames want it (chunk 0 ~0.6 ms
  // before it, as the stall recovery aims; vsync at +3.6..3.8 ms with phase 0).
  double trimPpm = g_padDriftPpm, trimI = g_padDriftPpm, gridFrac = 0;
  int64_t camCtlAt = 0;
  // Without the camera, nothing kept the pad's vsync in place: it drifted
  // ~30 ppm later in our period (+3.97, +4.57, +5.27, +5.80 ms at
  // 12:51:12, 36, 52:01, 14, 2026-12-02), so every 15-25 s it left the
  // window where it takes frames, and the picture froze for ~0.5 s. Its
  // input reports go out 3 per frame of its display (5561.28 us apart,
  // +30.0..+31.3 ppm, 17:34-17:36): their period on our clock is what our
  // frame period follows. (Taken from two stalls' vsyncs before: radio
  // jitter made that -15..+150 ppm, the grid then moved away from the pad
  // and it refused frames every few seconds, the picture jumping as it
  // took them again, 2026-12-02 17:05-17:25.)
  int64_t padClockAt = 0;
  double padClockLogged = 1e9;
  constexpr int64_t kCamToVsyncUs = 1700, kVsyncAtPhase0Us = 3600;  // (chunk 0 at 3.0 ms, 0.6 ms before)
  int64_t phaseTargetUs = 0;
  int sweepStep = 0;
  uint64_t stallIdrs = 0;
  bool stallDumped = false;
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
        // Diagnostics: diag-cut.txt holding "ms" (or "ms v" for video only)
        // cuts what is sent to the pad for that long, to reproduce losses.
        std::string cut = std::string(p) + "/WiiUDRCDongle/diag-cut.txt";
        if (FILE* f = fopen(cut.c_str(), "rb")) {
          char buf[32] = {};
          fread(buf, 1, sizeof(buf) - 1, f);
          fclose(f);
          DeleteFileA(cut.c_str());
          int ms = atoi(buf);
          bool videoOnly = strchr(buf, 'v') != nullptr;
          int mode = strchr(buf, 'f') ? 1 : strchr(buf, 'm') ? 2 : strchr(buf, 's') ? 3 : 0;
          session_.DiagCut(ms, videoOnly, mode);
        }
        std::string cmdPath = std::string(p) + "/WiiUDRCDongle/diag-cmd.txt";
        if (FILE* f = fopen(cmdPath.c_str(), "rb")) {
          char line[600];
          std::vector<std::string> lines;
          while (fgets(line, sizeof(line), f)) lines.push_back(line);
          fclose(f);
          DeleteFileA(cmdPath.c_str());
          for (auto& l : lines) session_.DiagCommand(l);
        }
        std::string inPath = std::string(p) + "/WiiUDRCDongle/diag-input.txt";
        if (GetFileAttributesA(inPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
          DeleteFileA(inPath.c_str());
          session_.DiagLogInput();
        }
        Knobs k = ReadKnobs(std::string(p) + "/WiiUDRCDongle/diag-mode.txt");
        if (!(k == knobs)) {
          if (k.reinit != knobs.reinit) {
            session_.RestartVideoSequence();
            idr_ = true;
            session_.LogLine("diagnostics: video sequence restarted (init IDR, seq 0)");
          }
          if (k.newenc != knobs.newenc) {
            encp = std::make_unique<H264Encoder>();
            idr_ = true;
            session_.LogLine("diagnostics: new encoder");
          }
          knobs = k;
          tsShiftUs = k.shift;
          session_.audioTsShift = k.ashift;
          if (k.tid) session_.SetVideoTid(k.tid);
          session_.diagExt = k.ext;
          session_.LogLine(std::format("diagnostics: hold {} skip {} delay {} post {} at {} %, resets {}, vfmtq {}, gap {}, shift {} us, audio shift {} us, drop {}, tid {}, c0 {} us, slot {} us, stress {}",
                                       k.hold, k.skip, k.delay, k.post, k.postPct, k.resets, k.vfmtq, k.gap, k.shift, k.ashift, k.drop, k.tid, k.c0, k.slot, k.stress));
        }
      }
    }
    const int64_t tick = QpcNow();
    // This tick's place on the 59.94 Hz grid: its stamp and its packets'
    // due times come from it, not from when the thread actually woke up.
    const int64_t grid = std::min(next, tick);
    if (uint64_t rc = session_.idrRequests; rc != lastReqCount) {
      lastReqCount = rc;
      // A camera switch's pause ends when the pad asks for its IDR: its
      // decoder has restarted then (see HoldWindow).
      if (const int64_t ms = (int64_t)GetTickCount64(); ms < holdTo_) holdTo_ = ms;
      // Where the pad's vsync falls in our period (its requests go out at
      // its vsyncs): receive TSF vs this tick's grid TSF, modulo a period.
      if (uint64_t rt = session_.lastIdrReqTsf; rt) {
        int64_t d = (int64_t)(rt - session_.TsfAtQpc(grid)) % 16683;
        if (d < 0) d += 16683;
        reqPhases.emplace_back(tick, d);
        while (!reqPhases.empty() && tick - reqPhases.front().first > freq * 3 / 2) reqPhases.pop_front();
        reqPhaseUs = d;
        if (reqPhases.size() >= 3) {
          // Each sample as a cluster's start: the one followed by the most
          // others within 2 ms (later copies of the same vsync).
          size_t best = 0;
          int bestN = -1;
          for (size_t i = 0; i < reqPhases.size(); ++i) {
            int n = 0;
            for (auto& [t, ph] : reqPhases) {
              const int64_t late = ((ph - reqPhases[i].second) % 16683 + 16683) % 16683;
              n += late <= 2000;
            }
            if (n > bestN) bestN = n, best = i;
          }
          reqPhaseUs = reqPhases[best].second;
        }
      }
      if (!stallStart && !linkHold) stallStart = tick, stallIdrs = idrs, stallDumped = false, stallHeldFrames = 0;
      lastReq = tick;
    }
    if (const uint64_t cf = session_.camFrames; cf != lastCamFrames) {
      lastCamFrames = cf;
      auto inPeriod = [](int64_t d) { d %= 16683; return d < 0 ? d + 16683 : d; };
      const uint64_t gridTsf = session_.TsfAtQpc(grid);
      camStampPhaseUs = inPeriod((int32_t)(session_.camFrameTs.load() - (uint32_t)gridTsf));
      camRxPhaseUs = inPeriod((int64_t)(session_.camFrameRxTsf.load() - gridTsf));
      {
        // (Error centred on 0: positive, the pad's vsync is later than wanted
        // in our period; a longer period of ours moves it back.)
        const int64_t want = kVsyncAtPhase0Us - kCamToVsyncUs + phaseUs;
        int64_t e = inPeriod(camStampPhaseUs - want + 8341) - 8341;
        const double dt = camCtlAt ? (double)(tick - camCtlAt) / freq : 0;
        if (dt > 0 && dt < 0.5) trimI = std::clamp(trimI + 0.01 * (double)e * dt, -150.0, 150.0);
        trimPpm = stallStart ? trimI : std::clamp(trimI + 0.2 * (double)e, -200.0, 200.0);
        camCtlAt = tick;
      }
      if (tick - camLogAt > freq * 5) {
        camLogAt = tick;
        session_.LogLine(std::format("video: pad camera frames stamped at +{:.2f} ms in our period, received at +{:.2f} ms "
                                     "(pad vsync last seen at +{:.2f} ms), send phase +{:.2f} ms, period trimmed {:+.1f} ppm",
                                     camStampPhaseUs / 1000.0, camRxPhaseUs / 1000.0, reqPhaseUs / 1000.0,
                                     phaseUs / 1000.0, trimPpm));
      }
    }
    // The pad refusing every frame, IDRs included (after a radio blip, or
    // always after its video was turned off and on): it then only takes a
    // frame whose first chunk goes out between ~1.5 ms before its vsync and
    // ~0.3 ms after (it decodes whatever the timing otherwise). Its vsync
    // drifts against our grid (~30 ppm: its own display clock), so that
    // window wanders around our period: moving the send phase (chunk 0 and
    // the stamps together) brought it back where only a reconnection did
    // before (with the pad's connection error). The pad sends its requests
    // at its vsyncs: their receive TSF gives the window directly (2026-11-23
    // 20:03-20:08, 26 stalls: always won with chunk 0 at vsync -1.5..+0.3 ms,
    // vsync drifting +4.2 -> +14.1 ms in our period). So: chunk 0 at vsync
    // -0.6 ms once it refused for 50 ms, then 0.75 ms steps around it if it
    // still refuses. Back to the normal phase, slowly, once it has decoded
    // for 3 s (see below). No change while a diagnostics cut
    // drops the frames anyway, nor while the radio queue is long (frames
    // are late then, whatever the phase).
    if (stallStart && tick - lastReq < freq / 10 && !session_.DiagCutting() && session_.TxDelayUs() < 3000) {
      const int64_t baseUs = knobs.c0 >= 0 ? std::min(knobs.c0, 12000) : chunk0Delay * 1000000 / freq;
      auto wrap = [](int64_t us) { return ((us % 16683) + 16683) % 16683; };
      if (!sweeping && tick - stallStart > freq / 20) {
        sweeping = true;
        sweepStep = 0;
        lastPhaseStep = tick;
        phaseTargetUs = AimPhase(reqPhaseUs, baseUs);
        phaseUs = phaseTargetUs;
        ++phaseSteps;
        std::string inPads;
        if (const auto pc = session_.padClock.Get(10); pc.ok && session_.lastIdrReqTsf)
          inPads = std::format(" (request at +{:.0f} us of the pad's report triple)", pc.atTsf(session_.lastIdrReqTsf, 3));
        session_.LogLine(std::format("video: pad refusing frames, its vsync at +{:.2f} ms: send phase +{:.2f} ms{}{}",
                                     reqPhaseUs / 1000.0, phaseUs / 1000.0, inPads,
                                     camStampPhaseUs >= 0 && tick - camLogAt < freq * 10
                                         ? std::format(" (camera frames stamped at +{:.2f} ms)", camStampPhaseUs / 1000.0)
                                         : std::string()));
      } else if (const int64_t fresh = AimPhase(reqPhaseUs, baseUs),
                 moved = std::abs(wrap(fresh - phaseTargetUs + 8341) - 8341);
                 sweeping && moved > 400 && tick - lastPhaseStep > freq / 10) {
        // Its vsync moved (its display restarted: turned back on): aim again.
        lastPhaseStep = tick;
        sweepStep = 0;
        phaseTargetUs = phaseUs = AimPhase(reqPhaseUs, baseUs);
        ++phaseSteps;
        session_.LogLine(std::format("video: pad vsync moved to +{:.2f} ms: send phase +{:.2f} ms", reqPhaseUs / 1000.0,
                                     phaseUs / 1000.0));
      } else if (sweeping && tick - lastPhaseStep > (sweepStep ? freq * 3 / 10 : freq)) {
        // (a second at the aim first: with the period on the pad's clock its
        // vsync stays put, and a frame lost on a busy channel is taken again
        // there within ~0.5 s; stepping away at 0.3 s made such a stall last
        // 3.7 s, back at the aim when it ended, 2026-12-02 17:42:38)
        lastPhaseStep = tick;
        ++sweepStep;  // +0.75, -0.75, +1.5, -1.5, ... ms around the target
        const int64_t off = (int64_t)((sweepStep + 1) / 2) * 750 * (sweepStep % 2 ? 1 : -1);
        phaseUs = wrap(phaseTargetUs + off);
        ++phaseSteps;
        session_.LogLine(std::format("video: pad still refusing frames (vsync at +{:.2f} ms), send phase +{:.2f} ms",
                                     reqPhaseUs / 1000.0, phaseUs / 1000.0));
      }
    }
    // The send phase stays where the pad took frames again: walking it back
    // to 0 (1 us per frame) moved chunk 0 out of the pad's window while its
    // vsync drifted the other way, a stall every 15-25 s in the menus
    // (2026-12-02). (Kept for the diagnostics knob only.)
    if (knobs.restore && !stallStart && phaseUs && phaseRestoreAt && tick >= phaseRestoreAt) {
      phaseUs = std::max<int64_t>(0, phaseUs - 1);
      if (!phaseUs) {
        phaseRestoreAt = 0;
        session_.LogLine("video: send phase back to normal");
      }
    }
    // Last resort, when a whole sweep of the phase did not bring it back:
    // make it reconnect, which always clears that state (~130 ms, then ~1 s
    // to decode again, but the pad shows its connection error meanwhile).
    // Not in a connection's first 20 s (startup loop: a reconnection every
    // 10 s, then the pad turned itself off, 2026-11-23 13:09:34, 13:17:58)
    // unless it refused frames for 10 s there too (after the dongle restarted
    // under a pad still on: 17 s, 2026-11-23 18:00:04), twice at most until it
    // decodes; at most every 10 s.
    // Nor while the radio is congested (the 5 GHz band busy: a phone
    // downloading): the pad is refusing late frames then, not stuck, and each
    // reconnection showed its connection error and started over (a loop of a
    // few frames, freeze, error, 2026-11-24 23:03-23:05): only once the
    // radio has been clear for 3 s and it still refuses.
    // A pad that joined within 4 s of the access point starting (it stayed on
    // while the app restarted) and refuses frames for 2 s without having
    // decoded 3 s in a row, though, never decodes until it reconnects (a
    // picture or two, then its connection error after the 10 s, every time,
    // 2026-11-24 23:49 and 23:58): at once, whatever the radio (its queue is
    // long until the link aggregates); not again within a minute. A pad just
    // turned on takes ~2 s to decode: never then (00:55 the next day).
    if (session_.TxDelayUs() >= 3000) radioBusyAt = tick;
    const bool kickEarly = frameNo <= 1200;
    if (!firstTick) firstTick = tick, stayedOn = GetTickCount64() - createdMs_ < 4000;
    if (!settled && tick - std::max(lastReq, firstTick) > freq * 3) settled = true;
    const bool neverDecoded = stayedOn && !settled && stallStart && tick - stallStart > freq * 2 &&
                              GetTickCount64() - lastKickMs_ > 60000;
    if (knobs.kick && stallStart && (neverDecoded || (tick - stallStart > freq * 10 &&
        (tick - radioBusyAt > freq * 3 || tick - stallStart > freq * 60))) &&  // (a minute: whatever the radio)
        (!kickEarly || earlyKicks < 2) && GetTickCount64() - lastKickMs_ > 10000) {
      lastKickMs_ = GetTickCount64();
      if (kickEarly) ++earlyKicks;
      ++padKicks;
      session_.LogLine("video: the pad takes no IDR, making it reconnect");
      session_.KickPad();
      stallStart = 0;
    }
    if (knobs.dumps && stallStart && !stallDumped && tick - stallStart > freq) {
      stallDumped = true;  // (the 6 s before and the first second of the run)
      std::string path = session_.DumpRecent("stall");
      if (!path.empty()) session_.LogLine("video: recording written to " + path);
    } else if (stallStart && tick - lastReq > freq / 2) {
      session_.LogLine(std::format("video: pad decoding again, it asked for {} ms, {} IDRs sent, {} frames unchanged{}, "
                                   "pad vsync at +{:.2f} ms",
                                   (lastReq - stallStart) * 1000 / freq, idrs - stallIdrs, stallHeldFrames,
                                   phaseUs ? std::format(", send phase +{:.1f} ms", phaseUs / 1000.0) : "",
                                   reqPhaseUs / 1000.0));
      stallStart = 0;
      earlyKicks = 0;
      sweeping = false;
      if (phaseUs) phaseRestoreAt = tick + freq * 3;
      if (knobs.dumps) {
        std::string path = session_.DumpRecent("recover");
        if (!path.empty()) session_.LogLine("video: recording written to " + path);
      }
    }
    uint32_t target = (uint32_t)session_.TsfAtQpc(grid) + (uint32_t)(tsShiftUs.load() + resetShift);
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
    // Like the console: the video format packet 0.9 ms after the capture
    // time, then chunk i from 6 ms + 2.78 ms * i, each sent as soon as the
    // encoder has it (DRC_OLD bit 8: libdrc timing, the whole frame one tick
    // later). Low latency (default): the chunks go out as the encoder
    // finishes them, from tick + 3 ms, but stamped 13.7 ms earlier, so that
    // each one reaches the pad as long after its stamp as with the libdrc
    // timing the pad accepts: 13.7 ms less latency. (From tick + 6 ms like
    // the console until 2026-11-23; the first chunk of the heaviest frames is
    // ready ~2 ms after the tick, and 2 and 3 ms gave 0 IDR requests in
    // 90-120 s of 9.6 Mbit/s and static pictures.)
    // The video format packet goes out at every tick with the same stamp
    // series, frame or not: one with an unshifted stamp in ticks without a
    // frame (stamps +27.4 then +6 ms apart) put the pad in a state where it
    // decoded no IDR at all until it reconnected (2026-11-23 13:54).
    const bool oldTiming = drc::Session::OldMask() & 8;
    const bool early = oldTiming && lowLatency;
    const int64_t c0Delay = (knobs.c0 >= 0 ? freq * std::min(knobs.c0, 12000) / 1000000 : chunk0Delay) +
                            freq * phaseUs / 1000000;
    const int64_t chunk0 = oldTiming && !early ? grid + period : grid + c0Delay;
    const uint32_t vts = early ? ts - (uint32_t)((period - c0Delay) * 1000000 / freq) : ts;
    const int64_t vfmtDue = oldTiming ? chunk0 : grid + vfmtDelay;
    bool fresh = false;
    {
      std::lock_guard l(frameMutex_);
      if (!pending_.empty()) {
        current = std::move(pending_);
        pending_.clear();
        if (pushedQpc_) {
          const int64_t age = (tick - pushedQpc_) * 1000000 / freq;
          ageSumUs += age;
          ++ageCount;
          if (age > ageMaxUs) ageMaxUs = age;
          fresh = true;
        }
      }
    }
    if (knobs.stress > 0) {
      // Diagnostics: a scrolling texture of random blocks (text-like detail).
      static std::vector<uint8_t> tex;
      constexpr int kTexW = kWidth * 2;
      if (tex.empty()) {
        tex.resize((size_t)kTexW * kHeight);
        uint32_t r = 12345;
        for (int y = 0; y < kHeight; y += 4)
          for (int x = 0; x < kTexW; x += 4) {
            r = r * 1664525 + 1013904223;
            uint8_t v = (uint8_t)(16 + (r >> 24) % 220);
            for (int dy = 0; dy < 4; ++dy)
              for (int dx = 0; dx < 4; ++dx) tex[(size_t)(y + dy) * kTexW + x + dx] = v;
          }
      }
      current.assign(kI420Size, (uint8_t)128);
      const int off = (int)(((int64_t)stressPos * knobs.stress) % kWidth);
      ++stressPos;
      for (int y = 0; y < kHeight; ++y) memcpy(current.data() + (size_t)y * kWidth, tex.data() + (size_t)y * kTexW + off, kWidth);
    }
    if (knobs.pages > 0 && stressPos++ % knobs.pages == 0) {
      // Diagnostics: a whole new page of text-like detail (big frames).
      static uint32_t r = 777;
      current.assign(kI420Size, (uint8_t)128);
      for (int y = 0; y < kHeight; y += 2)
        for (int x = 0; x < kWidth; x += 2) {
          r = r * 1664525 + 1013904223;
          const uint8_t v = (r >> 28) < 3 ? (uint8_t)(200 + (r >> 20) % 35) : (uint8_t)30;
          for (int dy = 0; dy < 2; ++dy)
            for (int dx = 0; dx < 2 && x + dx < kWidth; ++dx) current[(size_t)(y + dy) * kWidth + x + dx] = v;
        }
    }
    if (!current.empty() && knobs.drop > 0 && ++dropCount % knobs.drop == 0 && !idr_) {
      ++sinceIdr;
      if (knobs.vfmtq) session_.SendVideoFormat(vts, vfmtDue);
      goto wait;
    }
    if (const int64_t ms = (int64_t)GetTickCount64(); !current.empty() && inited && ms >= holdFrom_ && ms < holdTo_) {
      ++sinceIdr;  // (see HoldWindow)
      ++heldTicks;
      if (knobs.vfmtq) session_.SendVideoFormat(vts, vfmtDue);
      goto wait;
    }
    if (!current.empty() && quietTicks > 0) {
      // A tick without a frame (IDR hold / skip, diagnostics knobs).
      --quietTicks;
      ++sinceIdr;
      if (knobs.vfmtq) session_.SendVideoFormat(vts, vfmtDue);
      goto wait;
    }
    if (!current.empty()) {
      // Never feed a backed-up radio. Until the firmware sets up aggregation
      // (~5 s after a connection) each frame takes ~1.9 ms on air instead of
      // ~0.5 ms: a static picture alone (5 chunk packets + audio) then needed
      // more than the link carried, delays grew to 60-137 ms, frames came
      // late, and the pad stopped decoding until it turned itself off after
      // ~40 s (startup trace 2026-11-23 13:25:37). A tick whose frame would
      // queue behind more than a few unsent ones is skipped: the pad keeps
      // showing the previous picture, and nothing it gets is late.
      // (A tick without a frame is not an option: the pad then asks for an
      // IDR, 2026-11-23 14:17. A frame that changes nothing goes instead.)
      constexpr int kMaxInFlight = 6;
      bool congested = false;
      if (session_.TxInFlight() > kMaxInFlight && blockedTicks < 30 && inited) {
        ++blockedTicks;
        ++congestionSkips;
        congested = true;
      } else {
        blockedTicks = 0;
      }
      // While the send phase moves (pad refusing everything), an IDR every
      // 6 frames: ~3 tries at each phase instead of one (small IDRs).
      const int gapNow = knobs.gap >= 0 ? knobs.gap : (sweeping && session_.TxDelayUs() < 3000 ? std::min(idrGap, 6) : idrGap);
      bool idr = !inited;
      if (idr_ && sinceIdr >= gapNow) idr = true;
      if (const int64_t ms = (int64_t)GetTickCount64(); ms >= idrFrom_ && ms < idrTo_) idr = true;
      if (idr && inited && knobs.hold > 0 && !holdDone) {
        holdDone = true;
        quietTicks = knobs.hold - 1;
        ++sinceIdr;
        if (knobs.vfmtq) session_.SendVideoFormat(vts, vfmtDue);
        goto wait;  // (idr_ stays set: the IDR goes out after the hold)
      }
      // Diagnostics knob "delay": the IDR answer N ticks after the request,
      // with ordinary frames in between.
      if (idr && inited && knobs.delay > 0 && !delayArmed) {
        delayArmed = true;
        delayLeft = knobs.delay;
      }
      if (delayLeft > 0) {
        --delayLeft;
        idr = false;  // (idr_ stays set)
      } else if (idr) {
        delayArmed = false;
      }
      if (congested && idr) {  // the IDR waits for the radio
        idr = false;
        delayArmed = false;
      }
      if (idr) idr_ = false;
      else if (idr_) ++idrsDropped;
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
          if (!idrFails) {
            failStart = frameNo;
            session_.NoteVideoStall();
          }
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
        (void)kickAfter;  // (see the reconnection in the stall measurement)
        (void)lastKick;
        // Still refused after two IDRs: the pad is stuck (seen after a 30 ms
        // radio stall: it then refused every frame, even small IDRs, for
        // minutes, while IDRs right after connecting are taken). Start the
        // stream over as at connection: new encoder, video sequence numbers
        // from 0, first-frame flags, and a short pause before the IDR.
        if (knobs.resets && idrFails >= 2 && frameNo - lastReset > 90) {
          lastReset = frameNo;
          // (Shifting our stamps by -50..+8 ms on each reset did not help,
          // 2026-11-22 22:55: the stamps are not the cause.)
          if (knobs.dumps && frameNo - failStart < 200) session_.DumpRecent("freeze");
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
      if (linkHold) {
        if (!knobs.waitlink || session_.LinkAggregating() || frameNo >= 480) {
          linkHold = false;
          idr_ = true;
          if (knobs.waitlink)
            session_.LogLine(std::format("video: starts after {:.1f} s (radio {})", frameNo / 59.94,
                                         session_.LinkAggregating() ? "aggregating" : "not aggregating yet"));
        } else {
          if (idr) idr_ = true;
          ++frameNo;
          goto wait;
        }
      }
      if (pauseTicks > 0) {
        --pauseTicks;
        if (knobs.vfmtq) session_.SendVideoFormat(vts, vfmtDue);
        if (idr) idr_ = true;  // send it after the pause
        ++frameNo;
        goto wait;
      }
      const bool burst = drc::Session::OldMask() & 4;
      const int64_t slot = knobs.slot >= 0 ? freq * knobs.slot / 1000000 : period / 6;
      ++frameNo;
      session_.SendVideoFormat(vts, vfmtDue);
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
      kRateBytes = knobs.rate > 0 ? knobs.rate : kRateBytes0;
      kBurstBytes = knobs.burst > 0 ? knobs.burst : kBurstBytes0;
      const double rateScale = std::clamp((kRateBytes + kBurstBytes - bucket) / kFullFrameBytes, 0.3, 1.0);
      rateScalePct = (int)(rateScale * 100 + 0.5);
      // Frame sizes follow the radio's speed (per-frame TX delay ~0.5 ms
      // with aggregation, ~1.9 ms before it), so a frame leaves within its
      // period whatever the link does.
      // Far from the dongle the radio slows down before the TX delay shows
      // it, then packets take up to 0.3 s and the pad stalls (kitchen test
      // 2026-11-23 18:13: -60..-64 dBm, ~13 Mbit/s of refinement): below
      // -55 dBm the frames shrink with the signal (-60: 70 %, -65: 40 %).
      const int rssi = session_.StationRssi();
      const double signalScale = rssi < 0 && rssi < -55 ? std::clamp(1.0 - (-55 - rssi) * 0.06, 0.4, 1.0) : 1.0;
      // The firmware aggregates its frames to the pad only 5.0 s after the
      // association (its own timer; A-MPDU 1 of 1 until then, 2026-11-23
      // 19:24:53, 19:26:45, 20:26:28): each packet then costs ~1.2 ms instead
      // of ~0.45, and big frames queued up to 9 ms on average (48 ms max),
      // came late, and the pad refused them for 3 s. So frames stay small
      // until then (at least 1 s, at most 6 s), then back to full over 1 s.
      // (A white screen until then, fading to the picture, was more annoying
      // than the blurry start, the user said, 2026-11-23 22:02.)
      if (!linkReadyFrame && frameNo >= 60 && (session_.LinkAggregating() || frameNo >= 360)) {
        linkReadyFrame = frameNo;
        session_.LogLine(std::format("video: radio aggregating after {:.1f} s, full quality", frameNo / 59.94));
      }
      constexpr int kRampFrames = 60;
      const double startScale = !linkReadyFrame ? 0.15
                                : frameNo - linkReadyFrame < kRampFrames
                                    ? 0.15 + 0.85 * (frameNo - linkReadyFrame) / kRampFrames
                                    : 1.0;
      const double linkScale = std::min({startScale, signalScale,
                                         std::clamp(650.0 / std::max(1, session_.TxDelayUs()), 0.15, 1.0)});
      linkScalePct = (int)(linkScale * 100 + 0.5);
      encp->SetIdrChunkBytes(std::max(1500, (int)(kIdrBytes[idrFails] * linkScale)));
      // (Diagnostics knob camfmax: a frame cap while the pad's camera runs.
      // None by default: the console's frames reach 33 KB with the camera on,
      // 2026-11-23 22:50; the pad's resets then came from our camera bytes.)
      const double camCap = camCtlAt && knobs.camfmax > 0 ? std::min(1.0, knobs.camfmax / kFullFrameBytes) : 1.0;
      const double frameCap = (knobs.fmax > 0 ? std::min(1.0, knobs.fmax / kFullFrameBytes) : 1.0) * camCap;
      if (frameNo - speedChangedAt > 30 && speed < 2 && encEwmaUs > kEncSlowUs) {
        encp->SetSpeed(++speed);
        speedChangedAt = frameNo;
      } else if (frameNo - speedChangedAt > 180 && speed > 0 && encEwmaUs < kEncFastUs && loadScale > 0.99) {
        encp->SetSpeed(--speed);
        speedChangedAt = frameNo;
      }
      encSpeed = encp->speed();
      // (Budgets only once the cheapest analysis is not enough: they cost more quality.)
      loadScale = std::clamp(loadScale * std::clamp(kEncTargetUs / std::max(1.0, encEwmaUs), 0.9, 1.03),
                             speed < 2 ? 0.8 : 0.3, 1.0);
      loadScalePct = (int)(loadScale * 100 + 0.5);
      encp->SetBudgetScale(frameCap * kScale[idrFails] * std::min({onTimeScale, rateScale, linkScale, loadScale}) *
                           (postLeft > 0 ? knobs.postPct / 100.0 : 1.0));
      if (postLeft > 0) --postLeft;
      const uint8_t* src = current.data();
      // While the pad refuses everything (an IDR request within 100 ms), it
      // throws the frames between our IDRs away; full ones only filled the
      // radio queue (8 Mbit/s of game footage at 60 % budgets, TX delays up to
      // 113 ms), so an IDR's first chunk left late, outside the 1.8 ms window
      // around the pad's vsync it takes: 10 s of refusals with the phase aimed
      // right, then the forced reconnection (2026-11-26 14:02:00). They go
      // unchanged (a few bytes), so each IDR leaves at the aimed phase.
      const bool refusing = !idr && stallStart && tick - lastReq < freq / 10;
      if (refusing) ++stallHeldFrames;
      int64_t t0 = QpcNow();
      if (congested || refusing ? (encp->EncodeUnchanged(sink) || encp->Encode(src, false, sink))
                                : encp->Encode(src, idr, sink)) {
        int64_t done = QpcNow();
        if (fresh) encSumUs += (done - tick) * 1000000 / freq;
        lastEncodeUs = (done - t0) * 1000000 / freq;
        if (!encp->stats().reused) encEwmaUs = 0.85 * encEwmaUs + 0.15 * (double)lastEncodeUs;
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
        if (idr) {
          ++idrs, sinceIdr = 0;
          holdDone = false;
          quietTicks = knobs.skip;
          postLeft = knobs.post;
        }
      } else {
        idr_ = true;
      }
    }

  wait:
    // (The camera gone for 3 s: back to our own clock; the pad follows us then.)
    if (camCtlAt && QpcNow() - camCtlAt > freq * 3) {
      camCtlAt = 0;
      trimI = trimPpm = g_padDriftPpm;
      session_.LogLine("video: pad camera stopped, frame period back to the pad's clock");
    }
    if (!camCtlAt && tick - padClockAt > freq) {
      padClockAt = tick;
      if (const auto pc = session_.padClock.Get(30); pc.ok && pc.spanS >= 20) {
        const double gridUs = (double)period * 1e6 / (double)freq;
        const double ppm = (3 * pc.periodOurUs / gridUs - 1) * 1e6;
        if (std::abs(ppm) < 300) {
          g_padDriftPpm = trimI = trimPpm = ppm;
          if (std::abs(ppm - padClockLogged) >= 2) {
            padClockLogged = ppm;
            session_.LogLine(std::format("video: frame period follows the pad's clock: {:+.1f} ppm", ppm));
          }
        }
      }
    }
    gridFrac += (double)period * trimPpm * 1e-6;
    {
      const int64_t adj = (int64_t)gridFrac;
      gridFrac -= (double)adj;
      next += period + adj;
    }
    int64_t now = QpcNow();
    // Late: catch up on the grid (the next tick at once) rather than shift
    // it. A shifted grid loses a tick, and the stamps re-anchor one period
    // later: to the pad, a missing frame, which makes it ask for an IDR.
    // Only a long stall (Windows suspended the thread) starts a new grid.
    // (The grid itself stays put: setting `next` to "now + 0.2 ms" when late,
    // as before 2026-11-23, moved the grid by the delay; under a busy CPU
    // those shifts added up until the stamps re-anchored and the pad refused
    // the frames.)
    if (now - next > 6 * period) next = now + freq / 1000;
    const int64_t waitUntil = std::max(next, now + freq / 5000);
    LARGE_INTEGER due;
    due.QuadPart = -(LONGLONG)((waitUntil - now) * 10000000 / freq);
    if (SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer_, INFINITE);
  }
  std::lock_guard l(frameMutex_);
  if (pending_.empty() && !current.empty()) {
    pending_ = std::move(current);
    ++pushed_;
  }
}

}  // namespace video
