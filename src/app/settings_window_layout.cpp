// The PC settings window: header with the category tabs, the sections and
// their cards (one or two columns), the scroll bar.
#include "app/settings_window_internal.h"

#include "app/tray.h"

#include "drc/input.h"
#include "usb/driver_setup.h"

#include <algorithm>
#include <format>

namespace app {

using namespace ui;
using namespace sw;

namespace {
D2D1_COLOR_F DongleColor(DongleState s) {
  switch (s) {
    case DongleState::Ready: return pal::kGreen;
    case DongleState::Starting: return pal::kOrange;
    case DongleState::Error:
    case DongleState::NoDriver: return pal::kRed;
    default: return pal::Rgb(0xa0a0a0);
  }
}
D2D1_COLOR_F PadColor(PadState s) {
  switch (s) {
    case PadState::Connected: return pal::kGreen;
    case PadState::Pairing: return pal::kAccent;
    case PadState::Waiting: return pal::kOrange;
    default: return pal::Rgb(0xa0a0a0);
  }
}
}  // namespace

void SettingsWindow::Layout(Canvas& c) {
  buttons_.clear();
  headButtons_.clear();
  spaceApps_ = ctl_.SpaceApps();
  std::erase_if(spaceApps_, [](const space::AppView& a) { return a.name.empty(); });  // (one still being named)
  const float W = width_;
  c.Background({0, 0, W, kTopH + viewH_ + 4});

  // The sections, scrolled under the header.
  ID2D1RenderTarget* rt = c.rt();
  rt->PushAxisAlignedClip({0, kTopH, W, kTopH + viewH_}, D2D1_ANTIALIAS_MODE_ALIASED);
  rt->SetTransform(D2D1::Matrix3x2F::Translation(0, kTopH - scroll_));
  const bool two = W >= kTwoColumns;
  const float full = W - 2 * kMargin, colW = two ? (full - kGap) / 2 : full;
  static const std::vector<CardKind> kCards[3] = {
      {CardKind::Pad, CardKind::Combo}, {CardKind::Space}, {CardKind::Driver, CardKind::UsbIp, CardKind::Display, CardKind::App}};
  float y = 14;
  for (int i = 0; i < 3; ++i) {
    sectionY_[i] = std::max(0.f, y - 10);
    c.Text(kSections[i], {kMargin + 4, y, W - kMargin, y + 26}, 15, pal::kTextDim, Align::Left, true);
    y += 32;
    float col[2] = {y, y};
    for (CardKind k : kCards[i]) {
      if (!two || k == CardKind::Space) {  // (the apps' previews take the whole width)
        const float top = std::max(col[0], col[1]), h = CardHeight(k, full);
        DrawCard(c, k, {kMargin, top, kMargin + full, top + h});
        col[0] = col[1] = top + h + kGap;
      } else {
        const int j = col[0] <= col[1] ? 0 : 1;
        const float x = kMargin + j * (colW + kGap), h = CardHeight(k, colW);
        DrawCard(c, k, {x, col[j], x + colW, col[j] + h});
        col[j] += h + kGap;
      }
    }
    y = std::max(col[0], col[1]) + 8;
  }
  contentH_ = y + 6;
  for (auto& b : buttons_) DrawButton(c, b, 0);
  rt->SetTransform(D2D1::IdentityMatrix());
  rt->PopAxisAlignedClip();
  // (the content shrank: the scroll follows, next frame)
  if (scroll_ > MaxScroll() || scrollTo_ > MaxScroll()) {
    scroll_ = std::min(scroll_, MaxScroll());
    scrollTo_ = std::min(scrollTo_, MaxScroll());
    InvalidateRect(hwnd_, nullptr, FALSE);
  }
  DrawScrollBar(c);
  DrawHeader(c);
}

void SettingsWindow::DrawHeader(Canvas& c) {
  const AppStatus& s = ctl_.status();
  const float W = width_;
  // Title left, dongle + GamePad status pills right.
  c.VGradient({0, 0, W, kHeadH}, pal::Rgb(0x6e6e6e), pal::Rgb(0x505050));
  c.IconGamepad({20, 16, 72, 48}, pal::Rgb(0xf0f0f0), s.pad == PadState::Connected ? pal::kGreen : pal::Rgb(0x1e1e1e));
  auto pill = [&](float right, const std::wstring& label, const std::wstring& value, D2D1_COLOR_F dot) {
    std::wstring t = label + L" : " + value;
    float w = c.TextWidth(t, 14) + 40;
    D2D1_RECT_F r{right - w, 18, right, 46};
    c.Fill(r, pal::Rgb(0xffffff, 0.16f), 14);
    c.Circle({r.left + 15, 32}, 5, dot);
    c.Text(t, {r.left + 26, r.top, r.right - 8, r.bottom}, 14, pal::kWhite);
    return r.left;
  };
  float x = pill(W - 16, L"GamePad", PadText(s.pad), PadColor(s.pad));
  x = pill(x - 10, L"Clé", DongleText(s.dongle), DongleColor(s.dongle));
  c.Text(L"Wii U GamePad", {86, 0, x - 10, 64}, 24, pal::kWhite, Align::Left, true);

  // The category tabs: the one in view lit; a click scrolls to it.
  c.Fill({0, kHeadH, W, kTopH}, pal::Rgb(0xf7f7f7));
  c.Line({0, kTopH - 0.5f}, {W, kTopH - 0.5f}, pal::Rgb(0xdcdcdc));
  c.Fill({0, kTopH, W, kTopH + 3}, pal::Rgb(0x000000, 0.05f));  // (a soft edge over the content)
  int active = 0;
  for (int i = 0; i < 3; ++i)
    if (sectionY_[i] <= scroll_ + 40) active = i;
  if (MaxScroll() > 0 && scroll_ >= MaxScroll() - 2) active = 2;
  float tx = kMargin;
  for (int i = 0; i < 3; ++i) {
    const float w = c.TextWidth(kSections[i], 15, true) + 36;
    D2D1_RECT_F r{tx, kHeadH + 8, tx + w, kTopH - 8};
    const bool on = i == active, hot = hover_ == kTab0 + i;
    if (on) c.Fill(r, pal::kAccent, (r.bottom - r.top) / 2);
    else if (hot) c.Stroke(r, pal::kAccent, 1.5f, (r.bottom - r.top) / 2);
    c.Text(kSections[i], r, 15, on ? pal::kWhite : pal::kText, Align::Center, true);
    headButtons_.push_back({r, kTab0 + i, kSections[i]});
    tx += w + 8;
  }
  const int zoom = ctl_.settings().windowZoom;
  if (zoom != 100)
    c.Text(std::format(L"Zoom {} % (Ctrl + 0)", zoom), {tx + 10, kHeadH, W - kMargin, kTopH}, 13, pal::kTextDim,
           Align::Right);
}

void SettingsWindow::DrawScrollBar(Canvas& c) {
  if (MaxScroll() <= 0) return;
  const float track = viewH_ - 8, thumbH = std::max(36.f, track * viewH_ / contentH_);
  const float y = kTopH + 4 + (track - thumbH) * scroll_ / MaxScroll();
  c.Fill({width_ - 10, y, width_ - 4, y + thumbH}, pal::Rgb(0x000000, dragging_ ? 0.45f : 0.25f), 3);
}

float SettingsWindow::CardHeight(CardKind k, float w) {
  switch (k) {
    case CardKind::Pad: return 170;
    case CardKind::Combo: return 120;
    case CardKind::Space: return SpaceHeight(w);
    case CardKind::Driver: return 74 + 56 * (float)usb::SupportedChipsets().size();
    case CardKind::UsbIp: return 100;
    case CardKind::Display: return 124;
    case CardKind::App: return ctl_.status().message.empty() ? 130 : 156;
  }
  return 100;
}

void SettingsWindow::DrawCard(Canvas& c, CardKind k, D2D1_RECT_F r) {
  c.Card(r, 14);
  switch (k) {
    case CardKind::Pad: CardPad(c, r); break;
    case CardKind::Combo: CardCombo(c, r); break;
    case CardKind::Space: CardSpace(c, r); break;
    case CardKind::Driver: CardDriver(c, r); break;
    case CardKind::UsbIp: CardUsbIp(c, r); break;
    case CardKind::Display: CardDisplay(c, r); break;
    case CardKind::App: CardApp(c, r); break;
  }
}

void SettingsWindow::CardPad(Canvas& c, D2D1_RECT_F r) {
  const AppStatus& s = ctl_.status();
  const float x0 = r.left + 20, x1 = r.right - 20, y = r.top;
  c.Text(L"GamePad", {x0, y + 12, x1, y + 42}, 19, pal::kText, Align::Left, true);
  if (s.pad == PadState::Pairing) {
    c.Text(L"Sur le GamePad : appuie sur SYNC (au dos), puis touche ces symboles :", {x0, y + 44, x1, y + 70}, 15,
           pal::kTextDim);
    D2D1_RECT_F sym{x0, y + 76, std::min(x0 + 360, x1 - 200), y + 150};
    c.Fill(sym, pal::kAccentSoft, 12);
    c.Text(s.pairingSymbols, sym, 46, pal::kAccentDark, Align::Center, true);
    buttons_.push_back({{x1 - 160, y + 96, x1, y + 136}, kCancelPair, L"Annuler"});
    return;
  }
  std::wstring line1, line2;
  if (s.pad == PadState::Connected) {
    line1 = L"Connecté — " + s.padMac;
    line2 = std::format(L"Signal : {}    Batterie : {}", s.rssi ? std::format(L"{} %", s.signalPct) : L"—",
                        s.charging       ? std::wstring(L"en charge")
                        : s.batteryFull  ? std::wstring(L"chargée (100 %)")
                        : s.batteryPct >= 0
                            ? std::format(L"{} %{}", s.batteryPct,
                                          s.batteryMinutes >= 0
                                              ? std::format(L", environ {} h {:02}", s.batteryMinutes / 60, s.batteryMinutes % 60)
                                              : L"")
                            : std::wstring(L"—"));
  } else {
    line1 = PadText(s.pad);
    line2 = s.pad == PadState::NotPaired ? L"Appaire ton GamePad pour commencer."
            : s.dongle == DongleState::Ready ? L"Allume le GamePad (ou « Allumer ») : il se connecte tout seul."
                                             : L"La clé doit être branchée et prête.";
  }
  c.Text(line1, {x0, y + 48, x1 - 220, y + 80}, 16, pal::kText);
  c.Text(line2, {x0, y + 80, x1 - 220, y + 110}, 15, pal::kTextDim);
  buttons_.push_back({{x1 - 200, y + 56, x1, y + 100}, kPair, L"Appairer un GamePad", s.dongle == DongleState::Ready, true});
  if (s.pad == PadState::Connected)
    buttons_.push_back({{x1 - 200, y + 12, x1, y + 48}, kPadOff, L"Éteindre le GamePad"});
  else
    buttons_.push_back({{x1 - 200, y + 12, x1, y + 48}, kWake, L"Allumer le GamePad", ctl_.CanWakePad()});
  c.Text(L"L'appairage dissocie le GamePad de la Wii U à laquelle il était lié.", {x0, y + 118, x1 - 240, y + 160}, 13,
         pal::kTextDim);
  buttons_.push_back({{x1 - 230, y + 118, x1 - 120, y + 154}, kPreview, L"Aperçu"});
  buttons_.push_back({{x1 - 110, y + 118, x1, y + 154}, kDiag, L"Diagnostics"});
}

void SettingsWindow::CardCombo(Canvas& c, D2D1_RECT_F r) {
  const AppStatus& s = ctl_.status();
  const Settings& st = ctl_.settings();
  const float x0 = r.left + 20, x1 = r.right - 20, y = r.top;
  c.Text(L"Retour au menu du GamePad", {x0, y + 12, x1, y + 42}, 19, pal::kText, Align::Left, true);
  if (ctl_.capturing()) {
    c.Text(L"Regarde le GamePad : maintiens la combinaison voulue puis relâche.", {x0, y + 50, x1 - 180, y + 100}, 15,
           pal::kAccentDark);
    buttons_.push_back({{x1 - 160, y + 58, x1, y + 98}, kCancelCombo, L"Annuler"});
    return;
  }
  // The combination, then Edit and Default; the box takes what is left.
  const float defW = 200, editW = 150;
  const float boxR = std::max(x0 + 120, x1 - defW - editW - 24);
  c.Fill({x0, y + 54, boxR, y + 98}, pal::Rgb(0xf0f0f0), 10);
  c.Text(drc::ButtonsText(st.combo()), {x0, y + 54, boxR, y + 98}, 22, pal::kText, Align::Center, true);
  buttons_.push_back({{boxR + 12, y + 56, boxR + 12 + editW, y + 96}, kEditCombo, L"Modifier", s.pad == PadState::Connected, true});
  buttons_.push_back({{x1 - defW, y + 56, x1, y + 96}, kResetCombo, L"Par défaut (L + ↓ + −)", st.homeCombo != 0});
}

void SettingsWindow::CardDriver(Canvas& c, D2D1_RECT_F r) {
  const float x0 = r.left + 20, x1 = r.right - 20, y = r.top;
  c.Text(L"Pilote de la clé", {x0, y + 12, x1, y + 42}, 19, pal::kText, Align::Left, true);
  c.Text(L"Puces compatibles", {x0, y + 42, x1, y + 64}, 13, pal::kTextDim);
  float ry = y + 66;
  for (auto& chip : usb::SupportedChipsets()) {
    c.Fill({x0, ry, x1, ry + 50}, pal::Rgb(0xf4f4f4), 10);
    const auto ds = (usb::DriverState)driverState_;
    const bool installed = ds == usb::DriverState::Installed;
    std::wstring state = installed                           ? L"✔ Installé"
                         : ds == usb::DriverState::Partial  ? L"Partiel"
                         : ds == usb::DriverState::NoDevice ? L"Clé jamais branchée"
                                                            : L"Non installé";
    const float stateW = c.TextWidth(state, 14) + 8, btnL = x1 - 10 - 92 - 8 - 104;
    c.Text(chip.chip, {x0 + 14, ry + 2, btnL - stateW - 10, ry + 26}, 15, pal::kText, Align::Left, true);
    c.Text(chip.products, {x0 + 14, ry + 24, btnL - stateW - 10, ry + 48}, 12, pal::kTextDim);
    c.Text(state, {btnL - stateW - 8, ry, btnL - 8, ry + 50}, 14, installed ? pal::kGreen : pal::kTextDim, Align::Right);
    buttons_.push_back({{btnL, ry + 8, btnL + 104, ry + 42}, kInstall, installed ? L"Réinstaller" : L"Installer", true, !installed});
    buttons_.push_back({{x1 - 10 - 92, ry + 8, x1 - 10, ry + 42}, kUninstall, L"Désinstaller",
                        installed || ds == usb::DriverState::Partial});
    ry += 56;
  }
}

void SettingsWindow::CardUsbIp(Canvas& c, D2D1_RECT_F r) {
  const AppStatus& s = ctl_.status();
  const float x0 = r.left + 20, x1 = r.right - 20, y = r.top;
  c.Text(L"Manette virtuelle (USB/IP)", {x0, y + 12, x1, y + 42}, 19, pal::kText, Align::Left, true);
  std::wstring u1 = s.usbipInstalled ? L"usbip-win2 " + s.usbipVersion + L" installé"
                                     : L"usbip-win2 n'est pas installé : il est nécessaire au mode manette.";
  const std::wstring kind = ctl_.settings().virtualPad ? L"Manette Xbox 360" : L"Switch Pro Controller";
  std::wstring u2 = !s.vpadError.empty() ? L"Erreur : " + s.vpadError
                    : s.vpadPlugged      ? kind + L" branchée (mode manette actif)"
                                         : kind + L" branchée seulement en mode manette";
  c.Text(u1, {x0, y + 44, x1 - 170, y + 68}, 14, s.usbipInstalled ? pal::kText : pal::kRed);
  c.Text(u2, {x0, y + 68, x1 - 170, y + 94}, 13, pal::kTextDim);
  buttons_.push_back({{x1 - 150, y + 40, x1, y + 76}, kUsbIp, s.usbipInstalled ? L"Réinstaller" : L"Installer", true,
                      !s.usbipInstalled});
}

// Second écran: the virtual display driver it needs, installed on request.
void SettingsWindow::CardDisplay(Canvas& c, D2D1_RECT_F r) {
  const AppStatus& s = ctl_.status();
  const float x0 = r.left + 20, x1 = r.right - 20, y = r.top;
  c.Text(L"Second écran", {x0, y + 12, x1, y + 42}, 19, pal::kText, Align::Left, true);
  const std::wstring u1 = s.vddBusy        ? L"Installation en cours…"
                          : s.vddInstalled ? L"Pilote d'écran virtuel installé"
                                           : L"Le mode Second écran a besoin d'un pilote d'écran virtuel.";
  c.Text(u1, {x0, y + 44, x1 - 170, y + 68}, 14, s.vddInstalled || s.vddBusy ? pal::kText : pal::kRed);
  c.Text(L"Virtual Display Driver (open source, signé). L'écran 854x480 n'existe que pendant le mode.",
         {x0, y + 68, x1 - 170, y + 112}, 13, pal::kTextDim);
  buttons_.push_back({{x1 - 150, y + 40, x1, y + 76}, kVddInstall, s.vddInstalled ? L"Réinstaller" : L"Installer",
                      !s.vddBusy, !s.vddInstalled});
  buttons_.push_back({{x1 - 150, y + 82, x1, y + 114}, kVddUninstall, L"Désinstaller", s.vddInstalled && !s.vddBusy});
}

void SettingsWindow::CardApp(Canvas& c, D2D1_RECT_F r) {
  const AppStatus& s = ctl_.status();
  const Settings& st = ctl_.settings();
  const float x0 = r.left + 20, x1 = r.right - 20, y = r.top;
  c.Text(L"Application", {x0, y + 12, x1, y + 42}, 19, pal::kText, Align::Left, true);
  buttons_.push_back({{x0, y + 50, x1 - 230, y + 80}, kAutostart, L"Lancer avec Windows", true, false, true, st.autostart});
  buttons_.push_back({{x0, y + 86, x1 - 230, y + 116}, kWakeOnStart, L"Allumer le GamePad au démarrage de l'appli", true,
                      false, true, st.wakeOnStart});
  buttons_.push_back({{x1 - 210, y + 48, x1, y + 82}, kToggle, st.enabled ? L"Désactiver la connexion" : L"Activer la connexion",
                      true, !st.enabled});
  // Only operation feedback (install progress, errors) goes there.
  if (!s.message.empty()) c.Text(s.message, {x0, y + 124, x1, y + 150}, 13, pal::kTextDim);
}

void SettingsWindow::DrawButton(Canvas& c, const Button& b0, float dy) {
  Button b = b0;
  b.r.top += dy, b.r.bottom += dy;
  bool hot = b.id == hover_, down = b.id == pressed_;
  if (b.check) {
    D2D1_RECT_F box{b.r.left, (b.r.top + b.r.bottom) / 2 - 11, b.r.left + 22, (b.r.top + b.r.bottom) / 2 + 11};
    c.Fill(box, b.checked ? pal::kAccent : pal::kWhite, 6);
    c.Stroke(box, b.checked ? pal::kAccentDark : (hot ? pal::kAccent : pal::kCardBorder), 1.5f, 6);
    if (b.checked) {
      c.Line({box.left + 5, box.top + 11}, {box.left + 9.5f, box.top + 16}, pal::kWhite, 2.5f);
      c.Line({box.left + 9.5f, box.top + 16}, {box.left + 17, box.top + 6}, pal::kWhite, 2.5f);
    }
    c.Text(b.label, {box.right + 10, b.r.top, b.r.right, b.r.bottom}, 15, pal::kText);
    return;
  }
  float rad = (b.r.bottom - b.r.top) / 2;
  if (!b.enabled) {
    c.Fill(b.r, pal::Rgb(0xeeeeee), rad);
    c.Stroke(b.r, pal::Rgb(0xdddddd), 1, rad);
    c.Text(b.label, b.r, 15, pal::Rgb(0xb4b4b4), Align::Center);
    return;
  }
  if (b.primary) {
    if (!down) c.Shadow(b.r, rad, 3);
    c.VGradient(b.r, down ? pal::kAccentDark : (hot ? pal::Rgb(0x14b4ee) : pal::kAccent),
                down ? pal::kAccentDark : pal::kAccentDark, rad);
    c.Text(b.label, b.r, 15, pal::kWhite, Align::Center, true);
  } else {
    c.Card(b.r, rad, down);
    if (hot) c.Stroke(b.r, pal::kAccent, 2, rad);
    c.Text(b.label, b.r, 15, pal::kText, Align::Center);
  }
}

}  // namespace app
