// Home menu, controller mode, screen picker.
#include "pad/shell_internal.h"

namespace pad {

// Tile rectangles glide when the layout changes (a mode starts or quits).
D2D1_RECT_F Shell::TileRect(int id, D2D1_RECT_F target) {
  float k = EaseOut((NowMs() - layoutAt_) / 380.f);
  auto it = tileFrom_.find(id);
  D2D1_RECT_F a = it == tileFrom_.end() ? target : it->second;
  D2D1_RECT_F r{a.left + (target.left - a.left) * k, a.top + (target.top - a.top) * k,
                a.right + (target.right - a.right) * k, a.bottom + (target.bottom - a.bottom) * k};
  tileNow_[id] = r;
  return r;
}

void Shell::DrawMenu(Canvas& c) {
  static const wchar_t* titles[] = {L"Manette", L"Duplication", L"Second écran", L"Second espace"};
  static const wchar_t* subs[] = {L"Le GamePad devient\nune manette", L"Affiche un écran\ndu PC",
                                  L"Un écran de plus\npour Windows", L"Lance des applis\nsur le GamePad"};
  const int64_t now = NowMs();
  // The tiles glide only when the layout changes on screen (a mode quits);
  // the menu coming back shows them in place at once.
  const bool continued = menuPrev_;
  menuWasDrawn_ = true;
  if ((int)running_ != layoutKey_) {
    tileFrom_ = continued ? tileNow_ : std::map<int, D2D1_RECT_F>{};
    layoutKey_ = (int)running_;
    layoutAt_ = continued ? now : 0;
  }
  const float shown = EaseOut((now - layoutAt_) / 380.f);  // layout progress
  auto icon = [&](int id, D2D1_RECT_F box, D2D1_COLOR_F ic) {
    switch (id) {
      case kTileController: {
        float h = box.bottom - box.top, w = std::min(box.right - box.left, h * 1.8f), cx = (box.left + box.right) / 2;
        c.IconGamepad({cx - w / 2, box.top + h * 0.1f, cx + w / 2, box.bottom - h * 0.1f}, ic, pal::kWhite);
        break;
      }
      case kTileDuplicate: c.IconMonitors(box, ic, true); break;
      case kTileExtend: c.IconExtend(box, ic); break;
      case kTileSpace: c.IconSpace(box, ic); break;
    }
  };
  // The running mode: a panel across the top.
  const int run = running_ != Mode::Menu ? (int)running_ - 1 : -1;
  if (run >= 0) {
    D2D1_RECT_F r = TileRect(run, kRunPanel);
    Glass(c, r, 18, false);
    rt_->PushLayer(D2D1::LayerParameters(D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                         D2D1::IdentityMatrix(), shown),
                   nullptr);
    float ih = r.bottom - r.top - 36, iw = ih * 1.1f;
    icon(run, {r.left + 22, r.top + 18, r.left + 22 + iw, r.bottom - 18}, pal::kAccent);
    float tx = r.left + 40 + iw;
    c.Text(titles[run], {tx, r.top + 14, r.right - 20, r.top + 48}, 24, pal::kText, Align::Left, true);
    D2D1_RECT_F pill{tx + c.TextWidth(titles[run], 24, true) + 12, r.top + 21, 0, r.top + 41};
    pill.right = pill.left + c.TextWidth(L"En cours", 12, true) + 20;
    c.Fill(pill, pal::Rgb(0x2fb04a), 10);
    c.Text(L"En cours", pill, 12, pal::kWhite, Align::Center, true);
    const auto buttons = RunButtons((running_ == Mode::Duplicate && screens_.size() != 1) || running_ == Mode::Space,
                                    running_ == Mode::Space && SpaceShownWindows() > 1);
    // The line under the title stops before the buttons beside it (many apps
    // open: their names went under them).
    float right = r.right - 20;
    for (auto& [id, b] : buttons)
      if (b.top < r.top + 70 && b.bottom > r.top + 48) right = std::min(right, b.left - 12);
    if (running_ == Mode::Space) {
      // The apps open, side by side (and what they started: a game from Big Picture).
      std::vector<std::wstring> icons;
      for (auto& run : spaceRuns_) {
        if (std::find(icons.begin(), icons.end(), run.icon) == icons.end()) icons.push_back(run.icon);
        for (auto& m : run.more)
          if (std::find(icons.begin(), icons.end(), m) == icons.end()) icons.push_back(m);
      }
      constexpr float kIcon = 22, kGap = 6;
      float x = tx;
      for (size_t i = 0; i < icons.size(); ++i) {
        if (x + kIcon > right) {  // (no room left: how many more)
          c.Text(std::format(L"+{}", icons.size() - i), {x, r.top + 48, right + 30, r.top + 72}, 14, pal::kTextDim);
          break;
        }
        if (ID2D1Bitmap* b = SpaceIcon(icons[i])) c.Bitmap(b, {x, r.top + 49, x + kIcon, r.top + 49 + kIcon});
        else c.Fill({x, r.top + 49, x + kIcon, r.top + 49 + kIcon}, pal::Rgb(0xd8dde2), 5);
        x += kIcon + kGap;
      }
    } else {
      std::wstring detail = running_ == Mode::Duplicate ? (dupName_.empty() ? L"Écran du PC" : dupName_)
                            : vpad_ && vpadKind_      ? L"Manette Xbox 360 branchée sur le PC"
                            : vpad_                   ? L"Manette Switch Pro branchée sur le PC"
                                                      : L"Manette virtuelle indisponible";
      c.Text(Ellipsize(c, detail, right - tx, 14), {tx, r.top + 48, right, r.top + 70}, 14, pal::kTextDim);
    }
    for (auto& [id, b] : buttons) {
      Item it{b, id};
      DrawFocus(c, it, 26);
      GlossButton(c, b, 23, id == pressed_);
      const wchar_t* label = id == kRunResume    ? L"Reprendre"
                             : id == kRunWindows ? L"Fenêtres"
                             : id == kRunChange  ? (running_ == Mode::Space ? L"Applis" : L"Changer d'écran")
                                                 : L"Quitter";
      c.Text(label, b, 17, id == kRunQuit ? pal::kRed : pal::kText, Align::Center, id == kRunResume);
    }
    rt_->PopLayer();
  }
  for (auto& it : MenuItems()) {
    bool focused = it.id == focus_ && !touchMode_, pressed = it.id == pressed_;
    if (it.id == kSettings) {
      DrawFocus(c, it, 32);
      GlossButton(c, it.r, 28, pressed);
      c.IconGear({it.r.left + 18, it.r.top + 15, it.r.left + 48, it.r.top + 45}, pal::kTextDim);
      c.Text(L"Paramètres", {it.r.left + 60, it.r.top, it.r.right - 10, it.r.bottom}, 19, pal::kText);
      continue;
    }
    if (it.id >= 4) continue;  // (panel buttons: above)
    D2D1_RECT_F r = TileRect(it.id, it.r);
    bool avail = available_[(int)TileMode(it.id)];
    if (focused) {
      curTarget_ = Grow(r, 5);
      curTargetRadius_ = 23;
      curSeen_ = true;
    }
    Glass(c, r, 18, pressed);
    // Laid out by proportion: the tiles shrink when a mode runs.
    float h = r.bottom - r.top;
    D2D1_COLOR_F ic = avail ? pal::kAccent : pal::Rgb(0xb4b4b4);
    // The icon keeps its proportions (110 x 100, as drawn in the 4-tile row), centred.
    float ih = h * 0.40f, iw = std::min(ih * 1.1f, r.right - r.left - 40), cx = (r.left + r.right) / 2;
    icon(it.id, {cx - iw / 2, r.top + h * 0.09f, cx + iw / 2, r.top + h * 0.09f + iw / 1.1f}, ic);
    c.Text(titles[it.id], {r.left + 8, r.top + h * 0.53f, r.right - 8, r.top + h * 0.67f}, 21,
           avail ? pal::kText : pal::kTextDim, Align::Center, true);
    c.Text(subs[it.id], {r.left + 8, r.top + h * 0.66f, r.right - 8, r.bottom - 6}, 14, pal::kTextDim, Align::Center);
    if (!avail) {
      D2D1_RECT_F b{r.right - 78, r.top + 10, r.right - 10, r.top + 32};
      c.Fill(b, pal::kOrange, 11);
      c.Text(L"Bientôt", b, 13, pal::kWhite, Align::Center, true);
    }
  }
}

void Shell::DrawController(Canvas& c) {
  c.Fill({0, 0, kW, kH}, pal::kBlack);
  c.Text(L"Mode manette", {0, 376, kW, 404}, 17, pal::Rgb(0x6e6e6e), Align::Center, true);
  c.Text(combo_ + L" pour revenir au menu", {0, 404, kW, 430}, 14, pal::Rgb(0x5a5a5a), Align::Center);
  std::wstring bat = BatteryLine(status_);
  if (!bat.empty()) c.Text(bat, {0, 430, kW, 454}, 14, pal::Rgb(0x5a5a5a), Align::Center);
  if (!vpad_)
    c.Text(L"(manette virtuelle pas encore disponible)", {0, 454, kW, 474}, 12, pal::Rgb(0x464646), Align::Center);
}

void Shell::DrawScreenPicker(Canvas& c) {
  DrawTitle(c, L"Duplication", {30, 46, kW - 30, 82}, 26, pal::kText);
  c.Text(screens_.empty() ? L"Aucun écran trouvé." : L"Choisis l'écran à afficher sur le GamePad.", {30, 80, kW - 30, 104},
         15, pal::kTextDim);
  // Live thumbnails (the picker is redrawn every animation step).
  if (host_.liveThumbs) {
    std::vector<std::vector<uint8_t>> th;
    if (host_.liveThumbs(th, thumbSeq_)) {
      const size_t bytes = (size_t)ScreenChoice::kThumbW * ScreenChoice::kThumbH * 4;
      for (size_t i = 0; i < th.size() && i < screens_.size(); ++i) {
        if (th[i].size() != bytes) continue;
        screens_[i].thumb = std::move(th[i]);
        if (i < screenThumbs_.size() && screenThumbs_[i])
          screenThumbs_[i]->CopyFromMemory(nullptr, screens_[i].thumb.data(), ScreenChoice::kThumbW * 4);
      }
    }
  }
  if (screenThumbs_.size() != screens_.size()) {
    screenThumbs_.clear();
    for (auto& s : screens_) {
      ui::ComPtr<ID2D1Bitmap> b;
      if (s.thumb.size() == (size_t)ScreenChoice::kThumbW * ScreenChoice::kThumbH * 4)
        rt_->CreateBitmap({ScreenChoice::kThumbW, ScreenChoice::kThumbH}, s.thumb.data(), ScreenChoice::kThumbW * 4,
                          D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE)),
                          b.GetAddressOf());
      screenThumbs_.push_back(b);
    }
  }
  for (auto& it : BaseItems()) {
    if (it.id == kBack) {
      DrawFocus(c, it, 32);
      GlossButton(c, it.r, 28, it.id == pressed_);
      c.Text(L"Ⓑ Retour", it.r, 19, pal::kText, Align::Center);
      continue;
    }
    int i = it.id - kScreen0;
    if (it.id == focus_ && !touchMode_) {
      curTarget_ = Grow(it.r, 5);
      curTargetRadius_ = 19;
      curSeen_ = true;
    }
    Glass(c, it.r, 14, it.id == pressed_);
    D2D1_RECT_F t{it.r.left + 2 + 0.f, it.r.top + 10, it.r.right - 2, it.r.top + 10 + 108};
    t.left = (it.r.left + it.r.right) / 2 - 96;
    t.right = t.left + 192;
    if (i < (int)screenThumbs_.size() && screenThumbs_[i]) c.Bitmap(screenThumbs_[i].Get(), t);
    else c.Fill(t, pal::kBlack, 4);
    c.Stroke(t, pal::kCardBorder, 1, 2);
    const auto& s = screens_[i];
    c.Text(std::format(L"{}  {}", i + 1, s.name), {it.r.left + 8, it.r.top + 120, it.r.right - 8, it.r.top + 144}, 15,
           pal::kText, Align::Center, true);
    c.Text(std::format(L"{} × {}", s.width, s.height), {it.r.left + 8, it.r.top + 142, it.r.right - 8, it.r.bottom - 4},
           12, pal::kTextDim, Align::Center);
  }
}

void Shell::DrawPlaceholder(Canvas& c) {
  c.Text(L"Bientôt disponible", {0, 180, kW, 240}, 28, pal::kText, Align::Center, true);
  for (auto& it : BaseItems()) {
    DrawFocus(c, it, 32);
    GlossButton(c, it.r, 28, it.id == pressed_);
    c.Text(L"Ⓑ Retour", it.r, 19, pal::kText, Align::Center);
  }
}

}  // namespace pad
