// Settings screen.
#include "pad/shell_internal.h"

namespace pad {

void Shell::DrawSettings(Canvas& c) {
  DrawTitle(c, L"Paramètres", {30, 46, kW - 30, 90}, 26, pal::kText);
  rt_->PushAxisAlignedClip({0, kListTop - 6, kW, kListBottom + 4}, D2D1_ANTIALIAS_MODE_ALIASED);
  auto row = [&](int i) {
    float y = kListTop + i * kRowPitch - scroll_;
    D2D1_RECT_F r{20, y, kListRight, y + kRowH};
    Glass(c, r, 16);
    return r;
  };
  D2D1_RECT_F r = row(0);
  c.Text(L"Luminosité de l'écran", {44, r.top, 400, r.bottom}, 19, pal::kText);
  r = row(1);
  c.Text(L"Sons de l'interface", {44, r.top, 400, r.bottom}, 19, pal::kText);
  r = row(2);
  c.Text(L"Barre de capteurs", {44, r.top + 8, 400, r.top + 38}, 19, pal::kText);
  c.Text(L"Émetteur infrarouge en haut du GamePad", {44, r.top + 38, 400, r.top + 62}, 13, pal::kTextDim);
  r = row(3);
  c.Text(L"Écran de veille", {44, r.top + 8, 420, r.top + 38}, 19, pal::kText);
  c.Text(L"Heure, date et batterie quand le GamePad est en veille", {44, r.top + 38, 520, r.top + 62}, 13, pal::kTextDim);
  r = row(4);
  c.Text(L"Veille automatique", {44, r.top + 8, 330, r.top + 38}, 19, pal::kText);
  c.Text(L"Dans le menu, sans mode ouvert", {44, r.top + 38, 330, r.top + 62}, 13, pal::kTextDim);
  r = row(5);
  c.Text(L"Extinction automatique", {44, r.top + 8, 330, r.top + 38}, 19, pal::kText);
  c.Text(L"Sur batterie, sans utilisation", {44, r.top + 38, 330, r.top + 62}, 13, pal::kTextDim);
  r = row(6);
  c.Text(L"Au démarrage", {44, r.top + 8, 330, r.top + 38}, 19, pal::kText);
  c.Text(L"Écran affiché à la connexion", {44, r.top + 38, 330, r.top + 62}, 13, pal::kTextDim);
  r = row(7);
  c.Text(L"Batterie", {44, r.top + 8, 300, r.top + 38}, 19, pal::kText);
  std::wstring learn = graphInfo_.fullMinutes >= 0
                           ? L"Autonomie complète : environ " + Dur(graphInfo_.fullMinutes)
                           : L"Apprentissage de l'autonomie en cours";
  c.Text(learn, {44, r.top + 38, 360, r.top + 62}, 13, pal::kTextDim);
  r = row(8);
  c.Text(L"Joysticks", {44, r.top + 8, 300, r.top + 38}, 19, pal::kText);
  c.Text(L"Tester et étalonner", {44, r.top + 38, 300, r.top + 62}, 13, pal::kTextDim);
  r = row(9);
  c.Text(L"Manette virtuelle", {44, r.top + 8, 330, r.top + 38}, 19, pal::kText);
  c.Text(L"Ce que les jeux du PC voient", {44, r.top + 38, 330, r.top + 62}, 13, pal::kTextDim);

  auto toggle = [&](const Item& it, bool on) {
    DrawFocus(c, it, 22);
    float rad = (it.r.bottom - it.r.top) / 2;
    // The knob slides and the colour cross-fades when it flips.
    auto at = toggleAt_.find(it.id);
    float k = at == toggleAt_.end() ? 1.f : EaseOut((NowMs() - at->second) / 180.f);
    float p = on ? k : 1 - k;  // 0 = off, 1 = on
    c.Fill(it.r, pal::Rgb(0xd2d2d2), rad);
    if (p > 0) c.Fill(it.r, pal::Rgb(0x00a6e0, p), rad);
    float kx = it.r.left + rad + (it.r.right - it.r.left - 2 * rad) * p;
    c.Shadow({kx - rad + 4, it.r.top + 4, kx + rad - 4, it.r.bottom - 4}, rad - 4, 2);
    c.Circle({kx, (it.r.top + it.r.bottom) / 2}, rad - 4, pal::kWhite);
    c.Text(on ? L"Oui" : L"Non", {it.r.left - 70, it.r.top, it.r.left - 12, it.r.bottom}, 17, pal::kTextDim, Align::Right);
  };
  static const wchar_t* kStartNames[] = {L"Menu", L"Manette", L"Duplication", L"2e écran", L"2e espace"};
  for (auto& it : SettingsItems()) {
    if (it.id >= kBright1 && it.id < kBright1 + 5) {
      int level = it.id - kBright1 + 1;
      bool on = level <= brightness_;
      DrawFocus(c, it, 14);
      if (on) {
        c.VGradient(it.r, pal::Rgb(0x3cc8f4), pal::Rgb(0x0092d2), 10);
        c.Stroke(it.r, pal::kAccentDark, 1, 10);
      } else {
        GlossButton(c, it.r, 10, it.id == pressed_);
      }
      c.Text(std::to_wstring(level), it.r, 22, on ? pal::kWhite : pal::kTextDim, Align::Center, true);
    } else if (it.id == kSounds) {
      toggle(it, sounds_);
    } else if (it.id == kSensorBar) {
      toggle(it, sensorBar_);
    } else if (it.id == kAod) {
      toggle(it, aod_);
    } else if ((it.id >= kSleep0 && it.id < kSleep0 + 5) || (it.id >= kOff0 && it.id < kOff0 + 5)) {
      bool off = it.id >= kOff0;
      int min = off ? kOffChoices[it.id - kOff0] : kSleepChoices[it.id - kSleep0];
      bool sel = min == (off ? autoOffMin_ : autoSleepMin_);
      DrawFocus(c, it, 14);
      if (sel) {
        c.VGradient(it.r, pal::Rgb(0x3cc8f4), pal::Rgb(0x0092d2), 10);
        c.Stroke(it.r, pal::kAccentDark, 1, 10);
      } else {
        GlossButton(c, it.r, 10, it.id == pressed_);
      }
      c.Text(ChoiceName(min), it.r, 14, sel ? pal::kWhite : pal::kText, Align::Center, sel);
    } else if (it.id >= kStart0 && it.id < kStart0 + 5) {
      int m = it.id - kStart0;
      bool sel = m == (int)startMode_, avail = m == 0 || available_[m];
      DrawFocus(c, it, 14);
      if (sel) {
        c.VGradient(it.r, pal::Rgb(0x3cc8f4), pal::Rgb(0x0092d2), 10);
        c.Stroke(it.r, pal::kAccentDark, 1, 10);
      } else if (avail) {
        GlossButton(c, it.r, 10, it.id == pressed_);
      } else {
        c.Fill(it.r, pal::Rgb(0xffffff, 0.45f), 10);
        c.Stroke(it.r, pal::Rgb(0xc8ccd0, 0.6f), 1, 10);
      }
      c.Text(kStartNames[m], it.r, 14, sel ? pal::kWhite : avail ? pal::kText : pal::Rgb(0xbbbbbb), Align::Center, sel);
    } else if (it.id == kBattGraph || it.id == kBattReset) {
      DrawFocus(c, it, 26);
      GlossButton(c, it.r, 24, it.id == pressed_);
      c.Text(it.id == kBattGraph ? L"Courbe" : L"Réinitialiser", it.r, 17, pal::kText, Align::Center);
    } else if (it.id == kVpadPro || it.id == kVpadX360) {
      const bool sel = (it.id == kVpadX360) == (vpadKind_ != 0);
      DrawFocus(c, it, 14);
      if (sel) {
        c.VGradient(it.r, pal::Rgb(0x3cc8f4), pal::Rgb(0x0092d2), 10);
        c.Stroke(it.r, pal::kAccentDark, 1, 10);
      } else {
        GlossButton(c, it.r, 10, it.id == pressed_);
      }
      c.Text(it.id == kVpadPro ? L"Switch Pro" : L"Xbox 360", it.r, 16, sel ? pal::kWhite : pal::kText, Align::Center,
             sel);
    } else if (it.id == kStickTestL || it.id == kStickTestR) {
      DrawFocus(c, it, 26);
      GlossButton(c, it.r, 24, it.id == pressed_);
      c.Text(it.id == kStickTestL ? L"Gauche" : L"Droit", it.r, 17, pal::kText, Align::Center);
    }
  }
  rt_->PopAxisAlignedClip();
  // The cursor stays inside the list while it scrolls.
  if (curSeen_ && focus_ != kBack) {
    curTarget_.top = std::max(curTarget_.top, kListTop - 5);
    curTarget_.bottom = std::min(curTarget_.bottom, kListBottom + 5);
    if (curTarget_.bottom - curTarget_.top < 12) curSeen_ = false;
  }
  DrawScrollbar(c);

  for (auto& it : BaseItems()) {
    if (it.id != kBack) continue;
    DrawFocus(c, it, 32);
    GlossButton(c, it.r, 28, it.id == pressed_);
    c.Text(L"Ⓑ Retour", it.r, 19, pal::kText, Align::Center);
  }
}

// Wii U style scrollbar: white pill track with a glossy grip, arrows above
// and below (touch: arrows step a row, the grip drags).
void Shell::DrawScrollbar(Canvas& c) {
  const D2D1_RECT_F& t = kBarTrack;
  const float cx = (t.left + t.right) / 2;
  auto arrow = [&](float y, bool up) {
    ComPtr<ID2D1PathGeometry> g;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(D2D()->CreatePathGeometry(g.GetAddressOf())) || FAILED(g->Open(sink.GetAddressOf()))) return;
    float d = up ? -1.f : 1.f;
    sink->BeginFigure({cx - 8, y - 4 * d}, D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLine({cx + 8, y - 4 * d});
    sink->AddLine({cx, y + 6 * d});
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    sink->Close();
    ComPtr<ID2D1SolidColorBrush> b;
    rt_->CreateSolidColorBrush(pal::Rgb(0x8a9096), b.GetAddressOf());
    rt_->FillGeometry(g.Get(), b.Get());
  };
  arrow(kListTop + 10, true);
  arrow(kListBottom - 10, false);
  c.Fill(t, pal::Rgb(0xffffff, 0.78f), 10);
  c.Stroke(t, pal::Rgb(0x9ca2a8, 0.8f), 1, 10);
  float track = t.bottom - t.top, view = kListBottom - kListTop;
  float grip = std::max(34.f, track * view / (view + kMaxScroll));
  float pos = std::clamp(scroll_ / kMaxScroll, 0.f, 1.f), y = t.top + pos * (track - grip);
  // Rubber band: the grip shrinks past the ends.
  float over = scroll_ < 0 ? -scroll_ : scroll_ > kMaxScroll ? scroll_ - kMaxScroll : 0;
  float gh = std::max(18.f, grip - over * 0.5f);
  if (scroll_ > kMaxScroll) y = t.bottom - gh;
  D2D1_RECT_F g{t.left + 2, y + 2, t.right - 2, y + gh - 2};
  GlossButton(c, g, 7, barDrag_);
  float my = (g.top + g.bottom) / 2;
  for (int i = -1; i <= 1; ++i) c.Line({cx - 4, my + i * 4.f}, {cx + 4, my + i * 4.f}, pal::Rgb(0x9aa0a6), 1.2f);
}

}  // namespace pad
