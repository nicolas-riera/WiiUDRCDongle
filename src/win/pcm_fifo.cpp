#include "win/pcm_fifo.h"

#include <algorithm>
#include <cmath>

namespace win {
namespace {
constexpr size_t kTarget = 48 * 20 * 2;  // 20 ms of stereo samples
constexpr size_t kMax = 48 * 120 * 2;    // above 120 ms (stall): drop back to the target
constexpr size_t kCap = 48 * 250 * 2;
}  // namespace

void PcmFifo::Push(const int16_t* frames, size_t count) {
  std::lock_guard l(mutex_);
  buf_.insert(buf_.end(), frames, frames + count * 2);
  if (buf_.size() > kCap) buf_.erase(buf_.begin(), buf_.begin() + (buf_.size() - kTarget) / 2 * 2);
}

void PcmFifo::Clear() {
  std::lock_guard l(mutex_);
  buf_.clear();
  primed_ = false;
}

bool PcmFifo::MixInto(int16_t* mix, size_t frames) {
  std::lock_guard l(mutex_);
  if (!primed_) {
    if (buf_.size() < kTarget) return false;
    primed_ = true;
    readPos_ = 0;
  }
  if (buf_.size() > kMax) buf_.erase(buf_.begin(), buf_.begin() + (buf_.size() - kTarget) / 2 * 2);
  const size_t have = buf_.size() / 2;
  const double level = (double)buf_.size() - (double)kTarget;
  const double step = 1.0 + std::clamp(level / (double)kTarget * 0.01, -0.005, 0.005);
  if (have < (size_t)(frames * step) + 2) {  // ran dry (nothing playing)
    primed_ = false;
    return false;
  }
  double pos = readPos_;
  for (size_t i = 0; i < frames; ++i, pos += step) {
    const size_t k = (size_t)pos;
    const float t = (float)(pos - (double)k);
    for (int c = 0; c < 2; ++c) {
      const float a = buf_[2 * k + c], b = buf_[2 * (k + 1) + c];
      const int v = (int)std::lround(a + (b - a) * t);
      mix[2 * i + c] = (int16_t)std::clamp((int)mix[2 * i + c] + v, -32768, 32767);
    }
  }
  const size_t used = (size_t)pos;
  readPos_ = pos - (double)used;
  buf_.erase(buf_.begin(), buf_.begin() + used * 2);
  return true;
}

}  // namespace win
