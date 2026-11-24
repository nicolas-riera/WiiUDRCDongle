// Transitions, zoom, the live screen, particles, background, cursor.
#include "pad/shell_internal.h"

namespace pad {

float Shell::TransProgress() const {
  return transAt_ ? (NowMs() - transAt_) / (float)(transMs_ ? transMs_ : kTransMs) : 1.f;
}

void Shell::StartZoom(D2D1_RECT_F from) {
  Snapshot(zoomBg_);  // (the last frame: the menu as it was)
  zoomFrom_ = from;
  zoomAt_ = NowMs();
  transPending_ = false;
  transAt_ = 0;
}

bool Shell::PushZoom() {
  if (!zoomAt_) return false;
  float k = (NowMs() - zoomAt_) / (float)kZoomMs;
  if (k >= 1) return false;
  float e = EaseOut(k);
  D2D1_RECT_F r{zoomFrom_.left * (1 - e), zoomFrom_.top * (1 - e), zoomFrom_.right + (kW - zoomFrom_.right) * e,
                zoomFrom_.bottom + (kH - zoomFrom_.bottom) * e};
  if (zoomBg_) rt_->DrawBitmap(zoomBg_.Get(), {0, 0, kW, kH}, 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
  rt_->PushAxisAlignedClip(r, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
  rt_->SetTransform(D2D1::Matrix3x2F::Scale((r.right - r.left) / kW, (r.bottom - r.top) / kH) *
                    D2D1::Matrix3x2F::Translation(r.left, r.top));
  return true;
}

void Shell::PopZoom() {
  rt_->SetTransform(D2D1::IdentityMatrix());
  rt_->PopAxisAlignedClip();
}

// The latest captured frame into screenUnder_; true if there was a new one.
bool Shell::FetchLiveScreen() {
  std::vector<uint8_t> i420, bgra;
  if (!host_.lastScreen || !host_.lastScreen(i420, screenUnderSeq_) || i420.size() != video::kI420Size) return false;
  video::I420ToBgra(i420.data(), bgra);
  // How bright it is where the titles go (top left, under the status bar).
  {
    double sum = 0;
    int n = 0;
    for (int y = 44; y < 90; y += 3)
      for (int x = 20; x < 560; x += 6) {
        const uint8_t* p = &bgra[((size_t)y * video::kWidth + x) * 4];
        sum += 0.0722 * p[0] + 0.7152 * p[1] + 0.2126 * p[2];
        ++n;
      }
    liveTitleLum_ = (float)(sum / n / 255);
  }
  if (screenUnder_)
    screenUnder_->CopyFromMemory(nullptr, bgra.data(), video::kWidth * 4);
  else
    rt_->CreateBitmap({(UINT32)video::kWidth, (UINT32)video::kHeight}, bgra.data(), video::kWidth * 4,
                      D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE)),
                      screenUnder_.GetAddressOf());
  return true;
}

// Another screen picked while duplicating: the picker (snapshot) fades away
// and grows a little like the home menu on "Resume". Same screen: the live
// screen is under it. Another one: black is under it (the old screen is gone,
// its capture stopped), and the new screen fades in from black on its first
// frame (the host drops the old screen's frames when the capture changes).
void Shell::DrawScreenSwitch(Canvas& c) {
  constexpr int kOutMs = 240, kInMs = 280, kWaitMs = 2500;
  const int64_t now = NowMs(), t = now - switchAt_;
  if (switchSame_) {
    DrawLiveScreen(c);
  } else {
    c.Clear(pal::kBlack);
    if (FetchLiveScreen()) switchFrame_ = true;
    if (t >= kOutMs && (switchFrame_ || t > kOutMs + kWaitMs)) {
      if (!switchInAt_) switchInAt_ = now;
      float k = std::min(1.f, (now - switchInAt_) / (float)kInMs);
      if (switchFrame_ && screenUnder_) c.Bitmap(screenUnder_.Get(), {0, 0, kW, kH}, EaseOut(k));
      if (k >= 1) switchAt_ = 0;
    }
  }
  if (t < kOutMs && switchSnap_) {
    float e = EaseOut(t / (float)kOutMs), s = 1 + 0.03f * e;
    rt_->SetTransform(D2D1::Matrix3x2F::Scale(s, s, {kW / 2, kH / 2}));
    c.Bitmap(switchSnap_.Get(), {0, 0, kW, kH}, 1 - e);
    rt_->SetTransform(D2D1::IdentityMatrix());
  } else if (switchSame_) {
    switchAt_ = 0;
  }
  if (!switchAt_) switchSnap_.Reset();
  curSeen_ = false;
}

// The duplicated screen, from its latest captured frame.
void Shell::DrawTitle(Canvas& c, const std::wstring& text, D2D1_RECT_F r, float size, D2D1_COLOR_F dark) {
  // Behind: the live screen dimmed by 35 %. Light text below a mid-grey.
  const float target = liveBehind_ && liveTitleLum_ * 0.65f < 0.40f ? 1.f : 0.f;
  const int64_t now = NowMs();
  const float dt = titleT_ ? std::clamp((now - titleT_) / 1000.f, 0.f, 0.1f) : 1.f;
  titleT_ = now;
  const float step = dt / 0.35f;  // (a 350 ms fade)
  titleLight_ = titleLight_ < target ? std::min(target, titleLight_ + step) : std::max(target, titleLight_ - step);
  titleFading_ = titleLight_ != target;
  const float k = titleLight_ * titleLight_ * (3 - 2 * titleLight_);
  const D2D1_COLOR_F light = pal::Rgb(0xf6f7f8);
  if (k > 0) c.Text(text, {r.left + 1, r.top + 1.5f, r.right + 1, r.bottom + 1.5f}, size, pal::Rgb(0x000000, 0.45f * k),
                    Align::Left, true);  // (a soft shadow under the light text)
  c.Text(text, r, size,
         {dark.r + (light.r - dark.r) * k, dark.g + (light.g - dark.g) * k, dark.b + (light.b - dark.b) * k, 1},
         Align::Left, true);
}

void Shell::DrawLiveScreen(Canvas& c, bool clear, float blur) {
  FetchLiveScreen();
  if (clear) c.Clear(pal::kBlack);
  else c.Fill({0, 0, kW, kH}, pal::kBlack);
  if (!screenUnder_) return;
  if (blur > 0.02f) {
    ComPtr<ID2D1DeviceContext> dc;
    rt_.As(&dc);
    if (dc && !liveBlurFx_) dc->CreateEffect(CLSID_D2D1GaussianBlur, liveBlurFx_.GetAddressOf());
    if (dc && liveBlurFx_) {
      liveBlurFx_->SetInput(0, screenUnder_.Get());
      liveBlurFx_->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, 4.f * blur);
      liveBlurFx_->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);
      liveBlurFx_->SetValue(D2D1_GAUSSIANBLUR_PROP_OPTIMIZATION, D2D1_GAUSSIANBLUR_OPTIMIZATION_SPEED);
      dc->DrawImage(liveBlurFx_.Get());
      liveBlurFx_->SetInput(0, nullptr);
      return;
    }
  }
  c.Bitmap(screenUnder_.Get(), {0, 0, kW, kH});
}

// Soft dots drifting slowly upwards. Straight up on purpose: the GamePad
// decodes in place and only motion vectors pointing right/down are safe; rising
// content is predicted from below.
void Shell::StepParticles() {
  int64_t now = NowMs();
  float dt = animLast_ ? std::clamp((now - animLast_) / 1000.f, 0.f, 0.1f) : 0.f;
  animLast_ = now;
  static std::mt19937 rng{12345};
  auto rnd = [&](float a, float b) { return std::uniform_real_distribution<float>(a, b)(rng); };
  if (particles_.empty()) {
    for (int i = 0; i < 34; ++i) {
      float r = rnd(5, 24);
      particles_.push_back({rnd(0, kW), rnd(0, kH), r, rnd(5, 16) * (1.2f - r / 40), rnd(0.3f, 0.8f), i % 3 != 0});
    }
  }
  for (auto& p : particles_) {
    p.y -= p.speed * dt;
    if (p.y + p.r < kBarH) {
      p.y = kH + p.r;
      p.x = rnd(0, kW);
    }
  }
}

void Shell::DrawParticles(Canvas& c) {
  if (!dot_[0]) {
    // 64x64 soft disk (premultiplied): white, and a pale accent tint.
    constexpr int N = 64;
    std::vector<uint32_t> px(N * N);
    for (int t = 0; t < 2; ++t) {
      int cr = t ? 0x9c : 0xff, cg = t ? 0xdc : 0xff, cb = t ? 0xf6 : 0xff;
      for (int y = 0; y < N; ++y)
        for (int x = 0; x < N; ++x) {
          float dx = (x + 0.5f) / N * 2 - 1, dy = (y + 0.5f) / N * 2 - 1, d = std::sqrt(dx * dx + dy * dy);
          float a = d >= 1 ? 0 : (1 - d) * (1 - d) * 0.6f + (d < 0.7f ? 0.4f : 0.4f * (1 - d) / 0.3f);
          int A = (int)(std::clamp(a, 0.f, 1.f) * 255);
          px[y * N + x] = (uint32_t)A << 24 | (uint32_t)(cr * A / 255) << 16 | (uint32_t)(cg * A / 255) << 8 | (uint32_t)(cb * A / 255);
        }
      auto bp = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
      rt_->CreateBitmap({N, N}, px.data(), N * 4, bp, dot_[t].GetAddressOf());
    }
  }
  for (auto& p : particles_) {
    if (!dot_[p.tint]) continue;
    c.rt()->DrawBitmap(dot_[p.tint].Get(), {p.x - p.r, p.y - p.r, p.x + p.r, p.y + p.r}, p.alpha,
                       D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
  }
}

void Shell::StepAnim() {
  int64_t now = NowMs();
  animDt_ = animStepLast_ ? std::clamp((now - animStepLast_) / 1000.f, 0.f, 0.1f) : 0.1f;
  animStepLast_ = now;
  StepScroll(animDt_);
  StepGraph(animDt_);
  StepParticles();
}

// Wii U Menu background: white while the icons load, then they fade in.
// Without the dump: the drifting dots.
void Shell::DrawBackground(Canvas& c) {
  const int64_t now = NowMs();
  bgDrawn_ = true;
  // Fading in over what was behind before (the duplicated screen just quit,
  // as it was shown: dimmed), else from white.
  auto base = [&] {
    if (bgFrom_) {
      c.Bitmap(bgFrom_.Get(), {0, 0, kW, kH});
      c.Fill({0, 0, kW, kH}, pal::Rgb(0x000000, 0.35f));
    } else {
      c.VGradient({0, 0, kW, kH}, pal::Rgb(0xf8f9f9), pal::Rgb(0xedeff0));
    }
  };
  if (bgPack_.empty() || (bg_ && bg_->failed())) {
    bgFrom_.Reset();
    base();
    DrawParticles(c);
    return;
  }
  base();
  if (!bg_) bg_ = std::make_unique<FloatBackground>();
  if (!bg_->ready()) {
    bg_->Start(bgPack_);
    return;
  }
  if (!bgReadyAt_) bgReadyAt_ = now;
  const int stride = video::kWidth * 4;
  if (bgPixels_.size() != (size_t)stride * video::kHeight) bgPixels_.resize((size_t)stride * video::kHeight);
  LARGE_INTEGER b0, b1, bf;
  QueryPerformanceFrequency(&bf);
  QueryPerformanceCounter(&b0);
  // Its clock only runs while it is shown: it comes back where it was.
  bgTime_ += bgLast_ ? std::clamp((now - bgLast_) / 1000.0, 0.0, 0.1) : 0.0;
  bgLast_ = now;
  bool rendered = bg_->Render(bgTime_, bgPixels_.data(), stride);
  QueryPerformanceCounter(&b1);
  bgUs += (b1.QuadPart - b0.QuadPart) * 1000000 / bf.QuadPart;
  if (!rendered) return;
  if (!bgBitmap_)
    rt_->CreateBitmap({(UINT32)video::kWidth, (UINT32)video::kHeight}, bgPixels_.data(), stride,
                      D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE)),
                      bgBitmap_.GetAddressOf());
  else
    bgBitmap_->CopyFromMemory(nullptr, bgPixels_.data(), stride);
  float in = EaseOut((now - bgReadyAt_) / (float)kBgFadeMs);
  if (bgBitmap_) c.Bitmap(bgBitmap_.Get(), {0, 0, kW, kH}, in);
  if (in >= 1) bgFrom_.Reset();
}

void Shell::ReleaseBackground() {
  bgLast_ = 0;
  bgFrom_.Reset();
  if (!bg_ && !bgBitmap_) return;
  bg_.reset();
  bgBitmap_.Reset();
  std::vector<uint8_t>().swap(bgPixels_);
  bgReadyAt_ = 0;
  bgLast_ = 0;
  bgFrom_.Reset();
}

// Wii U selection frame: cyan, softly glowing and pulsing; glides to the new
// item when the focus moves.
void Shell::DrawCursor(Canvas& c) {
  if (!curSeen_ || touchMode_) {
    curHas_ = false;
    return;
  }
  if (!curHas_) {
    curRect_ = curTarget_;
    curRadius_ = curTargetRadius_;
    curHas_ = true;
  } else {
    float k = 1 - std::exp(-std::max(animDt_, 0.001f) * 24);
    curRect_.left += (curTarget_.left - curRect_.left) * k;
    curRect_.top += (curTarget_.top - curRect_.top) * k;
    curRect_.right += (curTarget_.right - curRect_.right) * k;
    curRect_.bottom += (curTarget_.bottom - curRect_.bottom) * k;
    curRadius_ += (curTargetRadius_ - curRadius_) * k;
  }
  float pulse = 0.5f + 0.5f * std::sin((NowMs() % 1300) / 1300.f * 6.2832f);
  const D2D1_RECT_F& r = curRect_;
  c.Stroke(Grow(r, 3.5f), pal::Rgb(0x22c4ff, 0.10f + 0.12f * pulse), 7, curRadius_ + 3.5f);
  c.Stroke(Grow(r, 1.5f), pal::Rgb(0x22c4ff, 0.30f + 0.25f * pulse), 3.5f, curRadius_ + 1.5f);
  c.Stroke(r, pal::Rgb(0x0bb0ef), 3, curRadius_);
  c.Stroke(Grow(r, -2), pal::Rgb(0xffffff, 0.55f + 0.25f * pulse), 1, std::max(1.f, curRadius_ - 2));
}

void Shell::UpdateAnimating() {
  if (!connected_) {
    if (animating_) {
      animating_ = false;
      animLast_ = 0;
      if (host_.setAnimating) host_.setAnimating(false);
    }
    return;
  }
  bool popup = capture_ || powerMenu_ || confirm_;
  bool fading = asleep_ && !aod_ && !displayOff_ && NowMs() - sleepAt_ < kSleepFadeMs + 300;
  bool want = (!asleep_ && (mode_ != Mode::Controller || popup || transAt_) && !ShowingScreen()) || (asleep_ && aod_) ||
              fading || OverlayAnimating();
  if (want == animating_) return;
  animating_ = want;
  if (!want) animLast_ = 0;
  if (host_.setAnimating) host_.setAnimating(want);
}

}  // namespace pad
