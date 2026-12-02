// What can be focused / touched on each screen, and moving the focus.
#include "pad/shell_internal.h"

namespace pad {

std::vector<Shell::Item> Shell::Items() const {
  std::vector<Item> v;
  if (capture_ || asleep_) return v;
  if (confirm_) {
    if (!confirm_->alt.empty()) {  // Cancel | middle choice | Yes
      const float w = 176, gap = 10, x0 = (kW - 3 * w - 2 * gap) / 2;
      v.push_back({{x0, 268, x0 + w, 316}, kConfirmNo});
      v.push_back({{x0 + w + gap, 268, x0 + 2 * w + gap, 316}, kConfirmAlt});
      v.push_back({{x0 + 2 * (w + gap), 268, x0 + 3 * w + 2 * gap, 316}, kConfirmYes});
    } else {
      v.push_back({{191, 268, kW / 2 - 8, 316}, kConfirmNo});
      v.push_back({{kW / 2 + 8, 268, kW - 191, 316}, kConfirmYes});
    }
    return v;
  }
  if (powerMenu_) {
    for (int i = 0; i < 6; ++i) v.push_back({PowerRow(i), kPwrIds[i]});
    return v;
  }
  if (stickTest_) {
    if (stickManual_) v.push_back({kStickResetBtn, kStickReset});
    v.push_back({kStickCalBtn, kStickCal});
    v.push_back({kStickCloseBtn, kStickClose});
    return v;
  }
  if (winPick_) return WindowPickerItems();
  if (graph_) {
    v.push_back({kGraphMinus, kGraphZoomOut});
    v.push_back({kGraphPlus, kGraphZoomIn});
    v.push_back({{kW - 234, 410, kW - 54, 456}, kGraphClose});
    return v;
  }
  return BaseItems();
}

// The home menu's items (also drawn while it fades away over a resumed mode).
std::vector<Shell::Item> Shell::MenuItems() const {
  std::vector<Item> v;
  if (running_ != Mode::Menu)
    for (auto& [id, r] : RunButtons((running_ == Mode::Duplicate && screens_.size() != 1) || running_ == Mode::Space,
                                    running_ == Mode::Space && SpaceShownWindows() > 1))
      v.push_back({r, id});
  for (int i = 0; i < 4; ++i)
    if (running_ == Mode::Menu || i != (int)running_ - 1) v.push_back({MenuTile(i, running_), i});
  v.push_back({{20, 400, 230, 460}, kSettings});
  return v;
}

// Items of the screen itself, under any popup (drawing).
std::vector<Shell::Item> Shell::BaseItems() const {
  std::vector<Item> v;
  switch (mode_) {
    case Mode::Menu:
      return MenuItems();
    case Mode::Settings: {
      // Only the visible part of the list can be touched.
      for (auto it : SettingsItems()) {
        it.r.top = std::max(it.r.top, kListTop);
        it.r.bottom = std::min(it.r.bottom, kListBottom);
        if (it.r.bottom - it.r.top > 8) v.push_back(it);
      }
      v.push_back({{20, 400, 230, 460}, kBack});
      break;
    }
    case Mode::Duplicate:
      if (picking_)
        for (int i = 0; i < (int)screens_.size() && i < 8; ++i) v.push_back({ScreenCard(i, (int)screens_.size()), kScreen0 + i});
      v.push_back({{20, 400, 230, 460}, kBack});
      break;
    case Mode::Space:
      if (SpaceShowing()) break;
      return SpaceItems();
    case Mode::Extend:
      v.push_back({{20, 400, 230, 460}, kBack});
      break;
    default:
      break;
  }
  return v;
}

void Shell::MoveFocus(int dx, int dy) {
  int f = focus_;
  if (confirm_) {
    static const int kOrder3[] = {kConfirmNo, kConfirmAlt, kConfirmYes};
    if (dx && !confirm_->alt.empty()) {
      int i = f == kConfirmNo ? 0 : f == kConfirmAlt ? 1 : 2;
      f = kOrder3[std::clamp(i + dx, 0, 2)];
    } else if (dx) {
      f = f == kConfirmNo ? kConfirmYes : kConfirmNo;
    }
  } else if (winPick_) {
    // The cards (3 a row), Close below them.
    const int n = (int)WindowPickerItems().size() - 1;
    if (f == kWinClose) {
      if (dy < 0 && n > 0) f = kWin0 + std::min(n - 1, ((n - 1) / 3) * 3 + 2);
      else if (dx < 0 && n > 0) f = kWin0 + n - 1;
    } else {
      int i = f - kWin0;
      if (dx) i = std::clamp(i + dx, 0, n - 1);
      if (dy > 0) i = i + 3 < n ? i + 3 : -1;
      if (dy < 0 && i >= 3) i -= 3;
      f = i < 0 ? kWinClose : kWin0 + i;
    }
  } else if (mode_ == Mode::Space && !powerMenu_ && !graph_) {
    SpaceMove(dx, dy);
    return;
  } else if (mode_ == Mode::Duplicate && f >= kScreen0) {
    int n = std::min((int)screens_.size(), 8), i = f - kScreen0;
    if (dx) i = std::clamp(i + dx, 0, n - 1);
    if (dy > 0) i = i + 4 < n ? i + 4 : -1;
    if (dy < 0) i = i >= 4 ? i - 4 : i;
    f = i < 0 ? kBack : kScreen0 + i;
  } else if (mode_ == Mode::Duplicate && f == kBack && dy < 0 && !screens_.empty()) {
    f = kScreen0;
  } else if (powerMenu_) {
    int i = 0;
    while (i < 5 && kPwrIds[i] != f) ++i;
    if (dy) f = kPwrIds[std::clamp(i + dy, 0, 5)];
  } else if (stickTest_) {
    std::vector<int> row;
    for (auto& it : Items()) row.push_back(it.id);
    auto i = std::find(row.begin(), row.end(), f) - row.begin();
    if (dx && !row.empty()) f = row[std::clamp<int>((int)i + dx, 0, (int)row.size() - 1)];
  } else if (graph_) {
    // The D-pad and the left stick go between the three buttons (- and +
    // at the top, Close below); the right stick slides the graph (OnSticks).
    const bool onZoom = f == kGraphZoomOut || f == kGraphZoomIn;
    if (onZoom) graphZoomFocus_ = f;
    if (dy > 0) {
      f = kGraphClose;
    } else if (dy < 0) {
      f = graphZoomFocus_ == kGraphZoomOut ? kGraphZoomOut : kGraphZoomIn;
    } else if (dx && onZoom) {
      f = dx < 0 ? kGraphZoomOut : kGraphZoomIn;
      graphZoomFocus_ = f;
    } else if (dx < 0) {  // Close (bottom right): left goes up to the zoom
      f = graphZoomFocus_ == kGraphZoomOut ? kGraphZoomOut : kGraphZoomIn;
    }
  } else if (mode_ == Mode::Menu) {
    std::vector<int> tiles, run;
    for (auto& it : BaseItems()) {
      if (it.id < 4) tiles.push_back(it.id);
      if (it.id >= kRunResume && it.id <= kRunWindows) run.push_back(it.id);
    }
    auto step = [&](const std::vector<int>& row) {
      auto i = std::find(row.begin(), row.end(), f) - row.begin();
      return row[std::clamp<int>((int)i + dx, 0, (int)row.size() - 1)];
    };
    bool inRun = f >= kRunResume && f <= kRunWindows;
    if (dy > 0) f = inRun && !tiles.empty() ? tiles[0] : kSettings;
    else if (dy < 0 && f == kSettings) f = tiles.empty() ? kRunResume : tiles[0];
    else if (dy < 0 && f < 4 && !run.empty()) f = kRunResume;
    else if (dx && inRun) f = step(run);
    else if (dx && f < 4) f = step(tiles);
  } else if (mode_ == Mode::Settings) {
    if (dy) {
      int row = std::clamp(SettingsRow(f) + dy, 0, kRows);
      static const int kRowFirst[] = {0, kSounds, kSensorBar, kAod, 0, 0, 0, kBattGraph, kStickTestL, 0, kBack};
      f = row == 0   ? kBright1 + brightness_ - 1
          : row == 4 ? kSleep0 + ChoiceIndex(kSleepChoices, autoSleepMin_)
          : row == 5 ? kOff0 + ChoiceIndex(kOffChoices, autoOffMin_)
          : row == 6 ? kStart0 + (int)startMode_
          : row == 9 ? (vpadKind_ ? kVpadX360 : kVpadPro)
                     : kRowFirst[row];
    } else if (f == kBattGraph || f == kBattReset) {
      f = dx < 0 ? kBattGraph : kBattReset;
    } else if (f == kStickTestL || f == kStickTestR) {
      f = dx < 0 ? kStickTestL : kStickTestR;
    } else if (f == kVpadPro || f == kVpadX360) {
      f = dx < 0 ? kVpadPro : kVpadX360;
    } else if ((f >= kSleep0 && f < kSleep0 + 5) || (f >= kOff0 && f < kOff0 + 5)) {
      // The choice follows the cursor.
      int base = f >= kOff0 ? kOff0 : kSleep0, i = std::clamp(f - base + dx, 0, 4);
      if (base + i != f) {
        focus_ = base + i;
        EnsureVisible(focus_);
        Activate(focus_);
      }
      return;
    } else if (f >= kStart0 && f < kStart0 + 5) {
      // Follows the cursor, skipping the modes not available yet.
      int m = f - kStart0;
      do m += dx; while (m > 0 && m < 4 && !available_[m]);
      if (m >= 0 && m <= 4 && (m == 0 || available_[m]) && m != f - kStart0) {
        focus_ = kStart0 + m;
        EnsureVisible(focus_);
        Activate(focus_);
      }
      return;
    } else if (f >= kBright1 && f < kBright1 + 5) {
      f = std::clamp<int>(f + dx, kBright1, kBright1 + 4);
      if (f != focus_) {
        focus_ = f;
        Activate(f);  // the slider follows the cursor
        return;
      }
    }
  }
  if (f != focus_) {
    focus_ = f;
    if (mode_ == Mode::Settings) EnsureVisible(f);
    host_.sound(Sfx::Cursor);
    Render();
  }
}

std::vector<Shell::Item> Shell::SettingsItems() const {
  std::vector<Item> v;
  auto rowTop = [&](int i) { return kListTop + i * kRowPitch - scroll_; };
  float y = rowTop(0);
  const float sw = 62, gap = 8, x0 = kCtlRight - 5 * sw - 4 * gap;
  for (int i = 0; i < 5; ++i) v.push_back({{x0 + i * (sw + gap), y + 10, x0 + i * (sw + gap) + sw, y + 60}, kBright1 + i});
  y = rowTop(1);
  v.push_back({{kCtlRight - 106, y + 17, kCtlRight, y + 53}, kSounds});
  y = rowTop(2);
  v.push_back({{kCtlRight - 106, y + 17, kCtlRight, y + 53}, kSensorBar});
  y = rowTop(3);
  v.push_back({{kCtlRight - 106, y + 17, kCtlRight, y + 53}, kAod});
  const float segW = 86, segGap = 6, s0 = kCtlRight - 5 * segW - 4 * segGap;
  auto segs = [&](int row, int id0) {
    float sy = rowTop(row);
    for (int i = 0; i < 5; ++i)
      v.push_back({{s0 + i * (segW + segGap), sy + 13, s0 + i * (segW + segGap) + segW, sy + 57}, id0 + i});
  };
  segs(4, kSleep0);
  segs(5, kOff0);
  segs(6, kStart0);
  y = rowTop(7);
  v.push_back({{kCtlRight - 170 - 12 - 130, y + 11, kCtlRight - 170 - 12, y + 59}, kBattGraph});
  v.push_back({{kCtlRight - 170, y + 11, kCtlRight, y + 59}, kBattReset});
  y = rowTop(8);
  v.push_back({{kCtlRight - 150 - 12 - 150, y + 11, kCtlRight - 150 - 12, y + 59}, kStickTestL});
  v.push_back({{kCtlRight - 150, y + 11, kCtlRight, y + 59}, kStickTestR});
  y = rowTop(9);
  v.push_back({{kCtlRight - 150 - 12 - 150, y + 13, kCtlRight - 150 - 12, y + 57}, kVpadPro});
  v.push_back({{kCtlRight - 150, y + 13, kCtlRight, y + 57}, kVpadX360});
  return v;
}

// The D-pad scrolls smoothly to the focused row (StepScroll eases towards the
// target); at the ends the whole first/last row comes into view.
void Shell::EnsureVisible(int id) {
  int row = SettingsRow(id);
  if (row >= kRows) return;
  float t = std::clamp(scrollTarget_, 0.f, kMaxScroll);
  float top = kListTop + row * kRowPitch - t, bottom = top + kRowH;
  if (top < kListTop + 10) t -= kListTop + 10 - top;
  else if (bottom > kListBottom - 10) t += bottom - (kListBottom - 10);
  scrollTarget_ = std::clamp(t, 0.f, kMaxScroll);
  scrollVel_ = 0;
}

void Shell::StepScroll(float dt) {
  if (mode_ != Mode::Settings || dragging_ || barDrag_) return;
  if (std::abs(scrollVel_) > 8) {  // fling: momentum with friction, stiffer past the ends
    scroll_ += scrollVel_ * dt;
    bool over = scroll_ < 0 || scroll_ > kMaxScroll;
    scrollVel_ *= std::exp(-dt * (over ? 18.f : 3.2f));
    scrollTarget_ = std::clamp(scroll_, 0.f, kMaxScroll);
    return;
  }
  scrollVel_ = 0;
  float tgt = std::clamp(scrollTarget_, 0.f, kMaxScroll);
  scroll_ += (tgt - scroll_) * (1 - std::exp(-dt * 14));
  if (std::abs(tgt - scroll_) < 0.3f) scroll_ = tgt;
  scrollTarget_ = tgt;
}

// ---- battery graph zoom / pan

}  // namespace pad
