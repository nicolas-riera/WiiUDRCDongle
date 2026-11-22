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
  // An all-skip P frame is a handful of bytes; only those may be re-sent as
  // is (re-applying a frame with residual data would drift).
  constexpr size_t kMaxStaticBytes = 32;
  // Frames since the last IDR. The GamePad builds the slice headers itself
  // with a fixed idr_pic_id, so two IDR frames in a row look like the same
  // picture to its decoder: the second one is rejected, the pad asks for
  // another IDR, and so on. Requests arriving shortly after an IDR are most
  // likely about frames sent before it, so they are dropped.
  constexpr int kIdrHoldoff = 10;
  int sinceIdr = kIdrHoldoff;

  const int64_t freq = QpcFreq();
  const int64_t period = freq * 1001 / 60000;  // 59.94 Hz
  int64_t next = QpcNow();

  // Presentation timestamps: an exact 16683.3 µs cadence anchored on the
  // radio TSF, slewed slowly to follow it (the pad scans its screen out in
  // step with these, a jittery timestamp makes the picture roll).
  bool tsAnchored = false;
  uint32_t tsBase = 0;
  uint64_t tsCount = 0;
  auto NextTs = [&]() -> uint32_t {
    uint32_t actual = (uint32_t)session_.TsfAtQpc(QpcNow()) + (uint32_t)tsShiftUs.load();
    uint32_t ts = tsBase + (uint32_t)(tsCount * 1001000 / 60000);
    int32_t err = (int32_t)(actual - ts);
    if (!tsAnchored || err > 5000 || err < -5000) {
      tsAnchored = true;
      tsBase = actual;
      tsCount = 0;
      ts = actual;
    } else if (err > 200 || err < -200) {
      tsBase += err > 0 ? 20 : (uint32_t)-20;
      ts += err > 0 ? 20 : (uint32_t)-20;
    }
    ++tsCount;
    return ts;
  };

  while (!stop_) {
    {
      std::lock_guard l(frameMutex_);
      if (pushed_ != encodedGen) {
        current = std::move(pending_);
        pending_.clear();
        encodedGen = pushed_;
        staticPic = false;
        // The GamePad's decoder drifts on P frames without always asking for
        // an IDR: keep intra refresh waves going while the picture changes,
        // the last one queued cleans up the final still picture.
        static const bool noPir = [] {
          char v[8] = {};
          return GetEnvironmentVariableA("DRC_NO_PIR", v, sizeof(v)) && v[0] == '1';
        }();
        if (!noPir) enc.IntraRefresh();
      }
    }
    bool idr = idr_.exchange(false) || idrMode == 2;
    if (idr && idrMode == 0 && sinceIdr < kIdrHoldoff) {
      idr = false;
      ++idrsDropped;
    }
    if (idr) staticPic = false;

    if (staticPic) {
      Chunks c;
      size_t o = 0;
      for (int i = 0; i < 5; ++i) {
        c[i] = {lastP.data() + o, lastPSizes[i]};
        o += lastPSizes[i];
      }
      session_.SendVideoFrame(c, false, NextTs());
      ++sent;
      ++sinceIdr;
    } else if (!current.empty()) {
      Chunks c;
      int64_t t0 = QpcNow();
      if (enc.Encode(current.data(), idr, c)) {
        lastEncodeUs = (QpcNow() - t0) * 1000000 / freq;
        if (lastEncodeUs > maxEncodeUs) maxEncodeUs = lastEncodeUs.load();
        if (lastEncodeUs > 14000 && onSlowEncode) onSlowEncode((int)lastEncodeUs);
        session_.SendVideoFrame(c, idr, NextTs());
        ++sent;
        ++encoded;
        if (idr) ++idrs;
        sinceIdr = idr ? 0 : sinceIdr + 1;
        if (!idr) {
          // Same input, same output twice in a row: the reconstruction has
          // converged and every further frame would be identical.
          std::vector<uint8_t> flat;
          std::array<size_t, 5> sizes{};
          for (int i = 0; i < 5; ++i) {
            flat.insert(flat.end(), c[i].begin(), c[i].end());
            sizes[i] = c[i].size();
          }
          staticPic = flat.size() <= kMaxStaticBytes && flat == lastP && sizes == lastPSizes;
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
