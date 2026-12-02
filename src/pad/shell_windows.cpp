// Second espace: the window picker. Each window of an app (a dialog, an
// emulator's game window beside its list) is shown on the pad as an app of
// its own; with several, HOME's "Fenêtres" and the app's chip in the list
// open this picker (their pictures, live, and their titles).
#include "pad/shell_internal.h"

namespace pad {

const SpaceRun* Shell::WinPickRun() const {
  for (auto& r : spaceRuns_)
    if (r.id == winPick_) return &r;
  return nullptr;
}

int Shell::SpaceShownWindows() const {
  for (auto& r : spaceRuns_)
    if (r.id == spaceApp_) return (int)r.windows.size();
  return 0;
}

void Shell::OpenWindowPicker(int app) {
  const SpaceRun* r = nullptr;
  for (auto& x : spaceRuns_)
    if (x.id == app) r = &x;
  if (!r || r->windows.empty()) return;
  host_.sound(Sfx::Popup);
  overlayFocus_ = focus_;
  winPick_ = app;
  winThumbs_.clear();
  winThumbAt_ = 0;
  PopupOpened();
  // The window shown now is focused.
  focus_ = kWin0;
  for (size_t i = 0; i < r->windows.size() && i < 6; ++i)
    if (r->windows[i].id == r->shownWin) focus_ = kWin0 + (int)i;
  Render();
}

std::vector<Shell::Item> Shell::WindowPickerItems() const {
  std::vector<Item> v;
  if (const SpaceRun* r = WinPickRun()) {
    const int n = std::min<int>((int)r->windows.size(), 6);
    for (int i = 0; i < n; ++i) v.push_back({WinCard(i, n), kWin0 + i});
  }
  v.push_back({kWinCloseBtn, kWinClose});
  return v;
}

void Shell::DrawWindowPicker(Canvas& c) {
  const SpaceRun* r = WinPickRun();
  if (!r) {  // (the app closed meanwhile)
    winPick_ = 0;
    return;
  }
  // Their pictures, a few times a second (the host draws them in the background).
  const int64_t now = NowMs();
  if (host_.spaceWindowThumbs && now - winThumbAt_ > 400) {
    winThumbAt_ = now;
    for (auto& [id, px] : host_.spaceWindowThumbs(winPick_)) {
      if (px.size() != (size_t)ScreenChoice::kThumbW * ScreenChoice::kThumbH * 4) continue;
      ComPtr<ID2D1Bitmap>& b = winThumbs_[id];
      if (!b)
        rt_->CreateBitmap({ScreenChoice::kThumbW, ScreenChoice::kThumbH}, px.data(), ScreenChoice::kThumbW * 4,
                          D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE)),
                          b.GetAddressOf());
      else
        b->CopyFromMemory(nullptr, px.data(), ScreenChoice::kThumbW * 4);
    }
  }
  Dim(c, 0.4f * EaseOut((now - popupAt_) / (float)kPopupMs));
  PushPopupAnim(kWinCard, nullptr);
  Glass(c, kWinCard, 20, false, 0.95f);
  const D2D1_RECT_F& card = kWinCard;
  c.Text(L"Fenêtres", {card.left + 24, 60, card.right - 24, 96}, 22, pal::kText, Align::Left, true);
  const float tw = c.TextWidth(L"Fenêtres", 22, true);
  c.Text(Ellipsize(c, r->name, card.right - card.left - tw - 70, 15), {card.left + 36 + tw, 66, card.right - 24, 94},
         15, pal::kTextDim);
  for (auto& it : WindowPickerItems()) {
    if (it.id == kWinClose) {
      DrawFocus(c, it, 26);
      GlossButton(c, it.r, 23, it.id == pressed_);
      c.Text(L"Ⓑ Fermer", it.r, 17, pal::kText, Align::Center);
      continue;
    }
    const int i = it.id - kWin0;
    const auto& w = r->windows[i];
    const bool shown = w.id == r->shownWin;
    DrawFocus(c, it, 19);
    Glass(c, it.r, 14, it.id == pressed_);
    const float cx = (it.r.left + it.r.right) / 2;
    const D2D1_RECT_F t{cx - 96, it.r.top + 8, cx + 96, it.r.top + 8 + 108};
    auto th = winThumbs_.find(w.id);
    if (th != winThumbs_.end() && th->second) c.Bitmap(th->second.Get(), t);
    else c.Fill(t, pal::Rgb(0x2a2e33), 4);
    c.Stroke(t, shown ? pal::kAccent : pal::kCardBorder, shown ? 2.f : 1.f, 2);
    std::wstring title = w.title.empty() ? r->name : w.title;
    D2D1_RECT_F line{it.r.left + 10, it.r.top + 118, it.r.right - 10, it.r.bottom - 6};
    if (shown) {  // (the one on the pad now)
      D2D1_RECT_F pill{line.left, line.top + 4, line.left + c.TextWidth(L"Affichée", 11, true) + 14, line.top + 22};
      c.Fill(pill, pal::kAccent, 9);
      c.Text(L"Affichée", pill, 11, pal::kWhite, Align::Center, true);
      line.left = pill.right + 6;
    }
    c.Text(Ellipsize(c, title, line.right - line.left, 14), line, 14, pal::kText, shown ? Align::Left : Align::Center);
  }
  PopPopupAnim();
}

void Shell::HoldForWindow(int app, uint64_t win, const D2D1_RECT_F* from) {
  if (!zoomBg_) return;
  spaceRevealAt_ = 0;
  zoomAt_ = 0;
  winHoldAt_ = NowMs();
  winHoldSwitchedAt_ = 0;
  winHoldApp_ = app;
  winHoldWin_ = win;
  winHoldZoom_ = from != nullptr;
  if (from) winHoldFrom_ = *from;
  coveredScreen_ = true;
  Render();
}

void Shell::StepWindowHold() {
  if (!winHoldAt_) return;
  const int64_t now = NowMs();
  const SpaceRun* r = nullptr;
  for (auto& x : spaceRuns_)
    if (x.id == winHoldApp_) r = &x;
  if (!r || mode_ != Mode::Space || spaceApp_ != winHoldApp_ || spacePicking_) {
    winHoldAt_ = 0;  // (gone, or left meanwhile)
    return;
  }
  // The host shows it now: frames from then on are its own (a few ms for
  // the capture to start over: one more).
  bool fresh = false;
  if (r->shownWin == winHoldWin_ && host_.lastScreen) {
    std::vector<uint8_t> f;
    uint64_t seq = winHoldSeq_;
    if (!winHoldSwitchedAt_) {
      winHoldSwitchedAt_ = now;
      seq = 0;
      host_.lastScreen(f, seq);
      winHoldSeq_ = seq;
    } else if (host_.lastScreen(f, seq) && now - winHoldSwitchedAt_ > 120) {
      fresh = true;
    }
  }
  if (!fresh && now - winHoldAt_ < 1500) return;
  winHoldAt_ = 0;
  if (winHoldZoom_) {  // (zoomBg_: the picker)
    zoomFrom_ = winHoldFrom_;
    zoomAt_ = now;
  } else {
    spaceRevealAt_ = now;
  }
}

}  // namespace pad
