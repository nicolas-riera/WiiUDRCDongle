#include "drc/input.h"

#include <algorithm>

namespace drc {

namespace {
constexpr int kStickMin = 900, kStickMax = 3200;
constexpr float kDeadZone = 0.1f;

float Stick(uint16_t v) {
  int c = std::clamp<int>(v, kStickMin, kStickMax);
  float mid = (kStickMax - kStickMin) / 2.0f;
  float f = (c - kStickMin - mid) / mid;
  return (f > -kDeadZone && f < kDeadZone) ? 0.0f : f;
}

int32_t S24(const uint8_t* p) {
  int32_t v = p[0] | (p[1] << 8) | (p[2] << 16);
  return (v << 8) >> 8;
}
}  // namespace

bool ParseInput(const uint8_t* p, size_t n, const TouchCalibration& cal, InputState& s) {
  if (n != 128) return false;
  s.seq = (uint16_t)(p[0] | (p[1] << 8));
  s.buttons = ((uint32_t)p[80] << 16) | (p[2] << 8) | p[3];
  s.power = p[4];
  s.battery = p[5];
  for (int i = 0; i < 4; ++i) s.rawSticks[i] = (uint16_t)(p[6 + 2 * i] | (p[7 + 2 * i] << 8));
  s.lx = Stick(s.rawSticks[0]);
  s.ly = Stick(s.rawSticks[1]);
  s.rx = Stick(s.rawSticks[2]);
  s.ry = Stick(s.rawSticks[3]);
  s.volume = p[14];
  for (int i = 0; i < 3; ++i) s.accel[i] = (int16_t)(p[15 + 2 * i] | (p[16 + 2 * i] << 8));
  for (int i = 0; i < 3; ++i) s.gyro[i] = S24(p + 21 + 3 * i);
  for (int i = 0; i < 3; ++i) s.magnet[i] = (int16_t)(p[30 + 2 * i] | (p[31 + 2 * i] << 8));

  // Touch: 10 samples. Median, not mean: around the first contact some
  // samples are not on the finger yet and dragged the average elsewhere.
  int xs[10], ys[10];
  for (int i = 0; i < 10; ++i) {
    int b = 36 + 4 * i;
    xs[i] = ((p[b + 1] & 0x0f) << 8) | p[b];
    ys[i] = ((p[b + 3] & 0x0f) << 8) | p[b + 2];
  }
  std::nth_element(xs, xs + 5, xs + 10);
  std::nth_element(ys, ys + 5, ys + 10);
  int tx = xs[5], ty = ys[5];
  int pressure = ((p[37] >> 4) & 7) | (((p[39] >> 4) & 7) << 3) | (((p[41] >> 4) & 7) << 6) |
                 (((p[43] >> 4) & 7) << 9);
  s.touchRawX = (uint16_t)tx;
  s.touchRawY = (uint16_t)ty;
  s.touchPressure = (uint16_t)pressure;
  s.touched = pressure != 0;
  s.batteryLevel = (p[36 + 4 * 9 + 1] >> 4) & 7;
  float ox = (float)(cal.raw2x * cal.ref1x - cal.raw1x * cal.ref2x) / (cal.raw2x - cal.raw1x);
  float w = (float)(cal.ref1x - cal.ref2x) / (cal.raw1x - cal.raw2x);
  float oy = (float)(cal.raw2y * cal.ref1y - cal.raw1y * cal.ref2y) / (cal.raw2y - cal.raw1y);
  float h = (float)(cal.ref1y - cal.ref2y) / (cal.raw1y - cal.raw2y);
  s.touchX = std::clamp((ox + tx * w) / 853.0f, 0.0f, 1.0f);
  s.touchY = std::clamp((oy + ty * h) / 479.0f, 0.0f, 1.0f);

  s.micStatus = p[81];
  s.nfcStatus = p[82];  // TODO: confirm offsets of the extended status bytes
  s.ircStatus = p[83];
  s.firmwareVersion = (uint8_t)~p[127];
  return true;
}

std::wstring ButtonsText(uint32_t b) {
  static const std::pair<uint32_t, const wchar_t*> names[] = {
      {BTN_L, L"L"},       {BTN_R, L"R"},          {BTN_ZL, L"ZL"},          {BTN_ZR, L"ZR"},
      {BTN_UP, L"\u2191"}, {BTN_DOWN, L"\u2193"},  {BTN_LEFT, L"\u2190"},    {BTN_RIGHT, L"\u2192"},
      {BTN_A, L"A"},       {BTN_B, L"B"},          {BTN_X, L"X"},            {BTN_Y, L"Y"},
      {BTN_PLUS, L"+"},    {BTN_MINUS, L"\u2212"}, {BTN_HOME, L"HOME"},      {BTN_L3, L"L3"},
      {BTN_R3, L"R3"},     {BTN_TV, L"TV"}};
  std::wstring s;
  for (auto& [m, n] : names)
    if (b & m) s += (s.empty() ? L"" : L" + ") + std::wstring(n);
  return s.empty() ? L"\u2014" : s;
}

}  // namespace drc
