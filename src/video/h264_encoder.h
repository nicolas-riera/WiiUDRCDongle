#pragma once
// H.264 encoder for the GamePad screen (drc-x264 with libdrc's settings):
// 854x480, CABAC, one slice per frame cut into 5 chunks of 6 macroblock rows,
// no SPS/PPS/slice header (the GamePad has them hard-coded).
#include <array>
#include <cstdint>
#include <memory>
#include <span>

namespace video {

constexpr int kWidth = 854;
constexpr int kHeight = 480;
// I420: Y plane (854x480) then U and V planes (427x240).
constexpr size_t kI420Size = kWidth * kHeight * 3 / 2;

using Chunks = std::array<std::span<const uint8_t>, 5>;

class H264Encoder {
 public:
  // "faster": <= ~10 ms per frame without asm (slow peaks above a frame period).
  explicit H264Encoder(const char* preset = "faster");
  ~H264Encoder();
  H264Encoder(const H264Encoder&) = delete;
  H264Encoder& operator=(const H264Encoder&) = delete;

  // Queue an intra refresh wave (a column of intra macroblocks sweeping the
  // picture over 30 P frames); starts after the current one if any.
  void IntraRefresh();
  bool ok() const;
  // Encodes one I420 frame. The chunks point into the encoder and stay valid
  // until the next call. Returns false if x264 failed or did not produce the
  // 5 expected chunks.
  bool Encode(const uint8_t* i420, bool idr, Chunks& out);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace video
