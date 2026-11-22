#pragma once
// Pixel format conversion for the GamePad encoder.
#include <cstdint>
#include <vector>

namespace video {

// 854x480 BGRA (premultiplied or straight, alpha ignored) -> I420, BT.601
// limited range (what the GamePad decoder expects).
void BgraToI420(const uint8_t* bgra, int stride, std::vector<uint8_t>& out);
// The reverse (preview on the PC): I420 854x480 -> BGRA, alpha 255.
void I420ToBgra(const uint8_t* i420, std::vector<uint8_t>& out);

}  // namespace video
