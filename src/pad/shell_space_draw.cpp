// Second espace: drawing the app list.
#include "pad/shell_internal.h"

namespace pad {

void Shell::DrawSpaceGrid(Canvas& c, int page, float dx, bool interactive) {
  const int n = std::min(kSpacePer, (int)spaceItems_.size() - page * kSpacePer);
  if (dx != 0) rt_->SetTransform(D2D1::Matrix3x2F::Translation(dx, 0));
  for (int i = 0; i < n; ++i) {
    const SpaceItem& it = spaceItems_[page * kSpacePer + i];
    D2D1_RECT_F r = SpaceTileRect(i);
    const int id = kSpaceTile0 + i;
    const bool pressed = interactive && id == pressed_;
    if (interactive && dx == 0) DrawFocus(c, {r, id}, 18);
    Glass(c, r, 14, pressed);
    const float cx = (r.left + r.right) / 2;
    if (it.index < 0) {  // a folder: a tab, and its first programs' icons
      D2D1_RECT_F body{cx - 30, r.top + 12, cx + 30, r.top + 56};
      c.Fill({body.left + 2, body.top - 5, body.left + 26, body.top + 6}, pal::Rgb(0x5bb8e8), 4);
      c.VGradient(body, pal::Rgb(0x8fd3f5), pal::Rgb(0x4aaee0), 6);
      for (size_t k = 0; k < it.minis.size() && k < 4; ++k) {
        float mx = body.left + 6 + (k % 2) * 25, my = body.top + 3 + (k / 2) * 20;
        if (ID2D1Bitmap* b = SpaceIcon(it.minis[k])) c.Bitmap(b, {mx, my, mx + 20, my + 20});
        else if (!spaceIcons_.count(it.minis[k])) DrawWaitRing(c, {mx + 10, my + 10}, 16);
      }
    } else {
      ID2D1Bitmap* b = SpaceIcon(it.icon);
      if (b) c.Bitmap(b, {cx - 24, r.top + 9, cx + 24, r.top + 57});
      // Its icon still loading: the Wii U waiting ring.
      if (!b && !it.icon.empty() && !spaceIcons_.count(it.icon)) DrawWaitRing(c, {cx, r.top + 33}, 40);
    }
    for (auto& run : spaceRuns_)  // on the pad: a green dot
      if (it.index >= 0 && run.icon == it.icon) c.Circle({r.right - 11, r.top + 11}, 5, pal::kGreen);
    c.Text(TwoLines(c, it.name, kSpTileW - 12, 12), {r.left + 4, r.top + 58, r.right - 4, r.bottom - 2}, 12, kInk,
           Align::Center);
  }
  if (dx != 0) rt_->SetTransform(D2D1::IdentityMatrix());
}

// Past the first / last page the grid follows the finger a third as far
// (nothing there: it resists).
float Shell::SpaceDragShown() const {
  const bool edge = (spaceDragDx_ > 0 && spacePage_ == 0) || (spaceDragDx_ < 0 && spacePage_ >= SpacePages() - 1);
  return edge ? spaceDragDx_ / 3 : spaceDragDx_;
}

void Shell::DrawSpace(Canvas& c) {
  const int64_t now = NowMs();
  // Title (the folder open, if any), Big Picture in the corner.
  std::wstring title = spaceFolder_.empty() ? std::wstring(L"Second espace") : spaceFolder_;
  if (!spaceFolder_.empty()) {
    c.Fill({30, 56, 54, 76}, pal::Rgb(0x4aaee0), 4);
    c.Fill({30, 52, 42, 58}, pal::Rgb(0x5bb8e8), 2);
  }
  float tx = spaceFolder_.empty() ? 30.f : 62.f;
  DrawTitle(c, Ellipsize(c, title, kSpBP.left - tx - 20, 24, true), {tx, 46, kSpBP.left - 10, 86}, 24, kInk);
  if (spaceFolder_.empty()) {
    Item bp{kSpBP, kSpaceBP};
    if (!spaceWaiting_) DrawFocus(c, bp, 21);
    GlossButton(c, kSpBP, 19, pressed_ == kSpaceBP);
    bool running = false;
    for (auto& r : spaceRuns_) running |= r.bigPicture;
    std::wstring steam;
    for (auto& r : spaceRuns_)
      if (r.bigPicture) steam = r.icon;
    if (ID2D1Bitmap* b = SpaceIcon(steam.empty() ? spaceSteamIcon_ : steam))
      c.Bitmap(b, {kSpBP.left + 10, kSpBP.top + 5, kSpBP.left + 38, kSpBP.top + 33});
    c.Text(L"Big Picture", {kSpBP.left + 44, kSpBP.top, kSpBP.right - 10, kSpBP.bottom}, 17, kInk, Align::Left, true);
    if (running) c.Circle({kSpBP.right - 14, kSpBP.top + 10}, 5, pal::kGreen);
  }
  if (spaceItems_.empty()) {
    c.Text(host_.spaceItems ? L"Chargement des applis…" : L"Aucune appli", {0, 200, kW, 240}, 18, pal::kTextDim,
           Align::Center);
  }
  // The page (sliding in from the side it came from; following the finger).
  rt_->PushAxisAlignedClip(kSpGrid, D2D1_ANTIALIAS_MODE_ALIASED);
  float k = spacePageAt_ ? EaseOut((now - spacePageAt_) / (float)kSpPageMs) : 1.f;
  if (spacePageAt_) {
    // As the Wii U Menu: a scroll tick for each column of icons going by,
    // evenly through the slide (the first at once, the last as it settles).
    const float t = (now - spacePageAt_) / (float)kSpPageMs;
    const int due = t >= 1 ? kSpaceCols : std::min(kSpaceCols, 1 + (int)(t * (kSpaceCols - 1)));
    for (; spacePageTicks_ < due; ++spacePageTicks_) host_.sound(Sfx::PageScroll);
  }
  if (k >= 1) spacePageAt_ = 0;
  float drag = spaceDragging_ ? SpaceDragShown() : 0.f;
  if (spaceSnapAt_ && !spaceDragging_) {  // springing back
    const float t = (now - spaceSnapAt_) / 240.f;
    if (t >= 1) spaceSnapAt_ = 0;
    else drag = spaceSnapFrom_ * (1 - EaseOut(t));
  }
  if (spacePageAt_) {
    float dir = spacePage_ > spacePageFrom_ ? 1.f : -1.f;
    DrawSpaceGrid(c, spacePageFrom_, -dir * kW * k, false);
    DrawSpaceGrid(c, spacePage_, dir * kW * (1 - k), false);
  } else {
    if (drag > 0 && spacePage_ > 0) DrawSpaceGrid(c, spacePage_ - 1, drag - kW, false);
    if (drag < 0 && spacePage_ < SpacePages() - 1) DrawSpaceGrid(c, spacePage_ + 1, drag + kW, false);
    DrawSpaceGrid(c, spacePage_, drag, !spaceWaiting_);
  }
  rt_->PopAxisAlignedClip();
  // Page arrows and dots.
  const int pages = SpacePages();
  if (!spaceWaiting_) {
    auto arrow = [&](D2D1_RECT_F r, int id, bool left) {
      Item it{r, id};
      DrawFocus(c, it, 22);
      GlossButton(c, r, 20, pressed_ == id);
      float cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2, s = left ? -1.f : 1.f;
      c.Line({cx - 5 * s, cy - 10}, {cx + 5 * s, cy}, kInk, 3.5f);
      c.Line({cx + 5 * s, cy}, {cx - 5 * s, cy + 10}, kInk, 3.5f);
    };
    if (spacePage_ > 0) arrow(kSpPrev, kSpacePrev, true);
    if (spacePage_ < pages - 1) arrow(kSpNext, kSpaceNext, false);
  }
  if (pages > 1) {
    float w = pages * 14.f, x0 = (kW - w) / 2 + 7;
    for (int p = 0; p < pages; ++p)
      c.Circle({x0 + p * 14, 389}, p == spacePage_ ? 4.f : 3.f, p == spacePage_ ? pal::kAccent : pal::Rgb(0x9aa3ab, 0.8f));
  }
  // Bottom row: Back, the apps on the pad.
  for (auto& it : SpaceItems())
    if (it.id == kBack) {
      if (!spaceWaiting_) DrawFocus(c, it, 32);  // (under the launch screen: B cancels, nothing to point at)
      GlossButton(c, it.r, 28, it.id == pressed_);
      c.Text(spaceWaiting_ && !spaceWaitReturn_ ? L"Ⓑ Annuler" : L"Ⓑ Retour", it.r, 19, pal::kText, Align::Center);
    }
  if (!spaceWaiting_) DrawSpaceChips(c);
  if (spaceWaiting_) DrawSpaceLaunch(c);
}

// The running apps' chips: gliding to their places, the closed ones
// shrinking away, the strip scrolled to keep the focus in view.
D2D1_RECT_F Shell::ChipNow(int id, D2D1_RECT_F target) {
  const int64_t now = NowMs();
  auto lerp = [](D2D1_RECT_F a, D2D1_RECT_F b, float k) {
    return D2D1_RECT_F{a.left + (b.left - a.left) * k, a.top + (b.top - a.top) * k, a.right + (b.right - a.right) * k,
                       a.bottom + (b.bottom - a.bottom) * k};
  };
  auto it = chipAnim_.find(id);
  if (it == chipAnim_.end()) {  // a new one: grows out of its middle
    const float cx = (target.left + target.right) / 2, hw = (target.right - target.left) * 0.3f;
    it = chipAnim_.emplace(id, ChipAnim{{cx - hw, target.top + 12, cx + hw, target.bottom - 12}, target, now}).first;
  } else if (it->second.to.left != target.left || it->second.to.right != target.right) {
    it->second.from = lerp(it->second.from, it->second.to, EaseOut((now - it->second.at) / 300.f));
    it->second.to = target;
    it->second.at = now;
  }
  const float k = EaseOut((now - it->second.at) / 300.f);
  if (k < 1) chipsMoving_ = true;
  return lerp(it->second.from, it->second.to, k);
}

void Shell::DrawChip(Canvas& c, const SpaceRun& r, D2D1_RECT_F rect, bool pressed, bool close) {
  Glass(c, rect, 14, pressed);
  const float w = rect.right - rect.left, cy = (rect.top + rect.bottom) / 2;
  if (ID2D1Bitmap* b = SpaceIcon(r.icon)) c.Bitmap(b, {rect.left + 8, cy - 18, rect.left + 44, cy + 18});
  if (w >= kChipNamed - 10)  // (many apps: their icons only)
    c.Text(TwoLines(c, r.name, w - 92, 13), {rect.left + 50, rect.top + 4, rect.right - 40, rect.bottom - 4}, 13,
           r.window ? kInk : pal::kTextDim, Align::Left, r.id == spaceApp_);
  if (close) {
    const D2D1_RECT_F x = SpaceChipClose(rect);
    const float cx = (x.left + x.right) / 2, xy = (x.top + x.bottom) / 2;
    c.Circle({cx, xy}, 12, pal::Rgb(0xe04848, 0.9f));
    c.Line({cx - 5, xy - 5}, {cx + 5, xy + 5}, pal::kWhite, 2.2f);
    c.Line({cx + 5, xy - 5}, {cx - 5, xy + 5}, pal::kWhite, 2.2f);
  }
}

void Shell::DrawSpaceChips(Canvas& c) {
  const int64_t now = NowMs();
  const int n = std::min<int>((int)spaceRuns_.size(), kSpaceMaxRuns);
  chipsMoving_ = false;
  // The focus kept in view; the scroll eases there (a swipe moves it directly).
  const float maxScroll = SpaceChipsMaxScroll(n);
  if (!touchMode_ && focus_ >= kSpaceRun0 && focus_ < kSpaceRunX0 + kSpaceMaxRuns) {
    const D2D1_RECT_F f = SpaceChip((focus_ - kSpaceRun0) % 10, n);
    if (f.left - chipScrollTo_ < kChipX0) chipScrollTo_ = f.left - kChipX0;
    if (f.right - chipScrollTo_ > kChipX1) chipScrollTo_ = f.right - kChipX1;
  }
  chipScrollTo_ = std::clamp(chipScrollTo_, 0.f, maxScroll);
  if (!chipDragging_) {
    const float dt = chipScrollT_ ? std::clamp((now - chipScrollT_) / 1000.f, 0.f, 0.1f) : 1.f;
    chipScroll_ += (chipScrollTo_ - chipScroll_) * (1 - std::exp(-dt * 14));
    if (std::abs(chipScrollTo_ - chipScroll_) < 0.5f) chipScroll_ = chipScrollTo_;
  }
  chipScrollT_ = now;
  if (chipScroll_ != chipScrollTo_) chipsMoving_ = true;
  rt_->PushAxisAlignedClip({kChipX0 - 6, kChipStrip.top - 8, kChipX1 + 6, kChipStrip.bottom + 8},
                           D2D1_ANTIALIAS_MODE_ALIASED);
  // Closed: shrinking and fading where they were.
  std::erase_if(chipsGone_, [&](const ChipGone& g) { return now - g.at >= 260; });
  for (auto& g : chipsGone_) {
    const float t = (now - g.at) / 260.f, s = 1 - 0.35f * EaseOut(t);
    const float cx = (g.r.left + g.r.right) / 2 - chipScroll_, cy = (g.r.top + g.r.bottom) / 2;
    const float hw = (g.r.right - g.r.left) / 2 * s, hh = (g.r.bottom - g.r.top) / 2 * s;
    rt_->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                         D2D1::IdentityMatrix(), 1 - t),
                   nullptr);
    DrawChip(c, g.run, {cx - hw, cy - hh, cx + hw, cy + hh}, false, false);
    rt_->PopLayer();
    chipsMoving_ = true;
  }
  for (int i = 0; i < n; ++i) {
    const SpaceRun& r = spaceRuns_[i];
    D2D1_RECT_F rect = ChipNow(r.id, SpaceChip(i, n));
    rect.left -= chipScroll_, rect.right -= chipScroll_;
    DrawFocus(c, Item{rect, kSpaceRun0 + i}, 18);
    DrawFocus(c, Item{SpaceChipClose(rect), kSpaceRunX0 + i}, 15);
    DrawChip(c, r, rect, pressed_ == kSpaceRun0 + i, true);
    if (pressed_ == kSpaceRunX0 + i) c.Circle({(SpaceChipClose(rect).left + SpaceChipClose(rect).right) / 2,
                                                (SpaceChipClose(rect).top + SpaceChipClose(rect).bottom) / 2},
                                               12, pal::Rgb(0x000000, 0.2f));
  }
  rt_->PopAxisAlignedClip();
}

}  // namespace pad
