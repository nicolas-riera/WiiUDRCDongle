#pragma once
// A short stereo 48 kHz s16 buffer between a capture (its clock) and the
// GamePad's audio stream (its own): kept around 20 ms by reading 0.5 %
// faster or slower (inaudible), never by dropping or inserting blocks
// (clicks). (The PC sound's loopback keeps the same reserve.)
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

namespace win {

class PcmFifo {
 public:
  // Capture thread: stereo frames.
  void Push(const int16_t* frames, size_t count);
  // GamePad audio thread: adds `frames` stereo frames into `mix` (s16
  // saturating). False when nothing was added (not primed, ran dry).
  bool MixInto(int16_t* mix, size_t frames);
  void Clear();

 private:
  std::mutex mutex_;
  std::vector<int16_t> buf_;
  bool primed_ = false;
  double readPos_ = 0;
};

}  // namespace win
