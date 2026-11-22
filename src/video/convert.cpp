#include "video/convert.h"

#include "video/h264_encoder.h"

namespace video {

void BgraToI420(const uint8_t* bgra, int stride, std::vector<uint8_t>& out) {
  constexpr int W = kWidth, H = kHeight, CW = W / 2;
  out.resize(kI420Size);
  uint8_t* Y = out.data();
  uint8_t* U = Y + W * H;
  uint8_t* V = U + CW * (H / 2);
  for (int y = 0; y < H; ++y) {
    const uint8_t* s = bgra + (size_t)y * stride;
    uint8_t* yr = Y + (size_t)y * W;
    for (int x = 0; x < W; ++x) {
      int b = s[4 * x], g = s[4 * x + 1], r = s[4 * x + 2];
      yr[x] = (uint8_t)(((66 * r + 129 * g + 25 * b + 128) >> 8) + 16);
    }
  }
  for (int y = 0; y < H / 2; ++y) {
    const uint8_t* s0 = bgra + (size_t)(2 * y) * stride;
    const uint8_t* s1 = s0 + stride;
    for (int x = 0; x < CW; ++x) {
      int b = s0[8 * x] + s0[8 * x + 4] + s1[8 * x] + s1[8 * x + 4];
      int g = s0[8 * x + 1] + s0[8 * x + 5] + s1[8 * x + 1] + s1[8 * x + 5];
      int r = s0[8 * x + 2] + s0[8 * x + 6] + s1[8 * x + 2] + s1[8 * x + 6];
      U[(size_t)y * CW + x] = (uint8_t)(((-38 * r - 74 * g + 112 * b + 512) >> 10) + 128);
      V[(size_t)y * CW + x] = (uint8_t)(((112 * r - 94 * g - 18 * b + 512) >> 10) + 128);
    }
  }
}

void I420ToBgra(const uint8_t* i420, std::vector<uint8_t>& out) {
  constexpr int W = kWidth, H = kHeight, CW = W / 2;
  out.resize((size_t)W * H * 4);
  const uint8_t* Y = i420;
  const uint8_t* U = Y + W * H;
  const uint8_t* V = U + CW * (H / 2);
  auto clip = [](int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); };
  for (int y = 0; y < H; ++y) {
    uint8_t* d = out.data() + (size_t)y * W * 4;
    for (int x = 0; x < W; ++x) {
      int c = 298 * (Y[y * W + x] - 16), u = U[(y / 2) * CW + x / 2] - 128, v = V[(y / 2) * CW + x / 2] - 128;
      d[4 * x] = clip((c + 516 * u + 128) >> 8);
      d[4 * x + 1] = clip((c - 100 * u - 208 * v + 128) >> 8);
      d[4 * x + 2] = clip((c + 409 * v + 128) >> 8);
      d[4 * x + 3] = 255;
    }
  }
}

}  // namespace video
