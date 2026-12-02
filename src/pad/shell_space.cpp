// Second espace: the app list, open apps, switching.
#include "pad/shell_internal.h"

namespace pad {

ID2D1Bitmap* Shell::SpaceIcon(const std::wstring& file) {
  if (file.empty() || !rt_) return nullptr;
  auto it = spaceIcons_.find(file);
  if (it != spaceIcons_.end()) return it->second.Get();
  std::vector<uint8_t> px;
  const int got = host_.spaceIcon ? host_.spaceIcon(file, px) : -1;
  if (got < 0 || (got > 0 && px.size() != 64 * 64 * 4)) {
    spaceIcons_[file] = nullptr;  // (none: no ring for it)
    return nullptr;
  }
  if (got == 0) return nullptr;  // loading
  ComPtr<ID2D1Bitmap> b;
  rt_->CreateBitmap({64, 64}, px.data(), 64 * 4,
                    D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED)),
                    b.GetAddressOf());
  spaceIcons_[file] = b;
  return b.Get();
}

void Shell::SpaceLoad() {
  spaceItems_ = host_.spaceItems ? host_.spaceItems(spaceFolder_) : std::vector<SpaceItem>{};
  spacePage_ = std::clamp(spacePage_, 0, SpacePages() - 1);
}

int Shell::SpacePages() const { return std::max(1, ((int)spaceItems_.size() + kSpacePer - 1) / kSpacePer); }

void Shell::SpaceSetPage(int page) {
  page = std::clamp(page, 0, SpacePages() - 1);
  if (page == spacePage_) return;
  spacePageFrom_ = spacePage_;
  spacePageAt_ = NowMs();
  spacePage_ = page;
  spacePageTicks_ = 0;  // (the scroll ticks play with the slide: DrawSpace)
  int n = std::min(kSpacePer, (int)spaceItems_.size() - page * kSpacePer);
  if (focus_ >= kSpaceTile0 && focus_ < kSpaceTile0 + kSpacePer && focus_ - kSpaceTile0 >= n)
    focus_ = kSpaceTile0 + std::max(0, n - 1);
  Render();
}

void Shell::SpaceOpenFolder(const std::wstring& name) {
  spaceFolderFocus_ = focus_;
  spaceFolderPage_ = spacePage_;
  spaceFolder_ = name;
  spacePage_ = 0;
  spacePageAt_ = 0;
  SpaceLoad();
  focus_ = kSpaceTile0;
  spaceFolderAt_ = NowMs();
  BeginTransition();
  host_.sound(Sfx::FolderOpen);
}

void Shell::SpaceCloseFolder() {
  spaceFolder_.clear();
  SpaceLoad();
  spacePage_ = std::clamp(spaceFolderPage_, 0, SpacePages() - 1);
  spacePageAt_ = 0;
  focus_ = spaceFolderFocus_;
  spaceFolderAt_ = NowMs();
  BeginTransition();
  host_.sound(Sfx::FolderClose);
}

std::wstring Shell::SpaceNames() const {
  std::wstring s;
  for (auto& r : spaceRuns_) s += (s.empty() ? L"" : L", ") + r.name;
  return s;
}

void Shell::SpaceConfirmQuit(std::function<void()> then) {
  host_.sound(Sfx::Popup);
  overlayFocus_ = focus_;
  confirm_ = std::make_unique<Confirm>(Confirm{L"Quitter le Second espace ?",
                                               L"Ces applis seront fermées : " + SpaceNames() + L".", L"Quitter",
                                               std::move(then)});
  confirm_->actionSounds = true;  // (quitting plays its own sound: once)
  PopupOpened();
  focus_ = kConfirmNo;
  Render();
}

// The app fills the pad, growing out of what was touched.
// The app fills the pad: growing out of what was touched, or (reveal) with
// what was on screen (zoomBg_: the launch screen, a closed app's last
// picture) fading into it.
void Shell::SpaceShowApp(int id, D2D1_RECT_F from, bool reveal) {
  spaceApp_ = id;
  std::erase(spaceRecent_, id);
  spaceRecent_.insert(spaceRecent_.begin(), id);
  spacePicking_ = false;
  SetSpaceWaiting(0);
  if (host_.spaceShow) host_.spaceShow(id);
  SetRunning(Mode::Space);
  if (mode_ != Mode::Space) SetMode(Mode::Space);
  coveredScreen_ = true;
  transPending_ = false;
  transAt_ = 0;
  if (reveal && zoomBg_) {
    zoomAt_ = 0;
    spaceRevealAt_ = NowMs();
  } else {
    StartZoom(from);
  }
  Render();
}

void Shell::SpaceAsk(int id) {
  std::wstring name;
  for (auto& r : spaceRuns_)
    if (r.id == id) name = r.name;
  if (name.empty()) return;  // (gone meanwhile)
  host_.sound(Sfx::Popup);
  if (connected_ && !asleep_ && mode_ == Mode::Space && !Popup()) {
    // Growing out of the middle, over what was there.
    SpaceShowApp(id, {kW / 2 - 40, kH / 2 - 30, kW / 2 + 40, kH / 2 + 30});
    return;
  }
  if (running_ == Mode::Space) spaceApp_ = id;  // (shown when the Second espace comes back)
  Notify(name + L" attend une réponse avant de se fermer (Second espace)");
}

void Shell::SpaceChanged() {
  std::vector<SpaceRun> before = std::move(spaceRuns_);
  spaceRuns_ = host_.spaceRunning ? host_.spaceRunning() : std::vector<SpaceRun>{};
  // The chips of the apps gone shrink away from where they were.
  for (auto& b : before) {
    if (std::any_of(spaceRuns_.begin(), spaceRuns_.end(), [&](const SpaceRun& r) { return r.id == b.id; })) continue;
    auto it = chipAnim_.find(b.id);
    if (it == chipAnim_.end()) continue;
    chipsGone_.push_back({b, ChipNow(b.id, it->second.to), NowMs()});
    chipAnim_.erase(b.id);
  }
  auto find = [&](int id) -> SpaceRun* {
    for (auto& r : spaceRuns_)
      if (r.id == id) return &r;
    return nullptr;
  };
  if (spaceWaiting_) {
    SpaceRun* r = find(spaceWaiting_);
    if (!r) {
      SetSpaceWaiting(0);
    } else if (spaceWaitReturn_ && !r->window && NowMs() - spaceWaitAt_ > 120000) {
      // (no window for 2 minutes: the list; it keeps running, its chip below)
      SetSpaceWaiting(0);
      BeginTransition();
      focus_ = kSpaceTile0;
      Toast(r->name + L" n'a pas de fenêtre ouverte");
    } else if (r->window && (!r->splash || NowMs() - spaceWaitAt_ > 15000)) {
      // (a splash: the launch screen stays until the real window, 15 s at most)
      int id = spaceWaiting_;
      if (mode_ == Mode::Space && spacePicking_ && !Popup()) {
        // Its capture starts; the launch screen fades into it with its first
        // picture (SpaceRevealIfReady), never into black.
        if (!spaceReadyAt_) {
          spaceReadyAt_ = NowMs();
          if (host_.spaceShow) host_.spaceShow(id);
        }
      } else {
        SetSpaceWaiting(0);
        spaceApp_ = id;  // (shown when the mode is resumed)
        if (host_.spaceShow) host_.spaceShow(id);
      }
    }
  }
  // A game started from Big Picture, now with its window: it comes in over
  // Big Picture (once).
  for (auto& r : spaceRuns_) {
    if (!r.fromBigPicture || !r.window ||
        std::find(spaceGamesSeen_.begin(), spaceGamesSeen_.end(), r.id) != spaceGamesSeen_.end())
      continue;
    spaceGamesSeen_.push_back(r.id);
    if (SpaceShowing() && spaceApp_ == r.fromBigPicture && SnapshotLive(zoomBg_)) {
      SpaceShowApp(r.id, {}, true);
      break;
    }
  }
  if (spaceApp_ && SpaceShowing()) {  // minimized by itself: the list (it keeps running)
    long before = -1;
    for (auto& v : spaceRunsMinimized_)
      if (v.first == spaceApp_) before = v.second;
    SpaceRun* r = find(spaceApp_);
    if (r && r->window && before >= 0 && r->minimized != before) {
      if (SnapshotLive(snap_)) {
        transPending_ = false;
        transAt_ = NowMs();
        transMs_ = 420;
        transForward_ = false;
      }
      spacePicking_ = true;
      coveredScreen_ = false;
      SpaceLoad();
      focus_ = kSpaceTile0;
      if (host_.spaceShow) host_.spaceShow(0);
    }
  }
  spaceRunsMinimized_.clear();
  for (auto& r : spaceRuns_) spaceRunsMinimized_.push_back({r.id, r.minimized});
  // The shown app's window changed by itself (one opened, the one shown
  // closed): the one before fades into it.
  for (auto& r : spaceRuns_) {
    auto it = spaceShownWins_.find(r.id);
    const uint64_t before = it == spaceShownWins_.end() ? 0 : it->second;
    if (r.id == spaceApp_ && SpaceShowing() && before && r.shownWin && r.shownWin != before && !winHoldAt_ &&
        !Popup() && SnapshotLive(zoomBg_))
      HoldForWindow(r.id, r.shownWin, nullptr);
  }
  spaceShownWins_.clear();
  for (auto& r : spaceRuns_) spaceShownWins_[r.id] = r.shownWin;
  if (spaceApp_) {
    SpaceRun* r = find(spaceApp_);
    // Between two of its windows (a question closed, its main window coming):
    // its last picture stays a moment.
    bool between = false;
    if (r && !r->window && SpaceShowing()) {
      if (!spaceLostAt_) spaceLostAt_ = NowMs();
      between = NowMs() - spaceLostAt_ < 3000;
    } else {
      spaceLostAt_ = 0;
    }
    if (!r || (!r->window && !between)) {
      spaceLostAt_ = 0;
      // Closed (or its window gone): back to the list.
      std::wstring name;
      for (auto& v : spaceRunsShownNames_)
        if (v.first == spaceApp_) name = v.second;
      std::erase(spaceRecent_, spaceApp_);
      spaceApp_ = 0;
      if (host_.spaceShow) host_.spaceShow(0);
      // The app seen most recently before it comes back.
      const SpaceRun* other = nullptr;
      for (int recent : spaceRecent_)
        if (!other)
          for (auto& o : spaceRuns_)
            if (o.id == recent && o.window) other = &o;
      if (!other)
        for (auto& o : spaceRuns_)
          if (o.window) other = &o;
      if (mode_ == Mode::Space && !spacePicking_ && r) {
        // Still running (between two windows, a launcher starting its game):
        // the launch screen until its next window (its last picture fading
        // into it).
        SpaceLoad();
        if (SnapshotLive(snap_)) {
          transPending_ = false;
          transAt_ = NowMs();
          transMs_ = 420;
          transForward_ = false;
          coveredScreen_ = false;
        }
        SpaceWaitWindow(*r);
      } else if (mode_ == Mode::Space && !spacePicking_ && other) {  // another app open: it comes in
        SnapshotLive(zoomBg_);
        SpaceShowApp(other->id, {}, true);
        if (!name.empty()) Toast(name + L" s'est fermée");
      } else if (mode_ == Mode::Space && !spacePicking_) {
        spacePicking_ = true;
        SpaceLoad();
        focus_ = kSpaceTile0;
        // Its last picture fades out over the list (the last frame drawn
        // here is not it: it went to the pad straight from the capture).
        if (SnapshotLive(snap_)) {
          transPending_ = false;
          transAt_ = NowMs();
          transMs_ = 420;
          transForward_ = false;
          coveredScreen_ = false;
        } else {
          BeginTransition();
        }
        if (!name.empty()) Toast(name + L" s'est fermée");
      }
    }
  }
  spaceRunsShownNames_.clear();
  for (auto& r : spaceRuns_) spaceRunsShownNames_.push_back({r.id, r.name});
  if (spaceRuns_.empty()) {
    if (running_ == Mode::Space) SetRunning(Mode::Menu);
  } else if (running_ != Mode::Space && (mode_ == Mode::Space || running_ == Mode::Menu)) {
    SetRunning(Mode::Space);
  }
  // A chip focused that went away.
  if (focus_ >= kSpaceRun0 && focus_ < kSpaceRunX0 + kSpaceMaxRuns && (focus_ - kSpaceRun0) % 10 >= (int)spaceRuns_.size())
    focus_ = kBack;
  Render();
}

std::vector<Shell::Item> Shell::SpaceItems() const {
  std::vector<Item> v;
  if (spaceWaiting_) {  // only Back (cancels)
    v.push_back({{20, 400, 230, 460}, kBack});
    return v;
  }
  int n = std::min(kSpacePer, (int)spaceItems_.size() - spacePage_ * kSpacePer);
  for (int i = 0; i < n; ++i) v.push_back({SpaceTileRect(i), kSpaceTile0 + i});
  if (spacePage_ > 0) v.push_back({kSpPrev, kSpacePrev});
  if (spacePage_ < SpacePages() - 1) v.push_back({kSpNext, kSpaceNext});
  if (spaceFolder_.empty()) v.push_back({kSpBP, kSpaceBP});
  v.push_back({{20, 400, 230, 460}, kBack});
  int k = std::min<int>((int)spaceRuns_.size(), kSpaceMaxRuns);
  for (int i = 0; i < k; ++i) {
    D2D1_RECT_F chip = SpaceChip(i, k);
    chip.left -= chipScroll_, chip.right -= chipScroll_;
    // Scrolled out of the strip: not there for a touch (the focus scrolls it in).
    const bool in = chip.right > kChipX0 + 20 && chip.left < kChipX1 - 20;
    const D2D1_RECT_F x = SpaceChipClose(chip);
    if (in || focus_ == kSpaceRun0 + i)  // (its touch area: what shows of it)
      v.push_back({{std::max(chip.left, kChipX0), chip.top, std::min(chip.right, kChipX1), chip.bottom}, kSpaceRun0 + i});
    if ((x.left >= kChipX0 && x.right <= kChipX1) || focus_ == kSpaceRunX0 + i)
      v.push_back({x, kSpaceRunX0 + i});  // (after the chip: wins the touch)
  }
  return v;
}

void Shell::SpaceMove(int dx, int dy) {
  int f = focus_;
  const int n = std::min(kSpacePer, (int)spaceItems_.size() - spacePage_ * kSpacePer);
  const int runs = std::min<int>((int)spaceRuns_.size(), kSpaceMaxRuns);
  std::vector<int> bottom{kBack};
  for (int i = 0; i < runs; ++i) bottom.push_back(kSpaceRun0 + i), bottom.push_back(kSpaceRunX0 + i);
  auto lastRowTile = [&](int col) {
    if (n <= 0) return spaceFolder_.empty() ? (int)kSpaceBP : (int)kBack;
    int lastRow = (n - 1) / kSpaceCols, i = std::min(lastRow * kSpaceCols + col, n - 1);
    return kSpaceTile0 + i;
  };
  if (spaceWaiting_) {
    f = kBack;
  } else if (f >= kSpaceTile0 && f < kSpaceTile0 + kSpacePer) {
    int i = f - kSpaceTile0, r = i / kSpaceCols, c = i % kSpaceCols;
    if (dx) {
      int nc = c + dx;
      if (nc < 0 || nc >= kSpaceCols || i + dx >= n) {
        // Past the edge: the next / previous page, same row.
        int page = spacePage_ + dx;
        if (page >= 0 && page < SpacePages()) {
          SpaceSetPage(page);
          int pn = std::min(kSpacePer, (int)spaceItems_.size() - page * kSpacePer);
          int want = r * kSpaceCols + (dx > 0 ? 0 : kSpaceCols - 1);
          focus_ = kSpaceTile0 + std::clamp(want, 0, std::max(0, pn - 1));
          Render();
          return;
        }
      } else {
        f = kSpaceTile0 + i + dx;
      }
    }
    if (dy < 0) f = r == 0 ? (spaceFolder_.empty() ? (int)kSpaceBP : f) : f - kSpaceCols;
    if (dy > 0) {
      if (i + kSpaceCols < n) f = f + kSpaceCols;
      else if (r < (n - 1) / kSpaceCols) f = kSpaceTile0 + n - 1;
      else f = kBack;
    }
  } else if (f == kSpaceBP) {
    if (dy > 0) f = n > 0 ? kSpaceTile0 + std::min(n, kSpaceCols) - 1 : (int)kBack;
  } else {
    auto it = std::find(bottom.begin(), bottom.end(), f);
    int i = it == bottom.end() ? 0 : (int)(it - bottom.begin());
    if (dx) f = bottom[std::clamp(i + dx, 0, (int)bottom.size() - 1)];
    if (dy < 0) f = lastRowTile(f == kBack ? 0 : std::min(kSpaceCols - 1, 1 + i / 2));
  }
  if (f != focus_) {
    focus_ = f;
    host_.sound(Sfx::Cursor);
    Render();
  }
}

// An open app picked from the list: the list (over the app behind it,
// blurred) fades into it while the blur goes away; the app already behind
// the list just comes back (the HOME Menu's closing sound).
void Shell::SpaceSwitchTo(int id) {
  host_.sound(id == spaceApp_ ? Sfx::HomeClose : Sfx::DecideApp);
  Snapshot(zoomBg_);  // (the list as last drawn)
  SpaceShowApp(id, {}, true);
}

void Shell::SpaceActivate(int id) {
  if (id >= kSpaceTile0 && id < kSpaceTile0 + kSpacePer) {
    int idx = spacePage_ * kSpacePer + (id - kSpaceTile0);
    if (idx >= (int)spaceItems_.size()) return;
    const SpaceItem it = spaceItems_[idx];
    if (it.index < 0) {
      SpaceOpenFolder(it.name);
      Render();
      return;
    }
    for (auto& r : spaceRuns_)  // on the pad already: shown
      if (r.icon == it.icon && r.window) {
        SpaceSwitchTo(r.id);
        return;
      }
    host_.sound(Sfx::DecideApp);
    int run = host_.spaceLaunch ? host_.spaceLaunch(it.index) : 0;
    if (run) {
      spaceWaitFrom_ = SpaceTileRect(id - kSpaceTile0);
      const float cx = (spaceWaitFrom_.left + spaceWaitFrom_.right) / 2;
      spaceWaitIconFrom_ = {cx - 24, spaceWaitFrom_.top + 9, cx + 24, spaceWaitFrom_.top + 57};
      spaceWaitName_ = it.name;
      spaceWaitIcon_ = it.icon;
      spaceWaitBP_ = false;
      SetSpaceWaiting(run);
    }
    Render();
  } else if (id == kSpaceBP) {
    for (auto& r : spaceRuns_)
      if (r.bigPicture && r.window) {
        SpaceSwitchTo(r.id);
        return;
      }
    host_.sound(Sfx::DecideApp);
    int run = host_.spaceBigPicture ? host_.spaceBigPicture() : 0;
    if (run) {
      spaceWaitFrom_ = kSpBP;
      spaceWaitIconFrom_ = {kSpBP.left + 10, kSpBP.top + 5, kSpBP.left + 38, kSpBP.top + 33};
      spaceWaitName_ = L"Steam Big Picture";
      spaceWaitIcon_.clear();
      spaceWaitBP_ = true;
      SetSpaceWaiting(run);
    }
    Render();
  } else if (id == kSpacePrev || id == kSpaceNext) {
    SpaceSetPage(spacePage_ + (id == kSpaceNext ? 1 : -1));
  } else if (id >= kSpaceRun0 && id < kSpaceRun0 + kSpaceMaxRuns) {
    int i = id - kSpaceRun0;
    if (i >= (int)spaceRuns_.size()) return;
    const SpaceRun r = spaceRuns_[i];
    if (!r.window) {  // (starting, or between two windows: shown once it has one)
      host_.sound(Sfx::DecideApp);
      SpaceWaitWindow(r);
      return;
    }
    if (r.windows.size() > 1) {  // which of its windows
      OpenWindowPicker(r.id);
      return;
    }
    SpaceSwitchTo(r.id);
  } else if (id >= kSpaceRunX0 && id < kSpaceRunX0 + kSpaceMaxRuns) {
    int i = id - kSpaceRunX0;
    if (i >= (int)spaceRuns_.size()) return;
    host_.sound(Sfx::Quit);
    Toast(L"Fermeture de " + spaceRuns_[i].name + L"…");
    if (host_.spaceClose) host_.spaceClose(spaceRuns_[i].id);
  }
}

}  // namespace pad
