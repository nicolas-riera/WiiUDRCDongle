#pragma once
// GamePad camera frames -> NV12 pictures. The pad sends 640x480 H.264 at
// 29.97 Hz in the vstrm wrapper: one CABAC slice per frame (30 macroblock
// rows in one chunk), without NAL, SPS, PPS or slice header (the pad's own
// fixed ones: initial QP 32, cabac_init_idc 0, deblocking on with zero
// offsets, constrained intra). They are rebuilt here into a standard Annex-B
// stream and decoded by Windows' H.264 decoder (Media Foundation).
// One thread at a time; COM must be initialized on it.
#include <cstdint>
#include <memory>
#include <string>
#include <functional>
#include <vector>

namespace win {

class CameraDecoder {
 public:
  using Logger = std::function<void(const std::string&)>;
  explicit CameraDecoder(Logger log);
  ~CameraDecoder();

  enum Result {
    kPicture,    // a decoded picture in `nv12` (stride = width)
    kNoPicture,  // taken, no picture out yet (or nothing to decode it against)
    kFailed,     // the decoder did not take it: later P frames lack their reference
  };
  // One frame from the pad.
  Result Decode(const std::vector<uint8_t>& frame, bool idr, std::vector<uint8_t>& nv12, int& width, int& height);

  static constexpr int kWidth = 640, kHeight = 480;

 private:
  bool Drain(std::vector<uint8_t>& nv12, int& width, int& height);
  struct Impl;
  std::unique_ptr<Impl> m_;
};

// The Annex-B bytes for one pad frame (SPS + PPS first on IDR frames).
// `frameNum` counts frames since the last IDR (the caller keeps it).
std::vector<uint8_t> WrapPadCameraFrame(const std::vector<uint8_t>& frame, bool idr, uint32_t frameNum, uint32_t idrId);

}  // namespace win
