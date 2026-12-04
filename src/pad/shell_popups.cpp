// Popups: power menu, confirmations, toasts, screen capture.
#include "pad/shell_internal.h"

namespace pad {

void Shell::ShowPowerMenu() {
  if (capture_ || (asleep_ && pcLocked_)) return;
  if (asleep_) {
    EndSleep();
    barShown_ = true, barFrom_ = 0, barChangeAt_ = 0;
  }
  lastActivity_ = NowMs();
  confirm_.reset();
  graph_ = false;
  winPick_ = 0;
  stickTest_ = 0;
  stickTestShown = false;
  cal_ = {};
  if (!powerMenu_) powerReturnFocus_ = focus_, PopupOpened(), powerAt_ = popupAt_;
  powerMenu_ = true;
  focus_ = kPwrPadOff;
  host_.sound(Sfx::Popup);
  ApplyBacklight();
  Render();
}

void Shell::Notify(const std::wstring& s) { Toast(s); }

void Shell::ApplyBacklight() {
  // Asleep: 3 for the always-on display; without it the picture fades to
  // black at the current level, then the LCD is turned off by command. The
  // controller mode keeps the backlight at its minimum (screen "off"),
  // except under a popup or while the status bar shows after waking.
  bool popup = capture_ || powerMenu_ || confirm_;
  if (asleep_ && !popup) {
    if (aod_) {
      // Into the always-on display the backlight steps down to 3 one level
      // at a time with the blur-out (5, 4, 3), not at once. (DrawAod calls
      // this every frame meanwhile; a level is sent only when it changes.)
      constexpr int kDimMs = 1800;
      const int64_t t = NowMs() - sleepAt_;
      int level = 3;
      if (t >= 0 && t < kDimMs) level = (int)std::lround(aodFrom_ + (3 - aodFrom_) * (t / (float)kDimMs));
      if (level != aodLevel_) {
        aodLevel_ = level;
        host_.setBacklight(level);
      }
    }
    return;
  }
  aodLevel_ = 0;
  bool fading = transPending_ || transAt_;  // (the screen fades into the controller mode first)
  backlightNow_ = mode_ == Mode::Controller && !popup && !wakeBarUntil_ && !zoomAt_ && !fading ? 1 : brightness_;
  host_.setBacklight(backlightNow_);
}

void Shell::EndSleep() {
  asleep_ = false;
  sleeping = false;
  if (displayOff_) {
    displayOff_ = false;
    if (host_.setDisplay) host_.setDisplay(true);
  }
  if (host_.sleepChanged) host_.sleepChanged(false);
}

bool Shell::WakeScreen() {
  if (!asleep_) return false;
  if (pcLocked_) return true;  // (the input is swallowed: only unlocking wakes it)
  Snapshot(snap_);  // the clock fades out into the screen
  transAt_ = displayOff_ || !aod_ ? 0 : NowMs();  // (from black: nothing to fade from)
  transPending_ = false;
  lastActivity_ = NowMs();
  // The status bar is there at once; in a mode without it (controller,
  // duplicated screen, a Second espace app) it stays 3 s, then slides away.
  barShown_ = true, barFrom_ = 0, barChangeAt_ = 0;
  wakeBarUntil_ = Barless() ? NowMs() + kWakeBarMs : 0;
  EndSleep();
  ApplyBacklight();
  coveredScreen_ = coveredScreen_ || (mode_ == Mode::Duplicate && dupStreaming_) || ScreenStreaming();
  Render();
  return true;
}

void Shell::VideoShowing() {
  if (!connected_ || asleep_ || !Barless()) return;
  barShown_ = true, barFrom_ = 0, barChangeAt_ = 0;  // (in the first picture shown)
  wakeBarUntil_ = NowMs() + kWakeBarMs;
  ApplyBacklight();  // (the controller mode's dimmed backlight comes up meanwhile)
  Render();
}

void Shell::PopupOpened() { popupAt_ = NowMs(); }

// Popup card: scales up from 94 % (or slides up: the power menu, from its
// button) and fades in; the dim behind fades too.
void Shell::PushPopupAnim(D2D1_RECT_F card, float* dimAlpha, bool slide, int64_t at) {
  float a = EaseOut((NowMs() - (at < 0 ? popupAt_ : at)) / (float)kPopupMs);
  if (dimAlpha) *dimAlpha *= a;
  float k = 0.94f + 0.06f * a;
  D2D1_POINT_2F ctr{(card.left + card.right) / 2, (card.top + card.bottom) / 2};
  rt_->SetTransform(slide ? D2D1::Matrix3x2F::Translation(0, (1 - a) * 36) : D2D1::Matrix3x2F::Scale(k, k, ctr));
  rt_->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                       D2D1::IdentityMatrix(), a),
                 nullptr);
}

void Shell::PopPopupAnim() {
  rt_->PopLayer();
  rt_->SetTransform(D2D1::IdentityMatrix());
}

void Shell::Dim(Canvas& c, float alpha) {
  if (!layerOnly_) c.Fill({0, 0, kW, kH}, pal::Rgb(0x000000, alpha));
}

// The popups about to close are drawn once, alone (no dim, no status bar),
// into a layer that fades out over the live screen (Draw).
void Shell::BeginPopupClose(bool topOnly) {
  if (!Popup() || !rt_ || !connected_) return;
  topOnly = topOnly && powerMenu_ && (confirm_ || graph_ || stickTest_ || winPick_);
  ComPtr<ID2D1BitmapRenderTarget> brt;
  if (FAILED(rt_->CreateCompatibleRenderTarget(brt.GetAddressOf()))) return;
  brt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
  ComPtr<ID2D1RenderTarget> main = rt_;
  rt_ = brt;
  auto cur = std::make_tuple(curTarget_, curTargetRadius_, curSeen_);
  int64_t opened = popupAt_, powerOpened = powerAt_;
  popupAt_ = powerAt_ = 0;  // (fully open)
  layerOnly_ = true;
  brt->BeginDraw();
  brt->Clear(D2D1::ColorF(0, 0));
  {
    Canvas c(brt.Get());
    if (graph_) DrawBatteryGraph(c);
    if (winPick_) DrawWindowPicker(c);
    if (stickTest_) DrawStickTest(c);
    if (powerMenu_ && !topOnly) DrawPowerMenu(c);
    if (confirm_) DrawConfirm(c);
    if (capture_) DrawCapture(c);
  }
  bool ok = SUCCEEDED(brt->EndDraw());
  layerOnly_ = false;
  popupAt_ = opened, powerAt_ = powerOpened;
  std::tie(curTarget_, curTargetRadius_, curSeen_) = cur;
  rt_ = main;
  popOut_.Reset();
  if (ok && SUCCEEDED(brt->GetBitmap(popOut_.GetAddressOf()))) {
    popOutAt_ = NowMs();
    popOutSlide_ = powerMenu_ && !confirm_;
    popOutDim_ = topOnly ? 0.45f : 0.f;
  }
  transPending_ = false;
}

void Shell::Toast(const std::wstring& s) {
  toastAt_ = NowMs();
  toast_ = s;
  // (long enough to be read: a long message stays longer)
  toastUntil_ = NowMs() + 2000 + 45 * (int64_t)std::max<size_t>(0, s.size() > 40 ? s.size() - 40 : 0);
  Render();
}

void Shell::ShowCapture(bool on) {
  if (on && !capture_) host_.sound(Sfx::Popup), PopupOpened();
  if (!on && capture_) BeginPopupClose();
  capture_ = on;
  captureHeld_ = 0;
  ApplyBacklight();
  Render();
}

void Shell::SetCaptureHeld(uint32_t held) {
  if (held == captureHeld_) return;
  captureHeld_ = held;
  Render();
}

void Shell::DrawPowerMenu(Canvas& c) {
  D2D1_RECT_F card = PowerCard();
  // Under a confirmation it stays as it is (its dim too); the confirmation
  // dims it a little more.
  Dim(c, 0.45f * EaseOut((NowMs() - powerAt_) / (float)kPopupMs));
  DrawStatusBar(c);  // not dimmed
  if (!confirm_) PushPopupAnim(card, nullptr, true, powerAt_);
  Glass(c, card, 18, false, 0.94f);
  c.Text(L"GamePad", {card.left + 20, card.top + 10, card.right - 20, card.top + 36}, 13, pal::kTextDim, Align::Left, true);
  float sep = PowerRow(2).top - 30;
  c.Line({card.left + 16, sep}, {card.right - 16, sep}, pal::kCardBorder);
  c.Text(status_.pcName.empty() ? std::wstring(L"PC") : status_.pcName, {card.left + 20, sep + 4, card.right - 20, sep + 28},
         13, pal::kTextDim, Align::Left, true);
  static const wchar_t* kLabel[] = {L"Éteindre le GamePad", L"Mettre en veille", L"Éteindre",
                                    L"Redémarrer", L"Mettre en veille", L"Veille prolongée"};
  for (int i = 0; i < 6; ++i) {
    Item it{PowerRow(i), kPwrIds[i]};
    if (!confirm_) DrawFocus(c, it, 10);
    if (it.id == pressed_) c.Fill(it.r, pal::Rgb(0x000000, 0.08f), 10);
    c.Text(kLabel[i], {it.r.left + 14, it.r.top, it.r.right - 10, it.r.bottom}, 17, pal::kText);
  }
  if (!confirm_) PopPopupAnim();
}

void Shell::DrawConfirm(Canvas& c) {
  // (Wider with three buttons: 3 x 176 + 2 x 10 would overflow the 520 px card.)
  const float side = confirm_->alt.empty() ? 167.f : 120.f;
  D2D1_RECT_F card{side, 130, kW - side, 340};
  Dim(c, 0.45f * EaseOut((NowMs() - popupAt_) / (float)kPopupMs));
  DrawStatusBar(c);  // not dimmed
  PushPopupAnim(card, nullptr);
  Glass(c, card, 20, false, 0.95f);
  c.Text(confirm_->title, {card.left + 20, 146, card.right - 20, 184}, 21, pal::kText, Align::Center, true);
  c.Text(confirm_->text, {card.left + 28, 188, card.right - 28, 254}, 15, pal::kTextDim, Align::Center);
  for (auto& it : Items()) {
    DrawFocus(c, it, 26);
    GlossButton(c, it.r, 23, it.id == pressed_);
    bool yes = it.id == kConfirmYes;
    const std::wstring& label = yes ? confirm_->yes : it.id == kConfirmAlt ? confirm_->alt : std::wstring(L"Annuler");
    c.Text(label, it.r, it.id == kConfirmAlt ? 15.f : 17.f, yes ? pal::kRed : pal::kText, Align::Center, yes);
  }
  PopPopupAnim();
}

void Shell::DrawCapture(Canvas& c) {
  D2D1_RECT_F card{110, 110, kW - 110, 370};
  Dim(c, 0.5f * EaseOut((NowMs() - popupAt_) / (float)kPopupMs));
  PushPopupAnim(card, nullptr);
  Glass(c, card, 20, false, 0.96f);
  c.Text(L"Nouvelle combinaison", {card.left, 130, card.right, 170}, 24, pal::kText, Align::Center, true);
  c.Text(L"Maintiens les boutons voulus, puis relâche-les.\nIls ne seront pas envoyés à la manette virtuelle.",
         {card.left + 20, 175, card.right - 20, 235}, 15, pal::kTextDim, Align::Center);
  D2D1_RECT_F keys{card.left + 40, 250, card.right - 40, 320};
  c.Fill(keys, pal::kAccentSoft, 14);
  c.Text(captureHeld_ ? drc::ButtonsText(captureHeld_) : L"…", keys, 26, pal::kAccentDark, Align::Center, true);
  PopPopupAnim();
}

// ------------------------------------------------------------------ Second espace
// The app list, as the Wii U Menu: pages of 5 x 3 tiles (Start menu programs
// and folders), arrows and a swipe between pages, Big Picture in the top
// right corner, the apps on the pad along the bottom (show, close). An app
// started from it fills the pad; the home menu's panel resumes it, opens the
// list again, or quits the mode (its apps closed, after a confirmation).

}  // namespace pad
