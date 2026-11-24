// Settings window: the Second espace card (the pad's apps, live previews,
// Close each, Close all).
#include "app/settings_window_internal.h"

#include <algorithm>

namespace app {

using namespace ui;
using namespace sw;

namespace {
constexpr float kTileW = 160, kThumbH = 90, kTileGap = 20;
constexpr float kTileH = kThumbH + 6 + 22 + 6 + 30;

int PerRow(float w) { return std::max(1, (int)((w - 40 + kTileGap) / (kTileW + kTileGap))); }
}  // namespace

float SettingsWindow::SpaceHeight(float w) {
  if (spaceApps_.empty()) return 84;
  const int rows = ((int)spaceApps_.size() + PerRow(w) - 1) / PerRow(w);
  return 56 + rows * (kTileH + 14);
}

void SettingsWindow::CardSpace(Canvas& c, D2D1_RECT_F r) {
  const auto& apps = spaceApps_;
  const float x0 = r.left + 20, x1 = r.right - 20, y = r.top;
  c.Text(L"Second espace", {x0, y + 12, x1, y + 42}, 19, pal::kText, Align::Left, true);
  std::map<int, Thumb> wanted;
  if (apps.empty()) {
    c.Text(L"Aucune appli ouverte sur le GamePad.", {x0, y + 44, x1, y + 70}, 15, pal::kTextDim);
  } else {
    // Several: Close all, on the title's row.
    float countR = x1;
    if (apps.size() >= 2) {
      buttons_.push_back({{x1 - 130, y + 10, x1, y + 42}, kCloseAllSpace, L"Tout fermer"});
      countR = x1 - 142;
    }
    c.Text(apps.size() == 1 ? L"1 appli ouverte sur le GamePad"
                            : std::to_wstring(apps.size()) + L" applis ouvertes sur le GamePad",
           {x0 + 170, y + 12, countR, y + 42}, 14, pal::kTextDim, Align::Right);
    const int per = PerRow(r.right - r.left);
    for (size_t i = 0; i < apps.size(); ++i) {
      const auto& a = apps[i];
      const float tx = x0 + (float)(i % per) * (kTileW + kTileGap);
      const float ty = y + 52 + (float)(i / per) * (kTileH + 14);
      D2D1_RECT_F thumb{tx, ty, tx + kTileW, ty + kThumbH};
      c.Fill(thumb, pal::Rgb(0x1e1e1e), 8);  // (behind the preview: its bars, or no window yet)
      if (!a.hwnd) c.Text(L"Chargement…", thumb, 13, pal::Rgb(0xb4b4b4), Align::Center);
      else wanted[a.id] = {a.hwnd, nullptr, thumb};
      // Asking a question before closing (answered on the pad): it can be
      // ended unanswered from here.
      c.Text(a.asking ? L"Question sur le GamePad" : a.name, {tx, ty + kThumbH + 6, tx + kTileW, ty + kThumbH + 28}, 14,
             a.asking ? pal::kOrange : pal::kText, Align::Center, a.asking);
      if (a.asking)
        buttons_.push_back({{tx + 20, ty + kThumbH + 34, tx + kTileW - 20, ty + kThumbH + 64}, kForceSpaceBase + a.id, L"Forcer"});
      else
        buttons_.push_back({{tx + 20, ty + kThumbH + 34, tx + kTileW - 20, ty + kThumbH + 64}, kCloseSpaceBase + a.id, L"Fermer"});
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
}

// Where DWM draws each preview (physical pixels), the window's shape kept,
// cut where it scrolls under the header or below the window (DWM composes
// them over the window: no clipping of ours applies).
void SettingsWindow::UpdateThumbnails() {
  const float s = Scale();
  const float viewTop = kTopH, viewBottom = kTopH + viewH_;
  for (auto& [id, t] : thumbs_) {
    SIZE src{};
    if (FAILED(DwmQueryThumbnailSourceSize(t.id, &src)) || src.cx <= 0 || src.cy <= 0) continue;
    const float bw = t.r.right - t.r.left, bh = t.r.bottom - t.r.top;
    const float k = std::min(bw / src.cx, bh / src.cy);  // layout units per source pixel
    const float w = src.cx * k, h = src.cy * k;
    const float x = t.r.left + (bw - w) / 2;
    const float top = t.r.top + (bh - h) / 2 + kTopH - scroll_;  // in the window
    const float visTop = std::max(top, viewTop), visBottom = std::min(top + h, viewBottom);
    DWM_THUMBNAIL_PROPERTIES p{};
    p.dwFlags = DWM_TNP_VISIBLE;
    p.fVisible = visBottom > visTop + 1;
    if (p.fVisible) {
      p.dwFlags |= DWM_TNP_RECTDESTINATION | DWM_TNP_RECTSOURCE | DWM_TNP_SOURCECLIENTAREAONLY | DWM_TNP_OPACITY;
      p.rcDestination = {(LONG)(x * s), (LONG)(visTop * s), (LONG)((x + w) * s), (LONG)(visBottom * s)};
      p.rcSource = {0, (LONG)((visTop - top) / k), src.cx, (LONG)((visBottom - top) / k)};
      p.fSourceClientAreaOnly = TRUE;
      p.opacity = 255;
    }
    DwmUpdateThumbnailProperties(t.id, &p);
  }
}

void SettingsWindow::ClearThumbnails() {
  for (auto& [id, t] : thumbs_)
    if (t.id) DwmUnregisterThumbnail(t.id);
  thumbs_.clear();
}

}  // namespace app
