// Settings window: the Second espace card (the pad's apps, live previews).
#include "app/settings_window.h"

#include <algorithm>

namespace app {

using namespace ui;

namespace {
constexpr float kW = 780;
constexpr int kCloseBase = 1000;  // button ids: kCloseBase + app id
constexpr float kTileW = 160, kThumbH = 90, kTileGap = 20;
constexpr int kPerRow = 4;
}  // namespace

float SettingsWindow::LayoutSpace(Canvas& c, float y) {
  std::vector<space::AppView> apps = ctl_.SpaceApps();
  // (one still being named: next refresh)
  std::erase_if(apps, [](const space::AppView& a) { return a.name.empty(); });
  const int rows = apps.empty() ? 0 : ((int)apps.size() + kPerRow - 1) / kPerRow;
  const float tileH = kThumbH + 6 + 22 + 6 + 30;
  const float h = apps.empty() ? 84 : 56 + rows * (tileH + 14);
  D2D1_RECT_F card{20, y, kW - 20, y + h};
  c.Card(card, 14);
  c.Text(L"Second espace", {40, y + 12, 400, y + 42}, 19, pal::kText, Align::Left, true);
  std::map<int, Thumb> wanted;
  if (apps.empty()) {
    c.Text(L"Aucune appli ouverte sur le GamePad.", {40, y + 44, kW - 40, y + 70}, 15, pal::kTextDim);
  } else {
    c.Text(apps.size() == 1 ? L"1 appli ouverte sur le GamePad" : std::to_wstring(apps.size()) + L" applis ouvertes sur le GamePad",
           {200, y + 12, kW - 40, y + 42}, 14, pal::kTextDim, Align::Right);
    for (size_t i = 0; i < apps.size(); ++i) {
      const auto& a = apps[i];
      const float tx = 40 + (float)(i % kPerRow) * (kTileW + kTileGap);
      const float ty = y + 52 + (float)(i / kPerRow) * (tileH + 14);
      D2D1_RECT_F thumb{tx, ty, tx + kTileW, ty + kThumbH};
      c.Fill(thumb, pal::Rgb(0x1e1e1e), 8);  // (behind the preview: its bars, or no window yet)
      if (!a.hwnd) c.Text(L"Chargement…", thumb, 13, pal::Rgb(0xb4b4b4), Align::Center);
      else wanted[a.id] = {a.hwnd, nullptr, thumb};
      c.Text(a.name, {tx, ty + kThumbH + 6, tx + kTileW, ty + kThumbH + 28}, 14, pal::kText, Align::Center);
      buttons_.push_back({{tx + 20, ty + kThumbH + 34, tx + kTileW - 20, ty + kThumbH + 64}, kCloseBase + a.id, L"Fermer"});
    }
  }
  // Previews: kept for windows still there, new ones registered, the others dropped.
  for (auto it = thumbs_.begin(); it != thumbs_.end();) {
    auto w = wanted.find(it->first);
    if (w == wanted.end() || w->second.src != it->second.src) {
      if (it->second.id) DwmUnregisterThumbnail(it->second.id);
      it = thumbs_.erase(it);
    } else {
      it->second.r = w->second.r;
      ++it;
    }
  }
  for (auto& [id, t] : wanted)
    if (!thumbs_.count(id) && SUCCEEDED(DwmRegisterThumbnail(hwnd_, t.src, &t.id))) thumbs_[id] = t;
  return y + h + 16;
}

// Where DWM draws each preview (physical pixels), the window's shape kept.
void SettingsWindow::UpdateThumbnails() {
  const float s = dpi_ / 96.f;
  for (auto& [id, t] : thumbs_) {
    SIZE src{};
    if (FAILED(DwmQueryThumbnailSourceSize(t.id, &src)) || src.cx <= 0 || src.cy <= 0) continue;
    const float bw = t.r.right - t.r.left, bh = t.r.bottom - t.r.top;
    const float k = std::min(bw / src.cx, bh / src.cy);
    const float w = src.cx * k, h = src.cy * k;
    const float x = t.r.left + (bw - w) / 2, y = t.r.top + (bh - h) / 2;
    DWM_THUMBNAIL_PROPERTIES p{};
    p.dwFlags = DWM_TNP_RECTDESTINATION | DWM_TNP_VISIBLE | DWM_TNP_SOURCECLIENTAREAONLY | DWM_TNP_OPACITY;
    p.rcDestination = {(LONG)(x * s), (LONG)(y * s), (LONG)((x + w) * s), (LONG)((y + h) * s)};
    p.fVisible = TRUE;
    p.fSourceClientAreaOnly = TRUE;
    p.opacity = 255;
    DwmUpdateThumbnailProperties(t.id, &p);
  }
}

void SettingsWindow::ClearThumbnails() {
  for (auto& [id, t] : thumbs_)
    if (t.id) DwmUnregisterThumbnail(t.id);
  thumbs_.clear();
}

// The client area follows the content's height (the Second espace card
// grows with the apps); the window keeps its place.
void SettingsWindow::FitHeight() {
  RECT rc;
  GetClientRect(hwnd_, &rc);
  const int want = (int)(contentH_ * dpi_ / 96.f + 0.5f);
  if (rc.bottom == want) return;
  RECT wr{0, 0, rc.right, want};
  const DWORD style = (DWORD)GetWindowLongW(hwnd_, GWL_STYLE);
  AdjustWindowRectExForDpi(&wr, style, FALSE, 0, (UINT)dpi_);
  SetWindowPos(hwnd_, nullptr, 0, 0, wr.right - wr.left, wr.bottom - wr.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
}

}  // namespace app
