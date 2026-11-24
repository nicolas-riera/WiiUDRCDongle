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

void Shell::DrawSpace(Canvas& c) {
  const int64_t now = NowMs();
  // Title (the folder open, if any), Big Picture in the corner.
  std::wstring title = spaceFolder_.empty() ? std::wstring(L"Second espace") : spaceFolder_;
  if (!spaceFolder_.empty()) {
    c.Fill({30, 56, 54, 76}, pal::Rgb(0x4aaee0), 4);
    c.Fill({30, 52, 42, 58}, pal::Rgb(0x5bb8e8), 2);
  }
  float tx = spaceFolder_.empty() ? 30.f : 62.f;
  c.Text(Ellipsize(c, title, kSpBP.left - tx - 20, 24, true), {tx, 46, kSpBP.left - 10, 86}, 24, kInk, Align::Left, true);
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
  float drag = spaceDragging_ ? spaceDragDx_ : 0.f;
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
  for (auto& it : SpaceItems()) {
    if (it.id == kBack) {
      DrawFocus(c, it, 32);
      GlossButton(c, it.r, 28, it.id == pressed_);
      c.Text(spaceWaiting_ ? L"Ⓑ Annuler" : L"Ⓑ Retour", it.r, 19, pal::kText, Align::Center);
    } else if (it.id >= kSpaceRun0 && it.id < kSpaceRun0 + 8) {
      const SpaceRun& r = spaceRuns_[it.id - kSpaceRun0];
      DrawFocus(c, it, 18);
      Glass(c, it.r, 14, it.id == pressed_);
      if (ID2D1Bitmap* b = SpaceIcon(r.icon)) c.Bitmap(b, {it.r.left + 8, it.r.top + 12, it.r.left + 44, it.r.top + 48});
      bool current = r.id == spaceApp_;
      c.Text(TwoLines(c, r.name, it.r.right - it.r.left - 92, 13),
             {it.r.left + 50, it.r.top + 4, it.r.right - 40, it.r.bottom - 4}, 13, r.window ? kInk : pal::kTextDim,
             Align::Left, current);
    } else if (it.id >= kSpaceRunX0 && it.id < kSpaceRunX0 + 8) {
      DrawFocus(c, it, 15);
      float cx = (it.r.left + it.r.right) / 2, cy = (it.r.top + it.r.bottom) / 2;
      c.Circle({cx, cy}, 12, it.id == pressed_ ? pal::Rgb(0xc03030) : pal::Rgb(0xe04848, 0.9f));
      c.Line({cx - 5, cy - 5}, {cx + 5, cy + 5}, pal::kWhite, 2.2f);
      c.Line({cx + 5, cy - 5}, {cx - 5, cy + 5}, pal::kWhite, 2.2f);
    }
  }
  if (spaceWaiting_) DrawSpaceLaunch(c);
}

}  // namespace pad
