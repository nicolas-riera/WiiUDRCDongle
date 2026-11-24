// Always-on display.
#include "pad/shell_internal.h"

namespace pad {

// Always-on display: what was shown blurs away to black while the clock, the
// date, the battery and a slowly drifting blue night light come in.
void Shell::DrawAod(Canvas& c) {
  const int64_t now = NowMs();
  aodDrawn_ = now;
  const float t = (now - sleepAt_) / 1000.f;
  if (t < 2.f) ApplyBacklight();  // (steps the backlight down into the AOD)
  if (running_ == Mode::Menu && !bgPack_.empty()) {
    // Nothing runs: the floating icons stay behind, very dark.
    DrawBackground(c);
    c.Fill({0, 0, kW, kH}, pal::Rgb(0x000000, 0.7f));
  } else {
    c.Clear(pal::kBlack);
  }
  if (sleepSnap_ && t < 2.6f) {
    float k = EaseOut(t / 2.4f);
    ComPtr<ID2D1DeviceContext> dc;
    rt_.As(&dc);
    if (dc && !blurFx_) dc->CreateEffect(CLSID_D2D1GaussianBlur, blurFx_.GetAddressOf());
    rt_->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                         D2D1::IdentityMatrix(), 1 - k),
                   nullptr);
    if (dc && blurFx_) {
      blurFx_->SetInput(0, sleepSnap_.Get());
      blurFx_->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, 1.f + 16.f * k);
      blurFx_->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);
      dc->DrawImage(blurFx_.Get());
    } else {
      c.Bitmap(sleepSnap_.Get(), {0, 0, kW, kH});
    }
    rt_->PopLayer();
  } else if (sleepSnap_) {
    sleepSnap_.Reset();
    if (blurFx_) blurFx_->SetInput(0, nullptr);
  }
  const float in = EaseOut((t - 0.5f) / 1.8f);
  // Night light: a soft blue glow at the bottom, drifting and breathing.
  D2D1_GRADIENT_STOP gs[] = {{0.f, {0.24f, 0.50f, 1.f, 0.55f * in}},
                             {0.5f, {0.15f, 0.34f, 0.95f, 0.20f * in}},
                             {1.f, {0.05f, 0.1f, 0.5f, 0.f}}};
  ComPtr<ID2D1GradientStopCollection> stops;
  rt_->CreateGradientStopCollection(gs, 3, stops.GetAddressOf());
  float gx = kW / 2 + std::sin(t * 0.13f) * 160 + std::sin(t * 0.41f + 2) * 40;
  float rx = 520 + 60 * std::sin(t * 0.23f), ry = 200 + 30 * std::sin(t * 0.31f + 1);
  ComPtr<ID2D1RadialGradientBrush> glow;
  if (stops)
    rt_->CreateRadialGradientBrush(D2D1::RadialGradientBrushProperties({gx, kH + 70}, {0, 0}, rx, ry), stops.Get(),
                                   glow.GetAddressOf());
  if (glow) rt_->FillRectangle({0, kH - 300, kW, kH}, glow.Get());
  // Clock: the colon blinks every second (the digits stay in place).
  {
    SYSTEMTIME st;
    GetLocalTime(&st);
    std::wstring hh = std::format(L"{:02}", st.wHour), mm = std::format(L"{:02}", st.wMinute);
    const float size = 104;
    float wh = c.TextWidth(hh, size), wc = c.TextWidth(L":", size), wm = c.TextWidth(mm, size);
    float x0 = (kW - wh - wc - wm) / 2;
    const D2D1_COLOR_F col = pal::Rgb(0xf2f6fa, 0.94f * in);
    float ms = (float)st.wMilliseconds, colon = ms < 450 ? 1.f : ms < 550 ? (550 - ms) / 100 : ms > 900 ? (ms - 900) / 100 : 0.f;
    c.Text(hh, {x0, 120, x0 + wh + 8, 250}, size, col);
    c.Text(L":", {x0 + wh, 120, x0 + wh + wc + 8, 250}, size, pal::Rgb(0xf2f6fa, 0.94f * in * colon));
    c.Text(mm, {x0 + wh + wc, 120, x0 + wh + wc + wm + 8, 250}, size, col);
  }
  c.Text(LongDate(), {0, 248, kW, 290}, 26, pal::Rgb(0xaab8c6, in), Align::Center);
  // PC locked: a padlock between the date and the battery (fades in / out).
  float lk = EaseOut((now - lockChangeAt_) / 350.f);
  lk = pcLocked_ ? lk : 1 - lk;
  if (lk > 0.01f) {
    const float w = 22, h = 28, y = 330;
    c.IconLock({kW / 2 - w / 2, y, kW / 2 + w / 2, y + h}, pal::Rgb(0xaab8c6, in * lk));
  }
  std::wstring bat = BatteryLine(status_);
  if (!bat.empty()) c.Text(bat, {0, 436, kW, 462}, 15, pal::Rgb(0x8d9bab, in), Align::Center);
}

}  // namespace pad
