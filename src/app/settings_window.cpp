// The PC settings window: the window itself, input, scrolling, zoom.
#include "app/settings_window_internal.h"

#include "app/tray.h"
#include "usb/driver_setup.h"

#include <windowsx.h>

#include <algorithm>
#include <cmath>

namespace app {

using namespace ui;
using namespace sw;

namespace {
constexpr UINT_PTR kScrollTimer = 1;
constexpr float kWheelStep = 90;  // layout units per wheel notch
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
    // The base width, as tall as the screen allows (up to 860).
    UINT dpi = GetDpiForSystem();
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    const float zoom = ctl_.settings().windowZoom / 100.f;
    int w = (int)(kBaseW * zoom * dpi / 96);
    int h = std::min((int)(860 * zoom * dpi / 96), (int)((work.bottom - work.top) * 0.9));
    RECT r{0, 0, w, h};
    DWORD style = WS_OVERLAPPEDWINDOW;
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

// Physical pixels per layout unit: the DPI, the zoom, and below the base
// width a scale-down (to 80 %) before the layout itself narrows.
float SettingsWindow::Scale() const {
  RECT rc{};
  if (hwnd_) GetClientRect(hwnd_, &rc);
  const float zoom = ctl_.settings().windowZoom / 100.f, px = dpi_ / 96.f * zoom;
  const float fit = rc.right > 0 ? std::clamp(rc.right / px / kBaseW, kMinScale, 1.f) : 1.f;
  return px * fit;
}

D2D1_POINT_2F SettingsWindow::ToLayout(LPARAM l) const {
  const float s = Scale();
  return {GET_X_LPARAM(l) / s, GET_Y_LPARAM(l) / s};
}

void SettingsWindow::ScrollTo(float y, bool animate) {
  scrollTo_ = std::clamp(y, 0.f, MaxScroll());
  if (!animate) scroll_ = scrollTo_;
  else SetTimer(hwnd_, kScrollTimer, 15, nullptr);
  InvalidateRect(hwnd_, nullptr, FALSE);
}

void SettingsWindow::SetZoom(int percent) {
  percent = std::clamp(percent, 70, 160);
  if (percent == ctl_.settings().windowZoom) return;
  ctl_.settings().windowZoom = percent;
  ctl_.settings().Save();
  rt_.Reset();  // (its DPI)
  InvalidateRect(hwnd_, nullptr, FALSE);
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
    case WM_GETMINMAXINFO: {
      auto* mm = (MINMAXINFO*)l;
      const float px = (hwnd_ ? GetDpiForWindow(hwnd_) : GetDpiForSystem()) / 96.f * ctl_.settings().windowZoom / 100.f;
      mm->ptMinTrackSize = {(LONG)(kMinW * kMinScale * px) + 16, (LONG)(360 * px)};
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
    case WM_TIMER:
      if (w == kScrollTimer) {
        scroll_ += (scrollTo_ - scroll_) * 0.3f;
        if (std::abs(scrollTo_ - scroll_) < 0.5f) {
          scroll_ = scrollTo_;
          KillTimer(hwnd_, kScrollTimer);
        }
        InvalidateRect(hwnd_, nullptr, FALSE);
      }
      return 0;
    case WM_MOUSEWHEEL: {
      const float notches = GET_WHEEL_DELTA_WPARAM(w) / (float)WHEEL_DELTA;
      if (GET_KEYSTATE_WPARAM(w) & MK_CONTROL) SetZoom(ctl_.settings().windowZoom + (int)std::lround(notches * 10));
      else ScrollTo(scrollTo_ - notches * kWheelStep, true);
      return 0;
    }
    case WM_KEYDOWN: {
      const bool ctrl = GetKeyState(VK_CONTROL) < 0;
      if (ctrl && (w == '0' || w == VK_NUMPAD0)) SetZoom(100);
      else if (ctrl && (w == VK_OEM_PLUS || w == VK_ADD)) SetZoom(ctl_.settings().windowZoom + 10);
      else if (ctrl && (w == VK_OEM_MINUS || w == VK_SUBTRACT)) SetZoom(ctl_.settings().windowZoom - 10);
      else if (w == VK_NEXT || w == VK_SPACE) ScrollTo(scrollTo_ + viewH_ * 0.85f, true);
      else if (w == VK_PRIOR) ScrollTo(scrollTo_ - viewH_ * 0.85f, true);
      else if (w == VK_DOWN) ScrollTo(scrollTo_ + 60, true);
      else if (w == VK_UP) ScrollTo(scrollTo_ - 60, true);
      else if (w == VK_HOME) ScrollTo(0, true);
      else if (w == VK_END) ScrollTo(MaxScroll(), true);
      return 0;
    }
    case WM_MOUSEMOVE: {
      if (!tracking_) {
        TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, hwnd_, 0};
        TrackMouseEvent(&t);
        tracking_ = true;
      }
      const auto p = ToLayout(l);
      if (dragging_) {  // the scroll bar's thumb: the content follows, proportionally
        const float track = viewH_ - 8;
        ScrollTo(dragScroll_ + (p.y - dragFrom_) * contentH_ / std::max(1.f, track), false);
        return 0;
      }
      int h = HitTest(p.x, p.y);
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
    case WM_LBUTTONDOWN: {
      SetFocus(hwnd_);
      const auto p = ToLayout(l);
      // The scroll bar (its strip on the right of the scrolled part).
      if (MaxScroll() > 0 && p.x >= width_ - 14 && p.y >= kTopH) {
        const float track = viewH_ - 8, thumbH = std::max(36.f, track * viewH_ / contentH_);
        const float thumbY = kTopH + 4 + (track - thumbH) * scroll_ / MaxScroll();
        if (p.y < thumbY || p.y > thumbY + thumbH)  // on the track: jump there
          ScrollTo((p.y - kTopH - 4 - thumbH / 2) / std::max(1.f, track - thumbH) * MaxScroll(), false);
        dragging_ = true;
        dragFrom_ = p.y;
        dragScroll_ = scroll_;
        KillTimer(hwnd_, kScrollTimer);
        scrollTo_ = scroll_;
        SetCapture(hwnd_);
        return 0;
      }
      pressed_ = HitTest(p.x, p.y);
      SetCapture(hwnd_);
      InvalidateRect(hwnd_, nullptr, FALSE);
      return 0;
    }
    case WM_LBUTTONUP: {
      ReleaseCapture();
      if (dragging_) {
        dragging_ = false;
        return 0;
      }
      const auto p = ToLayout(l);
      int h = HitTest(p.x, p.y);
      int pr = pressed_;
      pressed_ = -1;
      InvalidateRect(hwnd_, nullptr, FALSE);
      if (pr >= 0 && pr == h) Click(pr);
      return 0;
    }
  }
  return DefWindowProcW(hwnd_, m, w, l);
}

int SettingsWindow::HitTest(float x, float y) const {
  auto in = [&](const Button& b, float dy) {
    return b.enabled && x >= b.r.left && x < b.r.right && y >= b.r.top + dy && y < b.r.bottom + dy;
  };
  for (auto& b : headButtons_)
    if (in(b, 0)) return b.id;
  if (y < kTopH) return -1;  // (content under the header is hidden)
  for (auto& b : buttons_)
    if (in(b, kTopH - scroll_)) return b.id;
  return -1;
}

void SettingsWindow::Click(int id) {
  if (id >= kTab0 && id < kTab0 + 3) {
    ScrollTo(sectionY_[id - kTab0], true);
    return;
  }
  if (id >= kForceSpaceBase) {
    ctl_.ForceCloseSpaceApp(id - kForceSpaceBase);
    InvalidateRect(hwnd_, nullptr, FALSE);
    return;
  }
  if (id >= kCloseSpaceBase) {  // (the Second espace card: an app's Close)
    ctl_.CloseSpaceApp(id - kCloseSpaceBase);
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
    case kVddInstall: ctl_.InstallVdd(true); break;
    case kVddUninstall: ctl_.InstallVdd(false); break;
    case kWake: ctl_.WakePad(); break;
    case kPadOff: ctl_.TurnPadOff(); break;
    case kWakeOnStart: ctl_.SetWakeOnStart(!ctl_.settings().wakeOnStart); break;
    case kCloseAllSpace:
      for (const auto& a : spaceApps_) ctl_.CloseSpaceApp(a.id);
      break;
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
  dpi_ = (float)GetDpiForWindow(hwnd_);
  RECT rc;
  GetClientRect(hwnd_, &rc);
  if (!rt_) {
    auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE, D2D1::PixelFormat(), 96, 96);
    D2D()->CreateHwndRenderTarget(props, D2D1::HwndRenderTargetProperties(hwnd_, {(UINT32)rc.right, (UINT32)rc.bottom}),
                                  rt_.GetAddressOf());
    if (!rt_) return;
  }
  // Drawn in layout units: the target's DPI carries the scale.
  const float s = Scale();
  rt_->SetDpi(96 * s, 96 * s);
  width_ = rc.right / s;
  viewH_ = std::max(1.f, rc.bottom / s - kTopH);
  rt_->BeginDraw();
  Canvas c(rt_.Get(), true);
  Layout(c);
  if (rt_->EndDraw() == D2DERR_RECREATE_TARGET) rt_.Reset();
  UpdateThumbnails();
}

}  // namespace app
