#include "video/streamer.h"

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
  // A faithful port of libdrc's VideoStreamer::InitEventsAndRun (the one
  // pc2drc streams with on real hardware): every 59.94 Hz tick first sends
  // the frame encoded during the previous tick (astrm video format packet,
  // then vstrm), then reads the TSF, encodes the latest picture stamped with
  // that TSF and keeps it for the next tick. An IDR is sent on the first
  // frame and whenever the GamePad asks for one; nothing else.
  SetThreadDescription(GetCurrentThread(), L"video-streamer");
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
  H264Encoder enc;
  if (!enc.ok()) return;

  std::vector<uint8_t> current;
  std::array<std::vector<uint8_t>, 5> pendingBufs;
  bool havePending = false, pendingIdr = false, inited = false;
  uint32_t pendingTs = 0;

  // Diagnostics: DRC_SEND_NOW=1 sends each frame right after encoding. The
  // pad rejects every frame that way (tested): it wants libdrc's pacing.
  static const bool sendNow = [] {
    char v[8] = {};
    return GetEnvironmentVariableA("DRC_SEND_NOW", v, sizeof(v)) && v[0] == '1';
  }();
  int sinceIdr = 1 << 20;
  static const int idrGap = [] {  // diagnostics: DRC_IDR_GAP (frames)
    char v[8] = {};
    return GetEnvironmentVariableA("DRC_IDR_GAP", v, sizeof(v)) ? atoi(v) : 15;
  }();
  const int64_t freq = QpcFreq();
  const int64_t period = freq * 1001 / 60000;  // 59.94 Hz
  int64_t next = QpcNow();

  while (!stop_) {
    if (havePending) {
      Chunks c;
      for (int i = 0; i < 5; ++i) c[i] = {pendingBufs[i].data(), pendingBufs[i].size()};
      session_.SendVideoFrame(c, pendingIdr, pendingTs);
      ++sent;
      havePending = false;
    }

    uint32_t ts = (uint32_t)session_.TsfAtQpc(QpcNow()) + (uint32_t)(tsShiftUs.load() + 16683);
    {
      std::lock_guard l(frameMutex_);
      if (!pending_.empty()) {
        current = std::move(pending_);
        pending_.clear();
      }
    }
    if (!current.empty()) {
      // Answer IDR requests at most every kIdrGap frames: the pad asks on
      // every frame until one is decoded, and an IDR on every frame (20 KB
      // each) clogs the radio so each one arrives late and is rejected too.
      bool idr = !inited;
      if (idr_ && sinceIdr >= idrGap) idr = true;
      if (idr) idr_ = false;
      else if (idr_ && sinceIdr < idrGap) ++idrsDropped;
      ++sinceIdr;
      Chunks c;
      int64_t t0 = QpcNow();
      if (enc.Encode(current.data(), idr, c)) {
        lastEncodeUs = (QpcNow() - t0) * 1000000 / freq;
        if (lastEncodeUs > maxEncodeUs) maxEncodeUs = lastEncodeUs.load();
        uint64_t fb = 0;
        for (int i = 0; i < 5; ++i) {
          pendingBufs[i].assign(c[i].begin(), c[i].end());
          fb += c[i].size();
          if (c[i].size() > maxChunkBytes) maxChunkBytes = c[i].size();
        }
        bytesSent += fb;
        if (fb > maxFrameBytes) maxFrameBytes = fb;
        pendingIdr = idr;
        pendingTs = ts;
        havePending = true;
        if (sendNow) {
          Chunks out;
          for (int i = 0; i < 5; ++i) out[i] = {pendingBufs[i].data(), pendingBufs[i].size()};
          session_.SendVideoFrame(out, pendingIdr, pendingTs);
          ++sent;
          havePending = false;
        }
        inited = true;
        ++encoded;
        if (idr) ++idrs, sinceIdr = 0;
      } else {
        idr_ = true;
      }
    }

    next += period;
    int64_t now = QpcNow();
    if (next - now < freq / 1000) next = now + freq / 1000;  // libdrc: at least 1 ms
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
