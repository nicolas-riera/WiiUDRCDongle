#include "app/monitor_windows.h"

#include "app/tray.h"
#include "video/convert.h"
#include "video/h264_encoder.h"

#include <algorithm>
#include <format>

namespace app {

using namespace ui;

namespace {
constexpr UINT_PTR kTimer = 1;

template <class T>
LRESULT Dispatch(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (m == WM_NCCREATE) {
    auto* self = (T*)((CREATESTRUCTW*)l)->lpCreateParams;
    SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)self);
  }
  auto* self = (T*)GetWindowLongPtrW(h, GWLP_USERDATA);
  return self ? self->Handle(m, w, l) : DefWindowProcW(h, m, w, l);
}

void Register(const wchar_t* cls, WNDPROC proc) {
  WNDCLASSW wc{};
  wc.lpfnWndProc = proc;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.hIcon = Tray::MakeIcon(32, false, false);
  wc.lpszClassName = cls;
  RegisterClassW(&wc);
}

HWND Create(const wchar_t* cls, const wchar_t* title, int w, int h, DWORD style, void* self) {
  UINT dpi = GetDpiForSystem();
  RECT r{0, 0, MulDiv(w, dpi, 96), MulDiv(h, dpi, 96)};
  AdjustWindowRectExForDpi(&r, style, FALSE, 0, dpi);
  return CreateWindowExW(0, cls, title, style, CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top,
                         nullptr, nullptr, GetModuleHandleW(nullptr), self);
}

bool MakeTarget(HWND hwnd, ComPtr<ID2D1HwndRenderTarget>& rt, float* dpiOut = nullptr) {
  if (rt) return true;
  RECT rc;
  GetClientRect(hwnd, &rc);
  float dpi = (float)GetDpiForWindow(hwnd);
  if (dpiOut) *dpiOut = dpi;
  auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE, D2D1::PixelFormat(), dpi, dpi);
  D2D()->CreateHwndRenderTarget(props, D2D1::HwndRenderTargetProperties(hwnd, {(UINT32)rc.right, (UINT32)rc.bottom}),
                                rt.GetAddressOf());
  return rt != nullptr;
}

std::wstring Rate(double bytesPerS) {
  double kbit = bytesPerS * 8 / 1000;
  return kbit >= 1000 ? std::format(L"{:.2f} Mbit/s", kbit / 1000) : std::format(L"{:.0f} kbit/s", kbit);
}

std::wstring Size(uint64_t bytes) {
  if (bytes >= 1ull << 30) return std::format(L"{:.2f} Go", bytes / double(1ull << 30));
  if (bytes >= 1ull << 20) return std::format(L"{:.1f} Mo", bytes / double(1ull << 20));
  return std::format(L"{:.1f} Ko", bytes / 1024.0);
}
}  // namespace

// ================================================================== preview

PreviewWindow::PreviewWindow(Controller& ctl) : ctl_(ctl) {
  Register(L"WiiUDRCDongle.Preview", WndProc);
}

PreviewWindow::~PreviewWindow() {
  if (hwnd_) DestroyWindow(hwnd_);
}

LRESULT CALLBACK PreviewWindow::WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (m == WM_NCCREATE) ((PreviewWindow*)((CREATESTRUCTW*)l)->lpCreateParams)->hwnd_ = h;
  return Dispatch<PreviewWindow>(h, m, w, l);
}

void PreviewWindow::Show() {
  if (!hwnd_)
    Create(L"WiiUDRCDongle.Preview", L"Wii U GamePad — Aperçu", video::kWidth, video::kHeight,
           WS_OVERLAPPEDWINDOW, this);
  ShowWindow(hwnd_, IsIconic(hwnd_) ? SW_RESTORE : SW_SHOW);
  SetForegroundWindow(hwnd_);
  seq_ = 0;  // force a refresh
  SetTimer(hwnd_, kTimer, 16, nullptr);
}

LRESULT PreviewWindow::Handle(UINT m, WPARAM w, LPARAM l) {
  switch (m) {
    case WM_CLOSE:  // hidden: nothing kept (rebuilt when shown again)
      KillTimer(hwnd_, kTimer);
      ShowWindow(hwnd_, SW_HIDE);
      rt_.Reset();
      bitmap_.Reset();
      std::vector<uint8_t>().swap(i420_);
      std::vector<uint8_t>().swap(bgra_);
      fresh_ = false;
      return 0;
    case WM_TIMER:
      if (ctl_.LastFrame(i420_, seq_)) {
        video::I420ToBgra(i420_.data(), bgra_);
        fresh_ = true;
        InvalidateRect(hwnd_, nullptr, FALSE);
      }
      return 0;
    case WM_SIZING: {  // keep the GamePad's aspect ratio
      RECT* r = (RECT*)l;
      RECT frame{0, 0, 0, 0};
      AdjustWindowRectExForDpi(&frame, WS_OVERLAPPEDWINDOW, FALSE, 0, GetDpiForWindow(hwnd_));
      int fw = frame.right - frame.left, fh = frame.bottom - frame.top;
      int cw = r->right - r->left - fw, ch = r->bottom - r->top - fh;
      if (w == WMSZ_TOP || w == WMSZ_BOTTOM) cw = ch * video::kWidth / video::kHeight;
      else ch = cw * video::kHeight / video::kWidth;
      if (w == WMSZ_TOP || w == WMSZ_TOPLEFT || w == WMSZ_TOPRIGHT) r->top = r->bottom - ch - fh;
      else r->bottom = r->top + ch + fh;
      if (w == WMSZ_LEFT || w == WMSZ_TOPLEFT || w == WMSZ_BOTTOMLEFT) r->left = r->right - cw - fw;
      else r->right = r->left + cw + fw;
      return TRUE;
    }
    case WM_DPICHANGED: {
      RECT* r = (RECT*)l;
      SetWindowPos(hwnd_, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER);
      rt_.Reset();
      bitmap_.Reset();
      fresh_ = !bgra_.empty();
      return 0;
    }
    case WM_SIZE:
      if (rt_) rt_->Resize({LOWORD(l), HIWORD(l)});
      InvalidateRect(hwnd_, nullptr, FALSE);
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
  }
  return DefWindowProcW(hwnd_, m, w, l);
}

void PreviewWindow::Paint() {
  if (!MakeTarget(hwnd_, rt_)) return;
  if (!bitmap_) {
    auto bp = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
    rt_->CreateBitmap({(UINT32)video::kWidth, (UINT32)video::kHeight}, bp, bitmap_.GetAddressOf());
  }
  if (fresh_ && bitmap_) {
    bitmap_->CopyFromMemory(nullptr, bgra_.data(), video::kWidth * 4);
    fresh_ = false;
  }
  rt_->BeginDraw();
  Canvas c(rt_.Get(), true);
  c.Clear(pal::kBlack);
  auto sz = rt_->GetSize();
  if (bgra_.empty() || !bitmap_) {
    c.Text(L"Aucune image pour l'instant : le GamePad n'est pas connecté.", {0, 0, sz.width, sz.height}, 15,
           pal::Rgb(0xa0a0a0), Align::Center);
  } else {
    float s = std::min(sz.width / video::kWidth, sz.height / video::kHeight);
    float w = video::kWidth * s, h = video::kHeight * s;
    D2D1_RECT_F r{(sz.width - w) / 2, (sz.height - h) / 2, (sz.width + w) / 2, (sz.height + h) / 2};
    rt_->DrawBitmap(bitmap_.Get(), r, 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
  }
  if (rt_->EndDraw() == D2DERR_RECREATE_TARGET) {
    rt_.Reset();
    bitmap_.Reset();
    fresh_ = !bgra_.empty();
  }
}

// ============================================================== diagnostics

DiagWindow::DiagWindow(Controller& ctl) : ctl_(ctl) { Register(L"WiiUDRCDongle.Diag", WndProc); }

DiagWindow::~DiagWindow() {
  if (hwnd_) DestroyWindow(hwnd_);
}

LRESULT CALLBACK DiagWindow::WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
  if (m == WM_NCCREATE) ((DiagWindow*)((CREATESTRUCTW*)l)->lpCreateParams)->hwnd_ = h;
  return Dispatch<DiagWindow>(h, m, w, l);
}

void DiagWindow::Show() {
  if (!hwnd_)
    Create(L"WiiUDRCDongle.Diag", L"Wii U GamePad — Diagnostics", 720, 700,
           WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, this);
  ShowWindow(hwnd_, IsIconic(hwnd_) ? SW_RESTORE : SW_SHOW);
  SetForegroundWindow(hwnd_);
  prev_ = cur_ = ctl_.Diag(true);
  SetTimer(hwnd_, kTimer, 1000, nullptr);
  InvalidateRect(hwnd_, nullptr, FALSE);
}

LRESULT DiagWindow::Handle(UINT m, WPARAM w, LPARAM l) {
  switch (m) {
    case WM_CLOSE:
      KillTimer(hwnd_, kTimer);
      ShowWindow(hwnd_, SW_HIDE);
      rt_.Reset();  // (rebuilt when shown again)
      return 0;
    case WM_TIMER:
      prev_ = cur_;
      cur_ = ctl_.Diag(true);
      InvalidateRect(hwnd_, nullptr, FALSE);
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
  }
  return DefWindowProcW(hwnd_, m, w, l);
}

void DiagWindow::Paint() {
  if (!MakeTarget(hwnd_, rt_, &dpi_)) return;
  rt_->BeginDraw();
  Canvas c(rt_.Get(), true);
  auto sz = rt_->GetSize();
  c.Background({0, 0, sz.width, sz.height});
  const DiagSnapshot& d = cur_;
  const DiagSnapshot& p = prev_;
  double dt = std::max<uint64_t>(1, d.tickMs - p.tickMs) / 1000.0;
  auto per = [&](uint64_t a, uint64_t b) { return a >= b ? (a - b) / dt : 0.0; };

  float y = 14;
  auto section = [&](const std::wstring& title, int rows) {
    D2D1_RECT_F card{14, y, sz.width - 14, y + 40 + rows * 24.f};
    c.Card(card, 12);
    c.Text(title, {30, y + 6, sz.width - 30, y + 34}, 16, pal::kText, Align::Left, true);
    y += 38;
  };
  auto row = [&](const std::wstring& k, const std::wstring& v) {
    c.Text(k, {30, y, 230, y + 24}, 14, pal::kTextDim);
    c.Text(v, {230, y, sz.width - 30, y + 24}, 14, pal::kText);
    y += 24;
  };
  auto end = [&] { y += 12; };

  section(L"Clé Wi-Fi", 5);
  if (!d.dongleOpen) {
    row(L"État", L"clé absente ou pas prête");
    y += 4 * 24;
  } else {
    row(L"Modèle", L"UGREEN AX900 (AIC8800D80)");
    row(L"Firmware", d.firmware);
    row(L"Adresse MAC", d.mac);
    row(L"Point d'accès", std::format(L"canal {} ({} MHz){}", d.channel, 5000 + 5 * d.channel,
                                      d.has5g ? L"" : L", 5 GHz absent"));
    row(L"Débit USB", std::format(L"émission {} · réception {}", Rate(per(d.usbTx, p.usbTx)), Rate(per(d.usbRx, p.usbRx))));
  }
  end();

  section(L"GamePad", 4);
  if (!d.padConnected) {
    row(L"État", L"non connecté");
    y += 3 * 24;
  } else {
    row(L"Adresse MAC", d.padMac);
    row(L"Signal", d.rssi ? std::format(L"{} dBm", d.rssi) : L"—");
    row(L"Débit radio", d.rate.empty() ? L"—" : std::format(L"{} (réussite {} %)", d.rate, d.rateSuccess));
    row(L"Batterie (brut)", std::format(L"niveau {}, lecture {}, alimentation 0x{:02x}", d.batteryLevel, d.batteryRaw, d.power));
  }
  end();

  section(L"Flux vidéo", 5);
  row(L"Images", std::format(L"{:.1f} envoyées/s · {:.1f} encodées/s", per(d.vSent, p.vSent), per(d.vEncoded, p.vEncoded)));
  row(L"Débit", Rate(per(d.vBytes, p.vBytes)));
  row(L"Dernière image", std::format(L"{:.1f} Ko, encodée en {:.1f} ms", d.lastFrameBytes / 1024.0, d.lastEncodeUs / 1000.0));
  row(L"Images complètes (IDR)", std::format(L"{:.1f} demandées/s · {:.1f} envoyées/s · {:.1f} ignorées/s",
                                              per(d.idrRequests, p.idrRequests), per(d.vIdrs, p.vIdrs),
                                              per(d.vIdrsDropped, p.vIdrsDropped)));
  row(L"Total envoyé", Size(d.vBytes));
  end();

  section(L"Audio et radio", 4);
  row(L"Paquets audio", std::format(L"{:.0f}/s (horloge PC {:+} ppm)", per(d.audioPackets, p.audioPackets), d.clockPpm));
  uint64_t n = d.txCount - p.txCount;
  row(L"Délai d'émission", n ? std::format(L"{:.2f} ms en moyenne ({} paquets mesurés)", (d.txSumUs - p.txSumUs) / 1000.0 / n, n)
                             : std::wstring(L"—"));
  row(L"Délai maximal", std::format(L"{:.1f} ms depuis le démarrage", d.txMaxUs / 1000.0));
  row(L"Sans accusé de réception", std::format(L"{} sur la dernière seconde", d.txNotAcked - p.txNotAcked));
  end();

  if (rt_->EndDraw() == D2DERR_RECREATE_TARGET) rt_.Reset();
}

}  // namespace app
