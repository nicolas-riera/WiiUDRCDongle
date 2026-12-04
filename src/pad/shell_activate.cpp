// What the focused / touched item does; Back; running modes.
#include "pad/shell_internal.h"

namespace pad {

void Shell::Activate(int id) {
  if (id >= kSpaceTile0 && id < kSpaceRunX0 + kSpaceMaxRuns) {
    SpaceActivate(id);
    return;
  }
  if (id >= kTileController && id <= kTileSpace) {
    Mode m = TileMode(id);
    if (!available_[(int)m]) {
      host_.sound(Sfx::Error);
      Toast(L"Ce mode arrive bientôt");
      return;
    }
    // Leaving the Second espace for another mode: its apps are closed, once confirmed.
    if (running_ == Mode::Space && m != Mode::Space && !spaceRuns_.empty()) {
      if (!spaceQuitOk_) {
        SpaceConfirmQuit([this, id] {
          spaceQuitOk_ = true;
          Activate(id);
          spaceQuitOk_ = false;
        });
        return;
      }
      if (host_.spaceCloseAll) host_.spaceCloseAll();
      spaceApp_ = 0;
      spacePicking_ = true;
      if (host_.spaceShow) host_.spaceShow(0);
    }
    if (m == Mode::Space) {  // the app list opens (as a Wii U folder)
      spacePicking_ = true;
      spaceFolder_.clear();
      SetMode(Mode::Space);
      host_.sound(Sfx::FolderOpen);
      Render();
      return;
    }
    // Second écran: its virtual screen first (the driver may be missing).
    if (m == Mode::Extend && !(dupStreaming_ && running_ == Mode::Extend)) {
      std::wstring why;
      const int index = host_.extendScreen ? host_.extendScreen(&why) : -1;
      if (index < 0) {
        host_.sound(Sfx::Error);
        Toast(why.empty() ? L"Le Second écran n'est pas disponible" : why);
        Render();
        return;
      }
      extendIndex_ = index;
    }
    auto t = tileNow_.find(id);
    D2D1_RECT_F from = t != tileNow_.end() ? t->second : MenuTile(id, running_);
    SetMode(m);
    host_.sound(Sfx::DecideApp);  // (the launch; a screen picked afterwards is a menu click)
    if (mode_ == Mode::Controller || ScreenStreaming()) StartZoom(from);
  } else if (id == kRunResume) {
    // What runs is already behind: the menu just fades away (over the live
    // duplicated screen), or cross-fades into the controller mode.
    host_.sound(Sfx::HomeClose);
    if (running_ == Mode::Space) spacePicking_ = spaceApp_ == 0;
    bool screen = (IsDup(running_) && dupStreaming_) || (running_ == Mode::Space && spaceApp_);
    SetMode(running_);
    if (screen) {
      transPending_ = false;
      transAt_ = 0;
      menuOutAt_ = NowMs();
    } else {
      transMs_ = 360;
      transForward_ = true;  // like unlocking a phone into an app
    }
    Render();
  } else if (id == kRunWindows) {
    OpenWindowPicker(spaceApp_);
  } else if (id >= kWin0 && id < kWin0 + 6 && winPick_) {
    const SpaceRun* r = WinPickRun();
    const int i = id - kWin0, app = winPick_;
    if (!r || i >= (int)r->windows.size()) return;
    const uint64_t win = r->windows[i].id;
    const D2D1_RECT_F card = WinCard(i, std::min<int>((int)r->windows.size(), 6));
    const bool same = win == r->shownWin && app == spaceApp_;
    if (same) {  // (the one already shown: the picker just closes, as the screen picker)
      BeginPopupClose(true);
      winPick_ = 0;
      winThumbs_.clear();
      focus_ = overlayFocus_;
      if (mode_ == Mode::Menu) {
        Activate(kRunResume);
      } else if (mode_ == Mode::Space && spacePicking_) {
        SpaceSwitchTo(app);
      } else {
        host_.sound(Sfx::HomeClose);
        Render();
      }
      return;
    }
    host_.sound(Sfx::DecideApp);
    Snapshot(zoomBg_);  // (the picker as last drawn)
    winPick_ = 0;
    winThumbs_.clear();
    focus_ = overlayFocus_;
    if (host_.spaceChooseWindow) host_.spaceChooseWindow(app, win);
    SpaceShowApp(app, card, true);
    // Its picture grows out of its card once the window has drawn.
    HoldForWindow(app, win, &card);
  } else if (id == kWinClose) {
    Back();
  } else if (id == kRunChange && running_ == Mode::Space) {
    spacePicking_ = true;
    SetMode(Mode::Space);
    host_.sound(Sfx::FolderOpen);
  } else if (id == kRunChange) {
    host_.sound(Sfx::Decide);
    ChangeScreen();
  } else if (id == kRunQuit && running_ == Mode::Space && !spaceQuitOk_) {
    SpaceConfirmQuit([this] {
      spaceQuitOk_ = true;
      Activate(kRunQuit);
      spaceQuitOk_ = false;
    });
    return;
  } else if (id == kRunQuit) {
    host_.sound(Sfx::Quit);
    if (running_ == Mode::Space) {
      if (host_.spaceCloseAll) host_.spaceCloseAll();
      if (host_.spaceShow) host_.spaceShow(0);
      spaceApp_ = 0;
      spacePicking_ = true;
    }
    // The duplicated screen behind fades into the floating icons (not white).
    if ((IsDup(running_) || running_ == Mode::Space) && screenUnder_) {
      ReleaseBackground();
      bgFrom_ = screenUnder_;
    }
    int tile = (int)running_ - 1;
    SetRunning(Mode::Menu);
    focus_ = tile;
  } else if (id == kSettings) {
    host_.sound(Sfx::Decide);
    SetMode(Mode::Settings);
  } else if (id >= kBright1 && id < kBright1 + 5) {
    int level = id - kBright1 + 1;
    if (level != brightness_) {
      brightness_ = level;
      host_.sound(Sfx::Slider);
      host_.setBacklight(level);
      host_.saveBrightness(level);
    }
  } else if (id == kSounds) {
    sounds_ = !sounds_;
    toggleAt_[id] = NowMs();
    host_.saveSounds(sounds_);
    if (sounds_) host_.sound(Sfx::ToggleOn);
  } else if (id == kAod) {
    aod_ = !aod_;
    toggleAt_[id] = NowMs();
    host_.sound(aod_ ? Sfx::ToggleOn : Sfx::ToggleOff);
    if (host_.saveAod) host_.saveAod(aod_);
  } else if (id == kSensorBar) {
    sensorBar_ = !sensorBar_;
    toggleAt_[id] = NowMs();
    host_.sound(sensorBar_ ? Sfx::ToggleOn : Sfx::ToggleOff);
    if (host_.saveSensorBar) host_.saveSensorBar(sensorBar_);
  } else if (id >= kSleep0 && id < kSleep0 + 5) {
    int min = kSleepChoices[id - kSleep0];
    if (min != autoSleepMin_) {
      autoSleepMin_ = min;
      lastActivity_ = NowMs();
      host_.sound(Sfx::Slider);
      if (host_.saveAutoSleep) host_.saveAutoSleep(min);
    }
  } else if (id >= kOff0 && id < kOff0 + 5) {
    int min = kOffChoices[id - kOff0];
    if (min != autoOffMin_) {
      autoOffMin_ = min;
      lastActivity_ = NowMs();
      host_.sound(Sfx::Slider);
      if (host_.saveAutoOff) host_.saveAutoOff(min);
    }
  } else if (id >= kStart0 && id < kStart0 + 5) {
    Mode m = (Mode)(id - kStart0);
    if (m != Mode::Menu && !available_[(int)m]) {
      host_.sound(Sfx::Error);
      Toast(L"Ce mode arrive bientôt");
      return;
    }
    if (m != startMode_) {
      startMode_ = m;
      host_.sound(Sfx::Slider);
      if (host_.saveStartMode) host_.saveStartMode(m);
    }
  } else if (id == kBattGraph) {
    host_.sound(Sfx::Popup);
    if (host_.batteryInfo) graphInfo_ = host_.batteryInfo();
    overlayFocus_ = focus_;
    graph_ = true;
    ResetGraphView();
    PopupOpened();
    focus_ = kGraphClose;
  } else if (id == kVpadPro || id == kVpadX360) {
    const int kind = id == kVpadX360 ? 1 : 0;
    if (kind != vpadKind_) {
      vpadKind_ = kind;
      host_.sound(Sfx::Slider);
      if (host_.saveVirtualPad) host_.saveVirtualPad(kind);
      Toast(kind ? L"Les jeux du PC voient maintenant une manette Xbox 360"
                 : L"Les jeux du PC voient maintenant une manette Switch Pro");
    }
  } else if (id == kStickTestL || id == kStickTestR) {
    OpenStickTest(id == kStickTestL ? 1 : 2);
  } else if (id == kStickCal) {
    if (cal_.step == CalStep::Off || cal_.step == CalStep::Done) {
      host_.sound(Sfx::Decide);
      StickCalStart();
    } else {  // (calibrating, the button cancels)
      Back();
      return;
    }
  } else if (id == kStickReset) {
    if (host_.stickReset) host_.stickReset(stickTest_ - 1);
    host_.sound(Sfx::Decide);
    stickManual_ = false;
    StickCalNext(CalStep::Done);
    calWasReset_ = true;
    std::fill(std::begin(stickReach_), std::end(stickReach_), 0.f);
    focus_ = kStickCal;
  } else if (id == kStickClose) {
    Back();
    return;
  } else if (id == kGraphZoomOut || id == kGraphZoomIn) {
    graphZoomFocus_ = id;
    GraphZoom(id == kGraphZoomIn ? 1 : -1);
  } else if (id == kBattReset) {
    host_.sound(Sfx::Popup);
    overlayFocus_ = focus_;
    confirm_ = std::make_unique<Confirm>(Confirm{
        L"Réinitialiser l'apprentissage ?",
        L"L'autonomie apprise et la courbe de la batterie seront effacées.", L"Réinitialiser", [this] {
          if (host_.resetBattery) host_.resetBattery();
          if (host_.batteryInfo) graphInfo_ = host_.batteryInfo();
          Toast(L"Apprentissage de la batterie réinitialisé");
        }});
    PopupOpened();
    focus_ = kConfirmNo;
  } else if (id >= kScreen0 && id < kScreen0 + (int)screens_.size()) {
    const int index = id - kScreen0;
    if (dupStreaming_ && running_ == Mode::Duplicate) {
      // Changing the duplicated screen: the picker closes as "Resume" does;
      // the same screen again just shows it, another one fades through
      // black (the old screen never shows after the choice) into the new
      // one once its first frame is there.
      const bool same = index == dupIndex_ && screens_[index].name == dupNameRaw_;
      host_.sound(same ? Sfx::HomeClose : Sfx::Decide);
      Snapshot(switchSnap_);  // the picker as it was
      switchSame_ = same;
      switchAt_ = NowMs();
      switchInAt_ = 0;
      switchFrame_ = false;
      transPending_ = false;
      transAt_ = 0;
      zoomAt_ = 0;
      if (same) {
        if (host_.setThumbsLive) host_.setThumbsLive(false);
        picking_ = false;
        SetRunning(Mode::Duplicate);
      } else {
        StartDuplicate(index);
      }
      Render();
      return;
    }
    host_.sound(Sfx::Decide);  // (the tile already played the launch sound)
    D2D1_RECT_F card = ScreenCard(index, (int)screens_.size());
    float cx = (card.left + card.right) / 2;
    StartDuplicate(index);
    StartZoom({cx - 96, card.top + 10, cx + 96, card.top + 118});  // from its thumbnail
  } else if (id == kPwrPadOff) {
    host_.sound(Sfx::Decide);
    BeginPopupClose();
    powerMenu_ = false;
    Toast(L"Extinction du GamePad…");
    if (host_.powerAction) host_.powerAction(PowerAction::PadOff);
    return;
  } else if (id == kPwrScreenOff) {
    host_.sound(Sfx::Decide);
    focus_ = powerReturnFocus_;
    Sleep();
    return;
  } else if (id >= kPwrShutdown && id <= kPwrHibernate) {
    static const wchar_t* kTitle[] = {L"Éteindre le PC ?", L"Redémarrer le PC ?", L"Mettre le PC en veille ?",
                                      L"Mettre le PC en veille prolongée ?"};
    static const wchar_t* kText[] = {L"Les applications ouvertes seront fermées. Le GamePad se déconnectera.",
                                     L"Les applications ouvertes seront fermées. Le GamePad se reconnectera au redémarrage.",
                                     L"Le GamePad se déconnectera jusqu'au réveil du PC.",
                                     L"Le PC enregistre sa session puis s'éteint. Le GamePad se déconnectera."};
    static const wchar_t* kYes[] = {L"Éteindre", L"Redémarrer", L"Veille", L"Veille prolongée"};
    static const PowerAction kAct[] = {PowerAction::PcShutdown, PowerAction::PcRestart, PowerAction::PcSleep,
                                       PowerAction::PcHibernate};
    int k = id - kPwrShutdown;
    host_.sound(Sfx::Popup);
    overlayFocus_ = focus_;
    PowerAction act = kAct[k];
    confirm_ = std::make_unique<Confirm>(Confirm{kTitle[k], kText[k], kYes[k], [this, act] {
                                                   powerMenu_ = false;
                                                   focus_ = powerReturnFocus_;
                                                   ApplyBacklight();
                                                   if (host_.powerAction) host_.powerAction(act);
                                                 }});
    if (act == PowerAction::PcRestart) {  // or restart and leave the pad off
      confirm_->text = L"Les applications ouvertes seront fermées. Le GamePad se rallumera au redémarrage.";
      confirm_->alt = L"Sans le GamePad";
      confirm_->altAction = [this] {
        powerMenu_ = false;
        focus_ = powerReturnFocus_;
        if (host_.powerAction) host_.powerAction(PowerAction::PcRestartNoWake);
      };
    }
    PopupOpened();
    focus_ = kConfirmNo;
  } else if (id == kGraphClose || id == kConfirmNo) {
    Back();
    return;
  } else if (id == kConfirmAlt) {
    BeginPopupClose();
    auto c = std::move(confirm_);
    focus_ = overlayFocus_;
    host_.sound(Sfx::Decide);
    if (c && c->altAction) c->altAction();
  } else if (id == kConfirmYes) {
    BeginPopupClose();
    auto c = std::move(confirm_);
    focus_ = overlayFocus_;
    if (!c || !c->actionSounds) host_.sound(Sfx::Decide);
    if (c && c->action) c->action();
  } else if (id == kBack) {
    Back();
    return;
  }
  Render();
}

void Shell::Back() {
  if (stickTest_ && cal_.step != CalStep::Off && cal_.step != CalStep::Done && !confirm_ && !powerMenu_) {
    // Calibrating: B stops it (nothing changes), the test stays open.
    cal_ = {};
    host_.sound(Sfx::Cancel);
    Render();
    return;
  }
  if (Popup()) BeginPopupClose(/*topOnly=*/true);
  if (confirm_ || graph_ || stickTest_ || winPick_) {
    confirm_.reset();
    graph_ = false;
    winPick_ = 0;
    winThumbs_.clear();
    stickTest_ = 0;
    stickTestShown = false;
    cal_ = {};
    ResetGraphView();
    focus_ = overlayFocus_;
    host_.sound(Sfx::Cancel);
    Render();
    return;
  }
  if (powerMenu_) {
    powerMenu_ = false;
    focus_ = powerReturnFocus_;
    host_.sound(Sfx::Cancel);
    ApplyBacklight();
    Render();
    return;
  }
  if (mode_ == Mode::Menu || mode_ == Mode::Controller) return;
  if (mode_ == Mode::Space && spaceWaiting_) {  // starting: cancelled (an open app's window awaited: the list)
    if (host_.spaceClose && !spaceWaitReturn_) host_.spaceClose(spaceWaiting_);
    // (its capture had started: the app behind the list is captured again)
    if (spaceReadyAt_ && host_.spaceShow) host_.spaceShow(spaceApp_);
    SetSpaceWaiting(0);
    BeginTransition();  // (the launch screen fades away)
    focus_ = kSpaceTile0;
    host_.sound(Sfx::Cancel);
    Render();
    return;
  }
  if (mode_ == Mode::Space && !spaceFolder_.empty()) {
    SpaceCloseFolder();
    Render();
    return;
  }
  host_.sound(mode_ == Mode::Space ? Sfx::FolderClose : Sfx::Cancel);
  int from = mode_ == Mode::Settings ? kSettings : running_ != Mode::Menu ? kRunResume : (int)mode_ - 1;
  SetMode(Mode::Menu);
  focus_ = std::max(from, 0);
  Render();
}

void Shell::StartDuplicate(int index) {
  if (host_.setThumbsLive) host_.setThumbsLive(false);
  picking_ = false;
  dupStreaming_ = true;
  dupName_.clear();
  dupIndex_ = index;
  dupNameRaw_.clear();
  if (index < (int)screens_.size()) {
    const auto& sc = screens_[index];
    dupNameRaw_ = sc.name;
    dupName_ = sc.name.empty() || sc.name == L"Écran" ? std::format(L"Écran {}", index + 1) : sc.name;
  }
  coveredScreen_ = false;
  screenShown = ShowingScreen();
  if (host_.startDuplicate) host_.startDuplicate(index);
  SetRunning(Mode::Duplicate);
}

// Second écran: the virtual screen, duplicated (its frames, the finger on it).
void Shell::StartExtend(int index) {
  if (host_.setThumbsLive) host_.setThumbsLive(false);
  picking_ = false;
  dupStreaming_ = true;
  dupIndex_ = index;
  dupNameRaw_.clear();
  dupName_ = L"Écran virtuel du GamePad";
  coveredScreen_ = false;
  if (host_.startDuplicate) host_.startDuplicate(index);
  SetRunning(Mode::Extend);
  screenShown = ShowingScreen();
}

// What runs. Replacing or quitting it stops it (the controller unplugs the
// virtual controller, stops the screen capture).
void Shell::SetRunning(Mode r) {
  if (!IsDup(r)) dupStreaming_ = false;
  if (r == running_) return;
  running_ = r;
  if (host_.runningChanged) host_.runningChanged(r);
}

// Duplication running: pick another screen (the current one keeps going
// until then).
void Shell::ChangeScreen() {
  BeginTransition();
  mode_ = Mode::Duplicate;
  picking_ = true;
  pressed_ = -1;
  toast_.clear();
  screenThumbs_.clear();
  screens_ = host_.listScreens ? host_.listScreens() : std::vector<ScreenChoice>{};
  focus_ = screens_.empty() ? kBack : kScreen0;
  if (host_.setThumbsLive) host_.setThumbsLive(true);
  ApplyBacklight();
  host_.modeChanged(mode_);
}

}  // namespace pad
