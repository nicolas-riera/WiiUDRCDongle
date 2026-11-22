#include "video/streamer.h"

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
  SetThreadDescription(GetCurrentThread(), L"video-streamer");
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
  H264Encoder enc;
  if (!enc.ok()) return;

  std::vector<uint8_t> current;  // frame being shown (input of the encoder)
  uint64_t encodedGen = 0;
  // Last P frame, kept to detect a converged static picture.
  std::vector<uint8_t> lastP;
  std::array<size_t, 5> lastPSizes{};
  bool staticPic = false;

  const int64_t freq = QpcFreq();
  const int64_t period = freq * 1001 / 60000;  // 59.94 Hz
  int64_t next = QpcNow();

  while (!stop_) {
    {
      std::lock_guard l(frameMutex_);
      if (pushed_ != encodedGen) {
        current = std::move(pending_);
        pending_.clear();
        encodedGen = pushed_;
        staticPic = false;
      }
    }
    bool idr = idr_.exchange(false);
    if (idr) staticPic = false;

    if (staticPic) {
      Chunks c;
      size_t o = 0;
      for (int i = 0; i < 5; ++i) {
        c[i] = {lastP.data() + o, lastPSizes[i]};
        o += lastPSizes[i];
      }
      session_.SendVideoFrame(c, false);
      ++sent;
    } else if (!current.empty()) {
      Chunks c;
      int64_t t0 = QpcNow();
      if (enc.Encode(current.data(), idr, c)) {
        lastEncodeUs = (QpcNow() - t0) * 1000000 / freq;
        session_.SendVideoFrame(c, idr);
        ++sent;
        ++encoded;
        if (idr) ++idrs;
        if (!idr) {
          // Same input, same output twice in a row: the reconstruction has
          // converged and every further frame would be identical.
          std::vector<uint8_t> flat;
          std::array<size_t, 5> sizes{};
          for (int i = 0; i < 5; ++i) {
            flat.insert(flat.end(), c[i].begin(), c[i].end());
            sizes[i] = c[i].size();
          }
          staticPic = flat == lastP && sizes == lastPSizes;
          lastP = std::move(flat);
          lastPSizes = sizes;
        } else {
          lastP.clear();
        }
      } else {
        idr_ = true;  // encoder hiccup: restart from a key frame
      }
    }

    next += period;
    int64_t now = QpcNow();
    if (next < now) next = now;  // fell behind: don't burst
    LARGE_INTEGER due;
    due.QuadPart = -(LONGLONG)((next - now) * 10000000 / freq);
    if (due.QuadPart < 0 && SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE))
      WaitForSingleObject(timer_, INFINITE);
  }
  // Keep the picture for the next connection unless a newer one was pushed.
  std::lock_guard l(frameMutex_);
  if (pending_.empty() && !current.empty()) {
    pending_ = std::move(current);
    ++pushed_;
  }
}

}  // namespace video
