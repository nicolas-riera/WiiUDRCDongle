// Status bar, focus ring, camera / microphone indicators, battery alert.
#include "pad/shell_internal.h"

namespace pad {

// Camera / mic popups and corner dots (Android-like), over everything.
void Shell::DrawIndicators(Canvas& c) {
  const int64_t now = NowMs();
  const D2D1_COLOR_F green = pal::Rgb(0x2fd158);
  struct Def {
    const Indicator& ind;
    D2D1_POINT_2F origin;  // the hardware
    bool top;
    const wchar_t* text;
    float dotX;
  };
  // One dot for both (like Android): shown once a popup has shrunk into it.
  const D2D1_RECT_F dot{kW - 10.5f, 3.5f, kW - 3.5f, 10.5f};
  const int kSettleMs = kIndGrowMs + kIndHoldMs + kIndShrinkMs;
  bool settled = (cam_.on && now - cam_.at >= kSettleMs) || (mic_.on && now - mic_.at >= kSettleMs);
  if (settled && dotOnAt_ && now - dotOnAt_ < kIndFadeMs)  // (turned on asleep: fades in)
    c.Fill(dot, pal::Rgb(0x2fd158, EaseOut((now - dotOnAt_) / (float)kIndFadeMs)), 3.5f);
  else if (settled) c.Fill(dot, green, 3.5f);
  else if (dotOffAt_ && now - dotOffAt_ < kIndFadeMs)
    c.Fill(dot, pal::Rgb(0x2fd158, 1 - (now - dotOffAt_) / (float)kIndFadeMs), 3.5f);
  Def defs[] = {{cam_, {kW / 2, 0}, true, L"La caméra est active", 0},
                {mic_, {kW / 2 - 90, kH}, false, L"Le micro est actif", 0}};
  for (auto& d : defs) {
    if (!d.ind.at) continue;
    float t = (float)(now - d.ind.at), fade = 1;
    if (!d.ind.on) {  // its popup was up when it turned off: fades out from there
      if (d.ind.shownMs < 0 || t >= kIndFadeMs) continue;
      fade = 1 - EaseOut(t / kIndFadeMs);
      t = (float)d.ind.shownMs;
    }
    if (t >= kSettleMs) continue;
    float tw = c.TextWidth(d.text, 15) + 50;
    D2D1_RECT_F pill = d.top ? D2D1_RECT_F{d.origin.x - tw / 2, 8, d.origin.x + tw / 2, 42}
                             : D2D1_RECT_F{d.origin.x - tw / 2, kH - 42, d.origin.x + tw / 2, kH - 8};
    D2D1_RECT_F seed = d.top ? D2D1_RECT_F{d.origin.x - 5, 3, d.origin.x + 5, 13}
                             : D2D1_RECT_F{d.origin.x - 5, kH - 13, d.origin.x + 5, kH - 3};
    auto lerp = [](D2D1_RECT_F a, D2D1_RECT_F b, float k) {
      return D2D1_RECT_F{a.left + (b.left - a.left) * k, a.top + (b.top - a.top) * k, a.right + (b.right - a.right) * k,
                         a.bottom + (b.bottom - a.bottom) * k};
    };
    D2D1_RECT_F r;
    float textA = 0;
    if (t < kIndGrowMs) {
      float k = EaseOut(t / kIndGrowMs);
      r = lerp(seed, pill, k);
      textA = std::clamp((k - 0.6f) / 0.4f, 0.f, 1.f);
    } else if (t < kIndGrowMs + kIndHoldMs) {
      r = pill;
      textA = 1;
    } else if (t < kIndGrowMs + kIndHoldMs + kIndShrinkMs) {
      float k = EaseOut((t - kIndGrowMs - kIndHoldMs) / kIndShrinkMs);
      r = lerp(pill, dot, k);
      textA = std::clamp(1 - k * 3, 0.f, 1.f);
    } else {
      continue;
    }
    if (fade < 1) {  // shrinks a little while fading
      float s = 0.12f * (1 - fade), cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
      r = {r.left + (cx - r.left) * s, r.top + (cy - r.top) * s, r.right - (r.right - cx) * s, r.bottom - (r.bottom - cy) * s};
    }
    float rad = (r.bottom - r.top) / 2;
    bool isPill = r.right - r.left > 20;
    if (isPill) {
      c.Fill(r, pal::Rgb(0x1e1e1e, 0.86f * fade), rad);
      c.Circle({r.left + rad, (r.top + r.bottom) / 2}, std::min(6.f, rad - 4), pal::Rgb(0x2fd158, fade));
      if (textA > 0)
        c.Text(d.text, {r.left + 2 * rad + 2, r.top, r.right - 10, r.bottom}, 15, pal::Rgb(0xffffff, textA * fade));
    } else {
      c.Fill(r, pal::Rgb(0x2fd158, fade), rad);
    }
  }
}

// Low / critical battery: a card slides in at the top right for a few seconds.
void Shell::DrawBatteryAlert(Canvas& c) {
  if (!battAlertAt_) return;
  float t = (float)(NowMs() - battAlertAt_);
  if (t >= kAlertMs) return;
  float in = EaseOut(t / 260.f), out = EaseOut((kAlertMs - t) / 300.f), a = std::min(in, out);
  const float w = 300, x = kW - 12 - w + (1 - a) * 40;
  D2D1_RECT_F r{x, kBarH + 8, x + w, kBarH + 70};
  rt_->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                       D2D1::IdentityMatrix(), a),
                 nullptr);
  Glass(c, r, 14, false, 0.95f);
  bool crit = battAlert_ >= 2;
  c.IconBattery({r.left + 16, r.top + 22, r.left + 52, r.top + 40}, crit ? 4 : 12, false, pal::kRed);
  c.Text(crit ? L"Batterie critique" : L"Batterie faible", {r.left + 64, r.top + 8, r.right - 10, r.top + 34}, 17, pal::kText,
         Align::Left, true);
  c.Text(crit ? L"Le GamePad va bientôt s'éteindre." : L"Pense à recharger le GamePad.",
         {r.left + 64, r.top + 33, r.right - 10, r.top + 56}, 13, pal::kTextDim);
  rt_->PopLayer();
}

void Shell::ToggleSleep() {
  if (asleep_) WakeScreen();
  else Sleep();
}

void Shell::NoteInUse(const char* why) {
  lastActivity_ = NowMs();
  activityWhy_ = why;
}

// Marks the focused item: the cursor is drawn over everything afterwards.
void Shell::DrawFocus(Canvas& c, const Item& it, float radius) {
  (void)c;
  if (it.id != focus_ || touchMode_) return;
  curTarget_ = Grow(it.r, 4);
  curTargetRadius_ = radius;
  curSeen_ = true;
}

// The scenes call this where the bar belongs; it slides in from the top when
// it was not shown, and slides out (DrawStatusBarAt from Draw) when a scene
// stops drawing it.
void Shell::DrawStatusBar(Canvas& c) {
  if (layerOnly_) return;
  barWanted_ = true;
  DrawStatusBarAt(c);
}

void Shell::DrawStatusBarAt(Canvas& c) {
  if (barOffset_ <= -kBarH - 0.5f) return;
  rt_->SetTransform(D2D1::Matrix3x2F::Translation(0, barOffset_));
  DrawStatusBarContent(c);
  rt_->SetTransform(D2D1::IdentityMatrix());
}

void Shell::DrawStatusBarContent(Canvas& c) {
  c.VGradient({0, 0, kW, kBarH}, pal::Rgb(0xffffff), pal::Rgb(0xeeeeee));
  c.Line({0, kBarH}, {kW, kBarH}, pal::kCardBorder);
  // Left: user picture + signal.
  D2D1_RECT_F pic{10, 5, 40, 35};
  if (status_.userPicture != userPicPath_) {
    userPicPath_ = status_.userPicture;
    userPic_ = userPicPath_.empty() ? nullptr : LoadBitmapFile(rt_.Get(), userPicPath_);
  }
  if (userPic_) {
    ComPtr<ID2D1RoundedRectangleGeometry> clip;
    D2D()->CreateRoundedRectangleGeometry({pic, 7, 7}, clip.GetAddressOf());
    ComPtr<ID2D1Layer> layer;
    rt_->CreateLayer(layer.GetAddressOf());
    rt_->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), clip.Get()), layer.Get());
    c.Bitmap(userPic_.Get(), pic);
    rt_->PopLayer();
    c.Stroke(pic, pal::kCardBorder, 1, 7);
  } else {
    c.IconUser(pic, pal::kTextDim);
  }
  c.Text(status_.userName, {48, 0, 260, kBarH}, 15, pal::kText);
  float nameW = std::min(212.f, c.TextWidth(status_.userName, 15));
  float sx = 56 + nameW;
  c.IconSignal({sx, 12, sx + 22, 30}, status_.signalBars, pal::kAccent, pal::Rgb(0xc8c8c8));
  if (status_.rssi) c.Text(std::format(L"{} dBm", status_.rssi), {sx + 28, 0, sx + 110, kBarH}, 14, pal::kTextDim);

  // Right: PC name, date & time, battery (far right).
  float x = kW - 12;
  batteryHit_ = {};
  if (status_.batteryPct >= 0 || status_.charging || status_.batteryFull) {
    // Charging: no percentage (the reading is meaningless then), an animated
    // icon, and the time to full once learned. On battery: the time left once
    // learned (touch: percentage for 3 s), else the percentage.
    std::wstring txt;
    int level;
    if (status_.charging) {
      animPhase_ = (int)(NowMs() / kAnimMs % 5);
      level = animPhase_ * 25;
      if (status_.chargeMinutes >= 0) txt = Dur(status_.chargeMinutes);
    } else if (status_.batteryFull) {
      level = 100;
      txt = L"100 %";
    } else {
      level = status_.batteryPct;
      bool time = status_.batteryMinutes >= 0 && NowMs() >= showPctUntil_;
      txt = time ? Dur(status_.batteryMinutes) : std::format(L"{} %", status_.batteryPct);
    }
    float right = x;
    float w = c.TextWidth(txt, 15);
    c.Text(txt, {x - w, 0, x, kBarH}, 15, pal::kText);
    x -= w + (txt.empty() ? 0 : 6);
    // The bolt stays while plugged in, charge done included.
    c.IconBattery({x - 34, 12, x, 28}, level, status_.charging || status_.batteryFull,
                  status_.batteryAlert && !status_.charging ? pal::kRed : pal::kText, status_.batteryAlert);
    batteryHit_ = {x - 44, 0, std::min(kW, right + 12), kBarH};
    x -= 34 + 18;
  }
  std::wstring dt = DateText() + L"  " + TimeText();
  float w = c.TextWidth(dt, 15);
  c.Text(dt, {x - w, 0, x, kBarH}, 15, pal::kText);
  x -= w + 18;
  w = c.TextWidth(status_.pcName, 15);
  c.Text(status_.pcName, {x - w, 0, x, kBarH}, 15, pal::kTextDim);
}

}  // namespace pad
