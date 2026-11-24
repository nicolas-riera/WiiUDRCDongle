#include "app/tray.h"

#include "ui/gfx.h"

#include <format>

namespace app {

namespace {
constexpr UINT kTrayId = 1;
}

std::wstring DongleText(DongleState s) {
  switch (s) {
    case DongleState::Disabled: return L"Désactivée";
    case DongleState::Absent: return L"Non branchée";
    case DongleState::NoDriver: return L"Pilote non installé";
    case DongleState::Starting: return L"Démarrage…";
    case DongleState::Ready: return L"Prête";
    case DongleState::Error: return L"Erreur";
  }
  return L"";
}

std::wstring PadText(PadState s) {
  switch (s) {
    case PadState::Off: return L"Hors ligne";
    case PadState::NotPaired: return L"Aucun GamePad appairé";
    case PadState::Waiting: return L"Non connecté";
    case PadState::Pairing: return L"Appairage en cours";
    case PadState::Connected: return L"Connecté";
  }
  return L"";
}

Tray::Tray(HWND owner, UINT callbackMsg) {
  nid_.cbSize = sizeof(nid_);
  nid_.hWnd = owner;
  nid_.uID = kTrayId;
  nid_.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE | NIF_SHOWTIP;
  nid_.uCallbackMessage = callbackMsg;
  nid_.uVersion = NOTIFYICON_VERSION_4;
}

Tray::~Tray() {
  if (added_) Shell_NotifyIconW(NIM_DELETE, &nid_);
  if (icon_) DestroyIcon(icon_);
}

HICON Tray::MakeIcon(int size, bool connected, bool off) {
  if (size < 16) size = 16;
  BITMAPINFO bi{};
  bi.bmiHeader = {sizeof(BITMAPINFOHEADER), size, -size, 1, 32, BI_RGB};
  void* bits = nullptr;
  HDC dc = CreateCompatibleDC(nullptr);
  HBITMAP color = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
  HGDIOBJ old = SelectObject(dc, color);
  memset(bits, 0, (size_t)size * size * 4);

  ui::ComPtr<ID2D1DCRenderTarget> rt;
  auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                                            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
                                            96, 96);
  if (SUCCEEDED(ui::D2D()->CreateDCRenderTarget(&props, rt.GetAddressOf()))) {
    RECT rc{0, 0, size, size};
    rt->BindDC(dc, &rc);
    rt->BeginDraw();
    rt->Clear({0, 0, 0, 0});
    ui::Canvas c(rt.Get(), true);
    float s = (float)size;
    D2D1_COLOR_F body = off ? ui::pal::Rgb(0x8c8c8c) : ui::pal::Rgb(0xf0f0f0);
    D2D1_COLOR_F screen = connected ? ui::pal::Rgb(0x3cd23c) : ui::pal::Rgb(0x141414);
    // Outline for contrast on light and dark taskbars.
    D2D1_RECT_F b{0.5f, s * 0.2f, s - 0.5f, s * 0.8f};
    c.Fill(b, ui::pal::Rgb(0x282828), s * 0.2f);
    D2D1_RECT_F inner{b.left + 1, b.top + 1, b.right - 1, b.bottom - 1};
    c.Fill(inner, body, s * 0.18f);
    c.Fill({s * 0.28f, s * 0.29f, s * 0.72f, s * 0.71f}, screen, s * 0.04f);
    c.Circle({s * 0.14f, s * 0.42f}, s * 0.06f, ui::pal::Rgb(0x505050));
    c.Circle({s * 0.86f, s * 0.42f}, s * 0.06f, ui::pal::Rgb(0x505050));
    rt->EndDraw();
  }
  SelectObject(dc, old);
  DeleteDC(dc);
  HBITMAP mask = CreateBitmap(size, size, 1, 1, nullptr);
  ICONINFO ii{TRUE, 0, 0, mask, color};
  HICON icon = CreateIconIndirect(&ii);
  DeleteObject(mask);
  DeleteObject(color);
  return icon;
}

void Tray::Update(const AppStatus& s, bool enabled) {
  bool connected = s.pad == PadState::Connected;
  int state = (connected ? 1 : 0) | (enabled ? 0 : 2);
  if (state != iconState_) {
    if (icon_) DestroyIcon(icon_);
    icon_ = MakeIcon(GetSystemMetrics(SM_CXSMICON), connected, !enabled);
    iconState_ = state;
  }
  nid_.hIcon = icon_;
  std::wstring tip;
  if (!enabled) tip = L"Wii U GamePad — désactivé";
  else if (connected) {
    tip = L"Wii U GamePad — connecté";
    if (s.rssi) tip += std::format(L"\nSignal : {} % ({} dBm)", s.signalPct, s.rssi);
    tip += L"\nMAC : " + s.padMac;
    if (s.charging) tip += L"\nBatterie : en charge";
    else if (s.batteryFull) tip += L"\nBatterie : chargée";
    else if (s.batteryPct >= 0) tip += std::format(L"\nBatterie : {} %", s.batteryPct);
  } else if (s.dongle != DongleState::Ready) {
    tip = L"Wii U GamePad — pas connecté\nClé : " + DongleText(s.dongle);
  } else {
    tip = L"Wii U GamePad — " + PadText(s.pad);
  }
  wcsncpy_s(nid_.szTip, tip.c_str(), _TRUNCATE);
  if (!added_) {
    added_ = Shell_NotifyIconW(NIM_ADD, &nid_) != FALSE;
    if (added_) Shell_NotifyIconW(NIM_SETVERSION, &nid_);
  } else {
    Shell_NotifyIconW(NIM_MODIFY, &nid_);
  }
}

void Tray::Recreate() {
  added_ = false;
  iconState_ = -1;
}

Tray::Command Tray::ShowMenu(bool enabled, bool padOn, bool canWake) {
  HMENU m = CreatePopupMenu();
  AppendMenuW(m, MF_STRING, kCmdSettings, L"Paramètres");
  if (padOn)
    AppendMenuW(m, MF_STRING, kCmdPadOff, L"Éteindre le GamePad");
  else
    AppendMenuW(m, MF_STRING | (canWake ? 0 : MF_GRAYED), kCmdWake, L"Allumer le GamePad");
  AppendMenuW(m, MF_STRING, kCmdToggle, enabled ? L"Désactiver la connexion" : L"Activer la connexion");
  AppendMenuW(m, MF_STRING, kCmdEmulator, L"Émulateur de GamePad");
  AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(m, MF_STRING, kCmdQuit, L"Quitter");
  SetMenuDefaultItem(m, kCmdSettings, FALSE);
  POINT p;
  GetCursorPos(&p);
  SetForegroundWindow(nid_.hWnd);
  UINT cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, p.x, p.y, 0, nid_.hWnd, nullptr);
  PostMessageW(nid_.hWnd, WM_NULL, 0, 0);
  DestroyMenu(m);
  return (Command)cmd;
}

}  // namespace app
