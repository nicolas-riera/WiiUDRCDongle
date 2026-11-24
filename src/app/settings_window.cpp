#include "app/settings_window.h"

#include "app/tray.h"
#include "drc/input.h"
#include "usb/driver_setup.h"

#include <windowsx.h>

#include <format>

namespace app {

using namespace ui;

namespace {
constexpr float kW = 780, kH = 780;
enum Id {
  kPair = 1, kCancelPair, kEditCombo, kCancelCombo, kResetCombo, kInstall, kUninstall, kAutostart, kSounds, kToggle,
  kPreview, kDiag, kUsbIp, kWake, kWakeOnStart, kPadOff
};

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

SettingsWindow::SettingsWindow(Controller& ctl, const WiiAssets& assets) : ctl_(ctl), assets_(assets) {
  WNDCLASSW wc{};
  wc.lpfnWndProc = WndProc;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.hIcon = Tray::MakeIcon(32, false, false);
  wc.lpszClassName = L"WiiUDRCDongle.Settings";
  RegisterClassW(&wc);
  RefreshDriverState();
}

SettingsWindow::~SettingsWindow() {
  ClearThumbnails();
  if (hwnd_) DestroyWindow(hwnd_);
}

void SettingsWindow::RefreshDriverState() { driverState_ = (int)usb::QueryDriverState(); }

void SettingsWindow::Show() {
  if (!hwnd_) {
    UINT dpi = GetDpiForSystem();
    int w = MulDiv((int)kW, dpi, 96), h = MulDiv((int)kH, dpi, 96);
    RECT r{0, 0, w, h};
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRectExForDpi(&r, style, FALSE, 0, dpi);
    hwnd_ = CreateWindowExW(0, L"WiiUDRCDongle.Settings", L"Wii U GamePad — Paramètres", style, CW_USEDEFAULT,
                            CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, nullptr, nullptr,
                            GetModuleHandleW(nullptr), this);
  }
  RefreshDriverState();
  ShowWindow(hwnd_, IsIconic(hwnd_) ? SW_RESTORE : SW_SHOW);
  SetForegroundWindow(hwnd_);
  InvalidateRect(hwnd_, nullptr, FALSE);
}

void SettingsWindow::Refresh() {
  if (hwnd_ && IsWindowVisible(hwnd_)) InvalidateRect(hwnd_, nullptr, FALSE);
}

LRESULT CALLBACK SettingsWindow::WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (m == WM_NCCREATE) {
    auto* self = (SettingsWindow*)((CREATESTRUCTW*)l)->lpCreateParams;
    self->hwnd_ = h;
    SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)self);
  }
  auto* self = (SettingsWindow*)GetWindowLongPtrW(h, GWLP_USERDATA);
  return self ? self->Handle(m, w, l) : DefWindowProcW(h, m, w, l);
}

LRESULT SettingsWindow::Handle(UINT m, WPARAM w, LPARAM l) {
  switch (m) {
    case WM_CLOSE:
      ShowWindow(hwnd_, SW_HIDE);  // stays in the tray
      rt_.Reset();  // (nothing drawn while hidden; rebuilt when shown)
      ClearThumbnails();  // (previews only while it shows)
      if (ctl_.capturing()) ctl_.CancelComboCapture();
      return 0;
    case WM_DPICHANGED: {
      RECT* r = (RECT*)l;
      SetWindowPos(hwnd_, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER);
      rt_.Reset();
      return 0;
    }
    case WM_SIZE:
      if (rt_) rt_->Resize({LOWORD(l), HIWORD(l)});
      return 0;
    case WM_ERASEBKGND:
      return 1;
    case WM_PAINT: {
      PAINTSTRUCT ps;
      BeginPaint(hwnd_, &ps);
      Paint();
      EndPaint(hwnd_, &ps);
      return 0;
    }
    case WM_MOUSEMOVE: {
      if (!tracking_) {
        TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, hwnd_, 0};
        TrackMouseEvent(&t);
        tracking_ = true;
      }
      int h = HitTest(GET_X_LPARAM(l) * 96.f / dpi_, GET_Y_LPARAM(l) * 96.f / dpi_);
      if (h != hover_) {
        hover_ = h;
        SetCursor(LoadCursorW(nullptr, h >= 0 ? IDC_HAND : IDC_ARROW));
        InvalidateRect(hwnd_, nullptr, FALSE);
      }
      return 0;
    }
    case WM_MOUSELEAVE:
      tracking_ = false;
      hover_ = -1;
      InvalidateRect(hwnd_, nullptr, FALSE);
      return 0;
    case WM_SETCURSOR:
      if (LOWORD(l) == HTCLIENT) {
        SetCursor(LoadCursorW(nullptr, hover_ >= 0 ? IDC_HAND : IDC_ARROW));
        return TRUE;
      }
      break;
    case WM_LBUTTONDOWN:
      pressed_ = HitTest(GET_X_LPARAM(l) * 96.f / dpi_, GET_Y_LPARAM(l) * 96.f / dpi_);
      SetCapture(hwnd_);
      InvalidateRect(hwnd_, nullptr, FALSE);
      return 0;
    case WM_LBUTTONUP: {
      ReleaseCapture();
      int h = HitTest(GET_X_LPARAM(l) * 96.f / dpi_, GET_Y_LPARAM(l) * 96.f / dpi_);
      int p = pressed_;
      pressed_ = -1;
      InvalidateRect(hwnd_, nullptr, FALSE);
      if (p >= 0 && p == h) Click(p);
      return 0;
    }
  }
  return DefWindowProcW(hwnd_, m, w, l);
}

int SettingsWindow::HitTest(float x, float y) const {
  for (auto& b : buttons_)
    if (b.enabled && x >= b.r.left && x < b.r.right && y >= b.r.top && y < b.r.bottom) return b.id;
  return -1;
}

void SettingsWindow::Click(int id) {
  if (id >= 1000) {  // (the Second espace card: an app's Close)
    ctl_.CloseSpaceApp(id - 1000);
    InvalidateRect(hwnd_, nullptr, FALSE);
    return;
  }
  switch (id) {
    case kPair: ctl_.StartPairing(); break;
    case kCancelPair: ctl_.CancelPairing(); break;
    case kEditCombo: ctl_.BeginComboCapture(); break;
    case kCancelCombo: ctl_.CancelComboCapture(); break;
    case kResetCombo: ctl_.ResetCombo(); break;
    case kInstall:
      ctl_.InstallDriver();
      RefreshDriverState();
      break;
    case kUninstall:
      ctl_.UninstallDriver();
      RefreshDriverState();
      break;
    case kAutostart:
      ctl_.settings().autostart = !ctl_.settings().autostart;
      ctl_.settings().Save();
      SetAutostart(ctl_.settings().autostart);
      break;
    case kSounds: ctl_.SetSounds(!ctl_.settings().sounds); break;
    case kToggle: ctl_.SetEnabled(!ctl_.settings().enabled); break;
    case kUsbIp: ctl_.InstallUsbIp(); break;
    case kWake: ctl_.WakePad(); break;
    case kPadOff: ctl_.TurnPadOff(); break;
    case kWakeOnStart: ctl_.SetWakeOnStart(!ctl_.settings().wakeOnStart); break;
    case kPreview:
      if (!preview_) preview_ = std::make_unique<PreviewWindow>(ctl_);
      preview_->Show();
      return;
    case kDiag:
      if (!diag_) diag_ = std::make_unique<DiagWindow>(ctl_);
      diag_->Show();
      return;
  }
  InvalidateRect(hwnd_, nullptr, FALSE);
}

void SettingsWindow::Paint() {
  if (!rt_) {
    RECT rc;
    GetClientRect(hwnd_, &rc);
    dpi_ = (float)GetDpiForWindow(hwnd_);
    auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE, D2D1::PixelFormat(), dpi_, dpi_);
    D2D()->CreateHwndRenderTarget(props, D2D1::HwndRenderTargetProperties(hwnd_, {(UINT32)rc.right, (UINT32)rc.bottom}),
                                  rt_.GetAddressOf());
    if (!rt_) return;
  }
  rt_->BeginDraw();
  Canvas c(rt_.Get());
  Layout(c);
  if (rt_->EndDraw() == D2DERR_RECREATE_TARGET) rt_.Reset();
  UpdateThumbnails();
  FitHeight();
}

void SettingsWindow::DrawButton(Canvas& c, const Button& b) {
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

void SettingsWindow::Layout(Canvas& c) {
  const AppStatus& s = ctl_.status();
  const Settings& st = ctl_.settings();
  buttons_.clear();
  c.Background({0, 0, kW, 4000});  // (the height follows the content)

  // Header: title left, dongle + GamePad status pills right.
  c.VGradient({0, 0, kW, 64}, pal::Rgb(0x6e6e6e), pal::Rgb(0x505050));
  c.IconGamepad({20, 16, 72, 48}, pal::Rgb(0xf0f0f0), s.pad == PadState::Connected ? pal::kGreen : pal::Rgb(0x1e1e1e));
  c.Text(L"Wii U GamePad", {86, 0, 400, 64}, 24, pal::kWhite, Align::Left, true);
  auto pill = [&](float right, const std::wstring& label, const std::wstring& value, D2D1_COLOR_F dot) {
    std::wstring t = label + L" : " + value;
    float w = c.TextWidth(t, 14) + 40;
    D2D1_RECT_F r{right - w, 18, right, 46};
    c.Fill(r, pal::Rgb(0xffffff, 0.16f), 14);
    c.Circle({r.left + 15, 32}, 5, dot);
    c.Text(t, {r.left + 26, r.top, r.right - 8, r.bottom}, 14, pal::kWhite);
    return r.left;
  };
  float x = pill(kW - 16, L"GamePad", PadText(s.pad), PadColor(s.pad));
  pill(x - 10, L"Clé", DongleText(s.dongle), DongleColor(s.dongle));

  float y = 82;
  // ---- GamePad / pairing
  D2D1_RECT_F card{20, y, kW - 20, y + 170};
  c.Card(card, 14);
  c.Text(L"GamePad", {40, y + 12, 400, y + 42}, 19, pal::kText, Align::Left, true);
  if (s.pad == PadState::Pairing) {
    c.Text(L"Sur le GamePad : appuie sur SYNC (au dos), puis touche ces symboles :", {40, y + 44, kW - 40, y + 70}, 15,
           pal::kTextDim);
    c.Fill({40, y + 76, 400, y + 150}, pal::kAccentSoft, 12);
    c.Text(s.pairingSymbols, {40, y + 76, 400, y + 150}, 46, pal::kAccentDark, Align::Center, true);
    buttons_.push_back({{kW - 200, y + 96, kW - 40, y + 136}, kCancelPair, L"Annuler"});
  } else {
    std::wstring line1, line2;
    if (s.pad == PadState::Connected) {
      line1 = L"Connecté — " + s.padMac;
      line2 = std::format(L"Signal : {}    Batterie : {}", s.rssi ? std::format(L"{} %", s.signalPct) : L"—",
                          s.charging ? std::wstring(L"en charge")
                          : s.batteryFull ? std::wstring(L"chargée (100 %)")
                          : s.batteryPct >= 0 ? std::format(L"{} %{}", s.batteryPct,
                                                            s.batteryMinutes >= 0 ? std::format(L", environ {} h {:02}", s.batteryMinutes / 60, s.batteryMinutes % 60) : L"")
                                              : std::wstring(L"—"));
    } else {
      line1 = PadText(s.pad);
      line2 = s.pad == PadState::NotPaired ? L"Appaire ton GamePad pour commencer."
              : s.dongle == DongleState::Ready ? L"Allume le GamePad (ou « Allumer ») : il se connecte tout seul."
                                               : L"La clé doit être branchée et prête.";
    }
    c.Text(line1, {40, y + 48, kW - 260, y + 80}, 16, pal::kText);
    c.Text(line2, {40, y + 80, kW - 260, y + 110}, 15, pal::kTextDim);
    buttons_.push_back({{kW - 240, y + 56, kW - 40, y + 100}, kPair, L"Appairer un GamePad",
                        s.dongle == DongleState::Ready, true});
    if (s.pad == PadState::Connected)
      buttons_.push_back({{kW - 240, y + 12, kW - 40, y + 48}, kPadOff, L"Éteindre le GamePad"});
    else
      buttons_.push_back({{kW - 240, y + 12, kW - 40, y + 48}, kWake, L"Allumer le GamePad", ctl_.CanWakePad()});
    c.Text(L"L'appairage dissocie le GamePad de la Wii U à laquelle il était lié.", {40, y + 124, kW - 290, y + 156},
           13, pal::kTextDim);
    buttons_.push_back({{kW - 270, y + 118, kW - 160, y + 154}, kPreview, L"Aperçu"});
    buttons_.push_back({{kW - 150, y + 118, kW - 40, y + 154}, kDiag, L"Diagnostics"});
  }
  y += 186;

  // ---- Home combination
  card = {20, y, kW - 20, y + 120};
  c.Card(card, 14);
  c.Text(L"Retour au menu du GamePad", {40, y + 12, 500, y + 42}, 19, pal::kText, Align::Left, true);
  if (ctl_.capturing()) {
    c.Text(L"Regarde le GamePad : maintiens la combinaison voulue puis relâche.", {40, y + 50, kW - 240, y + 100}, 15,
           pal::kAccentDark);
    buttons_.push_back({{kW - 200, y + 58, kW - 40, y + 98}, kCancelCombo, L"Annuler"});
  } else {
    c.Fill({40, y + 54, 330, y + 98}, pal::Rgb(0xf0f0f0), 10);
    c.Text(drc::ButtonsText(st.combo()), {40, y + 54, 330, y + 98}, 22, pal::kText, Align::Center, true);
    buttons_.push_back({{350, y + 56, 530, y + 96}, kEditCombo, L"Modifier", s.pad == PadState::Connected, true});
    buttons_.push_back({{546, y + 56, kW - 40, y + 96}, kResetCombo, L"Par défaut (L + ↓ + −)",
                        st.homeCombo != 0});
  }
  y += 136;

  // ---- Driver
  card = {20, y, kW - 20, y + 130};
  c.Card(card, 14);
  c.Text(L"Pilote de la clé", {40, y + 12, 400, y + 42}, 19, pal::kText, Align::Left, true);
  c.Text(L"Puces compatibles", {40, y + 42, 400, y + 64}, 13, pal::kTextDim);
  float ry = y + 66;
  for (auto& chip : usb::SupportedChipsets()) {
    c.Fill({40, ry, kW - 40, ry + 50}, pal::Rgb(0xf4f4f4), 10);
    c.Text(chip.chip, {54, ry + 2, 360, ry + 26}, 15, pal::kText, Align::Left, true);
    c.Text(chip.products, {54, ry + 24, 420, ry + 48}, 12, pal::kTextDim);
    auto ds = (usb::DriverState)driverState_;
    std::wstring state = ds == usb::DriverState::Installed  ? L"✔ Installé"
                         : ds == usb::DriverState::Partial  ? L"Partiel"
                         : ds == usb::DriverState::NoDevice ? L"Clé jamais branchée"
                                                            : L"Non installé";
    c.Text(state, {380, ry, 500, ry + 50}, 14,
           ds == usb::DriverState::Installed ? pal::kGreen : pal::kTextDim, Align::Right);
    bool installed = ds == usb::DriverState::Installed;
    buttons_.push_back({{508, ry + 8, 612, ry + 42}, kInstall, installed ? L"Réinstaller" : L"Installer", true, !installed});
    buttons_.push_back({{620, ry + 8, kW - 50, ry + 42}, kUninstall, L"Désinstaller",
                        ds == usb::DriverState::Installed || ds == usb::DriverState::Partial});
    ry += 56;
  }
  y += 146;

  // ---- Virtual controller (USB/IP)
  card = {20, y, kW - 20, y + 96};
  c.Card(card, 14);
  c.Text(L"Manette virtuelle (USB/IP)", {40, y + 12, 500, y + 42}, 19, pal::kText, Align::Left, true);
  std::wstring u1 = s.usbipInstalled ? L"usbip-win2 " + s.usbipVersion + L" installé"
                                     : L"usbip-win2 n'est pas installé : il est nécessaire au mode manette.";
  std::wstring u2 = !s.vpadError.empty() ? L"Erreur : " + s.vpadError
                    : s.vpadPlugged      ? L"Switch Pro Controller branchée (mode manette actif)"
                                         : L"Switch Pro Controller branchée seulement en mode manette";
  c.Text(u1, {40, y + 42, kW - 240, y + 66}, 14, s.usbipInstalled ? pal::kText : pal::kRed);
  c.Text(u2, {40, y + 66, kW - 240, y + 88}, 13, pal::kTextDim);
  buttons_.push_back({{kW - 200, y + 34, kW - 40, y + 70}, kUsbIp, s.usbipInstalled ? L"Réinstaller" : L"Installer",
                      true, !s.usbipInstalled});
  y += 112;

  // ---- Second espace (the pad's apps, live previews)
  y = LayoutSpace(c, y);

  // ---- Options + footer
  buttons_.push_back({{30, y, 300, y + 30}, kAutostart, L"Lancer avec Windows", true, false, true, st.autostart});
  buttons_.push_back({{kW - 250, y - 2, kW - 30, y + 32}, kToggle,
                      st.enabled ? L"Désactiver la connexion" : L"Activer la connexion", true, !st.enabled});
  y += 36;
  buttons_.push_back({{30, y, 420, y + 30}, kWakeOnStart, L"Allumer le GamePad au démarrage de l'appli", true, false, true,
                      st.wakeOnStart});
  y += 38;
  // Only operation feedback (install progress, errors) goes there.
  if (!s.message.empty()) c.Text(s.message, {30, y, kW - 30, y + 24}, 13, pal::kTextDim);
  contentH_ = y + 30;

  for (auto& b : buttons_) DrawButton(c, b);
}

}  // namespace app
